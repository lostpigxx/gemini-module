extern "C" {
#include "redismodule.h"
}

#include "gemini_version.h"
#include "graph_commands.h"
#include "graph_type.h"

using namespace gemini_graph;

namespace {

void OnFlushDbEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != REDISMODULE_SUBEVENT_FLUSHDB_START) return;
  auto* fi = static_cast<RedisModuleFlushInfo*>(data);
  ClearGraphChunkStaging(fi ? fi->dbnum : -1);
}

void OnSwapDbEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t /*subevent*/, void* data) {
  auto* si = static_cast<RedisModuleSwapDbInfo*>(data);
  if (si) {
    SwapGraphChunkStaging(si->dbnum_first, si->dbnum_second);
  }
}

}  // namespace

extern "C" int RedisModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** /*argv*/, int /*argc*/) {
  if (RedisModule_Init(ctx, "GeminiGraph", GEMINI_MODULE_VERSION_NUM, REDISMODULE_APIVER_1) == REDISMODULE_ERR) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_SetModuleOptions) {
    RedisModule_SetModuleOptions(ctx, REDISMODULE_OPTIONS_HANDLE_IO_ERRORS);
  }

  if (RedisModule_RegisterNumericConfig && RedisModule_LoadConfigs) {
    if (RedisModule_RegisterNumericConfig(
            ctx, "max-depth", 10, REDISMODULE_CONFIG_DEFAULT, 1, 64,
            [](const char*, void*) -> long long {
              return static_cast<long long>(GetGraphConfig().max_depth.load(std::memory_order_relaxed));
            },
            [](const char*, long long val, void*, RedisModuleString**) -> int {
              GetGraphConfig().max_depth.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
              return REDISMODULE_OK;
            },
            nullptr, nullptr) != REDISMODULE_OK) {
      return REDISMODULE_ERR;
    }

    if (RedisModule_RegisterNumericConfig(
            ctx, "default-max-nodes", 1000, REDISMODULE_CONFIG_DEFAULT, 1, 1000000,
            [](const char*, void*) -> long long {
              return static_cast<long long>(GetGraphConfig().default_max_nodes.load(std::memory_order_relaxed));
            },
            [](const char*, long long val, void*, RedisModuleString**) -> int {
              GetGraphConfig().default_max_nodes.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
              return REDISMODULE_OK;
            },
            nullptr, nullptr) != REDISMODULE_OK) {
      return REDISMODULE_ERR;
    }

    if (RedisModule_RegisterNumericConfig(
            ctx, "default-max-edges", 5000, REDISMODULE_CONFIG_DEFAULT, 1, 5000000,
            [](const char*, void*) -> long long {
              return static_cast<long long>(GetGraphConfig().default_max_edges.load(std::memory_order_relaxed));
            },
            [](const char*, long long val, void*, RedisModuleString**) -> int {
              GetGraphConfig().default_max_edges.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
              return REDISMODULE_OK;
            },
            nullptr, nullptr) != REDISMODULE_OK) {
      return REDISMODULE_ERR;
    }

    if (RedisModule_RegisterNumericConfig(
            ctx, "ppr-max-iters", 50, REDISMODULE_CONFIG_DEFAULT, 1, 500,
            [](const char*, void*) -> long long {
              return static_cast<long long>(GetGraphConfig().default_ppr_max_iters.load(std::memory_order_relaxed));
            },
            [](const char*, long long val, void*, RedisModuleString**) -> int {
              GetGraphConfig().default_ppr_max_iters.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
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
  tm.rdb_load = RdbLoadGraph;
  tm.rdb_save = RdbSaveGraph;
  tm.aof_rewrite = AofRewriteGraph;
  tm.free = FreeGraph;
  tm.mem_usage2 = GraphMemUsage2;
  tm.digest = DigestGraph;
  tm.copy2 = CopyGraph2;
  tm.free_effort2 = FreeEffortGraph2;
  tm.defrag = DefragGraph;

  GraphModuleType = RedisModule_CreateDataType(ctx, kGraphTypeName, kGraphRdbEncVer, &tm);
  if (!GraphModuleType) {
    RedisModule_Log(ctx, "warning", "Failed to register Graph data type '%s'", kGraphTypeName);
    return REDISMODULE_ERR;
  }

  if (RegisterGraphCommands(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to register Graph commands");
    return REDISMODULE_ERR;
  }

  if (RedisModule_SubscribeToServerEvent) {
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_FlushDB, OnFlushDbEvent);
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_SwapDB, OnSwapDbEvent);
  }

  if (RedisModule_RegisterInfoFunc) {
    RedisModule_RegisterInfoFunc(ctx, [](RedisModuleInfoCtx* ictx, int /*for_crash_report*/) {
      const auto& m = GetGraphMetrics();
      RedisModule_InfoAddSection(ictx, "info");
      RedisModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
      RedisModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
      RedisModule_InfoAddFieldCString(ictx, "type", kGraphTypeName);
      RedisModule_InfoAddFieldLongLong(ictx, "rdb_version", kGraphRdbEncVer);
      RedisModule_InfoAddFieldULongLong(ictx, "node_sets", m.node_sets.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "edge_adds", m.edge_adds.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "edge_supersedes", m.edge_supersedes.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "neighbors_queries", m.neighbors_queries.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "subgraph_queries", m.subgraph_queries.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "shortest_path_queries",
                                        m.shortest_path_queries.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "ppr_queries", m.ppr_queries.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "loadchunks_executed",
                                        m.loadchunks_executed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "rdb_loads", m.rdb_loads.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "rdb_saves", m.rdb_saves.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "aof_rewrites", m.aof_rewrites.load(std::memory_order_relaxed));
    });
  }

  RedisModule_Log(ctx, "notice", "GeminiGraph v%s loaded (type=%s, RDB=v%d, Bi-Temporal Property Graph + PPR)",
                  GEMINI_MODULE_VERSION_STRING, kGraphTypeName, kGraphRdbEncVer);
  return REDISMODULE_OK;
}

extern "C" int ValkeyModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return RedisModule_OnLoad(ctx, argv, argc);
}
