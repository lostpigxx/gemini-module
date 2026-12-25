// Clang libFuzzer target for gemini-timeseries GMTS LOADCHUNK & Gorilla bitstream decoders.
// Build: cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DENABLE_FUZZER=ON -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
//        cmake --build build-fuzz --target timeseries_codec_fuzzer

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "ts_aggregation.h"
#include "ts_chunk.h"
#include "ts_codec.h"
#include "ts_gorilla.h"
#include "ts_series.h"

namespace {

using namespace gemini_ts;

void ExerciseSeries(const TimeSeries& ts) {
  RangeQueryOptions ropts;
  ropts.from_ts = std::numeric_limits<int64_t>::min();
  ropts.to_ts = std::numeric_limits<int64_t>::max();
  ropts.has_count_limit = true;
  ropts.count_limit = 128;
  std::vector<Sample> samples;
  ExecuteRangeQuery(ts, ropts, nullptr, &samples);

  // Re-encode and verify round-trip decode succeeds.
  std::vector<std::string> chunks = EncodeTimeSeriesAofChunks(ts, 4096);
  TimeSeries* rebuilt = nullptr;
  for (const auto& c : chunks) {
    if (!ApplyTimeSeriesAofChunk(reinterpret_cast<const uint8_t*>(c.data()), c.size(), &rebuilt)) {
      if (rebuilt) TimeSeries::Destroy(rebuilt);
      std::abort();
    }
  }
  if (!rebuilt || rebuilt->TotalSamples() != ts.TotalSamples()) {
    if (rebuilt) TimeSeries::Destroy(rebuilt);
    std::abort();
  }
  TimeSeries::Destroy(rebuilt);
}

void FuzzSingleChunk(const uint8_t* data, size_t size) {
  // 1) Apply against null target (exercises header kind=0 creation and non-header rejection).
  TimeSeries* ts = nullptr;
  bool meta_complete = false;
  if (ApplyTimeSeriesAofChunk(data, size, &ts, true, &meta_complete) && ts != nullptr) {
    ExerciseSeries(*ts);
    TimeSeries::Destroy(ts);
  } else if (ts != nullptr) {
    TimeSeries::Destroy(ts);
  }

  // 2) Apply against an existing TimeSeries (exercises data kind=1, meta kind=2, fragment kind=3).
  TimeSeriesOptions opts;
  opts.chunk_size_bytes = 256;
  opts.encoding = ChunkEncoding::kCompressed;
  TimeSeries* existing = TimeSeries::Create(opts);
  if (!existing) return;
  (void)existing->AddSample(1000, 1.5, DuplicatePolicy::kLast);

  bool ok = ApplyTimeSeriesAofChunk(data, size, &existing, true, &meta_complete);
  if (existing != nullptr) {
    if (ok) {
      ExerciseSeries(*existing);
    }
    TimeSeries::Destroy(existing);
  }
}

void FuzzMultiChunkSequence(const uint8_t* data, size_t size) {
  // Sequence of little-endian u16 length-prefixed chunks applied in order.
  TimeSeries* ts = nullptr;
  size_t pos = 0;
  int applied = 0;
  while (pos + 2 <= size && applied < 32) {
    uint16_t chunk_len = static_cast<uint16_t>(data[pos]) | (static_cast<uint16_t>(data[pos + 1]) << 8);
    pos += 2;
    if (chunk_len > size - pos) break;
    bool meta_complete = false;
    (void)ApplyTimeSeriesAofChunk(data + pos, chunk_len, &ts, true, &meta_complete);
    pos += chunk_len;
    ++applied;
  }
  if (ts != nullptr) {
    ExerciseSeries(*ts);
    TimeSeries::Destroy(ts);
  }
}

void FuzzGorillaBitstream(const uint8_t* data, size_t size) {
  if (size < 8) return;
  uint32_t raw_count = 0;
  uint32_t raw_bit_pos = 0;
  std::memcpy(&raw_count, data, 4);
  std::memcpy(&raw_bit_pos, data + 4, 4);
  const uint8_t* payload = data + 8;
  uint32_t byte_len = static_cast<uint32_t>(size - 8);
  uint32_t count = raw_count % 2049u;
  uint32_t bit_pos = (byte_len > 0) ? (raw_bit_pos % (byte_len * 8u + 1u)) : 0u;

  std::vector<Sample> samples;
  (void)GorillaDecodeAll(payload, byte_len, count, &samples);

  GorillaEncoderState restored{};
  ChunkSummary summary{};
  if (GorillaRestoreState(payload, byte_len, bit_pos, count, &restored, &summary)) {
    GorillaDestroy(&restored);
  }

  if (count > 0 && byte_len > 0 && byte_len <= kMaxChunkSizeBytes * 2) {
    TsChunk* chunk = TsChunk::RestoreCompressed(kDefaultChunkSizeBytes, payload, byte_len, bit_pos, count);
    if (chunk) {
      std::vector<Sample> out;
      (void)chunk->Decode(&out);
      TsChunk::Destroy(chunk);
    }
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size == 0) return 0;

  // Raw GMTS packet fast path so real captured TS.LOADCHUNK payloads work directly as corpus files.
  if (size >= 4 && std::memcmp(data, "GMTS", 4) == 0) {
    FuzzSingleChunk(data, size);
    return 0;
  }

  if (size < 2) return 0;
  uint8_t mode = data[0];
  const uint8_t* body = data + 1;
  size_t body_len = size - 1;

  switch (mode % 3) {
    case 0:
      FuzzSingleChunk(body, body_len);
      break;
    case 1:
      FuzzMultiChunkSequence(body, body_len);
      break;
    default:
      FuzzGorillaBitstream(body, body_len);
      break;
  }
  return 0;
}
