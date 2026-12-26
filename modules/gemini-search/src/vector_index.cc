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

__attribute__((target("avx2,fma"))) inline __m256i Popcnt256(__m256i v, __m256i lut,
                                                             __m256i low_mask) {
  __m256i lo = _mm256_and_si256(v, low_mask);
  __m256i hi = _mm256_and_si256(_mm256_srli_epi16(v, 4), low_mask);
  __m256i c_lo = _mm256_shuffle_epi8(lut, lo);
  __m256i c_hi = _mm256_shuffle_epi8(lut, hi);
  return _mm256_sad_epu8(_mm256_add_epi8(c_lo, c_hi), _mm256_setzero_si256());
}

__attribute__((target("avx2,fma"))) inline uint64_t HSumU64x4(__m256i v) {
  alignas(32) uint64_t tmp[4];
  _mm256_store_si256(reinterpret_cast<__m256i*>(tmp), v);
  return tmp[0] + tmp[1] + tmp[2] + tmp[3];
}

__attribute__((target("avx2,fma"))) void RabitqBitplanePopcntAvx2(
    const uint64_t* code, const uint64_t* plane0, const uint64_t* plane1,
    const uint64_t* plane2, const uint64_t* plane3, size_t words,
    uint64_t& p0, uint64_t& p1, uint64_t& p2, uint64_t& p3, uint64_t& cb) {
  const __m256i lut = _mm256_setr_epi8(
      0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4,
      0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4);
  const __m256i low_mask = _mm256_set1_epi8(0x0F);
  __m256i acc0 = _mm256_setzero_si256();
  __m256i acc1 = _mm256_setzero_si256();
  __m256i acc2 = _mm256_setzero_si256();
  __m256i acc3 = _mm256_setzero_si256();
  __m256i accb = _mm256_setzero_si256();
  size_t i = 0;
  for (; i + 3 < words; i += 4) {
    __m256i vc = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(code + i));
    __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(plane0 + i));
    __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(plane1 + i));
    __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(plane2 + i));
    __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(plane3 + i));
    acc0 = _mm256_add_epi64(acc0, Popcnt256(_mm256_and_si256(vc, v0), lut, low_mask));
    acc1 = _mm256_add_epi64(acc1, Popcnt256(_mm256_and_si256(vc, v1), lut, low_mask));
    acc2 = _mm256_add_epi64(acc2, Popcnt256(_mm256_and_si256(vc, v2), lut, low_mask));
    acc3 = _mm256_add_epi64(acc3, Popcnt256(_mm256_and_si256(vc, v3), lut, low_mask));
    accb = _mm256_add_epi64(accb, Popcnt256(vc, lut, low_mask));
  }
  p0 = HSumU64x4(acc0);
  p1 = HSumU64x4(acc1);
  p2 = HSumU64x4(acc2);
  p3 = HSumU64x4(acc3);
  cb = HSumU64x4(accb);
  for (; i < words; ++i) {
    uint64_t c = code[i];
    p0 += static_cast<uint64_t>(__builtin_popcountll(c & plane0[i]));
    p1 += static_cast<uint64_t>(__builtin_popcountll(c & plane1[i]));
    p2 += static_cast<uint64_t>(__builtin_popcountll(c & plane2[i]));
    p3 += static_cast<uint64_t>(__builtin_popcountll(c & plane3[i]));
    cb += static_cast<uint64_t>(__builtin_popcountll(c));
  }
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
  uint32_t rounded = (mant + 0x1000u) >> 13;
  if (rounded >= 0x400u) {
    rounded = 0;
    ++exp;
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);  // Inf
  }
  return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | rounded);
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

namespace {

inline uint64_t RabitqSplitMix64(uint64_t& x) {
  uint64_t z = (x += 0x9e3779b97f4a7c15ULL);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31);
}

inline void FwhtInPlace(float* data, size_t n) {
  for (size_t h = 1; h < n; h <<= 1) {
    for (size_t i = 0; i < n; i += (h << 1)) {
      float* a = data + i;
      float* b = data + i + h;
      for (size_t j = 0; j < h; ++j) {
        float x = a[j];
        float y = b[j];
        a[j] = x + y;
        b[j] = x - y;
      }
    }
  }
}

}  // namespace

