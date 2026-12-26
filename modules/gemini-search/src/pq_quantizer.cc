#include "pq_quantizer.h"
#include "vector_index.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define GEMINI_PQ_SIMD_NEON 1
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define GEMINI_PQ_SIMD_X86 1
#endif

namespace gemini_search {

namespace {

constexpr uint32_t kPqCodebookMagic = 0x42435150u;  // "PQCB"
constexpr uint32_t kPqCodebookVersion = 1u;

inline uint64_t SplitMix64(uint64_t& x) {
  uint64_t z = (x += 0x9e3779b97f4a7c15ULL);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31);
}

inline void FwhtNormalizedInPlace(float* data, size_t n) {
  if (n <= 1) return;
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
  const float inv_sqrt_n = 1.0f / std::sqrt(static_cast<float>(n));
  for (size_t i = 0; i < n; ++i) {
    data[i] *= inv_sqrt_n;
  }
}

template <typename T>
inline void AppendPod(std::string& out, const T& val) {
  out.append(reinterpret_cast<const char*>(&val), sizeof(T));
}

template <typename T>
inline bool ReadPod(const char* data, size_t len, size_t& pos, T& out) {
  if (pos > len || len - pos < sizeof(T)) return false;
  std::memcpy(&out, data + pos, sizeof(T));
  pos += sizeof(T);
  return true;
}

inline bool ReadBytes(const char* data, size_t len, size_t& pos, void* dst, size_t n) {
  if (pos > len || len - pos < n) return false;
  if (n > 0) std::memcpy(dst, data + pos, n);
  pos += n;
  return true;
}

inline uint64_t NextPqTrainEpoch() {
  static std::atomic<uint64_t> next{1};
  return next.fetch_add(1, std::memory_order_relaxed);
}

constexpr double kMinCosineNormSquared = 1e-24;

inline bool AllFinite(const float* v, size_t dim) {
  for (size_t i = 0; i < dim; ++i) {
    if (!std::isfinite(v[i])) return false;
  }
  return true;
}

inline uint16_t EncodeCosInvNorm(float recon_norm_sq) {
  if (!std::isfinite(recon_norm_sq) || recon_norm_sq <= 1e-12f) return 0;
  float inv = 1.0f / std::sqrt(recon_norm_sq);
  if (!std::isfinite(inv)) return 0;
  if (inv > 65504.0f) inv = 65504.0f;
  return Float32ToFloat16(inv);
}

inline uint8_t GetPqCode(const uint8_t* code, size_t m_idx, size_t nbits) {
  if (nbits == 8) return code[m_idx];
  const uint8_t packed = code[m_idx >> 1];
  return (m_idx & 1u) ? static_cast<uint8_t>(packed >> 4) : static_cast<uint8_t>(packed & 0x0Fu);
}

inline void SetPqCode(uint8_t* code, size_t m_idx, uint8_t val, size_t nbits) {
  if (nbits == 8) {
    code[m_idx] = val;
    return;
  }
  const size_t byte_idx = m_idx >> 1;
  if (m_idx & 1u) {
    code[byte_idx] = static_cast<uint8_t>((code[byte_idx] & 0x0Fu) | ((val & 0x0Fu) << 4));
  } else {
    code[byte_idx] = static_cast<uint8_t>((code[byte_idx] & 0xF0u) | (val & 0x0Fu));
  }
}

#if defined(GEMINI_PQ_SIMD_X86)
inline bool PqAvx2Available() {
  static const bool avx2_ok = []() {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
  }();
  return avx2_ok;
}

__attribute__((target("avx2,fma"))) inline float PqReduceSum8(__m256 vec) {
  __m128 sum128 = _mm_add_ps(_mm256_castps256_ps128(vec), _mm256_extractf128_ps(vec, 1));
  __m128 hi64 = _mm_movehl_ps(sum128, sum128);
  __m128 sum64 = _mm_add_ps(sum128, hi64);
  __m128 hi32 = _mm_shuffle_ps(sum64, sum64, 1);
  return _mm_cvtss_f32(_mm_add_ss(sum64, hi32));
}

__attribute__((target("avx2,fma"))) void SubL2FourAvx2(const float* q, const float* c0, const float* c1,
                                                       const float* c2, const float* c3, size_t d_s, float* out4) {
  __m256 a0 = _mm256_setzero_ps();
  __m256 a1 = _mm256_setzero_ps();
  __m256 a2 = _mm256_setzero_ps();
  __m256 a3 = _mm256_setzero_ps();
  size_t i = 0;
  for (; i + 7 < d_s; i += 8) {
    __m256 vq = _mm256_loadu_ps(q + i);
    __m256 d0 = _mm256_sub_ps(vq, _mm256_loadu_ps(c0 + i));
    __m256 d1 = _mm256_sub_ps(vq, _mm256_loadu_ps(c1 + i));
    __m256 d2 = _mm256_sub_ps(vq, _mm256_loadu_ps(c2 + i));
    __m256 d3 = _mm256_sub_ps(vq, _mm256_loadu_ps(c3 + i));
    a0 = _mm256_fmadd_ps(d0, d0, a0);
    a1 = _mm256_fmadd_ps(d1, d1, a1);
    a2 = _mm256_fmadd_ps(d2, d2, a2);
    a3 = _mm256_fmadd_ps(d3, d3, a3);
  }
  float s0 = PqReduceSum8(a0), s1 = PqReduceSum8(a1), s2 = PqReduceSum8(a2), s3 = PqReduceSum8(a3);
  for (; i < d_s; ++i) {
    float qv = q[i];
    float d0 = qv - c0[i], d1 = qv - c1[i], d2 = qv - c2[i], d3 = qv - c3[i];
    s0 += d0 * d0;
    s1 += d1 * d1;
    s2 += d2 * d2;
    s3 += d3 * d3;
  }
  out4[0] = s0;
  out4[1] = s1;
  out4[2] = s2;
  out4[3] = s3;
}

__attribute__((target("avx2,fma"))) void SubDotFourAvx2(const float* q, const float* c0, const float* c1,
                                                        const float* c2, const float* c3, size_t d_s, float* out4) {
  __m256 a0 = _mm256_setzero_ps();
  __m256 a1 = _mm256_setzero_ps();
  __m256 a2 = _mm256_setzero_ps();
  __m256 a3 = _mm256_setzero_ps();
  size_t i = 0;
  for (; i + 7 < d_s; i += 8) {
    __m256 vq = _mm256_loadu_ps(q + i);
    a0 = _mm256_fmadd_ps(vq, _mm256_loadu_ps(c0 + i), a0);
    a1 = _mm256_fmadd_ps(vq, _mm256_loadu_ps(c1 + i), a1);
    a2 = _mm256_fmadd_ps(vq, _mm256_loadu_ps(c2 + i), a2);
    a3 = _mm256_fmadd_ps(vq, _mm256_loadu_ps(c3 + i), a3);
  }
  float s0 = PqReduceSum8(a0), s1 = PqReduceSum8(a1), s2 = PqReduceSum8(a2), s3 = PqReduceSum8(a3);
  for (; i < d_s; ++i) {
    float qv = q[i];
    s0 += qv * c0[i];
    s1 += qv * c1[i];
    s2 += qv * c2[i];
    s3 += qv * c3[i];
  }
  out4[0] = s0;
  out4[1] = s1;
  out4[2] = s2;
  out4[3] = s3;
}

__attribute__((target("avx2,fma"))) void Transpose16x16BytesAvx2(__m128i r[16]) {
  __m128i t[16];
  for (int stage = 0; stage < 4; ++stage) {
    for (int i = 0; i < 8; ++i) {
      t[2 * i] = _mm_unpacklo_epi8(r[i], r[i + 8]);
      t[2 * i + 1] = _mm_unpackhi_epi8(r[i], r[i + 8]);
    }
    for (int i = 0; i < 16; ++i) r[i] = t[i];
  }
}

__attribute__((target("avx2,fma"))) void AdcPq4Batch16Avx2(const uint8_t* qlut, size_t m, size_t code_bytes,
                                                           const uint8_t* codes_base, uint32_t totals[16]) {
  std::memset(totals, 0, 16 * sizeof(uint32_t));
  const __m128i mask_0f = _mm_set1_epi8(0x0F);
  const __m128i zero128 = _mm_setzero_si128();
  __m128i tot0 = zero128, tot1 = zero128, tot2 = zero128, tot3 = zero128;

  size_t b_off = 0;
  for (; b_off + 16 <= code_bytes; b_off += 16) {
    __m128i block[16];
    for (size_t v = 0; v < 16; ++v) {
      block[v] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(codes_base + v * code_bytes + b_off));
    }
    Transpose16x16BytesAvx2(block);
    __m128i acc_lo = zero128;
    __m128i acc_hi = zero128;
    for (size_t c = 0; c < 16; ++c) {
      __m128i lo_idx = _mm_and_si128(block[c], mask_0f);
      __m128i hi_idx = _mm_and_si128(_mm_srli_epi16(block[c], 4), mask_0f);
      __m256i idx256 = _mm256_inserti128_si256(_mm256_castsi128_si256(lo_idx), hi_idx, 1);
      const size_t m0 = 2 * (b_off + c);
      __m256i lut256 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(qlut + m0 * 16));
      __m256i res256 = _mm256_shuffle_epi8(lut256, idx256);
      __m128i v0 = _mm256_castsi256_si128(res256);
      __m128i v1 = _mm256_extracti128_si256(res256, 1);
      acc_lo = _mm_add_epi16(acc_lo, _mm_unpacklo_epi8(v0, zero128));
      acc_hi = _mm_add_epi16(acc_hi, _mm_unpackhi_epi8(v0, zero128));
      acc_lo = _mm_add_epi16(acc_lo, _mm_unpacklo_epi8(v1, zero128));
      acc_hi = _mm_add_epi16(acc_hi, _mm_unpackhi_epi8(v1, zero128));
    }
    tot0 = _mm_add_epi32(tot0, _mm_unpacklo_epi16(acc_lo, zero128));
    tot1 = _mm_add_epi32(tot1, _mm_unpackhi_epi16(acc_lo, zero128));
    tot2 = _mm_add_epi32(tot2, _mm_unpacklo_epi16(acc_hi, zero128));
    tot3 = _mm_add_epi32(tot3, _mm_unpackhi_epi16(acc_hi, zero128));
  }
  _mm_storeu_si128(reinterpret_cast<__m128i*>(totals + 0), tot0);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(totals + 4), tot1);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(totals + 8), tot2);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(totals + 12), tot3);

  for (; b_off < code_bytes; ++b_off) {
    const size_t m0 = 2 * b_off;
    const uint8_t* l0 = qlut + m0 * 16;
    const uint8_t* l1 = (m0 + 1 < m) ? (qlut + (m0 + 1) * 16) : nullptr;
    for (size_t v = 0; v < 16; ++v) {
      uint8_t byte = codes_base[v * code_bytes + b_off];
      totals[v] += l0[byte & 0x0Fu];
      if (l1) totals[v] += l1[byte >> 4];
    }
  }
}
#endif

