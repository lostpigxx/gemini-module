#include "rl_commands.h"
#include "module_key_spec.h"

#include <cctype>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "rl_codec.h"
#include "rl_engine.h"
#include "rl_type.h"
#include "rm_alloc.h"

namespace gemini_ratelimit {

namespace {

struct ChunkStageKey {
  int db = 0;
  uint64_t client = 0;
  RmString key;
  bool operator==(const ChunkStageKey& o) const { return client == o.client && db == o.db && key == o.key; }
};

struct ChunkStageKeyHash {
  size_t operator()(const ChunkStageKey& k) const {
    return std::hash<int>{}(k.db) ^ (std::hash<std::string_view>{}(k.key) << 1) ^ k.client;
  }
};

struct ChunkStage {
  int64_t total = 0;
  int64_t next_idx = 0;
  RmString buffer;  // Client imports need the original bytes for propagation.
  LimiterDecoder decoder;  // Trusted replay never stages the whole payload.
};

inline constexpr size_t kMaxStagedKeys = 16;
inline constexpr int64_t kMaxLoadChunkTotal = 4096;
inline constexpr size_t kMaxStagedPayloadBytes = 64 * 1024 * 1024;

using StagingMap = std::unordered_map<ChunkStageKey, ChunkStage, ChunkStageKeyHash,
                                      std::equal_to<ChunkStageKey>,
                                      RmAllocator<std::pair<const ChunkStageKey, ChunkStage>>>;

StagingMap& GetChunkStaging() {
  static StagingMap staging;
  return staging;
}

std::string_view ArgView(RedisModuleString* s) {
  size_t len = 0;
  const char* ptr = RedisModule_StringPtrLen(s, &len);
  return std::string_view(ptr, len);
}

bool EqIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::toupper(static_cast<unsigned char>(a[i])) != std::toupper(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

bool IsReplay(RedisModuleCtx* ctx) {
  return RedisModule_GetContextFlags(ctx) & (REDISMODULE_CTX_FLAGS_LOADING | REDISMODULE_CTX_FLAGS_REPLICATED);
}

bool ParseI64(RedisModuleString* s, int64_t* out) {
  long long v = 0;
  if (RedisModule_StringToLongLong(s, &v) != REDISMODULE_OK) return false;
  *out = static_cast<int64_t>(v);
  return true;
}

void ReplyKVStr(RedisModuleCtx* ctx, const char* k, std::string_view v) {
  RedisModule_ReplyWithSimpleString(ctx, k);
  RedisModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
}

void ReplyKVI64(RedisModuleCtx* ctx, const char* k, int64_t v) {
  RedisModule_ReplyWithSimpleString(ctx, k);
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(v));
}

// Parse a rule definition starting at argv[pos]:
// <name> <type> <params...>
// Advances *pos past the consumed tokens.
bool ParseRuleSpec(RedisModuleString** argv, int argc, int* pos, int64_t default_lease_ttl, RuleConfig* out,
                   std::string* err_msg) {
  if (*pos + 2 > argc) {
    *err_msg = "ERR incomplete RULE specification";
    return false;
  }
  RuleConfig cfg;
  cfg.name = std::string(ArgView(argv[(*pos)++]));
  std::string_view type_sv = ArgView(argv[(*pos)++]);

  if (EqIgnoreCase(type_sv, "GCRA")) {
    cfg.type = RuleType::kGcra;
    bool has_limit = false, has_period = false, has_burst = false;
    while (*pos < argc) {
      std::string_view kw = ArgView(argv[*pos]);
      if (EqIgnoreCase(kw, "RULE")) break;
      if (EqIgnoreCase(kw, "LIMIT")) {
        if (*pos + 1 >= argc || !ParseI64(argv[*pos + 1], &cfg.limit)) {
          *err_msg = "ERR invalid GCRA LIMIT";
          return false;
        }
        has_limit = true;
        *pos += 2;
      } else if (EqIgnoreCase(kw, "PERIOD")) {
        if (*pos + 1 >= argc || !ParseI64(argv[*pos + 1], &cfg.period_ms)) {
          *err_msg = "ERR invalid GCRA PERIOD";
          return false;
        }
        has_period = true;
        *pos += 2;
      } else if (EqIgnoreCase(kw, "BURST")) {
        if (*pos + 1 >= argc || !ParseI64(argv[*pos + 1], &cfg.burst)) {
          *err_msg = "ERR invalid GCRA BURST";
          return false;
        }
        has_burst = true;
        *pos += 2;
      } else {
        *err_msg = "ERR unknown GCRA option";
        return false;
      }
    }
    if (!has_limit || !has_period) {
      *err_msg = "ERR GCRA requires LIMIT and PERIOD";
      return false;
    }
    if (!has_burst) cfg.burst = cfg.limit;
  } else if (EqIgnoreCase(type_sv, "TOKEN_BUCKET")) {
    cfg.type = RuleType::kTokenBucket;
    bool has_cap = false, has_refill = false, has_period = false;
    while (*pos < argc) {
      std::string_view kw = ArgView(argv[*pos]);
      if (EqIgnoreCase(kw, "RULE")) break;
      if (EqIgnoreCase(kw, "CAPACITY")) {
        if (*pos + 1 >= argc || !ParseI64(argv[*pos + 1], &cfg.limit)) {
          *err_msg = "ERR invalid TOKEN_BUCKET CAPACITY";
          return false;
        }
        has_cap = true;
        *pos += 2;
      } else if (EqIgnoreCase(kw, "REFILL")) {
        if (*pos + 1 >= argc || !ParseI64(argv[*pos + 1], &cfg.refill_rate)) {
          *err_msg = "ERR invalid TOKEN_BUCKET REFILL";
          return false;
        }
        has_refill = true;
        *pos += 2;
      } else if (EqIgnoreCase(kw, "PERIOD")) {
        if (*pos + 1 >= argc || !ParseI64(argv[*pos + 1], &cfg.period_ms)) {
          *err_msg = "ERR invalid TOKEN_BUCKET PERIOD";
          return false;
        }
        has_period = true;
        *pos += 2;
      } else if (EqIgnoreCase(kw, "MAX_DEBT")) {
        if (*pos + 1 >= argc || !ParseI64(argv[*pos + 1], &cfg.max_debt)) {
          *err_msg = "ERR invalid TOKEN_BUCKET MAX_DEBT";
          return false;
        }
        *pos += 2;
      } else {
        *err_msg = "ERR unknown TOKEN_BUCKET option";
        return false;
      }
    }
    if (!has_cap || !has_refill || !has_period) {
      *err_msg = "ERR TOKEN_BUCKET requires CAPACITY, REFILL, and PERIOD";
      return false;
    }
  } else if (EqIgnoreCase(type_sv, "SLIDING_WINDOW")) {
    cfg.type = RuleType::kSlidingWindow;
    bool has_limit = false, has_period = false;
    while (*pos < argc) {
      std::string_view kw = ArgView(argv[*pos]);
      if (EqIgnoreCase(kw, "RULE")) break;
      if (EqIgnoreCase(kw, "LIMIT")) {
        if (*pos + 1 >= argc || !ParseI64(argv[*pos + 1], &cfg.limit)) {
          *err_msg = "ERR invalid SLIDING_WINDOW LIMIT";
          return false;
        }
        has_limit = true;
        *pos += 2;
      } else if (EqIgnoreCase(kw, "PERIOD")) {
        if (*pos + 1 >= argc || !ParseI64(argv[*pos + 1], &cfg.period_ms)) {
          *err_msg = "ERR invalid SLIDING_WINDOW PERIOD";
          return false;
        }
        has_period = true;
        *pos += 2;
      } else {
        *err_msg = "ERR unknown SLIDING_WINDOW option";
        return false;
      }
    }
    if (!has_limit || !has_period) {
      *err_msg = "ERR SLIDING_WINDOW requires LIMIT and PERIOD";
      return false;
    }
  } else if (EqIgnoreCase(type_sv, "CONCURRENCY")) {
    cfg.type = RuleType::kConcurrency;
    cfg.default_ttl_ms = default_lease_ttl;
    bool has_limit = false;
    while (*pos < argc) {
      std::string_view kw = ArgView(argv[*pos]);
      if (EqIgnoreCase(kw, "RULE")) break;
      if (EqIgnoreCase(kw, "LIMIT")) {
        if (*pos + 1 >= argc || !ParseI64(argv[*pos + 1], &cfg.limit)) {
          *err_msg = "ERR invalid CONCURRENCY LIMIT";
          return false;
        }
        has_limit = true;
        *pos += 2;
      } else if (EqIgnoreCase(kw, "DEFAULT_TTL")) {
        if (*pos + 1 >= argc || !ParseI64(argv[*pos + 1], &cfg.default_ttl_ms)) {
          *err_msg = "ERR invalid CONCURRENCY DEFAULT_TTL";
          return false;
        }
        *pos += 2;
      } else {
        *err_msg = "ERR unknown CONCURRENCY option";
        return false;
      }
    }
    if (!has_limit) {
      *err_msg = "ERR CONCURRENCY requires LIMIT";
      return false;
    }
  } else {
    *err_msg = "ERR unknown rule type (expected GCRA, TOKEN_BUCKET, SLIDING_WINDOW, or CONCURRENCY)";
    return false;
  }

  RlErr verr = QuotaLimiter::ValidateRuleConfig(cfg);
  if (verr != RlErr::kOk) {
    *err_msg = RlErrToMessage(verr);
    return false;
  }
  *out = std::move(cfg);
  return true;
}

QuotaLimiter* OpenExistingLimiter(RedisModuleCtx* ctx, RedisModuleString* key_str, int mode, RedisModuleKey** key_out,
                                  bool* wrong_type) {
  *wrong_type = false;
  RedisModuleKey* key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, key_str, mode));
  *key_out = key;
  int ktype = RedisModule_KeyType(key);
  if (ktype == REDISMODULE_KEYTYPE_EMPTY) {
    return nullptr;
  }
  if (RedisModule_ModuleTypeGetType(key) != RateLimitModuleType) {
    *wrong_type = true;
    return nullptr;
  }
  return static_cast<QuotaLimiter*>(RedisModule_ModuleTypeGetValue(key));
}