void RabitqRotate(const float* src, size_t dim, float* dst, uint64_t seed) {
  const size_t d_pad = RabitqPaddedDim(dim);
  if (d_pad == 0) return;
  std::memcpy(dst, src, dim * sizeof(float));
  if (d_pad > dim) {
    std::memset(dst + dim, 0, (d_pad - dim) * sizeof(float));
  }
  if (d_pad == 1) return;

  const float inv_sqrt_d = 1.0f / std::sqrt(static_cast<float>(d_pad));
  for (uint64_t round = 0; round < 3; ++round) {
    uint64_t state = seed ^ ((round + 1ULL) * 0x9e3779b97f4a7c15ULL) ^
                     static_cast<uint64_t>(d_pad);
    for (size_t i = 0; i < d_pad; i += 64) {
      uint64_t bits = RabitqSplitMix64(state);
      size_t limit = std::min<size_t>(64, d_pad - i);
      for (size_t j = 0; j < limit; ++j) {
        if ((bits >> j) & 1ULL) dst[i + j] = -dst[i + j];
      }
    }
    FwhtInPlace(dst, d_pad);
    for (size_t i = 0; i < d_pad; ++i) {
      dst[i] *= inv_sqrt_d;
    }
  }
}

void QuantizeRabitq(const float* src, size_t dim, uint64_t* dst_bits,
                    RabitqMeta& meta, uint64_t seed) {
  const size_t d_pad = RabitqPaddedDim(dim);
  const size_t words = RabitqWords(dim);
  if (d_pad == 0 || words == 0) {
    meta = {0.0f, 0.0f};
    return;
  }
  std::memset(dst_bits, 0, words * sizeof(uint64_t));

  float stack_rot[2048];
  std::vector<float> heap_rot;
  float* rot = stack_rot;
  if (d_pad > 2048) {
    heap_rot.resize(d_pad);
    rot = heap_rot.data();
  }
  RabitqRotate(src, dim, rot, seed);

  float norm_sq = VectorNormSq(rot, d_pad);
  if (norm_sq <= 1e-24f) {
    meta = {0.0f, 0.0f};
    return;
  }
  float norm = std::sqrt(norm_sq);
  float inv_norm = 1.0f / norm;
  float l1_sum = 0.0f;
  for (size_t i = 0; i < d_pad; ++i) {
    float v = rot[i] * inv_norm;
    if (v >= 0.0f) {
      dst_bits[i >> 6] |= (uint64_t{1} << (i & 63));
      l1_sum += v;
    } else {
      l1_sum -= v;
    }
  }
  meta.norm = norm;
  meta.inv_l1_norm = (l1_sum > 1e-12f) ? (1.0f / l1_sum) : 0.0f;
}

void PrepareRabitqQuery(const float* query, size_t dim, RabitqQuery& out,
                        uint64_t seed) {
  const size_t d_pad = RabitqPaddedDim(dim);
  const size_t words = RabitqWords(dim);
  out.d_pad = d_pad;
  out.words = words;
  out.q_norm = 0.0f;
  out.c_bit = 0.0f;
  out.c_pop = 0.0f;
  out.c_const = 0.0f;

  if (d_pad == 0 || words == 0 || !query) {
    out.plane0 = out.plane1 = out.plane2 = out.plane3 = nullptr;
    return;
  }

  uint64_t* base = out.stack_planes;
  if (words > 32) {
    out.heap_planes.assign(4 * words, 0ULL);
    base = out.heap_planes.data();
  } else {
    std::memset(out.stack_planes, 0, 4 * words * sizeof(uint64_t));
  }
  uint64_t* p0 = base;
  uint64_t* p1 = base + words;
  uint64_t* p2 = base + 2 * words;
  uint64_t* p3 = base + 3 * words;
  out.plane0 = p0;
  out.plane1 = p1;
  out.plane2 = p2;
  out.plane3 = p3;

  float stack_rot[2048];
  std::vector<float> heap_rot;
  float* rot = stack_rot;
  if (d_pad > 2048) {
    heap_rot.resize(d_pad);
    rot = heap_rot.data();
  }
  RabitqRotate(query, dim, rot, seed);

  float norm_sq = VectorNormSq(rot, d_pad);
  if (norm_sq <= 1e-24f) return;
  float q_norm = std::sqrt(norm_sq);
  float inv_norm = 1.0f / q_norm;
  out.q_norm = q_norm;

  float v_min = rot[0] * inv_norm;
  float v_max = v_min;
  for (size_t i = 0; i < d_pad; ++i) {
    float v = rot[i] * inv_norm;
    rot[i] = v;
    if (v < v_min) v_min = v;
    if (v > v_max) v_max = v;
  }

  float range = v_max - v_min;
  float delta = range / 15.0f;
  float inv_delta = (range > 1e-12f) ? (15.0f / range) : 0.0f;
  float sum_q = 0.0f;
  for (size_t i = 0; i < d_pad; ++i) {
    int u = 0;
    if (inv_delta > 0.0f) {
      u = static_cast<int>(std::lround((rot[i] - v_min) * inv_delta));
      if (u < 0) u = 0;
      if (u > 15) u = 15;
    }
    sum_q += v_min + delta * static_cast<float>(u);
    size_t w = i >> 6;
    uint64_t bit = uint64_t{1} << (i & 63);
    if (u & 1) p0[w] |= bit;
    if (u & 2) p1[w] |= bit;
    if (u & 4) p2[w] |= bit;
    if (u & 8) p3[w] |= bit;
  }

  out.c_bit = 2.0f * delta;
  out.c_pop = 2.0f * v_min;
  out.c_const = -sum_q;
}

