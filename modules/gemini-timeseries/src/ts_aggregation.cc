#include "ts_aggregation.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>

#include "ts_chunk.h"
#include "ts_series.h"
#include "ts_simd.h"

namespace gemini_ts {

namespace {

constexpr uint64_t kMaxExpandedBuckets = 1000000;

inline double DiffTsToDouble(int64_t hi, int64_t lo) {
  return static_cast<double>(static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo));
}

inline double LinearInterp(int64_t t0, double v0, int64_t t1, double v1, int64_t t) {
  if (t1 <= t0) return v0;
  double ratio = DiffTsToDouble(t, t0) / DiffTsToDouble(t1, t0);
  return v0 * (1.0 - ratio) + v1 * ratio;
}

inline double CombineWeightedMean(double mean1, double w1, double mean2, double w2) {
  double total = w1 + w2;
  if (total <= 0.0) return mean1;
  if (w1 <= 0.0) return mean2;
  if (w2 <= 0.0) return mean1;
  if (!std::isfinite(mean1) || !std::isfinite(mean2)) {
    return MergeNonFiniteMean(mean1, mean2);
  }
  return mean1 * (w1 / total) + mean2 * (w2 / total);
}

inline int64_t ComputeBucketTimestamp(__int128 exact_start, int64_t duration, BucketTsAlign align) {
  switch (align) {
    case BucketTsAlign::kStart: return ClampToInt64(exact_start);
    case BucketTsAlign::kEnd: return ClampToInt64(exact_start + static_cast<__int128>(duration));
    case BucketTsAlign::kMid: return ClampToInt64(exact_start + static_cast<__int128>(duration / 2));
  }
  return ClampToInt64(exact_start);
}

inline bool CanUseSimdSliceReduce(AggType agg) {
  return agg == AggType::kMin || agg == AggType::kMax || agg == AggType::kSum || agg == AggType::kAvg ||
         agg == AggType::kRange;
}

inline double EmptyBucketValue(AggType agg) {
  switch (agg) {
    case AggType::kCount:
    case AggType::kSum: return 0.0;
    default: return std::numeric_limits<double>::quiet_NaN();
  }
}

inline bool PassesValueFilter(double val, const RangeQueryOptions& opts) {
  if (!opts.has_filter_by_value) return true;
  if (std::isnan(val)) return false;
  return val >= opts.filter_min_val && val <= opts.filter_max_val;
}

inline bool PassesTsFilter(int64_t ts, const RangeQueryOptions& opts) {
  if (!opts.has_filter_by_ts) return true;
  return std::binary_search(opts.filter_ts.begin(), opts.filter_ts.end(), ts);
}

inline bool IsSimpleAgg(AggType agg) {
  return agg == AggType::kAvg || agg == AggType::kSum || agg == AggType::kMin || agg == AggType::kMax ||
         agg == AggType::kRange || agg == AggType::kCount || agg == AggType::kFirst || agg == AggType::kLast;
}

inline int64_t ResolveAlignTs(const RangeQueryOptions& opts) {
  if (opts.align_mode == AlignMode::kStart) return opts.from_ts;
  if (opts.align_mode == AlignMode::kEnd) return opts.to_ts;
  return opts.align_ts;
}

struct SimpleBucket {
  int64_t bucket_start = 0;
  int64_t bucket_end = 0;
  int64_t last_ts = 0;
  double acc1 = 0.0;  // sum / min / max / first / last
  double acc2 = 0.0;  // max (for kRange), overflow-safe mean (for kAvg)
  uint64_t count = 0;
  bool has_nan = false;
};

template <AggType Agg>
inline void SimpleAddSample(SimpleBucket* b, int64_t ts, double val) {
  if constexpr (Agg == AggType::kAvg) {
    if (b->count == 0) {
      b->acc1 = val;
      b->acc2 = val;
      b->has_nan = std::isnan(val);
    } else if (std::isnan(val) || b->has_nan) {
      b->has_nan = true;
      b->acc1 = std::numeric_limits<double>::quiet_NaN();
      b->acc2 = std::numeric_limits<double>::quiet_NaN();
    } else {
      b->acc1 += val;
      double n = static_cast<double>(b->count + 1);
      if (!std::isfinite(val) || !std::isfinite(b->acc2)) {
        b->acc2 = MergeNonFiniteMean(b->acc2, val);
      } else if (std::fabs(val) > 1e100 || std::fabs(b->acc2) > 1e100) {
        b->acc2 = b->acc2 * (static_cast<double>(b->count) / n) + val / n;
      } else {
        b->acc2 += (val - b->acc2) / n;
      }
    }
    b->last_ts = ts;
    b->count++;
  } else if constexpr (Agg == AggType::kSum) {
    if (b->count == 0) {
      b->acc1 = val;
      b->has_nan = std::isnan(val);
    } else {
      b->acc1 += val;
      if (std::isnan(val)) b->has_nan = true;
    }
    b->last_ts = ts;
    b->count++;
  } else if constexpr (Agg == AggType::kMin) {
    if (b->count == 0) {
      b->acc1 = val;
      b->has_nan = std::isnan(val);
    } else if (std::isnan(val)) {
      b->has_nan = true;
    } else if (!b->has_nan && val < b->acc1) {
      b->acc1 = val;
    }
    b->last_ts = ts;
    b->count++;
  } else if constexpr (Agg == AggType::kMax) {
    if (b->count == 0) {
      b->acc1 = val;
      b->has_nan = std::isnan(val);
    } else if (std::isnan(val)) {
      b->has_nan = true;
    } else if (!b->has_nan && val > b->acc1) {
      b->acc1 = val;
    }
    b->last_ts = ts;
    b->count++;
  } else if constexpr (Agg == AggType::kRange) {
    if (b->count == 0) {
      b->acc1 = val;
      b->acc2 = val;
      b->has_nan = std::isnan(val);
    } else if (std::isnan(val)) {
      b->has_nan = true;
    } else if (!b->has_nan) {
      if (val < b->acc1) b->acc1 = val;
      if (val > b->acc2) b->acc2 = val;
    }
    b->last_ts = ts;
    b->count++;
  } else if constexpr (Agg == AggType::kCount) {
    b->last_ts = ts;
    b->count++;
  } else if constexpr (Agg == AggType::kFirst) {
    if (b->count == 0) {
      b->acc1 = val;
    }
    b->last_ts = ts;
    b->count++;
  } else if constexpr (Agg == AggType::kLast) {
    b->acc1 = val;
    b->last_ts = ts;
    b->count++;
  }
}

template <AggType Agg>
inline void SimpleMergeSummary(SimpleBucket* b, const ChunkSummary& s) {
  if (s.count == 0) return;
  if constexpr (Agg == AggType::kAvg) {
    if (b->count == 0) {
      b->acc1 = s.sum;
      b->acc2 = s.mean;
      b->has_nan = s.has_nan;
    } else if (s.has_nan || b->has_nan) {
      b->has_nan = true;
      b->acc1 = std::numeric_limits<double>::quiet_NaN();
      b->acc2 = std::numeric_limits<double>::quiet_NaN();
    } else {
      b->acc1 += s.sum;
      double n_a = static_cast<double>(b->count);
      double n_b = static_cast<double>(s.count);
      double n_tot = n_a + n_b;
      b->acc2 = CombineWeightedMean(b->acc2, n_a, s.mean, n_b);
      (void)n_tot;
    }
    b->last_ts = s.last_ts;
    b->count += s.count;
  } else if constexpr (Agg == AggType::kSum) {
    if (b->count == 0) {
      b->acc1 = s.sum;
      b->has_nan = s.has_nan;
    } else {
      b->acc1 += s.sum;
      b->has_nan = b->has_nan || s.has_nan;
    }
    b->last_ts = s.last_ts;
    b->count += s.count;
  } else if constexpr (Agg == AggType::kMin) {
    if (b->count == 0) {
      b->acc1 = s.min_val;
      b->has_nan = s.has_nan;
    } else if (s.has_nan || b->has_nan) {
      b->has_nan = true;
    } else if (s.min_val < b->acc1) {
      b->acc1 = s.min_val;
    }
    b->last_ts = s.last_ts;
    b->count += s.count;
  } else if constexpr (Agg == AggType::kMax) {
    if (b->count == 0) {
      b->acc1 = s.max_val;
      b->has_nan = s.has_nan;
    } else if (s.has_nan || b->has_nan) {
      b->has_nan = true;
    } else if (s.max_val > b->acc1) {
      b->acc1 = s.max_val;
    }
    b->last_ts = s.last_ts;
    b->count += s.count;
  } else if constexpr (Agg == AggType::kRange) {
    if (b->count == 0) {
      b->acc1 = s.min_val;
      b->acc2 = s.max_val;
      b->has_nan = s.has_nan;
    } else if (s.has_nan || b->has_nan) {
      b->has_nan = true;
    } else {
      if (s.min_val < b->acc1) b->acc1 = s.min_val;
      if (s.max_val > b->acc2) b->acc2 = s.max_val;
    }
    b->last_ts = s.last_ts;
    b->count += s.count;
  } else if constexpr (Agg == AggType::kCount) {
    b->last_ts = s.last_ts;
    b->count += s.count;
  } else if constexpr (Agg == AggType::kFirst) {
    if (b->count == 0) {
      b->acc1 = s.first_val;
    }
    b->last_ts = s.last_ts;
    b->count += s.count;
  } else if constexpr (Agg == AggType::kLast) {
    b->acc1 = s.last_val;
    b->last_ts = s.last_ts;
    b->count += s.count;
  }
}

template <AggType Agg>
inline double SimpleFinalize(const SimpleBucket& b) {
  if (b.count == 0) return EmptyBucketValue(Agg);
  if constexpr (Agg == AggType::kCount) {
    return static_cast<double>(b.count);
  } else if constexpr (Agg == AggType::kFirst || Agg == AggType::kLast) {
    return b.acc1;
  } else if constexpr (Agg == AggType::kAvg) {
    if (b.has_nan) return std::numeric_limits<double>::quiet_NaN();
    if (!std::isfinite(b.acc1)) return b.acc2;
    return b.acc1 / static_cast<double>(b.count);
  } else if constexpr (Agg == AggType::kSum) {
    if (b.has_nan) return std::numeric_limits<double>::quiet_NaN();
    return b.acc1;
  } else if constexpr (Agg == AggType::kMin || Agg == AggType::kMax) {
    if (b.has_nan) return std::numeric_limits<double>::quiet_NaN();
    return b.acc1;
  } else if constexpr (Agg == AggType::kRange) {
    if (b.has_nan) return std::numeric_limits<double>::quiet_NaN();
    return b.acc2 - b.acc1;
  }
  return 0.0;
}

// Finds the earliest sample in [eff_from, upper_ts] matching filters with unified LATEST overwrite.
bool FindFirstMatchingSample(const TimeSeries& ts, const RangeQueryOptions& opts, int64_t eff_from, int64_t upper_ts,
                             const Sample* latest_sample, Sample* out) {
  if (eff_from > upper_ts) return false;
  const bool has_latest =
      opts.latest && latest_sample && latest_sample->ts >= eff_from && latest_sample->ts <= upper_ts;
  bool latest_checked = false;

  auto check_latest = [&]() -> bool {
    if (!has_latest || latest_checked) return false;
    latest_checked = true;
    if (PassesTsFilter(latest_sample->ts, opts) && PassesValueFilter(latest_sample->val, opts)) {
      *out = *latest_sample;
      return true;
    }
    return false;
  };

  size_t start_idx = ts.FindFirstChunkCovering(eff_from);
  for (size_t i = start_idx; i < ts.ChunkCount(); i++) {
    const TsChunk* c = ts.ChunkAt(i);
    if (c->FirstTs() > upper_ts) break;
    if (c->LastTs() < eff_from) continue;

    if (has_latest && !latest_checked && latest_sample->ts < c->FirstTs()) {
      if (check_latest()) return true;
    }

    const Sample* raw = c->UncompressedData();
    if (raw) {
      size_t n = c->Count();
      auto it = std::lower_bound(raw, raw + n, eff_from, [](const Sample& s, int64_t t) { return s.ts < t; });
      for (; it != raw + n && it->ts <= upper_ts; ++it) {
        if (has_latest && !latest_checked && it->ts > latest_sample->ts) {
          if (check_latest()) return true;
        }
        double val = it->val;
        if (has_latest && !latest_checked && it->ts == latest_sample->ts) {
          val = latest_sample->val;
          latest_checked = true;
        }
        if (PassesTsFilter(it->ts, opts) && PassesValueFilter(val, opts)) {
          *out = Sample{it->ts, val};
          return true;
        }
      }
    } else {
      bool found = false;
      c->ForEachSample([&](int64_t s_ts, double val) -> bool {
        if (s_ts < eff_from) return true;
        if (s_ts > upper_ts) return false;
        if (has_latest && !latest_checked && s_ts > latest_sample->ts) {
          if (check_latest()) {
            found = true;
            return false;
          }
        }
        if (has_latest && !latest_checked && s_ts == latest_sample->ts) {
          val = latest_sample->val;
          latest_checked = true;
        }
        if (PassesTsFilter(s_ts, opts) && PassesValueFilter(val, opts)) {
          *out = Sample{s_ts, val};
          found = true;
          return false;
        }
        return true;
      });
      if (found) return true;
    }
  }
  return check_latest();
}

// Finds the latest sample in [eff_from, upper_ts] matching filters with unified LATEST overwrite.
bool FindLastMatchingSample(const TimeSeries& ts, const RangeQueryOptions& opts, int64_t eff_from, int64_t upper_ts,
                            const Sample* latest_sample, Sample* out) {
  if (eff_from > upper_ts) return false;
  const bool has_latest =
      opts.latest && latest_sample && latest_sample->ts >= eff_from && latest_sample->ts <= upper_ts;
  bool latest_checked = false;

  auto check_latest = [&]() -> bool {
    if (!has_latest || latest_checked) return false;
    latest_checked = true;
    if (PassesTsFilter(latest_sample->ts, opts) && PassesValueFilter(latest_sample->val, opts)) {
      *out = *latest_sample;
      return true;
    }
    return false;
  };

  if (ts.ChunkCount() == 0) {
    return check_latest();
  }

  size_t end_idx = ts.FindFirstChunkCovering(upper_ts);
  if (end_idx >= ts.ChunkCount()) {
    end_idx = ts.ChunkCount() - 1;
  } else if (ts.ChunkAt(end_idx)->FirstTs() > upper_ts) {
    if (end_idx == 0) return check_latest();
    end_idx--;
  }

  std::vector<Sample> buf;
  for (size_t idx = end_idx + 1; idx > 0; idx--) {
    const TsChunk* c = ts.ChunkAt(idx - 1);
    if (c->LastTs() < eff_from) break;
    if (c->FirstTs() > upper_ts) continue;

    if (has_latest && !latest_checked && latest_sample->ts > c->LastTs()) {
      if (check_latest()) return true;
    }

    const Sample* raw = c->UncompressedData();
    size_t n = c->Count();
    if (!raw) {
      if (!c->Decode(&buf)) continue;
      raw = buf.data();
      n = buf.size();
    }
    auto hi = std::upper_bound(raw, raw + n, upper_ts, [](int64_t t, const Sample& s) { return t < s.ts; });
    while (hi != raw) {
      --hi;
      if (hi->ts < eff_from) break;
      if (has_latest && !latest_checked && hi->ts < latest_sample->ts) {
        if (check_latest()) return true;
      }
      double val = hi->val;
      if (has_latest && !latest_checked && hi->ts == latest_sample->ts) {
        val = latest_sample->val;
        latest_checked = true;
      }
      if (PassesTsFilter(hi->ts, opts) && PassesValueFilter(val, opts)) {
        *out = Sample{hi->ts, val};
        return true;
      }
    }
  }
  return check_latest();
}

// Walk only the requested window using exact 128-bit bucket coordinates.
template <typename Bucket, typename ValueFn>
void EmitBuckets(const std::vector<Bucket>& buckets, const RangeQueryOptions& opts, int64_t align_ts,
                 std::vector<Sample>* out, std::vector<uint8_t>* out_is_missing, ValueFn value) {
  if (buckets.empty()) return;
  const __int128 dur = static_cast<__int128>(opts.bucket_duration);
  const __int128 first_exact = ComputeExactBucketStart(buckets.front().bucket_start, align_ts, opts.bucket_duration);
  const __int128 last_exact = ComputeExactBucketStart(buckets.back().bucket_start, align_ts, opts.bucket_duration);
  const __int128 steps_128 = (last_exact - first_exact) / dur;
  const uint64_t steps =
      (steps_128 > static_cast<__int128>(std::numeric_limits<uint64_t>::max()))
          ? std::numeric_limits<uint64_t>::max()
          : static_cast<uint64_t>(steps_128);
  const uint64_t limit = opts.has_count_limit ? opts.count_limit : std::numeric_limits<uint64_t>::max();
  // Reduction requires complete input, even when COUNT limits its output.
  if (opts.report_empty && opts.group_budget) {
    if (steps >= opts.group_budget->remaining) {
      opts.group_budget->exceeded = true;
      return;
    }
    opts.group_budget->remaining -= steps + 1;
  }
  // Preserve the documented sparse fallback for oversized ungrouped replies.
  const bool expand = opts.report_empty && (steps < kMaxExpandedBuckets || limit <= kMaxExpandedBuckets);
  const uint64_t max_items = expand ? (std::min(steps, kMaxExpandedBuckets) + 1) : buckets.size();
  const uint64_t n = std::min<uint64_t>(limit, max_items);
  out->reserve(n);
  if (out_is_missing) out_is_missing->reserve(n);

  size_t pos = opts.reverse ? buckets.size() : 0;
  for (uint64_t i = 0; i < n; ++i) {
    __int128 cur_exact;
    int64_t start;
    if (expand) {
      cur_exact = opts.reverse ? (last_exact - static_cast<__int128>(i) * dur)
                               : (first_exact + static_cast<__int128>(i) * dur);
      start = ClampToInt64(cur_exact);
      if (opts.reverse) {
        while (pos > 0 && buckets[pos - 1].bucket_start >= start) --pos;
      } else {
        while (pos < buckets.size() && buckets[pos].bucket_start < start) ++pos;
      }
    } else {
      pos = opts.reverse ? buckets.size() - 1 - i : i;
      start = buckets[pos].bucket_start;
      cur_exact = ComputeExactBucketStart(start, align_ts, opts.bucket_duration);
    }
    const bool present = pos < buckets.size() && buckets[pos].bucket_start == start;
    const auto* prev = pos ? &buckets[pos - 1] : nullptr;
    const size_t next_pos = pos + (present ? 1 : 0);
    const auto* next = next_pos < buckets.size() ? &buckets[next_pos] : nullptr;
    bool is_missing = false;
    double v = value(cur_exact, start, present ? &buckets[pos] : nullptr, prev, next, &is_missing);
    out->push_back({ComputeBucketTimestamp(cur_exact, opts.bucket_duration, opts.bucket_ts_align), v});
    if (out_is_missing) out_is_missing->push_back(is_missing ? 1 : 0);
  }
}

void AccumulateSingleBucket(const TimeSeries& ts, const RangeQueryOptions& opts, int64_t eff_from,
                            __int128 b_exact, const Sample* latest_sample, BucketAccumulator* acc) {
  const int64_t dur = opts.bucket_duration;
  const int64_t b_start = ClampToInt64(b_exact);
  const __int128 exact_end = b_exact + static_cast<__int128>(dur);
  const int64_t b_end = ClampToInt64(exact_end);
  const int64_t lo_ts = std::max(eff_from, b_start);
  const int64_t hi_ts = std::min(opts.to_ts, ClampToInt64(exact_end - 1));
  acc->Reset(b_start, b_end);
  if (lo_ts > hi_ts) return;

  const bool has_latest =
      opts.latest && latest_sample && latest_sample->ts >= lo_ts && latest_sample->ts <= hi_ts;
  bool latest_done = false;
  const bool can_use_summary =
      !opts.has_filter_by_ts && !opts.has_filter_by_value && opts.agg_type != AggType::kTwa;

  auto feed_latest = [&]() {
    if (!has_latest || latest_done) return;
    latest_done = true;
    if (PassesTsFilter(latest_sample->ts, opts) && PassesValueFilter(latest_sample->val, opts)) {
      acc->AddSample(latest_sample->ts, latest_sample->val);
    }
  };

  std::vector<Sample> buf;
  size_t start_idx = ts.FindFirstChunkCovering(lo_ts);
  for (size_t i = start_idx; i < ts.ChunkCount(); i++) {
    const TsChunk* c = ts.ChunkAt(i);
    if (c->FirstTs() > hi_ts) break;
    if (c->LastTs() < lo_ts) continue;

    if (has_latest && !latest_done && latest_sample->ts < c->FirstTs()) {
      feed_latest();
    }

    const bool chunk_contains_latest =
        has_latest && !latest_done && c->FirstTs() <= latest_sample->ts && latest_sample->ts <= c->LastTs();

    if (can_use_summary && !chunk_contains_latest && c->FirstTs() >= lo_ts && c->LastTs() <= hi_ts) {
      acc->MergeSummary(c->Summary());
      continue;
    }

    const Sample* raw = c->UncompressedData();
    if (raw) {
      size_t n = c->Count();
      auto lo = (c->FirstTs() >= lo_ts)
                    ? raw
                    : std::lower_bound(raw, raw + n, lo_ts, [](const Sample& s, int64_t t) { return s.ts < t; });
      auto hi = (c->LastTs() <= hi_ts)
                    ? (raw + n)
                    : std::upper_bound(lo, raw + n, hi_ts, [](int64_t t, const Sample& s) { return t < s.ts; });
      for (auto it = lo; it != hi; ++it) {
        if (has_latest && !latest_done && it->ts > latest_sample->ts) feed_latest();
        double val = it->val;
        if (has_latest && !latest_done && it->ts == latest_sample->ts) {
          val = latest_sample->val;
          latest_done = true;
        }
        if (PassesTsFilter(it->ts, opts) && PassesValueFilter(val, opts)) {
          acc->AddSample(it->ts, val);
        }
      }
    } else {
      c->ForEachSample([&](int64_t s_ts, double val) -> bool {
        if (s_ts < lo_ts) return true;
        if (s_ts > hi_ts) return false;
        if (has_latest && !latest_done && s_ts > latest_sample->ts) feed_latest();
        if (has_latest && !latest_done && s_ts == latest_sample->ts) {
          val = latest_sample->val;
          latest_done = true;
        }
        if (PassesTsFilter(s_ts, opts) && PassesValueFilter(val, opts)) {
          acc->AddSample(s_ts, val);
        }
        return true;
      });
    }
  }
  feed_latest();
}

void ExecuteBoundedReverseAgg(const TimeSeries& ts, const RangeQueryOptions& opts, int64_t eff_from, int64_t align_ts,
                              const Sample* latest_sample, std::vector<Sample>* out,
                              std::vector<uint8_t>* out_is_missing) {
  const int64_t dur = opts.bucket_duration;
  const uint64_t limit = opts.count_limit;
  const bool need_prev =
      (opts.agg_type == AggType::kTwa) || (opts.report_empty && opts.agg_type == AggType::kLast);

  std::vector<BucketAccumulator> rev_buckets;
  rev_buckets.reserve(std::min<uint64_t>(limit + 2, 1024));

  int64_t cursor_hi = opts.to_ts;
  bool have_last = false;
  __int128 last_exact = 0;

  while (cursor_hi >= eff_from) {
    Sample s{};
    if (!FindLastMatchingSample(ts, opts, eff_from, cursor_hi, latest_sample, &s)) break;

    const __int128 b_exact = ComputeExactBucketStart(s.ts, align_ts, dur);
    const int64_t b_start = ClampToInt64(b_exact);
    const int64_t b_end = ClampToInt64(b_exact + static_cast<__int128>(dur));
    if (!have_last) {
      have_last = true;
      last_exact = b_exact;
    }

    bool past_window = false;
    if (!opts.report_empty) {
      past_window = (rev_buckets.size() >= limit);
    } else {
      const __int128 span_steps = (last_exact - b_exact) / static_cast<__int128>(dur);
      past_window = (span_steps >= static_cast<__int128>(limit));
    }

    if (past_window) {
      // Only the latest sample in this preceding bucket is needed (for TWA/LAST prev and EMPTY span).
      BucketAccumulator prev_acc;
      prev_acc.Reset(b_start, b_end);
      prev_acc.AddSample(s.ts, s.val);
      rev_buckets.push_back(prev_acc);
      break;
    }

    BucketAccumulator acc;
    AccumulateSingleBucket(ts, opts, eff_from, b_exact, latest_sample, &acc);
    if (acc.count > 0) {
      rev_buckets.push_back(acc);
    }

    if (!opts.report_empty && !need_prev && rev_buckets.size() >= limit) {
      break;
    }
    if (b_start <= eff_from || b_start == std::numeric_limits<int64_t>::min()) {
      break;
    }
    cursor_hi = b_start - 1;
  }

  std::reverse(rev_buckets.begin(), rev_buckets.end());

  EmitBuckets(rev_buckets, opts, align_ts, out, out_is_missing,
              [&](__int128 cur_exact, int64_t start, const BucketAccumulator* cur, const BucketAccumulator* prev,
                  const BucketAccumulator* next, bool* is_missing) {
                if (!cur) {
                  if (opts.agg_type == AggType::kLast && prev) {
                    *is_missing = false;
                    return prev->last_val;
                  }
                  if (opts.agg_type == AggType::kTwa && prev && next) {
                    *is_missing = false;
                    auto interpolate = [&](int64_t t) {
                      return LinearInterp(prev->last_ts, prev->last_val, next->first_ts, next->first_val, t);
                    };
                    return 0.5 * interpolate(start) +
                           0.5 * interpolate(ClampToInt64(cur_exact + static_cast<__int128>(dur)));
                  }
                  *is_missing = AggEmptyBucketIsMissing(opts.agg_type);
                  return EmptyBucketValue(opts.agg_type);
                }
                *is_missing = false;
                if (opts.agg_type != AggType::kTwa) return cur->Finalize(opts.agg_type);
                Sample before{}, after{};
                if (prev) before = {prev->last_ts, prev->last_val};
                if (next) after = {next->first_ts, next->first_val};
                return cur->Finalize(opts.agg_type, prev ? &before : nullptr, next ? &after : nullptr);
              });
}

template <AggType Agg>
void ExecuteSimpleAggRange(const TimeSeries& ts, const RangeQueryOptions& opts, int64_t eff_from, int64_t align_ts,
                           const Sample* latest_sample, std::vector<Sample>* out,
                           std::vector<uint8_t>* out_is_missing) {
  const int64_t dur = opts.bucket_duration;
  const bool has_latest =
      opts.latest && latest_sample && latest_sample->ts >= eff_from && latest_sample->ts <= opts.to_ts;
  bool latest_consumed = !has_latest;

  const bool can_early_stop =
      opts.has_count_limit && !opts.reverse && !opts.group_budget &&
      (!opts.report_empty || opts.count_limit <= kMaxExpandedBuckets);
  const uint64_t limit = opts.count_limit;
  bool stopped = false;

  std::vector<SimpleBucket> buckets;
  if (can_early_stop) {
    buckets.reserve(std::min<uint64_t>(limit + 2, 1024));
  }

  SimpleBucket* cur = nullptr;
  int64_t cur_end = std::numeric_limits<int64_t>::min();
  __int128 first_exact = 0;

  auto advance_bucket = [&](int64_t sample_ts) -> SimpleBucket* {
    int64_t b_start;
    int64_t b_end;
    if (cur && cur_end < std::numeric_limits<int64_t>::max() &&
        sample_ts >= cur_end && sample_ts < ComputeBucketEnd(cur_end, align_ts, dur)) {
      b_start = cur_end;
      b_end = ComputeBucketEnd(cur_end, align_ts, dur);
    } else {
      b_start = ComputeBucketStart(sample_ts, align_ts, dur);
      b_end = ComputeBucketEnd(sample_ts, align_ts, dur);
    }
    if (!buckets.empty() && buckets.back().bucket_start == b_start) {
      cur = &buckets.back();
      cur_end = cur->bucket_end;
      return cur;
    }
    if (can_early_stop && !buckets.empty()) {
      if (!opts.report_empty) {
        if (buckets.size() >= limit) {
          stopped = true;
          return nullptr;
        }
      } else {
        const __int128 b_exact = ComputeExactBucketStart(b_start, align_ts, dur);
        if ((b_exact - first_exact) / static_cast<__int128>(dur) >= static_cast<__int128>(limit)) {
          // Record a single marker bucket past the COUNT window so EmitBuckets expands to `limit`.
          SimpleBucket nb;
          nb.bucket_start = b_start;
          nb.bucket_end = b_end;
          buckets.push_back(nb);
          cur = &buckets.back();
          cur_end = cur->bucket_end;
          stopped = true;
          return cur;
        }
      }
    }
    if (buckets.empty()) {
      first_exact = ComputeExactBucketStart(b_start, align_ts, dur);
    }
    SimpleBucket nb;
    nb.bucket_start = b_start;
    nb.bucket_end = b_end;
    buckets.push_back(nb);
    cur = &buckets.back();
    cur_end = cur->bucket_end;
    return cur;
  };

  auto feed_sample = [&](int64_t s_ts, double val) -> bool {
    if (stopped) return false;
    if (!cur || (s_ts >= cur_end && cur_end < std::numeric_limits<int64_t>::max()) ||
        (cur_end == std::numeric_limits<int64_t>::max() && ComputeBucketStart(s_ts, align_ts, dur) != cur->bucket_start)) {
      if (!advance_bucket(s_ts)) return false;
    }
    SimpleAddSample<Agg>(cur, s_ts, val);
    return !stopped;
  };

  auto flush_latest_before = [&](int64_t next_ts) -> bool {
    if (!latest_consumed && latest_sample->ts < next_ts) {
      latest_consumed = true;
      return feed_sample(latest_sample->ts, latest_sample->val);
    }
    return !stopped;
  };

  size_t start_idx = ts.FindFirstChunkCovering(eff_from);
  for (size_t i = start_idx; i < ts.ChunkCount() && !stopped; i++) {
    const TsChunk* c = ts.ChunkAt(i);
    if (c->FirstTs() > opts.to_ts) break;
    if (c->LastTs() < eff_from) continue;

    if (!flush_latest_before(c->FirstTs())) break;

    const bool chunk_contains_latest =
        !latest_consumed && c->FirstTs() <= latest_sample->ts && latest_sample->ts <= c->LastTs();

    // O(1) ChunkSummary fast-path when entire chunk falls strictly inside a single bucket
    // and within [eff_from, opts.to_ts], and does not overlap latest_sample.
    if (!chunk_contains_latest && c->FirstTs() >= eff_from && c->LastTs() <= opts.to_ts) {
      int64_t b_first = ComputeBucketStart(c->FirstTs(), align_ts, dur);
      int64_t b_last = ComputeBucketStart(c->LastTs(), align_ts, dur);
      if (b_first == b_last) {
        SimpleBucket* b = (!cur || cur->bucket_start != b_first) ? advance_bucket(c->FirstTs()) : cur;
        if (!b) break;
        SimpleMergeSummary<Agg>(b, c->Summary());
        if (stopped) break;
        continue;
      }
    }

    const Sample* raw = c->UncompressedData();
    if (raw) {
      size_t n = c->Count();
      auto lo = (c->FirstTs() >= eff_from)
                    ? raw
                    : std::lower_bound(raw, raw + n, eff_from,
                                       [](const Sample& s, int64_t t) { return s.ts < t; });
      auto hi = (c->LastTs() <= opts.to_ts)
                    ? (raw + n)
                    : std::upper_bound(lo, raw + n, opts.to_ts,
                                       [](int64_t t, const Sample& s) { return t < s.ts; });
      const size_t length = static_cast<size_t>(hi - lo);
      if (!chunk_contains_latest && CanUseSimdSliceReduce(Agg) && length >= 16 &&
          ComputeBucketStart(lo->ts, align_ts, dur) == ComputeBucketStart((hi - 1)->ts, align_ts, dur)) {
        SimpleBucket* b = advance_bucket(lo->ts);
        if (!b) break;
        const auto sr = ReduceSamplesSimd(lo, length);
        ChunkSummary summary{};
        summary.last_ts = (hi - 1)->ts;
        summary.count = sr.count;
        summary.has_nan = sr.has_nan;
        summary.min_val = sr.min_val;
        summary.max_val = sr.max_val;
        summary.sum = sr.sum;
        summary.mean = sr.mean;
        SimpleMergeSummary<Agg>(b, summary);
        if (stopped) break;
        continue;
      }
      for (auto it = lo; it != hi && !stopped; ++it) {
        if (!flush_latest_before(it->ts)) break;
        double val = it->val;
        if (!latest_consumed && it->ts == latest_sample->ts) {
          val = latest_sample->val;
          latest_consumed = true;
        }
        if (!feed_sample(it->ts, val)) break;
      }
    } else {
      const bool need_lo_check = (c->FirstTs() < eff_from);
      const bool need_hi_check = (c->LastTs() > opts.to_ts);
      if (!need_lo_check && !need_hi_check && !chunk_contains_latest && !can_early_stop) {
        c->ForEachSample([&](int64_t s_ts, double val) {
          if (!cur || (s_ts >= cur_end && cur_end < std::numeric_limits<int64_t>::max()) ||
              (cur_end == std::numeric_limits<int64_t>::max() &&
               ComputeBucketStart(s_ts, align_ts, dur) != cur->bucket_start)) {
            advance_bucket(s_ts);
          }
          SimpleAddSample<Agg>(cur, s_ts, val);
        });
      } else {
        c->ForEachSample([&](int64_t s_ts, double val) -> bool {
          if (s_ts < eff_from) return true;
          if (s_ts > opts.to_ts) return false;
          if (!flush_latest_before(s_ts)) return false;
          if (!latest_consumed && s_ts == latest_sample->ts) {
            val = latest_sample->val;
            latest_consumed = true;
          }
          return feed_sample(s_ts, val);
        });
      }
    }
  }

  if (!stopped && !latest_consumed) {
    latest_consumed = true;
    feed_sample(latest_sample->ts, latest_sample->val);
  }

  EmitBuckets(buckets, opts, align_ts, out, out_is_missing,
              [](__int128, int64_t, const SimpleBucket* cur_b, const SimpleBucket* prev, const SimpleBucket*,
                 bool* is_missing) {
                if (cur_b) {
                  *is_missing = false;
                  return SimpleFinalize<Agg>(*cur_b);
                }
                if constexpr (Agg == AggType::kLast) {
                  if (prev) {
                    *is_missing = false;
                    return SimpleFinalize<Agg>(*prev);
                  }
                }
                *is_missing = AggEmptyBucketIsMissing(Agg);
                return EmptyBucketValue(Agg);
              });
}

}  // namespace

