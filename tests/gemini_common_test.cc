#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "gemini_alloc.h"
#include "gemini_binary.h"
#include "gemini_chunk_staging.h"
#include "gemini_fuzz_env.h"
#include "gemini_str.h"

namespace {

// ---------------------------------------------------------------------------
// gemini_alloc.h
// ---------------------------------------------------------------------------

TEST(GeminiAllocTest, RawAllocAndTracking) {
  uint64_t before = RMTestAllocCalls().load(std::memory_order_relaxed);
  void* p = RMAlloc(0);
  ASSERT_NE(p, nullptr);
  EXPECT_GE(RMMallocSize(p, 1), 1u);
  p = RMRealloc(p, 64);
  ASSERT_NE(p, nullptr);
  EXPECT_GE(RMMallocSize(p, 64), 64u);
  RMFree(p);

  void* c = RMCalloc(4, sizeof(uint64_t));
  ASSERT_NE(c, nullptr);
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(static_cast<uint64_t*>(c)[i], 0u);
  }
  RMFreeSized(c, 4 * sizeof(uint64_t));

  uint64_t after = RMTestAllocCalls().load(std::memory_order_relaxed);
  EXPECT_EQ(after - before, 3u);
  EXPECT_EQ(RMMallocSize(nullptr, 16), 0u);
}

#ifdef GEMINI_ALLOC_BUDGET
TEST(GeminiAllocTest, AllocationBudgetEnforcementAndReleaseCap) {
  struct ScopedBudget {
    AllocationBudget budget{128, false, 128};
    AllocationBudget* prev = AllocationBudget::active;
    ScopedBudget() { AllocationBudget::active = &budget; }
    ~ScopedBudget() { AllocationBudget::active = prev; }
  };

  ScopedBudget guard;
  void* p1 = RMAlloc(64);
  EXPECT_NE(p1, nullptr);
  EXPECT_EQ(guard.budget.remaining, 64u);
  EXPECT_FALSE(guard.budget.rejected);

  // Exceeding remaining budget fails and sets rejected.
  void* p2 = RMAlloc(100);
  EXPECT_EQ(p2, nullptr);
  if (p2) RMFree(p2);
  EXPECT_TRUE(guard.budget.rejected);
  EXPECT_EQ(guard.budget.remaining, 64u);

  // Overflow in RMCalloc fails and sets rejected.
  guard.budget.rejected = false;
  void* p3 = RMCalloc(SIZE_MAX, 2);
  EXPECT_EQ(p3, nullptr);
  if (p3) RMFree(p3);
  EXPECT_TRUE(guard.budget.rejected);

  // RMReallocSized charges new size and releases old size on success, rolling back on failure.
  guard.budget.rejected = false;
  void* grown = RMReallocSized(p1, 64, 48);
  EXPECT_NE(grown, nullptr);
  if (grown) p1 = grown;
  EXPECT_EQ(guard.budget.remaining, 80u);
  void* too_big = RMReallocSized(p1, 48, 200);
  EXPECT_EQ(too_big, nullptr);
  if (too_big) p1 = too_big;
  EXPECT_TRUE(guard.budget.rejected);
  EXPECT_EQ(guard.budget.remaining, 80u);

  // Releasing more than spent caps at initial limit without becoming SIZE_MAX (unlimited).
  if (p1) RMFreeSized(p1, 1024);
  EXPECT_EQ(guard.budget.remaining, 128u);
  void* p4 = RMAlloc(256);
  EXPECT_EQ(p4, nullptr);
  if (p4) RMFree(p4);
}
#endif

TEST(GeminiAllocTest, ContainersAndTransparentStringMap) {
  gemini::RmVector<int> vec{1, 2, 3};
  vec.push_back(4);
  EXPECT_EQ(vec.size(), 4u);

  gemini::RmMap<int, gemini::RmString> mp;
  mp.emplace(1, gemini::RmString("alpha"));
  mp.emplace(2, gemini::RmString("beta"));
  EXPECT_EQ(mp.at(1), "alpha");

  gemini::RmSet<int> st{3, 1, 2};
  EXPECT_EQ(st.size(), 3u);

  gemini::RmStringMap<int> sm;
  sm.emplace(gemini::RmString("hello"), 42);
  sm.emplace(gemini::RmString("world"), 99);
  auto it = sm.find(std::string_view("hello"));
  ASSERT_NE(it, sm.end());
  EXPECT_EQ(it->second, 42);
}

