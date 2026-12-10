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

inline double DiffTsToDouble(int64_t hi, int64_t lo) {
  return static_cast<double>(static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo));
}

inline double LinearInterp(int64_t t0, double v0, int64_t t1, double v1, int64_t t) {
  if (t1 <= t0) return v0;
  double ratio = DiffTsToDouble(t, t0) / DiffTsToDouble(t1, t0);
  return v0 + (v1 - v0) * ratio;
}

inline int64_t ComputeBucketTimestamp(int64_t b_start, int64_t duration, BucketTsAlign align) {
  switch (align) {
    case BucketTsAlign::kStart: return b_start;
    case BucketTsAlign::kEnd: return ComputeBucketEnd(b_start, duration);
    case BucketTsAlign::kMid: return ComputeBucketEnd(b_start, duration / 2);
  }
  return b_start;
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

struct SimpleBucket {
  int64_t bucket_start = 0;
  int64_t bucket_end = 0;
  int64_t last_ts = 0;
  double acc1 = 0.0;  // sum / min / max / first / last
  double acc2 = 0.0;  // max (for kRange)
  uint64_t count = 0;
  bool has_nan = false;
};

template <AggType Agg>
inline void SimpleAddSample(SimpleBucket* b, int64_t ts, double val) {
  if constexpr (Agg == AggType::kAvg || Agg == AggType::kSum) {
    if (b->count == 0) {
      b->acc1 = val;
      b->has_nan = std::isnan(val);
    } else {
      b->acc1 += val;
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
  if constexpr (Agg == AggType::kAvg || Agg == AggType::kSum) {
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

template <AggType Agg>
void ExecuteSimpleAggRange(const TimeSeries& ts, const RangeQueryOptions& opts, int64_t eff_from, int64_t align_ts,
                           const Sample* latest_sample, std::vector<Sample>* out) {
  const int64_t dur = opts.bucket_duration;
  std::vector<SimpleBucket> buckets;

  // Incremental bucket cursor: avoids per-sample 64-bit integer division.
  SimpleBucket* cur = nullptr;
  int64_t cur_end = std::numeric_limits<int64_t>::min();

  auto advance_bucket = [&](int64_t sample_ts) -> SimpleBucket* {
    int64_t b_start;
    if (cur && cur->bucket_start != std::numeric_limits<int64_t>::min() &&
        sample_ts >= cur_end && sample_ts < ComputeBucketEnd(cur_end, dur)) {
      b_start = cur_end;
    } else {
      b_start = ComputeBucketStart(sample_ts, align_ts, dur);
    }
    if (!buckets.empty() && buckets.back().bucket_start == b_start) {
      cur = &buckets.back();
      cur_end = cur->bucket_end;
      return cur;
    }
    SimpleBucket nb;
    nb.bucket_start = b_start;
    nb.bucket_end = ComputeBucketEnd(b_start, dur);
    buckets.push_back(nb);
    cur = &buckets.back();
    cur_end = cur->bucket_end;
    return cur;
  };

  size_t start_idx = ts.FindFirstChunkCovering(eff_from);
  for (size_t i = start_idx; i < ts.ChunkCount(); i++) {
    const TsChunk* c = ts.ChunkAt(i);
    if (c->FirstTs() > opts.to_ts) break;
    if (c->LastTs() < eff_from) continue;

    // O(1) ChunkSummary fast-path when entire chunk falls strictly inside a single bucket
    // and within [eff_from, opts.to_ts].
    if (c->FirstTs() >= eff_from && c->LastTs() <= opts.to_ts) {
      int64_t b_first = (cur && c->FirstTs() >= cur->bucket_start && c->FirstTs() < cur_end)
                            ? cur->bucket_start
                            : ComputeBucketStart(c->FirstTs(), align_ts, dur);
      int64_t b_first_end = ComputeBucketEnd(b_first, dur);
      if (c->LastTs() < b_first_end) {
        if (!cur || cur->bucket_start != b_first) {
          if (!buckets.empty() && buckets.back().bucket_start == b_first) {
            cur = &buckets.back();
          } else {
            SimpleBucket nb;
            nb.bucket_start = b_first;
            nb.bucket_end = b_first_end;
            buckets.push_back(nb);
            cur = &buckets.back();
          }
          cur_end = cur->bucket_end;
        }
        SimpleMergeSummary<Agg>(cur, c->Summary());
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
      for (auto it = lo; it != hi; ++it) {
        if (!cur || it->ts >= cur_end) {
          advance_bucket(it->ts);
        }
        SimpleAddSample<Agg>(cur, it->ts, it->val);
      }
    } else {
      // Streaming Gorilla decode fused directly with specialized bucket accumulation.
      const bool need_lo_check = (c->FirstTs() < eff_from);
      const bool need_hi_check = (c->LastTs() > opts.to_ts);
      if (!need_lo_check && !need_hi_check) {
        c->ForEachSample([&](int64_t s_ts, double val) {
          if (!cur || s_ts >= cur_end) {
            advance_bucket(s_ts);
          }
          SimpleAddSample<Agg>(cur, s_ts, val);
        });
      } else {
        c->ForEachSample([&](int64_t s_ts, double val) -> bool {
          if (s_ts < eff_from) return true;
          if (s_ts > opts.to_ts) return false;
          if (!cur || s_ts >= cur_end) {
            advance_bucket(s_ts);
          }
          SimpleAddSample<Agg>(cur, s_ts, val);
          return true;
        });
      }
    }
  }

  if (opts.latest && latest_sample && latest_sample->ts >= eff_from && latest_sample->ts <= opts.to_ts) {
    int64_t b_start = ComputeBucketStart(latest_sample->ts, align_ts, dur);
    auto bit = std::lower_bound(buckets.begin(), buckets.end(), b_start,
                                [](const SimpleBucket& a, int64_t b) { return a.bucket_start < b; });
    if (bit == buckets.end() || bit->bucket_start != b_start) {
      SimpleBucket acc;
      acc.bucket_start = b_start;
      acc.bucket_end = ComputeBucketEnd(b_start, dur);
      SimpleAddSample<Agg>(&acc, latest_sample->ts, latest_sample->val);
      buckets.insert(bit, acc);
    } else if (latest_sample->ts > bit->last_ts) {
      SimpleAddSample<Agg>(&(*bit), latest_sample->ts, latest_sample->val);
    }
  }

  if (buckets.empty()) return;

  if (opts.report_empty) {
    int64_t first_b = buckets.front().bucket_start;
    int64_t last_b = buckets.back().bucket_start;
    static constexpr uint64_t kMaxEmptyBuckets = 1000000ULL;
    uint64_t span = static_cast<uint64_t>(last_b) - static_cast<uint64_t>(first_b);
    uint64_t steps = span / static_cast<uint64_t>(dur);
    if (steps >= kMaxEmptyBuckets) {
      out->reserve(buckets.size());
      for (const auto& acc : buckets) {
        out->push_back(Sample{ComputeBucketTimestamp(acc.bucket_start, dur, opts.bucket_ts_align),
                              SimpleFinalize<Agg>(acc)});
      }
    } else {
      out->reserve(static_cast<size_t>(steps + 1));
      size_t bi = 0;
      double empty_val = EmptyBucketValue(Agg);
      for (uint64_t k = 0; k <= steps; k++) {
        int64_t b = static_cast<int64_t>(static_cast<uint64_t>(first_b) + k * static_cast<uint64_t>(dur));
        int64_t out_ts = ComputeBucketTimestamp(b, dur, opts.bucket_ts_align);
        if (bi < buckets.size() && buckets[bi].bucket_start == b) {
          out->push_back(Sample{out_ts, SimpleFinalize<Agg>(buckets[bi])});
          bi++;
        } else {
          out->push_back(Sample{out_ts, empty_val});
        }
      }
    }
  } else {
    out->reserve(buckets.size());
    for (const auto& acc : buckets) {
      out->push_back(Sample{ComputeBucketTimestamp(acc.bucket_start, dur, opts.bucket_ts_align),
                            SimpleFinalize<Agg>(acc)});
    }
  }

  if (opts.reverse) {
    std::reverse(out->begin(), out->end());
  }
  if (opts.has_count_limit && out->size() > opts.count_limit) {
    out->resize(opts.count_limit);
  }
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
    double d1 = val - mean;
    mean += d1 / static_cast<double>(count + 1);
    double d2 = val - mean;
    m2 += d1 * d2;
  }

  if (ts < first_ts) {
    first_ts = ts;
    first_val = val;
  }
  if (ts > last_ts) {
    twa_area += 0.5 * (last_val + val) * DiffTsToDouble(ts, last_ts);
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
    // Chan's parallel variance/mean merge algorithm.
    double n_a = static_cast<double>(count);
    double n_b = static_cast<double>(s.count);
    double n_total = n_a + n_b;
    double delta = s.mean - mean;

    mean = mean + delta * (n_b / n_total);
    m2 = m2 + s.m2 + delta * delta * (n_a * n_b / n_total);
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
    case AggType::kAvg: return std::isinf(sum) && std::isfinite(mean) ? mean : (sum / static_cast<double>(count));
    case AggType::kSum: return sum;
    case AggType::kMin: return min_val;
    case AggType::kMax: return max_val;
    case AggType::kRange: return max_val - min_val;
    case AggType::kCount: return static_cast<double>(count);
    case AggType::kFirst: return first_val;
    case AggType::kLast: return last_val;
    case AggType::kVarP: return m2 / static_cast<double>(count);
    case AggType::kStdP: {
      double v = m2 / static_cast<double>(count);
      if (std::isnan(v)) return std::numeric_limits<double>::quiet_NaN();
      return std::sqrt(v < 0.0 ? 0.0 : v);
    }
    case AggType::kVarS: return count > 1 ? (m2 / static_cast<double>(count - 1)) : 0.0;
    case AggType::kStdS: {
      if (count <= 1) return 0.0;
      double v = m2 / static_cast<double>(count - 1);
      if (std::isnan(v)) return std::numeric_limits<double>::quiet_NaN();
      return std::sqrt(v < 0.0 ? 0.0 : v);
    }
    case AggType::kTwa: {
      double area = twa_area;
      int64_t span_start = twa_start_ts;
      int64_t span_end = twa_end_ts;

      if (prev_before_bucket && prev_before_bucket->ts < bucket_start && first_ts > bucket_start) {
        double v_start =
            LinearInterp(prev_before_bucket->ts, prev_before_bucket->val, first_ts, first_val, bucket_start);
        area += 0.5 * (v_start + first_val) * DiffTsToDouble(first_ts, bucket_start);
        span_start = bucket_start;
      }
      if (next_after_bucket && next_after_bucket->ts >= bucket_end && last_ts < bucket_end) {
        double v_end = LinearInterp(last_ts, last_val, next_after_bucket->ts, next_after_bucket->val, bucket_end);
        area += 0.5 * (last_val + v_end) * DiffTsToDouble(bucket_end, last_ts);
        span_end = bucket_end;
      }
      if (span_end <= span_start) return first_val;
      return area / DiffTsToDouble(span_end, span_start);
    }
    default: return last_val;
  }
}

void ExecuteRangeQuery(const TimeSeries& ts, const RangeQueryOptions& opts, const Sample* latest_sample,
                       std::vector<Sample>* out) {
  out->clear();
  if (opts.from_ts > opts.to_ts) return;
  if (opts.has_count_limit && opts.count_limit == 0) return;

  int64_t eff_from = opts.from_ts;
  int64_t min_valid_ts = ts.MinValidTimestamp();
  if (ts.RetentionMs() > 0 && eff_from < min_valid_ts) {
    eff_from = min_valid_ts;
  }
  if (eff_from > opts.to_ts) return;

  // Fast path: non-aggregated raw range scan
  if (opts.agg_type == AggType::kNone || opts.bucket_duration <= 0) {
    std::vector<Sample> buf;
    if (opts.reverse) {
      // Reverse scan from the last chunk <= to_ts downwards for O(1) chunk TS.REVRANGE ... COUNT K.
      bool pushed_latest = false;
      if (opts.latest && latest_sample && latest_sample->ts >= eff_from && latest_sample->ts <= opts.to_ts) {
        if (ts.Empty() || latest_sample->ts > ts.LastTimestamp()) {
          if (PassesTsFilter(latest_sample->ts, opts) && PassesValueFilter(latest_sample->val, opts)) {
            out->push_back(*latest_sample);
            pushed_latest = true;
            if (opts.has_count_limit && out->size() >= opts.count_limit) return;
          }
        }
      }
      if (ts.ChunkCount() == 0) return;

      size_t end_idx = ts.FindFirstChunkCovering(opts.to_ts);
      if (end_idx >= ts.ChunkCount()) {
        end_idx = ts.ChunkCount() - 1;
      } else if (ts.ChunkAt(end_idx)->FirstTs() > opts.to_ts) {
        if (end_idx == 0) return;
        end_idx--;
      }

      for (size_t idx = end_idx + 1; idx > 0; idx--) {
        const TsChunk* c = ts.ChunkAt(idx - 1);
        if (c->LastTs() < eff_from) break;
        if (c->FirstTs() > opts.to_ts) continue;

        const Sample* raw = c->UncompressedData();
        size_t n = c->Count();
        if (!raw) {
          if (!c->Decode(&buf)) continue;
          raw = buf.data();
          n = buf.size();
        }
        auto hi = std::upper_bound(raw, raw + n, opts.to_ts,
                                   [](int64_t t, const Sample& s) { return t < s.ts; });
        while (hi != raw) {
          --hi;
          if (hi->ts < eff_from) break;
          if (pushed_latest && hi->ts == latest_sample->ts) continue;
          if (PassesTsFilter(hi->ts, opts) && PassesValueFilter(hi->val, opts)) {
            out->push_back(*hi);
            if (opts.has_count_limit && out->size() >= opts.count_limit) return;
          }
        }
      }
      return;
    }

    size_t start_idx = ts.FindFirstChunkCovering(eff_from);
    for (size_t i = start_idx; i < ts.ChunkCount(); i++) {
      const TsChunk* c = ts.ChunkAt(i);
      if (c->FirstTs() > opts.to_ts) break;
      if (c->LastTs() < eff_from) continue;

      const Sample* raw = c->UncompressedData();
      if (raw) {
        size_t n = c->Count();
        auto it = std::lower_bound(raw, raw + n, eff_from,
                                   [](const Sample& s, int64_t t) { return s.ts < t; });
        for (; it != raw + n && it->ts <= opts.to_ts; ++it) {
          if (PassesTsFilter(it->ts, opts) && PassesValueFilter(it->val, opts)) {
            out->push_back(*it);
            if (opts.has_count_limit && out->size() >= opts.count_limit) {
              return;
            }
          }
        }
      } else {
        bool hit_limit = false;
        c->ForEachSample([&](int64_t s_ts, double val) -> bool {
          if (s_ts < eff_from) return true;
          if (s_ts > opts.to_ts) return false;
          if (PassesTsFilter(s_ts, opts) && PassesValueFilter(val, opts)) {
            out->push_back(Sample{s_ts, val});
            if (opts.has_count_limit && out->size() >= opts.count_limit) {
              hit_limit = true;
              return false;
            }
          }
          return true;
        });
        if (hit_limit) return;
      }
    }

    if (opts.latest && latest_sample && latest_sample->ts >= eff_from && latest_sample->ts <= opts.to_ts) {
      if (out->empty() || latest_sample->ts > out->back().ts) {
        if (PassesTsFilter(latest_sample->ts, opts) && PassesValueFilter(latest_sample->val, opts)) {
          if (!opts.has_count_limit || out->size() < opts.count_limit) {
            out->push_back(*latest_sample);
          }
        }
      }
    }
    return;
  }

  // Aggregated query path
  int64_t align_ts = opts.align_ts;
  if (opts.align_mode == AlignMode::kStart) {
    align_ts = opts.from_ts;
  } else if (opts.align_mode == AlignMode::kEnd) {
    align_ts = opts.to_ts;
  }

  const int64_t dur = opts.bucket_duration;
  const bool can_use_summary =
      !opts.has_filter_by_ts && !opts.has_filter_by_value && opts.agg_type != AggType::kTwa;

  // Specialized zero-materialization fast-path for simple aggregations without filters.
  if (can_use_summary && IsSimpleAgg(opts.agg_type)) {
    switch (opts.agg_type) {
      case AggType::kAvg:
        ExecuteSimpleAggRange<AggType::kAvg>(ts, opts, eff_from, align_ts, latest_sample, out);
        return;
      case AggType::kSum:
        ExecuteSimpleAggRange<AggType::kSum>(ts, opts, eff_from, align_ts, latest_sample, out);
        return;
      case AggType::kMin:
        ExecuteSimpleAggRange<AggType::kMin>(ts, opts, eff_from, align_ts, latest_sample, out);
        return;
      case AggType::kMax:
        ExecuteSimpleAggRange<AggType::kMax>(ts, opts, eff_from, align_ts, latest_sample, out);
        return;
      case AggType::kRange:
        ExecuteSimpleAggRange<AggType::kRange>(ts, opts, eff_from, align_ts, latest_sample, out);
        return;
      case AggType::kCount:
        ExecuteSimpleAggRange<AggType::kCount>(ts, opts, eff_from, align_ts, latest_sample, out);
        return;
      case AggType::kFirst:
        ExecuteSimpleAggRange<AggType::kFirst>(ts, opts, eff_from, align_ts, latest_sample, out);
        return;
      case AggType::kLast:
        ExecuteSimpleAggRange<AggType::kLast>(ts, opts, eff_from, align_ts, latest_sample, out);
        return;
      default:
        break;
    }
  }

  // Flat sorted bucket vector: samples arrive strictly increasing, so lookups are O(1) tail checks.
  std::vector<BucketAccumulator> buckets;
  std::vector<Sample> all_samples_for_twa;
  std::vector<Sample> buf;

  auto get_or_append_bucket = [&](int64_t b_start) -> BucketAccumulator& {
    if (!buckets.empty() && buckets.back().bucket_start == b_start) {
      return buckets.back();
    }
    buckets.emplace_back();
    buckets.back().Reset(b_start, ComputeBucketEnd(b_start, dur));
    return buckets.back();
  };

  size_t start_idx = ts.FindFirstChunkCovering(eff_from);
  for (size_t i = start_idx; i < ts.ChunkCount(); i++) {
    const TsChunk* c = ts.ChunkAt(i);
    if (c->FirstTs() > opts.to_ts) break;
    if (c->LastTs() < eff_from) continue;

    // O(1) ChunkSummary fast-path when entire chunk falls strictly inside a single bucket
    // and within [eff_from, opts.to_ts].
    if (can_use_summary && c->FirstTs() >= eff_from && c->LastTs() <= opts.to_ts) {
      int64_t b_first = ComputeBucketStart(c->FirstTs(), align_ts, dur);
      int64_t b_last = ComputeBucketStart(c->LastTs(), align_ts, dur);
      if (b_first == b_last) {
        get_or_append_bucket(b_first).MergeSummary(c->Summary());
        continue;
      }
    }

    const Sample* raw = c->UncompressedData();
    size_t n = c->Count();
    if (!raw) {
      if (!c->Decode(&buf)) continue;
      raw = buf.data();
      n = buf.size();
    }

    auto lo = std::lower_bound(raw, raw + n, eff_from,
                               [](const Sample& s, int64_t t) { return s.ts < t; });
    auto hi = std::upper_bound(lo, raw + n, opts.to_ts,
                               [](int64_t t, const Sample& s) { return t < s.ts; });
    size_t slice_len = static_cast<size_t>(hi - lo);

    // SIMD fast-path for contiguous single-bucket slices on simple aggregations.
    if (can_use_summary && CanUseSimdSliceReduce(opts.agg_type) && slice_len >= 16) {
      int64_t b_first = ComputeBucketStart(lo->ts, align_ts, dur);
      int64_t b_last = ComputeBucketStart((hi - 1)->ts, align_ts, dur);
      if (b_first == b_last) {
        SimdReduceResult sr = ReduceSamplesSimd(lo, slice_len);
        ChunkSummary cs;
        cs.first_ts = lo->ts;
        cs.last_ts = (hi - 1)->ts;
        cs.first_val = lo->val;
        cs.last_val = (hi - 1)->val;
        cs.min_val = sr.min_val;
        cs.max_val = sr.max_val;
        cs.sum = sr.sum;
        cs.mean = sr.has_nan ? std::numeric_limits<double>::quiet_NaN()
                             : (sr.sum / static_cast<double>(sr.count));
        cs.m2 = 0.0;
        cs.count = sr.count;
        cs.has_nan = sr.has_nan;
        get_or_append_bucket(b_first).MergeSummary(cs);
        continue;
      }
    }

    for (auto it = lo; it != hi; ++it) {
      if (!PassesTsFilter(it->ts, opts) || !PassesValueFilter(it->val, opts)) continue;
      int64_t b_start = ComputeBucketStart(it->ts, align_ts, dur);
      get_or_append_bucket(b_start).AddSample(it->ts, it->val);
      if (opts.agg_type == AggType::kTwa) {
        all_samples_for_twa.push_back(*it);
      }
    }
  }

  if (opts.latest && latest_sample && latest_sample->ts >= eff_from && latest_sample->ts <= opts.to_ts) {
    if (PassesTsFilter(latest_sample->ts, opts) && PassesValueFilter(latest_sample->val, opts)) {
      int64_t b_start = ComputeBucketStart(latest_sample->ts, align_ts, dur);
      auto bit = std::lower_bound(buckets.begin(), buckets.end(), b_start,
                                  [](const BucketAccumulator& a, int64_t b) { return a.bucket_start < b; });
      bool added_latest = false;
      if (bit == buckets.end() || bit->bucket_start != b_start) {
        BucketAccumulator acc;
        acc.Reset(b_start, ComputeBucketEnd(b_start, dur));
        acc.AddSample(latest_sample->ts, latest_sample->val);
        buckets.insert(bit, acc);
        added_latest = true;
      } else if (latest_sample->ts > bit->last_ts) {
        bit->AddSample(latest_sample->ts, latest_sample->val);
        added_latest = true;
      }
      if (added_latest && opts.agg_type == AggType::kTwa) {
        all_samples_for_twa.push_back(*latest_sample);
      }
    }
  }

  if (buckets.empty()) return;

  // Emit buckets (filling empty buckets if opts.report_empty is set).
  auto emit_bucket = [&](int64_t b_start, const BucketAccumulator* acc) {
    int64_t out_ts = ComputeBucketTimestamp(b_start, dur, opts.bucket_ts_align);
    double out_val = EmptyBucketValue(opts.agg_type);
    if (acc) {
      const Sample* prev_s = nullptr;
      const Sample* next_s = nullptr;
      if (opts.agg_type == AggType::kTwa && !all_samples_for_twa.empty()) {
        auto pit = std::lower_bound(all_samples_for_twa.begin(), all_samples_for_twa.end(), b_start,
                                    [](const Sample& s, int64_t t) { return s.ts < t; });
        if (pit != all_samples_for_twa.begin()) {
          prev_s = &(*(pit - 1));
        }
        int64_t b_end = ComputeBucketEnd(b_start, dur);
        auto nit = std::lower_bound(all_samples_for_twa.begin(), all_samples_for_twa.end(), b_end,
                                    [](const Sample& s, int64_t t) { return s.ts < t; });
        if (nit != all_samples_for_twa.end()) {
          next_s = &(*nit);
        }
      }
      out_val = acc->Finalize(opts.agg_type, prev_s, next_s);
    }
    out->push_back(Sample{out_ts, out_val});
  };

  if (opts.report_empty) {
    int64_t first_b = buckets.front().bucket_start;
    int64_t last_b = buckets.back().bucket_start;
    // Overflow-safe span & empty-bucket DoS cap (max 1,000,000 buckets).
    static constexpr uint64_t kMaxEmptyBuckets = 1000000ULL;
    uint64_t span = static_cast<uint64_t>(last_b) - static_cast<uint64_t>(first_b);
    uint64_t steps = span / static_cast<uint64_t>(dur);
    if (steps >= kMaxEmptyBuckets) {
      out->reserve(buckets.size());
      for (const auto& acc : buckets) {
        emit_bucket(acc.bucket_start, &acc);
      }
    } else {
      out->reserve(static_cast<size_t>(steps + 1));
      size_t bi = 0;
      for (uint64_t k = 0; k <= steps; k++) {
        int64_t b = static_cast<int64_t>(static_cast<uint64_t>(first_b) + k * static_cast<uint64_t>(dur));
        if (bi < buckets.size() && buckets[bi].bucket_start == b) {
          emit_bucket(b, &buckets[bi]);
          bi++;
        } else {
          emit_bucket(b, nullptr);
        }
      }
    }
  } else {
    out->reserve(buckets.size());
    for (const auto& acc : buckets) {
      emit_bucket(acc.bucket_start, &acc);
    }
  }

  if (opts.reverse) {
    std::reverse(out->begin(), out->end());
  }
  if (opts.has_count_limit && out->size() > opts.count_limit) {
    out->resize(opts.count_limit);
  }
}

void ExecuteGroupByReduce(const std::vector<GroupReduceInput>& inputs, AggType reducer, bool reverse,
                          std::vector<GroupReduceOutput>* out) {
  out->clear();
  std::map<std::string, std::map<int64_t, BucketAccumulator>> groups;

  for (const auto& inp : inputs) {
    auto& ts_map = groups[inp.group_value];
    for (const auto& s : inp.samples) {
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
