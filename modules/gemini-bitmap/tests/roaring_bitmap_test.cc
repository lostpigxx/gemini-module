#include "roaring_bitmap.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#include "bitmap_codec.h"
#include "bitmap_ops.h"
#include "gemini_alloc.h"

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
  EXPECT_EQ(EncodeBitmapChunks(bm, 4096), chunks);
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

TEST(RoaringBitmapTest, DecodeBitmapAndChunkMalformedPayloadsRejected) {
  auto put_u8 = [](std::string& s, uint8_t v) { s.push_back(static_cast<char>(v)); };
  auto put_u16 = [](std::string& s, uint16_t v) {
    s.push_back(static_cast<char>(v & 0xFF));
    s.push_back(static_cast<char>((v >> 8) & 0xFF));
  };
  auto put_u32 = [](std::string& s, uint32_t v) {
    for (int i = 0; i < 4; i++) s.push_back(static_cast<char>((v >> (i * 8)) & 0xFF));
  };
  auto make_header = [&](uint32_t magic, uint8_t ver, uint32_t num_shards) {
    std::string s;
    put_u32(s, magic);
    put_u8(s, ver);
    put_u32(s, num_shards);
    return s;
  };

  // 1. Bad magic & bad version & num_shards overflow
  EXPECT_EQ(DecodeBitmap(make_header(0x12345678U, kBitmapWireVersion, 0).data(), 9), nullptr);
  EXPECT_EQ(DecodeBitmap(make_header(kBitmapWireMagic, 99, 0).data(), 9), nullptr);
  EXPECT_EQ(DecodeBitmap(make_header(kBitmapWireMagic, kBitmapWireVersion, 10000001U).data(), 9), nullptr);

  // 2. Trailing garbage bytes after valid bitmap
  {
    RoaringBitmap bm;
    bm.Add(1);
    std::string enc = EncodeBitmap(bm);
    enc.push_back('\x00');
    EXPECT_EQ(DecodeBitmap(enc.data(), enc.size()), nullptr);
  }

  // 3. n_containers == 0 and n_containers > 65536
  for (uint32_t bad_nc : {0U, 65537U}) {
    std::string s = make_header(kBitmapWireMagic, kBitmapWireVersion, 1);
    put_u32(s, 0);       // high32 = 0
    put_u32(s, bad_nc);  // invalid n_containers
    EXPECT_EQ(DecodeBitmap(s.data(), s.size()), nullptr);
  }

  // 4. Non-increasing high32 shards
  {
    std::string s = make_header(kBitmapWireMagic, kBitmapWireVersion, 2);
    for (uint32_t h : {5U, 5U}) {
      put_u32(s, h);
      put_u32(s, 1);
      put_u16(s, 0);
      put_u8(s, 0);   // kArray
      put_u16(s, 0);  // count - 1 = 0 -> count = 1
      put_u16(s, 7);
    }
    EXPECT_EQ(DecodeBitmap(s.data(), s.size()), nullptr);
  }

  // 5. Non-increasing key16 containers
  {
    std::string s = make_header(kBitmapWireMagic, kBitmapWireVersion, 1);
    put_u32(s, 0);
    put_u32(s, 2);
    for (uint16_t k : {uint16_t{10}, uint16_t{5}}) {
      put_u16(s, k);
      put_u8(s, 0);
      put_u16(s, 0);
      put_u16(s, 1);
    }
    EXPECT_EQ(DecodeBitmap(s.data(), s.size()), nullptr);
  }

  // 6. Array container: count > kArrayMaxSize, duplicate elements, unsorted elements
  {
    std::string s = make_header(kBitmapWireMagic, kBitmapWireVersion, 1);
    put_u32(s, 0);
    put_u32(s, 1);
    put_u16(s, 0);
    put_u8(s, 0);               // kArray
    put_u16(s, kArrayMaxSize);  // count = 4097 > 4096
    EXPECT_EQ(DecodeBitmap(s.data(), s.size()), nullptr);
  }
  for (std::pair<uint16_t, uint16_t> bad_pair : {std::pair<uint16_t, uint16_t>{5, 5}, {50, 10}}) {
    std::string s = make_header(kBitmapWireMagic, kBitmapWireVersion, 1);
    put_u32(s, 0);
    put_u32(s, 1);
    put_u16(s, 0);
    put_u8(s, 0);   // kArray
    put_u16(s, 1);  // count = 2
    put_u16(s, bad_pair.first);
    put_u16(s, bad_pair.second);
    EXPECT_EQ(DecodeBitmap(s.data(), s.size()), nullptr);
  }

  // 7. Bitset container: all-zero and popcount mismatch
  {
    std::string s = make_header(kBitmapWireMagic, kBitmapWireVersion, 1);
    put_u32(s, 0);
    put_u32(s, 1);
    put_u16(s, 0);
    put_u8(s, 1);     // kBitset
    put_u16(s, 4999); // declared card = 5000
    s.append(kBitsetWords * 8, '\0');  // actual card = 0
    EXPECT_EQ(DecodeBitmap(s.data(), s.size()), nullptr);
  }
  {
    std::string s = make_header(kBitmapWireMagic, kBitmapWireVersion, 1);
    put_u32(s, 0);
    put_u32(s, 1);
    put_u16(s, 0);
    put_u8(s, 1);     // kBitset
    put_u16(s, 10);   // declared card = 11
    std::string words(kBitsetWords * 8, '\0');
    words[0] = 0x03;  // actual card = 2 != 11
    s.append(words);
    EXPECT_EQ(DecodeBitmap(s.data(), s.size()), nullptr);
  }

  // 8. Run container: n_runs > 32768, end > 65535 overflow, adjacent runs, overlapping runs
  {
    std::string s = make_header(kBitmapWireMagic, kBitmapWireVersion, 1);
    put_u32(s, 0);
    put_u32(s, 1);
    put_u16(s, 0);
    put_u8(s, 2);      // kRun
    put_u16(s, 32768); // n_runs = 32769 > 32768
    EXPECT_EQ(DecodeBitmap(s.data(), s.size()), nullptr);
  }
  {
    std::string s = make_header(kBitmapWireMagic, kBitmapWireVersion, 1);
    put_u32(s, 0);
    put_u32(s, 1);
    put_u16(s, 0);
    put_u8(s, 2);      // kRun
    put_u16(s, 0);     // n_runs = 1
    put_u16(s, 65530); // start = 65530
    put_u16(s, 10);    // end = 65540 > 65535!
    EXPECT_EQ(DecodeBitmap(s.data(), s.size()), nullptr);
  }
  for (Run16 second : {Run16{16, 3}, Run16{14, 3}}) {  // adjacent (10..15 + 16..19) & overlapping
    std::string s = make_header(kBitmapWireMagic, kBitmapWireVersion, 1);
    put_u32(s, 0);
    put_u32(s, 1);
    put_u16(s, 0);
    put_u8(s, 2);   // kRun
    put_u16(s, 1);  // n_runs = 2
    put_u16(s, 10);
    put_u16(s, 5);
    put_u16(s, second.start);
    put_u16(s, second.length);
    EXPECT_EQ(DecodeBitmap(s.data(), s.size()), nullptr);
  }

  // 9. Unknown container tag
  {
    std::string s = make_header(kBitmapWireMagic, kBitmapWireVersion, 1);
    put_u32(s, 0);
    put_u32(s, 1);
    put_u16(s, 0);
    put_u8(s, 42);  // invalid tag
    EXPECT_EQ(DecodeBitmap(s.data(), s.size()), nullptr);
  }

  // 10. ApplyBitmapChunk rejects bad magic, bad version, truncated record header without mutating target
  RoaringBitmap target;
  target.Add(123);
  {
    std::string bad_magic;
    put_u32(bad_magic, 0xDEADBEEFU);
    put_u8(bad_magic, kBitmapWireVersion);
    put_u8(bad_magic, 0x01);
    EXPECT_FALSE(ApplyBitmapChunk(&target, bad_magic.data(), bad_magic.size()));
  }
  {
    std::string bad_ver;
    put_u32(bad_ver, kBitmapWireMagic);
    put_u8(bad_ver, 77);
    put_u8(bad_ver, 0x01);
    EXPECT_FALSE(ApplyBitmapChunk(&target, bad_ver.data(), bad_ver.size()));
  }
  {
    std::string trunc_rec;
    put_u32(trunc_rec, kBitmapWireMagic);
    put_u8(trunc_rec, kBitmapWireVersion);
    put_u8(trunc_rec, 0x01);
    put_u32(trunc_rec, 0);  // Missing key16 + container
    EXPECT_FALSE(ApplyBitmapChunk(&target, trunc_rec.data(), trunc_rec.size()));
  }
  EXPECT_EQ(target.Cardinality(), 1U);
  EXPECT_TRUE(target.Contains(123));
}