TEST(GeminiAllocTest, SmallVecInlineSpillAndOps) {
  struct Pair {
    uint64_t a;
    uint64_t b;
    bool operator==(const Pair& o) const { return a == o.a && b == o.b; }
  };

  gemini::RmSmallVec<Pair, 2> v;
  EXPECT_TRUE(v.empty());
  EXPECT_TRUE(v.IsInline());
  EXPECT_EQ(v.HeapBytes(), 0u);

  v.push_back({1, 10});
  v.push_back({2, 20});
  EXPECT_TRUE(v.IsInline());
  EXPECT_EQ(v.size(), 2u);

  // Spill to heap on 3rd element.
  v.push_back({3, 30});
  EXPECT_FALSE(v.IsInline());
  EXPECT_GT(v.HeapBytes(), 0u);
  EXPECT_EQ(v.size(), 3u);

  // Insert in middle and erase range.
  v.insert(v.begin() + 1, {9, 90});
  EXPECT_EQ(v.size(), 4u);
  EXPECT_EQ(v[1], (Pair{9, 90}));

  v.erase(v.begin() + 1);
  EXPECT_EQ(v.size(), 3u);
  EXPECT_EQ(v[1], (Pair{2, 20}));

  // Copy and move semantics.
  gemini::RmSmallVec<Pair, 2> copy(v);
  EXPECT_EQ(copy, v);
  gemini::RmSmallVec<Pair, 2> moved(std::move(copy));
  EXPECT_EQ(moved, v);
  EXPECT_TRUE(copy.empty());
  EXPECT_TRUE(copy.IsInline());

  moved.erase(moved.begin(), moved.begin() + 2);
  ASSERT_EQ(moved.size(), 1u);
  EXPECT_EQ(moved[0], (Pair{3, 30}));
}

// ---------------------------------------------------------------------------
// gemini_str.h
// ---------------------------------------------------------------------------

TEST(GeminiStrTest, EqIgnoreCase) {
  EXPECT_TRUE(gemini::EqIgnoreCase("", ""));
  EXPECT_TRUE(gemini::EqIgnoreCase("LOADCHUNK", "loadchunk"));
  EXPECT_TRUE(gemini::EqIgnoreCase("Valid_From", "VALID_FROM"));
  EXPECT_FALSE(gemini::EqIgnoreCase("abc", "abcd"));
  EXPECT_FALSE(gemini::EqIgnoreCase("abc", "abd"));
  EXPECT_FALSE(gemini::EqIgnoreCase("a_b", "a-b"));
  // Non-ASCII bytes must compare literally without locale folding.
  EXPECT_TRUE(gemini::EqIgnoreCase("\x80\xff", "\x80\xff"));
  EXPECT_FALSE(gemini::EqIgnoreCase("\xc0", "\xe0"));
  static_assert(gemini::EqIgnoreCase("AbC123", "aBc123"));
}

// ---------------------------------------------------------------------------
// gemini_binary.h
// ---------------------------------------------------------------------------

