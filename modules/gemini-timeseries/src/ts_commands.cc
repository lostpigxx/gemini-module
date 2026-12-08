#include "ts_commands.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "ts_aggregation.h"
#include "ts_codec.h"
#include "ts_label_index.h"
#include "ts_series.h"
#include "ts_type.h"

namespace gemini_ts {

namespace {

std::string StrFromArg(RedisModuleString* arg) {
  size_t len = 0;
  const char* p = RedisModule_StringPtrLen(arg, &len);
  return std::string(p, len);
}

bool EqCase(RedisModuleString* arg, const char* lit) {
  size_t len = 0;
  const char* p = RedisModule_StringPtrLen(arg, &len);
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

bool ParseDuplicatePolicy(RedisModuleString* arg, DuplicatePolicy* out) {
  if (EqCase(arg, "BLOCK")) {
    *out = DuplicatePolicy::kBlock;
    return true;
  }
  if (EqCase(arg, "FIRST")) {
    *out = DuplicatePolicy::kFirst;
    return true;
  }
  if (EqCase(arg, "LAST")) {
    *out = DuplicatePolicy::kLast;
    return true;
  }
  if (EqCase(arg, "MIN")) {
    *out = DuplicatePolicy::kMin;
    return true;
  }
  if (EqCase(arg, "MAX")) {
    *out = DuplicatePolicy::kMax;
    return true;
  }
  if (EqCase(arg, "SUM")) {
    *out = DuplicatePolicy::kSum;
    return true;
  }
  return false;
}

bool ParseAggType(RedisModuleString* arg, AggType* out, bool allow_twa = true) {
  if (EqCase(arg, "AVG")) {
    *out = AggType::kAvg;
    return true;
  }
  if (EqCase(arg, "SUM")) {
    *out = AggType::kSum;
    return true;
  }
  if (EqCase(arg, "MIN")) {
    *out = AggType::kMin;
    return true;
  }
  if (EqCase(arg, "MAX")) {
    *out = AggType::kMax;
    return true;
  }
  if (EqCase(arg, "RANGE")) {
    *out = AggType::kRange;
    return true;
  }
  if (EqCase(arg, "COUNT")) {
    *out = AggType::kCount;
    return true;
  }
  if (EqCase(arg, "FIRST")) {
    *out = AggType::kFirst;
    return true;
  }
  if (EqCase(arg, "LAST")) {
    *out = AggType::kLast;
    return true;
  }
  if (EqCase(arg, "STD.P")) {
    *out = AggType::kStdP;
    return true;
  }
  if (EqCase(arg, "STD.S")) {
    *out = AggType::kStdS;
    return true;
  }
  if (EqCase(arg, "VAR.P")) {
    *out = AggType::kVarP;
    return true;
  }
  if (EqCase(arg, "VAR.S")) {
    *out = AggType::kVarS;
    return true;
  }
  if (allow_twa && EqCase(arg, "TWA")) {
    *out = AggType::kTwa;
    return true;
  }
  return false;
}

bool ParseTimestampArg(RedisModuleString* arg, int64_t* out, bool* is_star) {
  size_t len = 0;
  const char* p = RedisModule_StringPtrLen(arg, &len);
  if (len == 1 && p[0] == '*') {
    *is_star = true;
    *out = static_cast<int64_t>(RedisModule_Milliseconds());
    return true;
  }
  *is_star = false;
  long long v = 0;
  if (RedisModule_StringToLongLong(arg, &v) != REDISMODULE_OK) return false;
  *out = static_cast<int64_t>(v);
  return true;
}

bool ParseRangeBound(RedisModuleString* arg, int64_t* out, bool is_min) {
  size_t len = 0;
  const char* p = RedisModule_StringPtrLen(arg, &len);
  if (is_min && len == 1 && p[0] == '-') {
    *out = std::numeric_limits<int64_t>::min();
    return true;
  }
  if (!is_min && len == 1 && p[0] == '+') {
    *out = std::numeric_limits<int64_t>::max();
    return true;
  }
  long long v = 0;
  if (RedisModule_StringToLongLong(arg, &v) != REDISMODULE_OK) return false;
  *out = static_cast<int64_t>(v);
  return true;
}

bool ParseDoubleArg(RedisModuleString* arg, double* out) {
  if (RedisModule_StringToDouble(arg, out) != REDISMODULE_OK) return false;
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

// Opens key and verifies it is GmTSeries. Returns nullptr and replies with error if wrongtype or missing.
TimeSeries* OpenExistingTs(RedisModuleCtx* ctx, RedisModuleString* key_str, int mode, RedisModuleKey** out_key) {
  RedisModuleKey* key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, key_str, mode));
  int ktype = RedisModule_KeyType(key);
  if (ktype == REDISMODULE_KEYTYPE_EMPTY) {
    RedisModule_CloseKey(key);
    RedisModule_ReplyWithError(ctx, "ERR TSDB: the key does not exist");
    return nullptr;
  }
  if (RedisModule_ModuleTypeGetType(key) != TsModuleType) {
    RedisModule_CloseKey(key);
    RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
    return nullptr;
  }
  *out_key = key;
  return static_cast<TimeSeries*>(RedisModule_ModuleTypeGetValue(key));
}

// Applies flushed compaction samples to destination keys in the same DB.
void ApplyCompactionFlushes(RedisModuleCtx* ctx, const std::vector<CompactionFlush>& flushes) {
  for (const auto& fl : flushes) {
    RedisModuleString* dkey_str = RedisModule_CreateString(ctx, fl.dest_key.data(), fl.dest_key.size());
    RedisModuleKey* dkey = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, dkey_str, REDISMODULE_WRITE));
    if (RedisModule_KeyType(dkey) != REDISMODULE_KEYTYPE_EMPTY &&
        RedisModule_ModuleTypeGetType(dkey) == TsModuleType) {
      auto* dst_ts = static_cast<TimeSeries*>(RedisModule_ModuleTypeGetValue(dkey));
      dst_ts->AddSample(fl.bucket_ts, fl.value, DuplicatePolicy::kLast, nullptr);
      GetTsMetrics().compactions_flushed.fetch_add(1, std::memory_order_relaxed);
    }
    RedisModule_CloseKey(dkey);
    RedisModule_FreeString(ctx, dkey_str);
  }
}

// Fetches the open compaction bucket sample for `dest_key` if it has a `source_key` and `latest` is requested.
bool FetchLatestCompactionSample(RedisModuleCtx* ctx, const TimeSeries* dst_ts, const std::string& dest_key,
                                 Sample* out) {
  if (!dst_ts || dst_ts->SourceKey().empty()) return false;
  RedisModuleString* skey_str =
      RedisModule_CreateString(ctx, dst_ts->SourceKey().data(), dst_ts->SourceKey().size());
  RedisModuleKey* skey = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, skey_str, REDISMODULE_READ));
  bool found = false;
  if (RedisModule_KeyType(skey) != REDISMODULE_KEYTYPE_EMPTY &&
      RedisModule_ModuleTypeGetType(skey) == TsModuleType) {
    const auto* src_ts = static_cast<const TimeSeries*>(RedisModule_ModuleTypeGetValue(skey));
    const CompactionRule* rule = src_ts->FindRuleTo(dest_key);
    if (rule) {
      found = rule->GetLatestSample(out);
    }
  }
  RedisModule_CloseKey(skey);
  RedisModule_FreeString(ctx, skey_str);
  return found;
}

bool IsResp3(RedisModuleCtx* ctx) {
  return RedisModule_GetContextFlags && (RedisModule_GetContextFlags(ctx) & REDISMODULE_CTX_FLAGS_RESP3) != 0;
}

void ReplyWithSample(RedisModuleCtx* ctx, const Sample& s) {
  RedisModule_ReplyWithArray(ctx, 2);
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(s.ts));
  RedisModule_ReplyWithDouble(ctx, s.val);
}

void ReplyWithLabels(RedisModuleCtx* ctx, const std::vector<Label>& labels, bool with_labels,
                     const std::vector<std::string>& selected_labels, bool is_resp3) {
  if (!with_labels && selected_labels.empty()) {
    if (is_resp3) {
      RedisModule_ReplyWithMap(ctx, 0);
    } else {
      RedisModule_ReplyWithArray(ctx, 0);
    }
    return;
  }
  if (with_labels) {
    if (is_resp3) {
      RedisModule_ReplyWithMap(ctx, static_cast<long>(labels.size()));
      for (const auto& l : labels) {
        RedisModule_ReplyWithStringBuffer(ctx, l.key.data(), l.key.size());
        RedisModule_ReplyWithStringBuffer(ctx, l.value.data(), l.value.size());
      }
    } else {
      RedisModule_ReplyWithArray(ctx, static_cast<long>(labels.size()));
      for (const auto& l : labels) {
        RedisModule_ReplyWithArray(ctx, 2);
        RedisModule_ReplyWithStringBuffer(ctx, l.key.data(), l.key.size());
        RedisModule_ReplyWithStringBuffer(ctx, l.value.data(), l.value.size());
      }
    }
    return;
  }
  if (is_resp3) {
    RedisModule_ReplyWithMap(ctx, static_cast<long>(selected_labels.size()));
    for (const auto& sk : selected_labels) {
      RedisModule_ReplyWithStringBuffer(ctx, sk.data(), sk.size());
      auto it = std::lower_bound(labels.begin(), labels.end(), sk,
                                 [](const Label& l, const std::string& k) { return l.key < k; });
      if (it != labels.end() && it->key == sk) {
        RedisModule_ReplyWithStringBuffer(ctx, it->value.data(), it->value.size());
      } else {
        RedisModule_ReplyWithNull(ctx);
      }
    }
  } else {
    RedisModule_ReplyWithArray(ctx, static_cast<long>(selected_labels.size()));
    for (const auto& sk : selected_labels) {
      RedisModule_ReplyWithArray(ctx, 2);
      RedisModule_ReplyWithStringBuffer(ctx, sk.data(), sk.size());
      auto it = std::lower_bound(labels.begin(), labels.end(), sk,
                                 [](const Label& l, const std::string& k) { return l.key < k; });
      if (it != labels.end() && it->key == sk) {
        RedisModule_ReplyWithStringBuffer(ctx, it->value.data(), it->value.size());
      } else {
        RedisModule_ReplyWithNull(ctx);
      }
    }
  }
}

