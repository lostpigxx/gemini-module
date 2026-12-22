#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <type_traits>

namespace gemini_ts {

static constexpr const char* kTsTypeName = "GmTSeries";  // Exact 9 chars for ValkeyModule_CreateDataType
static constexpr int kTsRdbEncVer = 2;
static constexpr int kTsRdbEncVerV1 = 1;

static constexpr uint64_t kDefaultRetentionMs = 0;
static constexpr uint32_t kDefaultChunkSizeBytes = 4096;
static constexpr uint32_t kMinChunkSizeBytes = 48;
static constexpr uint32_t kMaxChunkSizeBytes = 1048576;  // 1 MiB
static constexpr size_t kDefaultAofChunkBytes = 65536;
static constexpr size_t kMaxSeriesChunks = UINT32_MAX;

enum class ChunkEncoding : uint8_t {
  kCompressed = 0,
  kUncompressed = 1,
};

enum class DuplicatePolicy : uint8_t {
  kBlock = 0,
  kFirst = 1,
  kLast = 2,
  kMin = 3,
  kMax = 4,
  kSum = 5,
  kDefault = 255,  // Sentinel meaning "use series/global default"
};

enum class AggType : uint8_t {
  kNone = 0,
  kAvg = 1,
  kSum = 2,
  kMin = 3,
  kMax = 4,
  kRange = 5,
  kCount = 6,
  kFirst = 7,
  kLast = 8,
  kStdP = 9,
  kStdS = 10,
  kVarP = 11,
  kVarS = 12,
  kTwa = 13,
};

enum class BucketTsAlign : uint8_t {
  kStart = 0,  // '-' / 'low'
  kEnd = 1,    // '+' / 'high'
  kMid = 2,    // '~' / 'mid'
};

enum class AlignMode : uint8_t {
  kExplicit = 0,  // Default 0 or explicit ms
  kStart = 1,     // '-' / 'start'
  kEnd = 2,       // '+' / 'end'
};

enum class AddStatus : uint8_t {
  kOk = 0,
  kIgnored = 1,
  kDuplicateBlocked = 2,
  kOlderThanRetention = 3,
  kOutOfMemory = 4,
};

struct Sample {
  int64_t ts = 0;
  double val = 0.0;
};
static_assert(sizeof(Sample) == 16 && std::is_trivially_copyable_v<Sample>,
              "Sample must be 16-byte trivially copyable for RDB/AOF binary layout");

struct Label {
  std::string key;
  std::string value;
};

inline double MergeNonFiniteMean(double a, double b) {
  if (std::isnan(a) || std::isnan(b)) return std::numeric_limits<double>::quiet_NaN();
  if (std::isinf(a) && std::isinf(b)) {
    return (std::signbit(a) == std::signbit(b)) ? a : std::numeric_limits<double>::quiet_NaN();
  }
  return std::isinf(a) ? a : b;
}

inline void WelfordUpdate(double& mean, double& m2, double& m2_scale, uint64_t prev_count, double val) {
  if (!std::isfinite(val) || !std::isfinite(mean)) {
    mean = MergeNonFiniteMean(mean, val);
    m2 = std::numeric_limits<double>::quiet_NaN();
    return;
  }
  double max_abs = std::max(std::fabs(val), std::fabs(mean));
  constexpr double kScaleThreshold = 1e100;
  if (max_abs > m2_scale * kScaleThreshold) {
    int exp = std::ilogb(max_abs);
    double new_scale = std::ldexp(1.0, exp);
    double ratio = m2_scale / new_scale;
    m2 *= ratio * ratio;
    m2_scale = new_scale;
  }
  if (m2_scale == 1.0) {
    double d1 = val - mean;
    mean += d1 / static_cast<double>(prev_count + 1);
    double d2 = val - mean;
    m2 += d1 * d2;
    return;
  }
  double sv = val / m2_scale;
  double sm = mean / m2_scale;
  double d1 = sv - sm;
  double new_sm = sm + d1 / static_cast<double>(prev_count + 1);
  double d2 = sv - new_sm;
  m2 += d1 * d2;
  if (m2 < 0.0) m2 = 0.0;
  mean = new_sm * m2_scale;
}

inline void ChanMerge(double& mean_a, double& m2_a, double& scale_a, uint64_t count_a,
                      double mean_b, double m2_b, double scale_b, uint64_t count_b) {
  double n_a = static_cast<double>(count_a);
  double n_b = static_cast<double>(count_b);
  double n_total = n_a + n_b;
  if (!std::isfinite(mean_a) || !std::isfinite(mean_b)) {
    mean_a = MergeNonFiniteMean(mean_a, mean_b);
    m2_a = std::numeric_limits<double>::quiet_NaN();
    return;
  }
  double new_scale = std::max(scale_a, scale_b);
  double max_abs = std::max(std::fabs(mean_a), std::fabs(mean_b));
  constexpr double kScaleThreshold = 1e100;
  if (max_abs > new_scale * kScaleThreshold) {
    int exp = std::ilogb(max_abs);
    new_scale = std::ldexp(1.0, exp);
  }
  if (new_scale == 1.0) {
    double delta = mean_b - mean_a;
    mean_a = mean_a + delta * (n_b / n_total);
    m2_a = m2_a + m2_b + delta * delta * (n_a * (n_b / n_total));
    return;
  }
  double ra = scale_a / new_scale;
  double rb = scale_b / new_scale;
  double sma = mean_a / new_scale;
  double smb = mean_b / new_scale;
  double delta = smb - sma;
  double new_sm = sma + delta * (n_b / n_total);
  m2_a = m2_a * (ra * ra) + m2_b * (rb * rb) + delta * delta * (n_a * (n_b / n_total));
  if (m2_a < 0.0) m2_a = 0.0;
  scale_a = new_scale;
  mean_a = new_sm * new_scale;
}

struct ChunkSummary {
  int64_t first_ts = 0;
  int64_t last_ts = 0;
  double first_val = 0.0;
  double last_val = 0.0;
  double min_val = 0.0;
  double max_val = 0.0;
  double sum = 0.0;
  double mean = 0.0;
  double m2 = 0.0;
  double m2_scale = 1.0;
  uint32_t count = 0;
  bool has_nan = false;

