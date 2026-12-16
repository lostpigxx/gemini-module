#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "roaring_bitmap.h"

namespace gemini_bitmap {

constexpr uint32_t kBitmapWireMagic = 0x4D424D47U;  // "GMBM" little-endian
constexpr uint8_t kBitmapWireVersion = 1;
constexpr uint8_t kBitmapWireVersionV2 = 2;         // 64-bit num_shards header (supports up to 2^32 shards)
constexpr uint64_t kMaxBitmapShards = (1ULL << 32);
constexpr size_t kMaxAofChunkBytes = 65536;  // 64 KB per RB.LOADCHUNK

// Compute total shard count (0 .. 2^32) without 32-bit wraparound.
inline uint64_t ComputeTotalShardCount(bool has_low_shard, uint32_t high_shard_count) {
  return (has_low_shard ? 1ULL : 0ULL) + static_cast<uint64_t>(high_shard_count);
}

// Encode/decode the wire header (v1 for num_shards <= UINT32_MAX, v2 for num_shards == 2^32).
bool EncodeBitmapHeader(std::string* out, uint64_t num_shards);
bool DecodeBitmapHeader(const char* data, size_t len, uint8_t* out_ver,
                        uint64_t* out_num_shards, size_t* out_header_bytes);

// Serialize entire RoaringBitmap into compact binary buffer (for RB.EXPORT / RB.IMPORT).
std::string EncodeBitmap(const RoaringBitmap& bm);

// Deserialize compact binary buffer into a newly RMAlloc'd RoaringBitmap*.
// Returns nullptr on any malformed/truncated input.
RoaringBitmap* DecodeBitmap(const char* data, size_t len);

// Chunked encoding for AOF rewrite (RB.LOADCHUNK):
// Each chunk is a self-contained binary payload containing one or more (high32, key16, Container) records.
// Chunk 0 has flag `kChunkReset` so replaying chunk 0 resets any existing key.
using ChunkEmitFn = void (*)(const char* data, size_t len, void* user_data);
void EncodeBitmapChunksStream(const RoaringBitmap& bm, size_t max_chunk_bytes,
                              ChunkEmitFn emit_fn, void* user_data);
std::vector<std::string> EncodeBitmapChunks(const RoaringBitmap& bm, size_t max_chunk_bytes = kMaxAofChunkBytes);

struct DecodedBitmapChunkRecord {
  uint32_t high32;
  uint16_t key16;
  Container container;
};

struct DecodedBitmapChunk {
  bool reset = false;
  std::vector<DecodedBitmapChunkRecord> records;
};

// Decode and validate a single chunk without touching any target bitmap.
bool DecodeBitmapChunk(const char* data, size_t len, DecodedBitmapChunk* out);

// Apply a previously validated chunk onto `bm`.
// Returns true if `bm` was modified (false for no-op or already-contained append chunks).
bool ApplyDecodedBitmapChunk(RoaringBitmap* bm, DecodedBitmapChunk* chunk);

// Apply a single chunk produced by EncodeBitmapChunks onto `bm`.
// Returns false on malformed/corrupted input.
bool ApplyBitmapChunk(RoaringBitmap* bm, const char* data, size_t len);

}  // namespace gemini_bitmap
