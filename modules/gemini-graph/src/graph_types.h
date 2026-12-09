#pragma once

#include <cstdint>
#include <limits>
#include <string>

namespace gemini_graph {

using NodeId = uint32_t;
using EdgeId = uint32_t;
using SymId = uint32_t;

inline constexpr NodeId kInvalidNodeId = std::numeric_limits<uint32_t>::max();
inline constexpr EdgeId kInvalidEdgeId = std::numeric_limits<uint32_t>::max();
inline constexpr SymId kInvalidSymId = std::numeric_limits<uint32_t>::max();

inline constexpr int64_t kTimeNegInf = std::numeric_limits<int64_t>::min();
inline constexpr int64_t kTimePosInf = std::numeric_limits<int64_t>::max();

inline constexpr uint32_t kAdjFlagDeleted = 1u << 0;
inline constexpr uint32_t kAdjFlagExpired = 1u << 1;

enum class Direction : uint8_t {
  kOut = 0,
  kIn = 1,
  kBoth = 2,
};

enum class TimeFilterMode : uint8_t {
  kCurrent = 0,  // valid_to_ms == kTimePosInf
  kAt = 1,       // valid_from_ms <= ts && ts < valid_to_ms
  kAll = 2,      // all edges regardless of temporal window
};

struct TimeFilter {
  TimeFilterMode mode = TimeFilterMode::kCurrent;
  int64_t ts_ms = 0;

  static TimeFilter Current() noexcept { return {TimeFilterMode::kCurrent, 0}; }
  static TimeFilter At(int64_t ts) noexcept { return {TimeFilterMode::kAt, ts}; }
  static TimeFilter All() noexcept { return {TimeFilterMode::kAll, 0}; }
};

struct TemporalSpan {
  int64_t valid_from_ms = kTimeNegInf;
  int64_t valid_to_ms = kTimePosInf;
  int64_t created_ms = 0;

  bool IsCurrent() const noexcept { return valid_to_ms == kTimePosInf; }

  bool IsActiveAt(int64_t ts) const noexcept { return ts >= valid_from_ms && ts < valid_to_ms; }

  bool Matches(const TimeFilter& tf) const noexcept {
    switch (tf.mode) {
      case TimeFilterMode::kCurrent:
        return IsCurrent();
      case TimeFilterMode::kAt:
        return IsActiveAt(tf.ts_ms);
      case TimeFilterMode::kAll:
        return true;
    }
    return false;
  }
};

// 16-byte cache-line friendly adjacency entry (4 entries per 64B cache line).
struct AdjEntry {
  NodeId neighbor = kInvalidNodeId;
  EdgeId edge_id = kInvalidEdgeId;
  SymId type_id = kInvalidSymId;
  uint32_t flags = 0;

  bool IsDeleted() const noexcept { return (flags & kAdjFlagDeleted) != 0; }
  bool IsExpired() const noexcept { return (flags & kAdjFlagExpired) != 0; }
};
static_assert(sizeof(AdjEntry) == 16, "AdjEntry must stay compact at 16 bytes");

enum class GraphErr : uint8_t {
  kOk = 0,
  kNodeNotFound,
  kNodeAlreadyExists,
  kEdgeNotFound,
  kInvalidArgument,
  kInvalidTemporalWindow,
  kInvalidWeight,
  kCorruptData,
};

struct GraphStats {
  uint64_t node_count = 0;
  uint64_t edge_count = 0;
  uint64_t active_edge_count = 0;
  uint64_t expired_edge_count = 0;
  uint64_t label_count = 0;
  uint64_t edge_type_count = 0;
  uint64_t symbol_count = 0;
  uint64_t memory_bytes = 0;
  double dead_adj_ratio = 0.0;
};

}  // namespace gemini_graph