// Parses optional creation/add options starting at `idx`.
bool ParseSeriesCreateOptions(RedisModuleString** argv, int argc, int idx, bool is_add, TimeSeriesOptions* opts,
                              DuplicatePolicy* on_duplicate, bool* has_labels, std::string* err) {
  while (idx < argc) {
    if (EqCase(argv[idx], "RETENTION")) {
      if (idx + 1 >= argc) {
        *err = "ERR TSDB: missing RETENTION value";
        return false;
      }
      long long r = 0;
      if (RedisModule_StringToLongLong(argv[idx + 1], &r) != REDISMODULE_OK || r < 0) {
        *err = "ERR TSDB: invalid RETENTION value";
        return false;
      }
      opts->retention_ms = static_cast<uint64_t>(r);
      idx += 2;
    } else if (EqCase(argv[idx], "ENCODING")) {
      if (idx + 1 >= argc) {
        *err = "ERR TSDB: missing ENCODING value";
        return false;
      }
      if (EqCase(argv[idx + 1], "COMPRESSED")) {
        opts->encoding = ChunkEncoding::kCompressed;
      } else if (EqCase(argv[idx + 1], "UNCOMPRESSED")) {
        opts->encoding = ChunkEncoding::kUncompressed;
      } else {
        *err = "ERR TSDB: invalid ENCODING value";
        return false;
      }
      idx += 2;
    } else if (EqCase(argv[idx], "UNCOMPRESSED")) {
      opts->encoding = ChunkEncoding::kUncompressed;
      idx += 1;
    } else if (EqCase(argv[idx], "COMPRESSED")) {
      opts->encoding = ChunkEncoding::kCompressed;
      idx += 1;
    } else if (EqCase(argv[idx], "CHUNK_SIZE")) {
      if (idx + 1 >= argc) {
        *err = "ERR TSDB: missing CHUNK_SIZE value";
        return false;
      }
      long long cs = 0;
      if (RedisModule_StringToLongLong(argv[idx + 1], &cs) != REDISMODULE_OK ||
          cs < static_cast<long long>(kMinChunkSizeBytes) ||
          cs > static_cast<long long>(kMaxChunkSizeBytes) || (cs % 8 != 0)) {
        *err = "ERR TSDB: CHUNK_SIZE value must be a multiple of 8 in the range [48 .. 1048576]";
        return false;
      }
      opts->chunk_size_bytes = static_cast<uint32_t>(cs);
      idx += 2;
    } else if (!is_add && EqCase(argv[idx], "DUPLICATE_POLICY")) {
      if (idx + 1 >= argc || !ParseDuplicatePolicy(argv[idx + 1], &opts->duplicate_policy)) {
        *err = "ERR TSDB: invalid DUPLICATE_POLICY";
        return false;
      }
      idx += 2;
    } else if (is_add && EqCase(argv[idx], "ON_DUPLICATE")) {
      if (idx + 1 >= argc || !ParseDuplicatePolicy(argv[idx + 1], on_duplicate)) {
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
      if (RedisModule_StringToLongLong(argv[idx + 1], &tdiff) != REDISMODULE_OK || tdiff < 0 ||
          !ParseDoubleArg(argv[idx + 2], &vdiff) || vdiff < 0.0 || std::isnan(vdiff)) {
        *err = "ERR TSDB: invalid IGNORE arguments";
        return false;
      }
      opts->ignore_max_time_diff = static_cast<uint64_t>(tdiff);
      opts->ignore_max_val_diff = vdiff;
      idx += 3;
    } else if (EqCase(argv[idx], "LABELS")) {
      idx++;
      *has_labels = true;
      opts->labels.clear();
      if ((argc - idx) % 2 != 0) {
        *err = "ERR TSDB: LABELS must have an even number of arguments";
        return false;
      }
      while (idx + 1 < argc) {
        opts->labels.push_back(Label{StrFromArg(argv[idx]), StrFromArg(argv[idx + 1])});
        idx += 2;
      }
    } else {
      *err = "ERR TSDB: syntax error";
      return false;
    }
  }
  return true;
}

// ============================================================================
// TS.CREATE
// ============================================================================
int TsCreateCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 2) return RedisModule_WrongArity(ctx);

  TimeSeriesOptions opts = DefaultOptionsFromConfig();
  DuplicatePolicy dummy_dup = DuplicatePolicy::kDefault;
  bool has_labels = false;
  std::string err;
  if (!ParseSeriesCreateOptions(argv, argc, 2, false, &opts, &dummy_dup, &has_labels, &err)) {
    return RedisModule_ReplyWithError(ctx, err.c_str());
  }

  RedisModuleKey* key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, argv[1], REDISMODULE_WRITE));
  if (RedisModule_KeyType(key) != REDISMODULE_KEYTYPE_EMPTY) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: key already exists");
  }

  TimeSeries* ts = TimeSeries::Create(opts);
  if (!ts) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: out of memory");
  }

  RedisModule_ModuleTypeSetValue(key, TsModuleType, ts);
  RedisModule_CloseKey(key);

  int dbid = RedisModule_GetSelectedDb(ctx);
  LabelIndexManager::Instance().GetDb(dbid).Upsert(StrFromArg(argv[1]), ts->Labels());

  RedisModule_ReplicateVerbatim(ctx);
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

