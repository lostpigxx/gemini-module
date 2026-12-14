#include "ts_label_index.h"

#include <algorithm>
#include <iterator>

namespace gemini_ts {

namespace {

std::vector<uint64_t> IntersectSorted(const std::vector<uint64_t>& a, const std::vector<uint64_t>& b) {
  std::vector<uint64_t> res;
  res.reserve(std::min(a.size(), b.size()));
  std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(res));
  return res;
}

std::vector<uint64_t> DifferenceSorted(const std::vector<uint64_t>& a, const std::vector<uint64_t>& b) {
  std::vector<uint64_t> res;
  res.reserve(a.size());
  std::set_difference(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(res));
  return res;
}

std::vector<uint64_t> UnionSorted(const std::vector<uint64_t>& a, const std::vector<uint64_t>& b) {
  std::vector<uint64_t> res;
  res.reserve(a.size() + b.size());
  std::set_union(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(res));
  return res;
}

bool ParseValueList(const std::string& rhs, std::vector<std::string>* out) {
  if (rhs.size() < 2 || rhs.front() != '(' || rhs.back() != ')') return false;
  std::string inner = rhs.substr(1, rhs.size() - 2);
  if (inner.empty()) return false;
  out->clear();
  size_t pos = 0;
  while (pos <= inner.size()) {
    size_t comma = inner.find(',', pos);
    if (comma == std::string::npos) {
      out->push_back(inner.substr(pos));
      break;
    }
    out->push_back(inner.substr(pos, comma - pos));
    pos = comma + 1;
  }
  return !out->empty();
}

}  // namespace

bool ParseFilterExpr(const std::string& expr, LabelFilter* out) {
  if (!out || expr.empty()) return false;
  size_t neq_pos = expr.find("!=");
  size_t eq_pos = expr.find('=');

  bool is_neq = false;
  size_t op_pos = std::string::npos;
  size_t op_len = 0;

  if (neq_pos != std::string::npos && (eq_pos == std::string::npos || neq_pos < eq_pos)) {
    is_neq = true;
    op_pos = neq_pos;
    op_len = 2;
  } else if (eq_pos != std::string::npos) {
    is_neq = false;
    op_pos = eq_pos;
    op_len = 1;
  } else {
    return false;
  }

  if (op_pos == 0) return false;
  out->key = expr.substr(0, op_pos);
  out->value.clear();
  out->values.clear();

  std::string rhs = expr.substr(op_pos + op_len);
  if (rhs.empty()) {
    out->op = is_neq ? LabelFilter::Op::kExists : LabelFilter::Op::kNotExists;
    return true;
  }

  if (rhs.front() == '(') {
    if (!ParseValueList(rhs, &out->values)) return false;
    out->op = is_neq ? LabelFilter::Op::kNotIn : LabelFilter::Op::kIn;
    return true;
  }

  out->value = std::move(rhs);
  out->op = is_neq ? LabelFilter::Op::kNotEq : LabelFilter::Op::kEq;
  return true;
}

void DbLabelIndex::InsertPosting(std::vector<uint64_t>* list, uint64_t id) {
  auto it = std::lower_bound(list->begin(), list->end(), id);
  if (it == list->end() || *it != id) {
    list->insert(it, id);
  }
}

void DbLabelIndex::ErasePosting(std::vector<uint64_t>* list, uint64_t id) {
  auto it = std::lower_bound(list->begin(), list->end(), id);
  if (it != list->end() && *it == id) {
    list->erase(it);
  }
}

// Track logical payload incrementally so INFO never scans all labels.
// Count two postings per label, excluding hash overhead and spare capacity.
static size_t LabelBytes(const Label& l) {
  return sizeof(Label) + l.key.size() + l.value.size() + 2 * sizeof(uint64_t);
}

static size_t KeyBytes(const std::string& key) {
  return 2 * (sizeof(std::string) + key.size() + sizeof(uint64_t)) + sizeof(std::vector<Label>) + sizeof(uint64_t);
}