TEST(RoaringBitmapTest, FlipSortedAvoidsRebuildOnExistingAndAppendAndHandlesReverse) {
  RoaringBitmap bm;
  // Populate 10,000 existing high shards (even high32 = 2, 4, ..., 20000) + low shard.
  bm.Add(0);
  bm.Add(100000);
  for (uint64_t i = 1; i <= 10000; i++) {
    bm.Add((i * 2ULL) << 32);
  }
  const uint64_t base_card = bm.Cardinality();
  ASSERT_EQ(base_card, 10002U);

  // 1. Modifying 15, 16, 17 existing shards in-place must allocate 0 new tables/shards.
  for (size_t n : {size_t{15}, size_t{16}, size_t{17}}) {
    std::vector<uint64_t> batch;
    batch.reserve(n);
    for (size_t i = 1; i <= n; i++) {
      batch.push_back(((i * 2ULL) << 32) + 1);
    }
    uint64_t alloc_before = RMTestAllocCalls().load(std::memory_order_relaxed);
    bm.FlipSorted(batch);  // Sets bit +1 in existing array containers (cap >= 4)
    uint64_t alloc_after = RMTestAllocCalls().load(std::memory_order_relaxed);
    EXPECT_EQ(alloc_after - alloc_before, 0U);
    EXPECT_EQ(bm.Cardinality(), base_card + n);

    alloc_before = RMTestAllocCalls().load(std::memory_order_relaxed);
    bm.FlipSorted(batch);  // Unsets bit +1 back
    alloc_after = RMTestAllocCalls().load(std::memory_order_relaxed);
    EXPECT_EQ(alloc_after - alloc_before, 0U);
    EXPECT_EQ(bm.Cardinality(), base_card);
  }

  // 2. Modifying 20 points solely in low_shard_ never touches high_shards_.
  {
    std::vector<uint64_t> low_batch;
    for (uint64_t i = 1; i <= 20; i++) low_batch.push_back(i);
    bm.FlipSorted(low_batch);
    EXPECT_EQ(bm.Cardinality(), base_card + 20);
    bm.FlipSorted(low_batch);
    EXPECT_EQ(bm.Cardinality(), base_card);
  }

  // 3. Ordered append of 16, 17, 500 new high shards directly appends without full rebuild.
  {
    std::vector<uint64_t> append_batch;
    for (uint64_t i = 10001; i <= 10500; i++) {
      append_batch.push_back((i * 2ULL) << 32);
    }
    bm.FlipSorted(append_batch);
    EXPECT_EQ(bm.Cardinality(), base_card + 500);
    EXPECT_EQ(bm.HighShardCount(), 10500U);
    for (uint64_t v : append_batch) EXPECT_TRUE(bm.Contains(v));
  }

  // 4. Reverse / middle bulk insertion (odd high32 shards + emptying some existing shards in same call).
  {
    std::vector<uint64_t> mixed_batch;
    // Empty existing even shards 2, 4, 6 AND insert odd shards 1, 3, 5, ..., 999
    for (uint64_t i = 1; i <= 500; i++) {
      mixed_batch.push_back(((i * 2ULL - 1) << 32) + 5);
      if (i <= 3) mixed_batch.push_back((i * 2ULL) << 32);
    }
    std::sort(mixed_batch.begin(), mixed_batch.end());
    bm.FlipSorted(mixed_batch);
    EXPECT_EQ(bm.Cardinality(), base_card + 500 + 500 - 3);
    EXPECT_EQ(bm.HighShardCount(), 10500U + 500U - 3U);
    EXPECT_FALSE(bm.Contains(2ULL << 32));
    EXPECT_FALSE(bm.Contains(4ULL << 32));
    EXPECT_FALSE(bm.Contains(6ULL << 32));
    EXPECT_TRUE(bm.Contains((1ULL << 32) + 5));
    EXPECT_TRUE(bm.Contains((999ULL << 32) + 5));
  }

  // 5. Emptying existing shards without any middle insertion compacts in-place cleanly.
  {
    std::vector<uint64_t> clear_batch;
    for (uint64_t i = 1; i <= 20; i++) {
      clear_batch.push_back(((i * 2ULL - 1) << 32) + 5);
    }
    uint64_t before = bm.Cardinality();
    uint32_t shards_before = bm.HighShardCount();
    bm.FlipSorted(clear_batch);
    EXPECT_EQ(bm.Cardinality(), before - 20);
    EXPECT_EQ(bm.HighShardCount(), shards_before - 20);
    for (uint64_t v : clear_batch) EXPECT_FALSE(bm.Contains(v));
  }

  // 6. Small-batch (< 16) insertion right before the last element must NOT rebuild the full table
  //    at either the container layer (s=16) or the high-shard layer (s=32).
  {
    // Container layer: 10,000 containers (1..9999 and 10002), capacity is 16384 -> spare room.
    RoaringBitmap cont_bm;
    for (uint64_t i = 1; i <= 9999; i++) cont_bm.Add(i << 16);
    cont_bm.Add(10002ULL << 16);
    const void* keys_before = &cont_bm.LowShard().ContainerAt(0);
    std::vector<uint64_t> ins2 = {10000ULL << 16, 10001ULL << 16};
    uint64_t alloc_before = RMTestAllocCalls().load(std::memory_order_relaxed);
    cont_bm.FlipSorted(ins2);
    uint64_t alloc_after = RMTestAllocCalls().load(std::memory_order_relaxed);
    // Only 2 ArrayContainer structs + 2 data buffers (4 allocs); no full table rebuild!
    EXPECT_LE(alloc_after - alloc_before, 4U);
    EXPECT_EQ(&cont_bm.LowShard().ContainerAt(0), keys_before);
    EXPECT_EQ(cont_bm.Cardinality(), 10002U);
    EXPECT_TRUE(cont_bm.Contains(10000ULL << 16));
    EXPECT_TRUE(cont_bm.Contains(10001ULL << 16));

    // High-shard layer: 10,000 high shards (1..9999 and 10002), capacity is 16384 -> spare room.
    RoaringBitmap shard_bm;
    for (uint64_t i = 1; i <= 9999; i++) shard_bm.Add(i << 32);
    shard_bm.Add(10002ULL << 32);
    const void* hs_before = &shard_bm.HighShardAt(0);
    std::vector<uint64_t> shard_ins2 = {10000ULL << 32, 10001ULL << 32};
    alloc_before = RMTestAllocCalls().load(std::memory_order_relaxed);
    shard_bm.FlipSorted(shard_ins2);
    alloc_after = RMTestAllocCalls().load(std::memory_order_relaxed);
    // Only 2 Roaring32 shards + tiny keys/containers/Array buffers (<= 10 allocs); high_shards_ untouched!
    EXPECT_LE(alloc_after - alloc_before, 10U);
    EXPECT_EQ(&shard_bm.HighShardAt(0), hs_before);
    EXPECT_EQ(shard_bm.HighShardCount(), 10002U);
    EXPECT_TRUE(shard_bm.Contains(10000ULL << 32));
    EXPECT_TRUE(shard_bm.Contains(10001ULL << 32));
  }
}

