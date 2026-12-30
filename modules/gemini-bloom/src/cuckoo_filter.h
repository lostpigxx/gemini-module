#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

// --- Cuckoo filter: a single fixed-size bucket-array sub-filter ---
//
// Reference: Fan, Andersen, Kaminsky, Mitzenmacher, "Cuckoo Filter:
// Practically Better Than Bloom" (CoNEXT 2014). This implementation is an
// independent, clean-room design derived only from the paper's publicly
// described algorithm (partial-key cuckoo hashing) and the public CF.*
// command documentation on redis.io; no RediSearch/RedisBloom source was
// consulted.
//
// Each item is represented by a 16-bit little-endian fingerprint stored in one of
// `bucketSize_` slots within one of two candidate buckets. A slot value of
// 0 means "empty" — the fingerprint hash is forced away from 0 so 0 never
// collides with a real fingerprint.

constexpr uint32_t kCfMaxBucketSize = 255;
constexpr uint32_t kCfMaxIterations = 65535;
constexpr uint32_t kCfMaxLayers = 65535;
constexpr uint64_t kCfMaxLayerDataSize = 1ULL * 1024 * 1024 * 1024;
constexpr uint64_t kCfMaxTotalDataSize = 2ULL * 1024 * 1024 * 1024;

using CfTag = uint16_t;
constexpr uint64_t kCfSlotBytes = sizeof(CfTag);
constexpr uint64_t kCfMaxBuckets = kCfMaxLayerDataSize / kCfSlotBytes;

// Zero denotes an invalid layout. Validate dimensions before multiplying.
// This byte count is shared by allocation, RDB and SCANDUMP.
constexpr uint64_t CfLayerDataSize(uint64_t numBuckets, uint32_t bucketSize) {
  if (numBuckets == 0 || numBuckets > kCfMaxBuckets || (numBuckets & (numBuckets - 1)) != 0) return 0;
  if (bucketSize == 0 || bucketSize > kCfMaxBucketSize) return 0;
  const uint64_t bytes = numBuckets * bucketSize * kCfSlotBytes;
  return bytes <= kCfMaxLayerDataSize ? bytes : 0;
}

// Precomputed per-item hash pair so CuckooChain hashes an item only once
// across all layers in the chain.
struct CfItemHash {
  CfTag fp;
  uint32_t rawIndex;
};

CfItemHash CfHashItem(std::span<const std::byte> item);

class CuckooFilter {
public:
  CuckooFilter() = default;
  ~CuckooFilter();

  CuckooFilter(const CuckooFilter&) = delete;
  CuckooFilter& operator=(const CuckooFilter&) = delete;

  CuckooFilter(CuckooFilter&& other) noexcept;
  CuckooFilter& operator=(CuckooFilter&& other) noexcept;

  // numBuckets is rounded up to the next power of two internally by the
  // caller (cf_chain.cc); Create() requires an already-power-of-two value.
  static std::optional<CuckooFilter> Create(uint64_t numBuckets, uint32_t bucketSize,
                                             uint32_t maxIterations);
  // Zero-copy constructor for RDB load: adopts an already-allocated bucket
  // buffer of size CfLayerDataSize(numBuckets, bucketSize) (takes ownership on success).
  static std::optional<CuckooFilter> FromLoadedBuffer(uint64_t numBuckets, uint32_t bucketSize,
                                                      uint32_t maxIterations, uint8_t* adoptedBuf);

  // Tri-state result mirrors ScalingBloomFilter::Put: a value means the
  // insert completed (always true for cuckoo — duplicates are stored as
  // separate fingerprints); no value means this sub-filter is full (the
  // kick loop exhausted maxIterations_ without finding a free slot).
  std::optional<bool> Insert(std::span<const std::byte> item);
  bool Contains(std::span<const std::byte> item) const;
  bool Delete(std::span<const std::byte> item);
  uint64_t Count(std::span<const std::byte> item) const;

  // Pre-hashed overloads used by CuckooChain to avoid re-hashing per layer.
  std::optional<bool> Insert(CfItemHash h);
  bool Contains(CfItemHash h) const;
  bool Delete(CfItemHash h);
  uint64_t Count(CfItemHash h) const;

  std::optional<CuckooFilter> Clone() const;

  // For defrag: adopt a relocated bucket-array buffer. Caller owns the
  // relocation (e.g. via ValkeyModule_DefragAlloc) and transfers ownership.
  void AdoptBucketArray(uint8_t* relocated) { buckets_ = relocated; }

  // For RDB/wire deserialization: after populating the bucket array directly
  // (bypassing Insert()), recompute numItems_ by scanning for non-empty
  // slots so later Delete() calls don't underflow an uninitialized counter.
  void RecountItems();

  uint64_t NumBuckets() const { return numBuckets_; }
  uint32_t BucketSize() const { return bucketSize_; }
  uint32_t MaxIterations() const { return maxIterations_; }
  uint64_t NumItems() const { return numItems_; }
  const uint8_t* GetBucketArray() const { return buckets_; }
  uint8_t* GetBucketArray() { return buckets_; }
  uint64_t GetDataSize() const { return CfLayerDataSize(numBuckets_, bucketSize_); }

 private:
  uint8_t* SlotsOf(uint64_t bucketIndex) { return buckets_ + bucketIndex * bucketSize_ * kCfSlotBytes; }
  const uint8_t* SlotsOf(uint64_t bucketIndex) const { return buckets_ + bucketIndex * bucketSize_ * kCfSlotBytes; }

  // Returns the slot index within the bucket holding `fp`, or -1 if absent.
  int FindSlot(uint64_t bucketIndex, CfTag fp) const;
  // Returns the slot index of the first empty (zero) slot, or -1 if full.
  int FindEmptySlot(uint64_t bucketIndex) const;

  uint64_t numBuckets_ = 0;
  uint32_t bucketSize_ = 0;
  uint32_t maxIterations_ = 0;
  uint64_t numItems_ = 0;
  uint8_t* buckets_ = nullptr;
};

// --- Fingerprint / candidate-bucket derivation ---
// Exposed for unit testing of the partial-key symmetry property.

CfTag CfFingerprint(std::span<const std::byte> item);
uint64_t CfIndexOf(std::span<const std::byte> item, uint64_t numBuckets);
uint64_t CfAltIndex(uint64_t index, CfTag fp, uint64_t numBuckets);
