#include "document_store.h"

#include <algorithm>
#include <chrono>
#include <utility>

int64_t DocumentStore::CurrentEpochMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch())
      .count();
}

bool DocumentStore::Add(std::string doc_id,
                        std::unordered_map<std::string, std::string> fields,
                        std::string payload, bool has_payload,
                        int64_t expire_at_ms) {
  if (expire_at_ms < 0) expire_at_ms = 0;
  gemini_search::RmStringMap<gemini_search::RmString> rm_fields;
  rm_fields.reserve(fields.size());
  for (const auto& [fk, fv] : fields) {
    rm_fields.emplace(gemini_search::ToRmString(fk), gemini_search::ToRmString(fv));
  }
  gemini_search::RmString rm_payload = gemini_search::ToRmString(payload);

  auto it = docs_.find(doc_id);
  if (it != docs_.end()) {
    bool was_expiring = it->second.expire_at_ms > 0;
    bool now_expiring = expire_at_ms > 0;
    if (was_expiring && !now_expiring) expiring_count_--;
    else if (!was_expiring && now_expiring) expiring_count_++;
    it->second.fields = std::move(rm_fields);
    it->second.payload = std::move(rm_payload);
    it->second.has_payload = has_payload;
    it->second.expire_at_ms = expire_at_ms;
    return false;
  }
  if (expire_at_ms > 0) expiring_count_++;
  gemini_search::RmString rm_id = gemini_search::ToRmString(doc_id);
  gemini_search::RmString key = rm_id;
  docs_.emplace(std::move(key),
                Document{std::move(rm_id), std::move(rm_fields),
                         std::move(rm_payload), has_payload, expire_at_ms});
  return true;
}

void DocumentStore::SetPayload(const std::string& doc_id, std::string payload) {
  auto it = docs_.find(doc_id);
  if (it != docs_.end()) {
    it->second.payload.assign(payload.data(), payload.size());
    it->second.has_payload = true;
  }
}

void DocumentStore::SetExpireAtMs(const std::string& doc_id,
                                  int64_t expire_at_ms) {
  if (expire_at_ms < 0) expire_at_ms = 0;
  auto it = docs_.find(doc_id);
  if (it == docs_.end()) return;
  bool was_expiring = it->second.expire_at_ms > 0;
  bool now_expiring = expire_at_ms > 0;
  if (was_expiring && !now_expiring) expiring_count_--;
  else if (!was_expiring && now_expiring) expiring_count_++;
  it->second.expire_at_ms = expire_at_ms;
}

bool DocumentStore::IsExpired(const std::string& doc_id, int64_t now_ms) const {
  if (expiring_count_ == 0) return false;
  auto it = docs_.find(doc_id);
  if (it == docs_.end()) return false;
  return it->second.expire_at_ms > 0 && now_ms >= it->second.expire_at_ms;
}

bool DocumentStore::HasAnyExpired(int64_t now_ms) const {
  if (expiring_count_ == 0) return false;
  for (const auto& [k, doc] : docs_) {
    if (doc.expire_at_ms > 0 && now_ms >= doc.expire_at_ms) return true;
  }
  return false;
}

std::vector<std::string> DocumentStore::NonExpiredIds(int64_t now_ms) const {
  if (expiring_count_ == 0) return AllIds();
  std::vector<std::string> ids;
  ids.reserve(docs_.size());
  for (const auto& [k, doc] : docs_) {
    if (doc.expire_at_ms == 0 || now_ms < doc.expire_at_ms) {
      ids.push_back(gemini_search::ToStdString(k));
    }
  }
  std::sort(ids.begin(), ids.end());
  return ids;
}

bool DocumentStore::Remove(const std::string& doc_id) {
  auto it = docs_.find(doc_id);
  if (it == docs_.end()) return false;
  if (it->second.expire_at_ms > 0) expiring_count_--;
  docs_.erase(it);
  return true;
}

const Document* DocumentStore::Get(const std::string& doc_id) const {
  auto it = docs_.find(doc_id);
  if (it == docs_.end()) return nullptr;
  return &it->second;
}

bool DocumentStore::Contains(const std::string& doc_id) const {
  return docs_.find(doc_id) != docs_.end();
}

size_t DocumentStore::Size() const { return docs_.size(); }

size_t DocumentStore::MemoryUsage(size_t sample_size) const {
  size_t base = sizeof(*this) + docs_.bucket_count() * sizeof(void*);
  if (docs_.empty()) return base;
  size_t limit = (sample_size > 0 && sample_size < docs_.size()) ? sample_size : docs_.size();
  size_t sampled = 0;
  size_t count = 0;
  for (const auto& [k, doc] : docs_) {
    sampled += sizeof(std::pair<const gemini_search::RmString, Document>) + sizeof(void*);
    sampled += k.capacity() + doc.id.capacity() + doc.payload.capacity();
    sampled += doc.fields.bucket_count() * sizeof(void*);
    for (const auto& [fk, fv] : doc.fields) {
      sampled += sizeof(std::pair<const gemini_search::RmString, gemini_search::RmString>) + sizeof(void*);
      sampled += fk.capacity() + fv.capacity();
    }
    if (++count >= limit) break;
  }
  if (count < docs_.size() && count > 0) {
    return base + static_cast<size_t>((static_cast<double>(sampled) / count) * docs_.size());
  }
  return base + sampled;
}

std::vector<std::string> DocumentStore::AllIds() const {
  std::vector<std::string> ids;
  ids.reserve(docs_.size());
  for (auto& [k, v] : docs_) {
    ids.push_back(gemini_search::ToStdString(k));
  }
  std::sort(ids.begin(), ids.end());
  return ids;
}

void DocumentStore::Clear() {
  docs_.clear();
  expiring_count_ = 0;
}
