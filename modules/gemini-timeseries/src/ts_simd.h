#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "ts_types.h"

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define GEMINI_TS_ARM64 1
#elif defined(__x86_64__) || defined(_M_X64)
#include <cpuid.h>
#include <immintrin.h>
#define GEMINI_TS_X86_64 1
#endif

namespace gemini_ts {

struct SimdReduceResult {
  double min_val = std::numeric_limits<double>::infinity();
  double max_val = -std::numeric_limits<double>::infinity();
  double sum = 0.0;
  double mean = 0.0;
  uint32_t count = 0;
  bool has_nan = false;
};

inline double ComputeOverflowSafeMean(const Sample* samples, size_t n) {
  if (n == 0) return 0.0;
  double max_abs = 0.0;
  bool has_nonfinite = false;
  double nf_acc = 0.0;
  for (size_t i = 0; i < n; i++) {
    double v = samples[i].val;
    if (!std::isfinite(v)) {
      nf_acc = has_nonfinite ? MergeNonFiniteMean(nf_acc, v) : v;
      has_nonfinite = true;
    } else {
      double a = std::fabs(v);
      if (a > max_abs) max_abs = a;
    }
  }
  if (has_nonfinite) return nf_acc;
  if (max_abs == 0.0) return 0.0;
  double scale = std::ldexp(1.0, std::ilogb(max_abs));
  double scaled_sum = 0.0;
  for (size_t i = 0; i < n; i++) {
    scaled_sum += samples[i].val / scale;
  }
  return (scaled_sum / static_cast<double>(n)) * scale;
}

#if defined(GEMINI_TS_X86_64)
inline bool CpuSupportsAvx2() {
  static const bool supported = []() -> bool {
    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (!__get_cpuid(0, &eax, &ebx, &ecx, &edx) || eax < 7) return false;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
    // Check OSXSAVE (bit 27) and AVX (bit 28)
    if ((ecx & (1U << 27)) == 0 || (ecx & (1U << 28)) == 0) return false;
    unsigned int xcr0_lo = 0, xcr0_hi = 0;
    __asm__ volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
    if ((xcr0_lo & 0x6U) != 0x6U) return false;
    if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) return false;
    return (ebx & (1U << 5)) != 0;
  }();
  return supported;
}

__attribute__((target("avx2"))) inline SimdReduceResult ReduceSamplesAvx2(const Sample* samples, size_t n) {
  SimdReduceResult res;
  if (n == 0) return res;
  res.count = static_cast<uint32_t>(n);

  __m256d vmin = _mm256_set1_pd(std::numeric_limits<double>::infinity());
  __m256d vmax = _mm256_set1_pd(-std::numeric_limits<double>::infinity());
  __m256d vsum = _mm256_setzero_pd();
  bool has_nan = false;

  size_t i = 0;
  for (; i + 4 <= n; i += 4) {
    alignas(32) double vals[4] = {samples[i].val, samples[i + 1].val, samples[i + 2].val, samples[i + 3].val};
    __m256d v = _mm256_load_pd(vals);
    __m256d nan_mask = _mm256_cmp_pd(v, v, _CMP_UNORD_Q);
    if (_mm256_movemask_pd(nan_mask) != 0) {
      has_nan = true;
      break;
    }
    vmin = _mm256_min_pd(vmin, v);
    vmax = _mm256_max_pd(vmax, v);
    vsum = _mm256_add_pd(vsum, v);
  }

  alignas(32) double tmp_min[4], tmp_max[4], tmp_sum[4];
  _mm256_store_pd(tmp_min, vmin);
  _mm256_store_pd(tmp_max, vmax);
  _mm256_store_pd(tmp_sum, vsum);

  double cur_min = tmp_min[0];
  double cur_max = tmp_max[0];
  double cur_sum = tmp_sum[0];
  for (int k = 1; k < 4; k++) {
    if (tmp_min[k] < cur_min) cur_min = tmp_min[k];
    if (tmp_max[k] > cur_max) cur_max = tmp_max[k];
    cur_sum += tmp_sum[k];
  }

  for (; i < n; i++) {
    double v = samples[i].val;
    if (std::isnan(v)) {
      has_nan = true;
    } else {
      if (v < cur_min) cur_min = v;
      if (v > cur_max) cur_max = v;
      cur_sum += v;
    }
  }

  res.min_val = cur_min;
  res.max_val = cur_max;
  res.sum = cur_sum;
  res.has_nan = has_nan;
  return res;
}
#endif

