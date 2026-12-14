#include "q_type.h"

#include <limits>
#include <new>
#include <string>

#include "q_codec.h"
#include "q_engine.h"
#include "rm_alloc.h"

namespace gemini_queue {

RedisModuleType* QueueModuleType = nullptr;

namespace {

OnQueueLoadedHook g_on_queue_loaded_hook = nullptr;

bool HasIoError(RedisModuleIO* rdb) { return RedisModule_IsIOError && RedisModule_IsIOError(rdb) != 0; }

}  // namespace

QueueModuleConfig& GetQueueConfig() {
  static QueueModuleConfig cfg;
  return cfg;
}

QueueModuleMetrics& GetQueueMetrics() {
  static QueueModuleMetrics metrics;
  return metrics;
}

QueueLimits SnapshotQueueLimits() {
  const auto& cfg = GetQueueConfig();
  QueueLimits lim;
  lim.max_jobs = cfg.max_jobs_per_key.load(std::memory_order_relaxed);
  lim.default_lease_ttl_ms = cfg.default_lease_ttl_ms.load(std::memory_order_relaxed);
  lim.completed_ttl_ms = cfg.completed_ttl_ms.load(std::memory_order_relaxed);
  lim.max_completed = cfg.max_completed_per_key.load(std::memory_order_relaxed);
  return lim;
}

void SetOnQueueLoadedHook(OnQueueLoadedHook hook) { g_on_queue_loaded_hook = hook; }

void RdbSaveQueue(RedisModuleIO* rdb, void* value) {
  GetQueueMetrics().rdb_saves.fetch_add(1, std::memory_order_relaxed);
  const auto* q = static_cast<const QueueEngine*>(value);
  std::string encoded;
  EncodeQueue(*q, &encoded);
  RedisModule_SaveStringBuffer(rdb, encoded.data(), encoded.size());
}

void* RdbLoadQueue(RedisModuleIO* rdb, int encver) {
  if (encver != kQueueRdbEncVer) return nullptr;
  size_t len = 0;
  char* buf = RedisModule_LoadStringBuffer(rdb, &len);
  if (!buf || HasIoError(rdb)) {
    if (buf) RedisModule_Free(buf);
    return nullptr;
  }

  void* raw = RMAlloc(sizeof(QueueEngine));
  if (!raw) {
    RedisModule_Free(buf);
    return nullptr;
  }
  auto* q = new (raw) QueueEngine();
  QErr err = DecodeQueue(std::string_view(buf, len), q);
  RedisModule_Free(buf);

  if (err != QErr::kOk) {
    q->~QueueEngine();
    RMFree(q);
    return nullptr;
  }

  if (g_on_queue_loaded_hook && q->NeedsTimerTick() && RedisModule_GetKeyNameFromIO && RedisModule_GetDbIdFromIO &&
      RedisModule_StringPtrLen) {
    const RedisModuleString* kname = RedisModule_GetKeyNameFromIO(rdb);
    int db_id = RedisModule_GetDbIdFromIO(rdb);
    if (kname && db_id >= 0) {
      size_t klen = 0;
      const char* kptr = RedisModule_StringPtrLen(kname, &klen);
      if (kptr && klen > 0) {
        g_on_queue_loaded_hook(db_id, kptr, klen, q->NextWakeMs());
      }
    }
  }

  GetQueueMetrics().rdb_loads.fetch_add(1, std::memory_order_relaxed);
  return q;
}

void AofRewriteQueue(RedisModuleIO* aof, RedisModuleString* key, void* value) {
  GetQueueMetrics().aof_rewrites.fetch_add(1, std::memory_order_relaxed);
  const auto* q = static_cast<const QueueEngine*>(value);
  std::string encoded;
  EncodeQueue(*q, &encoded);
  auto chunks = SplitIntoChunks(encoded, kDefaultAofChunkSize);
  uint64_t total = chunks.size();
  for (uint64_t idx = 0; idx < total; ++idx) {
    RedisModule_EmitAOF(aof, "Q.LOADCHUNK", "sllb", key, static_cast<long long>(idx), static_cast<long long>(total),
                        chunks[static_cast<size_t>(idx)].data(), chunks[static_cast<size_t>(idx)].size());
  }
}

void FreeQueue(void* value) {
  if (!value) return;
  auto* q = static_cast<QueueEngine*>(value);
  q->~QueueEngine();
  RMFree(q);
}

size_t QueueMemUsage2(RedisModuleKeyOptCtx* /*ctx*/, const void* value, size_t /*sample_size*/) {
  if (!value) return 0;
  return static_cast<const QueueEngine*>(value)->MemoryUsage();
}

void DigestQueue(RedisModuleDigest* md, void* value) {
  if (!value) return;
  const auto* q = static_cast<const QueueEngine*>(value);
  uint8_t digest[16];
  ComputeCanonicalDigest(*q, digest);
  RedisModule_DigestAddStringBuffer(md, reinterpret_cast<const char*>(digest), sizeof(digest));
  RedisModule_DigestEndSequence(md);
}

void* CopyQueue2(RedisModuleKeyOptCtx* ctx, const void* value) {
  if (!value) return nullptr;
  QueueEngine* copy = static_cast<const QueueEngine*>(value)->Clone();
  if (copy && ctx && g_on_queue_loaded_hook && copy->NeedsTimerTick() && RedisModule_GetToKeyNameFromOptCtx &&
      RedisModule_GetToDbIdFromOptCtx && RedisModule_StringPtrLen) {
    const RedisModuleString* to_key = RedisModule_GetToKeyNameFromOptCtx(ctx);
    int to_db = RedisModule_GetToDbIdFromOptCtx(ctx);
    if (to_key && to_db >= 0) {
      size_t klen = 0;
      const char* kptr = RedisModule_StringPtrLen(to_key, &klen);
      if (kptr && klen > 0) {
        g_on_queue_loaded_hook(to_db, kptr, klen, copy->NextWakeMs());
      }
    }
  }
  return copy;
}

size_t FreeEffortQueue2(RedisModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return 1;
  const auto* q = static_cast<const QueueEngine*>(value);
  return q->TotalJobs() + 1;
}

int DefragQueue(RedisModuleDefragCtx* /*ctx*/, RedisModuleString* /*key*/, void** /*value*/) { return 0; }

}  // namespace gemini_queue
