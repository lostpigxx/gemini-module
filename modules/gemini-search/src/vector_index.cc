#include "vector_index.h"
#include "hnsw_index.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define GEMINI_SIMD_NEON 1
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define GEMINI_X86_RUNTIME_AVX2 1

namespace {

inline bool CpuSupportsAvx2Fma() {
  static const bool supported = []() {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
  }();
  return supported;
}

__attribute__((target("avx2,fma"))) inline float HSum256(__m256 v) {
  __m128 lo = _mm256_castps256_ps128(v);
  __m128 hi = _mm256_extractf128_ps(v, 1);
  __m128 s4 = _mm_add_ps(lo, hi);
  __m128 shuf = _mm_movehdup_ps(s4);
  __m128 s2 = _mm_add_ps(s4, shuf);
  shuf = _mm_movehl_ps(shuf, s2);
  return _mm_cvtss_f32(_mm_add_ss(s2, shuf));
}

__attribute__((target("avx2,fma"))) float L2DistanceAvx2(const float* a, const float* b,
                                                         size_t dim) {
  size_t i = 0;
  __m256 acc = _mm256_setzero_ps();
  for (; i + 7 < dim; i += 8) {
    __m256 d = _mm256_sub_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i));
    acc = _mm256_fmadd_ps(d, d, acc);
  }
  float sum = HSum256(acc);
  for (; i < dim; i++) {
    float d = a[i] - b[i];
    sum += d * d;
  }
  return sum;
}

__attribute__((target("avx2,fma"))) float CosineDistanceAvx2(const float* a, const float* b,
                                                             size_t dim) {
  size_t i = 0;
  __m256 vdot = _mm256_setzero_ps();
  __m256 vna = _mm256_setzero_ps();
  __m256 vnb = _mm256_setzero_ps();
  for (; i + 7 < dim; i += 8) {
    __m256 va = _mm256_loadu_ps(a + i);
    __m256 vb = _mm256_loadu_ps(b + i);
    vdot = _mm256_fmadd_ps(va, vb, vdot);
    vna = _mm256_fmadd_ps(va, va, vna);
    vnb = _mm256_fmadd_ps(vb, vb, vnb);
  }
  float dot = HSum256(vdot);
  float norm_a = HSum256(vna);
  float norm_b = HSum256(vnb);
  for (; i < dim; i++) {
    dot += a[i] * b[i];
    norm_a += a[i] * a[i];
    norm_b += b[i] * b[i];
  }
  float denom = std::sqrt(norm_a * norm_b);
  if (denom == 0) return 1.0f;
  return 1.0f - dot / denom;
}

__attribute__((target("avx2,fma"))) float DotProductAvx2(const float* a, const float* b,
                                                         size_t dim) {
  size_t i = 0;
  __m256 acc0 = _mm256_setzero_ps();
  __m256 acc1 = _mm256_setzero_ps();
  __m256 acc2 = _mm256_setzero_ps();
  __m256 acc3 = _mm256_setzero_ps();
  for (; i + 31 < dim; i += 32) {
    acc0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), acc0);
    acc1 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 8), _mm256_loadu_ps(b + i + 8), acc1);
    acc2 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 16), _mm256_loadu_ps(b + i + 16), acc2);
    acc3 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 24), _mm256_loadu_ps(b + i + 24), acc3);
  }
  acc0 = _mm256_add_ps(_mm256_add_ps(acc0, acc1), _mm256_add_ps(acc2, acc3));
  for (; i + 7 < dim; i += 8) {
    acc0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), acc0);
  }
  float dot = HSum256(acc0);
  for (; i < dim; i++) {
    dot += a[i] * b[i];
  }
  return dot;
}

__attribute__((target("avx2,fma"))) float InnerProductDistanceAvx2(const float* a, const float* b,
                                                                   size_t dim) {
  return -DotProductAvx2(a, b, dim);
}

}  // namespace
#endif

float L2Distance(const float* a, const float* b, size_t dim) {
  size_t i = 0;
  float sum = 0.0f;
#if defined(GEMINI_SIMD_NEON)
  float32x4_t acc0 = vdupq_n_f32(0.0f);
  float32x4_t acc1 = vdupq_n_f32(0.0f);
  for (; i + 7 < dim; i += 8) {
    float32x4_t d0 = vsubq_f32(vld1q_f32(a + i), vld1q_f32(b + i));
    float32x4_t d1 = vsubq_f32(vld1q_f32(a + i + 4), vld1q_f32(b + i + 4));
    acc0 = vfmaq_f32(acc0, d0, d0);
    acc1 = vfmaq_f32(acc1, d1, d1);
  }
  acc0 = vaddq_f32(acc0, acc1);
  for (; i + 3 < dim; i += 4) {
    float32x4_t d0 = vsubq_f32(vld1q_f32(a + i), vld1q_f32(b + i));
    acc0 = vfmaq_f32(acc0, d0, d0);
  }
  sum = vaddvq_f32(acc0);
#elif defined(GEMINI_X86_RUNTIME_AVX2)
  if (CpuSupportsAvx2Fma()) return L2DistanceAvx2(a, b, dim);
  float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
  for (; i + 3 < dim; i += 4) {
    float d0 = a[i] - b[i];
    float d1 = a[i + 1] - b[i + 1];
    float d2 = a[i + 2] - b[i + 2];
    float d3 = a[i + 3] - b[i + 3];
    s0 += d0 * d0; s1 += d1 * d1; s2 += d2 * d2; s3 += d3 * d3;
  }
  sum = (s0 + s1) + (s2 + s3);
#else
  float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
  for (; i + 3 < dim; i += 4) {
    float d0 = a[i] - b[i];
    float d1 = a[i + 1] - b[i + 1];
    float d2 = a[i + 2] - b[i + 2];
    float d3 = a[i + 3] - b[i + 3];
    s0 += d0 * d0; s1 += d1 * d1; s2 += d2 * d2; s3 += d3 * d3;
  }
  sum = (s0 + s1) + (s2 + s3);
#endif
  for (; i < dim; i++) {
    float d = a[i] - b[i];
    sum += d * d;
  }
  return sum;
}

