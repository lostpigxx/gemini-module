#include <gtest/gtest.h>

#include "crdt_hlc.h"

using namespace gemini_crdt;

namespace {

constexpr uint64_t kNow = 1'700'000'000'000ULL;

TEST(CrdtHlcTest, NextUsesWallClockWhenAhead) {
  HybridClock c;
  uint64_t t = 0;
  ASSERT_TRUE(c.Next(kNow, &t));
  EXPECT_EQ(t, kNow << 16);
  ASSERT_TRUE(c.Next(kNow + 5, &t));
  EXPECT_EQ(t, (kNow + 5) << 16);
  EXPECT_EQ(HybridClock::PhysicalMs(t), kNow + 5);
}

TEST(CrdtHlcTest, NextIsStrictlyMonotonicWithinOneMillisecond) {
  HybridClock c;
  uint64_t prev = 0;
  for (int i = 0; i < 1000; ++i) {
    uint64_t t = 0;
    ASSERT_TRUE(c.Next(kNow, &t));
    EXPECT_GT(t, prev);
    prev = t;
  }
  EXPECT_EQ(prev, (kNow << 16) + 999);
}

TEST(CrdtHlcTest, LogicalCounterCarriesIntoPhysicalPart) {
  HybridClock c;
  c.Reset((kNow << 16) | 0xFFFF);
  uint64_t t = 0;
  ASSERT_TRUE(c.Next(kNow, &t));
  EXPECT_EQ(t, (kNow + 1) << 16);
}

TEST(CrdtHlcTest, NextNeverGoesBackwardsWhenWallClockDoes) {
  HybridClock c;
  uint64_t t1 = 0, t2 = 0;
  ASSERT_TRUE(c.Next(kNow, &t1));
  ASSERT_TRUE(c.Next(kNow - 10'000, &t2));
  EXPECT_EQ(t2, t1 + 1);
}

TEST(CrdtHlcTest, ObserveAdvancesWithinDrift) {
  HybridClock c;
  uint64_t t_in = (kNow + 3000) << 16 | 7;
  EXPECT_FALSE(c.Observe(t_in, kNow, 5000));
  EXPECT_EQ(c.Current(), t_in);
  uint64_t t = 0;
  ASSERT_TRUE(c.Next(kNow, &t));
  EXPECT_EQ(t, t_in + 1);
}

TEST(CrdtHlcTest, ObserveDoesNotMoveBackwards) {
  HybridClock c;
  c.Reset(kNow << 16);
  EXPECT_FALSE(c.Observe((kNow - 1) << 16, kNow, 5000));
  EXPECT_EQ(c.Current(), kNow << 16);
}

TEST(CrdtHlcTest, ObserveClampsTimestampsBeyondDrift) {
  HybridClock c;
  uint64_t far = (kNow + 60'000) << 16;
  EXPECT_TRUE(c.Observe(far, kNow, 5000));
  EXPECT_EQ(c.Current(), ((kNow + 5000) << 16) | 0xFFFF);
  // The exact boundary is not clamped.
  HybridClock c2;
  uint64_t edge = ((kNow + 5000) << 16) | 0xFFFF;
  EXPECT_FALSE(c2.Observe(edge, kNow, 5000));
  EXPECT_EQ(c2.Current(), edge);
  EXPECT_TRUE(c2.Observe(edge + 1, kNow, 5000));
}

TEST(CrdtHlcTest, ZeroDriftClampsToNow) {
  HybridClock c;
  EXPECT_TRUE(c.Observe((kNow + 1) << 16, kNow, 0));
  EXPECT_EQ(c.Current(), (kNow << 16) | 0xFFFF);
}

TEST(CrdtHlcTest, AtLeastRaisesOnly) {
  HybridClock c;
  c.AtLeast(100);
  EXPECT_EQ(c.Current(), 100u);
  c.AtLeast(50);
  EXPECT_EQ(c.Current(), 100u);
}

TEST(CrdtHlcTest, ExhaustionIsReported) {
  HybridClock c;
  c.Reset(kMaxTimestamp - 1);
  uint64_t t = 0;
  ASSERT_TRUE(c.Next(0, &t));
  EXPECT_EQ(t, kMaxTimestamp);
  EXPECT_FALSE(c.Next(0, &t));
  EXPECT_EQ(c.Current(), kMaxTimestamp);
}

TEST(CrdtHlcTest, FromMsSaturatesAndObserveNeverExceedsMaximum) {
  EXPECT_EQ(HybridClock::FromMs(UINT64_MAX), kMaxTimestamp & ~HybridClock::kLogicalMask);
  EXPECT_LE(HybridClock::FromMs(UINT64_MAX), kMaxTimestamp);
  HybridClock c;
  EXPECT_FALSE(c.Observe(kMaxTimestamp, UINT64_MAX / 2, 86'400'000));
  EXPECT_LE(c.Current(), kMaxTimestamp);
  uint64_t t = 0;
  HybridClock c2;
  ASSERT_TRUE(c2.Next(UINT64_MAX, &t));
  EXPECT_LE(t, kMaxTimestamp);
}

}  // namespace
