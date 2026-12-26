#include "pq_quantizer.h"
#include "vector_index.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <random>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using namespace gemini_search;

// Generate clustered high-dimensional embeddings (realistic manifold for PQ recall tests)
std::vector<float> GenerateClusteredVectors(size_t n, size_t dim, size_t num_clusters, uint32_t seed,
                                            bool anisotropic = false) {
  std::mt19937 rng(seed);
  std::normal_distribution<float> center_dist(0.0f, 1.0f);
  std::normal_distribution<float> noise_dist(0.0f, 0.18f);

  std::vector<float> centers(num_clusters * dim);
  for (size_t c = 0; c < num_clusters; ++c) {
    for (size_t d = 0; d < dim; ++d) {
      // Simulate Matryoshka / PCA-ordered variance concentration in leading dims
      float scale = anisotropic ? (d < dim / 8 ? 4.0f : 0.25f) : 1.0f;
      centers[c * dim + d] = center_dist(rng) * scale;
    }
  }

  std::vector<float> out(n * dim);
  for (size_t i = 0; i < n; ++i) {
    size_t c = i % num_clusters;
    for (size_t d = 0; d < dim; ++d) {
      float scale = anisotropic ? (d < dim / 8 ? 4.0f : 0.25f) : 1.0f;
      out[i * dim + d] = centers[c * dim + d] + noise_dist(rng) * scale;
    }
  }
  return out;
}

double MeasurePqRecallAtK(const PqCodebook& cb, const std::vector<float>& data, size_t n, size_t dim,
                          DistanceMetric metric, size_t k, size_t num_queries) {
  const size_t cbytes = cb.Params().CodeBytes();
  std::vector<uint8_t> codes(n * cbytes);
  std::vector<uint16_t> inv_norms(n, 0);
  for (size_t i = 0; i < n; ++i) {
    cb.Encode(data.data() + i * dim, codes.data() + i * cbytes, &inv_norms[i]);
  }

  DistFn exact_fn = GetDistanceFunction(metric);
  size_t hits = 0;
  std::mt19937 rng(777);
  std::normal_distribution<float> qnoise(0.0f, 0.08f);
  std::vector<float> q(dim);

  for (size_t qi = 0; qi < num_queries; ++qi) {
    size_t base = (qi * 37) % n;
    for (size_t d = 0; d < dim; ++d) q[d] = data[base * dim + d] + qnoise(rng);

    std::vector<std::pair<float, size_t>> exact(n);
    for (size_t i = 0; i < n; ++i) {
      exact[i] = {exact_fn(q.data(), data.data() + i * dim, dim), i};
    }
    std::partial_sort(exact.begin(), exact.begin() + static_cast<ptrdiff_t>(k), exact.end());
    std::unordered_set<size_t> gt;
    for (size_t i = 0; i < k; ++i) gt.insert(exact[i].second);

    PqQueryLut lut;
    cb.BuildQueryLut(q.data(), lut);
    std::vector<std::pair<float, size_t>> approx(n);
    for (size_t i = 0; i < n; ++i) {
      approx[i] = {cb.AdcDistance(lut, codes.data() + i * cbytes, inv_norms[i]), i};
    }
    std::partial_sort(approx.begin(), approx.begin() + static_cast<ptrdiff_t>(k), approx.end());
    for (size_t i = 0; i < k; ++i) {
      if (gt.count(approx[i].second)) ++hits;
    }
  }
  return static_cast<double>(hits) / static_cast<double>(num_queries * k);
}