void BucketAccumulator::Reset(int64_t b_start, int64_t b_end) {
  bucket_start = b_start;
  bucket_end = b_end;
  first_ts = 0;
  last_ts = 0;
  first_val = 0.0;
  last_val = 0.0;
  min_val = 0.0;
  max_val = 0.0;
  sum = 0.0;
  mean = 0.0;
  m2 = 0.0;
  m2_scale = 1.0;
  twa_area = 0.0;
  twa_start_ts = 0;
  twa_end_ts = 0;
  count = 0;
  has_nan = false;
}

void BucketAccumulator::AddSample(int64_t ts, double val) {
  if (count == 0) {
    first_ts = ts;
    first_val = val;
    last_ts = ts;
    last_val = val;
    min_val = val;
    max_val = val;
    sum = val;
    mean = val;
    m2 = 0.0;
    m2_scale = 1.0;
    twa_area = 0.0;
    twa_start_ts = ts;
    twa_end_ts = ts;
    has_nan = std::isnan(val);
    count = 1;
    return;
  }

  if (std::isnan(val) || has_nan) {
    has_nan = true;
    sum = std::numeric_limits<double>::quiet_NaN();
    mean = std::numeric_limits<double>::quiet_NaN();
    m2 = std::numeric_limits<double>::quiet_NaN();
  } else {
    if (val < min_val) min_val = val;
    if (val > max_val) max_val = val;
    sum += val;
    WelfordUpdate(mean, m2, m2_scale, count, val);
  }

  if (ts < first_ts) {
    first_ts = ts;
    first_val = val;
  }
  if (ts > last_ts) {
    double prev_dt = DiffTsToDouble(twa_end_ts, twa_start_ts);
    double seg_dt = DiffTsToDouble(ts, last_ts);
    double seg_mid = 0.5 * last_val + 0.5 * val;
    twa_area = CombineWeightedMean(twa_area, prev_dt, seg_mid, seg_dt);
    twa_end_ts = ts;
    last_ts = ts;
    last_val = val;
  } else if (ts == last_ts) {
    last_val = val;
  }
  count++;
}

