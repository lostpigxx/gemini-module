extern "C" {
#include "valkeymodule.h"
}
#include "mock_valkeymodule_io.h"

#include <gtest/gtest.h>

#include <cstdint>

#include "bitmap_codec.h"
#include "bitmap_ops.h"
#include "bitmap_type.h"
#include "gemini_alloc.h"
#include "roaring_bitmap.h"

using namespace gemini_bitmap;

class BitmapRdbTest : public ::testing::Test {
 protected:
  void SetUp() override { InstallMockValkeyModuleIO(); }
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
    ValkeyModule_SaveUnsigned(s.IO(), 2);   // num_shards = 2
    ValkeyModule_SaveUnsigned(s.IO(), 5);   // shard 0 high32 = 5
    ValkeyModule_SaveUnsigned(s.IO(), 1);   // n_containers = 1
    ValkeyModule_SaveUnsigned(s.IO(), 0);   // key16 = 0
    ValkeyModule_SaveUnsigned(s.IO(), 0);   // kArray
    ValkeyModule_SaveUnsigned(s.IO(), 1);   // count = 1
    uint16_t v = 1;
    ValkeyModule_SaveStringBuffer(s.IO(), reinterpret_cast<const char*>(&v), sizeof(v));
    ValkeyModule_SaveUnsigned(s.IO(), 5);   // shard 1 high32 = 5 (duplicate/non-increasing!)
    ValkeyModule_SaveUnsigned(s.IO(), 1);
    s.Rewind();
    EXPECT_EQ(RdbLoadBitmap(s.IO(), kBitmapRdbEncVer), nullptr);
  }

  // 2. Non-increasing key16 containers rejected
  {
    MockRdbStream s;
    ValkeyModule_SaveUnsigned(s.IO(), 1);   // num_shards = 1
    ValkeyModule_SaveUnsigned(s.IO(), 0);   // high32 = 0
    ValkeyModule_SaveUnsigned(s.IO(), 2);   // n_containers = 2
    ValkeyModule_SaveUnsigned(s.IO(), 10);  // key16 = 10
    ValkeyModule_SaveUnsigned(s.IO(), 0);   // kArray
    ValkeyModule_SaveUnsigned(s.IO(), 1);
    uint16_t v = 1;
    ValkeyModule_SaveStringBuffer(s.IO(), reinterpret_cast<const char*>(&v), sizeof(v));
    ValkeyModule_SaveUnsigned(s.IO(), 5);   // key16 = 5 (< 10)
    s.Rewind();
    EXPECT_EQ(RdbLoadBitmap(s.IO(), kBitmapRdbEncVer), nullptr);
  }

  // 3. Unsorted Array elements rejected
  {
    MockRdbStream s;
    ValkeyModule_SaveUnsigned(s.IO(), 1);
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), 1);
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), 0);   // kArray
    ValkeyModule_SaveUnsigned(s.IO(), 2);
    uint16_t bad_vals[2] = {50, 10};
    ValkeyModule_SaveStringBuffer(s.IO(), reinterpret_cast<const char*>(bad_vals), sizeof(bad_vals));
    s.Rewind();
    EXPECT_EQ(RdbLoadBitmap(s.IO(), kBitmapRdbEncVer), nullptr);
  }

  // 4. Bitset popcount mismatch rejected
  {
    MockRdbStream s;
    ValkeyModule_SaveUnsigned(s.IO(), 1);
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), 1);
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), 1);   // kBitset
    ValkeyModule_SaveUnsigned(s.IO(), 5000);
    uint64_t words[kBitsetWords] = {};     // actual popcnt = 0 != 5000
    ValkeyModule_SaveStringBuffer(s.IO(), reinterpret_cast<const char*>(words), sizeof(words));
    s.Rewind();
    EXPECT_EQ(RdbLoadBitmap(s.IO(), kBitmapRdbEncVer), nullptr);
  }

  // 5. Overlapping / adjacent RunContainer runs rejected
  {
    MockRdbStream s;
    ValkeyModule_SaveUnsigned(s.IO(), 1);
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), 1);
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), 2);   // kRun
    ValkeyModule_SaveUnsigned(s.IO(), 2);
    Run16 bad_runs[2] = {{10, 5}, {16, 3}};  // adjacent (end+1 == 16)
    ValkeyModule_SaveStringBuffer(s.IO(), reinterpret_cast<const char*>(bad_runs), sizeof(bad_runs));
    s.Rewind();
    EXPECT_EQ(RdbLoadBitmap(s.IO(), kBitmapRdbEncVer), nullptr);
  }

  // 6. Unknown container tag rejected
  {
    MockRdbStream s;
    ValkeyModule_SaveUnsigned(s.IO(), 1);
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), 1);
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), 99);  // invalid tag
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
  EXPECT_EQ(CopyBitmap2(nullptr, nullptr), nullptr);
  void* cp = CopyBitmap2(nullptr, &bm);
  ASSERT_NE(cp, nullptr);
  EXPECT_GT(BitmapMemUsage2(nullptr, cp, 0), 0U);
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

