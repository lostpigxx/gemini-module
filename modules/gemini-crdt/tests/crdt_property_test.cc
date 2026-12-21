// Property-based tests (design 13.2): a site -> shard -> object-instance simulator with replicas,
// restarts that lose the unsynced tail, failover to lagging replicas, local deletes, key moves,
// slot migration, partitions, message loss/duplication/reordering and clock skew. Every step is
// checked against an independent event-level model:
//   P1-P4  semilattice laws and monotonicity of the state join
//   P5/P6  delta equivalence for any requester context, stale bases rejected without change
//   P7     codec round trip
//   P8     invariants and true claims: a node's context covers exactly the events it holds
//   P9     reads equal the value computed from the events and their causal pasts
//   P10    convergence after partitions heal; tombstones collected once stable
//
// CRDT_PROPERTY_SEED and CRDT_PROPERTY_ITERS override the seed and the iteration count.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <sstream>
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

// ---------------------------------------------------------------------------
// Event model
// ---------------------------------------------------------------------------

enum class EvKind { kIncr, kSetAdd, kSetRem, kRegSet, kMapSet, kMapDel, kMapIncr, kClear };

struct Ev {
  std::string site;
  uint64_t gen = 0;
  uint64_t wid = 0;
  uint64_t t = 0;
  EvKind kind = EvKind::kIncr;
  std::vector<std::string> keys;  // member / field(s)
  std::string value;
  int64_t delta = 0;
  std::vector<int> superseded_by;
};

using Known = std::set<int>;

bool Supersedes(const Ev& e, const Ev& x) {
  auto has = [&](const std::string& k) { return std::find(e.keys.begin(), e.keys.end(), k) != e.keys.end(); };
  switch (e.kind) {
    case EvKind::kClear:
      return x.kind != EvKind::kClear && x.kind != EvKind::kSetRem && x.kind != EvKind::kMapDel;
    case EvKind::kSetAdd:
    case EvKind::kSetRem:
      return x.kind == EvKind::kSetAdd && has(x.keys[0]);
    case EvKind::kRegSet:
      return x.kind == EvKind::kRegSet;
    case EvKind::kMapSet:
    case EvKind::kMapDel:
      return (x.kind == EvKind::kMapSet || x.kind == EvKind::kMapIncr) && has(x.keys[0]);
    default:
      return false;
  }
}

struct Reads {
  Int128 counter = 0;
  std::vector<std::string> set;
  std::string lww = "(nil)";
  std::vector<std::string> mv;
  std::vector<std::pair<std::string, std::string>> map;

  bool operator==(const Reads& o) const {
    return counter == o.counter && set == o.set && lww == o.lww && mv == o.mv && map == o.map;
  }
  std::string Str() const {
    std::ostringstream os;
    os << "counter=" << Int128ToString(counter) << " set=[";
    for (auto& s : set) os << s << ",";
    os << "] lww=" << lww << " mv=[";
    for (auto& s : mv) os << s << ",";
    os << "] map={";
    for (auto& [f, v] : map) os << f << ":" << v << ",";
    os << "}";
    return os.str();
  }
};

struct Model {
  std::vector<Ev> evs;
  std::map<std::tuple<std::string, uint64_t, uint64_t>, uint64_t> last_t;  // (site, gen, wid) -> last timestamp

  bool Live(const Known& k, int x) const {
    for (int s : evs[x].superseded_by) {
      if (k.count(s)) return false;
    }
    return true;
  }

  Reads Expect(const Known& k, CrdtType type) const {
    Reads r;
    auto lww_less = [&](int a, int b) {
      const Ev& x = evs[a];
      const Ev& y = evs[b];
      if (x.t != y.t) return x.t < y.t;
      if (x.site != y.site) return x.site < y.site;
      if (x.gen != y.gen) return x.gen < y.gen;
      return x.wid < y.wid;
    };
    auto canon_less = [&](int a, int b) {
      const Ev& x = evs[a];
      const Ev& y = evs[b];
      if (x.site != y.site) return x.site < y.site;
      if (x.gen != y.gen) return x.gen < y.gen;
      if (x.wid != y.wid) return x.wid < y.wid;
      return x.t < y.t;
    };
    switch (type) {
      case CrdtType::kCounter:
        for (int x : k) {
          if (evs[x].kind == EvKind::kIncr && Live(k, x)) r.counter += evs[x].delta;
        }
        break;
      case CrdtType::kSet: {
        std::set<std::string> m;
        for (int x : k) {
          if (evs[x].kind == EvKind::kSetAdd && Live(k, x)) m.insert(evs[x].keys[0]);
        }
        r.set.assign(m.begin(), m.end());
        break;
      }
      case CrdtType::kLww:
      case CrdtType::kMvReg: {
        std::vector<int> live;
        for (int x : k) {
          if (evs[x].kind == EvKind::kRegSet && Live(k, x)) live.push_back(x);
        }
        if (!live.empty()) r.lww = evs[*std::max_element(live.begin(), live.end(), lww_less)].value;
        std::sort(live.begin(), live.end(), canon_less);
        for (int x : live) r.mv.push_back(evs[x].value);
        if (type == CrdtType::kLww) r.mv.clear();
        if (type == CrdtType::kMvReg) r.lww = "(nil)";
        break;
      }
      case CrdtType::kMap: {
        std::map<std::string, std::vector<int>> regs;
        std::map<std::string, std::pair<Int128, int>> cnt;
        for (int x : k) {
          const Ev& e = evs[x];
          if (!Live(k, x)) continue;
          if (e.kind == EvKind::kMapSet) regs[e.keys[0]].push_back(x);
          if (e.kind == EvKind::kMapIncr) {
            cnt[e.keys[0]].first += e.delta;
            cnt[e.keys[0]].second += 1;
          }
        }
        std::set<std::string> fields;
        for (auto& [f, v] : regs) fields.insert(f);
        for (auto& [f, v] : cnt) fields.insert(f);
        for (const auto& f : fields) {
          auto it = regs.find(f);
          if (it != regs.end() && !it->second.empty()) {
            int best = *std::max_element(it->second.begin(), it->second.end(), lww_less);
            r.map.emplace_back(f, evs[best].value);
          } else {
            r.map.emplace_back(f, Int128ToString(cnt[f].first));
          }
        }
        break;
      }
      default:
        break;
    }
    return r;
  }
};

Reads Actual(const CrdtObject* o, CrdtType type) {
  Reads r;
  if (!o) return r;
  switch (type) {
    case CrdtType::kCounter:
      r.counter = o->CounterValue();
      break;
    case CrdtType::kSet:
      r.set = Members(*o);
      break;
    case CrdtType::kLww:
      r.lww = Lww(*o);
      break;
    case CrdtType::kMvReg:
      r.mv = MvVals(*o);
      break;
    case CrdtType::kMap:
      r.map = MapAll(*o);
      break;
    default:
      break;
  }
  return r;
}

// ---------------------------------------------------------------------------
// Simulator
// ---------------------------------------------------------------------------

struct SimNode {
  std::string site;
  uint64_t epoch = 1;
  int64_t offset_ms = 0;
  uint64_t remembered_wg = 0;
  HybridClock clock;
  std::unique_ptr<CrdtObject> obj;
  Known known;
};

enum class CmdKind { kMerge, kGcFloor, kDel, kRestore, kCompactAdvance, kCompactFold };

