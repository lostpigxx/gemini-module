#include "ts_compaction.h"

namespace gemini_ts {

bool CompactionFlush::MatchesDeletedBucket(int64_t ts, size_t* cursor) const {
  if (!deleted_timestamps) return true;
  const auto& removed = *deleted_timestamps;
  // Both streams are ordered. The first removed timestamp >= ts is enough
  // to decide whether ts is one of the affected bucket starts.
  while (*cursor < removed.size() && removed[*cursor] < ts) ++*cursor;
  return *cursor < removed.size() && ComputeBucketStart(removed[*cursor], delete_align, delete_duration) == ts;
}

bool CompactionRule::OnSample(int64_t ts, double val, CompactionFlush* out_flush) {
  if (bucket_duration <= 0) return false;
  int64_t b_start = ComputeBucketStart(ts, align_ts, bucket_duration);
  int64_t b_end = ComputeBucketEnd(ts, align_ts, bucket_duration);

  if (!has_open_bucket) {
    open_bucket.Reset(b_start, b_end);
    open_bucket.AddSample(ts, val);
    has_open_bucket = true;
    return false;
  }

  if (b_start < open_bucket.bucket_start) {
    // The series refreshes older buckets directly from retained samples.
    return false;
  }

  if (b_start == open_bucket.bucket_start) {
    open_bucket.AddSample(ts, val);
    return false;
  }

  // New bucket started: finalize and flush previous open bucket.
  Sample next_s{ts, val};
  const Sample* prev_s = has_prev_bucket_last ? &prev_bucket_last : nullptr;
  double flushed_val = open_bucket.Finalize(agg_type, prev_s, &next_s);
  if (out_flush) {
    *out_flush = {dest_key, open_bucket.bucket_start, flushed_val};
  }

  has_prev_bucket_last = true;
  prev_bucket_last = Sample{open_bucket.last_ts, open_bucket.last_val};

  open_bucket.Reset(b_start, b_end);
  open_bucket.AddSample(ts, val);
  return true;
}

bool CompactionRule::GetLatestSample(Sample* out) const {
  if (!has_open_bucket || open_bucket.count == 0) return false;
  if (out) {
    out->ts = open_bucket.bucket_start;
    out->val = open_bucket.Finalize(agg_type, has_prev_bucket_last ? &prev_bucket_last : nullptr);
  }
  return true;
}

}  // namespace gemini_ts
