#pragma once

#include <cstddef>
#include <cstdint>

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#endif
extern "C" {
#include "redismodule.h"
}

namespace gemini_crdt {

int RegisterCrdtCommands(RedisModuleCtx* ctx);

// CRDT.LOADCHUNK staging area: lives for one loading process only.
void ClearCrdtChunkStaging(int dbnum);  // dbnum < 0 clears every database
void SwapCrdtChunkStaging(int db1, int db2);
size_t CrdtChunkStagingKeys();

}  // namespace gemini_crdt