float CosineDistance(const float* a, const float* b, size_t dim) {
  size_t i = 0;
  float dot = 0.0f, norm_a = 0.0f, norm_b = 0.0f;
#if defined(GEMINI_SIMD_NEON)
  float32x4_t vdot = vdupq_n_f32(0.0f);
  float32x4_t vna = vdupq_n_f32(0.0f);
  float32x4_t vnb = vdupq_n_f32(0.0f);
  for (; i + 3 < dim; i += 4) {
    float32x4_t va = vld1q_f32(a + i);
    float32x4_t vb = vld1q_f32(b + i);
    vdot = vfmaq_f32(vdot, va, vb);
    vna = vfmaq_f32(vna, va, va);
    vnb = vfmaq_f32(vnb, vb, vb);
  }
  dot = vaddvq_f32(vdot);
  norm_a = vaddvq_f32(vna);
  norm_b = vaddvq_f32(vnb);
#elif defined(GEMINI_X86_RUNTIME_AVX2)
  if (CpuSupportsAvx2Fma()) return CosineDistanceAvx2(a, b, dim);
  float dot0 = 0, dot1 = 0, dot2 = 0, dot3 = 0;
  float na0 = 0, na1 = 0, na2 = 0, na3 = 0;
  float nb0 = 0, nb1 = 0, nb2 = 0, nb3 = 0;
  for (; i + 3 < dim; i += 4) {
    float a0 = a[i], a1 = a[i + 1], a2 = a[i + 2], a3 = a[i + 3];
    float b0 = b[i], b1 = b[i + 1], b2 = b[i + 2], b3 = b[i + 3];
    dot0 += a0 * b0; dot1 += a1 * b1; dot2 += a2 * b2; dot3 += a3 * b3;
    na0 += a0 * a0;  na1 += a1 * a1;  na2 += a2 * a2;  na3 += a3 * a3;
    nb0 += b0 * b0;  nb1 += b1 * b1;  nb2 += b2 * b2;  nb3 += b3 * b3;
  }
  dot = (dot0 + dot1) + (dot2 + dot3);
  norm_a = (na0 + na1) + (na2 + na3);
  norm_b = (nb0 + nb1) + (nb2 + nb3);
#else
  float dot0 = 0, dot1 = 0, dot2 = 0, dot3 = 0;
  float na0 = 0, na1 = 0, na2 = 0, na3 = 0;
  float nb0 = 0, nb1 = 0, nb2 = 0, nb3 = 0;
  for (; i + 3 < dim; i += 4) {
    float a0 = a[i], a1 = a[i + 1], a2 = a[i + 2], a3 = a[i + 3];
    float b0 = b[i], b1 = b[i + 1], b2 = b[i + 2], b3 = b[i + 3];
    dot0 += a0 * b0; dot1 += a1 * b1; dot2 += a2 * b2; dot3 += a3 * b3;
    na0 += a0 * a0;  na1 += a1 * a1;  na2 += a2 * a2;  na3 += a3 * a3;
    nb0 += b0 * b0;  nb1 += b1 * b1;  nb2 += b2 * b2;  nb3 += b3 * b3;
  }
  dot = (dot0 + dot1) + (dot2 + dot3);
  norm_a = (na0 + na1) + (na2 + na3);
  norm_b = (nb0 + nb1) + (nb2 + nb3);
#endif
  for (; i < dim; i++) {
    dot += a[i] * b[i];
    norm_a += a[i] * a[i];
    norm_b += b[i] * b[i];
  }
  float denom = std::sqrt(norm_a * norm_b);
  if (denom == 0) return 1.0f;
  return 1.0f - dot / denom;
}

float DotProduct(const float* a, const float* b, size_t dim) {
  size_t i = 0;
  float dot = 0.0f;
#if defined(GEMINI_SIMD_NEON)
  float32x4_t acc0 = vdupq_n_f32(0.0f);
  float32x4_t acc1 = vdupq_n_f32(0.0f);
  float32x4_t acc2 = vdupq_n_f32(0.0f);
  float32x4_t acc3 = vdupq_n_f32(0.0f);
  for (; i + 15 < dim; i += 16) {
    acc0 = vfmaq_f32(acc0, vld1q_f32(a + i), vld1q_f32(b + i));
    acc1 = vfmaq_f32(acc1, vld1q_f32(a + i + 4), vld1q_f32(b + i + 4));
    acc2 = vfmaq_f32(acc2, vld1q_f32(a + i + 8), vld1q_f32(b + i + 8));
    acc3 = vfmaq_f32(acc3, vld1q_f32(a + i + 12), vld1q_f32(b + i + 12));
  }
  acc0 = vaddq_f32(vaddq_f32(acc0, acc1), vaddq_f32(acc2, acc3));
  for (; i + 3 < dim; i += 4) {
    acc0 = vfmaq_f32(acc0, vld1q_f32(a + i), vld1q_f32(b + i));
  }
  dot = vaddvq_f32(acc0);
#elif defined(GEMINI_X86_RUNTIME_AVX2)
  if (CpuSupportsAvx2Fma()) return DotProductAvx2(a, b, dim);
  float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
  for (; i + 3 < dim; i += 4) {
    s0 += a[i] * b[i];
    s1 += a[i + 1] * b[i + 1];
    s2 += a[i + 2] * b[i + 2];
    s3 += a[i + 3] * b[i + 3];
  }
  dot = (s0 + s1) + (s2 + s3);
#else
  float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
  for (; i + 3 < dim; i += 4) {
    s0 += a[i] * b[i];
    s1 += a[i + 1] * b[i + 1];
    s2 += a[i + 2] * b[i + 2];
    s3 += a[i + 3] * b[i + 3];
  }
  dot = (s0 + s1) + (s2 + s3);
#endif
  for (; i < dim; i++) {
    dot += a[i] * b[i];
  }
  return dot;
}

