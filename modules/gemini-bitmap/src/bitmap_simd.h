#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define BITMAP_SIMD_NEON 1
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define BITMAP_SIMD_X86_RUNTIME_AVX2 1
#elif defined(__AVX2__)
#include <immintrin.h>
#define BITMAP_SIMD_AVX2 1
#endif

namespace gemini_bitmap {

constexpr size_t kBitsetWords = 1024;  // 1024 * 64 = 65536 bits = 8192 bytes

inline uint32_t Popcnt64(uint64_t x) {
  return static_cast<uint32_t>(std::popcount(x));
}

inline uint32_t Ctz64(uint64_t x) {
  return static_cast<uint32_t>(std::countr_zero(x));
}

inline uint32_t Clz64(uint64_t x) {
  return static_cast<uint32_t>(std::countl_zero(x));
}

#if defined(BITMAP_SIMD_X86_RUNTIME_AVX2)
inline bool CpuSupportsAvx2() {
#if defined(__AVX2__)
  return true;
#else
  static const bool supported = []() {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") != 0;
  }();
  return supported;
#endif
}

#define BITMAP_AVX2_TARGET __attribute__((target("avx2")))
#elif defined(BITMAP_SIMD_AVX2)
inline bool CpuSupportsAvx2() { return true; }
#define BITMAP_AVX2_TARGET
#endif

inline const char* BitmapSimdBackendName() {
#if defined(BITMAP_SIMD_NEON)
  return "neon";
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  return CpuSupportsAvx2() ? "avx2" : "scalar";
#else
  return "scalar";
#endif
}

#if defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
// Returns four 64-bit lane popcounts for a 256-bit vector using vpshufb + vpsadbw.
BITMAP_AVX2_TARGET inline __m256i Avx2Popcnt256(__m256i v) {
  const __m256i lookup = _mm256_setr_epi8(
      0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4,
      0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4);
  const __m256i low_mask = _mm256_set1_epi8(0x0F);
  __m256i lo = _mm256_and_si256(v, low_mask);
  __m256i hi = _mm256_and_si256(_mm256_srli_epi16(v, 4), low_mask);
  __m256i total = _mm256_add_epi8(_mm256_shuffle_epi8(lookup, lo),
                                  _mm256_shuffle_epi8(lookup, hi));
  return _mm256_sad_epu8(total, _mm256_setzero_si256());
}

BITMAP_AVX2_TARGET inline uint32_t Avx2HorizontalSum64(__m256i acc) {
  alignas(32) uint64_t tmp[4];
  _mm256_store_si256(reinterpret_cast<__m256i*>(tmp), acc);
  return static_cast<uint32_t>(tmp[0] + tmp[1] + tmp[2] + tmp[3]);
}

BITMAP_AVX2_TARGET inline uint32_t BitsetPopcntAvx2(const uint64_t* words) {
  __m256i acc = _mm256_setzero_si256();
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(words + i));
    acc = _mm256_add_epi64(acc, Avx2Popcnt256(v));
  }
  return Avx2HorizontalSum64(acc);
}

BITMAP_AVX2_TARGET inline uint32_t BitsetAndPopcntAvx2(const uint64_t* a, const uint64_t* b) {
  __m256i acc = _mm256_setzero_si256();
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    __m256i r = _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)),
                                 _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)));
    acc = _mm256_add_epi64(acc, Avx2Popcnt256(r));
  }
  return Avx2HorizontalSum64(acc);
}

BITMAP_AVX2_TARGET inline uint32_t BitsetOrPopcntAvx2(const uint64_t* a, const uint64_t* b) {
  __m256i acc = _mm256_setzero_si256();
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    __m256i r = _mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)),
                                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)));
    acc = _mm256_add_epi64(acc, Avx2Popcnt256(r));
  }
  return Avx2HorizontalSum64(acc);
}

BITMAP_AVX2_TARGET inline uint32_t BitsetXorPopcntAvx2(const uint64_t* a, const uint64_t* b) {
  __m256i acc = _mm256_setzero_si256();
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    __m256i r = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)),
                                 _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)));
    acc = _mm256_add_epi64(acc, Avx2Popcnt256(r));
  }
  return Avx2HorizontalSum64(acc);
}

