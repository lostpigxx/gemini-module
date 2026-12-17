#pragma once

#include <cstdint>
#include <string_view>

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#endif
extern "C" {
#include "redismodule.h"
}

namespace gemini_queue {

void TrackQueueKey(int db_id, std::string_view key, int64_t next_wake_ms, uint32_t terminals);
void UntrackQueueKey(int db_id, std::string_view key);
void ClearTrackedQueues(int db_id);
void SwapTrackedQueues(int db1, int db2);

void StartQueueTimer(RedisModuleCtx* ctx);

}  // namespace gemini_queue
