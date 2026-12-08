#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <random>
#include <set>
#include <vector>

#include "bitmap_codec.h"
#include "bitmap_ops.h"
#include "roaring_bitmap.h"

using namespace gemini_bitmap;

namespace {

uint64_t PickOffset(std::mt19937_64& rng) {
  // Mix 32-bit dense, 32-bit sparse, 32/64 boundary, 64-bit multi-shard, and UINT64_MAX offsets.
  uint32_t mode = static_cast<uint32_t>(rng() % 7);
  if (mode < 2) return rng() % 131072;                            // 2 containers in low_shard
  if (mode == 2) return (rng() % 8) * 65536ULL + (rng() % 200);   // sparse low_shard
  if (mode == 3) return (1ULL << 32) + (rng() % 70000);           // high shard 1
  if (mode == 4) return (42ULL << 32) + (rng() % 1000);           // high shard 42
  if (mode == 5) return 0xFFFFFF80ULL + (rng() % 256);            // 32-bit / 64-bit boundary
  return UINT64_MAX - (rng() % 128);                              // near UINT64_MAX
}

void VerifyEqual(const RoaringBitmap& bm, const std::set<uint64_t>& ref) {
  ASSERT_EQ(bm.Cardinality(), ref.size());
  if (ref.empty()) {
    uint64_t dummy = 0;
    EXPECT_FALSE(bm.Min(&dummy));
    EXPECT_FALSE(bm.Max(&dummy));
    return;
  }
  uint64_t mn = 0, mx = 0;
  ASSERT_TRUE(bm.Min(&mn));
  ASSERT_TRUE(bm.Max(&mx));
  EXPECT_EQ(mn, *ref.begin());
  EXPECT_EQ(mx, *ref.rbegin());

  std::vector<uint64_t> extracted;
  bm.Range(0, UINT64_MAX, 0, ref.size() + 10, false, &extracted);
  ASSERT_EQ(extracted.size(), ref.size());
  size_t idx = 0;
  for (uint64_t v : ref) {
    ASSERT_EQ(extracted[idx++], v);
  }
}

}  // namespace

