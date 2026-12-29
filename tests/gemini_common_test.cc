#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "gemini_alloc.h"
#include "gemini_binary.h"
#include "gemini_chunk_staging.h"
#include "gemini_fuzz_env.h"
#include "gemini_str.h"

namespace {

struct CountingRelocator {
  size_t calls = 0;
  size_t relocated = 0;

  static void* Fn(void* ctx, void* ptr) {
    auto* self = static_cast<CountingRelocator*>(ctx);
    ++self->calls;
    if (!ptr) return nullptr;
    size_t sz = RMMallocSize(ptr, 1);
    void* np = RMAlloc(sz);
    if (!np) return nullptr;
    std::memcpy(np, ptr, sz);
    RMFree(ptr);
    ++self->relocated;
    return np;
  }
};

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

TEST(GeminiChunkStagingTest, BoundsAndThreeChunkSequence) {
  gemini::ChunkStagingOptions opts;
  opts.max_total_bytes = 100;
  opts.ttl_ms = 1000;
  opts.erase_on_out_of_order = true;
  gemini::ChunkStagingTable<> tbl(opts);

  EXPECT_EQ(tbl.Feed({0, 1, "k", 0, 2, "ab", 100}).status, gemini::ChunkStageStatus::kIncomplete);

  // Invalid bounds return kOutOfOrder without evicting existing stages or invoking precheck.
  int precheck_calls = 0;
  auto precheck = [&]() {
    ++precheck_calls;
    return false;
  };
  EXPECT_EQ(tbl.FeedWithPrecheck({0, 1, "k", 0, 0, "x", 2000}, precheck).status, gemini::ChunkStageStatus::kOutOfOrder);
  EXPECT_EQ(tbl.FeedWithPrecheck({0, 1, "k", -1, 2, "x", 2000}, precheck).status,
            gemini::ChunkStageStatus::kOutOfOrder);
  EXPECT_EQ(tbl.FeedWithPrecheck({0, 1, "k", 2, 2, "x", 2000}, precheck).status, gemini::ChunkStageStatus::kOutOfOrder);
  EXPECT_EQ(precheck_calls, 0);
  EXPECT_EQ(tbl.Size(), 1u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 2u);

  // Single-chunk transfer does not invoke precheck.
  auto single = tbl.FeedWithPrecheck({0, 1, "solo", 0, 1, "ok", 101}, precheck);
  EXPECT_EQ(single.status, gemini::ChunkStageStatus::kComplete);
  EXPECT_EQ(single.completed.buffer, "ok");
  EXPECT_EQ(precheck_calls, 0);

  // Three-chunk sequence completes only on chunk 2 and frees all bytes.
  EXPECT_EQ(tbl.Feed({0, 2, "m", 0, 3, "aa", 100}).status, gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.Feed({0, 2, "m", 1, 3, "bbb", 101}).status, gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 7u);
  auto done = tbl.Feed({0, 2, "m", 2, 3, "cccc", 102});
  EXPECT_EQ(done.status, gemini::ChunkStageStatus::kComplete);
  EXPECT_EQ(done.completed.buffer, "aabbbcccc");
  EXPECT_EQ(tbl.Size(), 1u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 2u);

  // With erase_on_out_of_order=true, a next_idx mismatch from the same owner with matching
  // total_chunks erases the owned entry and releases its interactive bytes.
  EXPECT_EQ(tbl.Feed({0, 3, "ooo", 0, 3, "head", 103}).status, gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.Size(), 2u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 6u);
  EXPECT_EQ(tbl.Feed({0, 3, "ooo", 2, 3, "skip", 104}).status, gemini::ChunkStageStatus::kOutOfOrder);
  EXPECT_EQ(tbl.Size(), 1u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 2u);
}

TEST(GeminiChunkStagingTest, Chunk0ReplacementAndExactRetryBoundaries) {
  // Without allow_exact_chunk0_retry, chunk 0 replaces the owned entry and credits its old bytes.
  {
    gemini::ChunkStagingOptions opts;
    opts.max_total_bytes = 8;
    opts.max_entries = 1;
    opts.ttl_ms = 1000;
    opts.client_scoped_keys = false;
    opts.allow_exact_chunk0_retry = false;
    gemini::ChunkStagingTable<> tbl(opts);

    EXPECT_EQ(tbl.Feed({0, 5, "k", 0, 2, "123456", 100}).status, gemini::ChunkStageStatus::kIncomplete);
    EXPECT_EQ(tbl.TotalInteractiveBytes(), 6u);

    // Fits only after subtracting the replaced 6-byte entry, and does not trip max_entries=1.
    EXPECT_EQ(tbl.Feed({0, 5, "k", 0, 2, "ABCDEFGH", 101}).status, gemini::ChunkStageStatus::kIncomplete);
    EXPECT_EQ(tbl.Size(), 1u);
    EXPECT_EQ(tbl.TotalInteractiveBytes(), 8u);

    // Single-chunk replacement completes and clears the prior multi-chunk stage.
    auto replaced = tbl.Feed({0, 5, "k", 0, 1, "done", 102});
    EXPECT_EQ(replaced.status, gemini::ChunkStageStatus::kComplete);
    EXPECT_EQ(replaced.completed.buffer, "done");
    EXPECT_EQ(tbl.Size(), 0u);
    EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);

    // Replacing chunk 0 with an oversized payload erases the existing stage and returns kBudgetExceeded.
    EXPECT_EQ(tbl.Feed({0, 5, "k", 0, 2, "1234", 103}).status, gemini::ChunkStageStatus::kIncomplete);
    EXPECT_EQ(tbl.Feed({0, 5, "k", 0, 2, "123456789", 104}).status, gemini::ChunkStageStatus::kBudgetExceeded);
    EXPECT_EQ(tbl.Size(), 0u);
    EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);

