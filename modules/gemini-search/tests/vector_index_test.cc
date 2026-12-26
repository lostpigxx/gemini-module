#include <gtest/gtest.h>
#include "vector_index.h"

#include <cmath>
#include <cstring>
#include <random>
#include <string>
#include <vector>

// =============================================================
// Distance functions
// =============================================================

TEST(DistanceTest, L2IdenticalVectorsZero) {
  float a[] = {1, 2, 3};
  EXPECT_FLOAT_EQ(L2Distance(a, a, 3), 0.0f);
}

TEST(DistanceTest, L2KnownValues) {
  float a[] = {0, 0, 0};
  float b[] = {3, 4, 0};
  EXPECT_FLOAT_EQ(L2Distance(a, b, 3), 25.0f);
}

TEST(DistanceTest, L2SingleDim) {
  float a[] = {5};
  float b[] = {8};
  EXPECT_FLOAT_EQ(L2Distance(a, b, 1), 9.0f);
}

TEST(DistanceTest, CosineParallelVectors) {
  float a[] = {1, 0, 0};
  float b[] = {2, 0, 0};
  EXPECT_NEAR(CosineDistance(a, b, 3), 0.0f, 1e-6f);
}

TEST(DistanceTest, CosineOrthogonalVectors) {
  float a[] = {1, 0, 0};
  float b[] = {0, 1, 0};
  EXPECT_NEAR(CosineDistance(a, b, 3), 1.0f, 1e-6f);
}

TEST(DistanceTest, CosineOppositeVectors) {
  float a[] = {1, 0};
  float b[] = {-1, 0};
  EXPECT_NEAR(CosineDistance(a, b, 2), 2.0f, 1e-6f);
}

TEST(DistanceTest, CosineZeroVectorReturnsOne) {
  float a[] = {0, 0, 0};
  float b[] = {1, 2, 3};
  EXPECT_FLOAT_EQ(CosineDistance(a, b, 3), 1.0f);
}

TEST(DistanceTest, IPKnownValues) {
  float a[] = {1, 2, 3};
  float b[] = {4, 5, 6};
  // dot = 1*4 + 2*5 + 3*6 = 32, IP distance = -32
  EXPECT_FLOAT_EQ(InnerProductDistance(a, b, 3), -32.0f);
}

TEST(DistanceTest, IPOrthogonal) {
  float a[] = {1, 0};
  float b[] = {0, 1};
  EXPECT_FLOAT_EQ(InnerProductDistance(a, b, 2), 0.0f);
}

// =============================================================
// FlatVectorIndex
// =============================================================

TEST(FlatVectorIndexTest, AddAndKnnL2) {
  FlatVectorIndex idx(3, DistanceMetric::kL2);
  float v1[] = {0, 0, 0};
  float v2[] = {1, 0, 0};
  float v3[] = {10, 0, 0};
  idx.Add("close", v1);
  idx.Add("mid", v2);
  idx.Add("far", v3);

  float query[] = {0, 0, 0};
  auto results = idx.KnnQuery(query, 2);
  ASSERT_EQ(results.size(), 2u);
  EXPECT_EQ(results[0].doc_id, "close");
  EXPECT_EQ(results[1].doc_id, "mid");
  EXPECT_FLOAT_EQ(results[0].score, 0.0f);
  EXPECT_FLOAT_EQ(results[1].score, 1.0f);
}

TEST(FlatVectorIndexTest, KnnCosine) {
  FlatVectorIndex idx(2, DistanceMetric::kCosine);
  float v1[] = {1, 0};
  float v2[] = {0, 1};
  float v3[] = {0.7f, 0.7f};
  idx.Add("x_axis", v1);
  idx.Add("y_axis", v2);
  idx.Add("diagonal", v3);

  float query[] = {1, 0};
  auto results = idx.KnnQuery(query, 3);
  ASSERT_EQ(results.size(), 3u);
  EXPECT_EQ(results[0].doc_id, "x_axis");
  EXPECT_NEAR(results[0].score, 0.0f, 1e-5f);
}

TEST(FlatVectorIndexTest, KnnIP) {
  FlatVectorIndex idx(2, DistanceMetric::kIP);
  float v1[] = {1, 0};
  float v2[] = {0, 1};
  float v3[] = {1, 1};
  idx.Add("a", v1);
  idx.Add("b", v2);
  idx.Add("c", v3);

  float query[] = {1, 1};
  auto results = idx.KnnQuery(query, 3);
  ASSERT_EQ(results.size(), 3u);
  // c: dot=2, score=-2 (lowest = best)
  EXPECT_EQ(results[0].doc_id, "c");
  EXPECT_FLOAT_EQ(results[0].score, -2.0f);
}

TEST(FlatVectorIndexTest, KnnKGreaterThanSize) {
  FlatVectorIndex idx(2, DistanceMetric::kL2);
  float v[] = {1, 1};
  idx.Add("only", v);

  float query[] = {0, 0};
  auto results = idx.KnnQuery(query, 100);
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results[0].doc_id, "only");
}

