#include "rl_commands.h"
#include "module_key_spec.h"

#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include "gemini_alloc.h"
#include "gemini_chunk_staging.h"
#include "gemini_str.h"
#include "rl_codec.h"
#include "rl_engine.h"
#include "rl_type.h"

namespace gemini_ratelimit {

namespace {

inline constexpr size_t kMaxStagedKeys = 16;
inline constexpr int64_t kMaxLoadChunkTotal = 4096;
inline constexpr size_t kMaxStagedPayloadBytes = 64 * 1024 * 1024;

using RateLimitStaging = gemini::ChunkStagingTable<LimiterDecoder>;

RateLimitStaging& GetChunkStaging() {
  static RateLimitStaging staging([] {
    gemini::ChunkStagingOptions opts;
    opts.max_total_bytes = kMaxStagedPayloadBytes;
    opts.max_entries = kMaxStagedKeys;
    opts.ttl_ms = gemini::kDefaultChunkStagingTtlMs;
    opts.client_scoped_keys = true;
    opts.erase_on_out_of_order = true;
    return opts;
  }());
  return staging;
}

using gemini::EqIgnoreCase;

std::string_view ArgView(ValkeyModuleString* s) {
  size_t len = 0;
  const char* ptr = ValkeyModule_StringPtrLen(s, &len);
  return std::string_view(ptr, len);
}

bool IsReplay(ValkeyModuleCtx* ctx) {
  return (ValkeyModule_GetContextFlags(ctx) &
          (VALKEYMODULE_CTX_FLAGS_LOADING | VALKEYMODULE_CTX_FLAGS_REPLICATED |
           VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
}

bool ParseI64(ValkeyModuleString* s, int64_t* out) {
  long long v = 0;
  if (ValkeyModule_StringToLongLong(s, &v) != VALKEYMODULE_OK) return false;
  *out = static_cast<int64_t>(v);
  return true;
}

void ReplyKVStr(ValkeyModuleCtx* ctx, const char* k, std::string_view v) {
  ValkeyModule_ReplyWithSimpleString(ctx, k);
  ValkeyModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
}

void ReplyKVI64(ValkeyModuleCtx* ctx, const char* k, int64_t v) {
  ValkeyModule_ReplyWithSimpleString(ctx, k);
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(v));
}

void ReplyKVBool(ValkeyModuleCtx* ctx, const char* k, bool v) {
  ValkeyModule_ReplyWithSimpleString(ctx, k);
  ValkeyModule_ReplyWithBool(ctx, v ? 1 : 0);
}

// Parse a rule definition starting at argv[pos]:
// <name> <type> <params...>
// Advances *pos past the consumed tokens.
bool ParseRuleSpec(ValkeyModuleString** argv, int argc, int* pos, int64_t default_lease_ttl, RuleConfig* out,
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

QuotaLimiter* OpenExistingLimiter(ValkeyModuleCtx* ctx, ValkeyModuleString* key_str, int mode, ValkeyModuleKey** key_out,
                                  bool* wrong_type) {
  *wrong_type = false;
  ValkeyModuleKey* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, key_str, mode));
  *key_out = key;
  int ktype = ValkeyModule_KeyType(key);
  if (ktype == VALKEYMODULE_KEYTYPE_EMPTY) {
    return nullptr;
  }
  if (ValkeyModule_ModuleTypeGetType(key) != RateLimitModuleType) {
    *wrong_type = true;
    return nullptr;
  }
  return static_cast<QuotaLimiter*>(ValkeyModule_ModuleTypeGetValue(key));
}

void ReplyAcquireResult(ValkeyModuleCtx* ctx, const AcquireResult& res) {
  ValkeyModule_ReplyWithMap(ctx, 6);
  ReplyKVBool(ctx, "allowed", res.allowed);
  ReplyKVStr(ctx, "blocking_rule", res.blocking_rule);
  ReplyKVI64(ctx, "retry_after_ms", res.retry_after_ms);
  ReplyKVI64(ctx, "reset_after_ms", res.reset_after_ms);
  ReplyKVStr(ctx, "lease_id", res.lease_id);
  ValkeyModule_ReplyWithSimpleString(ctx, "rules");
  ValkeyModule_ReplyWithMap(ctx, static_cast<long>(res.rules.size()));
  for (const auto& r : res.rules) {
    ValkeyModule_ReplyWithStringBuffer(ctx, r.rule_name.data(), r.rule_name.size());
    ValkeyModule_ReplyWithMap(ctx, 4);
    ReplyKVI64(ctx, "remaining", r.remaining);
    ReplyKVI64(ctx, "limit", r.limit);
    ReplyKVI64(ctx, "retry_after_ms", r.retry_after_ms);
    ReplyKVI64(ctx, "reset_after_ms", r.reset_after_ms);
  }
}

void ReplySettleResult(ValkeyModuleCtx* ctx, const SettleResult& res) {
  ValkeyModule_ReplyWithMap(ctx, 3);
  ReplyKVBool(ctx, "settled", res.settled);
  ReplyKVStr(ctx, "status", res.status);
  ValkeyModule_ReplyWithSimpleString(ctx, "adjustments");
  ValkeyModule_ReplyWithMap(ctx, static_cast<long>(res.adjustments.size()));
  for (const auto& adj : res.adjustments) {
    ValkeyModule_ReplyWithStringBuffer(ctx, adj.rule_name.data(), adj.rule_name.size());
    ValkeyModule_ReplyWithMap(ctx, 3);
    ReplyKVI64(ctx, "delta", adj.delta);
    ReplyKVI64(ctx, "remaining", adj.remaining);
    ReplyKVI64(ctx, "debt", adj.debt);
  }
}

void AppendCanonicalRuleArgs(ValkeyModuleCtx* ctx, const RuleConfig& cfg, std::vector<ValkeyModuleString*>* args,
                             std::vector<ValkeyModuleString*>* owned) {
  auto add_str = [&](std::string_view sv) {
    ValkeyModuleString* s = ValkeyModule_CreateString(ctx, sv.data(), sv.size());
    args->push_back(s);
    owned->push_back(s);
  };
  auto add_i64 = [&](int64_t v) {
    ValkeyModuleString* s = ValkeyModule_CreateStringFromLongLong(ctx, static_cast<long long>(v));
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
int CmdCreate(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 7) return ValkeyModule_WrongArity(ctx);

  int pos = 2;
  int64_t expire_at_ms = 0;
  if (pos < argc && EqIgnoreCase(ArgView(argv[pos]), "TTL")) {
    int64_t key_ttl_ms = 0;
    const int64_t now_ms = ValkeyModule_Milliseconds();
    if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &key_ttl_ms) || key_ttl_ms <= 0 ||
        key_ttl_ms > std::numeric_limits<int64_t>::max() - now_ms) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid TTL");
    }
    expire_at_ms = now_ms + key_ttl_ms;
    pos += 2;
  }