    // An in-order continuation chunk whose payload fits individually (5 <= 8) but pushes
    // staged + payload (6 + 5 > 8) over max_total_bytes must NOT credit old bytes; it returns
    // kBudgetExceeded and erases the owned stage.
    EXPECT_EQ(tbl.Feed({0, 5, "k", 0, 2, "123456", 105}).status, gemini::ChunkStageStatus::kIncomplete);
    EXPECT_EQ(tbl.TotalInteractiveBytes(), 6u);
    EXPECT_EQ(tbl.Feed({0, 5, "k", 1, 2, "abcde", 106}).status, gemini::ChunkStageStatus::kBudgetExceeded);
    EXPECT_EQ(tbl.Size(), 0u);
    EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);
  }

  // With allow_exact_chunk0_retry, exact retry refreshes TTL without invoking precheck,
  // and a single-chunk chunk 0 conflicts with an in-flight multi-chunk transfer.
  {
    gemini::ChunkStagingOptions opts;
    opts.max_total_bytes = 100;
    opts.ttl_ms = 1000;
    opts.client_scoped_keys = false;
    opts.allow_exact_chunk0_retry = true;
    gemini::ChunkStagingTable<> tbl(opts);

    int precheck_calls = 0;
    auto precheck = [&]() {
      ++precheck_calls;
      return false;
    };

    EXPECT_EQ(tbl.Feed({0, 7, "k", 0, 2, "head", 1000}).status, gemini::ChunkStageStatus::kIncomplete);
    EXPECT_EQ(tbl.FeedWithPrecheck({0, 7, "k", 0, 2, "head", 1800}, precheck).status,
              gemini::ChunkStageStatus::kDuplicateRetry);
    EXPECT_EQ(precheck_calls, 0);

    // Exact ttl_ms boundary from refreshed timestamp (1800) survives (would have expired from 1000).
    EXPECT_EQ(tbl.EvictExpired(2800, true), 0u);
    EXPECT_EQ(tbl.Size(), 1u);
    EXPECT_EQ(tbl.EvictExpired(2801, true), 1u);
    EXPECT_EQ(tbl.Size(), 0u);
    EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);

    // Single-chunk arriving during an owned multi-chunk transfer returns kConflict and erases it.
    EXPECT_EQ(tbl.Feed({0, 7, "k", 0, 2, "head", 1900}).status, gemini::ChunkStageStatus::kIncomplete);
    EXPECT_EQ(tbl.Feed({0, 7, "k", 0, 1, "solo", 2000}).status, gemini::ChunkStageStatus::kConflict);
    EXPECT_EQ(tbl.Size(), 0u);
    EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);

    // Fresh stage evicted only after age > ttl_ms when an interactive request arrives.
    EXPECT_EQ(tbl.Feed({0, 7, "k", 0, 2, "head", 1000}).status, gemini::ChunkStageStatus::kIncomplete);
    EXPECT_EQ(tbl.Feed({0, 0, "r", 0, 2, "rep", 5000}).status, gemini::ChunkStageStatus::kIncomplete);
    EXPECT_EQ(tbl.Size(), 2u);  // Replay feed does not evict stale interactive entries.
    EXPECT_EQ(tbl.Feed({0, 8, "other", 0, 1, "ok", 2001}).status, gemini::ChunkStageStatus::kComplete);
    EXPECT_EQ(tbl.Size(), 1u);
    EXPECT_EQ(tbl.ReplayCount(), 1u);
    EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);
  }
}

