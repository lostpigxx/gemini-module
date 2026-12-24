extern "C" {
#include "valkeymodule.h"
}

#include <cstring>
#include <string_view>

#include "gemini_export.h"
#include "gemini_version.h"
#include "q_commands.h"
#include "q_engine.h"
#include "q_timer.h"
#include "q_type.h"

using namespace gemini_queue;

namespace {

ValkeyModuleCtx* g_info_query_ctx = nullptr;

void OnFlushDbEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != VALKEYMODULE_SUBEVENT_FLUSHDB_START) return;
  auto* fi = static_cast<ValkeyModuleFlushInfo*>(data);
  int db = fi ? fi->dbnum : -1;
  gemini::HandleChunkStagingFlushDb(GetQueueChunkStaging(), subevent, data);
  ClearTrackedQueues(db);
}

void OnSwapDbEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t /*subevent*/, void* data) {
  auto* si = static_cast<ValkeyModuleSwapDbInfo*>(data);
  if (si) {
    gemini::HandleChunkStagingSwapDb(GetQueueChunkStaging(), data);
    SwapTrackedQueues(si->dbnum_first, si->dbnum_second);
  }
}

void OnLoadingEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* /*data*/) {
  gemini::HandleChunkStagingLoading(GetQueueChunkStaging(), subevent);
}

void OnAtomicSlotMigrationEvent(ValkeyModuleCtx* ctx, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* data) {
  const auto* info = static_cast<const ValkeyModuleAtomicSlotMigrationInfo*>(data);
  const ValkeyModuleSlotRange* ranges = (info && info->version == 1) ? info->slot_ranges : nullptr;
  const uint32_t count = (info && info->version == 1) ? info->num_slot_ranges : 0;
  if (subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_STARTED) {
    MarkQueueSlotsImporting(ranges, count);
  } else if (subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_ABORTED ||
             subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_COMPLETED) {
    const bool completed = (subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_COMPLETED);
    UnmarkQueueSlotsImporting(ctx, ranges, count, completed);
    gemini::HandleChunkStagingSlotMigration(GetQueueChunkStaging(), subevent, data);
    if (completed) {
      StartQueueTimer(ctx);
    }
  }
}

void OnQueueRdbLoaded(int db_id, const char* key_ptr, size_t key_len, int64_t next_wake_ms, uint32_t terminals) {
  TrackQueueKey(db_id, std::string_view(key_ptr, key_len), next_wake_ms, terminals);
}

int OnKeyspaceEvent(ValkeyModuleCtx* ctx, int /*type*/, const char* event, ValkeyModuleString* key) {
  if (!event || !key) return VALKEYMODULE_OK;
  size_t klen = 0;
  const char* kptr = ValkeyModule_StringPtrLen(key, &klen);
  if (!kptr) return VALKEYMODULE_OK;
  int db = ValkeyModule_GetSelectedDb(ctx);

  if (std::strcmp(event, "del") == 0 || std::strcmp(event, "unlink") == 0 || std::strcmp(event, "expired") == 0 ||
      std::strcmp(event, "evicted") == 0 || std::strcmp(event, "rename_from") == 0 ||
      std::strcmp(event, "move_from") == 0 || std::strcmp(event, "set") == 0) {
    UntrackQueueKey(db, std::string_view(kptr, klen));
  } else if (std::strcmp(event, "rename_to") == 0 || std::strcmp(event, "move_to") == 0 ||
             std::strcmp(event, "copy_to") == 0 || std::strcmp(event, "restore") == 0) {
    auto* rkey = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, key, VALKEYMODULE_READ));
    if (ValkeyModule_KeyType(rkey) == VALKEYMODULE_KEYTYPE_MODULE &&
        ValkeyModule_ModuleTypeGetType(rkey) == QueueModuleType) {
      auto* q = static_cast<const QueueEngine*>(ValkeyModule_ModuleTypeGetValue(rkey));
      if (q) {
        TrackQueueKey(db, std::string_view(kptr, klen), q->NextWakeMs(), q->Counts().TotalTerminal());
      }
    } else {
      UntrackQueueKey(db, std::string_view(kptr, klen));
    }
    ValkeyModule_CloseKey(rkey);
  }
  return VALKEYMODULE_OK;
}

}  // namespace

