#include "crdt_codec.h"

#include <algorithm>
#include <cstring>

#include "gemini_binary.h"

namespace gemini_crdt {

namespace {

constexpr char kMagic[4] = {'G', 'M', 'C', 'D'};
constexpr uint32_t kNone32 = 0xFFFFFFFFu;
constexpr uint8_t kFoldedPositive = 0x01;  // Includes zero.
constexpr uint8_t kFoldedNegative = 0x03;
constexpr uint8_t kFoldedReset = 0x05;

void AppendU8(std::string* out, uint8_t v) { gemini::BinWriter(out).WriteU8(v); }

void AppendU64(std::string* out, uint64_t v) { gemini::BinWriter(out).WriteU64(v); }

void AppendStr(std::string* out, std::string_view s) { gemini::BinWriter(out).WriteVarBytes(s); }

void AppendHeader(std::string* out, EncKind kind, CrdtType type, uint8_t flags) {
  gemini::BinWriter w(out);
  w.WriteRaw(kMagic, 4);
  w.WriteU8(kCodecVersion);
  w.WriteU8(static_cast<uint8_t>(kind));
  w.WriteU8(static_cast<uint8_t>(type));
  w.WriteU8(flags);
}

std::string_view View(const RmString& s) { return std::string_view(s.data(), s.size()); }

// Canonical remapping of a writer table restricted to the referenced sites and writers.
class Canon {
 public:
  explicit Canon(const WriterTable& t) : t_(t), wused_(t.WriterCount(), false), sused_(t.SiteCount(), false) {}

  void UseWriter(uint32_t w) {
    wused_[w] = true;
    sused_[t_.Writer(w).site] = true;
  }
  void UseSite(uint32_t s) { sused_[s] = true; }
  void UseDot(const Dot& d) { UseWriter(d.writer); }
  void UseCtx(const CausalContext& c) {
    for (const auto& [w, list] : c.Writers()) {
      if (!list.empty()) UseWriter(w);
    }
  }
  void UseCounter(const CounterState& c) {
    if (c.folded.active && c.folded.reset_gen > 0) UseDot(c.folded.rdot);
    for (const auto& [w, s] : c.slots) UseWriter(w);
    for (const auto& [w, b] : c.bases) {
      UseWriter(w);
      UseDot(b.rdot);
    }
  }
  void UsePayload(const CrdtState& st) {
    std::vector<Dot> dots;
    st.CollectStoreDots(&dots);
    for (const Dot& d : dots) UseDot(d);
    if (const CounterState* c = st.Counter()) UseCounter(*c);
    if (const MapState* m = st.Map()) {
      for (const auto& [f, fs] : m->fields) UseCounter(fs.counter);
    }
  }
  void UseTombstones(const TombstoneMap& tm) {
    for (const auto& [r, dr] : tm) {
      UseDot(r);
      for (const Dot& x : dr) UseDot(x);
    }
  }
  void UsePeers(const PeerMap& pm) {
    for (const auto& [s, p] : pm) {
      if (p.Empty()) continue;
      UseSite(s);
      UseCtx(p.ctx);
    }
  }

  void Build() {
    std::vector<uint32_t> sites;
    for (uint32_t s = 0; s < sused_.size(); ++s) {
      if (sused_[s]) sites.push_back(s);
    }
    std::sort(sites.begin(), sites.end(), [&](uint32_t a, uint32_t b) { return t_.SiteName(a) < t_.SiteName(b); });
    site_map_.assign(sused_.size(), kNone32);
    for (uint32_t i = 0; i < sites.size(); ++i) site_map_[sites[i]] = i;
    site_order_ = std::move(sites);

    std::vector<uint32_t> ws;
    for (uint32_t w = 0; w < wused_.size(); ++w) {
      if (wused_[w]) ws.push_back(w);
    }
    std::sort(ws.begin(), ws.end(), [&](uint32_t a, uint32_t b) {
      uint32_t sa = site_map_[t_.Writer(a).site], sb = site_map_[t_.Writer(b).site];
      if (sa != sb) return sa < sb;
      if (t_.Writer(a).gen != t_.Writer(b).gen) return t_.Writer(a).gen < t_.Writer(b).gen;
      return t_.Writer(a).wid < t_.Writer(b).wid;
    });
    writer_map_.assign(wused_.size(), kNone32);
    for (uint32_t i = 0; i < ws.size(); ++i) writer_map_[ws[i]] = i;
    writer_order_ = std::move(ws);
  }

  uint32_t W(uint32_t w) const { return writer_map_[w]; }
  uint32_t S(uint32_t s) const { return site_map_[s]; }
  Dot D(const Dot& d) const { return Dot{W(d.writer), d.t}; }

