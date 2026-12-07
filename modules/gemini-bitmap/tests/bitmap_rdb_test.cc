#define REDISMODULE_EXPERIMENTAL_API
extern "C" {
#include "redismodule.h"
}
#include "mock_redismodule_io.h"

#include <gtest/gtest.h>

#include <cstdint>

#include "bitmap_codec.h"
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

TEST_F(BitmapRdbTest, MalformedRdbContentValidationAndTypeCallbacks) {
  // 1. Non-increasing high32 shards rejected
  {
    MockRdbStream s;
    RedisModule_SaveUnsigned(s.IO(), 2);   // num_shards = 2
    RedisModule_SaveUnsigned(s.IO(), 5);   // shard 0 high32 = 5
    RedisModule_SaveUnsigned(s.IO(), 1);   // n_containers = 1
    RedisModule_SaveUnsigned(s.IO(), 0);   // key16 = 0
    RedisModule_SaveUnsigned(s.IO(), 0);   // kArray
    RedisModule_SaveUnsigned(s.IO(), 1);   // count = 1
    uint16_t v = 1;
    RedisModule_SaveStringBuffer(s.IO(), reinterpret_cast<const char*>(&v), sizeof(v));
    RedisModule_SaveUnsigned(s.IO(), 5);   // shard 1 high32 = 5 (duplicate/non-increasing!)
    RedisModule_SaveUnsigned(s.IO(), 1);
    s.Rewind();
    EXPECT_EQ(RdbLoadBitmap(s.IO(), kBitmapRdbEncVer), nullptr);
  }

  // 2. Non-increasing key16 containers rejected
  {
    MockRdbStream s;
    RedisModule_SaveUnsigned(s.IO(), 1);   // num_shards = 1
    RedisModule_SaveUnsigned(s.IO(), 0);   // high32 = 0
    RedisModule_SaveUnsigned(s.IO(), 2);   // n_containers = 2
    RedisModule_SaveUnsigned(s.IO(), 10);  // key16 = 10
    RedisModule_SaveUnsigned(s.IO(), 0);   // kArray
    RedisModule_SaveUnsigned(s.IO(), 1);
    uint16_t v = 1;
    RedisModule_SaveStringBuffer(s.IO(), reinterpret_cast<const char*>(&v), sizeof(v));
    RedisModule_SaveUnsigned(s.IO(), 5);   // key16 = 5 (< 10)
    s.Rewind();
    EXPECT_EQ(RdbLoadBitmap(s.IO(), kBitmapRdbEncVer), nullptr);
  }

  // 3. Unsorted Array elements rejected
  {
    MockRdbStream s;
    RedisModule_SaveUnsigned(s.IO(), 1);
    RedisModule_SaveUnsigned(s.IO(), 0);
    RedisModule_SaveUnsigned(s.IO(), 1);
    RedisModule_SaveUnsigned(s.IO(), 0);
    RedisModule_SaveUnsigned(s.IO(), 0);   // kArray
    RedisModule_SaveUnsigned(s.IO(), 2);
    uint16_t bad_vals[2] = {50, 10};
    RedisModule_SaveStringBuffer(s.IO(), reinterpret_cast<const char*>(bad_vals), sizeof(bad_vals));
    s.Rewind();
    EXPECT_EQ(RdbLoadBitmap(s.IO(), kBitmapRdbEncVer), nullptr);
  }

  // 4. Bitset popcount mismatch rejected
  {
    MockRdbStream s;
    RedisModule_SaveUnsigned(s.IO(), 1);
    RedisModule_SaveUnsigned(s.IO(), 0);
    RedisModule_SaveUnsigned(s.IO(), 1);
    RedisModule_SaveUnsigned(s.IO(), 0);
    RedisModule_SaveUnsigned(s.IO(), 1);   // kBitset
    RedisModule_SaveUnsigned(s.IO(), 5000);
    uint64_t words[kBitsetWords] = {};     // actual popcnt = 0 != 5000
    RedisModule_SaveStringBuffer(s.IO(), reinterpret_cast<const char*>(words), sizeof(words));
    s.Rewind();
    EXPECT_EQ(RdbLoadBitmap(s.IO(), kBitmapRdbEncVer), nullptr);
  }

  // 5. Overlapping / adjacent RunContainer runs rejected
  {
    MockRdbStream s;
    RedisModule_SaveUnsigned(s.IO(), 1);
    RedisModule_SaveUnsigned(s.IO(), 0);
    RedisModule_SaveUnsigned(s.IO(), 1);
    RedisModule_SaveUnsigned(s.IO(), 0);
    RedisModule_SaveUnsigned(s.IO(), 2);   // kRun
    RedisModule_SaveUnsigned(s.IO(), 2);
    Run16 bad_runs[2] = {{10, 5}, {16, 3}};  // adjacent (end+1 == 16)
    RedisModule_SaveStringBuffer(s.IO(), reinterpret_cast<const char*>(bad_runs), sizeof(bad_runs));
    s.Rewind();
    EXPECT_EQ(RdbLoadBitmap(s.IO(), kBitmapRdbEncVer), nullptr);
  }

  // 6. Unknown container tag rejected
  {
    MockRdbStream s;
    RedisModule_SaveUnsigned(s.IO(), 1);
    RedisModule_SaveUnsigned(s.IO(), 0);
    RedisModule_SaveUnsigned(s.IO(), 1);
    RedisModule_SaveUnsigned(s.IO(), 0);
    RedisModule_SaveUnsigned(s.IO(), 99);  // invalid tag
    s.Rewind();
    EXPECT_EQ(RdbLoadBitmap(s.IO(), kBitmapRdbEncVer), nullptr);
  }

  // 7. Type callbacks: FreeEffortBitmap2, BitmapMemUsage2, CopyBitmap2
  RoaringBitmap bm;
  bm.Add(1);
  bm.Add((3ULL << 32) + 2);
  EXPECT_EQ(FreeEffortBitmap2(nullptr, nullptr), 1U);
  EXPECT_GE(FreeEffortBitmap2(nullptr, &bm), 2U);
  EXPECT_EQ(BitmapMemUsage2(nullptr, nullptr, 0), 0U);
  EXPECT_GT(BitmapMemUsage2(nullptr, &bm, 0), 0U);
  EXPECT_EQ(CopyBitmap2(nullptr, nullptr), nullptr);
  void* cp = CopyBitmap2(nullptr, &bm);
  ASSERT_NE(cp, nullptr);
  EXPECT_EQ(static_cast<RoaringBitmap*>(cp)->Cardinality(), 2U);
  FreeBitmap(cp);
}

