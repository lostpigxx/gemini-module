#include "roaring_bitmap.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "bitmap_codec.h"
#include "bitmap_ops.h"

using namespace gemini_bitmap;

TEST(RoaringBitmapTest, Adaptive32To64AndBack) {
  RoaringBitmap bm;
  EXPECT_TRUE(bm.Empty());
  EXPECT_FALSE(bm.Is64Bit());

  // 32-bit fast path
  EXPECT_TRUE(bm.Add(0));
  EXPECT_TRUE(bm.Add(42));
  EXPECT_TRUE(bm.Add(0xFFFFFFFFULL));
  EXPECT_FALSE(bm.Is64Bit());
  EXPECT_EQ(bm.Cardinality(), 3U);

  // Upgrade to 64-bit seamlessly
  uint64_t big1 = (1ULL << 32) + 7;
  uint64_t big2 = UINT64_MAX;
  EXPECT_TRUE(bm.Add(big1));
  EXPECT_TRUE(bm.Add(big2));
  EXPECT_TRUE(bm.Is64Bit());
  EXPECT_EQ(bm.Cardinality(), 5U);

  uint64_t v = 0;
  ASSERT_TRUE(bm.Min(&v));
  EXPECT_EQ(v, 0ULL);
  ASSERT_TRUE(bm.Max(&v));
  EXPECT_EQ(v, UINT64_MAX);

  // Order statistics across 32-bit / 64-bit boundary
  EXPECT_EQ(bm.Rank(0), 1U);
  EXPECT_EQ(bm.Rank(0xFFFFFFFFULL), 3U);
  EXPECT_EQ(bm.Rank(big1), 4U);
  EXPECT_EQ(bm.Rank(UINT64_MAX), 5U);

  ASSERT_TRUE(bm.Select(0, &v));
  EXPECT_EQ(v, 0ULL);
  ASSERT_TRUE(bm.Select(2, &v));
  EXPECT_EQ(v, 0xFFFFFFFFULL);
  ASSERT_TRUE(bm.Select(3, &v));
  EXPECT_EQ(v, big1);
  ASSERT_TRUE(bm.Select(4, &v));
  EXPECT_EQ(v, UINT64_MAX);
  EXPECT_FALSE(bm.Select(5, &v));

  // Next / Prev across 32-bit / 64-bit boundary
  ASSERT_TRUE(bm.Next(0xFFFFFFFFULL + 1, &v));
  EXPECT_EQ(v, big1);
  ASSERT_TRUE(bm.Prev(big1 - 1, &v));
  EXPECT_EQ(v, 0xFFFFFFFFULL);

  // Removing 64-bit entries downgrades back to 32-bit cleanly
  EXPECT_TRUE(bm.Remove(big1));
  EXPECT_TRUE(bm.Remove(big2));
  EXPECT_FALSE(bm.Is64Bit());
  EXPECT_EQ(bm.Cardinality(), 3U);
}

TEST(RoaringBitmapTest, RangeAndScanPagination) {
  RoaringBitmap bm;
  bm.AddRange(10, 19);
  bm.AddRange((1ULL << 40) + 100, (1ULL << 40) + 109);
  EXPECT_EQ(bm.Cardinality(), 20U);

  std::vector<uint64_t> page;
  bm.Range(0, UINT64_MAX, 5, 10, false, &page);
  ASSERT_EQ(page.size(), 10U);
  EXPECT_EQ(page.front(), 15ULL);
  EXPECT_EQ(page.back(), (1ULL << 40) + 104);

  std::vector<uint64_t> rev_page;
  bm.Range(0, UINT64_MAX, 0, 5, true, &rev_page);
  ASSERT_EQ(rev_page.size(), 5U);
  EXPECT_EQ(rev_page[0], (1ULL << 40) + 109);
  EXPECT_EQ(rev_page[4], (1ULL << 40) + 105);

  // Full cursor scan
  std::vector<uint64_t> scanned;
  uint64_t cursor = 0;
  do {
    std::vector<uint64_t> batch;
    bm.Scan(cursor, 6, 0, UINT64_MAX, &batch, &cursor);
    scanned.insert(scanned.end(), batch.begin(), batch.end());
  } while (cursor != 0);
  EXPECT_EQ(scanned.size(), 20U);
  EXPECT_EQ(scanned.front(), 10ULL);
  EXPECT_EQ(scanned.back(), (1ULL << 40) + 109);
}