TEST(PqRotatorTest, ExactOrthogonalityAllDims) {
  // Test power-of-2, common embedding dims (384, 768, 1536), and odd/prime dims
  const std::vector<size_t> dims = {1, 7, 16, 64, 100, 128, 300, 384, 768, 1536, 4095, 4096, 4097};
  std::mt19937 rng(42);
  std::normal_distribution<float> dist(0.0f, 1.0f);

  for (size_t dim : dims) {
    PqRotator rot(dim);
    std::vector<float> a(dim), b(dim), ra(dim), rb(dim);
    for (size_t i = 0; i < dim; ++i) {
      a[i] = dist(rng);
      b[i] = dist(rng);
    }
    rot.Transform(a.data(), ra.data());
    rot.Transform(b.data(), rb.data());
    auto in_place = a;
    rot.Transform(in_place.data(), in_place.data());
    EXPECT_EQ(in_place, ra) << "dim=" << dim;

    float l2_orig = L2Distance(a.data(), b.data(), dim);
    float l2_rot = L2Distance(ra.data(), rb.data(), dim);
    float dot_orig = DotProduct(a.data(), b.data(), dim);
    float dot_rot = DotProduct(ra.data(), rb.data(), dim);
    float norm_orig = VectorNormSq(a.data(), dim);
    float norm_rot = VectorNormSq(ra.data(), dim);

    const float tol = 1e-3f * std::max(1.0f, norm_orig);
    EXPECT_NEAR(l2_orig, l2_rot, tol) << "dim=" << dim;
    EXPECT_NEAR(dot_orig, dot_rot, tol) << "dim=" << dim;
    EXPECT_NEAR(norm_orig, norm_rot, tol) << "dim=" << dim;
  }
}

TEST(PqRotatorTest, SpreadsOneHotVarianceEvenly) {
  const size_t dim = 768;
  PqRotator rot(dim);
  std::vector<float> e0(dim, 0.0f), out(dim, 0.0f);
  e0[0] = 10.0f;
  rot.Transform(e0.data(), out.data());

  EXPECT_NEAR(VectorNormSq(out.data(), dim), 100.0f, 1e-2f);
  // Energy across 48 subspaces of 16 dims should be well spread (no subspace holds > 20%)
  for (size_t m = 0; m < 48; ++m) {
    float sub_e = VectorNormSq(out.data() + m * 16, 16);
    EXPECT_LT(sub_e, 20.0f) << "subspace " << m << " still concentrated";
  }
}

TEST(PqCodebookTest, DeterministicAcrossShuffledOrder) {
  const size_t n = 512;
  const size_t dim = 64;
  auto vecs = GenerateClusteredVectors(n, dim, 16, 101);

  for (size_t nbits : {size_t{4}, size_t{8}}) {
    PqParams p;
    p.dim = dim;
    p.m = (nbits == 4) ? 8 : 4;
    p.nbits = nbits;
    p.train_size = n;
    p.metric = DistanceMetric::kCosine;
    p.rotate = true;

    PqVectorStorage s1(p), s2(p);
    std::vector<std::pair<std::string, size_t>> live1, live2;
    for (size_t i = 0; i < n; ++i) {
      std::string id = "doc:" + std::to_string(10000 + i);
      s1.WriteSlot(i, vecs.data() + i * dim);
      live1.emplace_back(id, i);
    }
    // Insert in reverse order into s2
    for (size_t i = 0; i < n; ++i) {
      size_t rev = n - 1 - i;
      std::string id = "doc:" + std::to_string(10000 + rev);
      s2.WriteSlot(i, vecs.data() + rev * dim);
      live2.emplace_back(id, i);
    }

    ASSERT_TRUE(s1.TrainSync(live1));
    ASSERT_TRUE(s2.TrainSync(live2));

    std::string b1, b2;
    s1.Codebook().Serialize(b1);
    s2.Codebook().Serialize(b2);
    EXPECT_EQ(b1, b2) << "Codebooks must be bit-exact regardless of insertion order (nbits=" << nbits << ")";
  }
}

TEST(PqCodebookTest, EncodeMatchesBuildQueryLutEncodeAllMetrics) {
  const size_t n = 300;
  const size_t dim = 48;
  auto vecs = GenerateClusteredVectors(n, dim, 12, 202);

  for (DistanceMetric metric : {DistanceMetric::kL2, DistanceMetric::kCosine, DistanceMetric::kIP}) {
    for (size_t nbits : {size_t{4}, size_t{8}}) {
      PqParams p{dim, 6, nbits, n, metric, true};
      PqCodebook cb(p);
      ASSERT_TRUE(cb.TrainDeterministic(vecs.data(), n, 12));

      for (size_t i = 0; i < 32; ++i) {
        std::vector<uint8_t> c1(p.CodeBytes()), c2(p.CodeBytes());
        uint16_t inv1 = 0, inv2 = 0;
        cb.Encode(vecs.data() + i * dim, c1.data(), &inv1);
        PqQueryLut lut;
        cb.BuildQueryLut(vecs.data() + i * dim, lut, c2.data(), &inv2);
        EXPECT_EQ(c1, c2) << "metric=" << static_cast<int>(metric) << " nbits=" << nbits;
        EXPECT_EQ(inv1, inv2) << "metric=" << static_cast<int>(metric) << " nbits=" << nbits;
      }
    }
  }
}

