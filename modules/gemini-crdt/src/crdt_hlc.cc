#include "crdt_hlc.h"

namespace gemini_crdt {

uint64_t HybridClock::FromMs(uint64_t ms) {
  // Wall-clock values above 2^47 ms (year ~6400) saturate at the largest legal timestamp.
  if (ms > (kMaxTimestamp >> kLogicalBits)) return kMaxTimestamp & ~kLogicalMask;
  return ms << kLogicalBits;
}

bool HybridClock::Next(uint64_t now_ms, uint64_t* out) {
  if (hlc_ >= kMaxTimestamp) return false;
  uint64_t t = hlc_ + 1;
  uint64_t phys = FromMs(now_ms);
  if (phys > t) t = phys;
  if (t > kMaxTimestamp) return false;
  hlc_ = t;
  *out = t;
  return true;
}

bool HybridClock::Observe(uint64_t t_in, uint64_t now_ms, uint64_t drift_ms) {
  uint64_t limit_ms = (drift_ms > UINT64_MAX - now_ms) ? UINT64_MAX : now_ms + drift_ms;
  uint64_t limit = FromMs(limit_ms) | kLogicalMask;
  if (limit > kMaxTimestamp) limit = kMaxTimestamp;
  bool clamped = false;
  uint64_t v = t_in;
  if (v > limit) {
    v = limit;
    clamped = true;
  }
  if (v > hlc_) hlc_ = v;
  return clamped;
}

}  // namespace gemini_crdt
