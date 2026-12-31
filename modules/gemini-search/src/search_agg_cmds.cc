#include "cluster_agg_reduce.h"
#include "cluster_coordinator.h"
#include "cluster_topology.h"
#include "search_arguments.h"
#include "search_internal.h"
#include "search_shard_read.h"
#include "expr_engine.h"
#include "query_parser.h"

#include <algorithm>
#include <span>
#include <cmath>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using gemini_search::AggRow;
using gemini_search::PipelineStage;
using gemini_search::PipelineStageType;
using gemini_search::ReduceFunc;
using gemini_search::ReduceOp;

namespace {

bool ParseAggLong(ValkeyModuleString* arg, long long& out) {
  return ValkeyModule_StringToLongLong(arg, &out) == VALKEYMODULE_OK;
}

bool ParseAggU64(ValkeyModuleString* arg, uint64_t& out) {
  auto s = ArgView(arg);
  if (s.empty()) return false;
  auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
  return ec == std::errc{} && end == s.data() + s.size();
}

constexpr const char* kInternalDocIdKey = "\x01__doc_id";
constexpr const char* kInternalKnnDistKey = "\x01__knn_dist";

bool CanStreamNumeric(ReduceFunc func) {
  return func == ReduceFunc::kCount || func == ReduceFunc::kSum || func == ReduceFunc::kAvg ||
         func == ReduceFunc::kMin || func == ReduceFunc::kMax;
}

// Dictionary buckets need only numeric state. Keep the distinct set out of
// this hot array even when a query contains many different group keys.
struct NumericAccumulator {
  uint64_t count = 0;
  double sum = 0;
  double minimum = 0;
  double maximum = 0;

  void Add(double value) {
    if (count == 0 || value < minimum) minimum = value;
    if (count == 0 || value > maximum) maximum = value;
    ++count;
    sum += value;
  }

  void AddColumn(const SortableColumn& column, const std::string& id) {
    const auto& values = column.NumericMap();
    if (auto it = values.find(id); it != values.end()) Add(it->second);
  }

  gemini_search::PartialReducerState ToPartialState(ReduceFunc func) const {
    gemini_search::PartialReducerState st;
    st.func = func;
    switch (func) {
      case ReduceFunc::kCount:
        st.count = count;
        break;
      case ReduceFunc::kSum:
        st.has_val = count > 0;
        st.sum = sum;
        break;
      case ReduceFunc::kAvg:
        st.count = count;
        st.sum = sum;
        break;
      case ReduceFunc::kMin:
        st.has_val = count > 0;
        st.min_val = minimum;
        break;
      case ReduceFunc::kMax:
        st.has_val = count > 0;
        st.max_val = maximum;
        break;
      default:
        break;
    }
    return st;
  }
};

// Lazily look up a document only for fields unavailable in sortable columns.
struct GroupDocument {
  const IndexEntry& entry;
  const std::string& id;
  const Document* doc = nullptr;

  const Document* Get() {
    if (!doc) doc = entry.doc_store.Get(id);
    return doc;
  }

  bool ReadString(const std::string& field, const SortableColumn* column, std::string& out) {
    if (column) {
      const auto& values = column->StringDictMap();
      if (auto it = values.find(id); it != values.end()) {
        out = column->DictValue(it->second);
        return true;
      }
      return false;
    }
    if (const auto* d = Get()) {
      if (auto it = d->fields.find(field); it != d->fields.end()) {
        out = gemini_search::ToStdString(it->second);
        return true;
      }
    }
    return false;
  }

  std::string String(const std::string& field, const SortableColumn* column) {
    std::string out;
    ReadString(field, column, out);
    return out;
  }
};

struct GroupAccumulator {
  NumericAccumulator numeric;
  std::unordered_set<std::string> distinct;

  bool Update(GroupDocument& source, const ReduceOp& red, const SortableColumn* column, size_t max_distinct,
              std::string& error_out) {
    if (red.func == ReduceFunc::kCount) {
      ++numeric.count;
      return true;
    }
    if (red.func == ReduceFunc::kCountDistinct) {
      std::string value;
      if (!source.ReadString(red.field, column && column->HasStrings() ? column : nullptr, value)) return true;
      if (distinct.find(value) != distinct.end()) return true;
      if (max_distinct > 0 && distinct.size() >= max_distinct) {
        error_out =
            "ERR aggregate exceeded COUNT_DISTINCT per-group limit (use COUNT_DISTINCTISH for high cardinality)";
        return false;
      }
      distinct.insert(std::move(value));
      return true;
    }
    if (column && !column->NumericMap().empty()) {
      numeric.AddColumn(*column, source.id);
    } else if (const auto* doc = source.Get()) {
      auto it = doc->fields.find(red.field);
      if (it == doc->fields.end()) return true;
      char* end = nullptr;
      const char* begin = it->second.c_str();
      double value = std::strtod(begin, &end);
      if (end != begin && *end == '\0' && std::isfinite(value)) numeric.Add(value);
    }
    return true;
  }

