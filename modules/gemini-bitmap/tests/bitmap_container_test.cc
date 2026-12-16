#include "bitmap_container.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <set>
#include <vector>

using namespace gemini_bitmap;

namespace {

std::vector<uint16_t> ExtractAll(const Container& c) {
  std::vector<uint16_t> out(c.Cardinality());
  ContainerToSortedArray(c, out.data());
  return out;
}

}  // namespace

TEST(BitmapContainerTest, ArrayBasicAndPromotionToBitset) {
  Container c;
  for (uint32_t i = 0; i < kArrayMaxSize; i++) {
    ASSERT_TRUE(c.Add(static_cast<uint16_t>(i * 2)));
  }
  EXPECT_EQ(c.type, ContainerType::kArray);
  EXPECT_EQ(c.Cardinality(), kArrayMaxSize);
  EXPECT_FALSE(c.Add(0));
  EXPECT_TRUE(c.Contains(0));
  EXPECT_FALSE(c.Contains(1));
  EXPECT_EQ(c.Min(), 0);
  EXPECT_EQ(c.Max(), static_cast<uint16_t>((kArrayMaxSize - 1) * 2));

  // Adding one more promotes to Bitset
  ASSERT_TRUE(c.Add(1));
  EXPECT_EQ(c.type, ContainerType::kBitset);
  EXPECT_EQ(c.Cardinality(), kArrayMaxSize + 1);
  EXPECT_TRUE(c.Contains(1));

  // Removing one demotes back to Array
  ASSERT_TRUE(c.Remove(1));
  EXPECT_EQ(c.type, ContainerType::kArray);
  EXPECT_EQ(c.Cardinality(), kArrayMaxSize);
  EXPECT_FALSE(c.Contains(1));
}

TEST(BitmapContainerTest, RunContainerRangesAndOptimize) {
  Container c;
  EXPECT_EQ(c.AddRange(100, 10000), 9901U);
  EXPECT_EQ(c.type, ContainerType::kRun);
  EXPECT_EQ(c.Cardinality(), 9901U);
  EXPECT_EQ(c.Min(), 100);
  EXPECT_EQ(c.Max(), 10000);
  EXPECT_EQ(c.Rank(100), 1U);
  EXPECT_EQ(c.Rank(10000), 9901U);
  EXPECT_EQ(c.Select(0), 100);
  EXPECT_EQ(c.Select(500), 600);

  // Split run by removing middle range
  EXPECT_EQ(c.RemoveRange(500, 599), 100U);
  EXPECT_EQ(c.Cardinality(), 9801U);
  EXPECT_FALSE(c.Contains(550));
  uint16_t next_v = 0;
  ASSERT_TRUE(c.Next(500, &next_v));
  EXPECT_EQ(next_v, 600);
  uint16_t prev_v = 0;
  ASSERT_TRUE(c.Prev(599, &prev_v));
  EXPECT_EQ(prev_v, 499);

  // Full container collapses to single 4-byte Run {0, 65535}
  EXPECT_EQ(c.AddRange(0, 65535), 65536U - 9801U);
  EXPECT_EQ(c.type, ContainerType::kRun);
  EXPECT_EQ(c.Cardinality(), 65536U);
  EXPECT_EQ(c.AsRun()->n_runs, 1U);
}

TEST(BitmapContainerTest, BitsetConvertToRunAndBack) {
  Container c;
  // Create a bitset with multiple runs including boundary 0 and 65535
  c.AddRange(0, 2000);
  c.AddRange(5000, 10000);
  c.AddRange(60000, 65535);
  c.ConvertToBitset();
  ASSERT_EQ(c.type, ContainerType::kBitset);
  auto before = ExtractAll(c);

  c.Optimize();
  EXPECT_EQ(c.type, ContainerType::kRun);
  EXPECT_EQ(c.AsRun()->n_runs, 3U);
  EXPECT_EQ(ExtractAll(c), before);
}

