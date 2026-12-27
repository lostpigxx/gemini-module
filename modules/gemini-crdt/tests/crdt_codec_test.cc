#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

#include "crdt_codec.h"
#include "crdt_object.h"
#include "crdt_test_util.h"

using namespace gemini_crdt;
using namespace gemini_crdt::testutil;

namespace {

// ---------------------------------------------------------------------------
// Byte builder for hand-crafted encodings
// ---------------------------------------------------------------------------

struct B {
  std::string s;
  B& Hdr(uint8_t kind, uint8_t type, uint8_t flags = 0, uint8_t ver = 2) {
    s.append("GMCD", 4);
    s.push_back(static_cast<char>(ver));
    s.push_back(static_cast<char>(kind));
    s.push_back(static_cast<char>(type));
    s.push_back(static_cast<char>(flags));
    return *this;
  }
  B& V(uint64_t v) {
    AppendVarint(&s, v);
    return *this;
  }
  B& Raw(std::string_view r) {
    s.append(r.data(), r.size());
    return *this;
  }
  B& U64(uint64_t v) {
    for (int i = 0; i < 8; ++i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
    return *this;
  }
  B& Str(std::string_view v) {
    V(v.size());
    return Raw(v);
  }
  // Tables with one site "dc1" and `n` writers of that site at `gen` (wids 1..n).
  B& Tables1(size_t n = 1, uint64_t gen = 0) {
    V(1).Str("dc1").V(n);
    for (size_t i = 0; i < n; ++i) V(0).V(gen).U64(i + 1);
    return *this;
  }
  B& Gens(uint64_t wg = 0, uint64_t fg = 0) { return V(wg).V(fg); }
  // Context: writer 0 knows (lo, hi].
  B& Ctx1(uint64_t lo, uint64_t hi) { return V(1).V(0).V(1).V(lo).V(hi); }
  B& Empty() { return V(0); }
};

// A minimal valid SET STATE: one member "a" with dot (0, 1), ctx (0, 1].
std::string ValidSetState() {
  B b;
  b.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 1).Empty().Empty().Empty();
  b.V(1).Str("a").V(1).V(0).V(1);
  return b.s;
}

CrdtErr DecState(std::string_view s) {
  CrdtObject o;
  return DecodeState(s, &o);
}
CrdtErr DecDelta(std::string_view s) {
  Delta d;
  return DecodeDelta(s, &d);
}
CrdtErr DecCtx(std::string_view s) {
  ContextMsg m;
  return DecodeContext(s, &m);
}

// Builds objects of every type with tombstones, floors and peers.
std::vector<std::unique_ptr<CrdtObject>> SampleObjects() {
  std::vector<std::unique_ptr<CrdtObject>> out;
  {
    Node a("dc1", CrdtType::kCounter, 1), b("dc2", CrdtType::kCounter, 2);
    (void)a.Incr(5);
    (void)b.Incr(-3);
    SyncAll({&a, &b});
    (void)a.Clear();
    (void)b.Incr(INT64_MAX);
    SyncAll({&a, &b});
    out.push_back(std::move(a.obj));
  }
  {
    Node a("dc1", CrdtType::kSet, 3), b("dc2", CrdtType::kSet, 4);
    a.auto_gc = false;
    (void)a.Add({"apple", "pear", ""});
    SyncAll({&a, &b});
    (void)b.Rem({"pear"});
    (void)a.Add({"apple"});
    SyncAll({&a, &b});
    CausalContext eff;
    bool ch = false;
    CausalContext half;
    for (const auto& [w, list] : a.obj->ctx.Writers()) {
      if (a.obj->tables.WriterSite(w) == "dc1") half.SetWriterList(w, list);
    }
    a.obj->ApplyFloor(half, &eff, &ch);
    out.push_back(std::move(a.obj));
  }
  for (CrdtType t : {CrdtType::kLww, CrdtType::kMvReg}) {
    Node a("dc1", t, 5), b("dc2", t, 6);
    a.auto_gc = false;
    (void)a.Set("x");
    (void)b.Set(std::string(1000, 'y'));
    SyncAll({&a, &b});
    (void)a.Set("z");
    out.push_back(std::move(a.obj));
  }
  {
    Node a("dc1", CrdtType::kMap, 7), b("dc2", CrdtType::kMap, 8);
    a.auto_gc = false;
    (void)a.MapSet({{"f1", "v1"}, {"f2", "v2"}});
    (void)b.MapIncr("c", 4);
    (void)b.MapSet({{"f1", "w"}});
    SyncAll({&a, &b});
    (void)a.MapDel({"f2"});
    (void)a.MapIncr("c", 1);
    out.push_back(std::move(a.obj));
  }
  for (auto& o : out) o->binding = 0x1122334455667788ULL;
  return out;
}

// ---------------------------------------------------------------------------
// Round trips and canonical form
// ---------------------------------------------------------------------------

TEST(CrdtCodecTest, StateRoundTripForEveryType) {
  for (auto& o : SampleObjects()) {
    std::string enc;
    EncodeState(*o, &enc);
    CrdtObject dec;
    ASSERT_EQ(DecodeState(enc, &dec), CrdtErr::kOk) << CrdtTypeName(o->type);
    EXPECT_EQ(dec.binding, o->binding);
    EXPECT_EQ(dec.type, o->type);
    std::string re;
    EncodeState(dec, &re);
    EXPECT_EQ(re, enc);
    EXPECT_EQ(Hex(dec), Hex(*o));
    std::string why;
    EXPECT_TRUE(dec.CheckInvariants(&why)) << why;
  }
}

TEST(CrdtCodecTest, DeltaAndContextRoundTrip) {
  for (auto& o : SampleObjects()) {
    for (bool with_cq : {false, true}) {
      ContextMsg cq;
      if (with_cq) {
        // Half of the context: only the first writer.
        CausalContext half;
        auto it = o->ctx.Writers().begin();
        half.SetWriterList(it->first, it->second);
        std::string enc;
        EncodeContext(o->tables, half, &enc);
        ASSERT_EQ(DecodeContext(enc, &cq), CrdtErr::kOk);
      }
      Delta d;
      ASSERT_EQ(o->ExtractDelta(with_cq ? &cq : nullptr, "dc9", &d), CrdtErr::kOk);
      std::string enc;
      EncodeDelta(d, &enc);
      Delta dec;
      ASSERT_EQ(DecodeDelta(enc, &dec), CrdtErr::kOk) << CrdtTypeName(o->type) << " cq=" << with_cq;
      std::string re;
      EncodeDelta(dec, &re);
      EXPECT_EQ(re, enc);
      EXPECT_EQ(dec.full, d.full);
      ASSERT_GE(dec.origin, 0);
      EXPECT_EQ(dec.st.tables.SiteName(static_cast<uint32_t>(dec.origin)), "dc9");
    }
    std::string c1, c2;
    EncodeContext(o->tables, o->ctx, &c1, o->write_gen, o->folded_gen);
    ContextMsg m;
    ASSERT_EQ(DecodeContext(c1, &m), CrdtErr::kOk);
    EncodeContext(m.tables, m.ctx, &c2, m.write_gen, m.folded_gen);
    EXPECT_EQ(c1, c2);
  }
  std::string empty;
  EncodeContext(WriterTable(), CausalContext(), &empty);
  EXPECT_EQ(DecCtx(empty), CrdtErr::kOk);
  EXPECT_EQ(empty.size(), 13u);
}

TEST(CrdtCodecTest, EncodingIsIndependentOfMergeOrder) {
  for (CrdtType t : {CrdtType::kCounter, CrdtType::kSet, CrdtType::kLww, CrdtType::kMvReg, CrdtType::kMap}) {
    Node a("zz", t, 11), b("aa", t, 12), c("mm", t, 13);
    for (Node* n : {&a, &b, &c}) {
      n->auto_gc = false;
      switch (t) {
        case CrdtType::kCounter:
          (void)n->Incr(3);
          break;
        case CrdtType::kSet:
          (void)n->Add({n->site, "shared"});
          break;
        case CrdtType::kMap:
          (void)n->MapSet({{n->site, "1"}});
          (void)n->MapIncr("cnt", 2);
          break;
        default:
          (void)n->Set(n->site);
      }
    }
    Node x1("aa", t, 21), x2("aa", t, 22);
    for (Node* src : {&a, &b, &c}) ASSERT_EQ(SyncOnce(*src, x1), CrdtErr::kOk);
    for (Node* src : {&c, &a, &b}) ASSERT_EQ(SyncOnce(*src, x2), CrdtErr::kOk);
    x1.obj->binding = x2.obj->binding = 1;
    std::string e1, e2;
    EncodeState(*x1.obj, &e1);
    EncodeState(*x2.obj, &e2);
    EXPECT_EQ(e1, e2) << CrdtTypeName(t);
    EXPECT_EQ(Hex(*x1.obj), Hex(*x2.obj));
  }
}

TEST(CrdtCodecTest, DigestsAndBinding) {
  auto objs = SampleObjects();
  CrdtObject& o = *objs[1];
  uint8_t d1[16], d2[16];
  StateDigest(o, d1);
  std::string conv = ConvergenceDigestHex(o);
  EXPECT_EQ(conv.size(), 32u);
  o.binding ^= 1;
  StateDigest(o, d2);
  EXPECT_NE(std::memcmp(d1, d2, 16), 0);
  EXPECT_EQ(ConvergenceDigestHex(o), conv);  // binding excluded
  // Tombstones, floor and peers are excluded from the convergence digest.
  CrdtObject copy;
  o.CloneInto(&copy);
  copy.tombstones.clear();
  copy.gc_floor.Clear();
  copy.peers.clear();
  EXPECT_EQ(ConvergenceDigestHex(copy), conv);
  // `own` is excluded from both.
  o.own = OwnWriter{true, 0, 99};
  uint8_t d3[16];
  StateDigest(o, d3);
  EXPECT_EQ(std::memcmp(d2, d3, 16), 0);

  EXPECT_EQ(KeyBinding(0, "k"), KeyBinding(0, "k"));
  EXPECT_NE(KeyBinding(0, "k"), KeyBinding(1, "k"));
  EXPECT_NE(KeyBinding(0, "k"), KeyBinding(0, "k2"));
  EXPECT_NE(KeyBinding(0, std::string_view("a\0b", 3)), KeyBinding(0, std::string_view("a\0c", 3)));
  // Varint of the db keeps (db=1,"\x00k") and (db=0, ...) apart.
  EXPECT_NE(KeyBinding(1, "k"), KeyBinding(0, std::string_view("\x01k", 2)));
}

TEST(CrdtCodecTest, ChunkSplitting) {
  std::string payload(200'000, 'x');
  for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(i * 31);
  auto chunks = SplitIntoChunks(payload, kAofChunkSize);
  ASSERT_EQ(chunks.size(), 4u);
  std::string joined;
  for (const auto& c : chunks) {
    EXPECT_LE(c.size(), kAofChunkSize);
    joined += c;
  }
  EXPECT_EQ(joined, payload);
  auto one = SplitIntoChunks("abc", kAofChunkSize);
  ASSERT_EQ(one.size(), 1u);
  EXPECT_EQ(one[0], "abc");
  auto none = SplitIntoChunks("", kAofChunkSize);
  ASSERT_EQ(none.size(), 1u);
  EXPECT_TRUE(none[0].empty());
}

// ---------------------------------------------------------------------------
// Validation rules (design 6.4): each rule has at least one counterexample
// ---------------------------------------------------------------------------

TEST(CrdtCodecTest, HandCraftedValidInputsDecode) {
  EXPECT_EQ(DecState(ValidSetState()), CrdtErr::kOk);
  B ctx;
  ctx.Hdr(2, 0).Tables1().Gens().Ctx1(0, 5);
  EXPECT_EQ(DecCtx(ctx.s), CrdtErr::kOk);
  B delta;
  delta.Hdr(1, 2).Tables1().V(1).Gens().Empty().Ctx1(0, 1).Empty().Empty().V(1).Str("a").V(1).V(0).V(1);
  EXPECT_EQ(DecDelta(delta.s), CrdtErr::kOk);
}

TEST(CrdtCodecTest, RejectsBadHeader) {
  std::string v = ValidSetState();
  std::string bad = v;
  bad[0] = 'X';
  EXPECT_EQ(DecState(bad), CrdtErr::kInvalidPayload);
  bad = v;
  bad[4] = 1;
  EXPECT_EQ(DecState(bad), CrdtErr::kUnsupportedVersion);
  bad = v;
  bad[4] = 3;
  EXPECT_EQ(DecState(bad), CrdtErr::kUnsupportedVersion);
  bad = v;
  bad[5] = 3;
  EXPECT_EQ(DecState(bad), CrdtErr::kInvalidPayload);  // unknown kind
  bad = v;
  bad[5] = 1;
  EXPECT_EQ(DecState(bad), CrdtErr::kInvalidPayload);  // kind mismatch
  EXPECT_EQ(DecDelta(v), CrdtErr::kInvalidPayload);
  EXPECT_EQ(DecCtx(v), CrdtErr::kInvalidPayload);
  for (uint8_t t : {0, 6, 255}) {
    bad = v;
    bad[6] = static_cast<char>(t);
    EXPECT_EQ(DecState(bad), CrdtErr::kInvalidPayload) << int(t);
  }
  bad = v;
  bad[7] = 1;  // FULL is only legal on DELTA
  EXPECT_EQ(DecState(bad), CrdtErr::kInvalidPayload);
  bad = v;
  bad[7] = 2;  // reserved bit
  EXPECT_EQ(DecState(bad), CrdtErr::kInvalidPayload);
  B ctx;
  ctx.Hdr(2, 2).Tables1().Gens().Ctx1(0, 5);  // CONTEXT type must be 0
  EXPECT_EQ(DecCtx(ctx.s), CrdtErr::kInvalidPayload);
  EXPECT_EQ(DecState(""), CrdtErr::kInvalidPayload);
  EXPECT_EQ(DecState("GMCD"), CrdtErr::kInvalidPayload);
}

TEST(CrdtCodecTest, RejectsTruncationAndTrailingBytes) {
  std::string v = ValidSetState();
  for (size_t n = 0; n < v.size(); ++n) EXPECT_NE(DecState(v.substr(0, n)), CrdtErr::kOk) << n;
  EXPECT_EQ(DecState(v + std::string(1, '\0')), CrdtErr::kInvalidPayload);
  EXPECT_EQ(DecState(v + "x"), CrdtErr::kInvalidPayload);
}

TEST(CrdtCodecTest, RejectsMalformedVarints) {
  // Non-minimal zero for the gc_floor count.
  B b;
  b.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 1).Raw(std::string("\x80\x00", 2)).Empty().Empty();
  b.V(1).Str("a").V(1).V(0).V(1);
  EXPECT_EQ(DecState(b.s), CrdtErr::kInvalidPayload);
  // 11-byte varint as a timestamp.
  B c;
  c.Hdr(2, 0).Tables1().Gens().V(1).V(0).V(1).V(0).Raw(std::string("\xff\xff\xff\xff\xff\xff\xff\xff\xff\x81\x01", 11));
  EXPECT_EQ(DecCtx(c.s), CrdtErr::kInvalidPayload);
  // 10th byte larger than 1 (overflow past 64 bits).
  B d;
  d.Hdr(2, 0).Tables1().Gens().V(1).V(0).V(1).V(0).Raw(std::string("\xff\xff\xff\xff\xff\xff\xff\xff\xff\x02", 10));
  EXPECT_EQ(DecCtx(d.s), CrdtErr::kInvalidPayload);
}

TEST(CrdtCodecTest, RejectsCountsLargerThanInput) {
  B b;
  b.Hdr(2, 0).V(1000000).Str("dc1");
  EXPECT_EQ(DecCtx(b.s), CrdtErr::kInvalidPayload);
  B c;
  c.Hdr(2, 0).Tables1().Gens().V(UINT64_MAX >> 1);
  EXPECT_EQ(DecCtx(c.s), CrdtErr::kInvalidPayload);
  B d;
  d.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 1).Empty().Empty().Empty().V(5000).Str("a").V(1).V(0).V(1);
  EXPECT_EQ(DecState(d.s), CrdtErr::kInvalidPayload);
}

