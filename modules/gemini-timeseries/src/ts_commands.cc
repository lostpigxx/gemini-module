#include "ts_commands.h"
#include "module_key_acl.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_set>
#include <vector>

#include "ts_aggregation.h"
#include "ts_codec.h"
#include "ts_label_index.h"
#include "ts_series.h"
#include "ts_type.h"

namespace gemini_ts {

namespace {

std::string StrFromArg(ValkeyModuleString* arg) {
  size_t len = 0;
  const char* p = ValkeyModule_StringPtrLen(arg, &len);
  return std::string(p, len);
}

bool EqCase(ValkeyModuleString* arg, const char* lit) {
  size_t len = 0;
  const char* p = ValkeyModule_StringPtrLen(arg, &len);
  size_t lit_len = std::strlen(lit);
  if (len != lit_len) return false;
  for (size_t i = 0; i < len; i++) {
    if (std::toupper(static_cast<unsigned char>(p[i])) !=
        std::toupper(static_cast<unsigned char>(lit[i]))) {
      return false;
    }
  }
  return true;
}

bool ParseDuplicatePolicy(ValkeyModuleString* arg, DuplicatePolicy* out) {
  static constexpr struct {
    const char* name;
    DuplicatePolicy policy;
  } kPolicies[] = {
      {"BLOCK", DuplicatePolicy::kBlock}, {"FIRST", DuplicatePolicy::kFirst}, {"LAST", DuplicatePolicy::kLast},
      {"MIN", DuplicatePolicy::kMin},     {"MAX", DuplicatePolicy::kMax},     {"SUM", DuplicatePolicy::kSum},
  };
  for (const auto& entry : kPolicies) {
    if (EqCase(arg, entry.name)) {
      *out = entry.policy;
      return true;
    }
  }
  return false;
}

bool ParseAggType(ValkeyModuleString* arg, AggType* out, bool allow_twa = true) {
  static constexpr struct {
    const char* name;
    AggType agg;
  } kAggs[] = {
      {"AVG", AggType::kAvg},     {"SUM", AggType::kSum},     {"MIN", AggType::kMin},     {"MAX", AggType::kMax},
      {"RANGE", AggType::kRange}, {"COUNT", AggType::kCount}, {"FIRST", AggType::kFirst}, {"LAST", AggType::kLast},
      {"STD.P", AggType::kStdP},  {"STD.S", AggType::kStdS},  {"VAR.P", AggType::kVarP},  {"VAR.S", AggType::kVarS},
      {"TWA", AggType::kTwa},
  };
  for (const auto& entry : kAggs) {
    if (entry.agg == AggType::kTwa && !allow_twa) continue;
    if (EqCase(arg, entry.name)) {
      *out = entry.agg;
      return true;
    }
  }
  return false;
}

bool ParseTimestampArg(ValkeyModuleString* arg, int64_t* out, bool* is_star) {
  size_t len = 0;
  const char* p = ValkeyModule_StringPtrLen(arg, &len);
  if (len == 1 && p[0] == '*') {
    *is_star = true;
    *out = static_cast<int64_t>(ValkeyModule_Milliseconds());
    return true;
  }
  *is_star = false;
  long long v = 0;
  if (ValkeyModule_StringToLongLong(arg, &v) != VALKEYMODULE_OK) return false;
  *out = static_cast<int64_t>(v);
  return true;
}

bool ParseRangeBound(ValkeyModuleString* arg, int64_t* out, bool is_min) {
  size_t len = 0;
  const char* p = ValkeyModule_StringPtrLen(arg, &len);
  if (is_min && len == 1 && p[0] == '-') {
    *out = std::numeric_limits<int64_t>::min();
    return true;
  }
  if (!is_min && len == 1 && p[0] == '+') {
    *out = std::numeric_limits<int64_t>::max();
    return true;
  }
  long long v = 0;
  if (ValkeyModule_StringToLongLong(arg, &v) != VALKEYMODULE_OK) return false;
  *out = static_cast<int64_t>(v);
  return true;
}

bool ParseDoubleArg(ValkeyModuleString* arg, double* out) {
  if (ValkeyModule_StringToDouble(arg, out) != VALKEYMODULE_OK) return false;
  return true;
}

TimeSeriesOptions DefaultOptionsFromConfig() {
  const auto& cfg = GetTsConfig();
  TimeSeriesOptions opts;
  opts.retention_ms = cfg.retention_policy.load(std::memory_order_relaxed);
  opts.chunk_size_bytes = cfg.chunk_size_bytes.load(std::memory_order_relaxed);
  opts.encoding = static_cast<ChunkEncoding>(cfg.chunk_type.load(std::memory_order_relaxed));
  opts.duplicate_policy = static_cast<DuplicatePolicy>(cfg.duplicate_policy.load(std::memory_order_relaxed));
  opts.ignore_max_time_diff = cfg.ignore_max_time_diff.load(std::memory_order_relaxed);
  opts.ignore_max_val_diff = cfg.ignore_max_val_diff.load(std::memory_order_relaxed);
  return opts;
}

// Emit the primary's effective options before the first sample. Replicate groups
// these writes in one transaction, so replicas and incremental AOF see the same series.
void ReplicateCreate(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, const TimeSeriesOptions& opts) {
  auto str = [ctx](const char* s) { return ValkeyModule_CreateString(ctx, s, std::strlen(s)); };
  std::vector<ValkeyModuleString*> args = {
      argv[1],
      str("RETENTION"), ValkeyModule_CreateStringFromLongLong(ctx, static_cast<long long>(opts.retention_ms)),
      str("CHUNK_SIZE"), ValkeyModule_CreateStringFromLongLong(ctx, opts.chunk_size_bytes),
      str("ENCODING"), str(ChunkEncodingName(opts.encoding)),
      str("DUPLICATE_POLICY"), str(DuplicatePolicyName(opts.duplicate_policy)),
      str("IGNORE"), ValkeyModule_CreateStringFromLongLong(ctx, static_cast<long long>(opts.ignore_max_time_diff)),
      ValkeyModule_CreateStringFromDouble(ctx, opts.ignore_max_val_diff)};
  // LABELS always consumes the entire tail. Reuse the caller's binary-safe strings.
  const size_t owned_end = args.size();
  if (!opts.labels.empty()) {
    args.insert(args.end(), argv + argc - (1 + 2 * opts.labels.size()), argv + argc);
  }
  ValkeyModule_Replicate(ctx, "TS.CREATE", "v", args.data(), args.size());
  for (size_t i = 1; i < owned_end; ++i) ValkeyModule_FreeString(ctx, args[i]);
}

// Opens key and verifies it is GmTSeries. Returns nullptr and replies with error if wrongtype or missing.
TimeSeries* OpenExistingTs(ValkeyModuleCtx* ctx, ValkeyModuleString* key_str, int mode, ValkeyModuleKey** out_key) {
  ValkeyModuleKey* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, key_str, mode));
  int ktype = ValkeyModule_KeyType(key);
  if (ktype == VALKEYMODULE_KEYTYPE_EMPTY) {
    ValkeyModule_CloseKey(key);
    ValkeyModule_ReplyWithError(ctx, "ERR TSDB: the key does not exist");
    return nullptr;
  }
  if (ValkeyModule_ModuleTypeGetType(key) != TsModuleType) {
    ValkeyModule_CloseKey(key);
    ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    return nullptr;
  }
  *out_key = key;
  return static_cast<TimeSeries*>(ValkeyModule_ModuleTypeGetValue(key));
}

void SignalKeyModified(ValkeyModuleCtx* ctx, ValkeyModuleString* key_str) {
  if (ValkeyModule_SignalModifiedKey && key_str) {
    ValkeyModule_SignalModifiedKey(ctx, key_str);
  }
}

std::string LowerAggName(AggType agg) {
  std::string s = AggTypeName(agg);
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// Applies flushed compaction samples (and delete ranges from TS.DEL) to destination keys in the same DB.
void ApplyCompactionFlushes(ValkeyModuleCtx* ctx, ValkeyModuleString* source,
                            const std::vector<CompactionFlush>& flushes) {
  const auto src_name = StrFromArg(source);
  auto* skey = ValkeyModule_OpenKey(ctx, source, VALKEYMODULE_WRITE);
  auto* src = ValkeyModule_ModuleTypeGetType(skey) == TsModuleType
                  ? static_cast<TimeSeries*>(ValkeyModule_ModuleTypeGetValue(skey)) : nullptr;
  bool src_mutated = false;
  for (const auto& fl : flushes) {
    if (!src) break;
    ValkeyModuleString* dkey_str = ValkeyModule_CreateString(ctx, fl.dest_key.data(), fl.dest_key.size());
    ValkeyModuleKey* dkey = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, dkey_str, VALKEYMODULE_WRITE));
    auto* dst = ValkeyModule_ModuleTypeGetType(dkey) == TsModuleType
                    ? static_cast<TimeSeries*>(ValkeyModule_ModuleTypeGetValue(dkey)) : nullptr;
    if (dst && dst != src && dst->HasSourceKey() && dst->SourceKey() == src_name) {
      if (fl.is_delete) {
        uint64_t del_n = dst->DeleteRange(fl.bucket_ts, fl.delete_end_ts, nullptr, &fl);
        if (del_n > 0) {
          GetTsMetrics().compactions_deleted.fetch_add(del_n, std::memory_order_relaxed);
          SignalKeyModified(ctx, dkey_str);
        }
      } else {
        GetTsMetrics().compactions_attempted.fetch_add(1, std::memory_order_relaxed);
        bool dst_mod = false;
        AddStatus dst_st = dst->AddSample(fl.bucket_ts, fl.value, DuplicatePolicy::kLast, nullptr, &dst_mod);
        if (dst_st == AddStatus::kOk) {
          GetTsMetrics().compactions_flushed.fetch_add(1, std::memory_order_relaxed);
          if (dst_mod) SignalKeyModified(ctx, dkey_str);
        } else if (dst_st == AddStatus::kOlderThanRetention) {
          GetTsMetrics().compactions_skipped_retention.fetch_add(1, std::memory_order_relaxed);
        }
      }
    } else {
      if (src->DeleteRule(fl.dest_key)) src_mutated = true;
    }
    ValkeyModule_CloseKey(dkey);
    ValkeyModule_FreeString(ctx, dkey_str);
  }
  ValkeyModule_CloseKey(skey);
  if (src_mutated) SignalKeyModified(ctx, source);
}