struct Cmd {
  CmdKind kind;
  std::string bytes;
  uint64_t gen = 0;
  Known known_after;
};

struct Shard {
  SimNode primary;
  SimNode replica;
  std::deque<Cmd> pending;
  std::vector<std::pair<std::string, Known>> history;  // persisted states; "" = key absent
};

struct Site {
  std::string name;
  std::vector<Shard> shards;
  int owner = 0;
  int group = 0;
  std::map<int, ContextMsg> cache;  // per source site: this site's context from the last merge reply
};

struct InFlight {
  int src;
  int dst;
  std::string bytes;
  Known known;
};

class Sim {
 public:
  Sim(uint64_t seed, CrdtType type, int nsites, int nshards, bool auto_gc, int64_t drift_ms)
      : rng_(seed), type_(type), auto_gc_(auto_gc), drift_ms_(drift_ms) {
    for (int i = 0; i < nsites; ++i) {
      Site s;
      s.name = "dc" + std::to_string(i + 1);
      s.shards.resize(nshards);
      for (auto& sh : s.shards) {
        sh.primary.site = sh.replica.site = s.name;
        sh.primary.offset_ms = RandOffset();
        sh.replica.offset_ms = RandOffset();
        sh.history.emplace_back("", Known());
      }
      sites_.push_back(std::move(s));
    }
  }

  // ---- logging and failure reporting ----
  std::vector<std::string> log;
  bool failed = false;
  std::string failure;

  void Fail(const std::string& why) {
    if (failed) return;
    failed = true;
    failure = why;
  }
  void Log(const std::string& s) { log.push_back(s); }

  uint64_t conflicts = 0;
  uint64_t stale_rejections = 0;
  uint64_t full_deltas = 0;
  uint64_t gc_collected = 0;
  uint64_t writers_reclaimed = 0;
  uint64_t folds = 0;

  // ---- helpers ----
  uint64_t R(uint64_t n) { return n ? rng_() % n : 0; }
  bool P(int pct) { return static_cast<int>(R(100)) < pct; }
  int64_t RandOffset() {
    if (P(20)) return P(50) ? drift_ms_ / 2 : -drift_ms_ / 2;
    return static_cast<int64_t>(R(static_cast<uint64_t>(drift_ms_ + 1))) - drift_ms_ / 2;
  }
  uint64_t Now(const SimNode& n) const { return static_cast<uint64_t>(static_cast<int64_t>(now_) + n.offset_ms); }

  SimNode& Owner(int s) { return sites_[s].shards[sites_[s].owner].primary; }
  Shard& OwnerShard(int s) { return sites_[s].shards[sites_[s].owner]; }

  LocalEnv EnvOf(SimNode& n) {
    LocalEnv e;
    e.site = n.site;
    e.epoch = n.epoch;
    e.now_ms = Now(n);
    e.clock = &n.clock;
    e.min_write_gen = n.remembered_wg;
    e.random_wid = [this]() { return rng_(); };
    return e;
  }

  void Persist(Shard& sh) {
    std::string bytes = sh.primary.obj ? StateBytes(*sh.primary.obj) : std::string();
    sh.history.emplace_back(std::move(bytes), sh.primary.known);
    if (sh.history.size() > 6) sh.history.erase(sh.history.begin());
  }

  void Replicate(Shard& sh, CmdKind kind, std::string bytes, uint64_t gen = 0) {
    sh.pending.push_back(Cmd{kind, std::move(bytes), gen, sh.primary.known});
  }

  // Applies one replicated command on the replica (merge from the replication link).
  void ApplyOnReplica(Shard& sh) {
    Cmd c = std::move(sh.pending.front());
    sh.pending.pop_front();
    SimNode& r = sh.replica;
    switch (c.kind) {
      case CmdKind::kMerge: {
        Delta d;
        if (DecodeDelta(c.bytes, &d) != CrdtErr::kOk) return Fail("replica: undecodable merge");
        bool created = !r.obj;
        if (created) r.obj = std::make_unique<CrdtObject>(CrdtType::kNone);
        MergeStats st;
        CrdtErr e = r.obj->Merge(d, &st);
        if (e != CrdtErr::kOk) return Fail("replica: merge rejected " + std::to_string(int(e)));
        conflicts += st.dot_conflicts;
        (void)r.clock.Observe(d.st.MaxTimestamp(), Now(r), static_cast<uint64_t>(drift_ms_));
        if (created && (!st.changed || (r.obj->ctx.Empty() && r.obj->folded_gen == 0 && r.obj->write_gen == 0))) {
          r.obj.reset();
        } else if (r.obj && r.obj->write_gen > r.remembered_wg) {
          r.remembered_wg = r.obj->write_gen;
        }
        break;
      }
      case CmdKind::kGcFloor: {
        ContextMsg m;
        if (DecodeContext(c.bytes, &m) != CrdtErr::kOk) return Fail("replica: undecodable floor");
        if (r.obj) {
          CausalContext eff;
          bool ch = false;
          r.obj->ApplyFloor(r.obj->ToLocal(m), &eff, &ch);
        }
        break;
      }
      case CmdKind::kDel:
        if (r.obj && r.obj->write_gen > r.remembered_wg) r.remembered_wg = r.obj->write_gen;
        r.obj.reset();
        break;
      case CmdKind::kRestore:
        r.obj = std::make_unique<CrdtObject>();
        if (DecodeState(c.bytes, r.obj.get()) != CrdtErr::kOk) return Fail("replica: undecodable restore");
        if (r.obj->write_gen > r.remembered_wg) r.remembered_wg = r.obj->write_gen;
        break;
      case CmdKind::kCompactAdvance:
        if (r.obj) {
          r.obj->ApplyAdvance(c.gen);
          if (r.obj->write_gen > r.remembered_wg) r.remembered_wg = r.obj->write_gen;
        }
        break;
      case CmdKind::kCompactFold:
        if (r.obj) {
          bool ch = false;
          r.obj->FoldGeneration(c.gen, &ch);
        }
        break;
    }
    r.known = std::move(c.known_after);
  }

  void FullResync(Shard& sh) {
    sh.pending.clear();
    sh.replica.known = sh.primary.known;
    sh.replica.remembered_wg = sh.primary.remembered_wg;
    if (sh.primary.obj) {
      sh.replica.obj = std::make_unique<CrdtObject>();
      sh.primary.obj->CloneInto(sh.replica.obj.get());
    } else {
      sh.replica.obj.reset();
    }
  }

  // ---- event recording ----
  void Record(SimNode& n, const Delta& d, EvKind kind, std::vector<std::string> keys, std::string value,
              int64_t delta, bool new_writer, const Known& before) {
    if (d.st.ctx.WriterCount() != 1) return Fail("event delta must declare exactly one writer");
    const auto& [dw, list] = *d.st.ctx.Writers().begin();
    if (list.size() != 1) return Fail("event delta must declare one interval");
    Ev e;
    e.site = std::string(d.st.tables.WriterSite(dw));
    e.gen = d.st.tables.Writer(dw).gen;
    e.wid = d.st.tables.Writer(dw).wid;
    e.t = list[0].hi;
    if (e.site != n.site) return Fail("event written under a foreign site");
    if (new_writer && list[0].lo != e.t - 1) return Fail("new writer claims more than its first event");
    auto key = std::make_tuple(e.site, e.gen, e.wid);
    auto it = model_.last_t.find(key);
    if (new_writer && it != model_.last_t.end()) return Fail("new writer reused an existing wid");
    if (!new_writer) {
      if (it == model_.last_t.end()) return Fail("reused writer unknown to the model");
      if (list[0].lo != it->second) return Fail("claim does not start at the writer's last event");
      if (e.t <= it->second) return Fail("writer timestamps not strictly increasing");
    }
    model_.last_t[key] = e.t;
    e.kind = kind;
    e.keys = std::move(keys);
    e.value = std::move(value);
    e.delta = delta;
    int idx = static_cast<int>(model_.evs.size());
    for (int x : before) {
      if (Supersedes(e, model_.evs[x])) model_.evs[x].superseded_by.push_back(idx);
    }
    model_.evs.push_back(std::move(e));
    n.known.insert(idx);
  }

