extern "C" {
#include "valkeymodule.h"
}

#include "gemini_export.h"
#include "gemini_version.h"
#include "json_commands.h"
#include "json_type.h"
#include "json_path.h"

// Data type identifiers (exactly 9 chars each, per Valkey Module API).
//   Native:  independent operation, binary RDB format.
//   Compat:  matches RedisJSON's type name for cross-module RDB migration.
static constexpr const char* kTypeNameNative = "GmJsonDo-";
static constexpr const char* kTypeNameCompat = "ReJSON-RL";

extern "C" GEMINI_MODULE_EXPORT int ValkeyModule_OnLoad(ValkeyModuleCtx* ctx,
                                                        ValkeyModuleString** /*argv*/, int argc) {
  if (ValkeyModule_Init(ctx, "GeminiJSON", GEMINI_MODULE_VERSION_NUM, VALKEYMODULE_APIVER_1) == VALKEYMODULE_ERR) {
    return VALKEYMODULE_ERR;
  }

  if (argc != 0) {
    ValkeyModule_Log(ctx, "warning", "Use GeminiJSON.compat-mode instead of module arguments");
    return VALKEYMODULE_ERR;
  }

  // Register native Valkey 9 module config (supports CONFIG GET & CONFIG REWRITE).
  JsonCompatMode = false;
  if (ValkeyModule_RegisterBoolConfig(
          ctx, "compat-mode", 0, VALKEYMODULE_CONFIG_IMMUTABLE,
          [](const char*, void*) -> int { return JsonCompatMode ? 1 : 0; },
          [](const char*, int val, void*, ValkeyModuleString**) -> int {
            JsonCompatMode = (val != 0);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (ValkeyModule_RegisterNumericConfig(
          ctx, "max-reply-bytes", kDefaultJsonReplyLimit, VALKEYMODULE_CONFIG_MEMORY, 1, 1LL << 30,
          [](const char*, void*) -> long long { return JsonReplyLimit; },
          [](const char*, long long value, void*, ValkeyModuleString**) -> int {
            JsonReplyLimit = value;
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) return VALKEYMODULE_ERR;
  if (ValkeyModule_LoadConfigs(ctx) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  ValkeyModule_SetModuleOptions(
      ctx, VALKEYMODULE_OPTIONS_HANDLE_IO_ERRORS |
               VALKEYMODULE_OPTION_NO_IMPLICIT_SIGNAL_MODIFIED |
               VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION);

  const char* type_name = JsonCompatMode ? kTypeNameCompat : kTypeNameNative;
  int encver = JsonCompatMode ? kJsonEncVerCompat : kJsonEncVerBinary;

  ValkeyModuleTypeMethods tm = {};
  tm.version = VALKEYMODULE_TYPE_METHOD_VERSION;
  tm.rdb_load = RdbLoadJson;
  tm.rdb_save = RdbSaveJson;
  tm.aof_rewrite = AofRewriteJson;
  tm.free = FreeJson;
  tm.mem_usage = JsonMemUsage;
  tm.digest = DigestJson;
  tm.copy2 = CopyJson2;
  tm.free_effort2 = FreeEffortJson2;
  tm.defrag = DefragJson;

  JsonModuleType = ValkeyModule_CreateDataType(ctx, type_name, encver, &tm);
  if (!JsonModuleType) {
    ValkeyModule_Log(ctx, "warning", "Failed to register JSON data type '%s'", type_name);
    return VALKEYMODULE_ERR;
  }

  tm.rdb_save = RdbSaveAlternateJson;
  const char* alternate = JsonCompatMode ? kTypeNameNative : kTypeNameCompat;
  JsonAlternateType = ValkeyModule_CreateDataType(ctx, alternate,
                                                JsonCompatMode ? kJsonEncVerBinary : kJsonEncVerCompat, &tm);
  if (!JsonAlternateType) {
    ValkeyModule_Log(ctx, "warning", "Failed to register alternate JSON data type '%s'", alternate);
    return VALKEYMODULE_ERR;
  }

  if (RegisterJsonCommands(ctx) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "Failed to register JSON commands");
    return VALKEYMODULE_ERR;
  }

  ValkeyModule_RegisterInfoFunc(ctx, [](ValkeyModuleInfoCtx* ictx, int /*for_crash_report*/) {
    ValkeyModule_InfoAddSection(ictx, "jsonpath");
    ValkeyModule_InfoAddFieldLongLong(ictx, "compiled_regex_count", JsonRegexCount());
    ValkeyModule_InfoAddFieldLongLong(ictx, "compiled_regex_bytes_estimate", JsonRegexBytesEstimate());
    ValkeyModule_InfoAddSection(ictx, "config");
    AddGeminiVersionInfo(ictx);
    ValkeyModule_InfoAddFieldLongLong(ictx, "binary_rdb_version", kJsonEncVerBinary);
    ValkeyModule_InfoAddFieldLongLong(ictx, "compat_rdb_version", kJsonEncVerCompat);
    ValkeyModule_InfoAddFieldLongLong(ictx, "compat_mode", JsonCompatMode ? 1 : 0);
    ValkeyModule_InfoAddFieldCString(ictx, "rdb_format", JsonCompatMode ? "text" : "binary");
  });

  if (JsonCompatMode) {
    ValkeyModule_Log(ctx, "notice",
                     "GeminiJSON v%s loaded in COMPAT mode (type=%s, RDB=text) — "
                     "existing native keys retain their original type",
                     GEMINI_MODULE_BUILD_STRING, type_name);
  } else {
    ValkeyModule_Log(ctx, "notice", "GeminiJSON v%s loaded in native mode (type=%s, RDB=binary)",
                     GEMINI_MODULE_BUILD_STRING, type_name);
  }
  return VALKEYMODULE_OK;
}
