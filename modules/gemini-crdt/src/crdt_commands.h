#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#endif
extern "C" {
#include "valkeymodule.h"
}

#include "gemini_chunk_staging.h"

namespace gemini_crdt {

int RegisterCrdtCommands(ValkeyModuleCtx* ctx);

// CRDT.LOADCHUNK staging area: lives for one loading process or slot import job.
gemini::ChunkStagingTable<>& GetCrdtChunkStaging();

}  // namespace gemini_crdt