  void EmitTables(std::string* out) const {
    AppendVarint(out, site_order_.size());
    for (uint32_t s : site_order_) AppendStr(out, t_.SiteName(s));
    AppendVarint(out, writer_order_.size());
    for (uint32_t w : writer_order_) {
      AppendVarint(out, site_map_[t_.Writer(w).site]);
      AppendVarint(out, t_.Writer(w).gen);
      AppendU64(out, t_.Writer(w).wid);
    }
  }

  void EmitDot(std::string* out, const Dot& d) const {
    AppendVarint(out, W(d.writer));
    AppendVarint(out, d.t);
  }

  void EmitCtx(std::string* out, const CausalContext& c) const {
    std::vector<std::pair<uint32_t, const IntervalList*>> v;
    for (const auto& [w, list] : c.Writers()) {
      if (!list.empty()) v.emplace_back(W(w), &list);
    }
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    AppendVarint(out, v.size());
    for (const auto& [cw, list] : v) {
      AppendVarint(out, cw);
      AppendVarint(out, list->size());
      for (const Interval& iv : *list) {
        AppendVarint(out, iv.lo);
        AppendVarint(out, iv.hi);
      }
    }
  }

  std::vector<Dot> SortedDots(const DotList& in) const {
    std::vector<Dot> v;
    v.reserve(in.size());
    for (const Dot& d : in) v.push_back(D(d));
    std::sort(v.begin(), v.end());
    return v;
  }

  void EmitDots(std::string* out, const DotList& in) const {
    std::vector<Dot> v = SortedDots(in);
    AppendVarint(out, v.size());
    for (const Dot& d : v) {
      AppendVarint(out, d.writer);
      AppendVarint(out, d.t);
    }
  }

  void EmitPeers(std::string* out, const PeerMap& pm) const {
    std::vector<std::pair<uint32_t, const PeerEntry*>> v;
    for (const auto& [s, p] : pm) {
      if (!p.Empty()) v.emplace_back(S(s), &p);
    }
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    AppendVarint(out, v.size());
    for (const auto& [cs, p] : v) {
      AppendVarint(out, cs);
      AppendVarint(out, p->write_gen);
      EmitCtx(out, p->ctx);
    }
  }

  void EmitTombstones(std::string* out, const TombstoneMap& tm) const {
    std::vector<std::pair<Dot, const DotList*>> v;
    v.reserve(tm.size());
    for (const auto& [r, dr] : tm) v.emplace_back(D(r), &dr);
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    AppendVarint(out, v.size());
    for (const auto& [r, dr] : v) {
      AppendVarint(out, r.writer);
      AppendVarint(out, r.t);
      EmitDots(out, *dr);
    }
  }

