#include <gtest/gtest.h>
#include "cms_sketch.h"

#include <climits>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

static std::span<const std::byte> ToSpan(const std::string& s) {
  return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
}

// --- Create ---

TEST(CmsSketchTest, CreateRejectsInvalidParameters) {
  EXPECT_FALSE(CmsSketch::Create(0, 4).has_value());
  EXPECT_FALSE(CmsSketch::Create(100, 0).has_value());
  EXPECT_FALSE(CmsSketch::Create(kCmsMaxWidth + 1, 4).has_value());
  EXPECT_FALSE(CmsSketch::Create(100, kCmsMaxDepth + 1).has_value());
}

TEST(CmsSketchTest, CreateSucceedsWithinBounds) {
  auto sketch = CmsSketch::Create(1000, 5);
  ASSERT_TRUE(sketch.has_value());
  EXPECT_EQ(sketch->Width(), 1000u);
  EXPECT_EQ(sketch->Depth(), 5u);
  EXPECT_EQ(sketch->TotalCount(), 0u);
  EXPECT_NE(sketch->GetCounterArray(), nullptr);
  EXPECT_EQ(sketch->GetDataSize(), 1000u * 5u * sizeof(uint32_t));
}

TEST(CmsSketchTest, MoveSemantics) {
  auto sketch = CmsSketch::Create(100, 4);
  ASSERT_TRUE(sketch.has_value());

  CmsSketch moved = std::move(*sketch);
  EXPECT_NE(moved.GetCounterArray(), nullptr);
  EXPECT_EQ(sketch->GetCounterArray(), nullptr);
}

// --- CreateByProb ---

TEST(CmsSketchTest, CreateByProbRejectsInvalidValues) {
  EXPECT_FALSE(CmsSketch::CreateByProb(0.0, 0.01).has_value());
  EXPECT_FALSE(CmsSketch::CreateByProb(0.01, 0.0).has_value());
  EXPECT_FALSE(CmsSketch::CreateByProb(-0.1, 0.01).has_value());
  EXPECT_FALSE(CmsSketch::CreateByProb(0.01, -0.1).has_value());
  EXPECT_FALSE(CmsSketch::CreateByProb(1.5, 0.01).has_value());
  EXPECT_FALSE(CmsSketch::CreateByProb(0.01, 1.5).has_value());
}

TEST(CmsSketchTest, CreateByProbProducesReasonableDimensions) {
  auto sketch = CmsSketch::CreateByProb(0.01, 0.01);
  ASSERT_TRUE(sketch.has_value());
  EXPECT_GT(sketch->Width(), 0u);
  EXPECT_GT(sketch->Depth(), 0u);
  // Smaller error -> larger width.
  auto tighter = CmsSketch::CreateByProb(0.001, 0.01);
  ASSERT_TRUE(tighter.has_value());
  EXPECT_GT(tighter->Width(), sketch->Width());
  // Smaller probability -> larger depth.
  auto moreConfident = CmsSketch::CreateByProb(0.01, 0.001);
  ASSERT_TRUE(moreConfident.has_value());
  EXPECT_GT(moreConfident->Depth(), sketch->Depth());
}

// --- IncrBy / Query ---

TEST(CmsSketchTest, IncrByThenQueryReturnsAtLeastTrueCount) {
  auto sketch = CmsSketch::Create(2000, 5);
  ASSERT_TRUE(sketch.has_value());

  auto item = std::string("hello");
  auto r = sketch->IncrBy(ToSpan(item), 5);
  ASSERT_TRUE(r.has_value());
  EXPECT_GE(*r, 5u);
  EXPECT_GE(sketch->Query(ToSpan(item)), 5u);
}

TEST(CmsSketchTest, QueryOnAbsentItemIsZeroOrOverEstimate) {
  auto sketch = CmsSketch::Create(2000, 5);
  ASSERT_TRUE(sketch.has_value());
  EXPECT_EQ(sketch->Query(ToSpan(std::string("absent"))), 0u);
}

TEST(CmsSketchTest, NoUnderCounting) {
  auto sketch = CmsSketch::Create(50, 4);  // small width to force some collisions
  ASSERT_TRUE(sketch.has_value());

  std::vector<std::string> items;
  for (int i = 0; i < 200; i++) {
    auto item = "item_" + std::to_string(i);
    sketch->IncrBy(ToSpan(item), i + 1);
    items.push_back(item);
  }

  for (int i = 0; i < 200; i++) {
    EXPECT_GE(sketch->Query(ToSpan(items[static_cast<size_t>(i)])), static_cast<uint64_t>(i + 1))
      << "Count-Min Sketch must never under-count for " << items[static_cast<size_t>(i)];
  }
}

