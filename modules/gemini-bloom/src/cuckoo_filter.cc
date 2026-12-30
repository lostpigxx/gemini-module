#include "cuckoo_filter.h"
#include "murmur2.h"
#include "gemini_alloc.h"

#include <algorithm>
#include <bit>
#include <climits>
#include <cstring>
#include <utility>

namespace {

constexpr uint32_t kCfFpSeed = 0xd2f4e5c1u;
constexpr uint32_t kCfIndexSeed = 0x5bd1e995u;
constexpr uint32_t kCfAltSeed = 0x9747b28cu;

// MurmurHash2 over the two little-endian fingerprint bytes. Specializing
// the length here avoids a 256 KiB lookup table on the kick/lookup path.
constexpr uint32_t AlternateHash(CfTag fp) {
  constexpr uint32_t m = 0x5bd1e995u;
  uint32_t h = (kCfAltSeed ^ 2u) ^ fp;
  h *= m;
  h ^= h >> 13;
  h *= m;
  h ^= h >> 15;
  return h;
}

// Keep byte-addressable storage for unaligned wire buffers and zero-copy
// adoption on load. A single zero byte does not denote an empty slot.
CfTag ReadSlot(const uint8_t* bucket, uint64_t slot) {
  const auto* ptr = bucket + slot * kCfSlotBytes;
  return static_cast<CfTag>(ptr[0] | (ptr[1] << 8));
}

void WriteSlot(uint8_t* bucket, uint32_t slot, CfTag fp) {
  auto* ptr = bucket + slot * kCfSlotBytes;
  ptr[0] = static_cast<uint8_t>(fp);
  ptr[1] = static_cast<uint8_t>(fp >> 8);
}

constexpr uint64_t kFourOnes = 0x0001000100010001ULL;
constexpr uint64_t kLowBits = 0x7fff7fff7fff7fffULL;

// One high bit per matching 16-bit lane. Mask the high bits before the
// addition so no carry can leak into a neighboring lane.
uint64_t MatchMask(const uint8_t* bytes, CfTag fp) {
  uint64_t word;
  std::memcpy(&word, bytes, sizeof(word));
  const uint64_t x = word ^ (fp * kFourOnes);
  return ~(((x & kLowBits) + kLowBits) | x | kLowBits);
}

uint64_t CountSlots(const uint8_t* bytes, uint64_t slots, CfTag fp) {
  uint64_t count = 0;
  uint64_t i = 0;
  if constexpr (std::endian::native == std::endian::little) {
    for (; i + 4 <= slots; i += 4) count += std::popcount(MatchMask(bytes + i * kCfSlotBytes, fp));
  }
  for (; i < slots; ++i) count += ReadSlot(bytes, i) == fp;
  return count;
}

uint32_t RawIndex(std::span<const std::byte> item) {
  const auto len = static_cast<int>(std::min(item.size(), static_cast<size_t>(INT_MAX)));
  return MurmurHash2(item.data(), len, kCfIndexSeed);
}

// Every lookup, deletion and relocation must use the same pair at each
// power-of-two resolution. CuckooChain::Delete relies on this projection.
std::pair<uint64_t, uint64_t> CandidateBuckets(CfItemHash h, uint64_t numBuckets) {
  const uint64_t first = h.rawIndex & (numBuckets - 1);
  return {first, CfAltIndex(first, h.fp, numBuckets)};
}

// splitmix64 — a fast, stateless bit-mixer used here purely to pick a
// pseudo-random victim bucket/slot during the kick loop. Using a
// deterministic mix of runtime values (rather than <random>'s global
// engine state) keeps CuckooFilter free of hidden mutable global state, so
// behavior is reproducible given the same sequence of operations.
uint64_t Splitmix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ULL;
  uint64_t z = x;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

}  // namespace

CfItemHash CfHashItem(std::span<const std::byte> item) {
  return {CfFingerprint(item), RawIndex(item)};
}

CfTag CfFingerprint(std::span<const std::byte> item) {
  const auto len = static_cast<int>(std::min(item.size(), static_cast<size_t>(INT_MAX)));
  const auto fp = static_cast<CfTag>(MurmurHash2(item.data(), len, kCfFpSeed));
  return fp == 0 ? 1 : fp;
}

uint64_t CfIndexOf(std::span<const std::byte> item, uint64_t numBuckets) {
  return RawIndex(item) & (numBuckets - 1);
}

