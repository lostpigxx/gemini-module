#include "roaring_bitmap.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <utility>

#include "rm_alloc.h"

namespace gemini_bitmap {

namespace {

Roaring32* AllocRoaring32() {
  void* mem = RMAlloc(sizeof(Roaring32));
  return new (mem) Roaring32();
}

Roaring32* AllocRoaring32Move(Roaring32&& r) {
  void* mem = RMAlloc(sizeof(Roaring32));
  return new (mem) Roaring32(std::move(r));
}

void FreeRoaring32(Roaring32* r) {
  if (!r) return;
  r->~Roaring32();
  RMFree(r);
}

}  // namespace

RoaringBitmap::RoaringBitmap(RoaringBitmap&& other) noexcept
    : low_shard_(std::move(other.low_shard_)),
      high_shards_(other.high_shards_),
      high_size_(other.high_size_),
      high_cap_(other.high_cap_),
      total_card_(other.total_card_) {
  other.high_shards_ = nullptr;
  other.high_size_ = 0;
  other.high_cap_ = 0;
  other.total_card_ = 0;
}

RoaringBitmap& RoaringBitmap::operator=(RoaringBitmap&& other) noexcept {
  if (this != &other) {
    Clear();
    low_shard_ = std::move(other.low_shard_);
    high_shards_ = other.high_shards_;
    high_size_ = other.high_size_;
    high_cap_ = other.high_cap_;
    total_card_ = other.total_card_;
    other.high_shards_ = nullptr;
    other.high_size_ = 0;
    other.high_cap_ = 0;
    other.total_card_ = 0;
  }
  return *this;
}

void RoaringBitmap::Clear() {
  low_shard_.Clear();
  for (uint32_t i = 0; i < high_size_; i++) {
    FreeRoaring32(high_shards_[i].shard);
  }
  RMFree(high_shards_);
  high_shards_ = nullptr;
  high_size_ = 0;
  high_cap_ = 0;
  total_card_ = 0;
}

RoaringBitmap* RoaringBitmap::Clone() const {
  void* mem = RMAlloc(sizeof(RoaringBitmap));
  auto* copy = new (mem) RoaringBitmap();
  copy->low_shard_ = low_shard_.Clone();
  if (high_size_ > 0) {
    copy->EnsureHighCap(high_size_);
    for (uint32_t i = 0; i < high_size_; i++) {
      copy->high_shards_[i].high32 = high_shards_[i].high32;
      copy->high_shards_[i].shard = AllocRoaring32Move(high_shards_[i].shard->Clone());
    }
    copy->high_size_ = high_size_;
  }
  copy->total_card_ = total_card_;
  return copy;
}

uint32_t RoaringBitmap::FindHighShard(uint32_t high32) const {
  uint32_t lo = 0;
  uint32_t hi = high_size_;
  while (lo < hi) {
    uint32_t mid = lo + ((hi - lo) >> 1);
    if (high_shards_[mid].high32 < high32) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

void RoaringBitmap::EnsureHighCap(uint32_t needed) {
  if (needed <= high_cap_) return;
  uint64_t grown = high_cap_ ? static_cast<uint64_t>(high_cap_) * 2 : 4;
  while (grown < needed) grown *= 2;
  uint32_t new_cap = static_cast<uint32_t>(grown > UINT32_MAX ? UINT32_MAX : grown);
  high_shards_ = static_cast<HighShard*>(RMRealloc(high_shards_, sizeof(HighShard) * new_cap));
  high_cap_ = new_cap;
}

Roaring32* RoaringBitmap::GetOrCreateHighShard(uint32_t high32) {
  uint32_t idx = FindHighShard(high32);
  if (idx < high_size_ && high_shards_[idx].high32 == high32) {
    return high_shards_[idx].shard;
  }
  EnsureHighCap(high_size_ + 1);
  if (idx < high_size_) {
    std::memmove(high_shards_ + idx + 1, high_shards_ + idx, sizeof(HighShard) * (high_size_ - idx));
  }
  Roaring32* s = AllocRoaring32();
  high_shards_[idx] = HighShard{high32, s};
  high_size_++;
  return s;
}

void RoaringBitmap::EraseHighShardAt(uint32_t idx) {
  FreeRoaring32(high_shards_[idx].shard);
  if (idx + 1 < high_size_) {
    std::memmove(high_shards_ + idx, high_shards_ + idx + 1, sizeof(HighShard) * (high_size_ - idx - 1));
  }
  high_size_--;
  if (high_size_ == 0) {
    RMFree(high_shards_);
    high_shards_ = nullptr;
    high_cap_ = 0;
  }
}

void RoaringBitmap::AppendHighShard(uint32_t high32, Roaring32&& shard) {
  if (shard.Empty()) return;
  uint64_t sc = shard.Cardinality();
  EnsureHighCap(high_size_ + 1);
  high_shards_[high_size_] = HighShard{high32, AllocRoaring32Move(std::move(shard))};
  high_size_++;
  total_card_ += sc;
}

void RoaringBitmap::AppendSortedContainer(uint32_t high32, uint16_t key16, Container&& c) {
  if (c.Empty()) return;
  uint32_t cc = c.Cardinality();
  if (cc == 0) return;
  if (high32 == 0) {
    low_shard_.AppendContainer(key16, std::move(c));
    total_card_ += cc;
  } else if (high_size_ > 0 && high_shards_[high_size_ - 1].high32 == high32) {
    high_shards_[high_size_ - 1].shard->AppendContainer(key16, std::move(c));
    total_card_ += cc;
  } else {
    Roaring32 shard;
    shard.AppendContainer(key16, std::move(c));
    AppendHighShard(high32, std::move(shard));
  }
}

void RoaringBitmap::RecomputeCardinality() {
  uint64_t c = low_shard_.Cardinality();
  for (uint32_t i = 0; i < high_size_; i++) {
    c += high_shards_[i].shard->Cardinality();
  }
  total_card_ = c;
}

bool RoaringBitmap::Add(uint64_t x) {
  uint32_t hi = static_cast<uint32_t>(x >> 32);
  uint32_t lo = static_cast<uint32_t>(x & 0xFFFFFFFFULL);
  if (hi == 0) {
    if (low_shard_.Add(lo)) {
      total_card_++;
      return true;
    }
    return false;
  }
  Roaring32* s = GetOrCreateHighShard(hi);
  if (s->Add(lo)) {
    total_card_++;
    return true;
  }
  return false;
}

bool RoaringBitmap::Remove(uint64_t x) {
  uint32_t hi = static_cast<uint32_t>(x >> 32);
  uint32_t lo = static_cast<uint32_t>(x & 0xFFFFFFFFULL);
  if (hi == 0) {
    if (low_shard_.Remove(lo)) {
      total_card_--;
      return true;
    }
    return false;
  }
  uint32_t idx = FindHighShard(hi);
  if (idx >= high_size_ || high_shards_[idx].high32 != hi) return false;
  if (!high_shards_[idx].shard->Remove(lo)) return false;
  total_card_--;
  if (high_shards_[idx].shard->Empty()) {
    EraseHighShardAt(idx);
  }
  return true;
}

bool RoaringBitmap::Flip(uint64_t x) {
  if (Contains(x)) {
    Remove(x);
    return false;
  }
  Add(x);
  return true;
}

template <class Visit>
void RoaringBitmap::MergeShards(Visit visit) {
  RoaringBitmap out;
  out.total_card_ = total_card_;
  uint32_t pos = 0;
  auto carry = [&] {
    if (high_shards_[pos].shard) {
      out.EnsureHighCap(out.high_size_ + 1);
      out.high_shards_[out.high_size_++] = high_shards_[pos];
    }
    ++pos;
  };
  visit([&](uint32_t hi, auto update) {
    if (!hi) {
      uint64_t before = low_shard_.Cardinality();
      update(low_shard_);
      out.total_card_ = out.total_card_ - before + low_shard_.Cardinality();
      return;
    }
    while (pos < high_size_ && high_shards_[pos].high32 < hi) carry();
    Roaring32* shard = nullptr;
    if (pos < high_size_ && high_shards_[pos].high32 == hi) {
      shard = high_shards_[pos++].shard;
    }
    if (!shard) shard = AllocRoaring32();
    uint64_t before = shard->Cardinality();
    update(*shard);
    out.total_card_ = out.total_card_ - before + shard->Cardinality();
    if (shard->Empty()) {
      FreeRoaring32(shard);
    } else {
      out.EnsureHighCap(out.high_size_ + 1);
      out.high_shards_[out.high_size_++] = {hi, shard};
    }
  });
  while (pos < high_size_) carry();
  high_size_ = 0;  // Pointers are now owned by out or already freed.
  out.low_shard_ = std::move(low_shard_);
  *this = std::move(out);
}

void RoaringBitmap::FlipSorted(const std::vector<uint64_t>& offsets) {
  if (offsets.empty()) return;

  size_t pos = 0;
  // Handle low 32-bit shard directly without ever touching high_shards_.
  if ((offsets[0] >> 32) == 0) {
    while (pos < offsets.size() && (offsets[pos] >> 32) == 0) ++pos;
    uint64_t before = low_shard_.Cardinality();
    low_shard_.FlipSorted(offsets.data(), offsets.data() + pos);
    total_card_ = total_card_ - before + low_shard_.Cardinality();
    if (pos == offsets.size()) return;
  }

  auto gallop_shard = [&](uint32_t start_pos, uint32_t target) -> uint32_t {
    if (start_pos >= high_size_ || high_shards_[start_pos].high32 >= target) return start_pos;
    uint32_t step = 1;
    uint32_t lo = start_pos;
    uint32_t hi = start_pos + step;
    while (hi < high_size_ && high_shards_[hi].high32 < target) {
      lo = hi;
      step <<= 1;
      hi = (step > high_size_ - start_pos) ? high_size_ : (start_pos + step);
    }
    if (hi > high_size_) hi = high_size_;
    while (lo < hi) {
      uint32_t mid = lo + ((hi - lo) >> 1);
      if (high_shards_[mid].high32 < target) lo = mid + 1;
      else hi = mid;
    }
    return lo;
  };

  uint32_t shard_pos = 0;
  bool any_emptied = false;
  uint32_t first_empty = UINT32_MAX;

  while (pos < offsets.size()) {
    size_t first = pos;
    uint32_t hi = static_cast<uint32_t>(offsets[pos] >> 32);
    while (pos < offsets.size() && (offsets[pos] >> 32) == hi) ++pos;

    if (high_size_ == 0 || hi > high_shards_[high_size_ - 1].high32) {
      Roaring32 shard;
      shard.FlipSorted(offsets.data() + first, offsets.data() + pos);
      AppendHighShard(hi, std::move(shard));
      shard_pos = high_size_;
      continue;
    }

    uint32_t idx = gallop_shard(shard_pos, hi);
    if (idx < high_size_ && high_shards_[idx].high32 == hi) {
      Roaring32* shard = high_shards_[idx].shard;
      uint64_t before = shard->Cardinality();
      shard->FlipSorted(offsets.data() + first, offsets.data() + pos);
      total_card_ = total_card_ - before + shard->Cardinality();
      if (shard->Empty()) {
        FreeRoaring32(shard);
        high_shards_[idx].shard = nullptr;
        if (!any_emptied) {
          any_emptied = true;
          first_empty = idx;
        }
      }
      shard_pos = idx + 1;
      continue;
    }

    // Middle/reverse shard insertion: merge remaining groups in a single pass.
    size_t merge_pos = first;
    MergeShards([&](auto apply) {
      while (merge_pos < offsets.size()) {
        size_t g_first = merge_pos;
        uint32_t g_hi = static_cast<uint32_t>(offsets[merge_pos] >> 32);
        while (merge_pos < offsets.size() && (offsets[merge_pos] >> 32) == g_hi) ++merge_pos;
        apply(g_hi, [&](Roaring32& shard) {
          shard.FlipSorted(offsets.data() + g_first, offsets.data() + merge_pos);
        });
      }
    });
    return;
  }

  if (any_emptied) {
    uint32_t write = first_empty;
    for (uint32_t read = first_empty; read < high_size_; read++) {
      if (high_shards_[read].shard) {
        if (write != read) high_shards_[write] = high_shards_[read];
        write++;
      }
    }
    high_size_ = write;
    if (high_size_ == 0) {
      RMFree(high_shards_);
      high_shards_ = nullptr;
      high_cap_ = 0;
    }
  }
}

int64_t RoaringBitmap::UpdateRange(uint64_t start, uint64_t end, bool flip) {
  if (start > end) return 0;
  uint64_t first = start >> 32, last = end >> 32;
  if (first == last) {
    uint32_t hi = static_cast<uint32_t>(first);
    auto* shard = hi ? GetOrCreateHighShard(hi) : &low_shard_;
    uint32_t lo = static_cast<uint32_t>(start), upper = static_cast<uint32_t>(end);
    int64_t delta = flip ? shard->FlipRange(lo, upper) : static_cast<int64_t>(shard->AddRange(lo, upper));
    if (hi && shard->Empty()) EraseHighShardAt(FindHighShard(hi));
    if (delta < 0) total_card_ -= static_cast<uint64_t>(-delta);
    else total_card_ += static_cast<uint64_t>(delta);
    return delta;
  }
  int64_t delta = 0;
  MergeShards([&](auto apply) {
    for (uint64_t hi = first; hi <= last; ++hi) {
      uint32_t lo = hi == first ? static_cast<uint32_t>(start) : 0;
      uint32_t upper = hi == last ? static_cast<uint32_t>(end) : UINT32_MAX;
      apply(static_cast<uint32_t>(hi), [&](Roaring32& shard) {
        delta += flip ? shard.FlipRange(lo, upper) : static_cast<int64_t>(shard.AddRange(lo, upper));
      });
    }
  });
  return delta;
}

uint64_t RoaringBitmap::AddRange(uint64_t start, uint64_t end) {
  return static_cast<uint64_t>(UpdateRange(start, end, false));
}

int64_t RoaringBitmap::FlipRange(uint64_t start, uint64_t end) {
  return UpdateRange(start, end, true);
}

uint64_t RoaringBitmap::RemoveRange(uint64_t start, uint64_t end) {
  if (start > end || !total_card_) return 0;
  uint64_t before = total_card_;
  uint32_t first = start >> 32, last = end >> 32;
  if (!first) total_card_ -= low_shard_.RemoveRange(static_cast<uint32_t>(start), last ? UINT32_MAX : end);
  uint32_t read = FindHighShard(first), write = read;
  while (read < high_size_ && high_shards_[read].high32 <= last) {
    auto [hi, shard] = high_shards_[read++];
    total_card_ -= shard->RemoveRange(hi == first ? static_cast<uint32_t>(start) : 0,
                                      hi == last ? static_cast<uint32_t>(end) : UINT32_MAX);
    if (shard->Empty()) FreeRoaring32(shard);
    else high_shards_[write++] = {hi, shard};
  }
  if (read != write) {
    std::memmove(high_shards_ + write, high_shards_ + read, sizeof(HighShard) * (high_size_ - read));
    high_size_ -= read - write;
    if (!high_size_) {
      RMFree(high_shards_);
      high_shards_ = nullptr;
      high_cap_ = 0;
    }
  }
  return before - total_card_;
}

bool RoaringBitmap::Contains(uint64_t x) const {
  uint32_t hi = static_cast<uint32_t>(x >> 32);
  uint32_t lo = static_cast<uint32_t>(x & 0xFFFFFFFFULL);
  if (hi == 0) return low_shard_.Contains(lo);
  uint32_t idx = FindHighShard(hi);
  return idx < high_size_ && high_shards_[idx].high32 == hi && high_shards_[idx].shard->Contains(lo);
}

uint64_t RoaringBitmap::RangeCardinality(uint64_t start, uint64_t end) const {
  if (start > end || total_card_ == 0) return 0;
  if (start == 0 && end == UINT64_MAX) return total_card_;
  uint32_t hi_start = static_cast<uint32_t>(start >> 32);
  uint32_t hi_end = static_cast<uint32_t>(end >> 32);
  uint64_t total = 0;

  if (hi_start == 0 && !low_shard_.Empty()) {
    uint32_t lo_s = static_cast<uint32_t>(start & 0xFFFFFFFFULL);
    uint32_t lo_e = (hi_end == 0) ? static_cast<uint32_t>(end & 0xFFFFFFFFULL) : 0xFFFFFFFFU;
    total += low_shard_.RangeCardinality(lo_s, lo_e);
  }
  if (hi_end > 0 && high_size_ > 0) {
    uint32_t idx = (hi_start == 0) ? 0 : FindHighShard(hi_start);
    for (; idx < high_size_ && high_shards_[idx].high32 <= hi_end; idx++) {
      uint32_t hi = high_shards_[idx].high32;
      uint32_t lo_s = (hi == hi_start) ? static_cast<uint32_t>(start & 0xFFFFFFFFULL) : 0;
      uint32_t lo_e = (hi == hi_end) ? static_cast<uint32_t>(end & 0xFFFFFFFFULL) : 0xFFFFFFFFU;
      total += high_shards_[idx].shard->RangeCardinality(lo_s, lo_e);
    }
  }
  return total;
}

bool RoaringBitmap::Min(uint64_t* out) const {
  if (total_card_ == 0) return false;
  if (!low_shard_.Empty()) {
    *out = low_shard_.Min();
    return true;
  }
  *out = (static_cast<uint64_t>(high_shards_[0].high32) << 32) | high_shards_[0].shard->Min();
  return true;
}

bool RoaringBitmap::Max(uint64_t* out) const {
  if (total_card_ == 0) return false;
  if (high_size_ > 0) {
    const auto& last = high_shards_[high_size_ - 1];
    *out = (static_cast<uint64_t>(last.high32) << 32) | last.shard->Max();
    return true;
  }
  *out = low_shard_.Max();
  return true;
}

uint64_t RoaringBitmap::Rank(uint64_t x) const {
  if (total_card_ == 0) return 0;
  uint32_t hi = static_cast<uint32_t>(x >> 32);
  uint32_t lo = static_cast<uint32_t>(x & 0xFFFFFFFFULL);
  if (hi == 0) return low_shard_.Rank(lo);
  uint64_t total = low_shard_.Cardinality();
  for (uint32_t i = 0; i < high_size_; i++) {
    if (high_shards_[i].high32 < hi) {
      total += high_shards_[i].shard->Cardinality();
    } else if (high_shards_[i].high32 == hi) {
      total += high_shards_[i].shard->Rank(lo);
      break;
    } else {
      break;
    }
  }
  return total;
}

bool RoaringBitmap::Select(uint64_t rank, uint64_t* out) const {
  if (rank >= total_card_) return false;
  uint64_t rem = rank;
  if (rem < low_shard_.Cardinality()) {
    *out = low_shard_.Select(rem);
    return true;
  }
  rem -= low_shard_.Cardinality();
  for (uint32_t i = 0; i < high_size_; i++) {
    uint64_t sc = high_shards_[i].shard->Cardinality();
    if (rem < sc) {
      *out = (static_cast<uint64_t>(high_shards_[i].high32) << 32) | high_shards_[i].shard->Select(rem);
      return true;
    }
    rem -= sc;
  }
  return false;
}

bool RoaringBitmap::Next(uint64_t x, uint64_t* out) const {
  if (total_card_ == 0) return false;
  uint32_t hi = static_cast<uint32_t>(x >> 32);
  uint32_t lo = static_cast<uint32_t>(x & 0xFFFFFFFFULL);
  if (hi == 0) {
    uint32_t found = 0;
    if (low_shard_.Next(lo, &found)) {
      *out = found;
      return true;
    }
    if (high_size_ == 0) return false;
    *out = (static_cast<uint64_t>(high_shards_[0].high32) << 32) | high_shards_[0].shard->Min();
    return true;
  }
  uint32_t idx = FindHighShard(hi);
  if (idx >= high_size_) return false;
  if (high_shards_[idx].high32 == hi) {
    uint32_t found = 0;
    if (high_shards_[idx].shard->Next(lo, &found)) {
      *out = (static_cast<uint64_t>(hi) << 32) | found;
      return true;
    }
    idx++;
  }
  if (idx >= high_size_) return false;
  *out = (static_cast<uint64_t>(high_shards_[idx].high32) << 32) | high_shards_[idx].shard->Min();
  return true;
}

bool RoaringBitmap::Prev(uint64_t x, uint64_t* out) const {
  if (total_card_ == 0) return false;
  uint32_t hi = static_cast<uint32_t>(x >> 32);
  uint32_t lo = static_cast<uint32_t>(x & 0xFFFFFFFFULL);
  if (hi == 0) {
    uint32_t found = 0;
    if (low_shard_.Prev(lo, &found)) {
      *out = found;
      return true;
    }
    return false;
  }
  uint32_t idx = FindHighShard(hi);
  if (idx < high_size_ && high_shards_[idx].high32 == hi) {
    uint32_t found = 0;
    if (high_shards_[idx].shard->Prev(lo, &found)) {
      *out = (static_cast<uint64_t>(hi) << 32) | found;
      return true;
    }
  }
  if (idx > 0) {
    const auto& prev = high_shards_[idx - 1];
    *out = (static_cast<uint64_t>(prev.high32) << 32) | prev.shard->Max();
    return true;
  }
  if (!low_shard_.Empty()) {
    *out = low_shard_.Max();
    return true;
  }
  return false;
}

void RoaringBitmap::Range(uint64_t start, uint64_t end, uint64_t offset, uint64_t limit, bool rev,
                          std::vector<uint64_t>* out) const {
  if (start > end || total_card_ == 0 || limit == 0) return;
  uint32_t hi_start = static_cast<uint32_t>(start >> 32);
  uint32_t hi_end = static_cast<uint32_t>(end >> 32);
  uint64_t skip = offset;

  if (!rev) {
    if (hi_start == 0 && !low_shard_.Empty()) {
      uint32_t lo_s = static_cast<uint32_t>(start & 0xFFFFFFFFULL);
      uint32_t lo_e = (hi_end == 0) ? static_cast<uint32_t>(end & 0xFFFFFFFFULL) : 0xFFFFFFFFU;
      low_shard_.CollectRange(lo_s, lo_e, 0, false, &skip, limit, out);
    }
    if (hi_end > 0 && high_size_ > 0 && out->size() < limit) {
      uint32_t idx = (hi_start == 0) ? 0 : FindHighShard(hi_start);
      for (; idx < high_size_ && high_shards_[idx].high32 <= hi_end && out->size() < limit; idx++) {
        uint32_t hi = high_shards_[idx].high32;
        uint32_t lo_s = (hi == hi_start) ? static_cast<uint32_t>(start & 0xFFFFFFFFULL) : 0;
        uint32_t lo_e = (hi == hi_end) ? static_cast<uint32_t>(end & 0xFFFFFFFFULL) : 0xFFFFFFFFU;
        uint64_t base = static_cast<uint64_t>(hi) << 32;
        high_shards_[idx].shard->CollectRange(lo_s, lo_e, base, false, &skip, limit, out);
      }
    }
  } else {
    if (hi_end > 0 && high_size_ > 0) {
      uint32_t idx = FindHighShard(hi_end);
      bool exact = (idx < high_size_ && high_shards_[idx].high32 == hi_end);
      uint32_t end_pos = ReverseRangeUpperBound(idx, high_size_, exact);
      while (end_pos > 0 && out->size() < limit) {
        uint32_t i = --end_pos;
        if (high_shards_[i].high32 < hi_start) break;
        uint32_t hi = high_shards_[i].high32;
        uint32_t lo_s = (hi == hi_start) ? static_cast<uint32_t>(start & 0xFFFFFFFFULL) : 0;
        uint32_t lo_e = (hi == hi_end) ? static_cast<uint32_t>(end & 0xFFFFFFFFULL) : 0xFFFFFFFFU;
        uint64_t base = static_cast<uint64_t>(hi) << 32;
        high_shards_[i].shard->CollectRange(lo_s, lo_e, base, true, &skip, limit, out);
      }
    }
    if (hi_start == 0 && !low_shard_.Empty() && out->size() < limit) {
      uint32_t lo_s = static_cast<uint32_t>(start & 0xFFFFFFFFULL);
      uint32_t lo_e = (hi_end == 0) ? static_cast<uint32_t>(end & 0xFFFFFFFFULL) : 0xFFFFFFFFU;
      low_shard_.CollectRange(lo_s, lo_e, 0, true, &skip, limit, out);
    }
  }
}

void RoaringBitmap::Scan(uint64_t cursor, uint64_t count, uint64_t min_val, uint64_t max_val,
                         std::vector<uint64_t>* out, uint64_t* next_cursor) const {
  *next_cursor = 0;
  if (total_card_ == 0 || min_val > max_val || count == 0) return;
  uint64_t effective_start = (cursor == 0) ? min_val : std::max(cursor, min_val);
  if (effective_start > max_val) return;
  Range(effective_start, max_val, 0, count, false, out);
  if (out->size() < count) {
    *next_cursor = 0;
    return;
  }
  uint64_t last = out->back();
  if (last == UINT64_MAX || last >= max_val) {
    *next_cursor = 0;
    return;
  }
  uint64_t peek = 0;
  if (Next(last + 1, &peek) && peek <= max_val) {
    *next_cursor = peek;
  } else {
    *next_cursor = 0;
  }
}

bool RoaringBitmap::Optimize() {
  bool changed = low_shard_.Optimize();
  for (uint32_t i = 0; i < high_size_; i++) {
    if (high_shards_[i].shard->Optimize()) changed = true;
  }
  if (high_size_ > 0 && high_cap_ > high_size_) {
    high_shards_ = static_cast<HighShard*>(RMRealloc(high_shards_, sizeof(HighShard) * high_size_));
    high_cap_ = high_size_;
    changed = true;
  }
  return changed;
}

size_t RoaringBitmap::MemoryUsage(bool self_heap_allocated) const {
  size_t mem = self_heap_allocated ? RMMallocSize(this, sizeof(RoaringBitmap)) : sizeof(RoaringBitmap);
  mem += low_shard_.ChildMemoryUsage();
  if (high_shards_) {
    mem += RMMallocSize(high_shards_, sizeof(HighShard) * high_cap_);
  }
  for (uint32_t i = 0; i < high_size_; i++) {
    mem += RMMallocSize(high_shards_[i].shard, sizeof(Roaring32)) +
           high_shards_[i].shard->ChildMemoryUsage();
  }
  return mem;
}

size_t RoaringBitmap::FreeEffort() const {
  size_t effort = low_shard_.NumContainers();
  for (uint32_t i = 0; i < high_size_; i++) {
    effort += 1 + high_shards_[i].shard->NumContainers();
  }
  return effort > 0 ? effort : 1;
}

BitmapStat RoaringBitmap::GetStat(bool self_heap_allocated) const {
  BitmapStat st;
  st.cardinality = total_card_;
  st.bit_width = Is64Bit() ? 64 : 32;
  st.num_shards = (low_shard_.Empty() ? 0ULL : 1ULL) + static_cast<uint64_t>(high_size_);
  Roaring32Stats r32;
  low_shard_.AccumulateStats(&r32);
  for (uint32_t i = 0; i < high_size_; i++) {
    high_shards_[i].shard->AccumulateStats(&r32);
  }
  st.containers_array = r32.n_array;
  st.containers_bitset = r32.n_bitset;
  st.containers_run = r32.n_run;
  st.memory_bytes = MemoryUsage(self_heap_allocated);
  if (total_card_ > 0) {
    st.has_min_max = true;
    Min(&st.min_val);
    Max(&st.max_val);
  }
  return st;
}

namespace {

constexpr uint64_t kDefragCursorValid = 1ULL << 48;
constexpr uint64_t kDefragCursorInShard = 1ULL << 49;

uint64_t EncodeDefragCursor(uint32_t high32, uint16_t key16, bool in_shard) {
  return kDefragCursorValid | (in_shard ? kDefragCursorInShard : 0ULL) |
         (static_cast<uint64_t>(high32) << 16) | static_cast<uint64_t>(key16);
}

}  // namespace

bool RoaringBitmap::DefragStep(DefragAllocFn fn, DefragShouldStopFn should_stop, void* ctx, uint64_t* cursor) {
  if (!fn || !cursor) return true;

  uint32_t resume_hi = 0;
  uint16_t resume_key = 0;
  bool resume_in_shard = false;
  if (*cursor == 0) {
    if (high_shards_) {
      if (void* np = fn(ctx, high_shards_)) high_shards_ = static_cast<HighShard*>(np);
    }
  } else {
    resume_hi = static_cast<uint32_t>((*cursor >> 16) & 0xFFFFFFFFULL);
    resume_key = static_cast<uint16_t>(*cursor & 0xFFFFULL);
    resume_in_shard = ((*cursor & kDefragCursorInShard) != 0);
  }

  uint32_t work = 0;
  if (resume_hi == 0) {
    if (!low_shard_.Empty()) {
      uint16_t next_key = 0;
      if (!low_shard_.DefragStep(fn, should_stop, ctx, !resume_in_shard, resume_key, &next_key, &work)) {
        *cursor = EncodeDefragCursor(0, next_key, true);
        return false;
      }
    }
    if (high_size_ == 0) {
      *cursor = 0;
      return true;
    }
    if (should_stop && work > 0 && ((work & 15U) == 0) && should_stop(ctx)) {
      *cursor = EncodeDefragCursor(high_shards_[0].high32, 0, false);
      return false;
    }
    resume_hi = 1;
    resume_key = 0;
    resume_in_shard = false;
  }

  if (high_shards_ && high_size_ > 0) {
    uint32_t idx = FindHighShard(resume_hi);
    for (; idx < high_size_; idx++) {
      uint32_t hi = high_shards_[idx].high32;
      bool same_shard = (hi == resume_hi && resume_in_shard);
      uint16_t start_key = same_shard ? resume_key : 0;
      if (!same_shard) {
        if (void* np = fn(ctx, high_shards_[idx].shard)) {
          high_shards_[idx].shard = static_cast<Roaring32*>(np);
        }
      }
      uint16_t next_key = 0;
      if (!high_shards_[idx].shard->DefragStep(fn, should_stop, ctx, !same_shard, start_key, &next_key, &work)) {
        *cursor = EncodeDefragCursor(hi, next_key, true);
        return false;
      }
      resume_in_shard = false;
      if (idx + 1 < high_size_ && should_stop && ((work & 15U) == 0) && should_stop(ctx)) {
        *cursor = EncodeDefragCursor(high_shards_[idx + 1].high32, 0, false);
        return false;
      }
    }
  }

  *cursor = 0;
  return true;
}

void RoaringBitmap::Defrag(DefragAllocFn fn, void* ctx) {
  uint64_t cursor = 0;
  DefragStep(fn, nullptr, ctx, &cursor);
}

}  // namespace gemini_bitmap
