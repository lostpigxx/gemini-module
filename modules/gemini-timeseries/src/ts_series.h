#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "ts_chunk.h"
#include "ts_compaction.h"
#include "ts_types.h"

namespace gemini_ts {

struct TimeSeriesOptions {
  uint64_t retention_ms = kDefaultRetentionMs;
  uint32_t chunk_size_bytes = kDefaultChunkSizeBytes;
  ChunkEncoding encoding = ChunkEncoding::kCompressed;
  DuplicatePolicy duplicate_policy = DuplicatePolicy::kBlock;
  uint64_t ignore_max_time_diff = 0;
  double ignore_max_val_diff = 0.0;
  std::vector<Label> labels;
};

struct TimeSeriesAlterOptions {
  std::optional<uint64_t> retention_ms;
  std::optional<uint32_t> chunk_size_bytes;
  std::optional<DuplicatePolicy> duplicate_policy;
  std::optional<uint64_t> ignore_max_time_diff;
  std::optional<double> ignore_max_val_diff;
  std::optional<std::vector<Label>> labels;
};

class TimeSeries {
 public:
  static TimeSeries* Create(const TimeSeriesOptions& opts);
  static void Destroy(TimeSeries* ts);

  // Clones metadata, labels, and chunks (does not copy compaction rules or source_key).
  TimeSeries* Clone() const;
  void Defrag(DefragAllocFn fn, void* ctx);

  // Sample operations
  AddStatus AddSample(int64_t ts, double val, DuplicatePolicy override_policy,
                      std::vector<CompactionFlush>* out_flushes = nullptr, bool* out_modified = nullptr);
  uint64_t DeleteRange(int64_t from_ts, int64_t to_ts, std::vector<CompactionFlush>* out_flushes = nullptr,
                       const CompactionFlush* filter = nullptr);
  bool GetLastSample(Sample* out) const;
  void EvictExpiredChunks();

  // Metadata & Alteration
  void Alter(const TimeSeriesAlterOptions& opts);

  // Compaction Rules
  bool HasRuleTo(const std::string& dest_key) const;
  bool AddRule(const std::string& dest_key, AggType agg_type, int64_t bucket_duration, int64_t align_ts);
  bool DeleteRule(const std::string& dest_key);
  const CompactionRule* FindRuleTo(const std::string& dest_key) const;
  CompactionRule* FindRuleToMutable(const std::string& dest_key);
  const std::vector<CompactionRule>& Rules() const { return rules_; }
  std::vector<CompactionRule>& MutableRules() { return rules_; }

  bool HasSourceKey() const { return source_key_.has_value(); }
  const std::optional<std::string>& SourceKeyOpt() const { return source_key_; }
  const std::string& SourceKey() const {
    static const std::string kEmpty;
    return source_key_ ? *source_key_ : kEmpty;
  }
  void SetSourceKey(const std::string& src) { source_key_ = src; }
  void ClearSourceKey() { source_key_.reset(); }

  // Labels
  const std::vector<Label>& Labels() const { return labels_; }
  const std::string* GetLabel(const std::string& key) const;
  void SetLabels(const std::vector<Label>& labels);

  // Chunk access & inspection
  size_t ChunkCount() const { return chunk_count_; }
  const TsChunk* ChunkAt(size_t idx) const { return chunks_[idx]; }
  size_t FindFirstChunkCovering(int64_t ts) const;
  bool AppendRestoredChunk(TsChunk* chunk);

  // Stats & getters
  uint64_t TotalSamples() const { return total_samples_; }
  uint64_t VisibleSamples() const;
  bool Empty() const { return chunk_count_ == 0 || total_samples_ == 0; }
  int64_t FirstTimestamp() const;
  int64_t LastTimestamp() const { return Empty() ? 0 : last_ts_; }
  double LastValue() const { return Empty() ? 0.0 : last_val_; }
  int64_t MinValidTimestamp() const;

  uint64_t RetentionMs() const { return retention_ms_; }
  uint32_t ChunkSizeBytes() const { return chunk_size_bytes_; }
  ChunkEncoding Encoding() const { return encoding_; }
  DuplicatePolicy GetDuplicatePolicy() const { return duplicate_policy_; }
  uint64_t IgnoreMaxTimeDiff() const { return ignore_max_time_diff_; }
  double IgnoreMaxValDiff() const { return ignore_max_val_diff_; }

  size_t MemoryUsage() const;
  size_t FreeEffort() const { return chunk_count_ + 1; }

 private:
  explicit TimeSeries(const TimeSeriesOptions& opts);
  ~TimeSeries();

  bool EnsureChunkArrayCap(size_t needed);
  bool InsertChunkAt(size_t idx, TsChunk* chunk);
  void RemoveChunkRange(size_t start_idx, size_t count);
  void RefreshLastSample();
  void PruneExpiredPrefix(int64_t cutoff);

  // Only allocated while replaying a large physical chunk from multiple AOF records.
  friend bool ApplyTimeSeriesAofChunk(const uint8_t*, size_t, TimeSeries**, bool, bool*);
  struct PendingChunk {
    uint32_t total;
    std::string bytes;
  };
  std::unique_ptr<PendingChunk> pending_chunk_;

  uint64_t retention_ms_ = 0;
  uint32_t chunk_size_bytes_ = kDefaultChunkSizeBytes;
  ChunkEncoding encoding_ = ChunkEncoding::kCompressed;
  DuplicatePolicy duplicate_policy_ = DuplicatePolicy::kBlock;
  uint64_t ignore_max_time_diff_ = 0;
  double ignore_max_val_diff_ = 0.0;

  TsChunk** chunks_ = nullptr;
  size_t chunk_count_ = 0;
  size_t chunk_cap_ = 0;

  uint64_t total_samples_ = 0;
  int64_t last_ts_ = 0;
  double last_val_ = 0.0;

  std::vector<Label> labels_;
  std::vector<CompactionRule> rules_;
  std::optional<std::string> source_key_;
};

}  // namespace gemini_ts