TEST(GeminiChunkStagingTest, ReplayAndStreamingFailureBoundaries) {
  gemini::ChunkStagingOptions opts;
  opts.max_total_bytes = 4;
  opts.max_entries = 1;
  opts.ttl_ms = 0;
  opts.client_scoped_keys = false;
  opts.erase_on_out_of_order = true;
  gemini::ChunkStagingTable<> tbl(opts);

  // Interactive entry cannot be erased by a replay out-of-order continuation.
  EXPECT_EQ(tbl.Feed({0, 10, "k", 0, 2, "ab", 100}).status, gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.Feed({0, 0, "k", 1, 2, "cd", 101}).status, gemini::ChunkStageStatus::kOutOfOrder);
  EXPECT_EQ(tbl.Size(), 1u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 2u);

  // Replay chunk 0 replaces the interactive entry and releases its interactive byte count.
  EXPECT_EQ(tbl.Feed({0, 0, "k", 0, 2, "replay-data", 102}).status, gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);
  EXPECT_EQ(tbl.ReplayCount(), 1u);

  // Interactive request cannot hijack a replay entry.
  EXPECT_EQ(tbl.Feed({0, 10, "k", 0, 2, "ab", 103}).status, gemini::ChunkStageStatus::kOwnedByOther);
  EXPECT_EQ(tbl.ReplayCount(), 1u);

  // Streaming callback failure on single-chunk erases the prior entry.
  auto fail_cb = [](std::monostate&, std::string_view) { return false; };
  EXPECT_EQ(tbl.Feed({0, 0, "k", 0, 1, "bad", 104, /*buffer_payload=*/false}, fail_cb).status,
            gemini::ChunkStageStatus::kCallbackFailed);
  EXPECT_EQ(tbl.Size(), 0u);

  // Streaming callback failure on multi-chunk chunk 0 does not insert or account bytes.
  EXPECT_EQ(tbl.Feed({0, 10, "s", 0, 2, "toolarge", 105, /*buffer_payload=*/false}, fail_cb).status,
            gemini::ChunkStageStatus::kCallbackFailed);
  EXPECT_EQ(tbl.Size(), 0u);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);

  // Interactive streaming mode bypasses byte budget (still checks max_entries).
  auto ok_cb = [](std::monostate&, std::string_view) { return true; };
  EXPECT_EQ(tbl.Feed({0, 10, "s", 0, 2, "exceeds-4-bytes", 106, /*buffer_payload=*/false}, ok_cb).status,
            gemini::ChunkStageStatus::kIncomplete);
  EXPECT_EQ(tbl.TotalInteractiveBytes(), 0u);
  EXPECT_EQ(tbl.Feed({0, 11, "s2", 0, 2, "x", 107, /*buffer_payload=*/false}, ok_cb).status,
            gemini::ChunkStageStatus::kTooManyKeys);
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

