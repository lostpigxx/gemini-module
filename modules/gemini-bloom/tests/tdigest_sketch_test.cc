#include <gtest/gtest.h>
#include "tdigest_sketch.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>
#include <vector>

// --- Create ---

TEST(TdigestSketchTest, CreateRejectsInvalidParameters) {
  EXPECT_FALSE(TdigestSketch::Create(0.0).has_value());
  EXPECT_FALSE(TdigestSketch::Create(kTdigestMinCompression - 1.0).has_value());
  EXPECT_FALSE(TdigestSketch::Create(kTdigestMaxCompression + 1.0).has_value());
  EXPECT_FALSE(TdigestSketch::Create(std::nan("")).has_value());
}

TEST(TdigestSketchTest, CreateSucceedsWithinBounds) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());
  EXPECT_DOUBLE_EQ(sketch->Compression(), 100.0);
  EXPECT_EQ(sketch->NumCentroids(), 0u);
  EXPECT_EQ(sketch->NumBuffered(), 0u);
  EXPECT_TRUE(sketch->Empty());
}

TEST(TdigestSketchTest, MoveSemantics) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());
  sketch->Add(1.0);

  TdigestSketch moved = std::move(*sketch);
  EXPECT_FALSE(moved.Empty());
  EXPECT_TRUE(sketch->Empty());
  EXPECT_EQ(sketch->GetBufferArray(), nullptr);
}

// --- Empty-sketch sentinel values ---

TEST(TdigestSketchTest, EmptySketchSentinels) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());

  EXPECT_TRUE(std::isnan(sketch->Quantile(0.5)));
  EXPECT_TRUE(std::isnan(sketch->Cdf(1.0)));
  EXPECT_TRUE(std::isnan(sketch->Min()));
  EXPECT_TRUE(std::isnan(sketch->Max()));
  EXPECT_TRUE(std::isnan(sketch->TrimmedMean(0.1, 0.9)));
  EXPECT_TRUE(std::isnan(sketch->ByRank(0)));
  EXPECT_TRUE(std::isnan(sketch->ByRevRank(0)));
  EXPECT_EQ(sketch->Rank(1.0), -2);
  EXPECT_EQ(sketch->RevRank(1.0), -2);
}

// --- Add / basic quantiles ---

TEST(TdigestSketchTest, AddRejectsInvalidValues) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());
  EXPECT_FALSE(sketch->Add(std::nan(""), 1.0));
  EXPECT_FALSE(sketch->Add(1.0, 0.0));
  EXPECT_FALSE(sketch->Add(1.0, -1.0));
  EXPECT_FALSE(sketch->Add(1.0, std::nan("")));
}

TEST(TdigestSketchTest, MinMaxTrackedExactly) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());
  for (int i = 1; i <= 1000; i++) sketch->Add(static_cast<double>(i));

  EXPECT_DOUBLE_EQ(sketch->Min(), 1.0);
  EXPECT_DOUBLE_EQ(sketch->Max(), 1000.0);
  EXPECT_DOUBLE_EQ(sketch->Quantile(0.0), 1.0);
  EXPECT_DOUBLE_EQ(sketch->Quantile(1.0), 1000.0);
}

TEST(TdigestSketchTest, QuantileApproximatesUniformDistribution) {
  auto sketch = TdigestSketch::Create(200.0);
  ASSERT_TRUE(sketch.has_value());
  for (int i = 1; i <= 10000; i++) sketch->Add(static_cast<double>(i));

  double median = sketch->Quantile(0.5);
  EXPECT_NEAR(median, 5000.0, 200.0);

  double p90 = sketch->Quantile(0.9);
  EXPECT_NEAR(p90, 9000.0, 300.0);
}

TEST(TdigestSketchTest, CdfIsMonotonic) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());
  for (int i = 1; i <= 500; i++) sketch->Add(static_cast<double>(i));

  EXPECT_DOUBLE_EQ(sketch->Cdf(0.0), 0.0);
  EXPECT_DOUBLE_EQ(sketch->Cdf(501.0), 1.0);
  double lastCdf = -1.0;
  for (int v = 0; v <= 500; v += 50) {
    double c = sketch->Cdf(static_cast<double>(v));
    EXPECT_GE(c, lastCdf);
    lastCdf = c;
  }
}