void ReplyAcquireResult(RedisModuleCtx* ctx, const AcquireResult& res) {
  RedisModule_ReplyWithMap(ctx, 6);
  ReplyKVI64(ctx, "allowed", res.allowed ? 1 : 0);
  ReplyKVStr(ctx, "blocking_rule", res.blocking_rule);
  ReplyKVI64(ctx, "retry_after_ms", res.retry_after_ms);
  ReplyKVI64(ctx, "reset_after_ms", res.reset_after_ms);
  ReplyKVStr(ctx, "lease_id", res.lease_id);
  RedisModule_ReplyWithSimpleString(ctx, "rules");
  RedisModule_ReplyWithMap(ctx, static_cast<long>(res.rules.size()));
  for (const auto& r : res.rules) {
    RedisModule_ReplyWithStringBuffer(ctx, r.rule_name.data(), r.rule_name.size());
    RedisModule_ReplyWithMap(ctx, 4);
    ReplyKVI64(ctx, "remaining", r.remaining);
    ReplyKVI64(ctx, "limit", r.limit);
    ReplyKVI64(ctx, "retry_after_ms", r.retry_after_ms);
    ReplyKVI64(ctx, "reset_after_ms", r.reset_after_ms);
  }
}

void ReplySettleResult(RedisModuleCtx* ctx, const SettleResult& res) {
  RedisModule_ReplyWithMap(ctx, 3);
  ReplyKVI64(ctx, "settled", res.settled ? 1 : 0);
  ReplyKVStr(ctx, "status", res.status);
  RedisModule_ReplyWithSimpleString(ctx, "adjustments");
  RedisModule_ReplyWithMap(ctx, static_cast<long>(res.adjustments.size()));
  for (const auto& adj : res.adjustments) {
    RedisModule_ReplyWithStringBuffer(ctx, adj.rule_name.data(), adj.rule_name.size());
    RedisModule_ReplyWithMap(ctx, 2);
    ReplyKVI64(ctx, "delta", adj.delta);
    ReplyKVI64(ctx, "remaining", adj.remaining);
  }
}

