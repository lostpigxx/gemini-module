extern "C" {
#include "redismodule.h"
}

#include <atomic>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "crdt_commands.h"
#include "crdt_type.h"
#include "crdt_types.h"
#include "gemini_version.h"

using namespace gemini_crdt;

namespace {

RedisModuleString* g_site_id_handle = nullptr;
std::string g_site_id_text;

RedisModuleString* GetSiteId(const char* /*name*/, void* /*privdata*/) {
  const std::string& cur = GetCrdtConfig().site_id;
  if (!g_site_id_handle || g_site_id_text != cur) {
    if (g_site_id_handle) RedisModule_FreeString(nullptr, g_site_id_handle);
    g_site_id_text = cur;
    g_site_id_handle = RedisModule_CreateString(nullptr, cur.data(), cur.size());
  }
  return g_site_id_handle;
}

int SetSiteId(const char* /*name*/, RedisModuleString* val, void* /*privdata*/, RedisModuleString** err) {
  size_t len = 0;
  const char* p = RedisModule_StringPtrLen(val, &len);
  std::string_view s(p, len);
  if (!s.empty() && !IsValidSiteName(s)) {
    static const char kMsg[] = "site-id must be 1-64 characters from [A-Za-z0-9._:-]";
    *err = RedisModule_CreateString(nullptr, kMsg, sizeof(kMsg) - 1);
    return REDISMODULE_ERR;
  }
  GetCrdtConfig().site_id.assign(p, len);
  return REDISMODULE_OK;
}

void OnFlushDbEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != REDISMODULE_SUBEVENT_FLUSHDB_START) return;
  auto* fi = static_cast<RedisModuleFlushInfo*>(data);
  ClearCrdtChunkStaging(fi ? fi->dbnum : -1);
}

void OnSwapDbEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t /*subevent*/, void* data) {
  auto* si = static_cast<RedisModuleSwapDbInfo*>(data);
  if (si) SwapCrdtChunkStaging(si->dbnum_first, si->dbnum_second);
}

void OnLoadingEvent(RedisModuleCtx* ctx, RedisModuleEvent /*eid*/, uint64_t subevent, void* /*data*/) {
  if (subevent == REDISMODULE_SUBEVENT_LOADING_ENDED || subevent == REDISMODULE_SUBEVENT_LOADING_FAILED) {
    size_t pending = CrdtChunkStagingKeys();
    if (pending > 0) {
      GetCrdtMetrics().loadchunk_incomplete_keys.fetch_add(pending, std::memory_order_relaxed);
      RedisModule_Log(ctx, "warning", "GeminiCRDT: %zu key(s) had incomplete CRDT.LOADCHUNK sequences at load end",
                      pending);
    }
  }
  // Staging belongs to exactly one loading process: start, end and failure all discard it.
  ClearCrdtChunkStaging(-1);
}

void OnRoleChangedEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t /*subevent*/, void* /*data*/) {
  // Entering or leaving the primary role starts a new epoch: every writer of the old epoch is retired.
  GetCrdtProcessState().epoch++;
}

// Valkey 9 atomic slot migration option & server event (valkeymodule.h).
constexpr int kValkeyOptionHandleAtomicSlotMigration = 1 << 5;
constexpr uint64_t kValkeyEventAtomicSlotMigrationId = 19;
constexpr uint64_t kValkeySubeventAsmImportAborted = 2;
constexpr uint64_t kValkeySubeventAsmImportCompleted = 4;

struct ValkeySlotRangeCompat {
  int start;
  int end;
};

struct ValkeyAtomicSlotMigrationInfoV1 {
  uint64_t version;
  char job_name[REDISMODULE_NODE_ID_LEN + 1];
  ValkeySlotRangeCompat* slot_ranges;
  uint32_t num_slot_ranges;
};

void OnAtomicSlotMigrationEvent(RedisModuleCtx* ctx, RedisModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != kValkeySubeventAsmImportAborted && subevent != kValkeySubeventAsmImportCompleted) return;
  const auto* info = static_cast<const ValkeyAtomicSlotMigrationInfoV1*>(data);
  size_t pending = 0;
  if (info && info->version == 1 && info->slot_ranges && info->num_slot_ranges > 0) {
    std::vector<std::pair<int, int>> ranges;
    ranges.reserve(info->num_slot_ranges);
    for (uint32_t i = 0; i < info->num_slot_ranges; ++i) {
      ranges.emplace_back(info->slot_ranges[i].start, info->slot_ranges[i].end);
    }
    pending = ClearCrdtChunkStagingForSlotRanges(ranges.data(), ranges.size());
  } else {
    pending = ClearCrdtChunkStagingForSlotRanges(nullptr, 0);
  }
  if (pending > 0) {
    GetCrdtMetrics().loadchunk_incomplete_keys.fetch_add(pending, std::memory_order_relaxed);
    RedisModule_Log(ctx, "warning", "GeminiCRDT: %zu key(s) had incomplete CRDT.LOADCHUNK sequences at slot import end",
                    pending);
  }
}

