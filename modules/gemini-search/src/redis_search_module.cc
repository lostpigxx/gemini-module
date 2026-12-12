extern "C" {
#include "redismodule.h"
}

#include "gemini_version.h"
#include "cluster_topology.h"
#include "search_alloc.h"
#include "search_commands.h"
#include "search_internal.h"
#include "search_rdb.h"

#include <cstdlib>
#include <cstring>
#include <string>

namespace {

long long GetSearchNumericCfg(const char*, void* privdata) {
  const char* key = static_cast<const char*>(privdata);
  std::shared_lock<std::shared_mutex> lk(GetConfigMutex());
  auto it = GetConfig().find(key);
  if (it == GetConfig().end()) return 0;
  return std::strtoll(it->second.c_str(), nullptr, 10);
}

int SetSearchNumericCfg(const char*, long long val, void* privdata, RedisModuleString**) {
  const char* key = static_cast<const char*>(privdata);
  std::unique_lock<std::shared_mutex> lk(GetConfigMutex());
  GetConfig()[key] = std::to_string(val);
  return REDISMODULE_OK;
}

int GetSearchBoolCfg(const char*, void* privdata) {
  const char* key = static_cast<const char*>(privdata);
  std::shared_lock<std::shared_mutex> lk(GetConfigMutex());
  auto it = GetConfig().find(key);
  return (it != GetConfig().end() && it->second == "1") ? 1 : 0;
}

int SetSearchBoolCfg(const char*, int val, void* privdata, RedisModuleString**) {
  const char* key = static_cast<const char*>(privdata);
  {
    std::unique_lock<std::shared_mutex> lk(GetConfigMutex());
    GetConfig()[key] = val ? "1" : "0";
  }
  if (std::strcmp(key, "CLUSTER_ENABLED") == 0) {
    gemini_search::ClusterManager::Instance().SetClusterEnabled(val != 0);
  }
  return REDISMODULE_OK;
}

struct CachedSearchRmString {
  std::string text;
  RedisModuleString* handle = nullptr;