float VectorNormSq(const float* a, size_t dim) {
  return DotProduct(a, a, dim);
}

float InnerProductDistance(const float* a, const float* b, size_t dim) {
  return -DotProduct(a, b, dim);
}

float Float16ToFloat32(uint16_t h) {
  uint32_t sign = static_cast<uint32_t>(h >> 15) << 31;
  uint32_t exp = (h >> 10) & 0x1Fu;
  uint32_t mant = h & 0x3FFu;
  uint32_t bits = 0;
  if (exp == 0) {
    if (mant == 0) {
      bits = sign;
    } else {
      // Subnormal
      exp = 1;
      while ((mant & 0x400u) == 0) {
        mant <<= 1;
        exp--;
      }
      mant &= 0x3FFu;
      bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
  } else if (exp == 31u) {
    bits = sign | 0x7F800000u | (mant << 13);
  } else {
    bits = sign | ((exp + 112u) << 23) | (mant << 13);
  }
  float out = 0.0f;
  std::memcpy(&out, &bits, sizeof(out));
  return out;
}

uint16_t Float32ToFloat16(float f) {
  uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof(bits));
  uint16_t sign = static_cast<uint16_t>((bits >> 16) & 0x8000u);
  int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
  uint32_t mant = bits & 0x7FFFFFu;
  if (exp <= 0) {
    if (exp < -10) return sign;
    mant |= 0x800000u;
    uint32_t shift = static_cast<uint32_t>(14 - exp);
    return static_cast<uint16_t>(sign | (mant >> shift));
  }
  if (exp >= 31) {
    if (((bits >> 23) & 0xFFu) == 0xFFu && mant != 0) {
      return static_cast<uint16_t>(sign | 0x7E00u);  // NaN
    }
    return static_cast<uint16_t>(sign | 0x7C00u);  // Inf
  }
  return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) |
                               ((mant + 0x1000u) >> 13));
}

float BFloat16ToFloat32(uint16_t bf) {
  uint32_t bits = static_cast<uint32_t>(bf) << 16;
  float out = 0.0f;
  std::memcpy(&out, &bits, sizeof(out));
  return out;
}

uint16_t Float32ToBFloat16(float f) {
  uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof(bits));
  // Round to nearest even
  uint32_t lsb = (bits >> 16) & 1u;
  bits += 0x7FFFu + lsb;
  return static_cast<uint16_t>(bits >> 16);
}

void QuantizeSq8(const float* src, size_t dim, uint8_t* dst, Sq8Meta& meta) {
  if (dim == 0) {
    meta = {0.0f, 0.0f};
    return;
  }
  float mn = src[0], mx = src[0];
  for (size_t i = 1; i < dim; i++) {
    if (src[i] < mn) mn = src[i];
    if (src[i] > mx) mx = src[i];
  }
  meta.min_val = mn;
  float range = mx - mn;
  if (range <= 1e-12f) {
    meta.scale = 0.0f;
    std::memset(dst, 0, dim);
    return;
  }
  meta.scale = range / 255.0f;
  float inv = 255.0f / range;
  for (size_t i = 0; i < dim; i++) {
    int q = static_cast<int>(std::lround((src[i] - mn) * inv));
    if (q < 0) q = 0;
    if (q > 255) q = 255;
    dst[i] = static_cast<uint8_t>(q);
  }
}

void DequantizeSq8(const uint8_t* src, const Sq8Meta& meta, size_t dim, float* dst) {
  for (size_t i = 0; i < dim; i++) {
    dst[i] = meta.min_val + static_cast<float>(src[i]) * meta.scale;
  }
}

