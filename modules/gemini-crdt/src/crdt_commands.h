#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#endif
extern "C" {
#include "valkeymodule.h"
}

namespace gemini_crdt {

int RegisterCrdtCommands(ValkeyModuleCtx* ctx);

// CRDT.LOADCHUNK staging area: lives for one loading process or slot import job.
void ClearCrdtChunkStaging(int dbnum);  // dbnum < 0 clears every database
// Clears staged keys whose cluster hash slot falls in any inclusive [start, end] range.
// Returns the number of incomplete staged keys removed.
size_t ClearCrdtChunkStagingForSlotRanges(const std::pair<int, int>* ranges, size_t count);
void SwapCrdtChunkStaging(int db1, int db2);
size_t CrdtChunkStagingKeys();

}  // namespace gemini_crdt