TEST(RoaringBitmapTest, StreamingChunkEncodeAndIncrementalCardinalityReplay) {
  // Build a bitmap with:
  // - Multiple dense containers in low_shard_ (spanning multiple 16 KiB chunks)
  // - Multiple dense containers in a single high shard (high32 = 3, split across chunks)
  // - Many distinct high shards (high32 = 10..2000) to exercise multi-shard chunk streaming
  RoaringBitmap src;
  for (uint64_t c = 0; c < 6; c++) {
    uint64_t base = c << 16;
    for (uint64_t i = 0; i < 10000; i += 2) src.Add(base + i);  // 5000 bits (Bitset ~8KB each)
  }
  for (uint64_t c = 0; c < 6; c++) {
    uint64_t base = (3ULL << 32) | (c << 16);
    for (uint64_t i = 0; i < 10000; i += 2) src.Add(base + i);
  }
  for (uint64_t h = 10; h <= 2000; h++) {
    src.Add((h << 32) + (h & 0xFFFFU));
    src.Add((h << 32) + (1ULL << 16) + 7);
  }

  // Stream chunks with 16 KiB limit and replay immediately into a bitmap that has stale data.
  RoaringBitmap dst;
  dst.Add(999999);
  dst.Add((7777ULL << 32) + 1);

  size_t chunk_count = 0;
  size_t max_seen_chunk = 0;
  struct StreamReplayCtx {
    RoaringBitmap* dst;
    size_t* chunk_count;
    size_t* max_seen_chunk;
  } ctx{&dst, &chunk_count, &max_seen_chunk};

  EncodeBitmapChunksStream(
      src, 16384,
      [](const char* data, size_t len, void* ud) {
        auto* c = static_cast<StreamReplayCtx*>(ud);
        (*c->chunk_count)++;
        if (len > *c->max_seen_chunk) *c->max_seen_chunk = len;
        ASSERT_TRUE(ApplyBitmapChunk(c->dst, data, len));
        // Incremental cardinality must always match a full recomputation after every chunk!
        uint64_t incremental = c->dst->Cardinality();
        c->dst->RecomputeCardinality();
        EXPECT_EQ(incremental, c->dst->Cardinality());
      },
      &ctx);

  EXPECT_GT(chunk_count, 5U);
  EXPECT_LE(max_seen_chunk, 24576U);
  EXPECT_EQ(dst.Cardinality(), src.Cardinality());
  EXPECT_EQ(BitmapXorCard(dst, src), 0U);
  EXPECT_FALSE(dst.Contains(999999));
  EXPECT_FALSE(dst.Contains((7777ULL << 32) + 1));

  // Verify corrupted chunk leaves dst untouched.
  std::string bad(12, '\x55');
  EXPECT_FALSE(ApplyBitmapChunk(&dst, bad.data(), bad.size()));
  EXPECT_EQ(dst.Cardinality(), src.Cardinality());
  EXPECT_EQ(BitmapXorCard(dst, src), 0U);

  // Verify reverse-order replay produces identical bitmap & cardinality.
  auto chunks = EncodeBitmapChunks(src, 16384);
  ASSERT_EQ(chunks.size(), chunk_count);
  RoaringBitmap rev_dst;
  // Apply chunk 0 (reset) first, then remaining chunks in reverse order.
  ASSERT_TRUE(ApplyBitmapChunk(&rev_dst, chunks[0].data(), chunks[0].size()));
  for (size_t i = chunks.size(); i > 1; i--) {
    ASSERT_TRUE(ApplyBitmapChunk(&rev_dst, chunks[i - 1].data(), chunks[i - 1].size()));
  }
  EXPECT_EQ(rev_dst.Cardinality(), src.Cardinality());
  EXPECT_EQ(BitmapXorCard(rev_dst, src), 0U);
}

