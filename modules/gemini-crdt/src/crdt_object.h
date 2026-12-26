#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "crdt_context.h"
#include "crdt_hlc.h"
#include "crdt_types.h"
#include "gemini_alloc.h"

namespace gemini_crdt {

// ---------------------------------------------------------------------------
// Site and writer tables
// ---------------------------------------------------------------------------

// Interned site names and writer identities. Indices are local to the owning object or message;
// encodings remap them to the canonical order (sites by name, writers by (site name, wid)).
class WriterTable {
 public:
  size_t SiteCount() const { return sites_.size(); }
  size_t WriterCount() const { return writers_.size(); }
  std::string_view SiteName(uint32_t site) const { return std::string_view(sites_[site].data(), sites_[site].size()); }
  const WriterId& Writer(uint32_t w) const { return writers_[w]; }
  std::string_view WriterSite(uint32_t w) const { return SiteName(writers_[w].site); }

  int64_t FindSite(std::string_view name) const;
  int64_t FindWriter(std::string_view site, uint64_t gen, uint64_t wid) const;
  uint32_t InternSite(std::string_view name);
  uint32_t InternWriter(std::string_view site, uint64_t gen, uint64_t wid);

  // Canonical writer order: (site name bytes, gen, wid).
  int CompareWriters(uint32_t a, uint32_t b) const;
  // Canonical dot order: (writer canonical order, t).
  bool CanonDotLess(const Dot& a, const Dot& b) const;
  // LWW total order: (t, site name bytes, gen, wid).
  bool LwwLess(const Dot& a, const Dot& b) const;

  void Clear();
  size_t MemoryUsage() const;
  void Defrag(DefragAllocFn fn, void* ctx) noexcept;

 private:
  struct WriterKey {
    uint32_t site = 0;
    uint64_t gen = 0;
    uint64_t wid = 0;
    bool operator<(const WriterKey& o) const {
      if (site != o.site) return site < o.site;
      if (gen != o.gen) return gen < o.gen;
      return wid < o.wid;
    }
  };
  RmVector<RmString> sites_;
  RmVector<WriterId> writers_;
  RmMap<RmString, uint32_t, std::less<>> site_index_;
  RmMap<WriterKey, uint32_t> writer_index_;
};

// ---------------------------------------------------------------------------
// Payload structures
// ---------------------------------------------------------------------------

struct RegEntry {
  Dot dot;
  RmString value;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { value.Defrag(fn, ctx); }
};

// Accumulated increments of one writer: positive sum, negative sum, event count, latest event.
struct CounterSlot {
  uint64_t p = 0;
  uint64_t n = 0;
  uint64_t k = 0;
  uint64_t t = 0;

  bool operator==(const CounterSlot& o) const { return p == o.p && n == o.n && k == o.k && t == o.t; }
};

// Offset written by an observed reset: the slot as observed (bp, bn, bk at obs_t) and the reset event.
struct CounterBase {
  uint64_t bp = 0;
  uint64_t bn = 0;
  uint64_t bk = 0;
  uint64_t obs_t = 0;
  Dot rdot;

  bool operator==(const CounterBase& o) const {
    return bp == o.bp && bn == o.bn && bk == o.bk && obs_t == o.obs_t && rdot == o.rdot;
  }
};

// Deterministic folded baseline of all counter writers with gen < folded_gen.
// `active` preserves Map counter field visibility even when the folded sum happens to equal 0.
struct FoldedCounter {
  bool active = false;
  Int128 value = 0;
  uint64_t reset_gen = 0;  // > 0 iff cleared by a reset event at gen >= folded_gen; 0 = live
  Dot rdot;                // canonical tie-breaker when reset_gen > 0

  bool Live() const { return active && reset_gen == 0; }
  bool operator==(const FoldedCounter& o) const {
    return active == o.active && value == o.value && reset_gen == o.reset_gen && (reset_gen == 0 || rdot == o.rdot);
  }
  bool operator!=(const FoldedCounter& o) const { return !(*this == o); }
};

struct CounterState {
  FoldedCounter folded;
  RmMap<uint32_t, CounterSlot> slots;  // writer -> slot
  RmMap<uint32_t, CounterBase> bases;  // writer -> reset offset

  bool Empty() const { return !folded.active && slots.empty() && bases.empty(); }
  // Sum of contributions (signed 128-bit).
  Int128 Value() const;
  // Sum over writers of (k - bk) after per-writer truncation plus folded live flag; > 0 means visible.
  uint64_t LiveEvents() const;
  // True when the slot of `writer` has a contribution not yet covered by a reset.
  bool SlotLive(uint32_t writer, const CounterSlot& s) const;
  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    slots.Defrag(fn, ctx);
    bases.Defrag(fn, ctx);
  }
};

using DotList = RmSmallVec<Dot, 1>;

