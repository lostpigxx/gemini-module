#define REDISMODULE_EXPERIMENTAL_API
extern "C" {
#include "redismodule.h"
}
#include "mock_redismodule_io.h"

#include <gtest/gtest.h>

#include <cstdint>

#include "bitmap_ops.h"
#include "bitmap_type.h"
#include "rm_alloc.h"
#include "roaring_bitmap.h"

using namespace gemini_bitmap;

class BitmapRdbTest : public ::testing::Test {
 protected:
  void SetUp() override { InstallMockRedisModuleIO(); }
};

TEST_F(BitmapRdbTest, RoundTripAllContainerTypesAnd64Bit) {
  RoaringBitmap bm;
  // Array container
  bm.Add(1);
  bm.Add(100);
  bm.Add(65535);
  // Bitset container (> 4096 sparse bits)
  for (uint64_t i = 0; i < 6000; i++) bm.Add(65536ULL + i * 2);
  // Run container
  bm.AddRange(200000, 350000);
  // 64-bit high shards
  bm.Add((1ULL << 32) + 42);
  bm.AddRange((7ULL << 32) + 10, (7ULL << 32) + 5000);
  bm.Add(UINT64_MAX);

  MockRdbStream stream;
  RdbSaveBitmap(stream.IO(), &bm);
  stream.Rewind();

  void* loaded_ptr = RdbLoadBitmap(stream.IO(), kBitmapRdbEncVer);
  ASSERT_NE(loaded_ptr, nullptr);
  auto* loaded = static_cast<RoaringBitmap*>(loaded_ptr);
  EXPECT_EQ(loaded->Cardinality(), bm.Cardinality());
  EXPECT_EQ(BitmapXorCard(bm, *loaded), 0U);
  EXPECT_TRUE(loaded->Is64Bit());
  FreeBitmap(loaded);
}

TEST_F(BitmapRdbTest, TruncatedAndCorruptedRdbRejected) {
  RoaringBitmap bm;
  bm.AddRange(10, 5000);
  bm.Add((3ULL << 32) + 9);

  MockRdbStream stream;
  RdbSaveBitmap(stream.IO(), &bm);

  // Wrong version
  stream.Rewind();
  EXPECT_EQ(RdbLoadBitmap(stream.IO(), 99), nullptr);

  // Truncated at various points
  for (size_t cut : {0UL, 4UL, stream.buf.size() / 2, stream.buf.size() - 1}) {
    MockRdbStream trunc;
    trunc.buf.assign(stream.buf.begin(), stream.buf.begin() + static_cast<ptrdiff_t>(cut));
    EXPECT_EQ(RdbLoadBitmap(trunc.IO(), kBitmapRdbEncVer), nullptr);
  }
}

TEST_F(BitmapRdbTest, CanonicalDigestAcrossRepresentations) {
  RoaringBitmap a, b;
  // Insert contiguous range one-by-one into `a` (Bitset), and via AddRange into `b` (Run)
  for (uint64_t i = 0; i < 6000; i++) a.Add(i);
  b.AddRange(0, 5999);
  ASSERT_NE(a.LowShard().ContainerAt(0).type, b.LowShard().ContainerAt(0).type);

  MockDigest da, db;
  DigestBitmap(da.Handle(), &a);
  DigestBitmap(db.Handle(), &b);
  EXPECT_TRUE(da.ended);
  EXPECT_TRUE(db.ended);
  EXPECT_EQ(da.bytes, db.bytes);
}

TEST_F(BitmapRdbTest, DefragRelocatesAllAllocationsSafely) {
  void* mem = RMAlloc(sizeof(RoaringBitmap));
  auto* bm = new (mem) RoaringBitmap();
  bm->Add(5);
  bm->Add(500);
  for (uint64_t i = 0; i < 5000; i++) bm->Add(65536ULL + i * 2);
  bm->AddRange(200000, 250000);
  bm->Add((9ULL << 32) + 123);

  RoaringBitmap* expected = bm->Clone();
  void* ptr = bm;
  EXPECT_EQ(DefragBitmap(nullptr, nullptr, &ptr), 0);
  bm = static_cast<RoaringBitmap*>(ptr);

  EXPECT_EQ(bm->Cardinality(), expected->Cardinality());
  EXPECT_EQ(BitmapXorCard(*bm, *expected), 0U);
  FreeBitmap(bm);
  FreeBitmap(expected);
}

TEST_F(BitmapRdbTest, LargeScaleMultiShardRdbDigestAndDefrag) {
  void* mem = RMAlloc(sizeof(RoaringBitmap));
  auto* bm = new (mem) RoaringBitmap();

  // 16 dense Bitset containers in low shard + Run containers + 500 high shards
  for (uint64_t i = 0; i < 524288ULL; i++) bm->Add(i * 2);
  bm->AddRange(2000000ULL, 2500000ULL);
  for (uint64_t s = 1; s <= 500; s++) {
    bm->Add((s << 32) + s);
    bm->AddRange((s << 32) + 10000, (s << 32) + 10100);
  }

  MockRdbStream stream;
  RdbSaveBitmap(stream.IO(), bm);
  stream.Rewind();

  void* loaded_ptr = RdbLoadBitmap(stream.IO(), kBitmapRdbEncVer);
  ASSERT_NE(loaded_ptr, nullptr);
  auto* loaded = static_cast<RoaringBitmap*>(loaded_ptr);
  EXPECT_EQ(loaded->Cardinality(), bm->Cardinality());
  EXPECT_EQ(loaded->HighShardCount(), 500U);
  EXPECT_EQ(BitmapXorCard(*bm, *loaded), 0U);

  // Canonical digest must match before & after Optimize() and DefragBitmap()
  MockDigest d1, d2;
  DigestBitmap(d1.Handle(), bm);
  loaded->Optimize();
  void* ptr = loaded;
  EXPECT_EQ(DefragBitmap(nullptr, nullptr, &ptr), 0);
  loaded = static_cast<RoaringBitmap*>(ptr);
  DigestBitmap(d2.Handle(), loaded);
  EXPECT_EQ(d1.bytes, d2.bytes);

  FreeBitmap(bm);
  FreeBitmap(loaded);
}