TEST(RoaringBitmapTest, MemoryUsageAccountsForAllocatorRoundingWithoutDoubleCounting) {
  void* mem = RMAlloc(sizeof(RoaringBitmap));
  auto* bm = new (mem) RoaringBitmap();

  // Empty bitmap: only self allocation (inline low_shard_ not double-counted).
  EXPECT_EQ(bm->MemoryUsage(true), RMMallocSize(bm, sizeof(RoaringBitmap)));
  EXPECT_EQ(bm->MemoryUsage(false), sizeof(RoaringBitmap));

  // Create 256 single-run containers (small Run16[1] allocations where allocator rounds up).
  bm->AddRange(0, (256ULL << 16) - 1);
  // Add an Array container and a Bitset container and a high shard.
  bm->Add(300ULL << 16);
  for (uint64_t i = 0; i < 5000; i++) bm->Add((301ULL << 16) + i * 2);
  bm->Add((7ULL << 32) + 42);

  size_t reported = bm->MemoryUsage(true);
  // Must be >= logical minimum and include allocator rounding on all small allocations.
  size_t logical_min =
      sizeof(RoaringBitmap) +
      bm->LowShard().NumContainers() * (sizeof(uint16_t) + sizeof(Container)) +
      256 * (sizeof(RunContainer) + sizeof(Run16)) +
      sizeof(ArrayContainer) + sizeof(uint16_t) +
      sizeof(BitsetContainer) +
      sizeof(HighShard) + sizeof(Roaring32);
  EXPECT_GE(reported, logical_min);
  EXPECT_EQ(bm->GetStat(true).memory_bytes, reported);

  // Specifically verify a single-run container reports actual allocator sizes for both blocks.
  const Container& run_c = bm->LowShard().ContainerAt(0);
  ASSERT_EQ(run_c.type, ContainerType::kRun);
  EXPECT_EQ(run_c.MemoryUsage(),
            RMMallocSize(run_c.AsRun(), sizeof(RunContainer)) +
                RMMallocSize(run_c.AsRun()->runs, sizeof(Run16) * run_c.AsRun()->capacity));

  DestroyBitmap(bm);
}

