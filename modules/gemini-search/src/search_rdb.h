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

constexpr int kSearchEncVer = 15;
constexpr uint64_t kSearchAuxEncVer = 6;

void AuxSaveSearch(RedisModuleIO* rdb, int when);
int AuxLoadSearch(RedisModuleIO* rdb, int encver, int when);
