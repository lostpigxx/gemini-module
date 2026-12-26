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
BITMAP_AVX2_TARGET inline uint32_t Avx2HorizontalSum64(__m256i acc) {
  alignas(32) uint64_t tmp[4];
  _mm256_store_si256(reinterpret_cast<__m256i*>(tmp), acc);
  return static_cast<uint32_t>(tmp[0] + tmp[1] + tmp[2] + tmp[3]);
}

BITMAP_AVX2_TARGET inline __m256i Avx2NibblePopcnt(__m256i v, __m256i lookup, __m256i low_mask) {
  __m256i lo = _mm256_and_si256(v, low_mask);
  __m256i hi = _mm256_and_si256(_mm256_srli_epi16(v, 4), low_mask);
  return _mm256_add_epi8(_mm256_shuffle_epi8(lookup, lo), _mm256_shuffle_epi8(lookup, hi));
}

struct Avx2AndOp {
  BITMAP_AVX2_TARGET static inline __m256i Apply(__m256i a, __m256i b) { return _mm256_and_si256(a, b); }
};
struct Avx2OrOp {
  BITMAP_AVX2_TARGET static inline __m256i Apply(__m256i a, __m256i b) { return _mm256_or_si256(a, b); }
};
struct Avx2XorOp {
  BITMAP_AVX2_TARGET static inline __m256i Apply(__m256i a, __m256i b) { return _mm256_xor_si256(a, b); }
};
struct Avx2AndNotOp {
  BITMAP_AVX2_TARGET static inline __m256i Apply(__m256i a, __m256i b) { return _mm256_andnot_si256(b, a); }
};

// Block-accumulated AVX2 popcount: accumulates 8 vectors (32 words, max byte = 64 <= 255)
// per vpsadbw reduction, cutting horizontal reduction work by 8x.
BITMAP_AVX2_TARGET inline uint32_t BitsetPopcntAvx2(const uint64_t* words) {
  const __m256i lookup = _mm256_setr_epi8(
      0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4,
      0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4);
  const __m256i low_mask = _mm256_set1_epi8(0x0F);
  const __m256i zero = _mm256_setzero_si256();
  __m256i acc = zero;
  for (size_t i = 0; i < kBitsetWords; i += 32) {
    __m256i local = zero;
    for (size_t k = 0; k < 32; k += 4) {
      __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(words + i + k));
      local = _mm256_add_epi8(local, Avx2NibblePopcnt(v, lookup, low_mask));
    }
    acc = _mm256_add_epi64(acc, _mm256_sad_epu8(local, zero));
  }
  return Avx2HorizontalSum64(acc);
}

template <class Op>
BITMAP_AVX2_TARGET inline uint32_t BitsetBinaryPopcntAvx2(const uint64_t* a, const uint64_t* b) {
  const __m256i lookup = _mm256_setr_epi8(
      0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4,
      0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4);
  const __m256i low_mask = _mm256_set1_epi8(0x0F);
  const __m256i zero = _mm256_setzero_si256();
  __m256i acc = zero;
  for (size_t i = 0; i < kBitsetWords; i += 32) {
    __m256i local = zero;
    for (size_t k = 0; k < 32; k += 4) {
      __m256i r = Op::Apply(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i + k)),
                            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i + k)));
      local = _mm256_add_epi8(local, Avx2NibblePopcnt(r, lookup, low_mask));
    }
    acc = _mm256_add_epi64(acc, _mm256_sad_epu8(local, zero));
  }
  return Avx2HorizontalSum64(acc);
}

template <class Op>
BITMAP_AVX2_TARGET inline uint32_t BitsetBinaryStoreAvx2(uint64_t* dst, const uint64_t* a, const uint64_t* b) {
  const __m256i lookup = _mm256_setr_epi8(
      0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4,
      0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4);
  const __m256i low_mask = _mm256_set1_epi8(0x0F);
  const __m256i zero = _mm256_setzero_si256();
  __m256i acc = zero;
  for (size_t i = 0; i < kBitsetWords; i += 32) {
    __m256i local = zero;
    for (size_t k = 0; k < 32; k += 4) {
      __m256i r = Op::Apply(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i + k)),
                            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i + k)));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + k), r);
      local = _mm256_add_epi8(local, Avx2NibblePopcnt(r, lookup, low_mask));
    }
    acc = _mm256_add_epi64(acc, _mm256_sad_epu8(local, zero));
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
#endif