// --- Rank / RevRank sentinels and behavior ---

TEST(TdigestSketchTest, RankSentinelsAtBoundaries) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());
  for (int i = 1; i <= 100; i++) sketch->Add(static_cast<double>(i));

  EXPECT_EQ(sketch->Rank(0.0), -1);
  EXPECT_EQ(sketch->Rank(1000.0), 100);
  EXPECT_EQ(sketch->RevRank(1000.0), -1);
  EXPECT_EQ(sketch->RevRank(0.0), 100);
}

TEST(TdigestSketchTest, ByRankExactAtBoundaries) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());
  for (int i = 1; i <= 100; i++) sketch->Add(static_cast<double>(i));

  EXPECT_DOUBLE_EQ(sketch->ByRank(0), sketch->Min());
  EXPECT_DOUBLE_EQ(sketch->ByRank(99), sketch->Max());
  EXPECT_TRUE(std::isinf(sketch->ByRank(100)));
  EXPECT_GT(sketch->ByRank(100), 0.0);
}

TEST(TdigestSketchTest, ByRevRankExactAtBoundaries) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());
  for (int i = 1; i <= 100; i++) sketch->Add(static_cast<double>(i));

  EXPECT_DOUBLE_EQ(sketch->ByRevRank(0), sketch->Max());
  EXPECT_DOUBLE_EQ(sketch->ByRevRank(99), sketch->Min());
  EXPECT_TRUE(std::isinf(sketch->ByRevRank(100)));
  EXPECT_LT(sketch->ByRevRank(100), 0.0);
}

// --- TrimmedMean ---

TEST(TdigestSketchTest, TrimmedMeanRejectsInvalidQuantiles) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());
  for (int i = 1; i <= 100; i++) sketch->Add(static_cast<double>(i));

  EXPECT_TRUE(std::isnan(sketch->TrimmedMean(-0.1, 0.9)));
  EXPECT_TRUE(std::isnan(sketch->TrimmedMean(0.1, 1.1)));
  EXPECT_TRUE(std::isnan(sketch->TrimmedMean(0.5, 0.5)));
  EXPECT_TRUE(std::isnan(sketch->TrimmedMean(0.6, 0.4)));
}

TEST(TdigestSketchTest, TrimmedMeanApproximatesUntrimmedMeanOnFullRange) {
  auto sketch = TdigestSketch::Create(200.0);
  ASSERT_TRUE(sketch.has_value());
  for (int i = 1; i <= 1000; i++) sketch->Add(static_cast<double>(i));

  double mean = sketch->TrimmedMean(0.0, 1.0);
  EXPECT_NEAR(mean, 500.5, 20.0);
}

// --- Reset ---

TEST(TdigestSketchTest, ResetClearsState) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());
  for (int i = 1; i <= 100; i++) sketch->Add(static_cast<double>(i));
  ASSERT_FALSE(sketch->Empty());

  sketch->Reset();
  EXPECT_TRUE(sketch->Empty());
  EXPECT_EQ(sketch->NumCentroids(), 0u);
  EXPECT_EQ(sketch->NumBuffered(), 0u);
  EXPECT_TRUE(std::isnan(sketch->Min()));
}

// --- SetCompression ---

TEST(TdigestSketchTest, SetCompressionValidatesRange) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());
  EXPECT_TRUE(sketch->SetCompression(50.0));
  EXPECT_DOUBLE_EQ(sketch->Compression(), 50.0);
  EXPECT_FALSE(sketch->SetCompression(0.0));
  EXPECT_DOUBLE_EQ(sketch->Compression(), 50.0);
}

// --- Merge ---

TEST(TdigestSketchTest, MergeCombinesSourcesIntoDestination) {
  auto a = TdigestSketch::Create(100.0);
  auto b = TdigestSketch::Create(100.0);
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());

  for (int i = 1; i <= 500; i++) a->Add(static_cast<double>(i));
  for (int i = 501; i <= 1000; i++) b->Add(static_cast<double>(i));

  auto dest = TdigestSketch::Create(100.0);
  ASSERT_TRUE(dest.has_value());

  const TdigestSketch* sources[] = {&*a, &*b};
  ASSERT_TRUE(dest->Merge(sources));

  EXPECT_DOUBLE_EQ(dest->Min(), 1.0);
  EXPECT_DOUBLE_EQ(dest->Max(), 1000.0);
  EXPECT_NEAR(dest->TotalWeight(), 1000.0, 0.001);
  EXPECT_NEAR(dest->Quantile(0.5), 500.0, 200.0);
}