void AppendCanonicalRuleArgs(RedisModuleCtx* ctx, const RuleConfig& cfg, std::vector<RedisModuleString*>* args,
                             std::vector<RedisModuleString*>* owned) {
  auto add_str = [&](std::string_view sv) {
    RedisModuleString* s = RedisModule_CreateString(ctx, sv.data(), sv.size());
    args->push_back(s);
    owned->push_back(s);
  };
  auto add_i64 = [&](int64_t v) {
    RedisModuleString* s = RedisModule_CreateStringFromLongLong(ctx, static_cast<long long>(v));
    args->push_back(s);
    owned->push_back(s);
  };

  add_str(cfg.name);
  add_str(RuleTypeToString(cfg.type));
  switch (cfg.type) {
    case RuleType::kGcra:
      add_str("LIMIT");
      add_i64(cfg.limit);
      add_str("PERIOD");
      add_i64(cfg.period_ms);
      add_str("BURST");
      add_i64(cfg.burst);
      break;
    case RuleType::kTokenBucket:
      add_str("CAPACITY");
      add_i64(cfg.limit);
      add_str("REFILL");
      add_i64(cfg.refill_rate);
      add_str("PERIOD");
      add_i64(cfg.period_ms);
      add_str("MAX_DEBT");
      add_i64(cfg.max_debt);
      break;
    case RuleType::kSlidingWindow:
      add_str("LIMIT");
      add_i64(cfg.limit);
      add_str("PERIOD");
      add_i64(cfg.period_ms);
      break;
    case RuleType::kConcurrency:
      add_str("LIMIT");
      add_i64(cfg.limit);
      add_str("DEFAULT_TTL");
      add_i64(cfg.default_ttl_ms);
      break;
  }
}

// RL.CREATE key [TTL <ms>] RULE <name> <type> ... [RULE ...]
int CmdCreate(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 7) return RedisModule_WrongArity(ctx);

  int pos = 2;
  int64_t expire_at_ms = 0;
  if (pos < argc && EqIgnoreCase(ArgView(argv[pos]), "TTL")) {
    int64_t key_ttl_ms = 0;
    const int64_t now_ms = RedisModule_Milliseconds();
    if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &key_ttl_ms) || key_ttl_ms <= 0 ||
        key_ttl_ms > std::numeric_limits<int64_t>::max() - now_ms) {
      return RedisModule_ReplyWithError(ctx, "ERR invalid TTL");
    }
    expire_at_ms = now_ms + key_ttl_ms;
    pos += 2;
  }

  LimiterLimits limits = SnapshotLimiterLimits(ctx);
  std::vector<RuleConfig> parsed_rules;
  while (pos < argc) {
    if (!EqIgnoreCase(ArgView(argv[pos]), "RULE")) {
      return RedisModule_ReplyWithError(ctx, "ERR expected RULE keyword");
    }
    ++pos;
    RuleConfig cfg;
    std::string err_msg;
    if (!ParseRuleSpec(argv, argc, &pos, limits.default_lease_ttl_ms, &cfg, &err_msg)) {
      return RedisModule_ReplyWithError(ctx, err_msg.c_str());
    }
    for (const auto& prev : parsed_rules) {
      if (prev.name == cfg.name) {
        return RedisModule_ReplyWithError(ctx, RlErrToMessage(RlErr::kDuplicateRule));
      }
    }
    parsed_rules.push_back(std::move(cfg));
  }
  if (parsed_rules.empty()) {
    return RedisModule_ReplyWithError(ctx, "ERR at least one RULE is required");
  }
  if (parsed_rules.size() > limits.max_rules) {
    return RedisModule_ReplyWithError(ctx, RlErrToMessage(RlErr::kTooManyRules));
  }

  RedisModuleKey* key =
      static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE));
  int ktype = RedisModule_KeyType(key);
  if (ktype != REDISMODULE_KEYTYPE_EMPTY) {
    bool is_rl = (RedisModule_ModuleTypeGetType(key) == RateLimitModuleType);
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, is_rl ? "ERR ratelimit key already exists" : REDISMODULE_ERRORMSG_WRONGTYPE);
  }

  void* raw = RMAlloc(sizeof(QuotaLimiter));
  if (!raw) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, "ERR out of memory");
  }
  auto* lim = new (raw) QuotaLimiter();
  for (const auto& cfg : parsed_rules) {
    RlErr err = lim->SetRule(cfg, limits.max_rules);
    if (err != RlErr::kOk) {
      lim->~QuotaLimiter();
      RMFree(lim);
      RedisModule_CloseKey(key);
      return RedisModule_ReplyWithError(ctx, RlErrToMessage(err));
    }
  }

  RedisModule_ModuleTypeSetValue(key, RateLimitModuleType, lim);
  if (expire_at_ms > 0 && RedisModule_SetAbsExpire(key, expire_at_ms) != REDISMODULE_OK) {
    RedisModule_DeleteKey(key);
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, "ERR invalid TTL");
  }
  RedisModule_CloseKey(key);

  RedisModule_SignalModifiedKey(ctx, argv[1]);
  // Replicate canonical explicit rule specs (incl. resolved DEFAULT_TTL) so replicas never drift on config.
  std::vector<RedisModuleString*> rep_args;
  std::vector<RedisModuleString*> owned;
  rep_args.push_back(argv[1]);
  for (const auto& cfg : parsed_rules) {
    RedisModuleString* kw = RedisModule_CreateString(ctx, "RULE", 4);
    rep_args.push_back(kw);
    owned.push_back(kw);
    AppendCanonicalRuleArgs(ctx, cfg, &rep_args, &owned);
  }
  RedisModule_Replicate(ctx, "RL.CREATE", "v", rep_args.data(), rep_args.size());
  for (auto* s : owned) RedisModule_FreeString(ctx, s);
  if (expire_at_ms > 0) {
    RedisModule_Replicate(ctx, "PEXPIREAT", "sl", argv[1], static_cast<long long>(expire_at_ms));
  }
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

