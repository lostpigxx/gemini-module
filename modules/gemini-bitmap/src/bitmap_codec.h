#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "roaring_bitmap.h"

namespace gemini_bitmap {

constexpr uint32_t kBitmapWireMagic = 0x4D424D47U;  // "GMBM" little-endian
constexpr uint8_t kBitmapWireVersion = 1;
constexpr size_t kMaxAofChunkBytes = 65536;  // 64 KB per RB.LOADCHUNK

// Serialize entire RoaringBitmap into compact binary buffer (for RB.EXPORT / RB.IMPORT).
std::string EncodeBitmap(const RoaringBitmap& bm);

// Deserialize compact binary buffer into a newly RMAlloc'd RoaringBitmap*.
// Returns nullptr on any malformed/truncated input.
RoaringBitmap* DecodeBitmap(const char* data, size_t len);

// Chunked encoding for AOF rewrite (RB.LOADCHUNK):
// Each chunk is a self-contained binary payload containing one or more (high32, key16, Container) records.
// Chunk 0 has flag `kChunkReset` so replaying chunk 0 resets any existing key.
std::vector<std::string> EncodeBitmapChunks(const RoaringBitmap& bm, size_t max_chunk_bytes = kMaxAofChunkBytes);

// Apply a single chunk produced by EncodeBitmapChunks onto `bm`.
// Returns false on malformed/corrupted input.
bool ApplyBitmapChunk(RoaringBitmap* bm, const char* data, size_t len);

}  // namespace gemini_bitmap
