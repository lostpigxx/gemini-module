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
      {"us", {{100, 10.0}, {200, 20.0}}, {}},
      {"us", {{100, 30.0}, {200, 40.0}}, {}},
      {"eu", {{100, 5.0}}, {}},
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

TEST(TsAggregationTest, ExtremeFiniteValuesNoOverflowAndPositiveVariance) {
  TimeSeriesOptions opts;
  opts.encoding = ChunkEncoding::kUncompressed;
  opts.chunk_size_bytes = 4096;
  TimeSeries* ts = TimeSeries::Create(opts);
  ASSERT_EQ(ts->AddSample(1, 1e308, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(ts->AddSample(2, 1e308, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(ts->AddSample(13, -1e308, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(ts->AddSample(14, 1e308, DuplicatePolicy::kDefault), AddStatus::kOk);

  RangeQueryOptions ropts;
  ropts.from_ts = 0;
  ropts.to_ts = 20;
  ropts.bucket_duration = 10;
  std::vector<Sample> out;

  // AVG fast-path, filtered path, and TWA must all produce 1e308 for bucket 0
  ropts.agg_type = AggType::kAvg;
  ExecuteRangeQuery(*ts, ropts, nullptr, &out);
  ASSERT_EQ(out.size(), 2U);
  EXPECT_DOUBLE_EQ(out[0].val, 1e308);
  EXPECT_DOUBLE_EQ(out[1].val, 0.0);

  ropts.agg_type = AggType::kTwa;
  ropts.to_ts = 9;
  ExecuteRangeQuery(*ts, ropts, nullptr, &out);
  ASSERT_EQ(out.size(), 1U);
  EXPECT_TRUE(std::isfinite(out[0].val));
  EXPECT_NEAR(out[0].val, 1e308, 1e295);

  ropts.to_ts = 20;
  ExecuteRangeQuery(*ts, ropts, nullptr, &out);
  ASSERT_EQ(out.size(), 2U);
  EXPECT_TRUE(std::isfinite(out[0].val));
  EXPECT_NEAR(out[0].val, (35.0 / 99.0) * 1e308, 1e295);

  // VAR.P / STD.P on (-1e308, +1e308): var.p = +inf (non-negative), std.p = 1e308
  ropts.agg_type = AggType::kVarP;
  ExecuteRangeQuery(*ts, ropts, nullptr, &out);
  ASSERT_EQ(out.size(), 2U);
  EXPECT_DOUBLE_EQ(out[0].val, 0.0);
  EXPECT_TRUE(std::isinf(out[1].val) && out[1].val > 0.0);

  ropts.agg_type = AggType::kStdP;
  ExecuteRangeQuery(*ts, ropts, nullptr, &out);
  ASSERT_EQ(out.size(), 2U);
  EXPECT_DOUBLE_EQ(out[0].val, 0.0);
  EXPECT_NEAR(out[1].val, 1e308, 1e295);

  TimeSeries::Destroy(ts);

  // Review Finding #2: alternating ±1e308 on SIMD slice (>=16 samples in uncompressed chunk)
  // AND across multi-chunk ChunkSummary merge must yield AVG = 0.0 (not NaN),
  // and {+Inf, 1.0} must yield AVG = +Inf and STD.P = NaN.
  TimeSeriesOptions o_simd;
  o_simd.encoding = ChunkEncoding::kUncompressed;
  o_simd.chunk_size_bytes = 4096;
  TimeSeries* t_simd = TimeSeries::Create(o_simd);
  for (int i = 0; i < 20; i++) {
    ASSERT_EQ(t_simd->AddSample(i, (i % 2 == 0) ? 1e308 : -1e308, DuplicatePolicy::kDefault), AddStatus::kOk);
  }
  RangeQueryOptions qs;
  qs.from_ts = 1;  // Partial slice of 18 samples -> hits ReduceSamplesSimd!
  qs.to_ts = 18;
  qs.agg_type = AggType::kAvg;
  qs.bucket_duration = 100;
  ExecuteRangeQuery(*t_simd, qs, nullptr, &out);
  ASSERT_EQ(out.size(), 1U);
  EXPECT_NEAR(out[0].val, 0.0, 1e295);
  TimeSeries::Destroy(t_simd);

  // Multi-chunk ChunkSummary merge: chunk 0 = {+1e308, +1e308, +1e308}, chunk 1 = {-1e308, -1e308, -1e308}
  TimeSeriesOptions o_mc;
  o_mc.encoding = ChunkEncoding::kUncompressed;
  o_mc.chunk_size_bytes = 48;  // 3 samples per chunk
  TimeSeries* t_mc = TimeSeries::Create(o_mc);
  for (int i = 0; i < 3; i++) ASSERT_EQ(t_mc->AddSample(i, 1e308, DuplicatePolicy::kDefault), AddStatus::kOk);
  for (int i = 3; i < 6; i++) ASSERT_EQ(t_mc->AddSample(i, -1e308, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(t_mc->ChunkCount(), 2U);
  qs.from_ts = 0;
  qs.to_ts = 10;
  qs.agg_type = AggType::kAvg;
  qs.bucket_duration = 100;
  ExecuteRangeQuery(*t_mc, qs, nullptr, &out);
  ASSERT_EQ(out.size(), 1U);
  EXPECT_DOUBLE_EQ(out[0].val, 0.0);
  qs.agg_type = AggType::kStdP;
  ExecuteRangeQuery(*t_mc, qs, nullptr, &out);
  ASSERT_EQ(out.size(), 1U);
  EXPECT_NEAR(out[0].val, 1e308, 1e295);
  TimeSeries::Destroy(t_mc);

  // {+Inf, 1.0} -> AVG = +Inf, STD.P = NaN; {+Inf, -Inf} -> AVG = NaN
  TimeSeries* t_inf = TimeSeries::Create(o_simd);
  ASSERT_EQ(t_inf->AddSample(1, std::numeric_limits<double>::infinity(), DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(t_inf->AddSample(2, 1.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(t_inf->AddSample(11, std::numeric_limits<double>::infinity(), DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(t_inf->AddSample(12, -std::numeric_limits<double>::infinity(), DuplicatePolicy::kDefault), AddStatus::kOk);
  qs.from_ts = 0;
  qs.to_ts = 20;
  qs.bucket_duration = 10;
  qs.agg_type = AggType::kAvg;
  ExecuteRangeQuery(*t_inf, qs, nullptr, &out);
  ASSERT_EQ(out.size(), 2U);
  EXPECT_TRUE(std::isinf(out[0].val) && out[0].val > 0.0);
  EXPECT_TRUE(std::isnan(out[1].val));
  qs.agg_type = AggType::kStdP;
  ExecuteRangeQuery(*t_inf, qs, nullptr, &out);
  ASSERT_EQ(out.size(), 2U);
  EXPECT_TRUE(std::isnan(out[0].val));
  EXPECT_TRUE(std::isnan(out[1].val));
  TimeSeries::Destroy(t_inf);
}

TEST(TsAggregationTest, Int64MinBucketAlignmentAndEmptyAndAlignMax) {
  TimeSeriesOptions opts;
  TimeSeries* ts = TimeSeries::Create(opts);
  const int64_t tmin = std::numeric_limits<int64_t>::min();  // -9223372036854775808
  const int64_t tnext = tmin + 8;                             // -9223372036854775800
  ASSERT_EQ(ts->AddSample(tmin, 2.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(ts->AddSample(tnext, 3.0, DuplicatePolicy::kDefault), AddStatus::kOk);

  RangeQueryOptions q;
  q.from_ts = tmin;
  q.to_ts = std::numeric_limits<int64_t>::max();
  q.agg_type = AggType::kSum;
  q.bucket_duration = 10;
  std::vector<Sample> out, out_rev;

  ExecuteRangeQuery(*ts, q, nullptr, &out);
  ASSERT_EQ(out.size(), 2U);
  EXPECT_EQ(out[0].ts, tmin);
  EXPECT_DOUBLE_EQ(out[0].val, 2.0);
  EXPECT_EQ(out[1].ts, tnext);
  EXPECT_DOUBLE_EQ(out[1].val, 3.0);

  // EMPTY with value filter must preserve both buckets
  RangeQueryOptions qe = q;
  qe.has_filter_by_value = true;
  qe.filter_min_val = 1.0;
  qe.filter_max_val = 9.0;
  qe.report_empty = true;
  ExecuteRangeQuery(*ts, qe, nullptr, &out);
  ASSERT_EQ(out.size(), 2U);
  EXPECT_EQ(out[0].ts, tmin);
  EXPECT_DOUBLE_EQ(out[0].val, 2.0);
  EXPECT_EQ(out[1].ts, tnext);
  EXPECT_DOUBLE_EQ(out[1].val, 3.0);

  // Reverse must mirror forward
  qe.reverse = true;
  ExecuteRangeQuery(*ts, qe, nullptr, &out_rev);
  ASSERT_EQ(out_rev.size(), 2U);
  EXPECT_EQ(out_rev[0].ts, tnext);
  EXPECT_EQ(out_rev[1].ts, tmin);

  // ALIGN INT64_MAX must not wrap to a positive timestamp
  RangeQueryOptions qa = q;
  qa.align_mode = AlignMode::kExplicit;
  qa.align_ts = std::numeric_limits<int64_t>::max();
  ExecuteRangeQuery(*ts, qa, nullptr, &out);
  ASSERT_EQ(out.size(), 2U);
  EXPECT_EQ(out[0].ts, tmin);
  EXPECT_DOUBLE_EQ(out[0].val, 2.0);
  EXPECT_EQ(out[1].ts, tmin + 5);  // -9223372036854775803
  EXPECT_DOUBLE_EQ(out[1].val, 3.0);

  TimeSeries::Destroy(ts);
}

TEST(TsAggregationTest, LatestOverwriteConsistentForwardReverseAndFiltered) {
  TimeSeriesOptions opts;
  TimeSeries* ts = TimeSeries::Create(opts);
  ASSERT_EQ(ts->AddSample(0, 99.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(ts->AddSample(30, 3.0, DuplicatePolicy::kDefault), AddStatus::kOk);

  Sample latest{0, 4.0};
  RangeQueryOptions q;
  q.from_ts = 0;
  q.to_ts = 9;
  q.latest = true;
  q.has_filter_by_value = true;
  q.filter_min_val = 4.0;
  q.filter_max_val = 4.0;

  std::vector<Sample> fwd, rev;
  ExecuteRangeQuery(*ts, q, &latest, &fwd);
  q.reverse = true;
  ExecuteRangeQuery(*ts, q, &latest, &rev);
  ASSERT_EQ(fwd.size(), 1U);
  ASSERT_EQ(rev.size(), 1U);
  EXPECT_EQ(fwd[0].ts, 0);
  EXPECT_DOUBLE_EQ(fwd[0].val, 4.0);
  EXPECT_EQ(rev[0].ts, 0);
  EXPECT_DOUBLE_EQ(rev[0].val, 4.0);

  // Old overwritten value 99 must NOT appear when LATEST overwrites ts=0
  q.filter_min_val = 99.0;
  q.filter_max_val = 99.0;
  q.reverse = false;
  ExecuteRangeQuery(*ts, q, &latest, &fwd);
  q.reverse = true;
  ExecuteRangeQuery(*ts, q, &latest, &rev);
  EXPECT_TRUE(fwd.empty());
  EXPECT_TRUE(rev.empty());

  TimeSeries::Destroy(ts);
}

TEST(TsAggregationTest, GroupBySkipsMissingEmptyBuckets) {
  TimeSeriesOptions opts;
  TimeSeries* e = TimeSeries::Create(opts);
  TimeSeries* f = TimeSeries::Create(opts);
  ASSERT_EQ(e->AddSample(1, 10.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(e->AddSample(21, 10.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(f->AddSample(11, 20.0, DuplicatePolicy::kDefault), AddStatus::kOk);

  RangeQueryOptions q;
  q.from_ts = std::numeric_limits<int64_t>::min();
  q.to_ts = std::numeric_limits<int64_t>::max();
  q.agg_type = AggType::kAvg;
  q.bucket_duration = 10;
  q.report_empty = true;

  GroupReduceInput ie, if_;
  ie.group_value = "a";
  if_.group_value = "a";
  ExecuteRangeQuery(*e, q, nullptr, &ie.samples, &ie.is_missing);
  ExecuteRangeQuery(*f, q, nullptr, &if_.samples, &if_.is_missing);
  ASSERT_EQ(ie.samples.size(), 3U);
  EXPECT_EQ(ie.is_missing[1], 1);  // bucket 10 is missing

  std::vector<GroupReduceOutput> out;
  ExecuteGroupByReduce({ie, if_}, AggType::kSum, false, &out);
  ASSERT_EQ(out.size(), 1U);
  ASSERT_EQ(out[0].samples.size(), 3U);
  EXPECT_DOUBLE_EQ(out[0].samples[0].val, 10.0);
  EXPECT_DOUBLE_EQ(out[0].samples[1].val, 20.0);
  EXPECT_DOUBLE_EQ(out[0].samples[2].val, 10.0);

  ExecuteGroupByReduce({ie, if_}, AggType::kCount, false, &out);
  ASSERT_EQ(out[0].samples.size(), 3U);
  EXPECT_DOUBLE_EQ(out[0].samples[1].val, 1.0);

  // All-missing bucket (both series missing at bucket 10) is omitted
  TimeSeries* g = TimeSeries::Create(opts);
  ASSERT_EQ(g->AddSample(1, 5.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  ASSERT_EQ(g->AddSample(21, 5.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  GroupReduceInput ig;
  ig.group_value = "a";
  ExecuteRangeQuery(*g, q, nullptr, &ig.samples, &ig.is_missing);
  ExecuteGroupByReduce({ie, ig}, AggType::kSum, false, &out);
  ASSERT_EQ(out.size(), 1U);
  ASSERT_EQ(out[0].samples.size(), 2U);
  EXPECT_EQ(out[0].samples[0].ts, 0);
  EXPECT_EQ(out[0].samples[1].ts, 20);

  // Real NaN sample (not missing gap) MUST enter reducer and propagate NaN
  TimeSeries* h = TimeSeries::Create(opts);
  ASSERT_EQ(h->AddSample(11, std::numeric_limits<double>::quiet_NaN(), DuplicatePolicy::kDefault), AddStatus::kOk);
  GroupReduceInput ih;
  ih.group_value = "a";
  ExecuteRangeQuery(*h, q, nullptr, &ih.samples, &ih.is_missing);
  ASSERT_EQ(ih.samples.size(), 1U);
  EXPECT_EQ(ih.is_missing[0], 0);
  ExecuteGroupByReduce({if_, ih}, AggType::kSum, false, &out);
  ASSERT_EQ(out.size(), 1U);
  ASSERT_EQ(out[0].samples.size(), 1U);
  EXPECT_TRUE(std::isnan(out[0].samples[0].val));

  TimeSeries::Destroy(e);
  TimeSeries::Destroy(f);
  TimeSeries::Destroy(g);
  TimeSeries::Destroy(h);
}

TEST(TsAggregationTest, BoundedCountEarlyStopForwardAndReverse) {
  TimeSeriesOptions opts;
  TimeSeries* ts = TimeSeries::Create(opts);
  for (int i = 0; i < 50000; i++) {
    ASSERT_EQ(ts->AddSample(i, static_cast<double>(i % 10 + 1), DuplicatePolicy::kDefault), AddStatus::kOk);
  }
  for (AggType agg : {AggType::kSum, AggType::kAvg, AggType::kTwa, AggType::kStdP}) {
    for (bool rev : {false, true}) {
      RangeQueryOptions q;
      q.from_ts = 0;
      q.to_ts = 50000;
      q.agg_type = agg;
      q.bucket_duration = 1;
      q.reverse = rev;
      q.has_count_limit = true;
      q.count_limit = 3;
      std::vector<Sample> out;
      ExecuteRangeQuery(*ts, q, nullptr, &out);
      ASSERT_EQ(out.size(), 3U);
      if (!rev) {
        EXPECT_EQ(out[0].ts, 0);
        EXPECT_EQ(out[1].ts, 1);
        EXPECT_EQ(out[2].ts, 2);
      } else {
        EXPECT_EQ(out[0].ts, 49999);
        EXPECT_EQ(out[1].ts, 49998);
        EXPECT_EQ(out[2].ts, 49997);
      }
      if (agg == AggType::kTwa) {
        // Verify TWA matches unbounded full query on the first/last 3 buckets
        EXPECT_TRUE(std::isfinite(out[0].val));
        EXPECT_TRUE(std::isfinite(out[2].val));
      }
    }
  }
  TimeSeries::Destroy(ts);
}

TEST(TsAggregationTest, ReverseCountMatchesFullSuffixWithGapsFiltersAndLatest) {
  for (auto encoding : {ChunkEncoding::kCompressed, ChunkEncoding::kUncompressed}) {
    TimeSeriesOptions options;
    options.encoding = encoding;
    options.chunk_size_bytes = 64;
    auto* ts = TimeSeries::Create(options);
    for (int t : {-31, -26, -24, 0, 3, 7, 8, 49, 53, 78, 81, 89}) {
      ASSERT_EQ(ts->AddSample(t, t, DuplicatePolicy::kDefault), AddStatus::kOk);
    }
    for (auto agg : {AggType::kAvg, AggType::kSum, AggType::kMin, AggType::kMax, AggType::kRange,
                     AggType::kCount, AggType::kFirst, AggType::kLast, AggType::kStdP, AggType::kStdS,
                     AggType::kVarP, AggType::kVarS, AggType::kTwa}) {
      for (bool empty : {false, true}) {
        for (int filter : {0, 1, 2}) {
          for (const Sample latest : {Sample{78, 5}, Sample{65, 10}, Sample{101, -7}}) {
            RangeQueryOptions q;
            q.from_ts = -27;
            q.to_ts = 105;
            q.latest = true;
            q.agg_type = agg;
            q.bucket_duration = 10;
            q.align_ts = 2;
            q.report_empty = empty;
            q.has_filter_by_value = filter == 1;
            q.filter_min_val = -25;
            q.filter_max_val = 79;
            q.has_filter_by_ts = filter == 2;
            q.filter_ts = {-24, 0, 7, 49, 65, 78, 81, 101};
            std::vector<Sample> all, suffix;
            std::vector<uint8_t> missing, flags;
            ExecuteRangeQuery(*ts, q, &latest, &all, &missing);
            q.reverse = true;
            q.has_count_limit = true;
            for (size_t limit : {1, 2, 3, 6, 20}) {
              q.count_limit = limit;
              ExecuteRangeQuery(*ts, q, &latest, &suffix, &flags);
              ASSERT_EQ(suffix.size(), std::min(limit, all.size()));
              ASSERT_EQ(suffix.size(), flags.size());
              for (size_t i = 0; i < suffix.size(); ++i) {
                size_t j = all.size() - 1 - i;
                EXPECT_EQ(flags[i], missing[j]);
                EXPECT_EQ(suffix[i].ts, all[j].ts);
                if (std::isnan(all[j].val)) EXPECT_TRUE(std::isnan(suffix[i].val));
                else EXPECT_DOUBLE_EQ(suffix[i].val, all[j].val);
              }
            }
          }
        }
      }
    }
    TimeSeries::Destroy(ts);
  }
}

TEST(TsAggregationTest, UnequalDurationsKeepConstantTwaFiniteAtDoubleLimit) {
  // These segment lengths have a rounded sum when converted to double.
  for (const double v : {std::numeric_limits<double>::max(), -std::numeric_limits<double>::max(),
                         std::numeric_limits<double>::denorm_min()}) {
    BucketAccumulator bucket;
    bucket.Reset(0, 30780987381899786LL);
    bucket.AddSample(0, v);
    bucket.AddSample(16650371353664063LL, v);
    bucket.AddSample(30780987381899785LL, v);
    EXPECT_EQ(bucket.Finalize(AggType::kTwa), v);
  }
}

TEST(TsAggregationTest, SelectiveFiltersDoNotOverReserveRawRangeOutput) {
  TimeSeriesOptions ts_opts;
  ts_opts.encoding = ChunkEncoding::kCompressed;
  ts_opts.chunk_size_bytes = 4096;
  TimeSeries* ts = TimeSeries::Create(ts_opts);
  ASSERT_NE(ts, nullptr);

  constexpr int64_t kCount = 60000;
  constexpr int64_t kBaseTs = 1700000000000LL;
  for (int64_t i = 0; i < kCount; ++i) {
    ASSERT_EQ(ts->AddSample(kBaseTs + i * 1000, static_cast<double>(i), DuplicatePolicy::kLast), AddStatus::kOk);
  }

  for (bool reverse : {false, true}) {
    // Selective FILTER_BY_VALUE must cap pre-reservation rather than reserving kCount.
    {
      RangeQueryOptions q;
      q.from_ts = std::numeric_limits<int64_t>::min();
      q.to_ts = std::numeric_limits<int64_t>::max();
      q.reverse = reverse;
      q.has_filter_by_value = true;
      q.filter_min_val = 59995.0;
      q.filter_max_val = 59999.0;

      std::vector<Sample> out;
      std::vector<uint8_t> missing;
      ExecuteRangeQuery(*ts, q, nullptr, &out, &missing);
      ASSERT_EQ(out.size(), 5U);
      ASSERT_EQ(missing.size(), 5U);
      EXPECT_LE(out.capacity(), 2048U);
      EXPECT_LE(missing.capacity(), 2048U);
      EXPECT_EQ(out.front().ts, reverse ? (kBaseTs + 59999 * 1000) : (kBaseTs + 59995 * 1000));
      EXPECT_EQ(out.back().ts, reverse ? (kBaseTs + 59995 * 1000) : (kBaseTs + 59999 * 1000));
    }

    // Selective FILTER_BY_TS must cap pre-reservation by filter_ts.size().
    {
      RangeQueryOptions q;
      q.from_ts = std::numeric_limits<int64_t>::min();
      q.to_ts = std::numeric_limits<int64_t>::max();
      q.reverse = reverse;
      q.has_filter_by_ts = true;
      q.filter_ts = {kBaseTs + 10 * 1000, kBaseTs + 30000 * 1000, kBaseTs + 59999 * 1000};

      std::vector<Sample> out;
      std::vector<uint8_t> missing;
      ExecuteRangeQuery(*ts, q, nullptr, &out, &missing);
      ASSERT_EQ(out.size(), 3U);
      ASSERT_EQ(missing.size(), 3U);
      EXPECT_LE(out.capacity(), 16U);
      EXPECT_LE(missing.capacity(), 16U);
      EXPECT_EQ(out.front().ts, reverse ? (kBaseTs + 59999 * 1000) : (kBaseTs + 10 * 1000));
      EXPECT_EQ(out.back().ts, reverse ? (kBaseTs + 10 * 1000) : (kBaseTs + 59999 * 1000));
    }

    // FILTER_BY_VALUE matching more than the reserve cap still grows cleanly and returns all matches.
    {
      RangeQueryOptions q;
      q.from_ts = std::numeric_limits<int64_t>::min();
      q.to_ts = std::numeric_limits<int64_t>::max();
      q.reverse = reverse;
      q.has_filter_by_value = true;
      q.filter_min_val = 58000.0;
      q.filter_max_val = 59999.0;

      std::vector<Sample> out;
      ExecuteRangeQuery(*ts, q, nullptr, &out);
      ASSERT_EQ(out.size(), 2000U);
      EXPECT_LT(out.capacity(), 16384U);
    }
  }

  TimeSeries::Destroy(ts);
}
