#include "bitmap_ops.h"
#include "gemini_alloc.h"

#include <gtest/gtest.h>

#include <cmath>
#include <vector>

using namespace gemini_bitmap;

TEST(BitmapOpsTest, MultiWayAndOrXorDiffAndOrNot) {
  RoaringBitmap a, b, c;
  a.AddRange(1, 100);
  b.AddRange(50, 150);
  c.AddRange(80, 200);
  a.Add((1ULL << 40) + 1);
  b.Add((1ULL << 40) + 1);
  c.Add((1ULL << 40) + 1);

  std::vector<const RoaringBitmap*> all = {&a, &b, &c};

  // AND: [80..100] (21) + 1 high bit = 22
  RoaringBitmap* r_and = BitmapMultiOp(BitmapOpType::kAnd, all);
  EXPECT_EQ(r_and->Cardinality(), 22U);
  EXPECT_EQ(BitmapMultiOpCard(BitmapOpType::kAnd, all), 22U);
  DestroyBitmap(r_and);

  // OR: [1..200] (200) + 1 high bit = 201
  RoaringBitmap* r_or = BitmapMultiOp(BitmapOpType::kOr, all);
  EXPECT_EQ(r_or->Cardinality(), 201U);
  EXPECT_EQ(BitmapMultiOpCard(BitmapOpType::kOr, all), 201U);
  DestroyBitmap(r_or);

  // DIFF: a \ (b | c) = [1..49] = 49
  RoaringBitmap* r_diff = BitmapMultiOp(BitmapOpType::kDiff, all);
  EXPECT_EQ(r_diff->Cardinality(), 49U);
  EXPECT_EQ(BitmapMultiOpCard(BitmapOpType::kDiff, all), 49U);
  DestroyBitmap(r_diff);

  // ANDOR: a & (b | c) = [50..100] (51) + 1 high bit = 52
  RoaringBitmap* r_andor = BitmapMultiOp(BitmapOpType::kAndOr, all);
  EXPECT_EQ(r_andor->Cardinality(), 52U);
  EXPECT_EQ(BitmapMultiOpCard(BitmapOpType::kAndOr, all), 52U);
  DestroyBitmap(r_andor);

  // NOT a within [1, 120] => [101..120] = 20
  RoaringBitmap* r_not = BitmapMultiOp(BitmapOpType::kNot, {&a}, 1, 120);
  EXPECT_EQ(r_not->Cardinality(), 20U);
  EXPECT_TRUE(r_not->Contains(101));
  EXPECT_FALSE(r_not->Contains(100));
  DestroyBitmap(r_not);

  // Jaccard / Subset / Intersects
  EXPECT_TRUE(BitmapIntersects(a, b));
  EXPECT_FALSE(BitmapIsSubset(a, b));
  double expected_jaccard = 52.0 / 151.0;  // |a & b| = 52, |a | b| = 151
  EXPECT_NEAR(BitmapJaccard(a, b), expected_jaccard, 1e-9);
}

TEST(BitmapOpsTest, SelectiveAndOrWithNullsAndEarlyExit) {
  RoaringBitmap small, big1, big2;
  small.Add(10);
  small.Add(50000);
  small.Add((2ULL << 32) + 7);
  big1.AddRange(0, 100000);
  big2.AddRange((2ULL << 32), (2ULL << 32) + 1000);

  std::vector<const RoaringBitmap*> inputs = {&small, nullptr, &big1, &big2};
  RoaringBitmap* res = BitmapMultiOp(BitmapOpType::kAndOr, inputs);
  EXPECT_EQ(res->Cardinality(), small.Cardinality());
  EXPECT_EQ(BitmapXorCard(*res, small), 0U);
  EXPECT_EQ(BitmapMultiOpCard(BitmapOpType::kAndOr, inputs), small.Cardinality());
  DestroyBitmap(res);
}

