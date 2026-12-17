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

TEST(TsSeriesTest, DeleteRangeRefreshesCompactionClosedOpenAndTwaNeighbors) {
  TimeSeriesOptions opts;
  TimeSeries* src = TimeSeries::Create(opts);
  TimeSeries* dst_sum = TimeSeries::Create(opts);
  TimeSeries* dst_twa = TimeSeries::Create(opts);
  dst_sum->SetSourceKey("s");
  dst_twa->SetSourceKey("s");
  ASSERT_TRUE(src->AddRule("d_sum", AggType::kSum, 10, 0));
  ASSERT_TRUE(src->AddRule("d_twa", AggType::kTwa, 10, 0));

  auto apply_updates = [&](const std::vector<CompactionFlush>& ups) {
    for (const auto& fl : ups) {
      TimeSeries* dst = (fl.dest_key == "d_sum") ? dst_sum : dst_twa;
      if (fl.is_delete) {
        dst->DeleteRange(fl.bucket_ts, fl.delete_end_ts, nullptr, &fl);
      } else {
        dst->AddSample(fl.bucket_ts, fl.value, DuplicatePolicy::kLast);
      }
    }
  };

  // Issue #106 #1 repro: (1,2), (2,3), (11,4) -> DEL 2..11 -> ADD 21 8
  std::vector<CompactionFlush> ups;
  ASSERT_EQ(src->AddSample(1, 2.0, DuplicatePolicy::kDefault, &ups), AddStatus::kOk);
  ASSERT_EQ(src->AddSample(2, 3.0, DuplicatePolicy::kDefault, &ups), AddStatus::kOk);
  ASSERT_EQ(src->AddSample(11, 4.0, DuplicatePolicy::kDefault, &ups), AddStatus::kOk);
  apply_updates(ups);
  ups.clear();

  EXPECT_EQ(src->DeleteRange(2, 11, &ups), 2U);
  apply_updates(ups);
  ups.clear();

  // Closed bucket 0 was reopened as open bucket (sum=2), and bucket 10 is gone.
  Sample latest{};
  ASSERT_TRUE(src->FindRuleTo("d_sum")->GetLatestSample(&latest));
  EXPECT_EQ(latest.ts, 0);
  EXPECT_DOUBLE_EQ(latest.val, 2.0);
  EXPECT_TRUE(dst_sum->Empty());

  // Cross-bucket write flushes ONLY (0, 2)
  ASSERT_EQ(src->AddSample(21, 8.0, DuplicatePolicy::kDefault, &ups), AddStatus::kOk);
  apply_updates(ups);
  ups.clear();

  RangeQueryOptions ropts;
  ropts.from_ts = std::numeric_limits<int64_t>::min();
  ropts.to_ts = std::numeric_limits<int64_t>::max();
  std::vector<Sample> out;
  ExecuteRangeQuery(*dst_sum, ropts, nullptr, &out);
  ASSERT_EQ(out.size(), 1U);
  EXPECT_EQ(out[0].ts, 0);
  EXPECT_DOUBLE_EQ(out[0].val, 2.0);

  // Verify TWA closed bucket matches live TWA aggregation on source
  RangeQueryOptions twa_q = ropts;
  twa_q.agg_type = AggType::kTwa;
  twa_q.bucket_duration = 10;
  std::vector<Sample> expected_twa, actual_twa;
  ExecuteRangeQuery(*src, twa_q, nullptr, &expected_twa);
  ExecuteRangeQuery(*dst_twa, ropts, nullptr, &actual_twa);
  ASSERT_EQ(actual_twa.size(), 1U);
  EXPECT_EQ(actual_twa[0].ts, expected_twa[0].ts);
  EXPECT_NEAR(actual_twa[0].val, expected_twa[0].val, 1e-9);

  // Delete everything clears open bucket and closed destination points
  EXPECT_EQ(src->DeleteRange(std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max(), &ups), 2U);
  apply_updates(ups);
  EXPECT_FALSE(src->FindRuleTo("d_sum")->has_open_bucket);
  EXPECT_TRUE(dst_sum->Empty());
  EXPECT_TRUE(dst_twa->Empty());

  TimeSeries::Destroy(src);
  TimeSeries::Destroy(dst_sum);
  TimeSeries::Destroy(dst_twa);
}