TEST(FlatVectorIndexTest, EmptyIndexReturnsEmpty) {
  FlatVectorIndex idx(3, DistanceMetric::kL2);
  float query[] = {1, 2, 3};
  auto results = idx.KnnQuery(query, 5);
  EXPECT_TRUE(results.empty());
}

TEST(FlatVectorIndexTest, RemoveDoc) {
  FlatVectorIndex idx(2, DistanceMetric::kL2);
  float v1[] = {0, 0};
  float v2[] = {1, 1};
  idx.Add("a", v1);
  idx.Add("b", v2);
  EXPECT_TRUE(idx.Remove("a"));
  EXPECT_FALSE(idx.Remove("a"));

  float query[] = {0, 0};
  auto results = idx.KnnQuery(query, 10);
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results[0].doc_id, "b");
}

TEST(FlatVectorIndexTest, ReplaceDoc) {
  FlatVectorIndex idx(2, DistanceMetric::kL2);
  float v1[] = {0, 0};
  float v2[] = {10, 10};
  idx.Add("doc", v1);
  idx.Add("doc", v2);
  EXPECT_EQ(idx.Size(), 1u);

  float query[] = {0, 0};
  auto results = idx.KnnQuery(query, 1);
  EXPECT_FLOAT_EQ(results[0].score, 200.0f);
}

TEST(FlatVectorIndexTest, SizeTracking) {
  FlatVectorIndex idx(2, DistanceMetric::kL2);
  EXPECT_EQ(idx.Size(), 0u);
  float v[] = {1, 2};
  idx.Add("a", v);
  EXPECT_EQ(idx.Size(), 1u);
  idx.Add("b", v);
  EXPECT_EQ(idx.Size(), 2u);
  idx.Remove("a");
  EXPECT_EQ(idx.Size(), 1u);
}

TEST(FlatVectorIndexTest, DimAndMetric) {
  FlatVectorIndex idx(128, DistanceMetric::kCosine);
  EXPECT_EQ(idx.Dim(), 128u);
  EXPECT_EQ(idx.Metric(), DistanceMetric::kCosine);
}

TEST(FlatVectorIndexTest, Clear) {
  FlatVectorIndex idx(2, DistanceMetric::kL2);
  float v[] = {1, 2};
  idx.Add("a", v);
  idx.Add("b", v);
  idx.Clear();
  EXPECT_EQ(idx.Size(), 0u);
}

// =============================================================
// VectorFieldIndices
// =============================================================

TEST(VectorFieldIndicesTest, GetOrCreateAndGet) {
  VectorFieldIndices indices;
  VectorFieldParams params;
  params.dim = 3;
  params.metric = DistanceMetric::kL2;
  auto& idx = indices.GetOrCreate("emb", params);
  float v[] = {1, 2, 3};
  idx.Add("doc1", v);

  const auto* ptr = indices.Get("emb");
  ASSERT_NE(ptr, nullptr);
  EXPECT_EQ(ptr->Size(), 1u);
}

TEST(VectorFieldIndicesTest, GetNonexistent) {
  VectorFieldIndices indices;
  EXPECT_EQ(indices.Get("nope"), nullptr);
}

TEST(VectorFieldIndicesTest, Clear) {
  VectorFieldIndices indices;
  VectorFieldParams p1;
  p1.dim = 2;
  p1.metric = DistanceMetric::kL2;
  VectorFieldParams p2;
  p2.dim = 4;
  p2.metric = DistanceMetric::kCosine;
  indices.GetOrCreate("a", p1);
  indices.GetOrCreate("b", p2);
  indices.Clear();
  EXPECT_EQ(indices.Get("a"), nullptr);
  EXPECT_EQ(indices.Get("b"), nullptr);
}

TEST(VectorFieldIndicesTest, GetOrCreateHnsw) {
  VectorFieldIndices indices;
  VectorFieldParams params;
  params.algorithm = VectorAlgorithm::kHnsw;
  params.dim = 3;
  params.metric = DistanceMetric::kL2;
  params.m = 8;
  params.ef_construction = 100;
  auto& idx = indices.GetOrCreate("emb", params);
  float v[] = {1, 2, 3};
  idx.Add("doc1", v);
  EXPECT_EQ(idx.Size(), 1u);
}

TEST(VectorPrecisionTest, Float16RoundTrip) {
  float vals[] = {0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 3.140625f, -42.5f, 0.0001f};
  for (float v : vals) {
    uint16_t h = Float32ToFloat16(v);
    float back = Float16ToFloat32(h);
    EXPECT_NEAR(back, v, std::max(1e-3f, std::fabs(v) * 2e-3f));
  }
}