float Sq8Distance(const float* query, const uint8_t* qvec, const Sq8Meta& meta,
                  size_t dim, DistanceMetric metric) {
  const float mn = meta.min_val;
  const float sc = meta.scale;
  size_t i = 0;

  if (metric == DistanceMetric::kL2) {
    float sum = 0.0f;
#if defined(GEMINI_SIMD_NEON)
    float32x4_t vmn = vdupq_n_f32(mn);
    float32x4_t vsc = vdupq_n_f32(sc);
    float32x4_t acc0 = vdupq_n_f32(0.0f);
    float32x4_t acc1 = vdupq_n_f32(0.0f);
    for (; i + 7 < dim; i += 8) {
      uint8x8_t u8 = vld1_u8(qvec + i);
      uint16x8_t u16 = vmovl_u8(u8);
      float32x4_t f0 = vfmaq_f32(vmn, vcvtq_f32_u32(vmovl_u16(vget_low_u16(u16))), vsc);
      float32x4_t f1 = vfmaq_f32(vmn, vcvtq_f32_u32(vmovl_u16(vget_high_u16(u16))), vsc);
      float32x4_t d0 = vsubq_f32(vld1q_f32(query + i), f0);
      float32x4_t d1 = vsubq_f32(vld1q_f32(query + i + 4), f1);
      acc0 = vfmaq_f32(acc0, d0, d0);
      acc1 = vfmaq_f32(acc1, d1, d1);
    }
    sum = vaddvq_f32(vaddq_f32(acc0, acc1));
#elif defined(GEMINI_SIMD_AVX2)
    __m256 vmn = _mm256_set1_ps(mn);
    __m256 vsc = _mm256_set1_ps(sc);
    __m256 acc = _mm256_setzero_ps();
    for (; i + 7 < dim; i += 8) {
      __m128i u8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(qvec + i));
      __m256 f = GEMINI_FMADD_PS(_mm256_cvtepi32_ps(_mm256_cvtepu8_epi32(u8)), vsc, vmn);
      __m256 d = _mm256_sub_ps(_mm256_loadu_ps(query + i), f);
      acc = GEMINI_FMADD_PS(d, d, acc);
    }
    __m128 lo = _mm256_castps256_ps128(acc);
    __m128 hi = _mm256_extractf128_ps(acc, 1);
    __m128 s4 = _mm_add_ps(lo, hi);
    __m128 shuf = _mm_movehdup_ps(s4);
    __m128 s2 = _mm_add_ps(s4, shuf);
    shuf = _mm_movehl_ps(shuf, s2);
    sum = _mm_cvtss_f32(_mm_add_ss(s2, shuf));
#endif
    for (; i < dim; i++) {
      float d = query[i] - (mn + static_cast<float>(qvec[i]) * sc);
      sum += d * d;
    }
    return sum;
  }

  if (metric == DistanceMetric::kIP) {
    float sum = 0.0f;
#if defined(GEMINI_SIMD_NEON)
    float32x4_t vmn = vdupq_n_f32(mn);
    float32x4_t vsc = vdupq_n_f32(sc);
    float32x4_t acc0 = vdupq_n_f32(0.0f);
    float32x4_t acc1 = vdupq_n_f32(0.0f);
    for (; i + 7 < dim; i += 8) {
      uint8x8_t u8 = vld1_u8(qvec + i);
      uint16x8_t u16 = vmovl_u8(u8);
      float32x4_t f0 = vfmaq_f32(vmn, vcvtq_f32_u32(vmovl_u16(vget_low_u16(u16))), vsc);
      float32x4_t f1 = vfmaq_f32(vmn, vcvtq_f32_u32(vmovl_u16(vget_high_u16(u16))), vsc);
      acc0 = vfmaq_f32(acc0, vld1q_f32(query + i), f0);
      acc1 = vfmaq_f32(acc1, vld1q_f32(query + i + 4), f1);
    }
    sum = vaddvq_f32(vaddq_f32(acc0, acc1));
#elif defined(GEMINI_SIMD_AVX2)
    __m256 vmn = _mm256_set1_ps(mn);
    __m256 vsc = _mm256_set1_ps(sc);
    __m256 acc = _mm256_setzero_ps();
    for (; i + 7 < dim; i += 8) {
      __m128i u8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(qvec + i));
      __m256 f = GEMINI_FMADD_PS(_mm256_cvtepi32_ps(_mm256_cvtepu8_epi32(u8)), vsc, vmn);
      acc = GEMINI_FMADD_PS(_mm256_loadu_ps(query + i), f, acc);
    }
    __m128 lo = _mm256_castps256_ps128(acc);
    __m128 hi = _mm256_extractf128_ps(acc, 1);
    __m128 s4 = _mm_add_ps(lo, hi);
    __m128 shuf = _mm_movehdup_ps(s4);
    __m128 s2 = _mm_add_ps(s4, shuf);
    shuf = _mm_movehl_ps(shuf, s2);
    sum = _mm_cvtss_f32(_mm_add_ss(s2, shuf));
#endif
    for (; i < dim; i++) {
      sum += query[i] * (mn + static_cast<float>(qvec[i]) * sc);
    }
    return -sum;
  }

  // Cosine
  float dot = 0.0f, na = 0.0f, nb = 0.0f;
#if defined(GEMINI_SIMD_NEON)
  float32x4_t vmn = vdupq_n_f32(mn);
  float32x4_t vsc = vdupq_n_f32(sc);
  float32x4_t vdot = vdupq_n_f32(0.0f);
  float32x4_t vna = vdupq_n_f32(0.0f);
  float32x4_t vnb = vdupq_n_f32(0.0f);
  for (; i + 7 < dim; i += 8) {
    uint8x8_t u8 = vld1_u8(qvec + i);
    uint16x8_t u16 = vmovl_u8(u8);
    float32x4_t b0 = vfmaq_f32(vmn, vcvtq_f32_u32(vmovl_u16(vget_low_u16(u16))), vsc);
    float32x4_t b1 = vfmaq_f32(vmn, vcvtq_f32_u32(vmovl_u16(vget_high_u16(u16))), vsc);
    float32x4_t a0 = vld1q_f32(query + i);
    float32x4_t a1 = vld1q_f32(query + i + 4);
    vdot = vfmaq_f32(vfmaq_f32(vdot, a0, b0), a1, b1);
    vna = vfmaq_f32(vfmaq_f32(vna, a0, a0), a1, a1);
    vnb = vfmaq_f32(vfmaq_f32(vnb, b0, b0), b1, b1);
  }
  dot = vaddvq_f32(vdot);
  na = vaddvq_f32(vna);
  nb = vaddvq_f32(vnb);