BITMAP_AVX2_TARGET inline uint32_t BitsetAndNotPopcntAvx2(const uint64_t* a, const uint64_t* b) {
  __m256i acc = _mm256_setzero_si256();
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    __m256i r = _mm256_andnot_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)),
                                    _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)));
    acc = _mm256_add_epi64(acc, Avx2Popcnt256(r));
  }
  return Avx2HorizontalSum64(acc);
}

BITMAP_AVX2_TARGET inline bool BitsetIntersectsAvx2(const uint64_t* a, const uint64_t* b) {
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i));
    __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i));
    if (!_mm256_testz_si256(va, vb)) return true;
  }
  return false;
}

BITMAP_AVX2_TARGET inline bool BitsetIsSubsetAvx2(const uint64_t* a, const uint64_t* b) {
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i));
    __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i));
    __m256i diff = _mm256_andnot_si256(vb, va);
    if (!_mm256_testz_si256(diff, diff)) return false;
  }
  return true;
}

BITMAP_AVX2_TARGET inline uint32_t BitsetAndAvx2(uint64_t* dst, const uint64_t* a, const uint64_t* b) {
  __m256i acc = _mm256_setzero_si256();
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    __m256i r = _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)),
                                 _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), r);
    acc = _mm256_add_epi64(acc, Avx2Popcnt256(r));
  }
  return Avx2HorizontalSum64(acc);
}

BITMAP_AVX2_TARGET inline uint32_t BitsetOrAvx2(uint64_t* dst, const uint64_t* a, const uint64_t* b) {
  __m256i acc = _mm256_setzero_si256();
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    __m256i r = _mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)),
                                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), r);
    acc = _mm256_add_epi64(acc, Avx2Popcnt256(r));
  }
  return Avx2HorizontalSum64(acc);
}

BITMAP_AVX2_TARGET inline uint32_t BitsetXorAvx2(uint64_t* dst, const uint64_t* a, const uint64_t* b) {
  __m256i acc = _mm256_setzero_si256();
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    __m256i r = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)),
                                 _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), r);
    acc = _mm256_add_epi64(acc, Avx2Popcnt256(r));
  }
  return Avx2HorizontalSum64(acc);
}

BITMAP_AVX2_TARGET inline uint32_t BitsetAndNotAvx2(uint64_t* dst, const uint64_t* a, const uint64_t* b) {
  __m256i acc = _mm256_setzero_si256();
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    __m256i r = _mm256_andnot_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)),
                                    _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), r);
    acc = _mm256_add_epi64(acc, Avx2Popcnt256(r));
  }
  return Avx2HorizontalSum64(acc);
}
#endif

// Compute total popcount of a 1024-word (8 KB) bitset.
inline uint32_t BitsetPopcnt(const uint64_t* words) {
#if defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  // Process 8 words (64 bytes = 4 x 128-bit) per iteration using vcntq_u8.
  for (size_t i = 0; i < kBitsetWords; i += 8) {
    uint8x16_t v0 = vcntq_u8(vreinterpretq_u8_u64(vld1q_u64(words + i)));
    uint8x16_t v1 = vcntq_u8(vreinterpretq_u8_u64(vld1q_u64(words + i + 2)));
    uint8x16_t v2 = vcntq_u8(vreinterpretq_u8_u64(vld1q_u64(words + i + 4)));
    uint8x16_t v3 = vcntq_u8(vreinterpretq_u8_u64(vld1q_u64(words + i + 6)));
    uint8x16_t s01 = vaddq_u8(v0, v1);
    uint8x16_t s23 = vaddq_u8(v2, v3);
    uint16x8_t sum16 = vaddl_u8(vget_low_u8(s01), vget_high_u8(s01));
    sum16 = vaddw_u8(sum16, vget_low_u8(s23));
    sum16 = vaddw_u8(sum16, vget_high_u8(s23));
    total += static_cast<uint32_t>(vaddlvq_u16(sum16));
  }
  return total;
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetPopcntAvx2(words);
#endif
#if !defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    total += Popcnt64(words[i]) + Popcnt64(words[i + 1]) + Popcnt64(words[i + 2]) + Popcnt64(words[i + 3]);
  }
  return total;
#endif
}

