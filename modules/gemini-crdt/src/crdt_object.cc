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

// Merges counter slots and bases of `src` (indices remapped through `wmap`) into `dst`.
bool MergeCounter(const WriterTable& tables, CounterState* dst, const CounterState& src,
                  const std::vector<uint32_t>& wmap, uint64_t* conflicts) {
  bool changed = false;
  for (const auto& [sw, slot] : src.slots) {
    uint32_t xw = wmap[sw];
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
    uint32_t xw = wmap[sw];
    CounterBase lb = base;
    lb.rdot = Dot{wmap[base.rdot.writer], base.rdot.t};
    auto it = dst->bases.find(xw);
    if (it == dst->bases.end()) {
      dst->bases.emplace(xw, lb);
      changed = true;
      continue;
    }
    const CounterBase& cur = it->second;
    if (lb.obs_t > cur.obs_t || (lb.obs_t == cur.obs_t && tables.CanonDotLess(cur.rdot, lb.rdot))) {
      it->second = lb;
      changed = true;
    } else if (lb.obs_t == cur.obs_t && lb.rdot == cur.rdot && !(lb == cur)) {
      ++*conflicts;
    }
  }
  return changed;
}

size_t StringMem(const RmString& s) { return s.capacity() + 1; }

constexpr size_t kMapNodeOverhead = 48;

}  // namespace

// ---------------------------------------------------------------------------
// WriterTable
// ---------------------------------------------------------------------------

int64_t WriterTable::FindSite(std::string_view name) const {
  auto it = site_index_.find(name);
  if (it == site_index_.end()) return -1;
  return it->second;
}

int64_t WriterTable::FindWriter(std::string_view site, uint64_t wid) const {
  int64_t s = FindSite(site);
  if (s < 0) return -1;
  auto it = writer_index_.find(std::make_pair(static_cast<uint32_t>(s), wid));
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

uint32_t WriterTable::InternWriter(std::string_view site, uint64_t wid) {
  uint32_t s = InternSite(site);
  auto key = std::make_pair(s, wid);
  auto it = writer_index_.find(key);
  if (it != writer_index_.end()) return it->second;
  uint32_t idx = static_cast<uint32_t>(writers_.size());
  writers_.push_back(WriterId{s, wid});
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
  size_t n = sizeof(*this);
  for (const auto& s : sites_) n += sizeof(RmString) + StringMem(s) * 2 + kMapNodeOverhead;
  n += writers_.capacity() * sizeof(WriterId);
  n += writer_index_.size() * (kMapNodeOverhead + 16);
  return n;
}

// ---------------------------------------------------------------------------
// CounterState
// ---------------------------------------------------------------------------

bool CounterState::SlotLive(uint32_t writer, const CounterSlot& s) const {
  auto it = bases.find(writer);
  return it == bases.end() || it->second.obs_t < s.t;
}

Int128 CounterState::Value() const {
  Int128 sum = 0;
  for (const auto& [w, s] : slots) {
    auto it = bases.find(w);
    if (it == bases.end()) {
      sum += static_cast<Int128>(s.p) - static_cast<Int128>(s.n);
      continue;
    }
    const CounterBase& b = it->second;
    if (b.obs_t >= s.t) continue;
    sum += (static_cast<Int128>(s.p) - static_cast<Int128>(b.bp)) - (static_cast<Int128>(s.n) - static_cast<Int128>(b.bn));
  }
  return sum;
}

uint64_t CounterState::LiveEvents() const {
  uint64_t total = 0;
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
  tables = o.tables;
  ctx = o.ctx;
  gc_floor = o.gc_floor;
  peers = o.peers;
  tombstones = o.tombstones;
  payload = o.payload;
  RebuildIndexes();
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
    auto mit = s->members.find(View(*bit->second));
    s->by_dot.erase(bit);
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
    auto fit = m->fields.find(View(*bit->second));
    m->by_dot.erase(bit);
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
    it = s->members.emplace(RmString(member.data(), member.size()), RmVector<Dot>()).first;
  }
  InsertSortedDot(&it->second, d);
  s->by_dot[d] = &it->first;
}

void CrdtState::AddRegEntry(const Dot& d, std::string_view value) { InsertReg(&Reg()->entries, d, value); }

