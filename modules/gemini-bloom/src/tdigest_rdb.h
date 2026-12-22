#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _TDIGEST_RDB_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _TDIGEST_RDB_API_DEFINED
#undef VALKEYMODULE_API
#undef _TDIGEST_RDB_API_DEFINED
#endif

#include <cstddef>
#include <cstdint>

extern ValkeyModuleType* TdigestType;

// RDB encoding version. This is a private wire format (command-level
// compatibility only, per project decision — no byte-format compatibility
// with any external T-Digest implementation is required).
constexpr int kTdigestEncVerCurrent = 1;

// Redis Module type callbacks
void* RdbLoadTdigest(ValkeyModuleIO* rdb, int encver);
void RdbSaveTdigest(ValkeyModuleIO* rdb, void* value);
void AofRewriteTdigest(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value);
void FreeTdigest(void* value);
size_t TdigestMemUsage(const void* value);
size_t TdigestMemUsage2(ValkeyModuleKeyOptCtx* ctx, const void* value, size_t sample_size);
void DigestTdigest(ValkeyModuleDigest* digest, void* value);
void* CopyTdigest2(ValkeyModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortTdigest2(ValkeyModuleKeyOptCtx* ctx, const void* value);
int DefragTdigest(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* key, void** value);

// --- LOADCHUNK wire format (private, single-shot, AOF-only) ---
// Not exposed via SCANDUMP — T-Digest has no public incremental-serialization
// command (confirmed against redis.io command docs). TDIGEST.LOADCHUNK
// exists solely so AOF rewrite can replay a complete sketch in one command.
size_t TdigestComputeChunkSize(const class TdigestSketch& sketch);
size_t TdigestSerializeChunk(const TdigestSketch& sketch, void* output);
TdigestSketch* TdigestDeserializeChunk(const void* data, size_t length);