  void AddSample(int64_t ts, double val) {
    if (count == 0) {
      first_ts = ts;
      first_val = val;
      min_val = val;
      max_val = val;
      sum = val;
      mean = val;
      m2_scale = 1.0;
      has_nan = std::isnan(val);
      m2 = has_nan ? std::numeric_limits<double>::quiet_NaN() : 0.0;
    } else if (std::isnan(val) || has_nan) {
      has_nan = true;
      min_val = std::numeric_limits<double>::quiet_NaN();
      max_val = std::numeric_limits<double>::quiet_NaN();
      sum = std::numeric_limits<double>::quiet_NaN();
      mean = std::numeric_limits<double>::quiet_NaN();
      m2 = std::numeric_limits<double>::quiet_NaN();
    } else {
      if (val < min_val) min_val = val;
      if (val > max_val) max_val = val;
      sum += val;
      WelfordUpdate(mean, m2, m2_scale, count, val);
    }
    last_ts = ts;
    last_val = val;
    count++;
  }
};

inline int64_t ClampToInt64(__int128 v) {
  constexpr __int128 kMin = static_cast<__int128>(std::numeric_limits<int64_t>::min());
  constexpr __int128 kMax = static_cast<__int128>(std::numeric_limits<int64_t>::max());
  if (v < kMin) return std::numeric_limits<int64_t>::min();
  if (v > kMax) return std::numeric_limits<int64_t>::max();
  return static_cast<int64_t>(v);
}

// Exact mathematical floor-aligned bucket start in 128-bit arithmetic:
// align_ts + floor((ts - align_ts) / dur) * dur (dur > 0).
inline __int128 ComputeExactBucketStart(__int128 ts, __int128 align_ts, __int128 dur) {
  __int128 diff = ts - align_ts;
  __int128 q = diff / dur;
  __int128 r = diff % dur;
  if (r < 0) q -= 1;
  return align_ts + q * dur;
}

// Overflow-safe clamped bucket start calculation.
inline int64_t ComputeBucketStart(int64_t ts, int64_t align_ts, int64_t dur) {
  return ClampToInt64(ComputeExactBucketStart(ts, align_ts, dur));
}

// Overflow-safe exact bucket end calculation, preserving true boundary even when bucket_start clamped to INT64_MIN.
inline int64_t ComputeBucketEnd(int64_t ts_or_start, int64_t align_ts, int64_t dur) {
  __int128 exact_start = ComputeExactBucketStart(ts_or_start, align_ts, dur);
  return ClampToInt64(exact_start + static_cast<__int128>(dur));
}

inline const char* DuplicatePolicyName(DuplicatePolicy p) {
  switch (p) {
    case DuplicatePolicy::kBlock: return "block";
    case DuplicatePolicy::kFirst: return "first";
    case DuplicatePolicy::kLast: return "last";
    case DuplicatePolicy::kMin: return "min";
    case DuplicatePolicy::kMax: return "max";
    case DuplicatePolicy::kSum: return "sum";
    default: return "block";
  }
}

inline const char* ChunkEncodingName(ChunkEncoding enc) {
  return enc == ChunkEncoding::kCompressed ? "compressed" : "uncompressed";
}

inline const char* AggTypeName(AggType agg) {
  switch (agg) {
    case AggType::kAvg: return "AVG";
    case AggType::kSum: return "SUM";
    case AggType::kMin: return "MIN";
    case AggType::kMax: return "MAX";
    case AggType::kRange: return "RANGE";
    case AggType::kCount: return "COUNT";
    case AggType::kFirst: return "FIRST";
    case AggType::kLast: return "LAST";
    case AggType::kStdP: return "STD.P";
    case AggType::kStdS: return "STD.S";
    case AggType::kVarP: return "VAR.P";
    case AggType::kVarS: return "VAR.S";
    case AggType::kTwa: return "TWA";
    default: return "NONE";
  }
}

using DefragAllocFn = void* (*)(void* ctx, void* ptr);

}  // namespace gemini_ts
