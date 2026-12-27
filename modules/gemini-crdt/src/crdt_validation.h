#pragma once

#include <algorithm>
#include <vector>

#include "crdt_object.h"

namespace gemini_crdt::validation {

// The same generation bounds apply to local state and all three GMCD headers.
// A null result means the pair is valid. Diagnostic strings have static lifetime.
inline const char* GenerationError(uint64_t write_gen, uint64_t folded_gen) {
  if (write_gen > kMaxGeneration || folded_gen > kMaxGeneration) return "v2: generation exceeds kMaxGeneration";
  if (folded_gen > 0 && (folded_gen >= kMaxGeneration || write_gen < folded_gen + 1)) {
    return "v2: write_gen must be >= folded_gen + 1";
  }
  return nullptr;
}

// A null base denotes a complete state (STATE or full DELTA). A peer delta
// may also refer to its base, even for a folded reset.
inline bool Covered(const CausalContext& range, const CausalContext* base, const Dot& dot) {
  return range.Contains(dot) || (base && base->Contains(dot));
}

// A local event has an explicit but empty base. Merge checks its observations
// against the receiving replica. Its own events still have to be in range.
inline bool ValidObservation(const CrdtState& st, const CausalContext* base, const Dot& dot) {
  return (base && base->Empty()) || Covered(st.ctx, base, dot);
}

// Only a folded reset can use the base for its event dot. Ordinary reset
// events and slot updates must be present in the transmitted range itself.
inline bool CheckCounterDomain(const CrdtState& st, const CausalContext* base, const CounterState& c) {
  if (c.folded.active) {
    if (st.folded_gen == 0) return false;
    if (c.folded.reset_gen > 0) {
      // The wire format omits the magnitude on reset. An in-memory reset must also be zero.
      if (c.folded.reset_gen != st.folded_gen || c.folded.value != 0) return false;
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

// Store dots usually arrive in order from the reverse index. The invariant
// checker may also receive a register whose entries are out of order.
inline void SortStoreDots(std::vector<Dot>& store) {
  if (!std::is_sorted(store.begin(), store.end())) std::sort(store.begin(), store.end());
}

// I2 requires each observed removal to be absent from the live store.
// Decoders can use their validated indexes. Diagnostics must not assume order.
// Only complete states have a GC floor. The event itself always belongs to ctx.
template <class Contains>
const char* TombstoneError(const CrdtState& st, const CausalContext* base, Contains stored) {
  const bool check_floor = !base && !st.gc_floor.Empty();
  for (const auto& [event, removed] : st.tombstones) {
    if (!st.ctx.Contains(event)) return "tombstone event outside context";
    if (check_floor && st.gc_floor.Contains(event)) return "tombstone below gc floor";
    for (const Dot& dot : removed) {
      if (!ValidObservation(st, base, dot)) return "I2: removed dot outside context";
      if (stored(dot)) return "I2: removed dot still stored";
    }
  }
  return nullptr;
}

}  // namespace gemini_crdt::validation
