#pragma once

#include <algorithm>
#include <atomic>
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
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef GEMINI_ALLOC_BUDGET

// Thread-local allocation budget for raw RMAlloc/RMCalloc/RMRealloc callers
// (e.g. gemini-bloom creation & fuzzer paths). Note: RmAllocator::allocate and
// RmSmallVec::reserve call std::abort() on allocation failure, so containers
// backed by RmAllocator must not run under a tight AllocationBudget.
struct AllocationBudget {
  static inline thread_local AllocationBudget* active = nullptr;
  size_t remaining = SIZE_MAX;
  bool rejected = false;
  size_t limit = SIZE_MAX;

  static bool Charge(size_t bytes) {
    if (!active) return true;
    if (bytes > active->remaining) {
      active->rejected = true;
      return false;
    }
    if (active->remaining != SIZE_MAX) {
      active->remaining -= bytes;
    }
    return true;
  }

  static void Release(size_t bytes) {
    if (!active || active->remaining == SIZE_MAX) return;
    const size_t cap = (active->limit < SIZE_MAX) ? active->limit : (SIZE_MAX - 1);
    active->remaining = (bytes > cap - active->remaining) ? cap : active->remaining + bytes;
  }
};

#endif  // GEMINI_ALLOC_BUDGET

#ifdef GEMINI_TESTING

#ifdef __APPLE__
#include <malloc/malloc.h>
#elif defined(__linux__)
#include <malloc.h>
#endif

inline std::atomic<uint64_t>& RMTestAllocCalls() {
  static std::atomic<uint64_t> count{0};
  return count;
}

inline void* RMAlloc(size_t n) {
  RMTestAllocCalls().fetch_add(1, std::memory_order_relaxed);
  size_t req = (n == 0 ? 1 : n);
#ifdef GEMINI_ALLOC_BUDGET
  if (!AllocationBudget::Charge(req)) return nullptr;
  void* p = std::malloc(req);
  if (!p) AllocationBudget::Release(req);
  return p;
#else
  return std::malloc(req);
#endif
}

inline void* RMCalloc(size_t count, size_t size) {
  RMTestAllocCalls().fetch_add(1, std::memory_order_relaxed);
  size_t c = (count == 0 ? 1 : count);
  size_t s = (size == 0 ? 1 : size);
#ifdef GEMINI_ALLOC_BUDGET
  if (c > SIZE_MAX / s) {
    if (AllocationBudget::active) AllocationBudget::active->rejected = true;
    return nullptr;
  }
  size_t bytes = c * s;
  if (!AllocationBudget::Charge(bytes)) return nullptr;
  void* p = std::calloc(c, s);
  if (!p) AllocationBudget::Release(bytes);
  return p;
#else
  return std::calloc(c, s);
#endif
}

inline void* RMRealloc(void* p, size_t n) {
  RMTestAllocCalls().fetch_add(1, std::memory_order_relaxed);
  size_t req = (n == 0 ? 1 : n);
#ifdef GEMINI_ALLOC_BUDGET
  if (!AllocationBudget::Charge(req)) return nullptr;
  void* next = std::realloc(p, req);
  if (!next) AllocationBudget::Release(req);
  return next;
#else
  return std::realloc(p, req);
#endif
}

inline void* RMReallocSized(void* p, size_t old_size, size_t new_size) {
#ifdef GEMINI_ALLOC_BUDGET
  RMTestAllocCalls().fetch_add(1, std::memory_order_relaxed);
  size_t req = (new_size == 0 ? 1 : new_size);
  if (!AllocationBudget::Charge(req)) return nullptr;
  void* next = std::realloc(p, req);
  if (!next) {
    AllocationBudget::Release(req);
    return nullptr;
  }
  if (p) AllocationBudget::Release(old_size);
  return next;
#else
  (void)old_size;
  return RMRealloc(p, new_size);
#endif
}

inline void RMFree(void* p) { std::free(p); }