#if defined(GEMINI_TS_ARM64)
inline SimdReduceResult ReduceSamplesNeon(const Sample* samples, size_t n) {
  SimdReduceResult res;
  if (n == 0) return res;
  res.count = static_cast<uint32_t>(n);

  float64x2_t vmin = vdupq_n_f64(std::numeric_limits<double>::infinity());
  float64x2_t vmax = vdupq_n_f64(-std::numeric_limits<double>::infinity());
  float64x2_t vsum = vdupq_n_f64(0.0);
  bool has_nan = false;

  size_t i = 0;
  for (; i + 2 <= n; i += 2) {
    float64x2_t v = vsetq_lane_f64(samples[i + 1].val, vdupq_n_f64(samples[i].val), 1);
    uint64x2_t eq = vceqq_f64(v, v);
    if ((vgetq_lane_u64(eq, 0) & vgetq_lane_u64(eq, 1)) == 0) {
      has_nan = true;
      break;
    }
    vmin = vminq_f64(vmin, v);
    vmax = vmaxq_f64(vmax, v);
    vsum = vaddq_f64(vsum, v);
  }

  double cur_min = std::fmin(vgetq_lane_f64(vmin, 0), vgetq_lane_f64(vmin, 1));
  double cur_max = std::fmax(vgetq_lane_f64(vmax, 0), vgetq_lane_f64(vmax, 1));
  double cur_sum = vgetq_lane_f64(vsum, 0) + vgetq_lane_f64(vsum, 1);

  for (; i < n; i++) {
    double v = samples[i].val;
    if (std::isnan(v)) {
      has_nan = true;
    } else {
      if (v < cur_min) cur_min = v;
      if (v > cur_max) cur_max = v;
      cur_sum += v;
    }
  }

  res.min_val = cur_min;
  res.max_val = cur_max;
  res.sum = cur_sum;
  res.has_nan = has_nan;
  return res;
}
#endif

inline SimdReduceResult ReduceSamplesScalar(const Sample* samples, size_t n) {
  SimdReduceResult res;
  if (n == 0) return res;
  res.count = static_cast<uint32_t>(n);
  double cur_min = std::numeric_limits<double>::infinity();
  double cur_max = -std::numeric_limits<double>::infinity();
  double cur_sum = 0.0;
  bool has_nan = false;
  for (size_t i = 0; i < n; i++) {
    double v = samples[i].val;
    if (std::isnan(v)) {
      has_nan = true;
    } else {
      if (v < cur_min) cur_min = v;
      if (v > cur_max) cur_max = v;
      cur_sum += v;
    }
  }
  res.min_val = cur_min;
  res.max_val = cur_max;
  res.sum = cur_sum;
  res.has_nan = has_nan;
  return res;
}

inline SimdReduceResult ReduceSamplesSimd(const Sample* samples, size_t n) {
  SimdReduceResult res;
#if defined(GEMINI_TS_ARM64)
  if (n >= 8) res = ReduceSamplesNeon(samples, n);
  else res = ReduceSamplesScalar(samples, n);
#elif defined(GEMINI_TS_X86_64)
  if (n >= 16 && CpuSupportsAvx2()) res = ReduceSamplesAvx2(samples, n);
  else res = ReduceSamplesScalar(samples, n);
#else
  res = ReduceSamplesScalar(samples, n);
#endif
  if (n > 0 && !res.has_nan) {
    if (!std::isfinite(res.sum)) {
      res.mean = ComputeOverflowSafeMean(samples, n);
    } else {
      res.mean = res.sum / static_cast<double>(n);
    }
  }
  return res;
}

inline const char* TsSimdBackendName() {
#if defined(GEMINI_TS_ARM64)
  return "arm64-neon";
#elif defined(GEMINI_TS_X86_64)
  return CpuSupportsAvx2() ? "x86_64-avx2" : "x86_64-scalar";
#else
  return "scalar";
#endif
}

}  // namespace gemini_ts
