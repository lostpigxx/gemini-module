#define REDISMODULE_EXPERIMENTAL_API
extern "C" {
#include "redismodule.h"
}
#include "mock_redismodule_io.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "crdt_codec.h"
#include "crdt_object.h"
#include "crdt_test_util.h"
#include "crdt_type.h"

using namespace gemini_crdt;
using namespace gemini_crdt::testutil;

namespace {

class CrdtRdbTest : public ::testing::Test {
 protected:
  void SetUp() override { InstallMockRedisModuleIO(); }
};

// Moves a node's object into a module-allocated value (as stored in the keyspace).
CrdtObject* ToModuleValue(const CrdtObject& src) {
  CrdtObject* v = NewCrdtObject(src.type);
  src.CloneInto(v);
  return v;
}

std::vector<CrdtObject*> SampleValues() {
  std::vector<CrdtObject*> out;
  Node c("dc1", CrdtType::kCounter, 1), c2("dc2", CrdtType::kCounter, 2);
  (void)c.Incr(5);
  (void)c2.Incr(-9);
  SyncAll({&c, &c2});
  (void)c.Clear();
  out.push_back(ToModuleValue(*c.obj));

  Node s("dc1", CrdtType::kSet, 3), s2("dc2", CrdtType::kSet, 4);
  s.auto_gc = s2.auto_gc = false;
  (void)s.Add({"a", "b", "c"});
  SyncAll({&s, &s2});
  (void)s2.Rem({"b"});
  SyncAll({&s, &s2});
  out.push_back(ToModuleValue(*s.obj));

  Node l("dc1", CrdtType::kLww, 5);
  (void)l.Set("x");
  (void)l.Set("y");
  out.push_back(ToModuleValue(*l.obj));

  Node m("dc1", CrdtType::kMvReg, 6);
  (void)m.Set("v");
  out.push_back(ToModuleValue(*m.obj));

  Node mp("dc1", CrdtType::kMap, 7);
  (void)mp.MapSet({{"f", "v"}, {"g", "w"}});
  (void)mp.MapIncr("n", 3);
  (void)mp.MapDel({"g"});
  out.push_back(ToModuleValue(*mp.obj));
  for (CrdtObject* o : out) o->binding = KeyBinding(0, "k");
  return out;
}

// Returns sample value `i` and frees the others.
CrdtObject* OneSample(size_t i) {
  std::vector<CrdtObject*> all = SampleValues();
  CrdtObject* keep = all[i];
  for (CrdtObject* o : all) {
    if (o != keep) FreeCrdt(o);
  }
  return keep;
}

TEST_F(CrdtRdbTest, RdbSaveLoadRoundTripAndDigest) {
  for (CrdtObject* v : SampleValues()) {
    v->own = OwnWriter{true, 0, 1};
    MockRdbStream stream;
    RdbSaveCrdt(stream.IO(), v);
    stream.Rewind();
    void* raw = RdbLoadCrdt(stream.IO(), kCrdtRdbEncVer);
    ASSERT_NE(raw, nullptr) << CrdtTypeName(v->type);
    auto* loaded = static_cast<CrdtObject*>(raw);
    EXPECT_EQ(loaded->binding, v->binding);
    EXPECT_FALSE(loaded->own.valid);
    EXPECT_EQ(Hex(*loaded), Hex(*v));
    EXPECT_EQ(StateBytes(*loaded), StateBytes(*v));

    MockDigest d1, d2;
    DigestCrdt(d1.Handle(), v);
    DigestCrdt(d2.Handle(), loaded);
    EXPECT_TRUE(d1.ended);
    EXPECT_EQ(d1.bytes.size(), 16u);
    EXPECT_EQ(d1.bytes, d2.bytes);
    FreeCrdt(loaded);
    FreeCrdt(v);
  }
}

TEST_F(CrdtRdbTest, RdbLoadRejectsBadInput) {
  CrdtObject* v = OneSample(1);
  MockRdbStream stream;
  RdbSaveCrdt(stream.IO(), v);
  stream.Rewind();
  EXPECT_EQ(RdbLoadCrdt(stream.IO(), kCrdtRdbEncVer + 1), nullptr);
  stream.Rewind();
  EXPECT_EQ(RdbLoadCrdt(stream.IO(), 0), nullptr);

  // Corrupt one byte inside the encoding (after the 8-byte length prefix of the mock).
  MockRdbStream corrupt;
  RdbSaveCrdt(corrupt.IO(), v);
  corrupt.buf[8 + 4] = 9;  // codec version
  corrupt.Rewind();
  EXPECT_EQ(RdbLoadCrdt(corrupt.IO(), kCrdtRdbEncVer), nullptr);

  // Truncated stream: IO error.
  MockRdbStream trunc;
  RdbSaveCrdt(trunc.IO(), v);
  trunc.buf.resize(trunc.buf.size() - 3);
  trunc.Rewind();
  EXPECT_EQ(RdbLoadCrdt(trunc.IO(), kCrdtRdbEncVer), nullptr);
  FreeCrdt(v);
}

TEST_F(CrdtRdbTest, CopyKeepsBindingDropsOwnAndIsIsolated) {
  CrdtObject* v = OneSample(1);
  v->own = OwnWriter{true, 0, 3};
  void* raw = CopyCrdt2(nullptr, v);
  ASSERT_NE(raw, nullptr);
  auto* copy = static_cast<CrdtObject*>(raw);
  EXPECT_EQ(copy->binding, v->binding);
  EXPECT_FALSE(copy->own.valid);
  EXPECT_EQ(StateBytes(*copy), StateBytes(*v));
  MockDigest d1, d2;
  DigestCrdt(d1.Handle(), v);
  DigestCrdt(d2.Handle(), copy);
  EXPECT_EQ(d1.bytes, d2.bytes);
  // Mutating the copy does not affect the source.
  Node n("dc3", CrdtType::kSet, 9);
  Delta d;
  LocalResult r;
  ASSERT_EQ(copy->SetAdd(n.Env(), {"new"}, &d, &r), CrdtErr::kOk);
  EXPECT_EQ(copy->SetCard(), v->SetCard() + 1);
  std::string why;
  EXPECT_TRUE(v->CheckInvariants(&why)) << why;
  EXPECT_TRUE(copy->CheckInvariants(&why)) << why;
  FreeCrdt(copy);
  FreeCrdt(v);
}

TEST_F(CrdtRdbTest, MemUsageAndFreeEffort) {
  auto expected_effort = [](const CrdtObject* v) {
    size_t e = v->EntriesCount() + v->tombstones.size() + v->ctx.WriterCount() + v->peers.size() + 1;
    if (const CounterState* c = v->Counter()) e += c->slots.size() + c->bases.size();
    if (const MapState* m = v->Map()) e += m->fields.size();
    return e;
  };
  for (CrdtObject* v : SampleValues()) {
    size_t mem = CrdtMemUsage2(nullptr, v, 0);
    EXPECT_GT(mem, sizeof(CrdtObject));
    EXPECT_EQ(FreeEffortCrdt2(nullptr, v), expected_effort(v));
    FreeCrdt(v);
  }
  Node s("dc1", CrdtType::kSet, 1);
  (void)s.Add({"a"});
  CrdtObject* small = ToModuleValue(*s.obj);
  std::vector<std::string> many;
  for (int i = 0; i < 1000; ++i) many.push_back("member-" + std::to_string(i));
  for (const auto& m : many) (void)s.Add({m});
  CrdtObject* big = ToModuleValue(*s.obj);
  EXPECT_GT(CrdtMemUsage2(nullptr, big, 0), CrdtMemUsage2(nullptr, small, 0) + 1000 * 16);
  EXPECT_EQ(FreeEffortCrdt2(nullptr, big), expected_effort(big));
  EXPECT_EQ(CrdtMemUsage2(nullptr, nullptr, 0), 0u);
  EXPECT_EQ(DefragCrdt(nullptr, nullptr, nullptr), 0);
  FreeCrdt(small);
  FreeCrdt(big);
}

TEST_F(CrdtRdbTest, UnlinkRecordsWriteGenAndDestroyDoesNotPoison) {
  auto& ps = GetCrdtProcessState();
  ps.ClearRememberedGens();
  // Multi-site object unlink records write_gen, folded_gen, and required peer sites in pending_recovery_.
  uint64_t b_unlink = KeyBinding(0, "unlink_gen_key");
  CrdtObject* v1 = NewCrdtObject(CrdtType::kCounter);
  v1->binding = b_unlink;
  v1->write_gen = 7;
  v1->folded_gen = 5;
  v1->tables.InternSite("dc2");
  EXPECT_EQ(ps.RecallWriteGen(b_unlink), 0u);
  UnlinkCrdt2(nullptr, v1);
  DeletedGenInfo got;
  ASSERT_TRUE(ps.RecallKeyGen(b_unlink, &got));
  EXPECT_EQ(got.write_gen, 7u);
  EXPECT_EQ(got.folded_gen, 5u);
  EXPECT_EQ(got.required_peers, (std::set<std::string>{"dc2"}));
  EXPECT_TRUE(got.HasRecovery());
  DestroyCrdtObject(v1);

  // Single-site object unlink records write_gen without activating multi-site recovery.
  uint64_t b_single = KeyBinding(0, "unlink_single_site_key");
  CrdtObject* v_single = NewCrdtObject(CrdtType::kCounter);
  v_single->binding = b_single;
  v_single->write_gen = 4;
  v_single->folded_gen = 2;
  UnlinkCrdt2(nullptr, v_single);
  DeletedGenInfo got_single;
  ASSERT_TRUE(ps.RecallKeyGen(b_single, &got_single));
  EXPECT_EQ(got_single.write_gen, 4u);
  EXPECT_FALSE(got_single.HasRecovery());
  DestroyCrdtObject(v_single);

  // DestroyCrdtObject (used on error/discard paths) must not pollute RememberGen.
  uint64_t b_discard = KeyBinding(0, "discard_gen_key");
  CrdtObject* v2 = NewCrdtObject(CrdtType::kCounter);
  v2->binding = b_discard;
  v2->write_gen = 99;
  DestroyCrdtObject(v2);
  EXPECT_EQ(ps.RecallWriteGen(b_discard), 0u);
  ps.ClearRememberedGens();
}

TEST_F(CrdtRdbTest, AuxSaveLoadRoundTripAndEvictionFloor) {
  auto& ps = GetCrdtProcessState();
  ps.ClearRememberedGens();
  uint64_t b_multi = KeyBinding(0, "multisite_key_0");
  ps.RememberGen(b_multi, DeletedGenInfo{12, 10, {"dc2", "dc3"}, false});
  // Insert > kMaxSingleSiteRemembered single-site keys: must NEVER evict b_multi or poison unrelated keys!
  for (size_t i = 1; i <= CrdtProcessState::kMaxSingleSiteRemembered + 5; ++i) {
    uint64_t b = KeyBinding(0, "other_key_" + std::to_string(i));
    ps.RememberGen(b, DeletedGenInfo{2, 0, {}, false});
  }
  DeletedGenInfo multi_got;
  ASSERT_TRUE(ps.RecallKeyGen(b_multi, &multi_got));
  EXPECT_EQ(multi_got.write_gen, 12u);
  EXPECT_EQ(multi_got.folded_gen, 10u);
  EXPECT_EQ(multi_got.required_peers, (std::set<std::string>{"dc2", "dc3"}));
  // Unrelated brand-new or live (0,0) keys inherit NOTHING (write_gen == 0, no recovery).
  DeletedGenInfo brand_new;
  EXPECT_FALSE(ps.RecallKeyGen(KeyBinding(0, "brand_new_unrelated"), &brand_new));
  EXPECT_EQ(ps.RecallWriteGen(KeyBinding(0, "brand_new_unrelated")), 0u);

  // Persist via AuxSaveCrdt2 (AUX v4), wipe process state, reload via AuxLoadCrdt.
  uint64_t b_live = KeyBinding(0, "surviving_remembered");
  ps.RememberGen(b_live, DeletedGenInfo{20, 18, {"dc2"}, false});
  MockRdbStream stream;
  AuxSaveCrdt2(stream.IO(), REDISMODULE_AUX_AFTER_RDB);
  ps.ClearRememberedGens();
  EXPECT_EQ(ps.RecallWriteGen(b_multi), 0u);
  EXPECT_EQ(ps.RecallWriteGen(b_live), 0u);

  stream.Rewind();
  ASSERT_EQ(AuxLoadCrdt(stream.IO(), kCrdtRdbEncVer, REDISMODULE_AUX_AFTER_RDB), REDISMODULE_OK);
  ASSERT_TRUE(ps.RecallKeyGen(b_multi, &multi_got));
  EXPECT_EQ(multi_got.write_gen, 12u);
  EXPECT_EQ(multi_got.folded_gen, 10u);
  EXPECT_EQ(multi_got.required_peers, (std::set<std::string>{"dc2", "dc3"}));
  EXPECT_EQ(ps.RecallWriteGen(KeyBinding(0, "brand_new_unrelated")), 0u);
  DeletedGenInfo live_got;
  ASSERT_TRUE(ps.RecallKeyGen(b_live, &live_got));
  EXPECT_EQ(live_got.write_gen, 20u);
  EXPECT_EQ(live_got.folded_gen, 18u);
  EXPECT_EQ(live_got.required_peers, (std::set<std::string>{"dc2"}));

  // Clean pre-release AUX v1/v2/v3 (ev_wg == 0) and clean AUX v5 (legacy_ev_wg == 0) migrate losslessly.
  for (uint64_t ver : {1u, 2u, 3u, 5u}) {
    MockRdbStream clean;
    uint64_t b_kept = KeyBinding(0, "legacy_clean_" + std::to_string(ver));
    RedisModule_SaveUnsigned(clean.IO(), ver);
    if (ver == 1) {
      RedisModule_SaveUnsigned(clean.IO(), 0);  // ev_wg = 0
      RedisModule_SaveUnsigned(clean.IO(), 0);  // ev_fg = 0
      RedisModule_SaveUnsigned(clean.IO(), 0);  // ev_hp = 0
      RedisModule_SaveUnsigned(clean.IO(), 1);  // count = 1
      RedisModule_SaveUnsigned(clean.IO(), b_kept);
      RedisModule_SaveUnsigned(clean.IO(), 4);  // wg
      RedisModule_SaveUnsigned(clean.IO(), 3);  // fg
      RedisModule_SaveUnsigned(clean.IO(), 1);  // hp = 1
    } else if (ver == 2 || ver == 3) {
      RedisModule_SaveUnsigned(clean.IO(), 0);  // ev_wg = 0
      RedisModule_SaveUnsigned(clean.IO(), 1);  // count = 1
      RedisModule_SaveUnsigned(clean.IO(), b_kept);
      RedisModule_SaveUnsigned(clean.IO(), 4);  // wg
      RedisModule_SaveUnsigned(clean.IO(), 3);  // fg
      RedisModule_SaveUnsigned(clean.IO(), 1);  // np = 1
      RedisModule_SaveStringBuffer(clean.IO(), "dc2", 3);
      if (ver == 3) RedisModule_SaveUnsigned(clean.IO(), 0);  // acount = 0
    } else {
      RedisModule_SaveUnsigned(clean.IO(), 0);  // legacy_ev_wg = 0
      RedisModule_SaveUnsigned(clean.IO(), 0);  // scount = 0
      RedisModule_SaveUnsigned(clean.IO(), 1);  // pcount = 1
      RedisModule_SaveUnsigned(clean.IO(), b_kept);
      RedisModule_SaveUnsigned(clean.IO(), 4);  // wg
      RedisModule_SaveUnsigned(clean.IO(), 3);  // fg
      RedisModule_SaveUnsigned(clean.IO(), 0);  // rap
      RedisModule_SaveUnsigned(clean.IO(), 1);  // np = 1
      RedisModule_SaveStringBuffer(clean.IO(), "dc2", 3);
    }
    ps.ClearRememberedGens();
    clean.Rewind();
    ASSERT_EQ(AuxLoadCrdt(clean.IO(), kCrdtRdbEncVer, REDISMODULE_AUX_AFTER_RDB), REDISMODULE_OK) << "ver=" << ver;
    DeletedGenInfo kept_got;
    ASSERT_TRUE(ps.RecallKeyGen(b_kept, &kept_got));
    EXPECT_EQ(kept_got.write_gen, 4u);
    EXPECT_EQ(kept_got.folded_gen, 3u);
    EXPECT_TRUE(kept_got.HasRecovery());
    if (ver == 1) {
      EXPECT_TRUE(kept_got.require_any_peer);
    } else {
      EXPECT_EQ(kept_got.required_peers, (std::set<std::string>{"dc2"}));
    }
    // Unrelated live (0,0) key never skips generations: concurrent peer +7 survives local CLEAR + fold!
    Node a("dc1", CrdtType::kCounter, 10), b("dc2", CrdtType::kCounter, 20);
    ASSERT_EQ(a.Incr(10), CrdtErr::kOk);
    SyncAll({&a, &b});
    ASSERT_EQ(b.Incr(7), CrdtErr::kOk);  // concurrent unsynced +7 on B
    LocalEnv env_a = a.Env();
    env_a.min_write_gen = ps.RecallWriteGen(KeyBinding(0, "unrelated_live_0_0"));
    EXPECT_EQ(env_a.min_write_gen, 0u);
    Delta d_clr;
    LocalResult res;
    ASSERT_EQ(a.obj->Clear(env_a, &d_clr, &res), CrdtErr::kOk);
    EXPECT_EQ(a.obj->write_gen, 0u);  // Must NOT skip to gen 2!
    SyncAll({&a, &b});
    a.CompactStep();
    SyncAll({&a, &b});
    a.CompactStep();
    SyncAll({&a, &b});
    a.CompactStep();
    SyncAll({&a, &b});
    EXPECT_EQ(a.obj->folded_gen, 1u);
    EXPECT_EQ(b.obj->folded_gen, 1u);
    EXPECT_EQ(a.obj->CounterValue(), 7);
    EXPECT_EQ(b.obj->CounterValue(), 7);
  }

  // Lossy pre-release AUX v1/v2/v3/v5 snapshots with non-zero eviction floor MUST be explicitly
  // rejected (REDISMODULE_ERR) rather than silently losing data or skipping generations on live keys.
  for (uint64_t ver : {1u, 2u, 3u, 5u}) {
    MockRdbStream lossy;
    RedisModule_SaveUnsigned(lossy.IO(), ver);
    if (ver == 1) {
      RedisModule_SaveUnsigned(lossy.IO(), 2);  // ev_wg = 2
      RedisModule_SaveUnsigned(lossy.IO(), 1);  // ev_fg = 1
      RedisModule_SaveUnsigned(lossy.IO(), 1);  // ev_hp = 1
      RedisModule_SaveUnsigned(lossy.IO(), 0);  // count = 0
    } else if (ver == 2 || ver == 3) {
      RedisModule_SaveUnsigned(lossy.IO(), 2);  // ev_wg = 2
      RedisModule_SaveUnsigned(lossy.IO(), 0);  // count = 0
      if (ver == 3) RedisModule_SaveUnsigned(lossy.IO(), 0);
    } else {
      RedisModule_SaveUnsigned(lossy.IO(), 2);  // legacy_ev_wg = 2
      RedisModule_SaveUnsigned(lossy.IO(), 0);  // scount = 0
      RedisModule_SaveUnsigned(lossy.IO(), 0);  // pcount = 0
    }
    ps.ClearRememberedGens();
    lossy.Rewind();
    EXPECT_EQ(AuxLoadCrdt(lossy.IO(), kCrdtRdbEncVer, REDISMODULE_AUX_AFTER_RDB), REDISMODULE_ERR) << "ver=" << ver;
    EXPECT_EQ(ps.GetRecoveryStats().pending_recovery_entries, 0u);
  }
  // AUX v1 with ev_wg=0 but ev_fg>0 or ev_hp>0 is also lossy and rejected.
  for (uint64_t flags : {1u, 2u}) {
    MockRdbStream lossy_v1;
    RedisModule_SaveUnsigned(lossy_v1.IO(), 1);
    RedisModule_SaveUnsigned(lossy_v1.IO(), 0);                 // ev_wg = 0
    RedisModule_SaveUnsigned(lossy_v1.IO(), flags == 1 ? 1 : 0);  // ev_fg
    RedisModule_SaveUnsigned(lossy_v1.IO(), flags == 2 ? 1 : 0);  // ev_hp
    RedisModule_SaveUnsigned(lossy_v1.IO(), 0);                 // count = 0
    lossy_v1.Rewind();
    EXPECT_EQ(AuxLoadCrdt(lossy_v1.IO(), kCrdtRdbEncVer, REDISMODULE_AUX_AFTER_RDB), REDISMODULE_ERR);
  }

  // Native AUX v4 round-trip compatibility check.
  MockRdbStream v4;
  uint64_t b_v4 = KeyBinding(0, "v4_pending_key");
  RedisModule_SaveUnsigned(v4.IO(), 4);  // ver = 4
  RedisModule_SaveUnsigned(v4.IO(), 0);  // scount = 0
  RedisModule_SaveUnsigned(v4.IO(), 1);  // pcount = 1
  RedisModule_SaveUnsigned(v4.IO(), b_v4);
  RedisModule_SaveUnsigned(v4.IO(), 6);
  RedisModule_SaveUnsigned(v4.IO(), 5);
  RedisModule_SaveUnsigned(v4.IO(), 0);
  RedisModule_SaveUnsigned(v4.IO(), 1);
  RedisModule_SaveStringBuffer(v4.IO(), "dc2", 3);
  ps.ClearRememberedGens();
  v4.Rewind();
  ASSERT_EQ(AuxLoadCrdt(v4.IO(), kCrdtRdbEncVer, REDISMODULE_AUX_AFTER_RDB), REDISMODULE_OK);
  DeletedGenInfo v4_got;
  ASSERT_TRUE(ps.RecallKeyGen(b_v4, &v4_got));
  EXPECT_EQ(v4_got.write_gen, 6u);
  EXPECT_EQ(v4_got.folded_gen, 5u);
  EXPECT_EQ(v4_got.required_peers, (std::set<std::string>{"dc2"}));

  // Reject bad encver or truncated AUX payload.
  stream.Rewind();
  EXPECT_EQ(AuxLoadCrdt(stream.IO(), 1, REDISMODULE_AUX_AFTER_RDB), REDISMODULE_ERR);
  stream.buf.resize(4);
  stream.Rewind();
  EXPECT_EQ(AuxLoadCrdt(stream.IO(), kCrdtRdbEncVer, REDISMODULE_AUX_AFTER_RDB), REDISMODULE_ERR);
  ps.ClearRememberedGens();
}

TEST_F(CrdtRdbTest, AuxSaveLoadBeyondMillionPendingRecoveryAndRejectsTruncatedHugeCount) {
  auto& ps = GetCrdtProcessState();
  ps.ClearRememberedGens();

  // PR #118 rev5 P1 (5000294510): any legitimately saved pending_recovery_ count (including >1,000,000)
  // must round-trip cleanly without AuxLoadCrdt rejecting its own snapshot.
  constexpr uint64_t kCount = 1000001;
  std::vector<std::pair<uint64_t, DeletedGenInfo>> bulk;
  bulk.reserve(kCount);
  for (uint64_t i = 1; i <= kCount; ++i) {
    bulk.emplace_back(i, DeletedGenInfo{2, 1, {"B"}, false});
  }
  ps.MergeLoadedState({}, &bulk);
  bulk.clear();
  bulk.shrink_to_fit();

  auto stats = ps.GetRecoveryStats();
  ASSERT_EQ(stats.pending_recovery_entries, kCount);
  EXPECT_GT(stats.pending_recovery_bytes, kCount * sizeof(DeletedGenInfo));

  MockRdbStream stream;
  AuxSaveCrdt2(stream.IO(), REDISMODULE_AUX_AFTER_RDB);
  ASSERT_EQ(RedisModule_IsIOError(stream.IO()), 0);

  ps.ClearRememberedGens();
  EXPECT_EQ(ps.GetRecoveryStats().pending_recovery_entries, 0u);
  EXPECT_EQ(ps.GetRecoveryStats().pending_recovery_bytes, 0u);

  stream.Rewind();
  ASSERT_EQ(AuxLoadCrdt(stream.IO(), kCrdtRdbEncVer, REDISMODULE_AUX_AFTER_RDB), REDISMODULE_OK);
  EXPECT_EQ(ps.GetRecoveryStats().pending_recovery_entries, kCount);
  DeletedGenInfo first_got, last_got;
  ASSERT_TRUE(ps.RecallKeyGen(1, &first_got));
  ASSERT_TRUE(ps.RecallKeyGen(kCount, &last_got));
  EXPECT_EQ(first_got.write_gen, 2u);
  EXPECT_EQ(first_got.folded_gen, 1u);
  EXPECT_EQ(first_got.required_peers, (std::set<std::string>{"B"}));
  EXPECT_EQ(last_got.write_gen, 2u);
  EXPECT_EQ(last_got.folded_gen, 1u);
  EXPECT_EQ(last_got.required_peers, (std::set<std::string>{"B"}));

  // Corrupted/truncated stream claiming a huge pcount must fail cleanly without OOM or state mutation.
  ps.ClearRememberedGens();
  MockRdbStream bad;
  RedisModule_SaveUnsigned(bad.IO(), 4);              // ver = 4
  RedisModule_SaveUnsigned(bad.IO(), 0);              // scount = 0
  RedisModule_SaveUnsigned(bad.IO(), 1000000000ULL);  // bogus pcount with no payload
  bad.Rewind();
  EXPECT_EQ(AuxLoadCrdt(bad.IO(), kCrdtRdbEncVer, REDISMODULE_AUX_AFTER_RDB), REDISMODULE_ERR);
  EXPECT_EQ(ps.GetRecoveryStats().pending_recovery_entries, 0u);
  ps.ClearRememberedGens();
}

TEST_F(CrdtRdbTest, AofRewriteSingleChunk) {
  CrdtObject* v = OneSample(0);
  MockAofStream aof;
  AofRewriteCrdt(aof.IO(), nullptr, v);
  ASSERT_EQ(aof.commands.size(), 1u);
  const auto& c = aof.commands[0];
  EXPECT_EQ(c.cmdname, "CRDT.LOADCHUNK");
  ASSERT_EQ(c.args.size(), 4u);
  EXPECT_EQ(c.args[0], "<key>");
  EXPECT_EQ(c.args[1], "0");
  EXPECT_EQ(c.args[2], "1");
  CrdtObject dec;
  ASSERT_EQ(DecodeState(c.args[3], &dec), CrdtErr::kOk);
  EXPECT_EQ(StateBytes(dec), StateBytes(*v));
  EXPECT_EQ(dec.binding, v->binding);
  FreeCrdt(v);
}

TEST_F(CrdtRdbTest, AofRewriteMultipleChunks) {
  Node s("dc1", CrdtType::kSet, 1);
  std::vector<std::string> members;
  for (int i = 0; i < 3000; ++i) members.push_back(std::string(64, 'a' + (i % 26)) + std::to_string(i));
  std::vector<std::string_view> views(members.begin(), members.end());
  ASSERT_EQ(s.Add(views), CrdtErr::kOk);
  CrdtObject* v = ToModuleValue(*s.obj);
  std::string enc;
  EncodeState(*v, &enc);
  ASSERT_GT(enc.size(), 2 * kAofChunkSize);
  MockAofStream aof;
  AofRewriteCrdt(aof.IO(), nullptr, v);
  size_t expect_chunks = (enc.size() + kAofChunkSize - 1) / kAofChunkSize;
  ASSERT_EQ(aof.commands.size(), expect_chunks);
  std::string joined;
  for (size_t i = 0; i < aof.commands.size(); ++i) {
    const auto& c = aof.commands[i];
    EXPECT_EQ(c.cmdname, "CRDT.LOADCHUNK");
    EXPECT_EQ(c.args[1], std::to_string(i));
    EXPECT_EQ(c.args[2], std::to_string(expect_chunks));
    EXPECT_LE(c.args[3].size(), kAofChunkSize);
    joined += c.args[3];
  }
  EXPECT_EQ(joined, enc);
  FreeCrdt(v);
}

}  // namespace