uint64_t CfAltIndex(uint64_t index, CfTag fp, uint64_t numBuckets) {
  return index ^ (AlternateHash(fp) & (numBuckets - 1));
}

// --- CuckooFilter lifecycle ---

CuckooFilter::~CuckooFilter() {
  if (buckets_) {
    RMFree(buckets_);
    buckets_ = nullptr;
  }
}

CuckooFilter::CuckooFilter(CuckooFilter&& other) noexcept
    : numBuckets_(other.numBuckets_),
      bucketSize_(other.bucketSize_),
      maxIterations_(other.maxIterations_),
      numItems_(other.numItems_),
      buckets_(other.buckets_) {
  other.buckets_ = nullptr;
}

CuckooFilter& CuckooFilter::operator=(CuckooFilter&& other) noexcept {
  if (this != &other) {
    if (buckets_) RMFree(buckets_);
    numBuckets_ = other.numBuckets_;
    bucketSize_ = other.bucketSize_;
    maxIterations_ = other.maxIterations_;
    numItems_ = other.numItems_;
    buckets_ = other.buckets_;
    other.buckets_ = nullptr;
  }
  return *this;
}

std::optional<CuckooFilter> CuckooFilter::Create(uint64_t numBuckets, uint32_t bucketSize,
                                                  uint32_t maxIterations) {
  const uint64_t dataSize = CfLayerDataSize(numBuckets, bucketSize);
  if (!dataSize) return std::nullopt;
  if (maxIterations == 0 || maxIterations > kCfMaxIterations) return std::nullopt;

  CuckooFilter filter;
  filter.numBuckets_ = numBuckets;
  filter.bucketSize_ = bucketSize;
  filter.maxIterations_ = maxIterations;

  filter.buckets_ = static_cast<uint8_t*>(RMCalloc(dataSize, 1));
  if (!filter.buckets_) return std::nullopt;

  return filter;
}

std::optional<CuckooFilter> CuckooFilter::FromLoadedBuffer(uint64_t numBuckets, uint32_t bucketSize,
                                                           uint32_t maxIterations, uint8_t* adoptedBuf) {
  if (!adoptedBuf) return std::nullopt;
  const uint64_t dataSize = CfLayerDataSize(numBuckets, bucketSize);
  if (!dataSize) return std::nullopt;
  if (maxIterations == 0 || maxIterations > kCfMaxIterations) return std::nullopt;

  CuckooFilter filter;
  filter.numBuckets_ = numBuckets;
  filter.bucketSize_ = bucketSize;
  filter.maxIterations_ = maxIterations;
  filter.buckets_ = adoptedBuf;
  filter.RecountItems();
  return filter;
}

std::optional<CuckooFilter> CuckooFilter::Clone() const {
  CuckooFilter copy;
  copy.numBuckets_ = numBuckets_;
  copy.bucketSize_ = bucketSize_;
  copy.maxIterations_ = maxIterations_;
  copy.numItems_ = numItems_;

  uint64_t dataSize = GetDataSize();
  copy.buckets_ = static_cast<uint8_t*>(RMAlloc(dataSize));
  if (!copy.buckets_) return std::nullopt;
  std::memcpy(copy.buckets_, buckets_, dataSize);
  return copy;
}

// --- Slot lookup helpers (SWAR-accelerated for common bucket sizes) ---

int CuckooFilter::FindSlot(uint64_t bucketIndex, CfTag fp) const {
  const uint8_t* slots = SlotsOf(bucketIndex);
  uint32_t i = 0;
  if constexpr (std::endian::native == std::endian::little) {
    for (; i + 4 <= bucketSize_; i += 4) {
      const uint64_t mask = MatchMask(slots + i * kCfSlotBytes, fp);
      if (mask) return static_cast<int>(i) + std::countr_zero(mask) / 16;
    }
  }
  for (; i < bucketSize_; ++i) {
    if (ReadSlot(slots, i) == fp) return static_cast<int>(i);
  }
  return -1;
}

int CuckooFilter::FindEmptySlot(uint64_t bucketIndex) const {
  return FindSlot(bucketIndex, 0);
}

// --- Membership operations ---

std::optional<bool> CuckooFilter::Insert(std::span<const std::byte> item) {
  return Insert(CfHashItem(item));
}