TEST(TdigestSketchTest, MergeWithEmptySourcesLeavesDestinationEmptyIfAllEmpty) {
  auto a = TdigestSketch::Create(100.0);
  auto b = TdigestSketch::Create(100.0);
  auto dest = TdigestSketch::Create(100.0);
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());
  ASSERT_TRUE(dest.has_value());

  const TdigestSketch* sources[] = {&*a, &*b};
  ASSERT_TRUE(dest->Merge(sources));
  EXPECT_TRUE(dest->Empty());
}

// --- Clone ---

TEST(TdigestSketchTest, CloneDeepCopiesState) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());
  for (int i = 1; i <= 200; i++) sketch->Add(static_cast<double>(i));
  sketch->Compress();

  auto clone = sketch->Clone();
  ASSERT_TRUE(clone.has_value());
  EXPECT_NE(clone->GetCentroidArray(), sketch->GetCentroidArray());
  EXPECT_EQ(clone->NumCentroids(), sketch->NumCentroids());
  EXPECT_DOUBLE_EQ(clone->Min(), sketch->Min());
  EXPECT_DOUBLE_EQ(clone->Max(), sketch->Max());

  sketch->Add(10000.0);
  sketch->Compress();
  EXPECT_NE(clone->Max(), sketch->Max());
}

// --- AllocateForLoad / AppendCentroidForLoad / AppendBufferedForLoad ---

TEST(TdigestSketchTest, LoadHelpersReconstructState) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());

  ASSERT_TRUE(sketch->AllocateForLoad(2, 1));
  sketch->AppendCentroidForLoad(10.0, 5.0);
  sketch->AppendCentroidForLoad(20.0, 5.0);
  sketch->AppendBufferedForLoad(30.0, 1.0);
  sketch->SetBookkeepingForLoad(10.0, 1.0, 10.0, 30.0, 3);

  EXPECT_EQ(sketch->NumCentroids(), 2u);
  EXPECT_EQ(sketch->NumBuffered(), 1u);
  EXPECT_DOUBLE_EQ(sketch->MergedWeight(), 10.0);
  EXPECT_DOUBLE_EQ(sketch->UnmergedWeight(), 1.0);
  EXPECT_DOUBLE_EQ(sketch->Min(), 10.0);
  EXPECT_DOUBLE_EQ(sketch->Max(), 30.0);
  EXPECT_EQ(sketch->NumCompressions(), 3u);
}

TEST(TdigestSketchTest, HugeWeightRankDoesNotOverflowUB) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());
  ASSERT_TRUE(sketch->AllocateForLoad(1, 0));
  sketch->AppendCentroidForLoad(10.0, 1e30);
  sketch->SetBookkeepingForLoad(1e30, 0.0, 10.0, 10.0, 1);
  EXPECT_EQ(sketch->Rank(20.0), INT64_MAX);
  EXPECT_EQ(sketch->RevRank(0.0), INT64_MAX);
}

TEST(TdigestSketchTest, K1ScaleFunctionHighTailAccuracyOnHeavyTailedData) {
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch.has_value());
  constexpr int kN = 100000;
  std::vector<double> vals(kN);
  // Deterministic exponential-like heavy-tailed samples via inverse CDF.
  uint64_t s = 0xdeadbeefcafebabeULL;
  for (int i = 0; i < kN; i++) {
    s = s * 6364136223846793005ULL + 1442695040888963407ULL;
    double u = (static_cast<double>(s >> 11) + 0.5) / 9007199254740992.0;
    double v = -std::log(1.0 - u);
    vals[i] = v;
    ASSERT_TRUE(sketch->Add(v));
  }
  sketch->Compress();
  std::sort(vals.begin(), vals.end());

  auto CheckQ = [&](double q, double maxRelErr) {
    double exact = vals[static_cast<size_t>(q * (kN - 1))];
    double est = sketch->Quantile(q);
    double relErr = std::fabs(est - exact) / exact;
    EXPECT_LT(relErr, maxRelErr) << "q=" << q << " est=" << est << " exact=" << exact;
  };
  // Flat bucketing previously had ~80% error at p99.9 and ~32% at p99.99.
  // With Dunning-Ertl k1 arcsin scaling, tail error is < 2%!
  CheckQ(0.50, 0.02);
  CheckQ(0.90, 0.02);
  CheckQ(0.99, 0.02);
  CheckQ(0.999, 0.03);
  CheckQ(0.9999, 0.05);
}