  // ---- operations ----
  void LocalWrite(int s) {
    Shard& sh = OwnerShard(s);
    SimNode& n = sh.primary;
    static const char* kMembers[] = {"a", "b", "c", "d", ""};
    static const char* kFields[] = {"f1", "f2", "f3", "cnt"};
    std::string k1 = kMembers[R(5)], k2 = kMembers[R(5)];
    std::string f1 = kFields[R(4)], f2 = kFields[R(4)];
    std::string val = "v" + std::to_string(R(1000));
    int64_t delta = static_cast<int64_t>(R(21)) - 10;
    int op = static_cast<int>(R(100));
    EvKind kind;
    std::vector<std::string> keys;
    bool create = true;
    std::function<CrdtErr(CrdtObject&, const LocalEnv&, Delta*, LocalResult*)> fn;
    if (op < 12) {
      kind = EvKind::kClear;
      create = false;
      fn = [&](CrdtObject& o, const LocalEnv& env, Delta* d, LocalResult* r) { return o.Clear(env, d, r); };
    } else {
      switch (type_) {
        case CrdtType::kCounter:
          kind = EvKind::kIncr;
          fn = [&](CrdtObject& o, const LocalEnv& env, Delta* d, LocalResult* r) {
            return o.CounterIncr(env, delta >= 0 ? delta : 0, delta < 0 ? -delta : 0, d, r);
          };
          break;
        case CrdtType::kSet:
          if (op < 60) {
            kind = EvKind::kSetAdd;
            keys = {k1};
            fn = [&](CrdtObject& o, const LocalEnv& env, Delta* d, LocalResult* r) {
              return o.SetAdd(env, {k1}, d, r);
            };
          } else {
            kind = EvKind::kSetRem;
            create = false;
            keys = {k1, k2};
            fn = [&](CrdtObject& o, const LocalEnv& env, Delta* d, LocalResult* r) {
              return o.SetRem(env, {k1, k2}, d, r);
            };
          }
          break;
        case CrdtType::kLww:
        case CrdtType::kMvReg:
          kind = EvKind::kRegSet;
          fn = [&](CrdtObject& o, const LocalEnv& env, Delta* d, LocalResult* r) { return o.RegSet(env, val, d, r); };
          break;
        case CrdtType::kMap:
          if (op < 45) {
            kind = EvKind::kMapSet;
            keys = {f1};
            fn = [&](CrdtObject& o, const LocalEnv& env, Delta* d, LocalResult* r) {
              return o.MapSet(env, {{f1, val}}, d, r);
            };
          } else if (op < 75) {
            kind = EvKind::kMapIncr;
            keys = {f1};
            fn = [&](CrdtObject& o, const LocalEnv& env, Delta* d, LocalResult* r) {
              return o.MapIncr(env, f1, delta >= 0 ? delta : 0, delta < 0 ? -delta : 0, d, r);
            };
          } else {
            kind = EvKind::kMapDel;
            create = false;
            keys = {f1, f2};
            fn = [&](CrdtObject& o, const LocalEnv& env, Delta* d, LocalResult* r) {
              return o.MapDel(env, {f1, f2}, d, r);
            };
          }
          break;
        default:
          return;
      }
    }
    if (!n.obj && !create) return;
    bool created = !n.obj;
    if (created) {
      n.obj = std::make_unique<CrdtObject>(type_);
      n.obj->write_gen = n.remembered_wg;
    }
    Known before = n.known;
    Delta d;
    LocalResult res;
    CrdtErr e = fn(*n.obj, EnvOf(n), &d, &res);
    if (e != CrdtErr::kOk || !res.has_event) {
      if (created) n.obj.reset();
      if (e == CrdtErr::kNotCounter) return;  // MAP.INCRBY on a register field
      if (e != CrdtErr::kOk) Fail("local write failed: " + std::to_string(int(e)));
      return;
    }
    conflicts += res.merge.dot_conflicts;
    Record(n, d, kind, keys, val, delta, res.new_writer, before);
    Log(sites_[s].name + " local kind=" + std::to_string(int(kind)) + " " + (keys.empty() ? "" : keys[0]));
    std::string enc;
    EncodeDelta(d, &enc);
    Replicate(sh, CmdKind::kMerge, std::move(enc));
    Persist(sh);
  }

  void LocalDelete(int s) {
    Shard& sh = OwnerShard(s);
    if (!sh.primary.obj) return;
    Log(sites_[s].name + " DEL");
    if (sh.primary.obj->write_gen > sh.primary.remembered_wg) {
      sh.primary.remembered_wg = sh.primary.obj->write_gen;
    }
    sh.primary.obj.reset();
    sh.primary.known.clear();
    Replicate(sh, CmdKind::kDel, "");
    Persist(sh);
  }

  void DumpRestore(int s) {
    Shard& sh = OwnerShard(s);
    if (!sh.primary.obj) return;
    Log(sites_[s].name + " DUMP/RESTORE");
    std::string bytes;
    EncodeState(*sh.primary.obj, &bytes);
    auto o = std::make_unique<CrdtObject>();
    if (DecodeState(bytes, o.get()) != CrdtErr::kOk) return Fail("restore: undecodable state");
    sh.primary.obj = std::move(o);
    Replicate(sh, CmdKind::kRestore, bytes);
    Persist(sh);
  }

  void Restart(int s) {
    Shard& sh = OwnerShard(s);
    size_t back = std::min<size_t>(R(4), sh.history.size() - 1);
    size_t idx = sh.history.size() - 1 - back;
    Log(sites_[s].name + " restart losing " + std::to_string(back) + " command(s)");
    sh.history.resize(idx + 1);
    const auto& [bytes, known] = sh.history.back();
    if (bytes.empty()) {
      sh.primary.obj.reset();
    } else {
      sh.primary.obj = std::make_unique<CrdtObject>();
      if (DecodeState(bytes, sh.primary.obj.get()) != CrdtErr::kOk) return Fail("restart: undecodable state");
    }
    sh.primary.known = known;
    sh.primary.epoch++;
    sh.primary.clock.Reset(0);
    sh.primary.offset_ms = RandOffset();
    FullResync(sh);
  }

  void Failover(int s) {
    Shard& sh = OwnerShard(s);
    // Some replication progress, then promote immediately: the rest of the stream is lost.
    size_t apply = sh.pending.empty() ? 0 : R(sh.pending.size() + 1);
    for (size_t i = 0; i < apply && !failed; ++i) ApplyOnReplica(sh);
    Log(sites_[s].name + " failover, lost " + std::to_string(sh.pending.size()) + " command(s)");
    sh.pending.clear();
    std::swap(sh.primary, sh.replica);
    sh.primary.epoch++;
    sh.replica.epoch++;
    // Clock skew between the two nodes at the boundary of D.
    sh.primary.offset_ms = sh.replica.offset_ms + (P(50) ? drift_ms_ : -drift_ms_);
    sh.history.clear();
    sh.history.emplace_back(sh.primary.obj ? StateBytes(*sh.primary.obj) : std::string(), sh.primary.known);
    FullResync(sh);
  }

