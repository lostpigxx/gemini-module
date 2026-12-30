#pragma once

#include "search_alloc.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <unordered_map>

class SortableColumn {
  gemini_search::RmUnorderedMap<std::string, double> num_values_;
  gemini_search::RmUnorderedSet<std::string> non_scalar_numeric_docs_;
  // Dictionary-encoded string column: avoids storing duplicate string copies per document
  // and enables O(1) array-indexed GROUPBY aggregation on low-cardinality TAG/TEXT fields.
  gemini_search::RmVector<std::string> dict_vals_;
  gemini_search::RmVector<uint32_t> dict_refcounts_;
  gemini_search::RmUnorderedMap<std::string, uint32_t> dict_to_id_;
  gemini_search::RmUnorderedMap<std::string, uint32_t> doc_dict_ids_;
  size_t dead_dict_entries_ = 0;

  void CompactDict() {
    if (doc_dict_ids_.empty()) {
      dict_vals_.clear();
      dict_refcounts_.clear();
      dict_to_id_.clear();
      dead_dict_entries_ = 0;
      return;
    }
    gemini_search::RmVector<uint32_t> remap(dict_vals_.size(), kMissingDictId);
    gemini_search::RmVector<std::string> new_vals;
    gemini_search::RmVector<uint32_t> new_refs;
    gemini_search::RmUnorderedMap<std::string, uint32_t> new_map;
    size_t live = dict_vals_.size() - dead_dict_entries_;
    new_vals.reserve(live);
    new_refs.reserve(live);
    new_map.reserve(live);
    for (uint32_t old_id = 0; old_id < dict_vals_.size(); old_id++) {
      if (dict_refcounts_[old_id] == 0) continue;
      uint32_t new_id = static_cast<uint32_t>(new_vals.size());
      remap[old_id] = new_id;
      new_vals.push_back(std::move(dict_vals_[old_id]));
      new_refs.push_back(dict_refcounts_[old_id]);
      new_map.emplace(new_vals.back(), new_id);
    }
    for (auto& [k, id] : doc_dict_ids_) {
      (void)k;
      id = remap[id];
    }
    dict_vals_.swap(new_vals);
    dict_refcounts_.swap(new_refs);
    dict_to_id_.swap(new_map);
    dead_dict_entries_ = 0;
  }

 public:
  static constexpr uint32_t kMissingDictId = std::numeric_limits<uint32_t>::max();

  const gemini_search::RmUnorderedMap<std::string, double>& NumericMap() const {
    return num_values_;
  }
  const gemini_search::RmUnorderedMap<std::string, uint32_t>& StringDictMap() const {
    return doc_dict_ids_;
  }
  bool HasStrings() const { return !doc_dict_ids_.empty(); }
  size_t DictSize() const { return dict_vals_.size(); }
  const std::string& DictValue(uint32_t id) const { return dict_vals_[id]; }

  uint32_t FindDictId(const std::string& value) const {
    auto it = dict_to_id_.find(value);
    return (it != dict_to_id_.end()) ? it->second : kMissingDictId;
  }

  uint32_t GetDictId(const std::string& doc_id) const {
    auto it = doc_dict_ids_.find(doc_id);
    return (it != doc_dict_ids_.end()) ? it->second : kMissingDictId;
  }

  bool HasOnlyScalarNumerics() const { return non_scalar_numeric_docs_.empty(); }

  void SetNumeric(const std::string& doc_id, double value, bool exact_scalar = true) {
    num_values_[doc_id] = value;
    if (exact_scalar) {
      non_scalar_numeric_docs_.erase(doc_id);
    } else {
      non_scalar_numeric_docs_.insert(doc_id);
    }
  }
  void SetString(const std::string& doc_id, const std::string& value) {
    auto existing = doc_dict_ids_.find(doc_id);
    if (existing != doc_dict_ids_.end()) {
      uint32_t old_id = existing->second;
      if (dict_vals_[old_id] == value) return;
      if (dict_refcounts_[old_id] > 0 && --dict_refcounts_[old_id] == 0) {
        dead_dict_entries_++;
      }
    }
    auto dit = dict_to_id_.find(value);
    uint32_t id = 0;
    if (dit != dict_to_id_.end()) {
      id = dit->second;
      if (dict_refcounts_[id] == 0 && dead_dict_entries_ > 0) dead_dict_entries_--;
      dict_refcounts_[id]++;
    } else {
      id = static_cast<uint32_t>(dict_vals_.size());
      dict_vals_.push_back(value);
      dict_refcounts_.push_back(1);
      dict_to_id_.emplace(value, id);
    }
    if (existing != doc_dict_ids_.end()) {
      existing->second = id;
    } else {
      doc_dict_ids_.emplace(doc_id, id);
    }
    if (dead_dict_entries_ > 1024 && dead_dict_entries_ * 2 > dict_vals_.size()) {
      CompactDict();
    }
  }
  void Remove(const std::string& doc_id) {
    num_values_.erase(doc_id);
    non_scalar_numeric_docs_.erase(doc_id);
    auto it = doc_dict_ids_.find(doc_id);
    if (it != doc_dict_ids_.end()) {
      uint32_t old_id = it->second;
      doc_dict_ids_.erase(it);
      if (old_id < dict_refcounts_.size() && dict_refcounts_[old_id] > 0) {
        if (--dict_refcounts_[old_id] == 0) dead_dict_entries_++;
      }
      if (doc_dict_ids_.empty() ||
          (dead_dict_entries_ > 1024 && dead_dict_entries_ * 2 > dict_vals_.size())) {
        CompactDict();
      }
    }
  }
  double GetNumeric(const std::string& doc_id, double def = 0.0) const {
    auto it = num_values_.find(doc_id);
    return (it != num_values_.end()) ? it->second : def;
  }
  const std::string& GetString(const std::string& doc_id) const {
    static const std::string kEmpty;
    auto it = doc_dict_ids_.find(doc_id);
    return (it != doc_dict_ids_.end()) ? dict_vals_[it->second] : kEmpty;
  }
  size_t Size() const { return num_values_.size() + doc_dict_ids_.size(); }
  void Clear() {
    num_values_.clear();
    non_scalar_numeric_docs_.clear();
    dict_vals_.clear();
    dict_refcounts_.clear();
    dict_to_id_.clear();
    doc_dict_ids_.clear();
    dead_dict_entries_ = 0;
  }
};

class SortFieldIndices {
  std::unordered_map<std::string, SortableColumn> columns_;

 public:
  SortableColumn& GetOrCreate(const std::string& field_name) {
    return columns_[field_name];
  }
  const SortableColumn* Get(const std::string& field_name) const {
    auto it = columns_.find(field_name);
    return (it != columns_.end()) ? &it->second : nullptr;
  }
  void Clear() { columns_.clear(); }
};