float RabitqDistance(const RabitqQuery& query, const uint64_t* code,
                     const RabitqMeta& meta, DistanceMetric metric) {
  if (query.words == 0 || query.q_norm == 0.0f || meta.norm == 0.0f ||
      meta.inv_l1_norm == 0.0f) {
    if (metric == DistanceMetric::kCosine) return 1.0f;
    if (metric == DistanceMetric::kIP) return 0.0f;
    return query.q_norm * query.q_norm + meta.norm * meta.norm;
  }

  const size_t words = query.words;
  uint64_t p0 = 0, p1 = 0, p2 = 0, p3 = 0, cb = 0;
  size_t i = 0;
#if defined(GEMINI_SIMD_NEON)
  uint16x8_t acc0 = vdupq_n_u16(0);
  uint16x8_t acc1 = vdupq_n_u16(0);
  uint16x8_t acc2 = vdupq_n_u16(0);
  uint16x8_t acc3 = vdupq_n_u16(0);
  uint16x8_t accb = vdupq_n_u16(0);
  for (; i + 1 < words; i += 2) {
    uint8x16_t vc = vld1q_u8(reinterpret_cast<const uint8_t*>(code + i));
    uint8x16_t v0 = vld1q_u8(reinterpret_cast<const uint8_t*>(query.plane0 + i));
    uint8x16_t v1 = vld1q_u8(reinterpret_cast<const uint8_t*>(query.plane1 + i));
    uint8x16_t v2 = vld1q_u8(reinterpret_cast<const uint8_t*>(query.plane2 + i));
    uint8x16_t v3 = vld1q_u8(reinterpret_cast<const uint8_t*>(query.plane3 + i));
    acc0 = vpadalq_u8(acc0, vcntq_u8(vandq_u8(vc, v0)));
    acc1 = vpadalq_u8(acc1, vcntq_u8(vandq_u8(vc, v1)));
    acc2 = vpadalq_u8(acc2, vcntq_u8(vandq_u8(vc, v2)));
    acc3 = vpadalq_u8(acc3, vcntq_u8(vandq_u8(vc, v3)));
    accb = vpadalq_u8(accb, vcntq_u8(vc));
  }
  p0 = vaddlvq_u16(acc0);
  p1 = vaddlvq_u16(acc1);
  p2 = vaddlvq_u16(acc2);
  p3 = vaddlvq_u16(acc3);
  cb = vaddlvq_u16(accb);
#elif defined(GEMINI_X86_RUNTIME_AVX2)
  if (words >= 4 && CpuSupportsAvx2Fma()) {
    RabitqBitplanePopcntAvx2(code, query.plane0, query.plane1, query.plane2,
                             query.plane3, words, p0, p1, p2, p3, cb);
    i = words;
  }
#endif
  for (; i < words; ++i) {
    uint64_t c = code[i];
    p0 += static_cast<uint64_t>(__builtin_popcountll(c & query.plane0[i]));
    p1 += static_cast<uint64_t>(__builtin_popcountll(c & query.plane1[i]));
    p2 += static_cast<uint64_t>(__builtin_popcountll(c & query.plane2[i]));
    p3 += static_cast<uint64_t>(__builtin_popcountll(c & query.plane3[i]));
    cb += static_cast<uint64_t>(__builtin_popcountll(c));
  }

  uint64_t s_bit = p0 + (p1 << 1) + (p2 << 2) + (p3 << 3);
  float raw_dot = query.c_bit * static_cast<float>(s_bit) +
                  query.c_pop * static_cast<float>(cb) + query.c_const;
  float est_cos = raw_dot * meta.inv_l1_norm;

  if (metric == DistanceMetric::kCosine) {
    return 1.0f - est_cos;
  }
  float est_ip = query.q_norm * meta.norm * est_cos;
  if (metric == DistanceMetric::kIP) {
    return -est_ip;
  }
  float l2 = query.q_norm * query.q_norm + meta.norm * meta.norm - 2.0f * est_ip;
  return (l2 > 0.0f) ? l2 : 0.0f;
}

