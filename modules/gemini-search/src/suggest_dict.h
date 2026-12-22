#pragma once

#include "search_alloc.h"

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// =============================================================
// Suggestion dictionary (trie-based autocomplete)
// =============================================================

struct SuggestEntry {
  std::string str;
  double score;
  std::string payload;
};

class SuggestDict {
  struct TrieNode {
    gemini_search::RmUnorderedMap<char, TrieNode*> children;
    bool is_terminal = false;
    double score = 0.0;
    gemini_search::RmString payload;

    static void* operator new(size_t n) {
      void* p = gemini_search::SearchAlloc(n);
      if (!p) std::abort();
      return p;
    }
    static void operator delete(void* p) noexcept {
      gemini_search::SearchFree(p);
    }

    ~TrieNode();
  };

  TrieNode root_;
  size_t size_ = 0;

  void Collect(const TrieNode* node, std::string prefix, std::vector<SuggestEntry>& out,
               const std::string* fuzzy_target = nullptr) const;

 public:
  static constexpr size_t kMaxSuggestionBytes = 1024;
  ~SuggestDict() = default;
  // Validates whether adding (str, score, incr) would stay finite without mutating the trie.
  bool CanAdd(const std::string& str, double score, bool incr, bool* out_is_new = nullptr) const;
  bool Add(const std::string& str, double score,
           bool incr = false, const std::string& payload = "");
  bool Del(const std::string& str);
  std::vector<SuggestEntry> Get(const std::string& prefix, bool fuzzy = false,
                                size_t max_results = 5) const;
  std::vector<SuggestEntry> DumpAll() const;
  size_t Len() const;
  size_t NodeCount() const;
};

// =============================================================
// Global dictionary (term set)
// =============================================================

class TermDict {
  gemini_search::RmStringSet terms_;

 public:
  size_t Add(const std::vector<std::string>& terms);
  size_t Del(const std::vector<std::string>& terms);
  std::vector<std::string> Dump() const;
  bool Contains(const std::string& term) const;
  size_t Size() const;
  std::unordered_set<std::string> Terms() const;
};

// =============================================================
// Synonym groups (per-index)
// =============================================================

class SynonymMap {
  gemini_search::RmStringMap<gemini_search::RmStringSet> groups_;

 public:
  void Update(const std::string& group_id, const std::vector<std::string>& terms);
  void Clear() { groups_.clear(); }
  size_t Size() const { return groups_.size(); }
  std::vector<std::string> Expand(const std::string& term) const;
  std::vector<std::pair<std::string, std::vector<std::string>>> Dump() const;
};