// Fetches the open compaction bucket sample for `dest_key` if it has a `source_key` and `latest` is requested.
bool FetchLatestCompactionSample(ValkeyModuleCtx* ctx, const TimeSeries* dst_ts, const std::string& dest_key,
                                 Sample* out) {
  if (!dst_ts || !dst_ts->HasSourceKey()) return false;
  ValkeyModuleString* skey_str =
      ValkeyModule_CreateString(ctx, dst_ts->SourceKey().data(), dst_ts->SourceKey().size());
  ValkeyModuleKey* skey = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, skey_str, VALKEYMODULE_READ));
  bool found = false;
  if (ValkeyModule_KeyType(skey) != VALKEYMODULE_KEYTYPE_EMPTY &&
      ValkeyModule_ModuleTypeGetType(skey) == TsModuleType) {
    const auto* src_ts = static_cast<const TimeSeries*>(ValkeyModule_ModuleTypeGetValue(skey));
    const CompactionRule* rule = src_ts->FindRuleTo(dest_key);
    if (rule) {
      found = rule->GetLatestSample(out);
    }
  }
  ValkeyModule_CloseKey(skey);
  ValkeyModule_FreeString(ctx, skey_str);
  return found;
}

bool IsResp3(ValkeyModuleCtx* ctx) {
  return (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_RESP3) != 0;
}

void ReplyWithSampleValue(ValkeyModuleCtx* ctx, double val, bool is_resp3) {
  if (is_resp3) {
    ValkeyModule_ReplyWithDouble(ctx, val);
    return;
  }
  if (std::isnan(val)) {
    ValkeyModule_ReplyWithSimpleString(ctx, "nan");
    return;
  }
  if (std::isinf(val)) {
    ValkeyModule_ReplyWithSimpleString(ctx, std::signbit(val) ? "-inf" : "inf");
    return;
  }
  if (val == 0.0) {
    ValkeyModule_ReplyWithSimpleString(ctx, std::signbit(val) ? "-0" : "0");
    return;
  }
  char buf[32];
  auto res = std::to_chars(buf, buf + sizeof(buf) - 1, val);
  if (res.ec == std::errc{}) {
    *res.ptr = '\0';
    ValkeyModule_ReplyWithSimpleString(ctx, buf);
  } else {
    ValkeyModule_ReplyWithDouble(ctx, val);
  }
}

void ReplyWithSample(ValkeyModuleCtx* ctx, const Sample& s, bool is_resp3) {
  ValkeyModule_ReplyWithArray(ctx, 2);
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(s.ts));
  ReplyWithSampleValue(ctx, s.val, is_resp3);
}

void ReplyWithSample(ValkeyModuleCtx* ctx, const Sample& s) {
  ReplyWithSample(ctx, s, IsResp3(ctx));
}

void ReplyWithLabels(ValkeyModuleCtx* ctx, const std::vector<Label>& labels, bool with_labels,
                     const std::vector<std::string>& selected_labels, bool is_resp3) {
  if (!with_labels && selected_labels.empty()) {
    if (is_resp3) {
      ValkeyModule_ReplyWithMap(ctx, 0);
    } else {
      ValkeyModule_ReplyWithArray(ctx, 0);
    }
    return;
  }
  if (with_labels) {
    if (is_resp3) {
      ValkeyModule_ReplyWithMap(ctx, static_cast<long>(labels.size()));
      for (const auto& l : labels) {
        ValkeyModule_ReplyWithStringBuffer(ctx, l.key.data(), l.key.size());
        ValkeyModule_ReplyWithStringBuffer(ctx, l.value.data(), l.value.size());
      }
    } else {
      ValkeyModule_ReplyWithArray(ctx, static_cast<long>(labels.size()));
      for (const auto& l : labels) {
        ValkeyModule_ReplyWithArray(ctx, 2);
        ValkeyModule_ReplyWithStringBuffer(ctx, l.key.data(), l.key.size());
        ValkeyModule_ReplyWithStringBuffer(ctx, l.value.data(), l.value.size());
      }
    }
    return;
  }
  auto reply_selected_val = [&](const std::string& sk) {
    auto it = std::lower_bound(labels.begin(), labels.end(), sk,
                               [](const Label& l, const std::string& k) { return l.key < k; });
    if (it != labels.end() && it->key == sk) {
      ValkeyModule_ReplyWithStringBuffer(ctx, it->value.data(), it->value.size());
    } else {
      ValkeyModule_ReplyWithNull(ctx);
    }
  };
  if (is_resp3) {
    std::vector<std::string_view> unique_labels;
    unique_labels.reserve(selected_labels.size());
    std::unordered_set<std::string_view> seen;
    for (const auto& sk : selected_labels) {
      if (seen.insert(sk).second) unique_labels.push_back(sk);
    }
    ValkeyModule_ReplyWithMap(ctx, static_cast<long>(unique_labels.size()));
    for (const auto& sk : unique_labels) {
      ValkeyModule_ReplyWithStringBuffer(ctx, sk.data(), sk.size());
      reply_selected_val(std::string(sk));
    }
  } else {
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(selected_labels.size()));
    for (const auto& sk : selected_labels) {
      ValkeyModule_ReplyWithArray(ctx, 2);
      ValkeyModule_ReplyWithStringBuffer(ctx, sk.data(), sk.size());
      reply_selected_val(sk);
    }
  }
}

enum class SeriesParseMode {
  kCreate,
  kAdd,
  kAlter,
  kIncrDecr,
};

struct ParsedSeriesArgs {
  TimeSeriesOptions opts;
  TimeSeriesAlterOptions alter;
  DuplicatePolicy on_duplicate = DuplicatePolicy::kDefault;
  bool has_ts = false;
  bool is_star = true;
  int64_t ts_val = 0;
};

// Unified option parser shared by TS.CREATE, TS.ADD, TS.ALTER, TS.INCRBY, and TS.DECRBY.
bool ParseSeriesArgs(ValkeyModuleString** argv, int argc, int idx, SeriesParseMode mode, ParsedSeriesArgs* out,
                     std::string* err) {
  const bool allow_encoding = (mode != SeriesParseMode::kAlter);
  const bool allow_dup_policy = (mode == SeriesParseMode::kCreate || mode == SeriesParseMode::kAlter);
  const bool allow_on_duplicate = (mode == SeriesParseMode::kAdd);
  const bool allow_timestamp = (mode == SeriesParseMode::kIncrDecr);

  while (idx < argc) {
    if (allow_timestamp && EqCase(argv[idx], "TIMESTAMP")) {
      if (idx + 1 >= argc || !ParseTimestampArg(argv[idx + 1], &out->ts_val, &out->is_star)) {
        *err = "ERR TSDB: invalid timestamp";
        return false;
      }
      out->has_ts = true;
      idx += 2;
    } else if (EqCase(argv[idx], "RETENTION")) {
      if (idx + 1 >= argc) {
        *err = "ERR TSDB: missing RETENTION value";
        return false;
      }
      long long r = 0;
      if (ValkeyModule_StringToLongLong(argv[idx + 1], &r) != VALKEYMODULE_OK || r < 0) {
        *err = "ERR TSDB: invalid RETENTION value";
        return false;
      }
      out->opts.retention_ms = static_cast<uint64_t>(r);
      out->alter.retention_ms = out->opts.retention_ms;
      idx += 2;
    } else if (allow_encoding && EqCase(argv[idx], "ENCODING")) {
      if (idx + 1 >= argc) {
        *err = "ERR TSDB: missing ENCODING value";
        return false;
      }
      if (EqCase(argv[idx + 1], "COMPRESSED")) {
        out->opts.encoding = ChunkEncoding::kCompressed;
      } else if (EqCase(argv[idx + 1], "UNCOMPRESSED")) {
        out->opts.encoding = ChunkEncoding::kUncompressed;
      } else {
        *err = "ERR TSDB: invalid ENCODING value";
        return false;
      }
      idx += 2;
    } else if (allow_encoding && EqCase(argv[idx], "UNCOMPRESSED")) {
      out->opts.encoding = ChunkEncoding::kUncompressed;
      idx += 1;
    } else if (allow_encoding && EqCase(argv[idx], "COMPRESSED")) {
      out->opts.encoding = ChunkEncoding::kCompressed;
      idx += 1;
    } else if (EqCase(argv[idx], "CHUNK_SIZE")) {
      if (idx + 1 >= argc) {
        *err = "ERR TSDB: missing CHUNK_SIZE value";
        return false;
      }
      long long cs = 0;
      if (ValkeyModule_StringToLongLong(argv[idx + 1], &cs) != VALKEYMODULE_OK ||
          cs < static_cast<long long>(kMinChunkSizeBytes) ||
          cs > static_cast<long long>(kMaxChunkSizeBytes) || (cs % 8 != 0)) {
        *err = "ERR TSDB: CHUNK_SIZE value must be a multiple of 8 in the range [48 .. 1048576]";
        return false;
      }
      out->opts.chunk_size_bytes = static_cast<uint32_t>(cs);
      out->alter.chunk_size_bytes = out->opts.chunk_size_bytes;
      idx += 2;
    } else if (allow_dup_policy && EqCase(argv[idx], "DUPLICATE_POLICY")) {
      DuplicatePolicy dp = DuplicatePolicy::kBlock;
      if (idx + 1 >= argc || !ParseDuplicatePolicy(argv[idx + 1], &dp)) {
        *err = "ERR TSDB: invalid DUPLICATE_POLICY";
        return false;
      }
      out->opts.duplicate_policy = dp;
      out->alter.duplicate_policy = dp;
      idx += 2;
    } else if (allow_on_duplicate && EqCase(argv[idx], "ON_DUPLICATE")) {
      if (idx + 1 >= argc || !ParseDuplicatePolicy(argv[idx + 1], &out->on_duplicate)) {
        *err = "ERR TSDB: invalid ON_DUPLICATE policy";
        return false;
      }
      idx += 2;
    } else if (EqCase(argv[idx], "IGNORE")) {
      if (idx + 2 >= argc) {
        *err = "ERR TSDB: missing IGNORE arguments";
        return false;
      }
      long long tdiff = 0;
      double vdiff = 0.0;
      if (ValkeyModule_StringToLongLong(argv[idx + 1], &tdiff) != VALKEYMODULE_OK || tdiff < 0 ||
          !ParseDoubleArg(argv[idx + 2], &vdiff) || vdiff < 0.0 || std::isnan(vdiff)) {
        *err = "ERR TSDB: invalid IGNORE arguments";
        return false;
      }
      out->opts.ignore_max_time_diff = static_cast<uint64_t>(tdiff);
      out->opts.ignore_max_val_diff = vdiff;
      out->alter.ignore_max_time_diff = out->opts.ignore_max_time_diff;
      out->alter.ignore_max_val_diff = out->opts.ignore_max_val_diff;
      idx += 3;
    } else if (EqCase(argv[idx], "LABELS")) {
      idx++;
      out->opts.labels.clear();
      if ((argc - idx) % 2 != 0) {
        *err = "ERR TSDB: LABELS must have an even number of arguments";
        return false;
      }
      while (idx + 1 < argc) {
        out->opts.labels.push_back(Label{StrFromArg(argv[idx]), StrFromArg(argv[idx + 1])});
        idx += 2;
      }
      out->alter.labels = out->opts.labels;
    } else {
      *err = "ERR TSDB: syntax error";
      return false;
    }
  }
  return true;
}

