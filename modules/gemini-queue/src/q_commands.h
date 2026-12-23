#pragma once

#include <cstdint>

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#endif
extern "C" {
#include "valkeymodule.h"
}

namespace gemini_queue {

int RegisterQueueCommands(ValkeyModuleCtx* ctx);
void ClearQueueChunkStaging(int dbnum);
void ClearQueueChunkStagingForSlotRanges(const ValkeyModuleSlotRange* ranges, uint32_t count);
void SwapQueueChunkStaging(int db1, int db2);
void PruneStaleQueueChunkStaging(int64_t now_ms);
void ResetLastTickWork();
uint32_t ConsumeLastTickWork();

}  // namespace gemini_queue