// RL.RULE.SET key <name> <type> ... [NOW <ms>]
int CmdRuleSet(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 6) return RedisModule_WrongArity(ctx);

  std::optional<int64_t> now_ms;
  if (argc >= 8 && EqIgnoreCase(ArgView(argv[argc - 2]), "NOW")) {
    int64_t timestamp = 0;
    if (!ParseI64(argv[argc - 1], &timestamp)) return RedisModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
    now_ms = timestamp;
    argc -= 2;
  } else if (!IsReplay(ctx)) {
    now_ms = RedisModule_Milliseconds();
  }

  LimiterLimits limits = SnapshotLimiterLimits(ctx);
  int pos = 2;
  RuleConfig cfg;
  std::string err_msg;
  if (!ParseRuleSpec(argv, argc, &pos, limits.default_lease_ttl_ms, &cfg, &err_msg) || pos != argc) {
    return RedisModule_ReplyWithError(ctx, err_msg.empty() ? "ERR trailing arguments" : err_msg.c_str());
  }

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }

  bool created = false;
  if (!lim) {
    void* raw = RMAlloc(sizeof(QuotaLimiter));
    if (!raw) {
      RedisModule_CloseKey(key);
      return RedisModule_ReplyWithError(ctx, "ERR out of memory");
    }
    lim = new (raw) QuotaLimiter();
    created = true;
  }

  bool changed = false;
  uint64_t evicted = 0;
  RlErr err = lim->SetRule(cfg, limits.max_rules, now_ms, &changed, &evicted);
  if (err != RlErr::kOk) {
    if (created) {
      lim->~QuotaLimiter();
      RMFree(lim);
    }
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  if (created) {
    RedisModule_ModuleTypeSetValue(key, RateLimitModuleType, lim);
  }
  RedisModule_CloseKey(key);
  if (!changed) return RedisModule_ReplyWithSimpleString(ctx, "OK");
  RedisModule_SignalModifiedKey(ctx, argv[1]);
  GetRateLimitMetrics().expired_leases.fetch_add(evicted, std::memory_order_relaxed);

  std::vector<RedisModuleString*> rep_args;
  std::vector<RedisModuleString*> owned;
  rep_args.push_back(argv[1]);
  AppendCanonicalRuleArgs(ctx, cfg, &rep_args, &owned);
  if (now_ms) {
    owned.push_back(RedisModule_CreateString(ctx, "NOW", 3));
    rep_args.push_back(owned.back());
    owned.push_back(RedisModule_CreateStringFromLongLong(ctx, *now_ms));
    rep_args.push_back(owned.back());
  }
  RedisModule_Replicate(ctx, "RL.RULE.SET", "v", rep_args.data(), rep_args.size());
  for (auto* s : owned) RedisModule_FreeString(ctx, s);
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

// RL.RULE.DEL key <name>
int CmdRuleDel(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 3) return RedisModule_WrongArity(ctx);

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithLongLong(ctx, 0);
  }

  RlErr err = lim->DeleteRule(ArgView(argv[2]));
  RedisModule_CloseKey(key);
  if (err == RlErr::kRuleNotFound) {
    return RedisModule_ReplyWithLongLong(ctx, 0);
  }
  RedisModule_SignalModifiedKey(ctx, argv[1]);
  RedisModule_ReplicateVerbatim(ctx);
  return RedisModule_ReplyWithLongLong(ctx, 1);
}

