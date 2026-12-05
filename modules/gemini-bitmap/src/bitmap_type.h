#pragma once

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#define _BITMAP_TYPE_API_DEFINED
#endif

extern "C" {
#include "redismodule.h"
}

#ifdef _BITMAP_TYPE_API_DEFINED
#undef REDISMODULE_API
#undef _BITMAP_TYPE_API_DEFINED
#endif

#include <cstddef>

namespace gemini_bitmap {

constexpr const char* kBitmapTypeName = "GmBitmap-";
constexpr int kBitmapRdbEncVer = 1;

extern RedisModuleType* BitmapModuleType;

void* RdbLoadBitmap(RedisModuleIO* rdb, int encver);
void RdbSaveBitmap(RedisModuleIO* rdb, void* value);
void AofRewriteBitmap(RedisModuleIO* aof, RedisModuleString* key, void* value);
void FreeBitmap(void* value);
size_t BitmapMemUsage2(RedisModuleKeyOptCtx* ctx, const void* value, size_t sample_size);
void DigestBitmap(RedisModuleDigest* digest, void* value);
void* CopyBitmap2(RedisModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortBitmap2(RedisModuleKeyOptCtx* ctx, const void* value);
int DefragBitmap(RedisModuleDefragCtx* ctx, RedisModuleString* key, void** value);

}  // namespace gemini_bitmap
