#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "ts_series.h"

namespace gemini_ts {

// Binary chunk format for TS.LOADCHUNK (AOF rewrite):
// Chunk 0 (header): magic "GMTS" (4B) + ver (1B, v1/v2) + kind=0 (1B) + metadata + source_key + initial labels/rules
// Optional Chunk (meta append, v2): magic "GMTS" + ver=2 + kind=2 + extra labels + extra rules
// Chunk 1..N (data): magic "GMTS" + ver + kind=1 + chunk_count (u32) + serialized TsChunks
// Oversized physical chunk (v2): kind=3 + total bytes (u32) + offset (u32) + contiguous serialized bytes.
// Each emitted buffer is bounded by `max_chunk_bytes` (except if a single atomic metadata entry exceeds it).

using AofChunkEmitFn = std::function<void(const char* data, size_t len)>;

void StreamTimeSeriesAofChunks(const TimeSeries& ts, size_t max_chunk_bytes, const AofChunkEmitFn& emit);
std::vector<std::string> EncodeTimeSeriesAofChunks(const TimeSeries& ts, size_t max_chunk_bytes);

// Applies a single TS.LOADCHUNK payload.
// If kind == 0 (header), creates a new TimeSeries and stores it in `*ts_ptr`
// (destroying the old `*ts_ptr` only if `destroy_existing` is true).
// If kind == 2 (meta append), appends labels/rules into `*ts_ptr`.
// If kind == 1 (data), atomically validates and appends decoded TsChunks into `*ts_ptr`.
// If kind == 3, stage contiguous fragments and apply one TsChunk on the final fragment.
// If `out_meta_complete` is non-null, sets it to true when metadata (labels + rules) is complete
// after this chunk (false only when additional `kind == 2` chunks will follow).
// Returns false on malformed/truncated payload without mutating `*ts_ptr`.
bool ApplyTimeSeriesAofChunk(const uint8_t* data, size_t len, TimeSeries** ts_ptr, bool destroy_existing = true,
                             bool* out_meta_complete = nullptr);

}  // namespace gemini_ts
