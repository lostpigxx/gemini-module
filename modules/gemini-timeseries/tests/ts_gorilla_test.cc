#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#include "ts_chunk.h"
#include "ts_gorilla.h"
#include "ts_simd.h"

using namespace gemini_ts;

namespace {

uint64_t Bits(double d) {
  uint64_t b = 0;
  std::memcpy(&b, &d, sizeof(b));
  return b;
}

}  // namespace

TEST(TsGorillaTest, PeriodicTimestampsAndSmoothFloats) {
  GorillaEncoderState st;
  GorillaInit(&st, 64);

  std::vector<Sample> expected;
  int64_t base_ts = 1700000000000LL;
  for (int i = 0; i < 1000; i++) {
    int64_t ts = base_ts + i * 1000 + (i % 7 == 0 ? 3 : 0);
    double val = 20.0 + std::sin(i * 0.05) * 2.5;
    ASSERT_TRUE(GorillaAppend(&st, ts, val));
    expected.push_back(Sample{ts, val});
  }

  // Typical Gorilla compression should be well under 8 bytes/sample (usually ~1.5-5 B/sample for sine wave)
  double bps = static_cast<double>(st.UsedBytes()) / static_cast<double>(expected.size());
  EXPECT_LT(bps, 9.0);

  std::vector<Sample> decoded;
  ASSERT_TRUE(GorillaDecodeAll(st.data, st.UsedBytes(), st.count, &decoded));
  ASSERT_EQ(decoded.size(), expected.size());
  for (size_t i = 0; i < expected.size(); i++) {
    EXPECT_EQ(decoded[i].ts, expected[i].ts);
    EXPECT_EQ(Bits(decoded[i].val), Bits(expected[i].val));
  }

  // Verify GorillaRestoreState matches bit-for-bit and allows further appending
  GorillaEncoderState restored;
  ChunkSummary summary;
  ASSERT_TRUE(GorillaRestoreState(st.data, st.UsedBytes(), st.bit_pos, st.count, &restored, &summary));
  EXPECT_EQ(summary.count, 1000U);
  EXPECT_EQ(summary.first_ts, expected.front().ts);
  EXPECT_EQ(summary.last_ts, expected.back().ts);

  ASSERT_TRUE(GorillaAppend(&restored, base_ts + 2000000LL, 99.5));
  expected.push_back(Sample{base_ts + 2000000LL, 99.5});

  ASSERT_TRUE(GorillaDecodeAll(restored.data, restored.UsedBytes(), restored.count, &decoded));
  ASSERT_EQ(decoded.size(), expected.size());
  EXPECT_EQ(decoded.back().ts, expected.back().ts);
  EXPECT_DOUBLE_EQ(decoded.back().val, 99.5);

  GorillaDestroy(&restored);
  GorillaDestroy(&st);
}

TEST(TsGorillaTest, ExtremeTimestampsAndSpecialDoubles) {
  GorillaEncoderState st;
  GorillaInit(&st, 32);

  std::vector<Sample> expected = {
      {std::numeric_limits<int64_t>::min() + 10, -0.0},
      {std::numeric_limits<int64_t>::min() + 100, 0.0},
      {-1000000000000LL, std::numeric_limits<double>::infinity()},
      {0, -std::numeric_limits<double>::infinity()},
      {1, std::numeric_limits<double>::quiet_NaN()},
      {1000000000000LL, 1e-300},
      {std::numeric_limits<int64_t>::max() - 1, 1e300},
  };

  for (const auto& s : expected) {
    ASSERT_TRUE(GorillaAppend(&st, s.ts, s.val));
  }

  std::vector<Sample> decoded;
  ASSERT_TRUE(GorillaDecodeAll(st.data, st.UsedBytes(), st.count, &decoded));
  ASSERT_EQ(decoded.size(), expected.size());
  for (size_t i = 0; i < expected.size(); i++) {
    EXPECT_EQ(decoded[i].ts, expected[i].ts);
    if (std::isnan(expected[i].val)) {
      EXPECT_TRUE(std::isnan(decoded[i].val));
    } else {
      EXPECT_EQ(Bits(decoded[i].val), Bits(expected[i].val));
    }
  }
  GorillaDestroy(&st);
}

TEST(TsGorillaTest, SimdMatchesScalar) {
  std::vector<Sample> samples;
  for (int i = 0; i < 257; i++) {
    samples.push_back(Sample{i * 10, std::sin(i * 0.3) * 100.0});
  }
  auto simd_res = ReduceSamplesSimd(samples.data(), samples.size());
  auto scalar_res = ReduceSamplesScalar(samples.data(), samples.size());
  EXPECT_EQ(simd_res.count, scalar_res.count);
  EXPECT_FALSE(simd_res.has_nan);
  EXPECT_DOUBLE_EQ(simd_res.min_val, scalar_res.min_val);
  EXPECT_DOUBLE_EQ(simd_res.max_val, scalar_res.max_val);
  EXPECT_NEAR(simd_res.sum, scalar_res.sum, 1e-9);
}