float RabitqSymmetricDistance(const uint64_t* code_a, const RabitqMeta& meta_a,
                              const uint64_t* code_b, const RabitqMeta& meta_b,
                              size_t d_pad, size_t words, DistanceMetric metric) {
  if (d_pad == 0 || meta_a.norm == 0.0f || meta_b.norm == 0.0f ||
      meta_a.inv_l1_norm == 0.0f || meta_b.inv_l1_norm == 0.0f) {
    if (metric == DistanceMetric::kCosine) return 1.0f;
    if (metric == DistanceMetric::kIP) return 0.0f;
    return meta_a.norm * meta_a.norm + meta_b.norm * meta_b.norm;
  }
  uint64_t diff = 0;
  size_t i = 0;
#if defined(GEMINI_SIMD_NEON)
  uint16x8_t acc = vdupq_n_u16(0);
  for (; i + 1 < words; i += 2) {
    uint8x16_t va = vld1q_u8(reinterpret_cast<const uint8_t*>(code_a + i));
    uint8x16_t vb = vld1q_u8(reinterpret_cast<const uint8_t*>(code_b + i));
    acc = vpadalq_u8(acc, vcntq_u8(veorq_u8(va, vb)));
  }
  diff = vaddlvq_u16(acc);
#endif
  for (; i < words; ++i) {
    diff += static_cast<uint64_t>(__builtin_popcountll(code_a[i] ^ code_b[i]));
  }
  constexpr float kPi = 3.14159265358979323846f;
  float est_cos = std::cos(kPi * static_cast<float>(diff) / static_cast<float>(d_pad));
  if (metric == DistanceMetric::kCosine) return 1.0f - est_cos;
  float est_ip = meta_a.norm * meta_b.norm * est_cos;
  if (metric == DistanceMetric::kIP) return -est_ip;
  float l2 = meta_a.norm * meta_a.norm + meta_b.norm * meta_b.norm - 2.0f * est_ip;
  return (l2 > 0.0f) ? l2 : 0.0f;
}

