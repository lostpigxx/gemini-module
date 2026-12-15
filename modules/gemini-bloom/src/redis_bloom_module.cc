extern "C" {
#include "redismodule.h"
}

#include "gemini_version.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "bloom_commands.h"
#include "bloom_filter.h"
#include "bloom_rdb.h"
#include "bloom_config.h"
#include "cf_commands.h"
#include "cf_rdb.h"
#include "cf_config.h"
#include "cuckoo_filter.h"
#include "cms_commands.h"
#include "cms_rdb.h"
#include "topk_commands.h"
#include "topk_rdb.h"
#include "tdigest_commands.h"
#include "tdigest_rdb.h"

namespace {

struct CachedRmString {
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

CachedRmString g_cached_bf_err_rate;

int RegisterBloomModuleConfigs(RedisModuleCtx* ctx) {
  if (!RedisModule_RegisterNumericConfig || !RedisModule_RegisterStringConfig ||
      !RedisModule_LoadConfigs) {
    return REDISMODULE_OK;
  }

  auto get_err_rate = [](const char*, void*) -> RedisModuleString* {
    return g_cached_bf_err_rate.Get(FormatDoubleRoundTrip(g_bloomConfig.defaultErrorRate));
  };
  auto set_err_rate = [](const char*, RedisModuleString* val, void*,
                         RedisModuleString** err) -> int {
    double v = 0.0;
    if (RedisModule_StringToDouble(val, &v) != REDISMODULE_OK ||
        !std::isfinite(v) || v <= 0.0 || v >= 1.0) {
      if (err) *err = RedisModule_CreateString(nullptr, "bf-error-rate must be in (0, 1)", 30);
      return REDISMODULE_ERR;
    }
    g_bloomConfig.defaultErrorRate = v;
    (void)g_cached_bf_err_rate.Get(FormatDoubleRoundTrip(v));
    return REDISMODULE_OK;
  };
  std::string defaultErrRate = FormatDoubleRoundTrip(g_bloomConfig.defaultErrorRate);
  if (RedisModule_RegisterStringConfig(ctx, "bf-error-rate", defaultErrRate.c_str(),
                                       REDISMODULE_CONFIG_DEFAULT, get_err_rate, set_err_rate,
                                       nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "bf-initial-size", static_cast<long long>(g_bloomConfig.defaultCapacity),
          REDISMODULE_CONFIG_DEFAULT, 1, static_cast<long long>(kMaxCapacity),
          [](const char*, void*) -> long long { return static_cast<long long>(g_bloomConfig.defaultCapacity); },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            g_bloomConfig.defaultCapacity = static_cast<uint64_t>(val);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "bf-expansion", static_cast<long long>(g_bloomConfig.defaultExpansion),
          REDISMODULE_CONFIG_DEFAULT, 1, static_cast<long long>(kMaxExpansion),
          [](const char*, void*) -> long long { return static_cast<long long>(g_bloomConfig.defaultExpansion); },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            g_bloomConfig.defaultExpansion = static_cast<unsigned>(val);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "cf-bucket-size", static_cast<long long>(g_cfConfig.defaultBucketSize),
          REDISMODULE_CONFIG_DEFAULT, 1, 255,
          [](const char*, void*) -> long long { return static_cast<long long>(g_cfConfig.defaultBucketSize); },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            g_cfConfig.defaultBucketSize = static_cast<uint32_t>(val);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "cf-initial-size", static_cast<long long>(g_cfConfig.defaultCapacity),
          REDISMODULE_CONFIG_DEFAULT, 1, 1LL << 30,
          [](const char*, void*) -> long long { return static_cast<long long>(g_cfConfig.defaultCapacity); },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            g_cfConfig.defaultCapacity = static_cast<uint64_t>(val);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "cf-max-iterations", static_cast<long long>(g_cfConfig.defaultMaxIterations),
          REDISMODULE_CONFIG_DEFAULT, 1, 65535,
          [](const char*, void*) -> long long { return static_cast<long long>(g_cfConfig.defaultMaxIterations); },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            g_cfConfig.defaultMaxIterations = static_cast<uint32_t>(val);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "cf-expansion", static_cast<long long>(g_cfConfig.defaultExpansion),
          REDISMODULE_CONFIG_DEFAULT, 0, 32768,
          [](const char*, void*) -> long long { return static_cast<long long>(g_cfConfig.defaultExpansion); },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            g_cfConfig.defaultExpansion = static_cast<uint32_t>(val);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "cf-max-expansions", static_cast<long long>(g_cfConfig.defaultMaxExpansions),
          REDISMODULE_CONFIG_DEFAULT, 1, static_cast<long long>(kCfMaxLayers),
          [](const char*, void*) -> long long { return static_cast<long long>(g_cfConfig.defaultMaxExpansions); },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            g_cfConfig.defaultMaxExpansions = static_cast<uint32_t>(val);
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
  if (RedisModule_Init(ctx, "GeminiBloom", GEMINI_MODULE_VERSION_NUM, REDISMODULE_APIVER_1) == REDISMODULE_ERR) {
    return REDISMODULE_ERR;
  }

  // Parse legacy loadmodule args first so they serve as defaults for native
  // GeminiBloom.* configs; RedisModule_LoadConfigs then applies redis.conf /
  // CONFIG REWRITE overrides with higher precedence.
  g_bloomConfig = BloomConfig{};
  g_cfConfig = CfConfig{};

  if (BloomConfigLoad(ctx, argv, argc) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (CfConfigLoad(ctx, argv, argc) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RegisterBloomModuleConfigs(ctx) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  RedisModule_SetModuleOptions(ctx, REDISMODULE_OPTIONS_HANDLE_IO_ERRORS);

  // Data type name "MBbloom--" matches RedisBloom's wire format for RDB
  // interoperability. Module identity "GeminiBloom" is separate.
  RedisModuleTypeMethods tm = {};
  tm.version = REDISMODULE_TYPE_METHOD_VERSION;
  tm.rdb_load = RdbLoadBloom;
  tm.rdb_save = RdbSaveBloom;
  tm.aof_rewrite = AofRewriteBloom;
  tm.free = FreeBloom;
  tm.mem_usage2 = BloomMemUsage2;
  tm.digest = DigestBloom;
  tm.copy2 = CopyBloom2;
  tm.free_effort2 = FreeEffortBloom2;
  tm.defrag = DefragBloom;

  BloomType = RedisModule_CreateDataType(ctx, "MBbloom--", kCurrentEncVer, &tm);
  if (!BloomType) {
    RedisModule_Log(ctx, "warning", "Failed to register bloom filter data type");
    return REDISMODULE_ERR;
  }

  if (RegisterBloomCommands(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to register bloom filter commands");
    return REDISMODULE_ERR;
  }

  // Data type name "MBcuckoo-" follows the same naming convention as
  // "MBbloom--"; this is a private wire format (command-level compatibility
  // only, no byte-format compatibility with any external implementation).
  RedisModuleTypeMethods tm2 = {};
  tm2.version = REDISMODULE_TYPE_METHOD_VERSION;
  tm2.rdb_load = RdbLoadCuckoo;
  tm2.rdb_save = RdbSaveCuckoo;
  tm2.aof_rewrite = AofRewriteCuckoo;
  tm2.free = FreeCuckoo;
  tm2.mem_usage2 = CuckooMemUsage2;
  tm2.digest = DigestCuckoo;
  tm2.copy2 = CopyCuckoo2;
  tm2.free_effort2 = FreeEffortCuckoo2;
  tm2.defrag = DefragCuckoo;

  CuckooType = RedisModule_CreateDataType(ctx, "MBcuckoo-", kCfEncVerCurrent, &tm2);
  if (!CuckooType) {
    RedisModule_Log(ctx, "warning", "Failed to register cuckoo filter data type");
    return REDISMODULE_ERR;
  }

  if (RegisterCuckooCommands(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to register cuckoo filter commands");
    return REDISMODULE_ERR;
  }

  // Data type name "MBcms----" follows the same naming convention as
  // "MBbloom--"/"MBcuckoo-"; this is a private wire format (command-level
  // compatibility only, no byte-format compatibility with any external
  // implementation).
  RedisModuleTypeMethods tm3 = {};
  tm3.version = REDISMODULE_TYPE_METHOD_VERSION;
  tm3.rdb_load = RdbLoadCms;
  tm3.rdb_save = RdbSaveCms;
  tm3.aof_rewrite = AofRewriteCms;
  tm3.free = FreeCms;
  tm3.mem_usage2 = CmsMemUsage2;
  tm3.digest = DigestCms;
  tm3.copy2 = CopyCms2;
  tm3.free_effort2 = FreeEffortCms2;
  tm3.defrag = DefragCms;

  CmsType = RedisModule_CreateDataType(ctx, "MBcms----", kCmsEncVerCurrent, &tm3);
  if (!CmsType) {
    RedisModule_Log(ctx, "warning", "Failed to register count-min sketch data type");
    return REDISMODULE_ERR;
  }

  if (RegisterCmsCommands(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to register count-min sketch commands");
    return REDISMODULE_ERR;
  }

  // Data type name "MBtopk---" follows the same naming convention as
  // "MBbloom--"/"MBcuckoo-"/"MBcms----"; this is a private wire format
  // (command-level compatibility only, no byte-format compatibility with any
  // external implementation).
  RedisModuleTypeMethods tm4 = {};
  tm4.version = REDISMODULE_TYPE_METHOD_VERSION;
  tm4.rdb_load = RdbLoadTopk;
  tm4.rdb_save = RdbSaveTopk;
  tm4.aof_rewrite = AofRewriteTopk;
  tm4.free = FreeTopk;
  tm4.mem_usage2 = TopkMemUsage2;
  tm4.digest = DigestTopk;
  tm4.copy2 = CopyTopk2;
  tm4.free_effort2 = FreeEffortTopk2;
  tm4.defrag = DefragTopk;

  TopkType = RedisModule_CreateDataType(ctx, "MBtopk---", kTopkEncVerCurrent, &tm4);
  if (!TopkType) {
    RedisModule_Log(ctx, "warning", "Failed to register top-k data type");
    return REDISMODULE_ERR;
  }

  if (RegisterTopkCommands(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to register top-k commands");
    return REDISMODULE_ERR;
  }

  // Data type name "MBtdigest" follows the same naming convention as
  // "MBbloom--"/"MBcuckoo-"/"MBcms----"/"MBtopk---"; this is a private wire
  // format (command-level compatibility only, no byte-format compatibility
  // with any external implementation).
  RedisModuleTypeMethods tm5 = {};
  tm5.version = REDISMODULE_TYPE_METHOD_VERSION;
  tm5.rdb_load = RdbLoadTdigest;
  tm5.rdb_save = RdbSaveTdigest;
  tm5.aof_rewrite = AofRewriteTdigest;
  tm5.free = FreeTdigest;
  tm5.mem_usage2 = TdigestMemUsage2;
  tm5.digest = DigestTdigest;
  tm5.copy2 = CopyTdigest2;
  tm5.free_effort2 = FreeEffortTdigest2;
  tm5.defrag = DefragTdigest;

  TdigestType = RedisModule_CreateDataType(ctx, "MBtdigest", kTdigestEncVerCurrent, &tm5);
  if (!TdigestType) {
    RedisModule_Log(ctx, "warning", "Failed to register t-digest data type");
    return REDISMODULE_ERR;
  }

  if (RegisterTdigestCommands(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to register t-digest commands");
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterInfoFunc) {
    RedisModule_RegisterInfoFunc(ctx, [](RedisModuleInfoCtx* ictx, int /*for_crash_report*/) {
      RedisModule_InfoAddSection(ictx, "config");
      RedisModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
      RedisModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
      RedisModule_InfoAddFieldDouble(ictx, "bf_default_error_rate", g_bloomConfig.defaultErrorRate);
      RedisModule_InfoAddFieldULongLong(ictx, "bf_default_capacity", g_bloomConfig.defaultCapacity);
      RedisModule_InfoAddFieldULongLong(ictx, "bf_default_expansion", g_bloomConfig.defaultExpansion);
      RedisModule_InfoAddFieldULongLong(ictx, "cf_default_bucket_size", g_cfConfig.defaultBucketSize);
      RedisModule_InfoAddFieldULongLong(ictx, "cf_default_max_iterations", g_cfConfig.defaultMaxIterations);
      RedisModule_InfoAddFieldULongLong(ictx, "cf_default_expansion", g_cfConfig.defaultExpansion);
    });
  }

  RedisModule_Log(ctx, "notice", "GeminiBloom v%s module loaded", GEMINI_MODULE_VERSION_STRING);
  return REDISMODULE_OK;
}

// Native Valkey 8/9 entrypoint (eliminates "Legacy Redis Module" notice).
// ValkeyModuleCtx/ValkeyModuleString are ABI-identical to RedisModule types.
extern "C" int ValkeyModule_OnLoad(RedisModuleCtx* ctx,
                                    RedisModuleString** argv, int argc) {
  return RedisModule_OnLoad(ctx, argv, argc);
}
