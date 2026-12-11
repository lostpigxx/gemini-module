#pragma once

#include <cstddef>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

#ifdef REDIS_CRDT_TESTING

inline void* RMAlloc(size_t n) { return std::malloc(n == 0 ? 1 : n); }
inline void* RMCalloc(size_t count, size_t size) { return std::calloc(count == 0 ? 1 : count, size == 0 ? 1 : size); }
inline void* RMRealloc(void* p, size_t n) { return std::realloc(p, n == 0 ? 1 : n); }
inline void RMFree(void* p) { std::free(p); }

#else

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#define _CRDT_ALLOC_API_DEFINED
#endif

extern "C" {
#include "redismodule.h"
}

#ifdef _CRDT_ALLOC_API_DEFINED
#undef REDISMODULE_API
#undef _CRDT_ALLOC_API_DEFINED
#endif

inline void* RMAlloc(size_t n) { return RedisModule_Alloc(n == 0 ? 1 : n); }
inline void* RMCalloc(size_t count, size_t size) {
  return RedisModule_Calloc(count == 0 ? 1 : count, size == 0 ? 1 : size);
}
inline void* RMRealloc(void* p, size_t n) { return RedisModule_Realloc(p, n == 0 ? 1 : n); }
inline void RMFree(void* p) { RedisModule_Free(p); }

#endif

namespace gemini_crdt {

// Routes STL container memory through RedisModule_Alloc so that CRDT state is accounted in used_memory.
template <typename T>
struct RmAllocator {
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

}  // namespace gemini_crdt