#if defined(GEMINI_PQ_SIMD_NEON)
inline void Transpose16x16BytesNeon(uint8x16_t r[16]) {
  uint8x16_t t[16];
  for (int stage = 0; stage < 4; ++stage) {
    for (int i = 0; i < 8; ++i) {
      t[2 * i] = vzip1q_u8(r[i], r[i + 8]);
      t[2 * i + 1] = vzip2q_u8(r[i], r[i + 8]);
    }
    for (int i = 0; i < 16; ++i) r[i] = t[i];
  }
}

void AdcPq4Batch16Neon(const uint8_t* qlut, size_t m, size_t code_bytes, const uint8_t* codes_base,
                       uint32_t totals[16]) {
  uint32x4_t tot0 = vdupq_n_u32(0);
  uint32x4_t tot1 = vdupq_n_u32(0);
  uint32x4_t tot2 = vdupq_n_u32(0);
  uint32x4_t tot3 = vdupq_n_u32(0);
  const uint8x16_t mask_0f = vdupq_n_u8(0x0F);

  size_t b_off = 0;
  for (; b_off + 16 <= code_bytes; b_off += 16) {
    uint8x16_t block[16];
    for (size_t v = 0; v < 16; ++v) {
      block[v] = vld1q_u8(codes_base + v * code_bytes + b_off);
    }
    Transpose16x16BytesNeon(block);
    uint16x8_t acc_lo = vdupq_n_u16(0);
    uint16x8_t acc_hi = vdupq_n_u16(0);
    for (size_t c = 0; c < 16; ++c) {
      uint8x16_t lo_idx = vandq_u8(block[c], mask_0f);
      uint8x16_t hi_idx = vshrq_n_u8(block[c], 4);
      const size_t m0 = 2 * (b_off + c);
      uint8x16_t v0 = vqtbl1q_u8(vld1q_u8(qlut + m0 * 16), lo_idx);
      uint8x16_t v1 = vqtbl1q_u8(vld1q_u8(qlut + (m0 + 1) * 16), hi_idx);
      acc_lo = vaddw_u8(acc_lo, vget_low_u8(v0));
      acc_hi = vaddw_high_u8(acc_hi, v0);
      acc_lo = vaddw_u8(acc_lo, vget_low_u8(v1));
      acc_hi = vaddw_high_u8(acc_hi, v1);
    }
    tot0 = vaddw_u16(tot0, vget_low_u16(acc_lo));
    tot1 = vaddw_high_u16(tot1, acc_lo);
    tot2 = vaddw_u16(tot2, vget_low_u16(acc_hi));
    tot3 = vaddw_high_u16(tot3, acc_hi);
  }
  vst1q_u32(totals + 0, tot0);
  vst1q_u32(totals + 4, tot1);
  vst1q_u32(totals + 8, tot2);
  vst1q_u32(totals + 12, tot3);

  for (; b_off < code_bytes; ++b_off) {
    const size_t m0 = 2 * b_off;
    const uint8_t* l0 = qlut + m0 * 16;
    const uint8_t* l1 = (m0 + 1 < m) ? (qlut + (m0 + 1) * 16) : nullptr;
    for (size_t v = 0; v < 16; ++v) {
      uint8_t byte = codes_base[v * code_bytes + b_off];
      totals[v] += l0[byte & 0x0Fu];
      if (l1) totals[v] += l1[byte >> 4];
    }
  }
}
#endif

void SubL2Four(const float* q, const float* c0, const float* c1, const float* c2, const float* c3, size_t d_s,
               float* out4) {
#if defined(GEMINI_PQ_SIMD_NEON)
  float32x4_t a0 = vdupq_n_f32(0.0f);
  float32x4_t a1 = vdupq_n_f32(0.0f);
  float32x4_t a2 = vdupq_n_f32(0.0f);
  float32x4_t a3 = vdupq_n_f32(0.0f);
  size_t i = 0;
  for (; i + 3 < d_s; i += 4) {
    float32x4_t vq = vld1q_f32(q + i);
    float32x4_t d0 = vsubq_f32(vq, vld1q_f32(c0 + i));
    float32x4_t d1 = vsubq_f32(vq, vld1q_f32(c1 + i));
    float32x4_t d2 = vsubq_f32(vq, vld1q_f32(c2 + i));
    float32x4_t d3 = vsubq_f32(vq, vld1q_f32(c3 + i));
    a0 = vfmaq_f32(a0, d0, d0);
    a1 = vfmaq_f32(a1, d1, d1);
    a2 = vfmaq_f32(a2, d2, d2);
    a3 = vfmaq_f32(a3, d3, d3);
  }
  float s0 = vaddvq_f32(a0), s1 = vaddvq_f32(a1), s2 = vaddvq_f32(a2), s3 = vaddvq_f32(a3);
  for (; i < d_s; ++i) {
    float qv = q[i];
    float d0 = qv - c0[i], d1 = qv - c1[i], d2 = qv - c2[i], d3 = qv - c3[i];
    s0 += d0 * d0;
    s1 += d1 * d1;
    s2 += d2 * d2;
    s3 += d3 * d3;
  }
  out4[0] = s0;
  out4[1] = s1;
  out4[2] = s2;
  out4[3] = s3;
#elif defined(GEMINI_PQ_SIMD_X86)
  if (d_s >= 8 && PqAvx2Available()) {
    SubL2FourAvx2(q, c0, c1, c2, c3, d_s, out4);
    return;
  }
  float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
  for (size_t i = 0; i < d_s; ++i) {
    float qv = q[i];
    float d0 = qv - c0[i], d1 = qv - c1[i], d2 = qv - c2[i], d3 = qv - c3[i];
    s0 += d0 * d0;
    s1 += d1 * d1;
    s2 += d2 * d2;
    s3 += d3 * d3;
  }
  out4[0] = s0;
  out4[1] = s1;
  out4[2] = s2;
  out4[3] = s3;
#else
  float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
  for (size_t i = 0; i < d_s; ++i) {
    float qv = q[i];
    float d0 = qv - c0[i], d1 = qv - c1[i], d2 = qv - c2[i], d3 = qv - c3[i];
    s0 += d0 * d0;
    s1 += d1 * d1;
    s2 += d2 * d2;
    s3 += d3 * d3;
  }
  out4[0] = s0;
  out4[1] = s1;
  out4[2] = s2;
  out4[3] = s3;
#endif
}

