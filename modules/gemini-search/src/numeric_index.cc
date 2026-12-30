#include "numeric_index.h"

#include <algorithm>

uint32_t NumericIndex::InternDoc(const std::string& doc_id) {
  auto it = str_to_id_.find(doc_id);
  if (it != str_to_id_.end()) return it->second;
  uint32_t did = 0;
  if (!free_ids_.empty()) {
    did = free_ids_.back();
    free_ids_.pop_back();
    id_to_str_[did] = doc_id;
    ref_count_[did] = 0;
    doc_val_[did] = 0.0;
    doc_val_state_[did] = 0;
  } else {
    did = static_cast<uint32_t>(id_to_str_.size());
    id_to_str_.push_back(doc_id);
    ref_count_.push_back(0);
    doc_val_.push_back(0.0);
    doc_val_state_.push_back(0);
  }
  str_to_id_[doc_id] = did;
  return did;
}

void NumericIndex::ReleaseDocRef(uint32_t did) {
  if (ref_count_[did] > 0) ref_count_[did]--;
  if (ref_count_[did] == 0) {
    str_to_id_.erase(id_to_str_[did]);
    id_to_str_[did].clear();
    doc_val_state_[did] = 0;
    doc_multi_vals_.erase(did);
    free_ids_.push_back(did);
  }
}

void NumericIndex::Add(double value, const std::string& doc_id) {
  uint32_t did = InternDoc(doc_id);
  auto& vec = entries_[value];
  bool inserted = false;
  if (vec.empty() || vec.back() < did) {
    vec.push_back(did);
    inserted = true;
  } else {
    auto pos = std::lower_bound(vec.begin(), vec.end(), did);
    if (pos == vec.end() || *pos != did) {
      vec.insert(pos, did);
      inserted = true;
    }
  }
  if (inserted) {
    ref_count_[did]++;
    if (doc_val_state_[did] == 0) {
      doc_val_[did] = value;
      doc_val_state_[did] = 1;
    } else if (doc_val_state_[did] == 1) {
      auto& mv = doc_multi_vals_[did];
      mv.clear();
      mv.push_back(doc_val_[did]);
      mv.push_back(value);
      doc_val_state_[did] = 2;
    } else {
      doc_multi_vals_[did].push_back(value);
    }
  }
}

bool NumericIndex::Remove(double value, const std::string& doc_id) {
  auto dit = str_to_id_.find(doc_id);
  if (dit == str_to_id_.end()) return false;
  uint32_t did = dit->second;
  auto it = entries_.find(value);
  if (it == entries_.end()) return false;
  auto& vec = it->second;
  auto pos = std::lower_bound(vec.begin(), vec.end(), did);
  if (pos == vec.end() || *pos != did) return false;
  vec.erase(pos);
  if (vec.empty()) entries_.erase(it);

  if (doc_val_state_[did] == 2) {
    auto mit = doc_multi_vals_.find(did);
    if (mit != doc_multi_vals_.end()) {
      auto& mv = mit->second;
      for (size_t i = 0; i < mv.size(); i++) {
        if (mv[i] == value) {
          mv[i] = mv.back();
          mv.pop_back();
          break;
        }
      }
      if (mv.size() == 1) {
        doc_val_[did] = mv[0];
        doc_val_state_[did] = 1;
        doc_multi_vals_.erase(mit);
      } else if (mv.empty()) {
        doc_val_state_[did] = 0;
        doc_multi_vals_.erase(mit);
      }
    }
  } else if (doc_val_state_[did] == 1) {
    doc_val_state_[did] = 0;
  }

  ReleaseDocRef(did);
  return true;
}

bool NumericIndex::MatchesDoc(const std::string& doc_id, double min,
                              bool min_exclusive, double max,
                              bool max_exclusive) const {
  auto dit = str_to_id_.find(doc_id);
  if (dit == str_to_id_.end()) return false;
  uint32_t did = dit->second;
  uint8_t st = doc_val_state_[did];
  auto in_range = [&](double v) {
    if (min_exclusive ? (v <= min) : (v < min)) return false;
    if (max_exclusive ? (v >= max) : (v > max)) return false;
    return true;
  };
  if (st == 1) {
    return in_range(doc_val_[did]);
  }
  if (st == 2) {
    auto mit = doc_multi_vals_.find(did);
    if (mit == doc_multi_vals_.end()) return false;
    for (double v : mit->second) {
      if (in_range(v)) return true;
    }
  }
  return false;
}

std::vector<std::string> NumericIndex::RangeQuery(double min,
                                                   bool min_exclusive,
                                                   double max,
                                                   bool max_exclusive) const {
  auto lo = min_exclusive ? entries_.upper_bound(min)
                          : entries_.lower_bound(min);

  std::vector<uint32_t> merged;
  for (auto it = lo; it != entries_.end(); ++it) {
    if (max_exclusive ? it->first >= max : it->first > max) break;
    merged.insert(merged.end(), it->second.begin(), it->second.end());
  }
  if (merged.empty()) return {};
  std::sort(merged.begin(), merged.end());
  merged.erase(std::unique(merged.begin(), merged.end()), merged.end());
  std::vector<std::string> out;
  out.reserve(merged.size());
  for (uint32_t did : merged) out.push_back(id_to_str_[did]);
  std::sort(out.begin(), out.end());
  return out;
}

size_t NumericIndex::Size() const { return entries_.size(); }

void NumericIndex::Clear() {
  id_to_str_.clear();
  ref_count_.clear();
  non_scalar_docs_.clear();
  free_ids_.clear();
  str_to_id_.clear();
  entries_.clear();
  doc_val_.clear();
  doc_val_state_.clear();
  doc_multi_vals_.clear();
}

NumericIndex& NumericFieldIndices::GetOrCreate(const std::string& field_name) {
  return field_indices_[field_name];
}

const NumericIndex* NumericFieldIndices::Get(
    const std::string& field_name) const {
  auto it = field_indices_.find(field_name);
  if (it == field_indices_.end()) return nullptr;
  return &it->second;
}

void NumericFieldIndices::Clear() { field_indices_.clear(); }
