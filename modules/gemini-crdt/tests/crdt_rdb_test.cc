extern "C" {
#include "valkeymodule.h"
}
#include "mock_valkeymodule_io.h"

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
  void SetUp() override { InstallMockValkeyModuleIO(); }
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
  void* null_val = nullptr;
  EXPECT_EQ(DefragCrdt(nullptr, nullptr, &null_val), 0);

  // DefragCrdt relocates all 5 CRDT types and preserves canonical digest & invariants.
  for (CrdtObject* v : SampleValues()) {
    MockDigest before;
    DigestCrdt(before.Handle(), v);
    void* ptr = v;
    EXPECT_EQ(DefragCrdt(nullptr, nullptr, &ptr), 0);
    EXPECT_NE(ptr, static_cast<void*>(v));
    v = static_cast<CrdtObject*>(ptr);
    std::string why;
    EXPECT_TRUE(v->CheckInvariants(&why)) << why;
    MockDigest after;
    DigestCrdt(after.Handle(), v);
    EXPECT_EQ(before.bytes, after.bytes);
    FreeCrdt(v);
  }

  // Large set with 1000 members survives full relocation via DefragCrdt.
  {
    MockDigest before;
    DigestCrdt(before.Handle(), big);
    void* ptr = big;
    EXPECT_EQ(DefragCrdt(nullptr, nullptr, &ptr), 0);
    EXPECT_NE(ptr, static_cast<void*>(big));
    big = static_cast<CrdtObject*>(ptr);
    EXPECT_EQ(big->SetCard(), 1001u);
    std::string why;
    EXPECT_TRUE(big->CheckInvariants(&why)) << why;
    MockDigest after;
    DigestCrdt(after.Handle(), big);
    EXPECT_EQ(before.bytes, after.bytes);
  }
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
  ps.RememberGen(b_multi, DeletedGenInfo{12, 10, {"dc2", "dc3"}});
  // Insert > kMaxSingleSiteRemembered single-site keys: must NEVER evict b_multi or poison unrelated keys!
  for (size_t i = 1; i <= CrdtProcessState::kMaxSingleSiteRemembered + 5; ++i) {
    uint64_t b = KeyBinding(0, "other_key_" + std::to_string(i));
    ps.RememberGen(b, DeletedGenInfo{2, 0, {}});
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

  // Persist via AuxSaveCrdt2 (current AUX v4 format), wipe process state, reload via AuxLoadCrdt.
  uint64_t b_live = KeyBinding(0, "surviving_remembered");
  ps.RememberGen(b_live, DeletedGenInfo{20, 18, {"dc2"}});
  MockRdbStream stream;
  AuxSaveCrdt2(stream.IO(), VALKEYMODULE_AUX_AFTER_RDB);
  ps.ClearRememberedGens();
  EXPECT_EQ(ps.RecallWriteGen(b_multi), 0u);
  EXPECT_EQ(ps.RecallWriteGen(b_live), 0u);

  stream.Rewind();
  ASSERT_EQ(AuxLoadCrdt(stream.IO(), kCrdtRdbEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_OK);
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

  // Unrelated live (0,0) key never skips generations: concurrent peer +7 survives local CLEAR + fold!
  Node a("dc1", CrdtType::kCounter, 10), b("dc2", CrdtType::kCounter, 20);
  ASSERT_EQ(a.Incr(10), CrdtErr::kOk);
  SyncAll({&a, &b});
  ASSERT_EQ(b.Incr(7), CrdtErr::kOk);
  LocalEnv env_a = a.Env();
  env_a.min_write_gen = ps.RecallWriteGen(KeyBinding(0, "unrelated_live_0_0"));
  EXPECT_EQ(env_a.min_write_gen, 0u);
  Delta d_clr;
  LocalResult res;
  ASSERT_EQ(a.obj->Clear(env_a, &d_clr, &res), CrdtErr::kOk);
  EXPECT_EQ(a.obj->write_gen, 0u);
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

  // Reject any unsupported AUX version cleanly without mutating process state.
  for (uint64_t bad_ver : {0u, 1u, 2u, 3u, 5u, 99u}) {
    MockRdbStream unsupported;
    ValkeyModule_SaveUnsigned(unsupported.IO(), bad_ver);
    ValkeyModule_SaveUnsigned(unsupported.IO(), 0);
    ValkeyModule_SaveUnsigned(unsupported.IO(), 0);
    ps.ClearRememberedGens();
    unsupported.Rewind();
    EXPECT_EQ(AuxLoadCrdt(unsupported.IO(), kCrdtRdbEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_ERR)
        << "bad_ver=" << bad_ver;
    EXPECT_EQ(ps.GetRecoveryStats().pending_recovery_entries, 0u);
  }

  // Reject malformed pending_recovery entry with zero required peers (np == 0).
  MockRdbStream bad_np;
  ValkeyModule_SaveUnsigned(bad_np.IO(), 4);  // ver = 4
  ValkeyModule_SaveUnsigned(bad_np.IO(), 0);  // scount = 0
  ValkeyModule_SaveUnsigned(bad_np.IO(), 1);  // pcount = 1
  ValkeyModule_SaveUnsigned(bad_np.IO(), KeyBinding(0, "bad_np"));
  ValkeyModule_SaveUnsigned(bad_np.IO(), 2);  // wg
  ValkeyModule_SaveUnsigned(bad_np.IO(), 1);  // fg
  ValkeyModule_SaveUnsigned(bad_np.IO(), 0);  // np = 0 (invalid)
  bad_np.Rewind();
  EXPECT_EQ(AuxLoadCrdt(bad_np.IO(), kCrdtRdbEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_ERR);

  // Reject bad encver or truncated AUX payload.
  stream.Rewind();
  EXPECT_EQ(AuxLoadCrdt(stream.IO(), 1, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_ERR);
  stream.buf.resize(4);
  stream.Rewind();
  EXPECT_EQ(AuxLoadCrdt(stream.IO(), kCrdtRdbEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_ERR);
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
    bulk.emplace_back(i, DeletedGenInfo{2, 1, {"B"}});
  }
  ps.MergeLoadedState({}, &bulk);
  bulk.clear();
  bulk.shrink_to_fit();

  auto stats = ps.GetRecoveryStats();
  ASSERT_EQ(stats.pending_recovery_entries, kCount);
  EXPECT_GT(stats.pending_recovery_bytes, kCount * sizeof(DeletedGenInfo));

  MockRdbStream stream;
  AuxSaveCrdt2(stream.IO(), VALKEYMODULE_AUX_AFTER_RDB);
  ASSERT_EQ(ValkeyModule_IsIOError(stream.IO()), 0);

  ps.ClearRememberedGens();
  EXPECT_EQ(ps.GetRecoveryStats().pending_recovery_entries, 0u);
  EXPECT_EQ(ps.GetRecoveryStats().pending_recovery_bytes, 0u);

  stream.Rewind();
  ASSERT_EQ(AuxLoadCrdt(stream.IO(), kCrdtRdbEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_OK);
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
  ValkeyModule_SaveUnsigned(bad.IO(), 4);              // ver = 4
  ValkeyModule_SaveUnsigned(bad.IO(), 0);              // scount = 0
  ValkeyModule_SaveUnsigned(bad.IO(), 1000000000ULL);  // bogus pcount with no payload
  bad.Rewind();
  EXPECT_EQ(AuxLoadCrdt(bad.IO(), kCrdtRdbEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_ERR);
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
