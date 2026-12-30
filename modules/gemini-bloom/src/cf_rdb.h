#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _CF_RDB_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _CF_RDB_API_DEFINED
#undef VALKEYMODULE_API
#undef _CF_RDB_API_DEFINED
#endif

#include <cstddef>
#include <cstdint>

extern ValkeyModuleType* CuckooType;

// RDB encoding version. This is a private wire format (command-level
// compatibility only, per project decision — no byte-format compatibility
// with any external cuckoo filter implementation is required).
// v1 stored only the low byte. Rebuild from source data before upgrade.
constexpr int kCfEncVerCurrent = 2;

// Redis Module type callbacks
void* RdbLoadCuckoo(ValkeyModuleIO* rdb, int encver);
void RdbSaveCuckoo(ValkeyModuleIO* rdb, void* value);
void AofRewriteCuckoo(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value);
void FreeCuckoo(void* value);
size_t CuckooMemUsage(const void* value);
size_t CuckooMemUsage2(ValkeyModuleKeyOptCtx* ctx, const void* value, size_t sample_size);
void DigestCuckoo(ValkeyModuleDigest* digest, void* value);
void* CopyCuckoo2(ValkeyModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortCuckoo2(ValkeyModuleKeyOptCtx* ctx, const void* value);
int DefragCuckoo(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* key, void** value);

// --- SCANDUMP / LOADCHUNK wire format ---
// Private cursor protocol, structurally similar to BF.SCANDUMP/BF.LOADCHUNK
// but independently formatted (no byte-format compatibility requirement).
// The extra field also makes every v2 header length distinct from v1.
// Like the other packed header fields, the marker uses native endianness.
constexpr uint32_t kCfWireFormat = 0x32464347u;  // GCF2 on little-endian systems
#pragma pack(push, 1)
struct CfWireHeader {
  uint32_t format = kCfWireFormat;
  uint64_t totalItems;
  uint64_t totalDeleted;
  uint32_t numLayers;
  uint32_t bucketSize;
  uint32_t maxIterations;
  uint32_t expansion;
  uint32_t maxExpansions;
};

struct CfWireLayerMeta {
  uint64_t numBuckets;
  uint64_t dataSize;
};
#pragma pack(pop)

size_t CfComputeHeaderSize(const class CuckooChain& chain);
size_t CfSerializeHeader(const class CuckooChain& chain, void* output);
CuckooChain* CfDeserializeHeader(const void* data, size_t length);