// Opens an existing TimeSeries key or auto-creates one with `opts`.
// On failure, replies with an error and returns nullptr (with key closed).
TimeSeries* OpenOrCreateTs(ValkeyModuleCtx* ctx, ValkeyModuleString* key_str, const TimeSeriesOptions& opts,
                           ValkeyModuleKey** out_key, bool* out_created) {
  *out_created = false;
  ValkeyModuleKey* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, key_str, VALKEYMODULE_WRITE));
  int ktype = ValkeyModule_KeyType(key);
  if (ktype == VALKEYMODULE_KEYTYPE_EMPTY) {
    TimeSeries* ts = TimeSeries::Create(opts);
    if (!ts) {
      ValkeyModule_CloseKey(key);
      ValkeyModule_ReplyWithError(ctx, "ERR TSDB: out of memory");
      return nullptr;
    }
    ValkeyModule_ModuleTypeSetValue(key, TsModuleType, ts);
    *out_key = key;
    *out_created = true;
    return ts;
  }
  if (ValkeyModule_ModuleTypeGetType(key) != TsModuleType) {
    ValkeyModule_CloseKey(key);
    ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    return nullptr;
  }
  *out_key = key;
  return static_cast<TimeSeries*>(ValkeyModule_ModuleTypeGetValue(key));
}

// ============================================================================
// TS.CREATE
// ============================================================================
int TsCreateCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);

  ParsedSeriesArgs parsed;
  parsed.opts = DefaultOptionsFromConfig();
  std::string err;
  if (!ParseSeriesArgs(argv, argc, 2, SeriesParseMode::kCreate, &parsed, &err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }

  ValkeyModuleKey* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: key already exists");
  }

  TimeSeries* ts = TimeSeries::Create(parsed.opts);
  if (!ts) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: out of memory");
  }

  ValkeyModule_ModuleTypeSetValue(key, TsModuleType, ts);
  ValkeyModule_CloseKey(key);
  SignalKeyModified(ctx, argv[1]);

  int dbid = ValkeyModule_GetSelectedDb(ctx);
  LabelIndexManager::Instance().GetDb(dbid).Upsert(StrFromArg(argv[1]), ts->Labels());

  ReplicateCreate(ctx, argv, argc, parsed.opts);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// ============================================================================
// TS.ALTER
// ============================================================================
int TsAlterCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);

  ParsedSeriesArgs parsed;
  std::string err;
  if (!ParseSeriesArgs(argv, argc, 2, SeriesParseMode::kAlter, &parsed, &err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }

  ValkeyModuleKey* key = nullptr;
  TimeSeries* ts = OpenExistingTs(ctx, argv[1], VALKEYMODULE_WRITE, &key);
  if (!ts) return VALKEYMODULE_OK;

  ts->Alter(parsed.alter);
  if (parsed.alter.labels.has_value()) {
    int dbid = ValkeyModule_GetSelectedDb(ctx);
    LabelIndexManager::Instance().GetDb(dbid).Upsert(StrFromArg(argv[1]), ts->Labels());
  }
  ValkeyModule_CloseKey(key);
  SignalKeyModified(ctx, argv[1]);

  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// ============================================================================
// TS.ADD
// ============================================================================
int TsAddCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);

  int64_t ts_val = 0;
  bool is_star = false;
  if (!ParseTimestampArg(argv[2], &ts_val, &is_star)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: invalid timestamp");
  }
  double val = 0.0;
  if (!ParseDoubleArg(argv[3], &val)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: invalid value");
  }

  ParsedSeriesArgs parsed;
  parsed.opts = DefaultOptionsFromConfig();
  std::string err;
  if (!ParseSeriesArgs(argv, argc, 4, SeriesParseMode::kAdd, &parsed, &err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }

  ValkeyModuleKey* key = nullptr;
  bool created = false;
  TimeSeries* ts = OpenOrCreateTs(ctx, argv[1], parsed.opts, &key, &created);
  if (!ts) return VALKEYMODULE_OK;

  std::vector<CompactionFlush> flushes;
  bool modified = false;
  AddStatus st = ts->AddSample(ts_val, val, parsed.on_duplicate, &flushes, &modified);
  if (st == AddStatus::kIgnored) ts_val = ts->LastTimestamp();
  if (created && st != AddStatus::kOk && st != AddStatus::kIgnored) {
    ValkeyModule_DeleteKey(key);
    ValkeyModule_CloseKey(key);
  } else {
    if (created) {
      int dbid = ValkeyModule_GetSelectedDb(ctx);
      LabelIndexManager::Instance().GetDb(dbid).Upsert(StrFromArg(argv[1]), ts->Labels());
    }
    ValkeyModule_CloseKey(key);
    if (created || modified) {
      SignalKeyModified(ctx, argv[1]);
    }
  }

  if (st == AddStatus::kDuplicateBlocked) {
    return ValkeyModule_ReplyWithError(
        ctx, "ERR TSDB: Error at upsert, update is not supported when DUPLICATE_POLICY is set to BLOCK mode");
  }
  if (st == AddStatus::kOlderThanRetention) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: Timestamp is older than retention");
  }
  if (st == AddStatus::kOutOfMemory) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: out of memory");
  }

  if (!flushes.empty()) {
    ApplyCompactionFlushes(ctx, argv[1], flushes);
  }

  GetTsMetrics().adds_executed.fetch_add(1, std::memory_order_relaxed);

  // Skip replication if ignored on an existing key (no-op).
  if (created || st != AddStatus::kIgnored) {
    // Deterministic replication: replace '*' with concrete timestamp!
    if (created) {
      ReplicateCreate(ctx, argv, argc, parsed.opts);
      ValkeyModule_Replicate(ctx, "TS.ADD", "sls", argv[1], static_cast<long long>(ts_val), argv[3]);
    } else if (is_star) {
      std::vector<ValkeyModuleString*> rep_args;
      rep_args.reserve(static_cast<size_t>(argc - 1));
      ValkeyModuleString* ts_str = ValkeyModule_CreateStringFromLongLong(ctx, static_cast<long long>(ts_val));
      rep_args.push_back(argv[1]);
      rep_args.push_back(ts_str);
      for (int i = 3; i < argc; i++) rep_args.push_back(argv[i]);
      ValkeyModule_Replicate(ctx, "TS.ADD", "v", rep_args.data(), rep_args.size());
      ValkeyModule_FreeString(ctx, ts_str);
    } else {
      ValkeyModule_ReplicateVerbatim(ctx);
    }
  }

  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ts_val));
}

// ============================================================================
// TS.MADD
// ============================================================================
int TsMaddCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4 || ((argc - 1) % 3) != 0) return ValkeyModule_WrongArity(ctx);

  int count = (argc - 1) / 3;
  ValkeyModule_ReplyWithArray(ctx, count);

  std::vector<ValkeyModuleString*> rep_args;
  std::vector<ValkeyModuleString*> owned_strs;
  rep_args.reserve(static_cast<size_t>(argc - 1));
  bool any_succeeded = false;

  for (int i = 0; i < count; i++) {
    ValkeyModuleString* key_arg = argv[1 + i * 3];
    ValkeyModuleString* ts_arg = argv[2 + i * 3];
    ValkeyModuleString* val_arg = argv[3 + i * 3];

    int64_t ts_val = 0;
    bool is_star = false;
    double val = 0.0;
    if (!ParseTimestampArg(ts_arg, &ts_val, &is_star)) {
      ValkeyModule_ReplyWithError(ctx, "ERR TSDB: invalid timestamp");
      continue;
    }
    if (!ParseDoubleArg(val_arg, &val)) {
      ValkeyModule_ReplyWithError(ctx, "ERR TSDB: invalid value");
      continue;
    }

    ValkeyModuleKey* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, key_arg, VALKEYMODULE_WRITE));
    int ktype = ValkeyModule_KeyType(key);
    if (ktype == VALKEYMODULE_KEYTYPE_EMPTY) {
      ValkeyModule_CloseKey(key);
      ValkeyModule_ReplyWithError(ctx, "ERR TSDB: the key does not exist");
      continue;
    }
    if (ValkeyModule_ModuleTypeGetType(key) != TsModuleType) {
      ValkeyModule_CloseKey(key);
      ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
      continue;
    }

    auto* ts = static_cast<TimeSeries*>(ValkeyModule_ModuleTypeGetValue(key));
    std::vector<CompactionFlush> flushes;
    bool modified = false;
    AddStatus st = ts->AddSample(ts_val, val, DuplicatePolicy::kDefault, &flushes, &modified);
    if (st == AddStatus::kIgnored) {
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->LastTimestamp()));
      ValkeyModule_CloseKey(key);
      continue;
    }
    ValkeyModule_CloseKey(key);
    if (modified) {
      SignalKeyModified(ctx, key_arg);
    }

    if (st == AddStatus::kDuplicateBlocked) {
      ValkeyModule_ReplyWithError(
          ctx, "ERR TSDB: Error at upsert, update is not supported when DUPLICATE_POLICY is set to BLOCK mode");
      continue;
    }
    if (st == AddStatus::kOlderThanRetention) {
      ValkeyModule_ReplyWithError(ctx, "ERR TSDB: Timestamp is older than retention");
      continue;
    }
    if (st == AddStatus::kOutOfMemory) {
      ValkeyModule_ReplyWithError(ctx, "ERR TSDB: out of memory");
      continue;
    }

    if (!flushes.empty()) {
      ApplyCompactionFlushes(ctx, key_arg, flushes);
    }

    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ts_val));
    any_succeeded = true;

    rep_args.push_back(key_arg);
    if (is_star) {
      ValkeyModuleString* s = ValkeyModule_CreateStringFromLongLong(ctx, static_cast<long long>(ts_val));
      owned_strs.push_back(s);
      rep_args.push_back(s);
    } else {
      rep_args.push_back(ts_arg);
    }
    rep_args.push_back(val_arg);
  }

  GetTsMetrics().madds_executed.fetch_add(1, std::memory_order_relaxed);
  if (any_succeeded) {
    ValkeyModule_Replicate(ctx, "TS.MADD", "v", rep_args.data(), rep_args.size());
  }
  for (auto* s : owned_strs) ValkeyModule_FreeString(ctx, s);
  return VALKEYMODULE_OK;
}

