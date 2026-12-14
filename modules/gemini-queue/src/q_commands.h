#pragma once

#include <cstdint>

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
void PruneStaleQueueChunkStaging(int64_t now_ms);
void ResetLastTickWork();
uint32_t ConsumeLastTickWork();

}  // namespace gemini_queue
