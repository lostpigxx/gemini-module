#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>

#include "ts_aggregation.h"
#include "ts_series.h"
#include "ts_simd.h"

using namespace gemini_ts;

int main() {
  constexpr int kNumSamples = 1000000;
  std::printf("gemini-timeseries microbenchmark (simd=%s, N=%d)\n", TsSimdBackendName(), kNumSamples);

  for (ChunkEncoding enc : {ChunkEncoding::kCompressed, ChunkEncoding::kUncompressed}) {
    TimeSeriesOptions opts;
    opts.encoding = enc;
    opts.chunk_size_bytes = 4096;
    TimeSeries* ts = TimeSeries::Create(opts);

    auto t0 = std::chrono::steady_clock::now();
    int64_t base = 1700000000000LL;
    for (int i = 0; i < kNumSamples; i++) {
      // Realistic periodic sensor metric (1s interval, jitter +-2ms, smooth gauge)
      int64_t t = base + static_cast<int64_t>(i) * 1000 + (i % 5 == 0 ? 1 : 0);
      double v = 42.0 + static_cast<double>(i % 100) * 0.25;
      ts->AddSample(t, v, DuplicatePolicy::kLast);
    }
    auto t1 = std::chrono::steady_clock::now();
    double add_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    // Aggregated range query across all 1M samples (1000 buckets)
    RangeQueryOptions ropts;
    ropts.from_ts = base;
    ropts.to_ts = base + static_cast<int64_t>(kNumSamples) * 1000;
    ropts.agg_type = AggType::kAvg;
    ropts.bucket_duration = 1000000;  // 1000s buckets -> hits ChunkSummary fast-path!
    std::vector<Sample> out;
    auto q0 = std::chrono::steady_clock::now();
    for (int r = 0; r < 100; r++) {
      ExecuteRangeQuery(*ts, ropts, nullptr, &out);
    }
    auto q1 = std::chrono::steady_clock::now();
    double agg_ms = std::chrono::duration<double, std::milli>(q1 - q0).count() / 100.0;

    double bps = static_cast<double>(ts->MemoryUsage()) / kNumSamples;
    std::printf(
        "  [%s] Add: %.1f ms (%.2f M/s) | Mem: %.2f MB (%.2f B/sample, %zu chunks) | "
        "1M AVG Agg: %.3f ms (%zu buckets)\n",
        ChunkEncodingName(enc), add_ms, (kNumSamples / 1e6) / (add_ms / 1e3),
        static_cast<double>(ts->MemoryUsage()) / (1024.0 * 1024.0), bps, ts->ChunkCount(),
        agg_ms, out.size());
    TimeSeries::Destroy(ts);
  }
  return 0;
}
