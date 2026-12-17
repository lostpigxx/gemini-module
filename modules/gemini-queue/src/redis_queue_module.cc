extern "C" {
#include "redismodule.h"
}

#include <cstring>
#include <string_view>

#include "gemini_version.h"
#include "q_commands.h"
#include "q_engine.h"
#include "q_timer.h"
#include "q_type.h"

using namespace gemini_queue;

namespace {

RedisModuleCtx* g_info_query_ctx = nullptr;

void OnFlushDbEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != REDISMODULE_SUBEVENT_FLUSHDB_START) return;
  auto* fi = static_cast<RedisModuleFlushInfo*>(data);
  int db = fi ? fi->dbnum : -1;
  ClearQueueChunkStaging(db);
  ClearTrackedQueues(db);
}

void OnSwapDbEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t /*subevent*/, void* data) {
  auto* si = static_cast<RedisModuleSwapDbInfo*>(data);
  if (si) {
    SwapQueueChunkStaging(si->dbnum_first, si->dbnum_second);
    SwapTrackedQueues(si->dbnum_first, si->dbnum_second);
  }
}

void OnQueueRdbLoaded(int db_id, const char* key_ptr, size_t key_len, int64_t next_wake_ms, uint32_t terminals) {
  TrackQueueKey(db_id, std::string_view(key_ptr, key_len), next_wake_ms, terminals);
}

int OnKeyspaceEvent(RedisModuleCtx* ctx, int /*type*/, const char* event, RedisModuleString* key) {
  if (!event || !key) return REDISMODULE_OK;
  size_t klen = 0;
  const char* kptr = RedisModule_StringPtrLen(key, &klen);
  if (!kptr) return REDISMODULE_OK;
  int db = RedisModule_GetSelectedDb(ctx);

  if (std::strcmp(event, "del") == 0 || std::strcmp(event, "unlink") == 0 || std::strcmp(event, "expired") == 0 ||
      std::strcmp(event, "evicted") == 0 || std::strcmp(event, "rename_from") == 0 ||
      std::strcmp(event, "move_from") == 0 || std::strcmp(event, "set") == 0) {
    UntrackQueueKey(db, std::string_view(kptr, klen));
  } else if (std::strcmp(event, "rename_to") == 0 || std::strcmp(event, "move_to") == 0 ||
             std::strcmp(event, "copy_to") == 0 || std::strcmp(event, "restore") == 0) {
    auto* rkey = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, key, REDISMODULE_READ));
    if (RedisModule_KeyType(rkey) == REDISMODULE_KEYTYPE_MODULE &&
        RedisModule_ModuleTypeGetType(rkey) == QueueModuleType) {
      auto* q = static_cast<const QueueEngine*>(RedisModule_ModuleTypeGetValue(rkey));
      if (q) {
        TrackQueueKey(db, std::string_view(kptr, klen), q->NextWakeMs(), q->Counts().TotalTerminal());
      }
    } else {
      UntrackQueueKey(db, std::string_view(kptr, klen));
    }
    RedisModule_CloseKey(rkey);
  }
  return REDISMODULE_OK;
}

}  // namespace

