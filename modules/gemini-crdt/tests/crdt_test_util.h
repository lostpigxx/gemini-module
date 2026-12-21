#pragma once

// Shared helpers for the gemini-crdt core tests: a minimal node model that drives the core API the
// same way the command layer does (local writes, delta sync through the codec, auto collection).

#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "crdt_codec.h"
#include "crdt_object.h"

namespace gemini_crdt::testutil {

inline std::string Hex(const CrdtState& st) { return ConvergenceDigestHex(st); }

// Full STATE bytes (binding forced to zero) for byte-level comparisons.
inline std::string StateBytes(const CrdtObject& o) {
  CrdtObject copy;
  o.CloneInto(&copy);
  copy.binding = 0;
  std::string out;
  EncodeState(copy, &out);
  return out;
}

inline std::string ContextBytes(const CrdtState& st) {
  std::string out;
  EncodeContext(st.tables, st.ctx, &out, st.write_gen, st.folded_gen);
  return out;
}

inline ContextMsg ContextOf(const CrdtState& st) {
  ContextMsg m;
  std::string enc = ContextBytes(st);
  (void)DecodeContext(enc, &m);
  return m;
}

// Round-trips a delta through the codec so that every exchanged delta is a decoded one.
inline CrdtErr Wire(const Delta& in, Delta* out) {
  std::string enc;
  EncodeDelta(in, &enc);
  return DecodeDelta(enc, out);
}

// One node (primary of one site) holding at most one object.
struct Node {
  std::string site;
  CrdtType type;
  uint64_t epoch = 1;
  uint64_t now_ms = 1'700'000'000'000ULL;
  uint64_t drift_ms = 5000;
  bool auto_gc = true;
  HybridClock clock;
  std::mt19937_64 rng;
  std::unique_ptr<CrdtObject> obj;
  uint64_t remembered_wg = 0;
  uint64_t conflicts = 0;

  Node(std::string s, CrdtType t, uint64_t seed = 1) : site(std::move(s)), type(t), rng(seed) {}

  LocalEnv Env() {
    LocalEnv e;
    e.site = site;
    e.epoch = epoch;
    e.now_ms = now_ms;
    e.clock = &clock;
    e.random_wid = [this]() { return rng(); };
    return e;
  }

  CrdtObject& O() {
    if (!obj) {
      obj = std::make_unique<CrdtObject>(type);
      obj->write_gen = remembered_wg;
    }
    return *obj;
  }

  void DeleteKey() {
    if (obj && obj->write_gen > remembered_wg) remembered_wg = obj->write_gen;
    obj.reset();
  }

  // Runs a local write the way the command layer does: create when missing, drop the object
  // again when the command produced no event.
  template <typename Fn>
  CrdtErr Local(bool create, Fn&& fn, LocalResult* res = nullptr, Delta* out_delta = nullptr) {
    LocalResult tmp;
    LocalResult* r = res ? res : &tmp;
    if (!obj && !create) return CrdtErr::kOk;
    bool created = !obj;
    CrdtObject& o = O();
    Delta d;
    CrdtErr e = fn(o, Env(), &d, r);
    if (e != CrdtErr::kOk || !r->has_event) {
      if (created) obj.reset();
      return e;
    }
    conflicts += r->merge.dot_conflicts;
    now_ms += 1;
    if (out_delta) *out_delta = std::move(d);
    return CrdtErr::kOk;
  }

  CrdtErr Incr(int64_t d, LocalResult* res = nullptr) {
    uint64_t pos = d >= 0 ? static_cast<uint64_t>(d) : 0;
    uint64_t neg = d < 0 ? static_cast<uint64_t>(-(d + 1)) + 1 : 0;
    return Local(true, [&](CrdtObject& o, const LocalEnv& env, Delta* dl, LocalResult* r) {
      return o.CounterIncr(env, pos, neg, dl, r);
    }, res);
  }
  CrdtErr Add(std::vector<std::string_view> m, LocalResult* res = nullptr) {
    return Local(true, [&](CrdtObject& o, const LocalEnv& env, Delta* dl, LocalResult* r) {
      return o.SetAdd(env, m, dl, r);
    }, res);
  }
  CrdtErr Rem(std::vector<std::string_view> m, LocalResult* res = nullptr) {
    return Local(false, [&](CrdtObject& o, const LocalEnv& env, Delta* dl, LocalResult* r) {
      return o.SetRem(env, m, dl, r);
    }, res);
  }
  CrdtErr Set(std::string_view v, LocalResult* res = nullptr) {
    return Local(true, [&](CrdtObject& o, const LocalEnv& env, Delta* dl, LocalResult* r) {
      return o.RegSet(env, v, dl, r);
    }, res);
  }
  CrdtErr MapSet(std::vector<std::pair<std::string_view, std::string_view>> fv, LocalResult* res = nullptr) {
    return Local(true, [&](CrdtObject& o, const LocalEnv& env, Delta* dl, LocalResult* r) {
      return o.MapSet(env, fv, dl, r);
    }, res);
  }
  CrdtErr MapDel(std::vector<std::string_view> f, LocalResult* res = nullptr) {
    return Local(false, [&](CrdtObject& o, const LocalEnv& env, Delta* dl, LocalResult* r) {
      return o.MapDel(env, f, dl, r);
    }, res);
  }
  CrdtErr MapIncr(std::string_view f, int64_t d, LocalResult* res = nullptr) {
    uint64_t pos = d >= 0 ? static_cast<uint64_t>(d) : 0;
    uint64_t neg = d < 0 ? static_cast<uint64_t>(-(d + 1)) + 1 : 0;
    return Local(true, [&](CrdtObject& o, const LocalEnv& env, Delta* dl, LocalResult* r) {
      return o.MapIncr(env, f, pos, neg, dl, r);
    }, res);
  }
  CrdtErr Clear(LocalResult* res = nullptr) {
    return Local(false, [&](CrdtObject& o, const LocalEnv& env, Delta* dl, LocalResult* r) {
      return o.Clear(env, dl, r);
    }, res);
  }

