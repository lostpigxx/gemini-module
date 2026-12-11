#include <gtest/gtest.h>

#include <random>
#include <set>

#include "crdt_context.h"

using namespace gemini_crdt;

namespace {

using DotSet = std::set<std::pair<uint32_t, uint64_t>>;

DotSet Expand(const CausalContext& c) {
  DotSet s;
  for (const auto& [w, list] : c.Writers()) {
    for (const Interval& iv : list) {
      for (uint64_t t = iv.lo + 1; t <= iv.hi; ++t) s.emplace(w, t);
    }
  }
  return s;
}

CausalContext FromDots(const DotSet& s) {
  CausalContext c;
  for (const auto& [w, t] : s) c.AddDot(Dot{w, t});
  return c;
}

bool Canonical(const CausalContext& c) {
  for (const auto& [w, list] : c.Writers()) {
    if (list.empty()) return false;
    for (size_t i = 0; i < list.size(); ++i) {
      if (list[i].lo >= list[i].hi) return false;
      if (i > 0 && list[i].lo <= list[i - 1].hi) return false;  // overlapping or adjacent
    }
  }
  return true;
}

TEST(CrdtContextTest, AddRangeNormalisesAdjacentAndOverlapping) {
  CausalContext c;
  EXPECT_TRUE(c.AddRange(0, 0, 5));
  EXPECT_TRUE(c.AddRange(0, 5, 9));  // adjacent: (0,5] + (5,9] = (0,9]
  ASSERT_EQ(c.Find(0)->size(), 1u);
  EXPECT_EQ((*c.Find(0))[0], (Interval{0, 9}));
  EXPECT_FALSE(c.AddRange(0, 2, 7));  // already covered
  EXPECT_TRUE(c.AddRange(0, 20, 30));
  EXPECT_EQ(c.IntervalCount(), 2u);
  EXPECT_TRUE(c.AddRange(0, 8, 21));  // bridges the gap
  ASSERT_EQ(c.Find(0)->size(), 1u);
  EXPECT_EQ((*c.Find(0))[0], (Interval{0, 30}));
  EXPECT_EQ(c.MaxKnown(0), 30u);
  EXPECT_EQ(c.MaxKnown(7), 0u);
}

TEST(CrdtContextTest, ContainsHonoursHalfOpenIntervals) {
  CausalContext c;
  c.AddRange(3, 10, 20);
  EXPECT_FALSE(c.Contains(3, 10));
  EXPECT_TRUE(c.Contains(3, 11));
  EXPECT_TRUE(c.Contains(3, 20));
  EXPECT_FALSE(c.Contains(3, 21));
  EXPECT_FALSE(c.Contains(4, 15));
}

TEST(CrdtContextTest, BoundaryTimestamps) {
  CausalContext c;
  c.AddDot(Dot{1, 1});
  EXPECT_TRUE(c.Contains(1, 1));
  EXPECT_FALSE(c.Contains(1, 0));
  c.AddDot(Dot{1, kMaxTimestamp});
  EXPECT_TRUE(c.Contains(1, kMaxTimestamp));
  EXPECT_EQ(c.MaxKnown(1), kMaxTimestamp);
  EXPECT_EQ(c.IntervalCount(), 2u);
  c.AddRange(1, 0, kMaxTimestamp);
  EXPECT_EQ(c.IntervalCount(), 1u);
  CausalContext d;
  d.AddRange(1, kMaxTimestamp - 1, kMaxTimestamp);
  EXPECT_TRUE(c.Includes(d));
  EXPECT_TRUE(c.Subtract(d).Contains(1, kMaxTimestamp - 1));
  EXPECT_FALSE(c.Subtract(d).Contains(1, kMaxTimestamp));
}

TEST(CrdtContextTest, UnionIntersectSubtractIncludes) {
  CausalContext a, b;
  a.AddRange(0, 0, 10);
  a.AddRange(1, 5, 8);
  b.AddRange(0, 5, 15);
  b.AddRange(2, 0, 3);
  CausalContext u = a;
  EXPECT_TRUE(u.UnionWith(b));
  EXPECT_EQ(u.MaxKnown(0), 15u);
  EXPECT_EQ(u.WriterCount(), 3u);
  EXPECT_FALSE(u.UnionWith(b));

  CausalContext i = a.Intersect(b);
  EXPECT_EQ(i.WriterCount(), 1u);
  EXPECT_EQ((*i.Find(0))[0], (Interval{5, 10}));

  CausalContext s = a.Subtract(b);
  EXPECT_EQ((*s.Find(0))[0], (Interval{0, 5}));
  EXPECT_EQ((*s.Find(1))[0], (Interval{5, 8}));
  EXPECT_EQ(s.Find(2), nullptr);

  EXPECT_TRUE(u.Includes(a));
  EXPECT_TRUE(u.Includes(b));
  EXPECT_FALSE(a.Includes(b));
  EXPECT_TRUE(a.Includes(CausalContext()));
  EXPECT_TRUE(CausalContext().Includes(CausalContext()));
}

TEST(CrdtContextTest, RemappedDropsAndRenamesWriters) {
  CausalContext a;
  a.AddRange(0, 0, 3);
  a.AddRange(1, 4, 9);
  a.AddRange(2, 1, 2);
  std::vector<uint32_t> map = {5, CausalContext::kDropWriter, 0};
  CausalContext r = a.Remapped(map);
  EXPECT_EQ(r.WriterCount(), 2u);
  EXPECT_TRUE(r.Contains(5, 3));
  EXPECT_TRUE(r.Contains(0, 2));
  EXPECT_FALSE(r.Contains(1, 5));
}

// Random comparison against a naive dot-set implementation.
TEST(CrdtContextTest, RandomAgainstNaiveDotSets) {
  std::mt19937_64 rng(20261211);
  auto random_ctx = [&]() {
    CausalContext c;
    int n = static_cast<int>(rng() % 6);
    for (int i = 0; i < n; ++i) {
      uint32_t w = static_cast<uint32_t>(rng() % 3);
      uint64_t lo = rng() % 40;
      uint64_t hi = lo + 1 + rng() % 8;
      c.AddRange(w, lo, hi);
    }
    return c;
  };
  for (int iter = 0; iter < 3000; ++iter) {
    CausalContext a = random_ctx(), b = random_ctx();
    DotSet ea = Expand(a), eb = Expand(b);
    ASSERT_TRUE(Canonical(a));
    EXPECT_EQ(FromDots(ea), a);

    CausalContext u = a;
    bool changed = u.UnionWith(b);
    DotSet eu = ea;
    eu.insert(eb.begin(), eb.end());
    EXPECT_EQ(Expand(u), eu);
    EXPECT_EQ(changed, eu != ea);
    EXPECT_TRUE(Canonical(u));

    DotSet ei, es;
    for (const auto& d : ea) {
      if (eb.count(d)) {
        ei.insert(d);
      } else {
        es.insert(d);
      }
    }
    CausalContext i = a.Intersect(b), s = a.Subtract(b);
    EXPECT_EQ(Expand(i), ei);
    EXPECT_EQ(Expand(s), es);
    EXPECT_TRUE(Canonical(i));
    EXPECT_TRUE(Canonical(s));

    bool inc = true;
    for (const auto& d : eb) inc = inc && ea.count(d);
    EXPECT_EQ(a.Includes(b), inc);
    for (uint32_t w = 0; w < 3; ++w) {
      for (uint64_t t = 0; t < 50; ++t) EXPECT_EQ(a.Contains(w, t), ea.count({w, t}) > 0);
    }
  }
}

}  // namespace
