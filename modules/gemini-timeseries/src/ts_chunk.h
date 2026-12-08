#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "ts_gorilla.h"
#include "ts_types.h"

namespace gemini_ts {

class TsChunk {
 public:
  static TsChunk* Create(ChunkEncoding enc, uint32_t max_bytes);
  static void Destroy(TsChunk* chunk);

  TsChunk* Clone() const;
  void Defrag(DefragAllocFn fn, void* ctx);

  ChunkEncoding Encoding() const { return encoding_; }
  uint32_t MaxBytes() const { return max_bytes_; }
  uint32_t Count() const { return summary_.count; }
  bool Empty() const { return summary_.count == 0; }
  int64_t FirstTs() const { return summary_.first_ts; }
  int64_t LastTs() const { return summary_.last_ts; }
  const ChunkSummary& Summary() const { return summary_; }

  uint32_t PayloadBytes() const;
  bool IsFull() const { return summary_.count > 0 && PayloadBytes() >= max_bytes_; }
  size_t MemoryUsage() const;

  // O(1) append when Empty() or ts > LastTs().
  bool Append(int64_t ts, double val);

  // Decodes all samples in this chunk in ascending timestamp order.
  bool Decode(std::vector<Sample>* out) const;

  // Direct read-only view for uncompressed chunks (returns nullptr if compressed).
  const Sample* UncompressedData() const { return encoding_ == ChunkEncoding::kUncompressed ? uncomp_data_ : nullptr; }

  // Direct access to compressed bitstream for RDB/AOF serialization.
  const GorillaEncoderState& GorillaState() const { return gorilla_; }

  // Rebuilds chunk contents from strictly increasing sorted samples.
  bool RebuildFromSamples(const Sample* samples, size_t n);

  // Restores a compressed chunk directly from validated RDB/AOF bitstream.
  static TsChunk* RestoreCompressed(uint32_t max_bytes, const uint8_t* data, uint32_t byte_len, uint32_t bit_pos,
                                    uint32_t count);

  // Restores an uncompressed chunk directly from validated sample array.
  static TsChunk* RestoreUncompressed(uint32_t max_bytes, const Sample* samples, uint32_t count);

 private:
  TsChunk(ChunkEncoding enc, uint32_t max_bytes, bool alloc_initial = true);
  ~TsChunk();

  static void UpdateSummarySample(ChunkSummary* s, int64_t ts, double val);

  ChunkEncoding encoding_;
  uint32_t max_bytes_;
  ChunkSummary summary_;

  // Compressed storage
  GorillaEncoderState gorilla_;

  // Uncompressed storage
  Sample* uncomp_data_ = nullptr;
  uint32_t uncomp_cap_ = 0;
  uint32_t uncomp_count_ = 0;
};

}  // namespace gemini_ts