// ============================================================================
// TS.INCRBY / TS.DECRBY
// ============================================================================
int TsIncrDecrCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, bool is_decr) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  double delta = 0.0;
  if (!ParseDoubleArg(argv[2], &delta) || std::isnan(delta)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: invalid value");
  }
  if (is_decr) delta = -delta;

  ParsedSeriesArgs parsed;
  parsed.opts = DefaultOptionsFromConfig();
  parsed.ts_val = static_cast<int64_t>(ValkeyModule_Milliseconds());
  std::string err;
  if (!ParseSeriesArgs(argv, argc, 3, SeriesParseMode::kIncrDecr, &parsed, &err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }

  ValkeyModuleKey* key = nullptr;
  bool created = false;
  TimeSeries* ts = OpenOrCreateTs(ctx, argv[1], parsed.opts, &key, &created);
  if (!ts) return VALKEYMODULE_OK;

  int64_t ts_val = parsed.ts_val;
  if (!ts->Empty()) {
    if (!parsed.has_ts || parsed.is_star) {
      if (ts_val < ts->LastTimestamp()) ts_val = ts->LastTimestamp();
    } else if (ts_val < ts->LastTimestamp()) {
      ValkeyModule_CloseKey(key);
      return ValkeyModule_ReplyWithError(
          ctx, "ERR TSDB: Timestamp must be equal to or higher than the maximum existing timestamp");
    }
  }

  double new_val = (ts->Empty() ? 0.0 : ts->LastValue()) + delta;
  std::vector<CompactionFlush> flushes;
  bool modified = false;
  AddStatus st = ts->AddSample(ts_val, new_val, DuplicatePolicy::kLast, &flushes, &modified);
  if (st == AddStatus::kIgnored) ts_val = ts->LastTimestamp();
  if (st != AddStatus::kOk && st != AddStatus::kIgnored) {
    if (created) ValkeyModule_DeleteKey(key);
    ValkeyModule_CloseKey(key);
    if (st == AddStatus::kOlderThanRetention) {
      return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: Timestamp is older than retention");
    }
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: out of memory");
  }
  if (created) {
    int dbid = ValkeyModule_GetSelectedDb(ctx);
    LabelIndexManager::Instance().GetDb(dbid).Upsert(StrFromArg(argv[1]), ts->Labels());
  }
  ValkeyModule_CloseKey(key);
  if (created || modified) {
    SignalKeyModified(ctx, argv[1]);
  }

  if (!flushes.empty()) ApplyCompactionFlushes(ctx, argv[1], flushes);

  // Deterministic replication with resolved concrete timestamp (never strip inside LABELS)
  const char* cmd_name = is_decr ? "TS.DECRBY" : "TS.INCRBY";
  if (created) {
    ReplicateCreate(ctx, argv, argc, parsed.opts);
    ValkeyModule_Replicate(ctx, cmd_name, "sscl", argv[1], argv[2], "TIMESTAMP", static_cast<long long>(ts_val));
  } else if (st != AddStatus::kIgnored) {
    std::vector<ValkeyModuleString*> rep_args;
    ValkeyModuleString* kw_ts = ValkeyModule_CreateString(ctx, "TIMESTAMP", 9);
    ValkeyModuleString* ts_str = ValkeyModule_CreateStringFromLongLong(ctx, static_cast<long long>(ts_val));
    rep_args.push_back(argv[1]);
    rep_args.push_back(argv[2]);
    rep_args.push_back(kw_ts);
    rep_args.push_back(ts_str);
    bool in_labels = false;
    for (int i = 3; i < argc; i++) {
      if (!in_labels && EqCase(argv[i], "LABELS")) {
        in_labels = true;
        rep_args.push_back(argv[i]);
        continue;
      }
      if (!in_labels && EqCase(argv[i], "TIMESTAMP")) {
        i++;
        continue;
      }
      rep_args.push_back(argv[i]);
    }
    ValkeyModule_Replicate(ctx, cmd_name, "v", rep_args.data(), rep_args.size());
    ValkeyModule_FreeString(ctx, kw_ts);
    ValkeyModule_FreeString(ctx, ts_str);
  }

  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ts_val));
}

int TsIncrByCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return TsIncrDecrCmd(ctx, argv, argc, false);
}

int TsDecrByCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return TsIncrDecrCmd(ctx, argv, argc, true);
}

// ============================================================================
// TS.DEL
// ============================================================================
int TsDelCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 4) return ValkeyModule_WrongArity(ctx);

  int64_t from_ts = 0, to_ts = 0;
  if (!ParseRangeBound(argv[2], &from_ts, true) || !ParseRangeBound(argv[3], &to_ts, false)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: invalid timestamp");
  }

  ValkeyModuleKey* key = nullptr;
  TimeSeries* ts = OpenExistingTs(ctx, argv[1], VALKEYMODULE_WRITE, &key);
  if (!ts) return VALKEYMODULE_OK;

  std::vector<CompactionFlush> flushes;
  uint64_t deleted = ts->DeleteRange(from_ts, to_ts, &flushes);
  ValkeyModule_CloseKey(key);

  if (deleted > 0) {
    SignalKeyModified(ctx, argv[1]);
    if (!flushes.empty()) {
      ApplyCompactionFlushes(ctx, argv[1], flushes);
    }
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(deleted));
}

// ============================================================================
// TS.GET
// ============================================================================
int TsGetCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2 || argc > 3) return ValkeyModule_WrongArity(ctx);
  bool latest = false;
  if (argc == 3) {
    if (!EqCase(argv[2], "LATEST")) return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: syntax error");
    latest = true;
  }

  ValkeyModuleKey* key = nullptr;
  TimeSeries* ts = OpenExistingTs(ctx, argv[1], VALKEYMODULE_READ, &key);
  if (!ts) return VALKEYMODULE_OK;

  Sample latest_comp;
  bool has_latest_comp = latest && FetchLatestCompactionSample(ctx, ts, StrFromArg(argv[1]), &latest_comp);
  Sample last;
  bool has_last = ts->GetLastSample(&last);
  ValkeyModule_CloseKey(key);

  if (has_latest_comp && (!has_last || latest_comp.ts >= last.ts)) {
    ReplyWithSample(ctx, latest_comp);
    return VALKEYMODULE_OK;
  }
  if (!has_last) {
    return ValkeyModule_ReplyWithArray(ctx, 0);
  }
  ReplyWithSample(ctx, last);
  return VALKEYMODULE_OK;
}

// ============================================================================
// TS.MGET
// ============================================================================
// Label filters resolve keys dynamically. Filter before opening any series,
// calculating reply lengths, or collecting GROUPBY sources and samples.
static void KeepReadableSeries(ValkeyModuleCtx* ctx, std::vector<std::string>& keys) {
  gemini::KeyAcl acl(ctx);
  std::erase_if(keys, [&](const std::string& key) {
    return IsTsSlotImporting(key) || !acl.Allows(key, VALKEYMODULE_CMD_KEY_ACCESS);
  });
}

int TsMgetCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  bool latest = false;
  bool with_labels = false;
  bool has_selected_labels = false;
  std::vector<std::string> selected_labels;
  std::vector<LabelFilter> filters;

  int idx = 1;
  bool saw_filter = false;
  while (idx < argc) {
    if (EqCase(argv[idx], "LATEST")) {
      latest = true;
      idx++;
    } else if (EqCase(argv[idx], "WITHLABELS")) {
      if (has_selected_labels) {
        return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: WITHLABELS and SELECTED_LABELS are mutually exclusive");
      }
      with_labels = true;
      idx++;
    } else if (EqCase(argv[idx], "SELECTED_LABELS")) {
      if (with_labels) {
        return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: WITHLABELS and SELECTED_LABELS are mutually exclusive");
      }
      has_selected_labels = true;
      idx++;
      size_t added = 0;
      while (idx < argc && !EqCase(argv[idx], "FILTER") && !EqCase(argv[idx], "LATEST") &&
             !EqCase(argv[idx], "WITHLABELS") && !EqCase(argv[idx], "SELECTED_LABELS")) {
        selected_labels.push_back(StrFromArg(argv[idx]));
        idx++;
        added++;
      }
      if (added == 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: missing SELECTED_LABELS arguments");
      }
    } else if (EqCase(argv[idx], "FILTER")) {
      saw_filter = true;
      idx++;
      while (idx < argc) {
        LabelFilter f;
        if (!ParseFilterExpr(StrFromArg(argv[idx]), &f)) {
          return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: failed parsing labels");
        }
        filters.push_back(std::move(f));
        idx++;
      }
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: syntax error");
    }
  }

  if (!saw_filter || filters.empty()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: please provide at least one matcher");
  }

  int dbid = ValkeyModule_GetSelectedDb(ctx);
  std::vector<std::string> matched_keys;
  if (!LabelIndexManager::Instance().GetDb(dbid).Query(filters, &matched_keys)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: please provide at least one matcher");
  }
  KeepReadableSeries(ctx, matched_keys);

  struct MgetItem {
    std::string key;
    std::vector<Label> labels;
    bool has_sample = false;
    Sample sample;
  };
  std::vector<MgetItem> items;
  items.reserve(matched_keys.size());

  for (const auto& k : matched_keys) {
    ValkeyModuleString* kstr = ValkeyModule_CreateString(ctx, k.data(), k.size());
    ValkeyModuleKey* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, kstr, VALKEYMODULE_READ));
    if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY &&
        ValkeyModule_ModuleTypeGetType(key) == TsModuleType) {
      const auto* ts = static_cast<const TimeSeries*>(ValkeyModule_ModuleTypeGetValue(key));
      MgetItem item;
      item.key = k;
      if (with_labels || !selected_labels.empty()) item.labels = ts->Labels();
      Sample last;
      bool has_last = ts->GetLastSample(&last);
      Sample latest_comp;
      bool has_comp = latest && FetchLatestCompactionSample(ctx, ts, k, &latest_comp);
      if (has_comp && (!has_last || latest_comp.ts >= last.ts)) {
        item.has_sample = true;
        item.sample = latest_comp;
      } else if (has_last) {
        item.has_sample = true;
        item.sample = last;
      }
      items.push_back(std::move(item));
    }
    ValkeyModule_CloseKey(key);
    ValkeyModule_FreeString(ctx, kstr);
  }

  bool is_resp3 = IsResp3(ctx);
  if (is_resp3) {
    ValkeyModule_ReplyWithMap(ctx, static_cast<long>(items.size()));
    for (const auto& item : items) {
      ValkeyModule_ReplyWithStringBuffer(ctx, item.key.data(), item.key.size());
      ValkeyModule_ReplyWithArray(ctx, 2);
      ReplyWithLabels(ctx, item.labels, with_labels, selected_labels, true);
      if (item.has_sample) {
        ReplyWithSample(ctx, item.sample);
      } else {
        ValkeyModule_ReplyWithArray(ctx, 0);
      }
    }
  } else {
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(items.size()));
    for (const auto& item : items) {
      ValkeyModule_ReplyWithArray(ctx, 3);
      ValkeyModule_ReplyWithStringBuffer(ctx, item.key.data(), item.key.size());
      ReplyWithLabels(ctx, item.labels, with_labels, selected_labels, false);
      if (item.has_sample) {
        ReplyWithSample(ctx, item.sample);
      } else {
        ValkeyModule_ReplyWithArray(ctx, 0);
      }
    }
  }
  return VALKEYMODULE_OK;
}