// Fused AND + popcount without materializing output (for RB.OPCARD / RB.JACCARD).
inline uint32_t BitsetAndPopcnt(const uint64_t* a, const uint64_t* b) {
#if defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i += 8) {
    uint8x16_t v0 = vcntq_u8(vreinterpretq_u8_u64(vandq_u64(vld1q_u64(a + i), vld1q_u64(b + i))));
    uint8x16_t v1 = vcntq_u8(vreinterpretq_u8_u64(vandq_u64(vld1q_u64(a + i + 2), vld1q_u64(b + i + 2))));
    uint8x16_t v2 = vcntq_u8(vreinterpretq_u8_u64(vandq_u64(vld1q_u64(a + i + 4), vld1q_u64(b + i + 4))));
    uint8x16_t v3 = vcntq_u8(vreinterpretq_u8_u64(vandq_u64(vld1q_u64(a + i + 6), vld1q_u64(b + i + 6))));
    uint8x16_t s01 = vaddq_u8(v0, v1);
    uint8x16_t s23 = vaddq_u8(v2, v3);
    uint16x8_t sum16 = vaddl_u8(vget_low_u8(s01), vget_high_u8(s01));
    sum16 = vaddw_u8(sum16, vget_low_u8(s23));
    sum16 = vaddw_u8(sum16, vget_high_u8(s23));
    total += static_cast<uint32_t>(vaddlvq_u16(sum16));
  }
  return total;
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetAndPopcntAvx2(a, b);
#endif
#if !defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    total += Popcnt64(a[i] & b[i]) + Popcnt64(a[i + 1] & b[i + 1]) +
             Popcnt64(a[i + 2] & b[i + 2]) + Popcnt64(a[i + 3] & b[i + 3]);
  }
  return total;
#endif
}

// Fused OR + popcount without materializing output.
inline uint32_t BitsetOrPopcnt(const uint64_t* a, const uint64_t* b) {
#if defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i += 8) {
    uint8x16_t v0 = vcntq_u8(vreinterpretq_u8_u64(vorrq_u64(vld1q_u64(a + i), vld1q_u64(b + i))));
    uint8x16_t v1 = vcntq_u8(vreinterpretq_u8_u64(vorrq_u64(vld1q_u64(a + i + 2), vld1q_u64(b + i + 2))));
    uint8x16_t v2 = vcntq_u8(vreinterpretq_u8_u64(vorrq_u64(vld1q_u64(a + i + 4), vld1q_u64(b + i + 4))));
    uint8x16_t v3 = vcntq_u8(vreinterpretq_u8_u64(vorrq_u64(vld1q_u64(a + i + 6), vld1q_u64(b + i + 6))));
    uint8x16_t s01 = vaddq_u8(v0, v1);
    uint8x16_t s23 = vaddq_u8(v2, v3);
    uint16x8_t sum16 = vaddl_u8(vget_low_u8(s01), vget_high_u8(s01));
    sum16 = vaddw_u8(sum16, vget_low_u8(s23));
    sum16 = vaddw_u8(sum16, vget_high_u8(s23));
    total += static_cast<uint32_t>(vaddlvq_u16(sum16));
  }
  return total;
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetOrPopcntAvx2(a, b);
#endif
#if !defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    total += Popcnt64(a[i] | b[i]) + Popcnt64(a[i + 1] | b[i + 1]) +
             Popcnt64(a[i + 2] | b[i + 2]) + Popcnt64(a[i + 3] | b[i + 3]);
  }
  return total;
#endif
}

// Fused XOR + popcount without materializing output.
inline uint32_t BitsetXorPopcnt(const uint64_t* a, const uint64_t* b) {
#if defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i += 8) {
    uint8x16_t v0 = vcntq_u8(vreinterpretq_u8_u64(veorq_u64(vld1q_u64(a + i), vld1q_u64(b + i))));
    uint8x16_t v1 = vcntq_u8(vreinterpretq_u8_u64(veorq_u64(vld1q_u64(a + i + 2), vld1q_u64(b + i + 2))));
    uint8x16_t v2 = vcntq_u8(vreinterpretq_u8_u64(veorq_u64(vld1q_u64(a + i + 4), vld1q_u64(b + i + 4))));
    uint8x16_t v3 = vcntq_u8(vreinterpretq_u8_u64(veorq_u64(vld1q_u64(a + i + 6), vld1q_u64(b + i + 6))));
    uint8x16_t s01 = vaddq_u8(v0, v1);
    uint8x16_t s23 = vaddq_u8(v2, v3);
    uint16x8_t sum16 = vaddl_u8(vget_low_u8(s01), vget_high_u8(s01));
    sum16 = vaddw_u8(sum16, vget_low_u8(s23));
    sum16 = vaddw_u8(sum16, vget_high_u8(s23));
    total += static_cast<uint32_t>(vaddlvq_u16(sum16));
  }
  return total;
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetXorPopcntAvx2(a, b);
#endif
#if !defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    total += Popcnt64(a[i] ^ b[i]) + Popcnt64(a[i + 1] ^ b[i + 1]) +
             Popcnt64(a[i + 2] ^ b[i + 2]) + Popcnt64(a[i + 3] ^ b[i + 3]);
  }
  return total;
