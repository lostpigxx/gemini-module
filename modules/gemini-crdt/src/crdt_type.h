#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#endif
extern "C" {
#include "redismodule.h"
}

#include "crdt_hlc.h"
#include "crdt_object.h"
#include "crdt_types.h"

namespace gemini_crdt {

inline constexpr const char* kCrdtTypeName = "GmCRDT---";
inline constexpr int kCrdtRdbEncVer = 1;
inline constexpr long long kDefaultMaxClockDriftMs = 5000;
inline constexpr long long kDefaultMaxTombstones = 10000;
inline constexpr long long kMaxTombstonesConfigLimit = 10000000;

extern RedisModuleType* CrdtModuleType;

struct CrdtModuleConfig {
  std::string site_id;  // immutable after load; empty = not configured
  std::atomic<uint64_t> max_clock_drift_ms{static_cast<uint64_t>(kDefaultMaxClockDriftMs)};
  std::atomic<bool> auto_gc{true};
  std::atomic<uint64_t> max_tombstones{static_cast<uint64_t>(kDefaultMaxTombstones)};
};

// Process-level state touched only from the main thread.
struct CrdtProcessState {
  uint64_t epoch = 0;  // primary epoch: +1 on load and on every replication role change
  HybridClock clock;   // node_hlc
};

struct CrdtModuleMetrics {
  std::atomic<uint64_t> writers_created{0};
  std::atomic<uint64_t> local_events{0};
  std::atomic<uint64_t> merges{0};
  std::atomic<uint64_t> merges_changed{0};
  std::atomic<uint64_t> stale_base_rejections{0};
  std::atomic<uint64_t> invalid_delta_rejections{0};
  std::atomic<uint64_t> key_binding_rejections{0};
  std::atomic<uint64_t> writer_limit_rejections{0};
  std::atomic<uint64_t> deltas_served{0};
  std::atomic<uint64_t> full_deltas_served{0};
  std::atomic<uint64_t> tombstones_collected{0};
  std::atomic<uint64_t> tombstone_cap_compactions{0};
  std::atomic<uint64_t> clock_drift_clamps{0};
  std::atomic<uint64_t> dot_conflicts{0};
  std::atomic<uint64_t> loadchunks_executed{0};
  std::atomic<uint64_t> loadchunk_incomplete_keys{0};
  std::atomic<uint64_t> rdb_loads{0};
  std::atomic<uint64_t> rdb_saves{0};
  std::atomic<uint64_t> aof_rewrites{0};
};

CrdtModuleConfig& GetCrdtConfig();
CrdtProcessState& GetCrdtProcessState();
CrdtModuleMetrics& GetCrdtMetrics();

CrdtObject* NewCrdtObject(CrdtType type);

void* RdbLoadCrdt(RedisModuleIO* rdb, int encver);
void RdbSaveCrdt(RedisModuleIO* rdb, void* value);
void AofRewriteCrdt(RedisModuleIO* aof, RedisModuleString* key, void* value);
void FreeCrdt(void* value);
size_t CrdtMemUsage2(RedisModuleKeyOptCtx* ctx, const void* value, size_t sample_size);
void DigestCrdt(RedisModuleDigest* md, void* value);
void* CopyCrdt2(RedisModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortCrdt2(RedisModuleKeyOptCtx* ctx, const void* value);
int DefragCrdt(RedisModuleDefragCtx* ctx, RedisModuleString* key, void** value);

}  // namespace gemini_crdt
