#include "rl_type.h"

#include <new>
#include <string>

#include "rl_codec.h"
#include "rl_engine.h"
#include "gemini_alloc.h"

namespace gemini_ratelimit {

ValkeyModuleType* RateLimitModuleType = nullptr;

RateLimitModuleConfig& GetRateLimitConfig() {
  static RateLimitModuleConfig cfg;
  return cfg;
}

RateLimitModuleMetrics& GetRateLimitMetrics() {
  static RateLimitModuleMetrics metrics;
  return metrics;
}

LimiterLimits SnapshotLimiterLimits(ValkeyModuleCtx* ctx) {
  const auto& cfg = GetRateLimitConfig();
  LimiterLimits lim;
  // Replay writes admitted by the original primary, retaining the module's hard bounds.
  const int flags = ValkeyModule_GetContextFlags(ctx);
  const bool replay = (flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED | VALKEYMODULE_CTX_FLAGS_LOADING |
                                VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
  lim.max_rules = replay ? kMaxRulesPerKey : cfg.max_rules_per_key.load(std::memory_order_relaxed);
  lim.max_leases = replay ? kMaxLeasesPerKey : cfg.max_leases_per_key.load(std::memory_order_relaxed);
  lim.default_lease_ttl_ms = cfg.default_lease_ttl_ms.load(std::memory_order_relaxed);
  return lim;
}

namespace {

bool HasIoError(ValkeyModuleIO* rdb) { return ValkeyModule_IsIOError && ValkeyModule_IsIOError(rdb) != 0; }

void* DefragAllocCallback(void* ctx, void* ptr) {
  if (!ValkeyModule_DefragAlloc || !ptr) return nullptr;
  return ValkeyModule_DefragAlloc(static_cast<ValkeyModuleDefragCtx*>(ctx), ptr);
}

}  // namespace

void RdbSaveRateLimit(ValkeyModuleIO* rdb, void* value) {
  const auto* lim = static_cast<const QuotaLimiter*>(value);
  std::string encoded;
  EncodeLimiter(*lim, &encoded);
  ValkeyModule_SaveStringBuffer(rdb, encoded.data(), encoded.size());
}

void* RdbLoadRateLimit(ValkeyModuleIO* rdb, int encver) {
  if (encver != kRateLimitRdbEncVer) return nullptr;
  size_t len = 0;
  char* buf = ValkeyModule_LoadStringBuffer(rdb, &len);
  if (!buf || HasIoError(rdb)) {
    if (buf) ValkeyModule_Free(buf);
    return nullptr;
  }

  void* raw = RMAlloc(sizeof(QuotaLimiter));
  if (!raw) {
    ValkeyModule_Free(buf);
    return nullptr;
  }
  auto* lim = new (raw) QuotaLimiter();
  const LimiterLimits* client_limits = nullptr;
#ifndef GEMINI_TESTING
  // RDB callbacks have no calling client. Replica RESTOREs arrive here
  // without REPLICATED, so use the server role when replaying a primary.
  const auto flags = ValkeyModule_GetContextFlags(nullptr);
  LimiterLimits limits;
  if (!(flags & (VALKEYMODULE_CTX_FLAGS_LOADING | VALKEYMODULE_CTX_FLAGS_ASYNC_LOADING |
                 VALKEYMODULE_CTX_FLAGS_REPLICA))) {
    limits = SnapshotLimiterLimits(nullptr);
    client_limits = &limits;
  }
#endif
  RlErr err = DecodeLimiter(std::string_view(buf, len), lim, client_limits);
  ValkeyModule_Free(buf);

  if (err != RlErr::kOk) {
    lim->~QuotaLimiter();
    RMFree(lim);
    return nullptr;
  }

  GetRateLimitMetrics().rdb_loads.fetch_add(1, std::memory_order_relaxed);
  return lim;
}

void AofRewriteRateLimit(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value) {
  const auto* lim = static_cast<const QuotaLimiter*>(value);
  EncodeLimiterChunks(*lim, [&](size_t idx, size_t total, std::string_view chunk) {
    ValkeyModule_EmitAOF(aof, "RL.LOADCHUNK", "sllb", key, static_cast<long long>(idx), static_cast<long long>(total),
                        chunk.data(), chunk.size());
  });
}

void FreeRateLimit(void* value) {
  if (!value) return;
  auto* lim = static_cast<QuotaLimiter*>(value);
  lim->~QuotaLimiter();
  RMFree(lim);
}

size_t RateLimitMemUsage2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value, size_t /*sample_size*/) {
  if (!value) return 0;
  return static_cast<const QuotaLimiter*>(value)->MemoryUsage();
}

void DigestRateLimit(ValkeyModuleDigest* md, void* value) {
  if (!value) return;
  const auto* lim = static_cast<const QuotaLimiter*>(value);
  uint8_t digest[16];
  ComputeCanonicalDigest(*lim, digest);
  ValkeyModule_DigestAddStringBuffer(md, reinterpret_cast<const char*>(digest), sizeof(digest));
  ValkeyModule_DigestEndSequence(md);
}

void* CopyRateLimit2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return nullptr;
  return static_cast<const QuotaLimiter*>(value)->Clone();
}

size_t FreeEffortRateLimit2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return 1;
  const auto* lim = static_cast<const QuotaLimiter*>(value);
  return lim->RuleCount() + lim->ActiveLeaseCount() + 1;
}

int DefragRateLimit(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* /*key*/, void** value) {
  if (!value || !*value || !ValkeyModule_DefragAlloc) return 0;
  auto* lim = static_cast<QuotaLimiter*>(*value);
  if (void* np = ValkeyModule_DefragAlloc(ctx, lim)) {
    lim = static_cast<QuotaLimiter*>(np);
    *value = lim;
  }
  lim->Defrag(&DefragAllocCallback, ctx);
  return 0;
}

}  // namespace gemini_ratelimit