TEST(CrdtCodecTest, RejectsNonCanonicalTables) {
  // Sites not strictly increasing.
  B b;
  b.Hdr(2, 0).V(2).Str("dc2").Str("dc1").V(2).V(0).V(0).U64(1).V(1).V(0).U64(1).Gens().V(2).V(0).V(1).V(0).V(1).V(1)
      .V(1).V(0).V(1);
  EXPECT_EQ(DecCtx(b.s), CrdtErr::kInvalidPayload);
  B dup;
  dup.Hdr(2, 0).V(2).Str("dc1").Str("dc1").V(2).V(0).V(0).U64(1).V(1).V(0).U64(1).Gens().V(2).V(0).V(1).V(0).V(1).V(1)
      .V(1).V(0).V(1);
  EXPECT_EQ(DecCtx(dup.s), CrdtErr::kInvalidPayload);
  // Unreferenced site.
  B unref;
  unref.Hdr(2, 0).V(2).Str("dc1").Str("dc2").V(1).V(0).V(0).U64(1).Gens().Ctx1(0, 1);
  EXPECT_EQ(DecCtx(unref.s), CrdtErr::kInvalidPayload);
  // Unreferenced writer.
  B unrefw;
  unrefw.Hdr(2, 0).Tables1(2).Gens().Ctx1(0, 1);
  EXPECT_EQ(DecCtx(unrefw.s), CrdtErr::kInvalidPayload);
  // Writers not strictly increasing by (site, gen, wid).
  B w;
  w.Hdr(2, 0).V(1).Str("dc1").V(2).V(0).V(0).U64(5).V(0).V(0).U64(5).Gens().V(2).V(0).V(1).V(0).V(1).V(1).V(1).V(0)
      .V(1);
  EXPECT_EQ(DecCtx(w.s), CrdtErr::kInvalidPayload);
  B w2;
  w2.Hdr(2, 0).V(1).Str("dc1").V(2).V(0).V(0).U64(6).V(0).V(0).U64(5).Gens().V(2).V(0).V(1).V(0).V(1).V(1).V(1).V(0)
      .V(1);
  EXPECT_EQ(DecCtx(w2.s), CrdtErr::kInvalidPayload);
  // Writers with decreasing gen under the same site are rejected; increasing gen is accepted.
  B wg_bad;
  wg_bad.Hdr(2, 0).V(1).Str("dc1").V(2).V(0).V(2).U64(1).V(0).V(1).U64(9).Gens().V(2).V(0).V(1).V(0).V(1).V(1).V(1)
      .V(0).V(1);
  EXPECT_EQ(DecCtx(wg_bad.s), CrdtErr::kInvalidPayload);
  B wg_ok;
  wg_ok.Hdr(2, 0).V(1).Str("dc1").V(2).V(0).V(1).U64(9).V(0).V(2).U64(1).Gens().V(2).V(0).V(1).V(0).V(1).V(1).V(1)
      .V(0).V(1);
  EXPECT_EQ(DecCtx(wg_ok.s), CrdtErr::kOk);
  // Writer referring to a missing site.
  B ws;
  ws.Hdr(2, 0).V(1).Str("dc1").V(1).V(1).V(0).U64(5).Gens().Ctx1(0, 1);
  EXPECT_EQ(DecCtx(ws.s), CrdtErr::kInvalidPayload);
  // Invalid site names.
  for (std::string name : {std::string(""), std::string("dc 1"), std::string(65, 'a'), std::string("dc/1"),
                           std::string("d\0c", 3)}) {
    B n;
    n.Hdr(2, 0).V(1).Str(name).V(1).V(0).V(0).U64(1).Gens().Ctx1(0, 1);
    EXPECT_EQ(DecCtx(n.s), CrdtErr::kInvalidPayload) << name.size();
  }
  B ok64;
  ok64.Hdr(2, 0).V(1).Str(std::string(64, 'a')).V(1).V(0).V(0).U64(1).Gens().Ctx1(0, 1);
  EXPECT_EQ(DecCtx(ok64.s), CrdtErr::kOk);
}