TEST(BitmapFuzzTest, DifferentialAgainstStdSet) {
  std::mt19937_64 rng(0xC0FFEE2026ULL);
  RoaringBitmap bm;
  std::set<uint64_t> ref;

  for (int step = 0; step < 3000; step++) {
    uint32_t op = static_cast<uint32_t>(rng() % 12);
    if (op < 4) {
      // Point Add
      uint64_t x = PickOffset(rng);
      bool r1 = bm.Add(x);
      bool r2 = ref.insert(x).second;
      ASSERT_EQ(r1, r2);
    } else if (op < 6) {
      // Point Remove
      uint64_t x = PickOffset(rng);
      bool r1 = bm.Remove(x);
      bool r2 = (ref.erase(x) > 0);
      ASSERT_EQ(r1, r2);
    } else if (op == 6) {
      // Point Flip
      uint64_t x = PickOffset(rng);
      bool now_set = bm.Flip(x);
      bool expected = false;
      if (ref.count(x)) {
        ref.erase(x);
        expected = false;
      } else {
        ref.insert(x);
        expected = true;
      }
      ASSERT_EQ(now_set, expected);
    } else if (op == 7) {
      // Small range AddRange (overflow-safe near UINT64_MAX)
      uint64_t s = PickOffset(rng);
      uint64_t len = rng() % 500;
      uint64_t e = (UINT64_MAX - s < len) ? UINT64_MAX : (s + len);
      uint64_t added = bm.AddRange(s, e);
      uint64_t exp_added = 0;
      for (uint64_t v = s; ; v++) {
        if (ref.insert(v).second) exp_added++;
        if (v == e) break;
      }
      ASSERT_EQ(added, exp_added);
    } else if (op == 8) {
      // Small range RemoveRange (overflow-safe near UINT64_MAX)
      uint64_t s = PickOffset(rng);
      uint64_t len = rng() % 500;
      uint64_t e = (UINT64_MAX - s < len) ? UINT64_MAX : (s + len);
      uint64_t removed = bm.RemoveRange(s, e);
      uint64_t exp_removed = 0;
      for (uint64_t v = s; ; v++) {
        if (ref.erase(v) > 0) exp_removed++;
        if (v == e) break;
      }
      ASSERT_EQ(removed, exp_removed);
    } else if (op == 9) {
      // Small range FlipRange (overflow-safe near UINT64_MAX)
      uint64_t s = PickOffset(rng);
      uint64_t len = rng() % 300;
      uint64_t e = (UINT64_MAX - s < len) ? UINT64_MAX : (s + len);
      int64_t delta = bm.FlipRange(s, e);
      int64_t exp_delta = 0;
      for (uint64_t v = s; ; v++) {
        if (ref.count(v)) {
          ref.erase(v);
          exp_delta--;
        } else {
          ref.insert(v);
          exp_delta++;
        }
        if (v == e) break;
      }
      ASSERT_EQ(delta, exp_delta);
    } else if (op == 10) {
      // Optimize
      bm.Optimize();
    } else {
      // Encode/Decode round-trip check
      std::string enc = EncodeBitmap(bm);
      RoaringBitmap* dec = DecodeBitmap(enc.data(), enc.size());
      ASSERT_NE(dec, nullptr);
      ASSERT_EQ(dec->Cardinality(), ref.size());
      ASSERT_EQ(BitmapXorCard(bm, *dec), 0U);
      DestroyBitmap(dec);
    }

    if (step % 250 == 0) {
      VerifyEqual(bm, ref);
      // Spot-check Rank / Select / Next / Prev / RangeCardinality / Range(REV) / Scan
      if (!ref.empty()) {
        uint64_t q = PickOffset(rng);
        uint64_t exp_rank = static_cast<uint64_t>(std::distance(ref.begin(), ref.upper_bound(q)));
        EXPECT_EQ(bm.Rank(q), exp_rank);

        uint64_t rank = rng() % ref.size();
        uint64_t sel = 0;
        ASSERT_TRUE(bm.Select(rank, &sel));
        auto it = ref.begin();
        std::advance(it, static_cast<ptrdiff_t>(rank));
        EXPECT_EQ(sel, *it);

        // Next(q): smallest element >= q
        uint64_t nxt = 0;
        auto it_next = ref.lower_bound(q);
        if (it_next == ref.end()) {
          EXPECT_FALSE(bm.Next(q, &nxt));
        } else {
          ASSERT_TRUE(bm.Next(q, &nxt));
          EXPECT_EQ(nxt, *it_next);
        }

        // Prev(q): largest element <= q
        uint64_t prv = 0;
        auto it_prev = ref.upper_bound(q);
        if (it_prev == ref.begin()) {
          EXPECT_FALSE(bm.Prev(q, &prv));
        } else {
          --it_prev;
          ASSERT_TRUE(bm.Prev(q, &prv));
          EXPECT_EQ(prv, *it_prev);
        }

        // RangeCardinality(r1, r2) & reverse Range
        uint64_t r1 = PickOffset(rng);
        uint64_t r2 = PickOffset(rng);
        if (r1 > r2) std::swap(r1, r2);
        uint64_t exp_rc = static_cast<uint64_t>(std::distance(ref.lower_bound(r1), ref.upper_bound(r2)));
        EXPECT_EQ(bm.RangeCardinality(r1, r2), exp_rc);

        std::vector<uint64_t> rev_out;
        bm.Range(r1, r2, 0, 25, true, &rev_out);
        std::vector<uint64_t> exp_rev;
        auto rit_end = ref.lower_bound(r1);
        auto rit = ref.upper_bound(r2);
        while (rit != rit_end && exp_rev.size() < 25) {
          --rit;
          exp_rev.push_back(*rit);
        }
        EXPECT_EQ(rev_out, exp_rev);

        // Full bounded Scan
        std::vector<uint64_t> scanned;
        uint64_t cur = 0;
        do {
          std::vector<uint64_t> batch;
          bm.Scan(cur, 31, r1, r2, &batch, &cur);
          scanned.insert(scanned.end(), batch.begin(), batch.end());
        } while (cur != 0);
        std::vector<uint64_t> exp_scan(ref.lower_bound(r1), ref.upper_bound(r2));
        EXPECT_EQ(scanned, exp_scan);
      }
    }
  }

  VerifyEqual(bm, ref);
}

