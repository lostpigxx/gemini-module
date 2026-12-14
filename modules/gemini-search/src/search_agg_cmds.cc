#include "cluster_agg_reduce.h"
#include "cluster_coordinator.h"
#include "cluster_topology.h"
#include "search_internal.h"
#include "expr_engine.h"
#include "query_parser.h"

#include <algorithm>
#include <cmath>
#include <charconv>
#include <cstdlib>
#include <cstring>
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

bool ParseAggLong(RedisModuleString* arg, long long& out) {
  return RedisModule_StringToLongLong(arg, &out) == REDISMODULE_OK;
}

bool ParseAggU64(RedisModuleString* arg, uint64_t& out) {
  auto s = ArgView(arg);
  if (s.empty()) return false;
  auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
  return ec == std::errc{} && end == s.data() + s.size();
}

bool ParseAggDouble(RedisModuleString* arg, double& out) {
  return RedisModule_StringToDouble(arg, &out) == REDISMODULE_OK && std::isfinite(out);
}

constexpr const char* kInternalDocIdKey = "\x01__doc_id";
constexpr const char* kInternalKnnDistKey = "\x01__knn_dist";

// Phase 78: Zero-copy streaming GROUPBY fast path for COUNT/SUM/AVG/MIN/MAX/COUNT_DISTINCT.
// Avoids N x Document::FieldsCopy() by reading SortableColumn / Document::fields directly.
bool TryStreamingGroupBy(const IndexEntry& entry,
                         const std::vector<std::string>& result_ids,
                         const PipelineStage& gstage,
                         int64_t deadline_ms,
                         std::vector<AggRow>& out_rows) {
  for (const auto& red : gstage.reducers) {
    if (red.func != ReduceFunc::kCount && red.func != ReduceFunc::kSum &&
        red.func != ReduceFunc::kAvg && red.func != ReduceFunc::kMin &&
        red.func != ReduceFunc::kMax && red.func != ReduceFunc::kCountDistinct) {
      return false;
    }
  }
  const size_t n_gb = gstage.groupby_fields.size();
  const size_t n_red = gstage.reducers.size();
  std::vector<const SortableColumn*> gb_sort(n_gb, nullptr);
  std::vector<bool> gb_is_num(n_gb, false);
  for (size_t i = 0; i < n_gb; i++) {
    gb_sort[i] = entry.sort_indices.Get(gstage.groupby_fields[i]);
    if (const auto* fspec = entry.spec.FindField(gstage.groupby_fields[i])) {
      gb_is_num[i] = (fspec->type == FieldType::kNumeric);
    }
  }
  std::vector<const SortableColumn*> red_sort(n_red, nullptr);
  for (size_t i = 0; i < n_red; i++) {
    if (!gstage.reducers[i].field.empty()) {
      red_sort[i] = entry.sort_indices.Get(gstage.reducers[i].field);
    }
  }

  struct RedAcc {
    uint64_t count = 0;
    double sum = 0.0;
    double min_v = std::numeric_limits<double>::infinity();
    double max_v = -std::numeric_limits<double>::infinity();
    bool has_val = false;
    std::unordered_set<std::string> distinct;
  };
  struct GroupEntry {
    std::vector<std::string> key_vals;
    std::vector<RedAcc> accs;
  };

  std::unordered_map<std::string, size_t> group_map;
  std::vector<GroupEntry> groups;
  std::string key_buf;
  std::vector<std::string> cur_keys(n_gb);

  auto fmt_double = [](double v) -> std::string {
    if (std::isnan(v) || std::isinf(v) || v == 0.0) return "0";
    double ip = 0.0;
    if (std::modf(v, &ip) == 0.0 && std::fabs(v) < 1e15) {
      return std::to_string(static_cast<long long>(v));
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.12g", v);
    return std::string(buf);
  };

  for (size_t di = 0; di < result_ids.size(); di++) {
    if ((di & 1023) == 0 && deadline_ms > 0 && NowMs() >= deadline_ms) {
      return false;
    }
    const std::string& doc_id = result_ids[di];
    const Document* doc = nullptr;
    auto get_doc = [&]() -> const Document* {
      if (!doc) doc = entry.doc_store.Get(doc_id);
      return doc;
    };

    key_buf.clear();
    for (size_t i = 0; i < n_gb; i++) {
      if (i > 0) key_buf.push_back('\x1F');
      std::string val;
      if (gb_sort[i] && !gb_is_num[i]) {
        const auto& smap = gb_sort[i]->StringDictMap();
        auto it = smap.find(doc_id);
        if (it != smap.end()) val = gb_sort[i]->DictValue(it->second);
      } else {
        if (const Document* d = get_doc()) {
          auto fit = d->fields.find(gstage.groupby_fields[i]);
          if (fit != d->fields.end()) val = gemini_search::ToStdString(fit->second);
        }
      }
      cur_keys[i] = val;
      key_buf.append(val);
    }

    auto git = group_map.find(key_buf);
    size_t gidx = 0;
    if (git == group_map.end()) {
      gidx = groups.size();
      group_map.emplace(key_buf, gidx);
      GroupEntry ge;
      ge.key_vals = cur_keys;
      ge.accs.resize(n_red);
      groups.push_back(std::move(ge));
    } else {
      gidx = git->second;
    }

    auto& accs = groups[gidx].accs;
    for (size_t i = 0; i < n_red; i++) {
      const auto& red = gstage.reducers[i];
      auto& acc = accs[i];
      if (red.func == ReduceFunc::kCount) {
        acc.count++;
        continue;
      }
      if (red.func == ReduceFunc::kCountDistinct) {
        std::string sv;
        if (red_sort[i] && red_sort[i]->HasStrings()) {
          const auto& smap = red_sort[i]->StringDictMap();
          auto it = smap.find(doc_id);
          if (it != smap.end()) sv = red_sort[i]->DictValue(it->second);
        } else if (const Document* d = get_doc()) {
          auto fit = d->fields.find(red.field);
          if (fit != d->fields.end()) sv = gemini_search::ToStdString(fit->second);
        }
        if (!sv.empty()) acc.distinct.insert(std::move(sv));
        continue;
      }
      double dv = 0.0;
      bool has_num = false;
      if (red_sort[i] && !red_sort[i]->NumericMap().empty()) {
        auto it = red_sort[i]->NumericMap().find(doc_id);
        if (it != red_sort[i]->NumericMap().end()) {
          dv = it->second;
          has_num = true;
        }
      } else if (const Document* d = get_doc()) {
        auto fit = d->fields.find(red.field);
        if (fit != d->fields.end()) {
          char* ep = nullptr;
          dv = std::strtod(fit->second.c_str(), &ep);
          has_num = (ep != fit->second.c_str() && *ep == '\0' && std::isfinite(dv));
        }
      }
      if (has_num) {
        acc.count++;
        acc.sum += dv;
        if (!acc.has_val || dv < acc.min_v) acc.min_v = dv;
        if (!acc.has_val || dv > acc.max_v) acc.max_v = dv;
        acc.has_val = true;
      }
    }
  }

  out_rows.clear();
  out_rows.reserve(groups.size());
  for (const auto& ge : groups) {
    AggRow row;
    row.reserve(n_gb + n_red);
    for (size_t i = 0; i < n_gb; i++) {
      row[gstage.groupby_fields[i]] = ge.key_vals[i];
    }
    for (size_t i = 0; i < n_red; i++) {
      const auto& red = gstage.reducers[i];
      const auto& acc = ge.accs[i];
      std::string alias = red.alias.empty() ? red.field : red.alias;
      switch (red.func) {
        case ReduceFunc::kCount:
          row[alias] = std::to_string(acc.count);
          break;
        case ReduceFunc::kSum:
          row[alias] = acc.has_val ? fmt_double(acc.sum) : "0";
          break;
        case ReduceFunc::kAvg:
          row[alias] = (acc.count > 0) ? fmt_double(acc.sum / static_cast<double>(acc.count)) : "0";
          break;
        case ReduceFunc::kMin:
          row[alias] = acc.has_val ? fmt_double(acc.min_v) : "0";
          break;
        case ReduceFunc::kMax:
          row[alias] = acc.has_val ? fmt_double(acc.max_v) : "0";
          break;
        case ReduceFunc::kCountDistinct:
          row[alias] = std::to_string(acc.distinct.size());
          break;
        default:
          break;
      }
    }
    out_rows.push_back(std::move(row));
  }
  return true;
}

// Direct dictionary-ID array GROUPBY for single-field SORTABLE string GROUPBY over a
// single-valued NUMERIC range filter (skips full EvaluateQuery string materialization/sorting
// and replaces per-doc group_map string hashing with O(1) array indexing buckets[dict_id]).
bool TryStreamingNumericRangeDictGroupBy(const IndexEntry& entry,
                                         const QueryNode& root,
                                         const PipelineStage& gstage,
                                         int64_t deadline_ms,
                                         std::vector<AggRow>& out_rows,
                                         bool* out_timed_out = nullptr) {
  if (out_timed_out) *out_timed_out = false;
  if (root.type != QueryNode::Type::kNumericRange) return false;
  if (entry.doc_store.HasExpiringDocs()) return false;
  if (gstage.groupby_fields.size() != 1) return false;

  const auto* nf = entry.spec.FindField(root.field_name);
  if (!nf || nf->type != FieldType::kNumeric) return false;
  const auto* nidx = entry.numeric_indices.Get(root.field_name);
  if (!nidx || !nidx->HasSingleValuePerDoc()) return false;

  const std::string& gb_field = gstage.groupby_fields[0];
  const auto* gf = entry.spec.FindField(gb_field);
  if (gf && gf->type == FieldType::kNumeric) return false;
  const auto* gb_sort = entry.sort_indices.Get(gb_field);
  if (!gb_sort || !gb_sort->HasStrings() || gb_sort->DictSize() > 65536) return false;

  const size_t n_red = gstage.reducers.size();
  std::vector<const SortableColumn*> red_sort(n_red, nullptr);
  std::vector<bool> red_is_filter_field(n_red, false);
  for (size_t i = 0; i < n_red; i++) {
    const auto& red = gstage.reducers[i];
    if (red.func != ReduceFunc::kCount && red.func != ReduceFunc::kSum &&
        red.func != ReduceFunc::kAvg && red.func != ReduceFunc::kMin &&
        red.func != ReduceFunc::kMax) {
      return false;
    }
    if (red.func != ReduceFunc::kCount) {
      if (red.field == root.field_name) {
        red_is_filter_field[i] = true;
      } else {
        red_sort[i] = entry.sort_indices.Get(red.field);
        if (!red_sort[i] || red_sort[i]->NumericMap().empty()) return false;
      }
    }
  }

  const size_t dict_sz = gb_sort->DictSize();
  const uint32_t empty_id = gb_sort->FindDictId("");
  const size_t missing_slot =
      (empty_id != SortableColumn::kMissingDictId) ? static_cast<size_t>(empty_id) : dict_sz;
  struct CompactAcc {
    uint64_t count = 0;
    double sum = 0.0;
    double min_v = std::numeric_limits<double>::infinity();
    double max_v = -std::numeric_limits<double>::infinity();
    bool has_val = false;
  };
  std::vector<uint8_t> slot_seen(dict_sz + 1, 0);
  std::vector<CompactAcc> buckets((dict_sz + 1) * std::max<size_t>(n_red, 1));
  const auto& dict_map = gb_sort->StringDictMap();

  size_t visited = 0;
  bool timed_out = false;
  nidx->ForEachDocInRange(
      root.range_min, root.min_exclusive, root.range_max, root.max_exclusive,
      [&](const std::string& doc_id, double range_val) -> bool {
        if ((++visited & 1023U) == 0U && deadline_ms > 0 && NowMs() >= deadline_ms) {
          timed_out = true;
          return false;
        }
        auto it = dict_map.find(doc_id);
        size_t slot = (it != dict_map.end()) ? static_cast<size_t>(it->second) : missing_slot;
        slot_seen[slot] = 1;
        CompactAcc* row_acc = buckets.data() + slot * n_red;
        for (size_t i = 0; i < n_red; i++) {
          const auto& red = gstage.reducers[i];
          auto& acc = row_acc[i];
          if (red.func == ReduceFunc::kCount) {
            acc.count++;
            continue;
          }
          double dv = 0.0;
          bool has_num = false;
          if (red_is_filter_field[i]) {
            dv = range_val;
            has_num = true;
          } else {
            const auto& nmap = red_sort[i]->NumericMap();
            auto nit = nmap.find(doc_id);
            if (nit != nmap.end()) {
              dv = nit->second;
              has_num = true;
            }
          }
          if (has_num) {
            acc.count++;
            acc.sum += dv;
            if (!acc.has_val || dv < acc.min_v) acc.min_v = dv;
            if (!acc.has_val || dv > acc.max_v) acc.max_v = dv;
            acc.has_val = true;
          }
        }
        return true;
      });

  if (timed_out) {
    if (out_timed_out) *out_timed_out = true;
    return false;
  }

  auto fmt_double = [](double v) -> std::string {
    if (std::isnan(v) || std::isinf(v) || v == 0.0) return "0";
    double ip = 0.0;
    if (std::modf(v, &ip) == 0.0 && std::fabs(v) < 1e15) {
      return std::to_string(static_cast<long long>(v));
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.12g", v);
    return std::string(buf);
  };

  out_rows.clear();
  for (size_t slot = 0; slot <= dict_sz; slot++) {
    if (!slot_seen[slot]) continue;
    AggRow row;
    row.reserve(1 + n_red);
    row[gb_field] = (slot < dict_sz) ? gb_sort->DictValue(static_cast<uint32_t>(slot)) : "";
    const CompactAcc* row_acc = buckets.data() + slot * n_red;
    for (size_t i = 0; i < n_red; i++) {
      const auto& red = gstage.reducers[i];
      const auto& acc = row_acc[i];
      std::string alias = red.alias.empty() ? red.field : red.alias;
      switch (red.func) {
        case ReduceFunc::kCount:
          row[alias] = std::to_string(acc.count);
          break;
        case ReduceFunc::kSum:
          row[alias] = acc.has_val ? fmt_double(acc.sum) : "0";
          break;
        case ReduceFunc::kAvg:
          row[alias] = (acc.count > 0) ? fmt_double(acc.sum / static_cast<double>(acc.count)) : "0";
          break;
        case ReduceFunc::kMin:
          row[alias] = acc.has_val ? fmt_double(acc.min_v) : "0";
          break;
        case ReduceFunc::kMax:
          row[alias] = acc.has_val ? fmt_double(acc.max_v) : "0";
          break;
        default:
          break;
      }
    }
    out_rows.push_back(std::move(row));
  }
  return true;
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

static void ReplyAggFieldValue(RedisModuleCtx* ctx, const std::string& val) {
  if (!val.empty() && val[0] == '\x1E') {
    if (val.size() == 1) {
      RedisModule_ReplyWithArray(ctx, 0);
      return;
    }
    std::vector<std::string_view> elems;
    size_t start = 1;
    while (start <= val.size()) {
      size_t sep = val.find('\x1F', start);
      if (sep == std::string::npos) {
        elems.emplace_back(val.data() + start, val.size() - start);
        break;
      }
      elems.emplace_back(val.data() + start, sep - start);
      start = sep + 1;
    }
    RedisModule_ReplyWithArray(ctx, static_cast<long>(elems.size()));
    for (auto sv : elems) {
      RedisModule_ReplyWithStringBuffer(ctx, sv.data(), sv.size());
    }
    return;
  }
  RedisModule_ReplyWithStringBuffer(ctx, val.data(), val.size());
}

void ReplyCursorBatch(RedisModuleCtx* ctx, uint64_t cursor_id,
                             AggCursor& cursor) {
  size_t end = std::min(cursor.pos + cursor.batch_size, cursor.rows.size());
  size_t count = end - cursor.pos;

  // Reply: [[count, row0, ...], cursor_id]
  RedisModule_ReplyWithArray(ctx, 2);

  RedisModule_ReplyWithArray(ctx, 1 + static_cast<long>(count));
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(count));
  for (size_t ri = cursor.pos; ri < end; ri++) {
    auto& row = cursor.rows[ri];
    std::vector<std::string> keys;
    keys.reserve(row.size());
    for (auto& [k, v] : row) keys.push_back(gemini_search::ToStdString(k));
    std::sort(keys.begin(), keys.end());
    RedisModule_ReplyWithArray(ctx, static_cast<long>(keys.size()) * 2);
    for (auto& k : keys) {
      RedisModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
      auto fit = row.find(k);
      ReplyAggFieldValue(ctx, fit != row.end() ? gemini_search::ToStdString(fit->second) : "");
    }
  }

  cursor.pos = end;
  if (cursor.pos >= cursor.rows.size()) {
    GetCursors().erase(cursor_id);
    RedisModule_ReplyWithLongLong(ctx, 0);
  } else {
    RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(cursor_id));
  }
}

// FT.CURSOR READ <index> <cursor_id> [COUNT <n>]
// FT.CURSOR DEL <index> <cursor_id>
int FtCursorCommand(RedisModuleCtx* ctx, RedisModuleString** argv,
                           int argc) {
  if (argc < 4) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  auto sub = ArgView(argv[1]);
  bool is_read = MatchArg(sub, "READ");
  bool is_del = MatchArg(sub, "DEL");
  if (!is_read && !is_del) {
    return RedisModule_ReplyWithError(ctx, "ERR unknown CURSOR subcommand, expected READ or DEL");
  }

  uint64_t cid = 0;
  if (!ParseAggU64(argv[3], cid)) {
    return RedisModule_ReplyWithError(ctx, "ERR invalid cursor id");
  }

  gemini_search::RpcCursorRequest req;
  req.op = is_read ? gemini_search::kRpcCursorOpRead : gemini_search::kRpcCursorOpDel;
  req.index_name = ResolveAlias(std::string(ArgView(argv[2])));
  req.cursor_id = cid;
  if (is_read && argc >= 6 && MatchArg(ArgView(argv[4]), "COUNT")) {
    long long cnt = 0;
    if (!ParseAggLong(argv[5], cnt) || cnt <= 0) {
      return RedisModule_ReplyWithError(ctx, "ERR COUNT must be a positive integer");
    }
    req.has_count = true;
    req.count = static_cast<uint64_t>(cnt);
  }

  // First try local cursor map (handles standalone and same-node cluster cursors)
  auto local_resp = ExecuteLocalCursorOp(req);
  if (local_resp.ok) {
    if (is_del) {
      return RedisModule_ReplyWithSimpleString(ctx, "OK");
    }
    RedisModule_ReplyWithArray(ctx, 2);
    RedisModule_ReplyWithArray(ctx, 1 + static_cast<long>(local_resp.rows.size()));
    RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(local_resp.rows.size()));
    for (const auto& row : local_resp.rows) {
      RedisModule_ReplyWithArray(ctx, static_cast<long>(row.size()) * 2);
      for (const auto& [k, v] : row) {
        RedisModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
        ReplyAggFieldValue(ctx, v);
      }
    }
    RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(local_resp.next_cursor_id));
    return REDISMODULE_OK;
  }

  // Phase 70: If not found locally in cluster mode, forward to Coordinator owner encoded in cursor_id
  if (gemini_search::ClusterManager::Instance().IsClusterScatterEnabled() &&
      gemini_search::ExtractCursorNodeTag(cid) != 0) {
    return gemini_search::ExecuteClusterCursor(ctx, std::move(req));
  }

  return RedisModule_ReplyWithError(ctx, local_resp.error_msg.c_str());
}

