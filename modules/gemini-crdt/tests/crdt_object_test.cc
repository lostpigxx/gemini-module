#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "crdt_codec.h"
#include "crdt_object.h"
#include "crdt_test_util.h"

using namespace gemini_crdt;
using namespace gemini_crdt::testutil;

namespace {

using Strs = std::vector<std::string>;

uint32_t OnlyWriterOf(const CrdtState& st, std::string_view site) {
  for (const auto& [w, list] : st.ctx.Writers()) {
    if (st.tables.WriterSite(w) == site) return w;
  }
  return UINT32_MAX;
}

size_t WritersOfSite(const CrdtState& st, std::string_view site) {
  size_t n = 0;
  for (const auto& [w, list] : st.ctx.Writers()) n += st.tables.WriterSite(w) == site ? 1 : 0;
  return n;
}

void ExpectInvariants(const Node& n) {
  if (!n.obj) return;
  std::string why;
  EXPECT_TRUE(n.obj->CheckInvariants(&why)) << n.site << ": " << why;
}

// ---------------------------------------------------------------------------
// PN-Counter
// ---------------------------------------------------------------------------

TEST(CrdtObjectTest, CounterIncrDecrAndValue) {
  Node a("dc1", CrdtType::kCounter);
  LocalResult r;
  ASSERT_EQ(a.Incr(5, &r), CrdtErr::kOk);
  EXPECT_EQ(r.value, 5);
  EXPECT_TRUE(r.new_writer);
  ASSERT_EQ(a.Incr(-7, &r), CrdtErr::kOk);
  EXPECT_EQ(r.value, -2);
  EXPECT_FALSE(r.new_writer);
  EXPECT_EQ(a.obj->CounterValue(), -2);
  const CounterSlot& s = a.obj->Counter()->slots.begin()->second;
  EXPECT_EQ(s.p, 5u);
  EXPECT_EQ(s.n, 7u);
  EXPECT_EQ(s.k, 2u);
  ExpectInvariants(a);
}

TEST(CrdtObjectTest, CounterConcurrentIncrementsAdd) {
  Node a("dc1", CrdtType::kCounter, 1), b("dc2", CrdtType::kCounter, 2);
  ASSERT_EQ(a.Incr(5), CrdtErr::kOk);
  ASSERT_EQ(b.Incr(3), CrdtErr::kOk);
  SyncAll({&a, &b});
  EXPECT_EQ(a.obj->CounterValue(), 8);
  EXPECT_EQ(b.obj->CounterValue(), 8);
  EXPECT_EQ(Hex(*a.obj), Hex(*b.obj));
}

TEST(CrdtObjectTest, CounterResetIsObservedRemove) {
  // Design 3.7: dc1 +5, dc2 +3, sync; dc1 CLEAR while dc2 +2 concurrently; result 2.
  Node a("dc1", CrdtType::kCounter, 1), b("dc2", CrdtType::kCounter, 2);
  ASSERT_EQ(a.Incr(5), CrdtErr::kOk);
  ASSERT_EQ(b.Incr(3), CrdtErr::kOk);
  SyncAll({&a, &b});
  LocalResult r;
  ASSERT_EQ(a.Clear(&r), CrdtErr::kOk);
  EXPECT_EQ(r.count, 1);
  EXPECT_EQ(a.obj->CounterValue(), 0);
  ASSERT_EQ(b.Incr(2), CrdtErr::kOk);
  SyncAll({&a, &b});
  EXPECT_EQ(a.obj->CounterValue(), 2);
  EXPECT_EQ(b.obj->CounterValue(), 2);
  // Clearing an already reset counter produces no event.
  Node c("dc3", CrdtType::kCounter, 3);
  ASSERT_EQ(c.Incr(1), CrdtErr::kOk);
  ASSERT_EQ(c.Clear(&r), CrdtErr::kOk);
  EXPECT_TRUE(r.has_event);
  LocalResult r2;
  ASSERT_EQ(c.Clear(&r2), CrdtErr::kOk);
  EXPECT_FALSE(r2.has_event);
  EXPECT_EQ(r2.count, 0);
  ExpectInvariants(a);
  ExpectInvariants(b);
}

TEST(CrdtObjectTest, CounterFailoverKeepsIncrementsDeliveredElsewhere) {
  // Design 3.7: primary w1 reaches p=15, dc2 has p=15, replica only p=10; promote; +3 -> 18.
  Node primary("dc1", CrdtType::kCounter, 1), dc2("dc2", CrdtType::kCounter, 2);
  ASSERT_EQ(primary.Incr(10), CrdtErr::kOk);
  std::string replica_state = StateBytes(*primary.obj);  // replica copy at p=10
  ASSERT_EQ(primary.Incr(5), CrdtErr::kOk);
  ASSERT_EQ(SyncOnce(primary, dc2), CrdtErr::kOk);
  EXPECT_EQ(dc2.obj->CounterValue(), 15);

  Node promoted("dc1", CrdtType::kCounter, 3);
  promoted.obj = std::make_unique<CrdtObject>();
  ASSERT_EQ(DecodeState(replica_state, promoted.obj.get()), CrdtErr::kOk);
  promoted.epoch = 7;
  LocalResult r;
  ASSERT_EQ(promoted.Incr(3, &r), CrdtErr::kOk);
  EXPECT_TRUE(r.new_writer);
  EXPECT_EQ(WritersOfSite(*promoted.obj, "dc1"), 2u);
  SyncAll({&promoted, &dc2});
  EXPECT_EQ(promoted.obj->CounterValue(), 18);
  EXPECT_EQ(dc2.obj->CounterValue(), 18);

  // Variant: dc2 had reset w1's p=15 before the exchange: total 3.
  Node dc2b("dc2", CrdtType::kCounter, 4);
  ASSERT_EQ(SyncOnce(primary, dc2b), CrdtErr::kOk);
  ASSERT_EQ(dc2b.Clear(), CrdtErr::kOk);
  Node promoted2("dc1", CrdtType::kCounter, 5);
  promoted2.obj = std::make_unique<CrdtObject>();
  ASSERT_EQ(DecodeState(replica_state, promoted2.obj.get()), CrdtErr::kOk);
  promoted2.epoch = 9;
  ASSERT_EQ(promoted2.Incr(3), CrdtErr::kOk);
  SyncAll({&promoted2, &dc2b});
  EXPECT_EQ(promoted2.obj->CounterValue(), 3);
  EXPECT_EQ(dc2b.obj->CounterValue(), 3);
}

TEST(CrdtObjectTest, CounterOverflowIsRejectedWithoutChange) {
  Node a("dc1", CrdtType::kCounter);
  ASSERT_EQ(a.Incr(INT64_MAX), CrdtErr::kOk);
  ASSERT_EQ(a.Incr(INT64_MAX), CrdtErr::kOk);
  ASSERT_EQ(a.Incr(1), CrdtErr::kOk);  // p = 2^64 - 1
  std::string before = StateBytes(*a.obj);
  EXPECT_EQ(a.Incr(1), CrdtErr::kCounterOverflow);
  EXPECT_EQ(StateBytes(*a.obj), before);
  // Negative side independent.
  ASSERT_EQ(a.Incr(INT64_MIN), CrdtErr::kOk);
  Int128 expect = static_cast<Int128>(UINT64_MAX) - (static_cast<Int128>(1) << 63);
  EXPECT_EQ(a.obj->CounterValue(), expect);
}

TEST(CrdtObjectTest, CounterBigValuesUse128BitArithmetic) {
  Node a("dc1", CrdtType::kCounter, 1), b("dc2", CrdtType::kCounter, 2);
  ASSERT_EQ(a.Incr(INT64_MAX), CrdtErr::kOk);
  ASSERT_EQ(b.Incr(INT64_MAX), CrdtErr::kOk);
  SyncAll({&a, &b});
  Int128 v = a.obj->CounterValue();
  EXPECT_FALSE(FitsInt64(v));
  EXPECT_EQ(Int128ToString(v), "18446744073709551614");
  EXPECT_EQ(Int128ToString(-v), "-18446744073709551614");
  EXPECT_EQ(Int128ToString(0), "0");
  EXPECT_EQ(Int128ToString(static_cast<Int128>(INT64_MIN)), "-9223372036854775808");
  EXPECT_TRUE(FitsInt64(static_cast<Int128>(INT64_MIN)));
}

// ---------------------------------------------------------------------------
// OR-Set
// ---------------------------------------------------------------------------

TEST(CrdtObjectTest, SetAddRemCounts) {
  Node a("dc1", CrdtType::kSet);
  LocalResult r;
  ASSERT_EQ(a.Add({"apple", "pear", "apple"}, &r), CrdtErr::kOk);
  EXPECT_EQ(r.count, 2);
  EXPECT_EQ(r.events, 2u);
  EXPECT_EQ(Members(*a.obj), (Strs{"apple", "pear"}));
  // Re-adding an existing member: not counted, but a new dot and a tombstone.
  ASSERT_EQ(a.Add({"apple"}, &r), CrdtErr::kOk);
  EXPECT_EQ(r.count, 0);
  EXPECT_TRUE(r.has_event);
  EXPECT_EQ(a.obj->tombstones.size(), 1u);
  EXPECT_EQ(a.obj->Set()->members.find(std::string_view("apple"))->second.size(), 1u);
  ASSERT_EQ(a.Rem({"apple", "kiwi"}, &r), CrdtErr::kOk);
  EXPECT_EQ(r.count, 1);
  EXPECT_EQ(Members(*a.obj), (Strs{"pear"}));
  LocalResult r2;
  ASSERT_EQ(a.Rem({"kiwi"}, &r2), CrdtErr::kOk);
  EXPECT_FALSE(r2.has_event);
  EXPECT_EQ(r2.count, 0);
  EXPECT_EQ(a.obj->SetCard(), 1u);
  ExpectInvariants(a);
}

TEST(CrdtObjectTest, SetConcurrentAddWinsOverRemove) {
  Node a("dc1", CrdtType::kSet, 1), b("dc2", CrdtType::kSet, 2);
  ASSERT_EQ(a.Add({"apple"}), CrdtErr::kOk);
  SyncAll({&a, &b});
  ASSERT_EQ(a.Rem({"apple"}), CrdtErr::kOk);
  ASSERT_EQ(b.Add({"apple"}), CrdtErr::kOk);  // existing member: new dot wins over the concurrent remove
  SyncAll({&a, &b});
  EXPECT_EQ(Members(*a.obj), (Strs{"apple"}));
  EXPECT_EQ(Members(*b.obj), (Strs{"apple"}));
  ExpectInvariants(a);
  ExpectInvariants(b);
}

TEST(CrdtObjectTest, SetConcurrentRemovesAndTombstoneCollection) {
  Node a("dc1", CrdtType::kSet, 1), b("dc2", CrdtType::kSet, 2);
  ASSERT_EQ(a.Add({"m", "n"}), CrdtErr::kOk);
  SyncAll({&a, &b});
  ASSERT_EQ(a.Rem({"m"}), CrdtErr::kOk);
  ASSERT_EQ(b.Rem({"m"}), CrdtErr::kOk);
  SyncAll({&a, &b}, 4);
  EXPECT_EQ(Members(*a.obj), (Strs{"n"}));
  EXPECT_EQ(Members(*b.obj), (Strs{"n"}));
  EXPECT_EQ(a.obj->tombstones.size(), 0u);
  EXPECT_EQ(b.obj->tombstones.size(), 0u);
  EXPECT_FALSE(a.obj->gc_floor.Empty());
  EXPECT_EQ(Hex(*a.obj), Hex(*b.obj));
}

TEST(CrdtObjectTest, SetLocalDeleteThenRewriteMergesBack) {
  // Design 3.1 example: dc1 adds apple, syncs; DEL; adds pear with a new writer; sync -> {apple, pear}.
  Node a("dc1", CrdtType::kSet, 1), b("dc2", CrdtType::kSet, 2);
  ASSERT_EQ(a.Add({"apple"}), CrdtErr::kOk);
  ASSERT_EQ(SyncOnce(a, b), CrdtErr::kOk);
  a.obj.reset();  // DEL
  LocalResult r;
  ASSERT_EQ(a.Add({"pear"}, &r), CrdtErr::kOk);
  EXPECT_TRUE(r.new_writer);
  EXPECT_EQ(a.obj->ctx.WriterCount(), 1u);
  SyncAll({&a, &b});
  EXPECT_EQ(Members(*a.obj), (Strs{"apple", "pear"}));
  EXPECT_EQ(Hex(*a.obj), Hex(*b.obj));
}

// ---------------------------------------------------------------------------
// Registers
// ---------------------------------------------------------------------------

TEST(CrdtObjectTest, LwwConcurrentWritesPickLargestAndKeepBoth) {
  Node a("dc1", CrdtType::kLww, 1), b("dc2", CrdtType::kLww, 2);
  a.now_ms = 1000;
  b.now_ms = 2000;
  ASSERT_EQ(a.Set("x"), CrdtErr::kOk);
  ASSERT_EQ(b.Set("y"), CrdtErr::kOk);
  SyncAll({&a, &b});
  EXPECT_EQ(Lww(*a.obj), "y");
  EXPECT_EQ(Lww(*b.obj), "y");
  EXPECT_EQ(a.obj->Reg()->entries.size(), 2u);
  // Next write supersedes both.
  ASSERT_EQ(a.Set("z"), CrdtErr::kOk);
  EXPECT_EQ(a.obj->Reg()->entries.size(), 1u);
  SyncAll({&a, &b});
  EXPECT_EQ(Lww(*b.obj), "z");
}

TEST(CrdtObjectTest, LwwTieBreaksOnSiteName) {
  Node a("dc1", CrdtType::kLww, 1), b("dc2", CrdtType::kLww, 2);
  a.now_ms = b.now_ms = 5000;
  ASSERT_EQ(a.Set("from-dc1"), CrdtErr::kOk);
  ASSERT_EQ(b.Set("from-dc2"), CrdtErr::kOk);
  SyncAll({&a, &b});
  EXPECT_EQ(Lww(*a.obj), "from-dc2");
}

TEST(CrdtObjectTest, LwwCausalSuccessorWinsDespiteSlowClock) {
  Node a("dc1", CrdtType::kLww, 1), b("dc2", CrdtType::kLww, 2);
  a.now_ms = 1'000'000;
  b.now_ms = 1000;  // b's clock is far behind
  b.drift_ms = 86'400'000;
  ASSERT_EQ(a.Set("old"), CrdtErr::kOk);
  ASSERT_EQ(SyncOnce(a, b), CrdtErr::kOk);
  ASSERT_EQ(b.Set("new"), CrdtErr::kOk);
  SyncAll({&a, &b});
  EXPECT_EQ(Lww(*a.obj), "new");
  EXPECT_EQ(a.obj->Reg()->entries.size(), 1u);
}

TEST(CrdtObjectTest, MvRegisterReturnsConcurrentValuesInDotOrder) {
  Node a("dc1", CrdtType::kMvReg, 1), b("dc2", CrdtType::kMvReg, 2);
  ASSERT_EQ(a.Set("x"), CrdtErr::kOk);
  ASSERT_EQ(b.Set("y"), CrdtErr::kOk);
  SyncAll({&a, &b});
  EXPECT_EQ(MvVals(*a.obj), (Strs{"x", "y"}));
  EXPECT_EQ(MvVals(*b.obj), (Strs{"x", "y"}));
  ASSERT_EQ(b.Set("z"), CrdtErr::kOk);
  SyncAll({&a, &b});
  EXPECT_EQ(MvVals(*a.obj), (Strs{"z"}));
  LocalResult r;
  ASSERT_EQ(a.Clear(&r), CrdtErr::kOk);
  EXPECT_EQ(r.count, 1);
  EXPECT_TRUE(MvVals(*a.obj).empty());
  EXPECT_EQ(Lww(*a.obj), "(nil)");
}

// ---------------------------------------------------------------------------
// OR-Map
// ---------------------------------------------------------------------------

TEST(CrdtObjectTest, MapSetCountsAndDuplicateFields) {
  Node a("dc1", CrdtType::kMap);
  LocalResult r;
  ASSERT_EQ(a.MapSet({{"name", "a"}, {"age", "1"}, {"name", "b"}}, &r), CrdtErr::kOk);
  EXPECT_EQ(r.count, 2);
  EXPECT_EQ(MapAll(*a.obj), (std::vector<std::pair<std::string, std::string>>{{"age", "1"}, {"name", "b"}}));
  ASSERT_EQ(a.MapSet({{"name", "c"}, {"city", "x"}}, &r), CrdtErr::kOk);
  EXPECT_EQ(r.count, 1);
  EXPECT_EQ(a.obj->MapVisibleCount(), 3u);
  ASSERT_EQ(a.MapDel({"name", "zzz"}, &r), CrdtErr::kOk);
  EXPECT_EQ(r.count, 1);
  EXPECT_EQ(a.obj->MapVisibleCount(), 2u);
  LocalResult r2;
  ASSERT_EQ(a.MapDel({"zzz"}, &r2), CrdtErr::kOk);
  EXPECT_FALSE(r2.has_event);
  ExpectInvariants(a);
}

TEST(CrdtObjectTest, MapConcurrentDifferentFieldsBothKept) {
  Node a("dc1", CrdtType::kMap, 1), b("dc2", CrdtType::kMap, 2);
  ASSERT_EQ(a.MapSet({{"f", "0"}}), CrdtErr::kOk);
  SyncAll({&a, &b});
  ASSERT_EQ(a.MapSet({{"name", "alice"}}), CrdtErr::kOk);
  ASSERT_EQ(b.MapSet({{"city", "paris"}}), CrdtErr::kOk);
  SyncAll({&a, &b});
  auto expect = std::vector<std::pair<std::string, std::string>>{{"city", "paris"}, {"f", "0"}, {"name", "alice"}};
  EXPECT_EQ(MapAll(*a.obj), expect);
  EXPECT_EQ(MapAll(*b.obj), expect);
}

TEST(CrdtObjectTest, MapDeleteVersusConcurrentUpdateKeepsUpdate) {
  Node a("dc1", CrdtType::kMap, 1), b("dc2", CrdtType::kMap, 2);
  ASSERT_EQ(a.MapSet({{"f", "v1"}}), CrdtErr::kOk);
  ASSERT_EQ(a.MapIncr("c", 5), CrdtErr::kOk);
  SyncAll({&a, &b});
  ASSERT_EQ(a.MapDel({"f", "c"}), CrdtErr::kOk);
  ASSERT_EQ(b.MapSet({{"f", "v2"}}), CrdtErr::kOk);
  ASSERT_EQ(b.MapIncr("c", 2), CrdtErr::kOk);
  SyncAll({&a, &b});
  auto expect = std::vector<std::pair<std::string, std::string>>{{"c", "2"}, {"f", "v2"}};
  EXPECT_EQ(MapAll(*a.obj), expect);
  EXPECT_EQ(MapAll(*b.obj), expect);
  ExpectInvariants(a);
}

TEST(CrdtObjectTest, MapRegisterAndCounterOnSameField) {
  Node a("dc1", CrdtType::kMap, 1), b("dc2", CrdtType::kMap, 2);
  ASSERT_EQ(a.MapSet({{"f", "text"}}), CrdtErr::kOk);
  ASSERT_EQ(b.MapIncr("f", 4), CrdtErr::kOk);
  SyncAll({&a, &b});
  std::string v;
  ASSERT_TRUE(a.obj->MapFieldValue("f", &v));
  EXPECT_EQ(v, "text");
  EXPECT_EQ(a.MapIncr("f", 1), CrdtErr::kNotCounter);
  // MAP.SET supersedes the register entries and resets the counter contribution.
  ASSERT_EQ(a.MapSet({{"f", "v2"}}), CrdtErr::kOk);
  SyncAll({&a, &b});
  ASSERT_TRUE(b.obj->MapFieldValue("f", &v));
  EXPECT_EQ(v, "v2");
  ASSERT_EQ(b.MapDel({"f"}), CrdtErr::kOk);
  EXPECT_FALSE(b.obj->MapFieldValue("f", &v));
  LocalResult r;
  ASSERT_EQ(b.MapIncr("f", 3, &r), CrdtErr::kOk);  // counter again after the field was removed
  EXPECT_EQ(r.value, 3);
  ASSERT_TRUE(b.obj->MapFieldValue("f", &v));
  EXPECT_EQ(v, "3");
}

TEST(CrdtObjectTest, MapCounterFieldVisibility) {
  Node a("dc1", CrdtType::kMap, 1);
  LocalResult r;
  ASSERT_EQ(a.MapIncr("hits", 0, &r), CrdtErr::kOk);  // a zero increment still makes the field visible
  EXPECT_EQ(a.obj->MapVisibleCount(), 1u);
  ASSERT_EQ(a.MapIncr("hits", -3, &r), CrdtErr::kOk);
  EXPECT_EQ(r.value, -3);
  ASSERT_EQ(a.Clear(&r), CrdtErr::kOk);
  EXPECT_EQ(r.count, 1);
  EXPECT_EQ(a.obj->MapVisibleCount(), 0u);
  // Counter metadata stays (D17) but the field is not visible.
  EXPECT_EQ(a.obj->Map()->fields.size(), 1u);
}

// ---------------------------------------------------------------------------
// Writers and claimed intervals
// ---------------------------------------------------------------------------

TEST(CrdtObjectTest, WriterLifecycleAndClaimedIntervals) {
  Node a("dc1", CrdtType::kSet, 1);
  LocalResult r;
  ASSERT_EQ(a.Add({"a"}, &r), CrdtErr::kOk);
  EXPECT_TRUE(r.new_writer);
  uint32_t w1 = OnlyWriterOf(*a.obj, "dc1");
  const IntervalList* l = a.obj->ctx.Find(w1);
  ASSERT_EQ(l->size(), 1u);
  uint64_t t1 = (*l)[0].hi;
  EXPECT_EQ((*l)[0].lo, t1 - 1);  // new writer claims only its own new event

  ASSERT_EQ(a.Add({"b", "c"}, &r), CrdtErr::kOk);
  EXPECT_FALSE(r.new_writer);
  l = a.obj->ctx.Find(w1);
  ASSERT_EQ(l->size(), 1u);
  EXPECT_EQ((*l)[0].lo, t1 - 1);
  EXPECT_GT((*l)[0].hi, t1 + 1);

  // Epoch change (restart / failover): new writer whose claim starts at its first event.
  a.epoch++;
  ASSERT_EQ(a.Add({"d"}, &r), CrdtErr::kOk);
  EXPECT_TRUE(r.new_writer);
  EXPECT_EQ(WritersOfSite(*a.obj, "dc1"), 2u);
  for (const auto& [w, list] : a.obj->ctx.Writers()) EXPECT_EQ(list.size(), 1u);

  // A decoded instance (RDB load / RESTORE) has no valid writer.
  std::string bytes = StateBytes(*a.obj);
  Node c("dc1", CrdtType::kSet, 9);
  c.epoch = a.epoch;
  c.obj = std::make_unique<CrdtObject>();
  ASSERT_EQ(DecodeState(bytes, c.obj.get()), CrdtErr::kOk);
  EXPECT_FALSE(c.obj->own.valid);
  ASSERT_EQ(c.Add({"e"}, &r), CrdtErr::kOk);
  EXPECT_TRUE(r.new_writer);
  EXPECT_EQ(WritersOfSite(*c.obj, "dc1"), 3u);

  // CloneInto (COPY) keeps the binding and drops `own`.
  a.obj->binding = 42;
  CrdtObject copy;
  a.obj->CloneInto(&copy);
  EXPECT_EQ(copy.binding, 42u);
  EXPECT_FALSE(copy.own.valid);
  EXPECT_TRUE(a.obj->own.valid);
  EXPECT_EQ(Hex(copy), Hex(*a.obj));
}

TEST(CrdtObjectTest, OwnWriterIsNeverEncoded) {
  Node a("dc1", CrdtType::kSet, 1);
  ASSERT_EQ(a.Add({"a"}), CrdtErr::kOk);
  std::string with_own = StateBytes(*a.obj);
  a.obj->own = OwnWriter();
  EXPECT_EQ(StateBytes(*a.obj), with_own);
}

TEST(CrdtObjectTest, ClockExhaustionLeavesStateUnchanged) {
  Node a("dc1", CrdtType::kSet, 1);
  ASSERT_EQ(a.Add({"a"}), CrdtErr::kOk);
  std::string before = StateBytes(*a.obj);
  a.clock.Reset(kMaxTimestamp);
  EXPECT_EQ(a.Add({"b"}), CrdtErr::kClockExhausted);
  EXPECT_EQ(StateBytes(*a.obj), before);
}

// ---------------------------------------------------------------------------
// Delta extraction, base check, full fallback
// ---------------------------------------------------------------------------

TEST(CrdtObjectTest, DeltaForUpToDateRequesterCarriesOnlyOriginAndPeers) {
  Node a("dc1", CrdtType::kSet, 1), b("dc2", CrdtType::kSet, 2);
  ASSERT_EQ(a.Add({"x", "y"}), CrdtErr::kOk);
  SyncAll({&a, &b});
  ContextMsg cq = ContextOf(*b.obj);
  Delta d;
  ASSERT_EQ(a.DeltaFor(&cq, &d), CrdtErr::kOk);
  EXPECT_FALSE(d.full);
  EXPECT_TRUE(d.st.ctx.Empty());
  EXPECT_TRUE(d.st.Set()->members.empty());
  EXPECT_GE(d.origin, 0);
  MergeStats st;
  ASSERT_EQ(b.MergeDelta(d, &st), CrdtErr::kOk);
  EXPECT_FALSE(st.changed);
}

TEST(CrdtObjectTest, DeltaContainsOnlyUnknownEvents) {
  // Design 4.7: dc2 removes pear; delta for dc1's context holds only the remove event and its tombstone.
  Node a("dc1", CrdtType::kSet, 1), b("dc2", CrdtType::kSet, 2);
  ASSERT_EQ(a.Add({"apple", "pear"}), CrdtErr::kOk);
  ASSERT_EQ(SyncOnce(a, b), CrdtErr::kOk);
  ASSERT_EQ(b.Rem({"pear"}), CrdtErr::kOk);
  ContextMsg cq = ContextOf(*a.obj);
  Delta d;
  ASSERT_EQ(b.DeltaFor(&cq, &d), CrdtErr::kOk);
  EXPECT_FALSE(d.full);
  EXPECT_TRUE(d.st.Set()->members.empty());
  EXPECT_EQ(d.st.tombstones.size(), 1u);
  EXPECT_EQ(d.st.ctx.IntervalCount(), 1u);
  EXPECT_FALSE(d.base.Empty());
  MergeStats st;
  ASSERT_EQ(a.MergeDelta(d, &st), CrdtErr::kOk);
  EXPECT_TRUE(st.changed);
  EXPECT_EQ(Members(*a.obj), (Strs{"apple"}));
}

TEST(CrdtObjectTest, StaleBaseIsRejectedAndStateUnchanged) {
  Node a("dc1", CrdtType::kSet, 1), b("dc2", CrdtType::kSet, 2);
  ASSERT_EQ(a.Add({"apple", "pear"}), CrdtErr::kOk);
  ASSERT_EQ(SyncOnce(a, b), CrdtErr::kOk);
  ASSERT_EQ(b.Rem({"pear"}), CrdtErr::kOk);
  ContextMsg cached = ContextOf(*a.obj);  // the syncer's cached context of dc1
  a.obj.reset();                          // DEL on dc1
  ASSERT_EQ(a.Add({"kiwi"}), CrdtErr::kOk);
  std::string before = StateBytes(*a.obj);
  Delta d;
  ASSERT_EQ(b.DeltaFor(&cached, &d), CrdtErr::kOk);
  EXPECT_EQ(a.MergeDelta(d), CrdtErr::kStale);
  EXPECT_EQ(StateBytes(*a.obj), before);
  // Re-extract with the current context: converges to pre-delete content plus the new write.
  SyncAll({&a, &b});
  EXPECT_EQ(Members(*a.obj), (Strs{"apple", "kiwi"}));
  EXPECT_EQ(Hex(*a.obj), Hex(*b.obj));
  // A missing key is an empty context: a based delta is stale there too.
  Node c("dc3", CrdtType::kSet, 3);
  EXPECT_EQ(c.MergeDelta(d), CrdtErr::kStale);
  EXPECT_EQ(c.obj, nullptr);
}

TEST(CrdtObjectTest, FullFallbackWhenRequesterIsBelowCollectionFloor) {
  Node a("dc1", CrdtType::kSet, 1), b("dc2", CrdtType::kSet, 2), c("dc3", CrdtType::kSet, 3);
  ASSERT_EQ(a.Add({"apple", "pear"}), CrdtErr::kOk);
  SyncAll({&a, &b, &c});
  Node stale_c("dc3", CrdtType::kSet, 4);
  stale_c.obj = std::make_unique<CrdtObject>();
  c.obj->CloneInto(stale_c.obj.get());
  ASSERT_EQ(a.Rem({"apple"}), CrdtErr::kOk);
  SyncAll({&a, &b, &c}, 4);
  EXPECT_EQ(a.obj->tombstones.size(), 0u);  // collected: every member reported
  // The stale replica of dc3 asks for a delta: dc1's floor is not in its context -> FULL.
  ContextMsg cq = ContextOf(*stale_c.obj);
  Delta d;
  ASSERT_EQ(a.DeltaFor(&cq, &d), CrdtErr::kOk);
  EXPECT_TRUE(d.full);
  EXPECT_TRUE(d.base.Empty());
  ASSERT_EQ(stale_c.MergeDelta(d), CrdtErr::kOk);
  EXPECT_EQ(Members(*stale_c.obj), (Strs{"pear"}));
  ASSERT_EQ(SyncOnce(stale_c, a), CrdtErr::kOk);
  EXPECT_EQ(Members(*a.obj), (Strs{"pear"}));
  ExpectInvariants(a);
  ExpectInvariants(stale_c);
}

TEST(CrdtObjectTest, CollectedEntriesAreNotRevivedByOldReplicas) {
  Node a("dc1", CrdtType::kSet, 1), b("dc2", CrdtType::kSet, 2);
  ASSERT_EQ(a.Add({"apple", "pear"}), CrdtErr::kOk);
  SyncAll({&a, &b});
  std::string old_b = StateBytes(*b.obj);
  ASSERT_EQ(a.Rem({"apple"}), CrdtErr::kOk);
  SyncAll({&a, &b}, 4);
  ASSERT_EQ(a.obj->tombstones.size(), 0u);
  // An old copy of dc2 (before the remove) merges its full state into dc1.
  CrdtObject old;
  ASSERT_EQ(DecodeState(old_b, &old), CrdtErr::kOk);
  Delta full;
  ASSERT_EQ(old.ExtractDelta(nullptr, "dc2", &full), CrdtErr::kOk);
  Delta wire;
  ASSERT_EQ(Wire(full, &wire), CrdtErr::kOk);
  ASSERT_EQ(a.MergeDelta(wire), CrdtErr::kOk);
  EXPECT_EQ(Members(*a.obj), (Strs{"pear"}));
}

TEST(CrdtObjectTest, TypeMismatchIsRejected) {
  Node a("dc1", CrdtType::kSet, 1), b("dc2", CrdtType::kCounter, 2);
  ASSERT_EQ(a.Add({"x"}), CrdtErr::kOk);
  ASSERT_EQ(b.Incr(1), CrdtErr::kOk);
  std::string before = StateBytes(*b.obj);
  EXPECT_EQ(SyncOnce(a, b), CrdtErr::kWrongType);
  EXPECT_EQ(StateBytes(*b.obj), before);
  Delta d;
  EXPECT_EQ(b.obj->SetAdd(a.Env(), {"x"}, &d, nullptr), CrdtErr::kWrongType);
}

// ---------------------------------------------------------------------------
// Collection: stable point, chain topology, manual floor
// ---------------------------------------------------------------------------

TEST(CrdtObjectTest, StablePointWaitsForEverySiteAndUsesForwardedPeers) {
  Node a("dc1", CrdtType::kSet, 1), b("dc2", CrdtType::kSet, 2), c("dc3", CrdtType::kSet, 3);
  a.auto_gc = b.auto_gc = c.auto_gc = false;
  ASSERT_EQ(a.Add({"m"}), CrdtErr::kOk);
  // Chain: a <-> b <-> c.
  for (int i = 0; i < 3; ++i) {
    SyncAll({&a, &b});
    SyncAll({&b, &c});
  }
  ASSERT_EQ(c.Add({"n"}), CrdtErr::kOk);
  ASSERT_EQ(c.Rem({"m"}), CrdtErr::kOk);
  for (int i = 0; i < 4; ++i) {
    SyncAll({&b, &c});
    SyncAll({&a, &b});
  }
  ASSERT_EQ(a.obj->tombstones.size(), 1u);
  // a never talked to c, but learned c's context through b's peers.
  CausalContext st = a.obj->StablePoint("dc1");
  EXPECT_TRUE(a.obj->HasTombstoneIn(st));
  EXPECT_EQ(a.AutoGc(), 1u);

  // With a silent member, nothing is stable.
  Node d("dc4", CrdtType::kSet, 4);
  ASSERT_EQ(d.Add({"z"}), CrdtErr::kOk);
  ASSERT_EQ(SyncOnce(d, b), CrdtErr::kOk);
  ASSERT_EQ(b.Rem({"z"}), CrdtErr::kOk);
  SyncAll({&a, &b});
  EXPECT_FALSE(b.obj->tombstones.empty());
  EXPECT_EQ(b.AutoGc(), 0u);
  EXPECT_EQ(a.AutoGc(), 0u);
}

TEST(CrdtObjectTest, SiteWithoutReportedContextBlocksCollection) {
  // dc1's writer is in dc2's context, but dc1 never reported its context (no origin: site-id unset
  // when the delta was produced). Nothing may be collected on dc2.
  Node a("dc1", CrdtType::kSet, 1), b("dc2", CrdtType::kSet, 2);
  ASSERT_EQ(a.Add({"x", "y"}), CrdtErr::kOk);
  Delta raw, d;
  ASSERT_EQ(a.obj->ExtractDelta(nullptr, "", &raw), CrdtErr::kOk);
  ASSERT_EQ(Wire(raw, &d), CrdtErr::kOk);
  EXPECT_EQ(d.origin, -1);
  ASSERT_EQ(b.MergeDelta(d), CrdtErr::kOk);
  EXPECT_TRUE(b.obj->peers.empty());
  ASSERT_EQ(b.Rem({"x"}), CrdtErr::kOk);
  EXPECT_TRUE(b.obj->StablePoint("dc2").Empty());
  EXPECT_EQ(b.AutoGc(), 0u);
  EXPECT_EQ(b.obj->tombstones.size(), 1u);
  // Once dc1 reports a context that covers the remove, the tombstone is collected.
  SyncAll({&b, &a}, 1);
  SyncAll({&a, &b}, 1);
  EXPECT_EQ(b.obj->tombstones.size(), 0u);
}

TEST(CrdtObjectTest, ConcurrentResetsOfOneSlotKeepTheLargerResetDot) {
  Node a("dc1", CrdtType::kCounter, 1), b("dc2", CrdtType::kCounter, 2);
  ASSERT_EQ(a.Incr(7), CrdtErr::kOk);
  SyncAll({&a, &b});
  ASSERT_EQ(a.Clear(), CrdtErr::kOk);
  ASSERT_EQ(b.Clear(), CrdtErr::kOk);
  SyncAll({&a, &b});
  EXPECT_EQ(a.obj->CounterValue(), 0);
  EXPECT_EQ(Hex(*a.obj), Hex(*b.obj));
  const CounterState* c = a.obj->Counter();
  ASSERT_EQ(c->bases.size(), 1u);
  const CounterBase& base = c->bases.begin()->second;
  // Both resets observed the same slot; the canonical larger reset dot wins (dc2 > dc1).
  EXPECT_EQ(a.obj->tables.WriterSite(base.rdot.writer), "dc2");
}

TEST(CrdtObjectTest, ManualFloorCollectsAndForcesFullDelta) {
  Node a("dc1", CrdtType::kSet, 1), b("dc2", CrdtType::kSet, 2);
  a.auto_gc = b.auto_gc = false;
  ASSERT_EQ(a.Add({"x", "y"}), CrdtErr::kOk);
  ASSERT_EQ(SyncOnce(a, b), CrdtErr::kOk);
  ASSERT_EQ(a.Rem({"x"}), CrdtErr::kOk);
  ASSERT_EQ(a.obj->tombstones.size(), 1u);
  CausalContext eff;
  bool changed = false;
  EXPECT_EQ(a.obj->ApplyFloor(a.obj->ctx, &eff, &changed), 1u);
  EXPECT_TRUE(changed);
  EXPECT_EQ(a.obj->tombstones.size(), 0u);
  EXPECT_EQ(eff, a.obj->ctx);
  // Applying the same floor again changes nothing.
  EXPECT_EQ(a.obj->ApplyFloor(a.obj->ctx, &eff, &changed), 0u);
  EXPECT_FALSE(changed);
  // b has not seen the remove: full delta, and the remove still reaches b.
  ContextMsg cq = ContextOf(*b.obj);
  Delta d;
  ASSERT_EQ(a.DeltaFor(&cq, &d), CrdtErr::kOk);
  EXPECT_TRUE(d.full);
  ASSERT_EQ(b.MergeDelta(d), CrdtErr::kOk);
  EXPECT_EQ(Members(*b.obj), (Strs{"y"}));
  EXPECT_EQ(Hex(*a.obj), Hex(*b.obj));
  // The floor is clipped to the known context.
  CausalContext beyond;
  beyond.AddRange(0, 0, kMaxTimestamp);
  a.obj->ApplyFloor(beyond, &eff, &changed);
  EXPECT_TRUE(a.obj->ctx.Includes(a.obj->gc_floor));
}

// ---------------------------------------------------------------------------
// Writer and site limits (D18)
// ---------------------------------------------------------------------------

TEST(CrdtObjectTest, WriterLimitRejectsWithoutChangeAndStateStaysLoadable) {
  Node a("dc1", CrdtType::kSet, 1);
  std::vector<std::string> names(kMaxWriters + 1);
  for (size_t i = 0; i < names.size(); ++i) names[i] = "m" + std::to_string(i);
  for (size_t i = 0; i < kMaxWriters; ++i) {
    a.epoch++;  // every write after a restart or failover needs a new writer
    ASSERT_EQ(a.Add({names[i]}), CrdtErr::kOk) << i;
  }
  ASSERT_EQ(a.obj->tables.WriterCount(), kMaxWriters);
  std::string before = StateBytes(*a.obj);
  // Local write needing a new writer.
  a.epoch++;
  EXPECT_EQ(a.Add({names[kMaxWriters]}), CrdtErr::kWriterLimit);
  EXPECT_EQ(StateBytes(*a.obj), before);
  // Merge that would add a writer.
  Node b("dc2", CrdtType::kSet, 2);
  ASSERT_EQ(b.Add({"other"}), CrdtErr::kOk);
  EXPECT_EQ(SyncOnce(b, a), CrdtErr::kWriterLimit);
  EXPECT_EQ(StateBytes(*a.obj), before);
  // The full state is still loadable and extractable.
  CrdtObject reloaded;
  ASSERT_EQ(DecodeState(before, &reloaded), CrdtErr::kOk);
  EXPECT_EQ(reloaded.SetCard(), kMaxWriters);
  Delta full;
  ASSERT_EQ(reloaded.ExtractDelta(nullptr, "dc1", &full), CrdtErr::kOk);
  Delta wire;
  ASSERT_EQ(Wire(full, &wire), CrdtErr::kOk);
  // Writes with the current writer still succeed (no new writer needed).
  a.epoch--;
  ASSERT_EQ(a.Add({names[kMaxWriters]}), CrdtErr::kOk);
  // Removes that touch many writers' dots use only the current writer.
  ASSERT_EQ(a.Rem({names[0], names[1000], names[60000]}), CrdtErr::kOk);
  EXPECT_EQ(a.obj->SetCard(), kMaxWriters - 2);
}

TEST(CrdtObjectTest, SiteLimitRejectsMerge) {
  Node base("s0000", CrdtType::kSet, 1);
  ASSERT_EQ(base.Add({"x"}), CrdtErr::kOk);
  for (size_t i = 1; i < kMaxSites; ++i) {
    char name[16];
    std::snprintf(name, sizeof(name), "s%04zu", i);
    Node n(name, CrdtType::kSet, i + 10);
    ASSERT_EQ(n.Add({"y"}), CrdtErr::kOk);
    ASSERT_EQ(SyncOnce(n, base), CrdtErr::kOk) << i;
  }
  EXPECT_EQ(base.obj->tables.SiteCount(), kMaxSites);
  std::string before = StateBytes(*base.obj);
  Node extra("s9999", CrdtType::kSet, 99);
  ASSERT_EQ(extra.Add({"z"}), CrdtErr::kOk);
  EXPECT_EQ(SyncOnce(extra, base), CrdtErr::kWriterLimit);
  EXPECT_EQ(StateBytes(*base.obj), before);
  CrdtObject reloaded;
  EXPECT_EQ(DecodeState(before, &reloaded), CrdtErr::kOk);
  // A local write from a site not yet in the table is rejected as well.
  Node newsite("s9998", CrdtType::kSet, 100);
  newsite.obj = std::make_unique<CrdtObject>();
  base.obj->CloneInto(newsite.obj.get());
  EXPECT_EQ(newsite.Add({"w"}), CrdtErr::kWriterLimit);

  // ExtractDelta from a site outside the 1024-site table omits origin and succeeds.
  Delta ext;
  ASSERT_EQ(base.obj->ExtractDelta(nullptr, "s9998", &ext), CrdtErr::kOk);
  EXPECT_EQ(ext.origin, -1);
  EXPECT_EQ(ext.st.tables.SiteCount(), kMaxSites);
  Delta wire;
  ASSERT_EQ(Wire(ext, &wire), CrdtErr::kOk);
  EXPECT_EQ(wire.origin, -1);
  CrdtObject target;
  MergeStats ms;
  ASSERT_EQ(target.Merge(wire, &ms), CrdtErr::kOk);
  EXPECT_EQ(Hex(target), Hex(*base.obj));
}

// ---------------------------------------------------------------------------
// Trust boundary hardening & tombstone watermark protection (P0)
// ---------------------------------------------------------------------------

TEST(CrdtObjectTest, RejectsForgedDeltaImpersonatingActiveLocalWriter) {
  Node a("dc1", CrdtType::kLww, 1);
  ASSERT_EQ(a.Set("v1"), CrdtErr::kOk);
  ASSERT_TRUE(a.obj->own.valid);
  uint32_t own_w = a.obj->own.writer;
  uint64_t own_wid = a.obj->tables.Writer(own_w).wid;
  uint64_t own_t = a.obj->ctx.MaxKnown(own_w);
  std::string before = StateBytes(*a.obj);

  // Forge a delta claiming a future timestamp (2^63 - 1) under a's active local writer.
  Delta forged;
  forged.st.type = CrdtType::kLww;
  forged.st.InitPayload(CrdtType::kLww);
  uint32_t dw = forged.st.tables.InternWriter("dc1", 0, own_wid);
  forged.st.ctx.AddRange(dw, own_t, kMaxTimestamp);
  forged.st.AddRegEntry(Dot{dw, kMaxTimestamp}, "poison");
  Delta wire;
  ASSERT_EQ(Wire(forged, &wire), CrdtErr::kOk);

  EXPECT_EQ(a.MergeDelta(wire), CrdtErr::kInvalidPayload);
  EXPECT_EQ(StateBytes(*a.obj), before);
  EXPECT_EQ(Lww(*a.obj), "v1");
  // Process clock was not exhausted; subsequent local writes on this key and other keys succeed.
  EXPECT_LT(a.clock.Current(), kMaxTimestamp);
  ASSERT_EQ(a.Set("v2"), CrdtErr::kOk);
  EXPECT_EQ(Lww(*a.obj), "v2");

  // Legitimate deltas echoing back already-known dots of the active writer are still accepted.
  Node b("dc2", CrdtType::kLww, 2);
  ASSERT_EQ(SyncOnce(a, b), CrdtErr::kOk);
  Delta full_from_b;
  ASSERT_EQ(b.DeltaFor(nullptr, &full_from_b), CrdtErr::kOk);
  ASSERT_EQ(a.MergeDelta(full_from_b), CrdtErr::kOk);
  EXPECT_EQ(Lww(*a.obj), "v2");
}

TEST(CrdtObjectTest, RejectsDeltaWithUnseenTombstoneRemoveSet) {
  Node a("dc1", CrdtType::kSet, 1);
  ASSERT_EQ(a.Add({"keep"}), CrdtErr::kOk);
  std::string before = StateBytes(*a.obj);

  // Craft a delta with an empty base whose tombstone removes an unseen dot (dc2/42, 999) outside
  // both the delta range and receiver's context.
  Delta bad;
  bad.st.type = CrdtType::kSet;
  bad.st.InitPayload(CrdtType::kSet);
  uint32_t w_ev = bad.st.tables.InternWriter("dc2", 0, 11);
  uint32_t w_victim = bad.st.tables.InternWriter("dc3", 0, 42);
  bad.st.ctx.AddRange(w_ev, 99, 100);
  bad.st.tombstones.emplace(Dot{w_ev, 100}, DotList{Dot{w_victim, 999}});
  Delta wire;
  ASSERT_EQ(Wire(bad, &wire), CrdtErr::kOk);

  EXPECT_EQ(a.MergeDelta(wire), CrdtErr::kInvalidPayload);
  EXPECT_EQ(StateBytes(*a.obj), before);
  // The unseen dot was not added to a's context, so a legitimate event at (dc3/42, 999) still lands.
  Delta legit;
  legit.st.type = CrdtType::kSet;
  legit.st.InitPayload(CrdtType::kSet);
  uint32_t lw = legit.st.tables.InternWriter("dc3", 0, 42);
  legit.st.ctx.AddRange(lw, 998, 999);
  legit.st.AddSetDot("fresh", Dot{lw, 999});
  Delta legit_wire;
  ASSERT_EQ(Wire(legit, &legit_wire), CrdtErr::kOk);
  ASSERT_EQ(a.MergeDelta(legit_wire), CrdtErr::kOk);
  EXPECT_EQ(Members(*a.obj), (Strs{"fresh", "keep"}));
}

TEST(CrdtObjectTest, CompactTombstonesCapsGrowthAndConvergesViaFullDelta) {
  Node a("dc1", CrdtType::kLww, 1), b("dc2", CrdtType::kLww, 2);
  a.auto_gc = b.auto_gc = false;
  ASSERT_EQ(a.Set("v0"), CrdtErr::kOk);
  ASSERT_EQ(SyncOnce(a, b), CrdtErr::kOk);
  // Simulate a partition: dc1 performs 25 overwrites, accumulating 25 tombstones.
  for (int i = 1; i <= 25; ++i) {
    ASSERT_EQ(a.Set("v" + std::to_string(i)), CrdtErr::kOk);
  }
  ASSERT_EQ(a.obj->tombstones.size(), 25u);

  // Disabled cap (0) or cap >= size does nothing.
  CausalContext eff;
  bool changed = false;
  EXPECT_EQ(a.obj->CompactTombstones(0, &eff, &changed), 0u);
  EXPECT_FALSE(changed);
  EXPECT_EQ(a.obj->CompactTombstones(25, &eff, &changed), 0u);
  EXPECT_FALSE(changed);

  // Cap at 10 compacts down to 5 tombstones with a single contiguous floor interval per writer.
  size_t removed = a.obj->CompactTombstones(10, &eff, &changed);
  EXPECT_TRUE(changed);
  EXPECT_EQ(removed, 20u);
  EXPECT_EQ(a.obj->tombstones.size(), 5u);
  EXPECT_EQ(a.obj->gc_floor.IntervalCount(), 1u);
  std::string why;
  ASSERT_TRUE(a.obj->CheckInvariants(&why)) << why;
  CrdtObject reloaded;
  ASSERT_EQ(DecodeState(StateBytes(*a.obj), &reloaded), CrdtErr::kOk);

  // Partition heals: b's context is below a's gc_floor, so a sends a FULL delta and both converge.
  ContextMsg cq = ContextOf(*b.obj);
  Delta d;
  ASSERT_EQ(a.DeltaFor(&cq, &d), CrdtErr::kOk);
  EXPECT_TRUE(d.full);
  EXPECT_LE(d.st.tombstones.size(), 5u);
  ASSERT_EQ(b.MergeDelta(d), CrdtErr::kOk);
  EXPECT_EQ(Lww(*b.obj), "v25");
  EXPECT_EQ(Hex(*a.obj), Hex(*b.obj));
}

TEST(CrdtObjectTest, SmallVecInlineAndPeersOnlyMergeDataChangedFlag) {
  Node a("dc1", CrdtType::kSet, 1), b("dc2", CrdtType::kSet, 2);
  ASSERT_EQ(a.Add({"m1"}), CrdtErr::kOk);
  // Single-interval context and single-dot member stay inline (zero extra heap allocation).
  ASSERT_NE(a.obj->ctx.Find(0), nullptr);
  EXPECT_TRUE(a.obj->ctx.Find(0)->IsInline());
  EXPECT_TRUE(a.obj->Set()->members.begin()->second.IsInline());

  // Sync a -> b: data changes on b.
  MergeStats st_ab;
  ASSERT_EQ(SyncOnce(a, b, &st_ab), CrdtErr::kOk);
  EXPECT_TRUE(st_ab.changed);
  EXPECT_TRUE(st_ab.data_changed);

  // Sync b -> a (b has no new writes, only reports its peer context): changed=true, data_changed=false.
  MergeStats st_ba;
  ASSERT_EQ(SyncOnce(b, a, &st_ba), CrdtErr::kOk);
  EXPECT_TRUE(st_ba.changed);
  EXPECT_FALSE(st_ba.data_changed);
}

// ---------------------------------------------------------------------------
// GMCD v2: Two-Phase Generation Folding / Writer Reclamation
// ---------------------------------------------------------------------------

TEST(CrdtObjectTest, FoldDistinguishesStoreAndTombstoneWritersFromContextOnlyWriters) {
  for (CrdtType type : {CrdtType::kSet, CrdtType::kMvReg, CrdtType::kMap}) {
    SCOPED_TRACE(static_cast<int>(type));
    CrdtObject obj;
    obj.InitPayload(type);
    obj.write_gen = 2;
    auto add = [&](std::string_view site, uint64_t gen) {
      Dot dot{obj.tables.InternWriter(site, gen, 1), 1};
      obj.ctx.AddDot(dot);
      return dot;
    };
    // Deliberately use non-canonical site order so the retained writer IDs change.
    const Dot live = add("z", 0);
    const Dot removed = add("c", 0);
    const Dot remover = add("a", 0);
    const Dot obsolete = add("d", 0);
    add("b", 1);
    if (obj.Set()) obj.AddSetDot("v", live);
    if (obj.Reg()) obj.AddRegEntry(live, "v");
    if (obj.Map()) obj.AddMapRegEntry("f", live, "v");
    obj.tombstones[remover].push_back(removed);
    obj.gc_floor.AddDot(obsolete);
    auto& peer = obj.peers[obj.tables.InternSite("peer")];
    peer.ctx.AddDot(obsolete);
    peer.write_gen = 2;
    std::string why;
    ASSERT_TRUE(obj.CheckInvariants(&why)) << why;
    EXPECT_EQ(obj.ReclaimableWritersBelow(0), 0u);
    ASSERT_EQ(obj.ReclaimableWritersBelow(1), 1u);

    // Compaction keeps context references. Folding can retire them below the boundary.
    const auto before = StateBytes(obj);
    EXPECT_EQ(obj.CompactTables(), 0u);
    EXPECT_EQ(StateBytes(obj), before);
    const auto old = obj.tables.FindWriter("d", 0, 1);
    ASSERT_GE(old, 0);
    std::vector<uint32_t> remap;
    bool changed = false;
    EXPECT_EQ(obj.ApplyFold(1, &changed, &remap), 1u);
    EXPECT_TRUE(changed);
    ASSERT_EQ(remap.size(), 5u);
    EXPECT_EQ(remap[old], CrdtState::kDropWriter);
    EXPECT_EQ(obj.tables.WriterCount(), 4u);
    EXPECT_EQ(obj.tables.FindWriter("d", 0, 1), -1);
    EXPECT_GE(obj.tables.FindWriter("b", 1, 1), 0);
    EXPECT_TRUE(obj.gc_floor.Empty());
    ASSERT_EQ(obj.peers.size(), 1u);
    EXPECT_TRUE(obj.peers.begin()->second.ctx.Empty());
    EXPECT_EQ(obj.peers.begin()->second.write_gen, 2u);
    EXPECT_EQ(obj.ReclaimableWritersBelow(1), 0u);
    EXPECT_TRUE(obj.CheckInvariants(&why)) << why;
  }
}

TEST(CrdtObjectTest, ReclamationCountsResetReferencesForBothCounterLocations) {
  for (CrdtType type : {CrdtType::kCounter, CrdtType::kMap}) {
    SCOPED_TRACE(static_cast<int>(type));
    CrdtObject obj;
    obj.InitPayload(type);
    obj.write_gen = 3;
    obj.folded_gen = 1;
    auto writer = [&](uint64_t gen, uint64_t id) {
      auto w = obj.tables.InternWriter("dc", gen, id);
      obj.ctx.AddDot(Dot{w, 1});
      return w;
    };
    auto& counter = obj.Counter() ? *obj.Counter() : obj.Map()->fields[RmString("f")].counter;
    counter.slots[writer(1, 1)] = CounterSlot{2, 0, 1, 1};
    const auto observed = writer(1, 2);
    counter.bases[observed] = CounterBase{1, 0, 1, 1, Dot{writer(2, 3), 1}};
    counter.folded = FoldedCounter{true, 0, 1, Dot{writer(2, 4), 1}};
    writer(2, 5);  // No payload reference.
    std::string why;
    ASSERT_TRUE(obj.CheckInvariants(&why)) << why;
    EXPECT_EQ(obj.ReclaimableWritersBelow(2), 0u);
    EXPECT_EQ(obj.ReclaimableWritersBelow(3), 1u);
  }
}

TEST(CrdtObjectTest, V2WriterReclamationAcrossAllTypesAndMapDeletedCounter) {
  // 1. Counter: 20 restarts across 2 sites -> fold gen 0 -> 0 writers in ctx, value preserved,
  //    then subsequent writes and CLEAR work cleanly.
  {
    Node a("dc1", CrdtType::kCounter, 101), b("dc2", CrdtType::kCounter, 102);
    for (int i = 0; i < 10; ++i) {
      a.epoch++;
      b.epoch++;
      ASSERT_EQ(a.Incr(3), CrdtErr::kOk);
      ASSERT_EQ(b.Incr(-1), CrdtErr::kOk);
    }
    SyncAll({&a, &b});
    EXPECT_EQ(a.obj->ctx.WriterCount(), 20u);
    EXPECT_EQ(a.obj->CounterValue(), 20);

    // Phase 1a -> sync -> Phase 1b -> sync -> Phase 2 fold.
    a.CompactStep();
    EXPECT_EQ(a.obj->write_gen, 1u);
    SyncAll({&a, &b});
    EXPECT_EQ(b.obj->write_gen, 1u);
    a.CompactStep();
    EXPECT_EQ(a.obj->write_gen, 2u);
    SyncAll({&a, &b});
    size_t rec = a.CompactStep();
    EXPECT_EQ(rec, 20u);
    EXPECT_EQ(a.obj->folded_gen, 1u);
    EXPECT_EQ(a.obj->ctx.WriterCount(), 0u);
    EXPECT_EQ(a.obj->CounterValue(), 20);
    ExpectInvariants(a);

    // Syncing folded a -> unfolded b upgrades b via FULL delta and reclaims all 20 writers on b too.
    SyncAll({&a, &b});
    EXPECT_EQ(b.obj->folded_gen, 1u);
    EXPECT_EQ(b.obj->ctx.WriterCount(), 0u);
    EXPECT_EQ(b.obj->CounterValue(), 20);
    EXPECT_EQ(Hex(*a.obj), Hex(*b.obj));

    // Subsequent increment creates a gen=2 writer, and CLEAR clears both folded and new slots.
    ASSERT_EQ(b.Incr(5), CrdtErr::kOk);
    EXPECT_EQ(b.obj->CounterValue(), 25);
    SyncAll({&a, &b});
    ASSERT_EQ(a.Clear(), CrdtErr::kOk);
    SyncAll({&a, &b});
    EXPECT_EQ(a.obj->CounterValue(), 0);
    EXPECT_EQ(b.obj->CounterValue(), 0);
    EXPECT_EQ(Hex(*a.obj), Hex(*b.obj));
    ExpectInvariants(a);
    ExpectInvariants(b);
  }

  // 2. OR-Map: deleted counter field (D17) is reclaimed after folding; live zero-valued counter stays visible.
  {
    Node a("dc1", CrdtType::kMap, 201), b("dc2", CrdtType::kMap, 202);
    ASSERT_EQ(a.MapIncr("keep_zero", 5), CrdtErr::kOk);
    ASSERT_EQ(b.MapIncr("keep_zero", -5), CrdtErr::kOk);
    ASSERT_EQ(a.MapIncr("dead_cnt", 7), CrdtErr::kOk);
    ASSERT_EQ(a.MapSet({{"reg", "v1"}}), CrdtErr::kOk);
    SyncAll({&a, &b});
    ASSERT_EQ(b.MapDel({"dead_cnt"}), CrdtErr::kOk);
    ASSERT_EQ(b.MapSet({{"reg", "v2"}}), CrdtErr::kOk);
    SyncAll({&a, &b}, 4);
    EXPECT_EQ(a.obj->Map()->fields.size(), 3u);  // dead_cnt metadata still present before fold

    // Complete 2-phase fold of gen 0.
    a.CompactStep();
    SyncAll({&a, &b});
    a.CompactStep();
    SyncAll({&a, &b});
    a.CompactStep();
    SyncAll({&a, &b});

    EXPECT_EQ(a.obj->folded_gen, 1u);
    EXPECT_EQ(b.obj->folded_gen, 1u);
    // dead_cnt was cleared in gen 0 and is completely reclaimed from Map::fields!
    EXPECT_EQ(a.obj->Map()->fields.count("dead_cnt"), 0u);
    EXPECT_EQ(b.obj->Map()->fields.count("dead_cnt"), 0u);
    // keep_zero has folded sum 0, yet remains visible because FoldedCounter.active == true!
    std::string val;
    ASSERT_TRUE(a.obj->MapFieldValue("keep_zero", &val));
    EXPECT_EQ(val, "0");
    ASSERT_TRUE(a.obj->MapFieldValue("reg", &val));
    EXPECT_EQ(val, "v2");
    EXPECT_EQ(Hex(*a.obj), Hex(*b.obj));
    ExpectInvariants(a);
    ExpectInvariants(b);
  }

  // 3. LWW / Set / MVReg: overwrites & removals across restarts reclaim all dead writers,
  //    and DEL + recreate after fold remembers write_gen so new writes are never dropped.
  {
    Node a("dc1", CrdtType::kSet, 301), b("dc2", CrdtType::kSet, 302);
    for (int i = 0; i < 15; ++i) {
      a.epoch++;
      ASSERT_EQ(a.Add({"tmp_" + std::to_string(i)}), CrdtErr::kOk);
    }
    SyncAll({&a, &b});
    for (int i = 0; i < 15; ++i) {
      ASSERT_EQ(b.Rem({"tmp_" + std::to_string(i)}), CrdtErr::kOk);
    }
    ASSERT_EQ(a.Add({"survivor"}), CrdtErr::kOk);
    SyncAll({&a, &b}, 4);
    EXPECT_EQ(a.obj->ctx.WriterCount(), 16u);

    a.CompactStep();
    SyncAll({&a, &b});
    a.CompactStep();
    SyncAll({&a, &b});
    size_t rec = a.CompactStep();
    EXPECT_EQ(rec, 15u);  // only the 1 writer holding "survivor" remains
    EXPECT_EQ(a.obj->ctx.WriterCount(), 1u);
    SyncAll({&a, &b});
    EXPECT_EQ(b.obj->ctx.WriterCount(), 1u);
    EXPECT_EQ(Members(*b.obj), (Strs{"survivor"}));

    // Local DEL + recreate on b remembers write_gen=2 -> new writer has gen=2, not dropped by folded_gen=1!
    b.DeleteKey();
    ASSERT_EQ(b.Add({"after_del"}), CrdtErr::kOk);
    SyncAll({&a, &b});
    EXPECT_EQ(Members(*a.obj), (Strs{"after_del", "survivor"}));
    EXPECT_EQ(Members(*b.obj), (Strs{"after_del", "survivor"}));
    EXPECT_EQ(Hex(*a.obj), Hex(*b.obj));
    ExpectInvariants(a);
    ExpectInvariants(b);
  }
}

CounterState& TestCounter(CrdtState& state) {
  return state.Counter() ? *state.Counter() : state.Map()->fields[RmString("f")].counter;
}

void ExpectViolation(const CrdtState& state, const char* reason) {
  std::string why = "untouched";
  EXPECT_FALSE(state.CheckInvariants(nullptr));
  EXPECT_FALSE(state.CheckInvariants(&why));
  EXPECT_EQ(why, reason);
}

TEST(CrdtObjectTest, InvariantDiagnosticsPreferGenerationAndDuplicateErrors) {
  CrdtObject state(CrdtType::kMvReg);
  const Dot dot{state.tables.InternWriter("a", 0, 1), 5};
  state.AddRegEntry(dot, "a");
  // Separate the duplicate dots so an adjacent scan alone cannot find them.
  const Dot later{dot.writer, 7};
  state.AddRegEntry(later, "later");
  state.ctx.AddDot(later);
  state.Reg()->entries.push_back(RegEntry{dot, RmString("b")});
  state.write_gen = kMaxGeneration;
  state.folded_gen = kMaxGeneration + 1;
  ExpectViolation(state, "v2: generation exceeds kMaxGeneration");
  state.folded_gen = kMaxGeneration;
  ExpectViolation(state, "v2: write_gen must be >= folded_gen + 1");
  --state.folded_gen;
  ExpectViolation(state, "duplicate store dot");
  state.Reg()->entries.pop_back();
  ExpectViolation(state, "I1: store dot outside context");
  state.ctx.AddDot(dot);
  std::string why = "untouched";
  EXPECT_TRUE(state.CheckInvariants(&why));
  EXPECT_EQ(why, "untouched");
}

TEST(CrdtObjectTest, InvariantsRequireCompleteCounterObservationsEvenInMapFields) {
  for (auto type : {CrdtType::kCounter, CrdtType::kMap}) {
    SCOPED_TRACE(static_cast<int>(type));
    CrdtObject state(type);
    const char* reason = state.Map() ? "I1: map counter dot outside context" : "I1: counter dot outside context";
    const auto w = state.tables.InternWriter("w", 1, 1);
    const Dot reset{state.tables.InternWriter("r", 2, 2), 4};
    state.write_gen = 2;
    state.folded_gen = 1;
    state.ctx.AddRange(w, 1, 3);
    auto& counter = TestCounter(state);
    counter.slots[w] = CounterSlot{3, 0, 3, 3};
    counter.folded = FoldedCounter{true, 0, 1, reset};
    ExpectViolation(state, reason);
    state.ctx.AddDot(reset);
    ASSERT_TRUE(state.CheckInvariants(nullptr));
    counter.folded.rdot = Dot{w, 2};
    ExpectViolation(state, reason);
    counter.folded.rdot = reset;
    counter.folded.value = 1;
    ExpectViolation(state, reason);
    counter.folded.value = 0;
    counter.bases[w] = CounterBase{1, 0, 1, 1, reset};
    ExpectViolation(state, reason);
    state.ctx.AddDot(Dot{w, 1});
    ASSERT_TRUE(state.CheckInvariants(nullptr));
    counter.slots[w].t = 4;
    ExpectViolation(state, reason);
  }
}

TEST(CrdtObjectTest, InvariantsDistinguishMissingAndMisnamedStoreEntries) {
  for (auto type : {CrdtType::kSet, CrdtType::kMap}) {
    CrdtObject state(type);
    const Dot d{state.tables.InternWriter("s", 0, 1), 1};
    state.ctx.AddDot(d);
    auto check_index = [&](auto& index, const char* mismatch, const char* wrong_size) {
      index[d] = RmString("other");
      ExpectViolation(state, mismatch);
      index.erase(d);
      ExpectViolation(state, mismatch);
      state.RebuildIndexes();
      ASSERT_TRUE(state.CheckInvariants(nullptr));
      const Dot extra{d.writer, 2};
      state.ctx.AddDot(extra);
      index[extra] = RmString("x");
      ExpectViolation(state, wrong_size);
    };
    if (auto* set = state.Set()) {
      set->members.emplace(RmString("x"), DotList{});
      ExpectViolation(state, "empty member");
      state.AddSetDot("x", d);
      check_index(set->by_dot, "set index mismatch", "set index size mismatch");
    } else {
      auto* map = state.Map();
      ASSERT_NE(map, nullptr);
      map->fields.emplace(RmString("x"), FieldState{});
      ExpectViolation(state, "empty field");
      state.AddMapRegEntry("x", d, "v");
      check_index(map->by_dot, "map index mismatch", "map index size mismatch");
    }
  }
}

TEST(CrdtObjectTest, InvariantsPreserveLiveDotsWhenWriterOrderIsReversed) {
  CrdtObject state(CrdtType::kSet);
  Delta full;
  full.full = true;
  full.st.type = CrdtType::kSet;
  full.st.InitPayload(full.st.type);
  for (auto* name : {"b", "a"}) {
    const Dot dot{state.tables.InternWriter(name, 0, 1), 1};
    state.AddSetDot(name, dot);
    state.ctx.AddDot(dot);
  }
  for (auto* name : {"a", "b"}) {
    const Dot dot{full.st.tables.InternWriter(name, 0, 1), 1};
    full.st.AddSetDot(name, dot);
    full.st.ctx.AddDot(dot);
  }
  MergeStats stats;
  ASSERT_EQ(state.Merge(full, &stats), CrdtErr::kOk);
  EXPECT_FALSE(stats.data_changed);
  EXPECT_EQ(Members(state), (Strs{"a", "b"}));
  EXPECT_TRUE(state.CheckInvariants(nullptr));
}

TEST(CrdtObjectTest, InvariantsApplyObservedRemovalsAfterReclaimingTheEventWriter) {
  for (bool reclaimed : {false, true}) {
    SCOPED_TRACE(reclaimed);
    CrdtObject state(CrdtType::kSet);
    state.write_gen = 2;
    state.folded_gen = reclaimed ? 1 : 0;
    const Dot victim{state.tables.InternWriter("b", 0, 2), 1};
    const Dot keep{state.tables.InternWriter("a", 0, 1), 1};
    state.ctx.AddDot(victim);
    state.ctx.AddDot(keep);
    state.AddSetDot("victim", victim);
    state.AddSetDot("keep", keep);

    // Only the removal event is in range. Its observed dot is known to the receiver.
    Delta raw, wire;
    raw.st.type = CrdtType::kSet;
    raw.st.InitPayload(raw.st.type);
    const Dot event{raw.st.tables.InternWriter("c", 0, 3), 1};
    raw.st.ctx.AddDot(event);
    raw.st.tombstones[event].push_back(Dot{raw.st.tables.InternWriter("b", 0, 2), 1});
    ASSERT_EQ(Wire(raw, &wire), CrdtErr::kOk);
    MergeStats stats;
    ASSERT_EQ(state.Merge(wire, &stats), CrdtErr::kOk);
    EXPECT_TRUE(stats.data_changed);
    EXPECT_EQ(Members(state), (Strs{"keep"}));
    EXPECT_EQ(state.tombstones.empty(), reclaimed);
    EXPECT_TRUE(state.CheckInvariants(nullptr));
    ASSERT_EQ(state.Merge(wire, &stats), CrdtErr::kOk);
    EXPECT_FALSE(stats.data_changed);
    EXPECT_EQ(Members(state), (Strs{"keep"}));
  }
}

TEST(CrdtObjectTest, InvariantsCheckTombstoneCoverageFloorAndStoreInOrder) {
  CrdtObject state(CrdtType::kSet);
  const Dot removed{state.tables.InternWriter("s", 0, 1), 1};
  const Dot event{removed.writer, 2};
  state.tombstones[event].push_back(removed);
  state.gc_floor.AddDot(event);
  ExpectViolation(state, "tombstone event outside context");
  state.ctx.AddDot(event);
  ExpectViolation(state, "tombstone below gc floor");
  state.gc_floor.Clear();
  ExpectViolation(state, "I2: removed dot outside context");
  state.ctx.AddDot(removed);
  ASSERT_TRUE(state.CheckInvariants(nullptr));
  state.AddSetDot("x", removed);
  ExpectViolation(state, "I2: removed dot still stored");
}

TEST(CrdtObjectTest, V2MergeCountsFoldedSlotAndBaseConflictsIndependently) {
  for (CrdtType type : {CrdtType::kCounter, CrdtType::kMap}) {
    SCOPED_TRACE(static_cast<int>(type));
    CrdtObject dst(type);
    dst.folded_gen = 1;
    dst.write_gen = 3;
    // Canonical encoding reverses the local writer indices.
    const auto w = dst.tables.InternWriter("z", 1, 1);
    const auto reset = dst.tables.InternWriter("a", 2, 2);
    dst.ctx.AddRange(w, 0, 3);
    dst.ctx.AddDot(Dot{reset, 4});
    auto& local = TestCounter(dst);
    local.folded = FoldedCounter{true, -9, 0, {}};
    local.slots[w] = CounterSlot{8, 1, 3, 3};
    local.bases[w] = CounterBase{3, 0, 1, 1, Dot{reset, 4}};

    Delta raw, wire;
    raw.full = true;
    raw.st.CopyFrom(dst);
    auto& remote = TestCounter(raw.st);
    remote.folded.value = -2;
    remote.slots[w].p = 9;
    remote.bases[w].bp = 4;
    ASSERT_EQ(Wire(raw, &wire), CrdtErr::kOk);

    MergeStats stats;
    ASSERT_EQ(dst.Merge(wire, &stats), CrdtErr::kOk);
    EXPECT_TRUE(stats.changed);
    EXPECT_TRUE(stats.data_changed);
    EXPECT_EQ(stats.dot_conflicts, 3u);
    const auto& merged = TestCounter(dst);
    EXPECT_EQ(merged.folded.value, -2);  // Only the larger folded sum wins.
    ASSERT_EQ(merged.slots.size(), 1u);
    ASSERT_EQ(merged.bases.size(), 1u);
    EXPECT_EQ(merged.slots.begin()->second.p, 8u);
    EXPECT_EQ(merged.bases.begin()->second.bp, 3u);
    const auto bytes = StateBytes(dst);
    MergeStats again;
    ASSERT_EQ(dst.Merge(wire, &again), CrdtErr::kOk);
    EXPECT_FALSE(again.changed);
    EXPECT_FALSE(again.data_changed);
    EXPECT_EQ(again.dot_conflicts, 2u);
    EXPECT_EQ(StateBytes(dst), bytes);
  }
}

TEST(CrdtObjectTest, V2MergeCarriesOnlyResetsBeyondTheNewFold) {
  for (CrdtType type : {CrdtType::kCounter, CrdtType::kMap}) {
    for (bool from_base : {false, true}) {
      for (uint64_t generation : {3, 4}) {
        SCOPED_TRACE(testing::Message() << static_cast<int>(type) << " base=" << from_base << " gen=" << generation);
        CrdtObject low(type), high(type);
        low.write_gen = high.write_gen = 4;
        low.folded_gen = 1;
        high.folded_gen = 3;
        // The higher snapshot omits the entire field. Its first writer differs
        // from the first writer in the incoming, canonically ordered delta.
        high.ctx.AddDot(Dot{high.tables.InternWriter("z", 4, 1), 1});
        const auto old = low.tables.InternWriter("b", 1, 2);
        const auto live = low.tables.InternWriter("c", 3, 3);
        const Dot reset{low.tables.InternWriter("a", generation, 4), 2};
        low.ctx.AddDot(Dot{old, 1});
        low.ctx.AddDot(Dot{live, 1});
        low.ctx.AddDot(reset);
        auto& counter = TestCounter(low);
        counter.slots[old] = CounterSlot{8, 0, 1, 1};
        counter.slots[live] = CounterSlot{7, 0, 1, 1};
        if (from_base) {
          counter.bases[old] = CounterBase{8, 0, 1, 1, reset};
        } else {
          counter.folded = FoldedCounter{true, 0, 1, reset};
        }

        Delta up, down, raw_low, raw_high;
        ASSERT_EQ(low.ExtractDelta(nullptr, "", &raw_low), CrdtErr::kOk);
        ASSERT_EQ(high.ExtractDelta(nullptr, "", &raw_high), CrdtErr::kOk);
        ASSERT_EQ(Wire(raw_low, &down), CrdtErr::kOk);
        ASSERT_EQ(Wire(raw_high, &up), CrdtErr::kOk);
        MergeStats left, right;
        ASSERT_EQ(low.Merge(up, &left), CrdtErr::kOk);
        ASSERT_EQ(high.Merge(down, &right), CrdtErr::kOk);
        EXPECT_EQ(StateBytes(low), StateBytes(high));
        std::string why;
        ASSERT_TRUE(low.CheckInvariants(&why)) << why;
        ASSERT_TRUE(high.CheckInvariants(&why)) << why;
        const auto& joined = TestCounter(high);
        EXPECT_EQ(joined.slots.size(), 1u);
        EXPECT_TRUE(joined.bases.empty());
        EXPECT_EQ(joined.Value(), 7);
        EXPECT_EQ(joined.folded.active, generation > 3);
        if (generation > 3) {
          EXPECT_EQ(joined.folded.reset_gen, 3u);
          EXPECT_EQ(high.tables.WriterSite(joined.folded.rdot.writer), "a");
          EXPECT_EQ(joined.folded.rdot.t, reset.t);
        }
      }
    }
  }
}

TEST(CrdtObjectTest, V2ConcurrentCounterClearAcrossFoldedAndUnfoldedReplicas) {
  // Exact edge case: gen 0 has +10 and +5 (total 15), gen 1 partially clears +10 (leaving +5).
  // Both sites reach write_gen = 2 and all gen <= 1 events are stable.
  // Site B folds gen 0 -> folded_gen = 1 (FoldedCounter = Live(5)) BEFORE seeing Site A's gen 2 CLEAR.
  // Site A runs CLEAR at gen 2 (overwriting bases[w0] with r2), and we test BOTH:
  //   (1) merging unfolded A (folded_gen=0, has r2) with folded B (folded_gen=1) in BOTH orders;
  //   (2) folding A -> folded_gen=1 first and then merging A and B in BOTH orders.
  Node a("dc1", CrdtType::kCounter, 401), b("dc2", CrdtType::kCounter, 402);
  ASSERT_EQ(a.Incr(10), CrdtErr::kOk);
  SyncAll({&a, &b});
  // Advance to write_gen = 1; b only saw +10 when clearing at gen 1, while a concurrently adds +5 in gen 0.
  b.obj->ApplyAdvance(1);
  ASSERT_EQ(b.Clear(), CrdtErr::kOk);  // r1 in gen 1 clears +10
  ASSERT_EQ(a.Incr(5), CrdtErr::kOk);  // +5 in gen 0 (concurrent with r1)
  SyncAll({&a, &b});
  EXPECT_EQ(a.obj->CounterValue(), 5);
  EXPECT_EQ(b.obj->CounterValue(), 5);

  // Advance to write_gen = 2 and sync all gen <= 1 events.
  a.CompactStep();
  EXPECT_EQ(a.obj->write_gen, 2u);
  SyncAll({&a, &b});
  EXPECT_EQ(b.obj->write_gen, 2u);

  // Site B folds gen 0 -> folded_gen = 1.
  b.CompactStep();
  ASSERT_EQ(b.obj->folded_gen, 1u);
  EXPECT_EQ(b.obj->CounterValue(), 5);

  // Site A (still at folded_gen = 0) runs CLEAR at gen 2.
  ASSERT_EQ(a.Clear(), CrdtErr::kOk);
  EXPECT_EQ(a.obj->folded_gen, 0u);
  EXPECT_EQ(a.obj->CounterValue(), 0);

  // Variant 1: Merge unfolded A and folded B in both orders!
  auto join = [](const CrdtObject& x, const CrdtObject& y) {
    CrdtObject out;
    x.CloneInto(&out);
    Delta raw, wire;
    EXPECT_EQ(y.ExtractDelta(nullptr, "", &raw), CrdtErr::kOk);
    EXPECT_EQ(Wire(raw, &wire), CrdtErr::kOk);
    MergeStats ms;
    EXPECT_EQ(out.Merge(wire, &ms), CrdtErr::kOk);
    std::string why;
    EXPECT_TRUE(out.CheckInvariants(&why)) << why;
    return out;
  };
  CrdtObject ab = join(*a.obj, *b.obj);
  CrdtObject ba = join(*b.obj, *a.obj);
  EXPECT_EQ(ab.CounterValue(), 0);
  EXPECT_EQ(ba.CounterValue(), 0);
  EXPECT_EQ(StateBytes(ab), StateBytes(ba));
  EXPECT_EQ(Hex(ab), Hex(ba));

  // Variant 2: Fold A -> folded_gen = 1 too, then merge in both orders!
  a.CompactStep();
  ASSERT_EQ(a.obj->folded_gen, 1u);
  CrdtObject af_bf = join(*a.obj, *b.obj);
  CrdtObject bf_af = join(*b.obj, *a.obj);
  EXPECT_EQ(af_bf.CounterValue(), 0);
  EXPECT_EQ(StateBytes(af_bf), StateBytes(bf_af));
  EXPECT_EQ(StateBytes(af_bf), StateBytes(ab));
}

TEST(CrdtObjectTest, V2StaleDeltaCannotResurrectReclaimedWriters) {
  Node a("dc1", CrdtType::kSet, 501), b("dc2", CrdtType::kSet, 502);
  ASSERT_EQ(a.Add({"ghost", "keep"}), CrdtErr::kOk);
  SyncAll({&a, &b});
  // Snapshot an old delta from b before "ghost" is removed and gen 0 is folded.
  Delta stale_full;
  ASSERT_EQ(b.DeltaFor(nullptr, &stale_full), CrdtErr::kOk);

  ASSERT_EQ(b.Rem({"ghost"}), CrdtErr::kOk);
  SyncAll({&a, &b}, 4);
  a.CompactStep();
  SyncAll({&a, &b});
  a.CompactStep();
  SyncAll({&a, &b});
  a.CompactStep();
  SyncAll({&a, &b});
  ASSERT_EQ(a.obj->folded_gen, 1u);

  // Deliver the delayed pre-fold delta: "ghost" must NOT resurrect and writer count must not grow!
  size_t writers_before = a.obj->ctx.WriterCount();
  ASSERT_EQ(a.MergeDelta(stale_full), CrdtErr::kOk);
  EXPECT_EQ(Members(*a.obj), (Strs{"keep"}));
  EXPECT_EQ(a.obj->ctx.WriterCount(), writers_before);
  ExpectInvariants(a);
}

TEST(CrdtObjectTest, V2AssociativityInactiveHigherFoldAndGenFirstResetTieBreak) {
  // Helper: pure semilattice join of two full states.
  auto join = [](const CrdtObject& x, const CrdtObject& y) {
    CrdtObject out;
    x.CloneInto(&out);
    out.binding = 0;
    Delta raw, d;
    EXPECT_EQ(y.ExtractDelta(nullptr, "", &raw), CrdtErr::kOk);
    EXPECT_EQ(Wire(raw, &d), CrdtErr::kOk);
    MergeStats st;
    EXPECT_EQ(out.Merge(d, &st), CrdtErr::kOk);
    std::string why;
    EXPECT_TRUE(out.CheckInvariants(&why)) << why;
    return out;
  };

  // Case 1 (P0-3): Higher folded_gen side has !folded.active, while lower folded_gen sides have
  // active folded counter and a gen-2 reset. Associativity (X u Y) u Z == X u (Y u Z) must hold.
  CrdtObject x(CrdtType::kCounter), y(CrdtType::kCounter), z(CrdtType::kCounter);
  x.write_gen = 3;
  x.folded_gen = 2;  // higher folded_gen, !folded.active
  y.write_gen = 2;
  y.folded_gen = 1;
  y.Counter()->folded.active = true;
  y.Counter()->folded.value = 10;
  z.write_gen = 3;
  z.folded_gen = 1;
  uint32_t wz = z.tables.InternWriter("dc1", 2, 1);
  z.ctx.AddRange(wz, 0, 100);
  z.Counter()->folded = FoldedCounter{true, 0, 1, Dot{wz, 100}};

  CrdtObject xy_z = join(join(x, y), z);
  CrdtObject x_yz = join(x, join(y, z));
  EXPECT_EQ(StateBytes(xy_z), StateBytes(x_yz));
  EXPECT_EQ(xy_z.CounterValue(), 0);

  // Case 2 (P0-4): r2=(dc2, gen=2) vs r3=(dc1, gen=3). Because site "dc2" > "dc1" lexicographically,
  // comparing CanonDotLess alone would pick r2 over r3, breaking associativity when folded_gen rises to 2.
  CrdtObject a(CrdtType::kCounter), b(CrdtType::kCounter), c(CrdtType::kCounter);
  a.write_gen = 4;
  a.folded_gen = 1;
  uint32_t wa = a.tables.InternWriter("dc2", 2, 1);
  a.ctx.AddRange(wa, 0, 50);
  a.Counter()->folded = FoldedCounter{true, 0, 1, Dot{wa, 50}};

  b.write_gen = 4;
  b.folded_gen = 1;
  uint32_t wb = b.tables.InternWriter("dc1", 3, 1);
  b.ctx.AddRange(wb, 0, 10);
  b.Counter()->folded = FoldedCounter{true, 0, 1, Dot{wb, 10}};

  c.write_gen = 4;
  c.folded_gen = 2;
  uint32_t wc = c.tables.InternWriter("dc1", 3, 1);
  c.ctx.AddRange(wc, 0, 10);
  c.Counter()->folded = FoldedCounter{true, 0, 2, Dot{wc, 10}};

  CrdtObject ab_c = join(join(a, b), c);
  CrdtObject a_bc = join(a, join(b, c));
  CrdtObject ba_c = join(join(b, a), c);
  EXPECT_EQ(StateBytes(ab_c), StateBytes(a_bc));
  EXPECT_EQ(StateBytes(ab_c), StateBytes(ba_c));
}

TEST(CrdtObjectTest, V2ApplyFoldLargeGenJumpIsFastAndExact) {
  Node a("dc1", CrdtType::kCounter, 601);
  ASSERT_EQ(a.Incr(42), CrdtErr::kOk);
  ASSERT_TRUE(a.obj->ApplyAdvance(1'000'000'000'000ULL));
  bool changed = false;
  size_t rec = a.obj->FoldGeneration(999'999'999'999ULL, &changed);
  EXPECT_TRUE(changed);
  EXPECT_EQ(rec, 1u);
  EXPECT_EQ(a.obj->folded_gen, 999'999'999'999ULL);
  EXPECT_EQ(a.obj->ctx.WriterCount(), 0u);
  EXPECT_EQ(a.obj->CounterValue(), 42);
  ExpectInvariants(a);
}

TEST(CrdtObjectTest, V2IncrementalDeltaPropagatesFoldedCounterAfterPartitionForce) {
  // Two sites partitioned at gen 0 independently reach folded_gen=1 via FORCE, then exchange incremental deltas.
  Node a("dc1", CrdtType::kCounter, 611), b("dc2", CrdtType::kCounter, 612);
  ASSERT_EQ(a.Incr(10), CrdtErr::kOk);
  ASSERT_EQ(b.Incr(20), CrdtErr::kOk);
  ASSERT_TRUE(a.obj->ApplyAdvance(2));
  bool ch = false;
  a.obj->FoldGeneration(1, &ch);
  ASSERT_TRUE(b.obj->ApplyAdvance(2));
  b.obj->FoldGeneration(1, &ch);
  ASSERT_EQ(a.obj->folded_gen, 1u);
  ASSERT_EQ(b.obj->folded_gen, 1u);

  // Incremental delta (non-full, because both are at folded_gen=1) must still carry FoldedCounter
  // so both sites converge to the exact same state and digest (P5 & P10).
  ContextMsg cb = ContextOf(*b.obj);
  Delta dab;
  ASSERT_EQ(a.obj->ExtractDelta(&cb, a.site, &dab), CrdtErr::kOk);
  EXPECT_FALSE(dab.full);
  EXPECT_TRUE(dab.st.Counter()->folded.active);
  ASSERT_EQ(b.MergeDelta(dab), CrdtErr::kOk);

  ContextMsg ca = ContextOf(*a.obj);
  Delta dba;
  ASSERT_EQ(b.obj->ExtractDelta(&ca, b.site, &dba), CrdtErr::kOk);
  EXPECT_FALSE(dba.full);
  ASSERT_EQ(a.MergeDelta(dba), CrdtErr::kOk);

  EXPECT_EQ(Hex(*a.obj), Hex(*b.obj));
  EXPECT_EQ(a.obj->CounterValue(), b.obj->CounterValue());
  ExpectInvariants(a);
  ExpectInvariants(b);
}

TEST(CrdtObjectTest, V2RejectsInvalidCounterBaseRdotGenAndUnseenObsT) {
  Node a("dc1", CrdtType::kCounter, 621);
  ASSERT_EQ(a.Incr(100), CrdtErr::kOk);
  uint32_t wa = a.obj->own.writer;
  WriterId wid = a.obj->tables.Writer(wa);

  // Craft a malicious delta with a CounterBase targeting dc1's active writer with an unseen obs_t = kMaxTimestamp.
  Delta forged;
  forged.full = false;
  forged.st.InitPayload(CrdtType::kCounter);
  forged.st.write_gen = 0;
  forged.st.folded_gen = 0;
  uint32_t dw_victim = forged.st.tables.InternWriter("dc1", wid.gen, wid.wid);
  uint32_t dw_attacker = forged.st.tables.InternWriter("dc2", 0, 999);
  forged.st.ctx.AddRange(dw_attacker, 0, 50);
  CounterBase bad_base;
  bad_base.bp = 100;
  bad_base.obs_t = kMaxTimestamp;  // NOT in forged.st.ctx or a.obj->ctx!
  bad_base.rdot = Dot{dw_attacker, 50};
  forged.st.Counter()->bases[dw_victim] = bad_base;
  MergeStats st;
  EXPECT_EQ(a.obj->Merge(forged, &st), CrdtErr::kInvalidPayload);
  EXPECT_EQ(a.obj->CounterValue(), 100);

  // Also reject CounterBase where rdot.writer.gen < target writer.gen (P0-2).
  Delta bad_gen;
  bad_gen.full = true;
  bad_gen.st.InitPayload(CrdtType::kCounter);
  bad_gen.st.write_gen = 1;
  uint32_t w_new = bad_gen.st.tables.InternWriter("dc1", 1, 1);
  uint32_t w_old = bad_gen.st.tables.InternWriter("dc2", 0, 2);
  bad_gen.st.ctx.AddRange(w_new, 0, 10);
  bad_gen.st.ctx.AddRange(w_old, 0, 20);
  bad_gen.st.Counter()->bases[w_new] = CounterBase{0, 0, 0, 10, Dot{w_old, 20}};
  EXPECT_EQ(a.obj->Merge(bad_gen, &st), CrdtErr::kInvalidPayload);
  ExpectInvariants(a);
}

TEST(CrdtObjectTest, V2CounterSaturating128BitArithmetic) {
  CrdtObject o(CrdtType::kCounter);
  o.write_gen = 2;
  o.folded_gen = 1;
  const Int128 kMax128 = static_cast<Int128>(~static_cast<unsigned __int128>(0) >> 1);
  const Int128 kMin128 = -kMax128 - 1;
  o.Counter()->folded.active = true;
  o.Counter()->folded.value = kMax128;
  uint32_t w = o.tables.InternWriter("dc1", 2, 1);
  o.ctx.AddRange(w, 0, 10);
  o.Counter()->slots[w] = CounterSlot{100, 0, 1, 10};
  // Value() saturates to INT128_MAX instead of signed-overflow UB.
  EXPECT_EQ(o.CounterValue(), kMax128);
  // Folding also saturates cleanly.
  o.write_gen = 4;
  bool ch = false;
  o.FoldGeneration(3, &ch);
  EXPECT_EQ(o.CounterValue(), kMax128);

  // Negative saturation to INT128_MIN.
  CrdtObject neg(CrdtType::kCounter);
  neg.write_gen = 2;
  neg.folded_gen = 1;
  neg.Counter()->folded.active = true;
  neg.Counter()->folded.value = kMin128;
  uint32_t wn = neg.tables.InternWriter("dc1", 2, 1);
  neg.ctx.AddRange(wn, 0, 10);
  neg.Counter()->slots[wn] = CounterSlot{0, 100, 1, 10};
  EXPECT_EQ(neg.CounterValue(), kMin128);
  neg.write_gen = 4;
  neg.FoldGeneration(3, &ch);
  EXPECT_EQ(neg.CounterValue(), kMin128);
}

TEST(CrdtObjectTest, V2LocalWriteUsesMinWriteGenAfterLaggingMerge) {
  // Simulates DEL + lagging MERGE (at write_gen=0) on a key whose remembered write_gen is 2.
  Node a("dc1", CrdtType::kCounter, 631);
  ASSERT_EQ(a.Incr(1), CrdtErr::kOk);
  ASSERT_EQ(a.obj->write_gen, 0u);
  a.obj->own.valid = false;  // fresh object from lagging merge
  LocalEnv env = a.Env();
  env.min_write_gen = 2;
  Delta d;
  LocalResult r;
  ASSERT_EQ(a.obj->CounterIncr(env, 5, 0, &d, &r), CrdtErr::kOk);
  EXPECT_EQ(a.obj->write_gen, 2u);
  EXPECT_EQ(a.obj->tables.Writer(a.obj->own.writer).gen, 2u);
  EXPECT_EQ(a.obj->CounterValue(), 6);
  ExpectInvariants(a);
}

TEST(CrdtObjectTest, V2RmSmallVecSelfAliasingSafe) {
  RmSmallVec<uint64_t, 2> v;
  v.push_back(11);
  v.push_back(22);
  // Spills from inline to heap while referencing an element inside v.
  v.push_back(v.back());
  EXPECT_EQ(v.size(), 3u);
  EXPECT_EQ(v[0], 11u);
  EXPECT_EQ(v[1], 22u);
  EXPECT_EQ(v[2], 22u);
  // Reallocates heap while inserting a reference to an element inside v.
  v.push_back(v[0]);
  v.insert(v.begin(), v.back());
  v.insert(v.begin() + 2, v[1]);
  EXPECT_EQ(v.size(), 6u);
  EXPECT_EQ(v[0], 11u);
  EXPECT_EQ(v[1], 11u);
  EXPECT_EQ(v[2], 11u);
  EXPECT_EQ(v[3], 22u);
  EXPECT_EQ(v[4], 22u);
  EXPECT_EQ(v[5], 11u);
}

TEST(CrdtObjectTest, V2ExtractDeltaBaseIntersectsWithLocalCtxAndEmptyOpsNoOp) {
  Node a("dc1", CrdtType::kSet, 641), b("dc2", CrdtType::kSet, 642);
  ASSERT_EQ(a.Add({"a"}), CrdtErr::kOk);
  ASSERT_EQ(b.Add({"b"}), CrdtErr::kOk);
  // Empty SetAdd / MapSet should be no-ops and allocate no writers/events.
  Delta empty_d;
  LocalResult empty_r;
  ASSERT_EQ(a.obj->SetAdd(a.Env(), {}, &empty_d, &empty_r), CrdtErr::kOk);
  EXPECT_FALSE(empty_r.has_event);
  Node m("dc1", CrdtType::kMap, 643);
  ASSERT_EQ(m.MapSet({}, &empty_r), CrdtErr::kOk);
  EXPECT_FALSE(empty_r.has_event);
  EXPECT_EQ(m.obj, nullptr);

  // ExtractDelta from a with requester context b (which holds writer dc2 unknown to a):
  // out->base must only contain writers known to a (here empty), not bloat with dc2!
  ContextMsg cb = ContextOf(*b.obj);
  Delta dab;
  ASSERT_EQ(a.obj->ExtractDelta(&cb, a.site, &dab), CrdtErr::kOk);
  EXPECT_TRUE(dab.base.Empty());
  EXPECT_EQ(dab.st.tables.SiteCount(), 1u);
}

TEST(CrdtObjectTest, ClearCountsMembersOrRegisterEntriesButRemovesEveryObservedDot) {
  for (auto type : {CrdtType::kSet, CrdtType::kLww, CrdtType::kMvReg}) {
    SCOPED_TRACE(static_cast<int>(type));
    Node a("a", type, 7), b("b", type, 8);
    ASSERT_EQ(type == CrdtType::kSet ? a.Add({"x"}) : a.Set("x"), CrdtErr::kOk);
    ASSERT_EQ(type == CrdtType::kSet ? b.Add({"x"}) : b.Set("y"), CrdtErr::kOk);
    SyncAll({&a, &b});
    ASSERT_EQ(a.O().EntriesCount(), 2u);
    Delta delta, wire;
    LocalResult result;
    ASSERT_EQ(a.O().Clear(a.Env(), &delta, &result), CrdtErr::kOk);
    EXPECT_EQ(result.count, type == CrdtType::kSet ? 1 : 2);
    EXPECT_EQ(result.events, 1u);
    ASSERT_EQ(Wire(delta, &wire), CrdtErr::kOk);
    ASSERT_EQ(wire.st.tombstones.size(), 1u);
    EXPECT_EQ(wire.st.tombstones.begin()->second.size(), 2u);
    ASSERT_EQ(b.MergeDelta(wire), CrdtErr::kOk);
    EXPECT_EQ(b.O().EntriesCount(), 0u);
    const auto before = StateBytes(b.O());
    b.clock.Reset(kMaxTimestamp);
    LocalResult empty;
    ASSERT_EQ(b.Clear(&empty), CrdtErr::kOk);
    EXPECT_FALSE(empty.has_event);
    EXPECT_EQ(empty.count, 0);
    EXPECT_EQ(StateBytes(b.O()), before);
  }
}

TEST(CrdtObjectTest, ClearAndSetRemSortDotsAfterRemappingTheLocalWriter) {
  Node a("a", CrdtType::kSet, 7), b("b", CrdtType::kSet, 8);
  ASSERT_EQ(a.Add({"z", "x"}), CrdtErr::kOk);
  ASSERT_EQ(SyncOnce(a, b), CrdtErr::kOk);
  // b interns a's writer first. Its own writer will be first in the event.
  ASSERT_EQ(b.Add({"y"}), CrdtErr::kOk);
  for (size_t count : {0u, 8u, 9u, 16u, 17u, 32u}) {
    SCOPED_TRACE(count);
    std::vector<std::string_view> names{"z", "y", "z", "x", "", "w", "y", "x", "x"};
    names.resize(count);
    const auto original = names;
    CrdtObject copy;
    b.O().CloneInto(&copy);
    copy.own = b.O().own;
    Delta d;
    LocalResult result;
    const auto err = names.empty() ? copy.Clear(b.Env(), &d, &result) : copy.SetRem(b.Env(), names, &d, &result);
    ASSERT_EQ(err, CrdtErr::kOk);
    EXPECT_EQ(names, original);
    ASSERT_EQ(d.st.tombstones.size(), 1u);
    const auto& removed = d.st.tombstones.begin()->second;
    ASSERT_EQ(removed.size(), 3u);
    EXPECT_LT(removed[0], removed[1]);
    EXPECT_LT(removed[1], removed[2]);
    EXPECT_EQ(result.count, 3);
    EXPECT_EQ(copy.SetCard(), 0u);
  }
}

TEST(CrdtObjectTest, ClearAndDeleteAllEmitTheSameMapReset) {
  Node a("a", CrdtType::kMap, 7), b("b", CrdtType::kMap, 8);
  ASSERT_EQ(a.MapIncr("gone", 2), CrdtErr::kOk);
  ASSERT_EQ(a.MapDel({"gone"}), CrdtErr::kOk);
  ASSERT_EQ(a.MapIncr("zero", 0), CrdtErr::kOk);
  ASSERT_EQ(a.MapSet({{"mixed", "x"}, {"text", "v"}}), CrdtErr::kOk);
  ASSERT_EQ(b.MapIncr("mixed", 4), CrdtErr::kOk);
  SyncAll({&a, &b});
  Node copy("a", CrdtType::kMap, 9);
  a.O().CloneInto(&copy.O());
  copy.clock.Reset(a.clock.Current());
  copy.now_ms = a.now_ms;
  a.O().own = OwnWriter();
  a.rng = copy.rng;

  Delta clear, del, wire;
  LocalResult c, d;
  ASSERT_EQ(a.O().Clear(a.Env(), &clear, &c), CrdtErr::kOk);
  ASSERT_EQ(copy.O().MapDel(copy.Env(), {"text", "gone", "mixed", "zero", "text"}, &del, &d), CrdtErr::kOk);
  EXPECT_EQ(c.events, 1u);
  EXPECT_EQ(c.count, 3);
  EXPECT_EQ(d.count, c.count);
  std::string x, y;
  EncodeDelta(clear, &x);
  EncodeDelta(del, &y);
  EXPECT_EQ(x, y);
  EXPECT_EQ(StateBytes(a.O()), StateBytes(copy.O()));
  const auto cleared = StateBytes(copy.O());
  LocalResult retry;
  ASSERT_EQ(copy.MapDel({"text", "gone", "mixed", "zero"}, &retry), CrdtErr::kOk);
  EXPECT_EQ(retry.count, 0);
  EXPECT_FALSE(retry.has_event);
  EXPECT_EQ(StateBytes(copy.O()), cleared);
  // Even a zero-valued increment after the reset needs a new offset.
  ASSERT_EQ(copy.MapIncr("zero", 0), CrdtErr::kOk);
  LocalResult fresh;
  ASSERT_EQ(copy.MapDel({"text", "gone", "mixed", "zero"}, &fresh), CrdtErr::kOk);
  EXPECT_EQ(fresh.count, 1);
  EXPECT_TRUE(fresh.has_event);
  ASSERT_EQ(Wire(clear, &wire), CrdtErr::kOk);
  ASSERT_NE(wire.st.Map(), nullptr);
  EXPECT_EQ(wire.st.Map()->fields.size(), 2u);
  ASSERT_EQ(b.MapIncr("zero", 3), CrdtErr::kOk);
  ASSERT_EQ(b.MergeDelta(wire), CrdtErr::kOk);
  ASSERT_EQ(b.MergeDelta(wire), CrdtErr::kOk);
  const std::vector<std::pair<std::string, std::string>> expected{{"zero", "3"}};
  EXPECT_EQ(MapAll(b.O()), expected);
  ExpectInvariants(b);
}

TEST(CrdtObjectTest, ClearChecksPendingRecoveryBeforeStartingAnEvent) {
  Node a("a", CrdtType::kMap, 9);
  ASSERT_EQ(a.MapSet({{"first", "v"}}), CrdtErr::kOk);
  ASSERT_EQ(a.MapIncr("last", 0), CrdtErr::kOk);
  auto env = a.Env();
  // A resettable field sorts first. It must not hide a later stale field.
  env.min_write_gen = 1;
  Delta safe;
  LocalResult added;
  ASSERT_EQ(a.O().MapIncr(env, "early", 1, 0, &safe, &added), CrdtErr::kOk);
  const auto before = StateBytes(a.O());
  env.min_write_gen = 2;
  env.required_folded_gen = 1;
  env.random_wid = [] {
    ADD_FAILURE() << "stale reset allocated a writer";
    return 1;
  };
  LocalResult result;
  Delta delta;
  EXPECT_EQ(a.O().Clear(env, &delta, &result), CrdtErr::kStale);
  EXPECT_EQ(a.O().MapDel(env, {"first", "last"}, &delta, &result), CrdtErr::kStale);
  EXPECT_EQ(a.O().MapSet(env, {{"first", "v2"}, {"last", "v2"}}, &delta, &result), CrdtErr::kStale);
  EXPECT_FALSE(result.has_event);
  EXPECT_EQ(StateBytes(a.O()), before);

  // A slot exactly at the remembered floor can be reset. An already reset
  // older slot cannot block it, even while recovery is still pending.
  ASSERT_EQ(a.MapDel({"last"}), CrdtErr::kOk);
  env = a.Env();
  env.min_write_gen = 1;
  env.required_folded_gen = 1;
  Delta update, removal;
  LocalResult add;
  ASSERT_EQ(a.O().MapIncr(env, "new", 1, 0, &update, &add), CrdtErr::kOk);
  ASSERT_EQ(a.O().Clear(env, &removal, &result), CrdtErr::kOk);
  EXPECT_EQ(result.count, 3);
  EXPECT_EQ(a.O().MapVisibleCount(), 0u);
  ExpectInvariants(a);
}

TEST(CrdtObjectTest, V2UnrecoveredPreFoldResetRejectedForCounterAndMap) {
  // Simulates a deleted multi-site folded key (required_folded_gen=1, min_write_gen=2) that
  // holds an unfolded gen=0 slot (e.g. from a slow peer) and attempts CLEAR / MAP.DEL / MAP.SET.
  Node c("dc2", CrdtType::kCounter, 651);
  ASSERT_EQ(c.Incr(3), CrdtErr::kOk);
  c.obj->own.valid = false;
  LocalEnv env = c.Env();
  env.min_write_gen = 2;
  env.required_folded_gen = 1;
  Delta d;
  LocalResult r;
  // Resetting an unrecovered gen=0 counter slot is rejected with kStale.
  EXPECT_EQ(c.obj->Clear(env, &d, &r), CrdtErr::kStale);
  EXPECT_EQ(c.obj->CounterValue(), 3);
  // Additive increments at gen=2 still succeed.
  ASSERT_EQ(c.obj->CounterIncr(env, 5, 0, &d, &r), CrdtErr::kOk);
  EXPECT_EQ(c.obj->CounterValue(), 8);

  // Same for Map counter fields (Clear, MapDel, MapSet overwriting counter field).
  Node m("dc2", CrdtType::kMap, 652);
  ASSERT_EQ(m.MapIncr("cnt", 3), CrdtErr::kOk);
  m.obj->own.valid = false;
  LocalEnv menv = m.Env();
  menv.min_write_gen = 2;
  menv.required_folded_gen = 1;
  EXPECT_EQ(m.obj->Clear(menv, &d, &r), CrdtErr::kStale);
  EXPECT_EQ(m.obj->MapDel(menv, {"cnt"}, &d, &r), CrdtErr::kStale);
  EXPECT_EQ(m.obj->MapSet(menv, {{"cnt", "overwrite"}}, &d, &r), CrdtErr::kStale);
  // Writing an unrelated register field in the same Map still works.
  ASSERT_EQ(m.obj->MapSet(menv, {{"other", "ok"}}, &d, &r), CrdtErr::kOk);

  // Brand-new key created at gen=2 (no gen=0 slots) can be cleared normally even with required_folded_gen=1.
  Node fresh("dc2", CrdtType::kCounter, 653);
  fresh.obj = std::make_unique<CrdtObject>(CrdtType::kCounter);
  LocalEnv fenv = fresh.Env();
  fenv.min_write_gen = 2;
  fenv.required_folded_gen = 1;
  ASSERT_EQ(fresh.obj->CounterIncr(fenv, 9, 0, &d, &r), CrdtErr::kOk);
  ASSERT_EQ(fresh.obj->Clear(fenv, &d, &r), CrdtErr::kOk);
  EXPECT_EQ(fresh.obj->CounterValue(), 0);

  // Restored old folded snapshot (folded_gen=1, live folded=3, slots empty) with required_folded_gen=3:
  // Clear / MapDel / MapSet must all reject with kStale (PR #118 rev2 P1-3).
  CrdtObject old_cnt(CrdtType::kCounter);
  old_cnt.write_gen = 2;
  old_cnt.folded_gen = 1;
  old_cnt.Counter()->folded = FoldedCounter{true, 3, 0, Dot{}};
  LocalEnv oenv = c.Env();
  oenv.min_write_gen = 4;
  oenv.required_folded_gen = 3;
  EXPECT_EQ(old_cnt.Clear(oenv, &d, &r), CrdtErr::kStale);
  EXPECT_EQ(old_cnt.CounterValue(), 3);

  CrdtObject old_map(CrdtType::kMap);
  old_map.write_gen = 2;
  old_map.folded_gen = 1;
  FieldState fs;
  fs.counter.folded = FoldedCounter{true, 3, 0, Dot{}};
  old_map.Map()->fields.emplace(RmString("cnt", 3), std::move(fs));
  EXPECT_EQ(old_map.Clear(oenv, &d, &r), CrdtErr::kStale);
  EXPECT_EQ(old_map.MapDel(oenv, {"cnt"}, &d, &r), CrdtErr::kStale);
  EXPECT_EQ(old_map.MapSet(oenv, {{"cnt", "overwrite"}}, &d, &r), CrdtErr::kStale);
}

TEST(CrdtObjectTest, MergeTombstoneConflictGenFilterAndPeerOnlyDataChanged) {
  CrdtObject st(CrdtType::kSet);
  st.write_gen = 2;
  st.folded_gen = 1;
  uint32_t w_old = st.tables.InternWriter("s1", 0, 1);
  uint32_t w_cur = st.tables.InternWriter("s1", 1, 2);
  uint32_t w_rem = st.tables.InternWriter("s2", 1, 3);
  st.ctx.AddRange(w_old, 0, 10);
  st.ctx.AddRange(w_cur, 0, 20);
  st.ctx.AddRange(w_rem, 0, 30);
  st.tombstones[Dot{w_rem, 30}] = DotList{Dot{w_old, 10}, Dot{w_cur, 15}};

  // Missing a pre-fold dot (gen=0 < folded_gen=1) in incoming D_r is NOT counted as a real conflict.
  Delta d_prefold;
  d_prefold.st.type = CrdtType::kSet;
  d_prefold.st.InitPayload(CrdtType::kSet);
  d_prefold.st.write_gen = 2;
  d_prefold.st.folded_gen = 1;
  uint32_t dw_cur = d_prefold.st.tables.InternWriter("s1", 1, 2);
  uint32_t dw_rem = d_prefold.st.tables.InternWriter("s2", 1, 3);
  d_prefold.st.ctx.AddRange(dw_cur, 0, 20);
  d_prefold.st.ctx.AddRange(dw_rem, 0, 30);
  d_prefold.st.tombstones[Dot{dw_rem, 30}] = DotList{Dot{dw_cur, 15}};

  MergeStats ms;
  ASSERT_EQ(st.Merge(d_prefold, &ms), CrdtErr::kOk);
  EXPECT_EQ(ms.dot_conflicts, 0u);
  EXPECT_FALSE(ms.changed);
  EXPECT_FALSE(ms.data_changed);

  // An extra dot at gen >= folded_gen in incoming D_r counts as a real conflict and unions into tombstones.
  Delta d_real;
  d_real.st.type = CrdtType::kSet;
  d_real.st.InitPayload(CrdtType::kSet);
  d_real.st.write_gen = 2;
  d_real.st.folded_gen = 1;
  uint32_t rw_cur = d_real.st.tables.InternWriter("s1", 1, 2);
  uint32_t rw_rem = d_real.st.tables.InternWriter("s2", 1, 3);
  d_real.st.ctx.AddRange(rw_cur, 0, 20);
  d_real.st.ctx.AddRange(rw_rem, 0, 30);
  d_real.st.tombstones[Dot{rw_rem, 30}] = DotList{Dot{rw_cur, 15}, Dot{rw_cur, 18}};

  MergeStats ms_real;
  ASSERT_EQ(st.Merge(d_real, &ms_real), CrdtErr::kOk);
  EXPECT_EQ(ms_real.dot_conflicts, 1u);
  EXPECT_TRUE(ms_real.changed);
  EXPECT_TRUE(ms_real.data_changed);
  EXPECT_EQ(st.tombstones.at(Dot{w_rem, 30}).size(), 3u);

  // Peer-only delta advances peers without changing payload, ctx, tombstones, or watermarks.
  Delta d_peer;
  d_peer.st.type = CrdtType::kSet;
  d_peer.st.InitPayload(CrdtType::kSet);
  d_peer.st.write_gen = 2;
  d_peer.st.folded_gen = 1;
  uint32_t ps = d_peer.st.tables.InternSite("s3");
  d_peer.st.peers[ps].write_gen = 2;

  MergeStats ms_peer;
  ASSERT_EQ(st.Merge(d_peer, &ms_peer), CrdtErr::kOk);
  EXPECT_TRUE(ms_peer.changed);
  EXPECT_FALSE(ms_peer.data_changed);
  EXPECT_EQ(ms_peer.dot_conflicts, 0u);
}

TEST(CrdtObjectTest, ExtractDeltaUpgradesToFullWhenRequesterHasReclaimedWriter) {
  CrdtObject st(CrdtType::kSet);
  st.write_gen = 2;
  st.folded_gen = 1;
  uint32_t w_cur = st.tables.InternWriter("s1", 1, 2);
  st.ctx.AddRange(w_cur, 0, 10);
  st.AddSetDot("live", Dot{w_cur, 10});

  // Requester matches folded_gen=1 and includes gc_floor (empty), but still carries a gen=0 writer
  // that `st` has already reclaimed. ExtractDelta must upgrade to FULL so the requester drops it.
  ContextMsg cq;
  cq.write_gen = 2;
  cq.folded_gen = 1;
  uint32_t cw_old = cq.tables.InternWriter("s1", 0, 1);
  uint32_t cw_cur = cq.tables.InternWriter("s1", 1, 2);
  cq.ctx.AddRange(cw_old, 0, 5);
  cq.ctx.AddRange(cw_cur, 0, 10);

  Delta out;
  ASSERT_EQ(st.ExtractDelta(&cq, "s1", &out), CrdtErr::kOk);
  EXPECT_TRUE(out.full);
  EXPECT_TRUE(out.base.Empty());

  // Without the reclaimed gen=0 writer, the same requester receives an incremental (non-full) delta.
  ContextMsg cq_clean;
  cq_clean.write_gen = 2;
  cq_clean.folded_gen = 1;
  uint32_t cc_cur = cq_clean.tables.InternWriter("s1", 1, 2);
  cq_clean.ctx.AddRange(cc_cur, 0, 10);

  Delta out_inc;
  ASSERT_EQ(st.ExtractDelta(&cq_clean, "s1", &out_inc), CrdtErr::kOk);
  EXPECT_FALSE(out_inc.full);
}

TEST(CrdtObjectTest, MergeFullDeltaDropsReclaimedWritersAndCreditsLimits) {
  CrdtObject st(CrdtType::kSet);
  st.write_gen = 1;
  st.folded_gen = 0;
  uint32_t w_drop = st.tables.InternWriter("s1", 0, 1);
  uint32_t w_keep = st.tables.InternWriter("s1", 1, 2);
  st.ctx.AddRange(w_drop, 0, 10);
  st.ctx.AddRange(w_keep, 0, 20);
  st.AddSetDot("old", Dot{w_drop, 10});
  st.AddSetDot("keep", Dot{w_keep, 20});
  st.tombstones[Dot{w_keep, 19}] = DotList{Dot{w_drop, 5}, Dot{w_keep, 15}};
  st.tombstones[Dot{w_drop, 9}] = DotList{Dot{w_drop, 8}};

  Delta full;
  full.full = true;
  full.st.type = CrdtType::kSet;
  full.st.InitPayload(CrdtType::kSet);
  full.st.write_gen = 2;
  full.st.folded_gen = 1;
  uint32_t dw_keep = full.st.tables.InternWriter("s1", 1, 2);
  full.st.ctx.AddRange(dw_keep, 0, 20);
  full.st.AddSetDot("keep", Dot{dw_keep, 20});

  MergeStats ms;
  std::vector<uint32_t> remap;
  ASSERT_EQ(st.Merge(full, &ms, &remap), CrdtErr::kOk);
  EXPECT_TRUE(ms.changed);
  EXPECT_TRUE(ms.data_changed);
  ASSERT_EQ(remap.size(), 2u);
  EXPECT_EQ(remap[w_drop], CrdtState::kDropWriter);
  EXPECT_NE(remap[w_keep], CrdtState::kDropWriter);
  EXPECT_EQ(st.SetCard(), 1u);
  EXPECT_EQ(st.tables.WriterCount(), 1u);
  // Tombstone keyed by dropped writer was removed; surviving tombstone pruned the dropped dot.
  ASSERT_EQ(st.tombstones.size(), 1u);
  EXPECT_EQ(st.tombstones.begin()->second.size(), 1u);
  std::string why;
  EXPECT_TRUE(st.CheckInvariants(&why)) << why;

  // Limit crediting: fill `lim` to kMaxWriters using gen=0 writers; a FULL delta at folded_gen=1
  // that reclaims all gen=0 writers and adds 1 gen=1 writer succeeds, while kMaxWriters+1 fails atomically.
  CrdtObject lim(CrdtType::kSet);
  for (uint64_t i = 0; i < kMaxWriters; ++i) {
    uint32_t w = lim.tables.InternWriter("s1", 0, i + 1);
    lim.ctx.AddRange(w, 0, 1);
  }
  Delta ok_d;
  ok_d.full = true;
  ok_d.st.type = CrdtType::kSet;
  ok_d.st.InitPayload(CrdtType::kSet);
  ok_d.st.write_gen = 2;
  ok_d.st.folded_gen = 1;
  uint32_t ow = ok_d.st.tables.InternWriter("s2", 1, 999);
  ok_d.st.ctx.AddRange(ow, 0, 1);

  // First check atomic rejection when all kMaxWriters gen=0 writers remain unreclaimed (present in
  // over_d.st.ctx) and a new gen=1 writer would push the total to kMaxWriters + 1.
  Delta over_d;
  over_d.full = true;
  over_d.st.type = CrdtType::kSet;
  over_d.st.InitPayload(CrdtType::kSet);
  over_d.st.write_gen = 2;
  over_d.st.folded_gen = 1;
  for (uint64_t i = 0; i < kMaxWriters; ++i) {
    uint32_t w = over_d.st.tables.InternWriter("s1", 0, i + 1);
    over_d.st.ctx.AddRange(w, 0, 1);
  }
  uint32_t extra_w = over_d.st.tables.InternWriter("s2", 1, 999);
  over_d.st.ctx.AddRange(extra_w, 0, 1);
  const auto before_bytes = StateBytes(lim);
  EXPECT_EQ(lim.Merge(over_d, &ms), CrdtErr::kWriterLimit);
  EXPECT_EQ(StateBytes(lim), before_bytes);

  ASSERT_EQ(lim.Merge(ok_d, &ms), CrdtErr::kOk);
  EXPECT_EQ(lim.tables.WriterCount(), 1u);
  EXPECT_TRUE(lim.CheckInvariants(&why)) << why;
}

}  // namespace
