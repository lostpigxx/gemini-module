extern "C" {
#include "redismodule.h"
}

#include "gemini_version.h"
#include "rl_commands.h"
#include "rl_type.h"

using namespace gemini_ratelimit;

namespace {

void OnClientChange(RedisModuleCtx*, RedisModuleEvent, uint64_t subevent, void* data) {
  if (subevent == REDISMODULE_SUBEVENT_CLIENT_CHANGE_DISCONNECTED && data) {
    DiscardRateLimitChunks(static_cast<RedisModuleClientInfo*>(data)->id);
  }
}

void OnFlushDbEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != REDISMODULE_SUBEVENT_FLUSHDB_START) return;
  auto* fi = static_cast<RedisModuleFlushInfo*>(data);
  ClearRateLimitChunkStaging(fi ? fi->dbnum : -1);
}

void OnSwapDbEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t /*subevent*/, void* data) {
  auto* si = static_cast<RedisModuleSwapDbInfo*>(data);
  if (si) {
    SwapRateLimitChunkStaging(si->dbnum_first, si->dbnum_second);
  }
}

}  // namespace

extern "C" int RedisModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** /*argv*/, int /*argc*/) {
  if (RedisModule_Init(ctx, "GeminiRateLimit", GEMINI_MODULE_VERSION_NUM, REDISMODULE_APIVER_1) == REDISMODULE_ERR) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_SetModuleOptions) {
    RedisModule_SetModuleOptions(ctx, REDISMODULE_OPTIONS_HANDLE_IO_ERRORS);
  }

  if (RedisModule_RegisterNumericConfig && RedisModule_LoadConfigs) {
    if (RedisModule_RegisterNumericConfig(
            ctx, "max-rules-per-key", kDefaultMaxRulesPerKey, REDISMODULE_CONFIG_DEFAULT, 1, kMaxRulesPerKey,
            [](const char*, void*) -> long long {
              return static_cast<long long>(GetRateLimitConfig().max_rules_per_key.load(std::memory_order_relaxed));
            },
            [](const char*, long long val, void*, RedisModuleString**) -> int {
              GetRateLimitConfig().max_rules_per_key.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
              return REDISMODULE_OK;
            },
            nullptr, nullptr) != REDISMODULE_OK) {
      return REDISMODULE_ERR;
    }

    if (RedisModule_RegisterNumericConfig(
            ctx, "max-leases-per-key", kDefaultMaxLeasesPerKey, REDISMODULE_CONFIG_DEFAULT, 1, kMaxLeasesPerKey,
            [](const char*, void*) -> long long {
              return static_cast<long long>(GetRateLimitConfig().max_leases_per_key.load(std::memory_order_relaxed));
            },
            [](const char*, long long val, void*, RedisModuleString**) -> int {
              GetRateLimitConfig().max_leases_per_key.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
              return REDISMODULE_OK;
            },
            nullptr, nullptr) != REDISMODULE_OK) {
      return REDISMODULE_ERR;
    }

    if (RedisModule_RegisterNumericConfig(
            ctx, "default-lease-ttl-ms", kDefaultLeaseTtlMs, REDISMODULE_CONFIG_DEFAULT, 100, 86400000,
            [](const char*, void*) -> long long {
              return static_cast<long long>(GetRateLimitConfig().default_lease_ttl_ms.load(std::memory_order_relaxed));
            },
            [](const char*, long long val, void*, RedisModuleString**) -> int {
              GetRateLimitConfig().default_lease_ttl_ms.store(static_cast<int64_t>(val), std::memory_order_relaxed);
              return REDISMODULE_OK;
            },
            nullptr, nullptr) != REDISMODULE_OK) {
      return REDISMODULE_ERR;
    }

    if (RedisModule_LoadConfigs(ctx) != REDISMODULE_OK) {
      return REDISMODULE_ERR;
    }
  }

  RedisModuleTypeMethods tm = {};
  tm.version = REDISMODULE_TYPE_METHOD_VERSION;
  tm.rdb_load = RdbLoadRateLimit;
  tm.rdb_save = RdbSaveRateLimit;
  tm.aof_rewrite = AofRewriteRateLimit;
  tm.free = FreeRateLimit;
  tm.mem_usage2 = RateLimitMemUsage2;
  tm.digest = DigestRateLimit;
  tm.copy2 = CopyRateLimit2;
  tm.free_effort2 = FreeEffortRateLimit2;
  tm.defrag = DefragRateLimit;

  RateLimitModuleType = RedisModule_CreateDataType(ctx, kRateLimitTypeName, kRateLimitRdbEncVer, &tm);
  if (!RateLimitModuleType) {
    RedisModule_Log(ctx, "warning", "Failed to register RateLimit data type '%s'", kRateLimitTypeName);
    return REDISMODULE_ERR;
  }

  if (RegisterRateLimitCommands(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to register RateLimit commands");
    return REDISMODULE_ERR;
  }

  if (RedisModule_SubscribeToServerEvent) {
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_ClientChange, OnClientChange);
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_FlushDB, OnFlushDbEvent);
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_SwapDB, OnSwapDbEvent);
  }

  if (RedisModule_RegisterInfoFunc) {
    RedisModule_RegisterInfoFunc(ctx, [](RedisModuleInfoCtx* ictx, int /*for_crash_report*/) {
      const auto& m = GetRateLimitMetrics();
      RedisModule_InfoAddSection(ictx, "info");
      RedisModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
      RedisModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
      RedisModule_InfoAddFieldCString(ictx, "type", kRateLimitTypeName);
      RedisModule_InfoAddFieldLongLong(ictx, "rdb_version", kRateLimitRdbEncVer);
      RedisModule_InfoAddFieldULongLong(ictx, "acquires", m.acquires.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "allowed", m.allowed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "rejected", m.rejected.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "throttles", m.throttles.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "settles", m.settles.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "releases", m.releases.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "renews", m.renews.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "expired_leases", m.expired_leases.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "loadchunks_executed",
                                        m.loadchunks_executed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "rdb_loads", m.rdb_loads.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "rdb_saves", m.rdb_saves.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "aof_rewrites", m.aof_rewrites.load(std::memory_order_relaxed));
    });
  }

  RedisModule_Log(ctx, "notice",
                  "GeminiRateLimit v%s loaded (type=%s, RDB=v%d, Composite AI Gateway Rate Limiter & Quota Engine)",
                  GEMINI_MODULE_VERSION_STRING, kRateLimitTypeName, kRateLimitRdbEncVer);
  return REDISMODULE_OK;
}

extern "C" int ValkeyModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return RedisModule_OnLoad(ctx, argv, argc);
}
