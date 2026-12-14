#include <gtest/gtest.h>

#include <cmath>
#include <vector>

#include "ts_aggregation.h"
#include "ts_series.h"

using namespace gemini_ts;

TEST(TsSeriesTest, DuplicatePolicies) {
  auto test_policy = [](DuplicatePolicy pol, double v1, double v2, AddStatus expected_st, double expected_val) {
    TimeSeriesOptions opts;
    opts.duplicate_policy = pol;
    TimeSeries* ts = TimeSeries::Create(opts);
    ASSERT_EQ(ts->AddSample(100, v1, DuplicatePolicy::kDefault), AddStatus::kOk);
    EXPECT_EQ(ts->AddSample(100, v2, DuplicatePolicy::kDefault), expected_st);
    Sample last;
    ASSERT_TRUE(ts->GetLastSample(&last));
    EXPECT_EQ(last.ts, 100);
    EXPECT_DOUBLE_EQ(last.val, expected_val);
    TimeSeries::Destroy(ts);
  };

  test_policy(DuplicatePolicy::kBlock, 10.0, 20.0, AddStatus::kDuplicateBlocked, 10.0);
  test_policy(DuplicatePolicy::kFirst, 10.0, 20.0, AddStatus::kOk, 10.0);
  test_policy(DuplicatePolicy::kLast, 10.0, 20.0, AddStatus::kOk, 20.0);
  test_policy(DuplicatePolicy::kMin, 10.0, 5.0, AddStatus::kOk, 5.0);
  test_policy(DuplicatePolicy::kMin, 10.0, 25.0, AddStatus::kOk, 10.0);
  test_policy(DuplicatePolicy::kMax, 10.0, 25.0, AddStatus::kOk, 25.0);
  test_policy(DuplicatePolicy::kSum, 10.0, 25.0, AddStatus::kOk, 35.0);
}

TEST(TsSeriesTest, IgnoreRequiresLastAndNonCompactedSeries) {
  for (auto policy : {DuplicatePolicy::kBlock, DuplicatePolicy::kFirst, DuplicatePolicy::kSum,
                      DuplicatePolicy::kMin, DuplicatePolicy::kMax, DuplicatePolicy::kLast}) {
    TimeSeriesOptions opts;
    opts.duplicate_policy = policy;
    opts.ignore_max_time_diff = 100;
    auto* ts = TimeSeries::Create(opts);
    ASSERT_EQ(ts->AddSample(1, 3, DuplicatePolicy::kDefault), AddStatus::kOk);
    EXPECT_EQ(ts->AddSample(2, 3, DuplicatePolicy::kDefault),
              policy == DuplicatePolicy::kLast ? AddStatus::kIgnored : AddStatus::kOk);
    EXPECT_EQ(ts->AddSample(3, 3, DuplicatePolicy::kSum), AddStatus::kOk);
    ts->SetSourceKey("src");
    EXPECT_EQ(ts->AddSample(4, 3, DuplicatePolicy::kLast), AddStatus::kOk);
    TimeSeries::Destroy(ts);
  }
}