  gemini_search::PartialReducerState ToPartialState(ReduceFunc func) {
    if (func != ReduceFunc::kCountDistinct) return numeric.ToPartialState(func);
    gemini_search::PartialReducerState st;
    st.func = func;
    st.str_vals.reserve(distinct.size());
    for (const auto& val : distinct) st.str_vals.push_back(val);
    return st;
  }
};

enum class StreamGroupStatus : uint8_t {
  kNotApplicable = 0,
  kOk = 1,
  kError = 2,
};

void FinalizePartialGroupsToRows(std::vector<gemini_search::PartialGroup>& partial,
                                 const std::vector<ReduceOp>& reducers, std::vector<AggRow>& rows) {
  rows.clear();
  rows.reserve(partial.size());
  for (auto& pg : partial) {
    auto& row = rows.emplace_back();
    row.reserve(pg.key_fields.size() + reducers.size());
    for (auto& [k, v] : pg.key_fields) row[k] = std::move(v);
    for (size_t i = 0; i < reducers.size() && i < pg.reducers.size(); ++i) {
      const auto& red = reducers[i];
      row[red.alias] = gemini_search::FinalizeReducerState(pg.reducers[i], red);
    }
  }
}

bool BindStreamingColumns(const IndexEntry& entry, const PipelineStage& stage,
                          std::vector<const SortableColumn*>& reducers, std::vector<const SortableColumn*>& columns) {
  if (stage.groupby_fields.empty() && stage.reducers.empty()) return false;
  reducers.reserve(stage.reducers.size());
  for (const auto& red : stage.reducers) {
    if (!CanStreamNumeric(red.func) && red.func != ReduceFunc::kCountDistinct) return false;
    const SortableColumn* col = red.func == ReduceFunc::kCount ? nullptr : entry.sort_indices.Get(red.field);
    if (col && red.func != ReduceFunc::kCount && red.func != ReduceFunc::kCountDistinct &&
        !col->HasOnlyScalarNumerics()) {
      col = nullptr;
    }
    reducers.push_back(col);
  }
  columns.reserve(stage.groupby_fields.size());
  for (const auto& field : stage.groupby_fields) {
    const auto* spec = entry.spec.FindField(field);
    // Numeric keys retain the original document spelling.
    columns.push_back(spec && spec->type == FieldType::kNumeric ? nullptr : entry.sort_indices.Get(field));
  }
  return true;
}

struct ShardMigrationRawFilter {
  bool active = false;
  std::bitset<16384> raw_mask;
  std::vector<uint16_t> raw_slots;
};

ShardMigrationRawFilter BuildShardMigrationRawFilter(const gemini_search::RpcAggMapRequest& req) {
  ShardMigrationRawFilter f;
  if (req.mode != 1) return f;
  gemini_search::ClusterManager::Instance().MergeLocalLegacyMigrationSlots(f.raw_mask, f.raw_slots);
  for (uint16_t s : req.force_raw_slots) {
    if (s < 16384u && !f.raw_mask.test(s)) {
      f.raw_mask.set(s);
      f.raw_slots.push_back(s);
    }
  }
  f.active = !f.raw_slots.empty();
  return f;
}

StreamGroupStatus TryStreamingPartialGroupBy(const IndexEntry& entry, const std::vector<std::string>& ids,
                                             const PipelineStage& stage, const gemini_search::AggGroupLimits& limits,
                                             int64_t deadline, const ShardMigrationRawFilter* mig_raw,
                                             std::vector<std::string>* out_mig_ids,
                                             std::vector<gemini_search::PartialGroup>& out_groups,
                                             std::string& error_out) {
  std::vector<const SortableColumn*> reducers;
  std::vector<const SortableColumn*> columns;
  if (!BindStreamingColumns(entry, stage, reducers, columns)) return StreamGroupStatus::kNotApplicable;
  const auto& fields = stage.groupby_fields;

  struct Group {
    std::string key;
    std::vector<std::string> keys;
    std::vector<GroupAccumulator> values;
  };
  std::unordered_map<std::string, size_t> positions;
  std::vector<Group> groups;
  std::string key;
  std::vector<std::string> keys(fields.size());
  const bool defer_mig = mig_raw && mig_raw->active && out_mig_ids != nullptr;
  for (size_t pos = 0; pos < ids.size(); ++pos) {
    if ((pos & 1023) == 0 && deadline > 0 && NowMs() >= deadline) {
      error_out = "ERR query timeout";
      return StreamGroupStatus::kError;
    }
    if (defer_mig && mig_raw->raw_mask.test(gemini_search::ComputeClusterHashSlot(ids[pos]))) {
      out_mig_ids->push_back(ids[pos]);
      continue;
    }
    GroupDocument source{entry, ids[pos]};
    key.clear();
    for (size_t i = 0; i < fields.size(); ++i) {
      keys[i] = source.String(fields[i], columns[i]);
      gemini_search::AppendGroupKeyPart(key, keys[i]);
    }
    auto it = positions.find(key);
    size_t gi = 0;
    if (it == positions.end()) {
      if (limits.max_groups > 0 && groups.size() >= limits.max_groups) {
        error_out = "ERR cluster aggregate exceeded CLUSTER_AGG_MAX_GROUPS limit";
        return StreamGroupStatus::kError;
      }
      gi = groups.size();
      positions.emplace(key, gi);
      groups.push_back({key, keys, std::vector<GroupAccumulator>(reducers.size())});
    } else {
      gi = it->second;
    }
    auto& group = groups[gi];
    for (size_t i = 0; i < reducers.size(); ++i) {
      if (!group.values[i].Update(source, stage.reducers[i], reducers[i], limits.max_distinct_per_group, error_out)) {
        return StreamGroupStatus::kError;
      }
    }
  }

  out_groups.clear();
  out_groups.reserve(groups.size());
  for (auto& group : groups) {
    auto& pg = out_groups.emplace_back();
    pg.group_key = std::move(group.key);
    pg.key_fields.reserve(fields.size());
    for (size_t i = 0; i < fields.size(); ++i) {
      pg.key_fields.emplace_back(fields[i], std::move(group.keys[i]));
    }
    pg.reducers.reserve(reducers.size());
    for (size_t i = 0; i < reducers.size(); ++i) {
      pg.reducers.push_back(group.values[i].ToPartialState(stage.reducers[i].func));
    }
  }
  return StreamGroupStatus::kOk;
}

// Bind only single-valued ranges with a bounded sortable dictionary.
// A null reducer column means COUNT or a value supplied by the range scan.
struct RangeGroupPlan {
  const NumericIndex* range = nullptr;
  const SortableColumn* keys = nullptr;
  std::vector<const SortableColumn*> columns;

  bool Bind(const IndexEntry& entry, const QueryNode& root, const PipelineStage& stage) {
    if (root.type != QueryNode::Type::kNumericRange || entry.doc_store.HasExpiringDocs() ||
        stage.groupby_fields.size() != 1)
      return false;
    const auto* field = entry.spec.FindField(root.field_name);
    if (!field || field->type != FieldType::kNumeric) return false;
    range = entry.numeric_indices.Get(root.field_name);
    if (!range || !range->HasSingleValuePerDoc()) return false;
    const auto& key = stage.groupby_fields.front();
    const auto* spec = entry.spec.FindField(key);
    if (spec && spec->type == FieldType::kNumeric) return false;
    keys = entry.sort_indices.Get(key);
    if (!keys || !keys->HasStrings() || keys->DictSize() > 65536) return false;

    columns.reserve(stage.reducers.size());
    for (const auto& red : stage.reducers) {
      if (!CanStreamNumeric(red.func)) return false;
      const SortableColumn* column = nullptr;
      if (red.func != ReduceFunc::kCount) {
        if (red.field == root.field_name) {
          if (!range->HasExactScalarValues()) return false;
        } else {
          column = entry.sort_indices.Get(red.field);
          if (!column || column->NumericMap().empty() || !column->HasOnlyScalarNumerics()) return false;
        }
      }
      columns.push_back(column);
    }
    return true;
  }
};

void EmitRangeDictPartialGroups(const SortableColumn& keys, const PipelineStage& stage,
                                const std::vector<uint8_t>& seen, const std::vector<NumericAccumulator>& buckets,
                                size_t seen_groups, std::vector<gemini_search::PartialGroup>& out_groups) {
  const size_t size = keys.DictSize();
  const size_t width = stage.reducers.size();
  out_groups.clear();
  out_groups.reserve(seen_groups);
  const auto& field_name = stage.groupby_fields.front();
  for (size_t slot = 0; slot <= size; ++slot) {
    if (!seen[slot]) continue;
    auto& pg = out_groups.emplace_back();
    std::string key_val = slot < size ? keys.DictValue(static_cast<uint32_t>(slot)) : "";
    gemini_search::AppendGroupKeyPart(pg.group_key, key_val);
    pg.key_fields.emplace_back(field_name, std::move(key_val));
    pg.reducers.reserve(width);
    const auto* row = buckets.data() + slot * width;
    for (size_t i = 0; i < width; ++i) {
      pg.reducers.push_back(row[i].ToPartialState(stage.reducers[i].func));
    }
  }
}

StreamGroupStatus TryStreamingNumericRangeDictPartialGroupBy(
    const IndexEntry& entry, const QueryNode& root, const PipelineStage& stage,
    const std::vector<std::pair<uint16_t, uint16_t>>& assigned_slots, size_t max_groups, int64_t deadline,
    const ShardMigrationRawFilter* mig_raw, std::vector<std::string>* out_mig_ids,
    std::vector<gemini_search::PartialGroup>& out_groups, std::string& error_out) {
  RangeGroupPlan plan;
  if (!plan.Bind(entry, root, stage)) return StreamGroupStatus::kNotApplicable;
  const auto& keys = *plan.keys;
  const size_t size = keys.DictSize();
  const auto empty = keys.FindDictId("");
  const size_t missing = empty == SortableColumn::kMissingDictId ? size : static_cast<size_t>(empty);
  const size_t width = stage.reducers.size();
  std::vector<uint8_t> seen(size + 1, 0);
  std::vector<NumericAccumulator> buckets((size + 1) * std::max<size_t>(width, 1));
  const auto& dictionary = keys.StringDictMap();
  const bool filter_slots = !assigned_slots.empty();
  const auto slot_mask = filter_slots ? BuildAssignedSlotMask(assigned_slots) : std::bitset<16384>{};
  const bool defer_mig = mig_raw && mig_raw->active && out_mig_ids != nullptr;

  size_t visited = 0;
  size_t seen_groups = 0;
  bool failed = false;
  plan.range->ForEachDocInRange(
      root.range_min, root.min_exclusive, root.range_max, root.max_exclusive, [&](const std::string& id, double value) {
        if ((++visited & 1023U) == 0U && deadline > 0 && NowMs() >= deadline) {
          error_out = "ERR query timeout";
          failed = true;
          return false;
        }
        if (filter_slots || defer_mig) {
          uint16_t doc_slot = gemini_search::ComputeClusterHashSlot(id);
          if (filter_slots && !slot_mask.test(doc_slot)) return true;
          if (defer_mig && mig_raw->raw_mask.test(doc_slot)) {
            out_mig_ids->push_back(id);
            return true;
          }
        }
        const auto it = dictionary.find(id);
        const size_t slot = it == dictionary.end() ? missing : static_cast<size_t>(it->second);
        if (!seen[slot]) {
          if (max_groups > 0 && seen_groups >= max_groups) {
            error_out = "ERR cluster aggregate exceeded CLUSTER_AGG_MAX_GROUPS limit";
            failed = true;
            return false;
          }
          seen[slot] = 1;
          ++seen_groups;
        }
        auto* row = buckets.data() + slot * width;
        for (size_t i = 0; i < width; ++i) {
          if (stage.reducers[i].func == ReduceFunc::kCount) {
            ++row[i].count;
          } else if (plan.columns[i]) {
            row[i].AddColumn(*plan.columns[i], id);
          } else {
            row[i].Add(value);
          }
        }
        return true;
      });
  if (failed) return StreamGroupStatus::kError;
  EmitRangeDictPartialGroups(keys, stage, seen, buckets, seen_groups, out_groups);
  return StreamGroupStatus::kOk;
}

}  // namespace

