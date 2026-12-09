#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "ts_types.h"

namespace gemini_ts {

// Incremental Gorilla encoder state (stored inside TsChunk for O(1) appends).
struct GorillaEncoderState {
  uint8_t* data = nullptr;
  uint32_t cap_bytes = 0;
  uint32_t bit_pos = 0;
  uint32_t count = 0;
  int64_t prev_ts = 0;
  uint64_t prev_delta = 0;
  uint64_t prev_val_bits = 0;
  uint8_t prev_leading = 0xFF;
  uint8_t prev_trailing = 0;

  uint32_t UsedBytes() const { return (bit_pos + 7) / 8; }
};

void GorillaInit(GorillaEncoderState* st, uint32_t initial_cap_bytes);
void GorillaDestroy(GorillaEncoderState* st);
bool GorillaClone(const GorillaEncoderState& src, GorillaEncoderState* dst);
void GorillaDefrag(GorillaEncoderState* st, DefragAllocFn fn, void* ctx);

// Appends a sample with ts > prev_ts (for count > 0).
// Returns false on allocation failure.
bool GorillaAppend(GorillaEncoderState* st, int64_t ts, double val);

// Decodes all `count` samples from raw compressed buffer into `out`.
// Returns false if bitstream is truncated or malformed.
bool GorillaDecodeAll(const uint8_t* data, uint32_t byte_len, uint32_t count, std::vector<Sample>* out);

// Rebuilds encoder state from an existing validated bitstream (used by RDB/AOF load).
// Decodes the bitstream to recover prev_ts / prev_delta / prev_val_bits / prev_leading / prev_trailing
// and optionally populates ChunkSummary.
bool GorillaRestoreState(const uint8_t* data, uint32_t byte_len, uint32_t bit_pos, uint32_t count,
                         GorillaEncoderState* out_state, ChunkSummary* out_summary);

}  // namespace gemini_ts
