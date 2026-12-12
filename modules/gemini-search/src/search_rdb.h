#pragma once

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#define _SEARCH_RDB_API_DEFINED
#endif

extern "C" {
#include "redismodule.h"
}

#ifdef _SEARCH_RDB_API_DEFINED
#undef REDISMODULE_API
#undef _SEARCH_RDB_API_DEFINED
#endif

#include <cstdint>

extern RedisModuleType* SearchModuleType;

constexpr int kSearchEncVer = 15;
constexpr uint64_t kSearchAuxEncVer = 3;

void* RdbLoadSearch(RedisModuleIO* rdb, int encver);
void RdbSaveSearch(RedisModuleIO* rdb, void* value);
void AofRewriteSearch(RedisModuleIO* aof, RedisModuleString* key, void* value);
void FreeSearch(void* value);
void FinishLegacySearchLoad(RedisModuleCtx* ctx);
size_t SearchMemUsage(const void* value);
size_t SearchMemUsage2(RedisModuleKeyOptCtx* ctx, const void* value, size_t sample_size);
void DigestSearch(RedisModuleDigest* digest, void* value);
void* CopySearch2(RedisModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortSearch2(RedisModuleKeyOptCtx* ctx, const void* value);
int DefragSearch(RedisModuleDefragCtx* ctx, RedisModuleString* key, void** value);
void AuxSaveSearch(RedisModuleIO* rdb, int when);
int AuxLoadSearch(RedisModuleIO* rdb, int encver, int when);