TEST(BitmapContainerTest, All3x3BinaryOperations) {
  // Build A and B in each of the 3 container types
  auto make_set = [](const std::vector<std::pair<uint16_t, uint16_t>>& ranges, ContainerType target) {
    Container c;
    for (auto [s, e] : ranges) c.AddRange(s, e);
    if (target == ContainerType::kArray && c.Cardinality() <= kArrayMaxSize) c.ConvertToArray();
    else if (target == ContainerType::kBitset) c.ConvertToBitset();
    else if (target == ContainerType::kRun) c.ConvertToRun();
    return c;
  };

  std::vector<std::pair<uint16_t, uint16_t>> ra = {{10, 50}, {100, 200}, {1000, 1500}};
  std::vector<std::pair<uint16_t, uint16_t>> rb = {{30, 120}, {1400, 2000}, {5000, 5010}};

  std::set<uint16_t> sa, sb;
  for (auto [s, e] : ra) for (uint32_t v = s; v <= e; v++) sa.insert(static_cast<uint16_t>(v));
  for (auto [s, e] : rb) for (uint32_t v = s; v <= e; v++) sb.insert(static_cast<uint16_t>(v));

  std::vector<uint16_t> exp_and, exp_or, exp_xor, exp_diff;
  std::set_intersection(sa.begin(), sa.end(), sb.begin(), sb.end(), std::back_inserter(exp_and));
  std::set_union(sa.begin(), sa.end(), sb.begin(), sb.end(), std::back_inserter(exp_or));
  std::set_symmetric_difference(sa.begin(), sa.end(), sb.begin(), sb.end(), std::back_inserter(exp_xor));
  std::set_difference(sa.begin(), sa.end(), sb.begin(), sb.end(), std::back_inserter(exp_diff));

  ContainerType types[3] = {ContainerType::kArray, ContainerType::kBitset, ContainerType::kRun};
  for (auto ta : types) {
    for (auto tb : types) {
      Container a = make_set(ra, ta);
      Container b = make_set(rb, tb);
      EXPECT_EQ(ExtractAll(ContainerAnd(a, b)), exp_and);
      EXPECT_EQ(ExtractAll(ContainerOr(a, b)), exp_or);
      EXPECT_EQ(ExtractAll(ContainerXor(a, b)), exp_xor);
      EXPECT_EQ(ExtractAll(ContainerAndNot(a, b)), exp_diff);

      EXPECT_EQ(ContainerAndCard(a, b), exp_and.size());
      EXPECT_EQ(ContainerOrCard(a, b), exp_or.size());
      EXPECT_EQ(ContainerXorCard(a, b), exp_xor.size());
      EXPECT_EQ(ContainerAndNotCard(a, b), exp_diff.size());
      EXPECT_TRUE(ContainerIntersects(a, b));
      EXPECT_FALSE(ContainerIsSubset(a, b));
      EXPECT_TRUE(ContainerIsSubset(ContainerAnd(a, b), a));
      EXPECT_TRUE(ContainerIsSubset(ContainerAnd(a, b), b));
    }
  }
}

TEST(BitmapContainerTest, RunContainerDegenerationNormalizesConsistently) {
  // 1. Add crossing 2048 runs with card <= 4096 must convert to Array (not Bitset)
  Container c;
  c.AddRange(0, 2);  // Start as RunContainer
  ASSERT_EQ(c.type, ContainerType::kRun);
  for (uint32_t i = 1; i <= 2048; i++) {
    ASSERT_TRUE(c.Add(static_cast<uint16_t>(4 + i * 2)));
  }
  EXPECT_EQ(c.type, ContainerType::kArray);
  EXPECT_EQ(c.Cardinality(), 3U + 2048U);

  // 2. AddRange on a sparse 4096-element Array with width >= 64 must not leave > 2048 runs
  Container arr;
  for (uint32_t i = 0; i < kArrayMaxSize; i++) {
    ASSERT_TRUE(arr.Add(static_cast<uint16_t>(i * 2)));
  }
  ASSERT_EQ(arr.type, ContainerType::kArray);
  uint32_t added = arr.AddRange(20000, 20100);
  EXPECT_EQ(added, 101U);
  EXPECT_EQ(arr.type, ContainerType::kBitset);
  EXPECT_EQ(arr.Cardinality(), kArrayMaxSize + 101U);

  // 3. ContainerOr of two RunContainers whose union exceeds 2048 runs must normalize
  std::vector<Run16> r1, r2;
  for (uint16_t i = 0; i < 1500; i++) {
    r1.push_back(Run16{static_cast<uint16_t>(i * 4), 0});
    r2.push_back(Run16{static_cast<uint16_t>(i * 4 + 2), 0});
  }
  Container c1 = Container::MakeRunFromRuns(r1.data(), static_cast<uint16_t>(r1.size()), 1500);
  Container c2 = Container::MakeRunFromRuns(r2.data(), static_cast<uint16_t>(r2.size()), 1500);
  Container u = ContainerOr(c1, c2);
  EXPECT_EQ(u.Cardinality(), 3000U);
  EXPECT_EQ(u.type, ContainerType::kArray);
}