TEST(CrdtCodecTest, RejectsBadContexts) {
  auto ctx_with = [](const std::string& body) {
    B b;
    b.Hdr(2, 0).Tables1(2).Gens().Raw(body);
    return b.s;
  };
  auto enc = [](std::initializer_list<uint64_t> v) {
    std::string s;
    for (uint64_t x : v) AppendVarint(&s, x);
    return s;
  };
  EXPECT_EQ(DecCtx(ctx_with(enc({2, 0, 1, 0, 1, 1, 1, 0, 1}))), CrdtErr::kOk);
  EXPECT_EQ(DecCtx(ctx_with(enc({2, 1, 1, 0, 1, 0, 1, 0, 1}))), CrdtErr::kInvalidPayload);  // writers unsorted
  EXPECT_EQ(DecCtx(ctx_with(enc({2, 0, 1, 0, 1, 0, 1, 0, 1}))), CrdtErr::kInvalidPayload);  // duplicate writer
  EXPECT_EQ(DecCtx(ctx_with(enc({2, 0, 0, 1, 1, 0, 1}))), CrdtErr::kInvalidPayload);        // empty list
  EXPECT_EQ(DecCtx(ctx_with(enc({2, 0, 1, 5, 5, 1, 1, 0, 1}))), CrdtErr::kInvalidPayload);  // lo == hi
  EXPECT_EQ(DecCtx(ctx_with(enc({2, 0, 1, 6, 5, 1, 1, 0, 1}))), CrdtErr::kInvalidPayload);  // lo > hi
  EXPECT_EQ(DecCtx(ctx_with(enc({2, 0, 2, 0, 1, 1, 2, 1, 1, 0, 1}))), CrdtErr::kInvalidPayload);  // adjacent
  EXPECT_EQ(DecCtx(ctx_with(enc({2, 0, 2, 0, 3, 2, 5, 1, 1, 0, 1}))), CrdtErr::kInvalidPayload);  // overlap
  EXPECT_EQ(DecCtx(ctx_with(enc({2, 0, 2, 4, 5, 0, 1, 1, 1, 0, 1}))), CrdtErr::kInvalidPayload);  // unsorted
  EXPECT_EQ(DecCtx(ctx_with(enc({2, 0, 2, 0, 1, 2, 3, 1, 1, 0, 1}))), CrdtErr::kOk);
  EXPECT_EQ(DecCtx(ctx_with(enc({2, 0, 1, 0, 1, 2, 1, 0, 1}))), CrdtErr::kInvalidPayload);  // writer out of range
  // Timestamps above 2^63 - 1.
  EXPECT_EQ(DecCtx(ctx_with(enc({2, 0, 1, 0, kMaxTimestamp, 1, 1, 0, 1}))), CrdtErr::kOk);
  EXPECT_EQ(DecCtx(ctx_with(enc({2, 0, 1, 0, kMaxTimestamp + 1, 1, 1, 0, 1}))), CrdtErr::kInvalidPayload);
}