TEST(VectorPrecisionTest, BFloat16RoundTrip) {
  float vals[] = {0.0f, 1.0f, -1.0f, 3.14159f, -123.5f, 1e-6f, 1e10f};
  for (float v : vals) {
    uint16_t bf = Float32ToBFloat16(v);
    float back = BFloat16ToFloat32(bf);
    EXPECT_NEAR(back, v, std::max(1e-7f, std::fabs(v) * 1e-2f));
  }
}

TEST(VectorPrecisionTest, DecodeVectorBlobFloat16AndBFloat16) {
  uint16_t fp16[3] = {Float32ToFloat16(1.0f), Float32ToFloat16(-2.5f),
                      Float32ToFloat16(0.25f)};
  std::string blob16(reinterpret_cast<const char*>(fp16), sizeof(fp16));
  std::vector<float> out;
  ASSERT_TRUE(DecodeVectorBlob(blob16, 3, VectorDataType::kFloat16, out));
  ASSERT_EQ(out.size(), 3u);
  EXPECT_NEAR(out[0], 1.0f, 1e-3f);
  EXPECT_NEAR(out[1], -2.5f, 1e-3f);
  EXPECT_NEAR(out[2], 0.25f, 1e-3f);
  // Wrong size rejected
  EXPECT_FALSE(DecodeVectorBlob(blob16, 4, VectorDataType::kFloat16, out));

  uint16_t bf16[2] = {Float32ToBFloat16(2.0f), Float32ToBFloat16(-4.0f)};
  std::string blob_bf(reinterpret_cast<const char*>(bf16), sizeof(bf16));
  ASSERT_TRUE(DecodeVectorBlob(blob_bf, 2, VectorDataType::kBFloat16, out));
  EXPECT_NEAR(out[0], 2.0f, 1e-2f);
  EXPECT_NEAR(out[1], -4.0f, 1e-2f);
  EXPECT_FALSE(DecodeVectorBlob(blob_bf, 3, VectorDataType::kBFloat16, out));
}

TEST(VectorSq8Test, FlatSq8L2CosineIpAccuracyAndRemove) {
  for (auto metric : {DistanceMetric::kL2, DistanceMetric::kCosine, DistanceMetric::kIP}) {
    FlatVectorIndex idx(4, metric, VectorQuantization::kSq8);
    float v1[] = {1.0f, 0.0f, 0.0f, 0.0f};
    float v2[] = {0.0f, 1.0f, 0.0f, 0.0f};
    float v3[] = {0.9f, 0.1f, 0.0f, 0.0f};
    idx.Add("d1", v1);
    idx.Add("d2", v2);
    idx.Add("d3", v3);

    auto res = idx.KnnQuery(v1, 2);
    ASSERT_EQ(res.size(), 2u);
    EXPECT_EQ(res[0].doc_id, "d1");
    EXPECT_EQ(res[1].doc_id, "d3");

    EXPECT_TRUE(idx.Remove("d1"));
    EXPECT_EQ(idx.Size(), 2u);
    auto res2 = idx.KnnQuery(v1, 1);
    ASSERT_EQ(res2.size(), 1u);
    EXPECT_EQ(res2[0].doc_id, "d3");
  }
}


TEST(VectorSimdParityTest, AllMetricsAcrossArbitraryDimensions) {
  const size_t dims[] = {1, 2, 3, 4, 7, 8, 15, 16, 31, 64, 128, 384, 768};
  for (size_t dim : dims) {
    std::vector<float> a(dim), b(dim);
    for (size_t i = 0; i < dim; i++) {
      a[i] = std::sin(static_cast<float>(i) * 0.37f + 0.1f);
      b[i] = std::cos(static_cast<float>(i) * 0.53f - 0.2f);
    }
    // Scalar reference
    double ref_l2 = 0.0, ref_dot = 0.0, ref_na = 0.0, ref_nb = 0.0;
    for (size_t i = 0; i < dim; i++) {
      double d = static_cast<double>(a[i]) - static_cast<double>(b[i]);
      ref_l2 += d * d;
      ref_dot += static_cast<double>(a[i]) * static_cast<double>(b[i]);
      ref_na += static_cast<double>(a[i]) * static_cast<double>(a[i]);
      ref_nb += static_cast<double>(b[i]) * static_cast<double>(b[i]);
    }
    double ref_cos = 1.0 - ref_dot / std::sqrt(ref_na * ref_nb);
    double ref_ip = -ref_dot;

    EXPECT_NEAR(L2Distance(a.data(), b.data(), dim), ref_l2, 1e-3) << "dim=" << dim;
    EXPECT_NEAR(CosineDistance(a.data(), b.data(), dim), ref_cos, 1e-5) << "dim=" << dim;
    EXPECT_NEAR(InnerProductDistance(a.data(), b.data(), dim), ref_ip, 1e-3) << "dim=" << dim;
  }
}

