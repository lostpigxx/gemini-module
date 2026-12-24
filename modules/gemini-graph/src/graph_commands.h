#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#endif
extern "C" {
#include "valkeymodule.h"
}

#include "gemini_chunk_staging.h"

namespace gemini_graph {

int RegisterGraphCommands(ValkeyModuleCtx* ctx);
gemini::ChunkStagingTable<>& GetGraphChunkStaging();

}  // namespace gemini_graph