  void ReplicationProgress(int s) {
    Shard& sh = OwnerShard(s);
    size_t n = R(sh.pending.size() + 1);
    for (size_t i = 0; i < n && !failed; ++i) ApplyOnReplica(sh);
  }

  void MigrateSlot(int s) {
    Site& site = sites_[s];
    if (site.shards.size() < 2) return;
    Shard& from = site.shards[site.owner];
    Shard& to = site.shards[1 - site.owner];
    Log(site.name + " migrate slot " + std::to_string(site.owner) + "->" + std::to_string(1 - site.owner));
    if (from.primary.obj) {
      std::string bytes;
      EncodeState(*from.primary.obj, &bytes);
      to.primary.obj = std::make_unique<CrdtObject>();
      if (DecodeState(bytes, to.primary.obj.get()) != CrdtErr::kOk) return Fail("migrate: undecodable state");
      to.primary.known = from.primary.known;
      if (from.primary.remembered_wg > to.primary.remembered_wg) {
        to.primary.remembered_wg = from.primary.remembered_wg;
      }
      if (to.primary.obj->write_gen > to.primary.remembered_wg) {
        to.primary.remembered_wg = to.primary.obj->write_gen;
      }
      from.primary.obj.reset();
      from.primary.known.clear();
      Replicate(from, CmdKind::kDel, "");
      Replicate(to, CmdKind::kRestore, bytes);
      Persist(from);
      Persist(to);
    }
    site.owner = 1 - site.owner;
  }

  // CRDT.MERGE on a primary; returns the merge error.
  CrdtErr MergeOnPrimary(int s, const std::string& bytes, const Known& src_known) {
    Shard& sh = OwnerShard(s);
    SimNode& n = sh.primary;
    Delta d;
    if (DecodeDelta(bytes, &d) != CrdtErr::kOk) {
      Fail("undecodable delta");
      return CrdtErr::kInvalidPayload;
    }
    if (d.full) full_deltas++;
    bool created = !n.obj;
    if (created) n.obj = std::make_unique<CrdtObject>(CrdtType::kNone);
    MergeStats st;
    CrdtErr e = n.obj->MergeExternal(d, n.epoch, &st);
    if (e != CrdtErr::kOk) {
      if (created) n.obj.reset();
      if (e == CrdtErr::kStale) stale_rejections++;
      return e;
    }
    conflicts += st.dot_conflicts;
    (void)n.clock.Observe(d.st.MaxTimestamp(), Now(n), static_cast<uint64_t>(drift_ms_));
    n.known.insert(src_known.begin(), src_known.end());
    if (created && (!st.changed || (n.obj->ctx.Empty() && n.obj->folded_gen == 0 && n.obj->write_gen == 0))) {
      n.obj.reset();
      st.changed = false;
    }
    if (n.obj && n.obj->write_gen > n.remembered_wg) n.remembered_wg = n.obj->write_gen;
    if (st.changed) {
      Replicate(sh, CmdKind::kMerge, bytes);
      if (auto_gc_) Collect(s, false);
      Persist(sh);
    }
    return CrdtErr::kOk;
  }

  // Drives Two-Phase Generation Folding when globally safe across all surviving nodes/history.
  void SafeCompact(int s) {
    Shard& sh = OwnerShard(s);
    SimNode& n = sh.primary;
    if (!n.obj) return;
    auto all_at_least_wg = [&](uint64_t target_wg) -> bool {
      for (const auto& site : sites_) {
        const Shard& osh = site.shards[site.owner];
        if (!osh.primary.obj || osh.primary.obj->write_gen < target_wg) return false;
        if (!osh.replica.obj || osh.replica.obj->write_gen < target_wg) return false;
        // Also ensure persisted history snapshots won't roll back write_gen below target_wg.
        for (const auto& [bytes, kn] : osh.history) {
          if (bytes.empty()) return false;
          CrdtObject tmp;
          if (DecodeState(bytes, &tmp) != CrdtErr::kOk || tmp.write_gen < target_wg) return false;
        }
      }
      return true;
    };
    auto primary_holds_all_up_to = [&](uint64_t max_gen) -> bool {
      auto check_known = [&](const Known& kn) {
        for (int idx : kn) {
          if (model_.evs[idx].gen <= max_gen && !n.known.count(idx)) return false;
        }
        return true;
      };
      for (const auto& site : sites_) {
        for (const auto& shard : site.shards) {
          if (!check_known(shard.primary.known) || !check_known(shard.replica.known)) return false;
          for (const auto& [b, kn] : shard.history) {
            if (!check_known(kn)) return false;
          }
        }
      }
      for (const auto& m : inflight_) {
        if (!check_known(m.known)) return false;
      }
      return true;
    };

    if (n.obj->write_gen == n.obj->folded_gen) {
      uint64_t next_wg = n.obj->folded_gen + 1;
      if (n.obj->ApplyAdvance(next_wg)) {
        if (next_wg > n.remembered_wg) n.remembered_wg = next_wg;
        Log(sites_[s].name + " COMPACT ADVANCE " + std::to_string(next_wg));
        Replicate(sh, CmdKind::kCompactAdvance, "", next_wg);
        Persist(sh);
      }
      return;
    }
    if (n.obj->write_gen == n.obj->folded_gen + 1) {
      if (!n.obj->GenerationStable(n.site, n.obj->folded_gen + 1, n.obj->folded_gen)) return;
      if (!all_at_least_wg(n.obj->folded_gen + 1) || !primary_holds_all_up_to(n.obj->folded_gen)) return;
      uint64_t next_wg = n.obj->folded_gen + 2;
      if (n.obj->ApplyAdvance(next_wg)) {
        if (next_wg > n.remembered_wg) n.remembered_wg = next_wg;
        Log(sites_[s].name + " COMPACT ADVANCE " + std::to_string(next_wg));
        Replicate(sh, CmdKind::kCompactAdvance, "", next_wg);
        Persist(sh);
      }
      return;
    }
    if (n.obj->write_gen >= n.obj->folded_gen + 2) {
      if (!n.obj->GenerationStable(n.site, n.obj->folded_gen + 2, n.obj->folded_gen + 1)) return;
      if (!all_at_least_wg(n.obj->folded_gen + 2) || !primary_holds_all_up_to(n.obj->folded_gen + 1)) return;
      Collect(s, false);
      uint64_t next_fg = n.obj->folded_gen + 1;
      bool changed = false;
      size_t rec = n.obj->FoldGeneration(next_fg, &changed);
      if (changed) {
        writers_reclaimed += rec;
        folds++;
        Log(sites_[s].name + " COMPACT FOLD " + std::to_string(next_fg) + " reclaimed=" + std::to_string(rec));
        Replicate(sh, CmdKind::kCompactFold, "", next_fg);
        Persist(sh);
      }
    }
  }

