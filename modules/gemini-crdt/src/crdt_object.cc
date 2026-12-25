#include "crdt_object.h"

#include <algorithm>
#include <map>
#include <set>

namespace gemini_crdt {

namespace {

constexpr uint32_t kNoIndex = 0xFFFFFFFFu;

template <typename Vec>
void InsertSortedDot(Vec* v, const Dot& d) {
  auto it = std::lower_bound(v->begin(), v->end(), d);
  if (it != v->end() && *it == d) return;
  v->insert(it, d);
}

RmVector<RegEntry>::iterator FindReg(RmVector<RegEntry>* regs, const Dot& d) {
  auto it =
      std::lower_bound(regs->begin(), regs->end(), d, [](const RegEntry& e, const Dot& x) { return e.dot < x; });
  if (it != regs->end() && it->dot == d) return it;
  return regs->end();
}

RmVector<RegEntry>::const_iterator FindRegConst(const RmVector<RegEntry>& regs, const Dot& d) {
  auto it = std::lower_bound(regs.begin(), regs.end(), d, [](const RegEntry& e, const Dot& x) { return e.dot < x; });
  if (it != regs.end() && it->dot == d) return it;
  return regs.end();
}

void InsertReg(RmVector<RegEntry>* regs, const Dot& d, std::string_view value) {
  auto it =
      std::lower_bound(regs->begin(), regs->end(), d, [](const RegEntry& e, const Dot& x) { return e.dot < x; });
  if (it != regs->end() && it->dot == d) return;
  RegEntry e;
  e.dot = d;
  e.value.assign(value.data(), value.size());
  regs->insert(it, std::move(e));
}

std::string_view View(const RmString& s) { return std::string_view(s.data(), s.size()); }

// Returns the LWW winner among register entries (max by (t, site name, wid)).
const RegEntry* LwwWinner(const WriterTable& tables, const RmVector<RegEntry>& regs) {
  const RegEntry* best = nullptr;
  for (const auto& e : regs) {
    if (!best || tables.LwwLess(best->dot, e.dot)) best = &e;
  }
  return best;
}

// Saturating signed 128-bit addition to avoid UB at INT128_MIN / INT128_MAX.
Int128 SaturatingAdd128(Int128 a, Int128 b) {
  constexpr Int128 kMin128 = static_cast<Int128>(UInt128{1} << 127);
  constexpr Int128 kMax128 = static_cast<Int128>((UInt128{1} << 127) - 1);
  if (b > 0 && a > kMax128 - b) return kMax128;
  if (b < 0 && a < kMin128 - b) return kMin128;
  return a + b;
}

// Generation-first total order for counter reset dots: ensures higher-generation resets always
// dominate lower-generation resets so gen >= F+1 filtering is a semilattice homomorphism (P2).
bool ResetDotLess(const WriterTable& tables, const Dot& a, const Dot& b) {
  uint64_t ga = tables.Writer(a.writer).gen;
  uint64_t gb = tables.Writer(b.writer).gen;
  if (ga != gb) return ga < gb;
  return tables.CanonDotLess(a, b);
}

// Merges `src` counter (at folded_gen `src_fg`, writer indices mapped through `wmap` where
// kNoIndex means reclaimed/ignored) into `dst` (at folded_gen `dst_fg`), producing a counter
// valid at `new_fg = max(dst_fg, src_fg)`.
bool MergeCounterV2(const WriterTable& tables, CounterState* dst, uint64_t dst_fg, const CounterState& src,
                    uint64_t src_fg, const WriterTable& src_tables, const std::vector<uint32_t>& wmap,
                    uint64_t* conflicts) {
  bool changed = false;
  const uint64_t new_fg = std::max(dst_fg, src_fg);

  auto record_future_reset = [&](bool* has, Dot* best, const Dot& r) {
    if (tables.Writer(r.writer).gen < new_fg + 1) return;
    if (!*has || ResetDotLess(tables, *best, r)) {
      *has = true;
      *best = r;
    }
  };

  if (dst_fg == src_fg) {
    if (src.folded.active) {
      FoldedCounter sf = src.folded;
      if (sf.reset_gen > 0) sf.rdot = Dot{wmap[sf.rdot.writer], sf.rdot.t};
      if (!dst->folded.active) {
        dst->folded = sf;
        changed = true;
      } else if (dst->folded.reset_gen > 0 && sf.reset_gen > 0) {
        if (ResetDotLess(tables, dst->folded.rdot, sf.rdot)) {
          dst->folded.rdot = sf.rdot;
          changed = true;
        }
      } else if (sf.reset_gen > 0) {
        dst->folded = sf;
        changed = true;
      } else if (dst->folded.reset_gen == 0 && dst->folded.value != sf.value) {
        ++*conflicts;
        if (sf.value > dst->folded.value) {
          dst->folded.value = sf.value;
          changed = true;
        }
      }
    }
  } else if (src_fg > dst_fg) {
    bool has_fr = false;
    Dot best_fr;
    if (dst->folded.active && dst->folded.reset_gen > 0) record_future_reset(&has_fr, &best_fr, dst->folded.rdot);
    for (const auto& [w, b] : dst->bases) {
      if (tables.Writer(w).gen < new_fg) record_future_reset(&has_fr, &best_fr, b.rdot);
    }
    for (auto it = dst->slots.begin(); it != dst->slots.end();) {
      if (tables.Writer(it->first).gen < new_fg) {
        it = dst->slots.erase(it);
        changed = true;
      } else {
        ++it;
      }
    }
    for (auto it = dst->bases.begin(); it != dst->bases.end();) {
      if (tables.Writer(it->first).gen < new_fg) {
        it = dst->bases.erase(it);
        changed = true;
      } else {
        ++it;
      }
    }
    FoldedCounter nf;
    if (src.folded.active) {
      nf = src.folded;
      if (nf.reset_gen > 0) nf.rdot = Dot{wmap[nf.rdot.writer], nf.rdot.t};
    }
    if (has_fr && (!nf.active || nf.reset_gen == 0 || ResetDotLess(tables, nf.rdot, best_fr))) {
      nf.active = true;
      nf.value = 0;
      nf.reset_gen = new_fg;
      nf.rdot = best_fr;
    }
    if (dst->folded != nf) {
      dst->folded = nf;
      changed = true;
    }
  } else {
    // dst_fg > src_fg: harvest any future resets from src on gen < dst_fg before skipping those writers.
    bool has_fr = false;
    Dot best_fr;
    if (src.folded.active && src.folded.reset_gen > 0) {
      uint32_t rw = wmap[src.folded.rdot.writer];
      if (rw != kNoIndex) record_future_reset(&has_fr, &best_fr, Dot{rw, src.folded.rdot.t});
    }
    for (const auto& [sw, b] : src.bases) {
      if (src_tables.Writer(sw).gen >= new_fg) continue;
      uint32_t rw = wmap[b.rdot.writer];
      if (rw != kNoIndex) record_future_reset(&has_fr, &best_fr, Dot{rw, b.rdot.t});
    }
    if (has_fr && (!dst->folded.active || dst->folded.reset_gen == 0 ||
                   ResetDotLess(tables, dst->folded.rdot, best_fr))) {
      dst->folded.active = true;
      dst->folded.value = 0;
      dst->folded.reset_gen = new_fg;
      dst->folded.rdot = best_fr;
      changed = true;
    }
  }

  for (const auto& [sw, slot] : src.slots) {
    if (src_tables.Writer(sw).gen < new_fg) continue;
    uint32_t xw = wmap[sw];
    if (xw == kNoIndex) continue;
    auto it = dst->slots.find(xw);
    if (it == dst->slots.end()) {
      dst->slots.emplace(xw, slot);
      changed = true;
    } else if (slot.t > it->second.t) {
      it->second = slot;
      changed = true;
    } else if (slot.t == it->second.t && !(slot == it->second)) {
      ++*conflicts;
    }
  }
  for (const auto& [sw, base] : src.bases) {
    if (src_tables.Writer(sw).gen < new_fg) continue;
    uint32_t xw = wmap[sw];
    uint32_t rw = wmap[base.rdot.writer];
    if (xw == kNoIndex || rw == kNoIndex) continue;
    CounterBase lb = base;
    lb.rdot = Dot{rw, base.rdot.t};
    auto it = dst->bases.find(xw);
    if (it == dst->bases.end()) {
      dst->bases.emplace(xw, lb);
      changed = true;
      continue;
    }
    const CounterBase& cur = it->second;
    if (lb.obs_t > cur.obs_t || (lb.obs_t == cur.obs_t && ResetDotLess(tables, cur.rdot, lb.rdot))) {
      it->second = lb;
      changed = true;
    } else if (lb.obs_t == cur.obs_t && lb.rdot == cur.rdot && !(lb == cur)) {
      ++*conflicts;
    }
  }
  return changed;
}

// Folds generation `g` (where current folded_gen == g and write_gen >= g + 2) into FoldedCounter.
void FoldCounterOneGen(const WriterTable& tables, uint64_t g, CounterState* c) {
  bool next_active = false;
  Int128 next_value = 0;
  bool has_future_reset = false;
  Dot best_future_rdot;

  auto record_future = [&](const Dot& r) {
    if (tables.Writer(r.writer).gen < g + 2) return;
    if (!has_future_reset || ResetDotLess(tables, best_future_rdot, r)) {
      has_future_reset = true;
      best_future_rdot = r;
    }
  };

  if (c->folded.active) {
    if (c->folded.reset_gen > 0) {
      record_future(c->folded.rdot);
    } else {
      next_active = true;
      next_value = SaturatingAdd128(next_value, c->folded.value);
    }
  }

  for (const auto& [w, b] : c->bases) {
    if (tables.Writer(w).gen == g) record_future(b.rdot);
  }
  for (const auto& [w, s] : c->slots) {
    if (tables.Writer(w).gen != g) continue;
    auto bit = c->bases.find(w);
    if (bit != c->bases.end() && tables.Writer(bit->second.rdot.writer).gen <= g + 1) {
      if (bit->second.obs_t < s.t) {
        next_active = true;
        Int128 contrib = (static_cast<Int128>(s.p) - static_cast<Int128>(bit->second.bp)) -
                         (static_cast<Int128>(s.n) - static_cast<Int128>(bit->second.bn));
        next_value = SaturatingAdd128(next_value, contrib);
      }
    } else if (bit != c->bases.end()) {
      // Reset by gen >= g + 2 (recorded above as future reset); slot was live as of gen <= g + 1.
      next_active = true;
    } else {
      next_active = true;
      next_value = SaturatingAdd128(next_value, static_cast<Int128>(s.p) - static_cast<Int128>(s.n));
    }
  }

  for (auto it = c->slots.begin(); it != c->slots.end();) {
    if (tables.Writer(it->first).gen <= g) {
      it = c->slots.erase(it);
    } else {
      ++it;
    }
  }
  for (auto it = c->bases.begin(); it != c->bases.end();) {
    if (tables.Writer(it->first).gen <= g) {
      it = c->bases.erase(it);
    } else {
      ++it;
    }
  }

  if (has_future_reset) {
    c->folded = FoldedCounter{true, 0, g + 1, best_future_rdot};
  } else if (next_active) {
    c->folded = FoldedCounter{true, next_value, 0, Dot{}};
  } else {
    c->folded = FoldedCounter{};
  }
}

// Folds all generations in [old_fg, target_fg) in O(slots + bases) time, skipping empty generations.
void FoldCounterToGen(const WriterTable& tables, uint64_t old_fg, uint64_t target_fg, CounterState* c) {
  if (old_fg >= target_fg) return;
  std::vector<uint64_t> steps;
  steps.reserve(c->slots.size() + c->bases.size() + 2);
  for (const auto& [w, s] : c->slots) {
    uint64_t g = tables.Writer(w).gen;
    if (g >= old_fg && g < target_fg) steps.push_back(g);
  }
  for (const auto& [w, b] : c->bases) {
    uint64_t g = tables.Writer(w).gen;
    if (g >= old_fg && g < target_fg) steps.push_back(g);
    uint64_t rg = tables.Writer(b.rdot.writer).gen;
    if (rg > 0 && rg - 1 >= old_fg && rg - 1 < target_fg) steps.push_back(rg - 1);
  }
  if (c->folded.active && c->folded.reset_gen > 0) {
    uint64_t rg = tables.Writer(c->folded.rdot.writer).gen;
    if (rg > 0 && rg - 1 >= old_fg && rg - 1 < target_fg) steps.push_back(rg - 1);
  }
  steps.push_back(target_fg - 1);
  std::sort(steps.begin(), steps.end());
  steps.erase(std::unique(steps.begin(), steps.end()), steps.end());
  for (uint64_t g : steps) {
    if (c->folded.active && c->folded.reset_gen > 0 && c->folded.reset_gen < g) {
      c->folded.reset_gen = g;
    }
    FoldCounterOneGen(tables, g, c);
  }
}

void RemapCounter(CounterState* c, const std::vector<uint32_t>& wmap) {
  if (c->folded.active && c->folded.reset_gen > 0) {
    c->folded.rdot.writer = wmap[c->folded.rdot.writer];
  }
  RmMap<uint32_t, CounterSlot> new_slots;
  for (const auto& [w, s] : c->slots) new_slots.emplace(wmap[w], s);
  c->slots = std::move(new_slots);
  RmMap<uint32_t, CounterBase> new_bases;
  for (const auto& [w, b] : c->bases) {
    CounterBase nb = b;
    nb.rdot.writer = wmap[b.rdot.writer];
    new_bases.emplace(wmap[w], nb);
  }
  c->bases = std::move(new_bases);
}

size_t StringMem(const RmString& s) { return s.HeapBytes(); }

}  // namespace

// ---------------------------------------------------------------------------
// WriterTable
// ---------------------------------------------------------------------------

int64_t WriterTable::FindSite(std::string_view name) const {
  auto it = site_index_.find(name);
  if (it == site_index_.end()) return -1;
  return it->second;
}

int64_t WriterTable::FindWriter(std::string_view site, uint64_t gen, uint64_t wid) const {
  int64_t s = FindSite(site);
  if (s < 0) return -1;
  auto it = writer_index_.find(WriterKey{static_cast<uint32_t>(s), gen, wid});
  if (it == writer_index_.end()) return -1;
  return it->second;
}

uint32_t WriterTable::InternSite(std::string_view name) {
  int64_t s = FindSite(name);
  if (s >= 0) return static_cast<uint32_t>(s);
  uint32_t idx = static_cast<uint32_t>(sites_.size());
  sites_.emplace_back(name.data(), name.size());
  site_index_.emplace(RmString(name.data(), name.size()), idx);
  return idx;
}

uint32_t WriterTable::InternWriter(std::string_view site, uint64_t gen, uint64_t wid) {
  uint32_t s = InternSite(site);
  WriterKey key{s, gen, wid};
  auto it = writer_index_.find(key);
  if (it != writer_index_.end()) return it->second;
  uint32_t idx = static_cast<uint32_t>(writers_.size());
  writers_.push_back(WriterId{s, gen, wid});
  writer_index_.emplace(key, idx);
  return idx;
}

int WriterTable::CompareWriters(uint32_t a, uint32_t b) const {
  if (a == b) return 0;
  const WriterId& wa = writers_[a];
  const WriterId& wb = writers_[b];
  if (wa.site != wb.site) {
    int c = SiteName(wa.site).compare(SiteName(wb.site));
    if (c != 0) return c < 0 ? -1 : 1;
  }
  if (wa.gen != wb.gen) return wa.gen < wb.gen ? -1 : 1;
  if (wa.wid != wb.wid) return wa.wid < wb.wid ? -1 : 1;
  return 0;
}

bool WriterTable::CanonDotLess(const Dot& a, const Dot& b) const {
  int c = CompareWriters(a.writer, b.writer);
  if (c != 0) return c < 0;
  return a.t < b.t;
}

bool WriterTable::LwwLess(const Dot& a, const Dot& b) const {
  if (a.t != b.t) return a.t < b.t;
  return CompareWriters(a.writer, b.writer) < 0;
}

void WriterTable::Clear() {
  sites_.clear();
  writers_.clear();
  site_index_.clear();
  writer_index_.clear();
}

size_t WriterTable::MemoryUsage() const {
  size_t n = sizeof(*this) + sites_.HeapBytes() + writers_.HeapBytes() + site_index_.HeapBytes() +
             writer_index_.HeapBytes();
  for (const auto& s : sites_) n += StringMem(s);
  for (const auto& [k, v] : site_index_) {
    (void)v;
    n += StringMem(k);
  }
  return n;
}

void WriterTable::Defrag(DefragAllocFn fn, void* ctx) noexcept {
  if (!fn) return;
  sites_.Defrag(fn, ctx);
  writers_.Defrag(fn, ctx);
  site_index_.Defrag(fn, ctx);
  writer_index_.Defrag(fn, ctx);
}

// ---------------------------------------------------------------------------
// CounterState
// ---------------------------------------------------------------------------

bool CounterState::SlotLive(uint32_t writer, const CounterSlot& s) const {
  auto it = bases.find(writer);
  return it == bases.end() || it->second.obs_t < s.t;
}

Int128 CounterState::Value() const {
  Int128 sum = folded.Live() ? folded.value : 0;
  for (const auto& [w, s] : slots) {
    auto it = bases.find(w);
    if (it == bases.end()) {
      sum = SaturatingAdd128(sum, static_cast<Int128>(s.p) - static_cast<Int128>(s.n));
      continue;
    }
    const CounterBase& b = it->second;
    if (b.obs_t >= s.t) continue;
    Int128 contrib =
        (static_cast<Int128>(s.p) - static_cast<Int128>(b.bp)) - (static_cast<Int128>(s.n) - static_cast<Int128>(b.bn));
    sum = SaturatingAdd128(sum, contrib);
  }
  return sum;
}

uint64_t CounterState::LiveEvents() const {
  uint64_t total = folded.Live() ? 1 : 0;
  for (const auto& [w, s] : slots) {
    auto it = bases.find(w);
    uint64_t live = s.k;
    if (it != bases.end()) {
      if (it->second.obs_t >= s.t) continue;
      live = s.k > it->second.bk ? s.k - it->second.bk : 0;
    }
    total = (total > UINT64_MAX - live) ? UINT64_MAX : total + live;
  }
  return total;
}

// ---------------------------------------------------------------------------
// CrdtState: payload helpers
// ---------------------------------------------------------------------------

void CrdtState::InitPayload(CrdtType t) {
  switch (t) {
    case CrdtType::kCounter:
      payload.emplace<CounterState>();
      break;
    case CrdtType::kSet:
      payload.emplace<SetState>();
      break;
    case CrdtType::kLww:
    case CrdtType::kMvReg:
      payload.emplace<RegisterState>();
      break;
    case CrdtType::kMap:
      payload.emplace<MapState>();
      break;
    case CrdtType::kNone:
      payload.emplace<std::monostate>();
      break;
  }
}

void CrdtState::CopyFrom(const CrdtState& o) {
  type = o.type;
  write_gen = o.write_gen;
  folded_gen = o.folded_gen;
  tables = o.tables;
  ctx = o.ctx;
  gc_floor = o.gc_floor;
  peers = o.peers;
  tombstones = o.tombstones;
  payload = o.payload;
}

bool CrdtState::HasStoreDot(const Dot& d) const {
  if (const SetState* s = Set()) return s->by_dot.count(d) != 0;
  if (const RegisterState* r = Reg()) return FindRegConst(r->entries, d) != r->entries.end();
  if (const MapState* m = Map()) return m->by_dot.count(d) != 0;
  return false;
}

bool CrdtState::RemoveStoreDot(const Dot& d) {
  if (SetState* s = Set()) {
    auto bit = s->by_dot.find(d);
    if (bit == s->by_dot.end()) return false;
    RmString member = std::move(bit->second);
    s->by_dot.erase(bit);
    auto mit = s->members.find(View(member));
    if (mit != s->members.end()) {
      auto& dots = mit->second;
      auto it = std::lower_bound(dots.begin(), dots.end(), d);
      if (it != dots.end() && *it == d) dots.erase(it);
      if (dots.empty()) s->members.erase(mit);
    }
    return true;
  }
  if (RegisterState* r = Reg()) {
    auto it = FindReg(&r->entries, d);
    if (it == r->entries.end()) return false;
    r->entries.erase(it);
    return true;
  }
  if (MapState* m = Map()) {
    auto bit = m->by_dot.find(d);
    if (bit == m->by_dot.end()) return false;
    RmString field = std::move(bit->second);
    m->by_dot.erase(bit);
    auto fit = m->fields.find(View(field));
    if (fit != m->fields.end()) {
      auto it = FindReg(&fit->second.regs, d);
      if (it != fit->second.regs.end()) fit->second.regs.erase(it);
      if (fit->second.Empty()) m->fields.erase(fit);
    }
    return true;
  }
  return false;
}

void CrdtState::AddSetDot(std::string_view member, const Dot& d) {
  SetState* s = Set();
  auto it = s->members.find(member);
  if (it == s->members.end()) {
    it = s->members.emplace(RmString(member.data(), member.size()), DotList()).first;
  }
  InsertSortedDot(&it->second, d);
  s->by_dot[d] = RmString(member.data(), member.size());
}

void CrdtState::AddRegEntry(const Dot& d, std::string_view value) { InsertReg(&Reg()->entries, d, value); }

void CrdtState::AddMapRegEntry(std::string_view field, const Dot& d, std::string_view value) {
  MapState* m = Map();
  auto it = m->fields.find(field);
  if (it == m->fields.end()) {
    it = m->fields.emplace(RmString(field.data(), field.size()), FieldState()).first;
  }
  InsertReg(&it->second.regs, d, value);
  m->by_dot[d] = RmString(field.data(), field.size());
}

void CrdtState::CollectStoreDots(std::vector<Dot>* out) const {
  if (const SetState* s = Set()) {
    for (const auto& [d, m] : s->by_dot) out->push_back(d);
  } else if (const RegisterState* r = Reg()) {
    for (const auto& e : r->entries) out->push_back(e.dot);
  } else if (const MapState* m = Map()) {
    for (const auto& [d, f] : m->by_dot) out->push_back(d);
  }
}

void CrdtState::CollectStoreDotsInRange(uint32_t writer, uint64_t lo, uint64_t hi, std::vector<Dot>* out) const {
  auto scan = [&](const RmMap<Dot, RmString>& idx) {
    for (auto it = idx.lower_bound(Dot{writer, lo + 1}); it != idx.end(); ++it) {
      if (it->first.writer != writer || it->first.t > hi) break;
      out->push_back(it->first);
    }
  };
  if (const SetState* s = Set()) {
    scan(s->by_dot);
  } else if (const RegisterState* r = Reg()) {
    for (const auto& e : r->entries) {
      if (e.dot.writer == writer && e.dot.t > lo && e.dot.t <= hi) out->push_back(e.dot);
    }
  } else if (const MapState* m = Map()) {
    scan(m->by_dot);
  }
}

void CrdtState::RebuildIndexes() {
  if (SetState* s = Set()) {
    s->by_dot.clear();
    for (const auto& [member, dots] : s->members) {
      for (const Dot& d : dots) s->by_dot[d] = member;
    }
  } else if (MapState* m = Map()) {
    m->by_dot.clear();
    for (const auto& [field, fs] : m->fields) {
      for (const auto& e : fs.regs) m->by_dot[e.dot] = field;
    }
  }
}

void CrdtState::EraseEmptyFields() {
  MapState* m = Map();
  if (!m) return;
  for (auto it = m->fields.begin(); it != m->fields.end();) {
    if (it->second.Empty()) {
      it = m->fields.erase(it);
    } else {
      ++it;
    }
  }
}

// ---------------------------------------------------------------------------
// Merge (design 4.3)
// ---------------------------------------------------------------------------

CrdtErr CrdtState::Merge(const Delta& d, MergeStats* stats, std::vector<uint32_t>* remap_out) {
  const CrdtState& ds = d.st;
  if (!IsValidCrdtType(static_cast<uint8_t>(ds.type))) return CrdtErr::kInvalidPayload;
  if (ds.write_gen > kMaxGeneration || ds.folded_gen > kMaxGeneration) return CrdtErr::kInvalidPayload;
  if (ds.folded_gen > 0 && (ds.folded_gen >= kMaxGeneration || ds.write_gen < ds.folded_gen + 1)) {
    return CrdtErr::kInvalidPayload;
  }
  // 1. Type and folded-generation check.
  if (type != CrdtType::kNone && type != ds.type) return CrdtErr::kWrongType;
  if (!d.full && ds.folded_gen > folded_gen) return CrdtErr::kStale;

  // Implicit infinite context for writers reclaimed below `folded_gen` (GMCD v2).
  auto reclaimed_in_self = [&](std::string_view site, uint64_t gen, uint64_t wid) -> bool {
    if (gen >= folded_gen) return false;
    int64_t xw = tables.FindWriter(site, gen, wid);
    return xw < 0 || !ctx.Find(static_cast<uint32_t>(xw));
  };
  auto reclaimed_in_delta = [&](std::string_view site, uint64_t gen, uint64_t wid) -> bool {
    if (!d.full || gen >= ds.folded_gen) return false;
    int64_t dw = ds.tables.FindWriter(site, gen, wid);
    return dw < 0 || !ds.ctx.Find(static_cast<uint32_t>(dw));
  };

  // 2. Base check: every dot the delta assumes known must be in this context (or reclaimed).
  for (const auto& [dw, list] : d.base.Writers()) {
    if (list.empty()) continue;
    const WriterId& wid = ds.tables.Writer(dw);
    std::string_view site = ds.tables.WriterSite(dw);
    if (reclaimed_in_self(site, wid.gen, wid.wid)) continue;
    int64_t xw = tables.FindWriter(site, wid.gen, wid.wid);
    if (xw < 0) return CrdtErr::kStale;
    const IntervalList* xl = ctx.Find(static_cast<uint32_t>(xw));
    if (!xl || !CausalContext::ListIncludes(*xl, list)) return CrdtErr::kStale;
  }

  // Validate that a referenced dot in `ds` is already covered by `ds.ctx`, `this->ctx`, or reclaimed.
  auto dot_covered_by_self_or_delta = [&](uint32_t dw, uint64_t t) -> bool {
    if (ds.ctx.Contains(dw, t)) return true;
    const WriterId& wid = ds.tables.Writer(dw);
    std::string_view site = ds.tables.WriterSite(dw);
    if (reclaimed_in_self(site, wid.gen, wid.wid)) return true;
    int64_t xw = tables.FindWriter(site, wid.gen, wid.wid);
    return xw >= 0 && ctx.Contains(static_cast<uint32_t>(xw), t);
  };

  // Tombstone remove-set validation: every dot in D_r must already be covered by the delta range
  // or by this state's context (or reclaimed). Prevents untrusted deltas from declaring arbitrary
  // unseen dots as known and silently dropping future events.
  for (const auto& [r, dr] : ds.tombstones) {
    for (const Dot& x : dr) {
      if (!dot_covered_by_self_or_delta(x.writer, x.t)) return CrdtErr::kInvalidPayload;
    }
  }

  // Counter base and FoldedCounter reset-dot validation (prevents silencing unseen dots or
  // leaving bases[w].rdot pointing to a lower-gen writer that gets reclaimed on fold).
  auto validate_delta_counter = [&](const CounterState& c) -> bool {
    if (c.folded.active && c.folded.reset_gen > 0) {
      if (c.folded.reset_gen != ds.folded_gen) return false;
      if (ds.tables.Writer(c.folded.rdot.writer).gen < ds.folded_gen + 1) return false;
      if (!dot_covered_by_self_or_delta(c.folded.rdot.writer, c.folded.rdot.t)) return false;
    }
    for (const auto& [w, b] : c.bases) {
      if (ds.tables.Writer(b.rdot.writer).gen < ds.tables.Writer(w).gen) return false;
      if (!dot_covered_by_self_or_delta(w, b.obs_t)) return false;
    }
    return true;
  };
  if (const CounterState* dc = ds.Counter()) {
    if (!validate_delta_counter(*dc)) return CrdtErr::kInvalidPayload;
  } else if (const MapState* dmap = ds.Map()) {
    for (const auto& [field, fs] : dmap->fields) {
      if (!validate_delta_counter(fs.counter)) return CrdtErr::kInvalidPayload;
    }
  }

  // Classify delta writers already reclaimed by `this` (ignored) and local writers reclaimed by `d.full` (dropped).
  std::vector<bool> dw_ignored(ds.tables.WriterCount(), false);
  for (uint32_t dw = 0; dw < ds.tables.WriterCount(); ++dw) {
    const WriterId& wid = ds.tables.Writer(dw);
    std::string_view site = ds.tables.WriterSite(dw);
    if (reclaimed_in_self(site, wid.gen, wid.wid)) {
      dw_ignored[dw] = true;
    } else if (d.full && wid.gen < ds.folded_gen && !ds.ctx.Find(dw)) {
      dw_ignored[dw] = true;
    }
  }

  std::vector<bool> xw_drop(tables.WriterCount(), false);
  size_t drop_count = 0;
  if (d.full && ds.folded_gen > 0) {
    for (uint32_t xw = 0; xw < tables.WriterCount(); ++xw) {
      const WriterId& wid = tables.Writer(xw);
      if (reclaimed_in_delta(tables.WriterSite(xw), wid.gen, wid.wid)) {
        xw_drop[xw] = true;
        ++drop_count;
      }
    }
  }

  // Site and writer limits: the merged state must stay loadable (D18), crediting dropped writers/sites.
  {
    std::vector<bool> site_survives(tables.SiteCount(), false);
    for (uint32_t xw = 0; xw < tables.WriterCount(); ++xw) {
      if (!xw_drop[xw]) site_survives[tables.Writer(xw).site] = true;
    }
    for (const auto& [s, p] : peers) {
      if (p.write_gen > 0) {
        site_survives[s] = true;
        continue;
      }
      for (const auto& [xw, list] : p.ctx.Writers()) {
        if (!list.empty() && !xw_drop[xw]) {
          site_survives[s] = true;
          break;
        }
      }
    }
    size_t surviving_sites = 0;
    for (bool b : site_survives) surviving_sites += b ? 1 : 0;

    std::set<std::string_view> added_sites;
    size_t new_writers = 0;
    auto account_site = [&](std::string_view site) {
      int64_t xs = tables.FindSite(site);
      if (xs < 0 || !site_survives[static_cast<size_t>(xs)]) added_sites.insert(site);
    };
    for (uint32_t w = 0; w < ds.tables.WriterCount(); ++w) {
      if (dw_ignored[w]) continue;
      const WriterId& wid = ds.tables.Writer(w);
      std::string_view site = ds.tables.WriterSite(w);
      account_site(site);
      if (tables.FindWriter(site, wid.gen, wid.wid) < 0) ++new_writers;
    }
    for (const auto& [s, p] : ds.peers) {
      bool any_peer = p.write_gen > 0;
      if (!any_peer) {
        for (const auto& [dw, list] : p.ctx.Writers()) {
          if (!list.empty() && !dw_ignored[dw]) {
            any_peer = true;
            break;
          }
        }
      }
      if (!any_peer) continue;
      account_site(ds.tables.SiteName(s));
    }
    size_t surviving_writers = tables.WriterCount() - drop_count;
    if (surviving_sites + added_sites.size() > kMaxSites || surviving_writers + new_writers > kMaxWriters) {
      return CrdtErr::kWriterLimit;
    }
  }

  // 3. Remap non-ignored delta writer indices into this table.
  std::vector<uint32_t> wmap(ds.tables.WriterCount(), kNoIndex);
  for (uint32_t w = 0; w < ds.tables.WriterCount(); ++w) {
    if (dw_ignored[w]) continue;
    const WriterId& wid = ds.tables.Writer(w);
    wmap[w] = tables.InternWriter(ds.tables.WriterSite(w), wid.gen, wid.wid);
  }
  auto R = [&](const Dot& x) { return Dot{wmap[x.writer], x.t}; };

  if (type == CrdtType::kNone) {
    type = ds.type;
    InitPayload(type);
  }

  bool changed = false;
  bool data_changed = false;
  uint64_t conflicts = 0;
  std::set<Dot> removed;

  // Delta store dots (local indices, excluding ignored writers), and the subset already known before this merge.
  std::vector<Dot> dstore_raw;
  ds.CollectStoreDots(&dstore_raw);
  std::vector<Dot> dstore;
  dstore.reserve(dstore_raw.size());
  for (const Dot& x : dstore_raw) {
    if (!dw_ignored[x.writer]) dstore.push_back(R(x));
  }
  std::sort(dstore.begin(), dstore.end());
  std::vector<Dot> known_before;
  for (const Dot& x : dstore) {
    if (ctx.Contains(x)) known_before.push_back(x);
  }

  // Drop local writers reclaimed by a FULL delta (store, tombstones, ctx, gc_floor, peers).
  if (drop_count > 0) {
    std::vector<Dot> local_store;
    CollectStoreDots(&local_store);
    for (const Dot& x : local_store) {
      if (x.writer < xw_drop.size() && xw_drop[x.writer]) {
        if (RemoveStoreDot(x)) {
          changed = true;
          data_changed = true;
        }
      }
    }
    for (auto it = tombstones.begin(); it != tombstones.end();) {
      if (it->first.writer < xw_drop.size() && xw_drop[it->first.writer]) {
        it = tombstones.erase(it);
        changed = true;
        continue;
      }
      DotList kept;
      kept.reserve(it->second.size());
      for (const Dot& x : it->second) {
        if (!(x.writer < xw_drop.size() && xw_drop[x.writer])) kept.push_back(x);
      }
      if (kept.empty()) {
        it = tombstones.erase(it);
        changed = true;
      } else {
        if (kept.size() != it->second.size()) {
          it->second = std::move(kept);
          changed = true;
        }
        ++it;
      }
    }
    for (uint32_t xw = 0; xw < xw_drop.size(); ++xw) {
      if (!xw_drop[xw]) continue;
      if (ctx.EraseWriter(xw)) {
        changed = true;
        data_changed = true;
      }
      if (gc_floor.EraseWriter(xw)) changed = true;
      for (auto& [s, p] : peers) {
        if (p.ctx.EraseWriter(xw)) changed = true;
      }
    }
  }

  // 4. Tombstones: remove D_r from the store, record r and D_r as known, keep r -> D_r unless collected.
  for (const auto& [r, dr] : ds.tombstones) {
    if (dw_ignored[r.writer]) {
      for (const Dot& x : dr) {
        if (dw_ignored[x.writer]) continue;
        Dot lx = R(x);
        if (RemoveStoreDot(lx)) {
          changed = true;
          data_changed = true;
        }
        if (ctx.AddDot(lx)) {
          changed = true;
          data_changed = true;
        }
        removed.insert(lx);
      }
      continue;
    }
    Dot lr = R(r);
    DotList ld;
    ld.reserve(dr.size());
    for (const Dot& x : dr) {
      if (!dw_ignored[x.writer]) ld.push_back(R(x));
    }
    std::sort(ld.begin(), ld.end());
    for (const Dot& x : ld) {
      if (RemoveStoreDot(x)) {
        changed = true;
        data_changed = true;
      }
      if (ctx.AddDot(x)) {
        changed = true;
        data_changed = true;
      }
      removed.insert(x);
    }
    if (ctx.AddDot(lr)) {
      changed = true;
      data_changed = true;
    }
    if (!ld.empty() && !gc_floor.Contains(lr)) {
      auto it = tombstones.find(lr);
      if (it == tombstones.end()) {
        tombstones.emplace(lr, std::move(ld));
        changed = true;
        data_changed = true;
      } else if (it->second != ld) {
        const uint64_t f_new = std::max(folded_gen, ds.folded_gen);
        bool real_conflict = false;
        for (const Dot& x : it->second) {
          if (!std::binary_search(ld.begin(), ld.end(), x) && tables.Writer(x.writer).gen >= f_new) {
            real_conflict = true;
            break;
          }
        }
        if (!real_conflict) {
          for (const Dot& x : ld) {
            if (!std::binary_search(it->second.begin(), it->second.end(), x) && tables.Writer(x.writer).gen >= f_new) {
              real_conflict = true;
              break;
            }
          }
        }
        if (real_conflict) ++conflicts;
        DotList u;
        std::set_union(it->second.begin(), it->second.end(), ld.begin(), ld.end(), std::back_inserter(u));
        if (u.size() != it->second.size()) {
          it->second = std::move(u);
          changed = true;
          data_changed = true;
        }
      }
    }
  }

  // 5. Dot kernel: entries whose dot is in the delta range but not in the delta store were removed.
  CausalContext drange = ds.ctx.Remapped(wmap);
  {
    std::vector<Dot> victims;
    for (const auto& [w, list] : drange.Writers()) {
      for (const Interval& iv : list) CollectStoreDotsInRange(w, iv.lo, iv.hi, &victims);
    }
    for (const Dot& v : victims) {
      if (std::binary_search(dstore.begin(), dstore.end(), v)) continue;
      if (RemoveStoreDot(v)) {
        changed = true;
        data_changed = true;
      }
    }
  }

  // 6. Insert delta entries this state has neither seen nor removed.
  auto admit = [&](const Dot& lx) {
    return !std::binary_search(known_before.begin(), known_before.end(), lx) && removed.count(lx) == 0;
  };
  if (const SetState* dset = ds.Set()) {
    SetState* xs = Set();
    for (const auto& [member, dots] : dset->members) {
      for (const Dot& x : dots) {
        if (dw_ignored[x.writer]) continue;
        Dot lx = R(x);
        auto bit = xs->by_dot.find(lx);
        if (bit != xs->by_dot.end()) {
          if (View(bit->second) != View(member)) ++conflicts;
          continue;
        }
        if (!admit(lx)) continue;
        AddSetDot(View(member), lx);
        changed = true;
        data_changed = true;
      }
    }
  } else if (const RegisterState* dreg = ds.Reg()) {
    RegisterState* xr = Reg();
    for (const auto& e : dreg->entries) {
      if (dw_ignored[e.dot.writer]) continue;
      Dot lx = R(e.dot);
      auto it = FindReg(&xr->entries, lx);
      if (it != xr->entries.end()) {
        if (it->value != e.value) ++conflicts;
        continue;
      }
      if (!admit(lx)) continue;
      InsertReg(&xr->entries, lx, View(e.value));
      changed = true;
      data_changed = true;
    }
  } else if (const MapState* dmap = ds.Map()) {
    MapState* xm = Map();
    for (const auto& [field, fs] : dmap->fields) {
      for (const auto& e : fs.regs) {
        if (dw_ignored[e.dot.writer]) continue;
        Dot lx = R(e.dot);
        auto bit = xm->by_dot.find(lx);
        if (bit != xm->by_dot.end()) {
          if (View(bit->second) != View(field)) {
            ++conflicts;
          } else {
            auto fit = xm->fields.find(View(field));
            if (fit != xm->fields.end()) {
              auto rit = FindReg(&fit->second.regs, lx);
              if (rit != fit->second.regs.end() && rit->value != e.value) ++conflicts;
            }
          }
          continue;
        }
        if (!admit(lx)) continue;
        AddMapRegEntry(View(field), lx, View(e.value));
        changed = true;
        data_changed = true;
      }
    }
  }

  // 7. Counter slots, bases, and FoldedCounter (v2 generation-aware merge).
  const uint64_t old_fg = folded_gen;
  if (const CounterState* dc = ds.Counter()) {
    if (MergeCounterV2(tables, Counter(), old_fg, *dc, ds.folded_gen, ds.tables, wmap, &conflicts)) {
      changed = true;
      data_changed = true;
    }
  } else if (const MapState* dmap = ds.Map()) {
    MapState* xm = Map();
    for (const auto& [field, fs] : dmap->fields) {
      if (fs.counter.Empty() && ds.folded_gen <= old_fg) continue;
      auto fit = xm->fields.find(View(field));
      if (fit == xm->fields.end()) {
        if (fs.counter.Empty()) continue;
        fit = xm->fields.emplace(RmString(field.data(), field.size()), FieldState()).first;
      }
      if (MergeCounterV2(tables, &fit->second.counter, old_fg, fs.counter, ds.folded_gen, ds.tables, wmap,
                         &conflicts)) {
        changed = true;
        data_changed = true;
      }
      if (fit->second.Empty()) xm->fields.erase(fit);
    }
    if (ds.folded_gen > old_fg) {
      CounterState empty_counter;
      for (auto it = xm->fields.begin(); it != xm->fields.end();) {
        if (dmap->fields.find(View(it->first)) != dmap->fields.end()) {
          ++it;
          continue;
        }
        if (!it->second.counter.Empty() &&
            MergeCounterV2(tables, &it->second.counter, old_fg, empty_counter, ds.folded_gen, ds.tables, wmap,
                           &conflicts)) {
          changed = true;
          data_changed = true;
        }
        if (it->second.Empty()) {
          it = xm->fields.erase(it);
        } else {
          ++it;
        }
      }
    }
  }

  // 8. Context union, generation watermarks; FULL deltas also carry the source's collection floor.
  if (ctx.UnionWith(drange)) {
    changed = true;
    data_changed = true;
  }
  if (ds.write_gen > write_gen) {
    write_gen = ds.write_gen;
    changed = true;
    data_changed = true;
  }
  if (ds.folded_gen > folded_gen) {
    folded_gen = ds.folded_gen;
    changed = true;
    data_changed = true;
  }
  if (d.full && !ds.gc_floor.Empty()) {
    if (gc_floor.UnionWith(ds.gc_floor.Remapped(wmap))) {
      changed = true;
      data_changed = true;
      for (auto it = tombstones.begin(); it != tombstones.end();) {
        if (gc_floor.Contains(it->first)) {
          it = tombstones.erase(it);
        } else {
          ++it;
        }
      }
    }
  }

  // 9. Peer contexts and write_gen watermarks: per-site union/max.
  for (const auto& [s, p] : ds.peers) {
    CausalContext lc = p.ctx.Remapped(wmap);
    if (drop_count > 0) {
      for (uint32_t xw = 0; xw < xw_drop.size(); ++xw) {
        if (xw_drop[xw]) lc.EraseWriter(xw);
      }
    }
    if (lc.Empty() && p.write_gen == 0) continue;
    uint32_t xs = tables.InternSite(ds.tables.SiteName(s));
    PeerEntry& dst_p = peers[xs];
    if (dst_p.ctx.UnionWith(lc)) changed = true;
    if (p.write_gen > dst_p.write_gen) {
      dst_p.write_gen = p.write_gen;
      changed = true;
    }
  }

  if (drop_count > 0) CompactTables(remap_out);
  stats->changed = changed;
  stats->data_changed = data_changed;
  stats->dot_conflicts += conflicts;
  return CrdtErr::kOk;
}

// ---------------------------------------------------------------------------
// Delta extraction (design 4.2)
// ---------------------------------------------------------------------------

CausalContext CrdtState::ToLocal(const ContextMsg& msg) const {
  CausalContext out;
  for (const auto& [w, list] : msg.ctx.Writers()) {
    const WriterId& wid = msg.tables.Writer(w);
    int64_t xw = tables.FindWriter(msg.tables.WriterSite(w), wid.gen, wid.wid);
    if (xw < 0 || list.empty()) continue;
    out.SetWriterList(static_cast<uint32_t>(xw), list);
  }
  return out;
}

CrdtErr CrdtState::ExtractDelta(const ContextMsg* cq, std::string_view origin_site, Delta* out) const {
  CausalContext cq_local;
  if (cq) cq_local = ToLocal(*cq);
  bool cq_has_reclaimed = false;
  if (cq && folded_gen > 0) {
    for (const auto& [w, list] : cq->ctx.Writers()) {
      if (list.empty()) continue;
      const WriterId& wid = cq->tables.Writer(w);
      if (wid.gen < folded_gen) {
        int64_t xw = tables.FindWriter(cq->tables.WriterSite(w), wid.gen, wid.wid);
        if (xw < 0 || !ctx.Find(static_cast<uint32_t>(xw))) {
          cq_has_reclaimed = true;
          break;
        }
      }
    }
  }
  const bool full = !cq_local.Includes(gc_floor) || (folded_gen > 0 && (!cq || cq->folded_gen < folded_gen)) ||
                    cq_has_reclaimed;
  CausalContext range = full ? ctx : ctx.Subtract(cq_local);

  CrdtState& os = out->st;
  os.type = type;
  os.write_gen = write_gen;
  os.folded_gen = folded_gen;
  os.InitPayload(type);
  out->full = full;
  out->origin = -1;

  std::vector<uint32_t> wmap(tables.WriterCount(), kNoIndex);
  auto W = [&](uint32_t w) {
    if (wmap[w] == kNoIndex) {
      const WriterId& wid = tables.Writer(w);
      wmap[w] = os.tables.InternWriter(tables.WriterSite(w), wid.gen, wid.wid);
    }
    return wmap[w];
  };
  auto D = [&](const Dot& x) { return Dot{W(x.writer), x.t}; };
  auto map_ctx = [&](const CausalContext& c) {
    CausalContext r;
    for (const auto& [w, list] : c.Writers()) {
      if (!list.empty()) r.SetWriterList(W(w), list);
    }
    return r;
  };

  if (!full && cq) {
    CausalContext used_base = ctx.Intersect(cq_local);
    out->base = map_ctx(used_base);
  }
  os.ctx = map_ctx(range);
  if (full) os.gc_floor = map_ctx(gc_floor);

  // Dot store entries, counter slots and offsets whose dot is in the range (i.e. not in C_q).
  auto for_range = [&](const auto& fn) {
    for (const auto& [w, list] : range.Writers()) {
      for (const Interval& iv : list) fn(w, iv);
    }
  };
  if (const SetState* s = Set()) {
    for_range([&](uint32_t w, const Interval& iv) {
      for (auto it = s->by_dot.lower_bound(Dot{w, iv.lo + 1}); it != s->by_dot.end(); ++it) {
        if (it->first.writer != w || it->first.t > iv.hi) break;
        os.AddSetDot(View(it->second), D(it->first));
      }
    });
  } else if (const RegisterState* r = Reg()) {
    for (const auto& e : r->entries) {
      if (range.Contains(e.dot)) os.AddRegEntry(D(e.dot), View(e.value));
    }
  } else if (const MapState* m = Map()) {
    for_range([&](uint32_t w, const Interval& iv) {
      for (auto it = m->by_dot.lower_bound(Dot{w, iv.lo + 1}); it != m->by_dot.end(); ++it) {
        if (it->first.writer != w || it->first.t > iv.hi) break;
        auto fit = m->fields.find(View(it->second));
        if (fit == m->fields.end()) continue;
        auto rit = FindRegConst(fit->second.regs, it->first);
        if (rit == fit->second.regs.end()) continue;
        os.AddMapRegEntry(View(fit->first), D(it->first), View(rit->value));
      }
    });
  }

  auto extract_counter = [&](const CounterState& src, CounterState* dst) {
    if (src.folded.active) {
      dst->folded = src.folded;
      if (dst->folded.reset_gen > 0) dst->folded.rdot = D(src.folded.rdot);
    }
    for (const auto& [w, slot] : src.slots) {
      if (range.Contains(w, slot.t)) dst->slots[W(w)] = slot;
    }
    for (const auto& [w, base] : src.bases) {
      if (range.Contains(base.rdot)) {
        CounterBase b = base;
        b.rdot = D(base.rdot);
        dst->bases[W(w)] = b;
      }
    }
  };
  if (const CounterState* c = Counter()) {
    extract_counter(*c, os.Counter());
  } else if (const MapState* m = Map()) {
    MapState* om = os.Map();
    for (const auto& [field, fs] : m->fields) {
      if (fs.counter.Empty()) continue;
      CounterState tmp;
      extract_counter(fs.counter, &tmp);
      if (tmp.Empty()) continue;
      auto fit = om->fields.find(View(field));
      if (fit == om->fields.end()) {
        fit = om->fields.emplace(RmString(field.data(), field.size()), FieldState()).first;
      }
      fit->second.counter = std::move(tmp);
    }
  }

  // Tombstones whose event is in the range.
  for_range([&](uint32_t w, const Interval& iv) {
    for (auto it = tombstones.lower_bound(Dot{w, iv.lo + 1}); it != tombstones.end(); ++it) {
      if (it->first.writer != w || it->first.t > iv.hi) break;
      DotList dr;
      dr.reserve(it->second.size());
      for (const Dot& x : it->second) dr.push_back(D(x));
      std::sort(dr.begin(), dr.end());
      os.tombstones.emplace(D(it->first), std::move(dr));
    }
  });

  // Peer contexts and write_gen watermarks plus this site's own state.
  for (const auto& [s, p] : peers) {
    if (p.Empty()) continue;
    uint32_t site = os.tables.InternSite(tables.SiteName(s));
    os.peers[site].ctx.UnionWith(map_ctx(p.ctx));
    os.peers[site].write_gen = std::max(os.peers[site].write_gen, p.write_gen);
  }
  if (!origin_site.empty()) {
    int64_t existing = os.tables.FindSite(origin_site);
    if (existing >= 0 || os.tables.SiteCount() < kMaxSites) {
      uint32_t o = existing >= 0 ? static_cast<uint32_t>(existing) : os.tables.InternSite(origin_site);
      out->origin = o;
      if (!ctx.Empty() || write_gen > 0) {
        os.peers[o].ctx.UnionWith(map_ctx(ctx));
        os.peers[o].write_gen = std::max(os.peers[o].write_gen, write_gen);
      }
    }
  }

  if (os.tables.SiteCount() > kMaxSites || os.tables.WriterCount() > kMaxWriters) return CrdtErr::kWriterLimit;
  return CrdtErr::kOk;
}

// ---------------------------------------------------------------------------
// Tombstone collection (design 5) and writer reclamation (GMCD v2)
// ---------------------------------------------------------------------------

CausalContext CrdtState::StablePoint(std::string_view self_site) const {
  std::set<uint32_t> members;
  for (const auto& [w, list] : ctx.Writers()) members.insert(tables.Writer(w).site);
  for (const auto& [s, p] : peers) {
    if (!p.Empty()) members.insert(s);
  }
  int64_t self_idx = tables.FindSite(self_site);
  CausalContext stable = ctx;
  for (uint32_t s : members) {
    if (self_idx >= 0 && s == static_cast<uint32_t>(self_idx)) continue;
    auto it = peers.find(s);
    if (it == peers.end()) return CausalContext();
    stable = stable.Intersect(it->second.ctx);
    if (stable.Empty()) return stable;
  }
  return stable;
}

bool CrdtState::HasTombstoneIn(const CausalContext& c) const {
  for (const auto& [w, list] : c.Writers()) {
    for (const Interval& iv : list) {
      auto it = tombstones.lower_bound(Dot{w, iv.lo + 1});
      if (it != tombstones.end() && it->first.writer == w && it->first.t <= iv.hi) return true;
    }
  }
  return false;
}

size_t CrdtState::ApplyFloor(const CausalContext& floor, CausalContext* effective, bool* changed) {
  CausalContext eff = floor.Intersect(ctx);
  bool grew = gc_floor.UnionWith(eff);
  size_t removed = 0;
  for (const auto& [w, list] : gc_floor.Writers()) {
    for (const Interval& iv : list) {
      auto it = tombstones.lower_bound(Dot{w, iv.lo + 1});
      while (it != tombstones.end() && it->first.writer == w && it->first.t <= iv.hi) {
        it = tombstones.erase(it);
        ++removed;
      }
    }
  }
  if (changed) *changed = grew || removed > 0;
  if (effective) *effective = std::move(eff);
  return removed;
}

size_t CrdtState::CompactTombstones(size_t max_tombstones, CausalContext* effective, bool* changed) {
  if (effective) effective->Clear();
  if (changed) *changed = false;
  if (max_tombstones == 0 || tombstones.size() <= max_tombstones) return 0;
  const size_t target = max_tombstones / 2;
  const size_t drop_count = tombstones.size() - target;

  std::vector<Dot> order;
  order.reserve(tombstones.size());
  for (const auto& [r, dr] : tombstones) order.push_back(r);
  std::nth_element(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(drop_count), order.end(),
                   [&](const Dot& a, const Dot& b) {
                     if (a.t != b.t) return a.t < b.t;
                     return tables.CanonDotLess(a, b);
                   });

  std::map<uint32_t, uint64_t> max_t;
  for (size_t i = 0; i < drop_count; ++i) {
    const Dot& d = order[i];
    auto it = max_t.find(d.writer);
    if (it == max_t.end() || d.t > it->second) max_t[d.writer] = d.t;
  }
  CausalContext floor;
  for (const auto& [w, hi] : max_t) floor.AddRange(w, 0, hi);
  return ApplyFloor(floor, effective, changed);
}

size_t CrdtState::CompactTables(std::vector<uint32_t>* remap_out) {
  std::vector<bool> wused(tables.WriterCount(), false);
  std::vector<bool> sused(tables.SiteCount(), false);
  auto use_w = [&](uint32_t w) {
    if (w < wused.size()) {
      wused[w] = true;
      sused[tables.Writer(w).site] = true;
    }
  };
  auto use_ctx = [&](const CausalContext& c) {
    for (const auto& [w, list] : c.Writers()) {
      if (!list.empty()) use_w(w);
    }
  };
  auto use_counter = [&](const CounterState& c) {
    if (c.folded.active && c.folded.reset_gen > 0) use_w(c.folded.rdot.writer);
    for (const auto& [w, s] : c.slots) use_w(w);
    for (const auto& [w, b] : c.bases) {
      use_w(w);
      use_w(b.rdot.writer);
    }
  };

  use_ctx(ctx);
  use_ctx(gc_floor);
  for (auto it = peers.begin(); it != peers.end();) {
    if (it->second.Empty()) {
      it = peers.erase(it);
    } else {
      sused[it->first] = true;
      use_ctx(it->second.ctx);
      ++it;
    }
  }
  for (const auto& [r, dr] : tombstones) {
    use_w(r.writer);
    for (const Dot& x : dr) use_w(x.writer);
  }
  std::vector<Dot> store;
  CollectStoreDots(&store);
  for (const Dot& d : store) use_w(d.writer);
  if (const CounterState* c = Counter()) use_counter(*c);
  if (const MapState* m = Map()) {
    for (const auto& [f, fs] : m->fields) use_counter(fs.counter);
  }

  std::vector<uint32_t> kept_sites;
  for (uint32_t s = 0; s < sused.size(); ++s) {
    if (sused[s]) kept_sites.push_back(s);
  }
  std::sort(kept_sites.begin(), kept_sites.end(),
            [&](uint32_t a, uint32_t b) { return tables.SiteName(a) < tables.SiteName(b); });

  std::vector<uint32_t> kept_writers;
  for (uint32_t w = 0; w < wused.size(); ++w) {
    if (wused[w]) kept_writers.push_back(w);
  }
  std::sort(kept_writers.begin(), kept_writers.end(),
            [&](uint32_t a, uint32_t b) { return tables.CompareWriters(a, b) < 0; });

  const size_t dropped = tables.WriterCount() - kept_writers.size();
  WriterTable new_tables;
  std::vector<uint32_t> smap(tables.SiteCount(), kDropWriter);
  for (uint32_t s : kept_sites) smap[s] = new_tables.InternSite(tables.SiteName(s));
  std::vector<uint32_t> wmap(tables.WriterCount(), kDropWriter);
  for (uint32_t w : kept_writers) {
    const WriterId& wid = tables.Writer(w);
    wmap[w] = new_tables.InternWriter(tables.WriterSite(w), wid.gen, wid.wid);
  }

  ctx = ctx.Remapped(wmap);
  gc_floor = gc_floor.Remapped(wmap);
  PeerMap new_peers;
  for (const auto& [s, p] : peers) {
    if (s >= smap.size() || smap[s] == kDropWriter) continue;
    PeerEntry np;
    np.ctx = p.ctx.Remapped(wmap);
    np.write_gen = p.write_gen;
    if (!np.Empty()) new_peers.emplace(smap[s], std::move(np));
  }
  peers = std::move(new_peers);

  TombstoneMap new_tombs;
  for (const auto& [r, dr] : tombstones) {
    Dot nr{wmap[r.writer], r.t};
    DotList nd;
    nd.reserve(dr.size());
    for (const Dot& x : dr) nd.push_back(Dot{wmap[x.writer], x.t});
    std::sort(nd.begin(), nd.end());
    new_tombs.emplace(nr, std::move(nd));
  }
  tombstones = std::move(new_tombs);

  if (CounterState* c = Counter()) {
    RemapCounter(c, wmap);
  } else if (SetState* s = Set()) {
    for (auto& [member, dots] : s->members) {
      for (Dot& d : dots) d.writer = wmap[d.writer];
      std::sort(dots.begin(), dots.end());
    }
    RebuildIndexes();
  } else if (RegisterState* r = Reg()) {
    for (auto& e : r->entries) e.dot.writer = wmap[e.dot.writer];
    std::sort(r->entries.begin(), r->entries.end(),
              [](const RegEntry& a, const RegEntry& b) { return a.dot < b.dot; });
  } else if (MapState* m = Map()) {
    for (auto& [field, fs] : m->fields) {
      for (auto& e : fs.regs) e.dot.writer = wmap[e.dot.writer];
      std::sort(fs.regs.begin(), fs.regs.end(), [](const RegEntry& a, const RegEntry& b) { return a.dot < b.dot; });
      RemapCounter(&fs.counter, wmap);
    }
    RebuildIndexes();
  }

  tables = std::move(new_tables);
  if (remap_out) *remap_out = std::move(wmap);
  return dropped;
}

bool CrdtState::HasOtherPeer(std::string_view self_site) const {
  int64_t self_idx = tables.FindSite(self_site);
  for (const auto& [s, p] : peers) {
    if (p.Empty()) continue;
    if (self_idx < 0 || s != static_cast<uint32_t>(self_idx)) return true;
  }
  return false;
}

bool CrdtState::GenerationStable(std::string_view self_site, uint64_t min_peer_gen, uint64_t stable_max_gen) const {
  if (write_gen < min_peer_gen) return false;
  std::set<uint32_t> members;
  for (const auto& [w, list] : ctx.Writers()) members.insert(tables.Writer(w).site);
  for (const auto& [s, p] : peers) {
    if (!p.Empty()) members.insert(s);
  }
  int64_t self_idx = tables.FindSite(self_site);
  CausalContext stable = ctx;
  for (uint32_t s : members) {
    if (self_idx >= 0 && s == static_cast<uint32_t>(self_idx)) continue;
    auto it = peers.find(s);
    if (it == peers.end() || it->second.write_gen < min_peer_gen) return false;
    stable = stable.Intersect(it->second.ctx);
  }
  for (const auto& [w, list] : ctx.Writers()) {
    if (list.empty()) continue;
    if (tables.Writer(w).gen > stable_max_gen) continue;
    const IntervalList* sl = stable.Find(w);
    if (!sl || !CausalContext::ListIncludes(*sl, list)) return false;
  }
  return true;
}

uint64_t CrdtState::MinMemberWriteGen(std::string_view self_site) const {
  std::set<uint32_t> members;
  for (const auto& [w, list] : ctx.Writers()) members.insert(tables.Writer(w).site);
  for (const auto& [s, p] : peers) {
    if (!p.Empty()) members.insert(s);
  }
  int64_t self_idx = tables.FindSite(self_site);
  uint64_t min_wg = write_gen;
  for (uint32_t s : members) {
    if (self_idx >= 0 && s == static_cast<uint32_t>(self_idx)) continue;
    auto it = peers.find(s);
    if (it == peers.end()) return 0;
    if (it->second.write_gen < min_wg) min_wg = it->second.write_gen;
  }
  return min_wg;
}

size_t CrdtState::WritersInGen(uint64_t g) const {
  size_t n = 0;
  for (const auto& [w, list] : ctx.Writers()) {
    if (!list.empty() && tables.Writer(w).gen == g) ++n;
  }
  return n;
}

size_t CrdtState::ReclaimableWritersBelow(uint64_t g) const {
  if (g == 0) return 0;
  std::vector<bool> keep(tables.WriterCount(), false);
  std::vector<Dot> store;
  CollectStoreDots(&store);
  for (const Dot& d : store) keep[d.writer] = true;
  for (const auto& [r, dr] : tombstones) {
    keep[r.writer] = true;
    for (const Dot& x : dr) keep[x.writer] = true;
  }
  auto mark_counter = [&](const CounterState& c) {
    if (c.folded.active && c.folded.reset_gen > 0) keep[c.folded.rdot.writer] = true;
    for (const auto& [w, s] : c.slots) keep[w] = true;
    for (const auto& [w, b] : c.bases) {
      keep[w] = true;
      keep[b.rdot.writer] = true;
    }
  };
  if (const CounterState* c = Counter()) mark_counter(*c);
  if (const MapState* m = Map()) {
    for (const auto& [f, fs] : m->fields) mark_counter(fs.counter);
  }
  size_t n = 0;
  for (const auto& [w, list] : ctx.Writers()) {
    if (!list.empty() && tables.Writer(w).gen < g && !keep[w]) ++n;
  }
  return n;
}

bool CrdtState::ApplyAdvance(uint64_t new_write_gen) {
  if (new_write_gen > kMaxGeneration || new_write_gen <= write_gen) return false;
  write_gen = new_write_gen;
  return true;
}

size_t CrdtState::ApplyFold(uint64_t target_folded_gen, bool* changed, std::vector<uint32_t>* remap_out) {
  if (changed) *changed = false;
  if (target_folded_gen <= folded_gen) return 0;
  if (target_folded_gen >= kMaxGeneration || write_gen < target_folded_gen + 1) return 0;

  const uint64_t old_fg = folded_gen;
  if (CounterState* c = Counter()) {
    FoldCounterToGen(tables, old_fg, target_folded_gen, c);
  } else if (MapState* m = Map()) {
    for (auto& [field, fs] : m->fields) FoldCounterToGen(tables, old_fg, target_folded_gen, &fs.counter);
    EraseEmptyFields();
  }

  std::vector<bool> keep(tables.WriterCount(), false);
  std::vector<Dot> store;
  CollectStoreDots(&store);
  for (const Dot& d : store) keep[d.writer] = true;
  for (const auto& [r, dr] : tombstones) {
    keep[r.writer] = true;
    for (const Dot& x : dr) keep[x.writer] = true;
  }
  auto mark_counter = [&](const CounterState& c) {
    if (c.folded.active && c.folded.reset_gen > 0) keep[c.folded.rdot.writer] = true;
    for (const auto& [w, s] : c.slots) keep[w] = true;
    for (const auto& [w, b] : c.bases) {
      keep[w] = true;
      keep[b.rdot.writer] = true;
    }
  };
  if (const CounterState* c = Counter()) mark_counter(*c);
  if (const MapState* m = Map()) {
    for (const auto& [f, fs] : m->fields) mark_counter(fs.counter);
  }

  size_t reclaimed = 0;
  for (uint32_t w = 0; w < tables.WriterCount(); ++w) {
    if (tables.Writer(w).gen >= target_folded_gen || keep[w]) continue;
    if (ctx.EraseWriter(w)) ++reclaimed;
    gc_floor.EraseWriter(w);
    for (auto& [s, p] : peers) p.ctx.EraseWriter(w);
  }
  folded_gen = target_folded_gen;

  CompactTables(remap_out);
  if (changed) *changed = true;
  return reclaimed;
}

// ---------------------------------------------------------------------------
// Reads and statistics
// ---------------------------------------------------------------------------

Int128 CrdtState::CounterValue() const {
  const CounterState* c = Counter();
  return c ? c->Value() : 0;
}

bool CrdtState::LwwValue(std::string_view* out) const {
  const RegisterState* r = Reg();
  if (!r || r->entries.empty()) return false;
  const RegEntry* best = LwwWinner(tables, r->entries);
  *out = View(best->value);
  return true;
}

void CrdtState::MvValues(std::vector<std::string_view>* out) const {
  const RegisterState* r = Reg();
  if (!r) return;
  std::vector<const RegEntry*> v;
  v.reserve(r->entries.size());
  for (const auto& e : r->entries) v.push_back(&e);
  std::sort(v.begin(), v.end(), [&](const RegEntry* a, const RegEntry* b) { return tables.CanonDotLess(a->dot, b->dot); });
  for (const RegEntry* e : v) out->push_back(View(e->value));
}

bool CrdtState::MapFieldVisible(const FieldState& f) const { return !f.regs.empty() || f.counter.LiveEvents() > 0; }

bool CrdtState::MapFieldValue(std::string_view field, std::string* out) const {
  const MapState* m = Map();
  if (!m) return false;
  auto it = m->fields.find(field);
  if (it == m->fields.end() || !MapFieldVisible(it->second)) return false;
  if (!it->second.regs.empty()) {
    const RegEntry* best = LwwWinner(tables, it->second.regs);
    out->assign(best->value.data(), best->value.size());
  } else {
    *out = Int128ToString(it->second.counter.Value());
  }
  return true;
}

void CrdtState::MapVisible(std::vector<std::pair<std::string_view, std::string>>* out) const {
  const MapState* m = Map();
  if (!m) return;
  for (const auto& [field, fs] : m->fields) {
    if (!MapFieldVisible(fs)) continue;
    std::string v;
    if (!fs.regs.empty()) {
      const RegEntry* best = LwwWinner(tables, fs.regs);
      v.assign(best->value.data(), best->value.size());
    } else {
      v = Int128ToString(fs.counter.Value());
    }
    out->emplace_back(View(field), std::move(v));
  }
}

size_t CrdtState::MapVisibleCount() const {
  const MapState* m = Map();
  if (!m) return 0;
  size_t n = 0;
  for (const auto& [field, fs] : m->fields) {
    if (MapFieldVisible(fs)) ++n;
  }
  return n;
}

size_t CrdtState::SetCard() const {
  const SetState* s = Set();
  return s ? s->members.size() : 0;
}

size_t CrdtState::ValuesCount() const {
  if (const SetState* s = Set()) return s->members.size();
  if (const RegisterState* r = Reg()) return r->entries.size();
  if (Map()) return MapVisibleCount();
  if (const CounterState* c = Counter()) return c->slots.size() + (c->folded.Live() ? 1 : 0);
  return 0;
}

size_t CrdtState::EntriesCount() const {
  if (const SetState* s = Set()) return s->by_dot.size();
  if (const RegisterState* r = Reg()) return r->entries.size();
  if (const MapState* m = Map()) return m->by_dot.size();
  return 0;
}

uint64_t CrdtState::MaxTimestamp() const {
  uint64_t mx = 0;
  for (const auto& [w, list] : ctx.Writers()) {
    if (!list.empty() && list.back().hi > mx) mx = list.back().hi;
  }
  for (const auto& [r, dr] : tombstones) {
    if (r.t > mx) mx = r.t;
    for (const Dot& x : dr) {
      if (x.t > mx) mx = x.t;
    }
  }
  return mx;
}

size_t CrdtState::MemoryUsage() const {
  size_t n = sizeof(*this) + (tables.MemoryUsage() - sizeof(tables)) + (ctx.MemoryUsage() - sizeof(ctx)) +
             (gc_floor.MemoryUsage() - sizeof(gc_floor)) + peers.HeapBytes() + tombstones.HeapBytes();
  for (const auto& [s, p] : peers) n += p.ctx.MemoryUsage() - sizeof(p.ctx);
  for (const auto& [r, dr] : tombstones) n += dr.HeapBytes();
  auto counter_mem = [](const CounterState& c) { return c.slots.HeapBytes() + c.bases.HeapBytes(); };
  auto regs_mem = [](const RmVector<RegEntry>& regs) {
    size_t m = regs.HeapBytes();
    for (const auto& e : regs) m += StringMem(e.value);
    return m;
  };
  if (const CounterState* c = Counter()) {
    n += counter_mem(*c);
  } else if (const SetState* s = Set()) {
    n += s->members.HeapBytes() + s->by_dot.HeapBytes();
    for (const auto& [member, dots] : s->members) {
      n += StringMem(member) + dots.HeapBytes();
    }
    for (const auto& [d, m] : s->by_dot) {
      (void)d;
      n += StringMem(m);
    }
  } else if (const RegisterState* r = Reg()) {
    n += regs_mem(r->entries);
  } else if (const MapState* m = Map()) {
    n += m->fields.HeapBytes() + m->by_dot.HeapBytes();
    for (const auto& [field, fs] : m->fields) {
      n += StringMem(field) + regs_mem(fs.regs) + counter_mem(fs.counter);
    }
    for (const auto& [d, f] : m->by_dot) {
      (void)d;
      n += StringMem(f);
    }
  }
  return n;
}

void CrdtState::Defrag(DefragAllocFn fn, void* ctx_ptr) noexcept {
  if (!fn) return;
  tables.Defrag(fn, ctx_ptr);
  ctx.Defrag(fn, ctx_ptr);
  gc_floor.Defrag(fn, ctx_ptr);
  peers.Defrag(fn, ctx_ptr);
  tombstones.Defrag(fn, ctx_ptr);
  if (CounterState* c = Counter()) {
    c->Defrag(fn, ctx_ptr);
  } else if (SetState* s = Set()) {
    s->Defrag(fn, ctx_ptr);
  } else if (RegisterState* r = Reg()) {
    r->Defrag(fn, ctx_ptr);
  } else if (MapState* m = Map()) {
    m->Defrag(fn, ctx_ptr);
  }
}

bool CrdtState::CheckInvariants(std::string* why) const {
  auto fail = [&](const char* msg) {
    if (why) *why = msg;
    return false;
  };
  if (write_gen > kMaxGeneration || folded_gen > kMaxGeneration) {
    return fail("v2: generation exceeds kMaxGeneration");
  }
  if (folded_gen > 0 && (folded_gen >= kMaxGeneration || write_gen < folded_gen + 1)) {
    return fail("v2: write_gen must be >= folded_gen + 1");
  }
  std::vector<Dot> store;
  CollectStoreDots(&store);
  std::vector<Dot> sorted = store;
  std::sort(sorted.begin(), sorted.end());
  if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end()) return fail("duplicate store dot");
  for (const Dot& d : store) {
    if (!ctx.Contains(d)) return fail("I1: store dot outside context");
  }
  auto check_counter = [&](const CounterState& c) {
    if (c.folded.active) {
      if (folded_gen == 0) return false;
      if (c.folded.reset_gen > 0) {
        if (c.folded.reset_gen != folded_gen) return false;
        if (c.folded.value != 0) return false;
        if (!ctx.Contains(c.folded.rdot)) return false;
        if (tables.Writer(c.folded.rdot.writer).gen < folded_gen + 1) return false;
      }
    }
    for (const auto& [w, s] : c.slots) {
      if (tables.Writer(w).gen < folded_gen) return false;
      if (!ctx.Contains(w, s.t)) return false;
    }
    for (const auto& [w, b] : c.bases) {
      if (tables.Writer(w).gen < folded_gen) return false;
      if (tables.Writer(b.rdot.writer).gen < tables.Writer(w).gen) return false;
      if (!ctx.Contains(b.rdot)) return false;
      if (!ctx.Contains(w, b.obs_t)) return false;
    }
    return true;
  };
  if (const CounterState* c = Counter()) {
    if (!check_counter(*c)) return fail("I1: counter dot outside context");
  }
  if (const SetState* s = Set()) {
    size_t total = 0;
    for (const auto& [member, dots] : s->members) {
      if (dots.empty()) return fail("empty member");
      total += dots.size();
      for (const Dot& d : dots) {
        auto it = s->by_dot.find(d);
        if (it == s->by_dot.end() || View(it->second) != View(member)) return fail("set index mismatch");
      }
    }
    if (total != s->by_dot.size()) return fail("set index size mismatch");
  }
  if (const MapState* m = Map()) {
    size_t total = 0;
    for (const auto& [field, fs] : m->fields) {
      if (fs.Empty()) return fail("empty field");
      if (!check_counter(fs.counter)) return fail("I1: map counter dot outside context");
      total += fs.regs.size();
      for (const auto& e : fs.regs) {
        auto it = m->by_dot.find(e.dot);
        if (it == m->by_dot.end() || View(it->second) != View(field)) return fail("map index mismatch");
      }
    }
    if (total != m->by_dot.size()) return fail("map index size mismatch");
  }
  for (const auto& [r, dr] : tombstones) {
    if (!ctx.Contains(r)) return fail("tombstone event outside context");
    if (gc_floor.Contains(r)) return fail("tombstone below gc floor");
    for (const Dot& x : dr) {
      if (!ctx.Contains(x)) return fail("I2: removed dot outside context");
      if (std::binary_search(sorted.begin(), sorted.end(), x)) return fail("I2: removed dot still stored");
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// Local events
// ---------------------------------------------------------------------------

namespace {

// Builds the event delta of one local command: resolves (or creates) the writer, allocates
// timestamps, declares (m_w, t_last] and applies the delta through Merge.
class EventBuilder {
 public:
  EventBuilder(CrdtObject* obj, const LocalEnv& env, Delta* d) : obj_(obj), env_(env), d_(d) {}

  CrdtErr Begin() {
    const uint64_t eff_wg = std::min(std::max(obj_->write_gen, env_.min_write_gen), kMaxGeneration);
    d_->st.type = obj_->type;
    d_->st.write_gen = eff_wg;
    d_->st.folded_gen = obj_->folded_gen;
    d_->st.InitPayload(obj_->type);
    const OwnWriter& own = obj_->own;
    bool own_ok = own.valid && own.epoch == env_.epoch && own.writer < obj_->tables.WriterCount() &&
                  obj_->tables.WriterSite(own.writer) == env_.site &&
                  obj_->tables.Writer(own.writer).gen >= eff_wg && obj_->ctx.MaxKnown(own.writer) > 0;
    if (own_ok) {
      obj_w_ = own.writer;
      m_w_ = obj_->ctx.MaxKnown(obj_w_);
      dw_ = W(obj_w_);
      env_.clock->AtLeast(m_w_);
      return CrdtErr::kOk;
    }
    bool site_known = obj_->tables.FindSite(env_.site) >= 0;
    if ((!site_known && obj_->tables.SiteCount() >= kMaxSites) || obj_->tables.WriterCount() >= kMaxWriters) {
      return CrdtErr::kWriterLimit;
    }
    uint64_t wid = 0;
    bool found = false;
    new_gen_ = eff_wg;
    for (int i = 0; i < 1024; ++i) {
      wid = env_.random_wid();
      if (obj_->tables.FindWriter(env_.site, new_gen_, wid) < 0) {
        found = true;
        break;
      }
    }
    if (!found) return CrdtErr::kWriterLimit;
    new_writer_ = true;
    new_wid_ = wid;
    dw_ = d_->st.tables.InternWriter(env_.site, new_gen_, wid);
    return CrdtErr::kOk;
  }

  bool NewWriter() const { return new_writer_; }
  uint32_t ObjWriter() const { return obj_w_; }
  uint32_t DeltaWriter() const { return dw_; }
  uint64_t FoldedGen() const { return obj_->folded_gen; }

  uint32_t W(uint32_t ow) {
    auto it = wmap_.find(ow);
    if (it != wmap_.end()) return it->second;
    const WriterId& wid = obj_->tables.Writer(ow);
    uint32_t dw = d_->st.tables.InternWriter(obj_->tables.WriterSite(ow), wid.gen, wid.wid);
    wmap_.emplace(ow, dw);
    return dw;
  }
  Dot Map(const Dot& x) { return Dot{W(x.writer), x.t}; }

  DotList MapSorted(const std::vector<Dot>& in) {
    DotList out;
    out.reserve(in.size());
    for (const Dot& x : in) out.push_back(Map(x));
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
  }

  CrdtErr Next(Dot* out) {
    uint64_t t = 0;
    if (!env_.clock->Next(env_.now_ms, &t)) return CrdtErr::kClockExhausted;
    if (events_ == 0) first_t_ = t;
    last_t_ = t;
    ++events_;
    *out = Dot{dw_, t};
    return CrdtErr::kOk;
  }

  CrdtErr Commit(LocalResult* res) {
    uint64_t lo = new_writer_ ? first_t_ - 1 : m_w_;
    d_->st.ctx.AddRange(dw_, lo, last_t_);
    MergeStats ms;
    CrdtErr e = obj_->Merge(*d_, &ms);
    if (e != CrdtErr::kOk) return e;
    if (new_writer_) {
      int64_t w = obj_->tables.FindWriter(env_.site, new_gen_, new_wid_);
      obj_->own = OwnWriter{true, static_cast<uint32_t>(w), env_.epoch};
    }
    res->has_event = true;
    res->new_writer = new_writer_;
    res->events = events_;
    res->merge = ms;
    return CrdtErr::kOk;
  }

 private:
  CrdtObject* obj_;
  const LocalEnv& env_;
  Delta* d_;
  std::map<uint32_t, uint32_t> wmap_;  // object writer -> delta writer (only writers the event touches)
  uint32_t dw_ = 0;
  uint32_t obj_w_ = 0;
  bool new_writer_ = false;
  uint64_t new_gen_ = 0;
  uint64_t new_wid_ = 0;
  uint64_t m_w_ = 0;
  uint64_t first_t_ = 0;
  uint64_t last_t_ = 0;
  uint32_t events_ = 0;
};

std::vector<std::string_view> Unique(const std::vector<std::string_view>& in) {
  std::vector<std::string_view> v = in;
  std::sort(v.begin(), v.end());
  v.erase(std::unique(v.begin(), v.end()), v.end());
  return v;
}

// Live slots (and live FoldedCounter) of a counter as reset offsets with reset dot `r` (delta indices).
void ResetLiveSlots(EventBuilder* eb, const CounterState& src, const Dot& r, CounterState* dst) {
  if (src.folded.Live()) {
    dst->folded = FoldedCounter{true, 0, eb->FoldedGen(), r};
  }
  for (const auto& [w, s] : src.slots) {
    if (!src.SlotLive(w, s)) continue;
    CounterBase b;
    b.bp = s.p;
    b.bn = s.n;
    b.bk = s.k;
    b.obs_t = s.t;
    b.rdot = r;
    dst->bases[eb->W(w)] = b;
  }
}

bool HasLiveSlot(const CounterState& c) {
  if (c.folded.Live()) return true;
  for (const auto& [w, s] : c.slots) {
    if (c.SlotLive(w, s)) return true;
  }
  return false;
}

}  // namespace

void CrdtObject::CloneInto(CrdtObject* out) const {
  out->CopyFrom(*this);
  out->binding = binding;
  out->own = OwnWriter();
}

CrdtErr CrdtObject::MergeExternal(const Delta& d, uint64_t current_epoch, MergeStats* stats) {
  if (own.valid && own.epoch == current_epoch && own.writer < tables.WriterCount()) {
    const WriterId& wid = tables.Writer(own.writer);
    int64_t dw = d.st.tables.FindWriter(tables.WriterSite(own.writer), wid.gen, wid.wid);
    if (dw >= 0) {
      const IntervalList* dlist = d.st.ctx.Find(static_cast<uint32_t>(dw));
      if (dlist && !dlist->empty()) {
        const IntervalList* xlist = ctx.Find(own.writer);
        if (!xlist || !CausalContext::ListIncludes(*xlist, *dlist)) return CrdtErr::kInvalidPayload;
      }
    }
  }
  std::vector<uint32_t> remap;
  CrdtErr err = Merge(d, stats, &remap);
  if (err == CrdtErr::kOk && !remap.empty() && own.valid) {
    if (own.writer < remap.size() && remap[own.writer] != kDropWriter) {
      own.writer = remap[own.writer];
    } else {
      own.valid = false;
    }
  }
  return err;
}

size_t CrdtObject::FoldGeneration(uint64_t target_folded_gen, bool* changed) {
  std::vector<uint32_t> remap;
  size_t reclaimed = ApplyFold(target_folded_gen, changed, &remap);
  if (!remap.empty() && own.valid) {
    if (own.writer < remap.size() && remap[own.writer] != kDropWriter) {
      own.writer = remap[own.writer];
    } else {
      own.valid = false;
    }
  }
  return reclaimed;
}

CrdtErr CrdtObject::CounterIncr(const LocalEnv& env, uint64_t pos, uint64_t neg, Delta* delta, LocalResult* res) {
  if (type != CrdtType::kCounter) return CrdtErr::kWrongType;
  EventBuilder eb(this, env, delta);
  CrdtErr e = eb.Begin();
  if (e != CrdtErr::kOk) return e;
  CounterSlot cur;
  if (!eb.NewWriter()) {
    auto it = Counter()->slots.find(eb.ObjWriter());
    if (it != Counter()->slots.end()) cur = it->second;
  }
  if (cur.p > UINT64_MAX - pos || cur.n > UINT64_MAX - neg || cur.k == UINT64_MAX) return CrdtErr::kCounterOverflow;
  Dot t;
  if ((e = eb.Next(&t)) != CrdtErr::kOk) return e;
  delta->st.Counter()->slots[eb.DeltaWriter()] = CounterSlot{cur.p + pos, cur.n + neg, cur.k + 1, t.t};
  if ((e = eb.Commit(res)) != CrdtErr::kOk) return e;
  res->value = CounterValue();
  return CrdtErr::kOk;
}

CrdtErr CrdtObject::SetAdd(const LocalEnv& env, const std::vector<std::string_view>& members, Delta* delta,
                           LocalResult* res) {
  if (type != CrdtType::kSet) return CrdtErr::kWrongType;
  for (auto m : members) {
    if (m.size() > kMaxMemberLen) return CrdtErr::kMemberTooLong;
  }
  std::vector<std::string_view> uniq = Unique(members);
  if (uniq.empty()) {
    if (res) res->count = 0;
    return CrdtErr::kOk;
  }
  EventBuilder eb(this, env, delta);
  CrdtErr e = eb.Begin();
  if (e != CrdtErr::kOk) return e;
  int64_t added = 0;
  const SetState* ss = Set();
  for (auto m : uniq) {
    Dot t;
    if ((e = eb.Next(&t)) != CrdtErr::kOk) return e;
    auto it = ss->members.find(m);
    if (it == ss->members.end()) {
      ++added;
    } else {
      std::vector<Dot> live(it->second.begin(), it->second.end());
      delta->st.tombstones.emplace(t, eb.MapSorted(live));
    }
    delta->st.AddSetDot(m, t);
  }
  if ((e = eb.Commit(res)) != CrdtErr::kOk) return e;
  res->count = added;
  return CrdtErr::kOk;
}

CrdtErr CrdtObject::SetRem(const LocalEnv& env, const std::vector<std::string_view>& members, Delta* delta,
                           LocalResult* res) {
  if (type != CrdtType::kSet) return CrdtErr::kWrongType;
  for (auto m : members) {
    if (m.size() > kMaxMemberLen) return CrdtErr::kMemberTooLong;
  }
  std::vector<std::string_view> uniq = Unique(members);
  std::vector<Dot> live;
  int64_t removed = 0;
  for (auto m : uniq) {
    auto it = Set()->members.find(m);
    if (it == Set()->members.end()) continue;
    ++removed;
    live.insert(live.end(), it->second.begin(), it->second.end());
  }
  res->count = 0;
  if (removed == 0) return CrdtErr::kOk;
  EventBuilder eb(this, env, delta);
  CrdtErr e = eb.Begin();
  if (e != CrdtErr::kOk) return e;
  Dot r;
  if ((e = eb.Next(&r)) != CrdtErr::kOk) return e;
  delta->st.tombstones.emplace(r, eb.MapSorted(live));
  if ((e = eb.Commit(res)) != CrdtErr::kOk) return e;
  res->count = removed;
  return CrdtErr::kOk;
}

CrdtErr CrdtObject::RegSet(const LocalEnv& env, std::string_view value, Delta* delta, LocalResult* res) {
  if (type != CrdtType::kLww && type != CrdtType::kMvReg) return CrdtErr::kWrongType;
  if (value.size() > kMaxValueLen) return CrdtErr::kValueTooLong;
  EventBuilder eb(this, env, delta);
  CrdtErr e = eb.Begin();
  if (e != CrdtErr::kOk) return e;
  Dot t;
  if ((e = eb.Next(&t)) != CrdtErr::kOk) return e;
  std::vector<Dot> live;
  for (const auto& en : Reg()->entries) live.push_back(en.dot);
  if (!live.empty()) delta->st.tombstones.emplace(t, eb.MapSorted(live));
  delta->st.AddRegEntry(t, value);
  if ((e = eb.Commit(res)) != CrdtErr::kOk) return e;
  res->count = 1;
  return CrdtErr::kOk;
}

CrdtErr CrdtObject::MapSet(const LocalEnv& env, const std::vector<std::pair<std::string_view, std::string_view>>& fv,
                           Delta* delta, LocalResult* res) {
  if (type != CrdtType::kMap) return CrdtErr::kWrongType;
  std::map<std::string_view, std::string_view> last;
  for (const auto& [f, v] : fv) {
    if (f.size() > kMaxMemberLen) return CrdtErr::kMemberTooLong;
    if (v.size() > kMaxValueLen) return CrdtErr::kValueTooLong;
    last[f] = v;
  }
  if (last.empty()) {
    if (res) res->count = 0;
    return CrdtErr::kOk;
  }
  const MapState* m = Map();
  if (env.required_folded_gen > folded_gen) {
    for (const auto& [f, v] : last) {
      auto fit = m->fields.find(f);
      if (fit == m->fields.end()) continue;
      if (fit->second.counter.folded.Live()) return CrdtErr::kStale;
      for (const auto& [w, s] : fit->second.counter.slots) {
        if (tables.Writer(w).gen < env.required_folded_gen && fit->second.counter.SlotLive(w, s)) {
          return CrdtErr::kStale;
        }
      }
    }
  }
  EventBuilder eb(this, env, delta);
  CrdtErr e = eb.Begin();
  if (e != CrdtErr::kOk) return e;
  int64_t added = 0;
  for (const auto& [f, v] : last) {
    Dot t;
    if ((e = eb.Next(&t)) != CrdtErr::kOk) return e;
    auto fit = m->fields.find(f);
    bool visible_before = fit != m->fields.end() && MapFieldVisible(fit->second);
    delta->st.AddMapRegEntry(f, t, v);
    if (fit != m->fields.end()) {
      std::vector<Dot> live;
      for (const auto& en : fit->second.regs) live.push_back(en.dot);
      if (!live.empty()) delta->st.tombstones.emplace(t, eb.MapSorted(live));
      auto dfit = delta->st.Map()->fields.find(f);
      ResetLiveSlots(&eb, fit->second.counter, t, &dfit->second.counter);
    }
    if (!visible_before) ++added;
  }
  if ((e = eb.Commit(res)) != CrdtErr::kOk) return e;
  res->count = added;
  return CrdtErr::kOk;
}

CrdtErr CrdtObject::MapDel(const LocalEnv& env, const std::vector<std::string_view>& fields, Delta* delta,
                           LocalResult* res) {
  if (type != CrdtType::kMap) return CrdtErr::kWrongType;
  for (auto f : fields) {
    if (f.size() > kMaxMemberLen) return CrdtErr::kMemberTooLong;
  }
  std::vector<std::string_view> uniq = Unique(fields);
  const MapState* m = Map();
  if (env.required_folded_gen > folded_gen) {
    for (auto f : uniq) {
      auto fit = m->fields.find(f);
      if (fit == m->fields.end()) continue;
      if (fit->second.counter.folded.Live()) return CrdtErr::kStale;
      for (const auto& [w, s] : fit->second.counter.slots) {
        if (tables.Writer(w).gen < env.required_folded_gen && fit->second.counter.SlotLive(w, s)) {
          return CrdtErr::kStale;
        }
      }
    }
  }
  std::vector<Dot> live;
  std::vector<const RmString*> touched;
  int64_t removed = 0;
  for (auto f : uniq) {
    auto fit = m->fields.find(f);
    if (fit == m->fields.end()) continue;
    bool any = !fit->second.regs.empty() || HasLiveSlot(fit->second.counter);
    if (!any) continue;
    if (MapFieldVisible(fit->second)) ++removed;
    for (const auto& en : fit->second.regs) live.push_back(en.dot);
    touched.push_back(&fit->first);
  }
  res->count = 0;
  if (touched.empty()) return CrdtErr::kOk;
  EventBuilder eb(this, env, delta);
  CrdtErr e = eb.Begin();
  if (e != CrdtErr::kOk) return e;
  Dot r;
  if ((e = eb.Next(&r)) != CrdtErr::kOk) return e;
  if (!live.empty()) delta->st.tombstones.emplace(r, eb.MapSorted(live));
  MapState* dm = delta->st.Map();
  for (const RmString* f : touched) {
    const FieldState& fs = m->fields.find(View(*f))->second;
    CounterState tmp;
    ResetLiveSlots(&eb, fs.counter, r, &tmp);
    if (tmp.Empty()) continue;
    auto dfit = dm->fields.emplace(RmString(f->data(), f->size()), FieldState()).first;
    dfit->second.counter = std::move(tmp);
  }
  if ((e = eb.Commit(res)) != CrdtErr::kOk) return e;
  res->count = removed;
  return CrdtErr::kOk;
}

CrdtErr CrdtObject::MapIncr(const LocalEnv& env, std::string_view field, uint64_t pos, uint64_t neg, Delta* delta,
                            LocalResult* res) {
  if (type != CrdtType::kMap) return CrdtErr::kWrongType;
  if (field.size() > kMaxMemberLen) return CrdtErr::kMemberTooLong;
  const MapState* m = Map();
  auto fit = m->fields.find(field);
  if (fit != m->fields.end() && !fit->second.regs.empty()) return CrdtErr::kNotCounter;
  EventBuilder eb(this, env, delta);
  CrdtErr e = eb.Begin();
  if (e != CrdtErr::kOk) return e;
  CounterSlot cur;
  if (!eb.NewWriter() && fit != m->fields.end()) {
    auto it = fit->second.counter.slots.find(eb.ObjWriter());
    if (it != fit->second.counter.slots.end()) cur = it->second;
  }
  if (cur.p > UINT64_MAX - pos || cur.n > UINT64_MAX - neg || cur.k == UINT64_MAX) return CrdtErr::kCounterOverflow;
  Dot t;
  if ((e = eb.Next(&t)) != CrdtErr::kOk) return e;
  MapState* dm = delta->st.Map();
  auto dfit = dm->fields.emplace(RmString(field.data(), field.size()), FieldState()).first;
  dfit->second.counter.slots[eb.DeltaWriter()] = CounterSlot{cur.p + pos, cur.n + neg, cur.k + 1, t.t};
  if ((e = eb.Commit(res)) != CrdtErr::kOk) return e;
  auto nit = Map()->fields.find(field);
  res->value = nit == Map()->fields.end() ? 0 : nit->second.counter.Value();
  return CrdtErr::kOk;
}

CrdtErr CrdtObject::Clear(const LocalEnv& env, Delta* delta, LocalResult* res) {
  auto has_unrecovered_prefold = [&](const CounterState& c) {
    if (env.required_folded_gen <= folded_gen) return false;
    if (c.folded.Live()) return true;
    for (const auto& [w, s] : c.slots) {
      if (tables.Writer(w).gen < env.required_folded_gen && c.SlotLive(w, s)) return true;
    }
    return false;
  };
  std::vector<Dot> live;
  bool counter_reset = false;
  int64_t count = 0;
  switch (type) {
    case CrdtType::kSet:
      for (const auto& [d, m] : Set()->by_dot) live.push_back(d);
      count = static_cast<int64_t>(Set()->members.size());
      break;
    case CrdtType::kLww:
    case CrdtType::kMvReg:
      for (const auto& en : Reg()->entries) live.push_back(en.dot);
      count = static_cast<int64_t>(Reg()->entries.size());
      break;
    case CrdtType::kMap:
      for (const auto& [f, fs] : Map()->fields) {
        if (has_unrecovered_prefold(fs.counter)) return CrdtErr::kStale;
      }
      for (const auto& [d, f] : Map()->by_dot) live.push_back(d);
      for (const auto& [f, fs] : Map()->fields) {
        if (HasLiveSlot(fs.counter)) counter_reset = true;
      }
      count = static_cast<int64_t>(MapVisibleCount());
      break;
    case CrdtType::kCounter:
      if (has_unrecovered_prefold(*Counter())) return CrdtErr::kStale;
      counter_reset = HasLiveSlot(*Counter());
      count = counter_reset ? 1 : 0;
      break;
    case CrdtType::kNone:
      return CrdtErr::kWrongType;
  }
  res->count = 0;
  if (live.empty() && !counter_reset) return CrdtErr::kOk;
  EventBuilder eb(this, env, delta);
  CrdtErr e = eb.Begin();
  if (e != CrdtErr::kOk) return e;
  Dot r;
  if ((e = eb.Next(&r)) != CrdtErr::kOk) return e;
  if (!live.empty()) delta->st.tombstones.emplace(r, eb.MapSorted(live));
  if (type == CrdtType::kCounter) {
    ResetLiveSlots(&eb, *Counter(), r, delta->st.Counter());
  } else if (type == CrdtType::kMap) {
    MapState* dm = delta->st.Map();
    for (const auto& [f, fs] : Map()->fields) {
      CounterState tmp;
      ResetLiveSlots(&eb, fs.counter, r, &tmp);
      if (tmp.Empty()) continue;
      auto dfit = dm->fields.emplace(RmString(f.data(), f.size()), FieldState()).first;
      dfit->second.counter = std::move(tmp);
    }
  }
  if ((e = eb.Commit(res)) != CrdtErr::kOk) return e;
  res->count = count;
  return CrdtErr::kOk;
}

std::string Int128ToString(Int128 v) {
  if (v == 0) return "0";
  bool neg = v < 0;
  // Work with the magnitude as unsigned to handle the minimum value.
  UInt128 mag = neg ? static_cast<UInt128>(-(v + 1)) + 1 : static_cast<UInt128>(v);
  char buf[48];
  int pos = 47;
  buf[pos] = '\0';
  while (mag > 0) {
    buf[--pos] = static_cast<char>('0' + static_cast<int>(mag % 10));
    mag /= 10;
  }
  if (neg) buf[--pos] = '-';
  return std::string(buf + pos);
}

}  // namespace gemini_crdt