// ============================================================================
// TS.ALTER
// ============================================================================
int TsAlterCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 2) return RedisModule_WrongArity(ctx);

  bool set_ret = false, set_cs = false, set_dup = false, set_ign = false, set_labels = false;
  uint64_t ret_ms = 0, ign_t = 0;
  uint32_t cs_bytes = kDefaultChunkSizeBytes;
  DuplicatePolicy dup_pol = DuplicatePolicy::kBlock;
  double ign_v = 0.0;
  std::vector<Label> labels;

  int idx = 2;
  while (idx < argc) {
    if (EqCase(argv[idx], "RETENTION")) {
      if (idx + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR TSDB: missing RETENTION value");
      long long r = 0;
      if (RedisModule_StringToLongLong(argv[idx + 1], &r) != REDISMODULE_OK || r < 0) {
        return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid RETENTION value");
      }
      set_ret = true;
      ret_ms = static_cast<uint64_t>(r);
      idx += 2;
    } else if (EqCase(argv[idx], "CHUNK_SIZE")) {
      if (idx + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR TSDB: missing CHUNK_SIZE value");
      long long cs = 0;
      if (RedisModule_StringToLongLong(argv[idx + 1], &cs) != REDISMODULE_OK ||
          cs < static_cast<long long>(kMinChunkSizeBytes) ||
          cs > static_cast<long long>(kMaxChunkSizeBytes) || (cs % 8 != 0)) {
        return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid CHUNK_SIZE value");
      }
      set_cs = true;
      cs_bytes = static_cast<uint32_t>(cs);
      idx += 2;
    } else if (EqCase(argv[idx], "DUPLICATE_POLICY")) {
      if (idx + 1 >= argc || !ParseDuplicatePolicy(argv[idx + 1], &dup_pol)) {
        return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid DUPLICATE_POLICY");
      }
      set_dup = true;
      idx += 2;
    } else if (EqCase(argv[idx], "IGNORE")) {
      if (idx + 2 >= argc) return RedisModule_ReplyWithError(ctx, "ERR TSDB: missing IGNORE arguments");
      long long td = 0;
      double vd = 0.0;
      if (RedisModule_StringToLongLong(argv[idx + 1], &td) != REDISMODULE_OK || td < 0 ||
          !ParseDoubleArg(argv[idx + 2], &vd) || vd < 0.0 || std::isnan(vd)) {
        return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid IGNORE arguments");
      }
      set_ign = true;
      ign_t = static_cast<uint64_t>(td);
      ign_v = vd;
      idx += 3;
    } else if (EqCase(argv[idx], "LABELS")) {
      idx++;
      set_labels = true;
      labels.clear();
      if ((argc - idx) % 2 != 0) {
        return RedisModule_ReplyWithError(ctx, "ERR TSDB: LABELS must have an even number of arguments");
      }
      while (idx + 1 < argc) {
        labels.push_back(Label{StrFromArg(argv[idx]), StrFromArg(argv[idx + 1])});
        idx += 2;
      }
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR TSDB: syntax error");
    }
  }

  RedisModuleKey* key = nullptr;
  TimeSeries* ts = OpenExistingTs(ctx, argv[1], REDISMODULE_WRITE, &key);
  if (!ts) return REDISMODULE_OK;

  ts->Alter(set_ret, ret_ms, set_cs, cs_bytes, set_dup, dup_pol, set_ign, ign_t, ign_v, set_labels, labels);
  if (set_labels) {
    int dbid = RedisModule_GetSelectedDb(ctx);
    LabelIndexManager::Instance().GetDb(dbid).Upsert(StrFromArg(argv[1]), ts->Labels());
  }
  RedisModule_CloseKey(key);

  RedisModule_ReplicateVerbatim(ctx);
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

// ============================================================================
// TS.ADD
// ============================================================================
int TsAddCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 4) return RedisModule_WrongArity(ctx);

  int64_t ts_val = 0;
  bool is_star = false;
  if (!ParseTimestampArg(argv[2], &ts_val, &is_star)) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid timestamp");
  }
  double val = 0.0;
  if (!ParseDoubleArg(argv[3], &val)) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid value");
  }

  TimeSeriesOptions opts = DefaultOptionsFromConfig();
  DuplicatePolicy on_dup = DuplicatePolicy::kDefault;
  bool has_labels = false;
  std::string err;
  if (!ParseSeriesCreateOptions(argv, argc, 4, true, &opts, &on_dup, &has_labels, &err)) {
    return RedisModule_ReplyWithError(ctx, err.c_str());
  }

  RedisModuleKey* key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, argv[1], REDISMODULE_WRITE));
  int ktype = RedisModule_KeyType(key);
  TimeSeries* ts = nullptr;
  bool created = false;

  if (ktype == REDISMODULE_KEYTYPE_EMPTY) {
    ts = TimeSeries::Create(opts);
    if (!ts) {
      RedisModule_CloseKey(key);
      return RedisModule_ReplyWithError(ctx, "ERR TSDB: out of memory");
    }
    RedisModule_ModuleTypeSetValue(key, TsModuleType, ts);
    created = true;
  } else if (RedisModule_ModuleTypeGetType(key) == TsModuleType) {
    ts = static_cast<TimeSeries*>(RedisModule_ModuleTypeGetValue(key));
  } else {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }

  std::vector<CompactionFlush> flushes;
  AddStatus st = ts->AddSample(ts_val, val, on_dup, &flushes);
  if (created && st != AddStatus::kOk && st != AddStatus::kIgnored) {
    RedisModule_DeleteKey(key);
    RedisModule_CloseKey(key);
  } else {
    if (created) {
      int dbid = RedisModule_GetSelectedDb(ctx);
      LabelIndexManager::Instance().GetDb(dbid).Upsert(StrFromArg(argv[1]), ts->Labels());
    }
    RedisModule_CloseKey(key);
  }

  if (st == AddStatus::kDuplicateBlocked) {
    return RedisModule_ReplyWithError(
        ctx, "ERR TSDB: Error at upsert, update is not supported when DUPLICATE_POLICY is set to BLOCK mode");
  }
  if (st == AddStatus::kOlderThanRetention) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: Timestamp is older than retention");
  }
  if (st == AddStatus::kOutOfMemory) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: out of memory");
  }

  if (!flushes.empty()) {
    ApplyCompactionFlushes(ctx, flushes);
  }

  GetTsMetrics().adds_executed.fetch_add(1, std::memory_order_relaxed);

  // Skip replication if ignored on an existing key (no-op).
  if (created || st != AddStatus::kIgnored) {
    // Deterministic replication: replace '*' with concrete timestamp!
    if (is_star) {
      std::vector<RedisModuleString*> rep_args;
      rep_args.reserve(static_cast<size_t>(argc - 1));
      RedisModuleString* ts_str = RedisModule_CreateStringFromLongLong(ctx, static_cast<long long>(ts_val));
      rep_args.push_back(argv[1]);
      rep_args.push_back(ts_str);
      for (int i = 3; i < argc; i++) rep_args.push_back(argv[i]);
      RedisModule_Replicate(ctx, "TS.ADD", "v", rep_args.data(), rep_args.size());
      RedisModule_FreeString(ctx, ts_str);
    } else {
      RedisModule_ReplicateVerbatim(ctx);
    }
  }

  return RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ts_val));
}

// ============================================================================
// TS.MADD
// ============================================================================
int TsMaddCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 4 || ((argc - 1) % 3) != 0) return RedisModule_WrongArity(ctx);

  int count = (argc - 1) / 3;
  RedisModule_ReplyWithArray(ctx, count);

  std::vector<RedisModuleString*> rep_args;
  std::vector<RedisModuleString*> owned_strs;
  rep_args.reserve(static_cast<size_t>(argc - 1));
  bool any_succeeded = false;

  for (int i = 0; i < count; i++) {
    RedisModuleString* key_arg = argv[1 + i * 3];
    RedisModuleString* ts_arg = argv[2 + i * 3];
    RedisModuleString* val_arg = argv[3 + i * 3];

    int64_t ts_val = 0;
    bool is_star = false;
    double val = 0.0;
    if (!ParseTimestampArg(ts_arg, &ts_val, &is_star)) {
      RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid timestamp");
      continue;
    }
    if (!ParseDoubleArg(val_arg, &val)) {
      RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid value");
      continue;
    }

    RedisModuleKey* key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, key_arg, REDISMODULE_WRITE));
    int ktype = RedisModule_KeyType(key);
    if (ktype == REDISMODULE_KEYTYPE_EMPTY) {
      RedisModule_CloseKey(key);
      RedisModule_ReplyWithError(ctx, "ERR TSDB: the key does not exist");
      continue;
    }
    if (RedisModule_ModuleTypeGetType(key) != TsModuleType) {
      RedisModule_CloseKey(key);
      RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
      continue;
    }

    auto* ts = static_cast<TimeSeries*>(RedisModule_ModuleTypeGetValue(key));
    std::vector<CompactionFlush> flushes;
    AddStatus st = ts->AddSample(ts_val, val, DuplicatePolicy::kDefault, &flushes);
    RedisModule_CloseKey(key);

    if (st == AddStatus::kDuplicateBlocked) {
      RedisModule_ReplyWithError(
          ctx, "ERR TSDB: Error at upsert, update is not supported when DUPLICATE_POLICY is set to BLOCK mode");
      continue;
    }
    if (st == AddStatus::kOlderThanRetention) {
      RedisModule_ReplyWithError(ctx, "ERR TSDB: Timestamp is older than retention");
      continue;
    }
    if (st == AddStatus::kOutOfMemory) {
      RedisModule_ReplyWithError(ctx, "ERR TSDB: out of memory");
      continue;
    }

    if (!flushes.empty()) {
      ApplyCompactionFlushes(ctx, flushes);
    }

    RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ts_val));
    any_succeeded = true;

    rep_args.push_back(key_arg);
    if (is_star) {
      RedisModuleString* s = RedisModule_CreateStringFromLongLong(ctx, static_cast<long long>(ts_val));
      owned_strs.push_back(s);
      rep_args.push_back(s);
    } else {
      rep_args.push_back(ts_arg);
    }
    rep_args.push_back(val_arg);
  }

  GetTsMetrics().madds_executed.fetch_add(1, std::memory_order_relaxed);
  if (any_succeeded) {
    RedisModule_Replicate(ctx, "TS.MADD", "v", rep_args.data(), rep_args.size());
  }
  for (auto* s : owned_strs) RedisModule_FreeString(ctx, s);
  return REDISMODULE_OK;
}