std::optional<bool> CuckooFilter::Insert(CfItemHash h) {
  CfTag fp = h.fp;
  const auto [i1, i2] = CandidateBuckets(h, numBuckets_);

  if (int slot = FindEmptySlot(i1); slot >= 0) {
    WriteSlot(SlotsOf(i1), static_cast<uint32_t>(slot), fp);
    numItems_++;
    return true;
  }
  if (int slot = FindEmptySlot(i2); slot >= 0) {
    WriteSlot(SlotsOf(i2), static_cast<uint32_t>(slot), fp);
    numItems_++;
    return true;
  }

  uint64_t state = i1 ^ (static_cast<uint64_t>(fp) << 32) ^ (i2 << 16);
  uint64_t curIndex = (state & 1) ? i2 : i1;
  CfTag curFp = fp;

  struct KickEntry {
    uint64_t index;
    uint32_t slot;
    CfTag oldFp;
  };
  constexpr uint32_t kInlineHistory = 64;
  KickEntry stackHistory[kInlineHistory];
  KickEntry* history = stackHistory;
  KickEntry* heapHistory = nullptr;
  uint32_t numKicks = 0;

  for (uint32_t iter = 0; iter < maxIterations_; iter++) {
    if (numKicks == kInlineHistory && !heapHistory) {
      heapHistory = static_cast<KickEntry*>(RMAlloc(sizeof(KickEntry) * maxIterations_));
      if (!heapHistory) {
        for (uint32_t i = numKicks; i-- > 0;) {
          WriteSlot(SlotsOf(history[i].index), history[i].slot, history[i].oldFp);
        }
        return std::nullopt;
      }
      std::memcpy(heapHistory, stackHistory, sizeof(KickEntry) * numKicks);
      history = heapHistory;
    }

    state = Splitmix64(state + iter);
    uint32_t victimSlot = static_cast<uint32_t>(state % bucketSize_);
    uint8_t* slots = SlotsOf(curIndex);
    const CfTag evicted = ReadSlot(slots, victimSlot);
    history[numKicks++] = {curIndex, victimSlot, evicted};
    WriteSlot(slots, victimSlot, curFp);
    curFp = evicted;
    curIndex = CfAltIndex(curIndex, curFp, numBuckets_);

    if (int slot = FindEmptySlot(curIndex); slot >= 0) {
      WriteSlot(SlotsOf(curIndex), static_cast<uint32_t>(slot), curFp);
      numItems_++;
      if (heapHistory) RMFree(heapHistory);
      return true;
    }
  }

  for (uint32_t i = numKicks; i-- > 0;) {
    WriteSlot(SlotsOf(history[i].index), history[i].slot, history[i].oldFp);
  }
  if (heapHistory) RMFree(heapHistory);
  return std::nullopt;
}

bool CuckooFilter::Contains(std::span<const std::byte> item) const {
  return Contains(CfHashItem(item));
}

bool CuckooFilter::Contains(CfItemHash h) const {
  CfTag fp = h.fp;
  const auto [i1, i2] = CandidateBuckets(h, numBuckets_);
  return FindSlot(i1, fp) >= 0 || FindSlot(i2, fp) >= 0;
}

bool CuckooFilter::Delete(std::span<const std::byte> item) {
  return Delete(CfHashItem(item));
}

bool CuckooFilter::Delete(CfItemHash h) {
  CfTag fp = h.fp;
  const auto [i1, i2] = CandidateBuckets(h, numBuckets_);

  if (int slot = FindSlot(i1, fp); slot >= 0) {
    WriteSlot(SlotsOf(i1), static_cast<uint32_t>(slot), 0);
    numItems_--;
    return true;
  }
  if (int slot = FindSlot(i2, fp); slot >= 0) {
    WriteSlot(SlotsOf(i2), static_cast<uint32_t>(slot), 0);
    numItems_--;
    return true;
  }
  return false;
}

void CuckooFilter::RecountItems() {
  const uint64_t slots = numBuckets_ * bucketSize_;
  numItems_ = slots - CountSlots(buckets_, slots, 0);
}

uint64_t CuckooFilter::Count(std::span<const std::byte> item) const {
  return Count(CfHashItem(item));
}

uint64_t CuckooFilter::Count(CfItemHash h) const {
  const auto [i1, i2] = CandidateBuckets(h, numBuckets_);
  uint64_t count = CountSlots(SlotsOf(i1), bucketSize_, h.fp);
  if (i2 != i1) count += CountSlots(SlotsOf(i2), bucketSize_, h.fp);
  return count;
}