TEST(RoaringBitmapTest, LargeShardIntegerBoundariesReverseAndWireHeader) {
  // 1. ReverseRangeUpperBound must handle indices > INT_MAX and up to UINT32_MAX cleanly.
  constexpr uint32_t kIntMax = 0x7FFFFFFFU;
  constexpr uint32_t kAboveIntMax = 0x80000000U;
  constexpr uint32_t kU32Max = 0xFFFFFFFFU;

  EXPECT_EQ(ReverseRangeUpperBound(0, 10, false), 0U);
  EXPECT_EQ(ReverseRangeUpperBound(0, 10, true), 1U);
  EXPECT_EQ(ReverseRangeUpperBound(kIntMax, kU32Max, false), kIntMax);
  EXPECT_EQ(ReverseRangeUpperBound(kIntMax, kU32Max, true), kAboveIntMax);
  EXPECT_EQ(ReverseRangeUpperBound(kAboveIntMax, kU32Max, false), kAboveIntMax);
  EXPECT_EQ(ReverseRangeUpperBound(kAboveIntMax, kU32Max, true), kAboveIntMax + 1U);
  EXPECT_EQ(ReverseRangeUpperBound(kU32Max - 1U, kU32Max, true), kU32Max);
  EXPECT_EQ(ReverseRangeUpperBound(kU32Max, kU32Max, false), kU32Max);

  // 2. Total shard count must not wrap around at 2^32 (low shard + all 2^32 - 1 high shards).
  EXPECT_EQ(ComputeTotalShardCount(false, 0), 0ULL);
  EXPECT_EQ(ComputeTotalShardCount(true, 0), 1ULL);
  EXPECT_EQ(ComputeTotalShardCount(false, kU32Max), static_cast<uint64_t>(kU32Max));
  EXPECT_EQ(ComputeTotalShardCount(true, kU32Max), kMaxBitmapShards);
  EXPECT_EQ(ComputeTotalShardCount(true, kU32Max), (1ULL << 32));

  // 3. Wire header round-trip: v1 for <= UINT32_MAX, v2 for 2^32, reject > 2^32.
  {
    std::string h;
    ASSERT_TRUE(EncodeBitmapHeader(&h, kU32Max));
    EXPECT_EQ(h.size(), 9U);
    uint8_t ver = 0;
    uint64_t ns = 0;
    size_t hb = 0;
    ASSERT_TRUE(DecodeBitmapHeader(h.data(), h.size(), &ver, &ns, &hb));
    EXPECT_EQ(ver, kBitmapWireVersion);
    EXPECT_EQ(ns, static_cast<uint64_t>(kU32Max));
    EXPECT_EQ(hb, 9U);
  }
  {
    std::string h;
    ASSERT_TRUE(EncodeBitmapHeader(&h, kMaxBitmapShards));
    EXPECT_EQ(h.size(), 13U);
    uint8_t ver = 0;
    uint64_t ns = 0;
    size_t hb = 0;
    ASSERT_TRUE(DecodeBitmapHeader(h.data(), h.size(), &ver, &ns, &hb));
    EXPECT_EQ(ver, kBitmapWireVersionV2);
    EXPECT_EQ(ns, kMaxBitmapShards);
    EXPECT_EQ(hb, 13U);
    // Truncated v2 header rejected
    EXPECT_FALSE(DecodeBitmapHeader(h.data(), 12, &ver, &ns, &hb));
    // Full DecodeBitmap with v2 header claiming 2^32 shards but no body must reject cleanly
    EXPECT_EQ(DecodeBitmap(h.data(), h.size()), nullptr);
  }
  {
    std::string h;
    EXPECT_FALSE(EncodeBitmapHeader(&h, kMaxBitmapShards + 1));
    // Manually craft v2 header with 2^32 + 1 shards -> must be rejected by DecodeBitmapHeader
    std::string bad;
    bad.push_back('G');
    bad.push_back('M');
    bad.push_back('B');
    bad.push_back('M');
    bad.push_back(static_cast<char>(kBitmapWireVersionV2));
    uint64_t over = kMaxBitmapShards + 1;
    for (int i = 0; i < 8; i++) bad.push_back(static_cast<char>((over >> (i * 8)) & 0xFF));
    EXPECT_FALSE(DecodeBitmapHeader(bad.data(), bad.size(), nullptr, nullptr, nullptr));
    EXPECT_EQ(DecodeBitmap(bad.data(), bad.size()), nullptr);
  }
  // Empty v2 payload (0 shards) decodes cleanly to an empty bitmap.
  {
    std::string empty_v2;
    empty_v2.push_back('G');
    empty_v2.push_back('M');
    empty_v2.push_back('B');
    empty_v2.push_back('M');
    empty_v2.push_back(static_cast<char>(kBitmapWireVersionV2));
    empty_v2.append(8, '\0');
    RoaringBitmap* bm = DecodeBitmap(empty_v2.data(), empty_v2.size());
    ASSERT_NE(bm, nullptr);
    EXPECT_TRUE(bm->Empty());
    DestroyBitmap(bm);
  }
}

