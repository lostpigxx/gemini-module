#include <gtest/gtest.h>

#include <cmath>
#include <vector>

#include "ts_aggregation.h"
#include "ts_compaction.h"
#include "ts_series.h"

using namespace gemini_ts;

TEST(TsAggregationTest, AllAggregatorsAndChunkSummaryFastPath) {
  // Use small chunk_size_bytes so multiple chunks fall completely inside a single bucket,
  // exercising the O(1) ChunkSummary fast-path AND verifying it matches brute-force calculation.
  TimeSeriesOptions opts;
  opts.chunk_size_bytes = 64;
  opts.encoding = ChunkEncoding::kCompressed;
  TimeSeries* ts = TimeSeries::Create(opts);

  std::vector<Sample> raw;
  for (int i = 0; i < 300; i++) {
    int64_t t = 1000 + i * 10;  // 1000..3990
    double v = 10.0 + (i % 17) * 1.5;
    ASSERT_EQ(ts->AddSample(t, v, DuplicatePolicy::kDefault), AddStatus::kOk);
    raw.push_back(Sample{t, v});
  }
  ASSERT_GT(ts->ChunkCount(), 3U);

  // Aggregate over a single giant bucket [0, 10000) so interior chunks hit MergeSummary!
  std::vector<AggType> aggs = {AggType::kAvg,   AggType::kSum,  AggType::kMin,  AggType::kMax,
                               AggType::kRange, AggType::kCount, AggType::kFirst, AggType::kLast,
                               AggType::kStdP,  AggType::kStdS, AggType::kVarP, AggType::kVarS};

  BucketAccumulator brute;
  brute.Reset(0, 10000);
  for (const auto& s : raw) brute.AddSample(s.ts, s.val);

  for (AggType agg : aggs) {
    RangeQueryOptions ropts;
    ropts.from_ts = 0;
    ropts.to_ts = 9999;
    ropts.agg_type = agg;
    ropts.bucket_duration = 10000;
    std::vector<Sample> out;
    ExecuteRangeQuery(*ts, ropts, nullptr, &out);
    ASSERT_EQ(out.size(), 1U);
    EXPECT_EQ(out[0].ts, 0);
    EXPECT_NEAR(out[0].val, brute.Finalize(agg), 1e-6) << "Mismatch for agg " << AggTypeName(agg);
  }

  TimeSeries::Destroy(ts);
}