  // CRDT.GC key (manual) or the automatic collection after a merge.
  void Collect(int s, bool manual) {
    Shard& sh = OwnerShard(s);
    SimNode& n = sh.primary;
    if (!n.obj || n.obj->tombstones.empty()) return;
    CausalContext stable = n.obj->StablePoint(n.site);
    if (stable.Empty() || !n.obj->HasTombstoneIn(stable)) return;
    CausalContext eff;
    bool changed = false;
    size_t removed = n.obj->ApplyFloor(stable, &eff, &changed);
    gc_collected += removed;
    if (!changed) return;
    std::string enc;
    EncodeContext(n.obj->tables, eff, &enc);
    Replicate(sh, CmdKind::kGcFloor, std::move(enc));
    if (manual) {
      Log(sites_[s].name + " CRDT.GC collected " + std::to_string(removed));
      Persist(sh);
    }
  }

  bool Connected(int a, int b) const { return sites_[a].group == sites_[b].group; }

  // Extracts a delta from site `src` for the requester context `cq` (nullptr: empty context).
  bool Extract(int src, const ContextMsg* cq, std::string* bytes) {
    SimNode& n = Owner(src);
    Delta d;
    CrdtErr e = n.obj->ExtractDelta(cq, n.site, &d);
    if (e != CrdtErr::kOk) {
      Fail("extract failed");
      return false;
    }
    EncodeDelta(d, bytes);
    return true;
  }

  ContextMsg SubsetContext(const CrdtObject& o) {
    CausalContext sub;
    for (const auto& [w, list] : o.ctx.Writers()) {
      // Writers with gen < folded_gen are retained live writers; omitting them from a context with
      // the same folded_gen signals "reclaimed", not "unseen".
      if (o.tables.Writer(w).gen < o.folded_gen) {
        sub.SetWriterList(w, list);
        continue;
      }
      if (P(30)) continue;
      IntervalList l;
      for (const Interval& iv : list) {
        uint64_t hi = iv.hi;
        if (P(30) && hi - iv.lo > 1) hi = iv.lo + 1 + R(hi - iv.lo - 1);
        l.push_back(Interval{iv.lo, hi});
      }
      sub.SetWriterList(w, l);
    }
    std::string enc;
    EncodeContext(o.tables, sub, &enc, o.write_gen, o.folded_gen);
    ContextMsg m;
    (void)DecodeContext(enc, &m);
    return m;
  }

  // P5/P6 on clones of the receiver: subset-context delta == current-context delta (byte level),
  // == full state (convergence digest); a delta with an uncovered base is rejected unchanged.
  void CheckDeltaEquivalence(int src, int dst) {
    SimNode& a = Owner(src);
    SimNode& b = Owner(dst);
    if (!a.obj || !b.obj || a.obj->type != b.obj->type) return;
    bool any_full = false;
    auto merged = [&](const ContextMsg* cq, std::string* state, std::string* hex) -> CrdtErr {
      Delta raw, d;
      if (a.obj->ExtractDelta(cq, a.site, &raw) != CrdtErr::kOk) return CrdtErr::kInvalidPayload;
      if (Wire(raw, &d) != CrdtErr::kOk) return CrdtErr::kInvalidPayload;
      if (cq && d.full) any_full = true;
      CrdtObject clone;
      b.obj->CloneInto(&clone);
      MergeStats st;
      CrdtErr e = clone.Merge(d, &st);
      if (e == CrdtErr::kOk) {
        *state = StateBytes(clone);
        *hex = Hex(clone);
      }
      return e;
    };
    ContextMsg cur = ContextOf(*b.obj);
    ContextMsg sub = SubsetContext(*b.obj);
    std::string s_cur, s_sub, s_full, h_cur, h_sub, h_full;
    if (merged(&cur, &s_cur, &h_cur) != CrdtErr::kOk) return Fail("P5: current-context delta rejected");
    if (merged(&sub, &s_sub, &h_sub) != CrdtErr::kOk) return Fail("P6: subset-context delta rejected");
    if (merged(nullptr, &s_full, &h_full) != CrdtErr::kOk) return Fail("P5: full delta rejected");
    // Byte-level equality holds when neither delta is a full fallback (a full delta also carries
    // the source's collection floor); the convergence digest must always agree.
    if (h_cur != h_sub) return Fail("P6: subset-context delta differs from current-context delta (digest)");
    if (!any_full && s_cur != s_sub) {
      auto describe = [](const std::string& bytes) {
        CrdtObject o;
        (void)DecodeState(bytes, &o);
        std::ostringstream os;
        os << "tomb=" << o.tombstones.size() << " floor=" << o.gc_floor.IntervalCount()
           << " ctx=" << o.ctx.IntervalCount() << " entries=" << o.EntriesCount() << " peers=" << o.peers.size()
           << " hex=" << Hex(o);
        for (const auto& [r, dr] : o.tombstones) {
          os << " [" << o.tables.WriterSite(r.writer) << "/" << r.t % 100000 << "->" << dr.size() << "]";
        }
        return os.str();
      };
      return Fail("P6: subset-context delta differs from current-context delta\n  cur " + describe(s_cur) +
                  "\n  sub " + describe(s_sub) + "\n  b   " + describe(StateBytes(*b.obj)));
    }
    if (h_cur != h_full) return Fail("P5: delta merge differs from full-state merge");
    // Stale base: the requester context claims events the receiver does not hold.
    if (!Covers(*b.obj, *a.obj)) {
      CausalContext uni = a.obj->ctx;
      for (const auto& [w, list] : b.obj->ctx.Writers()) {
        const WriterId& wid = b.obj->tables.Writer(w);
        int64_t aw = a.obj->tables.FindWriter(b.obj->tables.WriterSite(w), wid.gen, wid.wid);
        if (aw < 0) continue;
        CausalContext c;
        c.SetWriterList(static_cast<uint32_t>(aw), list);
        uni.UnionWith(c);
      }
      std::string enc;
      EncodeContext(a.obj->tables, uni, &enc, std::max(a.obj->write_gen, b.obj->write_gen), a.obj->folded_gen);
      ContextMsg um;
      (void)DecodeContext(enc, &um);
      Delta raw, d;
      if (a.obj->ExtractDelta(&um, a.site, &raw) != CrdtErr::kOk || Wire(raw, &d) != CrdtErr::kOk) {
        return Fail("P6: stale-base extraction failed");
      }
      if (d.full) return;  // floor/fold not covered: full deltas carry no base
      std::string before = StateBytes(*b.obj);
      CrdtObject clone;
      b.obj->CloneInto(&clone);
      MergeStats st;
      if (clone.Merge(d, &st) != CrdtErr::kStale) return Fail("P6: uncovered base accepted");
      if (StateBytes(clone) != before) return Fail("P6: rejected merge changed the state");
    }
  }

  // True when x's context includes y's context (compared by writer identity, including implicit reclaimed gen).
  static bool Covers(const CrdtObject& x, const CrdtObject& y) {
    if (x.folded_gen < y.folded_gen) return false;
    for (const auto& [w, list] : y.ctx.Writers()) {
      const WriterId& wid = y.tables.Writer(w);
      std::string_view site = y.tables.WriterSite(w);
      int64_t xw = x.tables.FindWriter(site, wid.gen, wid.wid);
      if (wid.gen < x.folded_gen && (xw < 0 || !x.ctx.Find(static_cast<uint32_t>(xw)))) continue;
      if (xw < 0) return false;
      const IntervalList* xl = x.ctx.Find(static_cast<uint32_t>(xw));
      if (!xl || !CausalContext::ListIncludes(*xl, list)) return false;
    }
    return true;
  }