TEST(TsSeriesTest, DeleteOnlyRemovesPreviouslyClosedBucketsWithSourceSamples) {
  for (auto enc : {ChunkEncoding::kUncompressed, ChunkEncoding::kCompressed}) {
    TimeSeriesOptions opts;
    opts.encoding = enc;
    opts.chunk_size_bytes = 48;
    auto* src = TimeSeries::Create(opts);
    auto* dst = TimeSeries::Create(opts);
    dst->SetSourceKey("s");
    ASSERT_TRUE(src->AddRule("d", AggType::kSum, 10, 0));
    ASSERT_TRUE(src->AddRule("d2", AggType::kMax, 10, 0));
    std::vector<CompactionFlush> updates;
    for (int t : {1, 2, 21, 22, 31, 41, 51}) {
      ASSERT_EQ(src->AddSample(t, 1, DuplicatePolicy::kDefault, &updates), AddStatus::kOk);
    }
    for (const auto& fl : updates) {
      if (fl.dest_key == "d") ASSERT_EQ(dst->AddSample(fl.bucket_ts, fl.value, DuplicatePolicy::kLast), AddStatus::kOk);
    }
    // Direct writes in gaps, at non-aligned timestamps, and at the still-open bucket.
    for (int t : {5, 10, 25, 35, 50}) {
      ASSERT_EQ(dst->AddSample(t, 99, DuplicatePolicy::kDefault), AddStatus::kOk);
    }
    updates.clear();
    ASSERT_EQ(src->DeleteRange(1, 51, &updates), 7U);
    ASSERT_EQ(updates.size(), 2U);
    EXPECT_EQ(updates[0].deleted_timestamps, updates[1].deleted_timestamps);
    const auto& fl = updates[0];
    ASSERT_TRUE(fl.is_delete);
    EXPECT_EQ(dst->DeleteRange(fl.bucket_ts, fl.delete_end_ts, nullptr, &fl), 4U);
    EXPECT_EQ(dst->TotalSamples(), 5U);
    for (int t : {5, 10, 25, 35, 50}) EXPECT_EQ(dst->DeleteRange(t, t), 1U);
    TimeSeries::Destroy(dst);
    TimeSeries::Destroy(src);
  }
}