void BucketAccumulator::MergeSummary(const ChunkSummary& s) {
  if (s.count == 0) return;
  if (count == 0) {
    first_ts = s.first_ts;
    first_val = s.first_val;
    last_ts = s.last_ts;
    last_val = s.last_val;
    min_val = s.min_val;
    max_val = s.max_val;
    sum = s.sum;
    mean = s.mean;
    m2 = s.m2;
    m2_scale = s.m2_scale;
    count = s.count;
    has_nan = s.has_nan;
    return;
  }

  if (s.has_nan || has_nan) {
    has_nan = true;
    sum = std::numeric_limits<double>::quiet_NaN();
    mean = std::numeric_limits<double>::quiet_NaN();
    m2 = std::numeric_limits<double>::quiet_NaN();
  } else {
    ChanMerge(mean, m2, m2_scale, count, s.mean, s.m2, s.m2_scale, s.count);
    sum += s.sum;
    if (s.min_val < min_val) min_val = s.min_val;
    if (s.max_val > max_val) max_val = s.max_val;
  }
  if (s.first_ts < first_ts) {
    first_ts = s.first_ts;
    first_val = s.first_val;
  }
  if (s.last_ts >= last_ts) {
    last_ts = s.last_ts;
    last_val = s.last_val;
  }
  count += s.count;
}