TEST(GeminiBinaryTest, RoundTripFixedAndLittleEndian) {
  std::string buf;
  gemini::BinWriter w(&buf);
  w.WriteRaw("GMXX", 4);
  w.WriteU8(0xAB);
  w.WriteU16(0x1234);
  w.WriteU32(0x12345678u);
  w.WriteI32(-42);
  w.WriteU64(0x0102030405060708ULL);
  w.WriteI64(-987654321012345LL);
  w.WriteDouble(3.141592653589793);
  w.WriteBytes("hello");
  w.WriteVarBytes("world!");

  // Verify explicit little-endian wire encoding for u16.
  EXPECT_EQ(static_cast<uint8_t>(buf[5]), 0x34);
  EXPECT_EQ(static_cast<uint8_t>(buf[6]), 0x12);

  gemini::BinReader r(buf);
  EXPECT_TRUE(r.MatchMagic("GMXX", 4));
  uint8_t u8 = 0;
  uint16_t u16 = 0;
  uint32_t u32 = 0;
  int32_t i32 = 0;
  uint64_t u64 = 0;
  int64_t i64 = 0;
  double dbl = 0.0;
  std::string_view sv;
  std::string_view vsv;
  ASSERT_TRUE(r.ReadU8(&u8));
  ASSERT_TRUE(r.ReadU16(&u16));
  ASSERT_TRUE(r.ReadU32(&u32));
  ASSERT_TRUE(r.ReadI32(&i32));
  ASSERT_TRUE(r.ReadU64(&u64));
  ASSERT_TRUE(r.ReadI64(&i64));
  ASSERT_TRUE(r.ReadDouble(&dbl));
  ASSERT_TRUE(r.ReadBytes(&sv));
  ASSERT_TRUE(r.ReadVarBytes(&vsv));
  EXPECT_TRUE(r.AtEnd());
  EXPECT_FALSE(r.Incomplete());

  EXPECT_EQ(u8, 0xAB);
  EXPECT_EQ(u16, 0x1234);
  EXPECT_EQ(u32, 0x12345678u);
  EXPECT_EQ(i32, -42);
  EXPECT_EQ(u64, 0x0102030405060708ULL);
  EXPECT_EQ(i64, -987654321012345LL);
  EXPECT_DOUBLE_EQ(dbl, 3.141592653589793);
  EXPECT_EQ(sv, "hello");
  EXPECT_EQ(vsv, "world!");
}

TEST(GeminiBinaryTest, VarintCanonicalAndBounds) {
  const uint64_t vals[] = {0, 1, 127, 128, 16383, 16384, (1ULL << 32) - 1, std::numeric_limits<uint64_t>::max()};
  std::string buf;
  gemini::BinWriter w(&buf);
  for (uint64_t v : vals) w.WriteVarint(v);

  gemini::BinReader r(buf);
  for (uint64_t expected : vals) {
    uint64_t got = 0;
    ASSERT_TRUE(r.ReadVarint(&got));
    EXPECT_EQ(got, expected);
  }
  EXPECT_TRUE(r.AtEnd());

  // Non-minimal (overlong) varint rejected without setting Incomplete.
  const uint8_t overlong[] = {0x80, 0x00};
  gemini::BinReader r_over(overlong, sizeof(overlong));
  uint64_t out = 0;
  EXPECT_FALSE(r_over.ReadVarint(&out));
  EXPECT_FALSE(r_over.Incomplete());

  // 64-bit overflow varint (10th byte = 0x02) rejected.
  const uint8_t overflow[10] = {0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x02};
  gemini::BinReader r_ovf(overflow, sizeof(overflow));
  EXPECT_FALSE(r_ovf.ReadVarint(&out));
  EXPECT_FALSE(r_ovf.Incomplete());

  // Truncated varint sets Incomplete.
  const uint8_t trunc[] = {0x80};
  gemini::BinReader r_tr(trunc, sizeof(trunc));
  EXPECT_FALSE(r_tr.ReadVarint(&out));
  EXPECT_TRUE(r_tr.Incomplete());
}

TEST(GeminiBinaryTest, BoundsAndStreamingIncompleteDistinction) {
  std::string buf;
  gemini::BinWriter w(&buf);
  w.WriteU32(100);  // claims 100 bytes follow, only 3 actually present
  w.WriteRaw("abc", 3);

  // Exceeding max_len fails immediately WITHOUT Incomplete().
  {
    gemini::BinReader r(buf);
    gemini::RmString out;
    EXPECT_FALSE(r.ReadLengthPrefixed(&out, 10));
    EXPECT_FALSE(r.Incomplete());
  }
  // Within max_len but insufficient bytes fails WITH Incomplete().
  {
    gemini::BinReader r(buf);
    gemini::RmString out;
    EXPECT_FALSE(r.ReadLengthPrefixed(&out, 1024));
    EXPECT_TRUE(r.Incomplete());
  }
}

TEST(GeminiBinaryTest, SplitIntoChunksEdgeCases) {
  auto empty_views = gemini::SplitIntoChunkViews("", 16);
  ASSERT_EQ(empty_views.size(), 1u);
  EXPECT_TRUE(empty_views[0].empty());

  auto zero_size = gemini::SplitIntoChunks("abcdef", 0);
  ASSERT_EQ(zero_size.size(), 1u);
  EXPECT_EQ(zero_size[0], "abcdef");

  auto split = gemini::SplitIntoChunks("abcdefghij", 4);
  ASSERT_EQ(split.size(), 3u);
  EXPECT_EQ(split[0], "abcd");
  EXPECT_EQ(split[1], "efgh");
  EXPECT_EQ(split[2], "ij");
}

