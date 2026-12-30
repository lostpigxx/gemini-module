extern "C" {
#include "valkeymodule.h"
}

#include "gemini_export.h"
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

BloomConfig g_bloomConfig;
CfConfig g_cfConfig;

namespace {

struct CachedRmString {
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

CachedRmString g_cached_bf_err_rate;

int RegisterBloomModuleConfigs(ValkeyModuleCtx* ctx) {
  auto get_err_rate = [](const char*, void*) -> ValkeyModuleString* {
    return g_cached_bf_err_rate.Get(FormatDoubleRoundTrip(g_bloomConfig.defaultErrorRate));
  };
  auto set_err_rate = [](const char*, ValkeyModuleString* val, void*,
                         ValkeyModuleString** err) -> int {
    double v = 0.0;
    if (ValkeyModule_StringToDouble(val, &v) != VALKEYMODULE_OK ||
        !std::isfinite(v) || v <= 0.0 || v >= 1.0) {
      if (err) *err = ValkeyModule_CreateString(nullptr, "bf-error-rate must be in (0, 1)", 30);
      return VALKEYMODULE_ERR;
    }
    g_bloomConfig.defaultErrorRate = v;
    (void)g_cached_bf_err_rate.Get(FormatDoubleRoundTrip(v));
    return VALKEYMODULE_OK;
  };
  std::string defaultErrRate = FormatDoubleRoundTrip(g_bloomConfig.defaultErrorRate);
  if (ValkeyModule_RegisterStringConfig(ctx, "bf-error-rate", defaultErrRate.c_str(),
                                       VALKEYMODULE_CONFIG_DEFAULT, get_err_rate, set_err_rate,
                                       nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "bf-initial-size", static_cast<long long>(g_bloomConfig.defaultCapacity),
          VALKEYMODULE_CONFIG_DEFAULT, 1, static_cast<long long>(kMaxCapacity),
          [](const char*, void*) -> long long { return static_cast<long long>(g_bloomConfig.defaultCapacity); },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            g_bloomConfig.defaultCapacity = static_cast<uint64_t>(val);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "bf-expansion", static_cast<long long>(g_bloomConfig.defaultExpansion),
          VALKEYMODULE_CONFIG_DEFAULT, 1, static_cast<long long>(kMaxExpansion),
          [](const char*, void*) -> long long { return static_cast<long long>(g_bloomConfig.defaultExpansion); },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            g_bloomConfig.defaultExpansion = static_cast<unsigned>(val);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "cf-bucket-size", static_cast<long long>(g_cfConfig.defaultBucketSize),
          VALKEYMODULE_CONFIG_DEFAULT, 1, 255,
          [](const char*, void*) -> long long { return static_cast<long long>(g_cfConfig.defaultBucketSize); },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            g_cfConfig.defaultBucketSize = static_cast<uint32_t>(val);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "cf-initial-size", static_cast<long long>(g_cfConfig.defaultCapacity), VALKEYMODULE_CONFIG_DEFAULT, 1,
          static_cast<long long>(kCfMaxBuckets),
          [](const char*, void*) -> long long { return static_cast<long long>(g_cfConfig.defaultCapacity); },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            g_cfConfig.defaultCapacity = static_cast<uint64_t>(val);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "cf-max-iterations", static_cast<long long>(g_cfConfig.defaultMaxIterations),
          VALKEYMODULE_CONFIG_DEFAULT, 1, 65535,
          [](const char*, void*) -> long long { return static_cast<long long>(g_cfConfig.defaultMaxIterations); },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            g_cfConfig.defaultMaxIterations = static_cast<uint32_t>(val);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "cf-expansion", static_cast<long long>(g_cfConfig.defaultExpansion),
          VALKEYMODULE_CONFIG_DEFAULT, 0, 32768,
          [](const char*, void*) -> long long { return static_cast<long long>(g_cfConfig.defaultExpansion); },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            g_cfConfig.defaultExpansion = static_cast<uint32_t>(val);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "cf-max-expansions", static_cast<long long>(g_cfConfig.defaultMaxExpansions),
          VALKEYMODULE_CONFIG_DEFAULT, 1, static_cast<long long>(kCfMaxLayers),
          [](const char*, void*) -> long long { return static_cast<long long>(g_cfConfig.defaultMaxExpansions); },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            g_cfConfig.defaultMaxExpansions = static_cast<uint32_t>(val);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  return ValkeyModule_LoadConfigs(ctx);
}

}  // namespace

extern "C" GEMINI_MODULE_EXPORT int ValkeyModule_OnLoad(ValkeyModuleCtx* ctx,
                                                        ValkeyModuleString** /*argv*/, int argc) {
  if (ValkeyModule_Init(ctx, "GeminiBloom", GEMINI_MODULE_VERSION_NUM, VALKEYMODULE_APIVER_1) == VALKEYMODULE_ERR) {
    return VALKEYMODULE_ERR;
  }

  if (argc != 0) {
    ValkeyModule_Log(ctx, "warning", "Use GeminiBloom.* configuration instead of module arguments");
    return VALKEYMODULE_ERR;
  }

  if (RegisterBloomModuleConfigs(ctx) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  ValkeyModule_SetModuleOptions(
      ctx, VALKEYMODULE_OPTIONS_HANDLE_IO_ERRORS | VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION);

  // Data type name "MBbloom--" matches RedisBloom's wire format for RDB
  // interoperability. Module identity "GeminiBloom" is separate.
  ValkeyModuleTypeMethods tm = {};
  tm.version = VALKEYMODULE_TYPE_METHOD_VERSION;
  tm.rdb_load = RdbLoadBloom;
  tm.rdb_save = RdbSaveBloom;
  tm.aof_rewrite = AofRewriteBloom;
  tm.free = FreeBloom;
  tm.mem_usage2 = BloomMemUsage2;
  tm.digest = DigestBloom;
  tm.copy2 = CopyBloom2;
  tm.free_effort2 = FreeEffortBloom2;
  tm.defrag = DefragBloom;

  BloomType = ValkeyModule_CreateDataType(ctx, "MBbloom--", kCurrentEncVer, &tm);
  if (!BloomType) {
    ValkeyModule_Log(ctx, "warning", "Failed to register bloom filter data type");
    return VALKEYMODULE_ERR;
  }

  if (RegisterBloomCommands(ctx) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "Failed to register bloom filter commands");
    return VALKEYMODULE_ERR;
  }

  // Data type name "MBcuckoo-" follows the same naming convention as
  // "MBbloom--"; this is a private wire format (command-level compatibility
  // only, no byte-format compatibility with any external implementation).
  ValkeyModuleTypeMethods tm2 = {};
  tm2.version = VALKEYMODULE_TYPE_METHOD_VERSION;
  tm2.rdb_load = RdbLoadCuckoo;
  tm2.rdb_save = RdbSaveCuckoo;
  tm2.aof_rewrite = AofRewriteCuckoo;
  tm2.free = FreeCuckoo;
  tm2.mem_usage2 = CuckooMemUsage2;
  tm2.digest = DigestCuckoo;
  tm2.copy2 = CopyCuckoo2;
  tm2.free_effort2 = FreeEffortCuckoo2;
  tm2.defrag = DefragCuckoo;

  CuckooType = ValkeyModule_CreateDataType(ctx, "MBcuckoo-", kCfEncVerCurrent, &tm2);
  if (!CuckooType) {
    ValkeyModule_Log(ctx, "warning", "Failed to register cuckoo filter data type");
    return VALKEYMODULE_ERR;
  }

  if (RegisterCuckooCommands(ctx) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "Failed to register cuckoo filter commands");
    return VALKEYMODULE_ERR;
  }

  // Data type name "MBcms----" follows the same naming convention as
  // "MBbloom--"/"MBcuckoo-"; this is a private wire format (command-level
  // compatibility only, no byte-format compatibility with any external
  // implementation).
  ValkeyModuleTypeMethods tm3 = {};
  tm3.version = VALKEYMODULE_TYPE_METHOD_VERSION;
  tm3.rdb_load = RdbLoadCms;
  tm3.rdb_save = RdbSaveCms;
  tm3.aof_rewrite = AofRewriteCms;
  tm3.free = FreeCms;
  tm3.mem_usage2 = CmsMemUsage2;
  tm3.digest = DigestCms;
  tm3.copy2 = CopyCms2;
  tm3.free_effort2 = FreeEffortCms2;
  tm3.defrag = DefragCms;

  CmsType = ValkeyModule_CreateDataType(ctx, "MBcms----", kCmsEncVerCurrent, &tm3);
  if (!CmsType) {
    ValkeyModule_Log(ctx, "warning", "Failed to register count-min sketch data type");
    return VALKEYMODULE_ERR;
  }

  if (RegisterCmsCommands(ctx) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "Failed to register count-min sketch commands");
    return VALKEYMODULE_ERR;
  }