TEST(CmsSketchTest, IncrByAccumulatesTotalCount) {
  auto sketch = CmsSketch::Create(500, 4);
  ASSERT_TRUE(sketch.has_value());

  sketch->IncrBy(ToSpan(std::string("a")), 3);
  sketch->IncrBy(ToSpan(std::string("b")), 4);
  EXPECT_EQ(sketch->TotalCount(), 7u);
}

TEST(CmsSketchTest, IncrByNegativeDeltaDecreasesCount) {
  auto sketch = CmsSketch::Create(500, 4);
  ASSERT_TRUE(sketch.has_value());

  auto item = std::string("x");
  sketch->IncrBy(ToSpan(item), 10);
  auto r = sketch->IncrBy(ToSpan(item), -4);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, 6u);
  EXPECT_EQ(sketch->TotalCount(), 6u);
}

TEST(CmsSketchTest, IncrByRejectsOverflowWithoutMutating) {
  auto sketch = CmsSketch::Create(10, 2);
  ASSERT_TRUE(sketch.has_value());

  auto item = std::string("overflow");
  auto r1 = sketch->IncrBy(ToSpan(item), static_cast<int64_t>(UINT32_MAX));
  ASSERT_TRUE(r1.has_value());

  auto before = sketch->Query(ToSpan(item));
  auto r2 = sketch->IncrBy(ToSpan(item), static_cast<int64_t>(UINT32_MAX));
  EXPECT_FALSE(r2.has_value());
  // Rejected increment must leave state untouched.
  EXPECT_EQ(sketch->Query(ToSpan(item)), before);
}

// --- Merge ---

TEST(CmsSketchTest, MergeRejectsMismatchedDimensions) {
  auto dest = CmsSketch::Create(100, 4);
  auto src = CmsSketch::Create(200, 4);
  ASSERT_TRUE(dest.has_value());
  ASSERT_TRUE(src.has_value());

  const CmsSketch* sources[] = {&*src};
  double weights[] = {1.0};
  EXPECT_FALSE(dest->Merge(sources, weights));
}

TEST(CmsSketchTest, MergeSumsWeightedCounts) {
  auto dest = CmsSketch::Create(500, 4);
  auto srcA = CmsSketch::Create(500, 4);
  auto srcB = CmsSketch::Create(500, 4);
  ASSERT_TRUE(dest.has_value());
  ASSERT_TRUE(srcA.has_value());
  ASSERT_TRUE(srcB.has_value());

  auto item = std::string("merged");
  srcA->IncrBy(ToSpan(item), 10);
  srcB->IncrBy(ToSpan(item), 20);

  const CmsSketch* sources[] = {&*srcA, &*srcB};
  double weights[] = {1.0, 2.0};
  ASSERT_TRUE(dest->Merge(sources, weights));

  EXPECT_GE(dest->Query(ToSpan(item)), 50u);  // 10*1 + 20*2
  EXPECT_EQ(dest->TotalCount(), 50u);
}

// --- Clone ---

TEST(CmsSketchTest, CloneDeepCopiesCounters) {
  auto sketch = CmsSketch::Create(500, 4);
  ASSERT_TRUE(sketch.has_value());

  auto item = std::string("clone_me");
  sketch->IncrBy(ToSpan(item), 42);

  auto clone = sketch->Clone();
  ASSERT_TRUE(clone.has_value());
  EXPECT_NE(clone->GetCounterArray(), sketch->GetCounterArray());
  EXPECT_EQ(clone->Query(ToSpan(item)), sketch->Query(ToSpan(item)));

  sketch->IncrBy(ToSpan(std::string("after_clone")), 5);
  EXPECT_EQ(clone->Query(ToSpan(std::string("after_clone"))), 0u);
}

TEST(CmsSketchTest, IncrByExtremeInt64DoesNotOverflowUB) {
  auto sketch = CmsSketch::Create(100, 4);
  ASSERT_TRUE(sketch.has_value());
  auto item = std::string("extreme");
  ASSERT_TRUE(sketch->IncrBy(ToSpan(item), 10).has_value());
  EXPECT_FALSE(sketch->IncrBy(ToSpan(item), INT64_MAX).has_value());
  EXPECT_FALSE(sketch->IncrBy(ToSpan(item), INT64_MIN).has_value());
  EXPECT_EQ(sketch->Query(ToSpan(item)), 10u);
}