TEST(PqCodebookTest, Pq4Batch16MatchesSingleAdcAllLanesAndMetrics) {
  // Test both exact multiple of 16 code_bytes (M=96 -> 48 bytes = 3*16) and non-multiple (M=37 -> 19 bytes)
  for (size_t m_cnt : {size_t{96}, size_t{37}, size_t{8}}) {
    const size_t dim = m_cnt * 4;
    const size_t n = 128;
    auto vecs = GenerateClusteredVectors(n, dim, 16, 303 + static_cast<uint32_t>(m_cnt));

    for (DistanceMetric metric : {DistanceMetric::kL2, DistanceMetric::kCosine, DistanceMetric::kIP}) {
      PqParams p{dim, m_cnt, 4, n, metric, true};
      PqCodebook cb(p);
      ASSERT_TRUE(cb.TrainDeterministic(vecs.data(), n, 10));

      const size_t cbytes = p.CodeBytes();
      std::vector<uint8_t> codes(n * cbytes);
      std::vector<uint16_t> inv_norms(n, 0);
      for (size_t i = 0; i < n; ++i) {
        cb.Encode(vecs.data() + i * dim, codes.data() + i * cbytes, &inv_norms[i]);
      }

      PqQueryLut lut;
      cb.BuildQueryLut(vecs.data(), lut);

      for (size_t base = 0; base + 16 <= n; base += 16) {
        float batch_out[16];
        cb.AdcDistanceBatch16(lut, codes.data() + base * cbytes,
                              metric == DistanceMetric::kCosine ? (inv_norms.data() + base) : nullptr, batch_out);
        for (size_t v = 0; v < 16; ++v) {
          float single = cb.AdcDistance(lut, codes.data() + (base + v) * cbytes, inv_norms[base + v]);
          float cos_mult = (metric == DistanceMetric::kCosine && inv_norms[base + v] != 0)
                               ? Float16ToFloat32(inv_norms[base + v])
                               : 1.0f;
          // Exact mathematical worst-case rounding bound of per-row-min uint8 LUT quantization:
          // each of m_cnt subspaces has rounding error <= 0.5 * qlut_scale.
          float bound = 0.5f * lut.qlut_scale * static_cast<float>(m_cnt) * cos_mult + 1e-3f;
          EXPECT_NEAR(batch_out[v], single, bound)
              << "m=" << m_cnt << " metric=" << static_cast<int>(metric) << " lane=" << v;
        }
      }
    }
  }
}