TEST(VectorSimdParityTest, Sq8DistanceAllMetricsAcrossArbitraryDimensions) {
  const size_t dims[] = {1, 3, 7, 8, 15, 16, 31, 64, 128, 384, 768};
  for (size_t dim : dims) {
    std::vector<float> q(dim), v(dim), deq(dim);
    std::vector<uint8_t> qv(dim);
    for (size_t i = 0; i < dim; i++) {
      q[i] = std::sin(static_cast<float>(i) * 0.29f + 0.3f);
      v[i] = std::cos(static_cast<float>(i) * 0.41f - 0.1f);
    }
    Sq8Meta meta;
    QuantizeSq8(v.data(), dim, qv.data(), meta);
    DequantizeSq8(qv.data(), meta, dim, deq.data());

    EXPECT_NEAR(Sq8Distance(q.data(), qv.data(), meta, dim, DistanceMetric::kL2),
                L2Distance(q.data(), deq.data(), dim), 1e-3) << "dim=" << dim;
    EXPECT_NEAR(Sq8Distance(q.data(), qv.data(), meta, dim, DistanceMetric::kCosine),
                CosineDistance(q.data(), deq.data(), dim), 1e-5) << "dim=" << dim;
    EXPECT_NEAR(Sq8Distance(q.data(), qv.data(), meta, dim, DistanceMetric::kIP),
                InnerProductDistance(q.data(), deq.data(), dim), 1e-3) << "dim=" << dim;
  }
}

TEST(VectorSimdParityTest, BqHammingDistanceAcrossArbitraryDimensions) {
  const size_t dims[] = {1, 7, 63, 64, 65, 127, 128, 129, 384, 768, 1536};
  for (size_t dim : dims) {
    std::vector<float> a(dim), b(dim);
    size_t expected_diff = 0;
    for (size_t i = 0; i < dim; i++) {
      a[i] = std::sin(static_cast<float>(i) * 0.37f + 0.1f);
      b[i] = std::cos(static_cast<float>(i) * 0.53f - 0.2f);
      if ((a[i] >= 0.0f) != (b[i] >= 0.0f)) expected_diff++;
    }
    std::vector<uint64_t> ba(BqWords(dim)), bb(BqWords(dim));
    QuantizeBq(a.data(), dim, ba.data());
    QuantizeBq(b.data(), dim, bb.data());
    float expected = static_cast<float>(expected_diff) / static_cast<float>(dim);
    EXPECT_NEAR(BqHammingDistance(ba.data(), bb.data(), dim), expected, 1e-6f)
        << "dim=" << dim;
    EXPECT_FLOAT_EQ(BqHammingDistance(ba.data(), ba.data(), dim), 0.0f);
  }
}

TEST(FlatVectorIndexTest, BinaryQuantizationKnnFilteredAndRemove) {
  FlatVectorIndex idx(128, DistanceMetric::kCosine, VectorQuantization::kBq);
  std::vector<float> v1(128, 1.0f);
  std::vector<float> v2(128, -1.0f);
  std::vector<float> v3(128, 1.0f);
  for (size_t i = 0; i < 16; i++) v3[i] = -1.0f;

  idx.Add("d1", v1.data());
  idx.Add("d2", v2.data());
  idx.Add("d3", v3.data());
  EXPECT_EQ(idx.Size(), 3u);

  auto res = idx.KnnQuery(v1.data(), 3);
  ASSERT_EQ(res.size(), 3u);
  EXPECT_EQ(res[0].doc_id, "d1");
  EXPECT_FLOAT_EQ(res[0].score, 0.0f);
  EXPECT_EQ(res[1].doc_id, "d3");
  EXPECT_NEAR(res[1].score, 16.0f / 128.0f, 1e-6f);
  EXPECT_EQ(res[2].doc_id, "d2");
  EXPECT_FLOAT_EQ(res[2].score, 1.0f);

  auto filt = idx.KnnQueryFiltered(v1.data(), 2, {"d2", "d3"});
  ASSERT_EQ(filt.size(), 2u);
  EXPECT_EQ(filt[0].doc_id, "d3");

  auto rng = idx.RangeQuery(v1.data(), 0.2f);
  ASSERT_EQ(rng.size(), 2u);

  EXPECT_TRUE(idx.Remove("d1"));
  EXPECT_EQ(idx.Size(), 2u);
  auto after = idx.KnnQuery(v1.data(), 1);
  ASSERT_EQ(after.size(), 1u);
  EXPECT_EQ(after[0].doc_id, "d3");
}