  LimiterLimits limits = SnapshotLimiterLimits(ctx);
  std::vector<RuleConfig> parsed_rules;
  while (pos < argc) {
    if (!EqIgnoreCase(ArgView(argv[pos]), "RULE")) {
      return ValkeyModule_ReplyWithError(ctx, "ERR expected RULE keyword");
    }
    ++pos;
    RuleConfig cfg;
    std::string err_msg;
    if (!ParseRuleSpec(argv, argc, &pos, limits.default_lease_ttl_ms, &cfg, &err_msg)) {
      return ValkeyModule_ReplyWithError(ctx, err_msg.c_str());
    }
    for (const auto& prev : parsed_rules) {
      if (prev.name == cfg.name) {
        return ValkeyModule_ReplyWithError(ctx, RlErrToMessage(RlErr::kDuplicateRule));
      }
    }
    parsed_rules.push_back(std::move(cfg));
  }
  if (parsed_rules.empty()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR at least one RULE is required");
  }
  if (parsed_rules.size() > limits.max_rules) {
    return ValkeyModule_ReplyWithError(ctx, RlErrToMessage(RlErr::kTooManyRules));
  }

  ValkeyModuleKey* key =
      static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  int ktype = ValkeyModule_KeyType(key);
  if (ktype != VALKEYMODULE_KEYTYPE_EMPTY) {
    bool is_rl = (ValkeyModule_ModuleTypeGetType(key) == RateLimitModuleType);
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, is_rl ? "ERR ratelimit key already exists" : VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }

  void* raw = RMAlloc(sizeof(QuotaLimiter));
  if (!raw) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR out of memory");
  }
  auto* lim = new (raw) QuotaLimiter();
  lim->ReserveRules(parsed_rules.size());
  for (const auto& cfg : parsed_rules) {
    RlErr err = lim->SetRule(cfg, limits.max_rules);
    if (err != RlErr::kOk) {
      lim->~QuotaLimiter();
      RMFree(lim);
      ValkeyModule_CloseKey(key);
      return ValkeyModule_ReplyWithError(ctx, RlErrToMessage(err));
    }
  }

  ValkeyModule_ModuleTypeSetValue(key, RateLimitModuleType, lim);
  if (expire_at_ms > 0 && ValkeyModule_SetAbsExpire(key, expire_at_ms) != VALKEYMODULE_OK) {
    ValkeyModule_DeleteKey(key);
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid TTL");
  }
  ValkeyModule_CloseKey(key);

  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  // Replicate canonical explicit rule specs (incl. resolved DEFAULT_TTL) so replicas never drift on config.
  std::vector<ValkeyModuleString*> rep_args;
  std::vector<ValkeyModuleString*> owned;
  rep_args.push_back(argv[1]);
  for (const auto& cfg : parsed_rules) {
    ValkeyModuleString* kw = ValkeyModule_CreateString(ctx, "RULE", 4);
    rep_args.push_back(kw);
    owned.push_back(kw);
    AppendCanonicalRuleArgs(ctx, cfg, &rep_args, &owned);
  }
  ValkeyModule_Replicate(ctx, "RL.CREATE", "v", rep_args.data(), rep_args.size());
  for (auto* s : owned) ValkeyModule_FreeString(ctx, s);
  if (expire_at_ms > 0) {
    ValkeyModule_Replicate(ctx, "PEXPIREAT", "sl", argv[1], static_cast<long long>(expire_at_ms));
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// RL.RULE.SET key <name> <type> ... [NOW <ms>]
int CmdRuleSet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 6) return ValkeyModule_WrongArity(ctx);

  int64_t now_ms = 0;
  if (argc >= 8 && EqIgnoreCase(ArgView(argv[argc - 2]), "NOW")) {
    if (!ParseI64(argv[argc - 1], &now_ms)) return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
    argc -= 2;
  } else {
    now_ms = ValkeyModule_Milliseconds();
  }

  LimiterLimits limits = SnapshotLimiterLimits(ctx);
  int pos = 2;
  RuleConfig cfg;
  std::string err_msg;
  if (!ParseRuleSpec(argv, argc, &pos, limits.default_lease_ttl_ms, &cfg, &err_msg) || pos != argc) {
    return ValkeyModule_ReplyWithError(ctx, err_msg.empty() ? "ERR trailing arguments" : err_msg.c_str());
  }

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }

  bool created = false;
  if (!lim) {
    void* raw = RMAlloc(sizeof(QuotaLimiter));
    if (!raw) {
      ValkeyModule_CloseKey(key);
      return ValkeyModule_ReplyWithError(ctx, "ERR out of memory");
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
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  if (created) {
    ValkeyModule_ModuleTypeSetValue(key, RateLimitModuleType, lim);
  }
  ValkeyModule_CloseKey(key);
  if (!changed) return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  GetRateLimitMetrics().expired_leases.fetch_add(evicted, std::memory_order_relaxed);

  std::vector<ValkeyModuleString*> rep_args;
  std::vector<ValkeyModuleString*> owned;
  rep_args.push_back(argv[1]);
  AppendCanonicalRuleArgs(ctx, cfg, &rep_args, &owned);
  owned.push_back(ValkeyModule_CreateString(ctx, "NOW", 3));
  rep_args.push_back(owned.back());
  owned.push_back(ValkeyModule_CreateStringFromLongLong(ctx, now_ms));
  rep_args.push_back(owned.back());
  ValkeyModule_Replicate(ctx, "RL.RULE.SET", "v", rep_args.data(), rep_args.size());
  for (auto* s : owned) ValkeyModule_FreeString(ctx, s);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// RL.RULE.DEL key <name>
int CmdRuleDel(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  RlErr err = lim->DeleteRule(ArgView(argv[2]));
  ValkeyModule_CloseKey(key);
  if (err == RlErr::kRuleNotFound) {
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }
  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithLongLong(ctx, 1);
}

// RL.RESET key [RULE <name>] [NOW <ms>]
int CmdReset(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);

  std::string_view rule_name;
  bool has_rule = false, has_now = false;
  int64_t now_ms = ValkeyModule_Milliseconds();
  int pos = 2;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "RULE")) {
      if (has_rule || pos + 1 >= argc || ArgView(argv[pos + 1]).empty()) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid or duplicate RULE name");
      }
      has_rule = true;
      rule_name = ArgView(argv[pos + 1]);
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (has_now || pos + 1 >= argc || !ParseI64(argv[pos + 1], &now_ms)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
      }
      has_now = true;
      pos += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR ratelimit key not found");
  }

  bool changed = false;
  RlErr err = lim->Reset(rule_name, now_ms, &changed);
  ValkeyModule_CloseKey(key);
  if (err != RlErr::kOk) {
    return ValkeyModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  if (!changed) return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  if (!has_rule) {
    ValkeyModule_Replicate(ctx, "RL.RESET", "scl", argv[1], "NOW", static_cast<long long>(now_ms));
  } else {
    ValkeyModule_Replicate(ctx, "RL.RESET", "scbcl", argv[1], "RULE", rule_name.data(), rule_name.size(), "NOW",
                          static_cast<long long>(now_ms));
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// Borrow rule names and the key from argv. Own only the normalized
// arguments synthesized for deterministic replay of larger requests.
class ReplicationArgs {
 public:
  explicit ReplicationArgs(ValkeyModuleCtx* ctx) : ctx_(ctx) {}
  ~ReplicationArgs() {
    for (auto* value : owned_) ValkeyModule_FreeString(ctx_, value);
  }
  ReplicationArgs(const ReplicationArgs&) = delete;
  ReplicationArgs& operator=(const ReplicationArgs&) = delete;

  void Borrow(ValkeyModuleString* arg) { args_.push_back(arg); }
  void Add(std::string_view text) { Own(ValkeyModule_CreateString(ctx_, text.data(), text.size())); }
  void Add(int64_t n) { Own(ValkeyModule_CreateStringFromLongLong(ctx_, static_cast<long long>(n))); }
  void Send(const char* command) { ValkeyModule_Replicate(ctx_, command, "v", args_.data(), args_.size()); }

 private:
  void Own(ValkeyModuleString* arg) {
    owned_.push_back(arg);
    args_.push_back(arg);
  }
  ValkeyModuleCtx* ctx_;
  InlineVec<ValkeyModuleString*, 32> args_;
  InlineVec<ValkeyModuleString*, 24> owned_;
};

void ReplicateAcquire(ValkeyModuleCtx* ctx, ValkeyModuleString* key, ValkeyModuleString* lease_id_arg,
                      int64_t effective_ttl_ms, int64_t now_ms, const InlineVec<RuleCostView, 8>& costs,
                      const InlineVec<ValkeyModuleString*, 8>& rule_args) {
  const size_t n = costs.size();
  if (lease_id_arg && n == 1) {
    ValkeyModule_Replicate(ctx, "RL.ACQUIRE", "scsclclcsl", key, "LEASE", lease_id_arg, "TTL",
                           static_cast<long long>(effective_ttl_ms), "NOW", static_cast<long long>(now_ms), "COST",
                           rule_args[0], static_cast<long long>(costs[0].cost));
  } else if (lease_id_arg && n == 2) {
    ValkeyModule_Replicate(ctx, "RL.ACQUIRE", "scsclclcslsl", key, "LEASE", lease_id_arg, "TTL",
                           static_cast<long long>(effective_ttl_ms), "NOW", static_cast<long long>(now_ms), "COST",
                           rule_args[0], static_cast<long long>(costs[0].cost), rule_args[1],
                           static_cast<long long>(costs[1].cost));
  } else if (lease_id_arg && n == 3) {
    ValkeyModule_Replicate(ctx, "RL.ACQUIRE", "scsclclcslslsl", key, "LEASE", lease_id_arg, "TTL",
                           static_cast<long long>(effective_ttl_ms), "NOW", static_cast<long long>(now_ms), "COST",
                           rule_args[0], static_cast<long long>(costs[0].cost), rule_args[1],
                           static_cast<long long>(costs[1].cost), rule_args[2], static_cast<long long>(costs[2].cost));
  } else if (!lease_id_arg && n == 1) {
    ValkeyModule_Replicate(ctx, "RL.ACQUIRE", "sclcsl", key, "NOW", static_cast<long long>(now_ms), "COST",
                           rule_args[0], static_cast<long long>(costs[0].cost));
  } else if (!lease_id_arg && n == 2) {
    ValkeyModule_Replicate(ctx, "RL.ACQUIRE", "sclcslsl", key, "NOW", static_cast<long long>(now_ms), "COST",
                           rule_args[0], static_cast<long long>(costs[0].cost), rule_args[1],
                           static_cast<long long>(costs[1].cost));
  } else if (!lease_id_arg && n == 3) {
    ValkeyModule_Replicate(ctx, "RL.ACQUIRE", "sclcslslsl", key, "NOW", static_cast<long long>(now_ms), "COST",
                           rule_args[0], static_cast<long long>(costs[0].cost), rule_args[1],
                           static_cast<long long>(costs[1].cost), rule_args[2], static_cast<long long>(costs[2].cost));
  } else {
    ReplicationArgs rep(ctx);
    rep.Borrow(key);
    if (lease_id_arg) {
      rep.Add("LEASE");
      rep.Borrow(lease_id_arg);
      rep.Add("TTL");
      rep.Add(effective_ttl_ms);
    }
    rep.Add("NOW");
    rep.Add(now_ms);
    rep.Add("COST");
    for (size_t i = 0; i < n; ++i) {
      rep.Borrow(rule_args[i]);
      rep.Add(costs[i].cost);
    }
    rep.Send("RL.ACQUIRE");
  }
}

// RL.ACQUIRE key [LEASE <id> [TTL <ms>]] [NOW <ms>] COST <rule1> <n1> [<rule2> <n2> ...]
int CmdAcquire(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 5) return ValkeyModule_WrongArity(ctx);

  std::string_view lease_id;
  ValkeyModuleString* lease_id_arg = nullptr;
  int64_t lease_ttl_ms = 0;
  int64_t now_ms = ValkeyModule_Milliseconds();
  InlineVec<RuleCostView, 8> costs;
  InlineVec<ValkeyModuleString*, 8> rule_args;

  int pos = 2;
  bool seen_cost = false;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "LEASE")) {
      if (!lease_id.empty() || pos + 1 >= argc || ArgView(argv[pos + 1]).empty()) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid or duplicate LEASE id");
      }
      lease_id_arg = argv[pos + 1];
      lease_id = ArgView(lease_id_arg);
      pos += 2;
      if (pos < argc && EqIgnoreCase(ArgView(argv[pos]), "TTL")) {
        if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &lease_ttl_ms) || lease_ttl_ms <= 0) {
          return ValkeyModule_ReplyWithError(ctx, "ERR invalid LEASE TTL");
        }
        pos += 2;
      }
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &now_ms)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
      }
      pos += 2;
    } else if (EqIgnoreCase(kw, "COST")) {
      seen_cost = true;
      ++pos;
      while (pos < argc) {
        std::string_view maybe_kw = ArgView(argv[pos]);
        if (EqIgnoreCase(maybe_kw, "LEASE") || EqIgnoreCase(maybe_kw, "NOW")) break;
        if (pos + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR COST expects <rule> <cost> pairs");
        int64_t c = 0;
        if (!ParseI64(argv[pos + 1], &c) || c < 0) {
          return ValkeyModule_ReplyWithError(ctx, "ERR invalid COST value");
        }
        costs.emplace_back(RuleCostView{maybe_kw, c});
        rule_args.push_back(argv[pos]);
        pos += 2;
      }
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  if (!seen_cost || costs.empty()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR COST <rule> <cost> is required");
  }

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR ratelimit key not found");
  }

  AcquireResult res;
  RlErr err =
      lim->Acquire(costs.data(), costs.size(), lease_id, lease_ttl_ms, now_ms, false, SnapshotLimiterLimits(ctx), &res);
  ValkeyModule_CloseKey(key);
  if (err != RlErr::kOk) {
    return ValkeyModule_ReplyWithError(ctx, RlErrToMessage(err));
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
      return VALKEYMODULE_OK;
    }
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    // Deterministically replicate with explicit resolved TTL and NOW <now_ms>.
    const int64_t effective_ttl_ms = !lease_id.empty() ? std::max<int64_t>(1, res.lease_ttl_ms) : 0;
    ReplicateAcquire(ctx, argv[1], lease_id_arg, effective_ttl_ms, now_ms, costs, rule_args);
  } else {
    metrics.rejected.fetch_add(1, std::memory_order_relaxed);
  }

  ReplyAcquireResult(ctx, res);
  return VALKEYMODULE_OK;
}

