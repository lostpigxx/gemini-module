#include "bloom_filter.h"
#include "murmur2.h"
#include "gemini_alloc.h"

#include <algorithm>
#include <bit>
#include <climits>
#include <cmath>
#include <cstring>
#include <numbers>

// --- Hash policies ---
// The double-hashing scheme follows Kirsch & Mitzenmacher (ESA 2006):
// compute two independent hashes h1, h2 and derive k probes as h1 + i*h2.
//
// Seed values and the "h2 = hash(data, seed=h1)" pattern are part of the
// wire-format protocol — they determine which bits are set in the persisted
// bit array. Any implementation that reads/writes the same RDB format MUST
// use these same seeds to avoid false negatives on deserialized filters.
//   32-bit seed: 0x9747b28c  (MurmurHash2 conventional default)
//   64-bit seed: 0xc6a4a7935bd1e995  (MurmurHash64A mixing constant m)

HashPair Hash32Policy::Compute(std::span<const std::byte> data) {
  auto* ptr = reinterpret_cast<const void*>(data.data());
  auto len = static_cast<int>(std::min(data.size(), static_cast<size_t>(INT_MAX)));
  uint32_t h1 = MurmurHash2(ptr, len, 0x9747b28c);
  return {h1, MurmurHash2(ptr, len, h1)};
}

HashPair Hash64Policy::Compute(std::span<const std::byte> data) {
  auto* ptr = reinterpret_cast<const void*>(data.data());
  auto len = static_cast<int>(std::min(data.size(), static_cast<size_t>(INT_MAX)));
  uint64_t h1 = MurmurHash64A(ptr, len, 0xc6a4a7935bd1e995ULL);
  return {h1, MurmurHash64A(ptr, len, h1)};
}

// --- BloomLayer lifecycle ---

BloomLayer::~BloomLayer() {
  if (bitArray_) {
    RMFree(bitArray_);
    bitArray_ = nullptr;
  }
}

BloomLayer::BloomLayer(BloomLayer&& other) noexcept
    : hashCount_(other.hashCount_),
      log2Bits_(other.log2Bits_),
      use64Bit_(other.use64Bit_),
      capacity_(other.capacity_),
      fpRate_(other.fpRate_),
      bitsPerEntry_(other.bitsPerEntry_),
      bitArray_(other.bitArray_),
      dataSize_(other.dataSize_),
      totalBits_(other.totalBits_),
      fastMod_(other.fastMod_) {
  other.bitArray_ = nullptr;
}

BloomLayer& BloomLayer::operator=(BloomLayer&& other) noexcept {
  if (this != &other) {
    if (bitArray_) RMFree(bitArray_);
    hashCount_ = other.hashCount_;
    log2Bits_ = other.log2Bits_;
    use64Bit_ = other.use64Bit_;
    capacity_ = other.capacity_;
    fpRate_ = other.fpRate_;
    bitsPerEntry_ = other.bitsPerEntry_;
    bitArray_ = other.bitArray_;
    dataSize_ = other.dataSize_;
    totalBits_ = other.totalBits_;
    fastMod_ = other.fastMod_;
    other.bitArray_ = nullptr;
  }
  return *this;
}

// --- Optimal parameter computation ---
// Formulas from Mitzenmacher & Upfal, "Probability and Computing" (2005):
//   m/n = -log2(p) / ln(2)       (bits per entry)
//   k   = (m/n) * ln(2)           (optimal hash count)

static double OptimalBitsPerEntry(double fpRate) {
  constexpr double kLn2Squared = std::numbers::ln2 * std::numbers::ln2;
  return -std::log(fpRate) / kLn2Squared;
}

static uint32_t OptimalHashCount(double bitsPerEntry) {
  return std::max(1u,
    static_cast<uint32_t>(std::ceil(std::numbers::ln2 * bitsPerEntry)));
}