inline void RMFreeSized(void* p, size_t n) {
  if (p) {
#ifdef GEMINI_ALLOC_BUDGET
    AllocationBudget::Release(n);
#else
    (void)n;
#endif
    std::free(p);
  }
}

inline size_t RMMallocSize(const void* p, size_t fallback) {
  if (!p) return 0;
#ifdef __APPLE__
  size_t usable = malloc_size(p);
  return usable > fallback ? usable : fallback;
#elif defined(__linux__)
  size_t usable = malloc_usable_size(const_cast<void*>(p));
  return usable > fallback ? usable : fallback;
#else
  return fallback;
#endif
}

#else

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _GEMINI_ALLOC_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _GEMINI_ALLOC_API_DEFINED
#undef VALKEYMODULE_API
#undef _GEMINI_ALLOC_API_DEFINED
#endif

#ifdef GEMINI_ALLOC_BUDGET

inline void* RMAlloc(size_t n) {
  size_t req = (n == 0 ? 1 : n);
  if (!AllocationBudget::Charge(req)) return nullptr;
  void* p = ValkeyModule_Alloc(req);
  if (!p) AllocationBudget::Release(req);
  return p;
}

inline void* RMCalloc(size_t count, size_t size) {
  size_t c = (count == 0 ? 1 : count);
  size_t s = (size == 0 ? 1 : size);
  if (c > SIZE_MAX / s) {
    if (AllocationBudget::active) AllocationBudget::active->rejected = true;
    return nullptr;
  }
  size_t bytes = c * s;
  if (!AllocationBudget::Charge(bytes)) return nullptr;
  void* p = ValkeyModule_Calloc(c, s);
  if (!p) AllocationBudget::Release(bytes);
  return p;
}

inline void* RMRealloc(void* p, size_t n) {
  size_t req = (n == 0 ? 1 : n);
  if (!AllocationBudget::Charge(req)) return nullptr;
  void* next = ValkeyModule_Realloc(p, req);
  if (!next) AllocationBudget::Release(req);
  return next;
}

inline void* RMReallocSized(void* p, size_t old_size, size_t new_size) {
  size_t req = (new_size == 0 ? 1 : new_size);
  if (!AllocationBudget::Charge(req)) return nullptr;
  void* next = ValkeyModule_Realloc(p, req);
  if (!next) {
    AllocationBudget::Release(req);
    return nullptr;
  }
  if (p) AllocationBudget::Release(old_size);
  return next;
}

inline void RMFree(void* p) { ValkeyModule_Free(p); }

inline void RMFreeSized(void* p, size_t n) {
  if (p) {
    AllocationBudget::Release(n);
    ValkeyModule_Free(p);
  }
}

#else

inline void* RMAlloc(size_t n) { return ValkeyModule_Alloc(n == 0 ? 1 : n); }

inline void* RMCalloc(size_t count, size_t size) {
  return ValkeyModule_Calloc(count == 0 ? 1 : count, size == 0 ? 1 : size);
}

inline void* RMRealloc(void* p, size_t n) { return ValkeyModule_Realloc(p, n == 0 ? 1 : n); }

inline void* RMReallocSized(void* p, size_t /*old_size*/, size_t new_size) {
  return RMRealloc(p, new_size);
}

inline void RMFree(void* p) { ValkeyModule_Free(p); }

inline void RMFreeSized(void* p, size_t /*n*/) { ValkeyModule_Free(p); }

#endif  // GEMINI_ALLOC_BUDGET

inline size_t RMMallocSize(const void* p, size_t fallback) {
  if (!p) return 0;
  if (ValkeyModule_MallocSize) {
    size_t usable = ValkeyModule_MallocSize(const_cast<void*>(p));
    if (usable > 0) return usable;
  }
  return fallback;
}

#endif  // GEMINI_TESTING

namespace gemini {

// On 64-bit Linux (system malloc & jemalloc), allocations >= 16 bytes are 16-byte aligned
// (__STDCPP_DEFAULT_NEW_ALIGNMENT__), which covers __int128_t even where max_align_t is 8.
inline constexpr size_t kRmMaxAlign =
    alignof(std::max_align_t) > size_t{__STDCPP_DEFAULT_NEW_ALIGNMENT__}
        ? alignof(std::max_align_t)
        : size_t{__STDCPP_DEFAULT_NEW_ALIGNMENT__};

}  // namespace gemini

