#pragma once

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#define _JSON_CMD_API_DEFINED
#endif

extern "C" {
#include "redismodule.h"
}

#ifdef _JSON_CMD_API_DEFINED
#undef REDISMODULE_API
#undef _JSON_CMD_API_DEFINED
#endif

inline constexpr long long kDefaultJsonReplyLimit = 64LL << 20;
inline long long JsonReplyLimit = kDefaultJsonReplyLimit;

int RegisterJsonCommands(RedisModuleCtx* ctx);