// ---------------------------------------------------------------------------
// gemini_defrag_containers.h
// ---------------------------------------------------------------------------

TEST(GeminiDefragContainersTest, DefragStringSsoHeapAliasingAndRelocation) {
  gemini::DefragString s;
  EXPECT_TRUE(s.empty());
  EXPECT_FALSE(s.IsHeap());
  EXPECT_EQ(s.HeapBytes(), 0u);
  EXPECT_STREQ(s.c_str(), "");

  // Inline SSO up to 15 bytes.
  s = "0123456789abcde";
  EXPECT_EQ(s.size(), 15u);
  EXPECT_FALSE(s.IsHeap());
  EXPECT_EQ(s, "0123456789abcde");

  // Spill to heap on 16th byte.
  s.push_back('f');
  EXPECT_TRUE(s.IsHeap());
  EXPECT_GT(s.HeapBytes(), 0u);
  EXPECT_EQ(s, "0123456789abcdef");

  // Self-aliasing assign and append.
  s.assign(s.data() + 2, 10);
  EXPECT_EQ(s, "23456789ab");
  s.append(s.View());
  EXPECT_EQ(s, "23456789ab23456789ab");
  EXPECT_TRUE(s.IsHeap());

  const char* old_ptr = s.data();
  CountingRelocator rel;
  s.Defrag(&CountingRelocator::Fn, &rel);
  EXPECT_EQ(rel.relocated, 1u);
  EXPECT_NE(s.data(), old_ptr);
  EXPECT_EQ(s, "23456789ab23456789ab");

  // shrink_to_fit back to inline SSO.
  s = "short";
  s.shrink_to_fit();
  EXPECT_FALSE(s.IsHeap());
  EXPECT_EQ(s.HeapBytes(), 0u);
  EXPECT_EQ(s, "short");
}

TEST(GeminiDefragContainersTest, DefragVectorAndSmallVecRelocation) {
  gemini::DefragVector<gemini::DefragString> vec;
  for (int i = 0; i < 64; ++i) {
    vec.emplace_back("long_payload_string_value_" + std::to_string(i));
  }
  vec.push_back(vec[0]);  // Self-referential push_back across potential reallocation
  EXPECT_EQ(vec.back(), vec[0]);

  const void* old_buf = vec.data();
  CountingRelocator rel;
  vec.Defrag(&CountingRelocator::Fn, &rel);
  EXPECT_GE(rel.relocated, 66u);  // 65 heap strings + 1 vector buffer
  EXPECT_NE(vec.data(), old_buf);
  for (int i = 0; i < 64; ++i) {
    EXPECT_EQ(vec[static_cast<size_t>(i)], "long_payload_string_value_" + std::to_string(i));
  }
  EXPECT_EQ(vec[64], vec[0]);

  // RmSmallVec inline -> heap -> Defrag -> copy/move.
  gemini::RmSmallVec<uint64_t, 2> sv;
  sv.push_back(1);
  sv.push_back(2);
  EXPECT_TRUE(sv.IsInline());
  sv.push_back(3);
  sv.push_back(4);
  EXPECT_FALSE(sv.IsInline());
  const void* old_sv = sv.data();
  rel = {};
  sv.Defrag(&CountingRelocator::Fn, &rel);
  EXPECT_EQ(rel.relocated, 1u);
  EXPECT_NE(sv.data(), old_sv);
  EXPECT_EQ(sv.size(), 4u);
  EXPECT_EQ(sv[0], 1u);
  EXPECT_EQ(sv[3], 4u);
}

