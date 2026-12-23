#include "suggest_dict.h"

#include <algorithm>
#include <cctype>
#include <cmath>

// =============================================================
// SuggestDict
// =============================================================

SuggestDict::TrieNode::~TrieNode() {
  if (children.empty()) return;
  std::vector<TrieNode*> pending;
  for (auto& [_, child] : children) pending.push_back(child);
  while (!pending.empty()) {
    auto* node = pending.back();
    pending.pop_back();
    for (auto& [_, child] : node->children) pending.push_back(child);
    node->children.clear();  // The destructor now sees a leaf.
    delete node;
  }
}

size_t SuggestDict::NodeCount() const {
  std::vector<const TrieNode*> pending{&root_};
  size_t count = 0;
  while (!pending.empty()) {
    auto* node = pending.back();
    pending.pop_back();
    ++count;
    for (const auto& [_, child] : node->children) pending.push_back(child);
  }
  return count;
}

// A single substitution, insertion or deletion is allowed for FUZZY.
static bool WithinOneEdit(std::string_view a, std::string_view b) {
  if (a.size() < b.size()) std::swap(a, b);
  if (a.size() - b.size() > 1) return false;
  size_t i = 0;
  while (i < b.size() && a[i] == b[i]) ++i;
  if (i == b.size()) return true;
  return a.substr(i + 1) == b.substr(i + (a.size() == b.size()));
}

void SuggestDict::Collect(const TrieNode* node, std::string prefix, std::vector<SuggestEntry>& out,
                          const std::string* fuzzy_target) const {
  struct Step {
    const TrieNode* node;
    size_t parent_len;
    char edge;
    bool matched;
  };
  std::vector<Step> pending{{node, prefix.size(), 0, !fuzzy_target}};
  while (!pending.empty()) {
    auto step = pending.back();
    pending.pop_back();
    prefix.resize(step.parent_len);
    if (step.node != node) prefix.push_back(step.edge);
    if (!step.matched) {
      step.matched = (!prefix.empty() || fuzzy_target->empty()) && WithinOneEdit(prefix, *fuzzy_target);
      if (!step.matched && prefix.size() > fuzzy_target->size()) continue;
    }
    if (step.matched && step.node->is_terminal) {
      out.push_back({prefix, step.node->score, gemini_search::ToStdString(step.node->payload)});
    }
    for (const auto& [edge, child] : step.node->children) {
      pending.push_back({child, prefix.size(), edge, step.matched});
    }
  }
}

bool SuggestDict::CanAdd(const std::string& str, double score, bool incr,
                         bool* out_is_new) const {
  if (out_is_new) *out_is_new = true;
  if (str.size() > kMaxSuggestionBytes || !std::isfinite(score)) return false;
  const TrieNode* node = &root_;
  for (char c : str) {
    char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto it = node->children.find(lc);
    if (it == node->children.end()) {
      return true;
    }
    node = it->second;
  }
  if (!node->is_terminal) {
    return true;
  }
  if (out_is_new) *out_is_new = false;
  if (incr) {
    double updated = node->score + score;
    if (!std::isfinite(updated)) return false;
  }
  return true;
}

bool SuggestDict::Add(const std::string& str, double score,
                      bool incr, const std::string& payload) {
  if (str.size() > kMaxSuggestionBytes || !std::isfinite(score)) return false;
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
  if (incr && !is_new) {
    double updated = node->score + score;
    if (!std::isfinite(updated)) return false;
    node->score = updated;
  } else {
    node->is_terminal = true;
    node->score = score;
  }
  if (!payload.empty()) node->payload.assign(payload.data(), payload.size());
  if (is_new) size_++;
  return is_new;
}

bool SuggestDict::Del(const std::string& str) {
  if (str.size() > kMaxSuggestionBytes) return false;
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
  // reclaims all TrieNode memory back to ValkeyModule_Free / jemalloc.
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
  if (prefix.size() > kMaxSuggestionBytes + (fuzzy ? 1 : 0)) return {};
  lower.reserve(prefix.size());
  for (auto c : prefix)
    lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

  std::vector<SuggestEntry> results;

  if (fuzzy) {
    Collect(&root_, "", results, &lower);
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
