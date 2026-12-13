#include "rl_type.h"

#include <new>
#include <string>

#include "rl_codec.h"
#include "rl_engine.h"
#include "rm_alloc.h"

namespace gemini_ratelimit {

RedisModuleType* RateLimitModuleType = nullptr;

RateLimitModuleConfig& GetRateLimitConfig() {
  static RateLimitModuleConfig cfg;
  return cfg;
}

RateLimitModuleMetrics& GetRateLimitMetrics() {
  static RateLimitModuleMetrics metrics;
  return metrics;
}

LimiterLimits SnapshotLimiterLimits(RedisModuleCtx* ctx) {
  const auto& cfg = GetRateLimitConfig();
  LimiterLimits lim;
  // Replay writes admitted by the original primary, retaining the module's hard bounds.
  const int flags = RedisModule_GetContextFlags(ctx);
  const bool replay = flags & (REDISMODULE_CTX_FLAGS_REPLICATED | REDISMODULE_CTX_FLAGS_LOADING);
  lim.max_rules = replay ? kMaxRulesPerKey : cfg.max_rules_per_key.load(std::memory_order_relaxed);
  lim.max_leases = replay ? kMaxLeasesPerKey : cfg.max_leases_per_key.load(std::memory_order_relaxed);
  lim.default_lease_ttl_ms = cfg.default_lease_ttl_ms.load(std::memory_order_relaxed);
  return lim;
}

namespace {

bool HasIoError(RedisModuleIO* rdb) { return RedisModule_IsIOError && RedisModule_IsIOError(rdb) != 0; }

}  // namespace

void RdbSaveRateLimit(RedisModuleIO* rdb, void* value) {
  GetRateLimitMetrics().rdb_saves.fetch_add(1, std::memory_order_relaxed);
  const auto* lim = static_cast<const QuotaLimiter*>(value);
  std::string encoded;
  EncodeLimiter(*lim, &encoded);
  RedisModule_SaveStringBuffer(rdb, encoded.data(), encoded.size());
}

void* RdbLoadRateLimit(RedisModuleIO* rdb, int encver) {
  if (encver != kRateLimitRdbEncVer) return nullptr;
  size_t len = 0;
  char* buf = RedisModule_LoadStringBuffer(rdb, &len);
  if (!buf || HasIoError(rdb)) {
    if (buf) RedisModule_Free(buf);
    return nullptr;
  }

  void* raw = RMAlloc(sizeof(QuotaLimiter));
  if (!raw) {
    RedisModule_Free(buf);
    return nullptr;
  }
  auto* lim = new (raw) QuotaLimiter();
  const LimiterLimits* client_limits = nullptr;
#ifndef REDIS_RATELIMIT_TESTING
  // RDB callbacks have no calling client. Replica RESTOREs arrive here
  // without REPLICATED, so use the server role when replaying a primary.
  const auto flags = RedisModule_GetContextFlags(nullptr);
  LimiterLimits limits;
  if (!(flags & (REDISMODULE_CTX_FLAGS_LOADING | REDISMODULE_CTX_FLAGS_ASYNC_LOADING |
                 REDISMODULE_CTX_FLAGS_SLAVE))) {
    limits = SnapshotLimiterLimits(nullptr);
    client_limits = &limits;
  }
#endif
  RlErr err = DecodeLimiter(std::string_view(buf, len), lim, client_limits);
  RedisModule_Free(buf);

  if (err != RlErr::kOk) {
    lim->~QuotaLimiter();
    RMFree(lim);
    return nullptr;
  }

  GetRateLimitMetrics().rdb_loads.fetch_add(1, std::memory_order_relaxed);
  return lim;
}

void AofRewriteRateLimit(RedisModuleIO* aof, RedisModuleString* key, void* value) {
  GetRateLimitMetrics().aof_rewrites.fetch_add(1, std::memory_order_relaxed);
  const auto* lim = static_cast<const QuotaLimiter*>(value);
  std::string encoded;
  EncodeLimiter(*lim, &encoded);
  auto chunks = SplitIntoChunks(encoded, kDefaultAofChunkSize);
  uint64_t total = chunks.size();
  for (uint64_t idx = 0; idx < total; ++idx) {
    RedisModule_EmitAOF(aof, "RL.LOADCHUNK", "sllb", key, static_cast<long long>(idx), static_cast<long long>(total),
                        chunks[static_cast<size_t>(idx)].data(), chunks[static_cast<size_t>(idx)].size());
  }
}

void FreeRateLimit(void* value) {
  if (!value) return;
  auto* lim = static_cast<QuotaLimiter*>(value);
  lim->~QuotaLimiter();
  RMFree(lim);
}

size_t RateLimitMemUsage2(RedisModuleKeyOptCtx* /*ctx*/, const void* value, size_t /*sample_size*/) {
  if (!value) return 0;
  return static_cast<const QuotaLimiter*>(value)->MemoryUsage();
}

void DigestRateLimit(RedisModuleDigest* md, void* value) {
  if (!value) return;
  const auto* lim = static_cast<const QuotaLimiter*>(value);
  uint8_t digest[16];
  ComputeCanonicalDigest(*lim, digest);
  RedisModule_DigestAddStringBuffer(md, reinterpret_cast<const char*>(digest), sizeof(digest));
  RedisModule_DigestEndSequence(md);
}

void* CopyRateLimit2(RedisModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return nullptr;
  return static_cast<const QuotaLimiter*>(value)->Clone();
}

size_t FreeEffortRateLimit2(RedisModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return 1;
  const auto* lim = static_cast<const QuotaLimiter*>(value);
  return lim->RuleCount() + lim->ActiveLeaseCount() + 1;
}

int DefragRateLimit(RedisModuleDefragCtx* /*ctx*/, RedisModuleString* /*key*/, void** /*value*/) {
  return 0;
}

}  // namespace gemini_ratelimit
