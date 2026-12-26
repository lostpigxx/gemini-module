#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "roaring32.h"

namespace gemini_bitmap {

struct BitmapStat {
  uint64_t cardinality = 0;
  uint32_t bit_width = 32;  // 32 or 64
  uint64_t num_shards = 0;
  uint64_t containers_array = 0;
  uint64_t containers_bitset = 0;
  uint64_t containers_run = 0;
  size_t memory_bytes = 0;
  bool has_min_max = false;
  uint64_t min_val = 0;
  uint64_t max_val = 0;
};

// Pure unsigned half-open upper bound for reverse iteration over sorted keys.
// Given lower_bound index `lb_idx` in [0, count] and whether `lb_idx` is an exact match,
// returns `end` in [0, count] so reverse iteration visits `end - 1` down to `0` without signed narrowing.
inline uint32_t ReverseRangeUpperBound(uint32_t lb_idx, uint32_t count, bool exact_match) {
  if (exact_match && lb_idx < count) return lb_idx + 1;
  return lb_idx < count ? lb_idx : count;
}

struct HighShard {
  uint32_t high32;
  Roaring32* shard;
};

// 64-bit adaptive Roaring Bitmap:
//   - Inline Roaring32 fast-path for high32 == 0 (zero extra indirection for 32-bit offsets).
//   - On-demand sorted HighShard array for offsets >= 2^32 (full 0 .. 2^64 - 1).
class RoaringBitmap {
 public:
  RoaringBitmap() = default;
  ~RoaringBitmap() { Clear(); }

  RoaringBitmap(const RoaringBitmap&) = delete;
  RoaringBitmap& operator=(const RoaringBitmap&) = delete;

  RoaringBitmap(RoaringBitmap&& other) noexcept;
  RoaringBitmap& operator=(RoaringBitmap&& other) noexcept;

  void Clear();
  void ClearHighShards();
  RoaringBitmap* Clone() const;

  bool Empty() const { return total_card_ == 0; }
  bool Is64Bit() const { return high_size_ > 0; }
  uint64_t Cardinality() const { return total_card_; }

  // Low-level shard access (for ops, RDB, codec, digest)
  const Roaring32& LowShard() const { return low_shard_; }
  Roaring32& LowShard() { return low_shard_; }
  uint32_t HighShardCount() const { return high_size_; }
  const HighShard& HighShardAt(uint32_t idx) const { return high_shards_[idx]; }

  // Bulk construction helpers (strictly increasing (high32, key16), non-empty shard/container).
  void AppendHighShard(uint32_t high32, Roaring32&& shard);
  void AppendSortedContainer(uint32_t high32, uint16_t key16, Container&& c);
  void RecomputeCardinality();

  // Point & range mutations
  void FlipSorted(const std::vector<uint64_t>& offsets);
  bool Add(uint64_t x);
  bool Remove(uint64_t x);
  bool Flip(uint64_t x);
  uint64_t AddRange(uint64_t start, uint64_t end);
  uint64_t RemoveRange(uint64_t start, uint64_t end);
  int64_t FlipRange(uint64_t start, uint64_t end);

  // Queries
  bool Contains(uint64_t x) const;
  uint64_t RangeCardinality(uint64_t start, uint64_t end) const;
  bool Min(uint64_t* out) const;
  bool Max(uint64_t* out) const;
  uint64_t Rank(uint64_t x) const;
  bool Select(uint64_t rank, uint64_t* out) const;
  bool Next(uint64_t x, uint64_t* out) const;
  bool Prev(uint64_t x, uint64_t* out) const;

  // Pagination & cursor scan
  void Range(uint64_t start, uint64_t end, uint64_t offset, uint64_t limit, bool rev,
             std::vector<uint64_t>* out) const;
  void Scan(uint64_t cursor, uint64_t count, uint64_t min_val, uint64_t max_val,
            std::vector<uint64_t>* out, uint64_t* next_cursor) const;

  // Optimization, stats & ValkeyModule helpers
  bool Optimize();
  size_t MemoryUsage(bool self_heap_allocated = false) const;
  size_t FreeEffort() const;
  BitmapStat GetStat(bool self_heap_allocated = false) const;
  void Defrag(DefragAllocFn fn, void* ctx);
  // Time-budgeted incremental defragmentation using a stateless (high32, key16) cursor.
  // Returns true if complete (*cursor reset to 0), false if yielded early (*cursor != 0).
  bool DefragStep(DefragAllocFn fn, DefragShouldStopFn should_stop, void* ctx, uint64_t* cursor);

 private:
  template <class Visit>
  void MergeShards(Visit visit);
  int64_t UpdateRange(uint64_t start, uint64_t end, bool flip);
  uint32_t FindHighShard(uint32_t high32) const;
  void EnsureHighCap(uint32_t needed);
  Roaring32* GetOrCreateHighShard(uint32_t high32);
  void EraseHighShardAt(uint32_t idx);

  Roaring32 low_shard_;
  HighShard* high_shards_ = nullptr;
  uint32_t high_size_ = 0;
  uint32_t high_cap_ = 0;
  uint64_t total_card_ = 0;
};

}  // namespace gemini_bitmap
