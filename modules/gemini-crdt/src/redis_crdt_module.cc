extern "C" {
#include "valkeymodule.h"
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

ValkeyModuleString* g_site_id_handle = nullptr;
std::string g_site_id_text;

ValkeyModuleString* GetSiteId(const char* /*name*/, void* /*privdata*/) {
  const std::string& cur = GetCrdtConfig().site_id;
  if (!g_site_id_handle || g_site_id_text != cur) {
    if (g_site_id_handle) ValkeyModule_FreeString(nullptr, g_site_id_handle);
    g_site_id_text = cur;
    g_site_id_handle = ValkeyModule_CreateString(nullptr, cur.data(), cur.size());
  }
  return g_site_id_handle;
}

int SetSiteId(const char* /*name*/, ValkeyModuleString* val, void* /*privdata*/, ValkeyModuleString** err) {
  size_t len = 0;
  const char* p = ValkeyModule_StringPtrLen(val, &len);
  std::string_view s(p, len);
  if (!s.empty() && !IsValidSiteName(s)) {
    static const char kMsg[] = "site-id must be 1-64 characters from [A-Za-z0-9._:-]";
    *err = ValkeyModule_CreateString(nullptr, kMsg, sizeof(kMsg) - 1);
    return VALKEYMODULE_ERR;
  }
  GetCrdtConfig().site_id.assign(p, len);
  return VALKEYMODULE_OK;
}

void OnFlushDbEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != VALKEYMODULE_SUBEVENT_FLUSHDB_START) return;
  auto* fi = static_cast<ValkeyModuleFlushInfo*>(data);
  ClearCrdtChunkStaging(fi ? fi->dbnum : -1);
}

void OnSwapDbEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t /*subevent*/, void* data) {
  auto* si = static_cast<ValkeyModuleSwapDbInfo*>(data);
  if (si) SwapCrdtChunkStaging(si->dbnum_first, si->dbnum_second);
}

void OnLoadingEvent(ValkeyModuleCtx* ctx, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* /*data*/) {
  if (subevent == VALKEYMODULE_SUBEVENT_LOADING_ENDED || subevent == VALKEYMODULE_SUBEVENT_LOADING_FAILED) {
    size_t pending = CrdtChunkStagingKeys();
    if (pending > 0) {
      GetCrdtMetrics().loadchunk_incomplete_keys.fetch_add(pending, std::memory_order_relaxed);
      ValkeyModule_Log(ctx, "warning", "GeminiCRDT: %zu key(s) had incomplete CRDT.LOADCHUNK sequences at load end",
                      pending);
    }
  }
  // Staging belongs to exactly one loading process: start, end and failure all discard it.
  ClearCrdtChunkStaging(-1);
}

void OnRoleChangedEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t /*subevent*/, void* /*data*/) {
  // Entering or leaving the primary role starts a new epoch: every writer of the old epoch is retired.
  GetCrdtProcessState().epoch++;
}

void OnAtomicSlotMigrationEvent(ValkeyModuleCtx* ctx, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_ABORTED &&
      subevent != VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_COMPLETED) {
    return;
  }
  const auto* info = static_cast<const ValkeyModuleAtomicSlotMigrationInfo*>(data);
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
    ValkeyModule_Log(ctx, "warning", "GeminiCRDT: %zu key(s) had incomplete CRDT.LOADCHUNK sequences at slot import end",
                    pending);
  }
}

