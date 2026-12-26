#pragma once

#include "search_alloc.h"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <memory>
#include <type_traits>

namespace gemini_search {

// Writers hold the index's exclusive lock. Large lists partition on the
// high ID bits so any insert/erase shifts at most 255 neighbors. Readers
// hold the shared lock for the lifetime of their page iterators.
template <typename T>
class PostingList {
  using Values = RmVector<T>;
  using Pages = RmMap<uint32_t, Values>;
  using Page = typename Pages::const_iterator;
  struct Blocks {
    Pages pages;
    size_t count = 0;
  };
  std::shared_ptr<Blocks> blocks_;
  Values small_;

  static uint32_t Id(const T& value) {
    if constexpr (std::is_same_v<T, uint32_t>) return value;
    else return value.doc_id;
  }

  static auto Find(const Values& values, uint32_t id) {
    return std::lower_bound(values.begin(), values.end(), id,
                            [](const T& v, uint32_t key) { return Id(v) < key; });
  }

 public:
  PostingList() = default;
  PostingList(PostingList&&) noexcept = default;
  PostingList& operator=(PostingList&&) noexcept = default;

  size_t size() const { return blocks_ ? blocks_->count : small_.size(); }
  bool empty() const { return size() == 0; }

  bool Insert(T value) {
    uint32_t id = Id(value);
    if (!blocks_ && small_.size() >= 256) {
      blocks_ = std::allocate_shared<Blocks>(SearchAllocator<Blocks>{});
      for (auto v : small_) blocks_->pages[Id(v) >> 8].push_back(v);
      blocks_->count = small_.size();
      Values().swap(small_);
    }
    auto& values = blocks_ ? blocks_->pages[id >> 8] : small_;
    if (values.empty() || Id(values.back()) < id) {
      values.push_back(value);
    } else {
      auto pos = Find(values, id);
      if (pos != values.end() && Id(*pos) == id) return false;
      values.insert(pos, value);
    }
    if (blocks_) ++blocks_->count;
    return true;
  }

  bool Remove(uint32_t id, T* removed = nullptr) {
    Values* values = &small_;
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
      if (blocks_->count <= 128) {
        Values small;
        small.reserve(blocks_->count);
        for (const auto& [_, page] : blocks_->pages) small.insert(small.end(), page.begin(), page.end());
        blocks_.reset();
        small_.swap(small);
      }
    }
    return true;
  }

  class const_iterator {
    friend class PostingList;
    const Pages* pages_ = nullptr;
    Page page_{};
    const T* current_ = nullptr;
    const T* limit_ = nullptr;

    explicit const_iterator(const Values& values, size_t offset)
        : current_(values.data() + offset), limit_(values.data() + values.size()) {}
    const_iterator(const Pages& pages, Page page, size_t offset)
        : const_iterator(page->second, offset) {
      pages_ = &pages;
      page_ = page;
    }

   public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = T;
    using difference_type = std::ptrdiff_t;
    using pointer = const T*;
    using reference = const T&;

    const_iterator() = default;
    reference operator*() const { return *current_; }
    pointer operator->() const { return current_; }
    bool operator==(const const_iterator& other) const { return current_ == other.current_; }
    const_iterator& operator++() {
      if (++current_ == limit_) {
        if (pages_ && ++page_ != pages_->end()) {
          current_ = page_->second.data();
          limit_ = current_ + page_->second.size();
        } else {
          current_ = nullptr;
        }
      }
      return *this;
    }
    const_iterator operator++(int) {
      auto prev = *this;
      ++*this;
      return prev;
    }

