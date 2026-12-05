extern "C" {
#include "redismodule.h"
}

#include "bitmap_commands.h"
#include "bitmap_type.h"

using namespace gemini_bitmap;

extern "C" int RedisModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** /*argv*/, int /*argc*/) {
  if (RedisModule_Init(ctx, "GeminiBitmap", 1, REDISMODULE_APIVER_1) == REDISMODULE_ERR) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_SetModuleOptions) {
    RedisModule_SetModuleOptions(ctx, REDISMODULE_OPTIONS_HANDLE_IO_ERRORS);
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
      RedisModule_InfoAddSection(ictx, "info");
      RedisModule_InfoAddFieldCString(ictx, "type", kBitmapTypeName);
      RedisModule_InfoAddFieldLongLong(ictx, "rdb_version", kBitmapRdbEncVer);
      RedisModule_InfoAddFieldCString(ictx, "bit_width", "64-bit adaptive");
    });
  }

  RedisModule_Log(ctx, "notice", "GeminiBitmap loaded (type=%s, RDB=v%d, 64-bit adaptive Roaring)",
                  kBitmapTypeName, kBitmapRdbEncVer);
  return REDISMODULE_OK;
}

// Native Valkey 8/9 entrypoint (eliminates "Legacy Redis Module" notice).
extern "C" int ValkeyModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return RedisModule_OnLoad(ctx, argv, argc);
}