TEST(VectorRabitqTest, FwhtRotationOrthogonalityAcrossDims) {
  const size_t dims[] = {1, 3, 16, 63, 64, 65, 128, 384, 768, 1536};
  for (size_t dim : dims) {
    const size_t d_pad = RabitqPaddedDim(dim);
    std::vector<float> a(dim), b(dim), ra(d_pad), rb(d_pad);
    for (size_t i = 0; i < dim; ++i) {
      a[i] = std::sin(static_cast<float>(i) * 0.29f + 0.3f);
      b[i] = std::cos(static_cast<float>(i) * 0.41f - 0.5f);
    }
    RabitqRotate(a.data(), dim, ra.data());
    RabitqRotate(b.data(), dim, rb.data());

    float na = VectorNormSq(a.data(), dim);
    float nra = VectorNormSq(ra.data(), d_pad);
    float dot = DotProduct(a.data(), b.data(), dim);
    float rdot = DotProduct(ra.data(), rb.data(), d_pad);
    EXPECT_NEAR(nra, na, 1e-3f * (1.0f + na)) << "dim=" << dim;
    EXPECT_NEAR(rdot, dot, 1e-3f * (1.0f + std::abs(dot) + na)) << "dim=" << dim;
  }
}

TEST(VectorRabitqTest, UnbiasedDistanceEstimatorAcrossMetricsAndDims) {
  const size_t dims[] = {64, 128, 384, 768};
  for (size_t dim : dims) {
    std::vector<float> x(dim), q(dim);
    for (size_t i = 0; i < dim; ++i) {
      x[i] = std::sin(static_cast<float>(i) * 0.17f + 0.2f);
      q[i] = x[i] + 0.25f * std::cos(static_cast<float>(i) * 0.31f);
    }
    std::vector<uint64_t> code(RabitqWords(dim));
    RabitqMeta meta;
    QuantizeRabitq(x.data(), dim, code.data(), meta);
    RabitqQuery rq;
    PrepareRabitqQuery(q.data(), dim, rq);

    float exact_cos = CosineDistance(q.data(), x.data(), dim);
    float est_cos = RabitqDistance(rq, code.data(), meta, DistanceMetric::kCosine);
    EXPECT_NEAR(est_cos, exact_cos, 0.15f) << "cos dim=" << dim;

    float exact_l2 = L2Distance(q.data(), x.data(), dim);
    float est_l2 = RabitqDistance(rq, code.data(), meta, DistanceMetric::kL2);
    EXPECT_NEAR(est_l2, exact_l2, 0.25f * (1.0f + exact_l2 + VectorNormSq(x.data(), dim)))
        << "l2 dim=" << dim;

    float exact_ip = InnerProductDistance(q.data(), x.data(), dim);
    float est_ip = RabitqDistance(rq, code.data(), meta, DistanceMetric::kIP);
    EXPECT_NEAR(est_ip, exact_ip, 0.20f * (1.0f + std::abs(exact_ip)))
        << "ip dim=" << dim;
  }

  // Zero-vector safety
  std::vector<float> zero(128, 0.0f);
  std::vector<uint64_t> zcode(RabitqWords(128));
  RabitqMeta zmeta;
  QuantizeRabitq(zero.data(), 128, zcode.data(), zmeta);
  RabitqQuery zrq;
  PrepareRabitqQuery(zero.data(), 128, zrq);
  EXPECT_FLOAT_EQ(RabitqDistance(zrq, zcode.data(), zmeta, DistanceMetric::kCosine), 1.0f);
  EXPECT_FLOAT_EQ(RabitqDistance(zrq, zcode.data(), zmeta, DistanceMetric::kL2), 0.0f);
  EXPECT_FLOAT_EQ(RabitqDistance(zrq, zcode.data(), zmeta, DistanceMetric::kIP), 0.0f);
}

TEST(FlatVectorIndexTest, RabitqKnnFilteredRangeRemoveAndRerank) {
  constexpr size_t DIM = 384;
  FlatVectorIndex idx(DIM, DistanceMetric::kCosine, VectorQuantization::kRabitq);
  FlatVectorIndex idx_fp16(DIM, DistanceMetric::kCosine, VectorQuantization::kRabitq,
                           VectorRerankType::kFp16, 4);
  std::vector<float> base(DIM), near_v(DIM), far_v(DIM);
  for (size_t i = 0; i < DIM; ++i) {
    base[i] = std::sin(static_cast<float>(i) * 0.23f);
    near_v[i] = base[i] + 0.5f * std::cos(static_cast<float>(i) * 0.71f);
    far_v[i] = -base[i];
  }
  idx.Add("d1", base.data());
  idx.Add("d2", far_v.data());
  idx.Add("d3", near_v.data());
  idx_fp16.Add("d1", base.data());
  idx_fp16.Add("d2", far_v.data());
  idx_fp16.Add("d3", near_v.data());

  auto res = idx.KnnQuery(base.data(), 3);
  ASSERT_EQ(res.size(), 3u);
  EXPECT_EQ(res[0].doc_id, "d1");
  EXPECT_EQ(res[1].doc_id, "d3");
  EXPECT_EQ(res[2].doc_id, "d2");

  auto res_rr = idx_fp16.KnnQuery(base.data(), 2);
  ASSERT_EQ(res_rr.size(), 2u);
  EXPECT_EQ(res_rr[0].doc_id, "d1");
  EXPECT_EQ(res_rr[1].doc_id, "d3");

  auto filt = idx.KnnQueryFiltered(base.data(), 2, {"d2", "d3"});
  ASSERT_EQ(filt.size(), 2u);
  EXPECT_EQ(filt[0].doc_id, "d3");

  auto rng = idx.RangeQuery(base.data(), 0.3f);
  EXPECT_GE(rng.size(), 2u);

  EXPECT_TRUE(idx.Remove("d1"));
  EXPECT_EQ(idx.Size(), 2u);
  auto after = idx.KnnQuery(base.data(), 1);
  ASSERT_EQ(after.size(), 1u);
  EXPECT_EQ(after[0].doc_id, "d3");
}