gemini_search::RpcCursorResponse ExecuteLocalCursorOp(
    const gemini_search::RpcCursorRequest& req) {
  gemini_search::RpcCursorResponse resp;
  int64_t now_ms = NowMs();

  std::lock_guard<std::mutex> lk(GetCursorsMutex());
  PurgeExpiredCursorsLocked(now_ms);

  if (req.op == gemini_search::kRpcCursorOpDel) {
    auto it = GetCursors().find(req.cursor_id);
    if (it == GetCursors().end() ||
        (!req.index_name.empty() && it->second.index_name != req.index_name)) {
      resp.ok = false;
      resp.error_msg = "ERR cursor not found";
      return resp;
    }
    GetCursors().erase(it);
    resp.ok = true;
    return resp;
  }

  auto it = GetCursors().find(req.cursor_id);
  if (it == GetCursors().end() ||
      (!req.index_name.empty() && it->second.index_name != req.index_name)) {
    resp.ok = false;
    resp.error_msg = "ERR cursor not found";
    return resp;
  }

  AggCursor& cursor = it->second;
  resp.list_fields = cursor.list_fields;
  cursor.last_access_ms = now_ms;
  if (req.has_count && req.count > 0) {
    cursor.batch_size = static_cast<size_t>(req.count);
  }

  size_t end = std::min(cursor.pos + cursor.batch_size, cursor.rows.size());
  resp.rows.reserve(end - cursor.pos);
  for (size_t ri = cursor.pos; ri < end; ri++) {
    const auto& row = cursor.rows[ri];
    std::vector<std::string> keys;
    keys.reserve(row.size());
    for (const auto& [k, v] : row) keys.push_back(gemini_search::ToStdString(k));
    std::sort(keys.begin(), keys.end());
    std::vector<std::pair<std::string, std::string>> out_row;
    out_row.reserve(keys.size());
    for (const auto& k : keys) {
      auto fit = row.find(k);
      if (fit != row.end()) {
        out_row.emplace_back(k, gemini_search::ToStdString(fit->second));
      }
    }
    resp.rows.push_back(std::move(out_row));
  }

  cursor.pos = end;
  if (cursor.pos >= cursor.rows.size()) {
    GetCursors().erase(it);
    resp.next_cursor_id = 0;
  } else {
    resp.next_cursor_id = req.cursor_id;
  }
  resp.ok = true;
  return resp;
}

void ReplyAggFieldValue(ValkeyModuleCtx* ctx, std::string_view value, bool is_list) {
  if (!is_list) {
    ValkeyModule_ReplyWithStringBuffer(ctx, value.data(), value.size());
    return;
  }
  std::vector<std::string_view> elems;
  if (!gemini_search::DecodeAggList(value, elems)) {
    ValkeyModule_ReplyWithError(ctx, "ERR invalid aggregate list");
    return;
  }
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(elems.size()));
  for (auto elem : elems) ValkeyModule_ReplyWithStringBuffer(ctx, elem.data(), elem.size());
}

// FT.CURSOR READ <index> <cursor_id> [COUNT <n>]
// FT.CURSOR DEL <index> <cursor_id>
int FtCursorCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                           int argc) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto sub = ArgView(argv[1]);
  bool is_read = MatchArg(sub, "READ");
  bool is_del = MatchArg(sub, "DEL");
  if (!is_read && !is_del) {
    return ValkeyModule_ReplyWithError(ctx, "ERR unknown CURSOR subcommand, expected READ or DEL");
  }

  uint64_t cid = 0;
  if (!ParseAggU64(argv[3], cid)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid cursor id");
  }

  gemini_search::RpcCursorRequest req;
  req.op = is_read ? gemini_search::kRpcCursorOpRead : gemini_search::kRpcCursorOpDel;
  req.index_name = ResolveAlias(std::string(ArgView(argv[2])));
  req.cursor_id = cid;
  if (is_read && argc >= 6 && MatchArg(ArgView(argv[4]), "COUNT")) {
    long long cnt = 0;
    if (!ParseAggLong(argv[5], cnt) || cnt <= 0) {
      return ValkeyModule_ReplyWithError(ctx, "ERR COUNT must be a positive integer");
    }
    req.has_count = true;
    req.count = static_cast<uint64_t>(cnt);
  }

  // First try local cursor map (handles standalone and same-node cluster cursors)
  auto local_resp = ExecuteLocalCursorOp(req);
  if (local_resp.ok) {
    if (is_del) {
      return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    }
    ValkeyModule_ReplyWithArray(ctx, 2);
    ValkeyModule_ReplyWithArray(ctx, 1 + static_cast<long>(local_resp.rows.size()));
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(local_resp.rows.size()));
    for (const auto& row : local_resp.rows) {
      ValkeyModule_ReplyWithArray(ctx, static_cast<long>(row.size()) * 2);
      for (const auto& [k, v] : row) {
        ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
        ReplyAggFieldValue(ctx, v, local_resp.list_fields.count(k));
      }
    }
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(local_resp.next_cursor_id));
    return VALKEYMODULE_OK;
  }

  // Phase 70: If not found locally in cluster mode, forward to Coordinator owner encoded in cursor_id
  if (gemini_search::ClusterManager::Instance().IsClusterScatterEnabled() &&
      gemini_search::ExtractCursorNodeTag(cid) != 0) {
    return gemini_search::ExecuteClusterCursor(ctx, std::move(req));
  }

  return ValkeyModule_ReplyWithError(ctx, local_resp.error_msg.c_str());
}

namespace {

using AggParams = std::unordered_map<std::string, std::string>;

// Own all data used after dispatch. Only borrow PARAMS and the dictionary
// during parsing or execution, never across a move to the worker.
struct AggregateQuery {
  QueryOptions opts;
  ParsedQuery parsed;
  std::optional<std::unordered_set<std::string>> dictionary;
  std::vector<float> vector;

  void ConfigureLocked(const IndexEntry& entry, int dialect, bool verbatim) {
    opts.schema = entry.query_schema;
    opts.language = entry.spec.language;
    opts.dialect = dialect;
    opts.nostopwords = verbatim;
    opts.stem = !verbatim;
    dictionary = CopyDictionaryLocked(entry);
  }

  QueryOptions BoundOptions() const {
    auto bound = opts;
    bound.custom_dict = dictionary ? &*dictionary : nullptr;
    return bound;
  }

  bool Parse(const std::string& query, const AggParams& params, std::string& error) {
    auto bound = BoundOptions();
    bound.params = &params;
    return ParseQuery(query, parsed, error, bound);
  }

