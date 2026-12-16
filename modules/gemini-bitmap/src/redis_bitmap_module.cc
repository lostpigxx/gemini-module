extern "C" {
#include "redismodule.h"
}

#include <string>

#include "gemini_version.h"
#include "bitmap_commands.h"
#include "bitmap_simd.h"
#include "bitmap_type.h"

using namespace gemini_bitmap;

namespace {

RedisModuleCtx* g_info_query_ctx = nullptr;

struct ServerPersistenceSnapshot {
  bool valid = false;
  uint64_t rdb_saves = 0;
  uint64_t aof_rewrites = 0;
  uint64_t aof_rewrites_consecutive_failures = 0;
  std::string rdb_last_bgsave_status;
  std::string aof_last_bgrewrite_status;
};

ServerPersistenceSnapshot QueryServerPersistence() {
  ServerPersistenceSnapshot snap;
  if (!g_info_query_ctx || !RedisModule_GetServerInfo || !RedisModule_FreeServerInfo) {
    return snap;
  }
  RedisModuleServerInfoData* info = RedisModule_GetServerInfo(g_info_query_ctx, "persistence");
  if (!info) return snap;

  if (RedisModule_ServerInfoGetFieldUnsigned) {
    int err = 0;
    unsigned long long v = RedisModule_ServerInfoGetFieldUnsigned(info, "rdb_saves", &err);
    if (err == 0) {
      snap.rdb_saves = v;
      snap.valid = true;
    }
    err = 0;
    v = RedisModule_ServerInfoGetFieldUnsigned(info, "aof_rewrites", &err);
    if (err == 0) snap.aof_rewrites = v;
    err = 0;
    v = RedisModule_ServerInfoGetFieldUnsigned(info, "aof_rewrites_consecutive_failures", &err);
    if (err == 0) snap.aof_rewrites_consecutive_failures = v;
  }
  if (RedisModule_ServerInfoGetFieldC) {
    if (const char* s = RedisModule_ServerInfoGetFieldC(info, "rdb_last_bgsave_status")) {
      snap.rdb_last_bgsave_status = s;
    }
    if (const char* s = RedisModule_ServerInfoGetFieldC(info, "aof_last_bgrewrite_status")) {
      snap.aof_last_bgrewrite_status = s;
    }
  }
  RedisModule_FreeServerInfo(g_info_query_ctx, info);
  return snap;
}

}  // namespace

extern "C" int RedisModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** /*argv*/, int /*argc*/) {
  if (RedisModule_Init(ctx, "GeminiBitmap", GEMINI_MODULE_VERSION_NUM, REDISMODULE_APIVER_1) == REDISMODULE_ERR) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_SetModuleOptions) {
    RedisModule_SetModuleOptions(ctx, REDISMODULE_OPTIONS_HANDLE_IO_ERRORS |
                                      REDISMODULE_OPTION_NO_IMPLICIT_SIGNAL_MODIFIED);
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

  if (RedisModule_GetDetachedThreadSafeContext) {
    g_info_query_ctx = RedisModule_GetDetachedThreadSafeContext(ctx);
  }

  if (RedisModule_RegisterInfoFunc) {
    RedisModule_RegisterInfoFunc(ctx, [](RedisModuleInfoCtx* ictx, int for_crash_report) {
      const auto& m = GetBitmapMetrics();
      ServerPersistenceSnapshot persist;
      if (!for_crash_report) {
        persist = QueryServerPersistence();
      }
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
      RedisModule_InfoAddFieldULongLong(ictx, "rdb_saves", persist.valid ? persist.rdb_saves : 0);
      RedisModule_InfoAddFieldULongLong(ictx, "aof_rewrites", persist.valid ? persist.aof_rewrites : 0);
      if (persist.valid) {
        if (!persist.rdb_last_bgsave_status.empty()) {
          RedisModule_InfoAddFieldCString(ictx, "rdb_last_bgsave_status", persist.rdb_last_bgsave_status.c_str());
        }
        if (!persist.aof_last_bgrewrite_status.empty()) {
          RedisModule_InfoAddFieldCString(ictx, "aof_last_bgrewrite_status", persist.aof_last_bgrewrite_status.c_str());
        }
        RedisModule_InfoAddFieldULongLong(ictx, "aof_rewrites_consecutive_failures",
                                          persist.aof_rewrites_consecutive_failures);
      }
      RedisModule_InfoAddFieldULongLong(ictx, "rdb_keys_saved_in_process",
                                        m.rdb_keys_saved_in_process.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "aof_keys_rewritten_in_process",
                                        m.aof_keys_rewritten_in_process.load(std::memory_order_relaxed));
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

extern "C" int RedisModule_OnUnload(RedisModuleCtx* /*ctx*/) {
  if (g_info_query_ctx && RedisModule_FreeThreadSafeContext) {
    RedisModule_FreeThreadSafeContext(g_info_query_ctx);
    g_info_query_ctx = nullptr;
  }
  return REDISMODULE_OK;
}