TEST(GeminiDefragContainersTest, DefragHashMapAndSetDifferentialAndRelocation) {
  gemini::DefragStringMap<gemini::DefragString> hm;
  std::unordered_map<std::string, std::string> ref;
  std::mt19937_64 rng(0xC0FFEE1234ULL);

  for (int step = 0; step < 3000; ++step) {
    int op = static_cast<int>(rng() % 10);
    std::string k = "key_long_prefix_" + std::to_string(rng() % 200);
    if (op < 5) {
      std::string v = "val_long_payload_" + std::to_string(step);
      auto [it, ins] = hm.try_emplace(gemini::DefragString(k), gemini::DefragString(v));
      auto [rit, rins] = ref.try_emplace(k, v);
      EXPECT_EQ(ins, rins);
      if (!ins) {
        it->second = v;
        rit->second = v;
      }
    } else if (op < 8) {
      EXPECT_EQ(hm.erase(std::string_view(k)), ref.erase(k));
    } else if (op == 8) {
      // Test iterator-safe erase during traversal.
      for (auto it = hm.begin(); it != hm.end();) {
        if (it->first.size() > 0 && (it->first.back() - '0') % 3 == 0) {
          ref.erase(std::string(it->first.View()));
          it = hm.erase(it);
        } else {
          ++it;
        }
      }
    } else {
      CountingRelocator rel;
      hm.Defrag(&CountingRelocator::Fn, &rel);
      if (!hm.empty()) {
        EXPECT_GT(rel.relocated, 0u);
      }
    }
    ASSERT_EQ(hm.size(), ref.size());
  }

  for (const auto& [k, v] : ref) {
    auto it = hm.find(std::string_view(k));
    ASSERT_NE(it, hm.end());
    EXPECT_EQ(it->second, v);
  }

  // DefragHashSet differential + defrag.
  gemini::DefragStringSet hs;
  std::unordered_set<std::string> sref;
  for (int i = 0; i < 500; ++i) {
    std::string k = "dep_identifier_long_" + std::to_string(rng() % 120);
    if (rng() % 3 != 0) {
      EXPECT_EQ(hs.insert(gemini::DefragString(k)).second, sref.insert(k).second);
    } else {
      EXPECT_EQ(hs.erase(std::string_view(k)), sref.erase(k));
    }
  }
  CountingRelocator rel;
  hs.Defrag(&CountingRelocator::Fn, &rel);
  EXPECT_GT(rel.relocated, 0u);
  EXPECT_EQ(hs.size(), sref.size());
  for (const auto& k : sref) EXPECT_TRUE(hs.contains(std::string_view(k)));
}

