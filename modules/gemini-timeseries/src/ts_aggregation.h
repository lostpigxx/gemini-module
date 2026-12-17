#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "ts_types.h"

namespace gemini_ts {

class TimeSeries;

struct BucketAccumulator {
  int64_t bucket_start = 0;
  int64_t bucket_end = 0;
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
  double twa_area = 0.0;  // Stores overflow-safe time-weighted mean over [twa_start_ts, twa_end_ts]
  int64_t twa_start_ts = 0;
  int64_t twa_end_ts = 0;
  uint64_t count = 0;
  bool has_nan = false;

  void Reset(int64_t b_start = 0, int64_t b_end = 0);
  void AddSample(int64_t ts, double val);
  void MergeSummary(const ChunkSummary& s);
  double Finalize(AggType agg, const Sample* prev_before_bucket = nullptr,
                  const Sample* next_after_bucket = nullptr) const;
};

struct GroupExpansionBudget {
  uint64_t remaining = 1000000;
  bool exceeded = false;
};

struct RangeQueryOptions {
  int64_t from_ts = 0;
  int64_t to_ts = 0;
  bool latest = false;
  bool reverse = false;
  bool has_count_limit = false;
  uint64_t count_limit = 0;

  bool has_filter_by_ts = false;
  std::vector<int64_t> filter_ts;  // Sorted ascending

  bool has_filter_by_value = false;
  double filter_min_val = 0.0;
  double filter_max_val = 0.0;

  AggType agg_type = AggType::kNone;
  int64_t bucket_duration = 0;
  AlignMode align_mode = AlignMode::kExplicit;
  int64_t align_ts = 0;
  BucketTsAlign bucket_ts_align = BucketTsAlign::kStart;
  bool report_empty = false;
  GroupExpansionBudget* group_budget = nullptr;
};

// Executes TS.RANGE / TS.REVRANGE on a TimeSeries, optionally injecting an open compaction
// bucket sample (`latest_sample`) when `opts.latest` is true.
// When `out_is_missing` is non-null, records 1 for empty buckets that have no defined fill value
// (e.g. NaN gaps from avg/min/max/std/var/range/first with EMPTY), and 0 for valid observations/fills.
void ExecuteRangeQuery(const TimeSeries& ts, const RangeQueryOptions& opts, const Sample* latest_sample,
                       std::vector<Sample>* out, std::vector<uint8_t>* out_is_missing = nullptr);

// Checks and deducts GROUPBY EMPTY expansion budget for one series in O(log B) without materializing buckets.
// Returns false and sets opts.group_budget->exceeded if the budget is exceeded.
bool CheckGroupExpansionBudget(const TimeSeries& ts, const RangeQueryOptions& opts, const Sample* latest_sample);

// Returns true if EMPTY buckets for `agg` carry a missing/undefined value (rather than a concrete fill like 0/last/twa).
inline bool AggEmptyBucketIsMissing(AggType agg) {
  return agg != AggType::kCount && agg != AggType::kSum && agg != AggType::kLast && agg != AggType::kTwa;
}

// Executes GROUPBY ... REDUCE across multiple series' sample lists (each sorted ascending or descending
// according to `reverse`). Outputs grouped series sorted by group label value.
struct GroupReduceInput {
  std::string group_value;
  std::vector<Sample> samples;
  std::vector<uint8_t> is_missing;  // Optional: parallel to `samples`; 1 = missing empty bucket (ignored in reduction)
};

struct GroupReduceOutput {
  std::string group_value;
  std::vector<Sample> samples;
};

void ExecuteGroupByReduce(const std::vector<GroupReduceInput>& inputs, AggType reducer, bool reverse,
                          std::vector<GroupReduceOutput>* out);

}  // namespace gemini_ts