struct SetState {
  RmMap<RmString, DotList, std::less<>> members;  // member -> live dots (sorted by local Dot)
  RmMap<Dot, RmString> by_dot;                    // dot -> member name (value-owned for safe defrag)

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    members.Defrag(fn, ctx);
    by_dot.Defrag(fn, ctx);
  }
};

struct RegisterState {
  RmVector<RegEntry> entries;  // sorted by local Dot

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { entries.Defrag(fn, ctx); }
};

struct FieldState {
  RmVector<RegEntry> regs;  // sorted by local Dot
  CounterState counter;

  bool Empty() const { return regs.empty() && counter.Empty(); }
  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    regs.Defrag(fn, ctx);
    counter.Defrag(fn, ctx);
  }
};

struct MapState {
  RmMap<RmString, FieldState, std::less<>> fields;
  RmMap<Dot, RmString> by_dot;  // register entries only (value-owned for safe defrag)

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    fields.Defrag(fn, ctx);
    by_dot.Defrag(fn, ctx);
  }
};

using Payload = std::variant<std::monostate, CounterState, SetState, RegisterState, MapState>;

struct PeerEntry {
  CausalContext ctx;
  uint64_t write_gen = 0;

  bool Empty() const { return ctx.Empty() && write_gen == 0; }
  void Defrag(DefragAllocFn fn, void* ctx_ptr) noexcept { ctx.Defrag(fn, ctx_ptr); }
};

using TombstoneMap = RmMap<Dot, DotList>;    // r -> D_r (D_r sorted by local Dot)
using PeerMap = RmMap<uint32_t, PeerEntry>;  // site -> context lower bound + known write_gen

// ---------------------------------------------------------------------------
// State shared by objects and deltas
// ---------------------------------------------------------------------------

struct Delta;
struct ContextMsg;

struct MergeStats {
  bool changed = false;
  bool data_changed = false;  // true when payload, ctx, tombstones or gc_floor changed (not peers alone)
  uint64_t dot_conflicts = 0;
};

struct CrdtState {
  CrdtType type = CrdtType::kNone;
  uint64_t write_gen = 0;   // minimum generation for new local writers (monotonic max)
  uint64_t folded_gen = 0;  // all writers with gen < folded_gen have been folded (<= write_gen)
  WriterTable tables;
  CausalContext ctx;       // object: known dots; delta: range
  CausalContext gc_floor;  // object: collected events; delta: only for FULL
  PeerMap peers;
  TombstoneMap tombstones;
  Payload payload;

  CrdtState() = default;
  CrdtState(const CrdtState&) = delete;
  CrdtState& operator=(const CrdtState&) = delete;
  CrdtState(CrdtState&&) = default;
  CrdtState& operator=(CrdtState&&) = default;

  // Resets the payload to an empty structure of `type`.
  void InitPayload(CrdtType t);
  // Deep copy of state and payload (including value-owned dot indexes).
  void CopyFrom(const CrdtState& o);

  CounterState* Counter() { return std::get_if<CounterState>(&payload); }
  const CounterState* Counter() const { return std::get_if<CounterState>(&payload); }
  SetState* Set() { return std::get_if<SetState>(&payload); }
  const SetState* Set() const { return std::get_if<SetState>(&payload); }
  RegisterState* Reg() { return std::get_if<RegisterState>(&payload); }
  const RegisterState* Reg() const { return std::get_if<RegisterState>(&payload); }
  MapState* Map() { return std::get_if<MapState>(&payload); }
  const MapState* Map() const { return std::get_if<MapState>(&payload); }

  // Payload mutation helpers that keep the dot indexes consistent.
  bool HasStoreDot(const Dot& d) const;
  bool RemoveStoreDot(const Dot& d);
  void AddSetDot(std::string_view member, const Dot& d);
  void AddRegEntry(const Dot& d, std::string_view value);
  void AddMapRegEntry(std::string_view field, const Dot& d, std::string_view value);
  // Collects all dot-store dots (set dots, register dots, map register dots).
  void CollectStoreDots(std::vector<Dot>* out) const;
  // Collects dot-store dots of `writer` with lo < t <= hi.
  void CollectStoreDotsInRange(uint32_t writer, uint64_t lo, uint64_t hi, std::vector<Dot>* out) const;
  void RebuildIndexes();
  void EraseEmptyFields();

  // Merges delta `d` (indices in d.st.tables) into this state; see design section 4.3.
  // Atomic: on any error the state is unchanged.
  // If `remap_out` is non-null and writer tables are compacted, writes old_writer -> new_writer (or kDropWriter).
  CrdtErr Merge(const Delta& d, MergeStats* stats, std::vector<uint32_t>* remap_out = nullptr);

  // Extracts the delta for requester context `cq` (nullptr = empty context); design section 4.2.
  CrdtErr ExtractDelta(const ContextMsg* cq, std::string_view origin_site, Delta* out) const;