void ReplicateSettle(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, SettleMode mode, int64_t now_ms,
                     const InlineVec<SettleItemView, 8>& items, const InlineVec<ValkeyModuleString*, 8>& rule_args) {
  const char* mode_kw = (mode == SettleMode::kActual) ? "ACTUAL" : "ADJUST";
  const size_t n = items.size();
  if (n == 0) {
    ValkeyModule_Replicate(ctx, "RL.SETTLE", "sscl", argv[1], argv[2], "NOW", static_cast<long long>(now_ms));
  } else if (n == 1) {
    ValkeyModule_Replicate(ctx, "RL.SETTLE", "ssclcsl", argv[1], argv[2], "NOW", static_cast<long long>(now_ms),
                           mode_kw, rule_args[0], static_cast<long long>(items[0].value));
  } else if (n == 2) {
    ValkeyModule_Replicate(ctx, "RL.SETTLE", "ssclcslsl", argv[1], argv[2], "NOW", static_cast<long long>(now_ms),
                           mode_kw, rule_args[0], static_cast<long long>(items[0].value), rule_args[1],
                           static_cast<long long>(items[1].value));
  } else if (n == 3) {
    ValkeyModule_Replicate(ctx, "RL.SETTLE", "ssclcslslsl", argv[1], argv[2], "NOW", static_cast<long long>(now_ms),
                           mode_kw, rule_args[0], static_cast<long long>(items[0].value), rule_args[1],
                           static_cast<long long>(items[1].value), rule_args[2],
                           static_cast<long long>(items[2].value));
  } else {
    ReplicationArgs rep(ctx);
    rep.Borrow(argv[1]);
    rep.Borrow(argv[2]);
    rep.Add("NOW");
    rep.Add(now_ms);
    rep.Add(mode_kw);
    for (size_t i = 0; i < n; ++i) {
      rep.Borrow(rule_args[i]);
      rep.Add(items[i].value);
    }
    rep.Send("RL.SETTLE");
  }
}