  // Data type name "MBtopk---" follows the same naming convention as
  // "MBbloom--"/"MBcuckoo-"/"MBcms----"; this is a private wire format
  // (command-level compatibility only, no byte-format compatibility with any
  // external implementation).
  ValkeyModuleTypeMethods tm4 = {};
  tm4.version = VALKEYMODULE_TYPE_METHOD_VERSION;
  tm4.rdb_load = RdbLoadTopk;
  tm4.rdb_save = RdbSaveTopk;
  tm4.aof_rewrite = AofRewriteTopk;
  tm4.free = FreeTopk;
  tm4.mem_usage2 = TopkMemUsage2;
  tm4.digest = DigestTopk;
  tm4.copy2 = CopyTopk2;
  tm4.free_effort2 = FreeEffortTopk2;
  tm4.defrag = DefragTopk;

  TopkType = ValkeyModule_CreateDataType(ctx, "MBtopk---", kTopkEncVerCurrent, &tm4);
  if (!TopkType) {
    ValkeyModule_Log(ctx, "warning", "Failed to register top-k data type");
    return VALKEYMODULE_ERR;
  }

  if (RegisterTopkCommands(ctx) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "Failed to register top-k commands");
    return VALKEYMODULE_ERR;
  }

  // Data type name "MBtdigest" follows the same naming convention as
  // "MBbloom--"/"MBcuckoo-"/"MBcms----"/"MBtopk---"; this is a private wire
  // format (command-level compatibility only, no byte-format compatibility
  // with any external implementation).
  ValkeyModuleTypeMethods tm5 = {};
  tm5.version = VALKEYMODULE_TYPE_METHOD_VERSION;
  tm5.rdb_load = RdbLoadTdigest;
  tm5.rdb_save = RdbSaveTdigest;
  tm5.aof_rewrite = AofRewriteTdigest;
  tm5.free = FreeTdigest;
  tm5.mem_usage2 = TdigestMemUsage2;
  tm5.digest = DigestTdigest;
  tm5.copy2 = CopyTdigest2;
  tm5.free_effort2 = FreeEffortTdigest2;
  tm5.defrag = DefragTdigest;