// ============================================================================
// TS.INCRBY / TS.DECRBY
// ============================================================================
int TsIncrDecrCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc, bool is_decr) {
  if (argc < 3) return RedisModule_WrongArity(ctx);

  double delta = 0.0;
  if (!ParseDoubleArg(argv[2], &delta) || std::isnan(delta)) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid value");
  }
  if (is_decr) delta = -delta;

  TimeSeriesOptions opts = DefaultOptionsFromConfig();
  bool has_ts = false;
  bool is_star = true;
  int64_t ts_val = static_cast<int64_t>(RedisModule_Milliseconds());

  int idx = 3;
  while (idx < argc) {
    if (EqCase(argv[idx], "TIMESTAMP")) {
      if (idx + 1 >= argc || !ParseTimestampArg(argv[idx + 1], &ts_val, &is_star)) {
        return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid timestamp");
      }
      has_ts = true;
      idx += 2;
    } else if (EqCase(argv[idx], "RETENTION")) {
      if (idx + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR TSDB: missing RETENTION value");
      long long r = 0;
      if (RedisModule_StringToLongLong(argv[idx + 1], &r) != REDISMODULE_OK || r < 0) {
        return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid RETENTION value");
      }
      opts.retention_ms = static_cast<uint64_t>(r);
      idx += 2;
    } else if (EqCase(argv[idx], "ENCODING")) {
      if (idx + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR TSDB: missing ENCODING value");
      if (EqCase(argv[idx + 1], "COMPRESSED")) {
        opts.encoding = ChunkEncoding::kCompressed;
      } else if (EqCase(argv[idx + 1], "UNCOMPRESSED")) {
        opts.encoding = ChunkEncoding::kUncompressed;
      } else {
        return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid ENCODING value");
      }
      idx += 2;
    } else if (EqCase(argv[idx], "UNCOMPRESSED")) {
      opts.encoding = ChunkEncoding::kUncompressed;
      idx += 1;
    } else if (EqCase(argv[idx], "COMPRESSED")) {
      opts.encoding = ChunkEncoding::kCompressed;
      idx += 1;
    } else if (EqCase(argv[idx], "CHUNK_SIZE")) {
      if (idx + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR TSDB: missing CHUNK_SIZE value");
      long long cs = 0;
      if (RedisModule_StringToLongLong(argv[idx + 1], &cs) != REDISMODULE_OK ||
          cs < static_cast<long long>(kMinChunkSizeBytes) ||
          cs > static_cast<long long>(kMaxChunkSizeBytes) || (cs % 8 != 0)) {
        return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid CHUNK_SIZE value");
      }
      opts.chunk_size_bytes = static_cast<uint32_t>(cs);
      idx += 2;
    } else if (EqCase(argv[idx], "IGNORE")) {
      if (idx + 2 >= argc) return RedisModule_ReplyWithError(ctx, "ERR TSDB: missing IGNORE arguments");
      long long td = 0;
      double vd = 0.0;
      if (RedisModule_StringToLongLong(argv[idx + 1], &td) != REDISMODULE_OK || td < 0 ||
          !ParseDoubleArg(argv[idx + 2], &vd) || vd < 0.0 || std::isnan(vd)) {
        return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid IGNORE arguments");
      }
      opts.ignore_max_time_diff = static_cast<uint64_t>(td);
      opts.ignore_max_val_diff = vd;
      idx += 3;
    } else if (EqCase(argv[idx], "LABELS")) {
      idx++;
      opts.labels.clear();
      if ((argc - idx) % 2 != 0) {
        return RedisModule_ReplyWithError(ctx, "ERR TSDB: LABELS must have an even number of arguments");
      }
      while (idx + 1 < argc) {
        opts.labels.push_back(Label{StrFromArg(argv[idx]), StrFromArg(argv[idx + 1])});
        idx += 2;
      }
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR TSDB: syntax error");
    }
  }

  RedisModuleKey* key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, argv[1], REDISMODULE_WRITE));
  int ktype = RedisModule_KeyType(key);
  TimeSeries* ts = nullptr;
  bool created = false;

  if (ktype == REDISMODULE_KEYTYPE_EMPTY) {
    ts = TimeSeries::Create(opts);
    if (!ts) {
      RedisModule_CloseKey(key);
      return RedisModule_ReplyWithError(ctx, "ERR TSDB: out of memory");
    }
    RedisModule_ModuleTypeSetValue(key, TsModuleType, ts);
    created = true;
  } else if (RedisModule_ModuleTypeGetType(key) == TsModuleType) {
    ts = static_cast<TimeSeries*>(RedisModule_ModuleTypeGetValue(key));
  } else {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }

  if (!ts->Empty()) {
    if (!has_ts || is_star) {
      if (ts_val < ts->LastTimestamp()) ts_val = ts->LastTimestamp();
    } else if (ts_val < ts->LastTimestamp()) {
      RedisModule_CloseKey(key);
      return RedisModule_ReplyWithError(
          ctx, "ERR TSDB: Timestamp must be equal to or higher than the maximum existing timestamp");
    }
  }

  double new_val = (ts->Empty() ? 0.0 : ts->LastValue()) + delta;
  std::vector<CompactionFlush> flushes;
  AddStatus st = ts->AddSample(ts_val, new_val, DuplicatePolicy::kLast, &flushes);
  if (st != AddStatus::kOk && st != AddStatus::kIgnored) {
    if (created) RedisModule_DeleteKey(key);
    RedisModule_CloseKey(key);
    if (st == AddStatus::kOlderThanRetention) {
      return RedisModule_ReplyWithError(ctx, "ERR TSDB: Timestamp is older than retention");
    }
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: out of memory");
  }
  if (created) {
    int dbid = RedisModule_GetSelectedDb(ctx);
    LabelIndexManager::Instance().GetDb(dbid).Upsert(StrFromArg(argv[1]), ts->Labels());
  }
  RedisModule_CloseKey(key);

  if (!flushes.empty()) ApplyCompactionFlushes(ctx, flushes);

  // Deterministic replication with resolved concrete timestamp (never strip inside LABELS)
  if (created || st != AddStatus::kIgnored) {
    const char* cmd_name = is_decr ? "TS.DECRBY" : "TS.INCRBY";
    std::vector<RedisModuleString*> rep_args;
    RedisModuleString* kw_ts = RedisModule_CreateString(ctx, "TIMESTAMP", 9);
    RedisModuleString* ts_str = RedisModule_CreateStringFromLongLong(ctx, static_cast<long long>(ts_val));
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
    RedisModule_Replicate(ctx, cmd_name, "v", rep_args.data(), rep_args.size());
    RedisModule_FreeString(ctx, kw_ts);
    RedisModule_FreeString(ctx, ts_str);
  }

  return RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ts_val));
}

int TsIncrByCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return TsIncrDecrCmd(ctx, argv, argc, false);
}

int TsDecrByCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return TsIncrDecrCmd(ctx, argv, argc, true);
}

// ============================================================================
// TS.DEL
// ============================================================================
int TsDelCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 4) return RedisModule_WrongArity(ctx);

  int64_t from_ts = 0, to_ts = 0;
  if (!ParseRangeBound(argv[2], &from_ts, true) || !ParseRangeBound(argv[3], &to_ts, false)) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid timestamp");
  }

  RedisModuleKey* key = nullptr;
  TimeSeries* ts = OpenExistingTs(ctx, argv[1], REDISMODULE_WRITE, &key);
  if (!ts) return REDISMODULE_OK;

  uint64_t deleted = ts->DeleteRange(from_ts, to_ts);
  RedisModule_CloseKey(key);

  if (deleted > 0) {
    RedisModule_ReplicateVerbatim(ctx);
  }
  return RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(deleted));
}

// ============================================================================
// TS.GET
// ============================================================================
int TsGetCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 2 || argc > 3) return RedisModule_WrongArity(ctx);
  bool latest = false;
  if (argc == 3) {
    if (!EqCase(argv[2], "LATEST")) return RedisModule_ReplyWithError(ctx, "ERR TSDB: syntax error");
    latest = true;
  }

  RedisModuleKey* key = nullptr;
  TimeSeries* ts = OpenExistingTs(ctx, argv[1], REDISMODULE_READ, &key);
  if (!ts) return REDISMODULE_OK;

  Sample latest_comp;
  bool has_latest_comp = latest && FetchLatestCompactionSample(ctx, ts, StrFromArg(argv[1]), &latest_comp);
  Sample last;
  bool has_last = ts->GetLastSample(&last);
  RedisModule_CloseKey(key);

  if (has_latest_comp && (!has_last || latest_comp.ts >= last.ts)) {
    ReplyWithSample(ctx, latest_comp);
    return REDISMODULE_OK;
  }
  if (!has_last) {
    return RedisModule_ReplyWithArray(ctx, 0);
  }
  ReplyWithSample(ctx, last);
  return REDISMODULE_OK;
}

// ============================================================================
// TS.MGET
// ============================================================================
int TsMgetCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 3) return RedisModule_WrongArity(ctx);

  bool latest = false;
  bool with_labels = false;
  std::vector<std::string> selected_labels;
  std::vector<LabelFilter> filters;

  int idx = 1;
  bool saw_filter = false;
  while (idx < argc) {
    if (EqCase(argv[idx], "LATEST")) {
      latest = true;
      idx++;
    } else if (EqCase(argv[idx], "WITHLABELS")) {
      if (!selected_labels.empty()) {
        return RedisModule_ReplyWithError(ctx, "ERR TSDB: WITHLABELS and SELECTED_LABELS are mutually exclusive");
      }
      with_labels = true;
      idx++;
    } else if (EqCase(argv[idx], "SELECTED_LABELS")) {
      if (with_labels) {
        return RedisModule_ReplyWithError(ctx, "ERR TSDB: WITHLABELS and SELECTED_LABELS are mutually exclusive");
      }
      idx++;
      while (idx < argc && !EqCase(argv[idx], "FILTER") && !EqCase(argv[idx], "LATEST") &&
             !EqCase(argv[idx], "WITHLABELS")) {
        selected_labels.push_back(StrFromArg(argv[idx]));
        idx++;
      }
    } else if (EqCase(argv[idx], "FILTER")) {
      saw_filter = true;
      idx++;
      while (idx < argc) {
        LabelFilter f;
        if (!ParseFilterExpr(StrFromArg(argv[idx]), &f)) {
          return RedisModule_ReplyWithError(ctx, "ERR TSDB: failed parsing labels");
        }
        filters.push_back(std::move(f));
        idx++;
      }
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR TSDB: syntax error");
    }
  }

  if (!saw_filter || filters.empty()) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: please provide at least one matcher");
  }

  int dbid = RedisModule_GetSelectedDb(ctx);
  std::vector<std::string> matched_keys;
  if (!LabelIndexManager::Instance().GetDb(dbid).Query(filters, &matched_keys)) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: please provide at least one matcher");
  }

  struct MgetItem {
    std::string key;
    std::vector<Label> labels;
    bool has_sample = false;
    Sample sample;
  };
  std::vector<MgetItem> items;
  items.reserve(matched_keys.size());

  for (const auto& k : matched_keys) {
    RedisModuleString* kstr = RedisModule_CreateString(ctx, k.data(), k.size());
    RedisModuleKey* key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, kstr, REDISMODULE_READ));
    if (RedisModule_KeyType(key) != REDISMODULE_KEYTYPE_EMPTY &&
        RedisModule_ModuleTypeGetType(key) == TsModuleType) {
      const auto* ts = static_cast<const TimeSeries*>(RedisModule_ModuleTypeGetValue(key));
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
    RedisModule_CloseKey(key);
    RedisModule_FreeString(ctx, kstr);
  }

  bool is_resp3 = IsResp3(ctx);
  if (is_resp3) {
    RedisModule_ReplyWithMap(ctx, static_cast<long>(items.size()));
    for (const auto& item : items) {
      RedisModule_ReplyWithStringBuffer(ctx, item.key.data(), item.key.size());
      RedisModule_ReplyWithArray(ctx, 2);
      ReplyWithLabels(ctx, item.labels, with_labels, selected_labels, true);
      if (item.has_sample) {
        ReplyWithSample(ctx, item.sample);
      } else {
        RedisModule_ReplyWithArray(ctx, 0);
      }
    }
  } else {
    RedisModule_ReplyWithArray(ctx, static_cast<long>(items.size()));
    for (const auto& item : items) {
      RedisModule_ReplyWithArray(ctx, 3);
      RedisModule_ReplyWithStringBuffer(ctx, item.key.data(), item.key.size());
      ReplyWithLabels(ctx, item.labels, with_labels, selected_labels, false);
      if (item.has_sample) {
        ReplyWithSample(ctx, item.sample);
      } else {
        RedisModule_ReplyWithArray(ctx, 0);
      }
    }
  }
  return REDISMODULE_OK;
}