// RL.SETTLE key <lease_id> [NOW <ms>] [ACTUAL <rule1> <n1> ... | ADJUST <rule1> <delta1> ...]
int CmdSettle(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  std::string_view lease_id = ArgView(argv[2]);
  int64_t now_ms = ValkeyModule_Milliseconds();
  SettleMode mode = SettleMode::kActual;
  bool has_mode = false;
  InlineVec<SettleItemView, 8> items;
  InlineVec<ValkeyModuleString*, 8> rule_args;

  int pos = 3;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &now_ms)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
      }
      pos += 2;
    } else if (EqIgnoreCase(kw, "ACTUAL") || EqIgnoreCase(kw, "ADJUST")) {
      if (has_mode) {
        return ValkeyModule_ReplyWithError(ctx, "ERR ACTUAL and ADJUST are mutually exclusive");
      }
      has_mode = true;
      mode = EqIgnoreCase(kw, "ACTUAL") ? SettleMode::kActual : SettleMode::kAdjust;
      ++pos;
      while (pos < argc) {
        std::string_view maybe_kw = ArgView(argv[pos]);
        if (EqIgnoreCase(maybe_kw, "NOW")) break;
        if (pos + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR expected <rule> <value> pairs");
        int64_t v = 0;
        if (!ParseI64(argv[pos + 1], &v)) {
          return ValkeyModule_ReplyWithError(ctx, "ERR invalid settlement value");
        }
        if (mode == SettleMode::kActual && v < 0) {
          return ValkeyModule_ReplyWithError(ctx, "ERR ACTUAL value must be >= 0");
        }
        items.emplace_back(SettleItemView{maybe_kw, v});
        rule_args.push_back(argv[pos]);
        pos += 2;
      }
      if (items.empty()) return ValkeyModule_ReplyWithError(ctx, "ERR expected <rule> <value> pairs");
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR ratelimit key not found");
  }

  SettleResult res;
  RlErr err = lim->Settle(lease_id, mode, items.data(), items.size(), now_ms, &res);
  ValkeyModule_CloseKey(key);
  if (err != RlErr::kOk) {
    return ValkeyModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  auto& metrics = GetRateLimitMetrics();
  metrics.settles.fetch_add(1, std::memory_order_relaxed);
  if (res.expired_leases_evicted > 0) {
    metrics.expired_leases.fetch_add(res.expired_leases_evicted, std::memory_order_relaxed);
  }

  if (res.settled || res.expired_leases_evicted > 0) {
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    ReplicateSettle(ctx, argv, mode, now_ms, items, rule_args);
  }

  ReplySettleResult(ctx, res);
  return VALKEYMODULE_OK;
}

// RL.RELEASE key <lease_id> [REFUND_ALL] [NOW <ms>]
int CmdRelease(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  std::string_view lease_id = ArgView(argv[2]);
  bool refund_all = false;
  int64_t now_ms = ValkeyModule_Milliseconds();

  int pos = 3;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "REFUND_ALL")) {
      refund_all = true;
      ++pos;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &now_ms)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
      }
      pos += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR ratelimit key not found");
  }

  SettleResult res;
  RlErr err = lim->Release(lease_id, refund_all, now_ms, &res);
  ValkeyModule_CloseKey(key);
  if (err != RlErr::kOk) {
    return ValkeyModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  auto& metrics = GetRateLimitMetrics();
  metrics.releases.fetch_add(1, std::memory_order_relaxed);
  if (res.expired_leases_evicted > 0) {
    metrics.expired_leases.fetch_add(res.expired_leases_evicted, std::memory_order_relaxed);
  }

  if (res.settled || res.expired_leases_evicted > 0) {
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    if (refund_all) {
      ValkeyModule_Replicate(ctx, "RL.RELEASE", "ssccl", argv[1], argv[2], "REFUND_ALL", "NOW",
                            static_cast<long long>(now_ms));
    } else {
      ValkeyModule_Replicate(ctx, "RL.RELEASE", "sscl", argv[1], argv[2], "NOW", static_cast<long long>(now_ms));
    }
  }

  ReplySettleResult(ctx, res);
  return VALKEYMODULE_OK;
}