TEST(CmsSketchTest, IncrByBatchIsAtomicOnOverflow) {
  auto sketch = CmsSketch::Create(100, 4);
  ASSERT_TRUE(sketch.has_value());
  std::string a = "a", b = "b";
  ASSERT_TRUE(sketch->IncrBy(ToSpan(a), 5).has_value());

  std::span<const std::byte> items[] = {ToSpan(a), ToSpan(b), ToSpan(a)};
  int64_t deltas[] = {10, 20, static_cast<int64_t>(UINT32_MAX)};
  uint64_t out[3] = {};
  EXPECT_FALSE(sketch->IncrByBatch(items, deltas, out));
  EXPECT_EQ(sketch->Query(ToSpan(a)), 5u);
  EXPECT_EQ(sketch->Query(ToSpan(b)), 0u);
  EXPECT_EQ(sketch->TotalCount(), 5u);
}

TEST(CmsSketchTest, MergeSelfAliasedPreservesSelfData) {
  auto dst = CmsSketch::Create(200, 4);
  auto other = CmsSketch::Create(200, 4);
  ASSERT_TRUE(dst.has_value() && other.has_value());
  std::string k = "self_alias";
  ASSERT_TRUE(dst->IncrBy(ToSpan(k), 10).has_value());
  ASSERT_TRUE(other->IncrBy(ToSpan(k), 7).has_value());

  const CmsSketch* sources[] = {&*dst, &*other};
  double weights[] = {2.0, 3.0};
  ASSERT_TRUE(dst->Merge(sources, weights));
  EXPECT_EQ(dst->Query(ToSpan(k)), 41u);  // 10*2 + 7*3
  EXPECT_EQ(dst->TotalCount(), 41u);
}

TEST(CmsSketchTest, MergeRejectsNonFiniteOrNegativeWeights) {
  auto dst = CmsSketch::Create(100, 3);
  auto src = CmsSketch::Create(100, 3);
  ASSERT_TRUE(dst.has_value() && src.has_value());
  const CmsSketch* sources[] = {&*src};
  double nanW[] = {std::numeric_limits<double>::quiet_NaN()};
  double infW[] = {std::numeric_limits<double>::infinity()};
  double negW[] = {-1.0};
  EXPECT_FALSE(dst->Merge(sources, nanW));
  EXPECT_FALSE(dst->Merge(sources, infW));
  EXPECT_FALSE(dst->Merge(sources, negW));
}

TEST(CmsSketchTest, MergeIntegerFastPathMatchesFloatWeights) {
  auto dstInt = CmsSketch::Create(257, 5);
  auto dstFlt = CmsSketch::Create(257, 5);
  auto s1 = CmsSketch::Create(257, 5);
  auto s2 = CmsSketch::Create(257, 5);
  ASSERT_TRUE(dstInt && dstFlt && s1 && s2);
  for (int i = 0; i < 100; i++) {
    std::string k = "m_" + std::to_string(i);
    ASSERT_TRUE(s1->IncrBy(ToSpan(k), i + 1).has_value());
    ASSERT_TRUE(s2->IncrBy(ToSpan(k), (i + 1) * 3).has_value());
  }
  const CmsSketch* srcs[] = {&*s1, &*s2};
  double wInt[] = {1.0, 2.0};
  double wFlt[] = {1.0, 2.5};
  ASSERT_TRUE(dstInt->Merge(srcs, wInt));
  ASSERT_TRUE(dstFlt->Merge(srcs, wFlt));
  for (int i = 0; i < 100; i++) {
    std::string k = "m_" + std::to_string(i);
    EXPECT_GE(dstInt->Query(ToSpan(k)), static_cast<uint64_t>((i + 1) + 2 * (i + 1) * 3));
    EXPECT_GE(dstFlt->Query(ToSpan(k)), dstInt->Query(ToSpan(k)));
  }
}