  std::vector<std::string> Match(const IndexEntry& entry, const AggParams& params, std::string& error) const {
    return EvaluateQuery(parsed.root, entry.spec, entry.doc_store, entry.tag_indices, entry.numeric_indices,
                         entry.text_indices, entry.geo_indices, error, BoundOptions(), &entry.geoshape_indices, &params,
                         &entry.vector_indices, &entry.synonyms);
  }

  std::vector<KnnResult> Nearest(const IndexEntry& entry, const AggParams& params, std::string& error) const {
    return RunKnnQuery(entry, parsed, BoundOptions(), params, vector, error);
  }
};

AggRow CopyProjectedFields(const Document& doc, const std::vector<std::string>& projection) {
  AggRow row;
  row.reserve(projection.size());
  for (const auto& field : projection) {
    auto it = doc.fields.find(field);
    if (it != doc.fields.end()) row.emplace(field, gemini_search::ToStdString(it->second));
  }
  return row;
}

// Preserve hit order. The score is a computed field, even if the document
// already contains a value with the same name. Raw RPCs also need tie-break keys.
void AppendKnnRows(const IndexEntry& entry, const ParsedQuery& parsed, const std::vector<KnnResult>& hits, bool raw_rpc,
                   const std::vector<std::string>* projection, std::vector<AggRow>& rows) {
  const auto field = parsed.knn_score_alias.empty() ? "__vec_score" : parsed.knn_score_alias;
  rows.reserve(hits.size());
  for (const auto& hit : hits) {
    const auto* doc = entry.doc_store.Get(hit.doc_id);
    if (!doc) continue;
    auto& row = rows.emplace_back(projection ? CopyProjectedFields(*doc, *projection) : doc->FieldsCopy());
    row[field] = std::to_string(hit.score);
    if (raw_rpc) {
      row[kInternalKnnDistKey] = std::to_string(static_cast<double>(hit.score));
      row[kInternalDocIdKey] = hit.doc_id;
    }
  }
}

std::optional<std::vector<std::string>> MapRequestProjection(const gemini_search::RpcAggMapRequest* map) {
  if (!map) return std::nullopt;
  if (map->mode == 1) {
    return gemini_search::CollectRequiredFieldsBeforeGroupby(map->map_stages, map->groupby_stage);
  }
  if (map->raw_has_projection) return map->raw_projected_fields;
  return std::nullopt;
}

void PackAggRowsToRpcRawRows(std::vector<AggRow>& rows, std::vector<gemini_search::RpcAggRawRow>& out) {
  out.reserve(out.size() + rows.size());
  for (auto& r : rows) {
    gemini_search::RpcAggRawRow out_r;
    auto dit = r.find(kInternalDocIdKey);
    if (dit != r.end()) {
      out_r.doc_id = std::move(dit->second);
      r.erase(dit);
    }
    auto kit = r.find(kInternalKnnDistKey);
    if (kit != r.end()) {
      double dv = 0.0;
      if (gemini_search::TryParseAggDouble(kit->second, dv)) {
        out_r.has_knn_dist = true;
        out_r.knn_dist = dv;
      }
      r.erase(kit);
    }
    out_r.fields.reserve(r.size());
    for (auto& [k, v] : r) out_r.fields.emplace_back(k, std::move(v));
    out.push_back(std::move(out_r));
  }
}

void AppendDocumentRows(const IndexEntry& entry, const std::vector<std::string>& ids,
                        const gemini_search::RpcAggMapRequest* map, const ShardMigrationRawFilter* mig_raw,
                        std::vector<AggRow>& rows) {
  // An empty projection (COUNT only) is different from copying all fields.
  const auto projection = MapRequestProjection(map);
  const bool tag_mig = mig_raw && mig_raw->active;
  rows.reserve(ids.size());
  for (const auto& id : ids) {
    const auto* doc = entry.doc_store.Get(id);
    if (!doc) continue;
    auto& row = rows.emplace_back(projection ? CopyProjectedFields(*doc, *projection) : doc->FieldsCopy());
    if ((map && map->mode == 0) || (tag_mig && mig_raw->raw_mask.test(gemini_search::ComputeClusterHashSlot(id)))) {
      row[kInternalDocIdKey] = id;
    }
  }
}

bool CollectShardRows(const IndexEntry& entry, const gemini_search::RpcAggMapRequest& req, AggregateQuery& query,
                      const AggParams& params, const ShardMigrationRawFilter* mig_raw, std::vector<AggRow>& rows,
                      std::string& error) {
  if (query.parsed.has_knn) {
    if (const auto* e = DecodeKnnQuery(entry.spec, query.parsed, params, query.vector)) {
      error = e;
      return false;
    }
    auto hits = query.Nearest(entry, params, error);
    if (!error.empty()) return false;
    FilterAssignedSlots(hits, req.assigned_slots, [](const KnnResult& hit) -> std::string_view { return hit.doc_id; });
    const std::vector<std::string>* projection =
        (req.mode == 0 && req.raw_has_projection) ? &req.raw_projected_fields : nullptr;
    AppendKnnRows(entry, query.parsed, hits, req.mode == 0, projection, rows);
  } else {
    auto ids = query.Match(entry, params, error);
    if (!error.empty()) return false;
    FilterAssignedSlots(ids, req.assigned_slots, [](const std::string& id) -> std::string_view { return id; });
    AppendDocumentRows(entry, ids, &req, mig_raw, rows);
  }
  return true;
}

void FinalizeStreamingMigratingRows(const IndexEntry& entry, const gemini_search::RpcAggMapRequest& req,
                                    const ShardMigrationRawFilter& mig_raw, const std::vector<std::string>& mig_ids,
                                    gemini_search::RpcAggMapResponse& resp) {
  if (!mig_raw.active) return;
  resp.raw_slots = mig_raw.raw_slots;
  if (mig_ids.empty()) return;
  std::vector<AggRow> mig_rows;
  AppendDocumentRows(entry, mig_ids, &req, &mig_raw, mig_rows);
  PackAggRowsToRpcRawRows(mig_rows, resp.migrating_raw_rows);
}

StreamGroupStatus TryExecuteStreamingAggMap(const IndexEntry& entry, const gemini_search::RpcAggMapRequest& req,
                                            const AggregateQuery& query, const AggParams& params,
                                            const ShardMigrationRawFilter& mig_raw,
                                            gemini_search::RpcAggMapResponse& resp) {
  if (req.mode != 1 || !req.map_stages.empty() || query.parsed.has_knn) return StreamGroupStatus::kNotApplicable;
  const auto deadline = query.opts.deadline_ms;
  gemini_search::AggGroupLimits limits;
  limits.max_groups = static_cast<size_t>(req.max_groups);
  std::vector<std::string> mig_ids;

  auto status = TryStreamingNumericRangeDictPartialGroupBy(entry, query.parsed.root, req.groupby_stage,
                                                           req.assigned_slots, limits.max_groups, deadline, &mig_raw,
                                                           &mig_ids, resp.partial_groups, resp.error_msg);
  if (status != StreamGroupStatus::kNotApplicable) {
    resp.ok = (status == StreamGroupStatus::kOk);
    if (resp.ok) FinalizeStreamingMigratingRows(entry, req, mig_raw, mig_ids, resp);
    return status;
  }

  // Only invoke the match pass early when the reducers are eligible for streaming.
  for (const auto& red : req.groupby_stage.reducers) {
    if (!CanStreamNumeric(red.func) && red.func != ReduceFunc::kCountDistinct) {
      return StreamGroupStatus::kNotApplicable;
    }
  }
  auto ids = query.Match(entry, params, resp.error_msg);
  if (!resp.error_msg.empty()) return StreamGroupStatus::kError;
  FilterAssignedSlots(ids, req.assigned_slots, [](const std::string& id) -> std::string_view { return id; });
  status = TryStreamingPartialGroupBy(entry, ids, req.groupby_stage, limits, deadline, &mig_raw, &mig_ids,
                                      resp.partial_groups, resp.error_msg);
  resp.ok = (status == StreamGroupStatus::kOk);
  if (resp.ok) FinalizeStreamingMigratingRows(entry, req, mig_raw, mig_ids, resp);
  return status;
}

void EncodeRawAggregateRows(const gemini_search::RpcAggMapRequest& req, std::vector<AggRow>& rows,
                            gemini_search::RpcAggMapResponse& resp) {
  // Raw rows mode: optional pushed-down local SORTBY & top-K truncation (or explicit LIMIT ... 0)
  if (req.raw_zero_limit) {
    rows.clear();
  } else if (req.raw_has_sortby && !req.raw_sortby_keys.empty()) {
    long long max_r = (req.raw_shard_limit > 0) ? static_cast<long long>(req.raw_shard_limit) : -1;
    gemini_search::ApplyAggSortby(rows, req.raw_sortby_keys, max_r);
  } else if (req.raw_shard_limit > 0 && rows.size() > static_cast<size_t>(req.raw_shard_limit)) {
    rows.resize(static_cast<size_t>(req.raw_shard_limit));
  }
  PackAggRowsToRpcRawRows(rows, resp.raw_rows);
}

void SplitMigratingRowsForMode1(std::vector<AggRow>& rows, std::vector<AggRow>& mig_rows) {
  std::vector<AggRow> stable;
  stable.reserve(rows.size());
  for (auto& row : rows) {
    if (row.find(kInternalDocIdKey) != row.end()) {
      mig_rows.push_back(std::move(row));
    } else {
      stable.push_back(std::move(row));
    }
  }
  rows = std::move(stable);
}

}  // namespace