// RL.RESET key [RULE <name>] [NOW <ms>]
int CmdReset(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 2) return RedisModule_WrongArity(ctx);

  std::string_view rule_name;
  bool has_rule = false, has_now = false;
  int64_t now_ms = RedisModule_Milliseconds();
  int pos = 2;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "RULE")) {
      if (has_rule || pos + 1 >= argc || ArgView(argv[pos + 1]).empty()) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid or duplicate RULE name");
      }
      has_rule = true;
      rule_name = ArgView(argv[pos + 1]);
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (has_now || pos + 1 >= argc || !ParseI64(argv[pos + 1], &now_ms)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
      }
      has_now = true;
      pos += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, "ERR ratelimit key not found");
  }

  bool changed = false;
  RlErr err = lim->Reset(rule_name, now_ms, &changed);
  RedisModule_CloseKey(key);
  if (err != RlErr::kOk) {
    return RedisModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  if (!changed) return RedisModule_ReplyWithSimpleString(ctx, "OK");
  RedisModule_SignalModifiedKey(ctx, argv[1]);
  if (!has_rule) {
    RedisModule_Replicate(ctx, "RL.RESET", "scl", argv[1], "NOW", static_cast<long long>(now_ms));
  } else {
    RedisModule_Replicate(ctx, "RL.RESET", "scbcl", argv[1], "RULE", rule_name.data(), rule_name.size(), "NOW",
                          static_cast<long long>(now_ms));
  }
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

// RL.ACQUIRE key [LEASE <id> [TTL <ms>]] [NOW <ms>] COST <rule1> <n1> [<rule2> <n2> ...]
int CmdAcquire(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 5) return RedisModule_WrongArity(ctx);

  std::string_view lease_id;
  int64_t lease_ttl_ms = 0;
  int64_t now_ms = RedisModule_Milliseconds();
  std::vector<RuleCost> costs;

  int pos = 2;
  bool seen_cost = false;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "LEASE")) {
      if (!lease_id.empty() || pos + 1 >= argc || ArgView(argv[pos + 1]).empty()) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid or duplicate LEASE id");
      }
      lease_id = ArgView(argv[pos + 1]);
      pos += 2;
      if (pos < argc && EqIgnoreCase(ArgView(argv[pos]), "TTL")) {
        if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &lease_ttl_ms) || lease_ttl_ms <= 0) {
          return RedisModule_ReplyWithError(ctx, "ERR invalid LEASE TTL");
        }
        pos += 2;
      }
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &now_ms)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
      }
      pos += 2;
    } else if (EqIgnoreCase(kw, "COST")) {
      seen_cost = true;
      ++pos;
      while (pos < argc) {
        std::string_view maybe_kw = ArgView(argv[pos]);
        if (EqIgnoreCase(maybe_kw, "LEASE") || EqIgnoreCase(maybe_kw, "NOW")) break;
        if (pos + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR COST expects <rule> <cost> pairs");
        int64_t c = 0;
        if (!ParseI64(argv[pos + 1], &c) || c < 0) {
          return RedisModule_ReplyWithError(ctx, "ERR invalid COST value");
        }
        costs.push_back(RuleCost{std::string(maybe_kw), c});
        pos += 2;
      }
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  if (!seen_cost || costs.empty()) {
    return RedisModule_ReplyWithError(ctx, "ERR COST <rule> <cost> is required");
  }

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, "ERR ratelimit key not found");
  }

  AcquireResult res;
  RlErr err = lim->Acquire(costs, lease_id, lease_ttl_ms, now_ms, false, SnapshotLimiterLimits(ctx), &res);
  int64_t effective_ttl_ms = lease_ttl_ms;
  if (err == RlErr::kOk && res.allowed && !lease_id.empty()) {
    auto lit = lim->Leases().find(lease_id);
    if (lit != lim->Leases().end()) {
      effective_ttl_ms = std::max<int64_t>(1, lit->second.expire_ms - now_ms);
    }
  }
  RedisModule_CloseKey(key);
  if (err != RlErr::kOk) {
    return RedisModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  auto& metrics = GetRateLimitMetrics();
  metrics.acquires.fetch_add(1, std::memory_order_relaxed);
  if (res.expired_leases_evicted > 0) {
    metrics.expired_leases.fetch_add(res.expired_leases_evicted, std::memory_order_relaxed);
  }

  if (res.allowed) {
    metrics.allowed.fetch_add(1, std::memory_order_relaxed);
    if (!res.changed) {
      ReplyAcquireResult(ctx, res);
      return REDISMODULE_OK;
    }
    RedisModule_SignalModifiedKey(ctx, argv[1]);
    // Deterministically replicate with explicit resolved TTL and NOW <now_ms>
    std::vector<RedisModuleString*> rep_args;
    rep_args.reserve(8 + costs.size() * 2);
    rep_args.push_back(argv[1]);
    if (!lease_id.empty()) {
      rep_args.push_back(RedisModule_CreateString(ctx, "LEASE", 5));
      rep_args.push_back(RedisModule_CreateString(ctx, lease_id.data(), lease_id.size()));
      if (effective_ttl_ms > 0) {
        rep_args.push_back(RedisModule_CreateString(ctx, "TTL", 3));
        rep_args.push_back(RedisModule_CreateStringFromLongLong(ctx, static_cast<long long>(effective_ttl_ms)));
      }
    }
    rep_args.push_back(RedisModule_CreateString(ctx, "NOW", 3));
    rep_args.push_back(RedisModule_CreateStringFromLongLong(ctx, static_cast<long long>(now_ms)));
    rep_args.push_back(RedisModule_CreateString(ctx, "COST", 4));
    for (const auto& c : costs) {
      rep_args.push_back(RedisModule_CreateString(ctx, c.rule_name.data(), c.rule_name.size()));
      rep_args.push_back(RedisModule_CreateStringFromLongLong(ctx, static_cast<long long>(c.cost)));
    }
    RedisModule_Replicate(ctx, "RL.ACQUIRE", "v", rep_args.data(), rep_args.size());
    for (size_t i = 1; i < rep_args.size(); ++i) {
      RedisModule_FreeString(ctx, rep_args[i]);
    }
  } else {
    metrics.rejected.fetch_add(1, std::memory_order_relaxed);
  }

  ReplyAcquireResult(ctx, res);
  return REDISMODULE_OK;
}

// RL.SETTLE key <lease_id> [NOW <ms>] [ACTUAL <rule1> <n1> ... | ADJUST <rule1> <delta1> ...]
int CmdSettle(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 3) return RedisModule_WrongArity(ctx);

  std::string_view lease_id = ArgView(argv[2]);
  int64_t now_ms = RedisModule_Milliseconds();
  SettleMode mode = SettleMode::kActual;
  bool has_mode = false;
  std::vector<SettleItem> items;

  int pos = 3;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &now_ms)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
      }
      pos += 2;
    } else if (EqIgnoreCase(kw, "ACTUAL") || EqIgnoreCase(kw, "ADJUST")) {
      if (has_mode) {
        return RedisModule_ReplyWithError(ctx, "ERR ACTUAL and ADJUST are mutually exclusive");
      }
      has_mode = true;
      mode = EqIgnoreCase(kw, "ACTUAL") ? SettleMode::kActual : SettleMode::kAdjust;
      ++pos;
      while (pos < argc) {
        std::string_view maybe_kw = ArgView(argv[pos]);
        if (EqIgnoreCase(maybe_kw, "NOW")) break;
        if (pos + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR expected <rule> <value> pairs");
        int64_t v = 0;
        if (!ParseI64(argv[pos + 1], &v)) {
          return RedisModule_ReplyWithError(ctx, "ERR invalid settlement value");
        }
        if (mode == SettleMode::kActual && v < 0) {
          return RedisModule_ReplyWithError(ctx, "ERR ACTUAL value must be >= 0");
        }
        items.push_back(SettleItem{std::string(maybe_kw), v});
        pos += 2;
      }
      if (items.empty()) return RedisModule_ReplyWithError(ctx, "ERR expected <rule> <value> pairs");
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, "ERR ratelimit key not found");
  }

  SettleResult res;
  RlErr err = lim->Settle(lease_id, mode, items, now_ms, &res, IsReplay(ctx));
  RedisModule_CloseKey(key);
  if (err != RlErr::kOk) {
    return RedisModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  auto& metrics = GetRateLimitMetrics();
  metrics.settles.fetch_add(1, std::memory_order_relaxed);
  if (res.expired_leases_evicted > 0) {
    metrics.expired_leases.fetch_add(res.expired_leases_evicted, std::memory_order_relaxed);
  }

  if (res.settled || res.expired_leases_evicted > 0) {
    RedisModule_SignalModifiedKey(ctx, argv[1]);
    std::vector<RedisModuleString*> rep_args;
    rep_args.reserve(5 + items.size() * 2);
    rep_args.push_back(argv[1]);
    rep_args.push_back(argv[2]);
    rep_args.push_back(RedisModule_CreateString(ctx, "NOW", 3));
    rep_args.push_back(RedisModule_CreateStringFromLongLong(ctx, static_cast<long long>(now_ms)));
    if (!items.empty()) {
      const char* mode_kw = (mode == SettleMode::kActual) ? "ACTUAL" : "ADJUST";
      rep_args.push_back(RedisModule_CreateString(ctx, mode_kw, 6));
      for (const auto& it : items) {
        rep_args.push_back(RedisModule_CreateString(ctx, it.rule_name.data(), it.rule_name.size()));
        rep_args.push_back(RedisModule_CreateStringFromLongLong(ctx, static_cast<long long>(it.value)));
      }
    }
    RedisModule_Replicate(ctx, "RL.SETTLE", "v", rep_args.data(), rep_args.size());
    for (size_t i = 2; i < rep_args.size(); ++i) {
      RedisModule_FreeString(ctx, rep_args[i]);
    }
  }

  ReplySettleResult(ctx, res);
  return REDISMODULE_OK;
}