  void Sync(int src, int dst) {
    if (src == dst || !Connected(src, dst)) return;
    SimNode& a = Owner(src);
    if (!a.obj) return;
    SimNode& b = Owner(dst);
    if (b.obj && b.obj->type != a.obj->type) return Fail("type diverged");
    if (P(10)) CheckDeltaEquivalence(src, dst);
    int mode = static_cast<int>(R(4));
    ContextMsg cq;
    const ContextMsg* pcq = nullptr;
    auto cached = sites_[dst].cache.find(src);
    if (mode == 1 && cached != sites_[dst].cache.end()) {
      cq = cached->second;
      pcq = &cq;
    } else if (mode == 2 && b.obj) {
      cq = SubsetContext(*b.obj);
      pcq = &cq;
    } else if (mode != 3 && b.obj) {
      cq = ContextOf(*b.obj);
      pcq = &cq;
    }
    std::string bytes;
    if (!Extract(src, pcq, &bytes)) return;
    Known src_known = a.known;
    int fate = static_cast<int>(R(100));
    if (fate < 8) {
      Log(sites_[src].name + "->" + sites_[dst].name + " delta lost");
      return;
    }
    if (fate < 16) {
      Log(sites_[src].name + "->" + sites_[dst].name + " delta delayed");
      inflight_.push_back(InFlight{src, dst, bytes, src_known});
      return;
    }
    Deliver(src, dst, bytes, src_known, fate < 24);
  }

  void Deliver(int src, int dst, const std::string& bytes, const Known& src_known, bool duplicate) {
    CrdtErr e = MergeOnPrimary(dst, bytes, src_known);
    Log(sites_[src].name + "->" + sites_[dst].name + " merge rc=" + std::to_string(int(e)));
    if (e == CrdtErr::kStale) {
      // The syncer re-extracts with the receiver's current context.
      SimNode& a = Owner(src);
      SimNode& b = Owner(dst);
      if (!a.obj) return;
      ContextMsg cq;
      const ContextMsg* pcq = nullptr;
      if (b.obj) {
        cq = ContextOf(*b.obj);
        pcq = &cq;
      }
      std::string again;
      if (!Extract(src, pcq, &again)) return;
      e = MergeOnPrimary(dst, again, a.known);
      if (e != CrdtErr::kOk) return Fail("merge with current context rejected: " + std::to_string(int(e)));
    } else if (e != CrdtErr::kOk) {
      return Fail("merge rejected: " + std::to_string(int(e)));
    }
    if (duplicate) {
      CrdtErr e2 = MergeOnPrimary(dst, bytes, src_known);
      if (e2 != CrdtErr::kOk && e2 != CrdtErr::kStale) return Fail("duplicate merge failed");
    }
    if (Owner(dst).obj) sites_[dst].cache[src] = ContextOf(*Owner(dst).obj);
  }

  void DeliverDelayed() {
    if (inflight_.empty()) return;
    size_t i = R(inflight_.size());
    InFlight m = std::move(inflight_[i]);
    inflight_.erase(inflight_.begin() + static_cast<long>(i));
    CrdtErr e = MergeOnPrimary(m.dst, m.bytes, m.known);
    Log(sites_[m.src].name + "->" + sites_[m.dst].name + " delayed merge rc=" + std::to_string(int(e)));
    if (e != CrdtErr::kOk && e != CrdtErr::kStale) Fail("delayed merge failed: " + std::to_string(int(e)));
  }

  void Partition() {
    if (P(40)) {
      for (auto& s : sites_) s.group = 0;
      Log("heal");
    } else {
      for (auto& s : sites_) s.group = static_cast<int>(R(2));
      Log("partition");
    }
  }

  // P1-P4 on full states of three nodes (pure joins, no collection).
  void CheckLattice() {
    std::vector<const CrdtObject*> objs;
    for (auto& s : sites_) {
      for (auto& sh : s.shards) {
        if (sh.primary.obj) objs.push_back(sh.primary.obj.get());
        if (sh.replica.obj) objs.push_back(sh.replica.obj.get());
      }
    }
    if (objs.size() < 2) return;
    const CrdtObject* a = objs[R(objs.size())];
    const CrdtObject* b = objs[R(objs.size())];
    const CrdtObject* c = objs[R(objs.size())];
    auto join = [&](const CrdtObject& x, const CrdtObject& y, CrdtObject* out) {
      x.CloneInto(out);
      out->binding = 0;
      Delta raw, d;
      if (y.ExtractDelta(nullptr, "", &raw) != CrdtErr::kOk || Wire(raw, &d) != CrdtErr::kOk) {
        Fail("lattice: full delta extraction failed");
        return;
      }
      MergeStats st;
      if (out->Merge(d, &st) != CrdtErr::kOk) Fail("lattice: full merge rejected");
    };
    CrdtObject ab, ba, ab_c, bc, a_bc, aa, ab_b;
    join(*a, *b, &ab);
    join(*b, *a, &ba);
    if (StateBytes(ab) != StateBytes(ba)) return Fail("P1: join not commutative");
    join(ab, *c, &ab_c);
    join(*b, *c, &bc);
    join(*a, bc, &a_bc);
    if (StateBytes(ab_c) != StateBytes(a_bc)) return Fail("P2: join not associative");
    join(*a, *a, &aa);
    CrdtObject a0;
    a->CloneInto(&a0);
    a0.binding = 0;
    if (StateBytes(aa) != StateBytes(a0)) return Fail("P3: join not idempotent");
    join(ab, *b, &ab_b);
    if (StateBytes(ab_b) != StateBytes(ab)) return Fail("P3: (a+b)+b != a+b");
    if (!Covers(ab, *a) || !Covers(ab, *b)) return Fail("P4: join lost context");
  }

  // P7, P8, P9 on every node.
  void CheckNodes() {
    for (auto& s : sites_) {
      for (auto& sh : s.shards) {
        for (SimNode* n : {&sh.primary, &sh.replica}) {
          CheckNode(*n);
          if (failed) return;
        }
      }
    }
  }

  void CheckNode(SimNode& n) {
    const CrdtObject* o = n.obj.get();
    if (o) {
      std::string why;
      if (!o->CheckInvariants(&why)) return Fail("P8: invariant violated on " + n.site + ": " + why);
      if (o->type != type_) return Fail("type changed");
      std::string enc;
      EncodeState(*o, &enc);
      CrdtObject dec;
      if (DecodeState(enc, &dec) != CrdtErr::kOk) return Fail("P7: state does not decode");
      std::string re;
      EncodeState(dec, &re);
      if (re != enc) return Fail("P7: re-encoding differs");
      for (const auto& [w, list] : o->ctx.Writers()) {
        if (list.size() != 1) return Fail("P8: writer with more than one interval");
      }
    }
    // Claims are true: the context covers exactly the held events (for non-reclaimed writers).
    for (int i = 0; i < static_cast<int>(model_.evs.size()); ++i) {
      const Ev& e = model_.evs[i];
      bool in_ctx = false;
      bool reclaimed = false;
      if (o) {
        int64_t w = o->tables.FindWriter(e.site, e.gen, e.wid);
        if (e.gen < o->folded_gen && (w < 0 || !o->ctx.Find(static_cast<uint32_t>(w)))) {
          reclaimed = true;
          in_ctx = true;
        } else {
          in_ctx = w >= 0 && o->ctx.Contains(static_cast<uint32_t>(w), e.t);
        }
      }
      if (reclaimed) continue;  // reclaimed gen < folded_gen writer (or lost pre-fold tail event)
      if (in_ctx != (n.known.count(i) > 0)) {
        return Fail("P8: context/event mismatch on " + n.site + " for event " + std::to_string(i) +
                    (in_ctx ? " (claimed, not held)" : " (held, not claimed)"));
      }
    }
    Reads want = model_.Expect(n.known, type_);
    Reads got = Actual(o, type_);
    if (!(want == got)) return Fail("P9: reads differ on " + n.site + "\n  want " + want.Str() + "\n  got  " + got.Str());
  }