TEST(TsAggregationTest, TwaAndEmptyAndAlign) {
  TimeSeriesOptions opts;
  TimeSeries* ts = TimeSeries::Create(opts);
  ASSERT_EQ(ts->AddSample(100, 10.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(ts->AddSample(200, 20.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(ts->AddSample(500, 50.0, DuplicatePolicy::kDefault), AddStatus::kOk);

  // Empty buckets between 100..500 with bucket_duration=100
  RangeQueryOptions ropts;
  ropts.from_ts = 100;
  ropts.to_ts = 500;
  ropts.agg_type = AggType::kCount;
  ropts.bucket_duration = 100;
  ropts.report_empty = true;
  ropts.bucket_ts_align = BucketTsAlign::kMid;
  std::vector<Sample> out;
  ExecuteRangeQuery(*ts, ropts, nullptr, &out);
  ASSERT_EQ(out.size(), 5U);
  EXPECT_EQ(out[0].ts, 150);
  EXPECT_DOUBLE_EQ(out[0].val, 1.0);
  EXPECT_EQ(out[2].ts, 350);
  EXPECT_DOUBLE_EQ(out[2].val, 0.0);

  // TWA over [100, 200] aligned to start (linear ramp 10 -> 20 => avg 15)
  RangeQueryOptions topts;
  topts.from_ts = 100;
  topts.to_ts = 200;
  topts.agg_type = AggType::kTwa;
  topts.bucket_duration = 200;
  topts.align_mode = AlignMode::kStart;
  ExecuteRangeQuery(*ts, topts, nullptr, &out);
  ASSERT_EQ(out.size(), 1U);
  EXPECT_NEAR(out[0].val, 15.0, 1e-6);

  TimeSeries::Destroy(ts);
}

TEST(TsCompactionTest, RuleFlushesAndLatest) {
  TimeSeriesOptions opts;
  TimeSeries* src = TimeSeries::Create(opts);
  ASSERT_TRUE(src->AddRule("dst", AggType::kAvg, 100, 0));

  std::vector<CompactionFlush> flushes;
  ASSERT_EQ(src->AddSample(10, 10.0, DuplicatePolicy::kDefault, &flushes), AddStatus::kOk);
  EXPECT_TRUE(flushes.empty());
  ASSERT_EQ(src->AddSample(50, 30.0, DuplicatePolicy::kDefault, &flushes), AddStatus::kOk);
  EXPECT_TRUE(flushes.empty());

  // Check LATEST before flush
  Sample latest;
  ASSERT_TRUE(src->FindRuleTo("dst")->GetLatestSample(&latest));
  EXPECT_EQ(latest.ts, 0);
  EXPECT_DOUBLE_EQ(latest.val, 20.0);

  // Next bucket triggers flush of [0, 100)
  ASSERT_EQ(src->AddSample(120, 50.0, DuplicatePolicy::kDefault, &flushes), AddStatus::kOk);
  ASSERT_EQ(flushes.size(), 1U);
  EXPECT_EQ(flushes[0].dest_key, "dst");
  EXPECT_EQ(flushes[0].bucket_ts, 0);
  EXPECT_DOUBLE_EQ(flushes[0].value, 20.0);

  // Now LATEST reflects bucket [100, 200)
  ASSERT_TRUE(src->FindRuleTo("dst")->GetLatestSample(&latest));
  EXPECT_EQ(latest.ts, 100);
  EXPECT_DOUBLE_EQ(latest.val, 50.0);

  TimeSeries::Destroy(src);
}

TEST(TsAggregationTest, GroupByReduce) {
  std::vector<GroupReduceInput> inputs = {
      {"us", {{100, 10.0}, {200, 20.0}}},
      {"us", {{100, 30.0}, {200, 40.0}}},
      {"eu", {{100, 5.0}}},
  };
  std::vector<GroupReduceOutput> out;
  ExecuteGroupByReduce(inputs, AggType::kSum, false, &out);
  ASSERT_EQ(out.size(), 2U);
  EXPECT_EQ(out[0].group_value, "eu");
  ASSERT_EQ(out[0].samples.size(), 1U);
  EXPECT_DOUBLE_EQ(out[0].samples[0].val, 5.0);
  EXPECT_EQ(out[1].group_value, "us");
  ASSERT_EQ(out[1].samples.size(), 2U);
  EXPECT_DOUBLE_EQ(out[1].samples[0].val, 40.0);
  EXPECT_DOUBLE_EQ(out[1].samples[1].val, 60.0);
}

TEST(TsAggregationTest, CountZeroNegativeTimestampsAndInfNanEdgeCases) {
  TimeSeriesOptions opts;
  TimeSeries* ts = TimeSeries::Create(opts);
  ASSERT_EQ(ts->AddSample(-250, 10.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(ts->AddSample(-150, 20.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(ts->AddSample(50, std::numeric_limits<double>::infinity(), DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(ts->AddSample(60, 1.0, DuplicatePolicy::kDefault), AddStatus::kOk);

  // COUNT 0 must return 0 samples
  RangeQueryOptions c0;
  c0.from_ts = -1000;
  c0.to_ts = 1000;
  c0.has_count_limit = true;
  c0.count_limit = 0;
  std::vector<Sample> out;
  ExecuteRangeQuery(*ts, c0, nullptr, &out);
  EXPECT_TRUE(out.empty());

  // Negative timestamps with bucket_duration=100 -> [-300,-200) and [-200,-100)
  RangeQueryOptions neg;
  neg.from_ts = -300;
  neg.to_ts = -100;
  neg.agg_type = AggType::kAvg;
  neg.bucket_duration = 100;
  ExecuteRangeQuery(*ts, neg, nullptr, &out);
  ASSERT_EQ(out.size(), 2U);
  EXPECT_EQ(out[0].ts, -300);
  EXPECT_DOUBLE_EQ(out[0].val, 10.0);
  EXPECT_EQ(out[1].ts, -200);
  EXPECT_DOUBLE_EQ(out[1].val, 20.0);

  // STD.P on {+Inf, 1.0} must be NaN (not 0.0!)
  RangeQueryOptions inf_q;
  inf_q.from_ts = 0;
  inf_q.to_ts = 100;
  inf_q.agg_type = AggType::kStdP;
  inf_q.bucket_duration = 100;
  ExecuteRangeQuery(*ts, inf_q, nullptr, &out);
  ASSERT_EQ(out.size(), 1U);
  EXPECT_TRUE(std::isnan(out[0].val));

  TimeSeries::Destroy(ts);
}

TEST(TsAggregationTest, ReverseScanCountAndInt64MaxOverflowSafety) {
  for (ChunkEncoding enc : {ChunkEncoding::kCompressed, ChunkEncoding::kUncompressed}) {
    TimeSeriesOptions opts;
    opts.chunk_size_bytes = 64;
    opts.encoding = enc;
    TimeSeries* ts = TimeSeries::Create(opts);
    for (int i = 0; i < 200; i++) {
      ASSERT_EQ(ts->AddSample(1000 + i * 10, static_cast<double>(i), DuplicatePolicy::kDefault), AddStatus::kOk);
    }

    // Reverse scan with COUNT 5 + latest_sample
    RangeQueryOptions ropts;
    ropts.from_ts = 1000;
    ropts.to_ts = 5000;
    ropts.reverse = true;
    ropts.latest = true;
    ropts.has_count_limit = true;
    ropts.count_limit = 5;
    Sample latest{3500, 999.0};
    std::vector<Sample> out;
    ExecuteRangeQuery(*ts, ropts, &latest, &out);
    ASSERT_EQ(out.size(), 5U);
    EXPECT_EQ(out[0].ts, 3500);
    EXPECT_DOUBLE_EQ(out[0].val, 999.0);
    EXPECT_EQ(out[1].ts, 1000 + 199 * 10);
    EXPECT_EQ(out[4].ts, 1000 + 196 * 10);

    // Partial-chunk SIMD aggregation path on uncompressed chunks
    RangeQueryOptions aopts;
    aopts.from_ts = 1050;
    aopts.to_ts = 2500;
    aopts.agg_type = AggType::kAvg;
    aopts.bucket_duration = 5000;
    ExecuteRangeQuery(*ts, aopts, nullptr, &out);
    ASSERT_EQ(out.size(), 1U);
    // Samples i=5..150 inclusive => avg = (5 + 150) / 2 = 77.5
    EXPECT_NEAR(out[0].val, 77.5, 1e-6);

    TimeSeries::Destroy(ts);
  }

  // Overflow safety near INT64_MAX
  TimeSeriesOptions o2;
  TimeSeries* ts_max = TimeSeries::Create(o2);
  int64_t near_max = std::numeric_limits<int64_t>::max() - 50;
  ASSERT_EQ(ts_max->AddSample(near_max, 42.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  RangeQueryOptions mopts;
  mopts.from_ts = near_max - 100;
  mopts.to_ts = std::numeric_limits<int64_t>::max();
  mopts.agg_type = AggType::kAvg;
  mopts.bucket_duration = 1000;
  mopts.bucket_ts_align = BucketTsAlign::kEnd;
  std::vector<Sample> out;
  ExecuteRangeQuery(*ts_max, mopts, nullptr, &out);
  ASSERT_EQ(out.size(), 1U);
  EXPECT_EQ(out[0].ts, std::numeric_limits<int64_t>::max());
  EXPECT_DOUBLE_EQ(out[0].val, 42.0);
  TimeSeries::Destroy(ts_max);

  // TWA overflow safety across INT64_MIN .. INT64_MAX span (UBSan)
  TimeSeriesOptions o3;
  TimeSeries* ts_twa = TimeSeries::Create(o3);
  int64_t t_lo = std::numeric_limits<int64_t>::min() + 100;
  int64_t t_hi = std::numeric_limits<int64_t>::max() - 100;
  ASSERT_EQ(ts_twa->AddSample(t_lo, 10.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(ts_twa->AddSample(0, 20.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(ts_twa->AddSample(t_hi, 30.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  RangeQueryOptions twa_opts;
  twa_opts.from_ts = std::numeric_limits<int64_t>::min();
  twa_opts.to_ts = std::numeric_limits<int64_t>::max();
  twa_opts.agg_type = AggType::kTwa;
  twa_opts.bucket_duration = std::numeric_limits<int64_t>::max();
  twa_opts.align_mode = AlignMode::kStart;
  ExecuteRangeQuery(*ts_twa, twa_opts, nullptr, &out);
  ASSERT_GE(out.size(), 1U);
  for (const auto& s : out) {
    EXPECT_TRUE(std::isfinite(s.val));
  }
  TimeSeries::Destroy(ts_twa);
}