void InfoFunc(ValkeyModuleInfoCtx* ictx, int /*for_crash_report*/) {
  const auto& m = GetCrdtMetrics();
  const auto& ps = GetCrdtProcessState();
  ValkeyModule_InfoAddSection(ictx, "info");
  ValkeyModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
  ValkeyModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
  ValkeyModule_InfoAddFieldCString(ictx, "type", kCrdtTypeName);
  ValkeyModule_InfoAddFieldLongLong(ictx, "rdb_version", kCrdtRdbEncVer);
  ValkeyModule_InfoAddFieldCString(ictx, "site_id", GetCrdtConfig().site_id.c_str());
  ValkeyModule_InfoAddFieldULongLong(ictx, "hlc", ps.clock.Current());
  ValkeyModule_InfoAddFieldULongLong(ictx, "hlc_physical_ms", HybridClock::PhysicalMs(ps.clock.Current()));
  ValkeyModule_InfoAddFieldULongLong(ictx, "epoch", ps.epoch);
  auto add = [&](const char* name, const std::atomic<uint64_t>& v) {
    ValkeyModule_InfoAddFieldULongLong(ictx, name, v.load(std::memory_order_relaxed));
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
  ValkeyModule_InfoAddFieldULongLong(ictx, "pending_recovery_entries", rstats.pending_recovery_entries);
  ValkeyModule_InfoAddFieldULongLong(ictx, "pending_recovery_bytes", rstats.pending_recovery_bytes);
  ValkeyModule_InfoAddFieldULongLong(ictx, "single_site_remembered_entries", rstats.single_site_entries);
}

int RegisterConfigs(ValkeyModuleCtx* ctx) {
  if (!ValkeyModule_RegisterStringConfig || !ValkeyModule_RegisterNumericConfig || !ValkeyModule_RegisterBoolConfig ||
      !ValkeyModule_LoadConfigs) {
    return VALKEYMODULE_OK;
  }
  if (ValkeyModule_RegisterStringConfig(ctx, "site-id", "", VALKEYMODULE_CONFIG_IMMUTABLE, GetSiteId, SetSiteId,
                                       nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (ValkeyModule_RegisterNumericConfig(
          ctx, "max-clock-drift-ms", kDefaultMaxClockDriftMs, VALKEYMODULE_CONFIG_DEFAULT, 0, 86400000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetCrdtConfig().max_clock_drift_ms.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetCrdtConfig().max_clock_drift_ms.store(static_cast<uint64_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (ValkeyModule_RegisterBoolConfig(
          ctx, "auto-gc", 1, VALKEYMODULE_CONFIG_DEFAULT,
          [](const char*, void*) -> int { return GetCrdtConfig().auto_gc.load(std::memory_order_relaxed) ? 1 : 0; },
          [](const char*, int val, void*, ValkeyModuleString**) -> int {
            GetCrdtConfig().auto_gc.store(val != 0, std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (ValkeyModule_RegisterNumericConfig(
          ctx, "max-tombstones", kDefaultMaxTombstones, VALKEYMODULE_CONFIG_DEFAULT, 0, kMaxTombstonesConfigLimit,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetCrdtConfig().max_tombstones.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetCrdtConfig().max_tombstones.store(static_cast<uint64_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (ValkeyModule_RegisterNumericConfig(
          ctx, "writer-compact-threshold", kDefaultWriterCompactThreshold, VALKEYMODULE_CONFIG_DEFAULT, 0,
          kMaxWriterCompactThreshold,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetCrdtConfig().writer_compact_threshold.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetCrdtConfig().writer_compact_threshold.store(static_cast<uint64_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  return ValkeyModule_LoadConfigs(ctx);
}

int InitCrdtModule(ValkeyModuleCtx* ctx) {
  if (ValkeyModule_Init(ctx, "GeminiCRDT", GEMINI_MODULE_VERSION_NUM, VALKEYMODULE_APIVER_1) == VALKEYMODULE_ERR) {
    return VALKEYMODULE_ERR;
  }
  ValkeyModule_SetModuleOptions(ctx, VALKEYMODULE_OPTIONS_HANDLE_IO_ERRORS |
                                         VALKEYMODULE_OPTION_NO_IMPLICIT_SIGNAL_MODIFIED |
                                         VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION);
  if (RegisterConfigs(ctx) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "GeminiCRDT: invalid module configuration");
    return VALKEYMODULE_ERR;
  }

  ValkeyModuleTypeMethods tm = {};
  tm.version = VALKEYMODULE_TYPE_METHOD_VERSION;
  tm.rdb_load = RdbLoadCrdt;
  tm.rdb_save = RdbSaveCrdt;
  tm.aux_load = AuxLoadCrdt;
  tm.aux_save2 = AuxSaveCrdt2;
  tm.aux_save_triggers = VALKEYMODULE_AUX_AFTER_RDB;
  tm.aof_rewrite = AofRewriteCrdt;
  tm.free = FreeCrdt;
  tm.mem_usage2 = CrdtMemUsage2;
  tm.digest = DigestCrdt;
  tm.copy2 = CopyCrdt2;
  tm.unlink2 = UnlinkCrdt2;
  tm.free_effort2 = FreeEffortCrdt2;
  tm.defrag = DefragCrdt;

  CrdtModuleType = ValkeyModule_CreateDataType(ctx, kCrdtTypeName, kCrdtRdbEncVer, &tm);
  if (!CrdtModuleType) {
    ValkeyModule_Log(ctx, "warning", "GeminiCRDT: failed to register data type '%s'", kCrdtTypeName);
    return VALKEYMODULE_ERR;
  }
  if (RegisterCrdtCommands(ctx) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "GeminiCRDT: failed to register commands");
    return VALKEYMODULE_ERR;
  }
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_FlushDB, OnFlushDbEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_SwapDB, OnSwapDbEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_Loading, OnLoadingEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_ReplicationRoleChanged, OnRoleChangedEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_AtomicSlotMigration, OnAtomicSlotMigrationEvent);
  ValkeyModule_RegisterInfoFunc(ctx, InfoFunc);

  // A new process starts a new primary epoch.
  GetCrdtProcessState().epoch++;

  ValkeyModule_Log(ctx, "notice", "GeminiCRDT v%s loaded (type=%s, RDB=v%d, site-id=%s)", GEMINI_MODULE_VERSION_STRING,
                  kCrdtTypeName, kCrdtRdbEncVer,
                  GetCrdtConfig().site_id.empty() ? "<unset>" : GetCrdtConfig().site_id.c_str());
  return VALKEYMODULE_OK;
}

}  // namespace

extern "C" int ValkeyModule_OnLoad(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  return InitCrdtModule(ctx);
}