  void EmitCounter(std::string* out, const CounterState& c) const {
    if (!c.folded.active) {
      AppendU8(out, 0);
    } else if (c.folded.reset_gen > 0) {
      AppendU8(out, kFoldedReset);
      AppendVarint(out, c.folded.reset_gen);
      EmitDot(out, c.folded.rdot);
    } else {
      bool neg = c.folded.value < 0;
      UInt128 mag = neg ? static_cast<UInt128>(-(c.folded.value + 1)) + 1 : static_cast<UInt128>(c.folded.value);
      AppendU8(out, neg ? kFoldedNegative : kFoldedPositive);
      AppendVarint(out, static_cast<uint64_t>(mag));
      AppendVarint(out, static_cast<uint64_t>(mag >> 64));
    }
    std::vector<std::pair<uint32_t, const CounterSlot*>> slots;
    for (const auto& [w, s] : c.slots) slots.emplace_back(W(w), &s);
    std::sort(slots.begin(), slots.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    AppendVarint(out, slots.size());
    for (const auto& [cw, s] : slots) {
      AppendVarint(out, cw);
      AppendVarint(out, s->p);
      AppendVarint(out, s->n);
      AppendVarint(out, s->k);
      AppendVarint(out, s->t);
    }
    std::vector<std::pair<uint32_t, const CounterBase*>> bases;
    for (const auto& [w, b] : c.bases) bases.emplace_back(W(w), &b);
    std::sort(bases.begin(), bases.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    AppendVarint(out, bases.size());
    for (const auto& [cw, b] : bases) {
      AppendVarint(out, cw);
      AppendVarint(out, b->bp);
      AppendVarint(out, b->bn);
      AppendVarint(out, b->bk);
      AppendVarint(out, b->obs_t);
      EmitDot(out, b->rdot);
    }
  }

  void EmitRegs(std::string* out, const RmVector<RegEntry>& regs) const {
    std::vector<std::pair<Dot, const RegEntry*>> v;
    v.reserve(regs.size());
    for (const auto& e : regs) v.emplace_back(D(e.dot), &e);
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    AppendVarint(out, v.size());
    for (const auto& [d, e] : v) {
      AppendVarint(out, d.writer);
      AppendVarint(out, d.t);
      AppendStr(out, View(e->value));
    }
  }

  void EmitPayload(std::string* out, const CrdtState& st) const {
    if (const CounterState* c = st.Counter()) {
      EmitCounter(out, *c);
    } else if (const SetState* s = st.Set()) {
      AppendVarint(out, s->members.size());
      for (const auto& [member, dots] : s->members) {
        AppendStr(out, View(member));
        EmitDots(out, dots);
      }
    } else if (const RegisterState* r = st.Reg()) {
      EmitRegs(out, r->entries);
    } else if (const MapState* m = st.Map()) {
      AppendVarint(out, m->fields.size());
      for (const auto& [field, fs] : m->fields) {
        AppendStr(out, View(field));
        EmitRegs(out, fs.regs);
        EmitCounter(out, fs.counter);
      }
    }
  }

 private:
  const WriterTable& t_;
  std::vector<bool> wused_;
  std::vector<bool> sused_;
  std::vector<uint32_t> site_map_, site_order_, writer_map_, writer_order_;
};

// ---------------------------------------------------------------------------
// Decoding
// ---------------------------------------------------------------------------

struct Refs {
  std::vector<bool> sites;
  std::vector<bool> writers;
  const WriterTable* t = nullptr;

  void Writer(uint32_t w) {
    writers[w] = true;
    sites[t->Writer(w).site] = true;
  }
  bool All() const {
    for (bool b : sites) {
      if (!b) return false;
    }
    for (bool b : writers) {
      if (!b) return false;
    }
    return true;
  }
};

CrdtErr ReadHeader(gemini::BinReader* r, EncKind* kind, uint8_t* type, uint8_t* flags) {
  if (r->Remaining() < 8) return CrdtErr::kInvalidPayload;
  if (!r->MatchMagic(kMagic, 4)) return CrdtErr::kInvalidPayload;
  uint8_t ver = 0, k = 0;
  r->ReadU8(&ver);
  if (ver != kCodecVersion) return CrdtErr::kUnsupportedVersion;
  r->ReadU8(&k);
  r->ReadU8(type);
  r->ReadU8(flags);
  if (k > 2) return CrdtErr::kInvalidPayload;
  *kind = static_cast<EncKind>(k);
  return CrdtErr::kOk;
}

bool ReadTables(gemini::BinReader* r, WriterTable* t, Refs* refs) {
  uint64_t ns = 0;
  if (!r->ReadVarCount(&ns, 2) || ns > kMaxSites) return false;
  std::string_view prev;
  for (uint64_t i = 0; i < ns; ++i) {
    std::string_view name;
    if (!r->ReadVarBytes(&name, kMaxSiteNameLen) || !IsValidSiteName(name)) return false;
    if (i > 0 && !(prev < name)) return false;
    t->InternSite(name);
    prev = name;
  }
  uint64_t nw = 0;
  if (!r->ReadVarCount(&nw, 10) || nw > kMaxWriters) return false;
  uint64_t prev_site = 0, prev_gen = 0, prev_wid = 0;
  for (uint64_t i = 0; i < nw; ++i) {
    uint64_t site = 0, gen = 0, wid = 0;
    if (!r->ReadVarint(&site) || site >= ns || !r->ReadVarint(&gen) || gen > kMaxGeneration || !r->ReadU64(&wid)) {
      return false;
    }
    if (i > 0) {
      bool asc = (prev_site < site) || (prev_site == site && prev_gen < gen) ||
                 (prev_site == site && prev_gen == gen && prev_wid < wid);
      if (!asc) return false;
    }
    t->InternWriter(t->SiteName(static_cast<uint32_t>(site)), gen, wid);
    prev_site = site;
    prev_gen = gen;
    prev_wid = wid;
  }
  refs->t = t;
  refs->sites.assign(ns, false);
  refs->writers.assign(nw, false);
  return true;
}

bool ReadCtx(gemini::BinReader* r, Refs* refs, CausalContext* out) {
  uint64_t m = 0;
  if (!r->ReadVarCount(&m, 4)) return false;
  uint64_t prev_w = 0;
  for (uint64_t i = 0; i < m; ++i) {
    uint64_t w = 0, k = 0;
    if (!r->ReadVarint(&w) || w >= refs->writers.size()) return false;
    if (i > 0 && w <= prev_w) return false;
    if (!r->ReadVarCount(&k, 2) || k == 0) return false;
    IntervalList list;
    list.reserve(std::min<size_t>(static_cast<size_t>(k), 1024));
    uint64_t prev_hi = 0;
    for (uint64_t j = 0; j < k; ++j) {
      uint64_t lo = 0, hi = 0;
      if (!r->ReadVarint(&lo) || !r->ReadVarint(&hi)) return false;
      if (lo >= hi || hi > kMaxTimestamp) return false;
      if (j > 0 && lo <= prev_hi) return false;
      list.push_back(Interval{lo, hi});
      prev_hi = hi;
    }
    out->SetWriterList(static_cast<uint32_t>(w), std::move(list));
    refs->Writer(static_cast<uint32_t>(w));
    prev_w = w;
  }
  return true;
}

bool ReadDot(gemini::BinReader* r, Refs* refs, Dot* out) {
  uint64_t w = 0, t = 0;
  if (!r->ReadVarint(&w) || w >= refs->writers.size()) return false;
  if (!r->ReadVarint(&t) || t == 0 || t > kMaxTimestamp) return false;
  out->writer = static_cast<uint32_t>(w);
  out->t = t;
  refs->Writer(out->writer);
  return true;
}

bool ReadDots(gemini::BinReader* r, Refs* refs, DotList* out) {
  uint64_t k = 0;
  if (!r->ReadVarCount(&k, 2) || k == 0) return false;
  out->reserve(std::min<size_t>(static_cast<size_t>(k), 1024));
  for (uint64_t i = 0; i < k; ++i) {
    Dot d;
    if (!ReadDot(r, refs, &d)) return false;
    if (!out->empty() && !(out->back() < d)) return false;
    out->push_back(d);
  }
  return true;
}

bool ReadPeers(gemini::BinReader* r, Refs* refs, PeerMap* out) {
  uint64_t m = 0;
  if (!r->ReadVarCount(&m, 3)) return false;
  uint64_t prev = 0;
  for (uint64_t i = 0; i < m; ++i) {
    uint64_t s = 0, wg = 0;
    if (!r->ReadVarint(&s) || s >= refs->sites.size() || !r->ReadVarint(&wg) || wg > kMaxGeneration) return false;
    if (i > 0 && s <= prev) return false;
    CausalContext c;
    if (!ReadCtx(r, refs, &c)) return false;
    if (wg == 0 && c.Empty()) return false;
    refs->sites[s] = true;
    out->emplace(static_cast<uint32_t>(s), PeerEntry{std::move(c), wg});
    prev = s;
  }
  return true;
}

bool ReadTombstones(gemini::BinReader* r, Refs* refs, TombstoneMap* out) {
  uint64_t m = 0;
  if (!r->ReadVarCount(&m, 5)) return false;
  Dot prev;
  for (uint64_t i = 0; i < m; ++i) {
    Dot rd;
    if (!ReadDot(r, refs, &rd)) return false;
    if (i > 0 && !(prev < rd)) return false;
    DotList dr;
    if (!ReadDots(r, refs, &dr)) return false;
    out->emplace(rd, std::move(dr));
    prev = rd;
  }
  return true;
}

// The writer and reader use exactly four tag combinations. A reset carries
// a generation and dot instead of a magnitude. Only a live value may be negative.
bool ReadFoldedCounter(gemini::BinReader* r, Refs* refs, FoldedCounter* out) {
  uint8_t flags = 0;
  if (!r->ReadU8(&flags)) return false;
  if (flags == 0) return true;
  out->active = true;
  if (flags == kFoldedReset) {
    if (!r->ReadVarint(&out->reset_gen) || out->reset_gen == 0 || out->reset_gen > kMaxGeneration) return false;
    return ReadDot(r, refs, &out->rdot);
  }
  if (flags != kFoldedPositive && flags != kFoldedNegative) return false;
  uint64_t lo = 0, hi = 0;
  if (!r->ReadVarint(&lo) || !r->ReadVarint(&hi)) return false;
  const UInt128 magnitude = (static_cast<UInt128>(hi) << 64) | lo;
  constexpr UInt128 kSignBit = UInt128{1} << 127;
  if (flags == kFoldedNegative) {
    if (magnitude == 0 || magnitude > kSignBit) return false;
    out->value = static_cast<Int128>(UInt128{0} - magnitude);
  } else {
    if (magnitude >= kSignBit) return false;
    out->value = static_cast<Int128>(magnitude);
  }
  return true;
}

// Each table is strictly ordered by writer. Decode into fresh storage and
// publish only complete rows. The caller discards partial tables on failure.
template <class Table, class ReadEntry>
bool ReadCounterTable(gemini::BinReader* r, Refs* refs, Table* rows, size_t min_bytes, ReadEntry read_entry) {
  uint64_t count = 0;
  if (!r->ReadVarCount(&count, min_bytes)) return false;
  uint64_t prev = 0;
  for (uint64_t i = 0; i < count; ++i) {
    uint64_t w = 0;
    if (!r->ReadVarint(&w) || w >= refs->writers.size() || (i > 0 && w <= prev)) return false;
    typename Table::mapped_type entry;
    if (!read_entry(entry)) return false;
    const auto writer = static_cast<uint32_t>(w);
    rows->emplace(writer, entry);
    refs->Writer(writer);
    prev = w;
  }
  return true;
}

bool ReadCounter(gemini::BinReader* r, Refs* refs, CounterState* out) {
  if (!ReadFoldedCounter(r, refs, &out->folded)) return false;
  auto read_slot = [r](CounterSlot& slot) {
    if (!r->ReadVarint(&slot.p) || !r->ReadVarint(&slot.n) || !r->ReadVarint(&slot.k) || !r->ReadVarint(&slot.t)) {
      return false;
    }
    return slot.k != 0 && slot.t != 0 && slot.t <= kMaxTimestamp;
  };
  auto read_base = [r, refs](CounterBase& base) {
    if (!r->ReadVarint(&base.bp) || !r->ReadVarint(&base.bn) || !r->ReadVarint(&base.bk) ||
        !r->ReadVarint(&base.obs_t)) {
      return false;
    }
    if (base.obs_t == 0 || base.obs_t > kMaxTimestamp) return false;
    return ReadDot(r, refs, &base.rdot);
  };
  return ReadCounterTable(r, refs, &out->slots, 5, read_slot) && ReadCounterTable(r, refs, &out->bases, 7, read_base);
}

bool ReadRegs(gemini::BinReader* r, Refs* refs, RmVector<RegEntry>* out, size_t min_entries) {
  uint64_t m = 0;
  if (!r->ReadVarCount(&m, 3) || m < min_entries) return false;
  out->reserve(std::min<size_t>(static_cast<size_t>(m), 1024));
  for (uint64_t i = 0; i < m; ++i) {
    RegEntry e;
    std::string_view v;
    if (!ReadDot(r, refs, &e.dot)) return false;
    if (!out->empty() && !(out->back().dot < e.dot)) return false;
    if (!r->ReadVarBytes(&v, kMaxValueLen)) return false;
    e.value.assign(v.data(), v.size());
    out->push_back(std::move(e));
  }
  return true;
}

bool ReadMapPayload(gemini::BinReader* r, Refs* refs, CrdtState* st) {
  MapState* m = st->Map();
  uint64_t f = 0;
  if (!r->ReadVarCount(&f, 5)) return false;
  std::string_view prev;
  for (uint64_t i = 0; i < f; ++i) {
    std::string_view field;
    if (!r->ReadVarBytes(&field, kMaxMemberLen)) return false;
    if (i > 0 && !(prev < field)) return false;
    RmVector<RegEntry> regs;
    if (!ReadRegs(r, refs, &regs, 0)) return false;
    CounterState counter;
    if (!ReadCounter(r, refs, &counter)) return false;
    if (regs.empty() && counter.Empty()) return false;
    for (const auto& e : regs) {
      if (m->by_dot.count(e.dot)) return false;
      st->AddMapRegEntry(field, e.dot, View(e.value));
    }
    if (!counter.Empty()) {
      auto it = m->fields.find(field);
      if (it == m->fields.end()) it = m->fields.emplace(RmString(field.data(), field.size()), FieldState()).first;
      it->second.counter = std::move(counter);
    }
    prev = field;
  }
  return true;
}

bool ReadPayload(gemini::BinReader* r, Refs* refs, CrdtState* st) {
  if (CounterState* c = st->Counter()) return ReadCounter(r, refs, c);
  if (SetState* s = st->Set()) {
    uint64_t m = 0;
    if (!r->ReadVarCount(&m, 4)) return false;
    std::string_view prev;
    for (uint64_t i = 0; i < m; ++i) {
      std::string_view member;
      if (!r->ReadVarBytes(&member, kMaxMemberLen)) return false;
      if (i > 0 && !(prev < member)) return false;
      DotList dots;
      if (!ReadDots(r, refs, &dots)) return false;
      for (const Dot& d : dots) {
        if (s->by_dot.count(d)) return false;
        st->AddSetDot(member, d);
      }
      prev = member;
    }
    return true;
  }
  if (RegisterState* rs = st->Reg()) return ReadRegs(r, refs, &rs->entries, 0);
  if (st->Map()) return ReadMapPayload(r, refs, st);
  return false;
}

bool ValidGenPair(uint64_t write_gen, uint64_t folded_gen) {
  if (write_gen > kMaxGeneration || folded_gen > kMaxGeneration) return false;
  return folded_gen == 0 || (folded_gen < kMaxGeneration && write_gen >= folded_gen + 1);
}

// A null base denotes a complete state (STATE or full DELTA). A peer delta
// may also refer to its base, even for a folded reset.
bool Covered(const CausalContext& range, const CausalContext* base, const Dot& dot) {
  return range.Contains(dot) || (base && base->Contains(dot));
}

// A local event has an explicit but empty base. Merge checks its observations
// against the receiving replica. Its own events still have to be in range.
bool ValidObservation(const CrdtState& st, const CausalContext* base, const Dot& dot) {
  return (base && base->Empty()) || Covered(st.ctx, base, dot);
}

// Only a folded reset can use the base for its event dot. Ordinary reset
// events and slot updates must be present in the transmitted range itself.
bool CheckCounterDomain(const CrdtState& st, const CausalContext* base, const CounterState& c) {
  if (c.folded.active) {
    if (st.folded_gen == 0) return false;
    if (c.folded.reset_gen > 0) {
      if (c.folded.reset_gen != st.folded_gen) return false;
      if (!Covered(st.ctx, base, c.folded.rdot)) return false;
      if (st.tables.Writer(c.folded.rdot.writer).gen < st.folded_gen + 1) return false;
    }
  }
  for (const auto& [w, slot] : c.slots) {
    if (st.tables.Writer(w).gen < st.folded_gen || !st.ctx.Contains(w, slot.t)) return false;
  }
  for (const auto& [w, offset] : c.bases) {
    const auto generation = st.tables.Writer(w).gen;
    if (generation < st.folded_gen || st.tables.Writer(offset.rdot.writer).gen < generation) return false;
    if (!st.ctx.Contains(offset.rdot) || !ValidObservation(st, base, Dot{w, offset.obs_t})) return false;
  }
  return true;
}

bool CheckDomain(const CrdtState& st, const CausalContext* base = nullptr) {
  if (!base && !st.ctx.Includes(st.gc_floor)) return false;
  if (const CounterState* counter = st.Counter()) {
    if (!CheckCounterDomain(st, base, *counter)) return false;
  } else if (const MapState* map = st.Map()) {
    for (const auto& [field, value] : map->fields) {
      if (!CheckCounterDomain(st, base, value.counter)) return false;
    }
  }
  std::vector<Dot> store;
  st.CollectStoreDots(&store);
  for (const Dot& d : store) {
    if (!st.ctx.Contains(d)) return false;
  }
  std::sort(store.begin(), store.end());
  for (const auto& [r, dr] : st.tombstones) {
    if (!st.ctx.Contains(r) || (!base && st.gc_floor.Contains(r))) return false;
    for (const Dot& x : dr) {
      if (std::binary_search(store.begin(), store.end(), x) || !ValidObservation(st, base, x)) return false;
    }
  }
  return true;
}

bool Disjoint(const CausalContext& a, const CausalContext& b) {
  for (const auto& [w, list] : a.Writers()) {
    const IntervalList* other = b.Find(w);
    if (other && !CausalContext::IntersectLists(list, *other).empty()) return false;
  }
  return true;
}

bool CheckDeltaRules(const Delta& delta) {
  if (delta.full) return delta.base.Empty() && CheckDomain(delta.st);
  return Disjoint(delta.base, delta.st.ctx) && CheckDomain(delta.st, &delta.base);
}

// Lightweight 128-bit FNV-1a + SplitMix64 mixing, identical to the other modules' canonical digest.
struct Hash128 {
  uint64_t h1 = 0x6c62272e07bb0142ULL;
  uint64_t h2 = 0x9e3779b97f4a7c15ULL;

  static uint64_t Mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
  }

  void UpdateBytes(const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) {
      h1 = (h1 ^ p[i]) * 0x100000001b3ULL;
      h2 = (h2 ^ static_cast<uint64_t>(p[i] + 17)) * 0x100000001b3ULL;
    }
    h1 = Mix64(h1 ^ n);
    h2 = Mix64(h2 ^ (n * 0x9e3779b97f4a7c15ULL));
  }