float Fp16Distance(const float* query, const uint16_t* fp16_vec,
                   size_t dim, DistanceMetric metric) {
#if defined(GEMINI_SIMD_NEON) && defined(__aarch64__)
  size_t i = 0;
  if (metric == DistanceMetric::kL2) {
    float32x4_t acc = vdupq_n_f32(0.0f);
    for (; i + 4 <= dim; i += 4) {
      float32x4_t qa = vld1q_f32(query + i);
      float16x4_t hb = vreinterpret_f16_u16(vld1_u16(fp16_vec + i));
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
      float16x4_t hb = vreinterpret_f16_u16(vld1_u16(fp16_vec + i));
      float32x4_t qb = vcvt_f32_f16(hb);
      acc = vfmaq_f32(acc, qa, qb);
    }
    float dot = vaddvq_f32(acc);
    for (; i < dim; i++) {
      dot += query[i] * Float16ToFloat32(fp16_vec[i]);
    }
    return -dot;
  }
  // Cosine distance (NEON FP16->FP32 FMA)
  float32x4_t vdot = vdupq_n_f32(0.0f);
  float32x4_t vna = vdupq_n_f32(0.0f);
  float32x4_t vnb = vdupq_n_f32(0.0f);
  for (; i + 4 <= dim; i += 4) {
    float32x4_t qa = vld1q_f32(query + i);
    float16x4_t hb = vreinterpret_f16_u16(vld1_u16(fp16_vec + i));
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
    return -dot;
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
                                 size_t bq_oversample,
                                 size_t pq_m, size_t pq_nbits,
                                 size_t pq_train_size, bool pq_rotate)
    : dim_(dim),
      metric_(metric),
      quantization_(quantization),
      rerank_((quantization == VectorQuantization::kBq ||
               quantization == VectorQuantization::kRabitq ||
               quantization == VectorQuantization::kPq)
                  ? rerank
                  : VectorRerankType::kNone),
      bq_oversample_(bq_oversample > 0 ? bq_oversample : 4),
      bq_words_(BqWords(dim)),
      rabitq_words_(RabitqWords(dim)) {
  if (quantization_ == VectorQuantization::kPq && dim_ > 0) {
    gemini_search::PqParams p;
    p.dim = dim_;
    p.nbits = (pq_nbits == 4) ? 4 : 8;
    p.m = ResolvePqM(dim_, p.nbits, pq_m);
    p.train_size = ResolvePqTrainSize(p.nbits, pq_train_size);
    p.metric = metric_;
    p.rotate = pq_rotate;
    pq_storage_.Configure(p);
  }
}

bool FlatVectorIndex::SupportsRerank() const {
  return quantization_ == VectorQuantization::kBq ||
         quantization_ == VectorQuantization::kRabitq ||
         quantization_ == VectorQuantization::kPq;
}

bool FlatVectorIndex::ShouldRerankNow() const {
  if (rerank_ == VectorRerankType::kNone || !SupportsRerank()) return false;
  if (quantization_ == VectorQuantization::kPq) return pq_storage_.IsTrained();
  return true;
}

void FlatVectorIndex::StoreRerankSlot(size_t idx, bool is_new, const float* data) {
  if (rerank_ == VectorRerankType::kFp16) {
    if (is_new) fp16_data_.resize((idx + 1) * dim_);
    uint16_t* dst = fp16_data_.data() + idx * dim_;
    for (size_t d = 0; d < dim_; d++) dst[d] = Float32ToFloat16(data[d]);
  } else if (rerank_ == VectorRerankType::kSq8) {
    if (is_new) {
      sq8_data_.resize((idx + 1) * dim_);
      sq8_meta_.emplace_back();
    }
    QuantizeSq8(data, dim_, sq8_data_.data() + idx * dim_, sq8_meta_[idx]);
  }
}

void FlatVectorIndex::MoveRerankSlot(size_t dst, size_t src) {
  if (rerank_ == VectorRerankType::kFp16) {
    std::memcpy(fp16_data_.data() + dst * dim_, fp16_data_.data() + src * dim_,
                dim_ * sizeof(uint16_t));
  } else if (rerank_ == VectorRerankType::kSq8) {
    std::memcpy(sq8_data_.data() + dst * dim_, sq8_data_.data() + src * dim_, dim_);
    sq8_meta_[dst] = sq8_meta_[src];
  }
}

void FlatVectorIndex::PopRerankSlot(size_t new_size) {
  if (rerank_ == VectorRerankType::kFp16) {
    fp16_data_.resize(new_size * dim_);
  } else if (rerank_ == VectorRerankType::kSq8) {
    sq8_data_.resize(new_size * dim_);
    sq8_meta_.pop_back();
  }
}

void FlatVectorIndex::WriteSlotPayload(size_t idx, bool is_new, const float* data) {
  if (quantization_ == VectorQuantization::kSq8) {
    if (is_new) {
      sq8_data_.resize((idx + 1) * dim_);
      sq8_meta_.emplace_back();
    }
    QuantizeSq8(data, dim_, sq8_data_.data() + idx * dim_, sq8_meta_[idx]);
  } else if (quantization_ == VectorQuantization::kBq) {
    if (is_new) bq_data_.resize((idx + 1) * bq_words_);
    QuantizeBq(data, dim_, bq_data_.data() + idx * bq_words_);
    StoreRerankSlot(idx, is_new, data);
  } else if (quantization_ == VectorQuantization::kRabitq) {
    if (is_new) {
      rabitq_data_.resize((idx + 1) * rabitq_words_);
      rabitq_meta_.emplace_back();
    }
    QuantizeRabitq(data, dim_, rabitq_data_.data() + idx * rabitq_words_, rabitq_meta_[idx]);
    StoreRerankSlot(idx, is_new, data);
  } else if (quantization_ == VectorQuantization::kPq) {
    pq_storage_.WriteSlot(idx, data);
    StoreRerankSlot(idx, is_new, data);
  } else {
    if (is_new) {
      data_.insert(data_.end(), data, data + dim_);
    } else {
      std::memcpy(data_.data() + idx * dim_, data, dim_ * sizeof(float));
    }
  }
}

void FlatVectorIndex::MoveSlotPayload(size_t dst, size_t src) {
  if (quantization_ == VectorQuantization::kSq8) {
    std::memcpy(sq8_data_.data() + dst * dim_, sq8_data_.data() + src * dim_, dim_);
    sq8_meta_[dst] = sq8_meta_[src];
  } else if (quantization_ == VectorQuantization::kBq) {
    std::memcpy(bq_data_.data() + dst * bq_words_, bq_data_.data() + src * bq_words_,
                bq_words_ * sizeof(uint64_t));
    MoveRerankSlot(dst, src);
  } else if (quantization_ == VectorQuantization::kRabitq) {
    std::memcpy(rabitq_data_.data() + dst * rabitq_words_,
                rabitq_data_.data() + src * rabitq_words_,
                rabitq_words_ * sizeof(uint64_t));
    rabitq_meta_[dst] = rabitq_meta_[src];
    MoveRerankSlot(dst, src);
  } else if (quantization_ == VectorQuantization::kPq) {
    pq_storage_.CopySlot(dst, src);
    MoveRerankSlot(dst, src);
  } else {
    std::memcpy(data_.data() + dst * dim_, data_.data() + src * dim_, dim_ * sizeof(float));
  }
}

void FlatVectorIndex::PopSlotPayload(size_t new_size) {
  if (quantization_ == VectorQuantization::kSq8) {
    sq8_data_.resize(new_size * dim_);
    sq8_meta_.pop_back();
  } else if (quantization_ == VectorQuantization::kBq) {
    bq_data_.resize(new_size * bq_words_);
    PopRerankSlot(new_size);
  } else if (quantization_ == VectorQuantization::kRabitq) {
    rabitq_data_.resize(new_size * rabitq_words_);
    rabitq_meta_.pop_back();
    PopRerankSlot(new_size);
  } else if (quantization_ == VectorQuantization::kPq) {
    pq_storage_.ResizeSlots(new_size);
    PopRerankSlot(new_size);
  } else {
    data_.resize(new_size * dim_);
  }
}

std::vector<std::pair<std::string, size_t>> FlatVectorIndex::CollectLiveDocSlots() const {
  std::vector<std::pair<std::string, size_t>> out;
  out.reserve(ids_.size());
  for (size_t i = 0; i < ids_.size(); ++i) {
    out.emplace_back(ids_[i], i);
  }
  return out;
}

gemini_search::PqTrainSnapshot FlatVectorIndex::BeginAsyncPqTrain() {
  if (!IsPq()) return {};
  return pq_storage_.BeginAsyncTrain(CollectLiveDocSlots());
}

bool FlatVectorIndex::CommitAsyncPqTrain(const gemini_search::PqTrainOutcome& outcome) {
  if (!IsPq()) return false;
  return pq_storage_.CommitAsyncTrain(outcome, CollectLiveDocSlots());
}

bool FlatVectorIndex::TrainPqSync() {
  if (!IsPq()) return false;
  return pq_storage_.TrainSync(CollectLiveDocSlots());
}

std::string FlatVectorIndex::SerializePqCodebook() const {
  if (!IsPq() || !pq_storage_.IsTrained()) return {};
  std::string out;
  pq_storage_.SerializeCodebookIfTrained(out);
  return out;
}

bool FlatVectorIndex::InstallPqCodebook(const char* data, size_t len) {
  if (!IsPq()) return false;
  return pq_storage_.InstallCodebook(data, len);
}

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
  if (quantization_ == VectorQuantization::kRabitq) {
    RabitqQuery rq;
    PrepareRabitqQuery(query, dim_, rq);
    return RabitqDistance(rq, rabitq_data_.data() + idx * rabitq_words_,
                          rabitq_meta_[idx], metric_);
  }
  if (quantization_ == VectorQuantization::kPq) {
    return pq_storage_.DistanceToSlot(query, nullptr, idx);
  }
  return dist_fn(query, data_.data() + idx * dim_, dim_);
}

