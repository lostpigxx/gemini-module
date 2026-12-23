#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <optional>
#include <span>
#include <type_traits>

// --- Bloom filter flags ---
// Bit-field values are part of the persisted RDB/SCANDUMP wire format.
// These numeric assignments match RedisBloom's layout. Verified against
// RedisBloom v2.4.20 (Redis 6.2.17).
enum class BloomFlags : unsigned {
  None      = 0,
  NoRound   = 1,
  RawBits   = 2,
  Use64Bit  = 4,
  FixedSize = 8,
  Loading   = 16,
};

constexpr BloomFlags operator|(BloomFlags a, BloomFlags b) {
  return static_cast<BloomFlags>(
    static_cast<unsigned>(a) | static_cast<unsigned>(b));
}

constexpr BloomFlags operator&(BloomFlags a, BloomFlags b) {
  return static_cast<BloomFlags>(
    static_cast<unsigned>(a) & static_cast<unsigned>(b));
}

constexpr bool HasFlag(BloomFlags set, BloomFlags flag) {
  return static_cast<unsigned>(set & flag) != 0;
}

constexpr unsigned ToUnderlying(BloomFlags f) {
  return static_cast<unsigned>(f);
}

constexpr BloomFlags FromUnderlying(unsigned v) {
  return static_cast<BloomFlags>(v);
}

constexpr unsigned kSupportedFlags =
  ToUnderlying(BloomFlags::NoRound) |
  ToUnderlying(BloomFlags::Use64Bit) |
  ToUnderlying(BloomFlags::FixedSize);

constexpr unsigned kPersistentFlagsMask = kSupportedFlags;

constexpr bool ValidateFlags(unsigned raw) {
  return (raw & ~kSupportedFlags) == 0;
}

constexpr uint64_t kMaxCapacity = 1ULL << 30;
constexpr unsigned kMaxExpansion = 32768;
constexpr double kMaxBitsPerEntry = 1000.0;
constexpr uint64_t kMaxLayerDataSize = 2ULL * 1024 * 1024 * 1024;
constexpr uint64_t kMaxTotalDataSize = 4ULL * 1024 * 1024 * 1024;

// --- Hash pair produced by double-hashing ---
struct HashPair {
  uint64_t primary;
  uint64_t secondary;
};

// Hash policy types — stateless strategy objects for compile-time dispatch
struct Hash32Policy {
  static HashPair Compute(std::span<const std::byte> data);
};

struct Hash64Policy {
  static HashPair Compute(std::span<const std::byte> data);
};

inline std::span<const std::byte> AsBytes(const char* data, size_t len) {
  return {reinterpret_cast<const std::byte*>(data), len};
}

inline std::span<const std::byte> AsBytes(const void* data, size_t len) {
  return {static_cast<const std::byte*>(data), len};
}

// --- Bit-level addressing within a byte array ---
// Encapsulates the mapping from a linear bit index to (byte_offset, bit_mask).
struct BitAddress {
  uint64_t byteOffset;
  uint8_t mask;
};

inline BitAddress ResolveBit(uint64_t bitIndex) {
  return {bitIndex >> 3, static_cast<uint8_t>(1u << (bitIndex & 7))};
}

// Exact division-free 64-bit modulo via Granlund-Montgomery reciprocal
// multiplication. Produces bit-for-bit identical results to `n % d` for all
// uint64_t n and any d in [2, 2^62], keeping MBbloom-- RDB 100% compatible.
struct FastMod64 {
  __extension__ using u128 = unsigned __int128;

  uint64_t d = 1;
  uint64_t mult = 0;
  uint8_t shift = 0;
  bool isPow2 = true;

  void Init(uint64_t divisor) {
    d = divisor;
    if (divisor <= 1) {
      isPow2 = true;
      mult = 0;
      shift = 0;
      return;
    }
    if ((divisor & (divisor - 1)) == 0) {
      isPow2 = true;
      mult = divisor - 1;
      shift = 0;
      return;
    }
    isPow2 = false;
    unsigned l = static_cast<unsigned>(std::bit_width(divisor - 1));
    u128 q = (static_cast<u128>(1) << (64 + l)) / divisor + 1;
    mult = static_cast<uint64_t>(q - (static_cast<u128>(1) << 64));
    shift = static_cast<uint8_t>(l - 1);
  }

