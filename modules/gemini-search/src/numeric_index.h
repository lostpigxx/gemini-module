#pragma once

#include "search_alloc.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

class NumericIndex {
  gemini_search::RmVector<std::string> id_to_str_;
  gemini_search::RmVector<uint32_t> ref_count_;
  gemini_search::RmVector<uint32_t> free_ids_;
  gemini_search::RmUnorderedMap<std::string, uint32_t> str_to_id_;
  gemini_search::RmMap<double, gemini_search::RmVector<uint32_t>> entries_;

  uint32_t InternDoc(const std::string& doc_id);
  void ReleaseDocRef(uint32_t did);

 public:
  void Add(double value, const std::string& doc_id);
  bool Remove(double value, const std::string& doc_id);
  std::vector<std::string> RangeQuery(double min, bool min_exclusive,
                                       double max, bool max_exclusive) const;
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