TEST(FlatVectorIndexTest, Pq4AndPq8LifecycleRerankFilteredRangeAndMemoryDrop) {
  constexpr size_t DIM = 768;
  constexpr size_t TRAIN_N = 64;
  constexpr size_t TOTAL_N = 96;

  // PQ4 (M=96, nbits=4 -> 48 bytes = 64x compression)
  FlatVectorIndex pq4(DIM, DistanceMetric::kCosine, VectorQuantization::kPq, VectorRerankType::kNone, 4, 96, 4, TRAIN_N,
                      true);
  FlatVectorIndex pq4_rr(DIM, DistanceMetric::kCosine, VectorQuantization::kPq, VectorRerankType::kFp16, 4, 96, 4,
                         TRAIN_N, true);
  FlatVectorIndex fp32(DIM, DistanceMetric::kCosine, VectorQuantization::kNone);

  std::vector<float> buf(DIM);
  std::vector<float> target_vec(DIM);
  for (size_t i = 0; i < TOTAL_N; ++i) {
    uint64_t s = 0x9e3779b97f4a7c15ULL * (i + 1);
    for (size_t d = 0; d < DIM; ++d) {
      s ^= s >> 12;
      s ^= s << 25;
      s ^= s >> 27;
      uint64_t r = s * 0x2545F4914F6CDD1DULL;
      buf[d] = (static_cast<float>(r >> 40) / 16777216.0f) * 2.0f - 1.0f;
    }
    if (i == 17) target_vec = buf;
    std::string id = "p" + std::to_string(i);
    pq4.Add(id, buf.data());
    pq4_rr.Add(id, buf.data());
    fp32.Add(id, buf.data());
    if (i == TRAIN_N - 2) {
      EXPECT_EQ(pq4.PqTrainingState(), gemini_search::PqState::kWarmup);
      // Warmup must be exact FP32
      auto w_res = pq4.KnnQuery(buf.data(), 1);
      ASSERT_EQ(w_res.size(), 1u);
      EXPECT_EQ(w_res[0].doc_id, id);
      EXPECT_NEAR(w_res[0].score, 0.0f, 1e-5f);
    }
  }

  EXPECT_EQ(pq4.PqTrainingState(), gemini_search::PqState::kTrained);
  EXPECT_EQ(pq4_rr.PqTrainingState(), gemini_search::PqState::kTrained);

  // Trained PQ4 top-1 on exact target vector (exercises 16x16 Batch16 SIMD FastScan)
  auto res4 = pq4.KnnQuery(target_vec.data(), 5);
  ASSERT_EQ(res4.size(), 5u);
  EXPECT_EQ(res4[0].doc_id, "p17");

  auto res4_rr = pq4_rr.KnnQueryEf(target_vec.data(), 5, 0, 4);
  ASSERT_EQ(res4_rr.size(), 5u);
  EXPECT_EQ(res4_rr[0].doc_id, "p17");
  EXPECT_NEAR(res4_rr[0].score, 0.0f, 1e-3f);

  // Filtered & Range query
  auto filt = pq4.KnnQueryFiltered(target_vec.data(), 3, {"p0", "p17", "p50", "p80"});
  ASSERT_EQ(filt.size(), 3u);
  EXPECT_EQ(filt[0].doc_id, "p17");

  auto rng = pq4.RangeQuery(target_vec.data(), 0.25f);
  ASSERT_FALSE(rng.empty());
  EXPECT_EQ(rng[0].doc_id, "p17");

  // Remove works cleanly after training
  EXPECT_TRUE(pq4.Remove("p17"));
  EXPECT_FALSE(pq4.Contains("p17"));
  EXPECT_EQ(pq4.Size(), TOTAL_N - 1);

  // Memory compression check: PQ4 at 1000x768d should be >10x smaller than FP32 (including codebook)
  FlatVectorIndex fp32_big(DIM, DistanceMetric::kL2, VectorQuantization::kNone);
  FlatVectorIndex pq4_big(DIM, DistanceMetric::kL2, VectorQuantization::kPq, VectorRerankType::kNone, 4, 96, 4, 64,
                          true);
  for (size_t i = 0; i < 1000; ++i) {
    for (size_t d = 0; d < DIM; ++d) {
      buf[d] = std::cos(static_cast<float>(i + 1) * 0.23f + static_cast<float>(d) * 0.11f);
    }
    fp32_big.Add("b" + std::to_string(i), buf.data());
    pq4_big.Add("b" + std::to_string(i), buf.data());
  }
  EXPECT_EQ(pq4_big.PqTrainingState(), gemini_search::PqState::kTrained);
  EXPECT_LT(pq4_big.MemoryBytes() * 15u, fp32_big.MemoryBytes())
      << "pq4_bytes=" << pq4_big.MemoryBytes() << " fp32_bytes=" << fp32_big.MemoryBytes();
}