std::optional<BloomLayer> BloomLayer::Create(uint64_t cap, double falsePositiveRate,
                                              BloomFlags flags) {
  if (cap == 0 || !std::isfinite(falsePositiveRate) ||
      falsePositiveRate <= 0.0 || falsePositiveRate >= 1.0) {
    return std::nullopt;
  }

  BloomLayer layer;
  layer.capacity_ = cap;
  layer.fpRate_ = falsePositiveRate;
  layer.use64Bit_ = HasFlag(flags, BloomFlags::Use64Bit);

  if (HasFlag(flags, BloomFlags::RawBits)) {
    layer.bitsPerEntry_ = 0;
    layer.totalBits_ = cap;
    layer.hashCount_ = 0;
  } else {
    layer.bitsPerEntry_ = OptimalBitsPerEntry(falsePositiveRate);
    if (layer.bitsPerEntry_ > kMaxBitsPerEntry) return std::nullopt;
    auto rawBits = static_cast<double>(cap) * layer.bitsPerEntry_;
    constexpr double kMaxBits = static_cast<double>(UINT64_MAX - 7);
    if (!std::isfinite(rawBits) || rawBits > kMaxBits) return std::nullopt;
    layer.totalBits_ = static_cast<uint64_t>(std::max(rawBits, 1024.0));
    layer.hashCount_ = OptimalHashCount(layer.bitsPerEntry_);
  }

  if (!HasFlag(flags, BloomFlags::NoRound)) {
    if (layer.totalBits_ > (1ULL << 63)) return std::nullopt;
    layer.totalBits_ = std::bit_ceil(layer.totalBits_);
    layer.log2Bits_ = static_cast<uint8_t>(std::bit_width(layer.totalBits_) - 1);
  }

  // Align bytes to 8-byte boundary, then set totalBits = bytes * 8.
  // This matches RedisBloom's bloom_init() alignment.
  uint64_t bytes = (layer.totalBits_ + 63) / 64 * 8;
  layer.totalBits_ = bytes * 8;
  layer.dataSize_ = bytes;
  if (layer.dataSize_ == 0) return std::nullopt;

  if (layer.dataSize_ > kMaxLayerDataSize) return std::nullopt;

  layer.bitArray_ = static_cast<uint8_t*>(RMCalloc(layer.dataSize_, 1));
  if (!layer.bitArray_) return std::nullopt;
  layer.fastMod_.Init(layer.totalBits_);

  return layer;
}

std::optional<BloomLayer> BloomLayer::Clone() const {
  BloomLayer copy;
  copy.hashCount_ = hashCount_;
  copy.log2Bits_ = log2Bits_;
  copy.use64Bit_ = use64Bit_;
  copy.capacity_ = capacity_;
  copy.fpRate_ = fpRate_;
  copy.bitsPerEntry_ = bitsPerEntry_;
  copy.totalBits_ = totalBits_;
  copy.dataSize_ = dataSize_;
  copy.fastMod_ = fastMod_;

  copy.bitArray_ = static_cast<uint8_t*>(RMAlloc(copy.dataSize_));
  if (!copy.bitArray_) return std::nullopt;
  std::memcpy(copy.bitArray_, bitArray_, copy.dataSize_);
  return copy;
}

// --- Bit-level operations ---

uint64_t BloomLayer::ComputeModuloMask() const {
  return (1ULL << log2Bits_) - 1;
}

bool BloomLayer::TestBit(uint64_t bitIndex) const {
  auto [byteOff, mask] = ResolveBit(bitIndex);
  return (bitArray_[byteOff] & mask) != 0;
}

void BloomLayer::SetBit(uint64_t bitIndex) {
  auto [byteOff, mask] = ResolveBit(bitIndex);
  bitArray_[byteOff] |= mask;
}

// --- Membership queries ---
// Uses Kirsch-Mitzenmacher enhanced double hashing to derive k probe
// positions from a single HashPair. Reference: Kirsch & Mitzenmacher,
// "Less Hashing, Same Performance" (ESA 2006).

void BloomLayer::PrefetchFirst(const HashPair& hp) const {
  if (!bitArray_) return;
  uint64_t pos = fastMod_.Rem(hp.primary);
  __builtin_prefetch(&bitArray_[pos >> 3], 0, 1);
}

bool BloomLayer::Test(const HashPair& hp) const {
  uint64_t raw = hp.primary;
  if (fastMod_.isPow2) {
    uint64_t mask = fastMod_.mult;
    for (uint32_t probe = 0; probe < hashCount_; probe++) {
      uint64_t pos = raw & mask;
      if ((bitArray_[pos >> 3] & static_cast<uint8_t>(1u << (pos & 7))) == 0) return false;
      raw += hp.secondary;
    }
    return true;
  }

  for (uint32_t probe = 0; probe < hashCount_; probe++) {
    uint64_t pos = fastMod_.Rem(raw);
    if ((bitArray_[pos >> 3] & static_cast<uint8_t>(1u << (pos & 7))) == 0) return false;
    raw += hp.secondary;
  }
  return true;
}

bool BloomLayer::Insert(const HashPair& hp) {
  uint64_t raw = hp.primary;
  bool anyNew = false;

  if (fastMod_.isPow2) {
    uint64_t mask = fastMod_.mult;
    for (uint32_t probe = 0; probe < hashCount_; probe++) {
      uint64_t pos = raw & mask;
      uint64_t byteOff = pos >> 3;
      uint8_t bitMask = static_cast<uint8_t>(1u << (pos & 7));
      uint8_t old = bitArray_[byteOff];
      if ((old & bitMask) == 0) {
        bitArray_[byteOff] = old | bitMask;
        anyNew = true;
      }
      raw += hp.secondary;
    }
    return anyNew;
  }

  for (uint32_t probe = 0; probe < hashCount_; probe++) {
    uint64_t pos = fastMod_.Rem(raw);
    uint64_t byteOff = pos >> 3;
    uint8_t bitMask = static_cast<uint8_t>(1u << (pos & 7));
    uint8_t old = bitArray_[byteOff];
    if ((old & bitMask) == 0) {
      bitArray_[byteOff] = old | bitMask;
      anyNew = true;
    }
    raw += hp.secondary;
  }
  return anyNew;
}