TEST(PqCodebookTest, RecallQualityPq8AndPq4AndAnisotropicRotation) {
  // High-dimensional 768D clustered manifold (256 semantic clusters, ~8 pts/cluster)
  // simulating Matryoshka embeddings with variance concentrated in leading dimensions.
  const size_t n = 2048;
  const size_t dim = 768;
  auto vecs = GenerateClusteredVectors(n, dim, 256, 404, /*anisotropic=*/true);

  // PQ8 (M=48, nbits=8 -> 48 bytes = 64x compression) with rotation ON vs OFF
  PqParams p8_rot{dim, 48, 8, n, DistanceMetric::kL2, true};
  PqCodebook cb8_rot(p8_rot);
  ASSERT_TRUE(cb8_rot.TrainDeterministic(vecs.data(), n, 12));
  EXPECT_EQ(p8_rot.CodeBytes(), 48u);
  double r8_rot = MeasurePqRecallAtK(cb8_rot, vecs, n, dim, DistanceMetric::kL2, 10, 30);

  PqParams p8_norot{dim, 48, 8, n, DistanceMetric::kL2, false};
  PqCodebook cb8_norot(p8_norot);
  ASSERT_TRUE(cb8_norot.TrainDeterministic(vecs.data(), n, 12));
  double r8_norot = MeasurePqRecallAtK(cb8_norot, vecs, n, dim, DistanceMetric::kL2, 10, 30);

  EXPECT_GT(r8_rot, 0.85) << "PQ8 64x L2 rot recall=" << r8_rot << " norot=" << r8_norot;
  EXPECT_GT(r8_rot, r8_norot) << "Rotation should improve anisotropic recall: rot=" << r8_rot << " norot=" << r8_norot;

  // PQ4 (M=96, nbits=4 -> 48 bytes = 64x compression) on Cosine
  PqParams p4_cos{dim, 96, 4, n, DistanceMetric::kCosine, true};
  PqCodebook cb4_cos(p4_cos);
  ASSERT_TRUE(cb4_cos.TrainDeterministic(vecs.data(), n, 12));
  EXPECT_EQ(p4_cos.CodeBytes(), 48u);
  double r4_cos = MeasurePqRecallAtK(cb4_cos, vecs, n, dim, DistanceMetric::kCosine, 10, 30);
  EXPECT_GT(r4_cos, 0.80) << "PQ4 64x Cosine recall=" << r4_cos;

  // PQ4 128x compression (M=48, nbits=4 -> 24 bytes = 128x compression) on IP
  PqParams p4_ip{dim, 48, 4, n, DistanceMetric::kIP, true};
  PqCodebook cb4_ip(p4_ip);
  ASSERT_TRUE(cb4_ip.TrainDeterministic(vecs.data(), n, 12));
  EXPECT_EQ(p4_ip.CodeBytes(), 24u);
  double r4_ip = MeasurePqRecallAtK(cb4_ip, vecs, n, dim, DistanceMetric::kIP, 10, 30);
  EXPECT_GT(r4_ip, 0.75) << "PQ4 128x IP recall=" << r4_ip;
}

TEST(PqCodebookTest, ZeroVectorAndDegenerateDuplicatesEdgeCases) {
  const size_t dim = 32;
  const size_t n = 64;
  // All identical vectors + some zero vectors
  std::vector<float> deg(n * dim, 0.0f);
  for (size_t i = 0; i < n / 2; ++i) {
    deg[i * dim] = 3.0f;
    deg[i * dim + 1] = -2.0f;
  }

  PqParams p{dim, 4, 4, n, DistanceMetric::kCosine, true};
  PqCodebook cb(p);
  ASSERT_TRUE(cb.TrainDeterministic(deg.data(), n, 10));

  std::vector<float> zero_vec(dim, 0.0f);
  std::vector<uint8_t> code(p.CodeBytes());
  uint16_t inv = 123;
  cb.Encode(zero_vec.data(), code.data(), &inv);
  EXPECT_EQ(inv, 0u);

  PqQueryLut lut_nonzero;
  cb.BuildQueryLut(deg.data(), lut_nonzero);
  EXPECT_FLOAT_EQ(cb.AdcDistance(lut_nonzero, code.data(), inv), 1.0f);

  PqQueryLut lut_zero;
  cb.BuildQueryLut(zero_vec.data(), lut_zero);
  std::vector<uint8_t> nz_code(p.CodeBytes());
  uint16_t nz_inv = 0;
  cb.Encode(deg.data(), nz_code.data(), &nz_inv);
  EXPECT_FLOAT_EQ(cb.AdcDistance(lut_zero, nz_code.data(), nz_inv), 1.0f);
  EXPECT_TRUE(std::isfinite(cb.SymmetricDistance(nz_code.data(), nz_inv, nz_code.data(), nz_inv)));
}

