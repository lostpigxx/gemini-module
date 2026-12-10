#pragma once

#include "search_alloc.h"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// Compact flat field map backed by a single contiguous RmVector of (key, value) pairs.
// Replaces per-document std::unordered_map (eliminating bucket arrays & per-entry node mallocs).
class FlatRmStringMap {
 public:
  using value_type = std::pair<gemini_search::RmString, gemini_search::RmString>;
  using container_type = gemini_search::RmVector<value_type>;
  using iterator = container_type::iterator;
  using const_iterator = container_type::const_iterator;

  size_t size() const { return items_.size(); }
  bool empty() const { return items_.empty(); }
  size_t capacity() const { return items_.capacity(); }
  void reserve(size_t n) { items_.reserve(n); }
  void clear() { items_.clear(); }

  iterator begin() { return items_.begin(); }
  iterator end() { return items_.end(); }
  const_iterator begin() const { return items_.begin(); }
  const_iterator end() const { return items_.end(); }

  const_iterator find(std::string_view key) const {
    for (auto it = items_.begin(); it != items_.end(); ++it) {
      if (it->first.size() == key.size() &&
          std::char_traits<char>::compare(it->first.data(), key.data(), key.size()) == 0) {
        return it;
      }
    }
    return items_.end();
  }

  iterator find(std::string_view key) {
    for (auto it = items_.begin(); it != items_.end(); ++it) {
      if (it->first.size() == key.size() &&
          std::char_traits<char>::compare(it->first.data(), key.data(), key.size()) == 0) {
        return it;
      }
    }
    return items_.end();
  }

  size_t count(std::string_view key) const { return find(key) != items_.end() ? 1 : 0; }

  const gemini_search::RmString& at(std::string_view key) const {
    auto it = find(key);
    if (it == items_.end()) {
#ifdef __cpp_exceptions
      throw std::out_of_range("FlatRmStringMap::at");
#else
      static const gemini_search::RmString kEmpty;
      return kEmpty;
#endif
    }
    return it->second;
  }

  gemini_search::RmString& at(std::string_view key) {
    auto it = find(key);
    if (it == items_.end()) {
#ifdef __cpp_exceptions
      throw std::out_of_range("FlatRmStringMap::at");
#else
      static gemini_search::RmString kEmpty;
      kEmpty.clear();
      return kEmpty;
#endif
    }
    return it->second;
  }

  void emplace_unique(gemini_search::RmString k, gemini_search::RmString v) {
    items_.emplace_back(std::move(k), std::move(v));
  }

  void emplace(gemini_search::RmString k, gemini_search::RmString v) {
    auto it = find(std::string_view(k.data(), k.size()));
    if (it != items_.end()) {
      it->second = std::move(v);
      return;
    }
    items_.emplace_back(std::move(k), std::move(v));
  }

 private:
  container_type items_;
};

struct Document {
  gemini_search::RmString id;
  FlatRmStringMap fields;
  gemini_search::RmString payload;
  bool has_payload = false;
  int64_t expire_at_ms = 0;  // 0 = no expiration; > 0 = Unix epoch ms

  std::unordered_map<std::string, std::string> FieldsCopy() const {
    std::unordered_map<std::string, std::string> out;
    out.reserve(fields.size());
    for (const auto& [k, v] : fields) {
      out.emplace(gemini_search::ToStdString(k), gemini_search::ToStdString(v));
    }
    return out;
  }
};

class DocumentStore {
  gemini_search::RmStringMap<Document> docs_;
  size_t expiring_count_ = 0;

 public:
  bool Add(std::string doc_id,
           std::unordered_map<std::string, std::string> fields,
           std::string payload = {}, bool has_payload = false,
           int64_t expire_at_ms = 0);
  void SetPayload(const std::string& doc_id, std::string payload);
  void SetExpireAtMs(const std::string& doc_id, int64_t expire_at_ms);
  bool HasExpiringDocs() const { return expiring_count_ > 0; }
  bool IsExpired(const std::string& doc_id, int64_t now_ms) const;
  bool HasAnyExpired(int64_t now_ms) const;
  std::vector<std::string> NonExpiredIds(int64_t now_ms) const;
  static int64_t CurrentEpochMs();

  bool Remove(const std::string& doc_id);
  const Document* Get(const std::string& doc_id) const;
  bool Contains(const std::string& doc_id) const;
  size_t Size() const;
  size_t MemoryUsage(size_t sample_size = 0) const;
  std::vector<std::string> AllIds() const;
  void Clear();
};
