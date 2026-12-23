#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

#ifdef REDIS_CRDT_TESTING

inline void* RMAlloc(size_t n) { return std::malloc(n == 0 ? 1 : n); }
inline void* RMCalloc(size_t count, size_t size) { return std::calloc(count == 0 ? 1 : count, size == 0 ? 1 : size); }
inline void* RMRealloc(void* p, size_t n) { return std::realloc(p, n == 0 ? 1 : n); }
inline void RMFree(void* p) { std::free(p); }

#else

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _CRDT_ALLOC_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _CRDT_ALLOC_API_DEFINED
#undef VALKEYMODULE_API
#undef _CRDT_ALLOC_API_DEFINED
#endif

inline void* RMAlloc(size_t n) { return ValkeyModule_Alloc(n == 0 ? 1 : n); }
inline void* RMCalloc(size_t count, size_t size) {
  return ValkeyModule_Calloc(count == 0 ? 1 : count, size == 0 ? 1 : size);
}
inline void* RMRealloc(void* p, size_t n) { return ValkeyModule_Realloc(p, n == 0 ? 1 : n); }
inline void RMFree(void* p) { ValkeyModule_Free(p); }

#endif

namespace gemini_crdt {

// Routes STL container memory through ValkeyModule_Alloc so that CRDT state is accounted in used_memory.
// On 64-bit macOS/Linux (system malloc & jemalloc), allocations >= 16 bytes are 16-byte aligned
// (__STDCPP_DEFAULT_NEW_ALIGNMENT__), which covers __int128_t (FoldedCounter) even where max_align_t is 8.
inline constexpr size_t kRmMaxAlign =
    alignof(std::max_align_t) > size_t{__STDCPP_DEFAULT_NEW_ALIGNMENT__}
        ? alignof(std::max_align_t)
        : size_t{__STDCPP_DEFAULT_NEW_ALIGNMENT__};

template <typename T>
struct RmAllocator {
  static_assert(alignof(T) <= kRmMaxAlign, "RmAllocator does not support over-aligned types");
  using value_type = T;

  RmAllocator() noexcept = default;
  template <typename U>
  constexpr RmAllocator(const RmAllocator<U>&) noexcept {}

  T* allocate(size_t n) {
    if (n > std::numeric_limits<size_t>::max() / sizeof(T)) {
      std::abort();
    }
    void* p = RMAlloc(n * sizeof(T));
    if (!p) std::abort();
    return static_cast<T*>(p);
  }

  void deallocate(T* p, size_t) noexcept { RMFree(p); }

  template <typename U>
  bool operator==(const RmAllocator<U>&) const noexcept {
    return true;
  }
  template <typename U>
  bool operator!=(const RmAllocator<U>&) const noexcept {
    return false;
  }
};

template <typename T>
using RmVector = std::vector<T, RmAllocator<T>>;

template <typename K, typename V, typename Cmp = std::less<K>>
using RmMap = std::map<K, V, Cmp, RmAllocator<std::pair<const K, V>>>;

template <typename K, typename Cmp = std::less<K>>
using RmSet = std::set<K, Cmp, RmAllocator<K>>;

using RmString = std::basic_string<char, std::char_traits<char>, RmAllocator<char>>;

// Compact small-vector for trivially copyable elements (Dot, Interval). Stores up to `InlineCap`
// elements inline without any heap allocation; spills to RMAlloc/RMFree when larger.
template <typename T, size_t InlineCap = 1>
class RmSmallVec {
  static_assert(std::is_trivially_copyable_v<T>, "RmSmallVec requires trivially copyable T");
  static_assert(alignof(T) <= kRmMaxAlign, "RmSmallVec does not support over-aligned types");
  static_assert(InlineCap >= 1, "InlineCap must be at least 1");

 public:
  using value_type = T;
  using iterator = T*;
  using const_iterator = const T*;

  RmSmallVec() noexcept = default;
  RmSmallVec(std::initializer_list<T> init) {
    reserve(init.size());
    for (const T& v : init) push_back(v);
  }
  RmSmallVec(const RmSmallVec& o) {
    reserve(o.size_);
    if (o.size_ > 0) std::memcpy(data_, o.data_, o.size_ * sizeof(T));
    size_ = o.size_;
  }
  RmSmallVec(RmSmallVec&& o) noexcept {
    if (o.IsInline()) {
      if (o.size_ > 0) std::memcpy(inline_, o.inline_, o.size_ * sizeof(T));
      data_ = inline_;
      size_ = o.size_;
      cap_ = InlineCap;
    } else {
      data_ = o.data_;
      size_ = o.size_;
      cap_ = o.cap_;
      o.data_ = o.inline_;
      o.cap_ = InlineCap;
    }
    o.size_ = 0;
  }
  ~RmSmallVec() noexcept {
    if (!IsInline()) RMFree(data_);
  }