TEST(PqCodebookTest, SerializeRoundTripAndTruncationFuzz) {
  const size_t dim = 64;
  const size_t n = 128;
  auto vecs = GenerateClusteredVectors(n, dim, 16, 505);
  PqParams p{dim, 8, 4, n, DistanceMetric::kL2, true};
  PqCodebook cb(p);
  ASSERT_TRUE(cb.TrainDeterministic(vecs.data(), n, 10));

  std::string blob;
  cb.Serialize(blob);

  PqCodebook restored(p);
  size_t pos = 0;
  ASSERT_TRUE(restored.Deserialize(blob.data(), blob.size(), pos));
  EXPECT_EQ(pos, blob.size());
  EXPECT_TRUE(restored.IsTrained());

  // Verify identical ADC distances after round-trip
  PqQueryLut l1, l2;
  cb.BuildQueryLut(vecs.data(), l1);
  restored.BuildQueryLut(vecs.data(), l2);
  std::vector<uint8_t> c1(p.CodeBytes()), c2(p.CodeBytes());
  cb.Encode(vecs.data() + dim, c1.data(), nullptr);
  restored.Encode(vecs.data() + dim, c2.data(), nullptr);
  EXPECT_EQ(c1, c2);
  EXPECT_FLOAT_EQ(cb.AdcDistance(l1, c1.data(), 0), restored.AdcDistance(l2, c2.data(), 0));

  // Every truncated prefix must fail cleanly
  for (size_t cut = 0; cut < blob.size(); ++cut) {
    PqCodebook bad(p);
    size_t bad_pos = 0;
    EXPECT_FALSE(bad.Deserialize(blob.data(), cut, bad_pos)) << "cut=" << cut;
  }

  // Corrupted magic and NaN centroid must fail cleanly
  std::string bad_magic = blob;
  bad_magic[0] ^= 1;
  {
    PqCodebook bad(p);
    size_t bad_pos = 0;
    EXPECT_FALSE(bad.Deserialize(bad_magic.data(), bad_magic.size(), bad_pos));
  }
  std::string nan_blob = blob;
  float nan_val = std::numeric_limits<float>::quiet_NaN();
  std::memcpy(&nan_blob[nan_blob.size() - sizeof(float)], &nan_val, sizeof(float));
  {
    PqCodebook bad(p);
    size_t bad_pos = 0;
    EXPECT_FALSE(bad.Deserialize(nan_blob.data(), nan_blob.size(), bad_pos));
  }
}

TEST(PqVectorStorageTest, ReplayRotatedCodebookReencodesStagedVectors) {
  for (size_t dim : {1, 7, 4097}) {
    PqParams params{dim, 1, 4, 16, DistanceMetric::kL2, true};
    auto samples = GenerateClusteredVectors(params.train_size, dim, 4, 729);
    PqCodebook trained(params);
    ASSERT_TRUE(trained.TrainDeterministic(samples.data(), params.train_size));
    std::string blob;
    trained.Serialize(blob);
    PqVectorStorage restored(params);
    restored.WriteSlot(0, samples.data());
    ASSERT_TRUE(restored.InstallCodebook(blob.data(), blob.size()));
    uint8_t code = 0;
    trained.Encode(samples.data(), &code, nullptr);
    EXPECT_EQ(*restored.CodeAt(0), code);

    params.dim = 0;
    restored.Configure(params);
    EXPECT_FALSE(restored.InstallCodebook(blob.data(), blob.size()));
    EXPECT_FALSE(restored.IsTrained());
  }
}

TEST(PqVectorStorageTest, AsyncWriteSeqOverwriteRaceIsEncodedFresh) {
  const size_t dim = 32;
  const size_t n = 64;
  auto vecs = GenerateClusteredVectors(n, dim, 8, 606);

  PqParams p{dim, 4, 4, n, DistanceMetric::kL2, false};
  PqVectorStorage storage(p);
  std::vector<std::pair<std::string, size_t>> live;
  for (size_t i = 0; i < n; ++i) {
    storage.WriteSlot(i, vecs.data() + i * dim);
    live.emplace_back("d:" + std::to_string(i), i);
  }
  ASSERT_TRUE(storage.ReadyToTrain(n));

  // Begin async train snapshot at write_seq = 64
  auto snap = storage.BeginAsyncTrain(live);
  EXPECT_EQ(storage.State(), PqState::kTraining);

  // Overwrite slot 0 with a COMPLETELY DIFFERENT vector while training is in flight!
  std::vector<float> updated_v0(dim, 25.0f);
  storage.WriteSlot(0, updated_v0.data());

  // Also add a new slot n while training is in flight
  std::vector<float> new_vn(dim, -25.0f);
  storage.WriteSlot(n, new_vn.data());
  live.emplace_back("d:" + std::to_string(n), n);

  // Run background training on the old snapshot, then commit
  auto outcome = PqCodebook::RunBackgroundTrain(snap, 10);
  ASSERT_TRUE(outcome.ok);
  ASSERT_TRUE(storage.CommitAsyncTrain(outcome, live));
  EXPECT_EQ(storage.State(), PqState::kTrained);

  // Slot 0 MUST reflect updated_v0, NOT stale pre-encoded vecs[0]
  std::vector<uint8_t> expected_code0(p.CodeBytes());
  storage.Codebook().Encode(updated_v0.data(), expected_code0.data(), nullptr);
  EXPECT_EQ(0, std::memcmp(storage.CodeAt(0), expected_code0.data(), p.CodeBytes()));

  // Slot n MUST reflect new_vn
  std::vector<uint8_t> expected_coden(p.CodeBytes());
  storage.Codebook().Encode(new_vn.data(), expected_coden.data(), nullptr);
  EXPECT_EQ(0, std::memcmp(storage.CodeAt(n), expected_coden.data(), p.CodeBytes()));
}

