#include "ts_series.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>

#include "rm_alloc.h"

namespace gemini_ts {

namespace {

inline void SortAndDedupLabels(std::vector<Label>* labels) {
  std::stable_sort(labels->begin(), labels->end(),
                   [](const Label& a, const Label& b) { return a.key < b.key; });
  // If duplicate label keys were provided, keep the last occurrence.
  size_t write = 0;
  for (size_t i = 0; i < labels->size(); i++) {
    if (i + 1 < labels->size() && (*labels)[i].key == (*labels)[i + 1].key) {
      continue;
    }
    if (write != i) {
      (*labels)[write] = std::move((*labels)[i]);
    }
    write++;
  }
  labels->resize(write);
}

}  // namespace

TimeSeries::TimeSeries(const TimeSeriesOptions& opts)
    : retention_ms_(opts.retention_ms),
      chunk_size_bytes_(std::clamp(opts.chunk_size_bytes, kMinChunkSizeBytes, kMaxChunkSizeBytes)),
      encoding_(opts.encoding),
      duplicate_policy_(opts.duplicate_policy == DuplicatePolicy::kDefault ? DuplicatePolicy::kBlock
                                                                           : opts.duplicate_policy),
      ignore_max_time_diff_(opts.ignore_max_time_diff),
      ignore_max_val_diff_(opts.ignore_max_val_diff),
      labels_(opts.labels) {
  SortAndDedupLabels(&labels_);
}

TimeSeries::~TimeSeries() {
  for (size_t i = 0; i < chunk_count_; i++) {
    TsChunk::Destroy(chunks_[i]);
  }
  if (chunks_) {
    RMFree(chunks_);
    chunks_ = nullptr;
  }
}

TimeSeries* TimeSeries::Create(const TimeSeriesOptions& opts) {
  void* mem = RMAlloc(sizeof(TimeSeries));
  if (!mem) return nullptr;
  return new (mem) TimeSeries(opts);
}

void TimeSeries::Destroy(TimeSeries* ts) {
  if (!ts) return;
  ts->~TimeSeries();
  RMFree(ts);
}

TimeSeries* TimeSeries::Clone() const {
  TimeSeriesOptions opts;
  opts.retention_ms = retention_ms_;
  opts.chunk_size_bytes = chunk_size_bytes_;
  opts.encoding = encoding_;
  opts.duplicate_policy = duplicate_policy_;
  opts.ignore_max_time_diff = ignore_max_time_diff_;
  opts.ignore_max_val_diff = ignore_max_val_diff_;
  opts.labels = labels_;

  TimeSeries* copy = Create(opts);
  if (!copy) return nullptr;
  if (chunk_count_ > 0) {
    if (!copy->EnsureChunkArrayCap(chunk_count_)) {
      Destroy(copy);
      return nullptr;
    }
    for (size_t i = 0; i < chunk_count_; i++) {
      TsChunk* cc = chunks_[i]->Clone();
      if (!cc) {
        Destroy(copy);
        return nullptr;
      }
      copy->chunks_[copy->chunk_count_++] = cc;
    }
    copy->total_samples_ = total_samples_;
    copy->last_ts_ = last_ts_;
    copy->last_val_ = last_val_;
  }
  return copy;
}

void TimeSeries::Defrag(DefragAllocFn fn, void* ctx) {
  if (!fn) return;
  for (size_t i = 0; i < chunk_count_; i++) {
    chunks_[i]->Defrag(fn, ctx);
    if (void* np = fn(ctx, chunks_[i])) {
      chunks_[i] = static_cast<TsChunk*>(np);
    }
  }
  if (chunks_) {
    if (void* np = fn(ctx, chunks_)) {
      chunks_ = static_cast<TsChunk**>(np);
    }
  }
}

bool TimeSeries::EnsureChunkArrayCap(size_t needed) {
  if (needed <= chunk_cap_) return true;
  size_t new_cap = chunk_cap_ ? chunk_cap_ * 2 : 4;
  while (new_cap < needed) new_cap *= 2;
  TsChunk** nb = static_cast<TsChunk**>(RMRealloc(chunks_, new_cap * sizeof(TsChunk*)));
  if (!nb) return false;
  chunks_ = nb;
  chunk_cap_ = new_cap;
  return true;
}

bool TimeSeries::InsertChunkAt(size_t idx, TsChunk* chunk) {
  if (!EnsureChunkArrayCap(chunk_count_ + 1)) return false;
  if (idx < chunk_count_) {
    std::memmove(chunks_ + idx + 1, chunks_ + idx, (chunk_count_ - idx) * sizeof(TsChunk*));
  }
  chunks_[idx] = chunk;
  chunk_count_++;
  return true;
}

void TimeSeries::RemoveChunkRange(size_t start_idx, size_t count) {
  if (count == 0 || start_idx >= chunk_count_) return;
  if (start_idx + count > chunk_count_) count = chunk_count_ - start_idx;
  for (size_t i = 0; i < count; i++) {
    total_samples_ -= chunks_[start_idx + i]->Count();
    TsChunk::Destroy(chunks_[start_idx + i]);
  }
  size_t tail = chunk_count_ - (start_idx + count);
  if (tail > 0) {
    std::memmove(chunks_ + start_idx, chunks_ + start_idx + count, tail * sizeof(TsChunk*));
  }
  chunk_count_ -= count;
}

void TimeSeries::RefreshLastSample() {
  if (chunk_count_ == 0) {
    total_samples_ = 0;
    last_ts_ = 0;
    last_val_ = 0.0;
    return;
  }
  const TsChunk* last_c = chunks_[chunk_count_ - 1];
  last_ts_ = last_c->LastTs();
  last_val_ = last_c->Summary().last_val;
}

int64_t TimeSeries::MinValidTimestamp() const {
  if (Empty() || retention_ms_ == 0) {
    return std::numeric_limits<int64_t>::min();
  }
  // Guard against signed underflow
  if (retention_ms_ > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return std::numeric_limits<int64_t>::min();
  }
  int64_t ret = static_cast<int64_t>(retention_ms_);
  if (last_ts_ < std::numeric_limits<int64_t>::min() + ret) {
    return std::numeric_limits<int64_t>::min();
  }
  return last_ts_ - ret;
}

int64_t TimeSeries::FirstTimestamp() const {
  if (Empty()) return 0;
  int64_t min_valid = MinValidTimestamp();
  if (retention_ms_ == 0 || chunks_[0]->FirstTs() >= min_valid) {
    return chunks_[0]->FirstTs();
  }
  std::vector<Sample> buf;
  for (size_t i = 0; i < chunk_count_; i++) {
    if (chunks_[i]->LastTs() < min_valid) continue;
    if (chunks_[i]->FirstTs() >= min_valid) return chunks_[i]->FirstTs();
    const Sample* raw = chunks_[i]->UncompressedData();
    size_t n = chunks_[i]->Count();
    if (!raw) {
      if (!chunks_[i]->Decode(&buf)) continue;
      raw = buf.data();
      n = buf.size();
    }
    auto it = std::lower_bound(raw, raw + n, min_valid,
                               [](const Sample& s, int64_t t) { return s.ts < t; });
    if (it != raw + n) return it->ts;
  }
  return last_ts_;
}

size_t TimeSeries::FindFirstChunkCovering(int64_t ts) const {
  if (chunk_count_ == 0) return 0;
  size_t lo = 0, hi = chunk_count_;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (chunks_[mid]->LastTs() < ts) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

void TimeSeries::EvictExpiredChunks() {
  if (retention_ms_ == 0 || chunk_count_ == 0) return;
  int64_t min_valid = MinValidTimestamp();
  size_t drop = 0;
  while (drop < chunk_count_ && chunks_[drop]->LastTs() < min_valid) {
    drop++;
  }
  if (drop > 0) {
    RemoveChunkRange(0, drop);
  }
}

namespace {

// Rebuild in timestamp order. A late sample can change either endpoint
// used to interpolate a neighbouring TWA bucket.
struct RuleSlice {
  BucketAccumulator bucket;
  std::optional<Sample> before;
  std::optional<Sample> after;
};

RuleSlice ReadRuleSlice(const TimeSeries& series, const CompactionRule& rule, int64_t ts) {
  RuleSlice slice;
  const auto start = ComputeBucketStart(ts, rule.align_ts, rule.bucket_duration);
  slice.bucket.Reset(start, ComputeBucketEnd(start, rule.bucket_duration));
  const auto min_ts = series.MinValidTimestamp();
  size_t i = series.FindFirstChunkCovering(start);
  if (i > 0) {
    const auto& prior = series.ChunkAt(i - 1)->Summary();
    if (prior.last_ts >= min_ts) slice.before = Sample{prior.last_ts, prior.last_val};
  }
  for (; i < series.ChunkCount() && !slice.after; ++i) {
    series.ChunkAt(i)->ForEachSample([&](int64_t t, double v) {
      if (t < min_ts) return true;
      if (t < start) {
        slice.before = Sample{t, v};
      } else if (ComputeBucketStart(t, rule.align_ts, rule.bucket_duration) == start) {
        slice.bucket.AddSample(t, v);
      } else {
        slice.after = Sample{t, v};
        return false;
      }
      return true;
    });
  }
  return slice;
}

void RefreshRule(const TimeSeries& series, CompactionRule& rule, int64_t ts,
                 std::vector<CompactionFlush>* flushes) {
  const auto open = ComputeBucketStart(series.LastTimestamp(), rule.align_ts, rule.bucket_duration);
  auto apply = [&](const RuleSlice& slice) {
    const auto& bucket = slice.bucket;
    if (!bucket.count) return;
    if (bucket.bucket_start == open) {
      rule.open_bucket = bucket;
      rule.has_open_bucket = true;
      rule.has_prev_bucket_last = slice.before.has_value();
      if (slice.before) rule.prev_bucket_last = *slice.before;
    } else if (flushes) {
      double value = bucket.Finalize(rule.agg_type, slice.before ? &*slice.before : nullptr,
                                    slice.after ? &*slice.after : nullptr);
      flushes->push_back({rule.dest_key, bucket.bucket_start, value});
    }
  };
  const auto changed = ReadRuleSlice(series, rule, ts);
  if (rule.agg_type == AggType::kTwa && changed.before && ts == changed.bucket.first_ts) {
    apply(ReadRuleSlice(series, rule, changed.before->ts));
  }
  apply(changed);
  if (rule.agg_type == AggType::kTwa && changed.after && ts == changed.bucket.last_ts) {
    apply(ReadRuleSlice(series, rule, changed.after->ts));
  }
}

}  // namespace

AddStatus TimeSeries::AddSample(int64_t ts, double val, DuplicatePolicy override_policy,
                                std::vector<CompactionFlush>* out_flushes) {
  if (!Empty()) {
    // 1. Check retention
    if (retention_ms_ > 0 && ts < MinValidTimestamp()) {
      return AddStatus::kOlderThanRetention;
    }

    // IGNORE is specific to LAST series. Never suppress compaction buckets
    // or an explicit non-LAST duplicate operation.
    if (duplicate_policy_ == DuplicatePolicy::kLast && source_key_.empty() &&
        (override_policy == DuplicatePolicy::kDefault || override_policy == DuplicatePolicy::kLast) &&
        (ignore_max_time_diff_ > 0 || ignore_max_val_diff_ > 0.0) && ts >= last_ts_) {
      uint64_t dt = static_cast<uint64_t>(ts) - static_cast<uint64_t>(last_ts_);
      double dv = std::fabs(val - last_val_);
      bool val_within = (val == last_val_) || (!std::isnan(dv) && dv <= ignore_max_val_diff_);
      if (dt <= ignore_max_time_diff_ && val_within) {
        return AddStatus::kIgnored;
      }
    }
  }

  DuplicatePolicy policy =
      (override_policy == DuplicatePolicy::kDefault) ? duplicate_policy_ : override_policy;

  // Fast path: strictly increasing append to tail chunk
  if (Empty() || ts > last_ts_) {
    if (chunk_count_ == 0 || chunks_[chunk_count_ - 1]->IsFull()) {
      if (chunk_count_ > 0) {
        chunks_[chunk_count_ - 1]->ShrinkToFit();
      }
      TsChunk* nc = TsChunk::Create(encoding_, chunk_size_bytes_);
      if (!nc) return AddStatus::kOutOfMemory;
      if (!nc->Append(ts, val)) {
        TsChunk::Destroy(nc);
        return AddStatus::kOutOfMemory;
      }
      if (!InsertChunkAt(chunk_count_, nc)) {
        TsChunk::Destroy(nc);
        return AddStatus::kOutOfMemory;
      }
    } else {
      if (!chunks_[chunk_count_ - 1]->Append(ts, val)) {
        return AddStatus::kOutOfMemory;
      }
    }
    total_samples_++;
    last_ts_ = ts;
    last_val_ = val;
    EvictExpiredChunks();

    // Trigger compaction rules
    for (auto& rule : rules_) {
      CompactionFlush fl;
      if (rule.OnSample(ts, val, &fl) && out_flushes) {
        out_flushes->push_back(std::move(fl));
      }
    }
    return AddStatus::kOk;
  }

  // Out-of-order or duplicate timestamp path (ts <= last_ts_)
  size_t idx = FindFirstChunkCovering(ts);
  if (idx >= chunk_count_) idx = chunk_count_ - 1;
  // If ts < chunks_[idx]->FirstTs() and idx > 0, prefer appending to chunks_[idx - 1] if not full
  if (ts < chunks_[idx]->FirstTs() && idx > 0 && !chunks_[idx - 1]->IsFull()) {
    idx--;
  }

  TsChunk* target = chunks_[idx];
  std::vector<Sample> buf;
  if (!target->Decode(&buf)) return AddStatus::kOutOfMemory;

  auto it = std::lower_bound(buf.begin(), buf.end(), ts,
                             [](const Sample& s, int64_t t) { return s.ts < t; });

  bool modified = false;
  bool inserted_new = false;
  bool is_dup = (it != buf.end() && it->ts == ts);
  double effective_val = val;

  if (is_dup) {
    switch (policy) {
      case DuplicatePolicy::kBlock:
        return AddStatus::kDuplicateBlocked;
      case DuplicatePolicy::kFirst:
        return AddStatus::kOk;
      case DuplicatePolicy::kLast:
        it->val = val;
        modified = true;
        break;
      case DuplicatePolicy::kMin:
        if (std::isnan(it->val) ? !std::isnan(val) : (val < it->val)) {
          it->val = val;
          modified = true;
        }
        effective_val = it->val;
        break;
      case DuplicatePolicy::kMax:
        if (std::isnan(it->val) ? !std::isnan(val) : (val > it->val)) {
          it->val = val;
          modified = true;
        }
        effective_val = it->val;
        break;
      case DuplicatePolicy::kSum:
        it->val += val;
        effective_val = it->val;
        modified = true;
        break;
      default:
        return AddStatus::kDuplicateBlocked;
    }
  } else {
    buf.insert(it, Sample{ts, val});
    inserted_new = true;
    modified = true;
  }

  if (modified) {
    if (!target->RebuildFromSamples(buf.data(), buf.size())) {
      return AddStatus::kOutOfMemory;
    }
    if (inserted_new) total_samples_++;

    // Non-destructive chunk split: build left & right into fresh chunks before mutating chunks_.
    if (target->PayloadBytes() > chunk_size_bytes_ && buf.size() >= 2) {
      size_t mid = buf.size() / 2;
      TsChunk* left = TsChunk::Create(encoding_, chunk_size_bytes_);
      TsChunk* right = TsChunk::Create(encoding_, chunk_size_bytes_);
      if (left && right && left->RebuildFromSamples(buf.data(), mid) &&
          right->RebuildFromSamples(buf.data() + mid, buf.size() - mid) &&
          EnsureChunkArrayCap(chunk_count_ + 1)) {
        TsChunk::Destroy(target);
        chunks_[idx] = left;
        InsertChunkAt(idx + 1, right);
      } else {
        TsChunk::Destroy(left);
        TsChunk::Destroy(right);
      }
    }
    if (ts == last_ts_) {
      last_val_ = effective_val;
    }
    for (auto& rule : rules_) RefreshRule(*this, rule, ts, out_flushes);
  }

  return AddStatus::kOk;
}

uint64_t TimeSeries::DeleteRange(int64_t from_ts, int64_t to_ts) {
  if (Empty() || from_ts > to_ts) return 0;
  uint64_t deleted = 0;

  size_t start = FindFirstChunkCovering(from_ts);
  size_t write = start;
  std::vector<Sample> buf;
  std::vector<Sample> kept;

  size_t i = start;
  for (; i < chunk_count_; i++) {
    TsChunk* c = chunks_[i];
    if (c->FirstTs() > to_ts) break;

    if (c->FirstTs() >= from_ts && c->LastTs() <= to_ts) {
      // Whole chunk falls inside [from_ts, to_ts]
      uint32_t cnt = c->Count();
      deleted += cnt;
      total_samples_ -= cnt;
      TsChunk::Destroy(c);
      continue;
    }

    // Partial overlap
    if (c->Decode(&buf)) {
      kept.clear();
      kept.reserve(buf.size());
      for (const auto& s : buf) {
        if (s.ts < from_ts || s.ts > to_ts) {
          kept.push_back(s);
        }
      }
      if (kept.size() != buf.size()) {
        if (kept.empty()) {
          uint32_t cnt = c->Count();
          deleted += cnt;
          total_samples_ -= cnt;
          TsChunk::Destroy(c);
          continue;
        }
        uint32_t old_cnt = c->Count();
        if (c->RebuildFromSamples(kept.data(), kept.size())) {
          uint32_t diff = old_cnt - c->Count();
          total_samples_ -= diff;
          deleted += diff;
        }
      }
    }
    chunks_[write++] = c;
  }

  // Shift untouched tail chunks once in O(C) instead of per-chunk memmove.
  if (write != i) {
    size_t tail = chunk_count_ - i;
    if (tail > 0) {
      std::memmove(chunks_ + write, chunks_ + i, tail * sizeof(TsChunk*));
    }
    chunk_count_ = write + tail;
  }

  if (deleted > 0) {
    RefreshLastSample();
  }
  return deleted;
}

bool TimeSeries::GetLastSample(Sample* out) const {
  if (Empty()) return false;
  if (out) {
    out->ts = last_ts_;
    out->val = last_val_;
  }
  return true;
}

void TimeSeries::Alter(const TimeSeriesAlterOptions& opts) {
  if (opts.retention_ms.has_value()) {
    retention_ms_ = *opts.retention_ms;
    EvictExpiredChunks();
  }
  if (opts.chunk_size_bytes.has_value()) {
    chunk_size_bytes_ = std::clamp(*opts.chunk_size_bytes, kMinChunkSizeBytes, kMaxChunkSizeBytes);
  }
  if (opts.duplicate_policy.has_value() && *opts.duplicate_policy != DuplicatePolicy::kDefault) {
    duplicate_policy_ = *opts.duplicate_policy;
  }
  if (opts.ignore_max_time_diff.has_value() && opts.ignore_max_val_diff.has_value()) {
    ignore_max_time_diff_ = *opts.ignore_max_time_diff;
    ignore_max_val_diff_ = *opts.ignore_max_val_diff;
  }
  if (opts.labels.has_value()) {
    SetLabels(*opts.labels);
  }
}

bool TimeSeries::HasRuleTo(const std::string& dest_key) const {
  return FindRuleTo(dest_key) != nullptr;
}

bool TimeSeries::AddRule(const std::string& dest_key, AggType agg_type, int64_t bucket_duration, int64_t align_ts) {
  if (HasRuleTo(dest_key) || bucket_duration <= 0) return false;
  CompactionRule r;
  r.dest_key = dest_key;
  r.agg_type = agg_type;
  r.bucket_duration = bucket_duration;
  r.align_ts = align_ts;
  rules_.push_back(std::move(r));
  return true;
}

bool TimeSeries::DeleteRule(const std::string& dest_key) {
  for (auto it = rules_.begin(); it != rules_.end(); ++it) {
    if (it->dest_key == dest_key) {
      rules_.erase(it);
      return true;
    }
  }
  return false;
}

const CompactionRule* TimeSeries::FindRuleTo(const std::string& dest_key) const {
  for (const auto& r : rules_) {
    if (r.dest_key == dest_key) return &r;
  }
  return nullptr;
}

CompactionRule* TimeSeries::FindRuleToMutable(const std::string& dest_key) {
  for (auto& r : rules_) {
    if (r.dest_key == dest_key) return &r;
  }
  return nullptr;
}

const std::string* TimeSeries::GetLabel(const std::string& key) const {
  auto it = std::lower_bound(labels_.begin(), labels_.end(), key,
                             [](const Label& l, const std::string& k) { return l.key < k; });
  if (it != labels_.end() && it->key == key) return &it->value;
  return nullptr;
}

void TimeSeries::SetLabels(const std::vector<Label>& labels) {
  labels_ = labels;
  SortAndDedupLabels(&labels_);
}

bool TimeSeries::AppendRestoredChunk(TsChunk* chunk) {
  if (!chunk || chunk->Empty()) return false;
  if (chunk_count_ > 0 && chunk->FirstTs() <= chunks_[chunk_count_ - 1]->LastTs()) {
    return false;
  }
  if (!InsertChunkAt(chunk_count_, chunk)) return false;
  total_samples_ += chunk->Count();
  last_ts_ = chunk->LastTs();
  last_val_ = chunk->Summary().last_val;
  return true;
}

size_t TimeSeries::MemoryUsage() const {
  size_t total = sizeof(TimeSeries);
  total += chunk_cap_ * sizeof(TsChunk*);
  for (size_t i = 0; i < chunk_count_; i++) {
    total += chunks_[i]->MemoryUsage();
  }
  total += labels_.capacity() * sizeof(Label);
  for (const auto& l : labels_) {
    total += l.key.capacity() + l.value.capacity();
  }
  total += rules_.capacity() * sizeof(CompactionRule);
  for (const auto& r : rules_) {
    total += r.dest_key.capacity();
  }
  total += source_key_.capacity();
  return total;
}

}  // namespace gemini_ts