  RmSmallVec& operator=(const RmSmallVec& o) {
    if (this == &o) return *this;
    if (o.size_ > cap_) {
      if (!IsInline()) RMFree(data_);
      data_ = inline_;
      cap_ = InlineCap;
      size_ = 0;
      reserve(o.size_);
    }
    if (o.size_ > 0) std::memcpy(data_, o.data_, o.size_ * sizeof(T));
    size_ = o.size_;
    return *this;
  }
  RmSmallVec& operator=(RmSmallVec&& o) noexcept {
    if (this == &o) return *this;
    if (!IsInline()) RMFree(data_);
    if (o.IsInline()) {
      if (o.size_ > 0) std::memcpy(inline_, o.inline_, o.size_ * sizeof(T));
      data_ = inline_;
      size_ = o.size_;
      cap_ = InlineCap;
    } else {
      data_ = o.data_;
      size_ = o.size_;
      cap_ = o.cap_;
      o.data_ = o.inline_;
      o.cap_ = InlineCap;
    }
    o.size_ = 0;
    return *this;
  }

  bool IsInline() const noexcept { return data_ == inline_; }
  size_t size() const noexcept { return size_; }
  size_t capacity() const noexcept { return cap_; }
  bool empty() const noexcept { return size_ == 0; }
  size_t HeapBytes() const noexcept { return IsInline() ? 0 : static_cast<size_t>(cap_) * sizeof(T); }

  T* data() noexcept { return data_; }
  const T* data() const noexcept { return data_; }
  iterator begin() noexcept { return data_; }
  iterator end() noexcept { return data_ + size_; }
  const_iterator begin() const noexcept { return data_; }
  const_iterator end() const noexcept { return data_ + size_; }

  T& operator[](size_t i) noexcept { return data_[i]; }
  const T& operator[](size_t i) const noexcept { return data_[i]; }
  T& back() noexcept { return data_[size_ - 1]; }
  const T& back() const noexcept { return data_[size_ - 1]; }

  void clear() noexcept { size_ = 0; }

  void reserve(size_t n) {
    if (n <= cap_) return;
    constexpr size_t kMaxCap =
        std::min<size_t>(std::numeric_limits<uint32_t>::max(), std::numeric_limits<size_t>::max() / sizeof(T));
    if (n > kMaxCap) std::abort();
    size_t new_cap = cap_;
    while (new_cap < n) {
      if (new_cap < 4) {
        new_cap = 4;
      } else if (new_cap > kMaxCap / 2) {
        new_cap = kMaxCap;
      } else {
        new_cap *= 2;
      }
    }
    T* p = static_cast<T*>(RMAlloc(new_cap * sizeof(T)));
    if (!p) std::abort();
    if (size_ > 0) std::memcpy(p, data_, size_ * sizeof(T));
    if (!IsInline()) RMFree(data_);
    data_ = p;
    cap_ = static_cast<uint32_t>(new_cap);
  }

  void push_back(const T& v) {
    T copy = v;
    if (size_ == cap_) reserve(static_cast<size_t>(cap_) + 1);
    data_[size_++] = copy;
  }

  iterator insert(const_iterator pos, const T& v) {
    T copy = v;
    size_t idx = static_cast<size_t>(pos - data_);
    if (size_ == cap_) reserve(static_cast<size_t>(cap_) + 1);
    if (idx < size_) std::memmove(data_ + idx + 1, data_ + idx, (size_ - idx) * sizeof(T));
    data_[idx] = copy;
    ++size_;
    return data_ + idx;
  }

  iterator erase(const_iterator pos) {
    size_t idx = static_cast<size_t>(pos - data_);
    if (idx + 1 < size_) std::memmove(data_ + idx, data_ + idx + 1, (size_ - idx - 1) * sizeof(T));
    --size_;
    return data_ + idx;
  }

  iterator erase(const_iterator first, const_iterator last) {
    size_t i0 = static_cast<size_t>(first - data_);
    size_t i1 = static_cast<size_t>(last - data_);
    if (i1 > i0) {
      if (i1 < size_) std::memmove(data_ + i0, data_ + i1, (size_ - i1) * sizeof(T));
      size_ -= static_cast<uint32_t>(i1 - i0);
    }
    return data_ + i0;
  }

  bool operator==(const RmSmallVec& o) const noexcept {
    return size_ == o.size_ && std::equal(begin(), end(), o.begin());
  }
  bool operator!=(const RmSmallVec& o) const noexcept { return !(*this == o); }

 private:
  T* data_ = inline_;
  uint32_t size_ = 0;
  uint32_t cap_ = static_cast<uint32_t>(InlineCap);
  T inline_[InlineCap];
};

}  // namespace gemini_crdt