namespace {

void AppendU8(std::string* out, uint8_t v) { out->push_back(static_cast<char>(v)); }
void AppendU16(std::string* out, uint16_t v) {
  out->push_back(static_cast<char>(v & 0xFFU));
  out->push_back(static_cast<char>((v >> 8) & 0xFFU));
}
void AppendU32(std::string* out, uint32_t v) {
  for (int i = 0; i < 4; i++) out->push_back(static_cast<char>((v >> (i * 8)) & 0xFFU));
}
void AppendU64(std::string* out, uint64_t v) {
  AppendU32(out, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
  AppendU32(out, static_cast<uint32_t>(v >> 32));
}

}  // namespace

TEST_F(BitmapRdbTest, DecodeNormalizesFragmentedRunAndSparseBitset) {
  // 1. Wire chunk with 32768 singleton runs (even numbers 0,2,...,65534) -> must normalize to Bitset
  //    and AOF chunking must stay within kMaxAofChunkBytes.
  {
    std::string chunk;
    AppendU32(&chunk, kBitmapWireMagic);
    AppendU8(&chunk, kBitmapWireVersion);
    AppendU8(&chunk, 0x01);  // reset
    AppendU32(&chunk, 0);    // high32 = 0
    AppendU16(&chunk, 0);    // key16 = 0
    AppendU8(&chunk, static_cast<uint8_t>(ContainerType::kRun));
    AppendU16(&chunk, 32768 - 1);
    for (uint32_t i = 0; i < 32768; i++) {
      AppendU16(&chunk, static_cast<uint16_t>(i * 2));
      AppendU16(&chunk, 0);
    }

    RoaringBitmap bm;
    ASSERT_TRUE(ApplyBitmapChunk(&bm, chunk.data(), chunk.size()));
    EXPECT_EQ(bm.Cardinality(), 32768U);
    ASSERT_EQ(bm.LowShard().NumContainers(), 1U);
    EXPECT_EQ(bm.LowShard().ContainerAt(0).type, ContainerType::kBitset);

    auto aof_chunks = EncodeBitmapChunks(bm, kMaxAofChunkBytes);
    ASSERT_FALSE(aof_chunks.empty());
    for (const auto& c : aof_chunks) {
      EXPECT_LE(c.size(), kMaxAofChunkBytes);
    }
  }

  // 2. Wire chunk with 2500 singleton runs (card <= 4096, n_runs > 2048) -> must normalize to Array.
  {
    std::string chunk;
    AppendU32(&chunk, kBitmapWireMagic);
    AppendU8(&chunk, kBitmapWireVersion);
    AppendU8(&chunk, 0x01);
    AppendU32(&chunk, 0);
    AppendU16(&chunk, 0);
    AppendU8(&chunk, static_cast<uint8_t>(ContainerType::kRun));
    AppendU16(&chunk, 2500 - 1);
    for (uint32_t i = 0; i < 2500; i++) {
      AppendU16(&chunk, static_cast<uint16_t>(i * 2));
      AppendU16(&chunk, 0);
    }

    RoaringBitmap bm;
    ASSERT_TRUE(ApplyBitmapChunk(&bm, chunk.data(), chunk.size()));
    EXPECT_EQ(bm.Cardinality(), 2500U);
    ASSERT_EQ(bm.LowShard().NumContainers(), 1U);
    EXPECT_EQ(bm.LowShard().ContainerAt(0).type, ContainerType::kArray);
  }

  // 3. Wire DecodeBitmap with sparse Bitset (card = 100 <= 4096) -> must normalize to Array.
  {
    std::string wire;
    AppendU32(&wire, kBitmapWireMagic);
    AppendU8(&wire, kBitmapWireVersion);
    AppendU32(&wire, 1);  // num_shards
    AppendU32(&wire, 0);  // high32
    AppendU32(&wire, 1);  // n_containers
    AppendU16(&wire, 0);  // key16
    AppendU8(&wire, static_cast<uint8_t>(ContainerType::kBitset));
    AppendU16(&wire, 100 - 1);
    uint64_t words[kBitsetWords] = {};
    for (uint32_t i = 0; i < 100; i++) {
      uint32_t bit = i * 7;
      words[bit >> 6] |= (1ULL << (bit & 63));
    }
    for (size_t i = 0; i < kBitsetWords; i++) AppendU64(&wire, words[i]);

    RoaringBitmap* bm = DecodeBitmap(wire.data(), wire.size());
    ASSERT_NE(bm, nullptr);
    EXPECT_EQ(bm->Cardinality(), 100U);
    ASSERT_EQ(bm->LowShard().NumContainers(), 1U);
    EXPECT_EQ(bm->LowShard().ContainerAt(0).type, ContainerType::kArray);
    DestroyBitmap(bm);
  }

  // 4. RDB LoadContainerRdb with 32768 singleton runs & sparse Bitset -> both normalized.
  {
    MockRdbStream s;
    ValkeyModule_SaveUnsigned(s.IO(), 1);  // num_shards = 1
    ValkeyModule_SaveUnsigned(s.IO(), 0);  // high32 = 0
    ValkeyModule_SaveUnsigned(s.IO(), 2);  // n_containers = 2
    // Container 0: 32768 singleton runs -> Bitset
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), static_cast<uint64_t>(ContainerType::kRun));
    ValkeyModule_SaveUnsigned(s.IO(), 32768);
    std::vector<Run16> runs(32768);
    for (uint32_t i = 0; i < 32768; i++) runs[i] = {static_cast<uint16_t>(i * 2), 0};
    ValkeyModule_SaveStringBuffer(s.IO(), reinterpret_cast<const char*>(runs.data()),
                                 runs.size() * sizeof(Run16));
    // Container 1: sparse Bitset (card = 50) -> Array
    ValkeyModule_SaveUnsigned(s.IO(), 1);
    ValkeyModule_SaveUnsigned(s.IO(), static_cast<uint64_t>(ContainerType::kBitset));
    ValkeyModule_SaveUnsigned(s.IO(), 50);
    uint64_t words[kBitsetWords] = {};
    for (uint32_t i = 0; i < 50; i++) words[0] |= (1ULL << i);
    ValkeyModule_SaveStringBuffer(s.IO(), reinterpret_cast<const char*>(words), sizeof(words));

