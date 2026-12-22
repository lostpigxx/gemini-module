#pragma once

#include <atomic>
#include <cstdint>

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#endif
extern "C" {
#include "valkeymodule.h"
}

#include "q_types.h"

namespace gemini_queue {

inline constexpr const char* kQueueTypeName = "GmQueue--";
inline constexpr int kQueueRdbEncVer = 1;

extern ValkeyModuleType* QueueModuleType;

struct QueueModuleConfig {
  std::atomic<uint32_t> max_jobs_per_key{kDefaultMaxJobsPerKey};
  std::atomic<int64_t> default_lease_ttl_ms{kDefaultLeaseTtlMs};
  std::atomic<int64_t> completed_ttl_ms{kDefaultCompletedTtlMs};
  std::atomic<uint32_t> max_completed_per_key{kDefaultMaxCompletedPerKey};
  std::atomic<int64_t> tick_interval_ms{kDefaultTickIntervalMs};
  std::atomic<uint32_t> tick_batch_limit{kDefaultTickBatchLimit};
};

struct QueueModuleMetrics {
  std::atomic<uint64_t> enqueued{0};
  std::atomic<uint64_t> dedup_hits{0};
  std::atomic<uint64_t> dequeued{0};
  std::atomic<uint64_t> acked{0};
  std::atomic<uint64_t> nacked{0};
  std::atomic<uint64_t> dead_lettered{0};
  std::atomic<uint64_t> cancelled{0};
  std::atomic<uint64_t> replayed{0};
  std::atomic<uint64_t> expired_leases{0};
  std::atomic<uint64_t> delayed_promoted{0};
  std::atomic<uint64_t> dag_unblocked{0};
  std::atomic<uint64_t> dag_cascaded_dead{0};
  std::atomic<uint64_t> blocked_waiters_served{0};
  std::atomic<uint64_t> ticks_executed{0};
  std::atomic<uint64_t> loadchunks_executed{0};
  std::atomic<uint64_t> rdb_loads{0};
};

QueueModuleConfig& GetQueueConfig();
QueueModuleMetrics& GetQueueMetrics();
QueueLimits SnapshotQueueLimits();

// RDB load and COPY must also track queues with retained terminals and no deadlines.
using OnQueueLoadedHook = void (*)(int db_id, const char* key_ptr, size_t key_len, int64_t next_wake_ms, uint32_t terminals);
void SetOnQueueLoadedHook(OnQueueLoadedHook hook);

void* RdbLoadQueue(ValkeyModuleIO* rdb, int encver);
void RdbSaveQueue(ValkeyModuleIO* rdb, void* value);
void AofRewriteQueue(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value);
void FreeQueue(void* value);
size_t QueueMemUsage2(ValkeyModuleKeyOptCtx* ctx, const void* value, size_t sample_size);
void DigestQueue(ValkeyModuleDigest* md, void* value);
void* CopyQueue2(ValkeyModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortQueue2(ValkeyModuleKeyOptCtx* ctx, const void* value);
int DefragQueue(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* key, void** value);

}  // namespace gemini_queue
