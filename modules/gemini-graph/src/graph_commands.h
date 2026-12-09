#pragma once

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#endif
extern "C" {
#include "redismodule.h"
}

namespace gemini_graph {

int RegisterGraphCommands(RedisModuleCtx* ctx);
void ClearGraphChunkStaging(int dbid);
void SwapGraphChunkStaging(int db1, int db2);

}  // namespace gemini_graph