// RL.RELEASE key <lease_id> [REFUND_ALL] [NOW <ms>]
int CmdRelease(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 3) return RedisModule_WrongArity(ctx);

  std::string_view lease_id = ArgView(argv[2]);
  bool refund_all = false;
  int64_t now_ms = RedisModule_Milliseconds();

  int pos = 3;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "REFUND_ALL")) {
      refund_all = true;
      ++pos;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &now_ms)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
      }
      pos += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, "ERR ratelimit key not found");
  }

  SettleResult res;
  RlErr err = lim->Release(lease_id, refund_all, now_ms, &res);
  RedisModule_CloseKey(key);
  if (err != RlErr::kOk) {
    return RedisModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  auto& metrics = GetRateLimitMetrics();
  metrics.releases.fetch_add(1, std::memory_order_relaxed);
  if (res.expired_leases_evicted > 0) {
    metrics.expired_leases.fetch_add(res.expired_leases_evicted, std::memory_order_relaxed);
  }

  if (res.settled || res.expired_leases_evicted > 0) {
    RedisModule_SignalModifiedKey(ctx, argv[1]);
    if (refund_all) {
      RedisModule_Replicate(ctx, "RL.RELEASE", "ssccl", argv[1], argv[2], "REFUND_ALL", "NOW",
                            static_cast<long long>(now_ms));
    } else {
      RedisModule_Replicate(ctx, "RL.RELEASE", "sscl", argv[1], argv[2], "NOW", static_cast<long long>(now_ms));
    }
  }

  ReplySettleResult(ctx, res);
  return REDISMODULE_OK;
}

// RL.RENEW key <lease_id> TTL <ms> [NOW <ms>]
int CmdRenew(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 5) return RedisModule_WrongArity(ctx);

  std::string_view lease_id = ArgView(argv[2]);
  int64_t new_ttl_ms = 0;
  bool has_ttl = false;
  int64_t now_ms = RedisModule_Milliseconds();

  int pos = 3;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "TTL")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &new_ttl_ms) || new_ttl_ms <= 0) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid TTL");
      }
      has_ttl = true;
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &now_ms)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
      }
      pos += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }
  if (!has_ttl) return RedisModule_ReplyWithError(ctx, "ERR TTL <ms> is required");

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, "ERR ratelimit key not found");
  }

  int64_t new_expire_ms = 0;
  uint64_t evicted = 0;
  bool changed = false;
  RlErr err = lim->Renew(lease_id, new_ttl_ms, now_ms, &new_expire_ms, &evicted, &changed);
  RedisModule_CloseKey(key);

  auto& metrics = GetRateLimitMetrics();
  if (evicted > 0) {
    metrics.expired_leases.fetch_add(evicted, std::memory_order_relaxed);
  }

  if (err != RlErr::kOk) {
    return RedisModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  metrics.renews.fetch_add(1, std::memory_order_relaxed);
  if (!changed) return RedisModule_ReplyWithLongLong(ctx, new_expire_ms);
  RedisModule_SignalModifiedKey(ctx, argv[1]);
  RedisModule_Replicate(ctx, "RL.RENEW", "ssclcl", argv[1], argv[2], "TTL", static_cast<long long>(new_ttl_ms), "NOW",
                        static_cast<long long>(now_ms));
  return RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(new_expire_ms));
}

// RL.THROTTLE key <limit> <period_ms> <burst> [COST <n>] [NOW <ms>]
int CmdThrottle(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 5) return RedisModule_WrongArity(ctx);

  int64_t limit = 0, period_ms = 0, burst = 0;
  if (!ParseI64(argv[2], &limit) || !ParseI64(argv[3], &period_ms) || !ParseI64(argv[4], &burst) || limit <= 0 ||
      period_ms <= 0 || burst <= 0) {
    return RedisModule_ReplyWithError(ctx, "ERR invalid limit/period/burst");
  }

  int64_t cost = 1;
  int64_t now_ms = RedisModule_Milliseconds();
  int pos = 5;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "COST")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &cost) || cost < 0) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid COST");
      }
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &now_ms)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
      }
      pos += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }

  bool created = false;
  if (!lim) {
    void* raw = RMAlloc(sizeof(QuotaLimiter));
    if (!raw) {
      RedisModule_CloseKey(key);
      return RedisModule_ReplyWithError(ctx, "ERR out of memory");
    }
    lim = new (raw) QuotaLimiter();
    created = true;
  }

  RuleEvalResult ev;
  bool changed = false;
  uint64_t evicted = 0;
  RlErr err = lim->Throttle(limit, period_ms, burst, cost, now_ms, &ev, SnapshotLimiterLimits(ctx).max_rules,
                            &changed, &evicted);
  if (err != RlErr::kOk) {
    if (created) {
      lim->~QuotaLimiter();
      RMFree(lim);
    }
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  if (created) {
    if (ev.allowed) {
      RedisModule_ModuleTypeSetValue(key, RateLimitModuleType, lim);
    } else {
      lim->~QuotaLimiter();
      RMFree(lim);
    }
  }
  RedisModule_CloseKey(key);

  auto& metrics = GetRateLimitMetrics();
  metrics.throttles.fetch_add(1, std::memory_order_relaxed);
  if (ev.allowed) metrics.allowed.fetch_add(1, std::memory_order_relaxed);
  else metrics.rejected.fetch_add(1, std::memory_order_relaxed);
  if (changed) {
    RedisModule_SignalModifiedKey(ctx, argv[1]);
    metrics.expired_leases.fetch_add(evicted, std::memory_order_relaxed);
    RedisModule_Replicate(ctx, "RL.THROTTLE", "slllclcl", argv[1], static_cast<long long>(limit),
                          static_cast<long long>(period_ms), static_cast<long long>(burst), "COST",
                          static_cast<long long>(cost), "NOW", static_cast<long long>(now_ms));
  }

  RedisModule_ReplyWithArray(ctx, 5);
  RedisModule_ReplyWithLongLong(ctx, ev.allowed ? 1 : 0);
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ev.limit));
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ev.remaining));
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ev.retry_after_ms));
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(ev.reset_after_ms));
  return REDISMODULE_OK;
}