double BucketAccumulator::Finalize(AggType agg, const Sample* prev_before_bucket,
                                   const Sample* next_after_bucket) const {
  if (count == 0) return EmptyBucketValue(agg);
  if (has_nan && agg != AggType::kCount && agg != AggType::kFirst && agg != AggType::kLast) {
    return std::numeric_limits<double>::quiet_NaN();
  }

  switch (agg) {
    case AggType::kAvg: return !std::isfinite(sum) ? mean : (sum / static_cast<double>(count));
    case AggType::kSum: return sum;
    case AggType::kMin: return min_val;
    case AggType::kMax: return max_val;
    case AggType::kRange: return max_val - min_val;
    case AggType::kCount: return static_cast<double>(count);
    case AggType::kFirst: return first_val;
    case AggType::kLast: return last_val;
    case AggType::kVarP: {
      double v = m2 / static_cast<double>(count);
      if (std::isnan(v)) return std::numeric_limits<double>::quiet_NaN();
      if (v < 0.0) v = 0.0;
      if (m2_scale == 1.0) return v;
      double sd = std::sqrt(v) * m2_scale;
      return sd * sd;
    }
    case AggType::kStdP: {
      double v = m2 / static_cast<double>(count);
      if (std::isnan(v)) return std::numeric_limits<double>::quiet_NaN();
      return std::sqrt(v < 0.0 ? 0.0 : v) * m2_scale;
    }
    case AggType::kVarS: {
      if (count <= 1) return 0.0;
      double v = m2 / static_cast<double>(count - 1);
      if (std::isnan(v)) return std::numeric_limits<double>::quiet_NaN();
      if (v < 0.0) v = 0.0;
      if (m2_scale == 1.0) return v;
      double sd = std::sqrt(v) * m2_scale;
      return sd * sd;
    }
    case AggType::kStdS: {
      if (count <= 1) return 0.0;
      double v = m2 / static_cast<double>(count - 1);
      if (std::isnan(v)) return std::numeric_limits<double>::quiet_NaN();
      return std::sqrt(v < 0.0 ? 0.0 : v) * m2_scale;
    }
    case AggType::kTwa: {
      double cur_mean = twa_area;
      double cur_dt = DiffTsToDouble(twa_end_ts, twa_start_ts);
      int64_t span_start = twa_start_ts;
      int64_t span_end = twa_end_ts;

      if (prev_before_bucket && prev_before_bucket->ts < bucket_start && first_ts > bucket_start) {
        double v_start =
            LinearInterp(prev_before_bucket->ts, prev_before_bucket->val, first_ts, first_val, bucket_start);
        double seg_dt = DiffTsToDouble(first_ts, bucket_start);
        double seg_mid = 0.5 * v_start + 0.5 * first_val;
        cur_mean = CombineWeightedMean(cur_mean, cur_dt, seg_mid, seg_dt);
        cur_dt += seg_dt;
        span_start = bucket_start;
      }
      if (next_after_bucket && next_after_bucket->ts >= bucket_end && last_ts < bucket_end) {
        double v_end = LinearInterp(last_ts, last_val, next_after_bucket->ts, next_after_bucket->val, bucket_end);
        double seg_dt = DiffTsToDouble(bucket_end, last_ts);
        double seg_mid = 0.5 * last_val + 0.5 * v_end;
        cur_mean = CombineWeightedMean(cur_mean, cur_dt, seg_mid, seg_dt);
        cur_dt += seg_dt;
        span_end = bucket_end;
      }
      if (span_end <= span_start) return first_val;
      return cur_mean;
    }
    default: return last_val;
  }
}