TEST(CrdtCodecTest, RejectsLimitsOnSitesAndWriters) {
  // 1025 sites, each referenced by one writer.
  B s;
  s.Hdr(2, 0).V(1025);
  for (int i = 0; i < 1025; ++i) {
    char name[8];
    std::snprintf(name, sizeof(name), "s%04d", i);
    s.Str(name);
  }
  s.V(1025);
  for (int i = 0; i < 1025; ++i) s.V(i).V(0).U64(1);
  s.Gens().V(1025);
  for (int i = 0; i < 1025; ++i) s.V(i).V(1).V(0).V(1);
  EXPECT_EQ(DecCtx(s.s), CrdtErr::kInvalidPayload);
  // 65537 writers of one site.
  B w;
  w.Hdr(2, 0).V(1).Str("dc1").V(kMaxWriters + 1);
  for (size_t i = 0; i <= kMaxWriters; ++i) w.V(0).V(0).U64(i + 1);
  w.Gens().V(kMaxWriters + 1);
  for (size_t i = 0; i <= kMaxWriters; ++i) w.V(i).V(1).V(0).V(1);
  EXPECT_EQ(DecCtx(w.s), CrdtErr::kInvalidPayload);
  // Exactly at the limits is accepted.
  B w2;
  w2.Hdr(2, 0).V(1).Str("dc1").V(kMaxWriters);
  for (size_t i = 0; i < kMaxWriters; ++i) w2.V(0).V(0).U64(i + 1);
  w2.Gens().V(kMaxWriters);
  for (size_t i = 0; i < kMaxWriters; ++i) w2.V(i).V(1).V(0).V(1);
  EXPECT_EQ(DecCtx(w2.s), CrdtErr::kOk);
}

