#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _BITMAP_TYPE_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _BITMAP_TYPE_API_DEFINED
#undef VALKEYMODULE_API
#undef _BITMAP_TYPE_API_DEFINED
#endif

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace gemini_bitmap {

constexpr const char* kBitmapTypeName = "GmBitmap-";
constexpr int kBitmapRdbEncVer = 1;

struct BitmapModuleMetrics {
  std::atomic<uint64_t> ops_executed{0};
  std::atomic<uint64_t> opcards_executed{0};
  std::atomic<uint64_t> optimizes_executed{0};
  std::atomic<uint64_t> imports_executed{0};
  std::atomic<uint64_t> exports_executed{0};
  std::atomic<uint64_t> loadchunks_executed{0};
  std::atomic<uint64_t> rdb_loads{0};
  // Per-key serialization callbacks executed in the current process only
  // (e.g. foreground SAVE, DUMP/MIGRATE; forked child BGSAVE/BGREWRITEAOF updates do not propagate).
  std::atomic<uint64_t> rdb_keys_saved_in_process{0};
  std::atomic<uint64_t> aof_keys_rewritten_in_process{0};
};

struct BitmapModuleConfig {
  std::atomic<size_t> aof_chunk_bytes{65536};
  std::atomic<bool> auto_optimize_on_op{false};
};

BitmapModuleConfig& GetBitmapConfig();
BitmapModuleMetrics& GetBitmapMetrics();

extern ValkeyModuleType* BitmapModuleType;

void* RdbLoadBitmap(ValkeyModuleIO* rdb, int encver);
void RdbSaveBitmap(ValkeyModuleIO* rdb, void* value);
void AofRewriteBitmap(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value);
void FreeBitmap(void* value);
size_t BitmapMemUsage2(ValkeyModuleKeyOptCtx* ctx, const void* value, size_t sample_size);
void DigestBitmap(ValkeyModuleDigest* digest, void* value);
void* CopyBitmap2(ValkeyModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortBitmap2(ValkeyModuleKeyOptCtx* ctx, const void* value);
int DefragBitmap(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* key, void** value);

}  // namespace gemini_bitmap