void SubDotFour(const float* q, const float* c0, const float* c1, const float* c2, const float* c3, size_t d_s,
                float* out4) {
#if defined(GEMINI_PQ_SIMD_NEON)
  float32x4_t a0 = vdupq_n_f32(0.0f);
  float32x4_t a1 = vdupq_n_f32(0.0f);
  float32x4_t a2 = vdupq_n_f32(0.0f);
  float32x4_t a3 = vdupq_n_f32(0.0f);
  size_t i = 0;
  for (; i + 3 < d_s; i += 4) {
    float32x4_t vq = vld1q_f32(q + i);
    a0 = vfmaq_f32(a0, vq, vld1q_f32(c0 + i));
    a1 = vfmaq_f32(a1, vq, vld1q_f32(c1 + i));
    a2 = vfmaq_f32(a2, vq, vld1q_f32(c2 + i));
    a3 = vfmaq_f32(a3, vq, vld1q_f32(c3 + i));
  }
  float s0 = vaddvq_f32(a0), s1 = vaddvq_f32(a1), s2 = vaddvq_f32(a2), s3 = vaddvq_f32(a3);
  for (; i < d_s; ++i) {
    float qv = q[i];
    s0 += qv * c0[i];
    s1 += qv * c1[i];
    s2 += qv * c2[i];
    s3 += qv * c3[i];
  }
  out4[0] = s0;
  out4[1] = s1;
  out4[2] = s2;
  out4[3] = s3;
#elif defined(GEMINI_PQ_SIMD_X86)
  if (d_s >= 8 && PqAvx2Available()) {
    SubDotFourAvx2(q, c0, c1, c2, c3, d_s, out4);
    return;
  }
  float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
  for (size_t i = 0; i < d_s; ++i) {
    float qv = q[i];
    s0 += qv * c0[i];
    s1 += qv * c1[i];
    s2 += qv * c2[i];
    s3 += qv * c3[i];
  }
  out4[0] = s0;
  out4[1] = s1;
  out4[2] = s2;
  out4[3] = s3;
#else
  float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
  for (size_t i = 0; i < d_s; ++i) {
    float qv = q[i];
    s0 += qv * c0[i];
    s1 += qv * c1[i];
    s2 += qv * c2[i];
    s3 += qv * c3[i];
  }
  out4[0] = s0;
  out4[1] = s1;
  out4[2] = s2;
  out4[3] = s3;
#endif
}

// Deterministic k-means++ centroid initialization for a single subspace.
void InitSubspaceCentroidsKMeansPP(const float* sub_samples, size_t n, size_t d_s, size_t k_cnt, uint64_t& rng,
                                   float* centroids) {
  std::vector<float> min_dist_sq(n, std::numeric_limits<float>::max());
  const size_t first = static_cast<size_t>(SplitMix64(rng) % n);
  std::memcpy(centroids, sub_samples + first * d_s, d_s * sizeof(float));

  for (size_t c = 1; c < k_cnt; ++c) {
    const float* prev_c = centroids + (c - 1) * d_s;
    double total = 0.0;
    for (size_t i = 0; i < n; ++i) {
      float d2 = L2Distance(sub_samples + i * d_s, prev_c, d_s);
      if (d2 < min_dist_sq[i]) min_dist_sq[i] = d2;
      total += static_cast<double>(min_dist_sq[i]);
    }
    size_t chosen = c % n;
    if (total > 1e-18) {
      double u = static_cast<double>(SplitMix64(rng) >> 11) * (1.0 / 9007199254740992.0);
      double target = u * total;
      double acc = 0.0;
      chosen = n - 1;
      for (size_t i = 0; i < n; ++i) {
        acc += static_cast<double>(min_dist_sq[i]);
        if (acc >= target) {
          chosen = i;
          break;
        }
      }
    }
    std::memcpy(centroids + c * d_s, sub_samples + chosen * d_s, d_s * sizeof(float));
  }
}

size_t FindNearestCentroid(const float* sub_vec, const float* centroids, size_t k_cnt, size_t d_s) {
  size_t best_k = 0;
  float best_d = std::numeric_limits<float>::max();
  size_t k = 0;
  for (; k + 3 < k_cnt; k += 4) {
    float d4[4];
    SubL2Four(sub_vec, centroids + k * d_s, centroids + (k + 1) * d_s, centroids + (k + 2) * d_s,
              centroids + (k + 3) * d_s, d_s, d4);
    for (size_t j = 0; j < 4; ++j) {
      if (d4[j] < best_d) {
        best_d = d4[j];
        best_k = k + j;
      }
    }
  }
  for (; k < k_cnt; ++k) {
    float d = L2Distance(sub_vec, centroids + k * d_s, d_s);
    if (d < best_d) {
      best_d = d;
      best_k = k;
    }
  }
  return best_k;
}

void HandleEmptyCluster(size_t empty_k, size_t k_cnt, size_t d_s, const std::vector<size_t>& counts, float* centroids,
                        uint64_t& rng) {
  size_t donor = 0;
  size_t max_cnt = 0;
  for (size_t j = 0; j < k_cnt; ++j) {
    if (counts[j] > max_cnt) {
      max_cnt = counts[j];
      donor = j;
    }
  }
  float* dst = centroids + empty_k * d_s;
  const float* src = centroids + donor * d_s;
  std::memcpy(dst, src, d_s * sizeof(float));
  const size_t dim_pick = static_cast<size_t>(SplitMix64(rng) % d_s);
  const float eps = 1e-4f * (1.0f + std::fabs(src[dim_pick]));
  dst[dim_pick] += eps;
  centroids[donor * d_s + dim_pick] -= eps;
}

void TrainSingleSubspace(const float* sub_samples, size_t n, size_t d_s, size_t k_cnt, size_t max_iters, uint64_t rng,
                         float* centroids, float* centroid_norm_sq) {
  InitSubspaceCentroidsKMeansPP(sub_samples, n, d_s, k_cnt, rng, centroids);

  std::vector<uint16_t> assign(n, 0);
  std::vector<double> sums(k_cnt * d_s, 0.0);
  std::vector<size_t> counts(k_cnt, 0);

  for (size_t iter = 0; iter < max_iters; ++iter) {
    std::fill(sums.begin(), sums.end(), 0.0);
    std::fill(counts.begin(), counts.end(), 0);
    size_t changed = 0;

    for (size_t i = 0; i < n; ++i) {
      const float* sv = sub_samples + i * d_s;
      const size_t best = FindNearestCentroid(sv, centroids, k_cnt, d_s);
      if (iter == 0 || assign[i] != best) {
        assign[i] = static_cast<uint16_t>(best);
        ++changed;
      }
      counts[best]++;
      double* acc = sums.data() + best * d_s;
      for (size_t d = 0; d < d_s; ++d) acc[d] += static_cast<double>(sv[d]);
    }

    for (size_t k = 0; k < k_cnt; ++k) {
      if (counts[k] == 0) {
        HandleEmptyCluster(k, k_cnt, d_s, counts, centroids, rng);
        continue;
      }
      const double inv = 1.0 / static_cast<double>(counts[k]);
      float* dst = centroids + k * d_s;
      const double* acc = sums.data() + k * d_s;
      for (size_t d = 0; d < d_s; ++d) dst[d] = static_cast<float>(acc[d] * inv);
    }

    if (iter > 0 && changed == 0) break;
  }

  for (size_t k = 0; k < k_cnt; ++k) {
    float* cptr = centroids + k * d_s;
    for (size_t d = 0; d < d_s; ++d) {
      if (!std::isfinite(cptr[d])) cptr[d] = 0.0f;
    }
    float nsq = VectorNormSq(cptr, d_s);
    centroid_norm_sq[k] = std::isfinite(nsq) ? nsq : 0.0f;
  }
}

}  // namespace

// ============================================================================
// PqRotator (3-round permuted dyadic-block FWHT, zero padding)
// ============================================================================

PqRotator::PqRotator(size_t dim, uint64_t seed) {
  Init(dim, seed);
}

void PqRotator::Init(size_t dim, uint64_t seed) {
  dim_ = dim;
  perms_.clear();
  signs_.clear();
  blocks_.clear();
  if (dim == 0) return;

  // Binary decomposition of dim into power-of-2 blocks (largest first)
  size_t rem = dim;
  while (rem > 0) {
    size_t b = 1;
    while ((b << 1) <= rem) b <<= 1;
    blocks_.push_back(b);
    rem -= b;
  }

  const size_t sign_words = (dim + 63) / 64;
  perms_.resize(kRounds * dim);
  signs_.resize(kRounds * sign_words);

  for (size_t r = 0; r < kRounds; ++r) {
    uint64_t state = seed ^ ((r + 1ULL) * 0x9e3779b97f4a7c15ULL) ^ (static_cast<uint64_t>(dim) * 0xbf58476d1ce4e5b9ULL);
    uint32_t* p = perms_.data() + r * dim;
    for (size_t i = 0; i < dim; ++i) p[i] = static_cast<uint32_t>(i);
    for (size_t i = dim; i > 1; --i) {
      size_t j = static_cast<size_t>(SplitMix64(state) % i);
      std::swap(p[i - 1], p[j]);
    }
    uint64_t* s = signs_.data() + r * sign_words;
    for (size_t w = 0; w < sign_words; ++w) {
      s[w] = SplitMix64(state);
    }
  }
}