#elif defined(GEMINI_SIMD_AVX2)
  auto HSum = [](__m256 v) -> float {
    __m128 lo = _mm256_castps256_ps128(v);
    __m128 hi = _mm256_extractf128_ps(v, 1);
    __m128 s4 = _mm_add_ps(lo, hi);
    __m128 shuf = _mm_movehdup_ps(s4);
    __m128 s2 = _mm_add_ps(s4, shuf);
    shuf = _mm_movehl_ps(shuf, s2);
    return _mm_cvtss_f32(_mm_add_ss(s2, shuf));
  };
  __m256 vmn = _mm256_set1_ps(mn);
  __m256 vsc = _mm256_set1_ps(sc);
  __m256 vdot = _mm256_setzero_ps();
  __m256 vna = _mm256_setzero_ps();
  __m256 vnb = _mm256_setzero_ps();
  for (; i + 7 < dim; i += 8) {
    __m128i u8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(qvec + i));
    __m256 vb = GEMINI_FMADD_PS(_mm256_cvtepi32_ps(_mm256_cvtepu8_epi32(u8)), vsc, vmn);
    __m256 va = _mm256_loadu_ps(query + i);
    vdot = GEMINI_FMADD_PS(va, vb, vdot);
    vna = GEMINI_FMADD_PS(va, va, vna);
    vnb = GEMINI_FMADD_PS(vb, vb, vnb);
  }
  dot = HSum(vdot);
  na = HSum(vna);
  nb = HSum(vnb);
#endif
  for (; i < dim; i++) {
    float a = query[i];
    float b = mn + static_cast<float>(qvec[i]) * sc;
    dot += a * b;
    na += a * a;
    nb += b * b;
  }
  float denom = std::sqrt(na * nb);
  if (denom == 0.0f) return 1.0f;
  return 1.0f - dot / denom;
}

void QuantizeBq(const float* src, size_t dim, uint64_t* dst) {
  size_t words = BqWords(dim);
  std::memset(dst, 0, words * sizeof(uint64_t));
  for (size_t i = 0; i < dim; i++) {
    if (src[i] >= 0.0f) {
      dst[i >> 6] |= (uint64_t{1} << (i & 63));
    }
  }
}

void DequantizeBq(const uint64_t* src, size_t dim, float* dst) {
  for (size_t i = 0; i < dim; i++) {
    dst[i] = ((src[i >> 6] >> (i & 63)) & 1u) ? 1.0f : -1.0f;
  }
}

float BqHammingDistance(const uint64_t* a, const uint64_t* b, size_t dim) {
  if (dim == 0) return 0.0f;
  const size_t words = BqWords(dim);
  uint64_t diff = 0;
  size_t i = 0;
#if defined(GEMINI_SIMD_NEON)
  uint64x2_t acc = vdupq_n_u64(0);
  for (; i + 1 < words; i += 2) {
    uint8x16_t va = vld1q_u8(reinterpret_cast<const uint8_t*>(a + i));
    uint8x16_t vb = vld1q_u8(reinterpret_cast<const uint8_t*>(b + i));
    uint8x16_t cnt = vcntq_u8(veorq_u8(va, vb));
    acc = vaddq_u64(acc, vpaddlq_u32(vpaddlq_u16(vpaddlq_u8(cnt))));
  }
  diff = vaddvq_u64(acc);
#endif
  for (; i < words; i++) {
    diff += static_cast<uint64_t>(__builtin_popcountll(a[i] ^ b[i]));
  }
  return static_cast<float>(diff) / static_cast<float>(dim);
}

float Fp16Distance(const float* query, const uint16_t* fp16_vec,
                   size_t dim, DistanceMetric metric) {
#if defined(__ARM_NEON) || defined(__aarch64__)
  size_t i = 0;
  if (metric == DistanceMetric::kL2) {
    float32x4_t acc = vdupq_n_f32(0.0f);
    for (; i + 4 <= dim; i += 4) {
      float32x4_t qa = vld1q_f32(query + i);
      float16x4_t hb = vld1_f16(reinterpret_cast<const __fp16*>(fp16_vec + i));
      float32x4_t qb = vcvt_f32_f16(hb);
      float32x4_t diff = vsubq_f32(qa, qb);
      acc = vfmaq_f32(acc, diff, diff);
    }
    float sum = vaddvq_f32(acc);
    for (; i < dim; i++) {
      float d = query[i] - Float16ToFloat32(fp16_vec[i]);
      sum += d * d;
    }
    return sum;
  }
  if (metric == DistanceMetric::kIP) {
    float32x4_t acc = vdupq_n_f32(0.0f);
    for (; i + 4 <= dim; i += 4) {
      float32x4_t qa = vld1q_f32(query + i);
      float16x4_t hb = vld1_f16(reinterpret_cast<const __fp16*>(fp16_vec + i));
      float32x4_t qb = vcvt_f32_f16(hb);
      acc = vfmaq_f32(acc, qa, qb);
    }
    float dot = vaddvq_f32(acc);
    for (; i < dim; i++) {
      dot += query[i] * Float16ToFloat32(fp16_vec[i]);
    }
    return 1.0f - dot;
  }
  // Cosine distance (NEON FP16->FP32 FMA)
  float32x4_t vdot = vdupq_n_f32(0.0f);
  float32x4_t vna = vdupq_n_f32(0.0f);
  float32x4_t vnb = vdupq_n_f32(0.0f);
  for (; i + 4 <= dim; i += 4) {
    float32x4_t qa = vld1q_f32(query + i);
    float16x4_t hb = vld1_f16(reinterpret_cast<const __fp16*>(fp16_vec + i));
    float32x4_t qb = vcvt_f32_f16(hb);
    vdot = vfmaq_f32(vdot, qa, qb);
    vna = vfmaq_f32(vna, qa, qa);
    vnb = vfmaq_f32(vnb, qb, qb);
  }
  float dot = vaddvq_f32(vdot);
  float na = vaddvq_f32(vna);
  float nb = vaddvq_f32(vnb);
  for (; i < dim; i++) {
    float a = query[i];
    float b = Float16ToFloat32(fp16_vec[i]);
    dot += a * b;
    na += a * a;
    nb += b * b;
  }
  float denom = std::sqrt(na * nb);
  if (denom == 0.0f) return 1.0f;
  return 1.0f - dot / denom;
#else
  if (metric == DistanceMetric::kL2) {
    float sum = 0.0f;
    for (size_t i = 0; i < dim; i++) {
      float d = query[i] - Float16ToFloat32(fp16_vec[i]);
      sum += d * d;
    }
    return sum;
  }
  if (metric == DistanceMetric::kIP) {
    float dot = 0.0f;
    for (size_t i = 0; i < dim; i++) {
      dot += query[i] * Float16ToFloat32(fp16_vec[i]);
    }
    return 1.0f - dot;
  }
  // Cosine distance
  float dot = 0.0f, na = 0.0f, nb = 0.0f;
  for (size_t i = 0; i < dim; i++) {
    float a = query[i];
    float b = Float16ToFloat32(fp16_vec[i]);
    dot += a * b;
    na += a * a;
    nb += b * b;
  }
  float denom = std::sqrt(na * nb);
  if (denom == 0.0f) return 1.0f;
  return 1.0f - dot / denom;
#endif
}

