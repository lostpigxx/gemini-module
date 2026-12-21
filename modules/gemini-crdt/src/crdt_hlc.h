#pragma once

#include <cstdint>

#include "crdt_types.h"

namespace gemini_crdt {

// Hybrid logical clock: t = (physical_ms << 16) | logical. The clock is process-wide and never
// persisted; uniqueness of dots comes from writers, the clock only orders concurrent LWW writes.
class HybridClock {
 public:
  static constexpr int kLogicalBits = 16;
  static constexpr uint64_t kLogicalMask = (uint64_t{1} << kLogicalBits) - 1;

  uint64_t Current() const { return hlc_; }
  void Reset(uint64_t v = 0) { hlc_ = v; }

  // Generates the next timestamp: max(hlc + 1, now_ms << 16). Returns false when no timestamp
  // <= 2^63 - 1 is left (only reachable with corrupted input or absurd wall clocks).
  bool Next(uint64_t now_ms, uint64_t* out);

  // Raises the clock to at least `t` without generating a timestamp. Used before a writer
  // allocates new events so that its events stay strictly increasing even if the object
  // already knows larger timestamps of the same writer.
  void AtLeast(uint64_t t) {
    if (t > hlc_) hlc_ = t;
  }

  // Receive rule: hlc = max(hlc, min(t_in, ((now_ms + drift_ms) << 16) | 0xFFFF)).
  // Returns true when t_in was clamped.
  bool Observe(uint64_t t_in, uint64_t now_ms, uint64_t drift_ms);

  static uint64_t PhysicalMs(uint64_t t) { return t >> kLogicalBits; }
  static uint64_t FromMs(uint64_t ms);

 private:
  uint64_t hlc_ = 0;
};

}  // namespace gemini_crdt