void PqRotator::Transform(const float* src, float* dst) const {
  if (dim_ == 0) return;
  if (dim_ == 1) {
    dst[0] = src[0];
    return;
  }
  const size_t sign_words = (dim_ + 63) / 64;
  float stack_buf[4096];
  std::vector<float> heap_buf;
  float* tmp = stack_buf;
  if (dim_ > 4096) {
    heap_buf.resize(dim_);
    tmp = heap_buf.data();
  }

  const float* cur_in = src;
  for (size_t r = 0; r < kRounds; ++r) {
    const uint32_t* p = perms_.data() + r * dim_;
    const uint64_t* s = signs_.data() + r * sign_words;
    float* cur_out = ((r & 1u) == 0) ? tmp : dst;
    for (size_t i = 0; i < dim_; ++i) {
      float v = cur_in[p[i]];
      if ((s[i >> 6] >> (i & 63)) & 1ULL) v = -v;
      cur_out[i] = v;
    }
    size_t offset = 0;
    for (size_t b : blocks_) {
      FwhtNormalizedInPlace(cur_out + offset, b);
      offset += b;
    }
    cur_in = cur_out;
  }
  if (cur_in != dst) {
    std::memcpy(dst, cur_in, dim_ * sizeof(float));
  }
}

size_t PqRotator::MemoryBytes() const {
  return perms_.capacity() * sizeof(uint32_t) + signs_.capacity() * sizeof(uint64_t) +
         blocks_.capacity() * sizeof(size_t);
}

// ============================================================================
// PqCodebook
// ============================================================================

PqCodebook::PqCodebook(const PqParams& params) {
  Configure(params);
}

void PqCodebook::Configure(const PqParams& params) {
  params_ = params;
  trained_ = false;
  centroids_.clear();
  centroid_norm_sq_.clear();
  if (params_.rotate && params_.dim > 0) {
    rotator_.Init(params_.dim);
  }
}

void PqCodebook::Reset() {
  trained_ = false;
  RmVector<float>().swap(centroids_);
  RmVector<float>().swap(centroid_norm_sq_);
}

void PqCodebook::PreprocessVector(const float* src, float* dst, bool& out_is_zero) const {
  const size_t dim = params_.dim;
  out_is_zero = false;
  if (params_.metric == DistanceMetric::kCosine) {
    double nsq = 0.0;
    for (size_t i = 0; i < dim; ++i) {
      float v = std::isfinite(src[i]) ? src[i] : 0.0f;
      dst[i] = v;
      nsq += static_cast<double>(v) * static_cast<double>(v);
    }
    if (!std::isfinite(nsq) || nsq <= kMinCosineNormSquared) {
      out_is_zero = true;
      std::memset(dst, 0, dim * sizeof(float));
      return;
    }
    const float inv_norm = static_cast<float>(1.0 / std::sqrt(nsq));
    for (size_t i = 0; i < dim; ++i) dst[i] *= inv_norm;
    if (params_.rotate) {
      rotator_.Transform(dst, dst);
    }
    return;
  }
  for (size_t i = 0; i < dim; ++i) {
    dst[i] = std::isfinite(src[i]) ? src[i] : 0.0f;
  }
  if (params_.rotate) {
    rotator_.Transform(dst, dst);
  }
}

bool PqCodebook::TrainDeterministic(const float* samples, size_t n, size_t max_iters) {
  if (!params_.Valid() || !samples || n == 0) return false;
  const size_t dim = params_.dim;
  const size_t m_cnt = params_.m;
  const size_t d_s = params_.SubDim();
  const size_t k_cnt = params_.NumCentroids();
  if (n < k_cnt) return false;
  if (params_.rotate && rotator_.Dim() != dim) rotator_.Init(dim);

  // Preprocess all finite training samples (normalize for Cosine, rotate if enabled).
  // Skip non-finite samples and Cosine zero-norm vectors so centroids stay finite.
  std::vector<float> proc;
  proc.reserve(n * dim);
  std::vector<float> tmp(dim);
  size_t valid_n = 0;
  for (size_t i = 0; i < n; ++i) {
    const float* sample = samples + i * dim;
    if (!AllFinite(sample, dim)) continue;
    bool is_zero = false;
    PreprocessVector(sample, tmp.data(), is_zero);
    if (params_.metric == DistanceMetric::kCosine && is_zero) continue;
    if (!AllFinite(tmp.data(), dim)) continue;
    proc.insert(proc.end(), tmp.begin(), tmp.end());
    ++valid_n;
  }

  if (valid_n < k_cnt) return false;
  centroids_.assign(m_cnt * k_cnt * d_s, 0.0f);
  centroid_norm_sq_.assign(m_cnt * k_cnt, 0.0f);

  std::vector<float> sub_buf(valid_n * d_s);
  const uint64_t base_seed = 0x50514B4D45414E53ULL ^ (static_cast<uint64_t>(dim) << 32) ^
                             (static_cast<uint64_t>(m_cnt) << 16) ^ (static_cast<uint64_t>(params_.nbits) << 4) ^
                             (params_.rotate ? 1ULL : 0ULL);

  for (size_t m = 0; m < m_cnt; ++m) {
    for (size_t i = 0; i < valid_n; ++i) {
      std::memcpy(sub_buf.data() + i * d_s, proc.data() + i * dim + m * d_s, d_s * sizeof(float));
    }
    uint64_t sub_seed = base_seed ^ ((m + 1ULL) * 0x9e3779b97f4a7c15ULL);
    TrainSingleSubspace(sub_buf.data(), valid_n, d_s, k_cnt, max_iters, sub_seed, centroids_.data() + m * k_cnt * d_s,
                        centroid_norm_sq_.data() + m * k_cnt);
  }

  trained_ = true;
  return true;
}

void PqCodebook::Encode(const float* vec, uint8_t* out_code, uint16_t* out_cos_inv_norm) const {
  const size_t dim = params_.dim;
  const size_t m_cnt = params_.m;
  const size_t d_s = params_.SubDim();
  const size_t k_cnt = params_.NumCentroids();
  std::memset(out_code, 0, params_.CodeBytes());

  float stack_proc[4096];
  std::vector<float> heap_proc;
  float* proc = stack_proc;
  if (dim > 4096) {
    heap_proc.resize(dim);
    proc = heap_proc.data();
  }
  bool is_zero = false;
  PreprocessVector(vec, proc, is_zero);
  if (is_zero && params_.metric == DistanceMetric::kCosine) {
    if (out_cos_inv_norm) *out_cos_inv_norm = 0;
    return;
  }

  float recon_norm_sq = 0.0f;
  for (size_t m = 0; m < m_cnt; ++m) {
    const float* sub = proc + m * d_s;
    const float* cbase = centroids_.data() + m * k_cnt * d_s;
    const size_t best_k = FindNearestCentroid(sub, cbase, k_cnt, d_s);
    SetPqCode(out_code, m, static_cast<uint8_t>(best_k), params_.nbits);
    if (params_.metric == DistanceMetric::kCosine) {
      recon_norm_sq += centroid_norm_sq_[m * k_cnt + best_k];
    }
  }

  if (out_cos_inv_norm) {
    *out_cos_inv_norm = (params_.metric == DistanceMetric::kCosine) ? EncodeCosInvNorm(recon_norm_sq) : 0;
  }
}

void PqCodebook::BuildPq4QuantizedLut(PqQueryLut& out) const {
  const size_t m_cnt = params_.m;
  const size_t padded_m = (m_cnt + 1u) & ~size_t{1};
  out.qlut.assign(padded_m * 16, 0);

  std::vector<float> row_mins(m_cnt, 0.0f);
  float max_span = 0.0f;
  float total_bias = 0.0f;
  double magnitude = 0.0;
  out.qlut_error = std::numeric_limits<float>::infinity();
  for (size_t m = 0; m < m_cnt; ++m) {
    const float* row = out.lut.data() + m * 16;
    if (!std::isfinite(row[0])) {
      out.qlut.clear();
      out.qlut_scale = 0.0f;
      out.qlut_bias = 0.0f;
      return;
    }
    float mn = row[0], mx = row[0];
    for (size_t k = 1; k < 16; ++k) {
      if (!std::isfinite(row[k])) {
        out.qlut.clear();
        out.qlut_scale = 0.0f;
        out.qlut_bias = 0.0f;
        return;
      }
      if (row[k] < mn) mn = row[k];
      if (row[k] > mx) mx = row[k];
    }
    magnitude += std::max(std::abs(mn), std::abs(mx));
    row_mins[m] = mn;
    total_bias += mn;
    const float span = mx - mn;
    if (!std::isfinite(span) || !std::isfinite(total_bias)) {
      out.qlut.clear();
      out.qlut_scale = 0.0f;
      out.qlut_bias = 0.0f;
      return;
    }
    if (span > max_span) max_span = span;
  }

  out.qlut_bias = total_bias;
  if (max_span <= 1e-12f) {
    out.qlut_scale = 0.0f;
    return;
  }
  out.qlut_scale = max_span / 255.0f;
  // Each rounded byte loses at most half a step. Include a conservative
  // margin for the rounded scale and the two differently ordered float sums.
  // If this overflows, the scan simply evaluates all candidates using ADC.
  const double rounding = 4.0 * std::numeric_limits<float>::epsilon() * (m_cnt + 4) * magnitude;
  if (magnitude < std::numeric_limits<float>::max() / 4) {
    out.qlut_error = static_cast<float>(0.501 * m_cnt * out.qlut_scale + rounding);
  }
  const float inv_scale = 255.0f / max_span;
  for (size_t m = 0; m < m_cnt; ++m) {
    const float* row = out.lut.data() + m * 16;
    const float mn = row_mins[m];
    uint8_t* qrow = out.qlut.data() + m * 16;
    for (size_t k = 0; k < 16; ++k) {
      int q = static_cast<int>(std::lround((row[k] - mn) * inv_scale));
      if (q < 0) q = 0;
      if (q > 255) q = 255;
      qrow[k] = static_cast<uint8_t>(q);
    }
  }
}