// RL.RENEW key <lease_id> TTL <ms> [NOW <ms>]
int CmdRenew(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 5) return ValkeyModule_WrongArity(ctx);

  std::string_view lease_id = ArgView(argv[2]);
  int64_t new_ttl_ms = 0;
  bool has_ttl = false;
  int64_t now_ms = ValkeyModule_Milliseconds();

  int pos = 3;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "TTL")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &new_ttl_ms) || new_ttl_ms <= 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid TTL");
      }
      has_ttl = true;
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &now_ms)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
      }
      pos += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }
  if (!has_ttl) return ValkeyModule_ReplyWithError(ctx, "ERR TTL <ms> is required");

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR ratelimit key not found");
  }

  int64_t new_expire_ms = 0;
  uint64_t evicted = 0;
  bool changed = false;
  RlErr err = lim->Renew(lease_id, new_ttl_ms, now_ms, &new_expire_ms, &evicted, &changed);
  ValkeyModule_CloseKey(key);

  auto& metrics = GetRateLimitMetrics();
  if (evicted > 0) {
    metrics.expired_leases.fetch_add(evicted, std::memory_order_relaxed);
  }

  if (err != RlErr::kOk) {
    return ValkeyModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  metrics.renews.fetch_add(1, std::memory_order_relaxed);
  if (!changed) return ValkeyModule_ReplyWithLongLong(ctx, new_expire_ms);
  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  ValkeyModule_Replicate(ctx, "RL.RENEW", "ssclcl", argv[1], argv[2], "TTL", static_cast<long long>(new_ttl_ms), "NOW",
                        static_cast<long long>(now_ms));
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(new_expire_ms));
}

// RL.THROTTLE key <limit> <period_ms> <burst> [COST <n>] [NOW <ms>]
int CmdThrottle(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 5) return ValkeyModule_WrongArity(ctx);

  int64_t limit = 0, period_ms = 0, burst = 0;
  if (!ParseI64(argv[2], &limit) || !ParseI64(argv[3], &period_ms) || !ParseI64(argv[4], &burst) || limit <= 0 ||
      period_ms <= 0 || burst <= 0) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid limit/period/burst");
  }

  int64_t cost = 1;
  int64_t now_ms = ValkeyModule_Milliseconds();
  int pos = 5;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "COST")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &cost) || cost < 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid COST");
      }
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &now_ms)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
      }
      pos += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }

  bool created = false;
  if (!lim) {
    void* raw = RMAlloc(sizeof(QuotaLimiter));
    if (!raw) {
      ValkeyModule_CloseKey(key);
      return ValkeyModule_ReplyWithError(ctx, "ERR out of memory");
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
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  if (created) {
    if (ev.allowed) {
      ValkeyModule_ModuleTypeSetValue(key, RateLimitModuleType, lim);
    } else {
      lim->~QuotaLimiter();
      RMFree(lim);
    }
  }
  ValkeyModule_CloseKey(key);

  auto& metrics = GetRateLimitMetrics();
  metrics.throttles.fetch_add(1, std::memory_order_relaxed);
  if (ev.allowed) metrics.allowed.fetch_add(1, std::memory_order_relaxed);
  else metrics.rejected.fetch_add(1, std::memory_order_relaxed);
  if (changed) {
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    metrics.expired_leases.fetch_add(evicted, std::memory_order_relaxed);
    ValkeyModule_Replicate(ctx, "RL.THROTTLE", "slllclcl", argv[1], static_cast<long long>(limit),
                          static_cast<long long>(period_ms), static_cast<long long>(burst), "COST",
                          static_cast<long long>(cost), "NOW", static_cast<long long>(now_ms));
  }

  ValkeyModule_ReplyWithArray(ctx, 5);
  ValkeyModule_ReplyWithLongLong(ctx, ev.allowed ? 1 : 0);
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ev.limit));
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ev.remaining));
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ev.retry_after_ms));
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ev.reset_after_ms));
  return VALKEYMODULE_OK;
}