TEST(BitmapOpsTest, EdgeCasesEmptySingleSelfOpsAndLargeAlgebra) {
  RoaringBitmap empty1, empty2;
  EXPECT_DOUBLE_EQ(BitmapJaccard(empty1, empty2), 1.0);
  EXPECT_TRUE(BitmapIsSubset(empty1, empty2));
  EXPECT_FALSE(BitmapIntersects(empty1, empty2));

  // Large multi-container 64-bit bitmaps (Bitset + Run + Array)
  RoaringBitmap a, b, c;
  for (uint64_t i = 0; i < 200000; i += 2) a.Add(i);       // 100k evens (Bitsets)
  for (uint64_t i = 0; i < 200000; i += 3) b.Add(i);       // 66,667 mults of 3 (Bitsets)
  c.AddRange(50000, 150000);                               // 100,001 contiguous (Runs)
  a.Add((10ULL << 32) + 1);
  b.Add((10ULL << 32) + 1);
  c.Add((10ULL << 32) + 1);

  EXPECT_DOUBLE_EQ(BitmapJaccard(a, empty1), 0.0);
  EXPECT_TRUE(BitmapIsSubset(empty1, a));
  EXPECT_FALSE(BitmapIsSubset(a, empty1));

  // Self XOR / DIFF yield empty
  RoaringBitmap* self_xor = BitmapMultiOp(BitmapOpType::kXor, {&a, &a});
  EXPECT_TRUE(self_xor->Empty());
  DestroyBitmap(self_xor);
  EXPECT_EQ(BitmapMultiOpCard(BitmapOpType::kXor, {&a, &a}), 0U);

  RoaringBitmap* self_diff = BitmapMultiOp(BitmapOpType::kDiff, {&a, &a});
  EXPECT_TRUE(self_diff->Empty());
  DestroyBitmap(self_diff);
  EXPECT_EQ(BitmapMultiOpCard(BitmapOpType::kDiff, {&a, &a}), 0U);

  // Single input ops
  EXPECT_EQ(BitmapMultiOpCard(BitmapOpType::kAnd, {&a}), a.Cardinality());
  EXPECT_EQ(BitmapMultiOpCard(BitmapOpType::kOr, {&a}), a.Cardinality());
  EXPECT_EQ(BitmapMultiOpCard(BitmapOpType::kAndOr, {&a}), 0U);

  // Verify materialized vs zero-materialization cards across all ops on large bitmaps
  std::vector<const RoaringBitmap*> all = {&a, &b, &c};
  for (BitmapOpType op : {BitmapOpType::kAnd, BitmapOpType::kOr, BitmapOpType::kXor,
                          BitmapOpType::kDiff, BitmapOpType::kAndOr}) {
    RoaringBitmap* mat = BitmapMultiOp(op, all);
    EXPECT_EQ(mat->Cardinality(), BitmapMultiOpCard(op, all));
    DestroyBitmap(mat);
  }
}

TEST(BitmapOpsTest, HeapMergeManyWayOrAndXorWithCancellation) {
  std::vector<RoaringBitmap> owned(64);
  std::vector<const RoaringBitmap*> ptrs;
  ptrs.reserve(64);
  for (size_t i = 0; i < 64; i++) {
    owned[i].AddRange(i * 1000, i * 1000 + 499);
    owned[i].Add((static_cast<uint64_t>(i + 1) << 32) + i);
    ptrs.push_back(&owned[i]);
  }

  // 64-way OR across low + 64-bit high shards
  RoaringBitmap* u = BitmapMultiOp(BitmapOpType::kOr, ptrs);
  EXPECT_EQ(u->Cardinality(), 64ULL * 501ULL);
  DestroyBitmap(u);

  // 64-way XOR with duplicated pairs -> full cancellation yields empty
  std::vector<const RoaringBitmap*> dup_ptrs;
  dup_ptrs.reserve(128);
  for (const auto* p : ptrs) {
    dup_ptrs.push_back(p);
    dup_ptrs.push_back(p);
  }
  RoaringBitmap* x_empty = BitmapMultiOp(BitmapOpType::kXor, dup_ptrs);
  EXPECT_TRUE(x_empty->Empty());
  DestroyBitmap(x_empty);

  // 65-way XOR (64 duplicated pairs + 1 extra) -> equals that single bitmap
  dup_ptrs.push_back(&owned[7]);
  RoaringBitmap* x_one = BitmapMultiOp(BitmapOpType::kXor, dup_ptrs);
  EXPECT_EQ(x_one->Cardinality(), owned[7].Cardinality());
  EXPECT_EQ(BitmapXorCard(*x_one, owned[7]), 0U);
  DestroyBitmap(x_one);
}