    s.Rewind();
    void* loaded_ptr = RdbLoadBitmap(s.IO(), kBitmapRdbEncVer);
    ASSERT_NE(loaded_ptr, nullptr);
    auto* loaded = static_cast<RoaringBitmap*>(loaded_ptr);
    EXPECT_EQ(loaded->Cardinality(), 32818U);
    ASSERT_EQ(loaded->LowShard().NumContainers(), 2U);
    EXPECT_EQ(loaded->LowShard().ContainerAt(0).type, ContainerType::kBitset);
    EXPECT_EQ(loaded->LowShard().ContainerAt(1).type, ContainerType::kArray);
    FreeBitmap(loaded);
  }
}

TEST_F(BitmapRdbTest, RejectsEmptyRdbAndOversizedWireHeaderCounts) {
  // 1. Empty RDB (num_shards == 0) rejected to keep RDB/AOF semantics consistent.
  {
    MockRdbStream s;
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    s.Rewind();
    EXPECT_EQ(RdbLoadBitmap(s.IO(), kBitmapRdbEncVer), nullptr);
  }

  // 2. Wire header claiming 1,000,000 shards with tiny payload rejected immediately.
  {
    std::string wire;
    AppendU32(&wire, kBitmapWireMagic);
    AppendU8(&wire, kBitmapWireVersion);
    AppendU32(&wire, 1000000);
    EXPECT_EQ(DecodeBitmap(wire.data(), wire.size()), nullptr);
  }

  // 3. Wire shard header claiming 65536 containers with tiny payload rejected immediately.
  {
    std::string wire;
    AppendU32(&wire, kBitmapWireMagic);
    AppendU8(&wire, kBitmapWireVersion);
    AppendU32(&wire, 1);      // num_shards = 1
    AppendU32(&wire, 0);      // high32 = 0
    AppendU32(&wire, 65536);  // n_containers = 65536
    EXPECT_EQ(DecodeBitmap(wire.data(), wire.size()), nullptr);
  }
}