// ============================================================================
// Common Range Option Parser (shared by RANGE / REVRANGE / MRANGE / MREVRANGE)
// ============================================================================
bool ParseRangeOptions(RedisModuleString** argv, int argc, int idx, bool is_multi, RangeQueryOptions* opts,
                       bool* with_labels, std::vector<std::string>* selected_labels,
                       std::vector<LabelFilter>* filters, bool* has_groupby, std::string* groupby_label,
                       AggType* reducer, std::string* err) {
  bool saw_filter = false;
  while (idx < argc) {
    if (EqCase(argv[idx], "LATEST")) {
      opts->latest = true;
      idx++;
    } else if (EqCase(argv[idx], "FILTER_BY_TS")) {
      idx++;
      opts->has_filter_by_ts = true;
      while (idx < argc) {
        long long t = 0;
        if (RedisModule_StringToLongLong(argv[idx], &t) != REDISMODULE_OK) break;
        opts->filter_ts.push_back(static_cast<int64_t>(t));
        idx++;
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
      if (!selected_labels->empty()) {
        *err = "ERR TSDB: WITHLABELS and SELECTED_LABELS are mutually exclusive";
        return false;
      }
      *with_labels = true;
      idx++;
    } else if (is_multi && EqCase(argv[idx], "SELECTED_LABELS")) {
      if (*with_labels) {
        *err = "ERR TSDB: WITHLABELS and SELECTED_LABELS are mutually exclusive";
        return false;
      }
      idx++;
      while (idx < argc && !EqCase(argv[idx], "FILTER") && !EqCase(argv[idx], "COUNT") &&
             !EqCase(argv[idx], "ALIGN") && !EqCase(argv[idx], "AGGREGATION") &&
             !EqCase(argv[idx], "GROUPBY") && !EqCase(argv[idx], "LATEST") &&
             !EqCase(argv[idx], "WITHLABELS") && !EqCase(argv[idx], "FILTER_BY_TS") &&
             !EqCase(argv[idx], "FILTER_BY_VALUE")) {
        selected_labels->push_back(StrFromArg(argv[idx]));
        idx++;
      }
    } else if (EqCase(argv[idx], "COUNT")) {
      if (idx + 1 >= argc) {
        *err = "ERR TSDB: missing COUNT value";
        return false;
      }
      long long c = 0;
      if (RedisModule_StringToLongLong(argv[idx + 1], &c) != REDISMODULE_OK || c < 0) {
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
      if (EqCase(argv[idx + 1], "-") || EqCase(argv[idx + 1], "start")) {
        opts->align_mode = AlignMode::kStart;
      } else if (EqCase(argv[idx + 1], "+") || EqCase(argv[idx + 1], "end")) {
        opts->align_mode = AlignMode::kEnd;
      } else {
        long long a = 0;
        if (RedisModule_StringToLongLong(argv[idx + 1], &a) != REDISMODULE_OK) {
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
      if (RedisModule_StringToLongLong(argv[idx + 2], &dur) != REDISMODULE_OK || dur <= 0) {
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
        filters->push_back(std::move(f));
        idx++;
      }
    } else if (is_multi && EqCase(argv[idx], "GROUPBY")) {
      if (idx + 3 >= argc || !EqCase(argv[idx + 2], "REDUCE")) {
        *err = "ERR TSDB: invalid GROUPBY REDUCE syntax";
        return false;
      }
      *has_groupby = true;
      *groupby_label = StrFromArg(argv[idx + 1]);
      if (!ParseAggType(argv[idx + 3], reducer, false)) {
        *err = "ERR TSDB: invalid REDUCE aggregation type";
        return false;
      }
      idx += 4;
    } else {
      *err = "ERR TSDB: syntax error";
      return false;
    }
  }

  if (is_multi && (!saw_filter || filters->empty())) {
    *err = "ERR TSDB: please provide at least one matcher";
    return false;
  }
  return true;
}

// ============================================================================
// TS.RANGE / TS.REVRANGE
// ============================================================================
int TsRangeCommonCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc, bool reverse) {
  if (argc < 4) return RedisModule_WrongArity(ctx);

  RangeQueryOptions opts;
  opts.reverse = reverse;
  if (!ParseRangeBound(argv[2], &opts.from_ts, true) || !ParseRangeBound(argv[3], &opts.to_ts, false)) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid timestamp");
  }

  bool with_labels = false;
  std::vector<std::string> selected_labels;
  std::vector<LabelFilter> filters;
  bool has_groupby = false;
  std::string groupby_label;
  AggType reducer = AggType::kNone;
  std::string err;

  if (!ParseRangeOptions(argv, argc, 4, false, &opts, &with_labels, &selected_labels, &filters,
                         &has_groupby, &groupby_label, &reducer, &err)) {
    return RedisModule_ReplyWithError(ctx, err.c_str());
  }

  RedisModuleKey* key = nullptr;
  TimeSeries* ts = OpenExistingTs(ctx, argv[1], REDISMODULE_READ, &key);
  if (!ts) return REDISMODULE_OK;

  Sample latest_comp;
  const Sample* latest_ptr = nullptr;
  if (opts.latest && FetchLatestCompactionSample(ctx, ts, StrFromArg(argv[1]), &latest_comp)) {
    latest_ptr = &latest_comp;
  }

  std::vector<Sample> samples;
  ExecuteRangeQuery(*ts, opts, latest_ptr, &samples);
  RedisModule_CloseKey(key);

  GetTsMetrics().ranges_executed.fetch_add(1, std::memory_order_relaxed);
  RedisModule_ReplyWithArray(ctx, static_cast<long>(samples.size()));
  for (const auto& s : samples) {
    ReplyWithSample(ctx, s);
  }
  return REDISMODULE_OK;
}

int TsRangeCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return TsRangeCommonCmd(ctx, argv, argc, false);
}

int TsRevRangeCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return TsRangeCommonCmd(ctx, argv, argc, true);
}