// RL.PEEK key [NOW <ms>] [COST <rule1> <n1> ...]
int CmdPeek(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 2) return RedisModule_WrongArity(ctx);

  int64_t now_ms = RedisModule_Milliseconds();
  std::vector<RuleCost> costs;
  int pos = 2;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &now_ms)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
      }
      pos += 2;
    } else if (EqIgnoreCase(kw, "COST")) {
      ++pos;
      while (pos < argc) {
        std::string_view maybe_kw = ArgView(argv[pos]);
        if (EqIgnoreCase(maybe_kw, "NOW")) break;
        if (pos + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR COST expects <rule> <cost> pairs");
        int64_t c = 0;
        if (!ParseI64(argv[pos + 1], &c) || c < 0) {
          return RedisModule_ReplyWithError(ctx, "ERR invalid COST value");
        }
        costs.push_back(RuleCost{std::string(maybe_kw), c});
        pos += 2;
      }
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], REDISMODULE_READ, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, "ERR ratelimit key not found");
  }

  if (costs.empty()) {
    for (const auto& r : lim->Rules()) {
      costs.push_back(RuleCost{std::string(r.config.name), 0});
    }
  }
  if (costs.empty()) {
    RedisModule_CloseKey(key);
    AcquireResult empty_res;
    ReplyAcquireResult(ctx, empty_res);
    return REDISMODULE_OK;
  }

  AcquireResult res;
  RlErr err = lim->Acquire(costs, "", 0, now_ms, true, SnapshotLimiterLimits(ctx), &res);
  RedisModule_CloseKey(key);
  if (err != RlErr::kOk) {
    return RedisModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  ReplyAcquireResult(ctx, res);
  return REDISMODULE_OK;
}

// RL.INFO key [NOW <ms>]
int CmdInfo(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 2 && argc != 4) return RedisModule_WrongArity(ctx);

  int64_t now_ms = RedisModule_Milliseconds();
  if (argc == 4) {
    if (!EqIgnoreCase(ArgView(argv[2]), "NOW") || !ParseI64(argv[3], &now_ms)) {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error (expected NOW <ms>)");
    }
  }

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], REDISMODULE_READ, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, "ERR ratelimit key not found");
  }

  auto infos = lim->Inspect(now_ms);
  const size_t active_leases = lim->ActiveLeaseCountAt(now_ms);
  size_t mem_bytes = lim->MemoryUsage();
  RedisModule_CloseKey(key);

  RedisModule_ReplyWithMap(ctx, 4);
  ReplyKVI64(ctx, "rule_count", static_cast<int64_t>(infos.size()));
  ReplyKVI64(ctx, "active_leases", static_cast<int64_t>(active_leases));
  ReplyKVI64(ctx, "memory_bytes", static_cast<int64_t>(mem_bytes));
  RedisModule_ReplyWithSimpleString(ctx, "rules");
  RedisModule_ReplyWithMap(ctx, static_cast<long>(infos.size()));
  for (const auto& info : infos) {
    RedisModule_ReplyWithStringBuffer(ctx, info.config.name.data(), info.config.name.size());
    RedisModule_ReplyWithMap(ctx, 11);
    ReplyKVStr(ctx, "type", RuleTypeToString(info.config.type));
    ReplyKVI64(ctx, "limit", info.config.limit);
    ReplyKVI64(ctx, "period_ms", info.config.period_ms);
    ReplyKVI64(ctx, "burst", info.config.burst);
    ReplyKVI64(ctx, "refill_rate", info.config.refill_rate);
    ReplyKVI64(ctx, "max_debt", info.config.max_debt);
    ReplyKVI64(ctx, "default_ttl_ms", info.config.default_ttl_ms);
    ReplyKVI64(ctx, "remaining", info.remaining);
    ReplyKVI64(ctx, "reset_after_ms", info.reset_after_ms);
    ReplyKVI64(ctx, "active_slots", info.active_slots);
    ReplyKVI64(ctx, "debt", info.debt);
  }
  return REDISMODULE_OK;
}