bool CheckGroupExpansionBudget(const TimeSeries& ts, const RangeQueryOptions& opts, const Sample* latest_sample) {
  if (!opts.report_empty || !opts.group_budget || opts.agg_type == AggType::kNone || opts.bucket_duration <= 0) {
    return true;
  }
  if (opts.from_ts > opts.to_ts) return true;
  int64_t eff_from = opts.from_ts;
  int64_t min_valid_ts = ts.MinValidTimestamp();
  if (ts.RetentionMs() > 0 && eff_from < min_valid_ts) eff_from = min_valid_ts;
  if (eff_from > opts.to_ts) return true;

  Sample first_s{}, last_s{};
  if (!FindFirstMatchingSample(ts, opts, eff_from, opts.to_ts, latest_sample, &first_s)) return true;
  if (!FindLastMatchingSample(ts, opts, eff_from, opts.to_ts, latest_sample, &last_s)) return true;

  const int64_t align_ts = ResolveAlignTs(opts);
  const __int128 first_exact = ComputeExactBucketStart(first_s.ts, align_ts, opts.bucket_duration);
  const __int128 last_exact = ComputeExactBucketStart(last_s.ts, align_ts, opts.bucket_duration);
  const __int128 steps_128 = (last_exact - first_exact) / static_cast<__int128>(opts.bucket_duration);
  const uint64_t steps =
      (steps_128 > static_cast<__int128>(std::numeric_limits<uint64_t>::max()))
          ? std::numeric_limits<uint64_t>::max()
          : static_cast<uint64_t>(steps_128);
  if (steps >= opts.group_budget->remaining) {
    opts.group_budget->exceeded = true;
    return false;
  }
  opts.group_budget->remaining -= steps + 1;
  return true;
}