TEST(CrdtCodecTest, RejectsLengthLimits) {
  B m;
  m.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 1).Empty().Empty().Empty().V(1).Str(std::string(kMaxMemberLen + 1, 'm'));
  m.V(1).V(0).V(1);
  EXPECT_EQ(DecState(m.s), CrdtErr::kInvalidPayload);
  B mok;
  mok.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 1).Empty().Empty().Empty().V(1).Str(std::string(kMaxMemberLen, 'm'));
  mok.V(1).V(0).V(1);
  EXPECT_EQ(DecState(mok.s), CrdtErr::kOk);
  B v;
  v.Hdr(0, 3).Tables1().U64(7).Gens().Ctx1(0, 1).Empty().Empty().Empty().V(1).V(0).V(1).Str(
      std::string(kMaxValueLen + 1, 'v'));
  EXPECT_EQ(DecState(v.s), CrdtErr::kInvalidPayload);
  B vok;
  vok.Hdr(0, 3).Tables1().U64(7).Gens().Ctx1(0, 1).Empty().Empty().Empty().V(1).V(0).V(1).Str(
      std::string(kMaxValueLen, 'v'));
  EXPECT_EQ(DecState(vok.s), CrdtErr::kOk);
  B f;  // map field name too long
  f.Hdr(0, 5).Tables1().U64(7).Gens().Ctx1(0, 1).Empty().Empty().Empty().V(1).Str(std::string(kMaxMemberLen + 1, 'f'));
  f.V(1).V(0).V(1).Str("v").Empty().Empty().Empty();
  EXPECT_EQ(DecState(f.s), CrdtErr::kInvalidPayload);
}

TEST(CrdtCodecTest, RejectsPayloadOrderingAndDuplicates) {
  // Members not strictly increasing.
  B s;
  s.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 2).Empty().Empty().Empty();
  s.V(2).Str("b").V(1).V(0).V(1).Str("a").V(1).V(0).V(2);
  EXPECT_EQ(DecState(s.s), CrdtErr::kInvalidPayload);
  // Same dot under two members.
  B d;
  d.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 2).Empty().Empty().Empty();
  d.V(2).Str("a").V(1).V(0).V(1).Str("b").V(1).V(0).V(1);
  EXPECT_EQ(DecState(d.s), CrdtErr::kInvalidPayload);
  // Dots of one member not strictly increasing.
  B dd;
  dd.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 2).Empty().Empty().Empty();
  dd.V(1).Str("a").V(2).V(0).V(2).V(0).V(1);
  EXPECT_EQ(DecState(dd.s), CrdtErr::kInvalidPayload);
  // Member without dots.
  B nd;
  nd.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 2).Empty().Empty().Empty().V(1).Str("a").V(0);
  EXPECT_EQ(DecState(nd.s), CrdtErr::kInvalidPayload);
  // Register entries unsorted.
  B r;
  r.Hdr(0, 4).Tables1().U64(7).Gens().Ctx1(0, 2).Empty().Empty().Empty().V(2).V(0).V(2).Str("x").V(0).V(1).Str("y");
  EXPECT_EQ(DecState(r.s), CrdtErr::kInvalidPayload);
  // Counter: two slots for one writer, k = 0, t = 0 (first byte is folded_flags = 0).
  B c;
  c.Hdr(0, 1).Tables1().U64(7).Gens().Ctx1(0, 2).Empty().Empty().Empty();
  c.Empty().V(2).V(0).V(1).V(0).V(1).V(1).V(0).V(2).V(0).V(1).V(2).Empty();
  EXPECT_EQ(DecState(c.s), CrdtErr::kInvalidPayload);
  B k0;
  k0.Hdr(0, 1).Tables1().U64(7).Gens().Ctx1(0, 2).Empty().Empty().Empty().Empty().V(1).V(0).V(1).V(0).V(0).V(1).Empty();
  EXPECT_EQ(DecState(k0.s), CrdtErr::kInvalidPayload);
  B cok;
  cok.Hdr(0, 1).Tables1().U64(7).Gens().Ctx1(0, 2).Empty().Empty().Empty().Empty().V(1).V(0).V(1).V(0).V(1).V(1).Empty();
  EXPECT_EQ(DecState(cok.s), CrdtErr::kOk);
  // Empty map field (regs=0, folded=0, slots=0, bases=0).
  B mf;
  mf.Hdr(0, 5).Tables1().U64(7).Gens().Ctx1(0, 1).Empty().Empty().Empty().V(1).Str("f").Empty().Empty().Empty().Empty();
  EXPECT_EQ(DecState(mf.s), CrdtErr::kInvalidPayload);
  // Tombstones unsorted.
  B t;
  t.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 5).Empty().Empty();
  t.V(2).V(0).V(5).V(1).V(0).V(1).V(0).V(4).V(1).V(0).V(2).Empty();
  EXPECT_EQ(DecState(t.s), CrdtErr::kInvalidPayload);
  // Peers: empty context AND write_gen=0 is rejected; write_gen>0 with empty context is accepted.
  B p;
  p.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 1).Empty().V(1).V(0).V(0).Empty().Empty().V(1).Str("a").V(1).V(0).V(1);
  EXPECT_EQ(DecState(p.s), CrdtErr::kInvalidPayload);
  B pok;
  pok.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 1).Empty().V(1).V(0).V(1).Empty().Empty().V(1).Str("a").V(1).V(0).V(1);
  EXPECT_EQ(DecState(pok.s), CrdtErr::kOk);
}