void InfoFunc(RedisModuleInfoCtx* ictx, int /*for_crash_report*/) {
  const auto& m = GetCrdtMetrics();
  const auto& ps = GetCrdtProcessState();
  RedisModule_InfoAddSection(ictx, "info");
  RedisModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
  RedisModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
  RedisModule_InfoAddFieldCString(ictx, "type", kCrdtTypeName);
  RedisModule_InfoAddFieldLongLong(ictx, "rdb_version", kCrdtRdbEncVer);
  RedisModule_InfoAddFieldCString(ictx, "site_id", GetCrdtConfig().site_id.c_str());
  RedisModule_InfoAddFieldULongLong(ictx, "hlc", ps.clock.Current());
  RedisModule_InfoAddFieldULongLong(ictx, "hlc_physical_ms", HybridClock::PhysicalMs(ps.clock.Current()));
  RedisModule_InfoAddFieldULongLong(ictx, "epoch", ps.epoch);
  auto add = [&](const char* name, const std::atomic<uint64_t>& v) {
    RedisModule_InfoAddFieldULongLong(ictx, name, v.load(std::memory_order_relaxed));
  };
  add("writers_created", m.writers_created);
  add("local_events", m.local_events);
  add("merges", m.merges);
  add("merges_changed", m.merges_changed);
  add("stale_base_rejections", m.stale_base_rejections);
  add("invalid_delta_rejections", m.invalid_delta_rejections);
  add("key_binding_rejections", m.key_binding_rejections);
  add("writer_limit_rejections", m.writer_limit_rejections);
  add("deltas_served", m.deltas_served);
  add("full_deltas_served", m.full_deltas_served);
  add("tombstones_collected", m.tombstones_collected);
  add("tombstone_cap_compactions", m.tombstone_cap_compactions);
  add("writers_reclaimed", m.writers_reclaimed);
  add("writer_compactions", m.writer_compactions);
  add("clock_drift_clamps", m.clock_drift_clamps);
  add("dot_conflicts", m.dot_conflicts);
  add("loadchunks_executed", m.loadchunks_executed);
  add("loadchunk_incomplete_keys", m.loadchunk_incomplete_keys);
  add("rdb_loads", m.rdb_loads);
  add("rdb_saves", m.rdb_saves);
  add("aof_rewrites", m.aof_rewrites);
  const auto rstats = ps.GetRecoveryStats();
  RedisModule_InfoAddFieldULongLong(ictx, "pending_recovery_entries", rstats.pending_recovery_entries);
  RedisModule_InfoAddFieldULongLong(ictx, "pending_recovery_bytes", rstats.pending_recovery_bytes);
  RedisModule_InfoAddFieldULongLong(ictx, "single_site_remembered_entries", rstats.single_site_entries);
  RedisModule_InfoAddFieldULongLong(ictx, "legacy_evicted_write_gen", rstats.legacy_evicted_write_gen);
}