#endif
}

// Fused ANDNOT (a & ~b) + popcount without materializing output.
inline uint32_t BitsetAndNotPopcnt(const uint64_t* a, const uint64_t* b) {
#if defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i += 8) {
    uint8x16_t v0 = vcntq_u8(vreinterpretq_u8_u64(vbicq_u64(vld1q_u64(a + i), vld1q_u64(b + i))));
    uint8x16_t v1 = vcntq_u8(vreinterpretq_u8_u64(vbicq_u64(vld1q_u64(a + i + 2), vld1q_u64(b + i + 2))));
    uint8x16_t v2 = vcntq_u8(vreinterpretq_u8_u64(vbicq_u64(vld1q_u64(a + i + 4), vld1q_u64(b + i + 4))));
    uint8x16_t v3 = vcntq_u8(vreinterpretq_u8_u64(vbicq_u64(vld1q_u64(a + i + 6), vld1q_u64(b + i + 6))));
    uint8x16_t s01 = vaddq_u8(v0, v1);
    uint8x16_t s23 = vaddq_u8(v2, v3);
    uint16x8_t sum16 = vaddl_u8(vget_low_u8(s01), vget_high_u8(s01));
    sum16 = vaddw_u8(sum16, vget_low_u8(s23));
    sum16 = vaddw_u8(sum16, vget_high_u8(s23));
    total += static_cast<uint32_t>(vaddlvq_u16(sum16));
  }
  return total;
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetAndNotPopcntAvx2(a, b);
#endif
#if !defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    total += Popcnt64(a[i] & ~b[i]) + Popcnt64(a[i + 1] & ~b[i + 1]) +
             Popcnt64(a[i + 2] & ~b[i + 2]) + Popcnt64(a[i + 3] & ~b[i + 3]);
  }
  return total;
#endif
}

// Early-exit intersection check between two 8 KB bitsets.
inline bool BitsetIntersects(const uint64_t* a, const uint64_t* b) {
#if defined(BITMAP_SIMD_NEON)
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    uint64x2_t r0 = vandq_u64(vld1q_u64(a + i), vld1q_u64(b + i));
    uint64x2_t r1 = vandq_u64(vld1q_u64(a + i + 2), vld1q_u64(b + i + 2));
    uint64x2_t r = vorrq_u64(r0, r1);
    if ((vgetq_lane_u64(r, 0) | vgetq_lane_u64(r, 1)) != 0) return true;
  }
  return false;
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetIntersectsAvx2(a, b);
#endif
#if !defined(BITMAP_SIMD_NEON)
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    if (((a[i] & b[i]) | (a[i + 1] & b[i + 1]) | (a[i + 2] & b[i + 2]) | (a[i + 3] & b[i + 3])) != 0) {
      return true;
    }
  }
  return false;
#endif
}

// Early-exit subset check: returns true iff (a & ~b) == 0.
inline bool BitsetIsSubset(const uint64_t* a, const uint64_t* b) {
#if defined(BITMAP_SIMD_NEON)
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    uint64x2_t r0 = vbicq_u64(vld1q_u64(a + i), vld1q_u64(b + i));
    uint64x2_t r1 = vbicq_u64(vld1q_u64(a + i + 2), vld1q_u64(b + i + 2));
    uint64x2_t r = vorrq_u64(r0, r1);
    if ((vgetq_lane_u64(r, 0) | vgetq_lane_u64(r, 1)) != 0) return false;
  }
  return true;
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetIsSubsetAvx2(a, b);
#endif
#if !defined(BITMAP_SIMD_NEON)
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    if (((a[i] & ~b[i]) | (a[i + 1] & ~b[i + 1]) | (a[i + 2] & ~b[i + 2]) | (a[i + 3] & ~b[i + 3])) != 0) {
      return false;
    }
  }
  return true;