TEST(BitmapContainerTest, ConvertToArrayRefusesOverflowingCardinality) {
  Container run;
  run.AddRange(0, 5000);
  ASSERT_EQ(run.type, ContainerType::kRun);
  ASSERT_EQ(run.Cardinality(), 5001U);
  run.ConvertToArray();  // Must be a safe no-op, not heap overflow
  EXPECT_EQ(run.type, ContainerType::kRun);
  EXPECT_EQ(run.Cardinality(), 5001U);

  Container bs;
  bs.AddRange(0, 5000);
  bs.ConvertToBitset();
  ASSERT_EQ(bs.type, ContainerType::kBitset);
  bs.ConvertToArray();  // Must be a safe no-op
  EXPECT_EQ(bs.type, ContainerType::kBitset);
  EXPECT_EQ(bs.Cardinality(), 5001U);
}

TEST(BitmapContainerTest, SimdFusedBitsetOpsMatchScalar) {
  uint64_t a[kBitsetWords];
  uint64_t b[kBitsetWords];
  uint64_t dst[kBitsetWords];
  uint64_t state = 0x9E3779B97F4A7C15ULL;
  uint32_t exp_a = 0, exp_and = 0, exp_or = 0, exp_xor = 0, exp_andnot = 0;
  for (size_t i = 0; i < kBitsetWords; i++) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    a[i] = state;
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    b[i] = state;
    exp_a += Popcnt64(a[i]);
    exp_and += Popcnt64(a[i] & b[i]);
    exp_or += Popcnt64(a[i] | b[i]);
    exp_xor += Popcnt64(a[i] ^ b[i]);
    exp_andnot += Popcnt64(a[i] & ~b[i]);
  }

  EXPECT_EQ(BitsetPopcnt(a), exp_a);
  EXPECT_EQ(BitsetAndPopcnt(a, b), exp_and);
  EXPECT_EQ(BitsetOrPopcnt(a, b), exp_or);
  EXPECT_EQ(BitsetXorPopcnt(a, b), exp_xor);
  EXPECT_EQ(BitsetAndNotPopcnt(a, b), exp_andnot);
  EXPECT_TRUE(BitsetIntersects(a, b));
  EXPECT_FALSE(BitsetIsSubset(a, b));

  EXPECT_EQ(BitsetAnd(dst, a, b), exp_and);
  EXPECT_TRUE(BitsetIsSubset(dst, a));
  EXPECT_TRUE(BitsetIsSubset(dst, b));
  EXPECT_EQ(BitsetOr(dst, a, b), exp_or);
  EXPECT_TRUE(BitsetIsSubset(a, dst));
  EXPECT_EQ(BitsetXor(dst, a, b), exp_xor);
  EXPECT_EQ(BitsetAndNot(dst, a, b), exp_andnot);
  EXPECT_FALSE(BitsetIntersects(dst, b));
}

TEST(BitmapContainerTest, BitsetConvertToRunWordBoundaries) {
  // Test tricky 64-bit word boundary patterns in ConvertToRun():
  // - bit 0=0, bit 63=1 extending into next word
  // - single-bit runs at 0, 63, 64, 127, 128, 65535
  // - runs spanning multiple full words [62..193]
  const std::vector<std::pair<uint16_t, uint16_t>> ranges = {
      {0, 0},
      {63, 64},
      {66, 66},
      {127, 127},
      {129, 256},
      {511, 576},
      {65471, 65535},
  };

  Container c;
  std::vector<uint16_t> expected;
  for (auto [s, e] : ranges) {
    c.AddRange(s, e);
    for (uint32_t v = s; v <= e; v++) expected.push_back(static_cast<uint16_t>(v));
  }
  c.ConvertToBitset();
  ASSERT_EQ(c.type, ContainerType::kBitset);
  ASSERT_EQ(ExtractAll(c), expected);

  c.ConvertToRun();
  ASSERT_EQ(c.type, ContainerType::kRun);
  EXPECT_EQ(c.AsRun()->n_runs, ranges.size());
  EXPECT_EQ(c.Cardinality(), expected.size());
  EXPECT_EQ(ExtractAll(c), expected);

  // Full container [0..65535] as Bitset -> single Run {0, 65535}
  Container full;
  full.AddRange(0, 65535);
  full.ConvertToBitset();
  ASSERT_EQ(full.type, ContainerType::kBitset);
  full.ConvertToRun();
  ASSERT_EQ(full.type, ContainerType::kRun);
  EXPECT_EQ(full.AsRun()->n_runs, 1U);
  EXPECT_EQ(full.Cardinality(), 65536U);
  EXPECT_EQ(full.Min(), 0);
  EXPECT_EQ(full.Max(), 65535);
}