int RegisterConfigs(RedisModuleCtx* ctx) {
  if (!RedisModule_RegisterStringConfig || !RedisModule_RegisterNumericConfig || !RedisModule_RegisterBoolConfig ||
      !RedisModule_LoadConfigs) {
    return REDISMODULE_OK;
  }
  if (RedisModule_RegisterStringConfig(ctx, "site-id", "", REDISMODULE_CONFIG_IMMUTABLE, GetSiteId, SetSiteId,
                                       nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RedisModule_RegisterNumericConfig(
          ctx, "max-clock-drift-ms", kDefaultMaxClockDriftMs, REDISMODULE_CONFIG_DEFAULT, 0, 86400000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetCrdtConfig().max_clock_drift_ms.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            GetCrdtConfig().max_clock_drift_ms.store(static_cast<uint64_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RedisModule_RegisterBoolConfig(
          ctx, "auto-gc", 1, REDISMODULE_CONFIG_DEFAULT,
          [](const char*, void*) -> int { return GetCrdtConfig().auto_gc.load(std::memory_order_relaxed) ? 1 : 0; },
          [](const char*, int val, void*, RedisModuleString**) -> int {
            GetCrdtConfig().auto_gc.store(val != 0, std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RedisModule_RegisterNumericConfig(
          ctx, "max-tombstones", kDefaultMaxTombstones, REDISMODULE_CONFIG_DEFAULT, 0, kMaxTombstonesConfigLimit,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetCrdtConfig().max_tombstones.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            GetCrdtConfig().max_tombstones.store(static_cast<uint64_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RedisModule_RegisterNumericConfig(
          ctx, "writer-compact-threshold", kDefaultWriterCompactThreshold, REDISMODULE_CONFIG_DEFAULT, 0,
          kMaxWriterCompactThreshold,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetCrdtConfig().writer_compact_threshold.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            GetCrdtConfig().writer_compact_threshold.store(static_cast<uint64_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  return RedisModule_LoadConfigs(ctx);
}

int InitCrdtModule(RedisModuleCtx* ctx, bool is_valkey) {
  if (RedisModule_Init(ctx, "GeminiCRDT", GEMINI_MODULE_VERSION_NUM, REDISMODULE_APIVER_1) == REDISMODULE_ERR) {
    return REDISMODULE_ERR;
  }
  if (RedisModule_SetModuleOptions) {
    int opts = REDISMODULE_OPTIONS_HANDLE_IO_ERRORS | REDISMODULE_OPTION_NO_IMPLICIT_SIGNAL_MODIFIED;
    if (is_valkey) opts |= kValkeyOptionHandleAtomicSlotMigration;
    RedisModule_SetModuleOptions(ctx, opts);
  }
  if (RegisterConfigs(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "GeminiCRDT: invalid module configuration");
    return REDISMODULE_ERR;
  }

  RedisModuleTypeMethods tm = {};
  tm.version = REDISMODULE_TYPE_METHOD_VERSION;
  tm.rdb_load = RdbLoadCrdt;
  tm.rdb_save = RdbSaveCrdt;
  tm.aux_load = AuxLoadCrdt;
  tm.aux_save2 = AuxSaveCrdt2;
  tm.aux_save_triggers = REDISMODULE_AUX_AFTER_RDB;
  tm.aof_rewrite = AofRewriteCrdt;
  tm.free = FreeCrdt;
  tm.mem_usage2 = CrdtMemUsage2;
  tm.digest = DigestCrdt;
  tm.copy2 = CopyCrdt2;
  tm.unlink2 = UnlinkCrdt2;
  tm.free_effort2 = FreeEffortCrdt2;
  tm.defrag = DefragCrdt;

  CrdtModuleType = RedisModule_CreateDataType(ctx, kCrdtTypeName, kCrdtRdbEncVer, &tm);
  if (!CrdtModuleType) {
    RedisModule_Log(ctx, "warning", "GeminiCRDT: failed to register data type '%s'", kCrdtTypeName);
    return REDISMODULE_ERR;
  }
  if (RegisterCrdtCommands(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "GeminiCRDT: failed to register commands");
    return REDISMODULE_ERR;
  }
  if (RedisModule_SubscribeToServerEvent) {
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_FlushDB, OnFlushDbEvent);
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_SwapDB, OnSwapDbEvent);
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_Loading, OnLoadingEvent);
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_ReplicationRoleChanged, OnRoleChangedEvent);
    if (is_valkey) {
      RedisModuleEvent asm_ev = {kValkeyEventAtomicSlotMigrationId, 1};
      RedisModule_SubscribeToServerEvent(ctx, asm_ev, OnAtomicSlotMigrationEvent);
    }
  }
  if (RedisModule_RegisterInfoFunc) RedisModule_RegisterInfoFunc(ctx, InfoFunc);

  // A new process starts a new primary epoch.
  GetCrdtProcessState().epoch++;

  RedisModule_Log(ctx, "notice", "GeminiCRDT v%s loaded (type=%s, RDB=v%d, site-id=%s)", GEMINI_MODULE_VERSION_STRING,
                  kCrdtTypeName, kCrdtRdbEncVer,
                  GetCrdtConfig().site_id.empty() ? "<unset>" : GetCrdtConfig().site_id.c_str());
  return REDISMODULE_OK;
}

}  // namespace

extern "C" int RedisModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** /*argv*/, int /*argc*/) {
  return InitCrdtModule(ctx, false);
}

extern "C" int ValkeyModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** /*argv*/, int /*argc*/) {
  return InitCrdtModule(ctx, true);
}