#endif
}

// dst = a & b, returns popcount(dst).
inline uint32_t BitsetAnd(uint64_t* dst, const uint64_t* a, const uint64_t* b) {
#if defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    uint64x2_t r0 = vandq_u64(vld1q_u64(a + i), vld1q_u64(b + i));
    uint64x2_t r1 = vandq_u64(vld1q_u64(a + i + 2), vld1q_u64(b + i + 2));
    vst1q_u64(dst + i, r0);
    vst1q_u64(dst + i + 2, r1);
    uint8x16_t c = vaddq_u8(vcntq_u8(vreinterpretq_u8_u64(r0)), vcntq_u8(vreinterpretq_u8_u64(r1)));
    total += static_cast<uint32_t>(vaddlvq_u8(c));
  }
  return total;
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetAndAvx2(dst, a, b);
#endif
#if !defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i++) {
    uint64_t w = a[i] & b[i];
    dst[i] = w;
    total += Popcnt64(w);
  }
  return total;
#endif
}

// dst = a | b, returns popcount(dst).
inline uint32_t BitsetOr(uint64_t* dst, const uint64_t* a, const uint64_t* b) {
#if defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    uint64x2_t r0 = vorrq_u64(vld1q_u64(a + i), vld1q_u64(b + i));
    uint64x2_t r1 = vorrq_u64(vld1q_u64(a + i + 2), vld1q_u64(b + i + 2));
    vst1q_u64(dst + i, r0);
    vst1q_u64(dst + i + 2, r1);
    uint8x16_t c = vaddq_u8(vcntq_u8(vreinterpretq_u8_u64(r0)), vcntq_u8(vreinterpretq_u8_u64(r1)));
    total += static_cast<uint32_t>(vaddlvq_u8(c));
  }
  return total;
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetOrAvx2(dst, a, b);
#endif
#if !defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i++) {
    uint64_t w = a[i] | b[i];
    dst[i] = w;
    total += Popcnt64(w);
  }
  return total;
#endif
}

// dst = a ^ b, returns popcount(dst).
inline uint32_t BitsetXor(uint64_t* dst, const uint64_t* a, const uint64_t* b) {
#if defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    uint64x2_t r0 = veorq_u64(vld1q_u64(a + i), vld1q_u64(b + i));
    uint64x2_t r1 = veorq_u64(vld1q_u64(a + i + 2), vld1q_u64(b + i + 2));
    vst1q_u64(dst + i, r0);
    vst1q_u64(dst + i + 2, r1);
    uint8x16_t c = vaddq_u8(vcntq_u8(vreinterpretq_u8_u64(r0)), vcntq_u8(vreinterpretq_u8_u64(r1)));
    total += static_cast<uint32_t>(vaddlvq_u8(c));
  }
  return total;
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetXorAvx2(dst, a, b);
#endif
#if !defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i++) {
    uint64_t w = a[i] ^ b[i];
    dst[i] = w;
    total += Popcnt64(w);
  }
  return total;
#endif
}

// dst = a & ~b, returns popcount(dst).
inline uint32_t BitsetAndNot(uint64_t* dst, const uint64_t* a, const uint64_t* b) {
#if defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i += 4) {
    uint64x2_t r0 = vbicq_u64(vld1q_u64(a + i), vld1q_u64(b + i));
    uint64x2_t r1 = vbicq_u64(vld1q_u64(a + i + 2), vld1q_u64(b + i + 2));
    vst1q_u64(dst + i, r0);
    vst1q_u64(dst + i + 2, r1);
    uint8x16_t c = vaddq_u8(vcntq_u8(vreinterpretq_u8_u64(r0)), vcntq_u8(vreinterpretq_u8_u64(r1)));
    total += static_cast<uint32_t>(vaddlvq_u8(c));
  }
  return total;
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetAndNotAvx2(dst, a, b);
#endif
#if !defined(BITMAP_SIMD_NEON)
  uint32_t total = 0;
  for (size_t i = 0; i < kBitsetWords; i++) {
    uint64_t w = a[i] & ~b[i];
    dst[i] = w;
    total += Popcnt64(w);
  }
  return total;
#endif
}

}  // namespace gemini_bitmap
