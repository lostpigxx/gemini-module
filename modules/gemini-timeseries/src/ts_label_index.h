#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "ts_types.h"

namespace gemini_ts {

struct LabelFilter {
  enum class Op : uint8_t {
    kEq = 0,         // l=v
    kNotEq = 1,      // l!=v
    kExists = 2,     // l!=
    kNotExists = 3,  // l=
    kIn = 4,         // l=(v1,v2,...)
    kNotIn = 5,      // l!=(v1,v2,...)
  };

  Op op = Op::kEq;
  std::string key;
  std::string value;
  std::vector<std::string> values;

  bool IsPositive() const { return op == Op::kEq || op == Op::kIn; }
};

// Parses a RedisTimeSeries filter expression string (e.g. "sensor=temp", "env=(prod,stage)", "region!=").
bool ParseFilterExpr(const std::string& expr, LabelFilter* out);

class DbLabelIndex {
 public:
  void Upsert(const std::string& key, const std::vector<Label>& labels);
  void Remove(const std::string& key);
  void Rename(const std::string& old_key, const std::string& new_key);
  void Clear();

  // Executes a conjunction of filters. Requires at least one positive filter (kEq or kIn).
  // Returns false if no positive filter is present; otherwise populates `out_keys` sorted ascending.
  bool Query(const std::vector<LabelFilter>& filters, std::vector<std::string>* out_keys) const;

  size_t EstimatedBytes() const { return estimated_bytes_; }
  size_t SeriesCount() const { return key_to_id_.size(); }

 private:
  void InsertPosting(std::vector<uint64_t>* list, uint64_t id);
  void ErasePosting(std::vector<uint64_t>* list, uint64_t id);
  void RemovePostingsForId(uint64_t id, const std::vector<Label>& labels);
  void AddPostingsForId(uint64_t id, const std::vector<Label>& labels);

  size_t estimated_bytes_ = 0;
  uint64_t next_id_ = 1;
  std::unordered_map<std::string, uint64_t> key_to_id_;
  std::unordered_map<uint64_t, std::string> id_to_key_;
  std::unordered_map<uint64_t, std::vector<Label>> id_to_labels_;

  // label_key -> { label_val -> sorted vector<series_id> }
  std::unordered_map<std::string, std::unordered_map<std::string, std::vector<uint64_t>>> postings_;
  // label_key -> sorted vector<series_id> of all series that have label_key
  std::unordered_map<std::string, std::vector<uint64_t>> label_exists_;
};

class LabelIndexManager {
 public:
  static LabelIndexManager& Instance();

  DbLabelIndex& GetDb(int dbid);
  void ClearDb(int dbid);
  void SwapDb(int db1, int db2);
  void ClearAll();
  size_t EstimatedBytes() const;
  size_t TotalSeries() const;

 private:
  std::unordered_map<int, DbLabelIndex> dbs_;
};

}  // namespace gemini_ts
