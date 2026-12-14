#pragma once

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#endif
extern "C" {
#include "redismodule.h"
}

namespace gemini_queue {

int RegisterQueueCommands(RedisModuleCtx* ctx);
void ClearQueueChunkStaging(int dbnum);
void SwapQueueChunkStaging(int db1, int db2);

}  // namespace gemini_queue