TEST_F(BitmapRdbTest, OutOfOrderAndDuplicateChunkMergeIsFastAndExact) {
  // Build a reverse-ordered chunk with 5000 single-element containers across shards,
  // plus duplicate (high32, key16) records whose bits must be unioned.
  std::string chunk;
  AppendU32(&chunk, kBitmapWireMagic);
  AppendU8(&chunk, kBitmapWireVersion);
  AppendU8(&chunk, 0x00);  // merge into existing bitmap

  RoaringBitmap expected;
  // Pre-existing data in target bitmap
  RoaringBitmap bm;
  bm.Add(10);
  bm.Add((3ULL << 32) + 7);
  expected.Add(10);
  expected.Add((3ULL << 32) + 7);

  // 5000 reverse-ordered containers in low shard (high32 = 0)
  for (int k = 4999; k >= 0; k--) {
    AppendU32(&chunk, 0);
    AppendU16(&chunk, static_cast<uint16_t>(k));
    AppendU8(&chunk, static_cast<uint8_t>(ContainerType::kArray));
    AppendU16(&chunk, 0);  // count - 1 = 0
    AppendU16(&chunk, 42);
    expected.Add((static_cast<uint64_t>(k) << 16) | 42ULL);
  }
  // Duplicate key (high32 = 0, key16 = 0) with a different element
  AppendU32(&chunk, 0);
  AppendU16(&chunk, 0);
  AppendU8(&chunk, static_cast<uint8_t>(ContainerType::kArray));
  AppendU16(&chunk, 0);
  AppendU16(&chunk, 99);
  expected.Add(99);

  // Reverse-ordered high shards
  for (uint32_t s = 5; s >= 1; s--) {
    AppendU32(&chunk, s);
    AppendU16(&chunk, 1);
    AppendU8(&chunk, static_cast<uint8_t>(ContainerType::kArray));
    AppendU16(&chunk, 0);
    AppendU16(&chunk, static_cast<uint16_t>(s));
    expected.Add((static_cast<uint64_t>(s) << 32) | (1ULL << 16) | s);
  }

  ASSERT_TRUE(ApplyBitmapChunk(&bm, chunk.data(), chunk.size()));
  EXPECT_EQ(bm.Cardinality(), expected.Cardinality());
  EXPECT_EQ(BitmapXorCard(bm, expected), 0U);
}

