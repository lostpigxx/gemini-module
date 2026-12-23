extern "C" {
#include "valkeymodule.h"
}

#include "gemini_version.h"
#include "rl_commands.h"
#include "rl_type.h"

using namespace gemini_ratelimit;

namespace {

void OnClientChange(ValkeyModuleCtx*, ValkeyModuleEvent, uint64_t subevent, void* data) {
  if (subevent == VALKEYMODULE_SUBEVENT_CLIENT_CHANGE_DISCONNECTED && data) {
    DiscardRateLimitChunks(static_cast<ValkeyModuleClientInfo*>(data)->id);
  }
}

void OnFlushDbEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != VALKEYMODULE_SUBEVENT_FLUSHDB_START) return;
  auto* fi = static_cast<ValkeyModuleFlushInfo*>(data);
  ClearRateLimitChunkStaging(fi ? fi->dbnum : -1);
}

void OnSwapDbEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t /*subevent*/, void* data) {
  auto* si = static_cast<ValkeyModuleSwapDbInfo*>(data);
  if (si) {
    SwapRateLimitChunkStaging(si->dbnum_first, si->dbnum_second);
  }
}

void OnAtomicSlotMigrationEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_ABORTED &&
      subevent != VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_COMPLETED) {
    return;
  }
  const auto* info = static_cast<const ValkeyModuleAtomicSlotMigrationInfo*>(data);
  if (info && info->version == 1 && info->slot_ranges && info->num_slot_ranges > 0) {
    ClearRateLimitChunkStagingForSlotRanges(info->slot_ranges, info->num_slot_ranges);
  } else {
    ClearRateLimitChunkStagingForSlotRanges(nullptr, 0);
  }
}

}  // namespace

extern "C" int ValkeyModule_OnLoad(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  if (ValkeyModule_Init(ctx, "GeminiRateLimit", GEMINI_MODULE_VERSION_NUM, VALKEYMODULE_APIVER_1) == VALKEYMODULE_ERR) {
    return VALKEYMODULE_ERR;
  }

  ValkeyModule_SetModuleOptions(ctx, VALKEYMODULE_OPTIONS_HANDLE_IO_ERRORS |
                                         VALKEYMODULE_OPTION_NO_IMPLICIT_SIGNAL_MODIFIED |
                                         VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION);

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "max-rules-per-key", kDefaultMaxRulesPerKey, VALKEYMODULE_CONFIG_DEFAULT, 1, kMaxRulesPerKey,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetRateLimitConfig().max_rules_per_key.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetRateLimitConfig().max_rules_per_key.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "max-leases-per-key", kDefaultMaxLeasesPerKey, VALKEYMODULE_CONFIG_DEFAULT, 1, kMaxLeasesPerKey,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetRateLimitConfig().max_leases_per_key.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetRateLimitConfig().max_leases_per_key.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "default-lease-ttl-ms", kDefaultLeaseTtlMs, VALKEYMODULE_CONFIG_DEFAULT, 100, 86400000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetRateLimitConfig().default_lease_ttl_ms.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetRateLimitConfig().default_lease_ttl_ms.store(static_cast<int64_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_LoadConfigs(ctx) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  ValkeyModuleTypeMethods tm = {};
  tm.version = VALKEYMODULE_TYPE_METHOD_VERSION;
  tm.rdb_load = RdbLoadRateLimit;
  tm.rdb_save = RdbSaveRateLimit;
  tm.aof_rewrite = AofRewriteRateLimit;
  tm.free = FreeRateLimit;
  tm.mem_usage2 = RateLimitMemUsage2;
  tm.digest = DigestRateLimit;
  tm.copy2 = CopyRateLimit2;
  tm.free_effort2 = FreeEffortRateLimit2;
  tm.defrag = DefragRateLimit;

  RateLimitModuleType = ValkeyModule_CreateDataType(ctx, kRateLimitTypeName, kRateLimitRdbEncVer, &tm);
  if (!RateLimitModuleType) {
    ValkeyModule_Log(ctx, "warning", "Failed to register RateLimit data type '%s'", kRateLimitTypeName);
    return VALKEYMODULE_ERR;
  }

  if (RegisterRateLimitCommands(ctx) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "Failed to register RateLimit commands");
    return VALKEYMODULE_ERR;
  }

  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_ClientChange, OnClientChange);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_FlushDB, OnFlushDbEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_SwapDB, OnSwapDbEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_AtomicSlotMigration, OnAtomicSlotMigrationEvent);

  ValkeyModule_RegisterInfoFunc(ctx, [](ValkeyModuleInfoCtx* ictx, int /*for_crash_report*/) {
    const auto& m = GetRateLimitMetrics();
    ValkeyModule_InfoAddSection(ictx, "info");
    ValkeyModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
    ValkeyModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
    ValkeyModule_InfoAddFieldCString(ictx, "type", kRateLimitTypeName);
    ValkeyModule_InfoAddFieldLongLong(ictx, "rdb_version", kRateLimitRdbEncVer);
    ValkeyModule_InfoAddFieldULongLong(ictx, "acquires", m.acquires.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "allowed", m.allowed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "rejected", m.rejected.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "throttles", m.throttles.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "settles", m.settles.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "releases", m.releases.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "renews", m.renews.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "expired_leases", m.expired_leases.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "loadchunks_executed",
                                      m.loadchunks_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "rdb_loads", m.rdb_loads.load(std::memory_order_relaxed));
  });

  ValkeyModule_Log(ctx, "notice",
                  "GeminiRateLimit v%s loaded (type=%s, RDB=v%d, Composite AI Gateway Rate Limiter & Quota Engine)",
                  GEMINI_MODULE_VERSION_STRING, kRateLimitTypeName, kRateLimitRdbEncVer);
  return VALKEYMODULE_OK;
}
