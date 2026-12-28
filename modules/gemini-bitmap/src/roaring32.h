#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "bitmap_container.h"

namespace gemini_bitmap {

using DefragAllocFn = void* (*)(void* ctx, void* ptr);
using DefragShouldStopFn = bool (*)(void* ctx);

// Galloping lower_bound over sorted index range [start, count) using a 64-bit step
// so step doubling never wraps around when count > 2^31.
template <class KeyAtFn, class KeyT>
inline uint32_t GallopLowerBoundIndex(uint32_t start, uint32_t count, KeyT target, KeyAtFn key_at) {
  if (start >= count || key_at(start) >= target) return start;
  uint64_t lo = start;
  uint64_t step = 1;
  uint64_t hi = lo + step;
  while (hi < count && key_at(static_cast<uint32_t>(hi)) < target) {
    lo = hi;
    step <<= 1;
    hi = (step > static_cast<uint64_t>(count) - lo) ? static_cast<uint64_t>(count) : (lo + step);
  }
  if (hi > count) hi = count;
  while (lo < hi) {
    uint64_t mid = lo + ((hi - lo) >> 1);
    if (key_at(static_cast<uint32_t>(mid)) < target) lo = mid + 1;
    else hi = mid;
  }
  return static_cast<uint32_t>(lo);
}

struct Roaring32Stats {
  uint64_t n_array = 0;
  uint64_t n_bitset = 0;
  uint64_t n_run = 0;
};

// 32-bit Roaring Bitmap: sorted (uint16_t high16 -> Container) table.
class Roaring32 {
 public:
  Roaring32() = default;
  ~Roaring32() { Clear(); }

  Roaring32(const Roaring32&) = delete;
  Roaring32& operator=(const Roaring32&) = delete;

  Roaring32(Roaring32&& other) noexcept;
  Roaring32& operator=(Roaring32&& other) noexcept;

  void Clear();
  Roaring32 Clone() const;

  bool Empty() const { return size_ == 0; }
  uint32_t NumContainers() const { return size_; }
  uint64_t Cardinality() const { return card_; }

  uint16_t KeyAt(uint32_t idx) const { return keys_[idx]; }
  const Container& ContainerAt(uint32_t idx) const { return containers_[idx]; }
  Container& ContainerAt(uint32_t idx) { return containers_[idx]; }

  // Direct append for bulk construction (caller guarantees strictly increasing keys & non-empty c).
  void AppendContainer(uint16_t key, Container&& c);
  void Reserve(uint32_t cap);
  // In-place intersection `this = a & b`, reusing existing key/container arrays and BitsetContainer
  // buffers when non-aliased (safely computes into a temporary when `this` aliases `a` or `b`).
  void AssignAnd(const Roaring32& a, const Roaring32& b);

  // Sorted unique offsets belonging to this shard.
  void FlipSorted(const uint64_t* begin, const uint64_t* end);

  // Mutations
  bool Add(uint32_t x);
  bool Remove(uint32_t x);
  bool Flip(uint32_t x);
  uint64_t AddRange(uint32_t start, uint32_t end);
  uint64_t RemoveRange(uint32_t start, uint32_t end);
  int64_t FlipRange(uint32_t start, uint32_t end);

  // Queries
  bool Contains(uint32_t x) const;
  uint64_t RangeCardinality(uint32_t start, uint32_t end) const;
  uint32_t Min() const;
  uint32_t Max() const;
  uint64_t Rank(uint32_t x) const;
  uint32_t Select(uint64_t rank) const;
  bool Next(uint32_t x, uint32_t* out) const;
  bool Prev(uint32_t x, uint32_t* out) const;

  void CollectRange(uint32_t start, uint32_t end, uint64_t high_base, bool rev,
                    uint64_t* skip, uint64_t limit, std::vector<uint64_t>* out) const;

  bool Optimize();
  size_t ChildMemoryUsage() const;
  size_t MemoryUsage() const;
  void AccumulateStats(Roaring32Stats* stats) const;
  void Defrag(DefragAllocFn fn, void* ctx);
  // Incremental defragmentation starting at container key >= start_key.
  // Returns true if this shard completed, false if yielded early (*next_key set to resume key).
  bool DefragStep(DefragAllocFn fn, DefragShouldStopFn should_stop, void* ctx, bool defrag_headers,
                  uint16_t start_key, uint16_t* next_key, uint32_t* work_count);

 private:
  template <class Visit>
  void MergeContainers(Visit visit);
  void UpdateRange(uint32_t start, uint32_t end, bool flip);
  uint32_t FindKey(uint16_t key) const;
  void EnsureCap(uint32_t needed);
  void InsertAt(uint32_t idx, uint16_t key, Container&& c);

  uint16_t* keys_ = nullptr;
  Container* containers_ = nullptr;
  uint32_t size_ = 0;
  uint32_t capacity_ = 0;
  uint64_t card_ = 0;
};

// Binary 32-bit Roaring operations
Roaring32 Roaring32And(const Roaring32& a, const Roaring32& b);
Roaring32 Roaring32Or(const Roaring32& a, const Roaring32& b);
Roaring32 Roaring32Xor(const Roaring32& a, const Roaring32& b);
Roaring32 Roaring32AndNot(const Roaring32& a, const Roaring32& b);

uint64_t Roaring32AndCard(const Roaring32& a, const Roaring32& b);
uint64_t Roaring32OrCard(const Roaring32& a, const Roaring32& b);
uint64_t Roaring32XorCard(const Roaring32& a, const Roaring32& b);
uint64_t Roaring32AndNotCard(const Roaring32& a, const Roaring32& b);
bool Roaring32Intersects(const Roaring32& a, const Roaring32& b);
bool Roaring32IsSubset(const Roaring32& a, const Roaring32& b);

}  // namespace gemini_bitmap