TEST_F(BitmapRdbTest, IncrementalDefragRespectsBudgetResumesAndHandlesMutations) {
  struct MockBudgetDefragCtx {
    unsigned long cursor = 0;
    int checks_before_stop = 2;
    int checks_in_slice = 0;
    int alloc_calls = 0;
  };

  auto prev_alloc = ValkeyModule_DefragAlloc;
  auto prev_stop = ValkeyModule_DefragShouldStop;
  auto prev_get = ValkeyModule_DefragCursorGet;
  auto prev_set = ValkeyModule_DefragCursorSet;

  ValkeyModule_DefragAlloc = [](ValkeyModuleDefragCtx* ctx, void* ptr) -> void* {
    if (ctx) reinterpret_cast<MockBudgetDefragCtx*>(ctx)->alloc_calls++;
    return Mock_DefragAlloc(ctx, ptr);
  };
  ValkeyModule_DefragShouldStop = [](ValkeyModuleDefragCtx* ctx) -> int {
    auto* c = reinterpret_cast<MockBudgetDefragCtx*>(ctx);
    c->checks_in_slice++;
    return (c->checks_in_slice >= c->checks_before_stop) ? 1 : 0;
  };
  ValkeyModule_DefragCursorGet = [](ValkeyModuleDefragCtx* ctx, unsigned long* out) -> int {
    auto* c = reinterpret_cast<MockBudgetDefragCtx*>(ctx);
    if (c->cursor == 0) return VALKEYMODULE_ERR;
    *out = c->cursor;
    return VALKEYMODULE_OK;
  };
  ValkeyModule_DefragCursorSet = [](ValkeyModuleDefragCtx* ctx, unsigned long cur) -> int {
    auto* c = reinterpret_cast<MockBudgetDefragCtx*>(ctx);
    c->cursor = cur;
    return VALKEYMODULE_OK;
  };

  // Build bitmap with 80 low containers (mixed Array/Bitset/Run) + 200 high shards.
  void* mem = RMAlloc(sizeof(RoaringBitmap));
  auto* bm = new (mem) RoaringBitmap();
  for (uint64_t k = 0; k < 80; k++) {
    uint64_t base = k << 16;
    if (k % 3 == 0) {
      bm->Add(base + 1);
      bm->Add(base + 10);
    } else if (k % 3 == 1) {
      for (uint64_t j = 0; j < 9000; j += 2) bm->Add(base + j);
    } else {
      bm->AddRange(base + 100, base + 5000);
    }
  }
  for (uint64_t s = 1; s <= 200; s++) {
    bm->Add((s << 32) + 5);
    bm->AddRange((s << 32) + 70000, (s << 32) + 70500);
  }

  // Case 1: Time budget expires repeatedly -> yields, saves cursor, resumes to completion,
  // and canonical digest matches before and after.
  MockDigest digest_before, digest_after;
  DigestBitmap(digest_before.Handle(), bm);
  RoaringBitmap* expected = bm->Clone();

  MockBudgetDefragCtx dctx;
  dctx.checks_before_stop = 2;  // Yield every 32 containers
  void* ptr = bm;
  int slices = 0;
  while (true) {
    dctx.checks_in_slice = 0;
    int rc = DefragBitmap(reinterpret_cast<ValkeyModuleDefragCtx*>(&dctx), nullptr, &ptr);
    slices++;
    ASSERT_LT(slices, 100);
    if (rc == 0) break;
    EXPECT_NE(dctx.cursor, 0UL);
  }
  EXPECT_GT(slices, 5);
  bm = static_cast<RoaringBitmap*>(ptr);
  EXPECT_EQ(bm->Cardinality(), expected->Cardinality());
  EXPECT_EQ(BitmapXorCard(*bm, *expected), 0U);
  DigestBitmap(digest_after.Handle(), bm);
  EXPECT_EQ(digest_before.bytes, digest_after.bytes);
  FreeBitmap(expected);

  // Case 2: Delete shards & containers between defrag slices (including around cursor).
  MockBudgetDefragCtx dctx2;
  dctx2.checks_before_stop = 1;  // Yield every 16 containers
  ptr = bm;
  slices = 0;
  bool mutated_low = false;
  bool mutated_high = false;
  while (true) {
    dctx2.checks_in_slice = 0;
    int rc = DefragBitmap(reinterpret_cast<ValkeyModuleDefragCtx*>(&dctx2), nullptr, &ptr);
    bm = static_cast<RoaringBitmap*>(ptr);
    slices++;
    ASSERT_LT(slices, 200);
    if (rc == 0) break;

    if (!mutated_low && slices == 2) {
      // Remove several low containers around where cursor is resuming.
      bm->RemoveRange(20ULL << 16, (50ULL << 16) - 1);
      mutated_low = true;
    }
    if (!mutated_high && slices == 5) {
      // Delete a swath of high shards right across the cursor position and add a new high shard.
      bm->RemoveRange(10ULL << 32, (150ULL << 32) - 1);
      bm->Add((500ULL << 32) + 42);
      mutated_high = true;
    }
  }
  EXPECT_TRUE(mutated_low);
  EXPECT_TRUE(mutated_high);
  EXPECT_TRUE(bm->Contains((500ULL << 32) + 42));
  EXPECT_FALSE(bm->Contains((50ULL << 32) + 5));
  EXPECT_TRUE(bm->Contains((180ULL << 32) + 5));

  // Verify final bitmap digest matches a clean clone.
  RoaringBitmap* clone = bm->Clone();
  MockDigest d_final, d_clone;
  DigestBitmap(d_final.Handle(), bm);
  DigestBitmap(d_clone.Handle(), clone);
  EXPECT_EQ(d_final.bytes, d_clone.bytes);
  FreeBitmap(clone);
  FreeBitmap(bm);

  ValkeyModule_DefragAlloc = prev_alloc;
  ValkeyModule_DefragShouldStop = prev_stop;
  ValkeyModule_DefragCursorGet = prev_get;
  ValkeyModule_DefragCursorSet = prev_set;
}