TEST(TdigestSketchTest, FoldPreservesEndpointsAndWeightAcrossPasses) {
  for (size_t n : {16u, 17u, 100u}) {
    std::vector<TdigestSketch::Centroid> pts;
    for (size_t i = 0; i < n; ++i) pts.push_back({double(i), double(i + 1)});
    auto count = TdigestSketch::FoldCentroids(pts.data(), n, 5);
    ASSERT_LE(count, 5u);
    ASSERT_GE(count, 3u);
    EXPECT_EQ(pts[0].mean, 0);
    EXPECT_EQ(pts[0].weight, 1);
    EXPECT_EQ(pts[count - 1].mean, n - 1);
    EXPECT_EQ(pts[count - 1].weight, n);
    double sum = 0;
    for (size_t i = 0; i < count; ++i) {
      if (i) EXPECT_LT(pts[i - 1].mean, pts[i].mean);
      sum += pts[i].weight;
    }
    EXPECT_EQ(sum, n * (n + 1) / 2);
  }
}

TEST(TdigestSketchTest, AlternatingSweepsKeepTheSameGroupsAcrossFlushAndMerge) {
  // At compression 1 the first interior group of 30 exactly reaches its tail
  // bound. Sweeping the other way mirrors the groups but keeps means sorted.
  constexpr std::array<double, 6> weights{1, 30, 116, 93, 15, 1};
  std::vector<double> pending(255);
  std::iota(pending.rbegin(), pending.rend(), 1.0);
  auto source = TdigestSketch::Create(1.0);
  ASSERT_TRUE(source && source->AddBatch(pending));
  const TdigestSketch* sources[] = {&*source};

  for (bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    auto digest = TdigestSketch::Create(1.0);
    ASSERT_TRUE(digest && digest->Add(0.0));
    if (reverse) {
      ASSERT_TRUE(digest->Compress());
    }
    auto merged = digest->Clone();
    ASSERT_TRUE(merged && merged->Merge(sources));

    // A buffered zero triggers an exact-threshold batch flush. With the zero
    // already compressed, an explicit flush performs the reverse sweep.
    ASSERT_TRUE(digest->AddBatch(pending));
    if (reverse) {
      ASSERT_TRUE(digest->Compress());
    }
    for (auto* result : {&*digest, &*merged}) {
      ASSERT_EQ(result->NumCentroids(), weights.size());
      EXPECT_EQ(result->NumBuffered(), 0u);
      EXPECT_EQ(result->NumCompressions(), reverse ? 2u : 1u);
      EXPECT_EQ(result->MergedWeight(), 256.0);
      double before = 0.0;
      for (size_t i = 0; i < weights.size(); ++i) {
        const double weight = weights[reverse ? weights.size() - 1 - i : i];
        const double mid = before + weight / 2;
        EXPECT_EQ(result->GetCentroidArray()[i].weight, weight);
        EXPECT_DOUBLE_EQ(result->GetCentroidArray()[i].mean, mid - 0.5);
        EXPECT_EQ(result->GetPrefixWeightsArray()[i], mid);
        before += weight;
      }
    }
  }
}

TEST(TdigestSketchTest, BatchCommitAcrossFlushes) {
  auto sketch = TdigestSketch::Create(100);
  ASSERT_TRUE(sketch);
  ASSERT_TRUE(sketch->Add(2));
  std::vector<double> batch(999, 3);
  batch.back() = std::nan("");
  EXPECT_FALSE(sketch->AddBatch(batch));
  EXPECT_EQ(sketch->TotalWeight(), 1);
  EXPECT_EQ(sketch->NumCompressions(), 0u);
  batch.back() = 5;
  ASSERT_TRUE(sketch->AddBatch(batch));
  EXPECT_EQ(sketch->TotalWeight(), 1000);
  EXPECT_EQ(sketch->NumCompressions(), 2u);
  ASSERT_TRUE(sketch->Compress());
  EXPECT_EQ(sketch->NumBuffered(), 0u);
  EXPECT_EQ(sketch->Max(), 5);
}