namespace {

size_t FillSubspaceLutRow(const float* qsub, const float* cbase, const float* cnorm, size_t k_cnt, size_t d_s,
                          DistanceMetric metric, bool need_best, float* row) {
  size_t best_k = 0;
  float best_err = std::numeric_limits<float>::max();
  size_t k = 0;
  if (metric == DistanceMetric::kL2) {
    for (; k + 3 < k_cnt; k += 4) {
      SubL2Four(qsub, cbase + k * d_s, cbase + (k + 1) * d_s, cbase + (k + 2) * d_s, cbase + (k + 3) * d_s, d_s,
                row + k);
    }
    for (; k < k_cnt; ++k) row[k] = L2Distance(qsub, cbase + k * d_s, d_s);
    if (need_best) {
      for (size_t i = 0; i < k_cnt; ++i) {
        if (row[i] < best_err) {
          best_err = row[i];
          best_k = i;
        }
      }
    }
    return best_k;
  }
  for (; k + 3 < k_cnt; k += 4) {
    SubDotFour(qsub, cbase + k * d_s, cbase + (k + 1) * d_s, cbase + (k + 2) * d_s, cbase + (k + 3) * d_s, d_s,
               row + k);
  }
  for (; k < k_cnt; ++k) row[k] = DotProduct(qsub, cbase + k * d_s, d_s);
  if (need_best) {
    bool found = false;
    for (size_t i = 0; i < k_cnt; ++i) {
      float err = cnorm[i] - 2.0f * row[i];
      if (std::isfinite(err) && (!found || err < best_err)) {
        best_err = err;
        best_k = i;
        found = true;
      }
    }
    if (!found) best_k = FindNearestCentroid(qsub, cbase, k_cnt, d_s);
  }
  if (metric == DistanceMetric::kIP) {
    for (size_t i = 0; i < k_cnt; ++i) row[i] = -row[i];
  }
  return best_k;
}

bool ReadCodebookHeader(const char* data, size_t len, size_t& pos, const PqParams& expected, uint8_t& out_trained) {
  uint32_t magic = 0, ver = 0, dim = 0, m_cnt = 0;
  uint8_t nbits = 0, metric = 0, rot = 0;
  if (!ReadPod(data, len, pos, magic) || magic != kPqCodebookMagic) return false;
  if (!ReadPod(data, len, pos, ver) || ver != kPqCodebookVersion) return false;
  if (!ReadPod(data, len, pos, dim) || dim != expected.dim) return false;
  if (!ReadPod(data, len, pos, m_cnt) || m_cnt != expected.m) return false;
  if (!ReadPod(data, len, pos, nbits) || nbits != expected.nbits) return false;
  if (!ReadPod(data, len, pos, metric) || metric != static_cast<uint8_t>(expected.metric)) {
    return false;
  }
  if (!ReadPod(data, len, pos, rot) || (rot != 0 && rot != 1) || (rot != 0) != expected.rotate) {
    return false;
  }
  return ReadPod(data, len, pos, out_trained) && (out_trained == 0 || out_trained == 1);
}

}  // namespace

void PqCodebook::BuildQueryLut(const float* query, PqQueryLut& out, uint8_t* optional_encode_out,
                               uint16_t* optional_cos_inv_norm_out) const {
  const size_t dim = params_.dim;
  const size_t m_cnt = params_.m;
  const size_t d_s = params_.SubDim();
  const size_t k_cnt = params_.NumCentroids();

  out.m = m_cnt;
  out.k = k_cnt;
  out.nbits = params_.nbits;
  out.metric = params_.metric;
  out.lut.resize(m_cnt * k_cnt);
  if (optional_encode_out) std::memset(optional_encode_out, 0, params_.CodeBytes());

  float stack_proc[4096];
  std::vector<float> heap_proc;
  float* proc = stack_proc;
  if (dim > 4096) {
    heap_proc.resize(dim);
    proc = heap_proc.data();
  }
  bool is_zero = false;
  PreprocessVector(query, proc, is_zero);
  out.query_is_zero = is_zero;
  if (is_zero && params_.metric == DistanceMetric::kCosine) {
    std::fill(out.lut.begin(), out.lut.end(), 0.0f);
    if (params_.nbits == 4) BuildPq4QuantizedLut(out);
    if (optional_cos_inv_norm_out) *optional_cos_inv_norm_out = 0;
    return;
  }

  float recon_norm_sq = 0.0f;
  for (size_t m = 0; m < m_cnt; ++m) {
    const float* cnorm = centroid_norm_sq_.data() + m * k_cnt;
    size_t best_k = FillSubspaceLutRow(proc + m * d_s, centroids_.data() + m * k_cnt * d_s, cnorm, k_cnt, d_s,
                                       params_.metric, optional_encode_out != nullptr, out.lut.data() + m * k_cnt);
    if (optional_encode_out) {
      SetPqCode(optional_encode_out, m, static_cast<uint8_t>(best_k), params_.nbits);
      if (params_.metric == DistanceMetric::kCosine) recon_norm_sq += cnorm[best_k];
    }
  }

  if (optional_cos_inv_norm_out) {
    *optional_cos_inv_norm_out = (params_.metric == DistanceMetric::kCosine) ? EncodeCosInvNorm(recon_norm_sq) : 0;
  }

  if (params_.nbits == 4) BuildPq4QuantizedLut(out);
}

float PqCodebook::AdcDistance(const PqQueryLut& lut, const uint8_t* code, uint16_t cos_inv_norm) const {
  if (lut.metric == DistanceMetric::kCosine && (lut.query_is_zero || cos_inv_norm == 0)) {
    return 1.0f;
  }

  const size_t m_cnt = lut.m;
  const float* lptr = lut.lut.data();
  float sum = 0.0f;

  if (lut.nbits == 8) {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    size_t m = 0;
    for (; m + 3 < m_cnt; m += 4) {
      s0 += lptr[(m + 0) * 256 + code[m + 0]];
      s1 += lptr[(m + 1) * 256 + code[m + 1]];
      s2 += lptr[(m + 2) * 256 + code[m + 2]];
      s3 += lptr[(m + 3) * 256 + code[m + 3]];
    }
    sum = (s0 + s1) + (s2 + s3);
    for (; m < m_cnt; ++m) sum += lptr[m * 256 + code[m]];
  } else {
    const size_t pairs = m_cnt >> 1;
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    size_t p = 0;
    for (; p + 1 < pairs; p += 2) {
      uint8_t b0 = code[p];
      uint8_t b1 = code[p + 1];
      const size_t m0 = p * 2;
      s0 += lptr[(m0 + 0) * 16 + (b0 & 0x0Fu)];
      s1 += lptr[(m0 + 1) * 16 + (b0 >> 4)];
      s2 += lptr[(m0 + 2) * 16 + (b1 & 0x0Fu)];
      s3 += lptr[(m0 + 3) * 16 + (b1 >> 4)];
    }
    sum = (s0 + s1) + (s2 + s3);
    for (; p < pairs; ++p) {
      uint8_t b0 = code[p];
      sum += lptr[(p * 2 + 0) * 16 + (b0 & 0x0Fu)];
      sum += lptr[(p * 2 + 1) * 16 + (b0 >> 4)];
    }
    if (m_cnt & 1u) {
      sum += lptr[(m_cnt - 1) * 16 + (code[pairs] & 0x0Fu)];
    }
  }

  if (lut.metric == DistanceMetric::kCosine) {
    return 1.0f - sum * Float16ToFloat32(cos_inv_norm);
  }
  return sum;
}