// RL.LOADCHUNK key <idx> <total> <data>
int CmdLoadChunk(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 5) return RedisModule_WrongArity(ctx);

  const bool replay = IsReplay(ctx);
  int64_t idx = 0, total = 0;
  if (!ParseI64(argv[2], &idx) || !ParseI64(argv[3], &total) || idx < 0 || total <= 0 ||
      total > (replay ? kMaxReplayChunks : kMaxLoadChunkTotal) || idx >= total) {
    return RedisModule_ReplyWithError(ctx, "ERR invalid RL.LOADCHUNK index/total");
  }

  std::string_view key_sv = ArgView(argv[1]);
  std::string_view chunk = ArgView(argv[4]);
  if (chunk.size() > (replay ? kDefaultAofChunkSize : kMaxStagedPayloadBytes)) {
    return RedisModule_ReplyWithError(ctx, "ERR RL.LOADCHUNK payload exceeds maximum size");
  }
  int db = RedisModule_GetSelectedDb(ctx);

  auto& staging = GetChunkStaging();
  const uint64_t client = replay ? 0 : RedisModule_GetClientId(ctx);
  if (!replay && !client) return RedisModule_ReplyWithError(ctx, "ERR RL.LOADCHUNK requires a client");
  ChunkStageKey sk{db, client, RmString(key_sv)};
  if (!replay) {
    // Reserve a separate replay path so client buffers never block AOF or PSYNC.
    size_t staged = chunk.size();
    for (const auto& [key, value] : staging) {
      if (key.client && !(idx == 0 && sk == key)) staged += value.buffer.size();
    }
    if (staged > kMaxStagedPayloadBytes) {
      staging.erase(sk);
      return RedisModule_ReplyWithError(ctx, "ERR RL.LOADCHUNK staging budget exceeded");
    }
  }

  if (idx == 0) {
    if (!replay && staging.find(sk) == staging.end() && staging.size() >= kMaxStagedKeys) {
      return RedisModule_ReplyWithError(ctx, "ERR too many concurrent RL.LOADCHUNK staging keys");
    }
    staging[sk] = ChunkStage{};
    staging[sk].total = total;
  }
  auto it = staging.find(sk);
  if (it == staging.end() || it->second.total != total || it->second.next_idx != idx) {
    staging.erase(sk);
    return RedisModule_ReplyWithError(ctx, "ERR out-of-order RL.LOADCHUNK");
  }
  auto& stage = it->second;
  if (replay) {
    auto result = stage.decoder.Feed(chunk);
    if (result != RlErr::kOk) {
      staging.erase(it);
      return RedisModule_ReplyWithError(ctx, RlErrToMessage(result));
    }
  } else {
    stage.buffer.append(chunk.data(), chunk.size());
  }
  ++stage.next_idx;

  GetRateLimitMetrics().loadchunks_executed.fetch_add(1, std::memory_order_relaxed);

  if (idx + 1 < total) {
    return RedisModule_ReplyWithSimpleString(ctx, "OK");
  }

  auto complete = std::move(stage);
  staging.erase(it);

  void* raw = RMAlloc(sizeof(QuotaLimiter));
  if (!raw) return RedisModule_ReplyWithError(ctx, "ERR out of memory");
  auto* lim = new (raw) QuotaLimiter();
  const auto limits = SnapshotLimiterLimits(ctx);
  RlErr err = replay ? complete.decoder.Finish(lim) : DecodeLimiter(complete.buffer, lim, &limits);
  if (err != RlErr::kOk) {
    lim->~QuotaLimiter();
    RMFree(lim);
    return RedisModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  RedisModuleKey* key =
      static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE));
  if (RedisModule_KeyType(key) != REDISMODULE_KEYTYPE_EMPTY &&
      RedisModule_ModuleTypeGetType(key) != RateLimitModuleType) {
    RedisModule_CloseKey(key);
    FreeRateLimit(lim);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  RedisModule_ModuleTypeSetValue(key, RateLimitModuleType, lim);
  RedisModule_CloseKey(key);
  RedisModule_SignalModifiedKey(ctx, argv[1]);

  // Replicate only after full decode succeeds so failed loads never leak staging state to replicas/AOF.
  if (!replay) {
    std::string_view payload = complete.buffer;
    const auto total_chunks = (payload.size() + kDefaultAofChunkSize - 1) / kDefaultAofChunkSize;
    for (size_t i = 0; i < total_chunks; ++i) {
      auto part = payload.substr(i * kDefaultAofChunkSize, kDefaultAofChunkSize);
      RedisModule_Replicate(ctx, "RL.LOADCHUNK", "sllb", argv[1], static_cast<long long>(i),
                            static_cast<long long>(total_chunks), part.data(), part.size());
    }
  }
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

}  // namespace

void DiscardRateLimitChunks(uint64_t client) {
  auto& staging = GetChunkStaging();
  for (auto it = staging.begin(); it != staging.end();) {
    if (it->first.client == client) it = staging.erase(it);
    else ++it;
  }
}

void ClearRateLimitChunkStaging(int dbnum) {
  auto& staging = GetChunkStaging();
  if (dbnum < 0) {
    staging.clear();
    return;
  }
  for (auto it = staging.begin(); it != staging.end();) {
    if (it->first.db == dbnum) {
      it = staging.erase(it);
    } else {
      ++it;
    }
  }
}

void SwapRateLimitChunkStaging(int db1, int db2) {
  auto& staging = GetChunkStaging();
  StagingMap updated;
  for (auto& [k, v] : staging) {
    ChunkStageKey nk = k;
    if (nk.db == db1) {
      nk.db = db2;
    } else if (nk.db == db2) {
      nk.db = db1;
    }
    updated.emplace(std::move(nk), std::move(v));
  }
  staging = std::move(updated);
}

int RegisterRateLimitCommands(RedisModuleCtx* ctx) {
  using gemini::RegisterSingleKeyCmd;
  if (RegisterSingleKeyCmd(ctx, "RL.CREATE", CmdCreate, "write deny-oom", -7, true) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.RULE.SET", CmdRuleSet, "write deny-oom", -6, true) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.RULE.DEL", CmdRuleDel, "write", 3, true) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.RESET", CmdReset, "write", -2, true) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.ACQUIRE", CmdAcquire, "write deny-oom", -5, true) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.SETTLE", CmdSettle, "write", -3, true) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.RELEASE", CmdRelease, "write", -3, true) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.RENEW", CmdRenew, "write", -5, true) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.THROTTLE", CmdThrottle, "write deny-oom", -5, true) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.PEEK", CmdPeek, "readonly", -2, false) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.INFO", CmdInfo, "readonly", -2, false) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.LOADCHUNK", CmdLoadChunk, "write deny-oom admin", 5, true) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RedisModule_SetCommandACLCategories) {
    auto* cmd = RedisModule_GetCommand(ctx, "RL.LOADCHUNK");
    if (!cmd || RedisModule_SetCommandACLCategories(cmd, "admin") != REDISMODULE_OK) return REDISMODULE_ERR;
  }
  return REDISMODULE_OK;
}

}  // namespace gemini_ratelimit