TEST(BitmapContainerTest, ContainerPointFlipAcrossTypes) {
  Container c;
  EXPECT_TRUE(c.Flip(42));
  EXPECT_TRUE(c.Contains(42));
  EXPECT_FALSE(c.Flip(42));
  EXPECT_TRUE(c.Empty());

  // Run container flip
  c.AddRange(10, 50);
  ASSERT_EQ(c.type, ContainerType::kRun);
  EXPECT_FALSE(c.Flip(30));
  EXPECT_FALSE(c.Contains(30));
  EXPECT_TRUE(c.Flip(30));
  EXPECT_TRUE(c.Contains(30));

  // Bitset container flip
  c.ConvertToBitset();
  ASSERT_EQ(c.type, ContainerType::kBitset);
  EXPECT_TRUE(c.Flip(100));
  EXPECT_TRUE(c.Contains(100));
  EXPECT_FALSE(c.Flip(100));
  EXPECT_FALSE(c.Contains(100));
}

TEST(BitmapContainerTest, SimdFusedBitsetOpsBoundaryPatterns) {
  uint64_t zero[kBitsetWords] = {};
  uint64_t full[kBitsetWords];
  uint64_t almost_full[kBitsetWords];
  uint64_t last_bit[kBitsetWords] = {};
  uint64_t dst[kBitsetWords] = {};

  for (size_t i = 0; i < kBitsetWords; i++) {
    full[i] = ~0ULL;
    almost_full[i] = ~0ULL;
  }
  almost_full[kBitsetWords - 1] &= ~(1ULL << 63);  // Missing only bit 65535
  last_bit[kBitsetWords - 1] = (1ULL << 63);       // Only bit 65535 set

  EXPECT_EQ(BitsetPopcnt(zero), 0U);
  EXPECT_EQ(BitsetPopcnt(full), 65536U);
  EXPECT_EQ(BitsetPopcnt(almost_full), 65535U);
  EXPECT_EQ(BitsetPopcnt(last_bit), 1U);

  EXPECT_EQ(BitsetAndPopcnt(zero, full), 0U);
  EXPECT_EQ(BitsetOrPopcnt(zero, full), 65536U);
  EXPECT_EQ(BitsetXorPopcnt(full, full), 0U);
  EXPECT_EQ(BitsetAndNotPopcnt(full, almost_full), 1U);
  EXPECT_EQ(BitsetAndNotPopcnt(almost_full, full), 0U);

  // Intersects & IsSubset failing or succeeding only on the very last bit (word 1023, bit 63)
  EXPECT_FALSE(BitsetIntersects(almost_full, last_bit));
  EXPECT_TRUE(BitsetIntersects(full, last_bit));
  EXPECT_TRUE(BitsetIsSubset(almost_full, full));
  EXPECT_FALSE(BitsetIsSubset(full, almost_full));
  EXPECT_TRUE(BitsetIsSubset(last_bit, full));
  EXPECT_FALSE(BitsetIsSubset(last_bit, almost_full));
  EXPECT_TRUE(BitsetIsSubset(zero, zero));
  EXPECT_FALSE(BitsetIntersects(zero, full));

  // Verify materialized SIMD writes match expected popcnt
  EXPECT_EQ(BitsetAnd(dst, full, last_bit), 1U);
  EXPECT_EQ(dst[kBitsetWords - 1], 1ULL << 63);
  EXPECT_EQ(BitsetAndNot(dst, full, almost_full), 1U);
  EXPECT_EQ(dst[kBitsetWords - 1], 1ULL << 63);
  EXPECT_EQ(BitsetXor(dst, full, almost_full), 1U);
  EXPECT_EQ(dst[kBitsetWords - 1], 1ULL << 63);
  EXPECT_EQ(BitsetOr(dst, almost_full, last_bit), 65536U);
  EXPECT_EQ(dst[kBitsetWords - 1], ~0ULL);
}