TEST(TsSeriesTest, RetentionAndIgnore) {
  TimeSeriesOptions opts;
  opts.retention_ms = 100;
  opts.duplicate_policy = DuplicatePolicy::kLast;
  opts.chunk_size_bytes = 64;  // Force multiple chunks
  opts.ignore_max_time_diff = 10;
  opts.ignore_max_val_diff = 0.5;

  TimeSeries* ts = TimeSeries::Create(opts);
  ASSERT_EQ(ts->AddSample(1000, 10.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  // Within IGNORE window (dt=5 <= 10, dv=0.3 <= 0.5)
  EXPECT_EQ(ts->AddSample(1005, 10.3, DuplicatePolicy::kDefault), AddStatus::kIgnored);
  EXPECT_EQ(ts->TotalSamples(), 1U);

  // Exceeds val diff (dv=1.0 > 0.5) -> accepted
  EXPECT_EQ(ts->AddSample(1006, 11.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  EXPECT_EQ(ts->TotalSamples(), 2U);

  // Advance timestamps so old samples fall out of retention (100ms)
  for (int i = 1; i <= 50; i++) {
    ASSERT_EQ(ts->AddSample(1006 + i * 20, 10.0 + i, DuplicatePolicy::kDefault), AddStatus::kOk);
  }
  // Older than retention must be rejected
  EXPECT_EQ(ts->AddSample(1000, 5.0, DuplicatePolicy::kDefault), AddStatus::kOlderThanRetention);

  // Range query should never return expired samples
  RangeQueryOptions ropts;
  ropts.from_ts = 0;
  ropts.to_ts = 100000;
  std::vector<Sample> out;
  ExecuteRangeQuery(*ts, ropts, nullptr, &out);
  ASSERT_FALSE(out.empty());
  EXPECT_GE(out.front().ts, ts->LastTimestamp() - 100);

  TimeSeries::Destroy(ts);
}

TEST(TsSeriesTest, OutOfOrderSplitAndDeleteRange) {
  TimeSeriesOptions opts;
  opts.chunk_size_bytes = 64;
  opts.encoding = ChunkEncoding::kCompressed;
  TimeSeries* ts = TimeSeries::Create(opts);

  // Insert in reverse/interleaved order
  for (int i = 200; i >= 1; i -= 2) {
    ASSERT_EQ(ts->AddSample(i * 10, static_cast<double>(i), DuplicatePolicy::kDefault), AddStatus::kOk);
  }
  for (int i = 1; i <= 199; i += 2) {
    ASSERT_EQ(ts->AddSample(i * 10, static_cast<double>(i), DuplicatePolicy::kDefault), AddStatus::kOk);
  }
  EXPECT_EQ(ts->TotalSamples(), 200U);
  EXPECT_GT(ts->ChunkCount(), 1U);

  // Delete middle range [500, 1500] (samples 50..150 inclusive = 101 samples)
  uint64_t deleted = ts->DeleteRange(500, 1500);
  EXPECT_EQ(deleted, 101U);
  EXPECT_EQ(ts->TotalSamples(), 99U);

  RangeQueryOptions ropts;
  ropts.from_ts = 0;
  ropts.to_ts = 5000;
  std::vector<Sample> out;
  ExecuteRangeQuery(*ts, ropts, nullptr, &out);
  ASSERT_EQ(out.size(), 99U);
  for (size_t i = 1; i < out.size(); i++) {
    EXPECT_GT(out[i].ts, out[i - 1].ts);
    EXPECT_TRUE(out[i].ts < 500 || out[i].ts > 1500);
  }

  TimeSeries::Destroy(ts);
}

TEST(TsSeriesTest, AlterOptionsAndMultiChunkDeleteCompaction) {
  TimeSeriesOptions opts;
  opts.chunk_size_bytes = 64;
  TimeSeries* ts = TimeSeries::Create(opts);
  for (int i = 0; i < 500; i++) {
    ASSERT_EQ(ts->AddSample(1000 + i * 10, static_cast<double>(i), DuplicatePolicy::kDefault), AddStatus::kOk);
  }
  ASSERT_GT(ts->ChunkCount(), 5U);

  TimeSeriesAlterOptions aopts;
  aopts.retention_ms = 0;
  aopts.duplicate_policy = DuplicatePolicy::kLast;
  aopts.labels = std::vector<Label>{{"env", "staging"}};
  ts->Alter(aopts);
  EXPECT_EQ(ts->GetDuplicatePolicy(), DuplicatePolicy::kLast);
  ASSERT_NE(ts->GetLabel("env"), nullptr);
  EXPECT_EQ(*ts->GetLabel("env"), "staging");

  // Delete a large prefix spanning multiple chunks
  uint64_t del = ts->DeleteRange(1000, 4990);
  EXPECT_EQ(del, 400U);
  EXPECT_EQ(ts->TotalSamples(), 100U);
  EXPECT_EQ(ts->FirstTimestamp(), 5000);
  EXPECT_EQ(ts->LastTimestamp(), 5990);

  TimeSeries::Destroy(ts);
}