void ExecuteRangeQuery(const TimeSeries& ts, const RangeQueryOptions& opts, const Sample* latest_sample,
                       std::vector<Sample>* out, std::vector<uint8_t>* out_is_missing) {
  out->clear();
  if (out_is_missing) out_is_missing->clear();
  if (opts.from_ts > opts.to_ts) return;
  if (opts.has_count_limit && opts.count_limit == 0) return;

  int64_t eff_from = opts.from_ts;
  int64_t min_valid_ts = ts.MinValidTimestamp();
  if (ts.RetentionMs() > 0 && eff_from < min_valid_ts) {
    eff_from = min_valid_ts;
  }
  if (eff_from > opts.to_ts) return;

  // Fast path: non-aggregated raw range scan with unified LATEST overwrite semantics.
  if (opts.agg_type == AggType::kNone || opts.bucket_duration <= 0) {
    const bool has_latest =
        opts.latest && latest_sample && latest_sample->ts >= eff_from && latest_sample->ts <= opts.to_ts;
    bool latest_consumed = !has_latest;

    auto emit_raw = [&](int64_t s_ts, double val) -> bool {
      if (PassesTsFilter(s_ts, opts) && PassesValueFilter(val, opts)) {
        out->push_back(Sample{s_ts, val});
        if (out_is_missing) out_is_missing->push_back(0);
        if (opts.has_count_limit && out->size() >= opts.count_limit) return false;
      }
      return true;
    };

    if (opts.reverse) {
      std::vector<Sample> buf;
      if (ts.ChunkCount() == 0) {
        if (!latest_consumed) emit_raw(latest_sample->ts, latest_sample->val);
        return;
      }
      size_t end_idx = ts.FindFirstChunkCovering(opts.to_ts);
      if (end_idx >= ts.ChunkCount()) {
        end_idx = ts.ChunkCount() - 1;
      } else if (ts.ChunkAt(end_idx)->FirstTs() > opts.to_ts) {
        if (end_idx == 0) {
          if (!latest_consumed) emit_raw(latest_sample->ts, latest_sample->val);
          return;
        }
        end_idx--;
      }

      for (size_t idx = end_idx + 1; idx > 0; idx--) {
        const TsChunk* c = ts.ChunkAt(idx - 1);
        if (c->LastTs() < eff_from) break;
        if (c->FirstTs() > opts.to_ts) continue;

        if (!latest_consumed && latest_sample->ts > c->LastTs()) {
          latest_consumed = true;
          if (!emit_raw(latest_sample->ts, latest_sample->val)) return;
        }

        const Sample* raw = c->UncompressedData();
        size_t n = c->Count();
        if (!raw) {
          if (!c->Decode(&buf)) continue;
          raw = buf.data();
          n = buf.size();
        }
        auto hi = std::upper_bound(raw, raw + n, opts.to_ts, [](int64_t t, const Sample& s) { return t < s.ts; });
        while (hi != raw) {
          --hi;
          if (hi->ts < eff_from) break;
          if (!latest_consumed && hi->ts < latest_sample->ts) {
            latest_consumed = true;
            if (!emit_raw(latest_sample->ts, latest_sample->val)) return;
          }
          double val = hi->val;
          if (!latest_consumed && hi->ts == latest_sample->ts) {
            val = latest_sample->val;
            latest_consumed = true;
          }
          if (!emit_raw(hi->ts, val)) return;
        }
      }
      if (!latest_consumed) emit_raw(latest_sample->ts, latest_sample->val);
      return;
    }

    size_t start_idx = ts.FindFirstChunkCovering(eff_from);
    for (size_t i = start_idx; i < ts.ChunkCount(); i++) {
      const TsChunk* c = ts.ChunkAt(i);
      if (c->FirstTs() > opts.to_ts) break;
      if (c->LastTs() < eff_from) continue;

      if (!latest_consumed && latest_sample->ts < c->FirstTs()) {
        latest_consumed = true;
        if (!emit_raw(latest_sample->ts, latest_sample->val)) return;
      }

      const Sample* raw = c->UncompressedData();
      if (raw) {
        size_t n = c->Count();
        auto it = std::lower_bound(raw, raw + n, eff_from, [](const Sample& s, int64_t t) { return s.ts < t; });
        for (; it != raw + n && it->ts <= opts.to_ts; ++it) {
          if (!latest_consumed && it->ts > latest_sample->ts) {
            latest_consumed = true;
            if (!emit_raw(latest_sample->ts, latest_sample->val)) return;
          }
          double val = it->val;
          if (!latest_consumed && it->ts == latest_sample->ts) {
            val = latest_sample->val;
            latest_consumed = true;
          }
          if (!emit_raw(it->ts, val)) return;
        }
      } else {
        bool hit_limit = false;
        c->ForEachSample([&](int64_t s_ts, double val) -> bool {
          if (s_ts < eff_from) return true;
          if (s_ts > opts.to_ts) return false;
          if (!latest_consumed && s_ts > latest_sample->ts) {
            latest_consumed = true;
            if (!emit_raw(latest_sample->ts, latest_sample->val)) {
              hit_limit = true;
              return false;
            }
          }
          if (!latest_consumed && s_ts == latest_sample->ts) {
            val = latest_sample->val;
            latest_consumed = true;
          }
          if (!emit_raw(s_ts, val)) {
            hit_limit = true;
            return false;
          }
          return true;
        });
        if (hit_limit) return;
      }
    }
    if (!latest_consumed) emit_raw(latest_sample->ts, latest_sample->val);
    return;
  }

  // Aggregated query path
  const int64_t align_ts = ResolveAlignTs(opts);
  const int64_t dur = opts.bucket_duration;

  // Bounded reverse scan: starts from the last relevant chunk and allocates O(COUNT) memory.
  if (opts.reverse && opts.has_count_limit && !opts.group_budget && opts.count_limit <= kMaxExpandedBuckets) {
    ExecuteBoundedReverseAgg(ts, opts, eff_from, align_ts, latest_sample, out, out_is_missing);
    return;
  }

  const bool can_use_summary =
      !opts.has_filter_by_ts && !opts.has_filter_by_value && opts.agg_type != AggType::kTwa;

  // Specialized zero-materialization fast-path for simple aggregations without filters.
  if (can_use_summary && IsSimpleAgg(opts.agg_type)) {
    switch (opts.agg_type) {
      case AggType::kAvg:
        ExecuteSimpleAggRange<AggType::kAvg>(ts, opts, eff_from, align_ts, latest_sample, out, out_is_missing);
        return;
      case AggType::kSum:
        ExecuteSimpleAggRange<AggType::kSum>(ts, opts, eff_from, align_ts, latest_sample, out, out_is_missing);
        return;
      case AggType::kMin:
        ExecuteSimpleAggRange<AggType::kMin>(ts, opts, eff_from, align_ts, latest_sample, out, out_is_missing);
        return;
      case AggType::kMax:
        ExecuteSimpleAggRange<AggType::kMax>(ts, opts, eff_from, align_ts, latest_sample, out, out_is_missing);
        return;
      case AggType::kRange:
        ExecuteSimpleAggRange<AggType::kRange>(ts, opts, eff_from, align_ts, latest_sample, out, out_is_missing);
        return;
      case AggType::kCount:
        ExecuteSimpleAggRange<AggType::kCount>(ts, opts, eff_from, align_ts, latest_sample, out, out_is_missing);
        return;
      case AggType::kFirst:
        ExecuteSimpleAggRange<AggType::kFirst>(ts, opts, eff_from, align_ts, latest_sample, out, out_is_missing);
        return;
      case AggType::kLast:
        ExecuteSimpleAggRange<AggType::kLast>(ts, opts, eff_from, align_ts, latest_sample, out, out_is_missing);
        return;
      default:
        break;
    }
  }

  const bool has_latest =
      opts.latest && latest_sample && latest_sample->ts >= eff_from && latest_sample->ts <= opts.to_ts;
  bool latest_consumed = !has_latest;

  const bool can_early_stop =
      opts.has_count_limit && !opts.reverse && !opts.group_budget &&
      (!opts.report_empty || opts.count_limit <= kMaxExpandedBuckets);
  const uint64_t limit = opts.count_limit;
  const bool need_after = (opts.agg_type == AggType::kTwa);
  bool stopped = false;

  std::vector<BucketAccumulator> buckets;
  if (can_early_stop) {
    buckets.reserve(std::min<uint64_t>(limit + 2, 1024));
  }
  __int128 first_exact = 0;

  auto get_or_append_bucket = [&](int64_t sample_ts) -> BucketAccumulator* {
    const int64_t b_start = ComputeBucketStart(sample_ts, align_ts, dur);
    if (!buckets.empty() && buckets.back().bucket_start == b_start) {
      return &buckets.back();
    }
    if (can_early_stop && !buckets.empty()) {
      if (!opts.report_empty) {
        if (buckets.size() >= limit) {
          if (!need_after) {
            stopped = true;
            return nullptr;
          }
          // For TWA, record only the first sample of the next bucket as `after` endpoint, then stop.
          buckets.emplace_back();
          buckets.back().Reset(b_start, ComputeBucketEnd(sample_ts, align_ts, dur));
          stopped = true;
          return &buckets.back();
        }
      } else {
        const __int128 b_exact = ComputeExactBucketStart(b_start, align_ts, dur);
        if ((b_exact - first_exact) / static_cast<__int128>(dur) >= static_cast<__int128>(limit)) {
          buckets.emplace_back();
          buckets.back().Reset(b_start, ComputeBucketEnd(sample_ts, align_ts, dur));
          stopped = true;
          return &buckets.back();
        }
      }
    }
    if (buckets.empty()) {
      first_exact = ComputeExactBucketStart(b_start, align_ts, dur);
    }
    buckets.emplace_back();
    buckets.back().Reset(b_start, ComputeBucketEnd(sample_ts, align_ts, dur));
    return &buckets.back();
  };

  auto feed_sample = [&](int64_t s_ts, double val) -> bool {
    if (stopped) return false;
    if (!PassesTsFilter(s_ts, opts) || !PassesValueFilter(val, opts)) return true;
    BucketAccumulator* b = get_or_append_bucket(s_ts);
    if (!b) return false;
    b->AddSample(s_ts, val);
    return !stopped;
  };

  auto flush_latest_before = [&](int64_t next_ts) -> bool {
    if (!latest_consumed && latest_sample->ts < next_ts) {
      latest_consumed = true;
      return feed_sample(latest_sample->ts, latest_sample->val);
    }
    return !stopped;
  };

  size_t start_idx = ts.FindFirstChunkCovering(eff_from);
  for (size_t i = start_idx; i < ts.ChunkCount() && !stopped; i++) {
    const TsChunk* c = ts.ChunkAt(i);
    if (c->FirstTs() > opts.to_ts) break;
    if (c->LastTs() < eff_from) continue;

    if (!flush_latest_before(c->FirstTs())) break;

    const bool chunk_contains_latest =
        !latest_consumed && c->FirstTs() <= latest_sample->ts && latest_sample->ts <= c->LastTs();

    if (can_use_summary && !chunk_contains_latest && c->FirstTs() >= eff_from && c->LastTs() <= opts.to_ts) {
      int64_t b_first = ComputeBucketStart(c->FirstTs(), align_ts, dur);
      int64_t b_last = ComputeBucketStart(c->LastTs(), align_ts, dur);
      if (b_first == b_last) {
        BucketAccumulator* b = get_or_append_bucket(c->FirstTs());
        if (!b) break;
        b->MergeSummary(c->Summary());
        if (stopped) break;
        continue;
      }
    }

    const Sample* raw = c->UncompressedData();
    if (raw) {
      size_t n = c->Count();
      auto lo = std::lower_bound(raw, raw + n, eff_from, [](const Sample& s, int64_t t) { return s.ts < t; });
      auto hi = std::upper_bound(lo, raw + n, opts.to_ts, [](int64_t t, const Sample& s) { return t < s.ts; });
      for (auto it = lo; it != hi && !stopped; ++it) {
        if (!flush_latest_before(it->ts)) break;
        double val = it->val;
        if (!latest_consumed && it->ts == latest_sample->ts) {
          val = latest_sample->val;
          latest_consumed = true;
        }
        if (!feed_sample(it->ts, val)) break;
      }
    } else {
      c->ForEachSample([&](int64_t s_ts, double val) -> bool {
        if (s_ts < eff_from) return true;
        if (s_ts > opts.to_ts) return false;
        if (!flush_latest_before(s_ts)) return false;
        if (!latest_consumed && s_ts == latest_sample->ts) {
          val = latest_sample->val;
          latest_consumed = true;
        }
        return feed_sample(s_ts, val);
      });
    }
  }

  if (!stopped && !latest_consumed) {
    latest_consumed = true;
    feed_sample(latest_sample->ts, latest_sample->val);
  }

  EmitBuckets(buckets, opts, align_ts, out, out_is_missing,
              [&](__int128 cur_exact, int64_t start, const BucketAccumulator* cur, const BucketAccumulator* prev,
                  const BucketAccumulator* next, bool* is_missing) {
                if (!cur) {
                  if (opts.agg_type == AggType::kLast && prev) {
                    *is_missing = false;
                    return prev->last_val;
                  }
                  if (opts.agg_type == AggType::kTwa && prev && next) {
                    *is_missing = false;
                    auto interpolate = [&](int64_t t) {
                      return LinearInterp(prev->last_ts, prev->last_val, next->first_ts, next->first_val, t);
                    };
                    return 0.5 * interpolate(start) +
                           0.5 * interpolate(ClampToInt64(cur_exact + static_cast<__int128>(dur)));
                  }
                  *is_missing = AggEmptyBucketIsMissing(opts.agg_type);
                  return EmptyBucketValue(opts.agg_type);
                }
                *is_missing = false;
                if (opts.agg_type != AggType::kTwa) return cur->Finalize(opts.agg_type);
                Sample before{}, after{};
                if (prev) before = {prev->last_ts, prev->last_val};
                if (next) after = {next->first_ts, next->first_val};
                return cur->Finalize(opts.agg_type, prev ? &before : nullptr, next ? &after : nullptr);
              });
}