TEST_F(BitmapRdbTest, AofRewriteEmitsValidLoadChunksAndReplays) {
  // 1. Empty bitmap emits 1 reset chunk that clears target
  {
    RoaringBitmap empty;
    MockAofStream aof;
    AofRewriteBitmap(aof.IO(), nullptr, &empty);
    ASSERT_EQ(aof.commands.size(), 1U);
    EXPECT_EQ(aof.commands[0].cmdname, "RB.LOADCHUNK");
    ASSERT_EQ(aof.commands[0].args.size(), 2U);

    RoaringBitmap target;
    target.Add(42);
    ASSERT_TRUE(ApplyBitmapChunk(&target, aof.commands[0].args[1].data(), aof.commands[0].args[1].size()));
    EXPECT_TRUE(target.Empty());
  }

  // 2. Large multi-bitset + 64-bit bitmap emits multiple (> 1) chunks and replays identically
  {
    RoaringBitmap large;
    for (uint64_t c = 0; c < 12; c++) {
      for (uint64_t j = 0; j < 4200; j++) {
        large.Add(c * 65536ULL + j * 2);
      }
    }
    large.AddRange(2000000ULL, 2100000ULL);
    large.Add((7ULL << 32) + 99);
    large.Add(UINT64_MAX);

    MockAofStream aof;
    AofRewriteBitmap(aof.IO(), nullptr, &large);
    EXPECT_GE(aof.commands.size(), 2U);

    RoaringBitmap replayed;
    replayed.Add(99999999ULL);  // Must be cleared by chunk 0 reset flag
    for (const auto& cmd : aof.commands) {
      ASSERT_EQ(cmd.cmdname, "RB.LOADCHUNK");
      ASSERT_EQ(cmd.args.size(), 2U);
      ASSERT_TRUE(ApplyBitmapChunk(&replayed, cmd.args[1].data(), cmd.args[1].size()));
    }
    EXPECT_EQ(replayed.Cardinality(), large.Cardinality());
    EXPECT_EQ(BitmapXorCard(large, replayed), 0U);
  }
}
