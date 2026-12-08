#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "ts_series.h"

namespace gemini_ts {

// Binary chunk format for TS.LOADCHUNK (AOF rewrite):
// Chunk 0 (header): magic "GMTS" (4B) + ver (1B) + kind=0 (1B) + metadata + labels + rules + source_key
// Chunk 1..N (data): magic "GMTS" (4B) + ver (1B) + kind=1 (1B) + chunk_count (u32) + serialized TsChunks
// Each emitted buffer is bounded by `max_chunk_bytes` (except if a single TsChunk exceeds it).

std::vector<std::string> EncodeTimeSeriesAofChunks(const TimeSeries& ts, size_t max_chunk_bytes);

// Applies a single TS.LOADCHUNK payload.
// If kind == 0 (header), creates a new TimeSeries and stores it in `*ts_ptr`
// (destroying the old `*ts_ptr` only if `destroy_existing` is true).
// If kind == 1 (data), atomically validates and appends decoded TsChunks into `*ts_ptr`.
// Returns false on malformed/truncated payload without mutating `*ts_ptr`.
bool ApplyTimeSeriesAofChunk(const uint8_t* data, size_t len, TimeSeries** ts_ptr, bool destroy_existing = true);

}  // namespace gemini_ts