TEST(BitmapContainerTest, SkewedArrayGallopingSearch) {
  // Large array of 4096 even values [0, 2, 4, ..., 8190]
  Container large;
  for (uint32_t i = 0; i < kArrayMaxSize; i++) {
    ASSERT_TRUE(large.Add(static_cast<uint16_t>(i * 2)));
  }
  ASSERT_EQ(large.type, ContainerType::kArray);

  // 1. Small subset hitting first, middle, and last elements (triggers a->size * 16 < b->size)
  Container sub;
  for (uint16_t v : {uint16_t{0}, uint16_t{100}, uint16_t{4096}, uint16_t{8190}}) sub.Add(v);
  ASSERT_EQ(sub.type, ContainerType::kArray);
  EXPECT_EQ(ExtractAll(ContainerAnd(sub, large)), (std::vector<uint16_t>{0, 100, 4096, 8190}));
  EXPECT_EQ(ExtractAll(ContainerAnd(large, sub)), (std::vector<uint16_t>{0, 100, 4096, 8190}));
  EXPECT_EQ(ContainerAndCard(sub, large), 4U);
  EXPECT_EQ(ContainerAndCard(large, sub), 4U);
  EXPECT_TRUE(ContainerIntersects(sub, large));
  EXPECT_TRUE(ContainerIsSubset(sub, large));
  EXPECT_FALSE(ContainerIsSubset(large, sub));

  // 2. Small disjoint array with odd values + values beyond max(large)
  Container disj;
  for (uint16_t v : {uint16_t{1}, uint16_t{101}, uint16_t{8191}, uint16_t{65535}}) disj.Add(v);
  EXPECT_TRUE(ContainerAnd(disj, large).Empty());
  EXPECT_EQ(ContainerAndCard(disj, large), 0U);
  EXPECT_FALSE(ContainerIntersects(disj, large));
  EXPECT_FALSE(ContainerIsSubset(disj, large));

  // 3. Partial overlap + tail exceeding large's max
  Container mixed;
  for (uint16_t v : {uint16_t{1}, uint16_t{2000}, uint16_t{8190}, uint16_t{9000}, uint16_t{65535}}) {
    mixed.Add(v);
  }
  EXPECT_EQ(ExtractAll(ContainerAnd(mixed, large)), (std::vector<uint16_t>{2000, 8190}));
  EXPECT_EQ(ContainerAndCard(mixed, large), 2U);
  EXPECT_TRUE(ContainerIntersects(mixed, large));
  EXPECT_FALSE(ContainerIsSubset(mixed, large));
}