TEST(PqQuantizerTest, Batch16MatchesQuantizedSingleAcrossEdgeDimsAndM) {
  struct Case {
    size_t dim;
    size_t m;
    DistanceMetric metric;
  };
  const std::vector<Case> cases = {
      {1, 1, DistanceMetric::kL2},   {32, 8, DistanceMetric::kCosine},    {62, 31, DistanceMetric::kIP},
      {74, 37, DistanceMetric::kL2}, {3072, 96, DistanceMetric::kCosine},
  };
  for (const auto& tc : cases) {
    const size_t n = 32;
    auto vecs = GenerateClusteredVectors(n, tc.dim, 8, 700 + tc.m);
    PqParams p{tc.dim, tc.m, 4, n, tc.metric, true};
    PqCodebook cb(p);
    ASSERT_TRUE(cb.TrainDeterministic(vecs.data(), n, 8)) << "dim=" << tc.dim << " m=" << tc.m;

    const size_t cbytes = p.CodeBytes();
    std::vector<uint8_t> codes(16 * cbytes, 0);
    std::vector<uint16_t> invs(16, 0);
    for (size_t i = 0; i < 16; ++i) {
      cb.Encode(vecs.data() + i * tc.dim, codes.data() + i * cbytes,
                tc.metric == DistanceMetric::kCosine ? &invs[i] : nullptr);
    }

    PqQueryLut lut;
    cb.BuildQueryLut(vecs.data() + 17 * tc.dim, lut);
    float batch[16];
    cb.AdcDistanceBatch16(lut, codes.data(), tc.metric == DistanceMetric::kCosine ? invs.data() : nullptr, batch);
    for (size_t i = 0; i < 16; ++i) {
      float single = cb.AdcDistanceQuantizedSingle(lut, codes.data() + i * cbytes,
                                                   tc.metric == DistanceMetric::kCosine ? invs[i] : 0);
      EXPECT_FLOAT_EQ(batch[i], single) << "dim=" << tc.dim << " m=" << tc.m << " i=" << i;
    }
  }
}