TEST(TsSeriesTest, DeletingHistoricalDataDoesNotStartDormantRule) {
  auto* src = TimeSeries::Create({});
  ASSERT_EQ(src->AddSample(1, 2, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(src->AddSample(11, 3, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_TRUE(src->AddRule("d", AggType::kSum, 10, 0));
  std::vector<CompactionFlush> updates;
  ASSERT_EQ(src->DeleteRange(1, 1, &updates), 1U);
  EXPECT_TRUE(updates.empty());
  EXPECT_FALSE(src->FindRuleTo("d")->has_open_bucket);
  TimeSeries::Destroy(src);
}

TEST(TsSeriesTest, TwaDeletionLeavesUnaffectedInterpolationEndpointsIntact) {
  TimeSeriesOptions opts;
  opts.retention_ms = 25;
  auto* src = TimeSeries::Create(opts);
  ASSERT_TRUE(src->AddRule("d", AggType::kTwa, 10, 0));
  std::vector<CompactionFlush> updates;
  for (int t : {1, 6, 11, 15, 19, 25, 31}) {
    ASSERT_EQ(src->AddSample(t, t, DuplicatePolicy::kDefault, &updates), AddStatus::kOk);
  }
  // Rebuilding bucket 0 would lose the now expired t=1 sample.
  updates.clear();
  ASSERT_EQ(src->DeleteRange(15, 15, &updates), 1U);
  ASSERT_EQ(updates.size(), 1U);
  EXPECT_EQ(updates[0].bucket_ts, 10);
  EXPECT_FALSE(updates[0].is_delete);
  updates.clear();
  ASSERT_EQ(src->DeleteRange(11, 11, &updates), 1U);
  ASSERT_EQ(updates.size(), 2U);
  EXPECT_EQ(updates[1].bucket_ts, 0);
  EXPECT_FALSE(updates[1].is_delete);
  TimeSeries::Destroy(src);
}

TEST(TsSeriesTest, RetentionVisibleSamplesAndNoResurrectionAcrossEncodings) {
  for (ChunkEncoding enc : {ChunkEncoding::kCompressed, ChunkEncoding::kUncompressed}) {
    for (uint32_t csz : {48U, 4096U}) {
      TimeSeriesOptions opts;
      opts.retention_ms = 5;
      opts.encoding = enc;
      opts.chunk_size_bytes = csz;
      TimeSeries* ts = TimeSeries::Create(opts);
      ASSERT_EQ(ts->AddSample(1, 11.0, DuplicatePolicy::kDefault), AddStatus::kOk);
      ASSERT_EQ(ts->AddSample(2, 12.0, DuplicatePolicy::kDefault), AddStatus::kOk);
      ASSERT_EQ(ts->AddSample(3, 13.0, DuplicatePolicy::kDefault), AddStatus::kOk);
      ASSERT_EQ(ts->AddSample(20, 20.0, DuplicatePolicy::kDefault), AddStatus::kOk);

      EXPECT_EQ(ts->VisibleSamples(), 1U);
      EXPECT_EQ(ts->DeleteRange(1, 3), 0U);
      EXPECT_EQ(ts->DeleteRange(20, 20), 1U);
      EXPECT_EQ(ts->VisibleSamples(), 0U);
      EXPECT_TRUE(ts->Empty());

      RangeQueryOptions ropts;
      ropts.from_ts = std::numeric_limits<int64_t>::min();
      ropts.to_ts = std::numeric_limits<int64_t>::max();
      std::vector<Sample> out;
      ExecuteRangeQuery(*ts, ropts, nullptr, &out);
      EXPECT_TRUE(out.empty());
      TimeSeries::Destroy(ts);
    }
  }
}

TEST(TsSeriesTest, EmptyStringSourceKeyDistinctFromNoSourceAndModifiedFlag) {
  TimeSeriesOptions opts;
  opts.duplicate_policy = DuplicatePolicy::kFirst;
  TimeSeries* ts = TimeSeries::Create(opts);
  EXPECT_FALSE(ts->HasSourceKey());
  ts->SetSourceKey("");
  EXPECT_TRUE(ts->HasSourceKey());
  EXPECT_EQ(ts->SourceKey(), "");
  ts->ClearSourceKey();
  EXPECT_FALSE(ts->HasSourceKey());

  bool mod = false;
  ASSERT_EQ(ts->AddSample(10, 1.0, DuplicatePolicy::kDefault, nullptr, &mod), AddStatus::kOk);
  EXPECT_TRUE(mod);
  // Duplicate with FIRST policy does not modify
  ASSERT_EQ(ts->AddSample(10, 2.0, DuplicatePolicy::kFirst, nullptr, &mod), AddStatus::kOk);
  EXPECT_FALSE(mod);
  // Duplicate with BLOCK policy does not modify
  ASSERT_EQ(ts->AddSample(10, 2.0, DuplicatePolicy::kBlock, nullptr, &mod), AddStatus::kDuplicateBlocked);
  EXPECT_FALSE(mod);
  // Duplicate with MIN policy where new >= old does not modify
  ASSERT_EQ(ts->AddSample(10, 5.0, DuplicatePolicy::kMin, nullptr, &mod), AddStatus::kOk);
  EXPECT_FALSE(mod);
  // Duplicate with MIN policy where new < old DOES modify
  ASSERT_EQ(ts->AddSample(10, 0.5, DuplicatePolicy::kMin, nullptr, &mod), AddStatus::kOk);
  EXPECT_TRUE(mod);

  TimeSeries::Destroy(ts);
}