TEST(BitmapContainerTest, All3x3DisjointSubsetAndEqualVariants) {
  auto make_set = [](const std::vector<std::pair<uint16_t, uint16_t>>& ranges, ContainerType target) {
    Container c;
    for (auto [s, e] : ranges) c.AddRange(s, e);
    if (target == ContainerType::kArray && c.Cardinality() <= kArrayMaxSize) c.ConvertToArray();
    else if (target == ContainerType::kBitset) c.ConvertToBitset();
    else if (target == ContainerType::kRun) c.ConvertToRun();
    return c;
  };

  std::vector<std::pair<uint16_t, uint16_t>> r_small = {{100, 150}, {500, 520}};
  std::vector<std::pair<uint16_t, uint16_t>> r_super = {{50, 200}, {400, 600}};
  std::vector<std::pair<uint16_t, uint16_t>> r_disj  = {{0, 49}, {201, 399}, {601, 700}};

  ContainerType types[3] = {ContainerType::kArray, ContainerType::kBitset, ContainerType::kRun};
  for (auto ta : types) {
    for (auto tb : types) {
      // Disjoint
      Container a_d = make_set(r_super, ta);
      Container b_d = make_set(r_disj, tb);
      EXPECT_FALSE(ContainerIntersects(a_d, b_d));
      EXPECT_FALSE(ContainerIsSubset(a_d, b_d));
      EXPECT_EQ(ContainerAndCard(a_d, b_d), 0U);
      EXPECT_TRUE(ContainerAnd(a_d, b_d).Empty());
      EXPECT_EQ(ContainerOrCard(a_d, b_d), a_d.Cardinality() + b_d.Cardinality());
      EXPECT_EQ(ContainerXorCard(a_d, b_d), a_d.Cardinality() + b_d.Cardinality());
      EXPECT_EQ(ContainerAndNotCard(a_d, b_d), a_d.Cardinality());

      // Strict subset: r_small ⊂ r_super
      Container a_sub = make_set(r_small, ta);
      Container b_sup = make_set(r_super, tb);
      EXPECT_TRUE(ContainerIntersects(a_sub, b_sup));
      EXPECT_TRUE(ContainerIsSubset(a_sub, b_sup));
      EXPECT_FALSE(ContainerIsSubset(b_sup, a_sub));
      EXPECT_EQ(ContainerAndCard(a_sub, b_sup), a_sub.Cardinality());
      EXPECT_EQ(ContainerAndNotCard(a_sub, b_sup), 0U);
      EXPECT_TRUE(ContainerAndNot(a_sub, b_sup).Empty());

      // Equal
      Container a_eq = make_set(r_small, ta);
      Container b_eq = make_set(r_small, tb);
      EXPECT_TRUE(ContainerIsSubset(a_eq, b_eq));
      EXPECT_TRUE(ContainerIsSubset(b_eq, a_eq));
      EXPECT_TRUE(ContainerIntersects(a_eq, b_eq));
      EXPECT_EQ(ContainerXorCard(a_eq, b_eq), 0U);
      EXPECT_TRUE(ContainerXor(a_eq, b_eq).Empty());
    }
  }
}

TEST(BitmapComplement, DenseResultsUseRunsWhenSmaller) {
  auto full = Container::MakeRange(0, 65535);
  auto sparse = Container::MakeSingle(1234);
  auto diff = ContainerAndNot(full, sparse);
  auto xored = ContainerXor(full, sparse);
  sparse.ConvertToBitset();
  sparse.FlipRange(0, 65535);
  for (const auto* c : {&diff, &xored, &sparse}) {
    EXPECT_EQ(c->type, ContainerType::kRun);
    EXPECT_EQ(c->Cardinality(), 65535u);
    EXPECT_FALSE(c->Contains(1234));
    EXPECT_LT(c->MemoryUsage(), 128u);
  }
}

TEST(BitmapComplement, LowCardinalityContiguousAndDiscreteBoundaries) {
  auto full = Container::MakeRange(0, 65535);

  // Contiguous results of size 4095, 4096, 4097 must all choose Run directly.
  for (uint32_t card : {4095U, 4096U, 4097U}) {
    auto gap = Container::MakeRange(static_cast<uint16_t>(card), 65535);
    auto diff = ContainerAndNot(full, gap);
    auto xored = ContainerXor(full, gap);

    Container flipped_bs = gap.Clone();
    flipped_bs.ConvertToBitset();
    flipped_bs.FlipRange(0, 65535);

    Container flipped_run = gap.Clone();
    flipped_run.FlipRange(0, 65535);

    std::vector<uint16_t> expected(card);
    for (uint32_t i = 0; i < card; i++) expected[i] = static_cast<uint16_t>(i);

    for (Container* c : {&diff, &xored, &flipped_bs, &flipped_run}) {
      EXPECT_EQ(c->type, ContainerType::kRun);
      EXPECT_EQ(c->Cardinality(), card);
      EXPECT_EQ(ExtractAll(*c), expected);
      size_t mem_before = c->MemoryUsage();
      EXPECT_LT(mem_before, 128U);
      c->Optimize();
      EXPECT_EQ(c->type, ContainerType::kRun);
      EXPECT_EQ(c->MemoryUsage(), mem_before);
      c->Optimize();
      EXPECT_EQ(c->type, ContainerType::kRun);
      EXPECT_EQ(c->MemoryUsage(), mem_before);
    }

    if (card <= kArrayMaxSize) {
      Container rem_bs = full.Clone();
      rem_bs.ConvertToBitset();
      rem_bs.RemoveRange(static_cast<uint16_t>(card), 65535);
      EXPECT_EQ(rem_bs.type, ContainerType::kRun);
      EXPECT_EQ(rem_bs.Cardinality(), card);
      EXPECT_EQ(ExtractAll(rem_bs), expected);
    }
  }

  // Discrete results (every 2nd bit): 4095 & 4096 -> Array, 4097 -> Bitset.
  for (uint32_t card : {4095U, 4096U, 4097U}) {
    Container discrete;
    std::vector<uint16_t> expected;
    expected.reserve(card);
    for (uint32_t i = 0; i < card; i++) {
      uint16_t v = static_cast<uint16_t>(i * 2);
      discrete.Add(v);
      expected.push_back(v);
    }
    Container complement = ContainerAndNot(full, discrete);
    complement.ConvertToBitset();

    auto diff = ContainerAndNot(full, complement);
    auto xored = ContainerXor(full, complement);
    Container flipped = complement.Clone();
    flipped.FlipRange(0, 65535);

    const ContainerType expected_type =
        (card <= kArrayMaxSize) ? ContainerType::kArray : ContainerType::kBitset;
    for (Container* c : {&diff, &xored, &flipped}) {
      EXPECT_EQ(c->type, expected_type);
      EXPECT_EQ(c->Cardinality(), card);
      EXPECT_EQ(ExtractAll(*c), expected);
      size_t mem_before = c->MemoryUsage();
      c->Optimize();
      EXPECT_EQ(c->type, expected_type);
      EXPECT_EQ(c->MemoryUsage(), mem_before);
      c->Optimize();
      EXPECT_EQ(c->type, expected_type);
      EXPECT_EQ(c->MemoryUsage(), mem_before);
    }
  }
}