// =============================================================
// FT.AGGREGATE pipeline (delegates to cluster_agg_reduce.cc)
// =============================================================

static bool ExecuteAggPipeline(std::vector<AggRow>& rows,
                               const std::vector<PipelineStage>& stages,
                               int64_t deadline_ms, std::string& error_out) {
  return gemini_search::ExecuteAggPipelineStages(rows, stages, deadline_ms, error_out);
}

// Phase 70: Lock-only shard Map execution for distributed FT.AGGREGATE (zero Redis GIL!)
gemini_search::RpcAggMapResponse ExecuteLocalAggMap(
    const gemini_search::RpcAggMapRequest& req) {
  gemini_search::RpcAggMapResponse resp;
  resp.mode = req.mode;

  auto entry_ptr = GetIndexEntryShared(req.index_name);
  if (!entry_ptr) {
    resp.ok = false;
    resp.error_msg = "ERR index not found";
    return resp;
  }

  const auto& entry = *entry_ptr;
  TouchIndex(entry);
  std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());

  std::unordered_map<std::string, std::string> params;
  params.reserve(req.params.size());
  for (const auto& [k, v] : req.params) params[k] = v;

  QueryOptions qopts;
  qopts.max_knn_k = GetMaxSearchResults();
  qopts.language = entry.spec.language;
  qopts.dialect = req.dialect;
  qopts.max_expansions = GetMaxExpansions();
  qopts.min_stem_len = GetMinStemLen();

  std::unordered_set<std::string> custom_dict_copy;
  if (!entry.spec.custom_dict.empty()) {
    std::shared_lock<std::shared_mutex> dlk(GetTermDictsMutex());
    auto dit = GetTermDicts().find(entry.spec.custom_dict);
    if (dit != GetTermDicts().end()) {
      custom_dict_copy = dit->second.Terms();
      qopts.custom_dict = &custom_dict_copy;
    }
  }
  int64_t deadline_ms = 0;
  if (req.remaining_timeout_ms > 0) {
    deadline_ms = SaturatingAddMs(NowMs(), req.remaining_timeout_ms);
    qopts.deadline_ms = deadline_ms;
  }

  qopts.params = &params;
  ParsedQuery parsed;
  std::string parse_err;
  if (!ParseQuery(req.query_str, parsed, parse_err, qopts)) {
    resp.ok = false;
    resp.error_msg = std::move(parse_err);
    return resp;
  }
  qopts.params = nullptr;

  std::vector<std::string> result_ids;
  std::unordered_map<std::string, double> knn_dists;
  std::string knn_score_field =
      parsed.knn_score_alias.empty() ? "__vec_score" : parsed.knn_score_alias;

  if (parsed.has_knn) {
    const auto* fspec = entry.spec.FindField(parsed.knn_field);
    if (!fspec || fspec->type != FieldType::kVector) {
      resp.ok = false;
      resp.error_msg = "ERR KNN field is not a VECTOR field";
      return resp;
    }
    auto pit = params.find(parsed.knn_param_name);
    if (pit == params.end()) {
      resp.ok = false;
      resp.error_msg = "ERR KNN param not found in PARAMS";
      return resp;
    }
    std::vector<float> qvec;
    if (!DecodeVectorBlob(pit->second, fspec->vector_params.dim, fspec->vector_params.data_type,
                          qvec)) {
      resp.ok = false;
      resp.error_msg = "ERR query vector dimension mismatch";
      return resp;
    }
    if (const auto* vidx = entry.vector_indices.Get(parsed.knn_field)) {
      std::vector<KnnResult> knn_hits;
      if (parsed.root.type != QueryNode::Type::kMatchAll) {
        std::string ferr;
        auto cands = EvaluateQuery(parsed.root, entry.spec, entry.doc_store, entry.tag_indices,
                                   entry.numeric_indices, entry.text_indices, entry.geo_indices,
                                   ferr, qopts, &entry.geoshape_indices, &params,
                                   &entry.vector_indices, &entry.synonyms);
        if (!ferr.empty()) {
          resp.ok = false;
          resp.error_msg = std::move(ferr);
          return resp;
        }
        knn_hits = vidx->KnnQueryFiltered(qvec.data(), parsed.knn_k, cands, parsed.knn_ef_runtime,
                                          parsed.knn_oversample);
      } else {
        knn_hits = KnnQueryUnfilteredLive(*vidx, entry.doc_store, qvec.data(), parsed.knn_k,
                                          parsed.knn_ef_runtime, parsed.knn_oversample);
      }
      result_ids.reserve(knn_hits.size());
      for (const auto& h : knn_hits) {
        result_ids.push_back(h.doc_id);
        knn_dists[h.doc_id] = static_cast<double>(h.score);
      }
    }
  } else {
    std::string eval_err;
    result_ids = EvaluateQuery(parsed.root, entry.spec, entry.doc_store, entry.tag_indices,
                               entry.numeric_indices, entry.text_indices, entry.geo_indices,
                               eval_err, qopts, &entry.geoshape_indices, &params,
                               &entry.vector_indices, &entry.synonyms);
    if (!eval_err.empty()) {
      resp.ok = false;
      resp.error_msg = std::move(eval_err);
      return resp;
    }
  }

  // Phase 78: Project only fields needed by map_stages + groupby_stage when mode == 1
  // and map_stages is empty, avoiding full Document::FieldsCopy() of large TEXT fields.
  std::vector<std::string> proj_fields;
  bool use_projection = (req.mode == 1 && req.map_stages.empty() && !parsed.has_knn);
  if (use_projection) {
    std::unordered_set<std::string> seen;
    for (const auto& gf : req.groupby_stage.groupby_fields) {
      if (seen.insert(gf).second) proj_fields.push_back(gf);
    }
    for (const auto& red : req.groupby_stage.reducers) {
      if (!red.field.empty() && seen.insert(red.field).second) proj_fields.push_back(red.field);
      if (!red.first_value_by.empty() && seen.insert(red.first_value_by).second) {
        proj_fields.push_back(red.first_value_by);
      }
    }
  }

  std::vector<AggRow> rows;
  rows.reserve(result_ids.size());
  for (const auto& doc_id : result_ids) {
    const auto* doc = entry.doc_store.Get(doc_id);
    if (!doc) continue;
    AggRow r;
    if (use_projection) {
      r.reserve(proj_fields.size());
      for (const auto& pf : proj_fields) {
        auto fit = doc->fields.find(pf);
        if (fit != doc->fields.end()) {
          r.emplace(pf, gemini_search::ToStdString(fit->second));
        }
      }
    } else {
      r = doc->FieldsCopy();
    }
    if (parsed.has_knn) {
      auto sit = knn_dists.find(doc_id);
      if (sit != knn_dists.end()) {
        r[knn_score_field] = std::to_string(static_cast<float>(sit->second));
        if (req.mode == 0) r[kInternalKnnDistKey] = std::to_string(sit->second);
      }
    }
    if (req.mode == 0) r[kInternalDocIdKey] = doc_id;
    rows.push_back(std::move(r));
  }

  std::string pipe_err;
  if (!req.map_stages.empty() &&
      !gemini_search::ExecuteAggPipelineStages(rows, req.map_stages, deadline_ms, pipe_err)) {
    resp.ok = false;
    resp.error_msg = std::move(pipe_err);
    return resp;
  }

  if (req.mode == 1) {
    // Two-phase Map-Reduce: partial GROUPBY reduction on shard with max_groups quota
    size_t max_g = static_cast<size_t>(req.max_groups);
    if (!gemini_search::BuildPartialGroups(rows, req.groupby_stage.groupby_fields,
                                           req.groupby_stage.reducers, max_g, resp.partial_groups,
                                           pipe_err)) {
      resp.ok = false;
      resp.error_msg = std::move(pipe_err);
      return resp;
    }
    resp.ok = true;
    return resp;
  }

  // Raw rows mode: optional pushed-down local SORTBY & top-K truncation (or explicit LIMIT ... 0)
  if (req.raw_zero_limit) {
    rows.clear();
  } else if (req.raw_has_sortby && !req.raw_sortby_keys.empty()) {
    long long max_r = (req.raw_shard_limit > 0) ? static_cast<long long>(req.raw_shard_limit) : -1;
    gemini_search::ApplyAggSortby(rows, req.raw_sortby_keys, max_r);
  } else if (req.raw_shard_limit > 0 && rows.size() > static_cast<size_t>(req.raw_shard_limit)) {
    rows.resize(static_cast<size_t>(req.raw_shard_limit));
  }

  resp.raw_rows.reserve(rows.size());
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
    resp.raw_rows.push_back(std::move(out_r));
  }
  resp.ok = true;
  return resp;
}