#if defined(BITMAP_SIMD_NEON)
struct NeonAndOp {
  static inline uint64x2_t Apply(uint64x2_t a, uint64x2_t b) { return vandq_u64(a, b); }
};
struct NeonOrOp {
  static inline uint64x2_t Apply(uint64x2_t a, uint64x2_t b) { return vorrq_u64(a, b); }
};
struct NeonXorOp {
  static inline uint64x2_t Apply(uint64x2_t a, uint64x2_t b) { return veorq_u64(a, b); }
};
struct NeonAndNotOp {
  static inline uint64x2_t Apply(uint64x2_t a, uint64x2_t b) { return vbicq_u64(a, b); }
};

// Block-accumulated NEON popcount: 16 words (8 x 128-bit) per uint8x16_t block
// (max byte = 64 <= 255), widened into uint16x8_t (max lane = 8192 <= 65535),
// with a single cross-domain horizontal reduction at the end of all 1024 words.
template <class Op>
inline uint32_t BitsetBinaryPopcntNeon(const uint64_t* a, const uint64_t* b) {
  uint16x8_t acc16 = vdupq_n_u16(0);
  for (size_t i = 0; i < kBitsetWords; i += 16) {
    uint8x16_t s0 = vcntq_u8(vreinterpretq_u8_u64(Op::Apply(vld1q_u64(a + i), vld1q_u64(b + i))));
    uint8x16_t s1 = vcntq_u8(vreinterpretq_u8_u64(Op::Apply(vld1q_u64(a + i + 2), vld1q_u64(b + i + 2))));
    s0 = vaddq_u8(s0, vcntq_u8(vreinterpretq_u8_u64(Op::Apply(vld1q_u64(a + i + 4), vld1q_u64(b + i + 4)))));
    s1 = vaddq_u8(s1, vcntq_u8(vreinterpretq_u8_u64(Op::Apply(vld1q_u64(a + i + 6), vld1q_u64(b + i + 6)))));
    s0 = vaddq_u8(s0, vcntq_u8(vreinterpretq_u8_u64(Op::Apply(vld1q_u64(a + i + 8), vld1q_u64(b + i + 8)))));
    s1 = vaddq_u8(s1, vcntq_u8(vreinterpretq_u8_u64(Op::Apply(vld1q_u64(a + i + 10), vld1q_u64(b + i + 10)))));
    s0 = vaddq_u8(s0, vcntq_u8(vreinterpretq_u8_u64(Op::Apply(vld1q_u64(a + i + 12), vld1q_u64(b + i + 12)))));
    s1 = vaddq_u8(s1, vcntq_u8(vreinterpretq_u8_u64(Op::Apply(vld1q_u64(a + i + 14), vld1q_u64(b + i + 14)))));
    acc16 = vpadalq_u8(acc16, vaddq_u8(s0, s1));
  }
  return static_cast<uint32_t>(vaddlvq_u16(acc16));
}

template <class Op>
inline uint32_t BitsetBinaryStoreNeon(uint64_t* dst, const uint64_t* a, const uint64_t* b) {
  uint16x8_t acc16 = vdupq_n_u16(0);
  for (size_t i = 0; i < kBitsetWords; i += 16) {
    uint64x2_t r0 = Op::Apply(vld1q_u64(a + i), vld1q_u64(b + i));
    uint64x2_t r1 = Op::Apply(vld1q_u64(a + i + 2), vld1q_u64(b + i + 2));
    uint64x2_t r2 = Op::Apply(vld1q_u64(a + i + 4), vld1q_u64(b + i + 4));
    uint64x2_t r3 = Op::Apply(vld1q_u64(a + i + 6), vld1q_u64(b + i + 6));
    vst1q_u64(dst + i, r0);
    vst1q_u64(dst + i + 2, r1);
    vst1q_u64(dst + i + 4, r2);
    vst1q_u64(dst + i + 6, r3);
    uint8x16_t s0 = vaddq_u8(vcntq_u8(vreinterpretq_u8_u64(r0)), vcntq_u8(vreinterpretq_u8_u64(r2)));
    uint8x16_t s1 = vaddq_u8(vcntq_u8(vreinterpretq_u8_u64(r1)), vcntq_u8(vreinterpretq_u8_u64(r3)));

    uint64x2_t r4 = Op::Apply(vld1q_u64(a + i + 8), vld1q_u64(b + i + 8));
    uint64x2_t r5 = Op::Apply(vld1q_u64(a + i + 10), vld1q_u64(b + i + 10));
    uint64x2_t r6 = Op::Apply(vld1q_u64(a + i + 12), vld1q_u64(b + i + 12));
    uint64x2_t r7 = Op::Apply(vld1q_u64(a + i + 14), vld1q_u64(b + i + 14));
    vst1q_u64(dst + i + 8, r4);
    vst1q_u64(dst + i + 10, r5);
    vst1q_u64(dst + i + 12, r6);
    vst1q_u64(dst + i + 14, r7);
    s0 = vaddq_u8(s0, vaddq_u8(vcntq_u8(vreinterpretq_u8_u64(r4)), vcntq_u8(vreinterpretq_u8_u64(r6))));
    s1 = vaddq_u8(s1, vaddq_u8(vcntq_u8(vreinterpretq_u8_u64(r5)), vcntq_u8(vreinterpretq_u8_u64(r7))));
    acc16 = vpadalq_u8(acc16, vaddq_u8(s0, s1));
  }
  return static_cast<uint32_t>(vaddlvq_u16(acc16));
}
#endif