TEST(RoaringBitmapTest, GallopLowerBoundIndexHandlesAbove2Pow31WithoutStepOverflow) {
  constexpr uint32_t kTwoPow31Plus1 = (1U << 31) + 1U;
  constexpr uint32_t kTwoPow31Plus2 = (1U << 31) + 2U;
  constexpr uint32_t kU32Max = 0xFFFFFFFFU;

  for (uint32_t n : {kTwoPow31Plus1, kTwoPow31Plus2, kU32Max}) {
    uint64_t probes = 0;
    auto key_at = [&](uint32_t idx) -> uint32_t {
      probes++;
      return idx + 1U;
    };

    // Search for the very last element (value == n, at index n - 1).
    uint32_t found = GallopLowerBoundIndex(0, n, n, key_at);
    EXPECT_EQ(found, n - 1U);
    EXPECT_LE(probes, 80U);

    // Search past end (using uint64_t target > max value).
    probes = 0;
    uint32_t past = GallopLowerBoundIndex(0, n, static_cast<uint64_t>(n) + 1ULL,
                                          [&](uint32_t idx) -> uint64_t {
                                            probes++;
                                            return static_cast<uint64_t>(idx) + 1ULL;
                                          });
    EXPECT_EQ(past, n);
    EXPECT_LE(probes, 80U);
  }
}