// ---------------------------------------------------------------------------
// gemini_chunk_staging.h
// ---------------------------------------------------------------------------

TEST(GeminiChunkStagingTest, BasicMultiChunkAndLifecycleEvents) {
  gemini::ChunkStagingOptions opts;
  opts.max_total_bytes = 1024;
  opts.ttl_ms = 60000;
  opts.allow_exact_chunk0_retry = true;
  opts.erase_on_out_of_order = false;
  gemini::ChunkStagingTable<> tbl(opts);

  // Single-chunk fast path never enters map.
  auto single = tbl.Feed({0, 10, "k0", 0, 1, "hello", 1000});
  EXPECT_EQ(single.status, gemini::ChunkStageStatus::kComplete);
  EXPECT_EQ(single.completed.buffer, "hello");
  EXPECT_EQ(tbl.Size(), 0u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);

  // Multi-chunk interactive transfer owned by client 10.
  EXPECT_EQ(tbl.Feed({0, 10, "k1", 0, 2, "part1-", 1000}).status, gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.Size(), 1u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 6u);

  // Another client cannot hijack key-scoped transfer.
  EXPECT_EQ(tbl.Feed({0, 20, "k1", 0, 2, "part1-", 1001}).status, gemini::ChunkStageStatus::kOwnedByOther);

  // Same client exact chunk-0 retry is idempotent.
  EXPECT_EQ(tbl.Feed({0, 10, "k1", 0, 2, "part1-", 1005}).status, gemini::ChunkStageStatus::kDuplicateRetry);

  // Out-of-order with erase_on_out_of_order=false preserves staged entry.
  EXPECT_EQ(tbl.Feed({0, 10, "k1", 1, 3, "part2", 1006}).status, gemini::ChunkStageStatus::kOutOfOrder);
  EXPECT_EQ(tbl.Size(), 1u);

  // SWAPDB 0 <-> 2 moves staging to DB 2.
  tbl.SwapDb(0, 2);
  EXPECT_EQ(tbl.Feed({0, 10, "k1", 1, 2, "part2", 1007}).status, gemini::ChunkStageStatus::kOutOfOrder);
  auto done = tbl.Feed({2, 10, "k1", 1, 2, "part2", 1008});
  EXPECT_EQ(done.status, gemini::ChunkStageStatus::kComplete);
  EXPECT_EQ(done.completed.buffer, "part1-part2");
  EXPECT_EQ(tbl.Size(), 0u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);

  // Conflicting chunk 0 aborts and releases budget.
  EXPECT_EQ(tbl.Feed({0, 10, "k2", 0, 2, "aaa", 2000}).status, gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.Feed({0, 10, "k2", 0, 2, "bbb", 2001}).status, gemini::ChunkStageStatus::kConflict);
  EXPECT_EQ(tbl.Size(), 0u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);
}

TEST(GeminiChunkStagingTest, BudgetTtlClientDisconnectAndSlotRanges) {
  gemini::ChunkStagingOptions opts;
  opts.max_total_bytes = 10;
  opts.max_entries = 2;
  opts.ttl_ms = 60000;
  opts.client_scoped_keys = true;
  opts.erase_on_out_of_order = true;
  gemini::ChunkStagingTable<> tbl(opts);

  // Client-scoped isolation: client 1 and client 2 can stage same key concurrently.
  EXPECT_EQ(tbl.Feed({0, 1, "same", 0, 2, "12345", 1000}).status, gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.Feed({0, 2, "same", 0, 2, "67890", 1000}).status, gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 10u);

  // Exceeding max_entries rejected.
  EXPECT_EQ(tbl.Feed({0, 3, "other", 0, 2, "x", 1000}).status, gemini::ChunkStageStatus::kBudgetExceeded);

  // Client 1 disconnects -> releases its bytes & slot.
  EXPECT_EQ(tbl.ClearClient(1), 1u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 5u);

  // Max entries cap tested with small payloads.
  EXPECT_EQ(tbl.Feed({0, 3, "k3", 0, 2, "ab", 1000}).status, gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.Feed({0, 4, "k4", 0, 2, "c", 1000}).status, gemini::ChunkStageStatus::kTooManyKeys);

  // TTL expiration evicts interactive entries after 60s, but preserves replay entries (owner == 0).
  EXPECT_EQ(tbl.Feed({0, 0, "replay_a", 0, 2, "zzzzzzzzzzzzzzz", 1000}).status, gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.Feed({0, 0, "replay_b", 0, 2, "yyyyyyyyyyyyyyy", 1000}).status, gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.EvictExpired(62000, /*interactive_only=*/true), 2u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);
  EXPECT_EQ(tbl.ReplayCount(), 2u);

  // Slot-range cleanup only clears matching replay keys.
  const gemini::ChunkSlotRange range{100, 100};
  auto slot_fn = [](std::string_view k) { return k == "replay_a" ? 100 : 200; };
  EXPECT_EQ(tbl.ClearSlotRanges(&range, 1, slot_fn), 1u);
  EXPECT_EQ(tbl.ReplayCount(), 1u);

  // ClearReplay clears remaining replay keys on LOADING_ENDED / FAILED.
  EXPECT_EQ(tbl.ClearReplay(), 1u);
  EXPECT_EQ(tbl.Size(), 0u);
}