TEST(BitmapOpsTest, MultiWayOpCardAvoidsBitmapMaterialization) {
  // Repro from Issue #103 #2: 1024 full containers in A, [4096..65535] in B,
  // plus additional Bitset/Array/Run & 64-bit inputs, missing keys, and duplicates.
  RoaringBitmap a, b, c, d, empty;
  for (uint64_t k = 0; k < 1024; k++) {
    uint64_t base = k << 16;
    a.AddRange(base, base + 65535);
    b.AddRange(base + 4096, base + 65535);
    if ((k & 1) == 0) {
      for (uint64_t j = 0; j < 200; j++) c.Add(base + j * 17);
    } else {
      for (uint64_t j = 0; j < 10000; j += 2) c.Add(base + j);
    }
    if ((k % 3) == 0) d.AddRange(base + 1000, base + 5000);
  }
  a.AddRange((5ULL << 32), (5ULL << 32) + 70000);
  b.AddRange((5ULL << 32) + 1000, (5ULL << 32) + 60000);
  c.AddRange((5ULL << 32) + 500, (5ULL << 32) + 20000);
  d.Add((5ULL << 32) + 1500);
  d.Add((9ULL << 32) + 42);

  const std::vector<std::vector<const RoaringBitmap*>> input_sets = {
      {&a, &b, nullptr},
      {&a, &b, &empty},
      {&a, &b, &a},
      {&a, &b, &b, nullptr},
      {&a, &b, &c},
      {&a, &b, &c, &d},
      {&c, &a, &b, &d, nullptr, &empty},
      {&a, &a, &a},
      {nullptr, &empty, nullptr},
  };

  for (const auto& inputs : input_sets) {
    for (BitmapOpType op : {BitmapOpType::kAnd, BitmapOpType::kOr, BitmapOpType::kXor,
                            BitmapOpType::kSymDiff, BitmapOpType::kDiff, BitmapOpType::kAndOr}) {
      RoaringBitmap* mat = BitmapMultiOp(op, inputs);
      uint64_t expected = mat->Cardinality();
      DestroyBitmap(mat);

      uint64_t before = RMTestAllocCalls().load(std::memory_order_relaxed);
      uint64_t got = BitmapMultiOpCard(op, inputs);
      uint64_t after = RMTestAllocCalls().load(std::memory_order_relaxed);
      EXPECT_EQ(got, expected);
      EXPECT_EQ(after - before, 0U);
    }
  }
}

