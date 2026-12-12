#pragma once

#include <atomic>
#include <cstdint>

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#endif
extern "C" {
#include "redismodule.h"
}

#include "rl_types.h"

namespace gemini_ratelimit {

inline constexpr const char* kRateLimitTypeName = "GmRLimit-";
inline constexpr int kRateLimitRdbEncVer = 1;

extern RedisModuleType* RateLimitModuleType;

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
  std::atomic<uint64_t> rdb_saves{0};
  std::atomic<uint64_t> aof_rewrites{0};
};

RateLimitModuleConfig& GetRateLimitConfig();
RateLimitModuleMetrics& GetRateLimitMetrics();

LimiterLimits SnapshotLimiterLimits(RedisModuleCtx* ctx);

void* RdbLoadRateLimit(RedisModuleIO* rdb, int encver);
void RdbSaveRateLimit(RedisModuleIO* rdb, void* value);
void AofRewriteRateLimit(RedisModuleIO* aof, RedisModuleString* key, void* value);
void FreeRateLimit(void* value);
size_t RateLimitMemUsage2(RedisModuleKeyOptCtx* ctx, const void* value, size_t sample_size);
void DigestRateLimit(RedisModuleDigest* md, void* value);
void* CopyRateLimit2(RedisModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortRateLimit2(RedisModuleKeyOptCtx* ctx, const void* value);
int DefragRateLimit(RedisModuleDefragCtx* ctx, RedisModuleString* key, void** value);

}  // namespace gemini_ratelimit
