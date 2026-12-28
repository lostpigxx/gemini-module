#include "roaring32.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <utility>

#include "gemini_alloc.h"

namespace gemini_bitmap {

Roaring32::Roaring32(Roaring32&& other) noexcept
    : keys_(other.keys_),
      containers_(other.containers_),
      size_(other.size_),
      capacity_(other.capacity_),
      card_(other.card_) {
  other.keys_ = nullptr;
  other.containers_ = nullptr;
  other.size_ = 0;
  other.capacity_ = 0;
  other.card_ = 0;
}

Roaring32& Roaring32::operator=(Roaring32&& other) noexcept {
  if (this != &other) {
    Clear();
    keys_ = other.keys_;
    containers_ = other.containers_;
    size_ = other.size_;
    capacity_ = other.capacity_;
    card_ = other.card_;
    other.keys_ = nullptr;
    other.containers_ = nullptr;
    other.size_ = 0;
    other.capacity_ = 0;
    other.card_ = 0;
  }
  return *this;
}

void Roaring32::Clear() {
  for (uint32_t i = 0; i < size_; i++) {
    containers_[i].~Container();
  }
  RMFree(keys_);
  RMFree(containers_);
  keys_ = nullptr;
  containers_ = nullptr;
  size_ = 0;
  capacity_ = 0;
  card_ = 0;
}

Roaring32 Roaring32::Clone() const {
  Roaring32 out;
  if (size_ == 0) return out;
  out.EnsureCap(size_);
  std::memcpy(out.keys_, keys_, sizeof(uint16_t) * size_);
  for (uint32_t i = 0; i < size_; i++) {
    new (&out.containers_[i]) Container(containers_[i].Clone());
  }
  out.size_ = size_;
  out.card_ = card_;
  return out;
}

uint32_t Roaring32::FindKey(uint16_t key) const {
  uint32_t lo = 0;
  uint32_t hi = size_;
  while (lo < hi) {
    uint32_t mid = lo + ((hi - lo) >> 1);
    if (keys_[mid] < key) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

void Roaring32::EnsureCap(uint32_t needed) {
  if (needed <= capacity_) return;
  uint32_t new_cap = capacity_ ? capacity_ * 2 : 4;
  while (new_cap < needed) new_cap *= 2;
  if (new_cap > 65536) new_cap = 65536;
  auto* new_keys = static_cast<uint16_t*>(RMAlloc(sizeof(uint16_t) * new_cap));
  auto* new_containers = static_cast<Container*>(RMAlloc(sizeof(Container) * new_cap));
  if (size_ > 0) {
    std::memcpy(new_keys, keys_, sizeof(uint16_t) * size_);
    for (uint32_t i = 0; i < size_; i++) {
      new (&new_containers[i]) Container(std::move(containers_[i]));
      containers_[i].~Container();
    }
  }
  RMFree(keys_);
  RMFree(containers_);
  keys_ = new_keys;
  containers_ = new_containers;
  capacity_ = new_cap;
}

void Roaring32::AppendContainer(uint16_t key, Container&& c) {
  if (c.Empty()) return;
  uint32_t cc = c.Cardinality();
  if (cc == 0) return;
  EnsureCap(size_ + 1);
  keys_[size_] = key;
  new (&containers_[size_]) Container(std::move(c));
  size_++;
  card_ += cc;
}

void Roaring32::InsertAt(uint32_t idx, uint16_t key, Container&& c) {
  uint32_t cc = c.Cardinality();
  EnsureCap(size_ + 1);
  if (idx < size_) {
    std::memmove(keys_ + idx + 1, keys_ + idx, sizeof(uint16_t) * (size_ - idx));
    new (&containers_[size_]) Container(std::move(containers_[size_ - 1]));
    for (uint32_t i = size_ - 1; i > idx; i--) {
      containers_[i] = std::move(containers_[i - 1]);
    }
    containers_[idx] = std::move(c);
  } else {
    new (&containers_[idx]) Container(std::move(c));
  }
  keys_[idx] = key;
  size_++;
  card_ += cc;
}

bool Roaring32::Add(uint32_t x) {
  uint16_t hi = static_cast<uint16_t>(x >> 16);
  uint16_t lo = static_cast<uint16_t>(x & 0xFFFFU);
  uint32_t idx = FindKey(hi);
  if (idx < size_ && keys_[idx] == hi) {
    if (containers_[idx].Add(lo)) {
      card_++;
      return true;
    }
    return false;
  }
  InsertAt(idx, hi, Container::MakeSingle(lo));
  return true;
}

bool Roaring32::Remove(uint32_t x) {
  uint16_t hi = static_cast<uint16_t>(x >> 16);
  uint16_t lo = static_cast<uint16_t>(x & 0xFFFFU);
  uint32_t idx = FindKey(hi);
  if (idx >= size_ || keys_[idx] != hi) return false;
  if (!containers_[idx].Remove(lo)) return false;
  card_--;
  if (containers_[idx].Empty()) {
    // card_ already decremented; remove empty slot directly
    for (uint32_t i = idx; i + 1 < size_; i++) {
      keys_[i] = keys_[i + 1];
      containers_[i] = std::move(containers_[i + 1]);
    }
    containers_[size_ - 1].~Container();
    size_--;
    if (size_ == 0) Clear();
  }
  return true;
}

bool Roaring32::Flip(uint32_t x) {
  if (Contains(x)) {
    Remove(x);
    return false;
  }
  Add(x);
  return true;
}

// Visit touched keys in increasing order. Move each untouched container once.
template <class Visit>
void Roaring32::MergeContainers(Visit visit) {
  Roaring32 out;
  uint32_t pos = 0;
  auto carry = [&] {
    if (!containers_[pos].Empty()) {
      out.AppendContainer(keys_[pos], std::move(containers_[pos]));
    }
    ++pos;
  };
  visit([&](uint16_t key, auto update) {
    while (pos < size_ && keys_[pos] < key) carry();
    Container c;
    if (pos < size_ && keys_[pos] == key) c = std::move(containers_[pos++]);
    update(c);
    out.AppendContainer(key, std::move(c));
  });
  while (pos < size_) carry();
  *this = std::move(out);
}

void Roaring32::FlipSorted(const uint64_t* begin, const uint64_t* end) {
  if (begin == end) return;
  if (end - begin < 16) {
    for (const uint64_t* p = begin; p != end; ++p) {
      Flip(static_cast<uint32_t>(*p));
    }
    return;
  }

  auto make_new_container = [](const uint64_t* g_begin, const uint64_t* g_end) -> Container {
    const uint32_t cnt = static_cast<uint32_t>(g_end - g_begin);
    if (cnt == kContainerMaxCard) return Container::MakeRange(0, 65535);
    if (cnt <= kArrayMaxSize) {
      uint16_t buf[kArrayMaxSize];
      for (uint32_t i = 0; i < cnt; i++) buf[i] = static_cast<uint16_t>(g_begin[i]);
      return Container::MakeArrayFromSorted(buf, cnt);
    }
    uint64_t words[kBitsetWords] = {};
    for (const uint64_t* p = g_begin; p != g_end; ++p) {
      uint16_t lo = static_cast<uint16_t>(*p);
      words[lo >> 6] |= (1ULL << (lo & 63));
    }
    return Container::MakeBitsetFromWords(words, cnt);
  };

  auto gallop_key = [&](uint32_t start_pos, uint16_t target) -> uint32_t {
    return GallopLowerBoundIndex(start_pos, size_, target, [&](uint32_t i) { return keys_[i]; });
  };

  uint32_t pos = 0;
  bool any_emptied = false;
  uint32_t first_empty = UINT32_MAX;
  const uint64_t* cur = begin;

  while (cur != end) {
    uint64_t group = *cur >> 16;
    uint16_t key = static_cast<uint16_t>(group);
    const uint64_t* g_end = cur + 1;
    while (g_end != end && (*g_end >> 16) == group) ++g_end;

    if (size_ == 0 || key > keys_[size_ - 1]) {
      AppendContainer(key, make_new_container(cur, g_end));
      pos = size_;
      cur = g_end;
      continue;
    }

    uint32_t idx = gallop_key(pos, key);
    if (idx < size_ && keys_[idx] == key) {
      Container& c = containers_[idx];
      uint32_t before = c.Cardinality();
      for (const uint64_t* p = cur; p != g_end; ++p) {
        c.Flip(static_cast<uint16_t>(*p));
      }
      uint32_t after = c.Cardinality();
      card_ = card_ - before + after;
      if (c.Empty()) {
        if (!any_emptied) {
          any_emptied = true;
          first_empty = idx;
        }
      }
      pos = idx + 1;
      cur = g_end;
      continue;
    }

    // Middle insertion: merge remaining groups in a single O(N + k) pass.
    MergeContainers([&](auto apply) {
      while (cur != end) {
        uint64_t grp = *cur >> 16;
        const uint64_t* next_end = cur + 1;
        while (next_end != end && (*next_end >> 16) == grp) ++next_end;
        apply(static_cast<uint16_t>(grp), [&](Container& c) {
          if (c.Empty()) {
            c = make_new_container(cur, next_end);
          } else {
            for (const uint64_t* p = cur; p != next_end; ++p) {
              c.Flip(static_cast<uint16_t>(*p));
            }
          }
        });
        cur = next_end;
      }
    });
    return;
  }

  if (any_emptied) {
    uint32_t write = first_empty;
    for (uint32_t read = first_empty; read < size_; read++) {
      if (!containers_[read].Empty()) {
        if (write != read) {
          keys_[write] = keys_[read];
          containers_[write] = std::move(containers_[read]);
        }
        write++;
      }
    }
    while (size_ > write) containers_[--size_].~Container();
    if (size_ == 0) Clear();
  }
}

void Roaring32::UpdateRange(uint32_t start, uint32_t end, bool flip) {
  if (start > end) return;
  if (flip && start == 0 && end == UINT32_MAX && card_ == (1ULL << 32)) {
    Clear();
    return;
  }
  const uint32_t first = start >> 16, last = end >> 16;
  if (first == last) {
    uint32_t idx = FindKey(first);
    uint16_t lo = static_cast<uint16_t>(start), upper = static_cast<uint16_t>(end);
    if (idx == size_ || keys_[idx] != first) {
      InsertAt(idx, first, Container::MakeRange(lo, upper));
      return;
    }
    auto& c = containers_[idx];
    if (!flip) {
      card_ += c.AddRange(lo, upper);
      return;
    }
    if (c.Cardinality() == static_cast<uint32_t>(upper - lo) + 1 &&
        c.RangeCardinality(lo, upper) == c.Cardinality()) {
      RemoveRange(start, end);
      return;
    }
    card_ = static_cast<uint64_t>(static_cast<int64_t>(card_) + c.FlipRange(lo, upper));
    return;
  }
  if (!flip && RangeCardinality(start, end) == (static_cast<uint64_t>(end) - start) + 1ULL) {
    return;
  }
  MergeContainers([&](auto apply) {
    for (uint32_t hi = first; hi <= last; ++hi) {
      uint16_t lo = hi == first ? static_cast<uint16_t>(start) : 0;
      uint16_t upper = hi == last ? static_cast<uint16_t>(end) : UINT16_MAX;
      apply(static_cast<uint16_t>(hi), [&](Container& c) {
        if (c.Empty()) c = Container::MakeRange(lo, upper);
        else if (!flip) c.AddRange(lo, upper);
        else if (lo == 0 && upper == UINT16_MAX && c.Cardinality() == 65536) c.Destroy();
        else c.FlipRange(lo, upper);
      });
    }
  });
}

uint64_t Roaring32::AddRange(uint32_t start, uint32_t end) {
  uint64_t before = card_;
  UpdateRange(start, end, false);
  return card_ - before;
}

int64_t Roaring32::FlipRange(uint32_t start, uint32_t end) {
  int64_t before = static_cast<int64_t>(card_);
  UpdateRange(start, end, true);
  return static_cast<int64_t>(card_) - before;
}

uint64_t Roaring32::RemoveRange(uint32_t start, uint32_t end) {
  if (start > end || !size_) return 0;
  uint64_t before = card_;
  if (start == 0 && end == UINT32_MAX) {
    Clear();
    return before;
  }
  uint32_t read = FindKey(start >> 16), write = read;
  while (read < size_ && keys_[read] <= (end >> 16)) {
    uint16_t key = keys_[read];
    auto& c = containers_[read];
    card_ -= c.RemoveRange(key == (start >> 16) ? static_cast<uint16_t>(start) : 0,
                           key == (end >> 16) ? static_cast<uint16_t>(end) : UINT16_MAX);
    if (!c.Empty()) {
      if (read != write) {
        keys_[write] = key;
        containers_[write] = std::move(c);
      }
      ++write;
    }
    ++read;
  }
  if (read != write) {
    while (read < size_) {
      keys_[write] = keys_[read];
      containers_[write++] = std::move(containers_[read++]);
    }
    while (size_ > write) containers_[--size_].~Container();
    if (!size_) Clear();
  }
  return before - card_;
}

bool Roaring32::Contains(uint32_t x) const {
  uint16_t hi = static_cast<uint16_t>(x >> 16);
  uint16_t lo = static_cast<uint16_t>(x & 0xFFFFU);
  uint32_t idx = FindKey(hi);
  return idx < size_ && keys_[idx] == hi && containers_[idx].Contains(lo);
}

uint64_t Roaring32::RangeCardinality(uint32_t start, uint32_t end) const {
  if (start > end || size_ == 0) return 0;
  if (start == 0 && end == 0xFFFFFFFFU) return card_;
  uint16_t hi_start = static_cast<uint16_t>(start >> 16);
  uint16_t hi_end = static_cast<uint16_t>(end >> 16);
  uint64_t total = 0;
  uint32_t idx = FindKey(hi_start);
  for (; idx < size_ && keys_[idx] <= hi_end; idx++) {
    uint16_t key = keys_[idx];
    uint16_t lo_s = (key == hi_start) ? static_cast<uint16_t>(start & 0xFFFFU) : 0;
    uint16_t lo_e = (key == hi_end) ? static_cast<uint16_t>(end & 0xFFFFU) : 65535;
    total += containers_[idx].RangeCardinality(lo_s, lo_e);
  }
  return total;
}

uint32_t Roaring32::Min() const {
  return (static_cast<uint32_t>(keys_[0]) << 16) | containers_[0].Min();
}

uint32_t Roaring32::Max() const {
  return (static_cast<uint32_t>(keys_[size_ - 1]) << 16) | containers_[size_ - 1].Max();
}

uint64_t Roaring32::Rank(uint32_t x) const {
  if (size_ == 0) return 0;
  uint16_t hi = static_cast<uint16_t>(x >> 16);
  uint16_t lo = static_cast<uint16_t>(x & 0xFFFFU);
  uint64_t total = 0;
  for (uint32_t i = 0; i < size_; i++) {
    if (keys_[i] < hi) {
      total += containers_[i].Cardinality();
    } else if (keys_[i] == hi) {
      total += containers_[i].Rank(lo);
      break;
    } else {
      break;
    }
  }
  return total;
}

uint32_t Roaring32::Select(uint64_t rank) const {
  uint64_t rem = rank;
  for (uint32_t i = 0; i < size_; i++) {
    uint32_t cc = containers_[i].Cardinality();
    if (rem < cc) {
      return (static_cast<uint32_t>(keys_[i]) << 16) | containers_[i].Select(static_cast<uint32_t>(rem));
    }
    rem -= cc;
  }
  return 0xFFFFFFFFU;
}

bool Roaring32::Next(uint32_t x, uint32_t* out) const {
  if (size_ == 0) return false;
  uint16_t hi = static_cast<uint16_t>(x >> 16);
  uint16_t lo = static_cast<uint16_t>(x & 0xFFFFU);
  uint32_t idx = FindKey(hi);
  if (idx >= size_) return false;
  if (keys_[idx] == hi) {
    uint16_t found = 0;
    if (containers_[idx].Next(lo, &found)) {
      *out = (static_cast<uint32_t>(hi) << 16) | found;
      return true;
    }
    idx++;
  }
  if (idx >= size_) return false;
  *out = (static_cast<uint32_t>(keys_[idx]) << 16) | containers_[idx].Min();
  return true;
}

bool Roaring32::Prev(uint32_t x, uint32_t* out) const {
  if (size_ == 0) return false;
  uint16_t hi = static_cast<uint16_t>(x >> 16);
  uint16_t lo = static_cast<uint16_t>(x & 0xFFFFU);
  uint32_t idx = FindKey(hi);
  if (idx < size_ && keys_[idx] == hi) {
    uint16_t found = 0;
    if (containers_[idx].Prev(lo, &found)) {
      *out = (static_cast<uint32_t>(hi) << 16) | found;
      return true;
    }
  }
  if (idx == 0) return false;
  idx--;
  *out = (static_cast<uint32_t>(keys_[idx]) << 16) | containers_[idx].Max();
  return true;
}

void Roaring32::CollectRange(uint32_t start, uint32_t end, uint64_t high_base, bool rev,
                             uint64_t* skip, uint64_t limit, std::vector<uint64_t>* out) const {
  if (start > end || size_ == 0 || out->size() >= limit) return;
  uint16_t hi_start = static_cast<uint16_t>(start >> 16);
  uint16_t hi_end = static_cast<uint16_t>(end >> 16);

  if (!rev) {
    uint32_t idx = FindKey(hi_start);
    for (; idx < size_ && keys_[idx] <= hi_end && out->size() < limit; idx++) {
      uint16_t key = keys_[idx];
      uint16_t lo_s = (key == hi_start) ? static_cast<uint16_t>(start & 0xFFFFU) : 0;
      uint16_t lo_e = (key == hi_end) ? static_cast<uint16_t>(end & 0xFFFFU) : 65535;
      uint64_t base = high_base | (static_cast<uint64_t>(key) << 16);
      containers_[idx].CollectRange(lo_s, lo_e, base, false, skip, limit, out);
    }
  } else {
    uint32_t idx = FindKey(hi_end);
    uint32_t end_pos = (idx < size_ && keys_[idx] == hi_end) ? (idx + 1) : idx;
    while (end_pos > 0 && out->size() < limit) {
      uint32_t i = --end_pos;
      if (keys_[i] < hi_start) break;
      uint16_t key = keys_[i];
      uint16_t lo_s = (key == hi_start) ? static_cast<uint16_t>(start & 0xFFFFU) : 0;
      uint16_t lo_e = (key == hi_end) ? static_cast<uint16_t>(end & 0xFFFFU) : 65535;
      uint64_t base = high_base | (static_cast<uint64_t>(key) << 16);
      containers_[i].CollectRange(lo_s, lo_e, base, true, skip, limit, out);
    }
  }
}

bool Roaring32::Optimize() {
  bool changed = false;
  for (uint32_t i = 0; i < size_; i++) {
    if (containers_[i].Optimize()) changed = true;
  }
  if (size_ == 0) {
    if (capacity_ > 0) {
      Clear();
      changed = true;
    }
    return changed;
  }
  if (capacity_ > size_) {
    auto* new_keys = static_cast<uint16_t*>(RMAlloc(sizeof(uint16_t) * size_));
    auto* new_containers = static_cast<Container*>(RMAlloc(sizeof(Container) * size_));
    std::memcpy(new_keys, keys_, sizeof(uint16_t) * size_);
    for (uint32_t i = 0; i < size_; i++) {
      new (&new_containers[i]) Container(std::move(containers_[i]));
      containers_[i].~Container();
    }
    RMFree(keys_);
    RMFree(containers_);
    keys_ = new_keys;
    containers_ = new_containers;
    capacity_ = size_;
    changed = true;
  }
  return changed;
}

size_t Roaring32::ChildMemoryUsage() const {
  size_t mem = 0;
  if (keys_) mem += RMMallocSize(keys_, sizeof(uint16_t) * capacity_);
  if (containers_) mem += RMMallocSize(containers_, sizeof(Container) * capacity_);
  for (uint32_t i = 0; i < size_; i++) {
    mem += containers_[i].MemoryUsage();
  }
  return mem;
}

size_t Roaring32::MemoryUsage() const {
  return sizeof(Roaring32) + ChildMemoryUsage();
}

void Roaring32::AccumulateStats(Roaring32Stats* stats) const {
  for (uint32_t i = 0; i < size_; i++) {
    switch (containers_[i].type) {
      case ContainerType::kArray: stats->n_array++; break;
      case ContainerType::kBitset: stats->n_bitset++; break;
      case ContainerType::kRun: stats->n_run++; break;
    }
  }
}

bool Roaring32::DefragStep(DefragAllocFn fn, DefragShouldStopFn should_stop, void* ctx, bool defrag_headers,
                           uint16_t start_key, uint16_t* next_key, uint32_t* work_count) {
  if (!fn) return true;
  if (defrag_headers) {
    if (keys_) {
      if (void* np = fn(ctx, keys_)) keys_ = static_cast<uint16_t*>(np);
    }
    if (containers_) {
      if (void* np = fn(ctx, containers_)) containers_ = static_cast<Container*>(np);
    }
  }
  uint32_t idx = (start_key == 0) ? 0 : FindKey(start_key);
  for (; idx < size_; idx++) {
    Container& c = containers_[idx];
    if (!c.Empty()) {
      switch (c.type) {
        case ContainerType::kArray: {
          auto* ac = c.AsArray();
          if (ac->data) {
            if (void* np = fn(ctx, ac->data)) ac->data = static_cast<uint16_t*>(np);
          }
          if (void* np = fn(ctx, ac)) c.ptr = np;
          break;
        }
        case ContainerType::kBitset: {
          if (void* np = fn(ctx, c.ptr)) c.ptr = np;
          break;
        }
        case ContainerType::kRun: {
          auto* rc = c.AsRun();
          if (rc->runs) {
            if (void* np = fn(ctx, rc->runs)) rc->runs = static_cast<Run16*>(np);
          }
          if (void* np = fn(ctx, rc)) c.ptr = np;
          break;
        }
      }
    }
    (*work_count)++;
    if (should_stop && ((*work_count & 15U) == 0) && should_stop(ctx)) {
      uint16_t cur_key = keys_[idx];
      if (idx + 1 < size_ && cur_key < 65535) {
        if (next_key) *next_key = static_cast<uint16_t>(cur_key + 1);
        return false;
      }
      return true;
    }
  }
  return true;
}

void Roaring32::Defrag(DefragAllocFn fn, void* ctx) {
  uint32_t work = 0;
  DefragStep(fn, nullptr, ctx, true, 0, nullptr, &work);
}

void Roaring32::Reserve(uint32_t cap) {
  if (cap > capacity_) EnsureCap(cap);
}

namespace {

struct BitsetRecyclePool {
  static constexpr size_t kInlineCap = 64;
  BitsetContainer* inline_buf[kInlineCap];
  size_t inline_len = 0;
  std::vector<BitsetContainer*> overflow;

  ~BitsetRecyclePool() {
    for (size_t i = 0; i < inline_len; i++) FreeRecycledBitset(inline_buf[i]);
    for (auto* bc : overflow) FreeRecycledBitset(bc);
  }

  void Push(BitsetContainer* bc) {
    if (!bc) return;
    if (inline_len < kInlineCap) {
      inline_buf[inline_len++] = bc;
    } else {
      overflow.push_back(bc);
    }
  }

  BitsetContainer* Pop() {
    if (!overflow.empty()) {
      auto* bc = overflow.back();
      overflow.pop_back();
      return bc;
    }
    if (inline_len > 0) return inline_buf[--inline_len];
    return nullptr;
  }
};

void AppendIntersectedContainer(Roaring32* out, BitsetRecyclePool* pool, uint16_t key,
                                const Container& ca, const Container& cb) {
  BitsetContainer* slot =
      (ca.type == ContainerType::kBitset && cb.type == ContainerType::kBitset) ? pool->Pop() : nullptr;
  Container c = ContainerAndReuse(ca, cb, &slot);
  if (slot) pool->Push(slot);
  if (!c.Empty()) out->AppendContainer(key, std::move(c));
}

template <class Fn>
void ForEachCommonContainer(const Roaring32& a, const Roaring32& b, Fn&& on_match) {
  const uint32_t na = a.NumContainers();
  const uint32_t nb = b.NumContainers();
  if (na > nb * 16U || nb > na * 16U) {
    const Roaring32& small = (na <= nb) ? a : b;
    const Roaring32& big = (na <= nb) ? b : a;
    uint32_t j = 0;
    for (uint32_t i = 0; i < small.NumContainers() && j < big.NumContainers(); i++) {
      uint16_t ks = small.KeyAt(i);
      j = GallopLowerBoundIndex(j, big.NumContainers(), ks, [&](uint32_t idx) { return big.KeyAt(idx); });
      if (j < big.NumContainers() && big.KeyAt(j) == ks) {
        on_match(ks, small.ContainerAt(i), big.ContainerAt(j));
        j++;
      }
    }
    return;
  }
  uint32_t i = 0;
  uint32_t j = 0;
  while (i < na && j < nb) {
    uint16_t ka = a.KeyAt(i);
    uint16_t kb = b.KeyAt(j);
    if (ka < kb) {
      i++;
    } else if (ka > kb) {
      j++;
    } else {
      on_match(ka, a.ContainerAt(i), b.ContainerAt(j));
      i++;
      j++;
    }
  }
}

}  // namespace

void Roaring32::AssignAnd(const Roaring32& a, const Roaring32& b) {
  if (this == &a || this == &b) {
    Roaring32 tmp;
    tmp.AssignAnd(a, b);
    *this = std::move(tmp);
    return;
  }
  if (a.Empty() || b.Empty()) {
    Clear();
    return;
  }
  BitsetRecyclePool pool;
  for (uint32_t idx = 0; idx < size_; idx++) {
    if (auto* bc = containers_[idx].ReleaseBitset()) {
      pool.Push(bc);
    }
    containers_[idx].~Container();
  }
  size_ = 0;
  card_ = 0;

  const uint32_t min_n = std::min(a.NumContainers(), b.NumContainers());
  if (min_n > capacity_ && min_n <= 64) EnsureCap(min_n);

  ForEachCommonContainer(a, b, [&](uint16_t key, const Container& ca, const Container& cb) {
    AppendIntersectedContainer(this, &pool, key, ca, cb);
  });
  if (size_ == 0) Clear();
}

// ======================================================================
// Binary 32-bit operations
// ======================================================================

Roaring32 Roaring32And(const Roaring32& a, const Roaring32& b) {
  Roaring32 out;
  out.AssignAnd(a, b);
  return out;
}

Roaring32 Roaring32Or(const Roaring32& a, const Roaring32& b) {
  Roaring32 out;
  uint32_t i = 0;
  uint32_t j = 0;
  while (i < a.NumContainers() && j < b.NumContainers()) {
    uint16_t ka = a.KeyAt(i);
    uint16_t kb = b.KeyAt(j);
    if (ka < kb) {
      out.AppendContainer(ka, a.ContainerAt(i).Clone());
      i++;
    } else if (ka > kb) {
      out.AppendContainer(kb, b.ContainerAt(j).Clone());
      j++;
    } else {
      out.AppendContainer(ka, ContainerOr(a.ContainerAt(i), b.ContainerAt(j)));
      i++;
      j++;
    }
  }
  while (i < a.NumContainers()) {
    out.AppendContainer(a.KeyAt(i), a.ContainerAt(i).Clone());
    i++;
  }
  while (j < b.NumContainers()) {
    out.AppendContainer(b.KeyAt(j), b.ContainerAt(j).Clone());
    j++;
  }
  return out;
}

Roaring32 Roaring32Xor(const Roaring32& a, const Roaring32& b) {
  Roaring32 out;
  uint32_t i = 0;
  uint32_t j = 0;
  while (i < a.NumContainers() && j < b.NumContainers()) {
    uint16_t ka = a.KeyAt(i);
    uint16_t kb = b.KeyAt(j);
    if (ka < kb) {
      out.AppendContainer(ka, a.ContainerAt(i).Clone());
      i++;
    } else if (ka > kb) {
      out.AppendContainer(kb, b.ContainerAt(j).Clone());
      j++;
    } else {
      Container c = ContainerXor(a.ContainerAt(i), b.ContainerAt(j));
      if (!c.Empty()) out.AppendContainer(ka, std::move(c));
      i++;
      j++;
    }
  }
  while (i < a.NumContainers()) {
    out.AppendContainer(a.KeyAt(i), a.ContainerAt(i).Clone());
    i++;
  }
  while (j < b.NumContainers()) {
    out.AppendContainer(b.KeyAt(j), b.ContainerAt(j).Clone());
    j++;
  }
  return out;
}

Roaring32 Roaring32AndNot(const Roaring32& a, const Roaring32& b) {
  Roaring32 out;
  uint32_t i = 0;
  uint32_t j = 0;
  while (i < a.NumContainers() && j < b.NumContainers()) {
    uint16_t ka = a.KeyAt(i);
    uint16_t kb = b.KeyAt(j);
    if (ka < kb) {
      out.AppendContainer(ka, a.ContainerAt(i).Clone());
      i++;
    } else if (ka > kb) {
      j++;
    } else {
      Container c = ContainerAndNot(a.ContainerAt(i), b.ContainerAt(j));
      if (!c.Empty()) out.AppendContainer(ka, std::move(c));
      i++;
      j++;
    }
  }
  while (i < a.NumContainers()) {
    out.AppendContainer(a.KeyAt(i), a.ContainerAt(i).Clone());
    i++;
  }
  return out;
}

uint64_t Roaring32AndCard(const Roaring32& a, const Roaring32& b) {
  uint64_t total = 0;
  uint32_t i = 0;
  uint32_t j = 0;
  while (i < a.NumContainers() && j < b.NumContainers()) {
    uint16_t ka = a.KeyAt(i);
    uint16_t kb = b.KeyAt(j);
    if (ka < kb) i++;
    else if (ka > kb) j++;
    else {
      total += ContainerAndCard(a.ContainerAt(i), b.ContainerAt(j));
      i++;
      j++;
    }
  }
  return total;
}

uint64_t Roaring32OrCard(const Roaring32& a, const Roaring32& b) {
  return a.Cardinality() + b.Cardinality() - Roaring32AndCard(a, b);
}

uint64_t Roaring32XorCard(const Roaring32& a, const Roaring32& b) {
  return a.Cardinality() + b.Cardinality() - 2 * Roaring32AndCard(a, b);
}

uint64_t Roaring32AndNotCard(const Roaring32& a, const Roaring32& b) {
  return a.Cardinality() - Roaring32AndCard(a, b);
}

bool Roaring32Intersects(const Roaring32& a, const Roaring32& b) {
  uint32_t i = 0;
  uint32_t j = 0;
  while (i < a.NumContainers() && j < b.NumContainers()) {
    uint16_t ka = a.KeyAt(i);
    uint16_t kb = b.KeyAt(j);
    if (ka < kb) i++;
    else if (ka > kb) j++;
    else {
      if (ContainerIntersects(a.ContainerAt(i), b.ContainerAt(j))) return true;
      i++;
      j++;
    }
  }
  return false;
}

bool Roaring32IsSubset(const Roaring32& a, const Roaring32& b) {
  if (a.Cardinality() > b.Cardinality()) return false;
  uint32_t i = 0;
  uint32_t j = 0;
  while (i < a.NumContainers()) {
    if (j >= b.NumContainers()) return false;
    uint16_t ka = a.KeyAt(i);
    uint16_t kb = b.KeyAt(j);
    if (ka < kb) return false;
    if (ka > kb) {
      j++;
    } else {
      if (!ContainerIsSubset(a.ContainerAt(i), b.ContainerAt(j))) return false;
      i++;
      j++;
    }
  }
  return true;
}

}  // namespace gemini_bitmap