TEST(CrdtCodecTest, RejectsSemanticViolations) {
  // Store dot outside the context.
  B s;
  s.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 1).Empty().Empty().Empty().V(1).Str("a").V(1).V(0).V(2);
  EXPECT_EQ(DecState(s.s), CrdtErr::kInvalidPayload);
  // Removed dot still stored: tombstone (0,2) -> {(0,1)} while "a" holds (0,1).
  B r;
  r.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 2).Empty().Empty().V(1).V(0).V(2).V(1).V(0).V(1);
  r.V(1).Str("a").V(1).V(0).V(1);
  EXPECT_EQ(DecState(r.s), CrdtErr::kInvalidPayload);
  // Tombstone event outside the context.
  B te;
  te.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 1).Empty().Empty().V(1).V(0).V(3).V(1).V(0).V(1).Empty();
  EXPECT_EQ(DecState(te.s), CrdtErr::kInvalidPayload);
  // STATE: removed dot outside the context; floor outside the context; tombstone below the floor.
  B rd;
  rd.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(1, 2).Empty().Empty().V(1).V(0).V(2).V(1).V(0).V(1).Empty();
  EXPECT_EQ(DecState(rd.s), CrdtErr::kInvalidPayload);
  B fl;
  fl.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 1).Ctx1(0, 2).Empty().Empty().V(1).Str("a").V(1).V(0).V(1);
  EXPECT_EQ(DecState(fl.s), CrdtErr::kInvalidPayload);
  B tb;
  tb.Hdr(0, 2).Tables1().U64(7).Gens().Ctx1(0, 3).Ctx1(0, 2).Empty().V(1).V(0).V(2).V(1).V(0).V(1).Empty();
  EXPECT_EQ(DecState(tb.s), CrdtErr::kInvalidPayload);
  // Counter slot and offset outside the context.
  B c;
  c.Hdr(0, 1).Tables1().U64(7).Gens().Ctx1(0, 1).Empty().Empty().Empty().Empty().V(1).V(0).V(1).V(0).V(1).V(2).Empty();
  EXPECT_EQ(DecState(c.s), CrdtErr::kInvalidPayload);
  B o;
  o.Hdr(0, 1).Tables1().U64(7).Gens().Ctx1(0, 1).Empty().Empty().Empty().Empty().Empty().V(1).V(0).V(1).V(0).V(1).V(1)
      .V(0).V(2);
  EXPECT_EQ(DecState(o.s), CrdtErr::kInvalidPayload);
  // DELTA: base and range overlap; FULL with a base; FULL floor outside range; origin out of range.
  B ov;
  ov.Hdr(1, 2).Tables1().V(1).Gens().Ctx1(0, 2).Ctx1(1, 3).Empty().Empty().Empty();
  EXPECT_EQ(DecDelta(ov.s), CrdtErr::kInvalidPayload);
  B fb;
  fb.Hdr(1, 2, 1).Tables1().V(1).Gens().Ctx1(0, 2).Ctx1(2, 3).Empty().Empty().Empty().Empty();
  EXPECT_EQ(DecDelta(fb.s), CrdtErr::kInvalidPayload);
  B ff;
  ff.Hdr(1, 2, 1).Tables1().V(1).Gens().Empty().Ctx1(0, 2).Ctx1(0, 3).Empty().Empty().Empty();
  EXPECT_EQ(DecDelta(ff.s), CrdtErr::kInvalidPayload);
  B fok;
  fok.Hdr(1, 2, 1).Tables1().V(1).Gens().Empty().Ctx1(0, 3).Ctx1(0, 2).Empty().Empty().Empty();
  EXPECT_EQ(DecDelta(fok.s), CrdtErr::kOk);
  B og;
  og.Hdr(1, 2).Tables1().V(2).Gens().Empty().Ctx1(0, 1).Empty().Empty().Empty();
  EXPECT_EQ(DecDelta(og.s), CrdtErr::kInvalidPayload);
  // DELTA store dot outside the range.
  B dr;
  dr.Hdr(1, 2).Tables1().V(0).Gens().Empty().Ctx1(0, 1).Empty().Empty().V(1).Str("a").V(1).V(0).V(2);
  EXPECT_EQ(DecDelta(dr.s), CrdtErr::kInvalidPayload);
  // FULL DELTA: removed dot outside range, and tombstone below gc_floor.
  B fdr;
  fdr.Hdr(1, 2, 1).Tables1().V(1).Gens().Empty().Ctx1(1, 2).Empty().Empty().V(1).V(0).V(2).V(1).V(0).V(1).Empty();
  EXPECT_EQ(DecDelta(fdr.s), CrdtErr::kInvalidPayload);
  B ftb;
  ftb.Hdr(1, 2, 1).Tables1().V(1).Gens().Empty().Ctx1(0, 3).Ctx1(0, 2).Empty().V(1).V(0).V(2).V(1).V(0).V(1).Empty();
  EXPECT_EQ(DecDelta(ftb.s), CrdtErr::kInvalidPayload);
  // Incremental DELTA with explicit base: removed dot outside base U range is rejected.
  B idr;
  idr.Hdr(1, 2).Tables1().V(1).Gens().Ctx1(0, 1).Ctx1(2, 3).Empty().V(1).V(0).V(3).V(1).V(0).V(2).Empty();
  EXPECT_EQ(DecDelta(idr.s), CrdtErr::kInvalidPayload);
  // Incremental DELTA with explicit base: removed dot covered by base is accepted.
  B idrok;
  idrok.Hdr(1, 2).Tables1().V(1).Gens().Ctx1(0, 1).Ctx1(2, 3).Empty().V(1).V(0).V(3).V(1).V(0).V(1).Empty();
  EXPECT_EQ(DecDelta(idrok.s), CrdtErr::kOk);
}