  RedisModuleString* Get(const std::string& current) {
    if (!handle || text != current) {
      if (handle) RedisModule_FreeString(nullptr, handle);
      text = current;
      handle = RedisModule_CreateString(nullptr, text.data(), text.size());
    }
    return handle;
  }
};

CachedSearchRmString g_cached_auth_token;
CachedSearchRmString g_cached_tls_cert;
CachedSearchRmString g_cached_tls_key;
CachedSearchRmString g_cached_tls_ca;

int RegisterSearchModuleConfigs(RedisModuleCtx* ctx) {
  if (!RedisModule_RegisterNumericConfig || !RedisModule_RegisterBoolConfig ||
      !RedisModule_RegisterStringConfig || !RedisModule_RegisterEnumConfig ||
      !RedisModule_LoadConfigs) {
    return REDISMODULE_OK;
  }

  auto reg_num = [&](const char* name, const char* cfg_key, long long def_val,
                     long long min_v, long long max_v, unsigned int flags = REDISMODULE_CONFIG_DEFAULT) -> bool {
    return RedisModule_RegisterNumericConfig(
               ctx, name, def_val, flags, min_v, max_v, GetSearchNumericCfg, SetSearchNumericCfg,
               nullptr, const_cast<char*>(cfg_key)) == REDISMODULE_OK;
  };

  if (!reg_num("default-dialect", "DEFAULT_DIALECT", 2, 1, 4) ||
      !reg_num("timeout", "TIMEOUT", 500, 0, 3600000) ||
      !reg_num("max-expansions", "MAXEXPANSIONS", 200, 1, 1000000) ||
      !reg_num("min-stem-len", "MINSTEMLEN", 3, 1, 64) ||
      !reg_num("max-search-results", "MAXSEARCHRESULTS", 1000000, 0, 100000000) ||
      !reg_num("async-min-docs", "ASYNC_MIN_DOCS", 5000, 0, 100000000) ||
      !reg_num("bg-index-min-keys", "BG_INDEX_MIN_KEYS", 1000, 0, 100000000) ||
      !reg_num("bg-index-batch-keys", "BG_INDEX_BATCH_KEYS", 128, 1, 100000) ||
      !reg_num("bg-index-tick-ms", "BG_INDEX_TICK_MS", 1, 0, 10000) ||
      !reg_num("cluster-rpc-port-offset", "CLUSTER_RPC_PORT_OFFSET", 20000, 0, 50000,
               REDISMODULE_CONFIG_IMMUTABLE) ||
      !reg_num("cluster-query-timeout-ms", "CLUSTER_QUERY_TIMEOUT_MS", 5000, 1, 600000) ||
      !reg_num("cluster-max-scatter-limit", "CLUSTER_MAX_SCATTER_LIMIT", 10000, 1, 10000000) ||
      !reg_num("cluster-agg-max-groups", "CLUSTER_AGG_MAX_GROUPS", 100000, 1, 10000000)) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterBoolConfig(ctx, "cluster-enabled", 1, REDISMODULE_CONFIG_DEFAULT,
                                     GetSearchBoolCfg, SetSearchBoolCfg, nullptr,
                                     const_cast<char*>("CLUSTER_ENABLED")) != REDISMODULE_OK ||
      RedisModule_RegisterBoolConfig(ctx, "cluster-bm25-dfs", 0, REDISMODULE_CONFIG_DEFAULT,
                                     GetSearchBoolCfg, SetSearchBoolCfg, nullptr,
                                     const_cast<char*>("CLUSTER_BM25_DFS")) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  static const char* kScorerNames[] = {"BM25", "TFIDF", "TFIDF.DOCNORM", "DISMAX", "DOCSCORE"};
  static const int kScorerVals[] = {0, 1, 2, 3, 4};
  if (RedisModule_RegisterEnumConfig(
          ctx, "default-scorer", 0, REDISMODULE_CONFIG_DEFAULT, kScorerNames, kScorerVals, 5,
          [](const char*, void*) -> int {
            std::string s = GetDefaultScorerName();
            for (int i = 0; i < 5; i++) {
              if (s == kScorerNames[i]) return i;
            }
            return 0;
          },
          [](const char*, int val, void*, RedisModuleString**) -> int {
            if (val < 0 || val >= 5) return REDISMODULE_ERR;
            std::unique_lock<std::shared_mutex> lk(GetConfigMutex());
            GetConfig()["DEFAULT_SCORER"] = kScorerNames[val];
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  static const char* kOnTimeoutNames[] = {"FAIL", "RETURN"};
  static const int kOnTimeoutVals[] = {0, 1};
  if (RedisModule_RegisterEnumConfig(
          ctx, "on-timeout", 0, REDISMODULE_CONFIG_DEFAULT, kOnTimeoutNames, kOnTimeoutVals, 2,
          [](const char*, void*) -> int {
            std::shared_lock<std::shared_mutex> lk(GetConfigMutex());
            auto it = GetConfig().find("ON_TIMEOUT");
            return (it != GetConfig().end() && it->second == "RETURN") ? 1 : 0;
          },
          [](const char*, int val, void*, RedisModuleString**) -> int {
            std::unique_lock<std::shared_mutex> lk(GetConfigMutex());
            GetConfig()["ON_TIMEOUT"] = (val == 1) ? "RETURN" : "FAIL";
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  // Cluster RPC auth token & TLS/mTLS native configs (cached RedisModuleString* prevents leaks)
  if (RedisModule_RegisterStringConfig(
          ctx, "cluster-auth-token", "", REDISMODULE_CONFIG_SENSITIVE,
          [](const char*, void*) -> RedisModuleString* {
            return g_cached_auth_token.Get(gemini_search::ClusterManager::Instance().GetAuthToken());
          },
          [](const char*, RedisModuleString* val, void*, RedisModuleString**) -> int {
            size_t len = 0;
            const char* p = RedisModule_StringPtrLen(val, &len);
            std::string s(p, len);
            auto& mgr = gemini_search::ClusterManager::Instance();
            if (s.empty() && mgr.RpcServer().IsRunning() &&
                !(mgr.IsTlsEnabled() && mgr.GetTlsConfig().auth_clients)) {
              const auto addr = mgr.RpcServer().BoundAddress();
              if (addr != "127.0.0.1" && addr != "::1") return REDISMODULE_ERR;
            }
            mgr.SetAuthToken(s);
            (void)g_cached_auth_token.Get(s);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterBoolConfig(
          ctx, "cluster-tls-enabled", 0, REDISMODULE_CONFIG_IMMUTABLE,
          [](const char*, void*) -> int {
            return gemini_search::ClusterManager::Instance().GetTlsConfig().enabled ? 1 : 0;
          },
          [](const char*, int val, void*, RedisModuleString**) -> int {
            gemini_search::ClusterManager::Instance().MutableTlsConfig().enabled = (val != 0);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterStringConfig(
          ctx, "cluster-tls-cert-file", "", REDISMODULE_CONFIG_IMMUTABLE,
          [](const char*, void*) -> RedisModuleString* {
            return g_cached_tls_cert.Get(gemini_search::ClusterManager::Instance().GetTlsConfig().cert_file);
          },
          [](const char*, RedisModuleString* val, void*, RedisModuleString**) -> int {
            size_t len = 0;
            const char* p = RedisModule_StringPtrLen(val, &len);
            std::string s(p, len);
            gemini_search::ClusterManager::Instance().MutableTlsConfig().cert_file = s;
            (void)g_cached_tls_cert.Get(s);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterStringConfig(
          ctx, "cluster-tls-key-file", "", REDISMODULE_CONFIG_IMMUTABLE | REDISMODULE_CONFIG_SENSITIVE,
          [](const char*, void*) -> RedisModuleString* {
            return g_cached_tls_key.Get(gemini_search::ClusterManager::Instance().GetTlsConfig().key_file);
          },
          [](const char*, RedisModuleString* val, void*, RedisModuleString**) -> int {
            size_t len = 0;
            const char* p = RedisModule_StringPtrLen(val, &len);
            std::string s(p, len);
            gemini_search::ClusterManager::Instance().MutableTlsConfig().key_file = s;
            (void)g_cached_tls_key.Get(s);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterStringConfig(
          ctx, "cluster-tls-ca-file", "", REDISMODULE_CONFIG_IMMUTABLE,
          [](const char*, void*) -> RedisModuleString* {
            return g_cached_tls_ca.Get(gemini_search::ClusterManager::Instance().GetTlsConfig().ca_file);
          },
          [](const char*, RedisModuleString* val, void*, RedisModuleString**) -> int {
            size_t len = 0;
            const char* p = RedisModule_StringPtrLen(val, &len);
            std::string s(p, len);
            gemini_search::ClusterManager::Instance().MutableTlsConfig().ca_file = s;
            (void)g_cached_tls_ca.Get(s);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterBoolConfig(
          ctx, "cluster-tls-auth-clients", 1, REDISMODULE_CONFIG_IMMUTABLE,
          [](const char*, void*) -> int {
            return gemini_search::ClusterManager::Instance().GetTlsConfig().auth_clients ? 1 : 0;
          },
          [](const char*, int val, void*, RedisModuleString**) -> int {
            gemini_search::ClusterManager::Instance().MutableTlsConfig().auth_clients = (val != 0);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  return RedisModule_LoadConfigs(ctx);
}

}  // namespace

extern "C" int RedisModule_OnLoad(RedisModuleCtx* ctx,
                                   RedisModuleString** argv, int argc) {
  if (RedisModule_Init(ctx, "GeminiSearch", GEMINI_MODULE_VERSION_NUM, REDISMODULE_APIVER_1) == REDISMODULE_ERR) {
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

  if (RegisterSearchModuleConfigs(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to register/load search module configs");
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
      RedisModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
      RedisModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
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
      RedisModule_InfoAddFieldLongLong(ictx, "cluster_rpc_tls", cm.IsTlsEnabled() ? 1 : 0);
    });
  }

  RedisModule_Log(ctx, "notice", "GeminiSearch v%s module loaded", GEMINI_MODULE_VERSION_STRING);
  return REDISMODULE_OK;
}

// Native Valkey 8/9 entrypoint (eliminates "Legacy Redis Module" notice).
// ValkeyModuleCtx/ValkeyModuleString are ABI-identical to RedisModule types.
extern "C" int ValkeyModule_OnLoad(RedisModuleCtx* ctx,
                                    RedisModuleString** argv, int argc) {
  return RedisModule_OnLoad(ctx, argv, argc);
}