TEST(GeminiChunkStagingTest, StreamingCallbackMode) {
  struct Accumulator {
    std::string collected;
  };
  gemini::ChunkStagingTable<Accumulator> tbl;

  auto feed_cb = [](Accumulator& acc, std::string_view chunk) {
    if (chunk == "BAD") return false;
    acc.collected.append(chunk.data(), chunk.size());
    return true;
  };

  gemini::ChunkStageRequest r0{0, 0, "stream_k", 0, 2, "first-", 100, /*buffer_payload=*/false};
  auto res0 = tbl.Feed(r0, feed_cb);
  EXPECT_EQ(res0.status, gemini::ChunkStageStatus::kIncomplete);

  gemini::ChunkStageRequest r1{0, 0, "stream_k", 1, 2, "second", 101, /*buffer_payload=*/false};
  auto res1 = tbl.Feed(r1, feed_cb);
  EXPECT_EQ(res1.status, gemini::ChunkStageStatus::kComplete);
  EXPECT_TRUE(res1.completed.buffer.empty());
  EXPECT_EQ(res1.completed.extra.collected, "first-second");

  // Callback failure aborts and erases stage.
  EXPECT_EQ(tbl.Feed({0, 0, "bad_k", 0, 2, "ok", 100, false}, feed_cb).status, gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.Feed({0, 0, "bad_k", 1, 2, "BAD", 101, false}, feed_cb).status,
            gemini::ChunkStageStatus::kCallbackFailed);
  EXPECT_EQ(tbl.Size(), 0u);
}

TEST(GeminiChunkStagingTest, OutOfOrderContinuationPreservesRecoverableStageNearBudgetCap) {
  gemini::ChunkStagingOptions opts;
  opts.max_total_bytes = 10;
  opts.ttl_ms = 60000;
  opts.client_scoped_keys = false;
  opts.allow_exact_chunk0_retry = true;
  opts.erase_on_out_of_order = false;
  gemini::ChunkStagingTable<> tbl(opts);

  // Stage 8 bytes at index 0 of 2.
  EXPECT_EQ(tbl.Feed({0, 42, "g", 0, 2, "12345678", 1000}).status, gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.Size(), 1u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 8u);

  // An out-of-order continuation (index 1 of 3) whose 3 bytes would exceed the 10-byte cap
  // must return kOutOfOrder and preserve the staged 8 bytes.
  EXPECT_EQ(tbl.Feed({0, 42, "g", 1, 3, "xxx", 1001}).status, gemini::ChunkStageStatus::kOutOfOrder);
  EXPECT_EQ(tbl.Size(), 1u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 8u);

  // The valid 2-byte tail (index 1 of 2) still completes and releases the budget.
  auto done = tbl.Feed({0, 42, "g", 1, 2, "90", 1002});
  EXPECT_EQ(done.status, gemini::ChunkStageStatus::kComplete);
  EXPECT_EQ(done.completed.buffer, "1234567890");
  EXPECT_EQ(tbl.Size(), 0u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);
}