TEST(BitmapOpsTest, SparseAndOrAndDiffJumpAndStopWhenRhsExhausted) {
  // Build LHS with 20,000 high shards (1..20,000) and 4,000 low containers (0..3,999).
  RoaringBitmap lhs;
  for (uint64_t c = 0; c < 4000; c++) lhs.Add((c << 16) + 5);
  for (uint64_t h = 1; h <= 20000; h++) lhs.Add((h << 32) + 5);

  const uint64_t lhs_card = lhs.Cardinality();
  ASSERT_EQ(lhs_card, 24000U);

  auto run_case = [&](const std::vector<RoaringBitmap>& rhs_owned, uint64_t expected_andor,
                      uint64_t max_shard_visits, uint64_t max_cont_visits,
                      uint64_t max_shard_reads, uint64_t max_cont_reads) {
    std::vector<const RoaringBitmap*> inputs;
    inputs.reserve(1 + rhs_owned.size());
    inputs.push_back(&lhs);
    for (const auto& r : rhs_owned) inputs.push_back(&r);

    for (BitmapOpType op : {BitmapOpType::kAndOr, BitmapOpType::kDiff}) {
      uint64_t alloc_before = RMTestAllocCalls().load(std::memory_order_relaxed);
      uint64_t got = BitmapMultiOpCard(op, inputs);
      uint64_t alloc_after = RMTestAllocCalls().load(std::memory_order_relaxed);
      auto visits = GetLastOpCardVisitStats();
      uint64_t expected = (op == BitmapOpType::kAndOr) ? expected_andor : (lhs_card - expected_andor);
      EXPECT_EQ(got, expected);
      EXPECT_EQ(alloc_after - alloc_before, 0U);
      EXPECT_LE(visits.lhs_shard_visits, max_shard_visits);
      EXPECT_LE(visits.lhs_container_visits, max_cont_visits);
      EXPECT_LE(visits.lhs_shard_key_reads, max_shard_reads);
      EXPECT_LE(visits.lhs_container_key_reads, max_cont_reads);
    }
  };

  // 1. Prefix hit (K = 16): RHS touches only shards 1..16 and containers 0..15.
  {
    std::vector<RoaringBitmap> rhs(16);
    for (size_t i = 0; i < 16; i++) {
      rhs[i].Add(((static_cast<uint64_t>(i) + 1) << 32) + 5);
      rhs[i].Add((static_cast<uint64_t>(i) << 16) + 5);
    }
    run_case(rhs, 32, 16, 16, 64, 64);
  }

  // 2. Tail hit (K = 16): RHS touches only last 16 high shards (19985..20000) & containers (3984..3999).
  //    Galloping jumps logarithmically (~30 reads + 16 hits << linear 20,000 / 4,000 reads).
  {
    std::vector<RoaringBitmap> rhs(16);
    for (size_t i = 0; i < 16; i++) {
      rhs[i].Add(((19985ULL + i) << 32) + 5);
      rhs[i].Add(((3984ULL + i) << 16) + 5);
    }
    run_case(rhs, 32, 16, 16, 200, 150);
  }

  // 3. Disjoint above max: RHS high shards > 20000 and containers > 3999 -> 0 LHS visits,
  //    logarithmic key reads (~30 reads << linear 20,000 / 4,000 reads).
  {
    std::vector<RoaringBitmap> rhs(16);
    for (size_t i = 0; i < 16; i++) {
      rhs[i].Add(((30000ULL + i) << 32) + 5);
      rhs[i].Add(((5000ULL + i) << 16) + 5);
    }
    run_case(rhs, 0, 0, 0, 80, 60);
  }

  // 4. Disjoint below min / gaps: LHS only has even high shards in [10000..30000], RHS has shards 1..16 -> 0 visits!
  {
    RoaringBitmap shifted_lhs;
    for (uint64_t h = 10000; h <= 30000; h += 2) shifted_lhs.Add((h << 32) + 5);
    std::vector<RoaringBitmap> rhs(16);
    std::vector<const RoaringBitmap*> inputs = {&shifted_lhs};
    for (size_t i = 0; i < 16; i++) {
      rhs[i].Add(((static_cast<uint64_t>(i) + 1) << 32) + 5);
      inputs.push_back(&rhs[i]);
    }
    uint64_t alloc_before = RMTestAllocCalls().load(std::memory_order_relaxed);
    EXPECT_EQ(BitmapMultiOpCard(BitmapOpType::kAndOr, inputs), 0U);
    EXPECT_EQ(RMTestAllocCalls().load(std::memory_order_relaxed) - alloc_before, 0U);
    auto v1 = GetLastOpCardVisitStats();
    EXPECT_EQ(v1.lhs_shard_visits, 0U);
    EXPECT_LE(v1.lhs_shard_key_reads, 16U);
    EXPECT_EQ(BitmapMultiOpCard(BitmapOpType::kDiff, inputs), shifted_lhs.Cardinality());
    auto v2 = GetLastOpCardVisitStats();
    EXPECT_EQ(v2.lhs_shard_visits, 0U);
    EXPECT_LE(v2.lhs_shard_key_reads, 16U);
  }
}

TEST(BitmapOpsTest, BitmapAndIntoReusesBitsetBuffersAndHandlesTransitions) {
  static_assert(sizeof(BitsetContainer) == 8192);
  static_assert(sizeof(Container) == 16);

  RoaringBitmap a;
  RoaringBitmap b;
  // Dense 256K-bit bitmaps across 4 bitset containers (every 2nd / 3rd bit).
  for (uint64_t x = 0; x < 262144; x += 2) a.Add(x);
  for (uint64_t x = 0; x < 262144; x += 3) b.Add(x);
  // Also add 64-bit high shards to test high-shard transition cleanup.
  a.Add((7ULL << 32) + 42);
  b.Add((7ULL << 32) + 42);
  a.Add((9ULL << 32) + 100);

  RoaringBitmap dst;
  BitmapAndInto(&dst, a, b);
  RoaringBitmap* expected = BitmapAnd(a, b);
  EXPECT_EQ(dst.Cardinality(), expected->Cardinality());
  EXPECT_TRUE(dst.Contains((7ULL << 32) + 42));
  EXPECT_FALSE(dst.Contains((9ULL << 32) + 100));
  DestroyBitmap(expected);

  // Second dense intersection on 32-bit-only inputs should reuse all 4 bitset buffers with zero allocs.
  RoaringBitmap a32;
  RoaringBitmap b32;
  for (uint64_t x = 0; x < 262144; x += 2) a32.Add(x);
  for (uint64_t x = 0; x < 262144; x += 3) b32.Add(x);
  BitmapAndInto(&dst, a32, b32);
  uint64_t alloc_before = RMTestAllocCalls().load(std::memory_order_relaxed);
  BitmapAndInto(&dst, a32, b32);
  uint64_t alloc_after = RMTestAllocCalls().load(std::memory_order_relaxed);
  EXPECT_EQ(alloc_after - alloc_before, 0U);
  EXPECT_EQ(dst.Cardinality(), BitmapAndCard(a32, b32));

  // Transition to sparse array result (<= 4096 bits) and then to completely empty.
  RoaringBitmap sparse;
  for (uint64_t x = 0; x < 1000; x += 6) sparse.Add(x);
  BitmapAndInto(&dst, a32, sparse);
  EXPECT_EQ(dst.Cardinality(), sparse.Cardinality());

  RoaringBitmap disjoint;
  disjoint.Add(1);
  disjoint.Add(5);
  BitmapAndInto(&dst, a32, disjoint);
  EXPECT_TRUE(dst.Empty());
  EXPECT_EQ(dst.Cardinality(), 0U);
}

