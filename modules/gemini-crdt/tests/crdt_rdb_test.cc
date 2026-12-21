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

  // Pre-release AUX v1 compatibility loader preserves had_peers=1 via require_any_peer=true.
  MockRdbStream v1;
  uint64_t b_v1 = KeyBinding(0, "v1_multisite_key");
  RedisModule_SaveUnsigned(v1.IO(), 1);     // ver = 1
  RedisModule_SaveUnsigned(v1.IO(), 0);     // ev_wg
  RedisModule_SaveUnsigned(v1.IO(), 0);     // ev_fg
  RedisModule_SaveUnsigned(v1.IO(), 0);     // ev_hp
  RedisModule_SaveUnsigned(v1.IO(), 1);     // count = 1
  RedisModule_SaveUnsigned(v1.IO(), b_v1);  // binding
  RedisModule_SaveUnsigned(v1.IO(), 2);     // wg
  RedisModule_SaveUnsigned(v1.IO(), 1);     // fg
  RedisModule_SaveUnsigned(v1.IO(), 1);     // hp = 1
  ps.ClearRememberedGens();
  v1.Rewind();
  ASSERT_EQ(AuxLoadCrdt(v1.IO(), kCrdtRdbEncVer, REDISMODULE_AUX_AFTER_RDB), REDISMODULE_OK);
  DeletedGenInfo v1_got;
  ASSERT_TRUE(ps.RecallKeyGen(b_v1, &v1_got));
  EXPECT_EQ(v1_got.write_gen, 2u);
  EXPECT_EQ(v1_got.folded_gen, 1u);
  EXPECT_TRUE(v1_got.require_any_peer);
  EXPECT_TRUE(v1_got.HasRecovery());

  // Reject bad encver or truncated AUX payload.
  stream.Rewind();
  EXPECT_EQ(AuxLoadCrdt(stream.IO(), 1, REDISMODULE_AUX_AFTER_RDB), REDISMODULE_ERR);
  stream.buf.resize(4);
  stream.Rewind();
  EXPECT_EQ(AuxLoadCrdt(stream.IO(), kCrdtRdbEncVer, REDISMODULE_AUX_AFTER_RDB), REDISMODULE_ERR);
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