  // Maps a context message into this state's writer index space, dropping unknown writers.
  CausalContext ToLocal(const ContextMsg& msg) const;

  // Tombstone collection (design section 5).
  CausalContext StablePoint(std::string_view self_site) const;
  bool HasTombstoneIn(const CausalContext& c) const;
  // gc_floor |= (floor & ctx); removes tombstones r in gc_floor. Returns the number removed.
  size_t ApplyFloor(const CausalContext& floor, CausalContext* effective, bool* changed);
  // Watermark protection: when tombstones.size() exceeds `max_tombstones` (> 0), advances gc_floor
  // over the oldest tombstones to compact down to max_tombstones / 2. Returns the number removed.
  size_t CompactTombstones(size_t max_tombstones, CausalContext* effective, bool* changed);

  // Writer reclamation via Two-Phase Generation Folding (GMCD v2 RFC).
  static constexpr uint32_t kDropWriter = CausalContext::kDropWriter;
  // Rebuilds `tables` to drop unreferenced writers/sites and remaps all internal indices.
  // If `remap_out` is non-null, writes old_writer -> new_writer (or kDropWriter).
  size_t CompactTables(std::vector<uint32_t>* remap_out = nullptr);
  // True when `peers` contains at least one site other than `self_site`.
  bool HasOtherPeer(std::string_view self_site) const;
  // True when all members report write_gen >= min_peer_gen and every writer in ctx with gen <= stable_max_gen
  // is fully covered by StablePoint(self_site).
  bool GenerationStable(std::string_view self_site, uint64_t min_peer_gen, uint64_t stable_max_gen) const;
  // Minimum write_gen across this object and all known remote members (0 if any member has no peer entry).
  uint64_t MinMemberWriteGen(std::string_view self_site) const;
  // Count of writers currently in ctx with gen == g.
  size_t WritersInGen(uint64_t g) const;
  // Count of writers currently in ctx with gen < g that have no live store/tombstone/counter references.
  size_t ReclaimableWritersBelow(uint64_t g) const;
  // Deterministic state transitions (replicated via CRDT.COMPACT key ADVANCE/FOLD).
  bool ApplyAdvance(uint64_t new_write_gen);
  // Folds all generations < target_folded_gen: merges live counter slots into FoldedCounter, drops dead
  // writers with gen < target_folded_gen from ctx/gc_floor/peers/tables. Returns writers reclaimed.
  size_t ApplyFold(uint64_t target_folded_gen, bool* changed, std::vector<uint32_t>* remap_out = nullptr);

  // Reads.
  Int128 CounterValue() const;
  bool LwwValue(std::string_view* out) const;
  void MvValues(std::vector<std::string_view>* out) const;
  bool MapFieldVisible(const FieldState& f) const;
  // Visible value of a field: LWW register value, else the counter value as decimal.
  bool MapFieldValue(std::string_view field, std::string* out) const;
  void MapVisible(std::vector<std::pair<std::string_view, std::string>>* out) const;
  size_t MapVisibleCount() const;
  size_t SetCard() const;

  // Statistics for CRDT.INFO.
  size_t ValuesCount() const;
  size_t EntriesCount() const;
  size_t MemoryUsage() const;
  uint64_t MaxTimestamp() const;
  void Defrag(DefragAllocFn fn, void* ctx) noexcept;

  // Validates internal invariants I1/I2 and index consistency (tests and fuzzing).
  bool CheckInvariants(std::string* why) const;
};

// A decoded or extracted delta. `st.ctx` is the range; `base` is the requester context the delta
// was computed against; `origin` is the source site index in `st.tables` (-1 when absent).
struct Delta {
  CrdtState st;
  CausalContext base;
  int64_t origin = -1;
  bool full = false;
};

// A decoded CONTEXT message.
struct ContextMsg {
  uint64_t write_gen = 0;
  uint64_t folded_gen = 0;
  WriterTable tables;
  CausalContext ctx;
};

// ---------------------------------------------------------------------------
// Objects (one per key)
// ---------------------------------------------------------------------------

// Environment of a local write, supplied by the command layer.
struct LocalEnv {
  std::string_view site;            // configured site-id, non-empty
  uint64_t epoch = 0;               // current primary epoch
  uint64_t now_ms = 0;              // wall clock
  uint64_t min_write_gen = 0;       // remembered write_gen floor (survives DEL + restart/eviction)
  uint64_t required_folded_gen = 0; // remembered multi-site folded_gen floor before DEL
  HybridClock* clock = nullptr;
  std::function<uint64_t()> random_wid;
};

struct LocalResult {
  bool has_event = false;   // an event delta was produced and applied
  bool new_writer = false;  // a writer was created for this object
  uint32_t events = 0;      // number of events
  int64_t count = 0;        // command-specific count reply
  Int128 value = 0;       // counter value reply
  MergeStats merge;
};