void ExecuteGroupByReduce(const std::vector<GroupReduceInput>& inputs, AggType reducer, bool reverse,
                          std::vector<GroupReduceOutput>* out) {
  out->clear();
  std::map<std::string, std::map<int64_t, BucketAccumulator>> groups;

  for (const auto& inp : inputs) {
    auto& ts_map = groups[inp.group_value];
    const bool has_flags = (inp.is_missing.size() == inp.samples.size());
    for (size_t i = 0; i < inp.samples.size(); ++i) {
      if (has_flags && inp.is_missing[i]) continue;
      const auto& s = inp.samples[i];
      auto it = ts_map.find(s.ts);
      if (it == ts_map.end()) {
        BucketAccumulator acc;
        acc.Reset(s.ts, s.ts);
        acc.AddSample(s.ts, s.val);
        ts_map.emplace(s.ts, acc);
      } else {
        it->second.AddSample(s.ts, s.val);
      }
    }
  }

  out->reserve(groups.size());
  for (const auto& gkv : groups) {
    GroupReduceOutput g;
    g.group_value = gkv.first;
    g.samples.reserve(gkv.second.size());
    for (const auto& tkv : gkv.second) {
      g.samples.push_back(Sample{tkv.first, tkv.second.Finalize(reducer)});
    }
    if (reverse) {
      std::reverse(g.samples.begin(), g.samples.end());
    }
    out->push_back(std::move(g));
  }
}

}  // namespace gemini_ts