TEST(TdigestSketchTest, ExtremeFiniteValuesDoNotOverflowOnMergeOrQuery) {
  auto src = TdigestSketch::Create(1.0);
  ASSERT_TRUE(src);
  ASSERT_TRUE(src->Add(-1.5e308));
  ASSERT_TRUE(src->Add(-1.0e308));
  ASSERT_TRUE(src->Add(1.0e308));
  ASSERT_TRUE(src->Add(1.5e308));

  auto dst = TdigestSketch::Create(1.0);
  ASSERT_TRUE(dst);
  const TdigestSketch* list[] = {&(*src)};
  ASSERT_TRUE(dst->Merge(list));

  ASSERT_GT(dst->NumCentroids(), 0u);
  for (uint32_t i = 0; i < dst->NumCentroids(); i++) {
    const auto& c = dst->GetCentroidArray()[i];
    EXPECT_TRUE(std::isfinite(c.mean));
    EXPECT_GE(c.mean, -1.5e308);
    EXPECT_LE(c.mean, 1.5e308);
    if (i > 0) EXPECT_GE(c.mean, dst->GetCentroidArray()[i - 1].mean);
  }
  double p50 = dst->Quantile(0.5);
  double p75 = dst->Quantile(0.75);
  EXPECT_TRUE(std::isfinite(p50));
  EXPECT_TRUE(std::isfinite(p75));
  EXPECT_GE(p50, -1.5e308);
  EXPECT_LE(p50, 1.5e308);
  EXPECT_GE(p75, -1.5e308);
  EXPECT_LE(p75, 1.5e308);

  // Opposite-sign interpolation median must be finite (0.0), not inf.
  auto pair = TdigestSketch::Create(100.0);
  ASSERT_TRUE(pair);
  ASSERT_TRUE(pair->Add(-1.0e308));
  ASSERT_TRUE(pair->Add(1.0e308));
  double med = pair->Quantile(0.5);
  EXPECT_TRUE(std::isfinite(med));
  EXPECT_DOUBLE_EQ(med, 0.0);

  // TrimmedMean over large same-sign values must not overflow to inf.
  auto big = TdigestSketch::Create(100.0);
  ASSERT_TRUE(big);
  ASSERT_TRUE(big->Add(1.0e308));
  ASSERT_TRUE(big->Add(1.0e308));
  double tm = big->TrimmedMean(0.0, 1.0);
  EXPECT_TRUE(std::isfinite(tm));
  EXPECT_DOUBLE_EQ(tm, 1.0e308);
}