TEST(PqQuantizerTest, NonFiniteVectorsAndTruncatedHugeCodebookAreSafe) {
  const size_t dim = 32;
  const size_t n = 32;
  auto vecs = GenerateClusteredVectors(n, dim, 4, 808);
  // Inject NaN, +Inf, -Inf into training samples
  vecs[0] = std::numeric_limits<float>::quiet_NaN();
  vecs[dim + 1] = std::numeric_limits<float>::infinity();
  vecs[2 * dim + 2] = -std::numeric_limits<float>::infinity();

  for (auto metric : {DistanceMetric::kL2, DistanceMetric::kCosine, DistanceMetric::kIP}) {
    PqParams p{dim, 4, 4, n, metric, true};
    PqCodebook cb(p);
    ASSERT_TRUE(cb.TrainDeterministic(vecs.data(), n, 10));
    std::string blob;
    cb.Serialize(blob);

    // Must round-trip cleanly (proving all centroids are finite)
    PqCodebook restored(p);
    size_t pos = 0;
    ASSERT_TRUE(restored.Deserialize(blob.data(), blob.size(), pos));
    EXPECT_TRUE(restored.IsTrained());

    // Encoding and querying a vector with NaN/Inf must yield finite distance
    std::vector<float> bad_vec(dim, 1.0f);
    bad_vec[3] = std::numeric_limits<float>::quiet_NaN();
    bad_vec[7] = std::numeric_limits<float>::infinity();
    std::vector<uint8_t> code(p.CodeBytes());
    uint16_t inv = 0;
    cb.Encode(bad_vec.data(), code.data(), &inv);
    PqQueryLut lut;
    cb.BuildQueryLut(bad_vec.data(), lut);
    EXPECT_TRUE(std::isfinite(cb.AdcDistance(lut, code.data(), inv)));
  }

  // Malicious huge header (dim=65536, nbits=8 -> 67 MB centroid payload) in a 20-byte blob
  // must fail bounds check BEFORE allocating memory.
  PqParams huge_p{65536, 1024, 8, 256, DistanceMetric::kL2, false};
  std::string fake_hdr;
  auto append_u32 = [&](uint32_t v) { fake_hdr.append(reinterpret_cast<const char*>(&v), sizeof(v)); };
  append_u32(0x42435150u);  // "PQCB"
  append_u32(1u);
  append_u32(65536u);
  append_u32(1024u);
  fake_hdr.push_back(static_cast<char>(8));
  fake_hdr.push_back(static_cast<char>(DistanceMetric::kL2));
  fake_hdr.push_back(static_cast<char>(0));
  fake_hdr.push_back(static_cast<char>(1));  // trained = 1, 0 payload bytes follow
  PqCodebook huge_cb(huge_p);
  size_t pos = 0;
  EXPECT_FALSE(huge_cb.Deserialize(fake_hdr.data(), fake_hdr.size(), pos));
  EXPECT_FALSE(huge_cb.IsTrained());
}

TEST(PqVectorStorageTest, SlotCountMemoryBytesClearKeepCodebookAndBadCosInvNorm) {
  const size_t dim = 32;
  const size_t n = 32;
  auto vecs = GenerateClusteredVectors(n, dim, 4, 909);
  PqParams p{dim, 8, 4, n, DistanceMetric::kCosine, true};
  PqVectorStorage storage(p);

  EXPECT_EQ(storage.SlotCount(), 0u);
  EXPECT_GT(storage.MemoryBytes(), 0u);  // Includes rotator memory even before inserts

  std::vector<std::pair<std::string, size_t>> live;
  for (size_t i = 0; i < n; ++i) {
    storage.WriteSlot(i, vecs.data() + i * dim);
    live.emplace_back("d:" + std::to_string(i), i);
  }
  EXPECT_EQ(storage.SlotCount(), n);
  ASSERT_TRUE(storage.TrainSync(live));
  EXPECT_EQ(storage.SlotCount(), n);

  // ClearSlotsKeepCodebook drops slots but keeps trained codebook
  storage.ClearSlotsKeepCodebook();
  EXPECT_TRUE(storage.IsTrained());
  EXPECT_EQ(storage.SlotCount(), 0u);

  // DeserializeSlot must reject NaN, +Inf, and negative FP16 cos_inv_norm
  storage.ResizeSlots(1);
  for (uint16_t bad_inv : {uint16_t{0x7C00}, uint16_t{0x7E00}, uint16_t{0xBC00}}) {
    std::string slot_blob(p.CodeBytes(), '\0');
    slot_blob.append(reinterpret_cast<const char*>(&bad_inv), sizeof(bad_inv));
    size_t pos = 0;
    EXPECT_FALSE(storage.DeserializeSlot(0, slot_blob.data(), slot_blob.size(), pos))
        << "bad_inv=0x" << std::hex << bad_inv;
  }
}