// ShardIndexRead pins the index and holds its read lock until the response
// owns all fields. A failed or moved shard must never report successful rows.
gemini_search::RpcAggMapResponse ExecuteLocalAggMap(const gemini_search::RpcAggMapRequest& req) {
  gemini_search::RpcAggMapResponse resp;
  resp.mode = req.mode;
  const ShardIndexRead read(req, resp, !req.force_raw_slots.empty());
  if (!read) return resp;
  const auto& entry = *read;

  AggParams params;
  params.reserve(req.params.size());
  for (const auto& [k, v] : req.params) params[k] = v;

  AggregateQuery query;
  query.opts.max_knn_k = GetMaxSearchResults();
  query.ConfigureLocked(entry, req.dialect, req.verbatim);
  query.opts.max_expansions = GetMaxExpansions();
  query.opts.min_stem_len = GetMinStemLen();
  if (req.remaining_timeout_ms > 0) query.opts.deadline_ms = SaturatingAddMs(NowMs(), req.remaining_timeout_ms);
  if (!query.Parse(req.query_str, params, resp.error_msg)) return resp;

  const ShardMigrationRawFilter mig_raw = BuildShardMigrationRawFilter(req);
  if (TryExecuteStreamingAggMap(entry, req, query, params, mig_raw, resp) != StreamGroupStatus::kNotApplicable) {
    return resp;
  }

  std::vector<AggRow> rows;
  if (!CollectShardRows(entry, req, query, params, &mig_raw, rows, resp.error_msg)) return resp;
  if (!gemini_search::ExecuteAggPipelineStages(rows, req.map_stages, query.opts.deadline_ms, resp.error_msg)) {
    return resp;
  }
  if (req.mode == 1) {
    if (mig_raw.active) {
      std::vector<AggRow> mig_rows;
      SplitMigratingRowsForMode1(rows, mig_rows);
      PackAggRowsToRpcRawRows(mig_rows, resp.migrating_raw_rows);
      resp.raw_slots = mig_raw.raw_slots;
    }
    resp.ok =
        gemini_search::BuildPartialGroups(rows, req.groupby_stage.groupby_fields, req.groupby_stage.reducers,
                                          static_cast<size_t>(req.max_groups), resp.partial_groups, resp.error_msg);
  } else {
    EncodeRawAggregateRows(req, rows, resp);
    resp.ok = true;
  }
  if (resp.ok && query.opts.deadline_ms > 0 && NowMs() >= query.opts.deadline_ms) {
    resp.ok = false;
    resp.error_msg = "ERR query timeout";
  }
  return resp;
}

namespace {

struct ParsedAggOptions {
  bool verbatim = false;
  std::vector<PipelineStage> stages;
  std::unordered_map<std::string, std::string> params;
  int dialect = 2;
  long long timeout_ms = GetQueryTimeoutMs(
      gemini_search::ClusterManager::Instance().IsClusterScatterEnabled());
  bool with_cursor = false;
  size_t cursor_count = 1000;
  int64_t cursor_max_idle_ms = 300000;
};

using gemini_search::CommandArguments;

std::optional<ReduceFunc> FindReducer(std::string_view name) {
  static constexpr std::pair<const char*, ReduceFunc> reducers[] = {
      {"COUNT", ReduceFunc::kCount},
      {"SUM", ReduceFunc::kSum},
      {"AVG", ReduceFunc::kAvg},
      {"MIN", ReduceFunc::kMin},
      {"MAX", ReduceFunc::kMax},
      {"COUNT_DISTINCT", ReduceFunc::kCountDistinct},
      {"STDDEV", ReduceFunc::kStddev},
      {"QUANTILE", ReduceFunc::kQuantile},
      {"TOLIST", ReduceFunc::kTolist},
      {"FIRST_VALUE", ReduceFunc::kFirstValue},
      {"RANDOM_SAMPLE", ReduceFunc::kRandomSample},
      {"COUNT_DISTINCTISH", ReduceFunc::kCountDistinctish},
  };
  for (const auto& [keyword, func] : reducers) {
    if (MatchArg(name, keyword)) return func;
  }
  return std::nullopt;
}

// The reader covers exactly nargs. Preserve the existing optional BY field,
// ignored trailing arguments and zero-argument reducers without reading AS.
const char* ParseReducerValues(CommandArguments values, ReduceOp& op) {
  if (op.func == ReduceFunc::kCount) return nullptr;
  if ((op.func == ReduceFunc::kQuantile || op.func == ReduceFunc::kRandomSample) && values.Remaining() != 2)
    return "ERR reducer requires a field and a numeric argument";
  if (!values.Has()) return nullptr;
  auto field = values.Next();
  if (!field.starts_with('@')) return "ERR REDUCE field must start with @";
  op.field = field.substr(1);

  if (op.func == ReduceFunc::kQuantile) {
    if (!values.Number(op.quantile_pct) || op.quantile_pct < 0 || op.quantile_pct > 1)
      return "ERR QUANTILE percentile must be in [0, 1]";
  } else if (op.func == ReduceFunc::kRandomSample) {
    long long count = 0;
    if (!values.Integer(count) || count <= 0 || count > 1000000)
      return "ERR RANDOM_SAMPLE count must be in [1, 1000000]";
    op.random_sample_count = static_cast<long>(count);
  } else if (op.func == ReduceFunc::kFirstValue && values.Take("BY") && values.Has()) {
    auto by = values.Next();
    if (by.starts_with('@')) op.first_value_by = by.substr(1);
    op.first_value_desc = values.Take("DESC");
  }
  return nullptr;
}

// Each handler consumes only the values belonging to its keyword. The
// resulting plan owns its strings, including binary parameters. Both callers
// discard the entire plan on the first error.
struct AggOptionParser {
  CommandArguments args;
  ParsedAggOptions& out;

  PipelineStage& AddStage(PipelineStageType type) {
    auto& stage = out.stages.emplace_back();
    stage.type = type;
    return stage;
  }

