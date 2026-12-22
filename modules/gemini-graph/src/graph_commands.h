#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#endif
extern "C" {
#include "valkeymodule.h"
}

namespace gemini_graph {

int RegisterGraphCommands(ValkeyModuleCtx* ctx);
void ClearGraphChunkStaging(int dbid);
void ClearGraphChunkStagingForSlotRanges(const ValkeyModuleSlotRange* ranges, uint32_t count);
void SwapGraphChunkStaging(int db1, int db2);

}  // namespace gemini_graph