void FlatVectorIndex::Add(const std::string& doc_id, const float* data) {
  auto it = id_to_idx_.find(doc_id);
  if (it != id_to_idx_.end()) {
    WriteSlotPayload(it->second, /*is_new=*/false, data);
    return;
  }
  size_t idx = ids_.size();
  id_to_idx_[doc_id] = idx;
  ids_.push_back(doc_id);
  WriteSlotPayload(idx, /*is_new=*/true, data);
  if (pq_auto_train_sync_ && ReadyForPqTrain()) {
    TrainPqSync();
  }
}

bool FlatVectorIndex::Remove(const std::string& doc_id) {
  auto it = id_to_idx_.find(doc_id);
  if (it == id_to_idx_.end()) return false;
  size_t idx = it->second;
  size_t last = ids_.size() - 1;
  if (idx != last) {
    MoveSlotPayload(idx, last);
    ids_[idx] = std::move(ids_[last]);
    id_to_idx_[ids_[idx]] = idx;
  }
  ids_.pop_back();
  PopSlotPayload(ids_.size());
  id_to_idx_.erase(it);
  return true;
}

std::vector<KnnResult> FlatVectorIndex::KnnQueryPq(const float* query, size_t k,
                                                   size_t oversample) const {
  const size_t total = ids_.size();
  if (total == 0 || k == 0) return {};

  gemini_search::PqQueryLut lut;
  const gemini_search::PqQueryLut* lut_ptr = nullptr;
  if (pq_storage_.IsTrained()) {
    pq_storage_.Codebook().BuildQueryLut(query, lut);
    lut_ptr = &lut;
  }

  std::vector<std::pair<float, size_t>> scored;
  scored.reserve(total);
  size_t idx = 0;
  const bool use_pq4_fastscan = (lut_ptr && pq_storage_.Params().nbits == 4);
  if (use_pq4_fastscan) {
    float d16[16];
    for (; idx + 16 <= total; idx += 16) {
      if ((idx & 1023) == 0 && gemini_search::IsQueryTimedOut()) return {};
      pq_storage_.DistanceBatch16(query, lut_ptr, idx, d16);
      for (size_t v = 0; v < 16; ++v) scored.emplace_back(d16[v], idx + v);
    }
  }
  for (; idx < total; ++idx) {
    if ((idx & 1023) == 1023 && gemini_search::IsQueryTimedOut()) return {};
    float d = use_pq4_fastscan
                  ? pq_storage_.Codebook().AdcDistanceQuantizedSingle(
                        *lut_ptr, pq_storage_.CodeAt(idx), pq_storage_.CosInvNormAt(idx))
                  : pq_storage_.DistanceToSlot(query, lut_ptr, idx);
    scored.emplace_back(d, idx);
  }

  if (ShouldRerankNow()) {
    const size_t os = (oversample > 0) ? oversample : bq_oversample_;
    const size_t cand_k = std::min(total, std::max(k, k * os));
    std::partial_sort(scored.begin(), scored.begin() + static_cast<ptrdiff_t>(cand_k),
                      scored.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<KnnResult> reranked;
    reranked.reserve(cand_k);
    for (size_t i = 0; i < cand_k; ++i) {
      size_t slot = scored[i].second;
      reranked.push_back({ids_[slot], RerankDistanceAt(query, slot)});
    }
    const size_t n = std::min(k, reranked.size());
    std::partial_sort(reranked.begin(), reranked.begin() + static_cast<ptrdiff_t>(n),
                      reranked.end(),
                      [](const KnnResult& a, const KnnResult& b) { return a.score < b.score; });
    reranked.resize(n);
    return reranked;
  }

  const size_t n = std::min(k, scored.size());
  std::partial_sort(scored.begin(), scored.begin() + static_cast<ptrdiff_t>(n),
                    scored.end(),
                    [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<KnnResult> results;
  results.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    results.push_back({ids_[scored[i].second], scored[i].first});
  }
  return results;
}

std::vector<KnnResult> FlatVectorIndex::KnnQueryFilteredPq(
    const float* query, size_t k, const std::vector<std::string>& candidates) const {
  gemini_search::PqQueryLut lut;
  const gemini_search::PqQueryLut* lut_ptr = nullptr;
  const bool rerank_now = ShouldRerankNow();
  if (!rerank_now && pq_storage_.IsTrained()) {
    pq_storage_.Codebook().BuildQueryLut(query, lut);
    lut_ptr = &lut;
  }
  std::vector<KnnResult> results;
  results.reserve(candidates.size());
  for (const auto& doc_id : candidates) {
    auto it = id_to_idx_.find(doc_id);
    if (it == id_to_idx_.end()) continue;
    float d = rerank_now ? RerankDistanceAt(query, it->second)
                         : pq_storage_.DistanceToSlot(query, lut_ptr, it->second);
    results.push_back({doc_id, d});
  }
  const size_t n = std::min(k, results.size());
  std::partial_sort(results.begin(), results.begin() + static_cast<ptrdiff_t>(n),
                    results.end(),
                    [](const KnnResult& a, const KnnResult& b) { return a.score < b.score; });
  results.resize(n);
  return results;
}

std::vector<KnnResult> FlatVectorIndex::RangeQueryPq(const float* query, float radius) const {
  gemini_search::PqQueryLut lut;
  const gemini_search::PqQueryLut* lut_ptr = nullptr;
  if (pq_storage_.IsTrained()) {
    pq_storage_.Codebook().BuildQueryLut(query, lut);
    lut_ptr = &lut;
  }
  const size_t total = ids_.size();
  std::vector<KnnResult> results;
  for (size_t idx = 0; idx < total; ++idx) {
    float score = pq_storage_.DistanceToSlot(query, lut_ptr, idx);
    if (score <= radius) results.push_back({ids_[idx], score});
  }
  std::sort(results.begin(), results.end(),
            [](const KnnResult& a, const KnnResult& b) {
              if (a.score != b.score) return a.score < b.score;
              return a.doc_id < b.doc_id;
            });
  return results;
}

std::vector<KnnResult> FlatVectorIndex::KnnQuery(const float* query,
                                                  size_t k) const {
  return KnnQueryEf(query, k, 0, 0);
}

std::vector<KnnResult> FlatVectorIndex::KnnQueryCoarseRerank(
    const float* query, size_t k, size_t oversample) const {
  const size_t total = ids_.size();
  std::vector<std::pair<float, size_t>> coarse;
  coarse.reserve(total);
  if (quantization_ == VectorQuantization::kRabitq) {
    RabitqQuery rq;
    PrepareRabitqQuery(query, dim_, rq);
    for (size_t idx = 0; idx < total; idx++) {
      if ((idx & 1023) == 1023 && gemini_search::IsQueryTimedOut()) return {};
      coarse.emplace_back(
          RabitqDistance(rq, rabitq_data_.data() + idx * rabitq_words_,
                         rabitq_meta_[idx], metric_),
          idx);
    }
  } else {
    std::vector<uint64_t> qbq(bq_words_);
    QuantizeBq(query, dim_, qbq.data());
    for (size_t idx = 0; idx < total; idx++) {
      if ((idx & 1023) == 1023 && gemini_search::IsQueryTimedOut()) return {};
      coarse.emplace_back(
          BqHammingDistance(qbq.data(), bq_data_.data() + idx * bq_words_, dim_),
          idx);
    }
  }
  size_t os = (oversample > 0) ? oversample : bq_oversample_;
  size_t cand_k = std::min(total, std::max(k, k * os));
  std::partial_sort(coarse.begin(),
                    coarse.begin() + static_cast<ptrdiff_t>(cand_k),
                    coarse.end(),
                    [](const auto& a, const auto& b) { return a.first < b.first; });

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

std::vector<KnnResult> FlatVectorIndex::KnnQueryEf(const float* query, size_t k,
                                                    size_t /*ef_runtime*/,
                                                    size_t oversample) const {
  const size_t total = ids_.size();
  if (total == 0 || k == 0) return {};
  if (quantization_ == VectorQuantization::kPq) {
    return KnnQueryPq(query, k, oversample);
  }

  if ((quantization_ == VectorQuantization::kBq ||
       quantization_ == VectorQuantization::kRabitq) &&
      rerank_ != VectorRerankType::kNone) {
    return KnnQueryCoarseRerank(query, k, oversample);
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
  } else if (quantization_ == VectorQuantization::kRabitq) {
    RabitqQuery rq;
    PrepareRabitqQuery(query, dim_, rq);
    for (size_t idx = 0; idx < total; idx++) {
      if ((idx & 1023) == 1023 && gemini_search::IsQueryTimedOut()) return {};
      results.push_back(
          {ids_[idx],
           RabitqDistance(rq, rabitq_data_.data() + idx * rabitq_words_,
                          rabitq_meta_[idx], metric_)});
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
  if (quantization_ == VectorQuantization::kPq) {
    return KnnQueryFilteredPq(query, k, candidates);
  }
  DistFn dist_fn = GetDistanceFunction(metric_);
  std::vector<KnnResult> results;
  if ((quantization_ == VectorQuantization::kBq ||
       quantization_ == VectorQuantization::kRabitq) &&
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
  } else if (quantization_ == VectorQuantization::kRabitq) {
    RabitqQuery rq;
    PrepareRabitqQuery(query, dim_, rq);
    for (const auto& doc_id : candidates) {
      auto it = id_to_idx_.find(doc_id);
      if (it == id_to_idx_.end()) continue;
      results.push_back(
          {doc_id,
           RabitqDistance(rq, rabitq_data_.data() + it->second * rabitq_words_,
                          rabitq_meta_[it->second], metric_)});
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
  if (quantization_ == VectorQuantization::kPq) {
    return RangeQueryPq(query, radius);
  }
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
  } else if (quantization_ == VectorQuantization::kRabitq) {
    RabitqQuery rq;
    PrepareRabitqQuery(query, dim_, rq);
    for (size_t idx = 0; idx < total; idx++) {
      float score = RabitqDistance(rq, rabitq_data_.data() + idx * rabitq_words_,
                                   rabitq_meta_[idx], metric_);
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
size_t FlatVectorIndex::MemoryBytes() const {
  size_t bytes = data_.capacity() * sizeof(float) +
                 sq8_data_.capacity() * sizeof(uint8_t) +
                 sq8_meta_.capacity() * sizeof(Sq8Meta) +
                 fp16_data_.capacity() * sizeof(uint16_t) +
                 bq_data_.capacity() * sizeof(uint64_t) +
                 rabitq_data_.capacity() * sizeof(uint64_t) +
                 rabitq_meta_.capacity() * sizeof(RabitqMeta);
  if (quantization_ == VectorQuantization::kPq) {
    bytes += pq_storage_.MemoryBytes();
  }
  return bytes;
}
void FlatVectorIndex::Clear() {
  data_.clear();
  sq8_data_.clear();
  sq8_meta_.clear();
  fp16_data_.clear();
  bq_data_.clear();
  rabitq_data_.clear();
  rabitq_meta_.clear();
  if (quantization_ == VectorQuantization::kPq) pq_storage_.Clear();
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
                                      params.rerank, params.bq_oversample,
                                      params.pq_m, params.pq_nbits,
                                      params.pq_train_size, params.pq_rotate);
  } else {
    idx = std::make_unique<FlatVectorIndex>(params.dim, params.metric,
                                            params.quantization,
                                            params.rerank, params.bq_oversample,
                                            params.pq_m, params.pq_nbits,
                                            params.pq_train_size, params.pq_rotate);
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
