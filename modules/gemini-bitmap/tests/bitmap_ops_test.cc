#include "bitmap_ops.h"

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