extern "C" GEMINI_MODULE_EXPORT int ValkeyModule_OnLoad(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  if (ValkeyModule_Init(ctx, "GeminiQueue", GEMINI_MODULE_VERSION_NUM, VALKEYMODULE_APIVER_1) == VALKEYMODULE_ERR) {
    return VALKEYMODULE_ERR;
  }

  ValkeyModule_SetModuleOptions(ctx, VALKEYMODULE_OPTIONS_HANDLE_IO_ERRORS |
                                         VALKEYMODULE_OPTION_NO_IMPLICIT_SIGNAL_MODIFIED |
                                         VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION);

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "max-jobs-per-key", kDefaultMaxJobsPerKey, VALKEYMODULE_CONFIG_DEFAULT, 1, 10000000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetQueueConfig().max_jobs_per_key.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetQueueConfig().max_jobs_per_key.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "default-lease-ttl-ms", kDefaultLeaseTtlMs, VALKEYMODULE_CONFIG_DEFAULT, 100, 86400000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetQueueConfig().default_lease_ttl_ms.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetQueueConfig().default_lease_ttl_ms.store(static_cast<int64_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "completed-ttl-ms", kDefaultCompletedTtlMs, VALKEYMODULE_CONFIG_DEFAULT, 0, 604800000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetQueueConfig().completed_ttl_ms.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetQueueConfig().completed_ttl_ms.store(static_cast<int64_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "max-completed-per-key", kDefaultMaxCompletedPerKey, VALKEYMODULE_CONFIG_DEFAULT, 0, 1000000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetQueueConfig().max_completed_per_key.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetQueueConfig().max_completed_per_key.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "tick-interval-ms", kDefaultTickIntervalMs, VALKEYMODULE_CONFIG_DEFAULT, 10, 10000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetQueueConfig().tick_interval_ms.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetQueueConfig().tick_interval_ms.store(static_cast<int64_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "tick-batch-limit", kDefaultTickBatchLimit, VALKEYMODULE_CONFIG_DEFAULT, 1, 10000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetQueueConfig().tick_batch_limit.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetQueueConfig().tick_batch_limit.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_LoadConfigs(ctx) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  SetOnQueueLoadedHook(OnQueueRdbLoaded);

  ValkeyModuleTypeMethods tm = {};
  tm.version = VALKEYMODULE_TYPE_METHOD_VERSION;
  tm.rdb_load = RdbLoadQueue;
  tm.rdb_save = RdbSaveQueue;
  tm.aof_rewrite = AofRewriteQueue;
  tm.free = FreeQueue;
  tm.mem_usage2 = QueueMemUsage2;
  tm.digest = DigestQueue;
  tm.copy2 = CopyQueue2;
  tm.free_effort2 = FreeEffortQueue2;
  tm.defrag = DefragQueue;

  QueueModuleType = ValkeyModule_CreateDataType(ctx, kQueueTypeName, kQueueRdbEncVer, &tm);
  if (!QueueModuleType) {
    ValkeyModule_Log(ctx, "warning", "Failed to register Queue data type '%s'", kQueueTypeName);
    return VALKEYMODULE_ERR;
  }

  if (RegisterQueueCommands(ctx) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "Failed to register Queue commands");
    return VALKEYMODULE_ERR;
  }

  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_FlushDB, OnFlushDbEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_SwapDB, OnSwapDbEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_Loading, OnLoadingEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_AtomicSlotMigration, OnAtomicSlotMigrationEvent);

  ValkeyModule_SubscribeToKeyspaceEvents(
      ctx, VALKEYMODULE_NOTIFY_GENERIC | VALKEYMODULE_NOTIFY_EXPIRED | VALKEYMODULE_NOTIFY_EVICTED |
               VALKEYMODULE_NOTIFY_STRING,
      OnKeyspaceEvent);

  StartQueueTimer(ctx);

  g_info_query_ctx = ValkeyModule_GetDetachedThreadSafeContext(ctx);
  ValkeyModule_RegisterInfoFunc(ctx, [](ValkeyModuleInfoCtx* ictx, int for_crash_report) {
    const auto& m = GetQueueMetrics();
    ValkeyModule_InfoAddSection(ictx, "info");
    ValkeyModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
    ValkeyModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
    ValkeyModule_InfoAddFieldCString(ictx, "type", kQueueTypeName);
    ValkeyModule_InfoAddFieldLongLong(ictx, "rdb_version", kQueueRdbEncVer);
    ValkeyModule_InfoAddFieldULongLong(ictx, "enqueued", m.enqueued.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "dedup_hits", m.dedup_hits.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "dequeued", m.dequeued.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "acked", m.acked.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "nacked", m.nacked.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "dead_lettered", m.dead_lettered.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "cancelled", m.cancelled.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "replayed", m.replayed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "expired_leases", m.expired_leases.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "delayed_promoted", m.delayed_promoted.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "dag_unblocked", m.dag_unblocked.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "dag_cascaded_dead",
                                      m.dag_cascaded_dead.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "blocked_waiters_served",
                                      m.blocked_waiters_served.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "ticks_executed", m.ticks_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "loadchunks_executed",
                                      m.loadchunks_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "rdb_loads", m.rdb_loads.load(std::memory_order_relaxed));
    // Background persistence runs in a fork. Only the server's counters are visible in the parent.
    if (!for_crash_report && g_info_query_ctx) {
      if (auto* info = ValkeyModule_GetServerInfo(g_info_query_ctx, "persistence")) {
        for (const char* name : {"rdb_saves", "aof_rewrites"}) {
          int err = 0;
          auto value = ValkeyModule_ServerInfoGetFieldUnsigned(info, name, &err);
          if (err == VALKEYMODULE_OK) ValkeyModule_InfoAddFieldULongLong(ictx, name, value);
        }
        ValkeyModule_FreeServerInfo(g_info_query_ctx, info);
      }
    }
  });

  ValkeyModule_Log(ctx, "notice",
                  "GeminiQueue v%s loaded (type=%s, RDB=v%d, Native Delayed / Priority / DAG Task Queue)",
                  GEMINI_MODULE_VERSION_STRING, kQueueTypeName, kQueueRdbEncVer);
  return VALKEYMODULE_OK;
}

extern "C" GEMINI_MODULE_EXPORT int ValkeyModule_OnUnload(ValkeyModuleCtx*) {
  if (g_info_query_ctx) ValkeyModule_FreeThreadSafeContext(g_info_query_ctx);
  g_info_query_ctx = nullptr;
  return VALKEYMODULE_OK;
}