TEST(GeminiChunkStagingTest, ConflictCancelsStageEvenWhenPrecheckWouldFail) {
  gemini::ChunkStagingOptions opts;
  opts.max_total_bytes = 1024;
  opts.ttl_ms = 60000;
  opts.client_scoped_keys = false;
  opts.allow_exact_chunk0_retry = true;
  opts.erase_on_out_of_order = false;
  gemini::ChunkStagingTable<> tbl(opts);

  bool key_is_foreign = false;
  auto precheck = [&]() { return !key_is_foreign; };

  // Start upload A while key is absent/valid.
  EXPECT_EQ(tbl.FeedWithPrecheck({0, 7, "g", 0, 2, "AAAA", 1000}, precheck).status,
            gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.Size(), 1u);

  // Key temporarily becomes a foreign type; conflicting chunk 0 of upload B must still cancel A.
  key_is_foreign = true;
  EXPECT_EQ(tbl.FeedWithPrecheck({0, 7, "g", 0, 2, "BBBB", 1001}, precheck).status,
            gemini::ChunkStageStatus::kConflict);
  EXPECT_EQ(tbl.Size(), 0u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);

  // Even after the foreign key is removed, upload B's tail cannot attach to A.
  key_is_foreign = false;
  EXPECT_EQ(tbl.FeedWithPrecheck({0, 7, "g", 1, 2, "tail", 1002}, precheck).status,
            gemini::ChunkStageStatus::kOutOfOrder);

  // A fresh multi-chunk start on a foreign key still fails precheck without staging.
  key_is_foreign = true;
  EXPECT_EQ(tbl.FeedWithPrecheck({0, 7, "g", 0, 2, "CCCC", 1003}, precheck).status,
            gemini::ChunkStageStatus::kPrecheckFailed);
  EXPECT_EQ(tbl.Size(), 0u);
}

// ---------------------------------------------------------------------------
// gemini_fuzz_env.h
// ---------------------------------------------------------------------------

TEST(GeminiFuzzEnvTest, ParseStrictU64) {
  uint64_t val = 0;
  EXPECT_TRUE(gemini::ParseStrictU64("0", val));
  EXPECT_EQ(val, 0u);
  EXPECT_TRUE(gemini::ParseStrictU64("42", val));
  EXPECT_EQ(val, 42u);
  EXPECT_TRUE(gemini::ParseStrictU64("18446744073709551615", val));
  EXPECT_EQ(val, std::numeric_limits<uint64_t>::max());

  EXPECT_FALSE(gemini::ParseStrictU64("", val));
  EXPECT_FALSE(gemini::ParseStrictU64("typo", val));
  EXPECT_FALSE(gemini::ParseStrictU64("-1", val));
  EXPECT_FALSE(gemini::ParseStrictU64("+1", val));
  EXPECT_FALSE(gemini::ParseStrictU64(" 10", val));
  EXPECT_FALSE(gemini::ParseStrictU64("10 ", val));
  EXPECT_FALSE(gemini::ParseStrictU64("10abc", val));
  EXPECT_FALSE(gemini::ParseStrictU64("18446744073709551616", val));
  EXPECT_FALSE(gemini::ParseStrictU64("99999999999999999999999999", val));
}

TEST(GeminiFuzzEnvTest, ReadEnvU64Validation) {
  constexpr const char* kVar = "GEMINI_COMMON_TEST_FUZZ_U64";
  unsetenv(kVar);

  uint64_t out = 0;
  std::string err;
  EXPECT_TRUE(gemini::ReadEnvU64(kVar, 777, out, err, 1));
  EXPECT_EQ(out, 777u);

  setenv(kVar, "250", 1);
  EXPECT_TRUE(gemini::ReadEnvU64(kVar, 777, out, err, 1));
  EXPECT_EQ(out, 250u);

  for (const char* bad : {"", "typo", "-1", "12x", "18446744073709551616", "0"}) {
    setenv(kVar, bad, 1);
    err.clear();
    EXPECT_FALSE(gemini::ReadEnvU64(kVar, 777, out, err, 1)) << "bad=" << bad;
    EXPECT_NE(err.find(kVar), std::string::npos) << "err=" << err;
  }

  // Zero is allowed when min_value == 0 (e.g. fuzz seed).
  setenv(kVar, "0", 1);
  EXPECT_TRUE(gemini::ReadEnvU64(kVar, 777, out, err, 0));
  EXPECT_EQ(out, 0u);

  unsetenv(kVar);
}

}  // namespace