void DbLabelIndex::RemovePostingsForId(uint64_t id, const std::vector<Label>& labels) {
  for (const auto& l : labels) {
    estimated_bytes_ -= LabelBytes(l);
    auto pit = postings_.find(l.key);
    if (pit != postings_.end()) {
      auto vit = pit->second.find(l.value);
      if (vit != pit->second.end()) {
        ErasePosting(&vit->second, id);
        if (vit->second.empty()) pit->second.erase(vit);
      }
      if (pit->second.empty()) postings_.erase(pit);
    }
    auto eit = label_exists_.find(l.key);
    if (eit != label_exists_.end()) {
      ErasePosting(&eit->second, id);
      if (eit->second.empty()) label_exists_.erase(eit);
    }
  }
}

void DbLabelIndex::AddPostingsForId(uint64_t id, const std::vector<Label>& labels) {
  for (const auto& l : labels) {
    estimated_bytes_ += LabelBytes(l);
    InsertPosting(&postings_[l.key][l.value], id);
    InsertPosting(&label_exists_[l.key], id);
  }
}

void DbLabelIndex::Upsert(const std::string& key, const std::vector<Label>& labels) {
  auto it = key_to_id_.find(key);
  if (it != key_to_id_.end()) {
    uint64_t id = it->second;
    auto lit = id_to_labels_.find(id);
    if (lit != id_to_labels_.end()) {
      RemovePostingsForId(id, lit->second);
      lit->second = labels;
    } else {
      id_to_labels_[id] = labels;
    }
    AddPostingsForId(id, labels);
    return;
  }

  estimated_bytes_ += KeyBytes(key);
  uint64_t id = next_id_++;
  key_to_id_.emplace(key, id);
  id_to_key_.emplace(id, key);
  id_to_labels_.emplace(id, labels);
  AddPostingsForId(id, labels);
}

void DbLabelIndex::Remove(const std::string& key) {
  auto it = key_to_id_.find(key);
  if (it == key_to_id_.end()) return;
  uint64_t id = it->second;
  auto lit = id_to_labels_.find(id);
  if (lit != id_to_labels_.end()) {
    RemovePostingsForId(id, lit->second);
    id_to_labels_.erase(lit);
  }
  estimated_bytes_ -= KeyBytes(key);
  id_to_key_.erase(id);
  key_to_id_.erase(it);
}

void DbLabelIndex::Rename(const std::string& old_key, const std::string& new_key) {
  if (old_key == new_key) return;
  auto it = key_to_id_.find(old_key);
  if (it == key_to_id_.end()) return;
  uint64_t id = it->second;
  // If new_key already existed, remove it first.
  Remove(new_key);
  estimated_bytes_ -= KeyBytes(old_key);
  estimated_bytes_ += KeyBytes(new_key);
  key_to_id_.erase(old_key);
  key_to_id_.emplace(new_key, id);
  id_to_key_[id] = new_key;
}

void DbLabelIndex::Clear() {
  estimated_bytes_ = 0;
  key_to_id_.clear();
  id_to_key_.clear();
  id_to_labels_.clear();
  postings_.clear();
  label_exists_.clear();
}

