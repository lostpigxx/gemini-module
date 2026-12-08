#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace gemini_ts {

static constexpr const char* kTsTypeName = "GmTSeries";  // Exact 9 chars for RedisModule_CreateDataType
static constexpr int kTsRdbEncVer = 1;

static constexpr uint64_t kDefaultRetentionMs = 0;
static constexpr uint32_t kDefaultChunkSizeBytes = 4096;
static constexpr uint32_t kMinChunkSizeBytes = 48;
static constexpr uint32_t kMaxChunkSizeBytes = 1048576;  // 1 MiB
static constexpr size_t kDefaultAofChunkBytes = 65536;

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

struct Label {
  std::string key;
  std::string value;
};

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
  uint32_t count = 0;
  bool has_nan = false;
};

// Overflow-safe bucket start calculation: align_ts + floor((ts - align_ts) / dur) * dur (dur > 0).
inline int64_t ComputeBucketStart(int64_t ts, int64_t align_ts, int64_t dur) {
  uint64_t d = static_cast<uint64_t>(dur);
  if (ts >= align_ts) {
    uint64_t diff = static_cast<uint64_t>(ts) - static_cast<uint64_t>(align_ts);
    uint64_t offset = (diff / d) * d;
    return static_cast<int64_t>(static_cast<uint64_t>(align_ts) + offset);
  }
  uint64_t diff = static_cast<uint64_t>(align_ts) - static_cast<uint64_t>(ts);
  uint64_t q = (diff - 1) / d + 1;
  uint64_t back = q * d;
  // Clamp to INT64_MIN if align_ts - back would underflow int64_t
  uint64_t dist_to_min = static_cast<uint64_t>(align_ts) - static_cast<uint64_t>(INT64_MIN);
  if (back > dist_to_min) return INT64_MIN;
  return static_cast<int64_t>(static_cast<uint64_t>(align_ts) - back);
}

// Mathematical floor division for signed 64-bit integers (b > 0).
inline int64_t FloorDiv(int64_t a, int64_t b) {
  int64_t q = a / b;
  int64_t r = a % b;
  if (r < 0) q -= 1;
  return q;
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
