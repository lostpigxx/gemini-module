extern "C" {
#include "valkeymodule.h"
}

#include "gemini_export.h"
#include "gemini_version.h"
#include "cluster_topology.h"
#include "search_alloc.h"
#include "search_commands.h"
#include "search_internal.h"
#include "search_config.h"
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

int SetSearchNumericCfg(const char*, long long val, void* privdata, ValkeyModuleString**) {
  const char* key = static_cast<const char*>(privdata);
  std::unique_lock<std::shared_mutex> lk(GetConfigMutex());
  GetConfig()[key] = std::to_string(val);
  SyncCachedConfigLocked();
  return VALKEYMODULE_OK;
}

int GetSearchBoolCfg(const char*, void* privdata) {
  const char* key = static_cast<const char*>(privdata);
  std::shared_lock<std::shared_mutex> lk(GetConfigMutex());
  auto it = GetConfig().find(key);
  return (it != GetConfig().end() && it->second == "1") ? 1 : 0;
}

int SetSearchBoolCfg(const char*, int val, void* privdata, ValkeyModuleString**) {
  const char* key = static_cast<const char*>(privdata);
  {
    std::unique_lock<std::shared_mutex> lk(GetConfigMutex());
    GetConfig()[key] = val ? "1" : "0";
    SyncCachedConfigLocked();
  }
  if (std::strcmp(key, "CLUSTER_ENABLED") == 0) {
    gemini_search::ClusterManager::Instance().SetClusterEnabled(val != 0);
  }
  return VALKEYMODULE_OK;
}

struct CachedSearchRmString {
  std::string text;
  ValkeyModuleString* handle = nullptr;

  ValkeyModuleString* Get(const std::string& current) {
    if (!handle || text != current) {
      if (handle) ValkeyModule_FreeString(nullptr, handle);
      text = current;
      handle = ValkeyModule_CreateString(nullptr, text.data(), text.size());
    }
    return handle;
  }
};

CachedSearchRmString g_cached_auth_token;
CachedSearchRmString g_cached_tls_cert;
CachedSearchRmString g_cached_tls_key;
CachedSearchRmString g_cached_tls_ca;

