#pragma once

#include <cstdint>

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#endif
extern "C" {
#include "valkeymodule.h"
}

#include "gemini_chunk_staging.h"

namespace gemini_queue {

int RegisterQueueCommands(ValkeyModuleCtx* ctx);
gemini::ChunkStagingTable<>& GetQueueChunkStaging();
void PruneStaleQueueChunkStaging(int64_t now_ms);
void ResetLastTickWork();
uint32_t ConsumeLastTickWork();

}  // namespace gemini_queue
