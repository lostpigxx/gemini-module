#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _BF_RDB_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _BF_RDB_API_DEFINED
#undef VALKEYMODULE_API
#undef _BF_RDB_API_DEFINED
#endif

#include <cstddef>
#include <cstdint>
#include <utility>

extern ValkeyModuleType* BloomType;

// RDB encoding version history (wire-format protocol versions, required for
// reading RDB files produced by any compatible bloom filter implementation):
//   encver 2: added BloomFlags field
//   encver 4: added expansion factor field
constexpr int kEncVerWithFlags = 2;
constexpr int kEncVerWithExpansion = 4;
constexpr int kCurrentEncVer = 4;

// Typed wrapper around ValkeyModuleIO for serialization.
// Encapsulates the Redis Module API calls behind a clean C++ interface,
// eliminating direct ValkeyModule_Save*/Load* call sequences.
class RdbWriter {
public:
  explicit RdbWriter(ValkeyModuleIO* io) : io_(io) {}
  void PutUint(uint64_t v);
  void PutFloat(double v);
  void PutBlob(const uint8_t* data, uint64_t len);
private:
  ValkeyModuleIO* io_;
};

class RdbReader {
public:
  explicit RdbReader(ValkeyModuleIO* io) : io_(io) {}
  uint64_t GetUint();
  double GetFloat();
  // Returns (buffer, length). Caller owns the buffer via ValkeyModule_Free.
  std::pair<char*, size_t> GetBlob();
  bool Ok() const { return ok_; }
private:
  ValkeyModuleIO* io_;
  bool ok_ = true;
};

// Redis Module type callbacks
void* RdbLoadBloom(ValkeyModuleIO* rdb, int encver);
void RdbSaveBloom(ValkeyModuleIO* rdb, void* value);
void AofRewriteBloom(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value);
void FreeBloom(void* value);
size_t BloomMemUsage(const void* value);
size_t BloomMemUsage2(ValkeyModuleKeyOptCtx* ctx, const void* value, size_t sample_size);
void DigestBloom(ValkeyModuleDigest* digest, void* value);
void* CopyBloom2(ValkeyModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortBloom2(ValkeyModuleKeyOptCtx* ctx, const void* value);
int DefragBloom(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* key, void** value);