void PqCodebook::AdcDistanceBatch16(const PqQueryLut& lut, const uint8_t* codes_base, const uint16_t* cos_inv_norms,
                                    float* out_dists) const {
  const size_t code_bytes = params_.CodeBytes();
  if (lut.nbits == 4 && !lut.qlut.empty()) {
    uint32_t totals[16];
#if defined(GEMINI_PQ_SIMD_NEON)
    AdcPq4Batch16Neon(lut.qlut.data(), lut.m, code_bytes, codes_base, totals);
#elif defined(GEMINI_PQ_SIMD_X86)
    if (code_bytes >= 16 && PqAvx2Available()) {
      AdcPq4Batch16Avx2(lut.qlut.data(), lut.m, code_bytes, codes_base, totals);
    } else {
      for (size_t v = 0; v < 16; ++v) {
        out_dists[v] =
            AdcDistanceQuantizedSingle(lut, codes_base + v * code_bytes, cos_inv_norms ? cos_inv_norms[v] : 0);
      }
      return;
    }
#else
    for (size_t v = 0; v < 16; ++v) {
      out_dists[v] = AdcDistanceQuantizedSingle(lut, codes_base + v * code_bytes, cos_inv_norms ? cos_inv_norms[v] : 0);
    }
    return;
#endif
    for (size_t v = 0; v < 16; ++v) {
      if (lut.metric == DistanceMetric::kCosine) {
        uint16_t inv = cos_inv_norms ? cos_inv_norms[v] : 0;
        if (lut.query_is_zero || inv == 0) {
          out_dists[v] = 1.0f;
        } else {
          float raw = lut.qlut_bias + lut.qlut_scale * static_cast<float>(totals[v]);
          out_dists[v] = 1.0f - raw * Float16ToFloat32(inv);
        }
      } else {
        out_dists[v] = lut.qlut_bias + lut.qlut_scale * static_cast<float>(totals[v]);
      }
    }
    return;
  }

  for (size_t v = 0; v < 16; ++v) {
    out_dists[v] = AdcDistance(lut, codes_base + v * code_bytes, cos_inv_norms ? cos_inv_norms[v] : 0);
  }
}

float PqCodebook::AdcDistanceQuantizedSingle(const PqQueryLut& lut, const uint8_t* code, uint16_t cos_inv_norm) const {
  if (lut.nbits != 4 || lut.qlut.empty()) {
    return AdcDistance(lut, code, cos_inv_norm);
  }
  if (lut.metric == DistanceMetric::kCosine && (lut.query_is_zero || cos_inv_norm == 0)) {
    return 1.0f;
  }
  const uint8_t* qlut = lut.qlut.data();
  const size_t code_bytes = params_.CodeBytes();
  uint32_t total = 0;
  for (size_t b = 0; b < code_bytes; ++b) {
    const size_t m0 = 2 * b;
    const uint8_t byte = code[b];
    total += qlut[m0 * 16 + (byte & 0x0Fu)];
    if (m0 + 1 < lut.m) total += qlut[(m0 + 1) * 16 + (byte >> 4)];
  }
  const float raw = lut.qlut_bias + lut.qlut_scale * static_cast<float>(total);
  if (lut.metric == DistanceMetric::kCosine) {
    return 1.0f - raw * Float16ToFloat32(cos_inv_norm);
  }
  return raw;
}

float PqCodebook::SymmetricDistance(const uint8_t* code_a, uint16_t inv_a, const uint8_t* code_b,
                                    uint16_t inv_b) const {
  if (params_.metric == DistanceMetric::kCosine && (inv_a == 0 || inv_b == 0)) {
    return 1.0f;
  }
  const size_t m_cnt = params_.m;
  const size_t d_s = params_.SubDim();
  const size_t k_cnt = params_.NumCentroids();
  float acc = 0.0f;
  for (size_t m = 0; m < m_cnt; ++m) {
    const uint8_t ca = GetPqCode(code_a, m, params_.nbits);
    const uint8_t cb = GetPqCode(code_b, m, params_.nbits);
    const float* va = centroids_.data() + (m * k_cnt + ca) * d_s;
    const float* vb = centroids_.data() + (m * k_cnt + cb) * d_s;
    if (params_.metric == DistanceMetric::kL2) {
      acc += L2Distance(va, vb, d_s);
    } else {
      acc += DotProduct(va, vb, d_s);
    }
  }
  if (params_.metric == DistanceMetric::kL2) return acc;
  if (params_.metric == DistanceMetric::kIP) return -acc;
  return 1.0f - acc * Float16ToFloat32(inv_a) * Float16ToFloat32(inv_b);
}

size_t PqCodebook::MemoryBytes() const {
  return centroids_.capacity() * sizeof(float) + centroid_norm_sq_.capacity() * sizeof(float) + rotator_.MemoryBytes();
}

void PqCodebook::Serialize(std::string& out) const {
  AppendPod<uint32_t>(out, kPqCodebookMagic);
  AppendPod<uint32_t>(out, kPqCodebookVersion);
  AppendPod<uint32_t>(out, static_cast<uint32_t>(params_.dim));
  AppendPod<uint32_t>(out, static_cast<uint32_t>(params_.m));
  AppendPod<uint8_t>(out, static_cast<uint8_t>(params_.nbits));
  AppendPod<uint8_t>(out, static_cast<uint8_t>(params_.metric));
  AppendPod<uint8_t>(out, static_cast<uint8_t>(params_.rotate ? 1 : 0));
  AppendPod<uint8_t>(out, static_cast<uint8_t>(trained_ ? 1 : 0));
  if (trained_ && !centroids_.empty()) {
    out.append(reinterpret_cast<const char*>(centroids_.data()), centroids_.size() * sizeof(float));
  }
}

bool PqCodebook::Deserialize(const char* data, size_t len, size_t& pos) {
  if (!params_.Valid()) return false;
  uint8_t is_trained = 0;
  if (!ReadCodebookHeader(data, len, pos, params_, is_trained)) return false;
  if (!is_trained) {
    Reset();
    return true;
  }

  const size_t k_cnt = params_.NumCentroids();
  const size_t d_s = params_.SubDim();
  if (params_.dim > std::numeric_limits<size_t>::max() / k_cnt) return false;
  const size_t total_floats = params_.dim * k_cnt;
  if (total_floats > std::numeric_limits<size_t>::max() / sizeof(float)) return false;
  const size_t total_bytes = total_floats * sizeof(float);
  if (pos > len || len - pos < total_bytes) return false;

  RmVector<float> loaded(total_floats);
  if (!ReadBytes(data, len, pos, loaded.data(), total_bytes)) {
    return false;
  }
  for (float v : loaded) {
    if (!std::isfinite(v)) return false;
  }
  RmVector<float> norm_sq(params_.m * k_cnt);
  for (size_t m = 0; m < params_.m; ++m) {
    for (size_t k = 0; k < k_cnt; ++k) {
      float nsq = VectorNormSq(loaded.data() + (m * k_cnt + k) * d_s, d_s);
      if (!std::isfinite(nsq)) return false;
      norm_sq[m * k_cnt + k] = nsq;
    }
  }
  if (params_.rotate && rotator_.Dim() != params_.dim) rotator_.Init(params_.dim);
  centroids_.swap(loaded);
  centroid_norm_sq_.swap(norm_sq);
  trained_ = true;
  return true;
}

PqTrainOutcome PqCodebook::RunBackgroundTrain(const PqTrainSnapshot& snap, size_t max_iters) {
  PqTrainOutcome out;
  out.snapshot_seq = snap.snapshot_seq;
  out.train_epoch = snap.train_epoch;

  if (!snap.params.Valid() || !snap.vectors || snap.vectors->size() % snap.params.dim != 0) return out;
  const size_t samples = snap.vectors->size() / snap.params.dim;
  if (!snap.doc_ids.empty() && snap.doc_ids.size() != samples) return out;
  PqCodebook cb(snap.params);
  if (!cb.TrainDeterministic(snap.vectors->data(), samples, max_iters)) {
    return out;
  }
  cb.Serialize(out.serialized_codebook);

  const size_t dim = snap.params.dim;
  const size_t cbytes = snap.params.CodeBytes();
  out.pre_encoded.reserve(snap.doc_ids.size());
  for (size_t i = 0; i < snap.doc_ids.size(); ++i) {
    PqPreEncodedEntry entry;
    entry.code.resize(cbytes);
    cb.Encode(snap.vectors->data() + i * dim, entry.code.data(), &entry.cos_inv_norm);
    out.pre_encoded.emplace(snap.doc_ids[i], std::move(entry));
  }
  out.ok = true;
  return out;
}

// ============================================================================
// PqVectorStorage
// ============================================================================

PqVectorStorage::PqVectorStorage(const PqParams& params) {
  Configure(params);
}