bool DbLabelIndex::Query(const std::vector<LabelFilter>& filters, std::vector<std::string>* out_keys) const {
  out_keys->clear();

  // Gather positive posting views without copying kEq posting lists.
  static const std::vector<uint64_t> kEmptyPosting;
  std::vector<std::vector<uint64_t>> owned_unions;
  owned_unions.reserve(filters.size());
  std::vector<const std::vector<uint64_t>*> positive_views;
  positive_views.reserve(filters.size());
  for (const auto& f : filters) {
    if (!f.IsPositive()) continue;
    auto pit = postings_.find(f.key);
    if (pit == postings_.end()) {
      positive_views.push_back(&kEmptyPosting);
      continue;
    }
    if (f.op == LabelFilter::Op::kEq) {
      auto vit = pit->second.find(f.value);
      positive_views.push_back(vit != pit->second.end() ? &vit->second : &kEmptyPosting);
    } else if (f.op == LabelFilter::Op::kIn) {
      std::vector<uint64_t> merged;
      for (const auto& v : f.values) {
        auto vit = pit->second.find(v);
        if (vit != pit->second.end()) {
          merged = merged.empty() ? vit->second : UnionSorted(merged, vit->second);
        }
      }
      owned_unions.push_back(std::move(merged));
      positive_views.push_back(&owned_unions.back());
    }
  }

  if (positive_views.empty()) {
    return false;  // At least one positive matcher is required.
  }

  // Sort positive views by size ascending for fast early termination.
  std::sort(positive_views.begin(), positive_views.end(),
            [](const auto* a, const auto* b) { return a->size() < b->size(); });

  if (positive_views[0]->empty()) return true;
  std::vector<uint64_t> result = *positive_views[0];
  for (size_t i = 1; i < positive_views.size() && !result.empty(); i++) {
    result = IntersectSorted(result, *positive_views[i]);
  }
  if (result.empty()) return true;

  // Apply remaining non-positive filters.
  for (const auto& f : filters) {
    if (result.empty()) break;
    if (f.IsPositive()) continue;

    switch (f.op) {
      case LabelFilter::Op::kExists: {
        auto eit = label_exists_.find(f.key);
        if (eit == label_exists_.end()) {
          result.clear();
        } else {
          result = IntersectSorted(result, eit->second);
        }
        break;
      }
      case LabelFilter::Op::kNotExists: {
        auto eit = label_exists_.find(f.key);
        if (eit != label_exists_.end()) {
          result = DifferenceSorted(result, eit->second);
        }
        break;
      }
      case LabelFilter::Op::kNotEq: {
        auto pit = postings_.find(f.key);
        if (pit != postings_.end()) {
          auto vit = pit->second.find(f.value);
          if (vit != pit->second.end()) {
            result = DifferenceSorted(result, vit->second);
          }
        }
        break;
      }
      case LabelFilter::Op::kNotIn: {
        auto pit = postings_.find(f.key);
        if (pit != postings_.end()) {
          for (const auto& v : f.values) {
            auto vit = pit->second.find(v);
            if (vit != pit->second.end()) {
              result = DifferenceSorted(result, vit->second);
              if (result.empty()) break;
            }
          }
        }
        break;
      }
      default:
        break;
    }
  }

  out_keys->reserve(result.size());
  for (uint64_t id : result) {
    auto it = id_to_key_.find(id);
    if (it != id_to_key_.end()) {
      out_keys->push_back(it->second);
    }
  }
  std::sort(out_keys->begin(), out_keys->end());
  return true;
}

LabelIndexManager& LabelIndexManager::Instance() {
  static LabelIndexManager mgr;
  return mgr;
}

DbLabelIndex& LabelIndexManager::GetDb(int dbid) { return dbs_[dbid]; }

void LabelIndexManager::ClearDb(int dbid) {
  auto it = dbs_.find(dbid);
  if (it != dbs_.end()) {
    it->second.Clear();
  }
}

void LabelIndexManager::SwapDb(int db1, int db2) {
  if (db1 == db2) return;
  auto tmp = std::move(dbs_[db1]);
  dbs_[db1] = std::move(dbs_[db2]);
  dbs_[db2] = std::move(tmp);
}

void LabelIndexManager::ClearAll() { dbs_.clear(); }

size_t LabelIndexManager::EstimatedBytes() const {
  size_t total = 0;
  for (const auto& kv : dbs_) total += kv.second.EstimatedBytes();
  return total;
}

size_t LabelIndexManager::TotalSeries() const {
  size_t total = 0;
  for (const auto& kv : dbs_) {
    total += kv.second.SeriesCount();
  }
  return total;
}

}  // namespace gemini_ts