TEST(BitmapContainerTest, AddRangeAndRemoveRangeNoOpPreserveRepresentationAndCapacity) {
  // 1. Full Bitset [0..65535]: AddRange(0, 65535) adds 0 bits and preserves Bitset representation.
  Container full_bs;
  for (uint32_t i = 0; i < 65536; i++) full_bs.Add(static_cast<uint16_t>(i));
  ASSERT_EQ(full_bs.type, ContainerType::kBitset);
  ASSERT_EQ(full_bs.Cardinality(), kContainerMaxCard);
  size_t bs_mem = full_bs.MemoryUsage();
  EXPECT_EQ(full_bs.AddRange(0, 65535), 0U);
  EXPECT_EQ(full_bs.type, ContainerType::kBitset);
  EXPECT_EQ(full_bs.MemoryUsage(), bs_mem);
  EXPECT_EQ(full_bs.AddRange(100, 50000), 0U);
  EXPECT_EQ(full_bs.type, ContainerType::kBitset);
  EXPECT_EQ(full_bs.MemoryUsage(), bs_mem);

  // 2. Almost-full Bitset [0..65534]: first AddRange(0, 65535) adds 1 bit and converts to Run;
  //    repeated AddRange(0, 65535) adds 0 bits and preserves Run & memory.
  Container almost_bs;
  for (uint32_t i = 0; i < 65535; i++) almost_bs.Add(static_cast<uint16_t>(i));
  ASSERT_EQ(almost_bs.type, ContainerType::kBitset);
  EXPECT_EQ(almost_bs.AddRange(0, 65535), 1U);
  EXPECT_EQ(almost_bs.type, ContainerType::kRun);
  EXPECT_EQ(almost_bs.Cardinality(), kContainerMaxCard);
  size_t run_mem = almost_bs.MemoryUsage();
  EXPECT_EQ(almost_bs.AddRange(0, 65535), 0U);
  EXPECT_EQ(almost_bs.type, ContainerType::kRun);
  EXPECT_EQ(almost_bs.MemoryUsage(), run_mem);

  // 3. Over-allocated RunContainer: covered AddRange & disjoint RemoveRange preserve capacity.
  Container rc;
  rc.AddRange(100, 500);
  rc.Add(700);
  rc.Add(900);
  ASSERT_EQ(rc.type, ContainerType::kRun);
  uint16_t cap_before = rc.AsRun()->capacity;
  size_t mem_before = rc.MemoryUsage();
  EXPECT_EQ(rc.AddRange(150, 450), 0U);
  EXPECT_EQ(rc.AsRun()->capacity, cap_before);
  EXPECT_EQ(rc.MemoryUsage(), mem_before);
  EXPECT_EQ(rc.RemoveRange(550, 650), 0U);
  EXPECT_EQ(rc.AsRun()->capacity, cap_before);
  EXPECT_EQ(rc.MemoryUsage(), mem_before);
}