TEST(PqVectorStorageTest, GlobalTrainEpochIsolationFailedResetAndExtremeInputs) {
  const size_t dim = 32;
  const size_t n = 32;
  auto vecs = GenerateClusteredVectors(n, dim, 4, 1010);
  PqParams p{dim, 8, 4, n, DistanceMetric::kL2, false};

  // H1: Separate storages never share train_epoch_, so stale outcome cannot commit into new storage
  PqVectorStorage s1(p);
  PqVectorStorage s2(p);
  EXPECT_NE(s1.TrainEpoch(), s2.TrainEpoch());

  std::vector<std::pair<std::string, size_t>> live;
  for (size_t i = 0; i < n; ++i) {
    s1.WriteSlot(i, vecs.data() + i * dim);
    s2.WriteSlot(i, vecs.data() + i * dim);
    live.emplace_back("k:" + std::to_string(i), i);
  }
  auto snap1 = s1.BeginAsyncTrain(live);
  auto outcome1 = PqCodebook::RunBackgroundTrain(snap1, 6);
  ASSERT_TRUE(outcome1.ok);
  EXPECT_FALSE(s2.CommitAsyncTrain(outcome1, live));
  EXPECT_EQ(s2.State(), PqState::kWarmup);

  // H1: Failed active outcome resets state from kTraining back to kWarmup (no wedge)
  auto snap2 = s2.BeginAsyncTrain(live);
  EXPECT_EQ(s2.State(), PqState::kTraining);
  PqTrainOutcome failed;
  failed.ok = false;
  failed.train_epoch = snap2.train_epoch;
  EXPECT_FALSE(s2.CommitAsyncTrain(failed, live));
  EXPECT_EQ(s2.State(), PqState::kWarmup);
  EXPECT_NE(s2.TrainEpoch(), snap2.train_epoch);

  // M1: Extreme finite query (1e38f) overflows L2 LUT to +Inf -> BuildPq4QuantizedLut falls back safely
  ASSERT_TRUE(s1.CommitAsyncTrain(outcome1, live));
  std::vector<float> extreme_q(dim, 1e38f);
  PqQueryLut qlut;
  s1.Codebook().BuildQueryLut(extreme_q.data(), qlut);
  EXPECT_TRUE(qlut.qlut.empty());
  float batch[16];
  std::vector<uint8_t> codes(16 * p.CodeBytes(), 0);
  s1.Codebook().AdcDistanceBatch16(qlut, codes.data(), nullptr, batch);
  EXPECT_TRUE(std::isinf(batch[0]));

  // M2: PqCodebook::Deserialize rejects finite centroids whose norm_sq overflows float to +Inf
  std::string cb_blob;
  s1.Codebook().Serialize(cb_blob);
  const float huge = 1e25f;
  std::memcpy(&cb_blob[cb_blob.size() - sizeof(float)], &huge, sizeof(huge));
  PqCodebook bad_cb(p);
  size_t pos = 0;
  EXPECT_FALSE(bad_cb.Deserialize(cb_blob.data(), cb_blob.size(), pos));
  EXPECT_FALSE(bad_cb.IsTrained());
}

}  // namespace

TEST(PqVectorStorageTest, TrainableSampleCountSurvivesDeletesCompactionAndZeroOverwrites) {
  PqParams params{2, 1, 4, 16, DistanceMetric::kCosine, false};
  PqVectorStorage storage(params);
  float zero[] = {0, 0};
  std::vector<std::pair<std::string, size_t>> live;
  for (size_t i = 0; i < 17; ++i) {
    float v[] = {1, static_cast<float>(i)};
    storage.WriteSlot(i, i == 0 ? zero : v);
    live.emplace_back(std::to_string(i), i);
  }
  ASSERT_TRUE(storage.ReadyToTrain(live.size()));
  storage.CopySlot(1, 16);
  storage.ResizeSlots(16);
  live.pop_back();
  EXPECT_FALSE(storage.ReadyToTrain(live.size()));
  float value[] = {1, 1};
  storage.WriteSlot(16, value);
  live.emplace_back("late", 16);
  ASSERT_TRUE(storage.ReadyToTrain(live.size()));
  auto snapshot = storage.BeginAsyncTrain(live);
  EXPECT_EQ(snapshot.doc_ids.front(), "1");
  EXPECT_EQ(snapshot.doc_ids.back(), "late");
  storage.WriteSlot(1, zero);
  ASSERT_TRUE(storage.CommitAsyncTrain(PqCodebook::RunBackgroundTrain(snapshot), live));
  EXPECT_EQ(storage.CosInvNormAt(1), 0u);
}