void CrdtState::AddMapRegEntry(std::string_view field, const Dot& d, std::string_view value) {
  MapState* m = Map();
  auto it = m->fields.find(field);
  if (it == m->fields.end()) {
    it = m->fields.emplace(RmString(field.data(), field.size()), FieldState()).first;
  }
  InsertReg(&it->second.regs, d, value);
  m->by_dot[d] = &it->first;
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
  auto scan = [&](const RmMap<Dot, const RmString*>& idx) {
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
      for (const Dot& d : dots) s->by_dot[d] = &member;
    }
  } else if (MapState* m = Map()) {
    m->by_dot.clear();
    for (const auto& [field, fs] : m->fields) {
      for (const auto& e : fs.regs) m->by_dot[e.dot] = &field;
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

CrdtErr CrdtState::Merge(const Delta& d, MergeStats* stats) {
  const CrdtState& ds = d.st;
  if (!IsValidCrdtType(static_cast<uint8_t>(ds.type))) return CrdtErr::kInvalidPayload;
  // 1. Type check.
  if (type != CrdtType::kNone && type != ds.type) return CrdtErr::kWrongType;

  // 2. Base check: every dot the delta assumes known must be in this context.
  for (const auto& [dw, list] : d.base.Writers()) {
    if (list.empty()) continue;
    int64_t xw = tables.FindWriter(ds.tables.WriterSite(dw), ds.tables.Writer(dw).wid);
    if (xw < 0) return CrdtErr::kStale;
    const IntervalList* xl = ctx.Find(static_cast<uint32_t>(xw));
    if (!xl || !CausalContext::ListIncludes(*xl, list)) return CrdtErr::kStale;
  }

  // Tombstone remove-set validation: every dot in D_r must already be covered by the delta range
  // or by this state's context. Prevents untrusted deltas from declaring arbitrary unseen dots as
  // known and silently dropping future events.
  for (const auto& [r, dr] : ds.tombstones) {
    for (const Dot& x : dr) {
      if (ds.ctx.Contains(x)) continue;
      int64_t xw = tables.FindWriter(ds.tables.WriterSite(x.writer), ds.tables.Writer(x.writer).wid);
      if (xw < 0 || !ctx.Contains(static_cast<uint32_t>(xw), x.t)) return CrdtErr::kInvalidPayload;
    }
  }

  // Site and writer limits: the merged state must stay loadable (D18).
  {
    std::set<std::string_view> new_sites;
    size_t new_writers = 0;
    for (uint32_t w = 0; w < ds.tables.WriterCount(); ++w) {
      std::string_view site = ds.tables.WriterSite(w);
      if (tables.FindSite(site) < 0) new_sites.insert(site);
      if (tables.FindWriter(site, ds.tables.Writer(w).wid) < 0) ++new_writers;
    }
    for (const auto& [s, c] : ds.peers) {
      std::string_view site = ds.tables.SiteName(s);
      if (tables.FindSite(site) < 0) new_sites.insert(site);
    }
    if (tables.SiteCount() + new_sites.size() > kMaxSites || tables.WriterCount() + new_writers > kMaxWriters) {
      return CrdtErr::kWriterLimit;
    }
  }

  // 3. Remap delta writer indices into this table.
  std::vector<uint32_t> wmap(ds.tables.WriterCount());
  for (uint32_t w = 0; w < ds.tables.WriterCount(); ++w) {
    wmap[w] = tables.InternWriter(ds.tables.WriterSite(w), ds.tables.Writer(w).wid);
  }
  auto R = [&](const Dot& x) { return Dot{wmap[x.writer], x.t}; };

  if (type == CrdtType::kNone) {
    type = ds.type;
    InitPayload(type);
  }

  bool changed = false;
  uint64_t conflicts = 0;
  std::set<Dot> removed;

  // Delta store dots (local indices), and the subset already known before this merge. Only these
  // dots are ever tested against the pre-merge context, so the context itself is not copied.
  std::vector<Dot> dstore_raw;
  ds.CollectStoreDots(&dstore_raw);
  std::vector<Dot> dstore;
  dstore.reserve(dstore_raw.size());
  for (const Dot& x : dstore_raw) dstore.push_back(R(x));
  std::sort(dstore.begin(), dstore.end());
  std::vector<Dot> known_before;
  for (const Dot& x : dstore) {
    if (ctx.Contains(x)) known_before.push_back(x);
  }

  // 4. Tombstones: remove D_r from the store, record r and D_r as known, keep r -> D_r unless collected.
  for (const auto& [r, dr] : ds.tombstones) {
    Dot lr = R(r);
    RmVector<Dot> ld;
    ld.reserve(dr.size());
    for (const Dot& x : dr) ld.push_back(R(x));
    std::sort(ld.begin(), ld.end());
    for (const Dot& x : ld) {
      if (RemoveStoreDot(x)) changed = true;
      if (ctx.AddDot(x)) changed = true;
      removed.insert(x);
    }
    if (ctx.AddDot(lr)) changed = true;
    if (!gc_floor.Contains(lr)) {
      auto it = tombstones.find(lr);
      if (it == tombstones.end()) {
        tombstones.emplace(lr, std::move(ld));
        changed = true;
      } else if (it->second != ld) {
        ++conflicts;
        RmVector<Dot> u;
        std::set_union(it->second.begin(), it->second.end(), ld.begin(), ld.end(), std::back_inserter(u));
        if (u.size() != it->second.size()) {
          it->second = std::move(u);
          changed = true;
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
      if (RemoveStoreDot(v)) changed = true;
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
        Dot lx = R(x);
        auto bit = xs->by_dot.find(lx);
        if (bit != xs->by_dot.end()) {
          if (View(*bit->second) != View(member)) ++conflicts;
          continue;
        }
        if (!admit(lx)) continue;
        AddSetDot(View(member), lx);
        changed = true;
      }
    }
  } else if (const RegisterState* dreg = ds.Reg()) {
    RegisterState* xr = Reg();
    for (const auto& e : dreg->entries) {
      Dot lx = R(e.dot);
      auto it = FindReg(&xr->entries, lx);
      if (it != xr->entries.end()) {
        if (it->value != e.value) ++conflicts;
        continue;
      }
      if (!admit(lx)) continue;
      InsertReg(&xr->entries, lx, View(e.value));
      changed = true;
    }
  } else if (const MapState* dmap = ds.Map()) {
    MapState* xm = Map();
    for (const auto& [field, fs] : dmap->fields) {
      for (const auto& e : fs.regs) {
        Dot lx = R(e.dot);
        auto bit = xm->by_dot.find(lx);
        if (bit != xm->by_dot.end()) {
          if (View(*bit->second) != View(field)) {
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
      }
    }
  }

  // 7. Counter slots and reset offsets: per writer, the later one wins.
  if (const CounterState* dc = ds.Counter()) {
    if (MergeCounter(tables, Counter(), *dc, wmap, &conflicts)) changed = true;
  } else if (const MapState* dmap = ds.Map()) {
    MapState* xm = Map();
    for (const auto& [field, fs] : dmap->fields) {
      if (fs.counter.Empty()) continue;
      auto fit = xm->fields.find(View(field));
      if (fit == xm->fields.end()) {
        fit = xm->fields.emplace(RmString(field.data(), field.size()), FieldState()).first;
      }
      if (MergeCounter(tables, &fit->second.counter, fs.counter, wmap, &conflicts)) changed = true;
    }
  }

  // 8. Context union; FULL deltas also carry the source's collection floor.
  if (ctx.UnionWith(drange)) changed = true;
  if (d.full && !ds.gc_floor.Empty()) {
    if (gc_floor.UnionWith(ds.gc_floor.Remapped(wmap))) {
      changed = true;
      for (auto it = tombstones.begin(); it != tombstones.end();) {
        if (gc_floor.Contains(it->first)) {
          it = tombstones.erase(it);
        } else {
          ++it;
        }
      }
    }
  }

  // 9. Peer contexts: per-site union.
  for (const auto& [s, c] : ds.peers) {
    CausalContext lc = c.Remapped(wmap);
    if (lc.Empty()) continue;
    uint32_t xs = tables.InternSite(ds.tables.SiteName(s));
    if (peers[xs].UnionWith(lc)) changed = true;
  }

  EraseEmptyFields();
  stats->changed = changed;
  stats->dot_conflicts += conflicts;
  return CrdtErr::kOk;
}

// ---------------------------------------------------------------------------
// Delta extraction (design 4.2)
// ---------------------------------------------------------------------------

CausalContext CrdtState::ToLocal(const ContextMsg& msg) const {
  CausalContext out;
  for (const auto& [w, list] : msg.ctx.Writers()) {
    int64_t xw = tables.FindWriter(msg.tables.WriterSite(w), msg.tables.Writer(w).wid);
    if (xw < 0 || list.empty()) continue;
    out.SetWriterList(static_cast<uint32_t>(xw), list);
  }
  return out;
}

CrdtErr CrdtState::ExtractDelta(const ContextMsg* cq, std::string_view origin_site, Delta* out) const {
  CausalContext cq_local;
  if (cq) cq_local = ToLocal(*cq);
  const bool full = !cq_local.Includes(gc_floor);
  CausalContext range = full ? ctx : ctx.Subtract(cq_local);

  CrdtState& os = out->st;
  os.type = type;
  os.InitPayload(type);
  out->full = full;
  out->origin = -1;

  std::vector<uint32_t> wmap(tables.WriterCount(), kNoIndex);
  auto W = [&](uint32_t w) {
    if (wmap[w] == kNoIndex) wmap[w] = os.tables.InternWriter(tables.WriterSite(w), tables.Writer(w).wid);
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
    for (const auto& [w, list] : cq->ctx.Writers()) {
      if (list.empty()) continue;
      uint32_t ow = os.tables.InternWriter(cq->tables.WriterSite(w), cq->tables.Writer(w).wid);
      out->base.SetWriterList(ow, list);
    }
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
        os.AddSetDot(View(*it->second), D(it->first));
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
        auto fit = m->fields.find(View(*it->second));
        if (fit == m->fields.end()) continue;
        auto rit = FindRegConst(fit->second.regs, it->first);
        if (rit == fit->second.regs.end()) continue;
        os.AddMapRegEntry(View(fit->first), D(it->first), View(rit->value));
      }
    });
  }

  auto extract_counter = [&](const CounterState& src, CounterState* dst) {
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
      RmVector<Dot> dr;
      dr.reserve(it->second.size());
      for (const Dot& x : it->second) dr.push_back(D(x));
      std::sort(dr.begin(), dr.end());
      os.tombstones.emplace(D(it->first), std::move(dr));
    }
  });

  // Peer contexts plus this site's own context.
  for (const auto& [s, c] : peers) {
    if (c.Empty()) continue;
    uint32_t site = os.tables.InternSite(tables.SiteName(s));
    os.peers[site].UnionWith(map_ctx(c));
  }
  if (!origin_site.empty()) {
    int64_t existing = os.tables.FindSite(origin_site);
    if (existing >= 0 || os.tables.SiteCount() < kMaxSites) {
      uint32_t o = existing >= 0 ? static_cast<uint32_t>(existing) : os.tables.InternSite(origin_site);
      out->origin = o;
      if (!ctx.Empty()) os.peers[o].UnionWith(map_ctx(ctx));
    }
  }

  if (os.tables.SiteCount() > kMaxSites || os.tables.WriterCount() > kMaxWriters) return CrdtErr::kWriterLimit;
  return CrdtErr::kOk;
}