#include "gemini_defrag_containers.h"

namespace gemini {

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

template <typename K, typename V, typename H = std::hash<K>, typename E = std::equal_to<K>>
using RmUnorderedMap = std::unordered_map<K, V, H, E, RmAllocator<std::pair<const K, V>>>;

template <typename K, typename H = std::hash<K>, typename E = std::equal_to<K>>
using RmUnorderedSet = std::unordered_set<K, H, E, RmAllocator<K>>;

using RmString = std::basic_string<char, std::char_traits<char>, RmAllocator<char>>;

struct RmStringHash {
  using is_transparent = void;
  size_t operator()(std::string_view sv) const noexcept { return std::hash<std::string_view>{}(sv); }
  size_t operator()(const char* s) const noexcept { return std::hash<std::string_view>{}(s ? s : ""); }
  size_t operator()(const RmString& s) const noexcept {
    return std::hash<std::string_view>{}(std::string_view(s.data(), s.size()));
  }
  size_t operator()(const DefragString& s) const noexcept { return std::hash<std::string_view>{}(s.View()); }
  size_t operator()(const std::string& s) const noexcept { return std::hash<std::string_view>{}(s); }
};

struct RmStringEq {
  using is_transparent = void;
  bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
};

template <typename V>
using RmStringMap = RmUnorderedMap<RmString, V, RmStringHash, RmStringEq>;

template <typename V>
using DefragStringMap = DefragHashMap<DefragString, V, RmStringHash, RmStringEq>;

using DefragStringSet = DefragHashSet<DefragString, RmStringHash, RmStringEq>;

// Compact small-vector for trivially copyable elements with zero self-pointers.
// Stores up to `InlineCap` elements inline without any heap allocation; spills to
// RMAlloc/RMFree when larger and supports in-place ValkeyModule_DefragAlloc relocation.
template <typename T, size_t InlineCap = 1>
class RmSmallVec {
  static_assert(std::is_trivially_copyable_v<T>, "RmSmallVec requires trivially copyable T");
  static_assert(alignof(T) <= kRmMaxAlign, "RmSmallVec does not support over-aligned types");
  static_assert(InlineCap >= 1, "InlineCap must be at least 1");

 public:
  using value_type = T;
  using iterator = T*;
  using const_iterator = const T*;

  RmSmallVec() noexcept : size_(0), cap_(static_cast<uint32_t>(InlineCap)) {}
  RmSmallVec(std::initializer_list<T> init) : RmSmallVec() {
    reserve(init.size());
    for (const T& v : init) push_back(v);
  }
  RmSmallVec(const RmSmallVec& o) : RmSmallVec() {
    reserve(o.size_);
    if (o.size_ > 0) std::memcpy(data(), o.data(), o.size_ * sizeof(T));
    size_ = o.size_;
  }
  RmSmallVec(RmSmallVec&& o) noexcept : size_(o.size_), cap_(o.cap_) {
    if (o.IsInline()) {
      if (o.size_ > 0) std::memcpy(inline_, o.inline_, o.size_ * sizeof(T));
    } else {
      heap_ptr_ = o.heap_ptr_;
      o.cap_ = static_cast<uint32_t>(InlineCap);
    }
    o.size_ = 0;
  }
  ~RmSmallVec() noexcept {
    if (!IsInline()) RMFree(heap_ptr_);
  }