FlatVectorIndex::FlatVectorIndex(size_t dim, DistanceMetric metric,
                                 VectorQuantization quantization,
                                 VectorRerankType rerank,
                                 size_t bq_oversample)
    : dim_(dim),
      metric_(metric),
      quantization_(quantization),
      rerank_(quantization == VectorQuantization::kBq ? rerank : VectorRerankType::kNone),
      bq_oversample_(bq_oversample > 0 ? bq_oversample : 4),
      bq_words_(BqWords(dim)) {}

float FlatVectorIndex::RerankDistanceAt(const float* query, size_t idx) const {
  if (rerank_ == VectorRerankType::kFp16) {
    return Fp16Distance(query, fp16_data_.data() + idx * dim_, dim_, metric_);
  }
  if (rerank_ == VectorRerankType::kSq8) {
    return Sq8Distance(query, sq8_data_.data() + idx * dim_, sq8_meta_[idx],
                       dim_, metric_);
  }
  return DistanceAt(query, idx, GetDistanceFunction(metric_));
}

float FlatVectorIndex::DistanceAt(const float* query, size_t idx, DistFn dist_fn) const {
  if (quantization_ == VectorQuantization::kSq8) {
    return Sq8Distance(query, sq8_data_.data() + idx * dim_, sq8_meta_[idx],
                       dim_, metric_);
  }
  if (quantization_ == VectorQuantization::kBq) {
    std::vector<uint64_t> qbq(bq_words_);
    QuantizeBq(query, dim_, qbq.data());
    return BqHammingDistance(qbq.data(), bq_data_.data() + idx * bq_words_, dim_);
  }
  return dist_fn(query, data_.data() + idx * dim_, dim_);
}

void FlatVectorIndex::Add(const std::string& doc_id, const float* data) {
  auto it = id_to_idx_.find(doc_id);
  if (it != id_to_idx_.end()) {
    size_t idx = it->second;
    if (quantization_ == VectorQuantization::kSq8) {
      QuantizeSq8(data, dim_, sq8_data_.data() + idx * dim_, sq8_meta_[idx]);
    } else if (quantization_ == VectorQuantization::kBq) {
      QuantizeBq(data, dim_, bq_data_.data() + idx * bq_words_);
      if (rerank_ == VectorRerankType::kFp16) {
        uint16_t* dst = fp16_data_.data() + idx * dim_;
        for (size_t d = 0; d < dim_; d++) dst[d] = Float32ToFloat16(data[d]);
      } else if (rerank_ == VectorRerankType::kSq8) {
        QuantizeSq8(data, dim_, sq8_data_.data() + idx * dim_, sq8_meta_[idx]);
      }
    } else {
      std::memcpy(data_.data() + idx * dim_, data, dim_ * sizeof(float));
    }
    return;
  }
  size_t idx = ids_.size();
  id_to_idx_[doc_id] = idx;
  ids_.push_back(doc_id);
  if (quantization_ == VectorQuantization::kSq8) {
    sq8_data_.resize((idx + 1) * dim_);
    sq8_meta_.emplace_back();
    QuantizeSq8(data, dim_, sq8_data_.data() + idx * dim_, sq8_meta_[idx]);
  } else if (quantization_ == VectorQuantization::kBq) {
    bq_data_.resize((idx + 1) * bq_words_);
    QuantizeBq(data, dim_, bq_data_.data() + idx * bq_words_);
    if (rerank_ == VectorRerankType::kFp16) {
      fp16_data_.resize((idx + 1) * dim_);
      uint16_t* dst = fp16_data_.data() + idx * dim_;
      for (size_t d = 0; d < dim_; d++) dst[d] = Float32ToFloat16(data[d]);
    } else if (rerank_ == VectorRerankType::kSq8) {
      sq8_data_.resize((idx + 1) * dim_);
      sq8_meta_.emplace_back();
      QuantizeSq8(data, dim_, sq8_data_.data() + idx * dim_, sq8_meta_[idx]);
    }
  } else {
    data_.insert(data_.end(), data, data + dim_);
  }
}