  const char* Fields(PipelineStage& stage) {
    const bool load = stage.type == PipelineStageType::kLoad;
    auto& fields = load ? stage.load_fields : stage.groupby_fields;
    if (!args.Has()) return load ? "ERR LOAD requires count or *" : "ERR GROUPBY requires count";
    if (load && args.Take("*")) return nullptr;
    long long count = 0;
    if (!args.Integer(count) || count < 0)
      return load ? "ERR LOAD count must be non-negative" : "ERR GROUPBY count must be non-negative";
    // Report an invalid field before a later missing field, even for very large counts.
    for (; count > 0; --count) {
      if (!args.Has()) return load ? "ERR not enough LOAD fields" : "ERR not enough GROUPBY fields";
      auto field = args.Next();
      if (!field.starts_with('@'))
        return load ? "ERR LOAD field must start with @" : "ERR GROUPBY field must start with @";
      fields.emplace_back(field.substr(1));
    }
    return nullptr;
  }

  const char* Alias(std::string& alias, const char* missing_as, const char* missing_name) {
    if (!args.Take("AS")) return missing_as;
    if (!args.Has()) return missing_name;
    alias = args.Next();
    return nullptr;
  }

  const char* Apply() {
    if (!args.Has()) return "ERR APPLY requires expression";
    auto& stage = AddStage(PipelineStageType::kApply);
    stage.apply_expr = args.Next();
    return Alias(stage.apply_alias, "ERR APPLY requires AS alias", "ERR APPLY AS requires alias name");
  }

  const char* Reduce(ReduceOp& op) {
    if (!args.Has()) return "ERR REDUCE requires function name";
    auto func = FindReducer(args.Next());
    if (!func) return "ERR unknown REDUCE function";
    op.func = *func;
    if (!args.Has()) return "ERR REDUCE requires nargs";
    long long count = 0;
    if (!args.Integer(count) || count < 0) return "ERR REDUCE nargs must be non-negative";
    auto values = args.TakeBlock(count);
    if (!values) return "ERR REDUCE nargs exceeds remaining arguments";
    if (const char* error = ParseReducerValues(*values, op)) return error;
    return Alias(op.alias, "ERR REDUCE requires AS alias", "ERR REDUCE AS requires alias name");
  }

  // The first REDUCE keyword was consumed by the caller. A group ends
  // at the next non-REDUCE keyword, including options that add no stage.
  const char* Reducers(PipelineStage& group) {
    do {
      if (const char* error = Reduce(group.reducers.emplace_back())) return error;
    } while (args.Take("REDUCE"));
    return nullptr;
  }

  const char* GroupBy() {
    auto& group = AddStage(PipelineStageType::kGroupby);
    if (const char* error = Fields(group)) return error;
    return args.Take("REDUCE") ? Reducers(group) : nullptr;
  }

  const char* SortBy() {
    if (!args.Has()) return "ERR SORTBY requires count";
    long long count = 0;
    if (!args.Integer(count) || count < 1) return "ERR SORTBY count invalid";
    auto keys = args.TakeBlock(count);
    if (!keys) return "ERR SORTBY count invalid";
    auto& stage = AddStage(PipelineStageType::kSortby);
    while (keys->Has()) {
      auto field = keys->Next();
      if (!field.starts_with('@')) return "ERR SORTBY field must start with @";
      const bool desc = keys->Take("DESC");
      if (!desc) keys->Take("ASC");
      stage.sortby_keys.emplace_back(field.substr(1), desc);
    }
    if (args.Has(2) && args.Take("MAX")) {
      if (!args.Integer(stage.sortby_max) || stage.sortby_max < 0)
        return "ERR SORTBY MAX must be a non-negative integer";
    }
    return nullptr;
  }

  template <typename T>
  const char* CursorSetting(T& setting, const char* missing, const char* invalid) {
    if (!args.Has()) return missing;
    long long value = 0;
    if (!args.Integer(value) || value <= 0) return invalid;
    setting = static_cast<T>(value);
    return nullptr;
  }

  const char* Option(std::string_view keyword) {
    if (MatchArg(keyword, "PARAMS")) {
      constexpr auto invalid = "ERR invalid PARAMS specification";
      return args.Params(out.params, invalid, invalid);
    }
    if (MatchArg(keyword, "DIALECT"))
      return args.BoundedInteger(out.dialect, 1, 4, "ERR option requires a value",
                                 "ERR DIALECT must be an integer in [1, 4]");
    if (MatchArg(keyword, "TIMEOUT")) return args.ReadTimeout(out.timeout_ms, "ERR option requires a value");
    if (MatchArg(keyword, "COUNT"))
      return CursorSetting(out.cursor_count, "ERR COUNT requires a value", "ERR COUNT must be a positive integer");
    if (MatchArg(keyword, "MAXIDLE"))
      return CursorSetting(out.cursor_max_idle_ms, "ERR MAXIDLE requires a value",
                           "ERR MAXIDLE must be a positive integer");
    if (MatchArg(keyword, "WITHCURSOR")) {
      out.with_cursor = true;
    } else if (MatchArg(keyword, "VERBATIM")) {
      out.verbatim = true;
    } else if (MatchArg(keyword, "SCORER")) {
      // SCORER consumes a name and ADDSCORES is a flag. Neither changes the pipeline.
      if (!args.Has()) return "ERR option requires a value";
      args.Next();
    } else if (!MatchArg(keyword, "ADDSCORES")) {
      return "ERR unknown AGGREGATE option";
    }
    return nullptr;
  }