// ============================================================================
// TS.MRANGE / TS.MREVRANGE
// ============================================================================
int TsMrangeCommonCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc, bool reverse) {
  if (argc < 5) return RedisModule_WrongArity(ctx);

  RangeQueryOptions opts;
  opts.reverse = reverse;
  if (!ParseRangeBound(argv[1], &opts.from_ts, true) || !ParseRangeBound(argv[2], &opts.to_ts, false)) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid timestamp");
  }

  bool with_labels = false;
  std::vector<std::string> selected_labels;
  std::vector<LabelFilter> filters;
  bool has_groupby = false;
  std::string groupby_label;
  AggType reducer = AggType::kNone;
  std::string err;

  if (!ParseRangeOptions(argv, argc, 3, true, &opts, &with_labels, &selected_labels, &filters,
                         &has_groupby, &groupby_label, &reducer, &err)) {
    return RedisModule_ReplyWithError(ctx, err.c_str());
  }

  int dbid = RedisModule_GetSelectedDb(ctx);
  std::vector<std::string> matched_keys;
  if (!LabelIndexManager::Instance().GetDb(dbid).Query(filters, &matched_keys)) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: please provide at least one matcher");
  }

  GetTsMetrics().mranges_executed.fetch_add(1, std::memory_order_relaxed);

  if (has_groupby) {
    // For GROUPBY REDUCE, apply COUNT after reduction, not per-series.
    RangeQueryOptions series_opts = opts;
    series_opts.has_count_limit = false;

    std::vector<GroupReduceInput> inputs;
    std::unordered_map<std::string, std::vector<std::string>> group_sources;

    for (const auto& k : matched_keys) {
      RedisModuleString* kstr = RedisModule_CreateString(ctx, k.data(), k.size());
      RedisModuleKey* key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, kstr, REDISMODULE_READ));
      if (RedisModule_KeyType(key) != REDISMODULE_KEYTYPE_EMPTY &&
          RedisModule_ModuleTypeGetType(key) == TsModuleType) {
        const auto* ts = static_cast<const TimeSeries*>(RedisModule_ModuleTypeGetValue(key));
        const std::string* gv = ts->GetLabel(groupby_label);
        if (gv) {
          Sample latest_comp;
          const Sample* latest_ptr = nullptr;
          if (series_opts.latest && FetchLatestCompactionSample(ctx, ts, k, &latest_comp)) {
            latest_ptr = &latest_comp;
          }
          GroupReduceInput inp;
          inp.group_value = *gv;
          ExecuteRangeQuery(*ts, series_opts, latest_ptr, &inp.samples);
          group_sources[*gv].push_back(k);
          inputs.push_back(std::move(inp));
        }
      }
      RedisModule_CloseKey(key);
      RedisModule_FreeString(ctx, kstr);
    }

    std::vector<GroupReduceOutput> groups;
    ExecuteGroupByReduce(inputs, reducer, reverse, &groups);

    std::string red_lower = AggTypeName(reducer);
    for (char& c : red_lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    bool is_resp3 = IsResp3(ctx);
    if (is_resp3) {
      RedisModule_ReplyWithMap(ctx, static_cast<long>(groups.size()));
    } else {
      RedisModule_ReplyWithArray(ctx, static_cast<long>(groups.size()));
    }
    for (auto& g : groups) {
      if (opts.has_count_limit && g.samples.size() > opts.count_limit) {
        g.samples.resize(opts.count_limit);
      }
      std::string gkey = groupby_label + "=" + g.group_value;
      std::vector<Label> glabels;
      if (with_labels || !selected_labels.empty()) {
        glabels.push_back(Label{groupby_label, g.group_value});
        glabels.push_back(Label{"__reducer__", red_lower});
        std::string srcs;
        const auto& skeys = group_sources[g.group_value];
        for (size_t i = 0; i < skeys.size(); i++) {
          if (i > 0) srcs.push_back(',');
          srcs.append(skeys[i]);
        }
        glabels.push_back(Label{"__source__", srcs});
        std::sort(glabels.begin(), glabels.end(),
                  [](const Label& a, const Label& b) { return a.key < b.key; });
      }
      if (is_resp3) {
        RedisModule_ReplyWithStringBuffer(ctx, gkey.data(), gkey.size());
        RedisModule_ReplyWithArray(ctx, 3);
        ReplyWithLabels(ctx, glabels, with_labels, selected_labels, true);
        RedisModule_ReplyWithMap(ctx, 0);  // metadata map (empty)
        RedisModule_ReplyWithArray(ctx, static_cast<long>(g.samples.size()));
        for (const auto& s : g.samples) ReplyWithSample(ctx, s);
      } else {
        RedisModule_ReplyWithArray(ctx, 3);
        RedisModule_ReplyWithStringBuffer(ctx, gkey.data(), gkey.size());
        ReplyWithLabels(ctx, glabels, with_labels, selected_labels, false);
        RedisModule_ReplyWithArray(ctx, static_cast<long>(g.samples.size()));
        for (const auto& s : g.samples) ReplyWithSample(ctx, s);
      }
    }
    return REDISMODULE_OK;
  }

  struct MrangeItem {
    std::string key;
    std::vector<Label> labels;
    std::vector<Sample> samples;
  };
  std::vector<MrangeItem> items;
  items.reserve(matched_keys.size());

  for (const auto& k : matched_keys) {
    RedisModuleString* kstr = RedisModule_CreateString(ctx, k.data(), k.size());
    RedisModuleKey* key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, kstr, REDISMODULE_READ));
    if (RedisModule_KeyType(key) != REDISMODULE_KEYTYPE_EMPTY &&
        RedisModule_ModuleTypeGetType(key) == TsModuleType) {
      const auto* ts = static_cast<const TimeSeries*>(RedisModule_ModuleTypeGetValue(key));
      Sample latest_comp;
      const Sample* latest_ptr = nullptr;
      if (opts.latest && FetchLatestCompactionSample(ctx, ts, k, &latest_comp)) {
        latest_ptr = &latest_comp;
      }
      MrangeItem item;
      item.key = k;
      if (with_labels || !selected_labels.empty()) item.labels = ts->Labels();
      ExecuteRangeQuery(*ts, opts, latest_ptr, &item.samples);
      items.push_back(std::move(item));
    }
    RedisModule_CloseKey(key);
    RedisModule_FreeString(ctx, kstr);
  }

  bool is_resp3 = IsResp3(ctx);
  if (is_resp3) {
    RedisModule_ReplyWithMap(ctx, static_cast<long>(items.size()));
    for (const auto& item : items) {
      RedisModule_ReplyWithStringBuffer(ctx, item.key.data(), item.key.size());
      RedisModule_ReplyWithArray(ctx, 3);
      ReplyWithLabels(ctx, item.labels, with_labels, selected_labels, true);
      RedisModule_ReplyWithMap(ctx, 0);  // metadata map (empty)
      RedisModule_ReplyWithArray(ctx, static_cast<long>(item.samples.size()));
      for (const auto& s : item.samples) ReplyWithSample(ctx, s);
    }
  } else {
    RedisModule_ReplyWithArray(ctx, static_cast<long>(items.size()));
    for (const auto& item : items) {
      RedisModule_ReplyWithArray(ctx, 3);
      RedisModule_ReplyWithStringBuffer(ctx, item.key.data(), item.key.size());
      ReplyWithLabels(ctx, item.labels, with_labels, selected_labels, false);
      RedisModule_ReplyWithArray(ctx, static_cast<long>(item.samples.size()));
      for (const auto& s : item.samples) ReplyWithSample(ctx, s);
    }
  }
  return REDISMODULE_OK;
}

int TsMrangeCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return TsMrangeCommonCmd(ctx, argv, argc, false);
}

int TsMrevRangeCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return TsMrangeCommonCmd(ctx, argv, argc, true);
}

// ============================================================================
// TS.QUERYINDEX
// ============================================================================
int TsQueryIndexCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 2) return RedisModule_WrongArity(ctx);

  std::vector<LabelFilter> filters;
  filters.reserve(static_cast<size_t>(argc - 1));
  for (int i = 1; i < argc; i++) {
    LabelFilter f;
    if (!ParseFilterExpr(StrFromArg(argv[i]), &f)) {
      return RedisModule_ReplyWithError(ctx, "ERR TSDB: failed parsing labels");
    }
    filters.push_back(std::move(f));
  }

  int dbid = RedisModule_GetSelectedDb(ctx);
  std::vector<std::string> keys;
  if (!LabelIndexManager::Instance().GetDb(dbid).Query(filters, &keys)) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: please provide at least one matcher");
  }

  RedisModule_ReplyWithArray(ctx, static_cast<long>(keys.size()));
  for (const auto& k : keys) {
    RedisModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
  }
  return REDISMODULE_OK;
}

// ============================================================================
// TS.CREATERULE / TS.DELETERULE
// ============================================================================
int TsCreateRuleCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 6 || argc > 7) return RedisModule_WrongArity(ctx);
  if (!EqCase(argv[3], "AGGREGATION")) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: syntax error");
  }

  AggType agg = AggType::kNone;
  if (!ParseAggType(argv[4], &agg, true)) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: unknown aggregation type");
  }
  long long bucket_dur = 0;
  if (RedisModule_StringToLongLong(argv[5], &bucket_dur) != REDISMODULE_OK || bucket_dur <= 0) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid bucket duration");
  }
  long long align_ts = 0;
  if (argc == 7) {
    if (RedisModule_StringToLongLong(argv[6], &align_ts) != REDISMODULE_OK) {
      return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid align timestamp");
    }
  }

  std::string src_name = StrFromArg(argv[1]);
  std::string dst_name = StrFromArg(argv[2]);
  if (src_name == dst_name) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: source and destination keys cannot be the same");
  }

  RedisModuleKey* skey = nullptr;
  TimeSeries* src_ts = OpenExistingTs(ctx, argv[1], REDISMODULE_WRITE, &skey);
  if (!src_ts) return REDISMODULE_OK;

  RedisModuleKey* dkey = nullptr;
  TimeSeries* dst_ts = OpenExistingTs(ctx, argv[2], REDISMODULE_WRITE, &dkey);
  if (!dst_ts) {
    RedisModule_CloseKey(skey);
    return REDISMODULE_OK;
  }

  if (!src_ts->SourceKey().empty()) {
    RedisModule_CloseKey(dkey);
    RedisModule_CloseKey(skey);
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: source key cannot be a compaction destination");
  }
  if (!dst_ts->SourceKey().empty()) {
    // Auto-clear stale source_key_ if the previous source key was deleted/expired.
    RedisModuleString* old_src_str =
        RedisModule_CreateString(ctx, dst_ts->SourceKey().data(), dst_ts->SourceKey().size());
    RedisModuleKey* old_skey = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, old_src_str, REDISMODULE_READ));
    bool still_bound = false;
    if (RedisModule_KeyType(old_skey) != REDISMODULE_KEYTYPE_EMPTY &&
        RedisModule_ModuleTypeGetType(old_skey) == TsModuleType) {
      const auto* old_src = static_cast<const TimeSeries*>(RedisModule_ModuleTypeGetValue(old_skey));
      still_bound = old_src->HasRuleTo(dst_name);
    }
    RedisModule_CloseKey(old_skey);
    RedisModule_FreeString(ctx, old_src_str);
    if (still_bound) {
      RedisModule_CloseKey(dkey);
      RedisModule_CloseKey(skey);
      return RedisModule_ReplyWithError(ctx, "ERR TSDB: the destination key already has a src rule");
    }
    dst_ts->ClearSourceKey();
  }
  if (src_ts->HasRuleTo(dst_name)) {
    RedisModule_CloseKey(dkey);
    RedisModule_CloseKey(skey);
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: compaction rule already exists");
  }

  src_ts->AddRule(dst_name, agg, static_cast<int64_t>(bucket_dur), static_cast<int64_t>(align_ts));
  dst_ts->SetSourceKey(src_name);

  RedisModule_CloseKey(dkey);
  RedisModule_CloseKey(skey);

  RedisModule_ReplicateVerbatim(ctx);
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

int TsDeleteRuleCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 3) return RedisModule_WrongArity(ctx);

  RedisModuleKey* skey = nullptr;
  TimeSeries* src_ts = OpenExistingTs(ctx, argv[1], REDISMODULE_WRITE, &skey);
  if (!src_ts) return REDISMODULE_OK;

  std::string dst_name = StrFromArg(argv[2]);
  if (!src_ts->DeleteRule(dst_name)) {
    RedisModule_CloseKey(skey);
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: compaction rule does not exist");
  }

  RedisModuleKey* dkey = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, argv[2], REDISMODULE_WRITE));
  if (RedisModule_KeyType(dkey) != REDISMODULE_KEYTYPE_EMPTY &&
      RedisModule_ModuleTypeGetType(dkey) == TsModuleType) {
    auto* dst_ts = static_cast<TimeSeries*>(RedisModule_ModuleTypeGetValue(dkey));
    dst_ts->ClearSourceKey();
  }
  RedisModule_CloseKey(dkey);
  RedisModule_CloseKey(skey);

  RedisModule_ReplicateVerbatim(ctx);
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

// ============================================================================
// TS.INFO
// ============================================================================
int TsInfoCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 2 || argc > 3) return RedisModule_WrongArity(ctx);
  bool debug = false;
  if (argc == 3) {
    if (!EqCase(argv[2], "DEBUG")) return RedisModule_ReplyWithError(ctx, "ERR TSDB: syntax error");
    debug = true;
  }

  RedisModuleKey* key = nullptr;
  TimeSeries* ts = OpenExistingTs(ctx, argv[1], REDISMODULE_READ, &key);
  if (!ts) return REDISMODULE_OK;

  long fields = debug ? 15 : 14;
  RedisModule_ReplyWithMap(ctx, fields);

  RedisModule_ReplyWithSimpleString(ctx, "totalSamples");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->TotalSamples()));

  RedisModule_ReplyWithSimpleString(ctx, "memoryUsage");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->MemoryUsage()));

  RedisModule_ReplyWithSimpleString(ctx, "firstTimestamp");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->FirstTimestamp()));

  RedisModule_ReplyWithSimpleString(ctx, "lastTimestamp");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->LastTimestamp()));

  RedisModule_ReplyWithSimpleString(ctx, "retentionTime");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->RetentionMs()));

  RedisModule_ReplyWithSimpleString(ctx, "chunkCount");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->ChunkCount()));

  RedisModule_ReplyWithSimpleString(ctx, "chunkSize");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->ChunkSizeBytes()));

  RedisModule_ReplyWithSimpleString(ctx, "chunkType");
  RedisModule_ReplyWithSimpleString(ctx, ChunkEncodingName(ts->Encoding()));

  RedisModule_ReplyWithSimpleString(ctx, "duplicatePolicy");
  RedisModule_ReplyWithSimpleString(ctx, DuplicatePolicyName(ts->GetDuplicatePolicy()));

  RedisModule_ReplyWithSimpleString(ctx, "ignoreMaxTimeDiff");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ts->IgnoreMaxTimeDiff()));

  RedisModule_ReplyWithSimpleString(ctx, "ignoreMaxValDiff");
  RedisModule_ReplyWithDouble(ctx, ts->IgnoreMaxValDiff());

  bool is_resp3 = IsResp3(ctx);
  RedisModule_ReplyWithSimpleString(ctx, "labels");
  if (is_resp3) {
    RedisModule_ReplyWithMap(ctx, static_cast<long>(ts->Labels().size()));
    for (const auto& l : ts->Labels()) {
      RedisModule_ReplyWithStringBuffer(ctx, l.key.data(), l.key.size());
      RedisModule_ReplyWithStringBuffer(ctx, l.value.data(), l.value.size());
    }
  } else {
    RedisModule_ReplyWithArray(ctx, static_cast<long>(ts->Labels().size()));
    for (const auto& l : ts->Labels()) {
      RedisModule_ReplyWithArray(ctx, 2);
      RedisModule_ReplyWithStringBuffer(ctx, l.key.data(), l.key.size());
      RedisModule_ReplyWithStringBuffer(ctx, l.value.data(), l.value.size());
    }
  }

  RedisModule_ReplyWithSimpleString(ctx, "sourceKey");
  if (ts->SourceKey().empty()) {
    RedisModule_ReplyWithNull(ctx);
  } else {
    RedisModule_ReplyWithStringBuffer(ctx, ts->SourceKey().data(), ts->SourceKey().size());
  }

  RedisModule_ReplyWithSimpleString(ctx, "rules");
  if (is_resp3) {
    RedisModule_ReplyWithMap(ctx, static_cast<long>(ts->Rules().size()));
    for (const auto& r : ts->Rules()) {
      RedisModule_ReplyWithStringBuffer(ctx, r.dest_key.data(), r.dest_key.size());
      RedisModule_ReplyWithArray(ctx, 3);
      RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(r.bucket_duration));
      RedisModule_ReplyWithSimpleString(ctx, AggTypeName(r.agg_type));
      RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(r.align_ts));
    }
  } else {
    RedisModule_ReplyWithArray(ctx, static_cast<long>(ts->Rules().size()));
    for (const auto& r : ts->Rules()) {
      RedisModule_ReplyWithArray(ctx, 4);
      RedisModule_ReplyWithStringBuffer(ctx, r.dest_key.data(), r.dest_key.size());
      RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(r.bucket_duration));
      RedisModule_ReplyWithSimpleString(ctx, AggTypeName(r.agg_type));
      RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(r.align_ts));
    }
  }

  if (debug) {
    RedisModule_ReplyWithSimpleString(ctx, "Chunks");
    RedisModule_ReplyWithArray(ctx, static_cast<long>(ts->ChunkCount()));
    for (size_t i = 0; i < ts->ChunkCount(); i++) {
      const TsChunk* c = ts->ChunkAt(i);
      RedisModule_ReplyWithMap(ctx, 6);
      RedisModule_ReplyWithSimpleString(ctx, "startTimestamp");
      RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(c->FirstTs()));
      RedisModule_ReplyWithSimpleString(ctx, "endTimestamp");
      RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(c->LastTs()));
      RedisModule_ReplyWithSimpleString(ctx, "samples");
      RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(c->Count()));
      RedisModule_ReplyWithSimpleString(ctx, "size");
      RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(c->PayloadBytes()));
      RedisModule_ReplyWithSimpleString(ctx, "bytesPerSample");
      RedisModule_ReplyWithDouble(ctx, c->Count() > 0 ? static_cast<double>(c->PayloadBytes()) / c->Count() : 0.0);
      RedisModule_ReplyWithSimpleString(ctx, "encoding");
      RedisModule_ReplyWithSimpleString(ctx, ChunkEncodingName(c->Encoding()));
    }
  }

  RedisModule_CloseKey(key);
  return REDISMODULE_OK;
}

// ============================================================================
// TS.LOADCHUNK (Internal AOF Rewrite Replay)
// ============================================================================
int TsLoadChunkCmd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 3) return RedisModule_WrongArity(ctx);

  size_t len = 0;
  const char* ptr = RedisModule_StringPtrLen(argv[2], &len);
  RedisModuleKey* key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, argv[1], REDISMODULE_WRITE));
  int ktype = RedisModule_KeyType(key);

  TimeSeries* ts = nullptr;
  if (ktype != REDISMODULE_KEYTYPE_EMPTY) {
    if (RedisModule_ModuleTypeGetType(key) != TsModuleType) {
      RedisModule_CloseKey(key);
      return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
    }
    ts = static_cast<TimeSeries*>(RedisModule_ModuleTypeGetValue(key));
  }

  TimeSeries* prev_ts = ts;
  // Pass destroy_existing=false: RedisModule_ModuleTypeSetValue owns destroying prev_ts on replace!
  if (!ApplyTimeSeriesAofChunk(reinterpret_cast<const uint8_t*>(ptr), len, &ts, false)) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: invalid LOADCHUNK payload");
  }

  if (ts != prev_ts) {
    RedisModule_ModuleTypeSetValue(key, TsModuleType, ts);
    int dbid = RedisModule_GetSelectedDb(ctx);
    LabelIndexManager::Instance().GetDb(dbid).Upsert(StrFromArg(argv[1]), ts->Labels());
  }
  RedisModule_CloseKey(key);

  GetTsMetrics().loadchunks_executed.fetch_add(1, std::memory_order_relaxed);
  RedisModule_ReplicateVerbatim(ctx);
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

