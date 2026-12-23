extern "C" {
#include "valkeymodule.h"
}

#include "gemini_version.h"
#include "graph_commands.h"
#include "graph_type.h"

using namespace gemini_graph;

namespace {

void OnFlushDbEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != VALKEYMODULE_SUBEVENT_FLUSHDB_START) return;
  auto* fi = static_cast<ValkeyModuleFlushInfo*>(data);
  ClearGraphChunkStaging(fi ? fi->dbnum : -1);
}

void OnSwapDbEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t /*subevent*/, void* data) {
  auto* si = static_cast<ValkeyModuleSwapDbInfo*>(data);
  if (si) {
    SwapGraphChunkStaging(si->dbnum_first, si->dbnum_second);
  }
}

void OnAtomicSlotMigrationEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_ABORTED &&
      subevent != VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_COMPLETED) {
    return;
  }
  const auto* info = static_cast<const ValkeyModuleAtomicSlotMigrationInfo*>(data);
  if (info && info->version == 1 && info->slot_ranges && info->num_slot_ranges > 0) {
    ClearGraphChunkStagingForSlotRanges(info->slot_ranges, info->num_slot_ranges);
  } else {
    ClearGraphChunkStagingForSlotRanges(nullptr, 0);
  }
}

}  // namespace

extern "C" int ValkeyModule_OnLoad(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  if (ValkeyModule_Init(ctx, "GeminiGraph", GEMINI_MODULE_VERSION_NUM, VALKEYMODULE_APIVER_1) == VALKEYMODULE_ERR) {
    return VALKEYMODULE_ERR;
  }

  ValkeyModule_SetModuleOptions(ctx, VALKEYMODULE_OPTIONS_HANDLE_IO_ERRORS |
                                         VALKEYMODULE_OPTION_NO_IMPLICIT_SIGNAL_MODIFIED |
                                         VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION);

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "max-depth", 10, VALKEYMODULE_CONFIG_DEFAULT, 1, 64,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetGraphConfig().max_depth.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetGraphConfig().max_depth.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "default-max-nodes", 1000, VALKEYMODULE_CONFIG_DEFAULT, 1, 1000000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetGraphConfig().default_max_nodes.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetGraphConfig().default_max_nodes.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "default-max-edges", 5000, VALKEYMODULE_CONFIG_DEFAULT, 1, 5000000,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetGraphConfig().default_max_edges.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetGraphConfig().default_max_edges.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "ppr-max-iters", 50, VALKEYMODULE_CONFIG_DEFAULT, 1, 500,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetGraphConfig().default_ppr_max_iters.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetGraphConfig().default_ppr_max_iters.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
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
  tm.rdb_load = RdbLoadGraph;
  tm.rdb_save = RdbSaveGraph;
  tm.aof_rewrite = AofRewriteGraph;
  tm.free = FreeGraph;
  tm.mem_usage2 = GraphMemUsage2;
  tm.digest = DigestGraph;
  tm.copy2 = CopyGraph2;
  tm.free_effort2 = FreeEffortGraph2;
  tm.defrag = DefragGraph;

  GraphModuleType = ValkeyModule_CreateDataType(ctx, kGraphTypeName, kGraphRdbEncVer, &tm);
  if (!GraphModuleType) {
    ValkeyModule_Log(ctx, "warning", "Failed to register Graph data type '%s'", kGraphTypeName);
    return VALKEYMODULE_ERR;
  }

  if (RegisterGraphCommands(ctx) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "Failed to register Graph commands");
    return VALKEYMODULE_ERR;
  }

  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_FlushDB, OnFlushDbEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_SwapDB, OnSwapDbEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_AtomicSlotMigration, OnAtomicSlotMigrationEvent);

  ValkeyModule_RegisterInfoFunc(ctx, [](ValkeyModuleInfoCtx* ictx, int /*for_crash_report*/) {
    const auto& m = GetGraphMetrics();
    ValkeyModule_InfoAddSection(ictx, "info");
    ValkeyModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
    ValkeyModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
    ValkeyModule_InfoAddFieldCString(ictx, "type", kGraphTypeName);
    ValkeyModule_InfoAddFieldLongLong(ictx, "rdb_version", kGraphRdbEncVer);
    ValkeyModule_InfoAddFieldULongLong(ictx, "node_sets", m.node_sets.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "edge_adds", m.edge_adds.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "edge_supersedes", m.edge_supersedes.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "neighbors_queries", m.neighbors_queries.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "subgraph_queries", m.subgraph_queries.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "shortest_path_queries",
                                      m.shortest_path_queries.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "ppr_queries", m.ppr_queries.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "loadchunks_executed",
                                      m.loadchunks_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldCString(ictx, "persistence_counter_scope", "process_local_key_callbacks");
    ValkeyModule_InfoAddFieldULongLong(ictx, "rdb_loads", m.rdb_loads.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "rdb_saves", m.rdb_saves.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "aof_rewrites", m.aof_rewrites.load(std::memory_order_relaxed));
  });

  ValkeyModule_Log(ctx, "notice", "GeminiGraph v%s loaded (type=%s, RDB=v%d, Bi-Temporal Property Graph + PPR)",
                  GEMINI_MODULE_VERSION_STRING, kGraphTypeName, kGraphRdbEncVer);
  return VALKEYMODULE_OK;
}