  RmSmallVec& operator=(const RmSmallVec& o) {
    if (this == &o) return *this;
    if (o.size_ > cap_) {
      if (!IsInline()) RMFree(heap_ptr_);
      cap_ = static_cast<uint32_t>(InlineCap);
      size_ = 0;
      reserve(o.size_);
    }
    if (o.size_ > 0) std::memcpy(data(), o.data(), o.size_ * sizeof(T));
    size_ = o.size_;
    return *this;
  }
  RmSmallVec& operator=(RmSmallVec&& o) noexcept {
    if (this == &o) return *this;
    if (!IsInline()) RMFree(heap_ptr_);
    size_ = o.size_;
    cap_ = o.cap_;
    if (o.IsInline()) {
      if (o.size_ > 0) std::memcpy(inline_, o.inline_, o.size_ * sizeof(T));
    } else {
      heap_ptr_ = o.heap_ptr_;
      o.cap_ = static_cast<uint32_t>(InlineCap);
    }
    o.size_ = 0;
    return *this;
  }

  bool IsInline() const noexcept { return cap_ == InlineCap; }
  size_t size() const noexcept { return size_; }
  size_t capacity() const noexcept { return cap_; }
  bool empty() const noexcept { return size_ == 0; }
  size_t HeapBytes() const noexcept { return IsInline() ? 0 : static_cast<size_t>(cap_) * sizeof(T); }

  T* data() noexcept { return IsInline() ? inline_ : heap_ptr_; }
  const T* data() const noexcept { return IsInline() ? inline_ : heap_ptr_; }
  iterator begin() noexcept { return data(); }
  iterator end() noexcept { return data() + size_; }
  const_iterator begin() const noexcept { return data(); }
  const_iterator end() const noexcept { return data() + size_; }

  T& operator[](size_t i) noexcept { return data()[i]; }
  const T& operator[](size_t i) const noexcept { return data()[i]; }
  T& back() noexcept { return data()[size_ - 1]; }
  const T& back() const noexcept { return data()[size_ - 1]; }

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
    if (size_ > 0) std::memcpy(p, data(), size_ * sizeof(T));
    if (!IsInline()) RMFree(heap_ptr_);
    heap_ptr_ = p;
    cap_ = static_cast<uint32_t>(new_cap);
  }

  void push_back(const T& v) {
    T copy = v;
    if (size_ == cap_) reserve(static_cast<size_t>(cap_) + 1);
    data()[size_++] = copy;
  }

  iterator insert(const_iterator pos, const T& v) {
    T copy = v;
    size_t idx = static_cast<size_t>(pos - data());
    if (size_ == cap_) reserve(static_cast<size_t>(cap_) + 1);
    T* buf = data();
    if (idx < size_) std::memmove(buf + idx + 1, buf + idx, (size_ - idx) * sizeof(T));
    buf[idx] = copy;
    ++size_;
    return buf + idx;
  }

  iterator erase(const_iterator pos) {
    T* buf = data();
    size_t idx = static_cast<size_t>(pos - buf);
    if (idx + 1 < size_) std::memmove(buf + idx, buf + idx + 1, (size_ - idx - 1) * sizeof(T));
    --size_;
    return buf + idx;
  }

  iterator erase(const_iterator first, const_iterator last) {
    T* buf = data();
    size_t i0 = static_cast<size_t>(first - buf);
    size_t i1 = static_cast<size_t>(last - buf);
    if (i1 > i0) {
      if (i1 < size_) std::memmove(buf + i0, buf + i1, (size_ - i1) * sizeof(T));
      size_ -= static_cast<uint32_t>(i1 - i0);
    }
    return buf + i0;
  }

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    if (!IsInline() && heap_ptr_ && fn) {
      if (void* np = fn(ctx, heap_ptr_)) {
        heap_ptr_ = static_cast<T*>(np);
      }
    }
  }

  bool operator==(const RmSmallVec& o) const noexcept {
    return size_ == o.size_ && std::equal(begin(), end(), o.begin());
  }
  bool operator!=(const RmSmallVec& o) const noexcept { return !(*this == o); }

 private:
  uint32_t size_;
  uint32_t cap_;
  union {
    T inline_[InlineCap];
    T* heap_ptr_;
  };
};

template <typename T, size_t InlineCap>
struct IsTriviallyRelocatable<RmSmallVec<T, InlineCap>> : std::true_type {};

}  // namespace gemini