struct MultiRangeOptions {
  bool with_labels = false;
  std::vector<std::string> selected_labels;
  std::vector<LabelFilter> filters;
  bool has_groupby = false;
  std::string groupby_label;
  AggType reducer = AggType::kNone;
};

// ============================================================================
// Common Range Option Parser (shared by RANGE / REVRANGE / MRANGE / MREVRANGE)
// ============================================================================
bool ParseRangeOptions(ValkeyModuleString** argv, int argc, int idx, RangeQueryOptions* opts, MultiRangeOptions* multi,
                       std::string* err) {
  const bool is_multi = (multi != nullptr);
  bool saw_filter = false;
  bool has_align = false;
  bool has_selected_labels = false;
  while (idx < argc) {
    if (EqCase(argv[idx], "LATEST")) {
      opts->latest = true;
      idx++;
    } else if (EqCase(argv[idx], "FILTER_BY_TS")) {
      idx++;
      opts->has_filter_by_ts = true;
      size_t added = 0;
      while (idx < argc) {
        long long t = 0;
        if (ValkeyModule_StringToLongLong(argv[idx], &t) != VALKEYMODULE_OK) break;
        opts->filter_ts.push_back(static_cast<int64_t>(t));
        idx++;
        added++;
      }
      if (added == 0) {
        *err = "ERR TSDB: missing FILTER_BY_TS arguments";
        return false;
      }
      std::sort(opts->filter_ts.begin(), opts->filter_ts.end());
    } else if (EqCase(argv[idx], "FILTER_BY_VALUE")) {
      if (idx + 2 >= argc) {
        *err = "ERR TSDB: missing FILTER_BY_VALUE arguments";
        return false;
      }
      if (!ParseDoubleArg(argv[idx + 1], &opts->filter_min_val) ||
          !ParseDoubleArg(argv[idx + 2], &opts->filter_max_val)) {
        *err = "ERR TSDB: invalid FILTER_BY_VALUE arguments";
        return false;
      }
      opts->has_filter_by_value = true;
      idx += 3;
    } else if (is_multi && EqCase(argv[idx], "WITHLABELS")) {
      if (has_selected_labels) {
        *err = "ERR TSDB: WITHLABELS and SELECTED_LABELS are mutually exclusive";
        return false;
      }
      multi->with_labels = true;
      idx++;
    } else if (is_multi && EqCase(argv[idx], "SELECTED_LABELS")) {
      if (multi->with_labels) {
        *err = "ERR TSDB: WITHLABELS and SELECTED_LABELS are mutually exclusive";
        return false;
      }
      has_selected_labels = true;
      idx++;
      size_t added = 0;
      while (idx < argc && !EqCase(argv[idx], "FILTER") && !EqCase(argv[idx], "COUNT") &&
             !EqCase(argv[idx], "ALIGN") && !EqCase(argv[idx], "AGGREGATION") &&
             !EqCase(argv[idx], "GROUPBY") && !EqCase(argv[idx], "LATEST") &&
             !EqCase(argv[idx], "WITHLABELS") && !EqCase(argv[idx], "SELECTED_LABELS") &&
             !EqCase(argv[idx], "FILTER_BY_TS") && !EqCase(argv[idx], "FILTER_BY_VALUE")) {
        multi->selected_labels.push_back(StrFromArg(argv[idx]));
        idx++;
        added++;
      }
      if (added == 0) {
        *err = "ERR TSDB: missing SELECTED_LABELS arguments";
        return false;
      }
    } else if (EqCase(argv[idx], "COUNT")) {
      if (idx + 1 >= argc) {
        *err = "ERR TSDB: missing COUNT value";
        return false;
      }
      long long c = 0;
      if (ValkeyModule_StringToLongLong(argv[idx + 1], &c) != VALKEYMODULE_OK || c < 0) {
        *err = "ERR TSDB: invalid COUNT value";
        return false;
      }
      opts->has_count_limit = true;
      opts->count_limit = static_cast<uint64_t>(c);
      idx += 2;
    } else if (EqCase(argv[idx], "ALIGN")) {
      if (idx + 1 >= argc) {
        *err = "ERR TSDB: missing ALIGN value";
        return false;
      }
      has_align = true;
      if (EqCase(argv[idx + 1], "-") || EqCase(argv[idx + 1], "start")) {
        opts->align_mode = AlignMode::kStart;
      } else if (EqCase(argv[idx + 1], "+") || EqCase(argv[idx + 1], "end")) {
        opts->align_mode = AlignMode::kEnd;
      } else {
        long long a = 0;
        if (ValkeyModule_StringToLongLong(argv[idx + 1], &a) != VALKEYMODULE_OK) {
          *err = "ERR TSDB: invalid ALIGN value";
          return false;
        }
        opts->align_mode = AlignMode::kExplicit;
        opts->align_ts = static_cast<int64_t>(a);
      }
      idx += 2;
    } else if (EqCase(argv[idx], "AGGREGATION")) {
      if (idx + 2 >= argc) {
        *err = "ERR TSDB: missing AGGREGATION arguments";
        return false;
      }
      if (!ParseAggType(argv[idx + 1], &opts->agg_type, true)) {
        *err = "ERR TSDB: unknown aggregation type";
        return false;
      }
      long long dur = 0;
      if (ValkeyModule_StringToLongLong(argv[idx + 2], &dur) != VALKEYMODULE_OK || dur <= 0) {
        *err = "ERR TSDB: invalid bucket duration";
        return false;
      }
      opts->bucket_duration = static_cast<int64_t>(dur);
      idx += 3;
      // Optional BUCKETTIMESTAMP and EMPTY right after AGGREGATION
      while (idx < argc) {
        if (EqCase(argv[idx], "BUCKETTIMESTAMP")) {
          if (idx + 1 >= argc) {
            *err = "ERR TSDB: missing BUCKETTIMESTAMP value";
            return false;
          }
          if (EqCase(argv[idx + 1], "-") || EqCase(argv[idx + 1], "low")) {
            opts->bucket_ts_align = BucketTsAlign::kStart;
          } else if (EqCase(argv[idx + 1], "+") || EqCase(argv[idx + 1], "high")) {
            opts->bucket_ts_align = BucketTsAlign::kEnd;
          } else if (EqCase(argv[idx + 1], "~") || EqCase(argv[idx + 1], "mid")) {
            opts->bucket_ts_align = BucketTsAlign::kMid;
          } else {
            *err = "ERR TSDB: invalid BUCKETTIMESTAMP value";
            return false;
          }
          idx += 2;
        } else if (EqCase(argv[idx], "EMPTY")) {
          opts->report_empty = true;
          idx++;
        } else {
          break;
        }
      }
    } else if (is_multi && EqCase(argv[idx], "FILTER")) {
      saw_filter = true;
      idx++;
      while (idx < argc && !EqCase(argv[idx], "GROUPBY")) {
        LabelFilter f;
        if (!ParseFilterExpr(StrFromArg(argv[idx]), &f)) {
          *err = "ERR TSDB: failed parsing labels";
          return false;
        }
        multi->filters.push_back(std::move(f));
        idx++;
      }
    } else if (is_multi && EqCase(argv[idx], "GROUPBY")) {
      if (idx + 3 >= argc || !EqCase(argv[idx + 2], "REDUCE")) {
        *err = "ERR TSDB: invalid GROUPBY REDUCE syntax";
        return false;
      }
      multi->has_groupby = true;
      multi->groupby_label = StrFromArg(argv[idx + 1]);
      if (!ParseAggType(argv[idx + 3], &multi->reducer, false)) {
        *err = "ERR TSDB: invalid REDUCE aggregation type";
        return false;
      }
      idx += 4;
    } else {
      *err = "ERR TSDB: syntax error";
      return false;
    }
  }

  if (has_align && opts->agg_type == AggType::kNone) {
    *err = "ERR TSDB: ALIGN cannot be specified without AGGREGATION";
    return false;
  }
  const int bound = is_multi ? 1 : 2;
  if ((opts->align_mode == AlignMode::kStart && EqCase(argv[bound], "-")) ||
      (opts->align_mode == AlignMode::kEnd && EqCase(argv[bound + 1], "+"))) {
    *err = "ERR TSDB: ALIGN requires a finite matching range bound";
    return false;
  }
  if (is_multi && (!saw_filter || multi->filters.empty())) {
    *err = "ERR TSDB: please provide at least one matcher";
    return false;
  }
  return true;
}

void ReplyMrangeEntry(ValkeyModuleCtx* ctx, const std::string& key, const std::vector<Label>& labels,
                      const std::vector<Sample>& samples, bool with_labels,
                      const std::vector<std::string>& selected_labels, AggType agg_type, bool is_resp3) {
  if (is_resp3) {
    ValkeyModule_ReplyWithStringBuffer(ctx, key.data(), key.size());
    ValkeyModule_ReplyWithArray(ctx, 3);
    ReplyWithLabels(ctx, labels, with_labels, selected_labels, true);
    if (agg_type != AggType::kNone) {
      std::string agg_lower = LowerAggName(agg_type);
      ValkeyModule_ReplyWithMap(ctx, 1);
      ValkeyModule_ReplyWithSimpleString(ctx, "aggregators");
      ValkeyModule_ReplyWithArray(ctx, 1);
      ValkeyModule_ReplyWithStringBuffer(ctx, agg_lower.data(), agg_lower.size());
    } else {
      ValkeyModule_ReplyWithMap(ctx, 0);
    }
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(samples.size()));
    for (const auto& s : samples) ReplyWithSample(ctx, s, true);
  } else {
    ValkeyModule_ReplyWithArray(ctx, 3);
    ValkeyModule_ReplyWithStringBuffer(ctx, key.data(), key.size());
    ReplyWithLabels(ctx, labels, with_labels, selected_labels, false);
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(samples.size()));
    for (const auto& s : samples) ReplyWithSample(ctx, s, false);
  }
}

