extern "C" {
#include "redismodule.h"
}

#include "cluster_topology.h"
#include "search_alloc.h"
#include "search_commands.h"
#include "search_internal.h"
#include "search_rdb.h"

extern "C" int RedisModule_OnLoad(RedisModuleCtx* ctx,
                                   RedisModuleString** argv, int argc) {
  if (RedisModule_Init(ctx, "GeminiSearch", 1, REDISMODULE_APIVER_1) == REDISMODULE_ERR) {
    return REDISMODULE_ERR;
  }

  gemini_search::SetSearchAllocator(RedisModule_Alloc, RedisModule_Free);

  RedisModule_SetModuleOptions(ctx, REDISMODULE_OPTIONS_HANDLE_IO_ERRORS);

  RedisModuleTypeMethods tm = {};
  tm.version = REDISMODULE_TYPE_METHOD_VERSION;
  tm.rdb_load = RdbLoadSearch;
  tm.rdb_save = RdbSaveSearch;
  tm.aof_rewrite = AofRewriteSearch;
  tm.free = FreeSearch;
  tm.mem_usage2 = SearchMemUsage2;
  tm.digest = DigestSearch;
  tm.copy2 = CopySearch2;
  tm.free_effort2 = FreeEffortSearch2;
  tm.defrag = DefragSearch;
  tm.aux_save2 = AuxSaveSearch;
  tm.aux_load = AuxLoadSearch;
  tm.aux_save_triggers = REDISMODULE_AUX_AFTER_RDB;

  SearchModuleType =
      RedisModule_CreateDataType(ctx, "GmSearch-", kSearchEncVer, &tm);
  if (!SearchModuleType) {
    RedisModule_Log(ctx, "warning", "Failed to register search data type");
    return REDISMODULE_ERR;
  }

  if (RegisterSearchCommands(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to register search commands");
    return REDISMODULE_ERR;
  }

  if (gemini_search::ClusterManager::Instance().Init(ctx, argv, argc) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to initialize cluster subsystem");
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterInfoFunc) {
    RedisModule_RegisterInfoFunc(ctx, [](RedisModuleInfoCtx* ictx, int for_crash_report) {
      RedisModule_InfoAddSection(ictx, "stats");
      if (!for_crash_report) {
        size_t n_idx = 0, n_alias = 0, n_sug = 0, n_dict = 0, n_cur = 0;
        {
          std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
          n_idx = GetIndices().size();
        }
        {
          std::shared_lock<std::shared_mutex> lk(GetAliasesMutex());
          n_alias = GetAliases().size();
        }
        {
          std::shared_lock<std::shared_mutex> lk(GetSuggestDictsMutex());
          n_sug = GetSuggestDicts().size();
        }
        {
          std::shared_lock<std::shared_mutex> lk(GetTermDictsMutex());
          n_dict = GetTermDicts().size();
        }
        {
          std::lock_guard<std::mutex> lk(GetCursorsMutex());
          n_cur = GetCursors().size();
        }
        RedisModule_InfoAddFieldULongLong(ictx, "num_indices", n_idx);
        RedisModule_InfoAddFieldULongLong(ictx, "num_aliases", n_alias);
        RedisModule_InfoAddFieldULongLong(ictx, "num_suggest_dicts", n_sug);
        RedisModule_InfoAddFieldULongLong(ictx, "num_term_dicts", n_dict);
        RedisModule_InfoAddFieldULongLong(ictx, "active_cursors", n_cur);
      }
      RedisModule_InfoAddFieldULongLong(ictx, "cursors_created", GetTotalCursorsCreated());
      RedisModule_InfoAddFieldULongLong(ictx, "cursors_expired", GetTotalCursorsExpired());
      RedisModule_InfoAddFieldULongLong(ictx, "executor_threads", GetSearchExecutor().NumThreads());
      auto& cm = gemini_search::ClusterManager::Instance();
      RedisModule_InfoAddFieldLongLong(ictx, "cluster_mode", cm.IsClusterMode() ? 1 : 0);
      RedisModule_InfoAddFieldLongLong(ictx, "cluster_rpc_port", cm.MyRpcPort());
    });
  }

  RedisModule_Log(ctx, "notice", "GeminiSearch module loaded");
  return REDISMODULE_OK;
}

// Native Valkey 8/9 entrypoint (eliminates "Legacy Redis Module" notice).
// ValkeyModuleCtx/ValkeyModuleString are ABI-identical to RedisModule types.
extern "C" int ValkeyModule_OnLoad(RedisModuleCtx* ctx,
                                    RedisModuleString** argv, int argc) {
  return RedisModule_OnLoad(ctx, argv, argc);
}