TEST(RoaringBitmapTest, ApplyDecodedBitmapChunkReportsModifiedAccurately) {
  RoaringBitmap bm;
  bm.Add(7);
  bm.Add((3ULL << 32) + 11);

  // Build non-reset chunk containing only already-present bit 7.
  auto make_chunk = [](const RoaringBitmap& src, bool reset) {
    auto chunks = EncodeBitmapChunks(src, 65536);
    EXPECT_EQ(chunks.size(), 1U);
    std::string c = chunks[0];
    c[5] = reset ? 0x01 : 0x00;
    return c;
  };

  // 1. Duplicate append (subset of existing): must return false and preserve object untouched.
  {
    RoaringBitmap sub;
    sub.Add(7);
    std::string raw = make_chunk(sub, false);
    DecodedBitmapChunk chunk;
    ASSERT_TRUE(DecodeBitmapChunk(raw.data(), raw.size(), &chunk));
    size_t mem_before = bm.MemoryUsage();
    EXPECT_FALSE(ApplyDecodedBitmapChunk(&bm, &chunk));
    EXPECT_EQ(bm.Cardinality(), 2U);
    EXPECT_EQ(bm.MemoryUsage(), mem_before);
  }

  // 2. Partial new append (7 already present, 8 new): must return true and merge bit 8.
  {
    RoaringBitmap part;
    part.Add(7);
    part.Add(8);
    std::string raw = make_chunk(part, false);
    DecodedBitmapChunk chunk;
    ASSERT_TRUE(DecodeBitmapChunk(raw.data(), raw.size(), &chunk));
    EXPECT_TRUE(ApplyDecodedBitmapChunk(&bm, &chunk));
    EXPECT_EQ(bm.Cardinality(), 3U);
    EXPECT_TRUE(bm.Contains(8));
  }

  // 3. Reset non-empty chunk: must return true and replace content.
  {
    RoaringBitmap repl;
    repl.Add(42);
    std::string raw = make_chunk(repl, true);
    DecodedBitmapChunk chunk;
    ASSERT_TRUE(DecodeBitmapChunk(raw.data(), raw.size(), &chunk));
    EXPECT_TRUE(ApplyDecodedBitmapChunk(&bm, &chunk));
    EXPECT_EQ(bm.Cardinality(), 1U);
    EXPECT_TRUE(bm.Contains(42));
    EXPECT_FALSE(bm.Contains(7));
  }

  // 4. Reset empty chunk on existing bitmap: returns true and empties bitmap;
  //    applying again on empty bitmap returns false.
  {
    RoaringBitmap empty;
    std::string raw = make_chunk(empty, true);
    DecodedBitmapChunk c1, c2;
    ASSERT_TRUE(DecodeBitmapChunk(raw.data(), raw.size(), &c1));
    ASSERT_TRUE(DecodeBitmapChunk(raw.data(), raw.size(), &c2));
    EXPECT_TRUE(ApplyDecodedBitmapChunk(&bm, &c1));
    EXPECT_TRUE(bm.Empty());
    EXPECT_FALSE(ApplyDecodedBitmapChunk(&bm, &c2));
  }
}