TEST(FlatVectorIndexTest, PqFp16RerankIpScoreContinuityAndRemoveDuringTraining) {
  constexpr size_t DIM = 32;
  constexpr size_t TRAIN_N = 32;
  FlatVectorIndex idx(DIM, DistanceMetric::kIP, VectorQuantization::kPq, VectorRerankType::kFp16, 4, 8, 4, TRAIN_N,
                      true);

  std::vector<std::vector<float>> vecs(TRAIN_N + 4, std::vector<float>(DIM));
  for (size_t i = 0; i < TRAIN_N + 4; ++i) {
    uint64_t s = 0x123456789abcdefULL * (i + 1);
    for (size_t d = 0; d < DIM; ++d) {
      s ^= s >> 12;
      s ^= s << 25;
      s ^= s >> 27;
      uint64_t r = s * 0x2545F4914F6CDD1DULL;
      vecs[i][d] = (static_cast<float>(r >> 40) / 16777216.0f) * 2.0f - 1.0f;
    }
  }

  for (size_t i = 0; i < TRAIN_N - 1; ++i) {
    idx.Add("d" + std::to_string(i), vecs[i].data());
  }
  ASSERT_EQ(idx.PqTrainingState(), gemini_search::PqState::kWarmup);
  // Warmup score for IP with FP16 rerank must match -dot(q, v)
  auto warmup_res = idx.KnnQuery(vecs[5].data(), 1);
  ASSERT_EQ(warmup_res.size(), 1u);
  EXPECT_EQ(warmup_res[0].doc_id, "d5");
  float expected_ip = -DotProduct(vecs[5].data(), vecs[5].data(), DIM);
  EXPECT_NEAR(warmup_res[0].score, expected_ip, 2e-2f);

  // Trigger training via explicit async snapshot + concurrent Remove (swap-with-last!) + Add
  idx.Add("d" + std::to_string(TRAIN_N - 1), vecs[TRAIN_N - 1].data());
  // Auto-train runs synchronously inside FlatVectorIndex::Add when using direct C++ API;
  // check IP FP16 score continuity right after training (must NOT jump by +1.0f!).
  ASSERT_EQ(idx.PqTrainingState(), gemini_search::PqState::kTrained);
  auto trained_res = idx.KnnQuery(vecs[5].data(), 1);
  ASSERT_EQ(trained_res.size(), 1u);
  EXPECT_EQ(trained_res[0].doc_id, "d5");
  EXPECT_NEAR(trained_res[0].score, expected_ip, 5e-2f);

  // Now explicitly test Remove (swap-with-last) during kTraining followed by CommitAsyncPqTrain
  FlatVectorIndex async_idx(DIM, DistanceMetric::kL2, VectorQuantization::kPq, VectorRerankType::kNone, 4, 8, 4,
                            TRAIN_N, true);
  for (size_t i = 0; i < TRAIN_N - 1; ++i) {
    async_idx.Add("a" + std::to_string(i), vecs[i].data());
  }
  // Manually start async train before auto-train fires
  auto snap = async_idx.BeginAsyncPqTrain();
  ASSERT_EQ(async_idx.PqTrainingState(), gemini_search::PqState::kTraining);
  // Remove slot 0 (swaps last doc into slot 0) and add a new doc while kTraining
  ASSERT_TRUE(async_idx.Remove("a0"));
  async_idx.Add("a_new", vecs[TRAIN_N].data());
  auto outcome = gemini_search::PqCodebook::RunBackgroundTrain(snap, 8);
  ASSERT_TRUE(outcome.ok);
  ASSERT_TRUE(async_idx.CommitAsyncPqTrain(outcome));
  EXPECT_EQ(async_idx.PqTrainingState(), gemini_search::PqState::kTrained);
  // Both the swapped-into-slot-0 doc and a_new must be searchable as top-1
  auto swapped = async_idx.KnnQuery(vecs[TRAIN_N - 2].data(), 1);
  ASSERT_EQ(swapped.size(), 1u);
  EXPECT_EQ(swapped[0].doc_id, "a" + std::to_string(TRAIN_N - 2));
  auto added = async_idx.KnnQuery(vecs[TRAIN_N].data(), 1);
  ASSERT_EQ(added.size(), 1u);
  EXPECT_EQ(added[0].doc_id, "a_new");

  // Regression: Float32ToFloat16 mantissa carry into odd exponent (0.49999f -> 0.5f, not 0.25f)
  EXPECT_NEAR(Float16ToFloat32(Float32ToFloat16(0.49999f)), 0.5f, 1e-4f);
  EXPECT_NEAR(Float16ToFloat32(Float32ToFloat16(0.99999f)), 1.0f, 1e-4f);
  EXPECT_NEAR(Float16ToFloat32(Float32ToFloat16(-0.49999f)), -0.5f, 1e-4f);
  EXPECT_TRUE(std::isinf(Float16ToFloat32(Float32ToFloat16(65535.0f))));
}