void ReplyMrangeGroupEntryResp3(ValkeyModuleCtx* ctx, const std::string& gkey, const std::vector<Label>& labels,
                                const std::string& reducer_lower, const std::vector<std::string>& sources,
                                const std::vector<Sample>& samples, bool with_labels,
                                const std::vector<std::string>& selected_labels) {
  ValkeyModule_ReplyWithStringBuffer(ctx, gkey.data(), gkey.size());
  ValkeyModule_ReplyWithArray(ctx, 4);
  ReplyWithLabels(ctx, labels, with_labels, selected_labels, true);
  ValkeyModule_ReplyWithMap(ctx, 1);
  ValkeyModule_ReplyWithSimpleString(ctx, "reducers");
  ValkeyModule_ReplyWithArray(ctx, 1);
  ValkeyModule_ReplyWithStringBuffer(ctx, reducer_lower.data(), reducer_lower.size());
  ValkeyModule_ReplyWithMap(ctx, 1);
  ValkeyModule_ReplyWithSimpleString(ctx, "sources");
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(sources.size()));
  for (const auto& src : sources) {
    ValkeyModule_ReplyWithStringBuffer(ctx, src.data(), src.size());
  }
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(samples.size()));
  for (const auto& s : samples) ReplyWithSample(ctx, s, true);
}

// ============================================================================
// TS.RANGE / TS.REVRANGE
// ============================================================================
int TsRangeCommonCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, bool reverse) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);

  RangeQueryOptions opts;
  opts.reverse = reverse;
  if (!ParseRangeBound(argv[2], &opts.from_ts, true) || !ParseRangeBound(argv[3], &opts.to_ts, false)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: invalid timestamp");
  }

  std::string err;
  if (!ParseRangeOptions(argv, argc, 4, &opts, nullptr, &err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }

  ValkeyModuleKey* key = nullptr;
  TimeSeries* ts = OpenExistingTs(ctx, argv[1], VALKEYMODULE_READ, &key);
  if (!ts) return VALKEYMODULE_OK;

  Sample latest_comp;
  const Sample* latest_ptr = nullptr;
  if (opts.latest && FetchLatestCompactionSample(ctx, ts, StrFromArg(argv[1]), &latest_comp)) {
    latest_ptr = &latest_comp;
  }

  const bool is_resp3 = IsResp3(ctx);
  GetTsMetrics().ranges_executed.fetch_add(1, std::memory_order_relaxed);
  std::vector<Sample> samples;
  ExecuteRangeQuery(*ts, opts, latest_ptr, &samples);
  ValkeyModule_CloseKey(key);

  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(samples.size()));
  for (const auto& s : samples) {
    ReplyWithSample(ctx, s, is_resp3);
  }
  return VALKEYMODULE_OK;
}

int TsRangeCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return TsRangeCommonCmd(ctx, argv, argc, false);
}

int TsRevRangeCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return TsRangeCommonCmd(ctx, argv, argc, true);
}

// ============================================================================
// TS.MRANGE / TS.MREVRANGE
// ============================================================================
int TsMrangeCommonCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, bool reverse) {
  if (argc < 5) return ValkeyModule_WrongArity(ctx);

  RangeQueryOptions opts;
  opts.reverse = reverse;
  if (!ParseRangeBound(argv[1], &opts.from_ts, true) || !ParseRangeBound(argv[2], &opts.to_ts, false)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: invalid timestamp");
  }

  MultiRangeOptions multi;
  std::string err;
  if (!ParseRangeOptions(argv, argc, 3, &opts, &multi, &err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }

  int dbid = ValkeyModule_GetSelectedDb(ctx);
  std::vector<std::string> matched_keys;
  if (!LabelIndexManager::Instance().GetDb(dbid).Query(multi.filters, &matched_keys)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: please provide at least one matcher");
  }
  KeepReadableSeries(ctx, matched_keys);

  GetTsMetrics().mranges_executed.fetch_add(1, std::memory_order_relaxed);

  const bool want_labels = multi.with_labels || !multi.selected_labels.empty();
  const bool is_resp3 = IsResp3(ctx);

  if (multi.has_groupby) {
    GroupExpansionBudget budget;
    RangeQueryOptions budget_opts = opts;
    budget_opts.has_count_limit = false;
    budget_opts.group_budget = &budget;

    // For GROUPBY REDUCE:
    // 1. Validate the #61 EMPTY expansion budget in O(log B) per series before materializing buckets.
    // 2. Skip missing (NaN) empty buckets so they never pollute reductions.
    // 3. Since every non-missing series bucket enters the group's timestamp union, the K-th union
    //    timestamp can never lie past any single series' K-th non-missing bucket, so per-series COUNT K
    //    is mathematically exact while bounding memory to O(COUNT).
    RangeQueryOptions series_opts = opts;
    series_opts.group_budget = nullptr;
    if (series_opts.report_empty && AggEmptyBucketIsMissing(series_opts.agg_type)) {
      series_opts.report_empty = false;
    }
    // Under BUCKETTIMESTAMP + at INT64_MAX, two consecutive buckets can clamp to INT64_MAX;
    // allow +1 per series so both buckets reach the reducer before post-reduction COUNT truncation.
    if (series_opts.has_count_limit && series_opts.bucket_ts_align == BucketTsAlign::kEnd &&
        series_opts.to_ts == std::numeric_limits<int64_t>::max() &&
        series_opts.count_limit < std::numeric_limits<uint64_t>::max()) {
      series_opts.count_limit += 1;
    }

    std::vector<GroupReduceInput> inputs;
    std::unordered_map<std::string, std::vector<std::string>> group_sources;

    for (const auto& k : matched_keys) {
      ValkeyModuleString* kstr = ValkeyModule_CreateString(ctx, k.data(), k.size());
      ValkeyModuleKey* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, kstr, VALKEYMODULE_READ));
      if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY &&
          ValkeyModule_ModuleTypeGetType(key) == TsModuleType) {
        const auto* ts = static_cast<const TimeSeries*>(ValkeyModule_ModuleTypeGetValue(key));
        const std::string* gv = ts->GetLabel(multi.groupby_label);
        if (gv) {
          Sample latest_comp;
          const Sample* latest_ptr = nullptr;
          if (series_opts.latest && FetchLatestCompactionSample(ctx, ts, k, &latest_comp)) {
            latest_ptr = &latest_comp;
          }
          if (!CheckGroupExpansionBudget(*ts, budget_opts, latest_ptr)) {
            ValkeyModule_CloseKey(key);
            ValkeyModule_FreeString(ctx, kstr);
            return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: GROUPBY EMPTY exceeds 1000000 input buckets");
          }
          GroupReduceInput inp;
          inp.group_value = *gv;
          ExecuteRangeQuery(*ts, series_opts, latest_ptr, &inp.samples, &inp.is_missing);
          group_sources[*gv].push_back(k);
          inputs.push_back(std::move(inp));
        }
      }
      ValkeyModule_CloseKey(key);
      ValkeyModule_FreeString(ctx, kstr);
    }

    std::vector<GroupReduceOutput> groups;
    ExecuteGroupByReduce(inputs, multi.reducer, reverse, &groups);

    std::string red_lower = LowerAggName(multi.reducer);

    if (is_resp3) {
      ValkeyModule_ReplyWithMap(ctx, static_cast<long>(groups.size()));
    } else {
      ValkeyModule_ReplyWithArray(ctx, static_cast<long>(groups.size()));
    }
    for (auto& g : groups) {
      if (opts.has_count_limit && g.samples.size() > opts.count_limit) {
        g.samples.resize(opts.count_limit);
      }
      std::string gkey = multi.groupby_label + "=" + g.group_value;
      const auto& skeys = group_sources[g.group_value];
      if (is_resp3) {
        std::vector<Label> glabels;
        if (want_labels) {
          glabels.push_back(Label{multi.groupby_label, g.group_value});
        }
        ReplyMrangeGroupEntryResp3(ctx, gkey, glabels, red_lower, skeys, g.samples, multi.with_labels,
                                   multi.selected_labels);
      } else {
        std::vector<Label> glabels;
        if (want_labels) {
          glabels.push_back(Label{multi.groupby_label, g.group_value});
          glabels.push_back(Label{"__reducer__", red_lower});
          std::string srcs;
          for (size_t i = 0; i < skeys.size(); i++) {
            if (i > 0) srcs.push_back(',');
            srcs.append(skeys[i]);
          }
          glabels.push_back(Label{"__source__", srcs});
          std::sort(glabels.begin(), glabels.end(),
                    [](const Label& a, const Label& b) { return a.key < b.key; });
        }
        ReplyMrangeEntry(ctx, gkey, glabels, g.samples, multi.with_labels, multi.selected_labels, AggType::kNone,
                         false);
      }
    }
    return VALKEYMODULE_OK;
  }

  if (is_resp3) ValkeyModule_ReplyWithMap(ctx, VALKEYMODULE_POSTPONED_LEN);
  else ValkeyModule_ReplyWithArray(ctx, VALKEYMODULE_POSTPONED_LEN);
  long replied = 0;
  std::vector<Sample> samples;
  for (const auto& k : matched_keys) {
    ValkeyModuleString* kstr = ValkeyModule_CreateString(ctx, k.data(), k.size());
    ValkeyModuleKey* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, kstr, VALKEYMODULE_READ));
    if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY &&
        ValkeyModule_ModuleTypeGetType(key) == TsModuleType) {
      const auto* ts = static_cast<const TimeSeries*>(ValkeyModule_ModuleTypeGetValue(key));
      Sample latest_comp;
      const Sample* latest_ptr = nullptr;
      if (opts.latest && FetchLatestCompactionSample(ctx, ts, k, &latest_comp)) {
        latest_ptr = &latest_comp;
      }
      ExecuteRangeQuery(*ts, opts, latest_ptr, &samples);
      ReplyMrangeEntry(ctx, k, ts->Labels(), samples, multi.with_labels, multi.selected_labels, opts.agg_type,
                       is_resp3);
      ++replied;
    }
    ValkeyModule_CloseKey(key);
    ValkeyModule_FreeString(ctx, kstr);
  }

  if (is_resp3) ValkeyModule_ReplySetMapLength(ctx, replied);
  else ValkeyModule_ReplySetArrayLength(ctx, replied);
  return VALKEYMODULE_OK;
}

int TsMrangeCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return TsMrangeCommonCmd(ctx, argv, argc, false);
}

int TsMrevRangeCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return TsMrangeCommonCmd(ctx, argv, argc, true);
}

// ============================================================================
// TS.QUERYINDEX
// ============================================================================
int TsQueryIndexCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);

  std::vector<LabelFilter> filters;
  filters.reserve(static_cast<size_t>(argc - 1));
  for (int i = 1; i < argc; i++) {
    LabelFilter f;
    if (!ParseFilterExpr(StrFromArg(argv[i]), &f)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: failed parsing labels");
    }
    filters.push_back(std::move(f));
  }

  int dbid = ValkeyModule_GetSelectedDb(ctx);
  std::vector<std::string> keys;
  if (!LabelIndexManager::Instance().GetDb(dbid).Query(filters, &keys)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: please provide at least one matcher");
  }
  KeepReadableSeries(ctx, keys);

  // Verify candidate keys are live (triggers lazy expiration of overdue keys) and still GmTSeries.
  std::erase_if(keys, [&](const std::string& k) {
    ValkeyModuleString* kstr = ValkeyModule_CreateString(ctx, k.data(), k.size());
    ValkeyModuleKey* key = static_cast<ValkeyModuleKey*>(
        ValkeyModule_OpenKey(ctx, kstr, VALKEYMODULE_READ | VALKEYMODULE_OPEN_KEY_NOTOUCH | VALKEYMODULE_OPEN_KEY_NOSTATS));
    bool live = (key && ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY &&
                 ValkeyModule_ModuleTypeGetType(key) == TsModuleType);
    if (key) ValkeyModule_CloseKey(key);
    ValkeyModule_FreeString(ctx, kstr);
    return !live;
  });

  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(keys.size()));
  for (const auto& k : keys) {
    ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
  }
  return VALKEYMODULE_OK;
}

// ============================================================================
// TS.CREATERULE / TS.DELETERULE
// ============================================================================
// Older snapshots can contain one-sided references. Check both endpoints
// before enforcing the restriction against chained compactions.
bool HasLiveSource(ValkeyModuleCtx* ctx, const TimeSeries* ts, const std::string& name) {
  if (!ts->HasSourceKey()) return false;
  auto* str = ValkeyModule_CreateString(ctx, ts->SourceKey().data(), ts->SourceKey().size());
  auto* key = ValkeyModule_OpenKey(ctx, str, VALKEYMODULE_READ | VALKEYMODULE_OPEN_KEY_NOEFFECTS);
  const auto* src = key && ValkeyModule_ModuleTypeGetType(key) == TsModuleType
                        ? static_cast<const TimeSeries*>(ValkeyModule_ModuleTypeGetValue(key)) : nullptr;
  const bool live = src && src->HasRuleTo(name);
  if (key) ValkeyModule_CloseKey(key);
  ValkeyModule_FreeString(ctx, str);
  return live;
}

int TsCreateRuleCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 6 || argc > 7) return ValkeyModule_WrongArity(ctx);
  if (!EqCase(argv[3], "AGGREGATION")) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: syntax error");
  }

  AggType agg = AggType::kNone;
  if (!ParseAggType(argv[4], &agg, true)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: unknown aggregation type");
  }
  long long bucket_dur = 0;
  if (ValkeyModule_StringToLongLong(argv[5], &bucket_dur) != VALKEYMODULE_OK || bucket_dur <= 0) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: invalid bucket duration");
  }
  long long align_ts = 0;
  if (argc == 7) {
    if (ValkeyModule_StringToLongLong(argv[6], &align_ts) != VALKEYMODULE_OK) {
      return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: invalid align timestamp");
    }
  }

  std::string src_name = StrFromArg(argv[1]);
  std::string dst_name = StrFromArg(argv[2]);
  if (src_name == dst_name) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: source and destination keys cannot be the same");
  }

  ValkeyModuleKey* skey = nullptr;
  TimeSeries* src_ts = OpenExistingTs(ctx, argv[1], VALKEYMODULE_WRITE, &skey);
  if (!src_ts) return VALKEYMODULE_OK;

  ValkeyModuleKey* dkey = nullptr;
  TimeSeries* dst_ts = OpenExistingTs(ctx, argv[2], VALKEYMODULE_WRITE, &dkey);
  if (!dst_ts) {
    ValkeyModule_CloseKey(skey);
    return VALKEYMODULE_OK;
  }

  // Failed commands are not replicated. Validate both endpoints before repairing
  // any one-sided links, including links left by a partial slot migration.
  auto fail_rule = [&](const char* msg) {
    ValkeyModule_CloseKey(dkey);
    ValkeyModule_CloseKey(skey);
    return ValkeyModule_ReplyWithError(ctx, msg);
  };
  if (HasLiveSource(ctx, src_ts, src_name)) {
    return fail_rule("ERR TSDB: source key cannot be a compaction destination");
  }
  for (const auto& rule : dst_ts->Rules()) {
    auto* str = ValkeyModule_CreateString(ctx, rule.dest_key.data(), rule.dest_key.size());
    auto* peer = ValkeyModule_OpenKey(ctx, str, VALKEYMODULE_READ | VALKEYMODULE_OPEN_KEY_NOEFFECTS);
    const auto* peer_ts = peer && ValkeyModule_ModuleTypeGetType(peer) == TsModuleType
                              ? static_cast<const TimeSeries*>(ValkeyModule_ModuleTypeGetValue(peer))
                              : nullptr;
    const bool live = peer_ts && peer_ts->HasSourceKey() && peer_ts->SourceKey() == dst_name;
    if (peer) ValkeyModule_CloseKey(peer);
    ValkeyModule_FreeString(ctx, str);
    if (live) return fail_rule("ERR TSDB: destination key cannot be a compaction source");
  }
  if (HasLiveSource(ctx, dst_ts, dst_name)) {
    return fail_rule("ERR TSDB: the destination key already has a src rule");
  }

  src_ts->ClearSourceKey();
  dst_ts->MutableRules().clear();
  src_ts->DeleteRule(dst_name);
  src_ts->AddRule(dst_name, agg, static_cast<int64_t>(bucket_dur), static_cast<int64_t>(align_ts));
  dst_ts->SetSourceKey(src_name);

  ValkeyModule_CloseKey(dkey);
  ValkeyModule_CloseKey(skey);
  SignalKeyModified(ctx, argv[1]);
  SignalKeyModified(ctx, argv[2]);

  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

int TsDeleteRuleCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);

  ValkeyModuleKey* skey = nullptr;
  TimeSeries* src_ts = OpenExistingTs(ctx, argv[1], VALKEYMODULE_WRITE, &skey);
  if (!src_ts) return VALKEYMODULE_OK;

  std::string dst_name = StrFromArg(argv[2]);
  if (!src_ts->DeleteRule(dst_name)) {
    ValkeyModule_CloseKey(skey);
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: compaction rule does not exist");
  }

  bool dst_modified = false;
  ValkeyModuleKey* dkey = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, argv[2], VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(dkey) != VALKEYMODULE_KEYTYPE_EMPTY &&
      ValkeyModule_ModuleTypeGetType(dkey) == TsModuleType) {
    auto* dst_ts = static_cast<TimeSeries*>(ValkeyModule_ModuleTypeGetValue(dkey));
    if (dst_ts->HasSourceKey() && dst_ts->SourceKey() == StrFromArg(argv[1])) {
      dst_ts->ClearSourceKey();
      dst_modified = true;
    }
  }
  ValkeyModule_CloseKey(dkey);
  ValkeyModule_CloseKey(skey);
  SignalKeyModified(ctx, argv[1]);
  if (dst_modified) SignalKeyModified(ctx, argv[2]);

  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// ============================================================================
