extern "C" {
#include "redismodule.h"
}

#include "gemini_version.h"
#include "json_commands.h"
#include "json_type.h"
#include "json_path.h"

#include <cstring>

// Data type identifiers (exactly 9 chars each, per Redis Module API).
//   Native:  independent operation, binary RDB format.
//   Compat:  matches RedisJSON's type name for cross-module RDB migration.
static constexpr const char* kTypeNameNative = "GmJsonDo-";
static constexpr const char* kTypeNameCompat = "ReJSON-RL";

extern "C" int RedisModule_OnLoad(RedisModuleCtx* ctx,
                                   RedisModuleString** argv, int argc) {
  if (RedisModule_Init(ctx, "GeminiJSON", GEMINI_MODULE_VERSION_NUM, REDISMODULE_APIVER_1) == REDISMODULE_ERR) {
    return REDISMODULE_ERR;
  }

  // Register native Redis 7 / Valkey 9 module config (supports CONFIG GET & CONFIG REWRITE).
  JsonCompatMode = false;
  if (RedisModule_RegisterBoolConfig && RedisModule_LoadConfigs) {
    if (RedisModule_RegisterBoolConfig(
            ctx, "compat-mode", 0, REDISMODULE_CONFIG_IMMUTABLE,
            [](const char*, void*) -> int { return JsonCompatMode ? 1 : 0; },
            [](const char*, int val, void*, RedisModuleString**) -> int {
              JsonCompatMode = (val != 0);
              return REDISMODULE_OK;
            },
            nullptr, nullptr) != REDISMODULE_OK) {
      return REDISMODULE_ERR;
    }
    if (RedisModule_RegisterNumericConfig(
            ctx, "max-reply-bytes", kDefaultJsonReplyLimit, REDISMODULE_CONFIG_MEMORY, 1, 1LL << 30,
            [](const char*, void*) -> long long { return JsonReplyLimit; },
            [](const char*, long long value, void*, RedisModuleString**) -> int {
              JsonReplyLimit = value;
              return REDISMODULE_OK;
            },
            nullptr, nullptr) != REDISMODULE_OK) return REDISMODULE_ERR;
    if (RedisModule_LoadConfigs(ctx) != REDISMODULE_OK) {
      return REDISMODULE_ERR;
    }
  }

  // Parse legacy module arguments: MODULE LOAD gemini_json.so [COMPAT]
  for (int i = 0; i < argc; i++) {
    size_t len;
    const char* arg = RedisModule_StringPtrLen(argv[i], &len);
    if (len == 6 && strncasecmp(arg, "COMPAT", 6) == 0) {
      JsonCompatMode = true;
    }
  }

  if (RedisModule_SetModuleOptions) {
    RedisModule_SetModuleOptions(
        ctx, REDISMODULE_OPTIONS_HANDLE_IO_ERRORS |
                 REDISMODULE_OPTION_NO_IMPLICIT_SIGNAL_MODIFIED);
  }

  const char* type_name = JsonCompatMode ? kTypeNameCompat : kTypeNameNative;
  int encver = JsonCompatMode ? kJsonEncVerMax : kJsonEncVerBinary;

  RedisModuleTypeMethods tm = {};
  tm.version = REDISMODULE_TYPE_METHOD_VERSION;
  tm.rdb_load = RdbLoadJson;
  tm.rdb_save = RdbSaveJson;
  tm.aof_rewrite = AofRewriteJson;
  tm.free = FreeJson;
  tm.mem_usage = JsonMemUsage;
  tm.digest = DigestJson;
  tm.copy2 = CopyJson2;
  tm.free_effort2 = FreeEffortJson2;
  tm.defrag = DefragJson;

  JsonModuleType = RedisModule_CreateDataType(ctx, type_name, encver, &tm);
  if (!JsonModuleType) {
    RedisModule_Log(ctx, "warning", "Failed to register JSON data type '%s'", type_name);
    return REDISMODULE_ERR;
  }

  tm.rdb_save = RdbSaveAlternateJson;
  const char* alternate = JsonCompatMode ? kTypeNameNative : kTypeNameCompat;
  JsonAlternateType = RedisModule_CreateDataType(ctx, alternate,
                                                JsonCompatMode ? kJsonEncVerBinary : kJsonEncVerCompat, &tm);
  if (!JsonAlternateType) {
    RedisModule_Log(ctx, "warning", "Failed to register alternate JSON data type '%s'", alternate);
    return REDISMODULE_ERR;
  }

  if (RegisterJsonCommands(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to register JSON commands");
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterInfoFunc) {
    RedisModule_RegisterInfoFunc(ctx, [](RedisModuleInfoCtx* ictx, int /*for_crash_report*/) {
      RedisModule_InfoAddSection(ictx, "jsonpath");
      RedisModule_InfoAddFieldLongLong(ictx, "compiled_regex_count", JsonRegexCount());
      RedisModule_InfoAddFieldLongLong(ictx, "compiled_regex_bytes_estimate", JsonRegexBytesEstimate());
      RedisModule_InfoAddSection(ictx, "config");
      RedisModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
      RedisModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
      RedisModule_InfoAddFieldLongLong(ictx, "compat_mode", JsonCompatMode ? 1 : 0);
      RedisModule_InfoAddFieldCString(ictx, "rdb_format", JsonCompatMode ? "text" : "binary");
    });
  }

  if (JsonCompatMode) {
    RedisModule_Log(ctx, "notice",
      "GeminiJSON v%s loaded in COMPAT mode (type=%s, RDB=text) — "
      "existing native keys retain their original type", GEMINI_MODULE_VERSION_STRING, type_name);
  } else {
    RedisModule_Log(ctx, "notice",
      "GeminiJSON v%s loaded in native mode (type=%s, RDB=binary)", GEMINI_MODULE_VERSION_STRING, type_name);
  }
  return REDISMODULE_OK;
}

// Native Valkey 8/9 entrypoint (eliminates "Legacy Redis Module" notice).
// ValkeyModuleCtx/ValkeyModuleString are ABI-identical to RedisModule types.
extern "C" int ValkeyModule_OnLoad(RedisModuleCtx* ctx,
                                    RedisModuleString** argv, int argc) {
  return RedisModule_OnLoad(ctx, argv, argc);
}