TEST(GeminiDefragContainersTest, DefragBTreeMapDifferentialAndRelocation) {
  gemini::DefragBTreeMap<gemini::DefragString, gemini::DefragString> bt;
  std::map<std::string, std::string> ref;
  std::mt19937_64 rng(0xBEEF5678ULL);

  auto verify_all = [&]() {
    ASSERT_EQ(bt.size(), ref.size());
    auto bit = bt.begin();
    auto rit = ref.begin();
    for (; rit != ref.end(); ++bit, ++rit) {
      ASSERT_NE(bit, bt.end());
      EXPECT_EQ(bit->first, rit->first);
      EXPECT_EQ(bit->second, rit->second);
    }
    EXPECT_EQ(bit, bt.end());

    // Verify reverse iteration matches.
    auto rbit = bt.rbegin();
    auto rrit = ref.rbegin();
    for (; rrit != ref.rend(); ++rbit, ++rrit) {
      ASSERT_NE(rbit, bt.rend());
      EXPECT_EQ(rbit->first, rrit->first);
      EXPECT_EQ(rbit->second, rrit->second);
    }
    EXPECT_EQ(rbit, bt.rend());
  };

  for (int step = 0; step < 4000; ++step) {
    int op = static_cast<int>(rng() % 20);
    int id = static_cast<int>(rng() % 300);
    char kbuf[32];
    std::snprintf(kbuf, sizeof(kbuf), "btree_key_%06d_long", id);
    std::string k(kbuf);

    if (op < 10) {
      std::string v = "btree_value_payload_" + std::to_string(step);
      auto [it, ins] = bt.try_emplace(gemini::DefragString(k), gemini::DefragString(v));
      auto [rit, rins] = ref.try_emplace(k, v);
      EXPECT_EQ(ins, rins);
      if (!ins) {
        it->second = v;
        rit->second = v;
      }
    } else if (op < 16) {
      EXPECT_EQ(bt.erase(std::string_view(k)), ref.erase(k));
    } else if (op == 16) {
      // lower_bound / upper_bound parity.
      auto lb = bt.lower_bound(std::string_view(k));
      auto rlb = ref.lower_bound(k);
      EXPECT_EQ(lb == bt.end(), rlb == ref.end());
      if (lb != bt.end()) {
        EXPECT_EQ(lb->first, rlb->first);
      }
      auto ub = bt.upper_bound(std::string_view(k));
      auto rub = ref.upper_bound(k);
      EXPECT_EQ(ub == bt.end(), rub == ref.end());
      if (ub != bt.end()) {
        EXPECT_EQ(ub->first, rub->first);
      }
    } else if (op == 17) {
      // Iterator erase during traversal.
      for (auto it = bt.begin(); it != bt.end();) {
        if ((it->first[15] - '0') % 5 == 0) {
          ref.erase(std::string(it->first.View()));
          it = bt.erase(it);
        } else {
          ++it;
        }
      }
    } else if (op == 18) {
      // Relocate every B-Tree node and every string heap buffer!
      CountingRelocator rel;
      bt.Defrag(&CountingRelocator::Fn, &rel);
      if (!bt.empty()) {
        EXPECT_GT(rel.relocated, 0u);
      }
    } else {
      verify_all();
    }
  }
  verify_all();

  // Copy and move after defrag.
  gemini::DefragBTreeMap<gemini::DefragString, gemini::DefragString> copy(bt);
  EXPECT_EQ(copy, bt);
  bt.clear();
  EXPECT_TRUE(bt.empty());
  EXPECT_EQ(copy.size(), ref.size());
}

TEST(GeminiDefragContainersTest, DefragVectorNestedPairRelocatesInnerStrings) {
  gemini::DefragVector<std::pair<gemini::DefragString, gemini::DefragString>> vec;
  for (int i = 0; i < 16; ++i) {
    vec.emplace_back(gemini::DefragString("nested_pair_key_exceeding_sso_" + std::to_string(i)),
                     gemini::DefragString("nested_pair_val_exceeding_sso_" + std::to_string(i)));
  }
  CountingRelocator rel;
  vec.Defrag(&CountingRelocator::Fn, &rel);
  // 1 outer buffer + 16 keys + 16 values = 33 allocations relocated.
  EXPECT_EQ(rel.relocated, 33u);
  for (int i = 0; i < 16; ++i) {
    EXPECT_EQ(vec[i].first, "nested_pair_key_exceeding_sso_" + std::to_string(i));
    EXPECT_EQ(vec[i].second, "nested_pair_val_exceeding_sso_" + std::to_string(i));
  }
}