    // Advances this iterator forward to the first entry with Id >= id.
    // Caller must ensure current_ != nullptr and Id(*current_) < id.
    void AdvanceTo(const PostingList& list, uint32_t id) {
      if (limit_ && Id(*(limit_ - 1)) >= id) {
        size_t step = 1;
        const T* lo = current_;
        const T* hi = lo + 1;
        while (hi < limit_ && Id(*hi) < id) {
          lo = hi;
          step <<= 1;
          hi = (static_cast<size_t>(limit_ - lo) > step) ? (lo + step) : limit_;
        }
        current_ = std::lower_bound(lo, hi, id, [](const T& v, uint32_t key) { return Id(v) < key; });
        return;
      }
      if (pages_) {
        const uint32_t target_page = id >> 8;
        auto next_page = std::next(page_);
        if (next_page != pages_->end() && next_page->first == target_page) {
          page_ = next_page;
          const auto& vals = page_->second;
          auto pos = Find(vals, id);
          if (pos != vals.end()) {
            current_ = vals.data() + (pos - vals.begin());
            limit_ = vals.data() + vals.size();
            return;
          }
          if (++page_ != pages_->end()) {
            current_ = page_->second.data();
            limit_ = current_ + page_->second.size();
          } else {
            current_ = nullptr;
            limit_ = nullptr;
          }
          return;
        }
      }
      *this = list.LowerBound(id);
    }
  };

  // Stateful cursor for fast membership/payload lookups over candidate ID streams.
  // Exploits monotonic IDs via in-page galloping (zero tree lookup) and automatically
  // falls back to LowerBound() if the stream is non-monotonic.
  class Cursor {
    const PostingList* list_ = nullptr;
    const_iterator it_{};
    uint32_t last_query_ = 0;
    bool initialized_ = false;

   public:
    explicit Cursor(const PostingList* list = nullptr) : list_(list) {}

    const T* Find(uint32_t id) {
      if (!list_) return nullptr;
      if (!initialized_) {
        it_ = list_->LowerBound(id);
        initialized_ = true;
        last_query_ = id;
      } else if (id < last_query_) {
        it_ = list_->LowerBound(id);
        last_query_ = id;
      } else {
        last_query_ = id;
        if (!it_.current_) return nullptr;
        if (Id(*it_.current_) < id) {
          it_.AdvanceTo(*list_, id);
        }
      }
      return (it_.current_ && Id(*it_.current_) == id) ? it_.current_ : nullptr;
    }
  };

  const_iterator begin() const { return AtOffset(0); }
  const_iterator end() const { return {}; }

  // Positional LIMIT skips whole pages, including partially filled ones.
  const_iterator AtOffset(size_t offset) const {
    if (offset >= size()) return end();
    if (!blocks_) return const_iterator(small_, offset);
    const auto& pages = blocks_->pages;
    for (auto it = pages.begin(); it != pages.end(); ++it) {
      if (offset < it->second.size()) return const_iterator(pages, it, offset);
      offset -= it->second.size();
    }
    return end();
  }

  // Seek by document ID in the page directory, then within at most 256 values.
  const_iterator LowerBound(uint32_t id) const {
    if (!blocks_) {
      auto pos = Find(small_, id);
      if (pos == small_.end()) return end();
      return const_iterator(small_, pos - small_.begin());
    }
    const auto& pages = blocks_->pages;
    auto page = pages.lower_bound(id >> 8);
    if (page == pages.end()) return end();
    if (page->first != (id >> 8)) return const_iterator(pages, page, 0);
    const auto& values = page->second;
    auto pos = Find(values, id);
    if (pos != values.end()) return const_iterator(pages, page, pos - values.begin());
    if (++page == pages.end()) return end();
    return const_iterator(pages, page, 0);
  }

  template <class Fn>
  void Update(Fn fn) {
    if (blocks_) {
      for (auto& [_, page] : blocks_->pages) for (auto& value : page) fn(value);
    } else {
      for (auto& value : small_) fn(value);
    }
  }

  size_t MemoryUsage() const {
    if (!blocks_) return small_.capacity() * sizeof(T);
    size_t bytes = sizeof(Blocks);
    for (const auto& [_, page] : blocks_->pages) {
      bytes += sizeof(Values) + 4 * sizeof(void*) + page.capacity() * sizeof(T);
    }
    return bytes;
  }
};

}  // namespace gemini_search