// Compute total popcount of a 1024-word (8 KB) bitset.
inline uint32_t BitsetPopcnt(const uint64_t* words) {
#if defined(BITMAP_SIMD_NEON)
  uint16x8_t acc16 = vdupq_n_u16(0);
  for (size_t i = 0; i < kBitsetWords; i += 16) {
    uint8x16_t s0 = vcntq_u8(vreinterpretq_u8_u64(vld1q_u64(words + i)));
    uint8x16_t s1 = vcntq_u8(vreinterpretq_u8_u64(vld1q_u64(words + i + 2)));
    s0 = vaddq_u8(s0, vcntq_u8(vreinterpretq_u8_u64(vld1q_u64(words + i + 4))));
    s1 = vaddq_u8(s1, vcntq_u8(vreinterpretq_u8_u64(vld1q_u64(words + i + 6))));
    s0 = vaddq_u8(s0, vcntq_u8(vreinterpretq_u8_u64(vld1q_u64(words + i + 8))));
    s1 = vaddq_u8(s1, vcntq_u8(vreinterpretq_u8_u64(vld1q_u64(words + i + 10))));
    s0 = vaddq_u8(s0, vcntq_u8(vreinterpretq_u8_u64(vld1q_u64(words + i + 12))));
    s1 = vaddq_u8(s1, vcntq_u8(vreinterpretq_u8_u64(vld1q_u64(words + i + 14))));
    acc16 = vpadalq_u8(acc16, vaddq_u8(s0, s1));
  }
  return static_cast<uint32_t>(vaddlvq_u16(acc16));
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
  return BitsetBinaryPopcntNeon<NeonAndOp>(a, b);
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetBinaryPopcntAvx2<Avx2AndOp>(a, b);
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
  return BitsetBinaryPopcntNeon<NeonOrOp>(a, b);
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetBinaryPopcntAvx2<Avx2OrOp>(a, b);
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
  return BitsetBinaryPopcntNeon<NeonXorOp>(a, b);
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetBinaryPopcntAvx2<Avx2XorOp>(a, b);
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
  return BitsetBinaryPopcntNeon<NeonAndNotOp>(a, b);
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetBinaryPopcntAvx2<Avx2AndNotOp>(a, b);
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
  return BitsetBinaryStoreNeon<NeonAndOp>(dst, a, b);
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetBinaryStoreAvx2<Avx2AndOp>(dst, a, b);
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
  return BitsetBinaryStoreNeon<NeonOrOp>(dst, a, b);
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetBinaryStoreAvx2<Avx2OrOp>(dst, a, b);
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
  return BitsetBinaryStoreNeon<NeonXorOp>(dst, a, b);
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetBinaryStoreAvx2<Avx2XorOp>(dst, a, b);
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
  return BitsetBinaryStoreNeon<NeonAndNotOp>(dst, a, b);
#elif defined(BITMAP_SIMD_X86_RUNTIME_AVX2) || defined(BITMAP_SIMD_AVX2)
  if (CpuSupportsAvx2()) return BitsetBinaryStoreAvx2<Avx2AndNotOp>(dst, a, b);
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
