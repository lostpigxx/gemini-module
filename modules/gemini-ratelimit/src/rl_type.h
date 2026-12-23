#pragma once

#include <atomic>
#include <cstdint>

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#endif
extern "C" {
#include "valkeymodule.h"
}

#include "rl_types.h"

namespace gemini_ratelimit {

inline constexpr const char* kRateLimitTypeName = "GmRLimit-";
inline constexpr int kRateLimitRdbEncVer = 1;

extern ValkeyModuleType* RateLimitModuleType;

struct RateLimitModuleConfig {
  std::atomic<uint32_t> max_rules_per_key{kDefaultMaxRulesPerKey};
  std::atomic<uint32_t> max_leases_per_key{kDefaultMaxLeasesPerKey};
  std::atomic<int64_t> default_lease_ttl_ms{kDefaultLeaseTtlMs};
};

struct RateLimitModuleMetrics {
  std::atomic<uint64_t> acquires{0};
  std::atomic<uint64_t> allowed{0};
  std::atomic<uint64_t> rejected{0};
  std::atomic<uint64_t> throttles{0};
  std::atomic<uint64_t> settles{0};
  std::atomic<uint64_t> releases{0};
  std::atomic<uint64_t> renews{0};
  std::atomic<uint64_t> expired_leases{0};
  std::atomic<uint64_t> loadchunks_executed{0};
  std::atomic<uint64_t> rdb_loads{0};
};

RateLimitModuleConfig& GetRateLimitConfig();
RateLimitModuleMetrics& GetRateLimitMetrics();

LimiterLimits SnapshotLimiterLimits(ValkeyModuleCtx* ctx);

void* RdbLoadRateLimit(ValkeyModuleIO* rdb, int encver);
void RdbSaveRateLimit(ValkeyModuleIO* rdb, void* value);
void AofRewriteRateLimit(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value);
void FreeRateLimit(void* value);
size_t RateLimitMemUsage2(ValkeyModuleKeyOptCtx* ctx, const void* value, size_t sample_size);
void DigestRateLimit(ValkeyModuleDigest* md, void* value);
void* CopyRateLimit2(ValkeyModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortRateLimit2(ValkeyModuleKeyOptCtx* ctx, const void* value);
int DefragRateLimit(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* key, void** value);

}  // namespace gemini_ratelimit