TEST(RoaringBitmapTest, CodecRoundTripAndChunkedReplay) {
  RoaringBitmap bm;
  bm.Add(0);
  bm.Add(100);
  bm.AddRange(70000, 150000);
  for (uint64_t i = 0; i < 6000; i++) bm.Add(200000 + i * 2);  // Bitset
  bm.Add((5ULL << 32) + 999);
  bm.Add(UINT64_MAX);

  std::string enc = EncodeBitmap(bm);
  RoaringBitmap* dec = DecodeBitmap(enc.data(), enc.size());
  ASSERT_NE(dec, nullptr);
  EXPECT_EQ(dec->Cardinality(), bm.Cardinality());
  EXPECT_EQ(BitmapXorCard(bm, *dec), 0U);
  DestroyBitmap(dec);

  // Chunked AOF replay with small chunk size
  auto chunks = EncodeBitmapChunks(bm, 16384);
  EXPECT_GE(chunks.size(), 1U);
  RoaringBitmap replayed;
  replayed.Add(9999999);  // Should be wiped by chunk 0 reset flag
  for (const auto& ch : chunks) {
    ASSERT_TRUE(ApplyBitmapChunk(&replayed, ch.data(), ch.size()));
  }
  EXPECT_EQ(replayed.Cardinality(), bm.Cardinality());
  EXPECT_EQ(BitmapXorCard(bm, replayed), 0U);

  // Malformed payloads safely rejected
  EXPECT_EQ(DecodeBitmap("", 0), nullptr);
  EXPECT_EQ(DecodeBitmap(enc.data(), enc.size() - 1), nullptr);

  // Corrupted reset chunk must leave existing bitmap intact (atomic ApplyBitmapChunk)
  RoaringBitmap existing;
  existing.Add(42);
  existing.Add((2ULL << 32) + 7);
  std::string bad_chunk = chunks[0];
  ASSERT_GT(bad_chunk.size(), 8U);
  bad_chunk.pop_back();  // Truncate last byte of a reset chunk
  EXPECT_FALSE(ApplyBitmapChunk(&existing, bad_chunk.data(), bad_chunk.size()));
  EXPECT_EQ(existing.Cardinality(), 2U);
  EXPECT_TRUE(existing.Contains(42));
  EXPECT_TRUE(existing.Contains((2ULL << 32) + 7));

  // Unknown flag bits must be rejected without mutating bitmap
  std::string bad_flags = chunks[0];
  bad_flags[5] = static_cast<char>(0x80 | 0x01);
  EXPECT_FALSE(ApplyBitmapChunk(&existing, bad_flags.data(), bad_flags.size()));
  EXPECT_EQ(existing.Cardinality(), 2U);
}