TEST(BitmapFuzzTest, BinaryOpsDifferential) {
  std::mt19937_64 rng(0xBEEF2026ULL);
  for (int trial = 0; trial < 100; trial++) {
    RoaringBitmap a, b;
    std::set<uint64_t> sa, sb;
    for (int i = 0; i < 400; i++) {
      uint64_t x = PickOffset(rng);
      a.Add(x);
      sa.insert(x);
    }
    for (int i = 0; i < 400; i++) {
      uint64_t x = PickOffset(rng);
      b.Add(x);
      sb.insert(x);
    }
    if (trial % 3 == 0) {
      a.AddRange(1000, 7000);
      for (uint64_t v = 1000; v <= 7000; v++) sa.insert(v);
      b.AddRange(5000, 12000);
      for (uint64_t v = 5000; v <= 12000; v++) sb.insert(v);
    }
    if (trial % 2 == 0) {
      a.Optimize();
      b.Optimize();
    }

    std::set<uint64_t> exp_and, exp_or, exp_xor, exp_diff;
    std::set_intersection(sa.begin(), sa.end(), sb.begin(), sb.end(), std::inserter(exp_and, exp_and.begin()));
    std::set_union(sa.begin(), sa.end(), sb.begin(), sb.end(), std::inserter(exp_or, exp_or.begin()));
    std::set_symmetric_difference(sa.begin(), sa.end(), sb.begin(), sb.end(), std::inserter(exp_xor, exp_xor.begin()));
    std::set_difference(sa.begin(), sa.end(), sb.begin(), sb.end(), std::inserter(exp_diff, exp_diff.begin()));

    RoaringBitmap* r_and = BitmapAnd(a, b);
    RoaringBitmap* r_or = BitmapOr(a, b);
    RoaringBitmap* r_xor = BitmapXor(a, b);
    RoaringBitmap* r_diff = BitmapAndNot(a, b);

    VerifyEqual(*r_and, exp_and);
    VerifyEqual(*r_or, exp_or);
    VerifyEqual(*r_xor, exp_xor);
    VerifyEqual(*r_diff, exp_diff);

    EXPECT_EQ(BitmapAndCard(a, b), exp_and.size());
    EXPECT_EQ(BitmapOrCard(a, b), exp_or.size());
    EXPECT_EQ(BitmapXorCard(a, b), exp_xor.size());
    EXPECT_EQ(BitmapAndNotCard(a, b), exp_diff.size());
    EXPECT_EQ(BitmapIntersects(a, b), !exp_and.empty());
    EXPECT_EQ(BitmapIsSubset(a, b), exp_diff.empty());

    DestroyBitmap(r_and);
    DestroyBitmap(r_or);
    DestroyBitmap(r_xor);
    DestroyBitmap(r_diff);
  }
}

TEST(BitmapFuzzTest, MultiWayOpsDifferential) {
  std::mt19937_64 rng(0x5E7A2026ULL);
  for (int trial = 0; trial < 40; trial++) {
    int n_inputs = 3 + static_cast<int>(rng() % 3);  // 3..5 inputs
    std::vector<RoaringBitmap> bms(n_inputs);
    std::vector<std::set<uint64_t>> refs(n_inputs);
    std::vector<const RoaringBitmap*> ptrs;

    for (int k = 0; k < n_inputs; k++) {
      if (trial % 5 == 0 && k == n_inputs - 1) {
        // Mix in nullptr / empty bitmap
        ptrs.push_back(nullptr);
        continue;
      }
      int cnt = 150 + static_cast<int>(rng() % 250);
      for (int i = 0; i < cnt; i++) {
        uint64_t x = PickOffset(rng);
        bms[k].Add(x);
        refs[k].insert(x);
      }
      if (rng() % 2 == 0) {
        uint64_t s = 500 + (rng() % 2000);
        uint64_t e = s + 2000 + (rng() % 3000);
        bms[k].AddRange(s, e);
        for (uint64_t v = s; v <= e; v++) refs[k].insert(v);
      }
      if (rng() % 2 == 0) bms[k].Optimize();
      ptrs.push_back(&bms[k]);
    }

    // Reference multi-way sets
    std::set<uint64_t> exp_and = refs[0];
    std::set<uint64_t> exp_or = refs[0];
    std::set<uint64_t> exp_xor = refs[0];
    std::set<uint64_t> exp_diff = refs[0];
    std::set<uint64_t> rhs_or;
    for (int k = 1; k < n_inputs; k++) {
      std::set<uint64_t> tmp;
      std::set_intersection(exp_and.begin(), exp_and.end(), refs[k].begin(), refs[k].end(),
                            std::inserter(tmp, tmp.begin()));
      exp_and = std::move(tmp);

      exp_or.insert(refs[k].begin(), refs[k].end());
      rhs_or.insert(refs[k].begin(), refs[k].end());

      std::set<uint64_t> xtmp;
      std::set_symmetric_difference(exp_xor.begin(), exp_xor.end(), refs[k].begin(), refs[k].end(),
                                    std::inserter(xtmp, xtmp.begin()));
      exp_xor = std::move(xtmp);

      std::set<uint64_t> dtmp;
      std::set_difference(exp_diff.begin(), exp_diff.end(), refs[k].begin(), refs[k].end(),
                          std::inserter(dtmp, dtmp.begin()));
      exp_diff = std::move(dtmp);
    }
    std::set<uint64_t> exp_andor;
    std::set_intersection(refs[0].begin(), refs[0].end(), rhs_or.begin(), rhs_or.end(),
                          std::inserter(exp_andor, exp_andor.begin()));

    auto check_op = [&](BitmapOpType op, const std::set<uint64_t>& exp) {
      RoaringBitmap* res = BitmapMultiOp(op, ptrs);
      VerifyEqual(*res, exp);
      EXPECT_EQ(BitmapMultiOpCard(op, ptrs), exp.size());
      DestroyBitmap(res);
    };
    check_op(BitmapOpType::kAnd, exp_and);
    check_op(BitmapOpType::kOr, exp_or);
    check_op(BitmapOpType::kXor, exp_xor);
    check_op(BitmapOpType::kSymDiff, exp_xor);
    check_op(BitmapOpType::kDiff, exp_diff);
    check_op(BitmapOpType::kAndOr, exp_andor);
  }
}