TEST(TdigestSketchTest, DuplicateHeavyDistributionsPreserveQuantileAccuracy) {
  // 99 zeros + 1 outlier 100 at default compression 100 (Issue #101 P2-5)
  auto zeroDom = TdigestSketch::Create(100.0);
  ASSERT_TRUE(zeroDom);
  for (int i = 0; i < 99; i++) ASSERT_TRUE(zeroDom->Add(0.0));
  ASSERT_TRUE(zeroDom->Add(100.0));
  EXPECT_DOUBLE_EQ(zeroDom->Quantile(0.50), 0.0);
  EXPECT_DOUBLE_EQ(zeroDom->Quantile(0.90), 0.0);
  EXPECT_DOUBLE_EQ(zeroDom->Quantile(0.95), 0.0);
  EXPECT_DOUBLE_EQ(zeroDom->Quantile(0.98), 0.0);

  // Larger scale: 99,000 zeros + 1,000 outliers 100
  auto largeZeroDom = TdigestSketch::Create(100.0);
  ASSERT_TRUE(largeZeroDom);
  for (int i = 0; i < 99000; i++) ASSERT_TRUE(largeZeroDom->Add(0.0));
  for (int i = 0; i < 1000; i++) ASSERT_TRUE(largeZeroDom->Add(100.0));
  EXPECT_DOUBLE_EQ(largeZeroDom->Quantile(0.50), 0.0);
  EXPECT_DOUBLE_EQ(largeZeroDom->Quantile(0.90), 0.0);
  EXPECT_DOUBLE_EQ(largeZeroDom->Quantile(0.95), 0.0);
  EXPECT_DOUBLE_EQ(largeZeroDom->Quantile(0.98), 0.0);

  // All identical values
  auto allSame = TdigestSketch::Create(100.0);
  ASSERT_TRUE(allSame);
  for (int i = 0; i < 5000; i++) ASSERT_TRUE(allSame->Add(42.0));
  EXPECT_DOUBLE_EQ(allSame->Quantile(0.0), 42.0);
  EXPECT_DOUBLE_EQ(allSame->Quantile(0.5), 42.0);
  EXPECT_DOUBLE_EQ(allSame->Quantile(0.99), 42.0);
  EXPECT_DOUBLE_EQ(allSame->Quantile(1.0), 42.0);

  // Bimodal: 5000 zeros + 5000 hundreds
  auto bimodal = TdigestSketch::Create(100.0);
  ASSERT_TRUE(bimodal);
  for (int i = 0; i < 5000; i++) ASSERT_TRUE(bimodal->Add(0.0));
  for (int i = 0; i < 5000; i++) ASSERT_TRUE(bimodal->Add(100.0));
  EXPECT_DOUBLE_EQ(bimodal->Quantile(0.25), 0.0);
  EXPECT_DOUBLE_EQ(bimodal->Quantile(0.45), 0.0);
  EXPECT_DOUBLE_EQ(bimodal->Quantile(0.55), 100.0);
  EXPECT_DOUBLE_EQ(bimodal->Quantile(0.75), 100.0);

  // Batch merge: 99 zeros compressed separately, merged with 1 outlier 100
  auto sZeros = TdigestSketch::Create(100.0);
  auto sOutlier = TdigestSketch::Create(100.0);
  auto merged = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sZeros && sOutlier && merged);
  for (int i = 0; i < 99; i++) ASSERT_TRUE(sZeros->Add(0.0));
  ASSERT_TRUE(sZeros->Compress());
  ASSERT_TRUE(sOutlier->Add(100.0));
  ASSERT_TRUE(sOutlier->Compress());
  const TdigestSketch* srcs[] = {&*sZeros, &*sOutlier};
  ASSERT_TRUE(merged->Merge(srcs));
  EXPECT_DOUBLE_EQ(merged->Quantile(0.50), 0.0);
  EXPECT_DOUBLE_EQ(merged->Quantile(0.90), 0.0);
  EXPECT_DOUBLE_EQ(merged->Quantile(0.95), 0.0);
}

TEST(TdigestSketchTest, ByRankAndByRevRankAgreeAtAllPositions) {
  // Exact 3-element check (Issue #101 P2-6)
  auto small = TdigestSketch::Create(100.0);
  ASSERT_TRUE(small);
  ASSERT_TRUE(small->Add(10.0));
  ASSERT_TRUE(small->Add(20.0));
  ASSERT_TRUE(small->Add(30.0));
  EXPECT_DOUBLE_EQ(small->ByRank(0), 10.0);
  EXPECT_DOUBLE_EQ(small->ByRank(1), 20.0);
  EXPECT_DOUBLE_EQ(small->ByRank(2), 30.0);
  EXPECT_DOUBLE_EQ(small->ByRevRank(0), 30.0);
  EXPECT_DOUBLE_EQ(small->ByRevRank(1), 20.0);
  EXPECT_DOUBLE_EQ(small->ByRevRank(2), 10.0);
  EXPECT_DOUBLE_EQ(small->Quantile(0.5), 20.0);

  // Full symmetry across all valid indices on larger sketch
  auto sketch = TdigestSketch::Create(100.0);
  ASSERT_TRUE(sketch);
  constexpr int kN = 100;
  for (int i = 1; i <= kN; i++) ASSERT_TRUE(sketch->Add(static_cast<double>(i)));
  for (int i = 0; i < kN; i++) {
    EXPECT_DOUBLE_EQ(sketch->ByRank(i), sketch->ByRevRank(kN - 1 - i)) << "index i=" << i;
  }
  EXPECT_TRUE(std::isinf(sketch->ByRank(kN)) && sketch->ByRank(kN) > 0.0);
  EXPECT_TRUE(std::isinf(sketch->ByRevRank(kN)) && sketch->ByRevRank(kN) < 0.0);
}