void PqVectorStorage::Configure(const PqParams& params) {
  params_ = params;
  state_ = PqState::kWarmup;
  frozen_.reset();
  usable_samples_ = 0;
  write_seq_ = 0;
  train_epoch_ = NextPqTrainEpoch();
  codebook_.Configure(params_);
  RmVector<float>().swap(staging_vectors_);
  RmVector<uint64_t>().swap(slot_write_seq_);
  RmVector<uint8_t>().swap(codes_);
  RmVector<uint16_t>().swap(cos_inv_norms_);
}

void PqVectorStorage::Clear() {
  state_ = PqState::kWarmup;
  frozen_.reset();
  usable_samples_ = 0;
  write_seq_ = 0;
  train_epoch_ = NextPqTrainEpoch();
  codebook_.Reset();
  RmVector<float>().swap(staging_vectors_);
  RmVector<uint64_t>().swap(slot_write_seq_);
  RmVector<uint8_t>().swap(codes_);
  RmVector<uint16_t>().swap(cos_inv_norms_);
}

void PqVectorStorage::ClearSlotsKeepCodebook() {
  usable_samples_ = 0;
  if (IsTrained()) {
    RmVector<uint8_t>().swap(codes_);
    RmVector<uint16_t>().swap(cos_inv_norms_);
    return;
  }
  // An empty live set does not invalidate the frozen sample. Preserve the
  // sequence so reinserting an ID cannot reuse its pre-deletion code.
  RmVector<float>().swap(staging_vectors_);
  RmVector<uint64_t>().swap(slot_write_seq_);
}

void PqVectorStorage::EnsureSlot(size_t slot) {
  const size_t needed = slot + 1;
  if (IsTrained()) {
    const size_t cbytes = params_.CodeBytes();
    if (codes_.size() < needed * cbytes) codes_.resize(needed * cbytes, 0);
    if (params_.metric == DistanceMetric::kCosine && cos_inv_norms_.size() < needed) {
      cos_inv_norms_.resize(needed, 0);
    }
  } else {
    if (staging_vectors_.size() < needed * params_.dim) {
      staging_vectors_.resize(needed * params_.dim, 0.0f);
    }
    if (slot_write_seq_.size() < needed) slot_write_seq_.resize(needed, 0);
  }
}

void PqVectorStorage::ResizeSlots(size_t new_count) {
  if (IsTrained()) {
    codes_.resize(new_count * params_.CodeBytes(), 0);
    if (params_.metric == DistanceMetric::kCosine) cos_inv_norms_.resize(new_count, 0);
  } else {
    for (size_t slot = new_count; slot < slot_write_seq_.size(); ++slot) ForgetSlot(slot);
    staging_vectors_.resize(new_count * params_.dim, 0.0f);
    slot_write_seq_.resize(new_count, 0);
  }
}

// A zero sequence marks an unoccupied or unusable training sample. Such
// writes are always re-encoded, even if a previous version was in the snapshot.
void PqVectorStorage::SetSlotSequence(size_t slot, uint64_t seq) {
  if (slot_write_seq_[slot] != 0) --usable_samples_;
  slot_write_seq_[slot] = seq;
  if (seq != 0) ++usable_samples_;
}

void PqVectorStorage::ForgetSlot(size_t slot) {
  if (!IsTrained()) SetSlotSequence(slot, 0);
}

void PqVectorStorage::RecordWrite(size_t slot) {
  const float* v = StagingVector(slot);
  bool usable = AllFinite(v, params_.dim);
  if (usable && params_.metric == DistanceMetric::kCosine) {
    double norm_sq = 0;
    for (size_t i = 0; i < params_.dim; ++i) norm_sq += static_cast<double>(v[i]) * v[i];
    usable = norm_sq > kMinCosineNormSquared;
  }
  SetSlotSequence(slot, usable ? ++write_seq_ : 0);
}

void PqVectorStorage::WriteSlot(size_t slot, const float* data, const uint8_t* precomputed_code,
                                uint16_t precomputed_cos_inv) {
  EnsureSlot(slot);
  if (IsTrained()) {
    const size_t cbytes = params_.CodeBytes();
    uint8_t* dst = codes_.data() + slot * cbytes;
    uint16_t* inv_ptr = (params_.metric == DistanceMetric::kCosine) ? (cos_inv_norms_.data() + slot) : nullptr;
    if (precomputed_code) {
      std::memcpy(dst, precomputed_code, cbytes);
      if (inv_ptr) *inv_ptr = precomputed_cos_inv;
    } else {
      codebook_.Encode(data, dst, inv_ptr);
    }
    return;
  }
  std::memcpy(staging_vectors_.data() + slot * params_.dim, data, params_.dim * sizeof(float));
  RecordWrite(slot);
}

void PqVectorStorage::CopySlot(size_t dst_slot, size_t src_slot) {
  if (dst_slot == src_slot) return;
  if (IsTrained()) {
    const size_t cbytes = params_.CodeBytes();
    std::memcpy(codes_.data() + dst_slot * cbytes, codes_.data() + src_slot * cbytes, cbytes);
    if (params_.metric == DistanceMetric::kCosine) {
      cos_inv_norms_[dst_slot] = cos_inv_norms_[src_slot];
    }
  } else {
    std::memcpy(staging_vectors_.data() + dst_slot * params_.dim, staging_vectors_.data() + src_slot * params_.dim,
                params_.dim * sizeof(float));
    SetSlotSequence(dst_slot, slot_write_seq_[src_slot]);
  }
}

void PqVectorStorage::BeginCompactedFrom(const PqVectorStorage& src, size_t new_count) {
  params_ = src.params_;
  state_ = src.state_;
  usable_samples_ = 0;
  frozen_ = src.frozen_;
  write_seq_ = src.write_seq_;
  train_epoch_ = src.train_epoch_;
  codebook_ = src.codebook_;
  RmVector<float>().swap(staging_vectors_);
  RmVector<uint64_t>().swap(slot_write_seq_);
  RmVector<uint8_t>().swap(codes_);
  RmVector<uint16_t>().swap(cos_inv_norms_);
  ResizeSlots(new_count);
}

void PqVectorStorage::CopySlotFrom(const PqVectorStorage& src, size_t dst_slot, size_t src_slot) {
  if (IsTrained()) {
    const size_t cbytes = params_.CodeBytes();
    std::memcpy(codes_.data() + dst_slot * cbytes, src.codes_.data() + src_slot * cbytes, cbytes);
    if (params_.metric == DistanceMetric::kCosine) {
      cos_inv_norms_[dst_slot] = src.cos_inv_norms_[src_slot];
    }
  } else {
    std::memcpy(staging_vectors_.data() + dst_slot * params_.dim, src.staging_vectors_.data() + src_slot * params_.dim,
                params_.dim * sizeof(float));
    SetSlotSequence(dst_slot, src.slot_write_seq_[src_slot]);
  }
}

float PqVectorStorage::DistanceToSlot(const float* query, const PqQueryLut* lut, size_t slot) const {
  if (!IsTrained()) {
    DistFn fn = GetDistanceFunction(params_.metric);
    return fn(query, StagingVector(slot), params_.dim);
  }
  if (lut) {
    return codebook_.AdcDistance(*lut, CodeAt(slot), CosInvNormAt(slot));
  }
  PqQueryLut tmp;
  codebook_.BuildQueryLut(query, tmp);
  return codebook_.AdcDistance(tmp, CodeAt(slot), CosInvNormAt(slot));
}

void PqVectorStorage::DistanceBatch16(const float* query, const PqQueryLut* lut, size_t start_slot,
                                      float* out_dists) const {
  if (!IsTrained()) {
    DistFn fn = GetDistanceFunction(params_.metric);
    for (size_t v = 0; v < 16; ++v) {
      out_dists[v] = fn(query, StagingVector(start_slot + v), params_.dim);
    }
    return;
  }
  const uint16_t* inv_ptr =
      (params_.metric == DistanceMetric::kCosine) ? (cos_inv_norms_.data() + start_slot) : nullptr;
  codebook_.AdcDistanceBatch16(*lut, CodeAt(start_slot), inv_ptr, out_dists);
}

float PqVectorStorage::SymmetricDistanceSlots(size_t slot_a, size_t slot_b) const {
  if (!IsTrained()) {
    DistFn fn = GetDistanceFunction(params_.metric);
    return fn(StagingVector(slot_a), StagingVector(slot_b), params_.dim);
  }
  return codebook_.SymmetricDistance(CodeAt(slot_a), CosInvNormAt(slot_a), CodeAt(slot_b), CosInvNormAt(slot_b));
}

void PqVectorStorage::PrefetchSlot(size_t slot) const {
  if (IsTrained()) {
    __builtin_prefetch(CodeAt(slot), 0, 1);
    if (params_.metric == DistanceMetric::kCosine) {
      __builtin_prefetch(cos_inv_norms_.data() + slot, 0, 1);
    }
  } else {
    const float* p = StagingVector(slot);
    __builtin_prefetch(p, 0, 1);
    if (params_.dim > 16) __builtin_prefetch(p + 16, 0, 1);
  }
}