// RL.PEEK key [NOW <ms>] [COST <rule1> <n1> ...]
int CmdPeek(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);

  int64_t now_ms = ValkeyModule_Milliseconds();
  InlineVec<RuleCostView, 8> costs;
  int pos = 2;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &now_ms)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW timestamp");
      }
      pos += 2;
    } else if (EqIgnoreCase(kw, "COST")) {
      ++pos;
      while (pos < argc) {
        std::string_view maybe_kw = ArgView(argv[pos]);
        if (EqIgnoreCase(maybe_kw, "NOW")) break;
        if (pos + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR COST expects <rule> <cost> pairs");
        int64_t c = 0;
        if (!ParseI64(argv[pos + 1], &c) || c < 0) {
          return ValkeyModule_ReplyWithError(ctx, "ERR invalid COST value");
        }
        costs.emplace_back(RuleCostView{maybe_kw, c});
        pos += 2;
      }
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], VALKEYMODULE_READ, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR ratelimit key not found");
  }

  if (costs.empty()) {
    for (const auto& r : lim->Rules()) {
      costs.emplace_back(RuleCostView{r.config.name, 0});
    }
  }
  if (costs.empty()) {
    ValkeyModule_CloseKey(key);
    AcquireResult empty_res;
    ReplyAcquireResult(ctx, empty_res);
    return VALKEYMODULE_OK;
  }

  AcquireResult res;
  RlErr err = lim->Acquire(costs.data(), costs.size(), "", 0, now_ms, true, SnapshotLimiterLimits(ctx), &res);
  ValkeyModule_CloseKey(key);
  if (err != RlErr::kOk) {
    return ValkeyModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  ReplyAcquireResult(ctx, res);
  return VALKEYMODULE_OK;
}

// RL.INFO key [NOW <ms>]
int CmdInfo(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2 && argc != 4) return ValkeyModule_WrongArity(ctx);

  int64_t now_ms = ValkeyModule_Milliseconds();
  if (argc == 4) {
    if (!EqIgnoreCase(ArgView(argv[2]), "NOW") || !ParseI64(argv[3], &now_ms)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error (expected NOW <ms>)");
    }
  }

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QuotaLimiter* lim = OpenExistingLimiter(ctx, argv[1], VALKEYMODULE_READ, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!lim) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR ratelimit key not found");
  }

  auto infos = lim->Inspect(now_ms);
  const size_t active_leases = lim->ActiveLeaseCountAt(now_ms);
  size_t mem_bytes = lim->MemoryUsage();
  ValkeyModule_CloseKey(key);

  ValkeyModule_ReplyWithMap(ctx, 4);
  ReplyKVI64(ctx, "rule_count", static_cast<int64_t>(infos.size()));
  ReplyKVI64(ctx, "active_leases", static_cast<int64_t>(active_leases));
  ReplyKVI64(ctx, "memory_bytes", static_cast<int64_t>(mem_bytes));
  ValkeyModule_ReplyWithSimpleString(ctx, "rules");
  ValkeyModule_ReplyWithMap(ctx, static_cast<long>(infos.size()));
  for (const auto& info : infos) {
    ValkeyModule_ReplyWithStringBuffer(ctx, info.config.name.data(), info.config.name.size());
    ValkeyModule_ReplyWithMap(ctx, 11);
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
  return VALKEYMODULE_OK;
}

