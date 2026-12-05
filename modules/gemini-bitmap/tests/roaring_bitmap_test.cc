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