  void Step() {
    now_ += R(40);
    int s = static_cast<int>(R(sites_.size()));
    int op = static_cast<int>(R(100));
    if (op < 38) {
      LocalWrite(s);
    } else if (op < 62) {
      Sync(s, static_cast<int>(R(sites_.size())));
    } else if (op < 70) {
      ReplicationProgress(s);
    } else if (op < 73) {
      LocalDelete(s);
    } else if (op < 75) {
      Restart(s);
    } else if (op < 78) {
      Failover(s);
    } else if (op < 80) {
      MigrateSlot(s);
    } else if (op < 81) {
      DumpRestore(s);
    } else if (op < 85) {
      DeliverDelayed();
    } else if (op < 88) {
      Partition();
    } else if (op < 90) {
      Collect(s, true);
    } else if (op < 92) {
      CheckLattice();
    } else if (op < 96) {
      SafeCompact(s);
    } else {
      LocalWrite(s);
    }
  }

  // Heals partitions, drains messages and replication, then syncs full mesh until stable (P10).
  void Converge() {
    for (auto& s : sites_) s.group = 0;
    while (!inflight_.empty() && !failed) DeliverDelayed();
    for (auto& s : sites_) {
      for (auto& sh : s.shards) {
        while (!sh.pending.empty() && !failed) ApplyOnReplica(sh);
      }
    }
    Known all;
    for (auto& s : sites_) {
      for (auto& sh : s.shards) {
        all.insert(sh.primary.known.begin(), sh.primary.known.end());
        all.insert(sh.replica.known.begin(), sh.replica.known.end());
      }
    }
    // Replicas hold nothing their primary lacks once caught up; events held by a non-owner shard
    // were moved away, so only the owners take part in cross-site sync.
    int n = static_cast<int>(sites_.size());
    for (int round = 0; round < 8 && !failed; ++round) {
      for (int a = 0; a < n; ++a) {
        for (int b = 0; b < n; ++b) {
          if (a == b || !Owner(a).obj) continue;
          const ContextMsg* pcq = nullptr;
          ContextMsg cq;
          if (Owner(b).obj) {
            cq = ContextOf(*Owner(b).obj);
            pcq = &cq;
          }
          std::string bytes;
          if (!Extract(a, pcq, &bytes)) return;
          CrdtErr e = MergeOnPrimary(b, bytes, Owner(a).known);
          if (e != CrdtErr::kOk) return Fail("converge: merge rejected " + std::to_string(int(e)));
        }
      }
    }
    for (auto& s : sites_) {
      for (auto& sh : s.shards) {
        while (!sh.pending.empty() && !failed) ApplyOnReplica(sh);
      }
    }
    if (failed) return;
    CheckNodes();
    if (failed) return;
    std::string hex0;
    bool any = false;
    for (int a = 0; a < n; ++a) {
      SimNode& o = Owner(a);
      if (o.known != all) return Fail("P10: " + o.site + " does not hold every surviving event");
      if (!o.obj) {
        if (!all.empty()) return Fail("P10: key missing after convergence");
        continue;
      }
      std::string h = Hex(*o.obj);
      if (!any) {
        hex0 = h;
        any = true;
      } else if (h != hex0) {
        return Fail("P10: state digests differ");
      }
      if (auto_gc_ && !o.obj->tombstones.empty()) {
        return Fail("P10: " + std::to_string(o.obj->tombstones.size()) + " tombstone(s) left on " + o.site);
      }
      Shard& sh = OwnerShard(a);
      if (sh.replica.obj ? StateBytes(*sh.replica.obj) != StateBytes(*o.obj) : true) {
        return Fail("replica state differs from its primary on " + o.site);
      }
    }
    Reads want = model_.Expect(all, type_);
    if (!(Actual(Owner(0).obj.get(), type_) == want)) return Fail("P10: converged reads differ from the model");
    if (conflicts != 0) return Fail("dot conflicts: " + std::to_string(conflicts));
  }

  size_t Events() const { return model_.evs.size(); }

 private:
  std::mt19937_64 rng_;
  CrdtType type_;
  bool auto_gc_;
  int64_t drift_ms_;
  uint64_t now_ = 1'700'000'000'000ULL;
  std::vector<Site> sites_;
  std::vector<InFlight> inflight_;
  Model model_;
};

std::string Tail(const std::vector<std::string>& log, size_t n) {
  std::ostringstream os;
  size_t from = log.size() > n ? log.size() - n : 0;
  for (size_t i = from; i < log.size(); ++i) os << "  [" << i << "] " << log[i] << "\n";
  return os.str();
}

TEST(CrdtPropertyTest, RandomHistoriesSatisfyP1toP10) {
  const uint64_t seed = EnvU64("CRDT_PROPERTY_SEED", 20261211);
  const uint64_t iters = EnvU64("CRDT_PROPERTY_ITERS", 240);
  const CrdtType types[] = {CrdtType::kCounter, CrdtType::kSet, CrdtType::kLww, CrdtType::kMvReg, CrdtType::kMap};
  uint64_t total_events = 0, stale = 0, full = 0, collected = 0;
  for (uint64_t it = 0; it < iters; ++it) {
    std::mt19937_64 cfg(seed * 1000003 + it);
    CrdtType type = types[it % 5];
    int nsites = 3 + static_cast<int>(cfg() % 3);
    int nshards = 1 + static_cast<int>(cfg() % 2);
    bool auto_gc = (cfg() % 4) != 0;
    int64_t drift = (cfg() % 2) ? 5000 : 50;
    int steps = 120 + static_cast<int>(cfg() % 120);
    Sim sim(cfg(), type, nsites, nshards, auto_gc, drift);
    for (int s = 0; s < steps && !sim.failed; ++s) {
      sim.Step();
      if (!sim.failed) sim.CheckNodes();
    }
    if (!sim.failed) sim.Converge();
    ASSERT_FALSE(sim.failed) << "seed=" << seed << " iteration=" << it << " type=" << CrdtTypeName(type)
                             << " sites=" << nsites << " shards=" << nshards << " auto_gc=" << auto_gc
                             << "\n" << sim.failure << "\nlast operations:\n" << Tail(sim.log, 60)
                             << "reproduce: CRDT_PROPERTY_SEED=" << seed << " CRDT_PROPERTY_ITERS=" << (it + 1);
    total_events += sim.Events();
    stale += sim.stale_rejections;
    full += sim.full_deltas;
    collected += sim.gc_collected;
  }
  // The generator must actually exercise the interesting paths.
  EXPECT_GT(total_events, iters * 20);
  EXPECT_GT(stale, 0u);
  EXPECT_GT(full, 0u);
  EXPECT_GT(collected, 0u);
  std::printf("[ property ] seed=%llu iterations=%llu events=%llu stale=%llu full=%llu collected=%llu\n",
              static_cast<unsigned long long>(seed), static_cast<unsigned long long>(iters),
              static_cast<unsigned long long>(total_events), static_cast<unsigned long long>(stale),
              static_cast<unsigned long long>(full), static_cast<unsigned long long>(collected));
}

