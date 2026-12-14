#pragma once

#include "search_alloc.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <type_traits>

namespace gemini_search {

// Writers hold the index's exclusive lock. Large lists partition on the
// high ID bits so any insert/erase shifts at most 255 neighbors. Readers
// under a shared lock build one dense view for positional and WAND cursors.
template <typename T>
class PostingList {
  using Values = RmVector<T>;
  struct Blocks {
    RmMap<uint32_t, Values> pages;
    size_t count = 0;
    std::mutex mutex;
  };
  std::shared_ptr<Blocks> blocks_;
  mutable Values flat_;

  static uint32_t Id(const T& value) {
    if constexpr (std::is_same_v<T, uint32_t>) return value;
    else return value.doc_id;
  }

  static auto Find(Values& values, uint32_t id) {
    return std::lower_bound(values.begin(), values.end(), id,
                            [](const T& v, uint32_t key) { return Id(v) < key; });
  }

 public:
  PostingList() = default;
  PostingList(PostingList&&) noexcept = default;
  PostingList& operator=(PostingList&&) noexcept = default;

  size_t size() const { return blocks_ ? blocks_->count : flat_.size(); }
  bool empty() const { return size() == 0; }

  bool Insert(T value) {
    uint32_t id = Id(value);
    if (!blocks_ && flat_.size() >= 256) {
      blocks_ = std::allocate_shared<Blocks>(SearchAllocator<Blocks>{});
      for (auto v : flat_) blocks_->pages[Id(v) >> 8].push_back(v);
      blocks_->count = flat_.size();
      flat_.clear();
    }
    auto& values = blocks_ ? blocks_->pages[id >> 8] : flat_;
    if (values.empty() || Id(values.back()) < id) {
      values.push_back(value);
    } else {
      auto pos = Find(values, id);
      if (pos != values.end() && Id(*pos) == id) return false;
      values.insert(pos, value);
    }
    if (blocks_) {
      ++blocks_->count;
      flat_.clear();
    }
    return true;
  }

  bool Remove(uint32_t id, T* removed = nullptr) {
    Values* values = &flat_;
    if (blocks_) {
      auto it = blocks_->pages.find(id >> 8);
      if (it == blocks_->pages.end()) return false;
      values = &it->second;
    }
    auto pos = Find(*values, id);
    if (pos == values->end() || Id(*pos) != id) return false;
    if (removed) *removed = *pos;
    values->erase(pos);
    if (blocks_) {
      if (values->empty()) blocks_->pages.erase(id >> 8);
      --blocks_->count;
      flat_.clear();
      if (blocks_->count <= 128) {
        Values small;
        small.reserve(blocks_->count);
        for (const auto& [_, page] : blocks_->pages) small.insert(small.end(), page.begin(), page.end());
        blocks_.reset();
        flat_.swap(small);
      } else if (flat_.capacity() > blocks_->count * 4) {
        Values().swap(flat_);
      }
    }
    return true;
  }

  const Values& View() const {
    if (!blocks_) return flat_;
    std::lock_guard lock(blocks_->mutex);
    if (flat_.empty()) {
      flat_.reserve(blocks_->count);
      for (const auto& [_, page] : blocks_->pages) flat_.insert(flat_.end(), page.begin(), page.end());
    }
    return flat_;
  }

  template <class Fn>
  void Update(Fn fn) {
    if (blocks_) {
      flat_.clear();
      for (auto& [_, page] : blocks_->pages) for (auto& value : page) fn(value);
    } else {
      for (auto& value : flat_) fn(value);
    }
  }

  size_t MemoryUsage() const {
    if (!blocks_) return flat_.capacity() * sizeof(T);
    std::lock_guard lock(blocks_->mutex);
    size_t bytes = sizeof(Blocks) + flat_.capacity() * sizeof(T);
    for (const auto& [_, page] : blocks_->pages) {
      bytes += sizeof(Values) + 4 * sizeof(void*) + page.capacity() * sizeof(T);
    }
    return bytes;
  }
};

}  // namespace gemini_search