int RegisterSearchModuleConfigs(ValkeyModuleCtx* ctx) {
  for (const auto& opt : kSearchNumericOptions) {
    unsigned int flags = opt.immutable ? VALKEYMODULE_CONFIG_IMMUTABLE : VALKEYMODULE_CONFIG_DEFAULT;
    if (ValkeyModule_RegisterNumericConfig(ctx, opt.native, opt.default_value, flags, opt.min, opt.max,
                                          GetSearchNumericCfg, SetSearchNumericCfg, nullptr,
                                          const_cast<char*>(opt.key)) != VALKEYMODULE_OK) {
      return VALKEYMODULE_ERR;
    }
  }

  if (ValkeyModule_RegisterBoolConfig(ctx, "cluster-enabled", 1, VALKEYMODULE_CONFIG_DEFAULT,
                                     GetSearchBoolCfg, SetSearchBoolCfg, nullptr,
                                     const_cast<char*>("CLUSTER_ENABLED")) != VALKEYMODULE_OK ||
      ValkeyModule_RegisterBoolConfig(ctx, "cluster-bm25-dfs", 0, VALKEYMODULE_CONFIG_DEFAULT,
                                     GetSearchBoolCfg, SetSearchBoolCfg, nullptr,
                                     const_cast<char*>("CLUSTER_BM25_DFS")) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  static const char* kScorerNames[] = {"BM25", "TFIDF", "TFIDF.DOCNORM", "DISMAX", "DOCSCORE"};
  static const int kScorerVals[] = {0, 1, 2, 3, 4};
  if (ValkeyModule_RegisterEnumConfig(
          ctx, "default-scorer", 0, VALKEYMODULE_CONFIG_DEFAULT, kScorerNames, kScorerVals, 5,
          [](const char*, void*) -> int {
            std::string s = GetDefaultScorerName();
            for (int i = 0; i < 5; i++) {
              if (s == kScorerNames[i]) return i;
            }
            return 0;
          },
          [](const char*, int val, void*, ValkeyModuleString**) -> int {
            if (val < 0 || val >= 5) return VALKEYMODULE_ERR;
            std::unique_lock<std::shared_mutex> lk(GetConfigMutex());
            GetConfig()["DEFAULT_SCORER"] = kScorerNames[val];
            SyncCachedConfigLocked();
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  static const char* kOnTimeoutNames[] = {"FAIL", "RETURN"};
  static const int kOnTimeoutVals[] = {0, 1};
  if (ValkeyModule_RegisterEnumConfig(
          ctx, "on-timeout", 0, VALKEYMODULE_CONFIG_DEFAULT, kOnTimeoutNames, kOnTimeoutVals, 2,
          [](const char*, void*) -> int {
            std::shared_lock<std::shared_mutex> lk(GetConfigMutex());
            auto it = GetConfig().find("ON_TIMEOUT");
            return (it != GetConfig().end() && it->second == "RETURN") ? 1 : 0;
          },
          [](const char*, int val, void*, ValkeyModuleString**) -> int {
            std::unique_lock<std::shared_mutex> lk(GetConfigMutex());
            GetConfig()["ON_TIMEOUT"] = (val == 1) ? "RETURN" : "FAIL";
            SyncCachedConfigLocked();
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  // Cluster RPC auth token & TLS/mTLS native configs (cached ValkeyModuleString* prevents leaks)
  if (ValkeyModule_RegisterStringConfig(
          ctx, "cluster-auth-token", "", VALKEYMODULE_CONFIG_SENSITIVE,
          [](const char*, void*) -> ValkeyModuleString* {
            return g_cached_auth_token.Get(gemini_search::ClusterManager::Instance().GetAuthToken());
          },
          [](const char*, ValkeyModuleString* val, void*, ValkeyModuleString**) -> int {
            size_t len = 0;
            const char* p = ValkeyModule_StringPtrLen(val, &len);
            std::string s(p, len);
            auto& mgr = gemini_search::ClusterManager::Instance();
            if (s.empty() && mgr.RpcServer().IsRunning() &&
                !(mgr.IsTlsEnabled() && mgr.GetTlsConfig().auth_clients)) {
              const auto addr = mgr.RpcServer().BoundAddress();
              if (addr != "127.0.0.1" && addr != "::1") return VALKEYMODULE_ERR;
            }
            mgr.SetAuthToken(s);
            (void)g_cached_auth_token.Get(s);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterBoolConfig(
          ctx, "cluster-tls-enabled", 0, VALKEYMODULE_CONFIG_IMMUTABLE,
          [](const char*, void*) -> int {
            return gemini_search::ClusterManager::Instance().GetTlsConfig().enabled ? 1 : 0;
          },
          [](const char*, int val, void*, ValkeyModuleString**) -> int {
            gemini_search::ClusterManager::Instance().MutableTlsConfig().enabled = (val != 0);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterStringConfig(
          ctx, "cluster-tls-cert-file", "", VALKEYMODULE_CONFIG_IMMUTABLE,
          [](const char*, void*) -> ValkeyModuleString* {
            return g_cached_tls_cert.Get(gemini_search::ClusterManager::Instance().GetTlsConfig().cert_file);
          },
          [](const char*, ValkeyModuleString* val, void*, ValkeyModuleString**) -> int {
            size_t len = 0;
            const char* p = ValkeyModule_StringPtrLen(val, &len);
            std::string s(p, len);
            gemini_search::ClusterManager::Instance().MutableTlsConfig().cert_file = s;
            (void)g_cached_tls_cert.Get(s);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterStringConfig(
          ctx, "cluster-tls-key-file", "", VALKEYMODULE_CONFIG_IMMUTABLE | VALKEYMODULE_CONFIG_SENSITIVE,
          [](const char*, void*) -> ValkeyModuleString* {
            return g_cached_tls_key.Get(gemini_search::ClusterManager::Instance().GetTlsConfig().key_file);
          },
          [](const char*, ValkeyModuleString* val, void*, ValkeyModuleString**) -> int {
            size_t len = 0;
            const char* p = ValkeyModule_StringPtrLen(val, &len);
            std::string s(p, len);
            gemini_search::ClusterManager::Instance().MutableTlsConfig().key_file = s;
            (void)g_cached_tls_key.Get(s);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterStringConfig(
          ctx, "cluster-tls-ca-file", "", VALKEYMODULE_CONFIG_IMMUTABLE,
          [](const char*, void*) -> ValkeyModuleString* {
            return g_cached_tls_ca.Get(gemini_search::ClusterManager::Instance().GetTlsConfig().ca_file);
          },
          [](const char*, ValkeyModuleString* val, void*, ValkeyModuleString**) -> int {
            size_t len = 0;
            const char* p = ValkeyModule_StringPtrLen(val, &len);
            std::string s(p, len);
            gemini_search::ClusterManager::Instance().MutableTlsConfig().ca_file = s;
            (void)g_cached_tls_ca.Get(s);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterBoolConfig(
          ctx, "cluster-tls-auth-clients", 1, VALKEYMODULE_CONFIG_IMMUTABLE,
          [](const char*, void*) -> int {
            return gemini_search::ClusterManager::Instance().GetTlsConfig().auth_clients ? 1 : 0;
          },
          [](const char*, int val, void*, ValkeyModuleString**) -> int {
            gemini_search::ClusterManager::Instance().MutableTlsConfig().auth_clients = (val != 0);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  return ValkeyModule_LoadConfigs(ctx);
}

}  // namespace

extern "C" GEMINI_MODULE_EXPORT int ValkeyModule_OnLoad(ValkeyModuleCtx* ctx,
                                                        ValkeyModuleString** argv, int argc) {
  if (ValkeyModule_Init(ctx, "GeminiSearch", GEMINI_MODULE_VERSION_NUM, VALKEYMODULE_APIVER_1) == VALKEYMODULE_ERR) {
    return VALKEYMODULE_ERR;
  }

  const int server_version = ValkeyModule_GetServerVersion();
  if (server_version == 0x00090100 || server_version == 0x00090101) {
    ValkeyModule_Log(ctx, "warning",
                     "Valkey 9.1.0 and 9.1.1 may stall pipelined async searches. Upgrade Valkey to 9.1.5 or later.");
  }

  gemini_search::SetSearchAllocator(ValkeyModule_Alloc, ValkeyModule_Free);

  ValkeyModule_SetModuleOptions(
      ctx, VALKEYMODULE_OPTIONS_HANDLE_IO_ERRORS | VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION);

  ValkeyModuleTypeMethods tm = {};
  tm.version = VALKEYMODULE_TYPE_METHOD_VERSION;
  // This type owns AUX metadata only. Reject per-key loads, including RESTORE.
  tm.rdb_load = [](ValkeyModuleIO*, int) -> void* { return nullptr; };
  tm.aux_save2 = AuxSaveSearch;
  tm.aux_load = AuxLoadSearch;
  tm.aux_save_triggers = VALKEYMODULE_AUX_AFTER_RDB;

  if (!ValkeyModule_CreateDataType(ctx, "GmSearch-", kSearchEncVer, &tm)) {
    ValkeyModule_Log(ctx, "warning", "Failed to register search data type");
    return VALKEYMODULE_ERR;
  }

  if (!RegisterSuggestDataType(ctx)) {
    ValkeyModule_Log(ctx, "warning", "Failed to register suggest dictionary data type");
    return VALKEYMODULE_ERR;
  }

  if (RegisterSearchModuleConfigs(ctx) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "Failed to register/load search module configs");
    return VALKEYMODULE_ERR;
  }

  if (RegisterSearchCommands(ctx) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "Failed to register search commands");
    return VALKEYMODULE_ERR;
  }

  if (gemini_search::ClusterManager::Instance().Init(ctx, argv, argc) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "Failed to initialize cluster subsystem");
    return VALKEYMODULE_ERR;
  }

  ValkeyModule_RegisterInfoFunc(ctx, [](ValkeyModuleInfoCtx* ictx, int for_crash_report) {
    ValkeyModule_InfoAddSection(ictx, "stats");
    AddGeminiVersionInfo(ictx);
    ValkeyModule_InfoAddFieldLongLong(ictx, "rdb_version", kSearchEncVer);
    ValkeyModule_InfoAddFieldLongLong(ictx, "aux_version", kSearchAuxEncVer);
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
      n_sug = GetLiveSuggestDictCount();
      {
        std::shared_lock<std::shared_mutex> lk(GetTermDictsMutex());
        n_dict = GetTermDicts().size();
      }
      {
        std::lock_guard<std::mutex> lk(GetCursorsMutex());
        n_cur = GetCursors().size();
      }
      ValkeyModule_InfoAddFieldULongLong(ictx, "num_indices", n_idx);
      ValkeyModule_InfoAddFieldULongLong(ictx, "num_aliases", n_alias);
      ValkeyModule_InfoAddFieldULongLong(ictx, "num_suggest_dicts", n_sug);
      ValkeyModule_InfoAddFieldULongLong(ictx, "num_term_dicts", n_dict);
      ValkeyModule_InfoAddFieldULongLong(ictx, "active_cursors", n_cur);
    }
    ValkeyModule_InfoAddFieldULongLong(ictx, "cursors_created", GetTotalCursorsCreated());
    ValkeyModule_InfoAddFieldULongLong(ictx, "cursors_expired", GetTotalCursorsExpired());
    ValkeyModule_InfoAddFieldULongLong(ictx, "executor_threads", GetSearchExecutor().NumThreads());
    ValkeyModule_InfoAddFieldULongLong(ictx, "executor_submitted", GetSearchExecutor().Submitted());
    ValkeyModule_InfoAddFieldULongLong(ictx, "executor_completed", GetSearchExecutor().Completed());
    auto& cm = gemini_search::ClusterManager::Instance();
    ValkeyModule_InfoAddFieldLongLong(ictx, "cluster_mode", cm.IsClusterMode() ? 1 : 0);
    ValkeyModule_InfoAddFieldLongLong(ictx, "cluster_rpc_port", cm.MyRpcPort());
    ValkeyModule_InfoAddFieldLongLong(ictx, "cluster_rpc_tls", cm.IsTlsEnabled() ? 1 : 0);
  });

  ValkeyModule_Log(ctx, "notice", "GeminiSearch v%s module loaded", GEMINI_MODULE_BUILD_STRING);
  return VALKEYMODULE_OK;
}
