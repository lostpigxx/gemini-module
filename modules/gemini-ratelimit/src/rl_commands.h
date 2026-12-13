#pragma once

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#endif
extern "C" {
#include "redismodule.h"
}

namespace gemini_ratelimit {

int RegisterRateLimitCommands(RedisModuleCtx* ctx);
void DiscardRateLimitChunks(uint64_t client);
void ClearRateLimitChunkStaging(int dbnum);
void SwapRateLimitChunkStaging(int db1, int db2);

}  // namespace gemini_ratelimit
