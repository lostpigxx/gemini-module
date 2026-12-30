#pragma once

#include "search_alloc.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

class NumericIndex {
  gemini_search::RmVector<std::string> id_to_str_;
  gemini_search::RmVector<uint32_t> ref_count_;
  gemini_search::RmVector<uint32_t> free_ids_;
  gemini_search::RmUnorderedMap<std::string, uint32_t> str_to_id_;
  gemini_search::RmMap<double, gemini_search::RmVector<uint32_t>> entries_;
  // Forward per-doc value lookup for O(1) predicate filtering in AND queries.
  // doc_val_state_[did]: 0 = none, 1 = single value in doc_val_[did], 2 = multi in doc_multi_vals_[did]
  gemini_search::RmVector<double> doc_val_;
  gemini_search::RmVector<uint8_t> doc_val_state_;
  gemini_search::RmUnorderedMap<uint32_t, gemini_search::RmVector<double>> doc_multi_vals_;
  gemini_search::RmUnorderedSet<std::string> non_scalar_docs_;

  uint32_t InternDoc(const std::string& doc_id);
  void ReleaseDocRef(uint32_t did);

 public:
  void Add(double value, const std::string& doc_id);
  bool Remove(double value, const std::string& doc_id);
  std::vector<std::string> RangeQuery(double min, bool min_exclusive,
                                       double max, bool max_exclusive) const;
  // O(1) predicate check whether `doc_id` has any indexed numeric value in the given range.
  bool MatchesDoc(const std::string& doc_id, double min, bool min_exclusive,
                  double max, bool max_exclusive) const;

  // Returns true if no document currently has multiple values indexed in this numeric field.
  bool HasSingleValuePerDoc() const { return doc_multi_vals_.empty(); }
  // Returns true if every indexed numeric entry comes from a single scalar numeric string.
  bool HasExactScalarValues() const { return doc_multi_vals_.empty() && non_scalar_docs_.empty(); }
  void MarkNonScalarDoc(const std::string& doc_id) { non_scalar_docs_.insert(doc_id); }
  void ClearNonScalarDoc(const std::string& doc_id) { non_scalar_docs_.erase(doc_id); }

  // Zero-copy streaming iteration over (doc_id, value) pairs in [min, max].
  // When HasSingleValuePerDoc() is true, each matching doc_id is visited at most once
  // with zero allocations and zero sorting. `fn(doc_id, val)` may return `void` or `bool`
  // (`false` stops iteration early).
  template <typename Fn>
  void ForEachDocInRange(double min, bool min_exclusive, double max,
                         bool max_exclusive, Fn&& fn) const {
    auto lo = min_exclusive ? entries_.upper_bound(min)
                            : entries_.lower_bound(min);
    for (auto it = lo; it != entries_.end(); ++it) {
      if (max_exclusive ? it->first >= max : it->first > max) break;
      double v = it->first;
      for (uint32_t did : it->second) {
        if constexpr (std::is_same_v<decltype(fn(id_to_str_[did], v)), bool>) {
          if (!fn(id_to_str_[did], v)) return;
        } else {
          fn(id_to_str_[did], v);
        }
      }
    }
  }
  size_t Size() const;
  void Clear();
};

class NumericFieldIndices {
  std::unordered_map<std::string, NumericIndex> field_indices_;

 public:
  NumericIndex& GetOrCreate(const std::string& field_name);
  const NumericIndex* Get(const std::string& field_name) const;
  void Clear();
};
