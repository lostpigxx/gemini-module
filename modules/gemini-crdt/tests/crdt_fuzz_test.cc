// Mutation fuzzing of the STATE, DELTA and CONTEXT decoders (design 13.3).
//
// Valid encodings from random histories are truncated, bit-flipped, spliced and patched with
// oversized counts and indices. The decoders must reject or accept without crashing; for every
// accepted input:
//   - re-encoding reproduces the input byte for byte (the decoder only accepts canonical input);
//   - a decoded STATE satisfies the object invariants;
//   - a decoded DELTA merged into a valid object leaves the invariants intact and the merged state
//     encodes to a STATE that decodes again (no write path can produce an unloadable state);
//   - a decoded CONTEXT used as a requester context or as a collection floor does the same.
// Run under ASan + UBSan in CI. CRDT_FUZZ_SEED and CRDT_FUZZ_ITERS override the defaults.

#include <gtest/gtest.h>

#include <cstdlib>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "crdt_codec.h"
#include "crdt_object.h"
#include "crdt_test_util.h"

using namespace gemini_crdt;
using namespace gemini_crdt::testutil;

namespace {

uint64_t EnvU64(const char* name, uint64_t def) {
  const char* v = std::getenv(name);
  if (!v || !*v) return def;
  return std::strtoull(v, nullptr, 10);
}

struct Corpus {
  std::vector<std::string> states, deltas, contexts;
  std::vector<std::unique_ptr<CrdtObject>> objects;  // valid merge targets
};

void RandomHistory(std::mt19937_64& rng, CrdtType type, Corpus* c) {
  Node a("dc1", type, rng()), b("dc2", type, rng()), d("dc3", type, rng());
  std::vector<Node*> nodes = {&a, &b, &d};
  for (Node* n : nodes) n->auto_gc = (rng() % 2) != 0;
  const char* names[] = {"a", "b", "", "long-member-name", "\xff\x00x"};
  for (int step = 0; step < 30; ++step) {
    Node& n = *nodes[rng() % 3];
    std::string_view m = names[rng() % 5];
    int64_t delta = static_cast<int64_t>(rng() % 2000) - 1000;
    switch (rng() % 8) {
      case 0:
        (void)n.Clear();
        break;
      case 1:
        n.epoch++;
        [[fallthrough]];
      default:
        switch (type) {
          case CrdtType::kCounter:
            (void)n.Incr(rng() % 50 == 0 ? INT64_MAX : delta);
            break;
          case CrdtType::kSet:
            if (rng() % 3) {
              (void)n.Add({m});
            } else {
              (void)n.Rem({m});
            }
            break;
          case CrdtType::kMap:
            if (rng() % 3 == 0) {
              (void)n.MapIncr(m, delta);
            } else if (rng() % 2) {
              (void)n.MapSet({{m, std::to_string(delta)}});
            } else {
              (void)n.MapDel({m});
            }
            break;
          default:
            (void)n.Set(std::to_string(delta));
        }
    }
    if (rng() % 3 == 0) (void)SyncOnce(*nodes[rng() % 3], *nodes[rng() % 3]);
  }
  // Exercise folded V2 states/deltas/contexts in the corpus.
  if (rng() % 2 == 0) {
    SyncAll(nodes, 3);
    a.CompactStep();
    SyncAll(nodes, 2);
    a.CompactStep();
    SyncAll(nodes, 2);
    a.CompactStep();
    if (rng() % 2 == 0) (void)a.Clear();
    if (rng() % 2 == 0) (void)SyncOnce(a, b);
  }
  for (Node* n : nodes) {
    if (!n->obj) continue;
    n->obj->binding = rng();
    std::string s;
    EncodeState(*n->obj, &s);
    c->states.push_back(s);
    std::string ctx;
    EncodeContext(n->obj->tables, n->obj->ctx, &ctx, n->obj->write_gen, n->obj->folded_gen);
    c->contexts.push_back(ctx);
    for (Node* m : nodes) {
      if (m == n) continue;
      ContextMsg cq;
      const ContextMsg* p = nullptr;
      if (m->obj) {
        cq = ContextOf(*m->obj);
        p = &cq;
      }
      Delta dl;
      if (n->obj->ExtractDelta(p, n->site, &dl) == CrdtErr::kOk) {
        std::string e;
        EncodeDelta(dl, &e);
        c->deltas.push_back(e);
      }
    }
    auto copy = std::make_unique<CrdtObject>();
    n->obj->CloneInto(copy.get());
    c->objects.push_back(std::move(copy));
  }
}

std::string Mutate(std::mt19937_64& rng, std::string s, const std::vector<std::string>& pool) {
  int rounds = 1 + static_cast<int>(rng() % 3);
  for (int r = 0; r < rounds && !s.empty(); ++r) {
    size_t pos = rng() % s.size();
    switch (rng() % 9) {
      case 0:  // truncate
        s.resize(pos);
        break;
      case 1:  // flip one bit
        s[pos] = static_cast<char>(s[pos] ^ (1 << (rng() % 8)));
        break;
      case 2:  // random byte
        s[pos] = static_cast<char>(rng());
        break;
      case 3: {  // oversized count / index as a 10-byte varint
        std::string big;
        AppendVarint(&big, (rng() % 2) ? UINT64_MAX : (uint64_t{1} << (20 + rng() % 40)));
        s.replace(pos, 1, big);
        break;
      }
      case 4: {  // small index tampering
        s[pos] = static_cast<char>(rng() % 4);
        break;
      }
      case 5:  // delete a range
        s.erase(pos, 1 + rng() % 8);
        break;
      case 6: {  // duplicate a range
        size_t len = 1 + rng() % 16;
        s.insert(pos, s.substr(pos, len));
        break;
      }
      case 7: {  // splice with another valid encoding
        const std::string& o = pool[rng() % pool.size()];
        size_t opos = o.empty() ? 0 : rng() % o.size();
        s = s.substr(0, pos) + o.substr(opos);
        break;
      }
      default: {  // append garbage
        size_t len = 1 + rng() % 8;
        for (size_t i = 0; i < len; ++i) s.push_back(static_cast<char>(rng()));
      }
    }
  }
  return s;
}

struct Stats {
  uint64_t tried = 0, accepted = 0, merged = 0;
};

bool Loadable(const CrdtObject& o) {
  std::string enc;
  EncodeState(o, &enc);
  CrdtObject back;
  return DecodeState(enc, &back) == CrdtErr::kOk;
}

void CheckState(const std::string& in, Stats* st) {
  st->tried++;
  CrdtObject o;
  if (DecodeState(in, &o) != CrdtErr::kOk) return;
  st->accepted++;
  std::string re;
  EncodeState(o, &re);
  ASSERT_EQ(re, in) << "accepted STATE is not canonical";
  std::string why;
  ASSERT_TRUE(o.CheckInvariants(&why)) << why;
}

void CheckDelta(const std::string& in, const Corpus& c, std::mt19937_64& rng, Stats* st) {
  st->tried++;
  Delta d;
  if (DecodeDelta(in, &d) != CrdtErr::kOk) return;
  st->accepted++;
  std::string re;
  EncodeDelta(d, &re);
  ASSERT_EQ(re, in) << "accepted DELTA is not canonical";
  // Merge into an empty object and into a random valid object.
  for (int k = 0; k < 2; ++k) {
    CrdtObject target;
    if (k == 1 && !c.objects.empty()) c.objects[rng() % c.objects.size()]->CloneInto(&target);
    std::string before;
    EncodeState(target, &before);
    MergeStats ms;
    CrdtErr e = target.Merge(d, &ms);
    if (e != CrdtErr::kOk) {
      std::string after;
      EncodeState(target, &after);
      ASSERT_EQ(after, before) << "rejected merge changed the state";
      continue;
    }
    st->merged++;
    std::string why;
    ASSERT_TRUE(target.CheckInvariants(&why)) << why;
    ASSERT_TRUE(Loadable(target)) << "merge produced an unloadable state";
    // Extraction from the merged state still works and decodes.
    Delta out;
    ASSERT_EQ(target.ExtractDelta(nullptr, "fz", &out), CrdtErr::kOk);
    std::string enc;
    EncodeDelta(out, &enc);
    Delta back;
    ASSERT_EQ(DecodeDelta(enc, &back), CrdtErr::kOk);
  }
}

void CheckContext(const std::string& in, const Corpus& c, std::mt19937_64& rng, Stats* st) {
  st->tried++;
  ContextMsg m;
  if (DecodeContext(in, &m) != CrdtErr::kOk) return;
  st->accepted++;
  std::string re;
  EncodeContext(m.tables, m.ctx, &re, m.write_gen, m.folded_gen);
  ASSERT_EQ(re, in) << "accepted CONTEXT is not canonical";
  if (c.objects.empty()) return;
  CrdtObject target;
  c.objects[rng() % c.objects.size()]->CloneInto(&target);
  Delta out;
  ASSERT_EQ(target.ExtractDelta(&m, "fz", &out), CrdtErr::kOk);
  std::string enc;
  EncodeDelta(out, &enc);
  Delta back;
  ASSERT_EQ(DecodeDelta(enc, &back), CrdtErr::kOk);
  CausalContext eff;
  bool changed = false;
  target.ApplyFloor(target.ToLocal(m), &eff, &changed);
  std::string why;
  ASSERT_TRUE(target.CheckInvariants(&why)) << why;
  ASSERT_TRUE(Loadable(target)) << "floor produced an unloadable state";
}

TEST(CrdtFuzzTest, MutatedEncodingsAreRejectedOrSafe) {
  const uint64_t seed = EnvU64("CRDT_FUZZ_SEED", 4242);
  const uint64_t iters = EnvU64("CRDT_FUZZ_ITERS", 30000);
  std::mt19937_64 rng(seed);
  Corpus c;
  const CrdtType types[] = {CrdtType::kCounter, CrdtType::kSet, CrdtType::kLww, CrdtType::kMvReg, CrdtType::kMap};
  for (int h = 0; h < 40; ++h) RandomHistory(rng, types[h % 5], &c);
  ASSERT_FALSE(c.states.empty());
  ASSERT_FALSE(c.deltas.empty());
  std::vector<std::string> pool;
  pool.insert(pool.end(), c.states.begin(), c.states.end());
  pool.insert(pool.end(), c.deltas.begin(), c.deltas.end());
  pool.insert(pool.end(), c.contexts.begin(), c.contexts.end());

  // Unmutated corpus decodes.
  Stats sv, dv, cv;
  for (const auto& s : c.states) CheckState(s, &sv);
  for (const auto& s : c.deltas) CheckDelta(s, c, rng, &dv);
  for (const auto& s : c.contexts) CheckContext(s, c, rng, &cv);
  ASSERT_EQ(sv.accepted, c.states.size());
  ASSERT_EQ(dv.accepted, c.deltas.size());
  ASSERT_EQ(cv.accepted, c.contexts.size());

  Stats ss, ds, cs;
  for (uint64_t i = 0; i < iters; ++i) {
    switch (i % 3) {
      case 0:
        CheckState(Mutate(rng, c.states[rng() % c.states.size()], pool), &ss);
        break;
      case 1:
        CheckDelta(Mutate(rng, c.deltas[rng() % c.deltas.size()], pool), c, rng, &ds);
        break;
      default:
        CheckContext(Mutate(rng, c.contexts[rng() % c.contexts.size()], pool), c, rng, &cs);
    }
    if (::testing::Test::HasFatalFailure()) {
      FAIL() << "seed=" << seed << " iteration=" << i;
    }
  }
  // Pure random inputs behind a valid header.
  for (uint64_t i = 0; i < iters / 10; ++i) {
    std::string s = "GMCD";
    s.push_back(2);
    s.push_back(static_cast<char>(rng() % 3));
    s.push_back(static_cast<char>(rng() % 6));
    s.push_back(static_cast<char>(rng() % 2));
    size_t len = rng() % 64;
    for (size_t k = 0; k < len; ++k) s.push_back(static_cast<char>(rng() % 8));
    CheckState(s, &ss);
    CheckDelta(s, c, rng, &ds);
    CheckContext(s, c, rng, &cs);
    if (::testing::Test::HasFatalFailure()) FAIL() << "seed=" << seed << " random iteration=" << i;
  }
  std::printf("[ fuzz ] seed=%llu state %llu/%llu accepted, delta %llu/%llu accepted (%llu merged), "
              "context %llu/%llu accepted\n",
              static_cast<unsigned long long>(seed), static_cast<unsigned long long>(ss.accepted),
              static_cast<unsigned long long>(ss.tried), static_cast<unsigned long long>(ds.accepted),
              static_cast<unsigned long long>(ds.tried), static_cast<unsigned long long>(ds.merged),
              static_cast<unsigned long long>(cs.accepted), static_cast<unsigned long long>(cs.tried));
  EXPECT_GT(ds.merged, 0u);
}

}  // namespace
