#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _TOPK_RDB_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _TOPK_RDB_API_DEFINED
#undef VALKEYMODULE_API
#undef _TOPK_RDB_API_DEFINED
#endif

#include <cstddef>
#include <cstdint>

extern ValkeyModuleType* TopkType;

// Private RDB encoding. The trailing RNG state keeps HeavyKeeper decay
// deterministic across replication, migration and restore.
constexpr int kTopkEncVerCurrent = 2;

// Redis Module type callbacks
void* RdbLoadTopk(ValkeyModuleIO* rdb, int encver);
void RdbSaveTopk(ValkeyModuleIO* rdb, void* value);
void AofRewriteTopk(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value);
void FreeTopk(void* value);
size_t TopkMemUsage(const void* value);
size_t TopkMemUsage2(ValkeyModuleKeyOptCtx* ctx, const void* value, size_t sample_size);
void DigestTopk(ValkeyModuleDigest* digest, void* value);
void* CopyTopk2(ValkeyModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortTopk2(ValkeyModuleKeyOptCtx* ctx, const void* value);
int DefragTopk(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* key, void** value);

// --- LOADCHUNK wire format (private, single-shot, AOF-only) ---
// Not exposed via SCANDUMP — Top-K has no public incremental-serialization
// command (confirmed against redis.io command docs). TOPK.LOADCHUNK exists
// solely so AOF rewrite can replay a complete sketch in one command.
size_t TopkComputeChunkSize(const class TopkSketch& sketch);
size_t TopkSerializeChunk(const TopkSketch& sketch, void* output);
TopkSketch* TopkDeserializeChunk(const void* data, size_t length);

// Multi-chunk AOF wire helpers for large Top-K sketches (> 32 MiB).
constexpr size_t kTopkAofChunkBytes = 32u * 1024u * 1024u;
size_t TopkComputeMetaSize(const TopkSketch& sketch);
size_t TopkSerializeMeta(const TopkSketch& sketch, void* output);
TopkSketch* TopkDeserializeMeta(const void* data, size_t length);
bool TopkApplyCellSlice(TopkSketch& sketch, size_t byteOffset, const void* data, size_t length);