extern "C" int RedisModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** /*argv*/, int /*argc*/) {
  if (RedisModule_Init(ctx, "GeminiQueue", GEMINI_MODULE_VERSION_NUM, REDISMODULE_APIVER_1) == REDISMODULE_ERR) {
    return REDISMODULE_ERR;
  }

  RedisModule_SetModuleOptions(ctx, REDISMODULE_OPTIONS_HANDLE_IO_ERRORS | REDISMODULE_OPTION_NO_IMPLICIT_SIGNAL_MODIFIED);

  if (RedisModule_RegisterNumericConfig(
          ctx, "max-jobs-per-key", kDefaultMaxJobsPerKey, REDISMODULE_CONFIG_DEFAULT, 1, 10000000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetQueueConfig().max_jobs_per_key.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            GetQueueConfig().max_jobs_per_key.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "default-lease-ttl-ms", kDefaultLeaseTtlMs, REDISMODULE_CONFIG_DEFAULT, 100, 86400000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetQueueConfig().default_lease_ttl_ms.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            GetQueueConfig().default_lease_ttl_ms.store(static_cast<int64_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "completed-ttl-ms", kDefaultCompletedTtlMs, REDISMODULE_CONFIG_DEFAULT, 0, 604800000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetQueueConfig().completed_ttl_ms.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            GetQueueConfig().completed_ttl_ms.store(static_cast<int64_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "max-completed-per-key", kDefaultMaxCompletedPerKey, REDISMODULE_CONFIG_DEFAULT, 0, 1000000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetQueueConfig().max_completed_per_key.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            GetQueueConfig().max_completed_per_key.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "tick-interval-ms", kDefaultTickIntervalMs, REDISMODULE_CONFIG_DEFAULT, 10, 10000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetQueueConfig().tick_interval_ms.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            GetQueueConfig().tick_interval_ms.store(static_cast<int64_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "tick-batch-limit", kDefaultTickBatchLimit, REDISMODULE_CONFIG_DEFAULT, 1, 10000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetQueueConfig().tick_batch_limit.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            GetQueueConfig().tick_batch_limit.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_LoadConfigs(ctx) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  SetOnQueueLoadedHook(OnQueueRdbLoaded);

  RedisModuleTypeMethods tm = {};
  tm.version = REDISMODULE_TYPE_METHOD_VERSION;
  tm.rdb_load = RdbLoadQueue;
  tm.rdb_save = RdbSaveQueue;
  tm.aof_rewrite = AofRewriteQueue;
  tm.free = FreeQueue;
  tm.mem_usage2 = QueueMemUsage2;
  tm.digest = DigestQueue;
  tm.copy2 = CopyQueue2;
  tm.free_effort2 = FreeEffortQueue2;
  tm.defrag = DefragQueue;

  QueueModuleType = RedisModule_CreateDataType(ctx, kQueueTypeName, kQueueRdbEncVer, &tm);
  if (!QueueModuleType) {
    RedisModule_Log(ctx, "warning", "Failed to register Queue data type '%s'", kQueueTypeName);
    return REDISMODULE_ERR;
  }

  if (RegisterQueueCommands(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to register Queue commands");
    return REDISMODULE_ERR;
  }

  RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_FlushDB, OnFlushDbEvent);
  RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_SwapDB, OnSwapDbEvent);

  RedisModule_SubscribeToKeyspaceEvents(
      ctx, REDISMODULE_NOTIFY_GENERIC | REDISMODULE_NOTIFY_EXPIRED | REDISMODULE_NOTIFY_EVICTED |
               REDISMODULE_NOTIFY_STRING,
      OnKeyspaceEvent);

  StartQueueTimer(ctx);

  g_info_query_ctx = RedisModule_GetDetachedThreadSafeContext(ctx);
  RedisModule_RegisterInfoFunc(ctx, [](RedisModuleInfoCtx* ictx, int for_crash_report) {
    const auto& m = GetQueueMetrics();
    RedisModule_InfoAddSection(ictx, "info");
    RedisModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
    RedisModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
    RedisModule_InfoAddFieldCString(ictx, "type", kQueueTypeName);
    RedisModule_InfoAddFieldLongLong(ictx, "rdb_version", kQueueRdbEncVer);
    RedisModule_InfoAddFieldULongLong(ictx, "enqueued", m.enqueued.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "dedup_hits", m.dedup_hits.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "dequeued", m.dequeued.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "acked", m.acked.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "nacked", m.nacked.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "dead_lettered", m.dead_lettered.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "cancelled", m.cancelled.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "replayed", m.replayed.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "expired_leases", m.expired_leases.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "delayed_promoted", m.delayed_promoted.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "dag_unblocked", m.dag_unblocked.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "dag_cascaded_dead",
                                      m.dag_cascaded_dead.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "blocked_waiters_served",
                                      m.blocked_waiters_served.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "ticks_executed", m.ticks_executed.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "loadchunks_executed",
                                      m.loadchunks_executed.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "rdb_loads", m.rdb_loads.load(std::memory_order_relaxed));
    // Background persistence runs in a fork. Only the server's counters are visible in the parent.
    if (!for_crash_report && g_info_query_ctx && RedisModule_GetServerInfo && RedisModule_FreeServerInfo &&
        RedisModule_ServerInfoGetFieldUnsigned) {
      if (auto* info = RedisModule_GetServerInfo(g_info_query_ctx, "persistence")) {
        for (const char* name : {"rdb_saves", "aof_rewrites"}) {
          int err = 0;
          auto value = RedisModule_ServerInfoGetFieldUnsigned(info, name, &err);
          if (err == REDISMODULE_OK) RedisModule_InfoAddFieldULongLong(ictx, name, value);
        }
        RedisModule_FreeServerInfo(g_info_query_ctx, info);
      }
    }
  });

  RedisModule_Log(ctx, "notice",
                  "GeminiQueue v%s loaded (type=%s, RDB=v%d, Native Delayed / Priority / DAG Task Queue)",
                  GEMINI_MODULE_VERSION_STRING, kQueueTypeName, kQueueRdbEncVer);
  return REDISMODULE_OK;
}

extern "C" int ValkeyModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return RedisModule_OnLoad(ctx, argv, argc);
}

extern "C" int RedisModule_OnUnload(RedisModuleCtx*) {
  if (g_info_query_ctx) RedisModule_FreeThreadSafeContext(g_info_query_ctx);
  g_info_query_ctx = nullptr;
  return REDISMODULE_OK;
}

extern "C" int ValkeyModule_OnUnload(RedisModuleCtx* ctx) { return RedisModule_OnUnload(ctx); }