  const char* Next() {
    auto keyword = args.Next();
    if (MatchArg(keyword, "LOAD")) return Fields(AddStage(PipelineStageType::kLoad));
    if (MatchArg(keyword, "APPLY")) return Apply();
    if (MatchArg(keyword, "FILTER")) {
      if (!args.Has()) return "ERR FILTER requires expression";
      AddStage(PipelineStageType::kFilter).filter_expr = args.Next();
      return nullptr;
    }
    if (MatchArg(keyword, "GROUPBY")) return GroupBy();
    // A standalone REDUCE starts an implicit global group.
    if (MatchArg(keyword, "REDUCE")) return Reducers(AddStage(PipelineStageType::kGroupby));
    if (MatchArg(keyword, "SORTBY")) return SortBy();
    if (MatchArg(keyword, "LIMIT")) {
      auto& stage = AddStage(PipelineStageType::kLimit);
      return args.ReadLimit(stage.limit_offset, stage.limit_count, "ERR LIMIT offset and count must be non-negative");
    }
    return Option(keyword);
  }
};

bool ParseAggPipelineAndOptions(ValkeyModuleString** argv, int start_arg, int argc, ParsedAggOptions& out,
                                std::string& err_out) {
  AggOptionParser parser{{argv, argc, start_arg}, out};
  while (parser.args.Has()) {
    if (const char* error = parser.Next()) {
      err_out = error;
      return false;
    }
  }
  return true;
}

static std::vector<std::string> BuildAggFieldOrder(
    const std::vector<PipelineStage>& stages) {
  std::vector<std::string> order;
  std::unordered_set<std::string> seen;
  auto Add = [&](const std::string& name) {
    if (!name.empty() && seen.insert(name).second) order.push_back(name);
  };
  for (const auto& st : stages) {
    if (st.type == PipelineStageType::kGroupby) {
      for (const auto& gf : st.groupby_fields) Add(gf);
      for (const auto& rd : st.reducers) Add(rd.alias);
    } else if (st.type == PipelineStageType::kApply) {
      Add(st.apply_alias);
    }
  }
  return order;
}

static std::vector<std::string> OrderAggRowKeys(
    const AggRow& row, const std::vector<std::string>& preferred_order) {
  std::vector<std::string> keys;
  keys.reserve(row.size());
  if (preferred_order.empty()) {
    for (const auto& [key, value] : row) keys.push_back(key);
    std::sort(keys.begin(), keys.end());
    return keys;
  }
  std::unordered_set<std::string> emitted;
  for (const auto& k : preferred_order) {
    if (row.find(k) != row.end() && emitted.insert(k).second) {
      keys.push_back(k);
    }
  }
  std::vector<std::string> rest;
  for (const auto& [k, v] : row) {
    (void)v;
    if (emitted.find(k) == emitted.end()) rest.push_back(k);
  }
  std::sort(rest.begin(), rest.end());
  keys.insert(keys.end(), rest.begin(), rest.end());
  return keys;
}

struct AggregateRequest {
  ParsedAggOptions options;
  AggregateQuery query;
};

bool PrepareAggregate(IndexEntry& entry, ValkeyModuleString** argv, int argc, const std::string& text,
                      AggregateRequest& request, std::string& error) {
  auto& options = request.options;
  options.dialect = GetDefaultDialect();
  if (!ParseAggPipelineAndOptions(argv, 3, argc, options, error)) return false;
  auto& query = request.query;
  query.opts.max_knn_k = GetMaxSearchResults();
  {
    std::shared_lock lock(entry.Mutex());
    query.ConfigureLocked(entry, options.dialect, options.verbatim);
  }
  if (options.timeout_ms > 0) query.opts.deadline_ms = SaturatingAddMs(NowMs(), options.timeout_ms);
  entry.RecordQueryUse(options.dialect);
  if (!query.Parse(text, options.params, error)) return false;
  if (query.parsed.has_knn) {
    std::shared_lock lock(entry.Mutex());
    if (const auto* e = DecodeKnnQuery(entry.spec, query.parsed, options.params, query.vector)) {
      error = e;
      return false;
    }
  }
  return true;
}

// The caller owns the index read guard (or runs on the main thread).
// A streamed GROUPBY consumes only stage zero. On error discard all rows.
std::string EvaluateAggregate(const IndexEntry& entry, const AggregateRequest& request, std::vector<AggRow>& rows) {
  auto& query = request.query;
  const auto& params = request.options.params;
  const auto deadline = query.opts.deadline_ms;
  std::span<const PipelineStage> stages(request.options.stages);
  std::string error;
  if (query.parsed.has_knn) {
    auto hits = query.Nearest(entry, params, error);
    if (!error.empty()) return error;
    AppendKnnRows(entry, query.parsed, hits, false, nullptr, rows);
  } else {
    const bool group = !stages.empty() && stages.front().type == PipelineStageType::kGroupby &&
                       (!stages.front().groupby_fields.empty() || !stages.front().reducers.empty());
    std::vector<gemini_search::PartialGroup> partial;
    StreamGroupStatus streamed = StreamGroupStatus::kNotApplicable;
    if (group) {
      streamed = TryStreamingNumericRangeDictPartialGroupBy(entry, query.parsed.root, stages.front(), {}, 0, deadline,
                                                            nullptr, nullptr, partial, error);
      if (streamed == StreamGroupStatus::kError) return error;
    }
    if (streamed == StreamGroupStatus::kNotApplicable) {
      auto ids = query.Match(entry, params, error);
      if (!error.empty()) return error;
      if (group) {
        streamed = TryStreamingPartialGroupBy(entry, ids, stages.front(), gemini_search::AggGroupLimits{}, deadline,
                                              nullptr, nullptr, partial, error);
        if (streamed == StreamGroupStatus::kError) return error;
      }
      if (streamed == StreamGroupStatus::kNotApplicable) AppendDocumentRows(entry, ids, nullptr, nullptr, rows);
    }
    if (streamed == StreamGroupStatus::kOk) {
      FinalizePartialGroupsToRows(partial, stages.front().reducers, rows);
      stages = stages.subspan(1);
    }
  }
  if (!gemini_search::ExecuteAggPipelineStages(rows, stages, deadline, error)) return error;
  if (deadline > 0 && NowMs() >= deadline) return "ERR query timeout";
  return {};
}

bool ShouldOffloadAggregate(const IndexEntry& entry, const ParsedAggOptions& options) {
  const size_t threshold = GetAsyncMinDocs();
  if (options.with_cursor || threshold == 0) return false;
  std::shared_lock lock(entry.Mutex());
  return entry.doc_store.Size() >= threshold;
}

struct AsyncAggContext {
  gemini_search::AggListFields list_fields;
  ValkeyModuleBlockedClient* bc = nullptr;
  std::mutex mu;
  bool cancelled = false;
  std::string error;
  std::vector<AggRow> rows;
  std::vector<std::string> preferred_order;
};

BlockedClientRegistry<AsyncAggContext> g_active_async_aggs;

void AsyncAggDisconnectCb(ValkeyModuleCtx* /*ctx*/, ValkeyModuleBlockedClient* bc) {
  g_active_async_aggs.OnDisconnect(bc);
}

int AsyncAggReplyCb(ValkeyModuleCtx* ctx, ValkeyModuleString**, int) {
  auto* holder = static_cast<std::shared_ptr<AsyncAggContext>*>(ValkeyModule_GetBlockedClientPrivateData(ctx));
  if (!holder || !*holder) return ValkeyModule_ReplyWithError(ctx, "ERR async aggregate internal error");
  auto& result = **holder;
  std::lock_guard lock(result.mu);
  if (!result.error.empty()) return ReplyQueryError(ctx, result.error.c_str());
  return ReplyAggregateRows(ctx, result.rows, result.list_fields, result.preferred_order);
}

int AsyncAggTimeoutCb(ValkeyModuleCtx* ctx, ValkeyModuleString**, int) {
  return ReplyQueryError(ctx, "ERR query timeout");
}

void AsyncAggFreeCb(ValkeyModuleCtx*, void* priv) {
  delete static_cast<std::shared_ptr<AsyncAggContext>*>(priv);
}

int SubmitAggregate(ValkeyModuleCtx* ctx, const std::string& name, const std::shared_ptr<IndexEntry>& entry,
                    AggregateRequest&& request, gemini_search::AggListFields lists) {
  auto result = std::make_shared<AsyncAggContext>();
  result->list_fields = std::move(lists);
  result->preferred_order = BuildAggFieldOrder(request.options.stages);
  // The worker owns the deadline. Only the registry winner can unblock.
  auto* bc = ValkeyModule_BlockClient(ctx, AsyncAggReplyCb, AsyncAggTimeoutCb, AsyncAggFreeCb, 0);
  if (!bc) return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for async aggregate");
  result->bc = bc;
  g_active_async_aggs.Register(bc, result);
  ValkeyModule_SetDisconnectCallback(bc, AsyncAggDisconnectCb);
  GetSearchExecutor().Submit([result, bc, name, entry, request = std::move(request)]() mutable {
    {
      std::lock_guard lock(result->mu);
      if (result->cancelled) return;
    }
    if (!IsCurrentIndex(name, entry)) {
      result->error = "ERR index changed during query";
    } else {
      std::shared_lock lock(entry->Mutex());
      result->error = EvaluateAggregate(*entry, request, result->rows);
    }
    {
      std::lock_guard lock(result->mu);
      if (result->cancelled) return;
      const auto deadline = request.query.opts.deadline_ms;
      if (result->error.empty() && deadline > 0 && NowMs() >= deadline) result->error = "ERR query timeout";
      result->bc = nullptr;
    }
    g_active_async_aggs.Unblock(result, bc);
  });
  return VALKEYMODULE_OK;
}

// Ordinary rows use pipeline order (or lexical order at the coordinator).
// Cursor batches already own sorted key/value pairs. Both share the envelope.
template <class Rows, class Fields>
int ReplyAggregatePage(ValkeyModuleCtx* ctx, const Rows& rows, const gemini_search::AggListFields& lists,
                       Fields fields) {
  const bool resp3 = IsResp3Client(ctx);
  const auto count = static_cast<long>(rows.size());
  if (resp3) {
    ValkeyModule_ReplyWithMap(ctx, 3);
    ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
    ValkeyModule_ReplyWithLongLong(ctx, count);
    ValkeyModule_ReplyWithSimpleString(ctx, "results");
    ValkeyModule_ReplyWithArray(ctx, count);
  } else {
    ValkeyModule_ReplyWithArray(ctx, 1 + count);
    ValkeyModule_ReplyWithLongLong(ctx, count);
  }
  for (const auto& row : rows) {
    if (resp3) {
      ValkeyModule_ReplyWithMap(ctx, 1);
      ValkeyModule_ReplyWithSimpleString(ctx, "extra_attributes");
      ValkeyModule_ReplyWithMap(ctx, static_cast<long>(row.size()));
    } else {
      ValkeyModule_ReplyWithArray(ctx, static_cast<long>(row.size()) * 2);
    }
    fields(row, [&](const std::string& key, const std::string& value) {
      ValkeyModule_ReplyWithStringBuffer(ctx, key.data(), key.size());
      ReplyAggFieldValue(ctx, value, lists.contains(key));
    });
  }
  if (resp3) {
    ValkeyModule_ReplyWithSimpleString(ctx, "warning");
    ValkeyModule_ReplyWithArray(ctx, 0);
  }
  return VALKEYMODULE_OK;
}

// Recheck ownership after scatter and hold the table lock until insertion.
// Do not take the cursor lock across the subsequent first-page read.
const char* RegisterAggregateCursor(const AggCursorOptions& opts, const std::vector<AggRow>& rows,
                                    gemini_search::AggListFields lists, uint64_t& id) {
  const int64_t now = NowMs();
  std::shared_lock table_lock(GetIndicesMutex());
  auto owner = GetIndices().find(opts.index_name);
  if (owner == GetIndices().end() || owner->second != opts.owner) return "ERR index changed during aggregation";
  std::lock_guard cursor_lock(GetCursorsMutex());
  PurgeExpiredCursorsLocked(now);
  size_t count = 0;
  for (const auto& [key, cursor] : GetCursors()) {
    if (cursor.index_name == opts.index_name) ++count;
  }
  if (count >= kMaxCursorsPerIndex) return "ERR too many active cursors";
  id = NextCursorId();
  if (opts.cluster) id = gemini_search::MakeClusterCursorId(gemini_search::ClusterManager::Instance().MyNodeId(), id);
  AggCursor cursor;
  cursor.index_name = opts.index_name;
  cursor.list_fields = std::move(lists);
  cursor.batch_size = opts.count;
  cursor.last_access_ms = now;
  cursor.max_idle_ms = opts.max_idle_ms;
  cursor.rows.reserve(rows.size());
  for (const auto& row : rows) {
    auto& stored = cursor.rows.emplace_back();
    stored.reserve(row.size());
    for (const auto& [key, value] : row) {
      stored.emplace(gemini_search::ToRmString(key), gemini_search::ToRmString(value));
    }
  }
  GetCursors()[id] = std::move(cursor);
  return nullptr;
}

}  // namespace