// ---------------------------------------------------------------------------
// Tombstone collection (design 5)
// ---------------------------------------------------------------------------

CausalContext CrdtState::StablePoint(std::string_view self_site) const {
  std::set<uint32_t> members;
  for (const auto& [w, list] : ctx.Writers()) members.insert(tables.Writer(w).site);
  for (const auto& [s, c] : peers) members.insert(s);
  int64_t self_idx = tables.FindSite(self_site);
  CausalContext stable = ctx;
  for (uint32_t s : members) {
    if (self_idx >= 0 && s == static_cast<uint32_t>(self_idx)) continue;
    auto it = peers.find(s);
    if (it == peers.end()) return CausalContext();
    stable = stable.Intersect(it->second);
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
  if (const CounterState* c = Counter()) return c->slots.size();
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
  size_t n = sizeof(*this) + tables.MemoryUsage() + ctx.MemoryUsage() + gc_floor.MemoryUsage();
  for (const auto& [s, c] : peers) n += kMapNodeOverhead + c.MemoryUsage();
  for (const auto& [r, dr] : tombstones) n += kMapNodeOverhead + sizeof(RmVector<Dot>) + dr.capacity() * sizeof(Dot);
  auto counter_mem = [](const CounterState& c) {
    return c.slots.size() * (kMapNodeOverhead + sizeof(CounterSlot)) +
           c.bases.size() * (kMapNodeOverhead + sizeof(CounterBase));
  };
  auto regs_mem = [](const RmVector<RegEntry>& regs) {
    size_t m = regs.capacity() * sizeof(RegEntry);
    for (const auto& e : regs) m += StringMem(e.value);
    return m;
  };
  if (const CounterState* c = Counter()) {
    n += counter_mem(*c);
  } else if (const SetState* s = Set()) {
    for (const auto& [member, dots] : s->members) {
      n += kMapNodeOverhead + sizeof(RmString) + StringMem(member) + sizeof(RmVector<Dot>) +
           dots.capacity() * sizeof(Dot);
    }
    n += s->by_dot.size() * (kMapNodeOverhead + sizeof(Dot) + sizeof(void*));
  } else if (const RegisterState* r = Reg()) {
    n += regs_mem(r->entries);
  } else if (const MapState* m = Map()) {
    for (const auto& [field, fs] : m->fields) {
      n += kMapNodeOverhead + sizeof(RmString) + StringMem(field) + sizeof(FieldState) + regs_mem(fs.regs) +
           counter_mem(fs.counter);
    }
    n += m->by_dot.size() * (kMapNodeOverhead + sizeof(Dot) + sizeof(void*));
  }
  return n;
}

bool CrdtState::CheckInvariants(std::string* why) const {
  auto fail = [&](const char* msg) {
    if (why) *why = msg;
    return false;
  };
  std::vector<Dot> store;
  CollectStoreDots(&store);
  std::vector<Dot> sorted = store;
  std::sort(sorted.begin(), sorted.end());
  if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end()) return fail("duplicate store dot");
  for (const Dot& d : store) {
    if (!ctx.Contains(d)) return fail("I1: store dot outside context");
  }
  auto check_counter = [&](const CounterState& c) {
    for (const auto& [w, s] : c.slots) {
      if (!ctx.Contains(w, s.t)) return false;
    }
    for (const auto& [w, b] : c.bases) {
      if (!ctx.Contains(b.rdot)) return false;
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
        if (it == s->by_dot.end() || View(*it->second) != View(member)) return fail("set index mismatch");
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
        if (it == m->by_dot.end() || View(*it->second) != View(field)) return fail("map index mismatch");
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
    d_->st.type = obj_->type;
    d_->st.InitPayload(obj_->type);
    const OwnWriter& own = obj_->own;
    bool own_ok = own.valid && own.epoch == env_.epoch && own.writer < obj_->tables.WriterCount() &&
                  obj_->tables.WriterSite(own.writer) == env_.site && obj_->ctx.MaxKnown(own.writer) > 0;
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
    for (int i = 0; i < 1024; ++i) {
      wid = env_.random_wid();
      if (obj_->tables.FindWriter(env_.site, wid) < 0) {
        found = true;
        break;
      }
    }
    if (!found) return CrdtErr::kWriterLimit;
    new_writer_ = true;
    new_wid_ = wid;
    dw_ = d_->st.tables.InternWriter(env_.site, wid);
    return CrdtErr::kOk;
  }

  bool NewWriter() const { return new_writer_; }
  uint32_t ObjWriter() const { return obj_w_; }
  uint32_t DeltaWriter() const { return dw_; }

  uint32_t W(uint32_t ow) {
    auto it = wmap_.find(ow);
    if (it != wmap_.end()) return it->second;
    uint32_t dw = d_->st.tables.InternWriter(obj_->tables.WriterSite(ow), obj_->tables.Writer(ow).wid);
    wmap_.emplace(ow, dw);
    return dw;
  }
  Dot Map(const Dot& x) { return Dot{W(x.writer), x.t}; }

  RmVector<Dot> MapSorted(const std::vector<Dot>& in) {
    RmVector<Dot> out;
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
      int64_t w = obj_->tables.FindWriter(env_.site, new_wid_);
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

// Live slots of a counter as reset offsets with reset dot `r` (writer indices in the delta).
void ResetLiveSlots(EventBuilder* eb, const CounterState& src, const Dot& r, CounterState* dst) {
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
    int64_t dw = d.st.tables.FindWriter(tables.WriterSite(own.writer), tables.Writer(own.writer).wid);
    if (dw >= 0) {
      const IntervalList* dlist = d.st.ctx.Find(static_cast<uint32_t>(dw));
      if (dlist && !dlist->empty()) {
        const IntervalList* xlist = ctx.Find(own.writer);
        if (!xlist || !CausalContext::ListIncludes(*xlist, *dlist)) return CrdtErr::kInvalidPayload;
      }
    }
  }
  return Merge(d, stats);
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
  EventBuilder eb(this, env, delta);
  CrdtErr e = eb.Begin();
  if (e != CrdtErr::kOk) return e;
  int64_t added = 0;
  const MapState* m = Map();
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
      for (const auto& [d, f] : Map()->by_dot) live.push_back(d);
      for (const auto& [f, fs] : Map()->fields) {
        if (HasLiveSlot(fs.counter)) counter_reset = true;
      }
      count = static_cast<int64_t>(MapVisibleCount());
      break;
    case CrdtType::kCounter:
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