  // Merges a (decoded) delta like CRDT.MERGE: create the object when missing, auto-collect after a
  // state change.
  CrdtErr MergeDelta(const Delta& d, MergeStats* stats_out = nullptr) {
    bool created = !obj;
    if (created) obj = std::make_unique<CrdtObject>(CrdtType::kNone);
    MergeStats st;
    CrdtErr e = obj->MergeExternal(d, epoch, &st);
    if (e != CrdtErr::kOk) {
      if (created) obj.reset();
      return e;
    }
    (void)clock.Observe(d.st.MaxTimestamp(), now_ms, drift_ms);
    conflicts += st.dot_conflicts;
    if (created && (!st.changed || (obj->ctx.Empty() && obj->folded_gen == 0 && obj->write_gen == 0))) {
      obj.reset();
      st.changed = false;
    }
    if (st.changed && auto_gc) AutoGc();
    if (stats_out) *stats_out = st;
    return CrdtErr::kOk;
  }

  size_t CompactStep() {
    if (!obj) return 0;
    size_t reclaimed = 0;
    if (obj->write_gen == obj->folded_gen) {
      obj->ApplyAdvance(obj->folded_gen + 1);
    }
    if (obj->write_gen == obj->folded_gen + 1 && obj->GenerationStable(site, obj->folded_gen + 1, obj->folded_gen)) {
      obj->ApplyAdvance(obj->folded_gen + 2);
    }
    while (obj->write_gen >= obj->folded_gen + 2 &&
           obj->GenerationStable(site, obj->folded_gen + 2, obj->folded_gen + 1)) {
      AutoGc();
      bool changed = false;
      reclaimed += obj->FoldGeneration(obj->folded_gen + 1, &changed);
      if (!changed) break;
    }
    return reclaimed;
  }

  size_t AutoGc() {
    if (!obj || obj->tombstones.empty()) return 0;
    CausalContext stable = obj->StablePoint(site);
    if (stable.Empty() || !obj->HasTombstoneIn(stable)) return 0;
    CausalContext eff;
    bool changed = false;
    return obj->ApplyFloor(stable, &eff, &changed);
  }

  // Delta of this node's object for the requester context `cq` (nullptr = empty).
  CrdtErr DeltaFor(const ContextMsg* cq, Delta* out) const {
    Delta raw;
    CrdtErr e = obj->ExtractDelta(cq, site, &raw);
    if (e != CrdtErr::kOk) return e;
    return Wire(raw, out);
  }
};

// One synchronisation step src -> dst using dst's current context.
inline CrdtErr SyncOnce(Node& src, Node& dst, MergeStats* stats = nullptr) {
  if (!src.obj) return CrdtErr::kOk;
  ContextMsg cq;
  const ContextMsg* pcq = nullptr;
  if (dst.obj) {
    cq = ContextOf(*dst.obj);
    pcq = &cq;
  }
  Delta d;
  CrdtErr e = src.DeltaFor(pcq, &d);
  if (e != CrdtErr::kOk) return e;
  return dst.MergeDelta(d, stats);
}

inline void SyncAll(std::vector<Node*> nodes, int rounds = 3) {
  for (int r = 0; r < rounds; ++r) {
    for (Node* a : nodes) {
      for (Node* b : nodes) {
        if (a != b) (void)SyncOnce(*a, *b);
      }
    }
  }
}

inline std::vector<std::string> Members(const CrdtState& st) {
  std::vector<std::string> out;
  if (const SetState* s = st.Set()) {
    for (const auto& [m, d] : s->members) out.emplace_back(m.data(), m.size());
  }
  return out;
}

inline std::vector<std::string> MvVals(const CrdtState& st) {
  std::vector<std::string_view> v;
  st.MvValues(&v);
  return std::vector<std::string>(v.begin(), v.end());
}

inline std::string Lww(const CrdtState& st) {
  std::string_view v;
  if (!st.LwwValue(&v)) return "(nil)";
  return std::string(v);
}

inline std::vector<std::pair<std::string, std::string>> MapAll(const CrdtState& st) {
  std::vector<std::pair<std::string_view, std::string>> v;
  st.MapVisible(&v);
  std::vector<std::pair<std::string, std::string>> out;
  for (auto& [f, val] : v) out.emplace_back(std::string(f), val);
  return out;
}

}  // namespace gemini_crdt::testutil
