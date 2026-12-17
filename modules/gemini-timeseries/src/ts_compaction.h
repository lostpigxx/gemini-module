#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "ts_aggregation.h"
#include "ts_types.h"

namespace gemini_ts {

struct CompactionFlush {
  std::string dest_key;
  int64_t bucket_ts = 0;
  double value = 0.0;
  bool is_delete = false;
  int64_t delete_end_ts = 0;

  // For a range deletion, only remove bucket starts that actually had
  // source samples. The sorted timestamps are shared by all destinations.
  std::shared_ptr<const std::vector<int64_t>> deleted_timestamps = nullptr;
  int64_t delete_duration = 0;
  int64_t delete_align = 0;
  bool MatchesDeletedBucket(int64_t ts, size_t* cursor) const;
};

struct CompactionRule {
  std::string dest_key;
  AggType agg_type = AggType::kAvg;
  int64_t bucket_duration = 0;
  int64_t align_ts = 0;

  // Open (unflushed) bucket state
  bool has_open_bucket = false;
  BucketAccumulator open_bucket;
  bool has_prev_bucket_last = false;
  Sample prev_bucket_last;

  // Processes a new sample (ts, val) on the source series.
  // If the sample advances past the current open bucket, populates `out_flush` and returns true.
  bool OnSample(int64_t ts, double val, CompactionFlush* out_flush);

  // Returns the current open bucket's live aggregated sample (for LATEST flag on destKey).
  bool GetLatestSample(Sample* out) const;
};

}  // namespace gemini_ts