TEST(GeminiDefragContainersTest, DefragHashReserveAliasingAndIntegralKeys) {
  // Exact 75% load boundary: reserve(6) and reserve(12) must not rehash when inserting 6 / 12 entries.
  for (size_t target : {size_t{6}, size_t{12}, size_t{24}, size_t{48}}) {
    gemini::DefragHashMap<int, int> m;
    m.reserve(target);
    const size_t initial_cap = m.bucket_count();
    for (size_t i = 0; i < target; ++i) {
      EXPECT_TRUE(m.emplace(static_cast<int>(i), static_cast<int>(i * 3)).second);
    }
    EXPECT_EQ(m.bucket_count(), initial_cap);
  }

  // Self-aliasing value reference across rehash in DefragHashMap::try_emplace.
  gemini::DefragHashMap<gemini::DefragString, gemini::DefragString> hm;
  hm.emplace(gemini::DefragString("seed_key_long_enough_for_heap"),
             gemini::DefragString("seed_val_long_enough_for_heap"));
  for (int i = 0; i < 64; ++i) {
    auto seed_it = hm.find("seed_key_long_enough_for_heap");
    ASSERT_NE(seed_it, hm.end());
    // Re-inserting existing aliased key across full load must be a safe no-op.
    auto [dup_it, dup_ins] = hm.try_emplace(seed_it->first, seed_it->second);
    EXPECT_FALSE(dup_ins);
    EXPECT_EQ(dup_it->second, "seed_val_long_enough_for_heap");
    // Inserting new key with aliased value reference across growth must not UAF.
    auto [ins_it, ins] =
        hm.try_emplace(gemini::DefragString("derived_key_long_enough_" + std::to_string(i)), seed_it->second);
    EXPECT_TRUE(ins);
    EXPECT_EQ(ins_it->second, "seed_val_long_enough_for_heap");
  }

  // Self-aliasing key reference across rehash in DefragHashSet::insert.
  gemini::DefragHashSet<gemini::DefragString> hs;
  hs.insert(gemini::DefragString("set_seed_key_long_enough_for_heap"));
  for (int i = 0; i < 64; ++i) {
    auto it = hs.find("set_seed_key_long_enough_for_heap");
    ASSERT_NE(it, hs.end());
    EXPECT_FALSE(hs.insert(*it).second);
    EXPECT_TRUE(hs.insert(gemini::DefragString("set_item_long_enough_" + std::to_string(i))).second);
  }

  // Integral keys (with Fibonacci hash mixing) preserve lookup and defragment cleanly.
  gemini::DefragHashMap<uint64_t, uint64_t> int_map;
  for (uint64_t k = 0; k < 500; ++k) {
    EXPECT_TRUE(int_map.emplace(k, k * 17 + 1).second);
  }
  CountingRelocator rel;
  int_map.Defrag(&CountingRelocator::Fn, &rel);
  EXPECT_EQ(rel.relocated, 2u);  // ctrl_ + entries_
  for (uint64_t k = 0; k < 500; ++k) {
    auto it = int_map.find(k);
    ASSERT_NE(it, int_map.end());
    EXPECT_EQ(it->second, k * 17 + 1);
  }
}

TEST(GeminiDefragContainersTest, DefragBTreeMapSelfAliasingEraseAcrossMerges) {
  gemini::DefragBTreeMap<gemini::DefragString, gemini::DefragString> bt;
  for (int i = 0; i < 200; ++i) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "aliasing_btree_key_heap_%06d", i);
    bt.try_emplace(gemini::DefragString(buf), gemini::DefragString("val_" + std::to_string(i)));
  }
  // Repeatedly erase using references/views pointing directly into node storage while merges occur.
  bool use_view = false;
  while (!bt.empty()) {
    auto it = bt.begin();
    if (bt.size() > 3) {
      ++it;
      ++it;
    }
    if (use_view) {
      EXPECT_EQ(bt.erase(it->first.View()), 1u);
    } else {
      EXPECT_EQ(bt.erase(it->first), 1u);
    }
    use_view = !use_view;
  }
  EXPECT_TRUE(bt.empty());
}

TEST(GeminiDefragContainersTest, DefragStringNullptrComparisonConsistency) {
  const char* null_cstr = nullptr;
  gemini::DefragString empty;
  gemini::DefragString non_empty("hello");
  EXPECT_FALSE(empty == null_cstr);
  EXPECT_FALSE(null_cstr == empty);
  EXPECT_FALSE(non_empty == null_cstr);
  EXPECT_EQ(empty <=> null_cstr, std::strong_ordering::greater);
  EXPECT_EQ(non_empty <=> null_cstr, std::strong_ordering::greater);
  EXPECT_EQ(null_cstr <=> empty, std::strong_ordering::less);
  EXPECT_EQ(null_cstr <=> non_empty, std::strong_ordering::less);
}

}  // namespace
