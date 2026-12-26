#include "bitmap_container.h"

#include <algorithm>
#include <cstring>

#include "gemini_alloc.h"

namespace gemini_bitmap {

namespace {

constexpr uint16_t kDefaultArrayCap = 4;
constexpr uint16_t kDefaultRunCap = 4;

void NormalizeRunContainer(Container* c) {
  if (!c || c->Empty() || c->type != ContainerType::kRun) return;
  const auto* rc = c->AsRun();
  if (rc->n_runs <= kRunMaxBeforeNormalize) return;
  if (rc->card <= kArrayMaxSize) {
    c->ConvertToArray();
  } else {
    c->ConvertToBitset();
  }
}

ArrayContainer* AllocArray(uint16_t cap) {
  auto* ac = static_cast<ArrayContainer*>(RMAlloc(sizeof(ArrayContainer)));
  ac->size = 0;
  ac->capacity = cap > 0 ? cap : kDefaultArrayCap;
  if (ac->capacity > kArrayMaxSize) ac->capacity = kArrayMaxSize;
  ac->data = static_cast<uint16_t*>(RMAlloc(sizeof(uint16_t) * ac->capacity));
  return ac;
}

void FreeArray(ArrayContainer* ac) {
  if (!ac) return;
  RMFree(ac->data);
  RMFree(ac);
}

void EnsureArrayCap(ArrayContainer* ac, uint32_t needed) {
  if (needed <= ac->capacity) return;
  uint32_t new_cap = ac->capacity ? ac->capacity : kDefaultArrayCap;
  while (new_cap < needed) new_cap *= 2;
  if (new_cap > kArrayMaxSize) new_cap = kArrayMaxSize;
  ac->data = static_cast<uint16_t*>(RMRealloc(ac->data, sizeof(uint16_t) * new_cap));
  ac->capacity = static_cast<uint16_t>(new_cap);
}

BitsetContainer* AllocBitset() {
  return static_cast<BitsetContainer*>(RMCalloc(1, sizeof(BitsetContainer)));
}

BitsetContainer* AllocBitsetUninitialized() {
  return static_cast<BitsetContainer*>(RMAlloc(sizeof(BitsetContainer)));
}

void FreeBitset(BitsetContainer* bc) {
  RMFree(bc);
}

RunContainer* AllocRun(uint16_t cap) {
  auto* rc = static_cast<RunContainer*>(RMAlloc(sizeof(RunContainer)));
  rc->n_runs = 0;
  rc->capacity = cap > 0 ? cap : kDefaultRunCap;
  rc->card = 0;
  rc->runs = static_cast<Run16*>(RMAlloc(sizeof(Run16) * rc->capacity));
  return rc;
}

void FreeRun(RunContainer* rc) {
  if (!rc) return;
  RMFree(rc->runs);
  RMFree(rc);
}

void EnsureRunCap(RunContainer* rc, uint32_t needed) {
  if (needed <= rc->capacity) return;
  uint32_t new_cap = rc->capacity ? rc->capacity : kDefaultRunCap;
  while (new_cap < needed) new_cap *= 2;
  if (new_cap > 32768) new_cap = 32768;
  rc->runs = static_cast<Run16*>(RMRealloc(rc->runs, sizeof(Run16) * new_cap));
  rc->capacity = static_cast<uint16_t>(new_cap);
}

inline uint64_t LowMask(uint32_t bit) {
  // Mask for bits [bit..63]
  return ~0ULL << bit;
}

inline uint64_t HighMask(uint32_t bit) {
  // Mask for bits [0..bit]
  return (bit == 63) ? ~0ULL : ((1ULL << (bit + 1)) - 1);
}

uint32_t BitsetSetRangeWords(uint64_t* words, uint16_t start, uint16_t end) {
  uint32_t ws = start >> 6;
  uint32_t we = end >> 6;
  uint64_t fm = LowMask(start & 63);
  uint64_t lm = HighMask(end & 63);
  uint32_t added = 0;
  if (ws == we) {
    uint64_t mask = fm & lm;
    added = Popcnt64(mask & ~words[ws]);
    words[ws] |= mask;
    return added;
  }
  added += Popcnt64(fm & ~words[ws]);
  words[ws] |= fm;
  for (uint32_t w = ws + 1; w < we; w++) {
    added += 64 - Popcnt64(words[w]);
    words[w] = ~0ULL;
  }
  added += Popcnt64(lm & ~words[we]);
  words[we] |= lm;
  return added;
}

uint32_t BitsetClearRangeWords(uint64_t* words, uint16_t start, uint16_t end) {
  uint32_t ws = start >> 6;
  uint32_t we = end >> 6;
  uint64_t fm = LowMask(start & 63);
  uint64_t lm = HighMask(end & 63);
  uint32_t removed = 0;
  if (ws == we) {
    uint64_t mask = fm & lm;
    removed = Popcnt64(words[ws] & mask);
    words[ws] &= ~mask;
    return removed;
  }
  removed += Popcnt64(words[ws] & fm);
  words[ws] &= ~fm;
  for (uint32_t w = ws + 1; w < we; w++) {
    removed += Popcnt64(words[w]);
    words[w] = 0ULL;
  }
  removed += Popcnt64(words[we] & lm);
  words[we] &= ~lm;
  return removed;
}

int64_t BitsetFlipRangeWords(uint64_t* words, uint16_t start, uint16_t end) {
  uint32_t ws = start >> 6;
  uint32_t we = end >> 6;
  uint64_t fm = LowMask(start & 63);
  uint64_t lm = HighMask(end & 63);
  int64_t delta = 0;
  if (ws == we) {
    uint64_t mask = fm & lm;
    uint32_t before = Popcnt64(words[ws] & mask);
    uint32_t width = static_cast<uint32_t>(end - start) + 1;
    words[ws] ^= mask;
    return static_cast<int64_t>(width) - 2 * static_cast<int64_t>(before);
  }
  uint32_t b0 = Popcnt64(words[ws] & fm);
  delta += static_cast<int64_t>(Popcnt64(fm)) - 2 * static_cast<int64_t>(b0);
  words[ws] ^= fm;
  for (uint32_t w = ws + 1; w < we; w++) {
    uint32_t bw = Popcnt64(words[w]);
    delta += 64 - 2 * static_cast<int64_t>(bw);
    words[w] = ~words[w];
  }
  uint32_t b1 = Popcnt64(words[we] & lm);
  delta += static_cast<int64_t>(Popcnt64(lm)) - 2 * static_cast<int64_t>(b1);
  words[we] ^= lm;
  return delta;
}

uint32_t BitsetRangePopcntWords(const uint64_t* words, uint16_t start, uint16_t end) {
  uint32_t ws = start >> 6;
  uint32_t we = end >> 6;
  uint64_t fm = LowMask(start & 63);
  uint64_t lm = HighMask(end & 63);
  if (ws == we) {
    return Popcnt64(words[ws] & fm & lm);
  }
  uint32_t total = Popcnt64(words[ws] & fm);
  for (uint32_t w = ws + 1; w < we; w++) {
    total += Popcnt64(words[w]);
  }
  total += Popcnt64(words[we] & lm);
  return total;
}

// Binary search in RunContainer: first run with run.End() >= x.
uint16_t RunLowerBoundEnd(const RunContainer* rc, uint16_t x) {
  uint32_t lo = 0;
  uint32_t hi = rc->n_runs;
  while (lo < hi) {
    uint32_t mid = lo + ((hi - lo) >> 1);
    if (rc->runs[mid].End() < x) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return static_cast<uint16_t>(lo);
}

// Galloping search for first index >= pos where arr[idx] >= target.
uint32_t GallopLowerBound(const uint16_t* arr, uint32_t pos, uint32_t len, uint16_t target) {
  if (pos >= len || arr[pos] >= target) return pos;
  uint32_t step = 1;
  uint32_t lo = pos;
  uint32_t hi = pos + step;
  while (hi < len && arr[hi] < target) {
    lo = hi;
    step <<= 1;
    hi = pos + step;
  }
  if (hi > len) hi = len;
  while (lo < hi) {
    uint32_t mid = lo + ((hi - lo) >> 1);
    if (arr[mid] < target) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

uint32_t CountRunsInBitset(const uint64_t* words) {
  uint32_t n_runs = 0;
  uint64_t prev_msb = 0;
  for (size_t i = 0; i < kBitsetWords; i++) {
    uint64_t w = words[i];
    // Rising edge: bit is 1 and previous bit is 0.
    uint64_t shifted = (w << 1) | prev_msb;
    n_runs += Popcnt64(w & ~shifted);
    prev_msb = w >> 63;
  }
  return n_runs;
}

uint32_t CountRunsInArray(const ArrayContainer* ac) {
  if (ac->size == 0) return 0;
  uint32_t n_runs = 1;
  for (uint16_t i = 1; i < ac->size; i++) {
    if (ac->data[i] != ac->data[i - 1] + 1) n_runs++;
  }
  return n_runs;
}

// Select the k-th (0-indexed) set bit inside a single 64-bit word.
uint32_t SelectInWord(uint64_t w, uint32_t k) {
  while (k > 0) {
    w &= (w - 1);
    k--;
  }
  return Ctz64(w);
}

// Compare logical sizes in either direction. Allocator size classes belong
// only in accounting and would make repeated optimization change its answer.
bool PreferRuns(uint32_t n_runs, uint32_t card) {
  if (n_runs > kRunMaxBeforeNormalize) return false;
  const size_t bytes = sizeof(RunContainer) + n_runs * sizeof(Run16);
  return bytes < sizeof(BitsetContainer) &&
         (card > kArrayMaxSize || bytes < sizeof(ArrayContainer) + card * sizeof(uint16_t));
}

RunContainer* RunsFromWords(const uint64_t* words, uint32_t card, uint32_t n_runs) {
  auto* rc = AllocRun(static_cast<uint16_t>(n_runs));
  uint16_t idx = 0;
  uint32_t i = 0;
  while (i < kBitsetWords) {
    uint64_t w = words[i];
    if (w == 0) {
      i++;
      continue;
    }
    uint32_t bit = Ctz64(w);
    uint32_t start = (i << 6) + bit;
    // Advance through contiguous 1s
    w |= (1ULL << bit) - 1;  // fill lower bits with 1
    uint32_t end = start;
    while (w == ~0ULL) {
      i++;
      if (i == kBitsetWords) {
        end = 65535;
        break;
      }
      w = words[i];
    }
    if (i < kBitsetWords) {
      uint32_t zero_bit = Ctz64(~w);
      end = (i << 6) + zero_bit - 1;
      // Clear processed bits in current word by advancing from zero_bit
      // Handle remaining 1s in the same word using a sub-loop
      rc->runs[idx++] = Run16{static_cast<uint16_t>(start), static_cast<uint16_t>(end - start)};
      uint64_t rem = words[i] & (~0ULL << zero_bit);
      while (rem != 0) {
        uint32_t b2 = Ctz64(rem);
        uint32_t s2 = (i << 6) + b2;
        uint64_t filled = rem | ((1ULL << b2) - 1);
        if (filled != ~0ULL) {
          uint32_t z2 = Ctz64(~filled);
          uint32_t e2 = (i << 6) + z2 - 1;
          rc->runs[idx++] = Run16{static_cast<uint16_t>(s2), static_cast<uint16_t>(e2 - s2)};
          rem = words[i] & (~0ULL << z2);
        } else {
          // Extends into next words
          i++;
          while (i < kBitsetWords && words[i] == ~0ULL) i++;
          uint32_t e2 = 65535;
          if (i < kBitsetWords) {
            uint32_t z2 = Ctz64(~words[i]);
            e2 = (i << 6) + z2 - 1;
            rc->runs[idx++] = Run16{static_cast<uint16_t>(s2), static_cast<uint16_t>(e2 - s2)};
            rem = words[i] & (~0ULL << z2);
          } else {
            rc->runs[idx++] = Run16{static_cast<uint16_t>(s2), static_cast<uint16_t>(e2 - s2)};
            rem = 0;
          }
        }
      }
      if (i < kBitsetWords) i++;
    } else {
      rc->runs[idx++] = Run16{static_cast<uint16_t>(start), static_cast<uint16_t>(end - start)};
    }
  }
  rc->n_runs = idx;
  rc->card = card;
  return rc;
}

void RecycleOrFreeBitset(BitsetContainer* bc, BitsetContainer** recycle_slot) {
  if (recycle_slot && !*recycle_slot) {
    *recycle_slot = bc;
  } else {
    FreeBitset(bc);
  }
}

Container ArrayFromBitsetWords(const uint64_t* words, uint32_t card) {
  auto* ac = AllocArray(static_cast<uint16_t>(card));
  uint16_t pos = 0;
  for (uint32_t i = 0; i < kBitsetWords; i++) {
    uint64_t w = words[i];
    uint16_t base = static_cast<uint16_t>(i << 6);
    while (w != 0) {
      ac->data[pos++] = static_cast<uint16_t>(base + Ctz64(w));
      w &= (w - 1);
    }
  }
  ac->size = pos;
  return Container(ContainerType::kArray, ac);
}

// Convert an already-allocated BitsetContainer into the right container type without copying words.
Container ContainerFromOwnedBitset(BitsetContainer* bc, uint32_t card, bool check_runs,
                                   BitsetContainer** recycle_slot = nullptr) {
  if (card == 0) {
    RecycleOrFreeBitset(bc, recycle_slot);
    return Container();
  }
  if (card == kContainerMaxCard) {
    RecycleOrFreeBitset(bc, recycle_slot);
    Run16 full{0, 65535};
    return Container::MakeRunFromRuns(&full, 1, kContainerMaxCard);
  }
  if (check_runs || card <= kArrayMaxSize) {
    const uint32_t runs = CountRunsInBitset(bc->words);
    if (PreferRuns(runs, card)) {
      Container res(ContainerType::kRun, RunsFromWords(bc->words, card, runs));
      RecycleOrFreeBitset(bc, recycle_slot);
      return res;
    }
    if (card <= kArrayMaxSize) {
      Container res = ArrayFromBitsetWords(bc->words, card);
      RecycleOrFreeBitset(bc, recycle_slot);
      return res;
    }
  }
  return Container(ContainerType::kBitset, bc, card);
}

// Choose the most compact representation (Run vs Array vs Bitset) directly from bitset words.
Container ContainerFromBitsetWords(const uint64_t* words, uint32_t card) {
  if (card == 0) return Container();
  if (card == kContainerMaxCard) {
    Run16 full{0, 65535};
    return Container::MakeRunFromRuns(&full, 1, kContainerMaxCard);
  }
  const uint32_t runs = CountRunsInBitset(words);
  if (PreferRuns(runs, card)) return Container(ContainerType::kRun, RunsFromWords(words, card, runs));
  if (card <= kArrayMaxSize) return ArrayFromBitsetWords(words, card);
  return Container::MakeBitsetFromWords(words, card);
}

// Helper: merge a new interval [s, e] into a sorted vector of runs.
void AppendOrMergeRun(std::vector<Run16>* out, uint32_t s, uint32_t e) {
  if (s > e) return;
  if (!out->empty() && out->back().End() + 1 >= s) {
    uint32_t new_end = std::max(out->back().End(), e);
    out->back().length = static_cast<uint16_t>(new_end - out->back().start);
  } else {
    out->push_back(Run16{static_cast<uint16_t>(s), static_cast<uint16_t>(e - s)});
  }
}

}  // namespace

// ======================================================================
// Container lifecycle & factories
// ======================================================================

void Container::Destroy() {
  if (!ptr) return;
  switch (type) {
    case ContainerType::kArray:
      FreeArray(AsArray());
      break;
    case ContainerType::kBitset:
      FreeBitset(AsBitset());
      break;
    case ContainerType::kRun:
      FreeRun(AsRun());
      break;
  }
  bitset_card = 0;
  ptr = nullptr;
}

Container Container::Clone() const {
  if (!ptr) return Container();
  switch (type) {
    case ContainerType::kArray: {
      const auto* ac = AsArray();
      return MakeArrayFromSorted(ac->data, ac->size);
    }
    case ContainerType::kBitset: {
      const auto* bc = AsBitset();
      return MakeBitsetFromWords(bc->words, bitset_card);
    }
    case ContainerType::kRun: {
      const auto* rc = AsRun();
      return MakeRunFromRuns(rc->runs, rc->n_runs, rc->card);
    }
  }
  return Container();
}

Container Container::MakeSingle(uint16_t x) {
  auto* ac = AllocArray(kDefaultArrayCap);
  ac->data[0] = x;
  ac->size = 1;
  return Container(ContainerType::kArray, ac);
}

Container Container::MakeRange(uint16_t start, uint16_t end) {
  if (start > end) return Container();
  uint32_t len = static_cast<uint32_t>(end - start) + 1;
  if (len <= 2) {
    auto* ac = AllocArray(static_cast<uint16_t>(len));
    for (uint32_t i = 0; i < len; i++) ac->data[i] = static_cast<uint16_t>(start + i);
    ac->size = static_cast<uint16_t>(len);
    return Container(ContainerType::kArray, ac);
  }
  Run16 r{start, static_cast<uint16_t>(end - start)};
  return MakeRunFromRuns(&r, 1, len);
}

Container Container::MakeArrayFromSorted(const uint16_t* vals, uint32_t count) {
  if (count == 0) return Container();
  if (count > kArrayMaxSize) {
    auto* bc = AllocBitset();
    for (uint32_t i = 0; i < count; i++) {
      bc->words[vals[i] >> 6] |= (1ULL << (vals[i] & 63));
    }
    return Container(ContainerType::kBitset, bc, count);
  }
  auto* ac = AllocArray(static_cast<uint16_t>(count));
  std::memcpy(ac->data, vals, sizeof(uint16_t) * count);
  ac->size = static_cast<uint16_t>(count);
  return Container(ContainerType::kArray, ac);
}

Container Container::MakeBitsetFromWords(const uint64_t* words, uint32_t card) {
  auto* bc = AllocBitsetUninitialized();
  std::memcpy(bc->words, words, sizeof(bc->words));
  return Container(ContainerType::kBitset, bc, card);
}

Container Container::MakeRunFromRuns(const Run16* runs, uint16_t n_runs, uint32_t card) {
  if (n_runs == 0 || card == 0) return Container();
  auto* rc = AllocRun(n_runs);
  std::memcpy(rc->runs, runs, sizeof(Run16) * n_runs);
  rc->n_runs = n_runs;
  rc->card = card;
  return Container(ContainerType::kRun, rc);
}

// ======================================================================
// Conversions
// ======================================================================

void Container::ConvertToBitset() {
  if (!ptr || type == ContainerType::kBitset) return;
  auto* bc = AllocBitset();
  uint32_t card = 0;
  if (type == ContainerType::kArray) {
    const auto* ac = AsArray();
    for (uint16_t i = 0; i < ac->size; i++) {
      bc->words[ac->data[i] >> 6] |= (1ULL << (ac->data[i] & 63));
    }
    card = ac->size;
    FreeArray(AsArray());
  } else {
    const auto* rc = AsRun();
    for (uint16_t i = 0; i < rc->n_runs; i++) {
      BitsetSetRangeWords(bc->words, rc->runs[i].start, static_cast<uint16_t>(rc->runs[i].End()));
    }
    card = rc->card;
    FreeRun(AsRun());
  }
  type = ContainerType::kBitset;
  bitset_card = card;
  ptr = bc;
}

void Container::ConvertToArray() {
  if (!ptr || type == ContainerType::kArray) return;
  uint32_t card = Cardinality();
  if (card == 0) {
    Destroy();
    return;
  }
  if (card > kArrayMaxSize) return;
  auto* ac = AllocArray(static_cast<uint16_t>(card));
  ContainerToSortedArray(*this, ac->data);
  ac->size = static_cast<uint16_t>(card);
  Destroy();
  type = ContainerType::kArray;
  ptr = ac;
}

void Container::ConvertToRun() {
  if (!ptr || type == ContainerType::kRun) return;
  if (type == ContainerType::kArray) {
    const auto* ac = AsArray();
    if (ac->size == 0) {
      Destroy();
      return;
    }
    uint32_t n_runs = CountRunsInArray(ac);
    auto* rc = AllocRun(static_cast<uint16_t>(n_runs));
    uint16_t idx = 0;
    uint16_t s = ac->data[0];
    uint16_t prev = s;
    for (uint16_t i = 1; i < ac->size; i++) {
      if (ac->data[i] == prev + 1) {
        prev = ac->data[i];
      } else {
        rc->runs[idx++] = Run16{s, static_cast<uint16_t>(prev - s)};
        s = prev = ac->data[i];
      }
    }
    rc->runs[idx++] = Run16{s, static_cast<uint16_t>(prev - s)};
    rc->n_runs = idx;
    rc->card = ac->size;
    FreeArray(AsArray());
    type = ContainerType::kRun;
    ptr = rc;
  } else {
    const auto* bc = AsBitset();
    if (bitset_card == 0) {
      Destroy();
      return;
    }
    auto* rc = RunsFromWords(bc->words, bitset_card, CountRunsInBitset(bc->words));
    FreeBitset(AsBitset());
    type = ContainerType::kRun;
    bitset_card = 0;
    ptr = rc;
  }
}

void Container::Normalize() {
  if (Empty()) return;
  if (type == ContainerType::kBitset) {
    if (bitset_card <= kArrayMaxSize) {
      ConvertToArray();
    }
  } else if (type == ContainerType::kRun) {
    NormalizeRunContainer(this);
  }
}

bool Container::Optimize() {
  if (!ptr) return false;
  uint32_t card = Cardinality();
  if (card == 0) {
    Destroy();
    return true;
  }
  uint32_t n_runs = 0;
  if (type == ContainerType::kArray) {
    n_runs = CountRunsInArray(AsArray());
  } else if (type == ContainerType::kBitset) {
    n_runs = CountRunsInBitset(AsBitset()->words);
  } else {
    n_runs = AsRun()->n_runs;
  }

  bool changed = false;
  if (PreferRuns(n_runs, card)) {
    if (type != ContainerType::kRun) {
      ConvertToRun();
      changed = true;
    }
    auto* rc = AsRun();
    if (rc->capacity > rc->n_runs) {
      rc->runs = static_cast<Run16*>(RMRealloc(rc->runs, sizeof(Run16) * rc->n_runs));
      rc->capacity = rc->n_runs;
      changed = true;
    }
  } else if (card <= kArrayMaxSize) {
    if (type != ContainerType::kArray) {
      ConvertToArray();
      changed = true;
    }
    auto* ac = AsArray();
    if (ac->capacity > ac->size) {
      ac->data = static_cast<uint16_t*>(RMRealloc(ac->data, sizeof(uint16_t) * ac->size));
      ac->capacity = ac->size;
      changed = true;
    }
  } else {
    if (type != ContainerType::kBitset) {
      ConvertToBitset();
      changed = true;
    }
  }
  return changed;
}

size_t Container::MemoryUsage() const {
  if (!ptr) return 0;
  switch (type) {
    case ContainerType::kArray: {
      const auto* ac = AsArray();
      return RMMallocSize(ac, sizeof(ArrayContainer)) +
             RMMallocSize(ac->data, sizeof(uint16_t) * ac->capacity);
    }
    case ContainerType::kBitset:
      return RMMallocSize(ptr, sizeof(BitsetContainer));
    case ContainerType::kRun: {
      const auto* rc = AsRun();
      return RMMallocSize(rc, sizeof(RunContainer)) +
             RMMallocSize(rc->runs, sizeof(Run16) * rc->capacity);
    }
  }
  return 0;
}

// ======================================================================
// Point & range mutations
// ======================================================================

bool Container::Add(uint16_t x) {
  if (!ptr) {
    *this = MakeSingle(x);
    return true;
  }
  switch (type) {
    case ContainerType::kArray: {
      auto* ac = AsArray();
      uint16_t* it = std::lower_bound(ac->data, ac->data + ac->size, x);
      if (it != ac->data + ac->size && *it == x) return false;
      if (ac->size == kArrayMaxSize) {
        ConvertToBitset();
        return Add(x);
      }
      uint16_t idx = static_cast<uint16_t>(it - ac->data);
      EnsureArrayCap(ac, ac->size + 1);
      if (idx < ac->size) {
        std::memmove(ac->data + idx + 1, ac->data + idx, sizeof(uint16_t) * (ac->size - idx));
      }
      ac->data[idx] = x;
      ac->size++;
      return true;
    }
    case ContainerType::kBitset: {
      auto* bc = AsBitset();
      uint64_t mask = 1ULL << (x & 63);
      uint64_t& w = bc->words[x >> 6];
      if (w & mask) return false;
      w |= mask;
      bitset_card++;
      return true;
    }
    case ContainerType::kRun: {
      auto* rc = AsRun();
      uint16_t idx = RunLowerBoundEnd(rc, x);
      if (idx < rc->n_runs && rc->runs[idx].start <= x) {
        return false;  // Already inside runs[idx]
      }
      bool merge_left = (idx > 0 && rc->runs[idx - 1].End() + 1 == x);
      bool merge_right = (idx < rc->n_runs && rc->runs[idx].start == static_cast<uint32_t>(x) + 1);
      if (merge_left && merge_right) {
        rc->runs[idx - 1].length = static_cast<uint16_t>(rc->runs[idx].End() - rc->runs[idx - 1].start);
        if (idx + 1 < rc->n_runs) {
          std::memmove(rc->runs + idx, rc->runs + idx + 1, sizeof(Run16) * (rc->n_runs - idx - 1));
        }
        rc->n_runs--;
      } else if (merge_left) {
        rc->runs[idx - 1].length++;
      } else if (merge_right) {
        rc->runs[idx].start--;
        rc->runs[idx].length++;
      } else {
        EnsureRunCap(rc, rc->n_runs + 1);
        if (idx < rc->n_runs) {
          std::memmove(rc->runs + idx + 1, rc->runs + idx, sizeof(Run16) * (rc->n_runs - idx));
        }
        rc->runs[idx] = Run16{x, 0};
        rc->n_runs++;
      }
      rc->card++;
      NormalizeRunContainer(this);
      return true;
    }
  }
  return false;
}

bool Container::Remove(uint16_t x) {
  if (!ptr) return false;
  switch (type) {
    case ContainerType::kArray: {
      auto* ac = AsArray();
      uint16_t* it = std::lower_bound(ac->data, ac->data + ac->size, x);
      if (it == ac->data + ac->size || *it != x) return false;
      uint16_t idx = static_cast<uint16_t>(it - ac->data);
      if (idx + 1 < ac->size) {
        std::memmove(ac->data + idx, ac->data + idx + 1, sizeof(uint16_t) * (ac->size - idx - 1));
      }
      ac->size--;
      if (ac->size == 0) Destroy();
      return true;
    }
    case ContainerType::kBitset: {
      auto* bc = AsBitset();
      uint64_t mask = 1ULL << (x & 63);
      uint64_t& w = bc->words[x >> 6];
      if (!(w & mask)) return false;
      w &= ~mask;
      bitset_card--;
      if (bitset_card == 0) {
        Destroy();
      } else if (bitset_card <= kArrayMaxSize) {
        ConvertToArray();
      }
      return true;
    }
    case ContainerType::kRun: {
      auto* rc = AsRun();
      uint16_t idx = RunLowerBoundEnd(rc, x);
      if (idx >= rc->n_runs || rc->runs[idx].start > x) return false;
      Run16& r = rc->runs[idx];
      if (r.length == 0) {
        if (idx + 1 < rc->n_runs) {
          std::memmove(rc->runs + idx, rc->runs + idx + 1, sizeof(Run16) * (rc->n_runs - idx - 1));
        }
        rc->n_runs--;
      } else if (x == r.start) {
        r.start++;
        r.length--;
      } else if (x == r.End()) {
        r.length--;
      } else {
        // Split run into [r.start, x-1] and [x+1, r.End()]
        uint16_t old_end = static_cast<uint16_t>(r.End());
        uint16_t left_len = static_cast<uint16_t>(x - 1 - r.start);
        Run16 right{static_cast<uint16_t>(x + 1), static_cast<uint16_t>(old_end - (x + 1))};
        EnsureRunCap(rc, rc->n_runs + 1);
        rc->runs[idx].length = left_len;
        if (idx + 1 < rc->n_runs) {
          std::memmove(rc->runs + idx + 2, rc->runs + idx + 1, sizeof(Run16) * (rc->n_runs - idx - 1));
        }
        rc->runs[idx + 1] = right;
        rc->n_runs++;
      }
      rc->card--;
      if (rc->card == 0) {
        Destroy();
      } else {
        NormalizeRunContainer(this);
      }
      return true;
    }
  }
  return false;
}

bool Container::Flip(uint16_t x) {
  if (Contains(x)) {
    Remove(x);
    return false;
  }
  Add(x);
  return true;
}

uint32_t Container::AddRange(uint16_t start, uint16_t end) {
  if (start > end) return 0;
  uint32_t width = static_cast<uint32_t>(end - start) + 1;
  if (!ptr) {
    *this = MakeRange(start, end);
    return width;
  }
  if (start == 0 && end == 65535) {
    uint32_t old_card = Cardinality();
    if (old_card == kContainerMaxCard) return 0;
    Destroy();
    Run16 full{0, 65535};
    *this = MakeRunFromRuns(&full, 1, kContainerMaxCard);
    return kContainerMaxCard - old_card;
  }
  if (type == ContainerType::kBitset) {
    auto* bc = AsBitset();
    uint32_t added = BitsetSetRangeWords(bc->words, start, end);
    if (added == 0) return 0;
    bitset_card += added;
    if (bitset_card == kContainerMaxCard) {
      Destroy();
      Run16 full{0, 65535};
      *this = MakeRunFromRuns(&full, 1, kContainerMaxCard);
    }
    return added;
  }
  if (type == ContainerType::kRun) {
    auto* rc = AsRun();
    uint16_t cover_idx = RunLowerBoundEnd(rc, start);
    if (cover_idx < rc->n_runs && rc->runs[cover_idx].start <= start && rc->runs[cover_idx].End() >= end) {
      return 0;
    }
    uint32_t old_card = rc->card;
    std::vector<Run16> merged;
    merged.reserve(rc->n_runs + 1);
    uint32_t s = start;
    uint32_t e = end;
    bool inserted = false;
    for (uint16_t i = 0; i < rc->n_runs; i++) {
      uint32_t rs = rc->runs[i].start;
      uint32_t re = rc->runs[i].End();
      if (re + 1 < s) {
        merged.push_back(rc->runs[i]);
      } else if (e + 1 < rs) {
        if (!inserted) {
          AppendOrMergeRun(&merged, s, e);
          inserted = true;
        }
        merged.push_back(rc->runs[i]);
      } else {
        s = std::min(s, rs);
        e = std::max(e, re);
      }
    }
    if (!inserted) AppendOrMergeRun(&merged, s, e);
    uint32_t new_card = 0;
    for (const auto& r : merged) new_card += r.Card();
    *this = MakeRunFromRuns(merged.data(), static_cast<uint16_t>(merged.size()), new_card);
    NormalizeRunContainer(this);
    return new_card - old_card;
  }
  // ArrayContainer: if range is large, convert to Run or Bitset.
  auto* ac = AsArray();
  uint32_t existing = RangeCardinality(start, end);
  uint32_t added = width - existing;
  if (added == 0) return 0;
  if (ac->size + added > kArrayMaxSize) {
    if (width >= 64) {
      ConvertToRun();
      return AddRange(start, end);
    }
    ConvertToBitset();
    return AddRange(start, end);
  }
  // Small array: build merged sorted array.
  std::vector<uint16_t> out;
  out.reserve(ac->size + added);
  uint16_t i = 0;
  while (i < ac->size && ac->data[i] < start) out.push_back(ac->data[i++]);
  for (uint32_t v = start; v <= end; v++) out.push_back(static_cast<uint16_t>(v));
  while (i < ac->size && ac->data[i] <= end) i++;
  while (i < ac->size) out.push_back(ac->data[i++]);
  *this = MakeArrayFromSorted(out.data(), static_cast<uint32_t>(out.size()));
  return added;
}

uint32_t Container::RemoveRange(uint16_t start, uint16_t end) {
  if (!ptr || start > end) return 0;
  if (start == 0 && end == 65535) {
    uint32_t old_card = Cardinality();
    Destroy();
    return old_card;
  }
  switch (type) {
    case ContainerType::kArray: {
      auto* ac = AsArray();
      uint16_t* lo = std::lower_bound(ac->data, ac->data + ac->size, start);
      uint16_t* hi = std::upper_bound(lo, ac->data + ac->size, end);
      uint32_t removed = static_cast<uint32_t>(hi - lo);
      if (removed == 0) return 0;
      uint32_t tail = static_cast<uint32_t>((ac->data + ac->size) - hi);
      if (tail > 0) std::memmove(lo, hi, sizeof(uint16_t) * tail);
      ac->size = static_cast<uint16_t>(ac->size - removed);
      if (ac->size == 0) Destroy();
      return removed;
    }
    case ContainerType::kBitset: {
      auto* bc = AsBitset();
      uint32_t removed = BitsetClearRangeWords(bc->words, start, end);
      if (removed == 0) return 0;
      bitset_card -= removed;
      if (bitset_card == 0) {
        Destroy();
      } else if (bitset_card <= kArrayMaxSize) {
        uint32_t runs = CountRunsInBitset(bc->words);
        if (PreferRuns(runs, bitset_card)) {
          auto* rc = RunsFromWords(bc->words, bitset_card, runs);
          FreeBitset(bc);
          type = ContainerType::kRun;
          bitset_card = 0;
          ptr = rc;
        } else {
          ConvertToArray();
        }
      }
      return removed;
    }
    case ContainerType::kRun: {
      auto* rc = AsRun();
      uint32_t old_card = rc->card;
      std::vector<Run16> out;
      out.reserve(rc->n_runs + 1);
      for (uint16_t i = 0; i < rc->n_runs; i++) {
        uint32_t rs = rc->runs[i].start;
        uint32_t re = rc->runs[i].End();
        if (re < start || rs > end) {
          out.push_back(rc->runs[i]);
        } else {
          if (rs < start) {
            out.push_back(Run16{static_cast<uint16_t>(rs), static_cast<uint16_t>(start - 1 - rs)});
          }
          if (re > end) {
            out.push_back(Run16{static_cast<uint16_t>(end + 1), static_cast<uint16_t>(re - (end + 1))});
          }
        }
      }
      uint32_t new_card = 0;
      for (const auto& r : out) new_card += r.Card();
      if (new_card == old_card) return 0;
      if (new_card == 0) {
        Destroy();
      } else {
        *this = MakeRunFromRuns(out.data(), static_cast<uint16_t>(out.size()), new_card);
        NormalizeRunContainer(this);
      }
      return old_card - new_card;
    }
  }
  return 0;
}

int64_t Container::FlipRange(uint16_t start, uint16_t end) {
  if (start > end) return 0;
  if (!ptr) {
    uint32_t added = AddRange(start, end);
    return static_cast<int64_t>(added);
  }
  uint32_t old_card = Cardinality();
  if (type == ContainerType::kBitset) {
    auto* bc = AsBitset();
    int64_t delta = BitsetFlipRangeWords(bc->words, start, end);
    bitset_card = static_cast<uint32_t>(static_cast<int64_t>(bitset_card) + delta);
    if (bitset_card == 0) {
      Destroy();
    } else if (bitset_card == kContainerMaxCard) {
      Destroy();
      Run16 full{0, 65535};
      *this = MakeRunFromRuns(&full, 1, kContainerMaxCard);
    } else {
      uint32_t runs = CountRunsInBitset(bc->words);
      if (PreferRuns(runs, bitset_card)) {
        auto* rc = RunsFromWords(bc->words, bitset_card, runs);
        FreeBitset(bc);
        type = ContainerType::kRun;
        bitset_card = 0;
        ptr = rc;
      } else if (bitset_card <= kArrayMaxSize) {
        ConvertToArray();
      }
    }
    return delta;
  }
  // Use ContainerXor with MakeRange(start, end) for Array & Run cleanly.
  Container mask = MakeRange(start, end);
  Container res = ContainerXor(*this, mask);
  uint32_t new_card = res.Cardinality();
  *this = std::move(res);
  return static_cast<int64_t>(new_card) - static_cast<int64_t>(old_card);
}

// ======================================================================
// Queries
// ======================================================================

bool Container::Contains(uint16_t x) const {
  if (!ptr) return false;
  switch (type) {
    case ContainerType::kArray: {
      const auto* ac = AsArray();
      return std::binary_search(ac->data, ac->data + ac->size, x);
    }
    case ContainerType::kBitset: {
      const auto* bc = AsBitset();
      return (bc->words[x >> 6] & (1ULL << (x & 63))) != 0;
    }
    case ContainerType::kRun: {
      const auto* rc = AsRun();
      uint16_t idx = RunLowerBoundEnd(rc, x);
      return idx < rc->n_runs && rc->runs[idx].start <= x;
    }
  }
  return false;
}

uint32_t Container::Cardinality() const {
  if (!ptr) return 0;
  switch (type) {
    case ContainerType::kArray:
      return AsArray()->size;
    case ContainerType::kBitset:
      return bitset_card;
    case ContainerType::kRun:
      return AsRun()->card;
  }
  return 0;
}

uint32_t Container::RangeCardinality(uint16_t start, uint16_t end) const {
  if (!ptr || start > end) return 0;
  if (start == 0 && end == 65535) return Cardinality();
  switch (type) {
    case ContainerType::kArray: {
      const auto* ac = AsArray();
      const uint16_t* data_end = ac->data + ac->size;
      const uint16_t* lo = std::lower_bound(static_cast<const uint16_t*>(ac->data), data_end, start);
      const uint16_t* hi = std::upper_bound(lo, data_end, end);
      return static_cast<uint32_t>(hi - lo);
    }
    case ContainerType::kBitset:
      return BitsetRangePopcntWords(AsBitset()->words, start, end);
    case ContainerType::kRun: {
      const auto* rc = AsRun();
      uint32_t total = 0;
      uint16_t idx = RunLowerBoundEnd(rc, start);
      for (uint16_t i = idx; i < rc->n_runs; i++) {
        uint32_t rs = rc->runs[i].start;
        if (rs > end) break;
        uint32_t re = rc->runs[i].End();
        uint32_t lo = std::max(rs, static_cast<uint32_t>(start));
        uint32_t hi = std::min(re, static_cast<uint32_t>(end));
        if (lo <= hi) total += (hi - lo + 1);
      }
      return total;
    }
  }
  return 0;
}

uint16_t Container::Min() const {
  switch (type) {
    case ContainerType::kArray:
      return AsArray()->data[0];
    case ContainerType::kBitset: {
      const auto* bc = AsBitset();
      for (uint32_t i = 0; i < kBitsetWords; i++) {
        if (bc->words[i] != 0) return static_cast<uint16_t>((i << 6) + Ctz64(bc->words[i]));
      }
      return 0;
    }
    case ContainerType::kRun:
      return AsRun()->runs[0].start;
  }
  return 0;
}

uint16_t Container::Max() const {
  switch (type) {
    case ContainerType::kArray: {
      const auto* ac = AsArray();
      return ac->data[ac->size - 1];
    }
    case ContainerType::kBitset: {
      const auto* bc = AsBitset();
      for (int i = static_cast<int>(kBitsetWords) - 1; i >= 0; i--) {
        if (bc->words[i] != 0) return static_cast<uint16_t>((i << 6) + (63 - Clz64(bc->words[i])));
      }
      return 0;
    }
    case ContainerType::kRun: {
      const auto* rc = AsRun();
      return static_cast<uint16_t>(rc->runs[rc->n_runs - 1].End());
    }
  }
  return 0;
}

uint32_t Container::Rank(uint16_t x) const {
  return RangeCardinality(0, x);
}

uint16_t Container::Select(uint32_t rank) const {
  switch (type) {
    case ContainerType::kArray:
      return AsArray()->data[rank];
    case ContainerType::kBitset: {
      const auto* bc = AsBitset();
      uint32_t rem = rank;
      for (uint32_t i = 0; i < kBitsetWords; i++) {
        uint32_t c = Popcnt64(bc->words[i]);
        if (rem < c) {
          return static_cast<uint16_t>((i << 6) + SelectInWord(bc->words[i], rem));
        }
        rem -= c;
      }
      return 65535;
    }
    case ContainerType::kRun: {
      const auto* rc = AsRun();
      uint32_t rem = rank;
      for (uint16_t i = 0; i < rc->n_runs; i++) {
        uint32_t c = rc->runs[i].Card();
        if (rem < c) {
          return static_cast<uint16_t>(rc->runs[i].start + rem);
        }
        rem -= c;
      }
      return 65535;
    }
  }
  return 0;
}

bool Container::Next(uint16_t x, uint16_t* out) const {
  if (!ptr) return false;
  switch (type) {
    case ContainerType::kArray: {
      const auto* ac = AsArray();
      const uint16_t* it = std::lower_bound(ac->data, ac->data + ac->size, x);
      if (it == ac->data + ac->size) return false;
      *out = *it;
      return true;
    }
    case ContainerType::kBitset: {
      const auto* bc = AsBitset();
      uint32_t wi = x >> 6;
      uint64_t w = bc->words[wi] & LowMask(x & 63);
      if (w != 0) {
        *out = static_cast<uint16_t>((wi << 6) + Ctz64(w));
        return true;
      }
      for (uint32_t i = wi + 1; i < kBitsetWords; i++) {
        if (bc->words[i] != 0) {
          *out = static_cast<uint16_t>((i << 6) + Ctz64(bc->words[i]));
          return true;
        }
      }
      return false;
    }
    case ContainerType::kRun: {
      const auto* rc = AsRun();
      uint16_t idx = RunLowerBoundEnd(rc, x);
      if (idx >= rc->n_runs) return false;
      *out = (rc->runs[idx].start <= x) ? x : rc->runs[idx].start;
      return true;
    }
  }
  return false;
}

bool Container::Prev(uint16_t x, uint16_t* out) const {
  if (!ptr) return false;
  switch (type) {
    case ContainerType::kArray: {
      const auto* ac = AsArray();
      const uint16_t* it = std::upper_bound(ac->data, ac->data + ac->size, x);
      if (it == ac->data) return false;
      *out = *(it - 1);
      return true;
    }
    case ContainerType::kBitset: {
      const auto* bc = AsBitset();
      uint32_t wi = x >> 6;
      uint64_t w = bc->words[wi] & HighMask(x & 63);
      if (w != 0) {
        *out = static_cast<uint16_t>((wi << 6) + (63 - Clz64(w)));
        return true;
      }
      for (int i = static_cast<int>(wi) - 1; i >= 0; i--) {
        if (bc->words[i] != 0) {
          *out = static_cast<uint16_t>((i << 6) + (63 - Clz64(bc->words[i])));
          return true;
        }
      }
      return false;
    }
    case ContainerType::kRun: {
      const auto* rc = AsRun();
      uint16_t idx = RunLowerBoundEnd(rc, x);
      if (idx < rc->n_runs && rc->runs[idx].start <= x) {
        *out = x;
        return true;
      }
      if (idx == 0) return false;
      *out = static_cast<uint16_t>(rc->runs[idx - 1].End());
      return true;
    }
  }
  return false;
}

void Container::CollectRange(uint16_t start, uint16_t end, uint64_t base, bool rev,
                             uint64_t* skip, uint64_t limit, std::vector<uint64_t>* out) const {
  if (!ptr || start > end || out->size() >= limit) return;
  uint32_t rc_card = RangeCardinality(start, end);
  if (rc_card == 0) return;
  if (*skip >= rc_card) {
    *skip -= rc_card;
    return;
  }

  switch (type) {
    case ContainerType::kArray: {
      const auto* ac = AsArray();
      const uint16_t* data_end = ac->data + ac->size;
      const uint16_t* lo = std::lower_bound(static_cast<const uint16_t*>(ac->data), data_end, start);
      const uint16_t* hi = std::upper_bound(lo, data_end, end);
      if (!rev) {
        lo += *skip;
        *skip = 0;
        while (lo < hi && out->size() < limit) {
          out->push_back(base + *lo++);
        }
      } else {
        hi -= *skip;
        *skip = 0;
        while (hi > lo && out->size() < limit) {
          out->push_back(base + *--hi);
        }
      }
      return;
    }
    case ContainerType::kBitset: {
      const auto* bc = AsBitset();
      uint32_t ws = start >> 6;
      uint32_t we = end >> 6;
      uint64_t fm = LowMask(start & 63);
      uint64_t lm = HighMask(end & 63);
      if (!rev) {
        for (uint32_t wi = ws; wi <= we && out->size() < limit; wi++) {
          uint64_t w = bc->words[wi];
          if (wi == ws) w &= fm;
          if (wi == we) w &= lm;
          if (w == 0) continue;
          uint32_t wc = Popcnt64(w);
          if (*skip >= wc) {
            *skip -= wc;
            continue;
          }
          while (*skip > 0) {
            w &= (w - 1);
            (*skip)--;
          }
          uint64_t wbase = base + (wi << 6);
          while (w != 0 && out->size() < limit) {
            out->push_back(wbase + Ctz64(w));
            w &= (w - 1);
          }
        }
      } else {
        for (int wi = static_cast<int>(we); wi >= static_cast<int>(ws) && out->size() < limit; wi--) {
          uint64_t w = bc->words[wi];
          if (wi == static_cast<int>(ws)) w &= fm;
          if (wi == static_cast<int>(we)) w &= lm;
          if (w == 0) continue;
          uint32_t wc = Popcnt64(w);
          if (*skip >= wc) {
            *skip -= wc;
            continue;
          }
          uint64_t wbase = base + (static_cast<uint64_t>(wi) << 6);
          while (w != 0 && out->size() < limit) {
            uint32_t bit = 63 - Clz64(w);
            w &= ~(1ULL << bit);
            if (*skip > 0) {
              (*skip)--;
              continue;
            }
            out->push_back(wbase + bit);
          }
        }
      }
      return;
    }
    case ContainerType::kRun: {
      const auto* rc = AsRun();
      if (!rev) {
        uint16_t idx = RunLowerBoundEnd(rc, start);
        for (uint16_t i = idx; i < rc->n_runs && out->size() < limit; i++) {
          uint32_t rs = rc->runs[i].start;
          if (rs > end) break;
          uint32_t re = rc->runs[i].End();
          uint32_t lo = std::max(rs, static_cast<uint32_t>(start));
          uint32_t hi = std::min(re, static_cast<uint32_t>(end));
          uint32_t len = hi - lo + 1;
          if (*skip >= len) {
            *skip -= len;
            continue;
          }
          lo += static_cast<uint32_t>(*skip);
          *skip = 0;
          for (uint32_t v = lo; v <= hi && out->size() < limit; v++) {
            out->push_back(base + v);
          }
        }
      } else {
        uint16_t idx = RunLowerBoundEnd(rc, end);
        int i = (idx < rc->n_runs && rc->runs[idx].start <= end) ? idx : (static_cast<int>(idx) - 1);
        for (; i >= 0 && out->size() < limit; i--) {
          uint32_t re = rc->runs[i].End();
          if (re < start) break;
          uint32_t rs = rc->runs[i].start;
          uint32_t lo = std::max(rs, static_cast<uint32_t>(start));
          uint32_t hi = std::min(re, static_cast<uint32_t>(end));
          uint32_t len = hi - lo + 1;
          if (*skip >= len) {
            *skip -= len;
            continue;
          }
          hi -= static_cast<uint32_t>(*skip);
          *skip = 0;
          for (int32_t v = static_cast<int32_t>(hi); v >= static_cast<int32_t>(lo) && out->size() < limit; v--) {
            out->push_back(base + static_cast<uint64_t>(v));
          }
        }
      }
      return;
    }
  }
}

// ======================================================================
// Helpers for extraction / bitset accumulation
// ======================================================================

void ContainerToSortedArray(const Container& c, uint16_t* out) {
  if (c.Empty()) return;
  switch (c.type) {
    case ContainerType::kArray: {
      const auto* ac = c.AsArray();
      std::memcpy(out, ac->data, sizeof(uint16_t) * ac->size);
      return;
    }
    case ContainerType::kBitset: {
      const auto* bc = c.AsBitset();
      uint32_t pos = 0;
      for (uint32_t i = 0; i < kBitsetWords; i++) {
        uint64_t w = bc->words[i];
        uint16_t base = static_cast<uint16_t>(i << 6);
        while (w != 0) {
          out[pos++] = static_cast<uint16_t>(base + Ctz64(w));
          w &= (w - 1);
        }
      }
      return;
    }
    case ContainerType::kRun: {
      const auto* rc = c.AsRun();
      uint32_t pos = 0;
      for (uint16_t i = 0; i < rc->n_runs; i++) {
        uint32_t s = rc->runs[i].start;
        uint32_t e = rc->runs[i].End();
        for (uint32_t v = s; v <= e; v++) {
          out[pos++] = static_cast<uint16_t>(v);
        }
      }
      return;
    }
  }
}

void ContainerOrIntoBitset(const Container& c, uint64_t* words) {
  if (c.Empty()) return;
  switch (c.type) {
    case ContainerType::kArray: {
      const auto* ac = c.AsArray();
      for (uint16_t i = 0; i < ac->size; i++) {
        words[ac->data[i] >> 6] |= (1ULL << (ac->data[i] & 63));
      }
      return;
    }
    case ContainerType::kBitset: {
      const auto* bc = c.AsBitset();
      for (size_t i = 0; i < kBitsetWords; i++) {
        words[i] |= bc->words[i];
      }
      return;
    }
    case ContainerType::kRun: {
      const auto* rc = c.AsRun();
      for (uint16_t i = 0; i < rc->n_runs; i++) {
        BitsetSetRangeWords(words, rc->runs[i].start, static_cast<uint16_t>(rc->runs[i].End()));
      }
      return;
    }
  }
}

void ContainerXorIntoBitset(const Container& c, uint64_t* words) {
  if (c.Empty()) return;
  switch (c.type) {
    case ContainerType::kArray: {
      const auto* ac = c.AsArray();
      for (uint16_t i = 0; i < ac->size; i++) {
        words[ac->data[i] >> 6] ^= (1ULL << (ac->data[i] & 63));
      }
      return;
    }
    case ContainerType::kBitset: {
      const auto* bc = c.AsBitset();
      for (size_t i = 0; i < kBitsetWords; i++) {
        words[i] ^= bc->words[i];
      }
      return;
    }
    case ContainerType::kRun: {
      const auto* rc = c.AsRun();
      for (uint16_t i = 0; i < rc->n_runs; i++) {
        BitsetFlipRangeWords(words, rc->runs[i].start, static_cast<uint16_t>(rc->runs[i].End()));
      }
      return;
    }
  }
}

void ContainerAndIntoBitset(const Container& c, uint64_t* words) {
  if (c.Empty()) {
    std::memset(words, 0, kBitsetWords * sizeof(uint64_t));
    return;
  }
  switch (c.type) {
    case ContainerType::kArray: {
      const auto* ac = c.AsArray();
      uint16_t kept[kArrayMaxSize];
      uint16_t n = 0;
      for (uint16_t i = 0; i < ac->size; i++) {
        uint16_t v = ac->data[i];
        if ((words[v >> 6] & (1ULL << (v & 63))) != 0) kept[n++] = v;
      }
      std::memset(words, 0, kBitsetWords * sizeof(uint64_t));
      for (uint16_t i = 0; i < n; i++) {
        words[kept[i] >> 6] |= (1ULL << (kept[i] & 63));
      }
      return;
    }
    case ContainerType::kBitset: {
      const auto* bc = c.AsBitset();
      for (size_t i = 0; i < kBitsetWords; i++) {
        words[i] &= bc->words[i];
      }
      return;
    }
    case ContainerType::kRun: {
      const auto* rc = c.AsRun();
      if (rc->n_runs == 0) {
        std::memset(words, 0, kBitsetWords * sizeof(uint64_t));
        return;
      }
      if (rc->runs[0].start > 0) {
        BitsetClearRangeWords(words, 0, static_cast<uint16_t>(rc->runs[0].start - 1));
      }
      for (uint16_t i = 0; i + 1 < rc->n_runs; i++) {
        uint32_t gap_s = rc->runs[i].End() + 1;
        uint32_t gap_e = static_cast<uint32_t>(rc->runs[i + 1].start) - 1;
        if (gap_s <= gap_e) {
          BitsetClearRangeWords(words, static_cast<uint16_t>(gap_s), static_cast<uint16_t>(gap_e));
        }
      }
      uint32_t last_end = rc->runs[rc->n_runs - 1].End();
      if (last_end < 65535) {
        BitsetClearRangeWords(words, static_cast<uint16_t>(last_end + 1), 65535);
      }
      return;
    }
  }
}

void ContainerAndNotIntoBitset(const Container& c, uint64_t* words) {
  if (c.Empty()) return;
  switch (c.type) {
    case ContainerType::kArray: {
      const auto* ac = c.AsArray();
      for (uint16_t i = 0; i < ac->size; i++) {
        words[ac->data[i] >> 6] &= ~(1ULL << (ac->data[i] & 63));
      }
      return;
    }
    case ContainerType::kBitset: {
      const auto* bc = c.AsBitset();
      for (size_t i = 0; i < kBitsetWords; i++) {
        words[i] &= ~bc->words[i];
      }
      return;
    }
    case ContainerType::kRun: {
      const auto* rc = c.AsRun();
      for (uint16_t i = 0; i < rc->n_runs; i++) {
        BitsetClearRangeWords(words, rc->runs[i].start, static_cast<uint16_t>(rc->runs[i].End()));
      }
      return;
    }
  }
}

uint32_t ContainerAndBitsetCard(const Container& c, const uint64_t* words) {
  if (c.Empty()) return 0;
  switch (c.type) {
    case ContainerType::kArray: {
      const auto* ac = c.AsArray();
      uint32_t count = 0;
      for (uint16_t i = 0; i < ac->size; i++) {
        uint16_t v = ac->data[i];
        count += static_cast<uint32_t>((words[v >> 6] >> (v & 63)) & 1ULL);
      }
      return count;
    }
    case ContainerType::kBitset:
      return BitsetAndPopcnt(c.AsBitset()->words, words);
    case ContainerType::kRun: {
      const auto* rc = c.AsRun();
      uint32_t count = 0;
      for (uint16_t i = 0; i < rc->n_runs; i++) {
        count += BitsetRangePopcntWords(words, rc->runs[i].start, static_cast<uint16_t>(rc->runs[i].End()));
      }
      return count;
    }
  }
  return 0;
}

// ======================================================================
// Binary container operations
// ======================================================================

namespace {

Container ArrayAndArray(const ArrayContainer* a, const ArrayContainer* b) {
  if (a->size > b->size) std::swap(a, b);
  std::vector<uint16_t> out;
  out.reserve(a->size);
  if (a->size * 16 < b->size) {
    // Skewed: galloping search
    uint32_t j = 0;
    for (uint32_t i = 0; i < a->size && j < b->size; i++) {
      j = GallopLowerBound(b->data, j, b->size, a->data[i]);
      if (j < b->size && b->data[j] == a->data[i]) {
        out.push_back(a->data[i]);
        j++;
      }
    }
  } else {
    uint32_t i = 0;
    uint32_t j = 0;
    while (i < a->size && j < b->size) {
      if (a->data[i] < b->data[j]) {
        i++;
      } else if (a->data[i] > b->data[j]) {
        j++;
      } else {
        out.push_back(a->data[i]);
        i++;
        j++;
      }
    }
  }
  return Container::MakeArrayFromSorted(out.data(), static_cast<uint32_t>(out.size()));
}

uint32_t ArrayAndArrayCard(const ArrayContainer* a, const ArrayContainer* b) {
  if (a->size > b->size) std::swap(a, b);
  uint32_t cnt = 0;
  if (a->size * 16 < b->size) {
    uint32_t j = 0;
    for (uint32_t i = 0; i < a->size && j < b->size; i++) {
      j = GallopLowerBound(b->data, j, b->size, a->data[i]);
      if (j < b->size && b->data[j] == a->data[i]) {
        cnt++;
        j++;
      }
    }
  } else {
    uint32_t i = 0;
    uint32_t j = 0;
    while (i < a->size && j < b->size) {
      if (a->data[i] < b->data[j]) i++;
      else if (a->data[i] > b->data[j]) j++;
      else { cnt++; i++; j++; }
    }
  }
  return cnt;
}

Container ArrayAndBitset(const ArrayContainer* ac, const BitsetContainer* bc) {
  std::vector<uint16_t> out;
  out.reserve(ac->size);
  for (uint16_t i = 0; i < ac->size; i++) {
    uint16_t v = ac->data[i];
    if (bc->words[v >> 6] & (1ULL << (v & 63))) out.push_back(v);
  }
  return Container::MakeArrayFromSorted(out.data(), static_cast<uint32_t>(out.size()));
}

uint32_t ArrayAndBitsetCard(const ArrayContainer* ac, const BitsetContainer* bc) {
  uint32_t cnt = 0;
  for (uint16_t i = 0; i < ac->size; i++) {
    uint16_t v = ac->data[i];
    cnt += (bc->words[v >> 6] >> (v & 63)) & 1U;
  }
  return cnt;
}

Container RunAndRun(const RunContainer* a, const RunContainer* b) {
  std::vector<Run16> out;
  uint32_t card = 0;
  uint16_t i = 0;
  uint16_t j = 0;
  while (i < a->n_runs && j < b->n_runs) {
    uint32_t s = std::max<uint32_t>(a->runs[i].start, b->runs[j].start);
    uint32_t e = std::min<uint32_t>(a->runs[i].End(), b->runs[j].End());
    if (s <= e) {
      out.push_back(Run16{static_cast<uint16_t>(s), static_cast<uint16_t>(e - s)});
      card += (e - s + 1);
    }
    if (a->runs[i].End() < b->runs[j].End()) i++;
    else j++;
  }
  Container res = Container::MakeRunFromRuns(out.data(), static_cast<uint16_t>(out.size()), card);
  NormalizeRunContainer(&res);
  return res;
}

uint32_t RunAndRunCard(const RunContainer* a, const RunContainer* b) {
  uint32_t card = 0;
  uint16_t i = 0;
  uint16_t j = 0;
  while (i < a->n_runs && j < b->n_runs) {
    uint32_t s = std::max<uint32_t>(a->runs[i].start, b->runs[j].start);
    uint32_t e = std::min<uint32_t>(a->runs[i].End(), b->runs[j].End());
    if (s <= e) card += (e - s + 1);
    if (a->runs[i].End() < b->runs[j].End()) i++;
    else j++;
  }
  return card;
}

Container ArrayAndRun(const ArrayContainer* ac, const RunContainer* rc) {
  std::vector<uint16_t> out;
  out.reserve(ac->size);
  uint16_t r = 0;
  for (uint16_t i = 0; i < ac->size && r < rc->n_runs; i++) {
    uint16_t v = ac->data[i];
    while (r < rc->n_runs && rc->runs[r].End() < v) r++;
    if (r < rc->n_runs && rc->runs[r].start <= v) out.push_back(v);
  }
  return Container::MakeArrayFromSorted(out.data(), static_cast<uint32_t>(out.size()));
}

uint32_t ArrayAndRunCard(const ArrayContainer* ac, const RunContainer* rc) {
  uint32_t cnt = 0;
  uint16_t r = 0;
  for (uint16_t i = 0; i < ac->size && r < rc->n_runs; i++) {
    uint16_t v = ac->data[i];
    while (r < rc->n_runs && rc->runs[r].End() < v) r++;
    if (r < rc->n_runs && rc->runs[r].start <= v) cnt++;
  }
  return cnt;
}

uint32_t RunAndBitsetCard(const RunContainer* rc, const BitsetContainer* bc) {
  uint32_t cnt = 0;
  for (uint16_t i = 0; i < rc->n_runs; i++) {
    cnt += BitsetRangePopcntWords(bc->words, rc->runs[i].start, static_cast<uint16_t>(rc->runs[i].End()));
  }
  return cnt;
}

Container RunAndBitset(const RunContainer* rc, const BitsetContainer* bc) {
  uint64_t words[kBitsetWords] = {};
  uint32_t card = 0;
  for (uint16_t i = 0; i < rc->n_runs; i++) {
    uint16_t s = rc->runs[i].start;
    uint16_t e = static_cast<uint16_t>(rc->runs[i].End());
    uint32_t ws = s >> 6;
    uint32_t we = e >> 6;
    uint64_t fm = LowMask(s & 63);
    uint64_t lm = HighMask(e & 63);
    if (ws == we) {
      uint64_t w = bc->words[ws] & fm & lm;
      words[ws] |= w;
      card += Popcnt64(w);
    } else {
      uint64_t w0 = bc->words[ws] & fm;
      words[ws] |= w0;
      card += Popcnt64(w0);
      for (uint32_t w = ws + 1; w < we; w++) {
        words[w] = bc->words[w];
        card += Popcnt64(words[w]);
      }
      uint64_t w1 = bc->words[we] & lm;
      words[we] |= w1;
      card += Popcnt64(w1);
    }
  }
  return ContainerFromBitsetWords(words, card);
}

}  // namespace

void FreeRecycledBitset(BitsetContainer* bc) {
  FreeBitset(bc);
}

Container ContainerAndReuse(const Container& a, const Container& b, BitsetContainer** reusable_bc) {
  if (a.Empty() || b.Empty()) return Container();
  if (a.type == ContainerType::kBitset && b.type == ContainerType::kBitset) {
    BitsetContainer* bc = (reusable_bc && *reusable_bc) ? *reusable_bc : AllocBitsetUninitialized();
    if (reusable_bc && *reusable_bc == bc) *reusable_bc = nullptr;
    uint32_t card = BitsetAnd(bc->words, a.AsBitset()->words, b.AsBitset()->words);
    return ContainerFromOwnedBitset(bc, card, /*check_runs=*/false, reusable_bc);
  }
  if (a.type == ContainerType::kArray && b.type == ContainerType::kArray) {
    return ArrayAndArray(a.AsArray(), b.AsArray());
  }
  if (a.type == ContainerType::kArray && b.type == ContainerType::kBitset) {
    return ArrayAndBitset(a.AsArray(), b.AsBitset());
  }
  if (a.type == ContainerType::kBitset && b.type == ContainerType::kArray) {
    return ArrayAndBitset(b.AsArray(), a.AsBitset());
  }
  if (a.type == ContainerType::kRun && b.type == ContainerType::kRun) {
    return RunAndRun(a.AsRun(), b.AsRun());
  }
  if (a.type == ContainerType::kArray && b.type == ContainerType::kRun) {
    return ArrayAndRun(a.AsArray(), b.AsRun());
  }
  if (a.type == ContainerType::kRun && b.type == ContainerType::kArray) {
    return ArrayAndRun(b.AsArray(), a.AsRun());
  }
  if (a.type == ContainerType::kRun && b.type == ContainerType::kBitset) {
    return RunAndBitset(a.AsRun(), b.AsBitset());
  }
  return RunAndBitset(b.AsRun(), a.AsBitset());
}

Container ContainerAnd(const Container& a, const Container& b) {
  return ContainerAndReuse(a, b, nullptr);
}

Container ContainerOr(const Container& a, const Container& b) {
  if (a.Empty()) return b.Clone();
  if (b.Empty()) return a.Clone();
  if (a.Cardinality() == kContainerMaxCard) return a.Clone();
  if (b.Cardinality() == kContainerMaxCard) return b.Clone();

  if (a.type == ContainerType::kBitset && b.type == ContainerType::kBitset) {
    auto* bc = AllocBitsetUninitialized();
    uint32_t card = BitsetOr(bc->words, a.AsBitset()->words, b.AsBitset()->words);
    return ContainerFromOwnedBitset(bc, card, /*check_runs=*/false);
  }
  if (a.type == ContainerType::kArray && b.type == ContainerType::kArray) {
    const auto* aa = a.AsArray();
    const auto* ab = b.AsArray();
    if (static_cast<uint32_t>(aa->size) + ab->size <= kArrayMaxSize) {
      std::vector<uint16_t> out;
      out.reserve(aa->size + ab->size);
      uint16_t i = 0;
      uint16_t j = 0;
      while (i < aa->size && j < ab->size) {
        if (aa->data[i] < ab->data[j]) out.push_back(aa->data[i++]);
        else if (aa->data[i] > ab->data[j]) out.push_back(ab->data[j++]);
        else { out.push_back(aa->data[i++]); j++; }
      }
      while (i < aa->size) out.push_back(aa->data[i++]);
      while (j < ab->size) out.push_back(ab->data[j++]);
      return Container::MakeArrayFromSorted(out.data(), static_cast<uint32_t>(out.size()));
    }
  }
  if (a.type == ContainerType::kRun && b.type == ContainerType::kRun) {
    const auto* ra = a.AsRun();
    const auto* rb = b.AsRun();
    std::vector<Run16> out;
    out.reserve(ra->n_runs + rb->n_runs);
    uint16_t i = 0;
    uint16_t j = 0;
    while (i < ra->n_runs && j < rb->n_runs) {
      if (ra->runs[i].start <= rb->runs[j].start) {
        AppendOrMergeRun(&out, ra->runs[i].start, ra->runs[i].End());
        i++;
      } else {
        AppendOrMergeRun(&out, rb->runs[j].start, rb->runs[j].End());
        j++;
      }
    }
    while (i < ra->n_runs) { AppendOrMergeRun(&out, ra->runs[i].start, ra->runs[i].End()); i++; }
    while (j < rb->n_runs) { AppendOrMergeRun(&out, rb->runs[j].start, rb->runs[j].End()); j++; }
    uint32_t card = 0;
    for (const auto& r : out) card += r.Card();
    Container res = Container::MakeRunFromRuns(out.data(), static_cast<uint16_t>(out.size()), card);
    NormalizeRunContainer(&res);
    return res;
  }
  // General fast bitset accumulation (8 KB L1-resident).
  uint64_t words[kBitsetWords] = {};
  ContainerOrIntoBitset(a, words);
  ContainerOrIntoBitset(b, words);
  uint32_t card = BitsetPopcnt(words);
  return ContainerFromBitsetWords(words, card);
}

Container ContainerXor(const Container& a, const Container& b) {
  if (a.Empty()) return b.Clone();
  if (b.Empty()) return a.Clone();

  if (a.type == ContainerType::kBitset && b.type == ContainerType::kBitset) {
    auto* bc = AllocBitsetUninitialized();
    uint32_t card = BitsetXor(bc->words, a.AsBitset()->words, b.AsBitset()->words);
    return ContainerFromOwnedBitset(bc, card, /*check_runs=*/false);
  }
  if (a.type == ContainerType::kArray && b.type == ContainerType::kArray) {
    const auto* aa = a.AsArray();
    const auto* ab = b.AsArray();
    if (static_cast<uint32_t>(aa->size) + ab->size <= kArrayMaxSize) {
      std::vector<uint16_t> out;
      out.reserve(aa->size + ab->size);
      uint16_t i = 0;
      uint16_t j = 0;
      while (i < aa->size && j < ab->size) {
        if (aa->data[i] < ab->data[j]) out.push_back(aa->data[i++]);
        else if (aa->data[i] > ab->data[j]) out.push_back(ab->data[j++]);
        else { i++; j++; }
      }
      while (i < aa->size) out.push_back(aa->data[i++]);
      while (j < ab->size) out.push_back(ab->data[j++]);
      return Container::MakeArrayFromSorted(out.data(), static_cast<uint32_t>(out.size()));
    }
  }
  uint64_t wa[kBitsetWords] = {};
  uint64_t wb[kBitsetWords] = {};
  ContainerOrIntoBitset(a, wa);
  ContainerOrIntoBitset(b, wb);
  uint64_t res[kBitsetWords];
  uint32_t card = BitsetXor(res, wa, wb);
  return ContainerFromBitsetWords(res, card);
}

Container ContainerAndNot(const Container& a, const Container& b) {
  if (a.Empty()) return Container();
  if (b.Empty()) return a.Clone();
  if (b.Cardinality() == kContainerMaxCard) return Container();

  if (a.type == ContainerType::kBitset && b.type == ContainerType::kBitset) {
    auto* bc = AllocBitsetUninitialized();
    uint32_t card = BitsetAndNot(bc->words, a.AsBitset()->words, b.AsBitset()->words);
    return ContainerFromOwnedBitset(bc, card, /*check_runs=*/false);
  }
  if (a.type == ContainerType::kArray && b.type == ContainerType::kArray) {
    const auto* aa = a.AsArray();
    const auto* ab = b.AsArray();
    std::vector<uint16_t> out;
    out.reserve(aa->size);
    uint16_t i = 0;
    uint16_t j = 0;
    while (i < aa->size && j < ab->size) {
      if (aa->data[i] < ab->data[j]) {
        out.push_back(aa->data[i++]);
      } else if (aa->data[i] > ab->data[j]) {
        j++;
      } else {
        i++;
        j++;
      }
    }
    while (i < aa->size) out.push_back(aa->data[i++]);
    return Container::MakeArrayFromSorted(out.data(), static_cast<uint32_t>(out.size()));
  }
  if (a.type == ContainerType::kArray && b.type == ContainerType::kBitset) {
    const auto* aa = a.AsArray();
    const auto* bb = b.AsBitset();
    std::vector<uint16_t> out;
    out.reserve(aa->size);
    for (uint16_t i = 0; i < aa->size; i++) {
      uint16_t v = aa->data[i];
      if (!(bb->words[v >> 6] & (1ULL << (v & 63)))) out.push_back(v);
    }
    return Container::MakeArrayFromSorted(out.data(), static_cast<uint32_t>(out.size()));
  }
  uint64_t wa[kBitsetWords] = {};
  uint64_t wb[kBitsetWords] = {};
  ContainerOrIntoBitset(a, wa);
  ContainerOrIntoBitset(b, wb);
  uint64_t res[kBitsetWords];
  uint32_t card = BitsetAndNot(res, wa, wb);
  return ContainerFromBitsetWords(res, card);
}

// ======================================================================
// Zero-materialization analytics
// ======================================================================

uint32_t ContainerAndCard(const Container& a, const Container& b) {
  if (a.Empty() || b.Empty()) return 0;
  if (a.type == ContainerType::kBitset && b.type == ContainerType::kBitset) {
    return BitsetAndPopcnt(a.AsBitset()->words, b.AsBitset()->words);
  }
  if (a.type == ContainerType::kArray && b.type == ContainerType::kArray) {
    return ArrayAndArrayCard(a.AsArray(), b.AsArray());
  }
  if (a.type == ContainerType::kArray && b.type == ContainerType::kBitset) {
    return ArrayAndBitsetCard(a.AsArray(), b.AsBitset());
  }
  if (a.type == ContainerType::kBitset && b.type == ContainerType::kArray) {
    return ArrayAndBitsetCard(b.AsArray(), a.AsBitset());
  }
  if (a.type == ContainerType::kRun && b.type == ContainerType::kRun) {
    return RunAndRunCard(a.AsRun(), b.AsRun());
  }
  if (a.type == ContainerType::kArray && b.type == ContainerType::kRun) {
    return ArrayAndRunCard(a.AsArray(), b.AsRun());
  }
  if (a.type == ContainerType::kRun && b.type == ContainerType::kArray) {
    return ArrayAndRunCard(b.AsArray(), a.AsRun());
  }
  if (a.type == ContainerType::kRun && b.type == ContainerType::kBitset) {
    return RunAndBitsetCard(a.AsRun(), b.AsBitset());
  }
  return RunAndBitsetCard(b.AsRun(), a.AsBitset());
}

uint32_t ContainerOrCard(const Container& a, const Container& b) {
  if (a.Empty()) return b.Cardinality();
  if (b.Empty()) return a.Cardinality();
  if (a.type == ContainerType::kBitset && b.type == ContainerType::kBitset) {
    return BitsetOrPopcnt(a.AsBitset()->words, b.AsBitset()->words);
  }
  return a.Cardinality() + b.Cardinality() - ContainerAndCard(a, b);
}

uint32_t ContainerXorCard(const Container& a, const Container& b) {
  if (a.Empty()) return b.Cardinality();
  if (b.Empty()) return a.Cardinality();
  if (a.type == ContainerType::kBitset && b.type == ContainerType::kBitset) {
    return BitsetXorPopcnt(a.AsBitset()->words, b.AsBitset()->words);
  }
  return a.Cardinality() + b.Cardinality() - 2 * ContainerAndCard(a, b);
}

uint32_t ContainerAndNotCard(const Container& a, const Container& b) {
  if (a.Empty()) return 0;
  if (b.Empty()) return a.Cardinality();
  if (a.type == ContainerType::kBitset && b.type == ContainerType::kBitset) {
    return BitsetAndNotPopcnt(a.AsBitset()->words, b.AsBitset()->words);
  }
  return a.Cardinality() - ContainerAndCard(a, b);
}

bool ContainerIntersects(const Container& a, const Container& b) {
  if (a.Empty() || b.Empty()) return false;
  if (a.type == ContainerType::kBitset && b.type == ContainerType::kBitset) {
    return BitsetIntersects(a.AsBitset()->words, b.AsBitset()->words);
  }
  if (a.type == ContainerType::kArray && b.type == ContainerType::kArray) {
    const auto* aa = a.AsArray();
    const auto* ab = b.AsArray();
    if (aa->size > ab->size) std::swap(aa, ab);
    uint32_t j = 0;
    for (uint32_t i = 0; i < aa->size && j < ab->size; i++) {
      j = GallopLowerBound(ab->data, j, ab->size, aa->data[i]);
      if (j < ab->size && ab->data[j] == aa->data[i]) return true;
    }
    return false;
  }
  if (a.type == ContainerType::kArray && b.type == ContainerType::kBitset) {
    const auto* ac = a.AsArray();
    const auto* bc = b.AsBitset();
    for (uint16_t i = 0; i < ac->size; i++) {
      uint16_t v = ac->data[i];
      if (bc->words[v >> 6] & (1ULL << (v & 63))) return true;
    }
    return false;
  }
  if (a.type == ContainerType::kBitset && b.type == ContainerType::kArray) {
    return ContainerIntersects(b, a);
  }
  if (a.type == ContainerType::kRun && b.type == ContainerType::kRun) {
    const auto* ra = a.AsRun();
    const auto* rb = b.AsRun();
    uint16_t i = 0;
    uint16_t j = 0;
    while (i < ra->n_runs && j < rb->n_runs) {
      if (std::max<uint32_t>(ra->runs[i].start, rb->runs[j].start) <=
          std::min<uint32_t>(ra->runs[i].End(), rb->runs[j].End())) {
        return true;
      }
      if (ra->runs[i].End() < rb->runs[j].End()) i++;
      else j++;
    }
    return false;
  }
  return ContainerAndCard(a, b) > 0;
}

bool ContainerIsSubset(const Container& a, const Container& b) {
  if (a.Empty()) return true;
  if (b.Empty()) return false;
  if (a.Cardinality() > b.Cardinality()) return false;
  if (b.Cardinality() == kContainerMaxCard) return true;
  if (a.type == ContainerType::kBitset && b.type == ContainerType::kBitset) {
    return BitsetIsSubset(a.AsBitset()->words, b.AsBitset()->words);
  }
  if (a.type == ContainerType::kArray && b.type == ContainerType::kBitset) {
    const auto* ac = a.AsArray();
    const auto* bc = b.AsBitset();
    for (uint16_t i = 0; i < ac->size; i++) {
      uint16_t v = ac->data[i];
      if (!(bc->words[v >> 6] & (1ULL << (v & 63)))) return false;
    }
    return true;
  }
  return ContainerAndCard(a, b) == a.Cardinality();
}

}  // namespace gemini_bitmap