int ReplyAggregateRows(ValkeyModuleCtx* ctx, const std::vector<AggRow>& rows, const gemini_search::AggListFields& lists,
                       const std::vector<std::string>& order) {
  return ReplyAggregatePage(ctx, rows, lists, [&](const auto& row, auto emit) {
    for (const auto& key : OrderAggRowKeys(row, order)) emit(key, row.at(key));
  });
}

int ReplyAggregateCursor(ValkeyModuleCtx* ctx, const AggCursorOptions& opts, const std::vector<AggRow>& rows,
                         gemini_search::AggListFields lists) {
  if (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_OOM) {
    return ValkeyModule_ReplyWithError(ctx, "OOM command not allowed when used memory > 'maxmemory'.");
  }
  gemini_search::RpcCursorRequest read;
  read.op = gemini_search::kRpcCursorOpRead;
  read.index_name = opts.index_name;
  if (const auto* error = RegisterAggregateCursor(opts, rows, std::move(lists), read.cursor_id)) {
    return ValkeyModule_ReplyWithError(ctx, error);
  }
  auto page = ExecuteLocalCursorOp(read);
  ValkeyModule_ReplyWithArray(ctx, 2);
  ReplyAggregatePage(ctx, page.rows, page.list_fields, [](const auto& row, auto emit) {
    for (const auto& [key, value] : row) emit(key, value);
  });
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(page.next_cursor_id));
}

bool ParseAggArgsForProfile(
    ValkeyModuleString** argv, int start_arg, int argc,
    std::vector<gemini_search::PipelineStage>& stages_out,
    std::unordered_map<std::string, std::string>& params_out,
    int& dialect_inout, long long& timeout_ms_out, bool& verbatim, std::string& error_out) {
  ParsedAggOptions opts;
  opts.dialect = dialect_inout;
  if (!ParseAggPipelineAndOptions(argv, start_arg, argc, opts, error_out)) {
    return false;
  }
  stages_out = std::move(opts.stages);
  params_out = std::move(opts.params);
  dialect_inout = opts.dialect;
  timeout_ms_out = opts.timeout_ms;
  verbatim = opts.verbatim;
  return true;
}

void PrepareClusterAggregate(gemini_search::ClusterAggPlanBase& plan, const std::string& name, const std::string& query,
                             const std::vector<PipelineStage>& stages, const ParsedQuery& parsed,
                             const AggParams& params, const QueryOptions& opts, int64_t timeout_ms) {
  auto split = gemini_search::SplitAggPipeline(stages, parsed.has_knn);
  plan.list_fields = gemini_search::ListOutputFields(stages);
  plan.is_knn = parsed.has_knn;
  plan.knn_k = parsed.knn_k;
  plan.timeout_ms = timeout_ms;
  plan.reduce_stages = std::move(split.reduce_stages);
  auto& map = plan.map_req;
  map.index_name = name;
  map.query_str = query;
  map.params.reserve(params.size());
  for (const auto& [k, v] : params) map.params.emplace_back(k, v);
  map.dialect = opts.dialect;
  map.verbatim = opts.nostopwords;
  map.remaining_timeout_ms = timeout_ms;
  map.mode = (split.mode == gemini_search::ClusterAggPlanSplit::Mode::kMapReduceGroupby) ? 1 : 0;
  map.map_stages = std::move(split.map_stages);
  map.groupby_stage = std::move(split.groupby_stage);
  map.max_groups = static_cast<uint64_t>(GetClusterAggMaxGroups());
  map.raw_shard_limit = static_cast<uint64_t>(split.raw_shard_limit);
  map.raw_zero_limit = split.raw_zero_limit;
  map.raw_has_sortby = split.raw_has_sortby;
  map.raw_sortby_keys = std::move(split.raw_sortby_keys);
  map.raw_has_projection = split.raw_has_projection;
  map.raw_projected_fields = std::move(split.raw_projected_fields);
}

int FtAggregateCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);
  const auto name = ResolveAlias(std::string(ArgView(argv[1])));
  auto entry = GetIndexEntryShared(name);
  if (!entry) return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
  TouchIndex(*entry);

  AggregateRequest request;
  std::string error;
  const std::string text{ArgView(argv[2])};
  if (!PrepareAggregate(*entry, argv, argc, text, request, error)) {
    return ValkeyModule_ReplyWithError(ctx, error.c_str());
  }
  const auto& options = request.options;
  if (gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    gemini_search::ClusterAggPlan plan;
    PrepareClusterAggregate(plan, name, text, options.stages, request.query.parsed, options.params, request.query.opts,
                            options.timeout_ms);
    plan.with_cursor = options.with_cursor;
    plan.cursor_owner = entry;
    plan.cursor_count = options.cursor_count;
    plan.cursor_max_idle_ms = options.cursor_max_idle_ms;
    return gemini_search::ExecuteClusterAggregate(ctx, std::move(plan));
  }

  auto lists = gemini_search::ListOutputFields(options.stages);
  if (ShouldOffloadAggregate(*entry, options)) {
    return SubmitAggregate(ctx, name, entry, std::move(request), std::move(lists));
  }

  std::vector<AggRow> rows;
  error = EvaluateAggregate(*entry, request, rows);
  if (!error.empty()) return ReplyQueryError(ctx, error.c_str());
  if (options.with_cursor) {
    AggCursorOptions cursor{name, entry, options.cursor_count, options.cursor_max_idle_ms, false};
    return ReplyAggregateCursor(ctx, cursor, rows, std::move(lists));
  }
  return ReplyAggregateRows(ctx, rows, lists, BuildAggFieldOrder(options.stages));
}
