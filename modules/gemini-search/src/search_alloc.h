#pragma once

#include <atomic>
#include <cstdlib>
#include <limits>
#include <map>
#include <new>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace gemini_search {

using AllocFn = void* (*)(size_t);
using FreeFn = void (*)(void*);

inline std::atomic<AllocFn>& GlobalAllocFn() {
  static std::atomic<AllocFn> fn{std::malloc};
  return fn;
}

inline std::atomic<FreeFn>& GlobalFreeFn() {
  static std::atomic<FreeFn> fn{std::free};
  return fn;
}

inline void SetSearchAllocator(AllocFn alloc_fn, FreeFn free_fn) {
  GlobalAllocFn().store(alloc_fn ? alloc_fn : std::malloc, std::memory_order_release);
  GlobalFreeFn().store(free_fn ? free_fn : std::free, std::memory_order_release);
}

inline void* SearchAlloc(size_t bytes) {
  return GlobalAllocFn().load(std::memory_order_acquire)(bytes);
}

inline void SearchFree(void* ptr) {
  if (ptr) GlobalFreeFn().load(std::memory_order_acquire)(ptr);
}

template <typename T>
struct SearchAllocator {
  using value_type = T;

  SearchAllocator() noexcept = default;
  template <typename U>
  SearchAllocator(const SearchAllocator<U>&) noexcept {}

  T* allocate(size_t n) {
    if (n > std::numeric_limits<size_t>::max() / sizeof(T)) {
      std::abort();
    }
    void* p = SearchAlloc(n * sizeof(T));
    if (!p) std::abort();
    return static_cast<T*>(p);
  }

  void deallocate(T* p, size_t) noexcept {
    SearchFree(p);
  }

  template <typename U>
  bool operator==(const SearchAllocator<U>&) const noexcept {
    return true;
  }
  template <typename U>
  bool operator!=(const SearchAllocator<U>&) const noexcept {
    return false;
  }
};

template <typename T>
using RmVector = std::vector<T, SearchAllocator<T>>;

template <typename K, typename V, typename H = std::hash<K>, typename E = std::equal_to<K>>
using RmUnorderedMap = std::unordered_map<K, V, H, E, SearchAllocator<std::pair<const K, V>>>;

template <typename K, typename C = std::less<K>>
using RmSet = std::set<K, C, SearchAllocator<K>>;

template <typename K, typename V, typename C = std::less<K>>
using RmMap = std::map<K, V, C, SearchAllocator<std::pair<const K, V>>>;

}  // namespace gemini_search