TEST(CrdtCodecTest, FoldedMagnitudeIsCanonicalAndFitsSigned128) {
  constexpr uint64_t sign = uint64_t{1} << 63;
  for (uint8_t type : {1, 5}) {
    auto check = [type](uint8_t flags, uint64_t lo, uint64_t hi, CrdtErr expected) {
      SCOPED_TRACE(testing::Message() << int(type) << " flags=" << int(flags) << " lo=" << lo << " hi=" << hi);
      B state;
      state.Hdr(0, type).Empty().Empty().U64(7).Gens(2, 1).Empty().Empty().Empty().Empty();
      if (type == 5) state.V(1).Str("f").Empty();
      state.V(flags).V(lo).V(hi).Empty().Empty();
      CrdtObject obj;
      ASSERT_EQ(DecodeState(state.s, &obj), expected);
      if (expected == CrdtErr::kOk) {
        std::string encoded;
        EncodeState(obj, &encoded);
        EXPECT_EQ(encoded, state.s);
      }
    };
    check(1, 0, 0, CrdtErr::kOk);  // An active zero keeps a map field visible.
    check(1, UINT64_MAX, sign - 1, CrdtErr::kOk);
    check(1, 0, sign, CrdtErr::kInvalidPayload);
    check(3, 0, 0, CrdtErr::kInvalidPayload);
    check(3, 0, sign, CrdtErr::kOk);
    check(3, 1, sign, CrdtErr::kInvalidPayload);
    check(3, 0, sign + 1, CrdtErr::kInvalidPayload);
    check(9, 1, 0, CrdtErr::kInvalidPayload);
  }
}

TEST(CrdtCodecTest, CounterObservationsRespectTheMessageContext) {
  for (uint8_t type : {1, 5}) {
    // The range covers 3 and 4. A peer delta also has a base covering 1 and 2.
    B state, full, peer, event;
    state.Hdr(0, type).Tables1(1, 2).U64(7).Gens(2, 1).Ctx1(2, 4).Empty();
    full.Hdr(1, type, kFlagFull).Tables1(1, 2).V(1).Gens(2, 1).Empty().Ctx1(2, 4).Empty();
    peer.Hdr(1, type).Tables1(1, 2).V(1).Gens(2, 1).Ctx1(0, 2).Ctx1(2, 4);
    event.Hdr(1, type).Tables1(1, 2).V(1).Gens(2, 1).Empty().Ctx1(2, 4);
    for (B* prefix : {&state, &full, &peer, &event}) {
      prefix->Empty().Empty();  // Peers and tombstones.
      if (type == 5) {
        // Test the second counter, after a valid live zero.
        prefix->V(2).Str("a").Empty().V(1).V(0).V(0).Empty().Empty().Str("b").Empty();
      }
    }
    auto check = [&](const B& counter, CrdtErr stored, CrdtErr incremental, CrdtErr local) {
      EXPECT_EQ(DecState(state.s + counter.s), stored);
      EXPECT_EQ(DecDelta(full.s + counter.s), stored);
      EXPECT_EQ(DecDelta(peer.s + counter.s), incremental);
      EXPECT_EQ(DecDelta(event.s + counter.s), local);
    };
    constexpr auto ok = CrdtErr::kOk;
    constexpr auto bad = CrdtErr::kInvalidPayload;
    auto offset = [](uint64_t observed, uint64_t reset) {
      B c;
      c.Empty().Empty().V(1).V(0).V(0).V(0).V(0).V(observed).V(0).V(reset);
      return c;
    };
    check(offset(3, 4), ok, ok, ok);
    check(offset(2, 4), bad, ok, ok);
    check(offset(5, 4), bad, bad, ok);  // Local events defer obs_t validation until merge.
    check(offset(0, 4), bad, bad, bad);
    check(offset(3, 2), bad, bad, bad);                            // Ordinary reset dots must be in range.
    check(B{}.V(5).V(1).V(0).V(2).Empty().Empty(), bad, ok, bad);  // Folded reset may use the base.
    check(B{}.V(7).V(1).V(0).V(4).Empty().Empty(), bad, bad, bad);
    check(B{}.Empty().V(1).V(0).V(1).V(0).V(1).V(2).Empty(), bad, bad, bad);
    B duplicate;
    duplicate.Empty().Empty().V(2).V(0).V(0).V(0).V(0).V(3).V(0).V(4);
    duplicate.V(0).V(0).V(0).V(0).V(3).V(0).V(4);
    check(duplicate, bad, bad, bad);
  }
}