PqTrainSnapshot PqVectorStorage::BeginAsyncTrain(const std::vector<std::pair<std::string, size_t>>& live_docs) {
  if (state_ != PqState::kWarmup) return {};
  if (frozen_) {
    state_ = PqState::kTraining;
    return {params_, 0, train_epoch_, {}, frozen_};
  }
  std::vector<std::pair<std::string, size_t>> sorted;
  sorted.reserve(live_docs.size());
  for (const auto& doc : live_docs) {
    if (slot_write_seq_[doc.second] != 0) sorted.push_back(doc);
  }
  if (sorted.size() < params_.NumCentroids()) return {};
  std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  if (sorted.size() > params_.train_size) sorted.resize(params_.train_size);

  PqTrainSnapshot snap;
  snap.params = params_;
  snap.snapshot_seq = write_seq_;
  snap.train_epoch = train_epoch_;
  snap.doc_ids.reserve(sorted.size());
  auto samples = std::make_shared<std::vector<float>>(sorted.size() * params_.dim);
  for (size_t i = 0; i < sorted.size(); ++i) {
    snap.doc_ids.push_back(sorted[i].first);
    std::memcpy(samples->data() + i * params_.dim, StagingVector(sorted[i].second), params_.dim * sizeof(float));
  }
  frozen_ = std::move(samples);
  snap.vectors = frozen_;
  state_ = PqState::kTraining;
  return snap;
}

bool PqVectorStorage::CommitAsyncTrain(const PqTrainOutcome& outcome,
                                       const std::vector<std::pair<std::string, size_t>>& live_docs) {
  if (outcome.train_epoch != train_epoch_ || state_ != PqState::kTraining) {
    return false;
  }
  frozen_.reset();
  if (!outcome.ok) {
    state_ = PqState::kWarmup;
    train_epoch_ = NextPqTrainEpoch();
    return false;
  }
  PqCodebook cb(params_);
  size_t pos = 0;
  if (!cb.Deserialize(outcome.serialized_codebook.data(), outcome.serialized_codebook.size(), pos) ||
      pos != outcome.serialized_codebook.size() || !cb.IsTrained()) {
    state_ = PqState::kWarmup;
    train_epoch_ = NextPqTrainEpoch();
    return false;
  }

  const size_t total_slots = slot_write_seq_.size();
  const size_t cbytes = params_.CodeBytes();
  RmVector<uint8_t> new_codes(total_slots * cbytes, 0);
  RmVector<uint16_t> new_cos_inv;
  if (params_.metric == DistanceMetric::kCosine) new_cos_inv.assign(total_slots, 0);

  for (const auto& [doc_id, slot] : live_docs) {
    if (slot >= total_slots) continue;
    uint8_t* dst = new_codes.data() + slot * cbytes;
    uint16_t* inv_ptr = (params_.metric == DistanceMetric::kCosine) ? (new_cos_inv.data() + slot) : nullptr;
    const bool untouched = slot_write_seq_[slot] != 0 && slot_write_seq_[slot] <= outcome.snapshot_seq;
    auto it = untouched ? outcome.pre_encoded.find(doc_id) : outcome.pre_encoded.end();
    if (it != outcome.pre_encoded.end() && it->second.code.size() == cbytes) {
      std::memcpy(dst, it->second.code.data(), cbytes);
      if (inv_ptr) *inv_ptr = it->second.cos_inv_norm;
    } else {
      cb.Encode(StagingVector(slot), dst, inv_ptr);
    }
  }

  codebook_ = std::move(cb);
  codes_.swap(new_codes);
  cos_inv_norms_.swap(new_cos_inv);
  RmVector<float>().swap(staging_vectors_);
  RmVector<uint64_t>().swap(slot_write_seq_);
  state_ = PqState::kTrained;
  return true;
}

void PqVectorStorage::DeferTraining(uint64_t epoch) {
  if (state_ != PqState::kTraining || epoch != train_epoch_) return;
  state_ = PqState::kWarmup;
  train_epoch_ = NextPqTrainEpoch();
}

bool PqVectorStorage::TrainSync(const std::vector<std::pair<std::string, size_t>>& live_docs) {
  auto snap = BeginAsyncTrain(live_docs);
  if (!snap.vectors) return false;
  auto outcome = PqCodebook::RunBackgroundTrain(snap);
  return CommitAsyncTrain(outcome, live_docs);
}

bool PqVectorStorage::RestoreFrozenSamples(const char* data, size_t len) {
  if (state_ != PqState::kWarmup || frozen_ || !params_.Valid() ||
      len != params_.train_size * params_.dim * sizeof(float))
    return false;
  auto samples = std::make_shared<std::vector<float>>(len / sizeof(float));
  std::memcpy(samples->data(), data, len);
  if (!AllFinite(samples->data(), samples->size())) return false;
  frozen_ = std::move(samples);
  return true;
}

bool PqVectorStorage::InstallCodebook(const char* data, size_t len) {
  if (IsTrained()) {
    std::string current;
    codebook_.Serialize(current);
    return current.size() == len && std::memcmp(current.data(), data, len) == 0;
  }
  PqCodebook cb(params_);
  size_t pos = 0;
  if (!cb.Deserialize(data, len, pos) || pos != len || !cb.IsTrained()) return false;
  const size_t slots = slot_write_seq_.size();
  RmVector<uint8_t> codes(slots * params_.CodeBytes());
  RmVector<uint16_t> norms;
  if (params_.metric == DistanceMetric::kCosine) norms.resize(slots);
  for (size_t slot = 0; slot < slots; ++slot) {
    cb.Encode(StagingVector(slot), codes.data() + slot * params_.CodeBytes(), norms.empty() ? nullptr : &norms[slot]);
  }
  codebook_ = std::move(cb);
  codes_.swap(codes);
  cos_inv_norms_.swap(norms);
  frozen_.reset();
  RmVector<float>().swap(staging_vectors_);
  RmVector<uint64_t>().swap(slot_write_seq_);
  state_ = PqState::kTrained;
  train_epoch_ = NextPqTrainEpoch();
  return true;
}

size_t PqVectorStorage::MemoryBytes() const {
  if (IsTrained()) {
    return codebook_.MemoryBytes() + codes_.capacity() * sizeof(uint8_t) + cos_inv_norms_.capacity() * sizeof(uint16_t);
  }
  return codebook_.MemoryBytes() + FrozenSamples().size_bytes() + staging_vectors_.capacity() * sizeof(float) +
         slot_write_seq_.capacity() * sizeof(uint64_t);
}

void PqVectorStorage::SerializeCodebookIfTrained(std::string& out) const {
  if (IsTrained()) codebook_.Serialize(out);
}

bool PqVectorStorage::DeserializeCodebookIfTrained(const char* data, size_t len, size_t& pos, bool trained) {
  if (!trained) {
    Clear();
    return true;
  }
  PqCodebook cb(params_);
  if (!cb.Deserialize(data, len, pos) || !cb.IsTrained()) return false;
  codebook_ = std::move(cb);
  state_ = PqState::kTrained;
  return true;
}

size_t PqVectorStorage::SerializedSlotBytes() const {
  if (IsTrained()) {
    return params_.CodeBytes() + (params_.metric == DistanceMetric::kCosine ? sizeof(uint16_t) : 0);
  }
  return params_.dim * sizeof(float);
}

void PqVectorStorage::SerializeSlot(size_t slot, std::string& out) const {
  if (IsTrained()) {
    out.append(reinterpret_cast<const char*>(CodeAt(slot)), params_.CodeBytes());
    if (params_.metric == DistanceMetric::kCosine) {
      AppendPod<uint16_t>(out, CosInvNormAt(slot));
    }
  } else {
    out.append(reinterpret_cast<const char*>(StagingVector(slot)), params_.dim * sizeof(float));
  }
}

bool PqVectorStorage::DeserializeSlot(size_t slot, const char* data, size_t len, size_t& pos) {
  if (IsTrained()) {
    const size_t cbytes = params_.CodeBytes();
    if (!ReadBytes(data, len, pos, codes_.data() + slot * cbytes, cbytes)) return false;
    if (params_.metric == DistanceMetric::kCosine) {
      uint16_t inv = 0;
      if (!ReadPod(data, len, pos, inv)) return false;
      float inv_f = Float16ToFloat32(inv);
      if (!std::isfinite(inv_f) || inv_f < 0.0f) return false;
      cos_inv_norms_[slot] = inv;
    }
    return true;
  }
  float* dst = staging_vectors_.data() + slot * params_.dim;
  if (!ReadBytes(data, len, pos, dst, params_.dim * sizeof(float))) return false;
  for (size_t d = 0; d < params_.dim; ++d) {
    if (!std::isfinite(dst[d])) return false;
  }
  RecordWrite(slot);
  return true;
}

}  // namespace gemini_search