TEST(RoaringBitmapTest, Uint64MaxAndCrossBoundaryEdgeCases) {
  RoaringBitmap bm;
  // Cross 32-bit -> 64-bit boundary [0xFFFFFFFA .. 0x100000005]
  uint64_t b_start = 0xFFFFFFFAULL;
  uint64_t b_end = 0x100000005ULL;
  EXPECT_EQ(bm.AddRange(b_start, b_end), 12U);
  // Range touching UINT64_MAX
  EXPECT_EQ(bm.AddRange(UINT64_MAX - 5, UINT64_MAX), 6U);
  EXPECT_TRUE(bm.Add(0));
  EXPECT_EQ(bm.Cardinality(), 19U);

  uint64_t v = 0;
  EXPECT_TRUE(bm.Min(&v));
  EXPECT_EQ(v, 0ULL);
  EXPECT_TRUE(bm.Max(&v));
  EXPECT_EQ(v, UINT64_MAX);
  EXPECT_EQ(bm.Rank(0), 1U);
  EXPECT_EQ(bm.Rank(UINT64_MAX), 19U);
  EXPECT_TRUE(bm.Next(UINT64_MAX, &v));
  EXPECT_EQ(v, UINT64_MAX);
  EXPECT_TRUE(bm.Prev(0, &v));
  EXPECT_EQ(v, 0ULL);

  // FlipRange touching UINT64_MAX: clears [UINT64_MAX-3..UINT64_MAX] (4), keeps -5,-4
  EXPECT_EQ(bm.FlipRange(UINT64_MAX - 3, UINT64_MAX), -4);
  EXPECT_FALSE(bm.Contains(UINT64_MAX));
  EXPECT_TRUE(bm.Contains(UINT64_MAX - 4));
  EXPECT_FALSE(bm.Next(UINT64_MAX, &v));

  // Restore UINT64_MAX and verify Scan terminates with next_cursor == 0 when hitting UINT64_MAX
  EXPECT_TRUE(bm.Add(UINT64_MAX));
  std::vector<uint64_t> scanned;
  uint64_t cursor = 0;
  do {
    std::vector<uint64_t> batch;
    bm.Scan(cursor, 5, 0, UINT64_MAX, &batch, &cursor);
    scanned.insert(scanned.end(), batch.begin(), batch.end());
  } while (cursor != 0);
  EXPECT_EQ(scanned.size(), bm.Cardinality());
  EXPECT_EQ(scanned.front(), 0ULL);
  EXPECT_EQ(scanned.back(), UINT64_MAX);

  // Reverse pagination across 32/64-bit boundary with offset skip
  std::vector<uint64_t> rev;
  bm.Range(0, UINT64_MAX, 3, 10, true, &rev);
  ASSERT_EQ(rev.size(), 10U);
  EXPECT_EQ(rev.front(), b_end);
  EXPECT_EQ(rev.back(), b_start + 2);

  // RemoveRange across 32/64-bit boundary and UINT64_MAX
  EXPECT_EQ(bm.RemoveRange(b_start, b_end), 12U);
  EXPECT_EQ(bm.RemoveRange(UINT64_MAX - 5, UINT64_MAX), 3U);
  EXPECT_EQ(bm.Cardinality(), 1U);
  EXPECT_FALSE(bm.Is64Bit());
}

TEST(RoaringBitmapTest, ApplyBitmapChunkOutOfOrderAndEmptyReset) {
  RoaringBitmap a, b, c;
  a.Add((10ULL << 32) + 200000);  // high32=10, key16=3
  b.Add((3ULL << 32) + 70000);    // high32=3, key16=1 (out-of-order shard)
  b.Add(131072 + 5);              // high32=0, key16=2
  c.Add(5);                       // high32=0, key16=0 (out-of-order low container)
  c.Add((10ULL << 32) + 10);      // high32=10, key16=0 (out-of-order high container)

  auto ca = EncodeBitmapChunks(a);
  auto cb = EncodeBitmapChunks(b);
  auto cc = EncodeBitmapChunks(c);
  // Clear reset flag on cb and cc so they merge into target out-of-order
  cb[0][5] = 0;
  cc[0][5] = 0;

  RoaringBitmap merged;
  ASSERT_TRUE(ApplyBitmapChunk(&merged, ca[0].data(), ca[0].size()));
  ASSERT_TRUE(ApplyBitmapChunk(&merged, cb[0].data(), cb[0].size()));
  ASSERT_TRUE(ApplyBitmapChunk(&merged, cc[0].data(), cc[0].size()));
  EXPECT_EQ(merged.Cardinality(), 5U);
  EXPECT_TRUE(merged.Contains(5));
  EXPECT_TRUE(merged.Contains(131072 + 5));
  EXPECT_TRUE(merged.Contains((3ULL << 32) + 70000));
  EXPECT_TRUE(merged.Contains((10ULL << 32) + 10));
  EXPECT_TRUE(merged.Contains((10ULL << 32) + 200000));

  // Empty bitmap reset chunk must clear target completely
  RoaringBitmap empty_bm;
  auto ce = EncodeBitmapChunks(empty_bm);
  ASSERT_EQ(ce.size(), 1U);
  ASSERT_TRUE(ApplyBitmapChunk(&merged, ce[0].data(), ce[0].size()));
  EXPECT_TRUE(merged.Empty());
  EXPECT_EQ(merged.Cardinality(), 0U);
}