TEST(CmsSketchTest, MergeFractionalWeightsAccumulateBeforeTruncating) {
  auto dst = CmsSketch::Create(100, 4);
  auto s1 = CmsSketch::Create(100, 4);
  auto s2 = CmsSketch::Create(100, 4);
  ASSERT_TRUE(dst && s1 && s2);
  std::string item = "half";
  ASSERT_TRUE(s1->IncrBy(ToSpan(item), 1).has_value());
  ASSERT_TRUE(s2->IncrBy(ToSpan(item), 1).has_value());

  // Distinct sources with 0.5 + 0.5 = 1
  const CmsSketch* srcs[] = {&*s1, &*s2};
  double w[] = {0.5, 0.5};
  ASSERT_TRUE(dst->Merge(srcs, w));
  EXPECT_EQ(dst->Query(ToSpan(item)), 1u);
  EXPECT_EQ(dst->TotalCount(), 1u);

  // Same source repeated twice with 0.5 + 0.5 = 1
  const CmsSketch* dupSrcs[] = {&*s1, &*s1};
  ASSERT_TRUE(dst->Merge(dupSrcs, w));
  EXPECT_EQ(dst->Query(ToSpan(item)), 1u);
  EXPECT_EQ(dst->TotalCount(), 1u);

  // Destination aliased as source with 0.5 + 0.5 = 1
  const CmsSketch* selfSrcs[] = {&*dst, &*dst};
  ASSERT_TRUE(dst->Merge(selfSrcs, w));
  EXPECT_EQ(dst->Query(ToSpan(item)), 1u);
  EXPECT_EQ(dst->TotalCount(), 1u);

  // Order-independence: 0.7 + 0.2 + 0.1 == 0.1 + 0.2 + 0.7 == 1
  const CmsSketch* triSrcs[] = {&*s1, &*s1, &*s1};
  double wDesc[] = {0.7, 0.2, 0.1};
  double wAsc[] = {0.1, 0.2, 0.7};
  ASSERT_TRUE(dst->Merge(triSrcs, wDesc));
  EXPECT_EQ(dst->Query(ToSpan(item)), 1u);
  EXPECT_EQ(dst->TotalCount(), 1u);
  ASSERT_TRUE(dst->Merge(triSrcs, wAsc));
  EXPECT_EQ(dst->Query(ToSpan(item)), 1u);
  EXPECT_EQ(dst->TotalCount(), 1u);

  // 10 * 0.1 == 1
  const CmsSketch* tenSrcs[10];
  double tenW[10];
  for (int i = 0; i < 10; i++) {
    tenSrcs[i] = &*s1;
    tenW[i] = 0.1;
  }
  ASSERT_TRUE(dst->Merge(tenSrcs, tenW));
  EXPECT_EQ(dst->Query(ToSpan(item)), 1u);
  EXPECT_EQ(dst->TotalCount(), 1u);

  // Genuinely sub-integer inputs stay floored to 0
  double wSub1[] = {0.999999};
  const CmsSketch* singleSrc[] = {&*s1};
  ASSERT_TRUE(dst->Merge(singleSrc, wSub1));
  EXPECT_EQ(dst->Query(ToSpan(item)), 0u);
  EXPECT_EQ(dst->TotalCount(), 0u);

  double wSub3[] = {0.4, 0.4, 0.199999999};
  ASSERT_TRUE(dst->Merge(triSrcs, wSub3));
  EXPECT_EQ(dst->Query(ToSpan(item)), 0u);
  EXPECT_EQ(dst->TotalCount(), 0u);
}

TEST(CmsSketchTest, MergeRejectsTotalCountExceedingInt64MaxWithoutMutation) {
  auto dst = CmsSketch::Create(100, 4);
  auto src = CmsSketch::Create(100, 4);
  ASSERT_TRUE(dst && src);
  std::string orig = "orig";
  std::string big = "big";
  ASSERT_TRUE(dst->IncrBy(ToSpan(orig), 7).has_value());
  ASSERT_TRUE(src->IncrBy(ToSpan(big), static_cast<int64_t>(UINT32_MAX)).has_value());

  const CmsSketch* srcs[] = {&*src};
  double wHugeInt[] = {static_cast<double>(UINT32_MAX)};
  EXPECT_EQ(dst->MergeWithStatus(srcs, wHugeInt), CmsSketch::MergeStatus::Overflow);
  EXPECT_EQ(dst->Query(ToSpan(orig)), 7u);
  EXPECT_EQ(dst->TotalCount(), 7u);

  double wHugeFlt[] = {1e15};
  EXPECT_EQ(dst->MergeWithStatus(srcs, wHugeFlt), CmsSketch::MergeStatus::Overflow);
  EXPECT_EQ(dst->Query(ToSpan(orig)), 7u);
  EXPECT_EQ(dst->TotalCount(), 7u);
}