TEST(BitmapOpsTest, AliasedBitmapAndIntoAndAssignAndAreSafe) {
  auto build_pair = [](RoaringBitmap* a, RoaringBitmap* b) {
    // Dense Bitset containers
    for (uint64_t x = 0; x < 262144; x += 2) a->Add(x);
    for (uint64_t x = 0; x < 262144; x += 3) b->Add(x);
    // Sparse Array containers (container key 10)
    for (uint64_t i = 0; i < 64; i++) {
      a->Add((10ULL << 16) + i * 10);
      b->Add((10ULL << 16) + i * 15);
    }
    // Contiguous Run containers (container keys 20..22)
    a->AddRange((20ULL << 16) + 100, (22ULL << 16) + 5000);
    b->AddRange((20ULL << 16) + 2000, (22ULL << 16) + 3000);
    // 64-bit high shards (Bitset + Array + Run)
    for (uint64_t x = 0; x < 20000; x += 2) a->Add((7ULL << 32) + x);
    for (uint64_t x = 0; x < 20000; x += 3) b->Add((7ULL << 32) + x);
    a->Add((8ULL << 32) + 42);
    b->Add((8ULL << 32) + 42);
    a->AddRange((9ULL << 32) + 10, (9ULL << 32) + 5000);
    b->AddRange((9ULL << 32) + 2500, (9ULL << 32) + 8000);
  };

  RoaringBitmap ref_a;
  RoaringBitmap ref_b;
  build_pair(&ref_a, &ref_b);
  RoaringBitmap* expected = BitmapAnd(ref_a, ref_b);

  // 1. Aliased dst == &a
  {
    RoaringBitmap a;
    RoaringBitmap b;
    build_pair(&a, &b);
    BitmapAndInto(&a, a, b);
    EXPECT_EQ(a.Cardinality(), expected->Cardinality());
    EXPECT_EQ(BitmapXorCard(a, *expected), 0U);
  }

  // 2. Aliased dst == &b
  {
    RoaringBitmap a;
    RoaringBitmap b;
    build_pair(&a, &b);
    BitmapAndInto(&b, a, b);
    EXPECT_EQ(b.Cardinality(), expected->Cardinality());
    EXPECT_EQ(BitmapXorCard(b, *expected), 0U);
  }

  // 3. Aliased dst == &a == &b
  {
    RoaringBitmap a;
    RoaringBitmap b;
    build_pair(&a, &b);
    BitmapAndInto(&a, a, a);
    EXPECT_EQ(a.Cardinality(), ref_a.Cardinality());
    EXPECT_EQ(BitmapXorCard(a, ref_a), 0U);
  }

  // 4. Direct Roaring32::AssignAnd aliasing (this == &a, this == &b, this == &a == &b)
  {
    Roaring32 r1 = ref_a.LowShard().Clone();
    Roaring32 r2 = ref_b.LowShard().Clone();
    Roaring32 exp32 = Roaring32And(r1, r2);

    r1.AssignAnd(r1, r2);
    EXPECT_EQ(r1.Cardinality(), exp32.Cardinality());
    EXPECT_EQ(Roaring32XorCard(r1, exp32), 0U);

    Roaring32 r1b = ref_a.LowShard().Clone();
    r2.AssignAnd(r1b, r2);
    EXPECT_EQ(r2.Cardinality(), exp32.Cardinality());
    EXPECT_EQ(Roaring32XorCard(r2, exp32), 0U);

    Roaring32 rself = ref_a.LowShard().Clone();
    rself.AssignAnd(rself, rself);
    EXPECT_EQ(rself.Cardinality(), ref_a.LowShard().Cardinality());
    EXPECT_EQ(Roaring32XorCard(rself, ref_a.LowShard()), 0U);
  }

  DestroyBitmap(expected);
}