TEST(RoaringBitmapTest, LargeScaleMillionBitsAndMultiChunkReplay) {
  RoaringBitmap bm;
  // 32 dense Bitset containers (~256 KB raw bitsets): 1,048,576 scattered bits (every 2nd bit)
  for (uint64_t i = 0; i < 1048576ULL; i++) {
    bm.Add(i * 2);
  }
  // Plus 2,000 distinct 64-bit high shards
  for (uint64_t s = 1; s <= 2000; s++) {
    bm.Add((s << 32) + (s & 0xFFFFU));
  }
  EXPECT_EQ(bm.Cardinality(), 1048576ULL + 2000ULL);
  EXPECT_EQ(bm.HighShardCount(), 2000U);

  // Full wire Encode/Decode round-trip
  std::string enc = EncodeBitmap(bm);
  EXPECT_GT(enc.size(), 256U * 1024U);
  RoaringBitmap* dec = DecodeBitmap(enc.data(), enc.size());
  ASSERT_NE(dec, nullptr);
  EXPECT_EQ(dec->Cardinality(), bm.Cardinality());
  EXPECT_EQ(BitmapXorCard(bm, *dec), 0U);
  DestroyBitmap(dec);

  // Multi-chunk 64 KB AOF rewrite & replay
  auto chunks = EncodeBitmapChunks(bm, kMaxAofChunkBytes);
  EXPECT_GE(chunks.size(), 4U);
  RoaringBitmap replayed;
  for (const auto& ch : chunks) {
    ASSERT_TRUE(ApplyBitmapChunk(&replayed, ch.data(), ch.size()));
  }
  EXPECT_EQ(replayed.Cardinality(), bm.Cardinality());
  EXPECT_EQ(BitmapXorCard(bm, replayed), 0U);

  // Large offset pagination & Optimize
  std::vector<uint64_t> page;
  replayed.Range(0, UINT64_MAX, 1048570, 20, false, &page);
  ASSERT_EQ(page.size(), 20U);
  EXPECT_EQ(page[0], 1048570ULL * 2);
  EXPECT_EQ(page[6], (1ULL << 32) + 1);
  replayed.Optimize();
  EXPECT_EQ(replayed.Cardinality(), bm.Cardinality());
}

TEST(RoaringBitmapTest, MoveConstructFreeEffortAndRoaring32Helpers) {
  Roaring32 r1, r2;
  EXPECT_TRUE(r1.Flip(10));
  EXPECT_TRUE(r1.Flip(70000));
  EXPECT_FALSE(r1.Flip(10));
  EXPECT_EQ(r1.Cardinality(), 1U);
  r2.Add(70000);
  r2.Add(80000);

  EXPECT_EQ(Roaring32OrCard(r1, r2), 2U);
  EXPECT_EQ(Roaring32XorCard(r1, r2), 1U);
  EXPECT_EQ(Roaring32AndNotCard(r2, r1), 1U);

  RoaringBitmap bm;
  bm.Add(1);
  bm.Add((5ULL << 32) + 9);
  EXPECT_GE(bm.FreeEffort(), 2U);

  RoaringBitmap moved(std::move(bm));
  EXPECT_TRUE(bm.Empty());
  EXPECT_EQ(moved.Cardinality(), 2U);
  EXPECT_TRUE(moved.Contains((5ULL << 32) + 9));
}