bool FlatVectorIndex::Remove(const std::string& doc_id) {
  auto it = id_to_idx_.find(doc_id);
  if (it == id_to_idx_.end()) return false;
  size_t idx = it->second;
  size_t last = ids_.size() - 1;
  if (idx != last) {
    if (quantization_ == VectorQuantization::kSq8) {
      std::memcpy(sq8_data_.data() + idx * dim_, sq8_data_.data() + last * dim_, dim_);
      sq8_meta_[idx] = sq8_meta_[last];
    } else if (quantization_ == VectorQuantization::kBq) {
      std::memcpy(bq_data_.data() + idx * bq_words_,
                  bq_data_.data() + last * bq_words_,
                  bq_words_ * sizeof(uint64_t));
      if (rerank_ == VectorRerankType::kFp16) {
        std::memcpy(fp16_data_.data() + idx * dim_,
                    fp16_data_.data() + last * dim_,
                    dim_ * sizeof(uint16_t));
      } else if (rerank_ == VectorRerankType::kSq8) {
        std::memcpy(sq8_data_.data() + idx * dim_,
                    sq8_data_.data() + last * dim_, dim_);
        sq8_meta_[idx] = sq8_meta_[last];
      }
    } else {
      std::memcpy(data_.data() + idx * dim_, data_.data() + last * dim_,
                  dim_ * sizeof(float));
    }
    ids_[idx] = std::move(ids_[last]);
    id_to_idx_[ids_[idx]] = idx;
  }
  ids_.pop_back();
  if (quantization_ == VectorQuantization::kSq8) {
    sq8_data_.resize(ids_.size() * dim_);
    sq8_meta_.pop_back();
  } else if (quantization_ == VectorQuantization::kBq) {
    bq_data_.resize(ids_.size() * bq_words_);
    if (rerank_ == VectorRerankType::kFp16) {
      fp16_data_.resize(ids_.size() * dim_);
    } else if (rerank_ == VectorRerankType::kSq8) {
      sq8_data_.resize(ids_.size() * dim_);
      sq8_meta_.pop_back();
    }
  } else {
    data_.resize(ids_.size() * dim_);
  }
  id_to_idx_.erase(it);
  return true;
}

std::vector<KnnResult> FlatVectorIndex::KnnQuery(const float* query,
                                                  size_t k) const {
  return KnnQueryEf(query, k, 0, 0);
}

std::vector<KnnResult> FlatVectorIndex::KnnQueryEf(const float* query, size_t k,
                                                    size_t /*ef_runtime*/,
                                                    size_t oversample) const {
  const size_t total = ids_.size();
  if (total == 0 || k == 0) return {};

  if (quantization_ == VectorQuantization::kBq &&
      rerank_ != VectorRerankType::kNone) {
    // Stage 1: ultra-fast BQ Hamming coarse scan
    std::vector<uint64_t> qbq(bq_words_);
    QuantizeBq(query, dim_, qbq.data());
    std::vector<std::pair<float, size_t>> coarse;
    coarse.reserve(total);
    for (size_t idx = 0; idx < total; idx++) {
      if ((idx & 1023) == 1023 && gemini_search::IsQueryTimedOut()) return {};
      coarse.emplace_back(
          BqHammingDistance(qbq.data(), bq_data_.data() + idx * bq_words_, dim_),
          idx);
    }
    size_t os = (oversample > 0) ? oversample : bq_oversample_;
    size_t cand_k = std::min(total, std::max(k, k * os));
    std::partial_sort(coarse.begin(),
                      coarse.begin() + static_cast<ptrdiff_t>(cand_k),
                      coarse.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });

    // Stage 2: exact FP16/SQ8 rerank on top cand_k candidates
    std::vector<KnnResult> reranked;
    reranked.reserve(cand_k);
    for (size_t i = 0; i < cand_k; i++) {
      size_t idx = coarse[i].second;
      reranked.push_back({ids_[idx], RerankDistanceAt(query, idx)});
    }
    size_t n = std::min(k, reranked.size());
    std::partial_sort(reranked.begin(),
                      reranked.begin() + static_cast<ptrdiff_t>(n),
                      reranked.end(),
                      [](const KnnResult& a, const KnnResult& b) {
                        return a.score < b.score;
                      });
    reranked.resize(n);
    return reranked;
  }

  DistFn dist_fn = GetDistanceFunction(metric_);
  std::vector<KnnResult> results;
  results.reserve(total);
  if (quantization_ == VectorQuantization::kBq) {
    std::vector<uint64_t> qbq(bq_words_);
    QuantizeBq(query, dim_, qbq.data());
    for (size_t idx = 0; idx < total; idx++) {
      if ((idx & 1023) == 1023 && gemini_search::IsQueryTimedOut()) return {};
      results.push_back(
          {ids_[idx],
           BqHammingDistance(qbq.data(), bq_data_.data() + idx * bq_words_, dim_)});
    }
  } else {
    for (size_t idx = 0; idx < total; idx++) {
      if ((idx & 1023) == 1023 && gemini_search::IsQueryTimedOut()) return {};
      results.push_back({ids_[idx], DistanceAt(query, idx, dist_fn)});
    }
  }

  size_t n = std::min(k, results.size());
  std::partial_sort(results.begin(), results.begin() + static_cast<long>(n),
                    results.end(),
                    [](const KnnResult& a, const KnnResult& b) {
                      return a.score < b.score;
                    });
  results.resize(n);
  return results;
}

