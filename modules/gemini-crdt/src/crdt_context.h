#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "crdt_types.h"
#include "gemini_alloc.h"

namespace gemini_crdt {

// Half-open interval (lo, hi] of timestamps of one writer. Invariant: lo < hi.
struct Interval {
  uint64_t lo = 0;
  uint64_t hi = 0;

  bool operator==(const Interval& o) const { return lo == o.lo && hi == o.hi; }
  bool operator!=(const Interval& o) const { return !(*this == o); }
};

using IntervalList = RmSmallVec<Interval, 1>;

// Causal context: for each writer an ordered list of disjoint, non-adjacent intervals.
// Writer indices refer to the table of the object or message that owns the context.
class CausalContext {
 public:
  using WriterMap = RmMap<uint32_t, IntervalList>;

  bool Empty() const { return m_.empty(); }
  void Clear() { m_.clear(); }
  size_t WriterCount() const { return m_.size(); }
  size_t IntervalCount() const;
  const WriterMap& Writers() const { return m_; }
  const IntervalList* Find(uint32_t writer) const;

  bool Contains(uint32_t writer, uint64_t t) const;
  bool Contains(const Dot& d) const { return Contains(d.writer, d.t); }
  // Largest known timestamp of `writer`, 0 when the writer is unknown.
  uint64_t MaxKnown(uint32_t writer) const;

  // Adds (lo, hi]; returns true when the context changed. Requires lo < hi.
  bool AddRange(uint32_t writer, uint64_t lo, uint64_t hi);
  bool AddDot(const Dot& d) { return AddRange(d.writer, d.t - 1, d.t); }
  bool UnionWith(const CausalContext& o);
  bool EraseWriter(uint32_t writer) { return m_.erase(writer) != 0; }
  // Appends a canonical interval list for a writer that is not yet present (decoder fast path).
  void SetWriterList(uint32_t writer, IntervalList list) { m_[writer] = std::move(list); }

  CausalContext Intersect(const CausalContext& o) const;
  CausalContext Subtract(const CausalContext& o) const;
  // True when `o` is a subset of this context.
  bool Includes(const CausalContext& o) const;

  // Rewrites writer indices through `map` (old index -> new index). Entries mapped to
  // kDropWriter are removed. The result is re-normalized.
  static constexpr uint32_t kDropWriter = 0xFFFFFFFFu;
  CausalContext Remapped(const std::vector<uint32_t>& map) const;

  size_t MemoryUsage() const;
  void Defrag(DefragAllocFn fn, void* ctx) noexcept { m_.Defrag(fn, ctx); }

  bool operator==(const CausalContext& o) const { return m_ == o.m_; }
  bool operator!=(const CausalContext& o) const { return !(*this == o); }

  // Interval-list helpers shared with the core (all inputs/outputs canonical).
  static IntervalList UnionLists(const IntervalList& a, const IntervalList& b);
  static IntervalList IntersectLists(const IntervalList& a, const IntervalList& b);
  static IntervalList SubtractLists(const IntervalList& a, const IntervalList& b);
  static bool ListIncludes(const IntervalList& a, const IntervalList& b);
  static bool ListContains(const IntervalList& a, uint64_t t);

 private:
  WriterMap m_;
};

}  // namespace gemini_crdt

GEMINI_TRIVIALLY_RELOCATABLE(::gemini_crdt::CausalContext);