TEST(CrdtCodecTest, V2GenerationAndFoldedCounterValidation) {
  // folded_gen > 0 requires write_gen >= folded_gen + 1.
  B bad_gen;
  bad_gen.Hdr(2, 0).Empty().Empty().Gens(1, 1).Empty();
  EXPECT_EQ(DecCtx(bad_gen.s), CrdtErr::kInvalidPayload);
  B ok_gen;
  ok_gen.Hdr(2, 0).Empty().Empty().Gens(2, 1).Empty();
  EXPECT_EQ(DecCtx(ok_gen.s), CrdtErr::kOk);

  // FoldedCounter active requires folded_gen > 0.
  B f0;
  f0.Hdr(0, 1).Empty().Empty().U64(7).Gens(0, 0).Empty().Empty().Empty().Empty().V(0x01).V(5).V(0).Empty().Empty();
  EXPECT_EQ(DecState(f0.s), CrdtErr::kInvalidPayload);

  // Valid live FoldedCounter (value = -42) with empty ctx (all gen 0 writers reclaimed!).
  B flive;
  flive.Hdr(0, 1).Empty().Empty().U64(7).Gens(2, 1).Empty().Empty().Empty().Empty().V(0x03).V(42).V(0).Empty().Empty();
  CrdtObject dec;
  ASSERT_EQ(DecodeState(flive.s, &dec), CrdtErr::kOk);
  EXPECT_EQ(dec.write_gen, 2u);
  EXPECT_EQ(dec.folded_gen, 1u);
  EXPECT_EQ(dec.CounterValue(), -42);
  std::string re;
  EncodeState(dec, &re);
  EXPECT_EQ(re, flive.s);

  // Negative zero is non-canonical and rejected.
  B neg0;
  neg0.Hdr(0, 1).Empty().Empty().U64(7).Gens(2, 1).Empty().Empty().Empty().Empty().V(0x03).V(0).V(0).Empty().Empty();
  EXPECT_EQ(DecState(neg0.s), CrdtErr::kInvalidPayload);

  // Counter slot with gen < folded_gen is rejected.
  B old_slot;
  old_slot.Hdr(0, 1).Tables1(1, 0).U64(7).Gens(2, 1).Ctx1(0, 1).Empty().Empty().Empty().Empty()
      .V(1).V(0).V(1).V(0).V(1).V(1).Empty();
  EXPECT_EQ(DecState(old_slot.s), CrdtErr::kInvalidPayload);

  // Reset FoldedCounter requires rdot.writer.gen >= folded_gen + 1.
  B bad_rdot;
  bad_rdot.Hdr(0, 1).Tables1(1, 1).U64(7).Gens(2, 1).Ctx1(0, 1).Empty().Empty().Empty().V(0x05).V(1).V(0).V(1)
      .Empty().Empty();
  EXPECT_EQ(DecState(bad_rdot.s), CrdtErr::kInvalidPayload);
  B ok_rdot;
  ok_rdot.Hdr(0, 1).Tables1(1, 2).U64(7).Gens(2, 1).Ctx1(0, 1).Empty().Empty().Empty().V(0x05).V(1).V(0).V(1)
      .Empty().Empty();
  EXPECT_EQ(DecState(ok_rdot.s), CrdtErr::kOk);

  // Generation > kMaxGeneration is rejected in context header, writer table, peer table, and reset_gen (P0-5).
  B big_wg;
  big_wg.Hdr(2, 0).Empty().Empty().Gens(kMaxGeneration + 1, 0).Empty();
  EXPECT_EQ(DecCtx(big_wg.s), CrdtErr::kInvalidPayload);
  B big_wgen;
  big_wgen.Hdr(2, 0).Tables1(1, kMaxGeneration + 1).Gens(0, 0).Ctx1(0, 1);
  EXPECT_EQ(DecCtx(big_wgen.s), CrdtErr::kInvalidPayload);
  B big_peer_wg;
  big_peer_wg.Hdr(0, 2).Tables1().U64(7).Gens(0, 0).Ctx1(0, 1).Empty()
      .V(1).V(0).V(kMaxGeneration + 1).Empty().Empty().Empty();
  EXPECT_EQ(DecState(big_peer_wg.s), CrdtErr::kInvalidPayload);

  // CounterBase rdot.writer.gen < target writer.gen is rejected at decode (P0-2).
  B bad_base_gen;
  bad_base_gen.Hdr(0, 1).V(1).Str("dc1").V(2).V(0).V(0).U64(1).V(0).V(1).U64(2).U64(7).Gens(1, 0)
      .V(2).V(0).V(1).V(0).V(10).V(1).V(1).V(0).V(10)
      .Empty().Empty().Empty().Empty().Empty()
      .V(1).V(1).V(0).V(0).V(0).V(10).V(0).V(10);
  EXPECT_EQ(DecState(bad_base_gen.s), CrdtErr::kInvalidPayload);

  // CounterBase obs_t outside ctx is rejected in STATE (P1-1).
  B bad_obs_t;
  bad_obs_t.Hdr(0, 1).Tables1().U64(7).Gens(0, 0).Ctx1(0, 5).Empty().Empty().Empty().Empty().Empty()
      .V(1).V(0).V(0).V(0).V(0).V(99).V(0).V(5);
  EXPECT_EQ(DecState(bad_obs_t.s), CrdtErr::kInvalidPayload);

  // Reused non-empty out structs are cleanly reset before decoding (P2-2).
  CrdtObject reused;
  ASSERT_EQ(DecodeState(flive.s, &reused), CrdtErr::kOk);
  ASSERT_EQ(reused.folded_gen, 1u);
  B fresh_set;
  fresh_set.Hdr(0, 2).Tables1().U64(9).Gens(0, 0).Ctx1(0, 1).Empty().Empty().Empty().V(1).Str("x").V(1).V(0).V(1);
  ASSERT_EQ(DecodeState(fresh_set.s, &reused), CrdtErr::kOk);
  EXPECT_EQ(reused.type, CrdtType::kSet);
  EXPECT_EQ(reused.folded_gen, 0u);
  EXPECT_EQ(reused.write_gen, 0u);
  EXPECT_EQ(reused.binding, 9u);
}

}  // namespace
