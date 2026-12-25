#include "q_type.h"

#include <limits>
#include <new>
#include <string>

#include "q_codec.h"
#include "q_engine.h"
#include "gemini_alloc.h"

namespace gemini_queue {

ValkeyModuleType* QueueModuleType = nullptr;

namespace {

OnQueueLoadedHook g_on_queue_loaded_hook = nullptr;

bool HasIoError(ValkeyModuleIO* rdb) { return ValkeyModule_IsIOError && ValkeyModule_IsIOError(rdb) != 0; }

void* DefragAllocCallback(void* ctx, void* ptr) {
  if (!ValkeyModule_DefragAlloc || !ptr) return nullptr;
  return ValkeyModule_DefragAlloc(static_cast<ValkeyModuleDefragCtx*>(ctx), ptr);
}

bool DefragShouldStopCallback(void* ctx) {
  if (!ValkeyModule_DefragShouldStop || !ctx) return false;
  return ValkeyModule_DefragShouldStop(static_cast<ValkeyModuleDefragCtx*>(ctx)) != 0;
}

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

void RdbSaveQueue(ValkeyModuleIO* rdb, void* value) {
  const auto* q = static_cast<const QueueEngine*>(value);
  std::string encoded;
  EncodeQueue(*q, &encoded);
  ValkeyModule_SaveStringBuffer(rdb, encoded.data(), encoded.size());
}

void* RdbLoadQueue(ValkeyModuleIO* rdb, int encver) {
  if (encver != kQueueRdbEncVer) return nullptr;
  size_t len = 0;
  char* buf = ValkeyModule_LoadStringBuffer(rdb, &len);
  if (!buf || HasIoError(rdb)) {
    if (buf) ValkeyModule_Free(buf);
    return nullptr;
  }

  void* raw = RMAlloc(sizeof(QueueEngine));
  if (!raw) {
    ValkeyModule_Free(buf);
    return nullptr;
  }
  auto* q = new (raw) QueueEngine();
  QErr err = DecodeQueue(std::string_view(buf, len), q);
  ValkeyModule_Free(buf);

  if (err != QErr::kOk) {
    q->~QueueEngine();
    RMFree(q);
    return nullptr;
  }

  if (g_on_queue_loaded_hook && ValkeyModule_GetKeyNameFromIO && ValkeyModule_GetDbIdFromIO &&
      ValkeyModule_StringPtrLen) {
    const ValkeyModuleString* kname = ValkeyModule_GetKeyNameFromIO(rdb);
    int db_id = ValkeyModule_GetDbIdFromIO(rdb);
    if (kname && db_id >= 0) {
      size_t klen = 0;
      const char* kptr = ValkeyModule_StringPtrLen(kname, &klen);
      if (kptr) {
        g_on_queue_loaded_hook(db_id, kptr, klen, q->NextWakeMs(), q->Counts().TotalTerminal());
      }
    }
  }

  GetQueueMetrics().rdb_loads.fetch_add(1, std::memory_order_relaxed);
  return q;
}

void AofRewriteQueue(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value) {
  const auto* q = static_cast<const QueueEngine*>(value);
  std::string encoded;
  EncodeQueue(*q, &encoded);
  auto chunks = SplitIntoChunks(encoded, kDefaultAofChunkSize);
  uint64_t total = chunks.size();
  for (uint64_t idx = 0; idx < total; ++idx) {
    ValkeyModule_EmitAOF(aof, "Q.LOADCHUNK", "sllb", key, static_cast<long long>(idx), static_cast<long long>(total),
                        chunks[static_cast<size_t>(idx)].data(), chunks[static_cast<size_t>(idx)].size());
  }
}

void FreeQueue(void* value) {
  if (!value) return;
  auto* q = static_cast<QueueEngine*>(value);
  q->~QueueEngine();
  RMFree(q);
}

size_t QueueMemUsage2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value, size_t /*sample_size*/) {
  if (!value) return 0;
  return static_cast<const QueueEngine*>(value)->MemoryUsage();
}

void DigestQueue(ValkeyModuleDigest* md, void* value) {
  if (!value) return;
  const auto* q = static_cast<const QueueEngine*>(value);
  uint8_t digest[16];
  ComputeCanonicalDigest(*q, digest);
  ValkeyModule_DigestAddStringBuffer(md, reinterpret_cast<const char*>(digest), sizeof(digest));
  ValkeyModule_DigestEndSequence(md);
}

void* CopyQueue2(ValkeyModuleKeyOptCtx* ctx, const void* value) {
  if (!value) return nullptr;
  QueueEngine* copy = static_cast<const QueueEngine*>(value)->Clone();
  if (copy && ctx && g_on_queue_loaded_hook && ValkeyModule_GetToKeyNameFromOptCtx &&
      ValkeyModule_GetToDbIdFromOptCtx && ValkeyModule_StringPtrLen) {
    const ValkeyModuleString* to_key = ValkeyModule_GetToKeyNameFromOptCtx(ctx);
    int to_db = ValkeyModule_GetToDbIdFromOptCtx(ctx);
    if (to_key && to_db >= 0) {
      size_t klen = 0;
      const char* kptr = ValkeyModule_StringPtrLen(to_key, &klen);
      if (kptr) {
        g_on_queue_loaded_hook(to_db, kptr, klen, copy->NextWakeMs(), copy->Counts().TotalTerminal());
      }
    }
  }
  return copy;
}

size_t FreeEffortQueue2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return 1;
  const auto* q = static_cast<const QueueEngine*>(value);
  return q->TotalJobs() + 1;
}

int DefragQueue(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* /*key*/, void** value) {
  if (!value || !*value || !ValkeyModule_DefragAlloc) return 0;
  auto* q = static_cast<QueueEngine*>(*value);

  uint64_t cursor = 0;
  const bool can_yield = (ctx && ValkeyModule_DefragShouldStop && ValkeyModule_DefragCursorGet &&
                          ValkeyModule_DefragCursorSet);
  if (can_yield) {
    unsigned long raw_cursor = 0;
    if (ValkeyModule_DefragCursorGet(ctx, &raw_cursor) == VALKEYMODULE_OK) {
      cursor = static_cast<uint64_t>(raw_cursor);
    }
  }

  if (cursor == 0) {
    if (void* np = ValkeyModule_DefragAlloc(ctx, q)) {
      q = static_cast<QueueEngine*>(np);
      *value = q;
    }
  }

  bool done = q->DefragStep(&DefragAllocCallback, can_yield ? &DefragShouldStopCallback : nullptr, ctx, &cursor);
  if (!done) {
    if (can_yield && ValkeyModule_DefragCursorSet(ctx, static_cast<unsigned long>(cursor)) == VALKEYMODULE_OK) {
      return 1;
    }
    q->DefragStep(&DefragAllocCallback, nullptr, ctx, &cursor);
  }
  return 0;
}

}  // namespace gemini_queue