TEST(FlatVectorIndexTest, Pq4MatchesFilteredAndRangeScores) {
  FlatVectorIndex idx(2, DistanceMetric::kL2, VectorQuantization::kPq, VectorRerankType::kNone, 4, 2, 4, 16, false);
  std::vector<std::string> ids;
  const auto add = [&](float x, float y) {
    ids.push_back("d:" + std::to_string(ids.size()));
    float v[] = {x, y};
    idx.Add(ids.back(), v);
  };
  add(0, 46);
  add(44, 44);
  add(100, 0);
  for (int i = 101; i <= 112; ++i) add(i, i);
  add(1000, 1000);
  ASSERT_EQ(idx.PqTrainingState(), gemini_search::PqState::kTrained);
  float q[] = {0, 0};
  auto filtered = idx.KnnQueryFiltered(q, 2, ids);
  ASSERT_EQ(filtered.size(), 2u);
  EXPECT_FLOAT_EQ(filtered[0].score, 2116);
  EXPECT_FLOAT_EQ(filtered[1].score, 3872);
  for (size_t k : {1, 2}) {
    auto hits = idx.KnnQuery(q, k);
    ASSERT_EQ(hits.size(), k);
    for (size_t i = 0; i < k; ++i) {
      EXPECT_EQ(hits[i].doc_id, filtered[i].doc_id);
      EXPECT_FLOAT_EQ(hits[i].score, filtered[i].score);
    }
  }
  EXPECT_TRUE(idx.RangeQuery(q, 2115).empty());
  auto range = idx.RangeQuery(q, 2116);
  ASSERT_EQ(range.size(), 1u);
  EXPECT_EQ(range[0].doc_id, filtered[0].doc_id);
  EXPECT_FLOAT_EQ(range[0].score, filtered[0].score);
}

TEST(FlatVectorIndexTest, PqBreaksTiesByIdBeforeCandidateCutoff) {
  for (auto rerank : {VectorRerankType::kNone, VectorRerankType::kFp16, VectorRerankType::kSq8}) {
    FlatVectorIndex idx(1, DistanceMetric::kL2, VectorQuantization::kPq, rerank, 1, 1, 4, 16, false);
    float q[] = {0};
    for (int i = 15; i >= 0; --i) {
      float val = i == 14 ? 0 : static_cast<float>(i);
      idx.Add("d:" + std::to_string(i), &val);
    }
    for (const auto& hits : {idx.KnnQuery(q, 1), idx.KnnQueryFiltered(q, 1, {"d:14", "d:0"})}) {
      ASSERT_EQ(hits.size(), 1u);
      EXPECT_EQ(hits.front().doc_id, "d:0");
    }
  }
}

TEST(FlatVectorIndexTest, Pq4FastScanPruningMatchesFloatAdcIncludingTailAndRerank) {
  constexpr size_t dim = 32;
  std::mt19937 rng(31);
  std::normal_distribution<float> random;
  std::vector<float> v(dim);
  for (auto metric : {DistanceMetric::kL2, DistanceMetric::kIP, DistanceMetric::kCosine}) {
    for (auto rerank : {VectorRerankType::kNone, VectorRerankType::kFp16}) {
      FlatVectorIndex idx(dim, metric, VectorQuantization::kPq, rerank, 2, 8, 4, 32, true);
      std::vector<std::string> ids;
      for (size_t i = 0; i < 131; ++i) {
        for (float& x : v) x = i == 0 ? 0 : random(rng);
        ids.push_back(std::to_string(i));
        idx.Add(ids.back(), v.data());
      }
      for (int q = 0; q < 16; ++q) {
        for (float& x : v) x = q == 0 ? 0 : random(rng);
        auto brute = idx.KnnQueryFiltered(v.data(), 10, ids);
        auto fast = idx.KnnQuery(v.data(), 10);
        ASSERT_EQ(fast.size(), 10u);
        ASSERT_EQ(brute.size(), fast.size());
        for (size_t i = 0; i < fast.size(); ++i) {
          EXPECT_EQ(fast[i].doc_id, brute[i].doc_id);
          EXPECT_EQ(fast[i].score, brute[i].score);
        }
      }
    }
  }
}