// ============================================================================
// Command Registration Helpers (KeySpecs + ACL)
// ============================================================================
bool RegisterSingleKeyCmd(RedisModuleCtx* ctx, const char* name, RedisModuleCmdFunc fn, const char* flags,
                          int arity, bool is_write, const char* acl_cats) {
  if (RedisModule_CreateCommand(ctx, name, fn, flags, 1, 1, 1) != REDISMODULE_OK) return false;
  if (RedisModule_GetCommand && RedisModule_SetCommandInfo) {
    RedisModuleCommand* cmd = RedisModule_GetCommand(ctx, name);
    if (cmd) {
      RedisModuleCommandKeySpec kspecs[2] = {};
      kspecs[0].flags = is_write ? (REDISMODULE_CMD_KEY_RW | REDISMODULE_CMD_KEY_UPDATE)
                                 : (REDISMODULE_CMD_KEY_RO | REDISMODULE_CMD_KEY_ACCESS);
      kspecs[0].begin_search_type = REDISMODULE_KSPEC_BS_INDEX;
      kspecs[0].bs.index.pos = 1;
      kspecs[0].find_keys_type = REDISMODULE_KSPEC_FK_RANGE;
      kspecs[0].fk.range.lastkey = 0;
      kspecs[0].fk.range.keystep = 1;
      kspecs[0].fk.range.limit = 0;

      RedisModuleCommandInfo info = {};
      info.version = REDISMODULE_COMMAND_INFO_VERSION;
      info.arity = arity;
      info.key_specs = kspecs;
      RedisModule_SetCommandInfo(cmd, &info);
      if (RedisModule_SetCommandACLCategories && acl_cats) {
        RedisModule_SetCommandACLCategories(cmd, acl_cats);
      }
    }
  }
  return true;
}

bool RegisterTwoKeyCmd(RedisModuleCtx* ctx, const char* name, RedisModuleCmdFunc fn, const char* flags,
                       int arity, const char* acl_cats) {
  if (RedisModule_CreateCommand(ctx, name, fn, flags, 1, 2, 1) != REDISMODULE_OK) return false;
  if (RedisModule_GetCommand && RedisModule_SetCommandInfo) {
    RedisModuleCommand* cmd = RedisModule_GetCommand(ctx, name);
    if (cmd) {
      RedisModuleCommandKeySpec kspecs[2] = {};
      kspecs[0].flags = REDISMODULE_CMD_KEY_RW | REDISMODULE_CMD_KEY_UPDATE;
      kspecs[0].begin_search_type = REDISMODULE_KSPEC_BS_INDEX;
      kspecs[0].bs.index.pos = 1;
      kspecs[0].find_keys_type = REDISMODULE_KSPEC_FK_RANGE;
      kspecs[0].fk.range.lastkey = 1;
      kspecs[0].fk.range.keystep = 1;
      kspecs[0].fk.range.limit = 0;

      RedisModuleCommandInfo info = {};
      info.version = REDISMODULE_COMMAND_INFO_VERSION;
      info.arity = arity;
      info.key_specs = kspecs;
      RedisModule_SetCommandInfo(cmd, &info);
      if (RedisModule_SetCommandACLCategories && acl_cats) {
        RedisModule_SetCommandACLCategories(cmd, acl_cats);
      }
    }
  }
  return true;
}

bool RegisterNoKeyCmd(RedisModuleCtx* ctx, const char* name, RedisModuleCmdFunc fn, const char* flags,
                      int arity, const char* acl_cats) {
  if (RedisModule_CreateCommand(ctx, name, fn, flags, 0, 0, 0) != REDISMODULE_OK) return false;
  if (RedisModule_GetCommand) {
    RedisModuleCommand* cmd = RedisModule_GetCommand(ctx, name);
    if (cmd) {
      if (RedisModule_SetCommandInfo) {
        RedisModuleCommandInfo info = {};
        info.version = REDISMODULE_COMMAND_INFO_VERSION;
        info.arity = arity;
        RedisModule_SetCommandInfo(cmd, &info);
      }
      if (RedisModule_SetCommandACLCategories && acl_cats) {
        RedisModule_SetCommandACLCategories(cmd, acl_cats);
      }
    }
  }
  return true;
}

}  // namespace

int RegisterTsCommands(RedisModuleCtx* ctx) {
  bool has_ts_cat = (RedisModule_AddACLCategory && RedisModule_AddACLCategory(ctx, "timeseries") == REDISMODULE_OK);
  const char* w_fast = has_ts_cat ? "write fast timeseries" : "write fast";
  const char* w_slow = has_ts_cat ? "write slow timeseries" : "write slow";
  const char* w_admin = has_ts_cat ? "write admin timeseries" : "write admin";
  const char* r_fast = has_ts_cat ? "read fast timeseries" : "read fast";
  const char* r_slow = has_ts_cat ? "read slow timeseries" : "read slow";

  if (!RegisterSingleKeyCmd(ctx, "TS.CREATE", TsCreateCmd, "write deny-oom fast", -2, true, w_fast))
    return REDISMODULE_ERR;
  if (!RegisterSingleKeyCmd(ctx, "TS.ALTER", TsAlterCmd, "write fast", -2, true, w_fast))
    return REDISMODULE_ERR;
  if (!RegisterSingleKeyCmd(ctx, "TS.ADD", TsAddCmd, "write deny-oom fast", -4, true, w_fast))
    return REDISMODULE_ERR;
  if (!RegisterSingleKeyCmd(ctx, "TS.INCRBY", TsIncrByCmd, "write deny-oom fast", -3, true, w_fast))
    return REDISMODULE_ERR;
  if (!RegisterSingleKeyCmd(ctx, "TS.DECRBY", TsDecrByCmd, "write deny-oom fast", -3, true, w_fast))
    return REDISMODULE_ERR;
  if (!RegisterSingleKeyCmd(ctx, "TS.DEL", TsDelCmd, "write", 4, true, w_slow))
    return REDISMODULE_ERR;
  if (!RegisterSingleKeyCmd(ctx, "TS.GET", TsGetCmd, "readonly fast", -2, false, r_fast))
    return REDISMODULE_ERR;
  if (!RegisterSingleKeyCmd(ctx, "TS.RANGE", TsRangeCmd, "readonly", -4, false, r_slow))
    return REDISMODULE_ERR;
  if (!RegisterSingleKeyCmd(ctx, "TS.REVRANGE", TsRevRangeCmd, "readonly", -4, false, r_slow))
    return REDISMODULE_ERR;
  if (!RegisterSingleKeyCmd(ctx, "TS.INFO", TsInfoCmd, "readonly fast", -2, false, r_fast))
    return REDISMODULE_ERR;
  if (!RegisterSingleKeyCmd(ctx, "TS.LOADCHUNK", TsLoadChunkCmd, "write deny-oom", 3, true, w_admin))
    return REDISMODULE_ERR;

  // TS.MADD: keys at indices 1, 4, 7, ... (firstkey=1, lastkey=-1, keystep=3)
  if (RedisModule_CreateCommand(ctx, "TS.MADD", TsMaddCmd, "write deny-oom fast", 1, -1, 3) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RedisModule_GetCommand && RedisModule_SetCommandInfo) {
    RedisModuleCommand* cmd = RedisModule_GetCommand(ctx, "TS.MADD");
    if (cmd) {
      RedisModuleCommandKeySpec kspecs[2] = {};
      kspecs[0].flags = REDISMODULE_CMD_KEY_RW | REDISMODULE_CMD_KEY_UPDATE;
      kspecs[0].begin_search_type = REDISMODULE_KSPEC_BS_INDEX;
      kspecs[0].bs.index.pos = 1;
      kspecs[0].find_keys_type = REDISMODULE_KSPEC_FK_RANGE;
      kspecs[0].fk.range.lastkey = -1;
      kspecs[0].fk.range.keystep = 3;
      kspecs[0].fk.range.limit = 0;

      RedisModuleCommandInfo info = {};
      info.version = REDISMODULE_COMMAND_INFO_VERSION;
      info.arity = -4;
      info.key_specs = kspecs;
      RedisModule_SetCommandInfo(cmd, &info);
      if (RedisModule_SetCommandACLCategories) {
        RedisModule_SetCommandACLCategories(cmd, w_fast);
      }
    }
  }

  // Two-key rule commands
  if (!RegisterTwoKeyCmd(ctx, "TS.CREATERULE", TsCreateRuleCmd, "write fast", -6, w_fast))
    return REDISMODULE_ERR;
  if (!RegisterTwoKeyCmd(ctx, "TS.DELETERULE", TsDeleteRuleCmd, "write fast", 3, w_fast))
    return REDISMODULE_ERR;

  // Multi-series index query commands
  if (!RegisterNoKeyCmd(ctx, "TS.MGET", TsMgetCmd, "readonly", -3, r_slow)) return REDISMODULE_ERR;
  if (!RegisterNoKeyCmd(ctx, "TS.MRANGE", TsMrangeCmd, "readonly", -5, r_slow)) return REDISMODULE_ERR;
  if (!RegisterNoKeyCmd(ctx, "TS.MREVRANGE", TsMrevRangeCmd, "readonly", -5, r_slow))
    return REDISMODULE_ERR;
  if (!RegisterNoKeyCmd(ctx, "TS.QUERYINDEX", TsQueryIndexCmd, "readonly", -2, r_slow))
    return REDISMODULE_ERR;

  return REDISMODULE_OK;
}

}  // namespace gemini_ts
