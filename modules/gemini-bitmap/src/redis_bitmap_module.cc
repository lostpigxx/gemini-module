extern "C" {
#include "redismodule.h"
}

#include "gemini_version.h"
#include "bitmap_commands.h"
#include "bitmap_simd.h"
#include "bitmap_type.h"

using namespace gemini_bitmap;

extern "C" int RedisModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** /*argv*/, int /*argc*/) {
  if (RedisModule_Init(ctx, "GeminiBitmap", GEMINI_MODULE_VERSION_NUM, REDISMODULE_APIVER_1) == REDISMODULE_ERR) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_SetModuleOptions) {
    RedisModule_SetModuleOptions(ctx, REDISMODULE_OPTIONS_HANDLE_IO_ERRORS);
  }

  if (RedisModule_RegisterNumericConfig && RedisModule_RegisterBoolConfig &&
      RedisModule_LoadConfigs) {
    if (RedisModule_RegisterNumericConfig(
            ctx, "aof-chunk-bytes", 65536, REDISMODULE_CONFIG_DEFAULT | REDISMODULE_CONFIG_MEMORY,
            4096, 16 * 1024 * 1024,
            [](const char*, void*) -> long long {
              return static_cast<long long>(GetBitmapConfig().aof_chunk_bytes.load(std::memory_order_relaxed));
            },
            [](const char*, long long val, void*, RedisModuleString**) -> int {
              GetBitmapConfig().aof_chunk_bytes.store(static_cast<size_t>(val), std::memory_order_relaxed);
              return REDISMODULE_OK;
            },
            nullptr, nullptr) != REDISMODULE_OK) {
      return REDISMODULE_ERR;
    }
    if (RedisModule_RegisterBoolConfig(
            ctx, "auto-optimize-on-op", 0, REDISMODULE_CONFIG_DEFAULT,
            [](const char*, void*) -> int {
              return GetBitmapConfig().auto_optimize_on_op.load(std::memory_order_relaxed) ? 1 : 0;
            },
            [](const char*, int val, void*, RedisModuleString**) -> int {
              GetBitmapConfig().auto_optimize_on_op.store(val != 0, std::memory_order_relaxed);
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
  tm.rdb_load = RdbLoadBitmap;
  tm.rdb_save = RdbSaveBitmap;
  tm.aof_rewrite = AofRewriteBitmap;
  tm.free = FreeBitmap;
  tm.mem_usage2 = BitmapMemUsage2;
  tm.digest = DigestBitmap;
  tm.copy2 = CopyBitmap2;
  tm.free_effort2 = FreeEffortBitmap2;
  tm.defrag = DefragBitmap;

  BitmapModuleType = RedisModule_CreateDataType(ctx, kBitmapTypeName, kBitmapRdbEncVer, &tm);
  if (!BitmapModuleType) {
    RedisModule_Log(ctx, "warning", "Failed to register Bitmap data type '%s'", kBitmapTypeName);
    return REDISMODULE_ERR;
  }

  if (RegisterBitmapCommands(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to register Bitmap commands");
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterInfoFunc) {
    RedisModule_RegisterInfoFunc(ctx, [](RedisModuleInfoCtx* ictx, int /*for_crash_report*/) {
      const auto& m = GetBitmapMetrics();
      RedisModule_InfoAddSection(ictx, "info");
      RedisModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
      RedisModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
      RedisModule_InfoAddFieldCString(ictx, "type", kBitmapTypeName);
      RedisModule_InfoAddFieldLongLong(ictx, "rdb_version", kBitmapRdbEncVer);
      RedisModule_InfoAddFieldCString(ictx, "bit_width", "64-bit adaptive");
      RedisModule_InfoAddFieldCString(ictx, "simd_backend", BitmapSimdBackendName());
      RedisModule_InfoAddFieldULongLong(ictx, "ops_executed", m.ops_executed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "opcards_executed", m.opcards_executed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "optimizes_executed", m.optimizes_executed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "imports_executed", m.imports_executed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "exports_executed", m.exports_executed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "loadchunks_executed", m.loadchunks_executed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "rdb_loads", m.rdb_loads.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "rdb_saves", m.rdb_saves.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "aof_rewrites", m.aof_rewrites.load(std::memory_order_relaxed));
    });
  }

  RedisModule_Log(ctx, "notice", "GeminiBitmap v%s loaded (type=%s, RDB=v%d, 64-bit adaptive Roaring, simd=%s)",
                  GEMINI_MODULE_VERSION_STRING, kBitmapTypeName, kBitmapRdbEncVer, BitmapSimdBackendName());
  return REDISMODULE_OK;
}

// Native Valkey 8/9 entrypoint (eliminates "Legacy Redis Module" notice).
extern "C" int ValkeyModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return RedisModule_OnLoad(ctx, argv, argc);
}
