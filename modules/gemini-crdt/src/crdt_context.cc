#include "crdt_context.h"

#include <algorithm>

namespace gemini_crdt {

namespace {

// Appends (lo, hi] to a list whose last interval ends at or before lo, merging when adjacent/overlapping.
void AppendNormalized(IntervalList* out, uint64_t lo, uint64_t hi) {
  if (!out->empty() && lo <= out->back().hi) {
    if (hi > out->back().hi) out->back().hi = hi;
    return;
  }
  out->push_back(Interval{lo, hi});
}

}  // namespace

size_t CausalContext::IntervalCount() const {
  size_t n = 0;
  for (const auto& [w, list] : m_) n += list.size();
  return n;
}

const IntervalList* CausalContext::Find(uint32_t writer) const {
  auto it = m_.find(writer);
  return it == m_.end() ? nullptr : &it->second;
}

bool CausalContext::ListContains(const IntervalList& a, uint64_t t) {
  // First interval with hi >= t.
  auto it = std::lower_bound(a.begin(), a.end(), t, [](const Interval& iv, uint64_t v) { return iv.hi < v; });
  return it != a.end() && it->lo < t;
}

bool CausalContext::Contains(uint32_t writer, uint64_t t) const {
  auto it = m_.find(writer);
  if (it == m_.end()) return false;
  return ListContains(it->second, t);
}

uint64_t CausalContext::MaxKnown(uint32_t writer) const {
  auto it = m_.find(writer);
  if (it == m_.end() || it->second.empty()) return 0;
  return it->second.back().hi;
}

IntervalList CausalContext::UnionLists(const IntervalList& a, const IntervalList& b) {
  IntervalList out;
  out.reserve(a.size() + b.size());
  size_t i = 0, j = 0;
  while (i < a.size() || j < b.size()) {
    const Interval* next;
    if (j >= b.size() || (i < a.size() && a[i].lo <= b[j].lo)) {
      next = &a[i++];
    } else {
      next = &b[j++];
    }
    AppendNormalized(&out, next->lo, next->hi);
  }
  return out;
}

IntervalList CausalContext::IntersectLists(const IntervalList& a, const IntervalList& b) {
  IntervalList out;
  size_t i = 0, j = 0;
  while (i < a.size() && j < b.size()) {
    uint64_t lo = std::max(a[i].lo, b[j].lo);
    uint64_t hi = std::min(a[i].hi, b[j].hi);
    if (lo < hi) AppendNormalized(&out, lo, hi);
    if (a[i].hi < b[j].hi) {
      ++i;
    } else {
      ++j;
    }
  }
  return out;
}

IntervalList CausalContext::SubtractLists(const IntervalList& a, const IntervalList& b) {
  IntervalList out;
  size_t j = 0;
  for (const Interval& iv : a) {
    uint64_t cur = iv.lo;
    while (j < b.size() && b[j].hi <= cur) ++j;
    size_t k = j;
    while (cur < iv.hi) {
      if (k >= b.size() || b[k].lo >= iv.hi) {
        AppendNormalized(&out, cur, iv.hi);
        break;
      }
      if (b[k].lo > cur) AppendNormalized(&out, cur, b[k].lo);
      if (b[k].hi >= iv.hi) break;
      cur = b[k].hi;
      ++k;
    }
  }
  return out;
}

bool CausalContext::ListIncludes(const IntervalList& a, const IntervalList& b) {
  size_t i = 0;
  for (const Interval& iv : b) {
    while (i < a.size() && a[i].hi < iv.hi) ++i;
    if (i >= a.size()) return false;
    if (a[i].lo > iv.lo) return false;
  }
  return true;
}

bool CausalContext::AddRange(uint32_t writer, uint64_t lo, uint64_t hi) {
  if (lo >= hi) return false;
  auto& list = m_[writer];
  // Fast paths: appending after, or extending, the last interval (every local event).
  if (list.empty() || lo > list.back().hi) {
    list.push_back(Interval{lo, hi});
    return true;
  }
  if (lo >= list.back().lo) {
    if (hi <= list.back().hi) return false;
    list.back().hi = hi;
    return true;
  }
  IntervalList single;
  single.push_back(Interval{lo, hi});
  IntervalList merged = UnionLists(list, single);
  if (merged == list) return false;
  list = std::move(merged);
  return true;
}

bool CausalContext::UnionWith(const CausalContext& o) {
  bool changed = false;
  for (const auto& [w, list] : o.m_) {
    if (list.empty()) continue;
    auto it = m_.find(w);
    if (it == m_.end()) {
      m_.emplace(w, list);
      changed = true;
      continue;
    }
    if (ListIncludes(it->second, list)) continue;
    it->second = UnionLists(it->second, list);
    changed = true;
  }
  return changed;
}

CausalContext CausalContext::Intersect(const CausalContext& o) const {
  CausalContext out;
  for (const auto& [w, list] : m_) {
    auto it = o.m_.find(w);
    if (it == o.m_.end()) continue;
    IntervalList x = IntersectLists(list, it->second);
    if (!x.empty()) out.m_.emplace(w, std::move(x));
  }
  return out;
}

CausalContext CausalContext::Subtract(const CausalContext& o) const {
  CausalContext out;
  for (const auto& [w, list] : m_) {
    auto it = o.m_.find(w);
    if (it == o.m_.end()) {
      out.m_.emplace(w, list);
      continue;
    }
    IntervalList x = SubtractLists(list, it->second);
    if (!x.empty()) out.m_.emplace(w, std::move(x));
  }
  return out;
}

bool CausalContext::Includes(const CausalContext& o) const {
  for (const auto& [w, list] : o.m_) {
    if (list.empty()) continue;
    auto it = m_.find(w);
    if (it == m_.end()) return false;
    if (!ListIncludes(it->second, list)) return false;
  }
  return true;
}

CausalContext CausalContext::Remapped(const std::vector<uint32_t>& map) const {
  CausalContext out;
  for (const auto& [w, list] : m_) {
    if (w >= map.size() || map[w] == kDropWriter) continue;
    uint32_t nw = map[w];
    auto it = out.m_.find(nw);
    if (it == out.m_.end()) {
      out.m_.emplace(nw, list);
    } else {
      it->second = UnionLists(it->second, list);
    }
  }
  return out;
}

size_t CausalContext::MemoryUsage() const {
  size_t n = sizeof(*this);
  for (const auto& [w, list] : m_) {
    n += 48 + sizeof(list) + list.capacity() * sizeof(Interval);
  }
  return n;
}

}  // namespace gemini_crdt
