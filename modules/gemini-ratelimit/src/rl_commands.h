#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#endif
extern "C" {
#include "valkeymodule.h"
}

namespace gemini_ratelimit {

int RegisterRateLimitCommands(ValkeyModuleCtx* ctx);
void DiscardRateLimitChunks(uint64_t client);
void ClearRateLimitChunkStaging(int dbnum);
void ClearRateLimitChunkStagingForSlotRanges(const ValkeyModuleSlotRange* ranges, uint32_t count);
void SwapRateLimitChunkStaging(int db1, int db2);

}  // namespace gemini_ratelimit