  TdigestType = ValkeyModule_CreateDataType(ctx, "MBtdigest", kTdigestEncVerCurrent, &tm5);
  if (!TdigestType) {
    ValkeyModule_Log(ctx, "warning", "Failed to register t-digest data type");
    return VALKEYMODULE_ERR;
  }

  if (RegisterTdigestCommands(ctx) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "Failed to register t-digest commands");
    return VALKEYMODULE_ERR;
  }

  ValkeyModule_RegisterInfoFunc(ctx, [](ValkeyModuleInfoCtx* ictx, int /*for_crash_report*/) {
    ValkeyModule_InfoAddSection(ictx, "config");
    AddGeminiVersionInfo(ictx);
    ValkeyModule_InfoAddFieldLongLong(ictx, "bf_rdb_version", kCurrentEncVer);
    ValkeyModule_InfoAddFieldLongLong(ictx, "cf_rdb_version", kCfEncVerCurrent);
    ValkeyModule_InfoAddFieldLongLong(ictx, "cf_fingerprint_bits", kCfSlotBytes * 8);
    ValkeyModule_InfoAddFieldLongLong(ictx, "cms_rdb_version", kCmsEncVerCurrent);
    ValkeyModule_InfoAddFieldLongLong(ictx, "topk_rdb_version", kTopkEncVerCurrent);
    ValkeyModule_InfoAddFieldLongLong(ictx, "tdigest_rdb_version", kTdigestEncVerCurrent);
    ValkeyModule_InfoAddFieldDouble(ictx, "bf_default_error_rate", g_bloomConfig.defaultErrorRate);
    ValkeyModule_InfoAddFieldULongLong(ictx, "bf_default_capacity", g_bloomConfig.defaultCapacity);
    ValkeyModule_InfoAddFieldULongLong(ictx, "bf_default_expansion", g_bloomConfig.defaultExpansion);
    ValkeyModule_InfoAddFieldULongLong(ictx, "cf_default_bucket_size", g_cfConfig.defaultBucketSize);
    ValkeyModule_InfoAddFieldULongLong(ictx, "cf_default_max_iterations", g_cfConfig.defaultMaxIterations);
    ValkeyModule_InfoAddFieldULongLong(ictx, "cf_default_expansion", g_cfConfig.defaultExpansion);
  });

  ValkeyModule_Log(ctx, "notice", "GeminiBloom v%s module loaded", GEMINI_MODULE_BUILD_STRING);
  return VALKEYMODULE_OK;
}