// TS.INFO
// ============================================================================
int TsInfoCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2 || argc > 3) return ValkeyModule_WrongArity(ctx);
  bool debug = false;
  if (argc == 3) {
    if (!EqCase(argv[2], "DEBUG")) return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: syntax error");
    debug = true;
  }

  ValkeyModuleKey* key = nullptr;
  TimeSeries* ts = OpenExistingTs(ctx, argv[1], VALKEYMODULE_READ, &key);
  if (!ts) return VALKEYMODULE_OK;

  long fields = debug ? 16 : 14;
  ValkeyModule_ReplyWithMap(ctx, fields);

  ValkeyModule_ReplyWithSimpleString(ctx, "totalSamples");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->VisibleSamples()));

  ValkeyModule_ReplyWithSimpleString(ctx, "memoryUsage");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->MemoryUsage()));

  ValkeyModule_ReplyWithSimpleString(ctx, "firstTimestamp");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->FirstTimestamp()));

  ValkeyModule_ReplyWithSimpleString(ctx, "lastTimestamp");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->LastTimestamp()));

  ValkeyModule_ReplyWithSimpleString(ctx, "retentionTime");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->RetentionMs()));

  ValkeyModule_ReplyWithSimpleString(ctx, "chunkCount");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->ChunkCount()));

  ValkeyModule_ReplyWithSimpleString(ctx, "chunkSize");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->ChunkSizeBytes()));

  ValkeyModule_ReplyWithSimpleString(ctx, "chunkType");
  ValkeyModule_ReplyWithSimpleString(ctx, ChunkEncodingName(ts->Encoding()));

  ValkeyModule_ReplyWithSimpleString(ctx, "duplicatePolicy");
  ValkeyModule_ReplyWithSimpleString(ctx, DuplicatePolicyName(ts->GetDuplicatePolicy()));

  ValkeyModule_ReplyWithSimpleString(ctx, "ignoreMaxTimeDiff");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->IgnoreMaxTimeDiff()));

  ValkeyModule_ReplyWithSimpleString(ctx, "ignoreMaxValDiff");
  ValkeyModule_ReplyWithDouble(ctx, ts->IgnoreMaxValDiff());

  bool is_resp3 = IsResp3(ctx);
  ValkeyModule_ReplyWithSimpleString(ctx, "labels");
  if (is_resp3) {
    ValkeyModule_ReplyWithMap(ctx, static_cast<long>(ts->Labels().size()));
    for (const auto& l : ts->Labels()) {
      ValkeyModule_ReplyWithStringBuffer(ctx, l.key.data(), l.key.size());
      ValkeyModule_ReplyWithStringBuffer(ctx, l.value.data(), l.value.size());
    }
  } else {
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(ts->Labels().size()));
    for (const auto& l : ts->Labels()) {
      ValkeyModule_ReplyWithArray(ctx, 2);
      ValkeyModule_ReplyWithStringBuffer(ctx, l.key.data(), l.key.size());
      ValkeyModule_ReplyWithStringBuffer(ctx, l.value.data(), l.value.size());
    }
  }

  ValkeyModule_ReplyWithSimpleString(ctx, "sourceKey");
  if (!ts->HasSourceKey()) {
    ValkeyModule_ReplyWithNull(ctx);
  } else {
    ValkeyModule_ReplyWithStringBuffer(ctx, ts->SourceKey().data(), ts->SourceKey().size());
  }

  ValkeyModule_ReplyWithSimpleString(ctx, "rules");
  if (is_resp3) {
    ValkeyModule_ReplyWithMap(ctx, static_cast<long>(ts->Rules().size()));
    for (const auto& r : ts->Rules()) {
      ValkeyModule_ReplyWithStringBuffer(ctx, r.dest_key.data(), r.dest_key.size());
      ValkeyModule_ReplyWithArray(ctx, 3);
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(r.bucket_duration));
      ValkeyModule_ReplyWithSimpleString(ctx, AggTypeName(r.agg_type));
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(r.align_ts));
    }
  } else {
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(ts->Rules().size()));
    for (const auto& r : ts->Rules()) {
      ValkeyModule_ReplyWithArray(ctx, 4);
      ValkeyModule_ReplyWithStringBuffer(ctx, r.dest_key.data(), r.dest_key.size());
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(r.bucket_duration));
      ValkeyModule_ReplyWithSimpleString(ctx, AggTypeName(r.agg_type));
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(r.align_ts));
    }
  }

  if (debug) {
    ValkeyModule_ReplyWithSimpleString(ctx, "storedSamples");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->TotalSamples()));
    ValkeyModule_ReplyWithSimpleString(ctx, "Chunks");
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(ts->ChunkCount()));
    for (size_t i = 0; i < ts->ChunkCount(); i++) {
      const TsChunk* c = ts->ChunkAt(i);
      ValkeyModule_ReplyWithMap(ctx, 6);
      ValkeyModule_ReplyWithSimpleString(ctx, "startTimestamp");
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(c->FirstTs()));
      ValkeyModule_ReplyWithSimpleString(ctx, "endTimestamp");
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(c->LastTs()));
      ValkeyModule_ReplyWithSimpleString(ctx, "samples");
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(c->Count()));
      ValkeyModule_ReplyWithSimpleString(ctx, "size");
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(c->PayloadBytes()));
      ValkeyModule_ReplyWithSimpleString(ctx, "bytesPerSample");
      ValkeyModule_ReplyWithDouble(ctx, c->Count() > 0 ? static_cast<double>(c->PayloadBytes()) / c->Count() : 0.0);
      ValkeyModule_ReplyWithSimpleString(ctx, "encoding");
      ValkeyModule_ReplyWithSimpleString(ctx, ChunkEncodingName(c->Encoding()));
    }
  }

  ValkeyModule_CloseKey(key);
  return VALKEYMODULE_OK;
}

// ============================================================================
// TS.LOADCHUNK (Internal AOF Rewrite Replay)
// ============================================================================
int TsLoadChunkCmd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);

  size_t len = 0;
  const char* ptr = ValkeyModule_StringPtrLen(argv[2], &len);
  ValkeyModuleKey* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_WRITE));
  int ktype = ValkeyModule_KeyType(key);

  TimeSeries* ts = nullptr;
  if (ktype != VALKEYMODULE_KEYTYPE_EMPTY) {
    if (ValkeyModule_ModuleTypeGetType(key) != TsModuleType) {
      ValkeyModule_CloseKey(key);
      return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    }
    ts = static_cast<TimeSeries*>(ValkeyModule_ModuleTypeGetValue(key));
  }

  TimeSeries* prev_ts = ts;
  bool meta_complete = true;
  // Pass destroy_existing=false: ValkeyModule_ModuleTypeSetValue owns destroying prev_ts on replace!
  if (!ApplyTimeSeriesAofChunk(reinterpret_cast<const uint8_t*>(ptr), len, &ts, false, &meta_complete)) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: invalid LOADCHUNK payload");
  }

  const bool header = ts != prev_ts;
  const bool meta_append = len >= 6 && static_cast<uint8_t>(ptr[5]) == 2;
  if (header || meta_append) {
    const std::string kname = StrFromArg(argv[1]);
    // Data fragments do not change the rule graph or the label index.
    ts->DeleteRule(kname);
    if (ts->HasSourceKey() && ts->SourceKey() == kname) ts->ClearSourceKey();
    if (header) ValkeyModule_ModuleTypeSetValue(key, TsModuleType, ts);
    if (prev_ts && meta_complete) ReconcileReload(ctx, kname, *ts);
    // AOF replay cannot serve queries between metadata packets. Build the
    // index once, but preserve immediate visibility for live LOADCHUNK calls.
    if (meta_complete || !(ValkeyModule_GetContextFlags(ctx) &
                           (VALKEYMODULE_CTX_FLAGS_LOADING | VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT))) {
      LabelIndexManager::Instance().GetDb(ValkeyModule_GetSelectedDb(ctx)).Upsert(kname, ts->Labels());
    }
  }
  ValkeyModule_CloseKey(key);
  SignalKeyModified(ctx, argv[1]);

  GetTsMetrics().loadchunks_executed.fetch_add(1, std::memory_order_relaxed);
  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// ============================================================================
// Command Registration Helper (KeySpecs + ACL)
// ============================================================================
bool RegisterTsCmd(ValkeyModuleCtx* ctx, const char* name, ValkeyModuleCmdFunc fn, const char* flags, int arity,
                   int firstkey, int lastkey, int keystep, bool is_write, const char* acl_cats) {
  if (ValkeyModule_CreateCommand(ctx, name, fn, flags, firstkey, lastkey, keystep) != VALKEYMODULE_OK) return false;
  ValkeyModuleCommand* cmd = ValkeyModule_GetCommand(ctx, name);
  if (!cmd) return true;

  ValkeyModuleCommandKeySpec kspecs[2] = {};
  ValkeyModuleCommandInfo info = {};
  info.version = VALKEYMODULE_COMMAND_INFO_VERSION;
  info.arity = arity;
  if (firstkey > 0) {
    kspecs[0].flags = is_write ? (VALKEYMODULE_CMD_KEY_RW | VALKEYMODULE_CMD_KEY_UPDATE)
                               : (VALKEYMODULE_CMD_KEY_RO | VALKEYMODULE_CMD_KEY_ACCESS);
    kspecs[0].begin_search_type = VALKEYMODULE_KSPEC_BS_INDEX;
    kspecs[0].bs.index.pos = firstkey;
    kspecs[0].find_keys_type = VALKEYMODULE_KSPEC_FK_RANGE;
    kspecs[0].fk.range.lastkey = (lastkey < 0) ? lastkey : (lastkey - firstkey);
    kspecs[0].fk.range.keystep = keystep;
    kspecs[0].fk.range.limit = 0;
    info.key_specs = kspecs;
  }
  if (ValkeyModule_SetCommandInfo(cmd, &info) != VALKEYMODULE_OK) return false;
  if (acl_cats && ValkeyModule_SetCommandACLCategories(cmd, acl_cats) != VALKEYMODULE_OK) return false;
  return true;
}

}  // namespace

int RegisterTsCommands(ValkeyModuleCtx* ctx) {
  bool has_ts_cat = (ValkeyModule_AddACLCategory(ctx, "timeseries") == VALKEYMODULE_OK);
  const char* w_fast = has_ts_cat ? "write fast timeseries" : "write fast";
  const char* w_slow = has_ts_cat ? "write slow timeseries" : "write slow";
  const char* w_admin = has_ts_cat ? "write admin timeseries" : "write admin";
  const char* r_fast = has_ts_cat ? "read fast timeseries" : "read fast";
  const char* r_slow = has_ts_cat ? "read slow timeseries" : "read slow";

  const struct {
    const char* name;
    ValkeyModuleCmdFunc fn;
    const char* flags;
    int arity;
    int firstkey;
    int lastkey;
    int keystep;
    bool is_write;
    const char* acl_cats;
  } kCommands[] = {
      {"TS.CREATE", TsCreateCmd, "write deny-oom fast", -2, 1, 1, 1, true, w_fast},
      {"TS.ALTER", TsAlterCmd, "write fast", -2, 1, 1, 1, true, w_fast},
      {"TS.ADD", TsAddCmd, "write deny-oom fast", -4, 1, 1, 1, true, w_fast},
      {"TS.MADD", TsMaddCmd, "write deny-oom fast", -4, 1, -1, 3, true, w_fast},
      {"TS.INCRBY", TsIncrByCmd, "write deny-oom fast", -3, 1, 1, 1, true, w_fast},
      {"TS.DECRBY", TsDecrByCmd, "write deny-oom fast", -3, 1, 1, 1, true, w_fast},
      {"TS.DEL", TsDelCmd, "write", 4, 1, 1, 1, true, w_slow},
      {"TS.GET", TsGetCmd, "readonly fast", -2, 1, 1, 1, false, r_fast},
      {"TS.RANGE", TsRangeCmd, "readonly", -4, 1, 1, 1, false, r_slow},
      {"TS.REVRANGE", TsRevRangeCmd, "readonly", -4, 1, 1, 1, false, r_slow},
      {"TS.INFO", TsInfoCmd, "readonly fast", -2, 1, 1, 1, false, r_fast},
      {"TS.LOADCHUNK", TsLoadChunkCmd, "write deny-oom", 3, 1, 1, 1, true, w_admin},
      {"TS.CREATERULE", TsCreateRuleCmd, "write fast", -6, 1, 2, 1, true, w_fast},
      {"TS.DELETERULE", TsDeleteRuleCmd, "write fast", 3, 1, 2, 1, true, w_fast},
      {"TS.MGET", TsMgetCmd, "readonly", -3, 0, 0, 0, false, r_slow},
      {"TS.MRANGE", TsMrangeCmd, "readonly", -5, 0, 0, 0, false, r_slow},
      {"TS.MREVRANGE", TsMrevRangeCmd, "readonly", -5, 0, 0, 0, false, r_slow},
      {"TS.QUERYINDEX", TsQueryIndexCmd, "readonly", -2, 0, 0, 0, false, r_slow},
  };

  for (const auto& c : kCommands) {
    if (!RegisterTsCmd(ctx, c.name, c.fn, c.flags, c.arity, c.firstkey, c.lastkey, c.keystep, c.is_write,
                       c.acl_cats)) {
      return VALKEYMODULE_ERR;
    }
  }
  return VALKEYMODULE_OK;
}

}  // namespace gemini_ts