// RL.LOADCHUNK key <idx> <total> <data>
int CmdLoadChunk(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 5) return ValkeyModule_WrongArity(ctx);

  const bool replay = IsReplay(ctx);
  int64_t idx = 0, total = 0;
  if (!ParseI64(argv[2], &idx) || !ParseI64(argv[3], &total) || idx < 0 || total <= 0 ||
      total > (replay ? kMaxReplayChunks : kMaxLoadChunkTotal) || idx >= total) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid RL.LOADCHUNK index/total");
  }

  std::string_view key_sv = ArgView(argv[1]);
  std::string_view chunk = ArgView(argv[4]);
  if (chunk.size() > (replay ? kDefaultAofChunkSize : kMaxStagedPayloadBytes)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR RL.LOADCHUNK payload exceeds maximum size");
  }
  int db = ValkeyModule_GetSelectedDb(ctx);

  const uint64_t client = replay ? 0 : ValkeyModule_GetClientId(ctx);
  if (!replay && !client) return ValkeyModule_ReplyWithError(ctx, "ERR RL.LOADCHUNK requires a client");

  gemini::ChunkStageRequest req;
  req.db = db;
  req.owner = client;
  req.key = key_sv;
  req.chunk_idx = idx;
  req.total_chunks = total;
  req.payload = chunk;
  req.now_ms = static_cast<int64_t>(ValkeyModule_Milliseconds());
  req.buffer_payload = !replay;  // Trusted replay streams into LimiterDecoder without buffering the whole payload.

  RlErr stream_err = RlErr::kOk;
  auto res = GetChunkStaging().Feed(req, [&](LimiterDecoder& decoder, std::string_view data) {
    stream_err = decoder.Feed(data);
    return stream_err == RlErr::kOk;
  });

  switch (res.status) {
    case gemini::ChunkStageStatus::kBudgetExceeded:
      return ValkeyModule_ReplyWithError(ctx, "ERR RL.LOADCHUNK staging budget exceeded");
    case gemini::ChunkStageStatus::kTooManyKeys:
      return ValkeyModule_ReplyWithError(ctx, "ERR too many concurrent RL.LOADCHUNK staging keys");
    case gemini::ChunkStageStatus::kCallbackFailed:
      return ValkeyModule_ReplyWithError(ctx, RlErrToMessage(stream_err));
    case gemini::ChunkStageStatus::kOutOfOrder:
    case gemini::ChunkStageStatus::kOwnedByOther:
    case gemini::ChunkStageStatus::kConflict:
    case gemini::ChunkStageStatus::kPrecheckFailed:
      return ValkeyModule_ReplyWithError(ctx, "ERR out-of-order RL.LOADCHUNK");
    case gemini::ChunkStageStatus::kIncomplete:
    case gemini::ChunkStageStatus::kDuplicateRetry:
      GetRateLimitMetrics().loadchunks_executed.fetch_add(1, std::memory_order_relaxed);
      return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    case gemini::ChunkStageStatus::kComplete:
      GetRateLimitMetrics().loadchunks_executed.fetch_add(1, std::memory_order_relaxed);
      break;
  }

  auto complete = std::move(res.completed);

  void* raw = RMAlloc(sizeof(QuotaLimiter));
  if (!raw) return ValkeyModule_ReplyWithError(ctx, "ERR out of memory");
  auto* lim = new (raw) QuotaLimiter();
  const auto limits = SnapshotLimiterLimits(ctx);
  RlErr err = replay ? complete.extra.Finish(lim) : DecodeLimiter(complete.buffer, lim, &limits);
  if (err != RlErr::kOk) {
    lim->~QuotaLimiter();
    RMFree(lim);
    return ValkeyModule_ReplyWithError(ctx, RlErrToMessage(err));
  }

  ValkeyModuleKey* key =
      static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY &&
      ValkeyModule_ModuleTypeGetType(key) != RateLimitModuleType) {
    ValkeyModule_CloseKey(key);
    FreeRateLimit(lim);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  ValkeyModule_ModuleTypeSetValue(key, RateLimitModuleType, lim);
  ValkeyModule_CloseKey(key);
  ValkeyModule_SignalModifiedKey(ctx, argv[1]);

  // Replicate only after full decode succeeds so failed loads never leak staging state to replicas/AOF.
  // Propagate whenever not loading from local persistence so both target primary AOF (during slot import)
  // and target replica AOF (receiving proxied/replicated RL.LOADCHUNK) persist the migrated key.
  const bool loading = (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_LOADING) != 0;
  if (!loading) {
    std::string reencoded;
    std::string_view payload;
    if (!replay) {
      payload = complete.buffer;
    } else {
      EncodeLimiter(*lim, &reencoded);
      payload = reencoded;
    }
    const auto total_chunks = (payload.size() + kDefaultAofChunkSize - 1) / kDefaultAofChunkSize;
    for (size_t i = 0; i < total_chunks; ++i) {
      auto part = payload.substr(i * kDefaultAofChunkSize, kDefaultAofChunkSize);
      ValkeyModule_Replicate(ctx, "RL.LOADCHUNK", "sllb", argv[1], static_cast<long long>(i),
                             static_cast<long long>(total_chunks), part.data(), part.size());
    }
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

}  // namespace

void SubscribeRateLimitChunkStagingEvents(ValkeyModuleCtx* ctx) {
  gemini::SubscribeChunkStagingEvents<GetChunkStaging>(ctx);
}

int RegisterRateLimitCommands(ValkeyModuleCtx* ctx) {
  using gemini::RegisterSingleKeyCmd;
  if (RegisterSingleKeyCmd(ctx, "RL.CREATE", CmdCreate, "write deny-oom", -7, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.RULE.SET", CmdRuleSet, "write deny-oom", -6, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.RULE.DEL", CmdRuleDel, "write", 3, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.RESET", CmdReset, "write", -2, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.ACQUIRE", CmdAcquire, "write deny-oom", -5, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.SETTLE", CmdSettle, "write", -3, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.RELEASE", CmdRelease, "write", -3, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.RENEW", CmdRenew, "write", -5, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.THROTTLE", CmdThrottle, "write deny-oom", -5, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.PEEK", CmdPeek, "readonly", -2, false) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.INFO", CmdInfo, "readonly", -2, false) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "RL.LOADCHUNK", CmdLoadChunk, "write deny-oom admin", 5, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  auto* cmd = ValkeyModule_GetCommand(ctx, "RL.LOADCHUNK");
  if (!cmd || ValkeyModule_SetCommandACLCategories(cmd, "admin") != VALKEYMODULE_OK) return VALKEYMODULE_ERR;
  return VALKEYMODULE_OK;
}

}  // namespace gemini_ratelimit