TEST(BitmapFuzzTest, CodecMutationFuzz) {
  std::mt19937_64 rng(0xFA22C0DEULL);

  // Build a rich seed bitmap containing Array, Bitset, Run, and 64-bit shards
  RoaringBitmap seed;
  seed.Add(0);
  seed.Add(42);
  for (uint64_t i = 0; i < 4500; i++) seed.Add(65536ULL + i * 2);
  seed.AddRange(200000, 260000);
  seed.Add((5ULL << 32) + 7);
  seed.Add(UINT64_MAX);

  std::string valid_wire = EncodeBitmap(seed);
  auto valid_chunks = EncodeBitmapChunks(seed, 16384);
  ASSERT_GE(valid_chunks.size(), 1U);

  auto mutate = [&](const std::string& base) {
    std::string m = base;
    uint32_t kind = static_cast<uint32_t>(rng() % 5);
    if (kind == 0 && !m.empty()) {
      // Flip 1..4 random bytes
      int flips = 1 + static_cast<int>(rng() % 4);
      for (int f = 0; f < flips; f++) {
        size_t pos = static_cast<size_t>(rng() % m.size());
        m[pos] ^= static_cast<char>(1U << (rng() % 8));
      }
    } else if (kind == 1 && m.size() > 1) {
      // Random truncation
      m.resize(static_cast<size_t>(rng() % m.size()));
    } else if (kind == 2) {
      // Append random trailing bytes
      size_t extra = 1 + static_cast<size_t>(rng() % 32);
      for (size_t i = 0; i < extra; i++) m.push_back(static_cast<char>(rng() & 0xFF));
    } else if (kind == 3 && m.size() > 12) {
      // Overwrite a random 4-byte slice with extreme values
      size_t pos = static_cast<size_t>(rng() % (m.size() - 4));
      uint32_t evil = (rng() % 2 == 0) ? 0xFFFFFFFFU : 0U;
      m[pos] = static_cast<char>(evil & 0xFF);
      m[pos + 1] = static_cast<char>((evil >> 8) & 0xFF);
      m[pos + 2] = static_cast<char>((evil >> 16) & 0xFF);
      m[pos + 3] = static_cast<char>((evil >> 24) & 0xFF);
    } else {
      // Pure random bytes
      size_t sz = static_cast<size_t>(rng() % 128);
      m.resize(sz);
      for (size_t i = 0; i < sz; i++) m[i] = static_cast<char>(rng() & 0xFF);
    }
    return m;
  };

  for (int i = 0; i < 600; i++) {
    std::string m_wire = mutate(valid_wire);
    if (RoaringBitmap* dec = DecodeBitmap(m_wire.data(), m_wire.size())) {
      // If a mutated payload happens to be structurally valid, verify basic invariants don't crash.
      uint64_t dummy = 0;
      (void)dec->Cardinality();
      (void)dec->Min(&dummy);
      (void)dec->Max(&dummy);
      DestroyBitmap(dec);
    }

    const std::string& base_ch = valid_chunks[static_cast<size_t>(rng() % valid_chunks.size())];
    std::string m_ch = mutate(base_ch);
    RoaringBitmap target;
    target.Add(999);
    bool ok = ApplyBitmapChunk(&target, m_ch.data(), m_ch.size());
    if (!ok) {
      // Failed ApplyBitmapChunk must leave existing target untouched
      ASSERT_EQ(target.Cardinality(), 1U);
      ASSERT_TRUE(target.Contains(999));
    }
  }
}