namespace {

struct ParsedAggOptions {
  std::vector<PipelineStage> stages;
  std::unordered_map<std::string, std::string> params;
  int dialect = 2;
  long long timeout_ms = GetQueryTimeoutMs();
  bool with_cursor = false;
  size_t cursor_count = 1000;
  int64_t cursor_max_idle_ms = 300000;
};

// Single structured pass parser for FT.AGGREGATE options & pipeline stages.
// Consumes option values properly so PARAMS/APPLY/FILTER/LOAD/SORTBY values are never
// misparsed as top-level keywords (TIMEOUT, DIALECT, WITHCURSOR, COUNT, MAXIDLE).
bool ParseAggPipelineAndOptions(RedisModuleString** argv, int start_arg, int argc,
                                ParsedAggOptions& out, std::string& err_out) {
  PipelineStage* pending_groupby = nullptr;
  int arg_i = start_arg;
  while (arg_i < argc) {
    auto kw = ArgView(argv[arg_i]);

    if (MatchArg(kw, "LOAD")) {
      pending_groupby = nullptr;
      arg_i++;
      if (arg_i >= argc) { err_out = "ERR LOAD requires count or *"; return false; }
      if (ArgView(argv[arg_i]) == "*") {
        arg_i++;
        PipelineStage st;
        st.type = PipelineStageType::kLoad;
        out.stages.push_back(std::move(st));
        continue;
      }
      long long ld_count = 0;
      if (!ParseAggLong(argv[arg_i++], ld_count) || ld_count < 0) {
        err_out = "ERR LOAD count must be non-negative";
        return false;
      }
      PipelineStage st;
      st.type = PipelineStageType::kLoad;
      for (long long li = 0; li < ld_count; li++) {
        if (arg_i >= argc) { err_out = "ERR not enough LOAD fields"; return false; }
        auto fv = ArgView(argv[arg_i]);
        arg_i++;
        if (fv.empty() || fv[0] != '@') {
          err_out = "ERR LOAD field must start with @";
          return false;
        }
        st.load_fields.emplace_back(fv.substr(1));
      }
      out.stages.push_back(std::move(st));
    } else if (MatchArg(kw, "APPLY")) {
      pending_groupby = nullptr;
      arg_i++;
      if (arg_i >= argc) { err_out = "ERR APPLY requires expression"; return false; }
      std::string expr(ArgView(argv[arg_i]));
      arg_i++;
      if (arg_i >= argc || !MatchArg(ArgView(argv[arg_i]), "AS")) {
        err_out = "ERR APPLY requires AS alias";
        return false;
      }
      arg_i++;
      if (arg_i >= argc) { err_out = "ERR APPLY AS requires alias name"; return false; }
      std::string alias(ArgView(argv[arg_i]));
      arg_i++;
      PipelineStage st;
      st.type = PipelineStageType::kApply;
      st.apply_expr = std::move(expr);
      st.apply_alias = std::move(alias);
      out.stages.push_back(std::move(st));
    } else if (MatchArg(kw, "FILTER")) {
      pending_groupby = nullptr;
      arg_i++;
      if (arg_i >= argc) { err_out = "ERR FILTER requires expression"; return false; }
      PipelineStage st;
      st.type = PipelineStageType::kFilter;
      st.filter_expr = std::string(ArgView(argv[arg_i]));
      arg_i++;
      out.stages.push_back(std::move(st));
    } else if (MatchArg(kw, "GROUPBY")) {
      arg_i++;
      if (arg_i >= argc) { err_out = "ERR GROUPBY requires count"; return false; }
      long long gb_count = 0;
      if (!ParseAggLong(argv[arg_i++], gb_count) || gb_count < 0) {
        err_out = "ERR GROUPBY count must be non-negative";
        return false;
      }
      PipelineStage st;
      st.type = PipelineStageType::kGroupby;
      for (long long g = 0; g < gb_count; g++) {
        if (arg_i >= argc) { err_out = "ERR not enough GROUPBY fields"; return false; }
        auto fv = ArgView(argv[arg_i]);
        arg_i++;
        if (fv.empty() || fv[0] != '@') {
          err_out = "ERR GROUPBY field must start with @";
          return false;
        }
        st.groupby_fields.emplace_back(fv.substr(1));
      }
      out.stages.push_back(std::move(st));
      pending_groupby = &out.stages.back();
    } else if (MatchArg(kw, "REDUCE")) {
      arg_i++;
      if (arg_i >= argc) { err_out = "ERR REDUCE requires function name"; return false; }
      auto func_str = ArgView(argv[arg_i]);
      arg_i++;

      ReduceOp rop;
      bool needs_field = true;
      if (MatchArg(func_str, "COUNT")) {
        rop.func = ReduceFunc::kCount; needs_field = false;
      } else if (MatchArg(func_str, "SUM")) {
        rop.func = ReduceFunc::kSum;
      } else if (MatchArg(func_str, "AVG")) {
        rop.func = ReduceFunc::kAvg;
      } else if (MatchArg(func_str, "MIN")) {
        rop.func = ReduceFunc::kMin;
      } else if (MatchArg(func_str, "MAX")) {
        rop.func = ReduceFunc::kMax;
      } else if (MatchArg(func_str, "COUNT_DISTINCT")) {
        rop.func = ReduceFunc::kCountDistinct;
      } else if (MatchArg(func_str, "STDDEV")) {
        rop.func = ReduceFunc::kStddev;
      } else if (MatchArg(func_str, "QUANTILE")) {
        rop.func = ReduceFunc::kQuantile;
      } else if (MatchArg(func_str, "TOLIST")) {
        rop.func = ReduceFunc::kTolist;
      } else if (MatchArg(func_str, "FIRST_VALUE")) {
        rop.func = ReduceFunc::kFirstValue;
      } else if (MatchArg(func_str, "RANDOM_SAMPLE")) {
        rop.func = ReduceFunc::kRandomSample;
      } else if (MatchArg(func_str, "COUNT_DISTINCTISH")) {
        rop.func = ReduceFunc::kCountDistinctish; needs_field = true;
      } else {
        err_out = "ERR unknown REDUCE function";
        return false;
      }

      if (arg_i >= argc) { err_out = "ERR REDUCE requires nargs"; return false; }
      long long nargs = 0;
      if (!ParseAggLong(argv[arg_i++], nargs) || nargs < 0) {
        err_out = "ERR REDUCE nargs must be non-negative";
        return false;
      }

      if (nargs > argc - arg_i) {
        err_out = "ERR REDUCE nargs exceeds remaining arguments";
        return false;
      }
      if ((rop.func == ReduceFunc::kQuantile || rop.func == ReduceFunc::kRandomSample) && nargs != 2) {
        err_out = "ERR reducer requires a field and a numeric argument";
        return false;
      }
      const int args_end = arg_i + static_cast<int>(nargs);
      long long consumed = 0;
      if (needs_field && nargs >= 1) {
        if (arg_i >= argc) { err_out = "ERR REDUCE missing field argument"; return false; }
        auto rf = ArgView(argv[arg_i]);
        arg_i++; consumed++;
        if (rf.empty() || rf[0] != '@') {
          err_out = "ERR REDUCE field must start with @";
          return false;
        }
        rop.field = std::string(rf.substr(1));
      }

      if (rop.func == ReduceFunc::kQuantile && consumed < nargs) {
        if (arg_i >= argc) { err_out = "ERR QUANTILE requires percentile"; return false; }
        if (!ParseAggDouble(argv[arg_i++], rop.quantile_pct) || rop.quantile_pct < 0 || rop.quantile_pct > 1) {
          err_out = "ERR QUANTILE percentile must be in [0, 1]";
          return false;
        }
        consumed++;
      }
      if (rop.func == ReduceFunc::kFirstValue && consumed < nargs) {
        if (arg_i < argc && MatchArg(ArgView(argv[arg_i]), "BY")) {
          arg_i++; consumed++;
          if (arg_i < argc && consumed < nargs) {
            auto by_f = ArgView(argv[arg_i]);
            if (!by_f.empty() && by_f[0] == '@')
              rop.first_value_by = std::string(by_f.substr(1));
            arg_i++; consumed++;
          }
          if (arg_i < argc && consumed < nargs) {
            auto dir = ArgView(argv[arg_i]);
            if (MatchArg(dir, "DESC")) { rop.first_value_desc = true; arg_i++; consumed++; }
            else if (MatchArg(dir, "ASC")) { arg_i++; consumed++; }
          }
        }
      }
      if (rop.func == ReduceFunc::kRandomSample && consumed < nargs) {
        if (arg_i >= argc) { err_out = "ERR RANDOM_SAMPLE requires count"; return false; }
        long long rsc = 0;
        if (!ParseAggLong(argv[arg_i++], rsc) || rsc <= 0 || rsc > 1000000) {
          err_out = "ERR RANDOM_SAMPLE count must be in [1, 1000000]";
          return false;
        }
        rop.random_sample_count = static_cast<long>(rsc);
        consumed++;
      }

      arg_i = args_end;

      if (arg_i >= argc || !MatchArg(ArgView(argv[arg_i]), "AS")) {
        err_out = "ERR REDUCE requires AS alias";
        return false;
      }
      arg_i++;
      if (arg_i >= argc) { err_out = "ERR REDUCE AS requires alias name"; return false; }
      rop.alias = std::string(ArgView(argv[arg_i]));
      arg_i++;

      if (pending_groupby) {
        pending_groupby->reducers.push_back(std::move(rop));
      } else {
        PipelineStage st;
        st.type = PipelineStageType::kGroupby;
        st.reducers.push_back(std::move(rop));
        out.stages.push_back(std::move(st));
        pending_groupby = &out.stages.back();
      }
    } else if (MatchArg(kw, "SORTBY")) {
      pending_groupby = nullptr;
      arg_i++;
      if (arg_i >= argc) { err_out = "ERR SORTBY requires count"; return false; }
      long long sb_count = 0;
      if (!ParseAggLong(argv[arg_i++], sb_count) || sb_count < 1 || sb_count > argc - arg_i) {
        err_out = "ERR SORTBY count invalid";
        return false;
      }
      PipelineStage st;
      st.type = PipelineStageType::kSortby;
      int sb_end = arg_i + static_cast<int>(sb_count);
      while (arg_i < sb_end) {
        auto sf = ArgView(argv[arg_i++]);
        if (sf.empty() || sf[0] != '@') {
          err_out = "ERR SORTBY field must start with @";
          return false;
        }
        bool desc = false;
        if (arg_i < sb_end) {
          auto dir = ArgView(argv[arg_i]);
          if (MatchArg(dir, "ASC")) { desc = false; arg_i++; }
          else if (MatchArg(dir, "DESC")) { desc = true; arg_i++; }
        }
        st.sortby_keys.emplace_back(std::string(sf.substr(1)), desc);
      }
      if (arg_i + 1 < argc && MatchArg(ArgView(argv[arg_i]), "MAX")) {
        long long m = 0;
        if (!ParseAggLong(argv[arg_i + 1], m) || m < 0) {
          err_out = "ERR SORTBY MAX must be a non-negative integer";
          return false;
        }
        st.sortby_max = m;
        arg_i += 2;
      }
      out.stages.push_back(std::move(st));
    } else if (MatchArg(kw, "PARAMS")) {
      pending_groupby = nullptr;
      arg_i++;
      if (arg_i >= argc) { err_out = "ERR PARAMS requires count"; return false; }
      long long pcount = 0;
      if (!ParseAggLong(argv[arg_i++], pcount) || pcount < 0 || pcount % 2 != 0 ||
          pcount > argc - arg_i) {
        err_out = "ERR invalid PARAMS specification";
        return false;
      }
      for (long long p = 0; p < pcount; p += 2) {
        std::string pname(ArgView(argv[arg_i + p]));
        std::string pval = ArgStr(argv[arg_i + p + 1]);
        out.params[std::move(pname)] = std::move(pval);
      }
      arg_i += static_cast<int>(pcount);
    } else if (MatchArg(kw, "LIMIT")) {
      pending_groupby = nullptr;
      arg_i++;
      if (arg_i + 1 >= argc) { err_out = "ERR LIMIT requires offset and count"; return false; }
      long long off = 0, cnt = 0;
      if (!ParseAggLong(argv[arg_i], off) || !ParseAggLong(argv[arg_i + 1], cnt) ||
          off < 0 || cnt < 0) {
        err_out = "ERR LIMIT offset and count must be non-negative";
        return false;
      }
      PipelineStage st;
      st.type = PipelineStageType::kLimit;
      st.limit_offset = off;
      st.limit_count = cnt;
      out.stages.push_back(std::move(st));
      arg_i += 2;
    } else if (MatchArg(kw, "WITHCURSOR")) {
      pending_groupby = nullptr;
      out.with_cursor = true;
      arg_i++;
    } else if (MatchArg(kw, "COUNT")) {
      pending_groupby = nullptr;
      arg_i++;
      if (arg_i >= argc) { err_out = "ERR COUNT requires a value"; return false; }
      long long cv = 0;
      if (!ParseAggLong(argv[arg_i], cv) || cv <= 0) {
        err_out = "ERR COUNT must be a positive integer";
        return false;
      }
      out.cursor_count = static_cast<size_t>(cv);
      arg_i++;
    } else if (MatchArg(kw, "MAXIDLE")) {
      pending_groupby = nullptr;
      arg_i++;
      if (arg_i >= argc) { err_out = "ERR MAXIDLE requires a value"; return false; }
      long long mv = 0;
      if (!ParseAggLong(argv[arg_i], mv) || mv <= 0) {
        err_out = "ERR MAXIDLE must be a positive integer";
        return false;
      }
      out.cursor_max_idle_ms = static_cast<int64_t>(mv);
      arg_i++;
    } else if (MatchArg(kw, "DIALECT")) {
      pending_groupby = nullptr;
      arg_i++;
      if (arg_i >= argc) { err_out = "ERR option requires a value"; return false; }
      long long d = 0;
      if (!ParseAggLong(argv[arg_i], d) || d < 1 || d > 4) {
        err_out = "ERR DIALECT must be an integer in [1, 4]";
        return false;
      }
      out.dialect = static_cast<int>(d);
      arg_i++;
    } else if (MatchArg(kw, "TIMEOUT")) {
      pending_groupby = nullptr;
      arg_i++;
      if (arg_i >= argc) { err_out = "ERR option requires a value"; return false; }
      long long tms = 0;
      if (!ParseAggLong(argv[arg_i], tms) || tms < 0) {
        err_out = "ERR TIMEOUT must be a non-negative integer";
        return false;
      }
      out.timeout_ms = tms;
      arg_i++;
    } else if (MatchArg(kw, "SCORER")) {
      pending_groupby = nullptr;
      arg_i++;
      if (arg_i >= argc) { err_out = "ERR option requires a value"; return false; }
      arg_i++;
    } else if (MatchArg(kw, "VERBATIM") || MatchArg(kw, "ADDSCORES")) {
      pending_groupby = nullptr;
      arg_i++;
    } else {
      err_out = "ERR unknown AGGREGATE option";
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

struct AsyncAggContext {
  RedisModuleBlockedClient* bc = nullptr;
  std::mutex mu;
  bool cancelled = false;
  std::string error;
  std::vector<AggRow> rows;
  std::vector<std::string> preferred_order;
};

BlockedClientRegistry<AsyncAggContext> g_active_async_aggs;

void AsyncAggDisconnectCb(RedisModuleCtx* /*ctx*/, RedisModuleBlockedClient* bc) {
  g_active_async_aggs.OnDisconnect(bc);
}

int AsyncAggReplyCb(RedisModuleCtx* c, RedisModuleString** /*av*/, int /*ac*/) {
  auto* holder = static_cast<std::shared_ptr<AsyncAggContext>*>(
      RedisModule_GetBlockedClientPrivateData(c));
  if (!holder || !(*holder)) return RedisModule_ReplyWithError(c, "ERR async aggregate internal error");
  auto& r = **holder;
  std::lock_guard<std::mutex> lk(r.mu);
  if (!r.error.empty()) {
    if (r.error == "ERR query timeout" && IsOnTimeoutReturn()) {
      RedisModule_ReplyWithArray(c, 1);
      RedisModule_ReplyWithLongLong(c, 0);
      return REDISMODULE_OK;
    }
    return RedisModule_ReplyWithError(c, r.error.c_str());
  }
  if (IsResp3Client(c)) {
    RedisModule_ReplyWithMap(c, 3);
    RedisModule_ReplyWithSimpleString(c, "total_results");
    RedisModule_ReplyWithLongLong(c, static_cast<long long>(r.rows.size()));
    RedisModule_ReplyWithSimpleString(c, "results");
    RedisModule_ReplyWithArray(c, static_cast<long>(r.rows.size()));
    for (const auto& row : r.rows) {
      auto keys = OrderAggRowKeys(row, r.preferred_order);
      RedisModule_ReplyWithMap(c, 1);
      RedisModule_ReplyWithSimpleString(c, "extra_attributes");
      RedisModule_ReplyWithMap(c, static_cast<long>(keys.size()));
      for (const auto& k : keys) {
        RedisModule_ReplyWithStringBuffer(c, k.data(), k.size());
        ReplyAggFieldValue(c, row.at(k));
      }
    }
    RedisModule_ReplyWithSimpleString(c, "warning");
    RedisModule_ReplyWithArray(c, 0);
    return REDISMODULE_OK;
  }
  RedisModule_ReplyWithArray(c, 1 + static_cast<long>(r.rows.size()));
  RedisModule_ReplyWithLongLong(c, static_cast<long long>(r.rows.size()));
  for (const auto& row : r.rows) {
    auto keys = OrderAggRowKeys(row, r.preferred_order);
    RedisModule_ReplyWithArray(c, static_cast<long>(keys.size()) * 2);
    for (const auto& k : keys) {
      RedisModule_ReplyWithStringBuffer(c, k.data(), k.size());
      ReplyAggFieldValue(c, row.at(k));
    }
  }
  return REDISMODULE_OK;
}

int AsyncAggTimeoutCb(RedisModuleCtx* c, RedisModuleString** /*av*/, int /*ac*/) {
  if (IsOnTimeoutReturn()) {
    RedisModule_ReplyWithArray(c, 1);
    RedisModule_ReplyWithLongLong(c, 0);
    return REDISMODULE_OK;
  }
  return RedisModule_ReplyWithError(c, "ERR query timeout");
}

void AsyncAggFreeCb(RedisModuleCtx* /*c*/, void* priv) {
  delete static_cast<std::shared_ptr<AsyncAggContext>*>(priv);
}

}  // namespace

bool ParseAggArgsForProfile(
    RedisModuleString** argv, int start_arg, int argc,
    std::vector<gemini_search::PipelineStage>& stages_out,
    std::unordered_map<std::string, std::string>& params_out,
    int& dialect_inout, long long& timeout_ms_out, std::string& error_out) {
  ParsedAggOptions opts;
  opts.dialect = dialect_inout;
  if (!ParseAggPipelineAndOptions(argv, start_arg, argc, opts, error_out)) {
    return false;
  }
  stages_out = std::move(opts.stages);
  params_out = std::move(opts.params);
  dialect_inout = opts.dialect;
  timeout_ms_out = opts.timeout_ms;
  return true;
}

int FtAggregateCommand(RedisModuleCtx* ctx, RedisModuleString** argv,
                              int argc) {
  if (argc < 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  std::string idx_str = ResolveAlias(std::string(ArgView(argv[1])));
  auto entry_ptr = GetIndexEntryShared(idx_str);
  if (!entry_ptr) {
    return RedisModule_ReplyWithError(ctx, "ERR index not found");
  }
  auto& entry = *entry_ptr;
  TouchIndex(entry);

  // Parse ALL options and pipeline stages in one structured pass (never misparses values as keywords)
  ParsedAggOptions parsed_opts;
  parsed_opts.dialect = GetDefaultDialect();
  std::string opt_err;
  if (!ParseAggPipelineAndOptions(argv, 3, argc, parsed_opts, opt_err)) {
    return RedisModule_ReplyWithError(ctx, opt_err.c_str());
  }

  QueryOptions qopts;
  qopts.max_knn_k = GetMaxSearchResults();
  std::unordered_set<std::string> custom_dict_copy;
  {
    std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
    qopts.language = entry.spec.language;
    qopts.dialect = parsed_opts.dialect;
    if (!entry.spec.custom_dict.empty()) {
      std::shared_lock<std::shared_mutex> dlk(GetTermDictsMutex());
      auto dit = GetTermDicts().find(entry.spec.custom_dict);
      if (dit != GetTermDicts().end()) {
        custom_dict_copy = dit->second.Terms();
        qopts.custom_dict = &custom_dict_copy;
      }
    }
  }
  long long timeout_ms = parsed_opts.timeout_ms;
  if (timeout_ms > 0) {
    qopts.deadline_ms = SaturatingAddMs(NowMs(), static_cast<int64_t>(timeout_ms));
  }
  entry.RecordQueryUse(qopts.dialect);
  auto& params = parsed_opts.params;
  auto& stages = parsed_opts.stages;
  bool with_cursor = parsed_opts.with_cursor;
  size_t cursor_count = parsed_opts.cursor_count;
  int64_t cursor_max_idle_ms = parsed_opts.cursor_max_idle_ms;

  qopts.params = &params;
  ParsedQuery parsed;
  std::string parse_error;
  if (!ParseQuery(std::string(ArgView(argv[2])), parsed, parse_error, qopts)) {
    return RedisModule_ReplyWithError(ctx, parse_error.c_str());
  }
  qopts.params = nullptr;

  std::vector<float> qvec;
  std::string knn_score_field = parsed.knn_score_alias.empty()
                                    ? "__vec_score"
                                    : parsed.knn_score_alias;
  if (parsed.has_knn) {
    std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
    const auto* fspec = entry.spec.FindField(parsed.knn_field);
    if (!fspec || fspec->type != FieldType::kVector) {
      return RedisModule_ReplyWithError(ctx, "ERR KNN field is not a VECTOR field");
    }
    auto pit = params.find(parsed.knn_param_name);
    if (pit == params.end()) {
      return RedisModule_ReplyWithError(ctx, "ERR KNN param not found in PARAMS");
    }
    if (!DecodeVectorBlob(pit->second, fspec->vector_params.dim,
                          fspec->vector_params.data_type, qvec)) {
      return RedisModule_ReplyWithError(ctx, "ERR query vector dimension mismatch");
    }
  }

  // Phase 70: Cluster Two-Phase Map-Reduce FT.AGGREGATE & Coordinator-hosted cursors
  if (gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    int64_t cluster_timeout_ms =
        (timeout_ms > 0) ? static_cast<int64_t>(timeout_ms)
                         : static_cast<int64_t>(GetClusterQueryTimeoutMs());

    auto split = gemini_search::SplitAggPipeline(stages, parsed.has_knn);

    gemini_search::ClusterAggPlan aplan;
    aplan.is_knn = parsed.has_knn;
    aplan.knn_k = parsed.knn_k;
    aplan.with_cursor = with_cursor;
    aplan.cursor_owner = entry_ptr;
    aplan.cursor_count = cursor_count;
    aplan.cursor_max_idle_ms = cursor_max_idle_ms;
    aplan.timeout_ms = cluster_timeout_ms;
    aplan.reduce_stages = std::move(split.reduce_stages);

    auto& mreq = aplan.map_req;
    mreq.index_name = idx_str;
    mreq.query_str = std::string(ArgView(argv[2]));
    mreq.params.reserve(params.size());
    for (const auto& [k, v] : params) mreq.params.emplace_back(k, v);
    mreq.dialect = qopts.dialect;
    mreq.remaining_timeout_ms = cluster_timeout_ms;
    mreq.mode = (split.mode == gemini_search::ClusterAggPlanSplit::Mode::kMapReduceGroupby) ? 1 : 0;
    mreq.map_stages = std::move(split.map_stages);
    mreq.groupby_stage = std::move(split.groupby_stage);
    mreq.max_groups = static_cast<uint64_t>(GetClusterAggMaxGroups());
    mreq.raw_shard_limit = static_cast<uint64_t>(split.raw_shard_limit);
    mreq.raw_zero_limit = split.raw_zero_limit;
    mreq.raw_has_sortby = split.raw_has_sortby;
    mreq.raw_sortby_keys = std::move(split.raw_sortby_keys);

    return gemini_search::ExecuteClusterAggregate(ctx, std::move(aplan));
  }

  // Phase 53: Non-blocking async offload for non-cursor FT.AGGREGATE (race-free BlockedClientRegistry)
  size_t async_min = GetAsyncMinDocs();
  size_t doc_count = 0;
  {
    std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
    doc_count = entry.doc_store.Size();
  }
  if (!with_cursor && RedisModule_BlockClient && RedisModule_UnblockClient &&
      async_min > 0 && doc_count >= async_min) {
    auto actx = std::make_shared<AsyncAggContext>();
    actx->preferred_order = BuildAggFieldOrder(stages);
    // Pass timeout=0 because worker enforces qopts.deadline_ms and unblocks via BlockedClientRegistry
    RedisModuleBlockedClient* bc =
        RedisModule_BlockClient(ctx, AsyncAggReplyCb, AsyncAggTimeoutCb, AsyncAggFreeCb, 0);
    if (!bc) return RedisModule_ReplyWithError(ctx, "ERR failed to block client for async aggregate");
    actx->bc = bc;
    g_active_async_aggs.Register(bc, actx);
    if (RedisModule_SetDisconnectCallback) {
      RedisModule_SetDisconnectCallback(bc, AsyncAggDisconnectCb);
    }

    GetSearchExecutor().Submit(
        [actx, idx_str, parsed = std::move(parsed), qvec = std::move(qvec),
         knn_score_field = std::move(knn_score_field),
         stages = std::move(stages), params = std::move(params),
         qopts = std::move(qopts), custom_dict_copy = std::move(custom_dict_copy)]() mutable {
          if (!custom_dict_copy.empty()) qopts.custom_dict = &custom_dict_copy;
          std::string err;
          std::vector<AggRow> out_rows;
          {
            auto eptr = GetIndexEntryShared(idx_str);
            if (!eptr) {
              err = "ERR index not found";
            } else {
              const auto& e = *eptr;
              std::shared_lock<std::shared_mutex> idx_lk(e.Mutex());
              std::vector<std::string> result_ids;
              std::unordered_map<std::string, std::string> knn_scores;
              if (parsed.has_knn) {
                if (const auto* vi = e.vector_indices.Get(parsed.knn_field)) {
                  std::vector<KnnResult> knn_hits;
                  if (parsed.root.type != QueryNode::Type::kMatchAll) {
                    std::string ferr;
                    auto cands = EvaluateQuery(
                        parsed.root, e.spec, e.doc_store, e.tag_indices,
                        e.numeric_indices, e.text_indices, e.geo_indices, ferr,
                        qopts, &e.geoshape_indices, &params, &e.vector_indices,
                        &e.synonyms);
                    if (!ferr.empty()) {
                      err = ferr;
                    } else {
                      knn_hits = vi->KnnQueryFiltered(qvec.data(), parsed.knn_k, cands,
                                                      parsed.knn_ef_runtime, parsed.knn_oversample);
                    }
                  } else {
                    knn_hits = KnnQueryUnfilteredLive(*vi, e.doc_store, qvec.data(), parsed.knn_k,
                                                      parsed.knn_ef_runtime, parsed.knn_oversample);
                  }
                  if (err.empty()) {
                    result_ids.reserve(knn_hits.size());
                    for (const auto& h : knn_hits) {
                      result_ids.push_back(h.doc_id);
                      knn_scores[h.doc_id] = std::to_string(h.score);
                    }
                  }
                }
              } else {
                bool stream_timed_out = false;
                if (!stages.empty() && stages[0].type == PipelineStageType::kGroupby &&
                    TryStreamingNumericRangeDictGroupBy(e, parsed.root, stages[0],
                                                        qopts.deadline_ms, out_rows,
                                                        &stream_timed_out)) {
                  if (stages.size() > 1) {
                    std::vector<PipelineStage> rem(stages.begin() + 1, stages.end());
                    ExecuteAggPipeline(out_rows, rem, qopts.deadline_ms, err);
                  }
                  goto async_agg_done;
                }
                if (stream_timed_out) {
                  err = "ERR query timeout";
                  goto async_agg_done;
                }
                std::string eval_error;
                result_ids = EvaluateQuery(
                    parsed.root, e.spec, e.doc_store, e.tag_indices,
                    e.numeric_indices, e.text_indices, e.geo_indices, eval_error,
                    qopts, &e.geoshape_indices, &params, &e.vector_indices,
                    &e.synonyms);
                if (!eval_error.empty()) err = eval_error;
              }
              if (err.empty()) {
                size_t stage_start = 0;
                if (!parsed.has_knn && !stages.empty() &&
                    stages[0].type == PipelineStageType::kGroupby &&
                    TryStreamingGroupBy(e, result_ids, stages[0], qopts.deadline_ms, out_rows)) {
                  stage_start = 1;
                } else {
                  out_rows.reserve(result_ids.size());
                  for (const auto& doc_id : result_ids) {
                    const auto* doc = e.doc_store.Get(doc_id);
                    if (!doc) continue;
                    AggRow r = doc->FieldsCopy();
                    if (parsed.has_knn) {
                      auto sit = knn_scores.find(doc_id);
                      if (sit != knn_scores.end()) r[knn_score_field] = sit->second;
                    }
                    out_rows.push_back(std::move(r));
                  }
                }
                if (stage_start < stages.size()) {
                  std::vector<PipelineStage> rem(stages.begin() + static_cast<ptrdiff_t>(stage_start),
                                                 stages.end());
                  ExecuteAggPipeline(out_rows, rem, qopts.deadline_ms, err);
                }
              }
              async_agg_done:;
            }
          }
          RedisModuleBlockedClient* to_unblock = nullptr;
          {
            std::lock_guard<std::mutex> lk(actx->mu);
            if (!actx->cancelled) {
              if (err.empty() && qopts.deadline_ms > 0 && NowMs() >= qopts.deadline_ms) {
                err = "ERR query timeout";
              }
              actx->error = std::move(err);
              actx->rows = std::move(out_rows);
              to_unblock = actx->bc;
              actx->bc = nullptr;
            }
          }
          g_active_async_aggs.Unblock(actx, to_unblock);
        });
    return REDISMODULE_OK;
  }

  // Synchronous query evaluation
  std::vector<AggRow> rows;
  size_t stage_start = 0;
  bool did_direct_streaming = false;
  bool stream_timed_out = false;
  if (!parsed.has_knn && !stages.empty() && stages[0].type == PipelineStageType::kGroupby &&
      TryStreamingNumericRangeDictGroupBy(entry, parsed.root, stages[0], qopts.deadline_ms,
                                          rows, &stream_timed_out)) {
    stage_start = 1;
    did_direct_streaming = true;
  }
  if (stream_timed_out) {
    return RedisModule_ReplyWithError(ctx, "ERR query timeout");
  }

  if (!did_direct_streaming) {
    std::vector<std::string> result_ids;
    std::unordered_map<std::string, std::string> knn_scores;
    if (parsed.has_knn) {
      if (const auto* vidx = entry.vector_indices.Get(parsed.knn_field)) {
        std::vector<KnnResult> knn_hits;
        if (parsed.root.type != QueryNode::Type::kMatchAll) {
          std::string ferr;
          auto cands = EvaluateQuery(parsed.root, entry.spec, entry.doc_store,
                                     entry.tag_indices, entry.numeric_indices,
                                     entry.text_indices, entry.geo_indices, ferr,
                                     qopts, &entry.geoshape_indices, &params,
                                     &entry.vector_indices, &entry.synonyms);
          if (!ferr.empty()) return RedisModule_ReplyWithError(ctx, ferr.c_str());
          knn_hits = vidx->KnnQueryFiltered(qvec.data(), parsed.knn_k, cands,
                                            parsed.knn_ef_runtime, parsed.knn_oversample);
        } else {
          knn_hits = KnnQueryUnfilteredLive(*vidx, entry.doc_store, qvec.data(), parsed.knn_k,
                                            parsed.knn_ef_runtime, parsed.knn_oversample);
        }
        result_ids.reserve(knn_hits.size());
        for (const auto& h : knn_hits) {
          result_ids.push_back(h.doc_id);
          knn_scores[h.doc_id] = std::to_string(h.score);
        }
      }
    } else {
      std::string eval_error;
      result_ids = EvaluateQuery(parsed.root, entry.spec, entry.doc_store,
                                 entry.tag_indices, entry.numeric_indices,
                                 entry.text_indices, entry.geo_indices, eval_error,
                                 qopts, &entry.geoshape_indices, &params,
                                 &entry.vector_indices, &entry.synonyms);
      if (!eval_error.empty()) {
        return RedisModule_ReplyWithError(ctx, eval_error.c_str());
      }
    }

    if (!parsed.has_knn && !stages.empty() && stages[0].type == PipelineStageType::kGroupby &&
        TryStreamingGroupBy(entry, result_ids, stages[0], qopts.deadline_ms, rows)) {
      stage_start = 1;
    } else {
      rows.reserve(result_ids.size());
      for (auto& doc_id : result_ids) {
        const auto* doc = entry.doc_store.Get(doc_id);
        if (!doc) continue;
        AggRow r = doc->FieldsCopy();
        if (parsed.has_knn) {
          auto sit = knn_scores.find(doc_id);
          if (sit != knn_scores.end()) r[knn_score_field] = sit->second;
        }
        rows.push_back(std::move(r));
      }
    }
  }

  // Execute remaining pipeline stages
  std::string pipe_err;
  std::vector<PipelineStage> rem_stages(stages.begin() + static_cast<ptrdiff_t>(stage_start),
                                        stages.end());
  if (!rem_stages.empty() &&
      !ExecuteAggPipeline(rows, rem_stages, qopts.deadline_ms, pipe_err)) {
    return RedisModule_ReplyWithError(ctx, pipe_err.c_str());
  }

  if (qopts.deadline_ms > 0 && NowMs() >= qopts.deadline_ms) {
    return RedisModule_ReplyWithError(ctx, "ERR query timeout");
  }

  // Reply
  if (with_cursor) {
    if (RedisModule_GetContextFlags &&
        (RedisModule_GetContextFlags(ctx) & REDISMODULE_CTX_FLAGS_OOM)) {
      return RedisModule_ReplyWithError(
          ctx, "OOM command not allowed when used memory > 'maxmemory'.");
    }
    int64_t now_ms = NowMs();
    uint64_t cid = 0;
    {
      std::shared_lock<std::shared_mutex> table_lk(GetIndicesMutex());
      auto owner = GetIndices().find(idx_str);
      if (owner == GetIndices().end() || owner->second != entry_ptr) {
        return RedisModule_ReplyWithError(ctx, "ERR index changed during aggregation");
      }
      std::lock_guard<std::mutex> clk(GetCursorsMutex());
      PurgeExpiredCursorsLocked(now_ms);
      size_t idx_cursors = 0;
      for (const auto& [id, c] : GetCursors()) {
        if (c.index_name == idx_str) idx_cursors++;
      }
      if (idx_cursors >= kMaxCursorsPerIndex) {
        return RedisModule_ReplyWithError(ctx, "ERR too many active cursors");
      }
      cid = NextCursorId();
      AggCursor cursor;
      cursor.index_name = idx_str;
      cursor.rows.reserve(rows.size());
      for (const auto& r : rows) {
        gemini_search::RmStringMap<gemini_search::RmString> rm_row;
        rm_row.reserve(r.size());
        for (const auto& [rk, rv] : r) {
          rm_row.emplace(gemini_search::ToRmString(rk), gemini_search::ToRmString(rv));
        }
        cursor.rows.push_back(std::move(rm_row));
      }
      cursor.pos = 0;
      cursor.batch_size = cursor_count;
      cursor.last_access_ms = now_ms;
      cursor.max_idle_ms = cursor_max_idle_ms;
      GetCursors()[cid] = std::move(cursor);
    }
    gemini_search::RpcCursorRequest rreq;
    rreq.op = gemini_search::kRpcCursorOpRead;
    rreq.index_name = idx_str;
    rreq.cursor_id = cid;
    auto bresp = ExecuteLocalCursorOp(rreq);
    RedisModule_ReplyWithArray(ctx, 2);
    if (IsResp3Client(ctx)) {
      RedisModule_ReplyWithMap(ctx, 3);
      RedisModule_ReplyWithSimpleString(ctx, "total_results");
      RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(bresp.rows.size()));
      RedisModule_ReplyWithSimpleString(ctx, "results");
      RedisModule_ReplyWithArray(ctx, static_cast<long>(bresp.rows.size()));
      for (const auto& row : bresp.rows) {
        RedisModule_ReplyWithMap(ctx, 1);
        RedisModule_ReplyWithSimpleString(ctx, "extra_attributes");
        RedisModule_ReplyWithMap(ctx, static_cast<long>(row.size()));
        for (const auto& [k, v] : row) {
          RedisModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
          ReplyAggFieldValue(ctx, v);
        }
      }
      RedisModule_ReplyWithSimpleString(ctx, "warning");
      RedisModule_ReplyWithArray(ctx, 0);
    } else {
      RedisModule_ReplyWithArray(ctx, 1 + static_cast<long>(bresp.rows.size()));
      RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(bresp.rows.size()));
      for (const auto& row : bresp.rows) {
        RedisModule_ReplyWithArray(ctx, static_cast<long>(row.size()) * 2);
        for (const auto& [k, v] : row) {
          RedisModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
          ReplyAggFieldValue(ctx, v);
        }
      }
    }
    RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(bresp.next_cursor_id));
  } else {
    auto preferred_order = BuildAggFieldOrder(stages);
    if (IsResp3Client(ctx)) {
      RedisModule_ReplyWithMap(ctx, 3);
      RedisModule_ReplyWithSimpleString(ctx, "total_results");
      RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(rows.size()));
      RedisModule_ReplyWithSimpleString(ctx, "results");
      RedisModule_ReplyWithArray(ctx, static_cast<long>(rows.size()));
      for (auto& row : rows) {
        auto keys = OrderAggRowKeys(row, preferred_order);
        RedisModule_ReplyWithMap(ctx, 1);
        RedisModule_ReplyWithSimpleString(ctx, "extra_attributes");
        RedisModule_ReplyWithMap(ctx, static_cast<long>(keys.size()));
        for (auto& k : keys) {
          RedisModule_ReplyWithCString(ctx, k.c_str());
          ReplyAggFieldValue(ctx, row.at(k));
        }
      }
      RedisModule_ReplyWithSimpleString(ctx, "warning");
      RedisModule_ReplyWithArray(ctx, 0);
    } else {
      RedisModule_ReplyWithArray(ctx, 1 + static_cast<long>(rows.size()));
      RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(rows.size()));
      for (auto& row : rows) {
        auto keys = OrderAggRowKeys(row, preferred_order);
        RedisModule_ReplyWithArray(ctx, static_cast<long>(keys.size()) * 2);
        for (auto& k : keys) {
          RedisModule_ReplyWithCString(ctx, k.c_str());
          ReplyAggFieldValue(ctx, row.at(k));
        }
      }
    }
  }

  return REDISMODULE_OK;
}

bool RunAggregateForProfile(
    IndexEntry& entry, const std::vector<std::string>& result_ids,
    RedisModuleString** argv, int start_arg, int argc,
    std::vector<std::unordered_map<std::string, std::string>>& out_rows,
    std::string& error_msg, int64_t deadline_ms) {
  ParsedAggOptions opts;
  if (!ParseAggPipelineAndOptions(argv, start_arg, argc, opts, error_msg)) {
    return false;
  }

  out_rows.clear();
  out_rows.reserve(result_ids.size());
  for (const auto& doc_id : result_ids) {
    if (const auto* doc = entry.doc_store.Get(doc_id)) {
      out_rows.push_back(doc->FieldsCopy());
    }
  }

  return ExecuteAggPipeline(out_rows, opts.stages, deadline_ms, error_msg);
}
