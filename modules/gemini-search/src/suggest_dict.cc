#include "suggest_dict.h"

#include <algorithm>
#include <cctype>

// =============================================================
// SuggestDict
// =============================================================

void SuggestDict::Collect(const TrieNode* node, const std::string& prefix,
                          std::vector<SuggestEntry>& out) const {
  if (node->is_terminal) {
    out.push_back({prefix, node->score, gemini_search::ToStdString(node->payload)});
  }
  for (auto& [c, child] : node->children) {
    Collect(child, prefix + c, out);
  }
}

static int LevenshteinDist(const std::string& a, const std::string& b) {
  size_t m = a.size(), n = b.size();
  std::vector<int> prev(n + 1), curr(n + 1);
  for (size_t j = 0; j <= n; j++) prev[j] = static_cast<int>(j);
  for (size_t i = 1; i <= m; i++) {
    curr[0] = static_cast<int>(i);
    for (size_t j = 1; j <= n; j++) {
      int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
      curr[j] = std::min({prev[j] + 1, curr[j - 1] + 1, prev[j - 1] + cost});
    }
    std::swap(prev, curr);
  }
  return prev[n];
}

void SuggestDict::CollectFuzzy(const TrieNode* node, const std::string& prefix,
                               const std::string& target, int max_dist,
                               std::vector<SuggestEntry>& out) const {
  if ((!prefix.empty() || target.empty()) &&
      LevenshteinDist(prefix, target) <= max_dist) {
    Collect(node, prefix, out);
    return;
  }
  if (prefix.size() >= target.size() + static_cast<size_t>(max_dist)) return;
  for (auto& [c, child] : node->children) {
    CollectFuzzy(child, prefix + c, target, max_dist, out);
  }
}

bool SuggestDict::Add(const std::string& str, double score,
                      bool incr, const std::string& payload) {
  std::string lower;
  lower.reserve(str.size());
  for (auto c : str)
    lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

  TrieNode* node = &root_;
  for (char c : lower) {
    auto& child = node->children[c];
    if (!child) child = new TrieNode();
    node = child;
  }
  bool is_new = !node->is_terminal;
  node->is_terminal = true;
  if (incr) {
    node->score += score;
  } else {
    node->score = score;
  }
  if (!payload.empty()) node->payload.assign(payload.data(), payload.size());
  if (is_new) size_++;
  return is_new;
}

bool SuggestDict::Del(const std::string& str) {
  std::string lower;
  lower.reserve(str.size());
  for (auto c : str)
    lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

  TrieNode* node = &root_;
  std::vector<std::pair<TrieNode*, char>> path;
  path.reserve(lower.size());
  for (char c : lower) {
    auto it = node->children.find(c);
    if (it == node->children.end()) return false;
    path.emplace_back(node, c);
    node = it->second;
  }
  if (!node->is_terminal) return false;
  node->is_terminal = false;
  node->score = 0;
  gemini_search::RmString().swap(node->payload);
  size_--;

  // Bottom-up prune of empty non-terminal TrieNodes so high-churn FT.SUGDEL
  // reclaims all TrieNode memory back to RedisModule_Free / jemalloc.
  TrieNode* cur = node;
  for (auto it = path.rbegin(); it != path.rend(); ++it) {
    if (cur->is_terminal || !cur->children.empty()) break;
    TrieNode* parent = it->first;
    char edge = it->second;
    parent->children.erase(edge);
    delete cur;
    cur = parent;
  }
  return true;
}

std::vector<SuggestEntry> SuggestDict::Get(const std::string& prefix,
                                           bool fuzzy,
                                           size_t max_results) const {
  std::string lower;
  lower.reserve(prefix.size());
  for (auto c : prefix)
    lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

  std::vector<SuggestEntry> results;

  if (fuzzy) {
    CollectFuzzy(&root_, "", lower, 1, results);
  } else {
    const TrieNode* node = &root_;
    for (char c : lower) {
      auto it = node->children.find(c);
      if (it == node->children.end()) return {};
      node = it->second;
    }
    Collect(node, lower, results);
  }

  std::sort(results.begin(), results.end(),
            [](const SuggestEntry& a, const SuggestEntry& b) {
              if (a.score != b.score) return a.score > b.score;
              return a.str < b.str;
            });

  if (results.size() > max_results) results.resize(max_results);
  return results;
}

std::vector<SuggestEntry> SuggestDict::DumpAll() const {
  std::vector<SuggestEntry> out;
  out.reserve(size_);
  Collect(&root_, "", out);
  std::sort(out.begin(), out.end(),
            [](const SuggestEntry& a, const SuggestEntry& b) {
              return a.str < b.str;
            });
  return out;
}

size_t SuggestDict::Len() const { return size_; }

// =============================================================
// TermDict
// =============================================================

size_t TermDict::Add(const std::vector<std::string>& terms) {
  size_t added = 0;
  for (auto& t : terms) {
    if (terms_.emplace(t.data(), t.size()).second) added++;
  }
  return added;
}

size_t TermDict::Del(const std::vector<std::string>& terms) {
  size_t removed = 0;
  for (auto& t : terms) {
    auto it = terms_.find(t);
    if (it != terms_.end()) {
      terms_.erase(it);
      removed++;
    }
  }
  return removed;
}

std::vector<std::string> TermDict::Dump() const {
  std::vector<std::string> result;
  result.reserve(terms_.size());
  for (const auto& t : terms_) result.push_back(gemini_search::ToStdString(t));
  std::sort(result.begin(), result.end());
  return result;
}

bool TermDict::Contains(const std::string& term) const {
  return terms_.find(term) != terms_.end();
}

size_t TermDict::Size() const { return terms_.size(); }

std::unordered_set<std::string> TermDict::Terms() const {
  std::unordered_set<std::string> out;
  out.reserve(terms_.size());
  for (const auto& t : terms_) out.emplace(t.data(), t.size());
  return out;
}

// =============================================================
// SynonymMap
// =============================================================

void SynonymMap::Update(const std::string& group_id,
                        const std::vector<std::string>& terms) {
  auto it = groups_.find(group_id);
  if (it == groups_.end()) {
    it = groups_.emplace(gemini_search::ToRmString(group_id),
                         gemini_search::RmStringSet{}).first;
  }
  auto& group = it->second;
  for (auto& t : terms) group.emplace(t.data(), t.size());
}

std::vector<std::string> SynonymMap::Expand(const std::string& term) const {
  std::vector<std::string> result;
  for (auto& [gid, terms] : groups_) {
    if (terms.find(term) != terms.end()) {
      for (auto& t : terms) {
        if (std::string_view(t.data(), t.size()) != term) {
          result.push_back(gemini_search::ToStdString(t));
        }
      }
    }
  }
  std::sort(result.begin(), result.end());
  result.erase(std::unique(result.begin(), result.end()), result.end());
  return result;
}

std::vector<std::pair<std::string, std::vector<std::string>>>
SynonymMap::Dump() const {
  std::vector<std::pair<std::string, std::vector<std::string>>> result;
  for (auto& [gid, terms] : groups_) {
    std::vector<std::string> sorted_terms;
    sorted_terms.reserve(terms.size());
    for (const auto& t : terms) sorted_terms.push_back(gemini_search::ToStdString(t));
    std::sort(sorted_terms.begin(), sorted_terms.end());
    result.emplace_back(gemini_search::ToStdString(gid), std::move(sorted_terms));
  }
  std::sort(result.begin(), result.end());
  return result;
}
