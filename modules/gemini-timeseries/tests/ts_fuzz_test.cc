#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <random>
#include <vector>

#include "ts_aggregation.h"
#include "ts_codec.h"
#include "ts_series.h"

using namespace gemini_ts;

TEST(TsFuzzTest, RandomizedOperationsMatchOracle) {
  std::mt19937_64 rng(0x20261208ULL);

  for (ChunkEncoding enc : {ChunkEncoding::kCompressed, ChunkEncoding::kUncompressed}) {
    TimeSeriesOptions opts;
    opts.chunk_size_bytes = 64;  // Aggressive splitting
    opts.encoding = enc;
    opts.duplicate_policy = DuplicatePolicy::kLast;

    TimeSeries* ts = TimeSeries::Create(opts);
    std::map<int64_t, double> oracle;

    for (int step = 0; step < 2000; step++) {
      int op = static_cast<int>(rng() % 100);
      if (op < 80) {
        // Add (mix of in-order and out-of-order)
        int64_t t = (op < 50) ? (10000 + step * 5) : (10000 + static_cast<int64_t>(rng() % 10000));
        double v = static_cast<double>(static_cast<int64_t>(rng() % 20000) - 10000) / 100.0;
        ASSERT_EQ(ts->AddSample(t, v, DuplicatePolicy::kLast), AddStatus::kOk);
        oracle[t] = v;
      } else if (op < 92) {
        // Delete random small range
        int64_t a = 10000 + static_cast<int64_t>(rng() % 10000);
        int64_t b = a + static_cast<int64_t>(rng() % 500);
        uint64_t d_ts = ts->DeleteRange(a, b);
        uint64_t d_or = 0;
        for (auto it = oracle.lower_bound(a); it != oracle.end() && it->first <= b;) {
          it = oracle.erase(it);
          d_or++;
        }
        ASSERT_EQ(d_ts, d_or);
      } else {
        // Range query check
        int64_t a = 10000 + static_cast<int64_t>(rng() % 8000);
        int64_t b = a + static_cast<int64_t>(rng() % 3000);
        RangeQueryOptions ropts;
        ropts.from_ts = a;
        ropts.to_ts = b;
        std::vector<Sample> got;
        ExecuteRangeQuery(*ts, ropts, nullptr, &got);

        std::vector<Sample> exp;
        for (auto it = oracle.lower_bound(a); it != oracle.end() && it->first <= b; ++it) {
          exp.push_back(Sample{it->first, it->second});
        }
        ASSERT_EQ(got.size(), exp.size());
        for (size_t i = 0; i < got.size(); i++) {
          EXPECT_EQ(got[i].ts, exp[i].ts);
          EXPECT_DOUBLE_EQ(got[i].val, exp[i].val);
        }
      }
    }

    EXPECT_EQ(ts->TotalSamples(), oracle.size());

    // Final AOF chunk round-trip check
    auto chunks = EncodeTimeSeriesAofChunks(*ts, 4096);
    TimeSeries* rebuilt = nullptr;
    for (const auto& c : chunks) {
      ASSERT_TRUE(ApplyTimeSeriesAofChunk(reinterpret_cast<const uint8_t*>(c.data()), c.size(), &rebuilt));
    }
    ASSERT_NE(rebuilt, nullptr);
    EXPECT_EQ(rebuilt->TotalSamples(), oracle.size());

    TimeSeries::Destroy(rebuilt);
    TimeSeries::Destroy(ts);
  }
}