struct OwnWriter {
  bool valid = false;
  uint32_t writer = 0;
  uint64_t epoch = 0;
};

// Local-only recovery obligation for a key recreated or restored after a local DEL.
// Never encoded on the wire, replicated, or included in StateDigest.
struct RecoveryObligation {
  uint64_t required_folded_gen = 0;
  RmVector<RmString> required_peers;  // sorted, deduplicated site names

  bool Active() const { return !required_peers.empty(); }
  void Clear() {
    required_folded_gen = 0;
    required_peers.clear();
  }
  void MergeFrom(uint64_t fg, const std::set<std::string>& peers) {
    if (fg > required_folded_gen) required_folded_gen = fg;
    for (const std::string& p : peers) {
      auto it = std::lower_bound(required_peers.begin(), required_peers.end(), std::string_view(p));
      if (it == required_peers.end() || *it != p) {
        required_peers.insert(it, RmString(p.data(), p.size()));
      }
    }
  }
  std::set<std::string> PeersToStdSet() const {
    std::set<std::string> out;
    for (const RmString& p : required_peers) out.emplace(p.data(), p.size());
    return out;
  }
  void Defrag(DefragAllocFn fn, void* ctx) noexcept { required_peers.Defrag(fn, ctx); }
};

class CrdtObject : public CrdtState {
 public:
  uint64_t binding = 0;
  OwnWriter own;                // memory only: never encoded, replicated, digested or copied
  RecoveryObligation recovery;  // memory only: survives unrelated cache evictions while key is alive

  CrdtObject() = default;
  explicit CrdtObject(CrdtType t) {
    type = t;
    InitPayload(t);
  }

  // Deep copy for copy2: keeps binding, drops `own`.
  void CloneInto(CrdtObject* out) const;

  // Merges an external delta (CRDT.MERGE). Rejects deltas that attempt to introduce unknown dots
  // for this object's currently active local writer (`own` in `current_epoch`) before delegating
  // to CrdtState::Merge. Atomic: on any error the state is unchanged.
  CrdtErr MergeExternal(const Delta& d, uint64_t current_epoch, MergeStats* stats);

  // Wrapper around CrdtState::ApplyFold that also remaps `own.writer` when tables are compacted.
  size_t FoldGeneration(uint64_t target_folded_gen, bool* changed);

  // Local writes. Each builds the event delta into `delta` (with its own tables) and applies it
  // through Merge. When no event is produced, `delta` is left empty and result.has_event is false.
  CrdtErr CounterIncr(const LocalEnv& env, uint64_t pos, uint64_t neg, Delta* delta, LocalResult* res);
  CrdtErr SetAdd(const LocalEnv& env, const std::vector<std::string_view>& members, Delta* delta, LocalResult* res);
  CrdtErr SetRem(const LocalEnv& env, const std::vector<std::string_view>& members, Delta* delta, LocalResult* res);
  CrdtErr RegSet(const LocalEnv& env, std::string_view value, Delta* delta, LocalResult* res);
  CrdtErr MapSet(const LocalEnv& env, const std::vector<std::pair<std::string_view, std::string_view>>& fv,
                 Delta* delta, LocalResult* res);
  CrdtErr MapDel(const LocalEnv& env, const std::vector<std::string_view>& fields, Delta* delta, LocalResult* res);
  CrdtErr MapIncr(const LocalEnv& env, std::string_view field, uint64_t pos, uint64_t neg, Delta* delta,
                  LocalResult* res);
  CrdtErr Clear(const LocalEnv& env, Delta* delta, LocalResult* res);

  size_t MemoryUsage() const {
    size_t n = CrdtState::MemoryUsage() + sizeof(binding) + sizeof(own) + sizeof(recovery) +
               recovery.required_peers.HeapBytes();
    for (const RmString& p : recovery.required_peers) n += p.HeapBytes();
    return n;
  }
  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    CrdtState::Defrag(fn, ctx);
    recovery.Defrag(fn, ctx);
  }
};

// Formats a signed 128-bit integer in decimal.
std::string Int128ToString(Int128 v);
// True when v fits in int64.
inline bool FitsInt64(Int128 v) {
  return v >= static_cast<Int128>(INT64_MIN) && v <= static_cast<Int128>(INT64_MAX);
}

}  // namespace gemini_crdt

GEMINI_TRIVIALLY_RELOCATABLE(::gemini_crdt::WriterTable);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_crdt::RegEntry);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_crdt::CounterState);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_crdt::SetState);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_crdt::RegisterState);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_crdt::FieldState);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_crdt::MapState);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_crdt::PeerEntry);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_crdt::RecoveryObligation);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_crdt::CrdtState);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_crdt::CrdtObject);