TEST(CrdtPropertyTest, WriterReclamationKeepsWritersBoundedUnderRestarts) {
  const CrdtType types[] = {CrdtType::kCounter, CrdtType::kSet, CrdtType::kLww, CrdtType::kMvReg, CrdtType::kMap};
  for (CrdtType type : types) {
    Node a("dc1", type, 7001), b("dc2", type, 7002), c("dc3", type, 7003);
    std::vector<Node*> nodes = {&a, &b, &c};
    Int128 expected_counter = 0;
    for (int round = 0; round < 30; ++round) {
      for (int i = 0; i < 3; ++i) {
        Node& n = *nodes[i];
        n.epoch++;  // simulate restart / failover allocating a new writer every round
        switch (type) {
          case CrdtType::kCounter: {
            int64_t d = (round % 2 == 0) ? (i + 1) : -(i);
            ASSERT_EQ(n.Incr(d), CrdtErr::kOk);
            expected_counter += d;
            break;
          }
          case CrdtType::kSet:
            ASSERT_EQ(n.Add({"hot_" + std::to_string(i)}), CrdtErr::kOk);
            if (round > 0) ASSERT_EQ(n.Rem({"hot_" + std::to_string((i + 1) % 3)}), CrdtErr::kOk);
            break;
          case CrdtType::kLww:
          case CrdtType::kMvReg:
            ASSERT_EQ(n.Set("r" + std::to_string(round) + "_s" + std::to_string(i)), CrdtErr::kOk);
            break;
          case CrdtType::kMap:
            ASSERT_EQ(n.MapSet({{"k" + std::to_string(i), std::to_string(round)}}), CrdtErr::kOk);
            ASSERT_EQ(n.MapIncr("hits", i + 1), CrdtErr::kOk);
            expected_counter += (i + 1);
            break;
          default:
            break;
        }
      }
      SyncAll(nodes, 3);
      // Every 5 rounds, execute a complete 2-phase generation fold across all 3 sites.
      if ((round + 1) % 5 == 0) {
        a.CompactStep();
        SyncAll(nodes, 2);
        a.CompactStep();
        SyncAll(nodes, 2);
        a.CompactStep();
        SyncAll(nodes, 2);
      }
    }
    // Drain the final generation as well so all retired writers from the last 5 rounds are reclaimed.
    for (int drain = 0; drain < 2; ++drain) {
      a.CompactStep();
      SyncAll(nodes, 2);
      a.CompactStep();
      SyncAll(nodes, 2);
      a.CompactStep();
      SyncAll(nodes, 2);
    }
    // 90 writers were created across 30 restart rounds, yet active writer count drops to <= 3 (0 for COUNTER)!
    for (Node* n : nodes) {
      std::string why;
      ASSERT_TRUE(n->obj->CheckInvariants(&why)) << CrdtTypeName(type) << ": " << why;
      size_t max_expected = (type == CrdtType::kCounter) ? 0u : 3u;
      EXPECT_LE(n->obj->ctx.WriterCount(), max_expected) << CrdtTypeName(type);
      EXPECT_LE(n->obj->tables.WriterCount(), max_expected) << CrdtTypeName(type);
      EXPECT_GE(n->obj->folded_gen, 5u) << CrdtTypeName(type);
      EXPECT_EQ(Hex(*n->obj), Hex(*a.obj)) << CrdtTypeName(type);
    }
    if (type == CrdtType::kCounter) {
      EXPECT_EQ(a.obj->CounterValue(), expected_counter);
    } else if (type == CrdtType::kMap) {
      std::string hits;
      ASSERT_TRUE(a.obj->MapFieldValue("hits", &hits));
      EXPECT_EQ(hits, Int128ToString(expected_counter));
    }
  }
}

TEST(CrdtPropertyTest, V2RandomizedCrossGenFoldingSatisfiesP1toP10) {
  // Exercises mixed folded_gen (0/1/2/3) with concurrent writes, CLEAR, MAP.DEL/SET,
  // failovers, partitions, P1-P4 lattice checks, P5-P6 delta equivalence, and P9-P10 convergence.
  const uint64_t seed = EnvU64("CRDT_PROPERTY_SEED", 20261221);
  const CrdtType types[] = {CrdtType::kCounter, CrdtType::kMap, CrdtType::kSet, CrdtType::kLww, CrdtType::kMvReg};
  uint64_t total_folds = 0, total_reclaimed = 0;
  for (uint64_t it = 0; it < 35; ++it) {
    std::mt19937_64 cfg(seed * 999983 + it);
    CrdtType type = types[it % 5];
    Sim sim(cfg(), type, 3, 1, /*auto_gc=*/true, /*drift_ms=*/200);
    // Run 4 waves: write + partial sync + partition/failover + stabilize & fold across generations.
    for (int wave = 0; wave < 4 && !sim.failed; ++wave) {
      for (int i = 0; i < 18 && !sim.failed; ++i) {
        int s = static_cast<int>(cfg() % 3);
        sim.LocalWrite(s);
        if (i % 3 == 0) sim.Sync(s, (s + 1) % 3);
        if (i % 5 == 0) sim.CheckLattice();
        if (i % 6 == 0) sim.CheckDeltaEquivalence(s, (s + 2) % 3);
      }
      // Stabilize replicas & sites so SafeCompact can advance & fold a full generation.
      for (int phase = 0; phase < 3 && !sim.failed; ++phase) {
        for (int s = 0; s < 3; ++s) {
          sim.ReplicationProgress(s);
          sim.ReplicationProgress(s);
          sim.ReplicationProgress(s);
        }
        for (int a = 0; a < 3; ++a) {
          for (int b = 0; b < 3; ++b) {
            if (a != b) sim.Sync(a, b);
          }
        }
        // Flush persisted snapshots to current write_gen so SafeCompact's history guard allows folding.
        for (int s = 0; s < 3; ++s) {
          for (int p = 0; p < 6; ++p) sim.LocalWrite(s);
          sim.ReplicationProgress(s);
          for (int a = 0; a < 3; ++a) {
            if (a != s) sim.Sync(s, a);
          }
        }
        sim.SafeCompact(wave % 3);
        sim.CheckLattice();
        sim.CheckNodes();
      }
    }
    if (!sim.failed) sim.Converge();
    ASSERT_FALSE(sim.failed) << "V2 fold iter=" << it << " type=" << CrdtTypeName(type) << "\n"
                             << sim.failure << "\nlast operations:\n"
                             << Tail(sim.log, 40);
    total_folds += sim.folds;
    total_reclaimed += sim.writers_reclaimed;
  }
  EXPECT_GT(total_folds, 20u);
  EXPECT_GT(total_reclaimed, 20u);
  std::printf("[ v2-fold ] seed=%llu folds=%llu reclaimed=%llu\n", static_cast<unsigned long long>(seed),
              static_cast<unsigned long long>(total_folds), static_cast<unsigned long long>(total_reclaimed));
}

}  // namespace