std::vector<KnnResult> FlatVectorIndex::KnnQueryFiltered(
    const float* query, size_t k,
    const std::vector<std::string>& candidates,
    size_t /*ef_runtime*/, size_t /*oversample*/) const {
  DistFn dist_fn = GetDistanceFunction(metric_);
  std::vector<KnnResult> results;
  if (quantization_ == VectorQuantization::kBq &&
      rerank_ != VectorRerankType::kNone) {
    for (const auto& doc_id : candidates) {
      auto it = id_to_idx_.find(doc_id);
      if (it == id_to_idx_.end()) continue;
      results.push_back({doc_id, RerankDistanceAt(query, it->second)});
    }
  } else if (quantization_ == VectorQuantization::kBq) {
    std::vector<uint64_t> qbq(bq_words_);
    QuantizeBq(query, dim_, qbq.data());
    for (const auto& doc_id : candidates) {
      auto it = id_to_idx_.find(doc_id);
      if (it == id_to_idx_.end()) continue;
      results.push_back(
          {doc_id,
           BqHammingDistance(qbq.data(), bq_data_.data() + it->second * bq_words_, dim_)});
    }
  } else {
    for (const auto& doc_id : candidates) {
      auto it = id_to_idx_.find(doc_id);
      if (it == id_to_idx_.end()) continue;
      results.push_back({doc_id, DistanceAt(query, it->second, dist_fn)});
    }
  }

  size_t n = std::min(k, results.size());
  std::partial_sort(results.begin(), results.begin() + static_cast<long>(n),
                    results.end(),
                    [](const KnnResult& a, const KnnResult& b) {
                      return a.score < b.score;
                    });
  results.resize(n);
  return results;
}

std::vector<KnnResult> FlatVectorIndex::RangeQuery(const float* query,
                                                    float radius) const {
  DistFn dist_fn = GetDistanceFunction(metric_);
  const size_t total = ids_.size();
  std::vector<KnnResult> results;
  if (quantization_ == VectorQuantization::kBq) {
    std::vector<uint64_t> qbq(bq_words_);
    QuantizeBq(query, dim_, qbq.data());
    for (size_t idx = 0; idx < total; idx++) {
      float score =
          BqHammingDistance(qbq.data(), bq_data_.data() + idx * bq_words_, dim_);
      if (score <= radius) results.push_back({ids_[idx], score});
    }
  } else {
    for (size_t idx = 0; idx < total; idx++) {
      float score = DistanceAt(query, idx, dist_fn);
      if (score <= radius) {
        results.push_back({ids_[idx], score});
      }
    }
  }
  std::sort(results.begin(), results.end(),
            [](const KnnResult& a, const KnnResult& b) {
              if (a.score != b.score) return a.score < b.score;
              return a.doc_id < b.doc_id;
            });
  return results;
}

size_t FlatVectorIndex::Size() const { return ids_.size(); }
size_t FlatVectorIndex::Dim() const { return dim_; }
DistanceMetric FlatVectorIndex::Metric() const { return metric_; }
void FlatVectorIndex::Clear() {
  data_.clear();
  sq8_data_.clear();
  sq8_meta_.clear();
  fp16_data_.clear();
  bq_data_.clear();
  ids_.clear();
  id_to_idx_.clear();
}

bool DecodeVectorBlob(const std::string& blob, size_t dim,
                      VectorDataType dtype, std::vector<float>& out) {
  if (dim == 0) return false;
  if (dtype == VectorDataType::kFloat64) {
    if (blob.size() != dim * sizeof(double)) return false;
    out.resize(dim);
    for (size_t i = 0; i < dim; i++) {
      double d = 0.0;
      std::memcpy(&d, blob.data() + i * sizeof(double), sizeof(double));
      out[i] = static_cast<float>(d);
    }
    return true;
  }
  if (dtype == VectorDataType::kFloat16) {
    if (blob.size() != dim * sizeof(uint16_t)) return false;
    out.resize(dim);
    for (size_t i = 0; i < dim; i++) {
      uint16_t h = 0;
      std::memcpy(&h, blob.data() + i * sizeof(uint16_t), sizeof(uint16_t));
      out[i] = Float16ToFloat32(h);
    }
    return true;
  }
  if (dtype == VectorDataType::kBFloat16) {
    if (blob.size() != dim * sizeof(uint16_t)) return false;
    out.resize(dim);
    for (size_t i = 0; i < dim; i++) {
      uint16_t bf = 0;
      std::memcpy(&bf, blob.data() + i * sizeof(uint16_t), sizeof(uint16_t));
      out[i] = BFloat16ToFloat32(bf);
    }
    return true;
  }
  if (blob.size() != dim * sizeof(float)) return false;
  out.resize(dim);
  std::memcpy(out.data(), blob.data(), blob.size());
  return true;
}

DistFn GetDistanceFunction(DistanceMetric metric) {
  switch (metric) {
    case DistanceMetric::kL2: return L2Distance;
    case DistanceMetric::kCosine: return CosineDistance;
    case DistanceMetric::kIP: return InnerProductDistance;
  }
  return L2Distance;
}

VectorIndexBase& VectorFieldIndices::GetOrCreate(
    const std::string& field_name, const VectorFieldParams& params) {
  auto it = field_indices_.find(field_name);
  if (it != field_indices_.end()) return *it->second;

  std::unique_ptr<VectorIndexBase> idx;
  if (params.algorithm == VectorAlgorithm::kHnsw) {
    idx = std::make_unique<HnswIndex>(params.dim, params.metric,
                                      params.m, params.ef_construction,
                                      params.quantization,
                                      params.rerank, params.bq_oversample);
  } else {
    idx = std::make_unique<FlatVectorIndex>(params.dim, params.metric,
                                            params.quantization,
                                            params.rerank, params.bq_oversample);
  }
  auto [new_it, inserted] = field_indices_.emplace(field_name, std::move(idx));
  return *new_it->second;
}

const VectorIndexBase* VectorFieldIndices::Get(
    const std::string& field_name) const {
  auto it = field_indices_.find(field_name);
  if (it == field_indices_.end()) return nullptr;
  return it->second.get();
}

void VectorFieldIndices::Clear() { field_indices_.clear(); }
