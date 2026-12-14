#pragma once

#include "posting_list.h"
#include "search_alloc.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

class TagIndex {
  gemini_search::RmVector<std::string> id_to_str_;
  gemini_search::RmVector<uint32_t> ref_count_;
  gemini_search::RmVector<uint32_t> free_ids_;
  gemini_search::RmUnorderedMap<std::string, uint32_t> str_to_id_;
  gemini_search::RmUnorderedMap<std::string, gemini_search::PostingList<uint32_t>> postings_;

  uint32_t InternDoc(const std::string& doc_id);
  void ReleaseDocRef(uint32_t did);

 public:
  static std::string NormalizeTag(const std::string& tag, bool case_sensitive);
  static std::vector<std::string> SplitTags(const std::string& raw,
                                            char separator = ',',
                                            bool case_sensitive = false);

  void Add(const std::string& tag_value, const std::string& doc_id);
  void AddMulti(const std::string& raw, const std::string& doc_id,
                char separator = ',', bool case_sensitive = false);
  bool Remove(const std::string& tag_value, const std::string& doc_id);
  bool RemoveMulti(const std::string& raw, const std::string& doc_id,
                   char separator = ',', bool case_sensitive = false);
  std::vector<std::string> Lookup(const std::string& tag_value) const;
  std::vector<std::string> LookupOr(
      const std::vector<std::string>& values,
      bool case_sensitive = true) const;

  // Zero-copy iteration over unique doc_ids matching any of `values`.
  template <typename Fn>
  void ForEachDocOr(const std::vector<std::string>& values,
                    bool case_sensitive, Fn&& fn) const {
    if (values.size() == 1) {
      std::string key = NormalizeTag(values[0], case_sensitive);
      auto it = postings_.find(key);
      if (it == postings_.end()) return;
      for (uint32_t did : it->second.View()) {
        fn(id_to_str_[did]);
      }
      return;
    }
    std::vector<uint32_t> merged;
    for (const auto& v : values) {
      std::string key = NormalizeTag(v, case_sensitive);
      auto it = postings_.find(key);
      if (it != postings_.end()) {
        const auto& ids = it->second.View();
        merged.insert(merged.end(), ids.begin(), ids.end());
      }
    }
    if (merged.empty()) return;
    std::sort(merged.begin(), merged.end());
    merged.erase(std::unique(merged.begin(), merged.end()), merged.end());
    for (uint32_t did : merged) {
      fn(id_to_str_[did]);
    }
  }
  std::vector<std::string> AllTags() const;
  size_t NumTags() const;
  void Clear();
};

class TagFieldIndices {
  std::unordered_map<std::string, TagIndex> field_indices_;

 public:
  TagIndex& GetOrCreate(const std::string& field_name);
  const TagIndex* Get(const std::string& field_name) const;
  void Clear();
};