  inline uint64_t Rem(uint64_t n) const {
    if (isPow2) return n & mult;
    uint64_t t1 = static_cast<uint64_t>((static_cast<u128>(n) * mult) >> 64);
    uint64_t q = (t1 + ((n - t1) >> 1)) >> shift;
    return n - q * d;
  }
};

// Maps a hash pair to a bit index within the filter,
// using Kirsch-Mitzenmacher enhanced double hashing.
inline uint64_t ProbePosition(const HashPair& hp, uint32_t probeIndex,
                               uint64_t moduloMask, uint64_t totalBits,
                               bool useMask) {
  uint64_t raw = hp.primary + static_cast<uint64_t>(probeIndex) * hp.secondary;
  return useMask ? (raw & moduloMask) : (raw % totalBits);
}

// Forward declarations for serialization
class RdbWriter;
class RdbReader;
struct WireLayerMeta;

// --- Single bloom filter layer (RAII) ---
class BloomLayer {
public:
  BloomLayer() = default;
  ~BloomLayer();

  BloomLayer(const BloomLayer&) = delete;
  BloomLayer& operator=(const BloomLayer&) = delete;

  BloomLayer(BloomLayer&& other) noexcept;
  BloomLayer& operator=(BloomLayer&& other) noexcept;

  // Optimal parameters are derived from the academic formulas:
  //   bpe = -log(fpRate) / (ln2)^2
  //   k   = ceil(ln2 * bpe)
  // Reference: Bloom (1970), Mitzenmacher & Upfal (2005)
  static std::optional<BloomLayer> Create(uint64_t cap, double falsePositiveRate,
                                           BloomFlags flags);

  // Serialization: each object knows how to persist itself
  void WriteTo(RdbWriter& w) const;
  static std::optional<BloomLayer> ReadFrom(RdbReader& r, BloomFlags filterFlags);

  // Wire format conversion for SCANDUMP/LOADCHUNK
  WireLayerMeta ToWireMeta(size_t itemCount) const;
  static std::optional<BloomLayer> FromWireMeta(const WireLayerMeta& meta, BloomFlags filterFlags);

  bool Test(const HashPair& hp) const;
  bool Insert(const HashPair& hp);
  void PrefetchFirst(const HashPair& hp) const;

  // Deep copy: BloomLayer is move-only, so cloning needs an explicit method
  // rather than a copy constructor.
  std::optional<BloomLayer> Clone() const;

  // For defrag: adopt a relocated bit-array buffer. Caller owns the
  // relocation (e.g. via ValkeyModule_DefragAlloc) and transfers ownership.
  void AdoptBitArray(uint8_t* newBitArray) { bitArray_ = newBitArray; }

  uint32_t GetHashCount() const { return hashCount_; }
  uint8_t GetLog2Bits() const { return log2Bits_; }
  uint64_t GetCapacity() const { return capacity_; }
  double GetFpRate() const { return fpRate_; }
  double GetBitsPerEntry() const { return bitsPerEntry_; }
  uint64_t GetTotalBits() const { return totalBits_; }
  uint64_t GetDataSize() const { return dataSize_; }
  bool IsUse64Bit() const { return use64Bit_; }
  const uint8_t* GetBitArray() const { return bitArray_; }
  uint8_t* GetBitArray() { return bitArray_; }

private:
  bool TestBit(uint64_t bitIndex) const;
  void SetBit(uint64_t bitIndex);
  uint64_t ComputeModuloMask() const;
  bool UseBitMasking() const { return log2Bits_ > 0 && log2Bits_ < 64; }

  uint32_t hashCount_ = 0;
  uint8_t log2Bits_ = 0;
  bool use64Bit_ = false;
  uint64_t capacity_ = 0;
  double fpRate_ = 0.0;
  double bitsPerEntry_ = 0.0;
  uint8_t* bitArray_ = nullptr;
  uint64_t dataSize_ = 0;
  uint64_t totalBits_ = 0;
  FastMod64 fastMod_{};
};