  void Finalize(uint8_t out[16]) const {
    uint64_t a = Mix64(h1 ^ (h2 >> 1));
    uint64_t b = Mix64(h2 ^ (h1 << 1));
    for (int i = 0; i < 8; ++i) out[i] = static_cast<uint8_t>((a >> (i * 8)) & 0xFF);
    for (int i = 0; i < 8; ++i) out[8 + i] = static_cast<uint8_t>((b >> (i * 8)) & 0xFF);
  }
};

}  // namespace

void AppendVarint(std::string* out, uint64_t v) { gemini::BinWriter(out).WriteVarint(v); }

// ---------------------------------------------------------------------------
// Encoding
// ---------------------------------------------------------------------------

void EncodeState(const CrdtObject& obj, std::string* out) {
  out->clear();
  Canon c(obj.tables);
  c.UseCtx(obj.ctx);
  c.UseCtx(obj.gc_floor);
  c.UsePeers(obj.peers);
  c.UseTombstones(obj.tombstones);
  c.UsePayload(obj);
  c.Build();
  AppendHeader(out, EncKind::kState, obj.type, 0);
  c.EmitTables(out);
  AppendU64(out, obj.binding);
  AppendVarint(out, obj.write_gen);
  AppendVarint(out, obj.folded_gen);
  c.EmitCtx(out, obj.ctx);
  c.EmitCtx(out, obj.gc_floor);
  c.EmitPeers(out, obj.peers);
  c.EmitTombstones(out, obj.tombstones);
  c.EmitPayload(out, obj);
}

void EncodeDelta(const Delta& d, std::string* out) {
  out->clear();
  const CrdtState& st = d.st;
  Canon c(st.tables);
  if (!d.full) c.UseCtx(d.base);
  c.UseCtx(st.ctx);
  if (d.full) c.UseCtx(st.gc_floor);
  c.UsePeers(st.peers);
  c.UseTombstones(st.tombstones);
  c.UsePayload(st);
  if (d.origin >= 0) c.UseSite(static_cast<uint32_t>(d.origin));
  c.Build();
  AppendHeader(out, EncKind::kDelta, st.type, d.full ? kFlagFull : 0);
  c.EmitTables(out);
  AppendVarint(out, d.origin >= 0 ? static_cast<uint64_t>(c.S(static_cast<uint32_t>(d.origin))) + 1 : 0);
  AppendVarint(out, st.write_gen);
  AppendVarint(out, st.folded_gen);
  c.EmitCtx(out, d.full ? CausalContext() : d.base);
  c.EmitCtx(out, st.ctx);
  if (d.full) c.EmitCtx(out, st.gc_floor);
  c.EmitPeers(out, st.peers);
  c.EmitTombstones(out, st.tombstones);
  c.EmitPayload(out, st);
}

void EncodeContext(const WriterTable& tables, const CausalContext& ctx, std::string* out, uint64_t write_gen,
                   uint64_t folded_gen) {
  out->clear();
  Canon c(tables);
  c.UseCtx(ctx);
  c.Build();
  AppendHeader(out, EncKind::kContext, CrdtType::kNone, 0);
  c.EmitTables(out);
  AppendVarint(out, write_gen);
  AppendVarint(out, folded_gen);
  c.EmitCtx(out, ctx);
}

// ---------------------------------------------------------------------------
// Decoding
// ---------------------------------------------------------------------------

CrdtErr DecodeState(std::string_view data, CrdtObject* out) {
  *out = CrdtObject();
  gemini::BinReader r(data);
  EncKind kind;
  uint8_t type = 0, flags = 0;
  CrdtErr e = ReadHeader(&r, &kind, &type, &flags);
  if (e != CrdtErr::kOk) return e;
  if (kind != EncKind::kState || !IsValidCrdtType(type) || flags != 0) return CrdtErr::kInvalidPayload;
  out->type = static_cast<CrdtType>(type);
  out->InitPayload(out->type);
  Refs refs;
  if (!ReadTables(&r, &out->tables, &refs)) return CrdtErr::kInvalidPayload;
  if (!r.ReadU64(&out->binding)) return CrdtErr::kInvalidPayload;
  if (!r.ReadVarint(&out->write_gen) || !r.ReadVarint(&out->folded_gen)) return CrdtErr::kInvalidPayload;
  if (!ValidGenPair(out->write_gen, out->folded_gen)) return CrdtErr::kInvalidPayload;
  if (!ReadCtx(&r, &refs, &out->ctx)) return CrdtErr::kInvalidPayload;
  if (!ReadCtx(&r, &refs, &out->gc_floor)) return CrdtErr::kInvalidPayload;
  if (!ReadPeers(&r, &refs, &out->peers)) return CrdtErr::kInvalidPayload;
  if (!ReadTombstones(&r, &refs, &out->tombstones)) return CrdtErr::kInvalidPayload;
  if (!ReadPayload(&r, &refs, out)) return CrdtErr::kInvalidPayload;
  if (!r.AtEnd()) return CrdtErr::kInvalidPayload;
  if (!refs.All()) return CrdtErr::kInvalidPayload;
  if (!CheckDomain(*out)) return CrdtErr::kInvalidPayload;
  out->own = OwnWriter();
  return CrdtErr::kOk;
}

CrdtErr DecodeDelta(std::string_view data, Delta* out) {
  *out = Delta();
  gemini::BinReader r(data);
  EncKind kind;
  uint8_t type = 0, flags = 0;
  CrdtErr e = ReadHeader(&r, &kind, &type, &flags);
  if (e != CrdtErr::kOk) return e;
  if (kind != EncKind::kDelta || !IsValidCrdtType(type) || (flags & ~kFlagFull) != 0) return CrdtErr::kInvalidPayload;
  CrdtState& st = out->st;
  st.type = static_cast<CrdtType>(type);
  st.InitPayload(st.type);
  out->full = (flags & kFlagFull) != 0;
  Refs refs;
  if (!ReadTables(&r, &st.tables, &refs)) return CrdtErr::kInvalidPayload;
  uint64_t origin_plus_1 = 0;
  if (!r.ReadVarint(&origin_plus_1) || origin_plus_1 > refs.sites.size()) return CrdtErr::kInvalidPayload;
  out->origin = static_cast<int64_t>(origin_plus_1) - 1;
  if (out->origin >= 0) refs.sites[static_cast<size_t>(out->origin)] = true;
  if (!r.ReadVarint(&st.write_gen) || !r.ReadVarint(&st.folded_gen)) return CrdtErr::kInvalidPayload;
  if (!ValidGenPair(st.write_gen, st.folded_gen)) return CrdtErr::kInvalidPayload;
  if (!ReadCtx(&r, &refs, &out->base)) return CrdtErr::kInvalidPayload;
  if (!ReadCtx(&r, &refs, &st.ctx)) return CrdtErr::kInvalidPayload;
  if (out->full && !ReadCtx(&r, &refs, &st.gc_floor)) return CrdtErr::kInvalidPayload;
  if (!ReadPeers(&r, &refs, &st.peers)) return CrdtErr::kInvalidPayload;
  if (!ReadTombstones(&r, &refs, &st.tombstones)) return CrdtErr::kInvalidPayload;
  if (!ReadPayload(&r, &refs, &st)) return CrdtErr::kInvalidPayload;
  if (!r.AtEnd()) return CrdtErr::kInvalidPayload;
  if (!refs.All()) return CrdtErr::kInvalidPayload;
  return CheckDeltaRules(*out) ? CrdtErr::kOk : CrdtErr::kInvalidPayload;
}

CrdtErr DecodeContext(std::string_view data, ContextMsg* out) {
  *out = ContextMsg();
  gemini::BinReader r(data);
  EncKind kind;
  uint8_t type = 0, flags = 0;
  CrdtErr e = ReadHeader(&r, &kind, &type, &flags);
  if (e != CrdtErr::kOk) return e;
  if (kind != EncKind::kContext || type != 0 || flags != 0) return CrdtErr::kInvalidPayload;
  Refs refs;
  if (!ReadTables(&r, &out->tables, &refs)) return CrdtErr::kInvalidPayload;
  if (!r.ReadVarint(&out->write_gen) || !r.ReadVarint(&out->folded_gen)) return CrdtErr::kInvalidPayload;
  if (!ValidGenPair(out->write_gen, out->folded_gen)) return CrdtErr::kInvalidPayload;
  if (!ReadCtx(&r, &refs, &out->ctx)) return CrdtErr::kInvalidPayload;
  if (!r.AtEnd()) return CrdtErr::kInvalidPayload;
  if (!refs.All()) return CrdtErr::kInvalidPayload;
  return CrdtErr::kOk;
}

// ---------------------------------------------------------------------------
// Digests, binding, chunks
// ---------------------------------------------------------------------------

void Digest128(std::string_view data, uint8_t out[16]) {
  Hash128 h;
  h.UpdateBytes(data.data(), data.size());
  h.Finalize(out);
}

void StateDigest(const CrdtObject& obj, uint8_t out[16]) {
  std::string enc;
  EncodeState(obj, &enc);
  Digest128(enc, out);
}

std::string ConvergenceDigestHex(const CrdtState& st) {
  Canon c(st.tables);
  c.UseCtx(st.ctx);
  c.UsePayload(st);
  c.Build();
  std::string buf;
  AppendU8(&buf, static_cast<uint8_t>(st.type));
  AppendVarint(&buf, st.folded_gen);
  c.EmitTables(&buf);
  c.EmitCtx(&buf, st.ctx);
  c.EmitPayload(&buf, st);
  uint8_t d[16];
  Digest128(buf, d);
  static const char* kHex = "0123456789abcdef";
  std::string hex(32, '0');
  for (int i = 0; i < 16; ++i) {
    hex[2 * i] = kHex[d[i] >> 4];
    hex[2 * i + 1] = kHex[d[i] & 0xF];
  }
  return hex;
}

uint64_t KeyBinding(int64_t db, std::string_view key) {
  std::string buf;
  AppendVarint(&buf, static_cast<uint64_t>(db));
  if (!key.empty()) buf.append(key.data(), key.size());
  uint8_t d[16];
  Digest128(buf, d);
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(d[i]) << (8 * i);
  return v;
}

std::vector<std::string> SplitIntoChunks(std::string_view payload, size_t chunk_size) {
  return gemini::SplitIntoChunks(payload, chunk_size ? chunk_size : kAofChunkSize);
}

}  // namespace gemini_crdt
