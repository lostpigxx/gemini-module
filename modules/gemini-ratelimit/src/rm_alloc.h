#pragma once

#include <cstddef>
#include <cstdlib>
#include <limits>
#include <string>
#include <vector>

#ifdef REDIS_RATELIMIT_TESTING

inline void* RMAlloc(size_t n) { return std::malloc(n == 0 ? 1 : n); }
inline void* RMCalloc(size_t count, size_t size) { return std::calloc(count == 0 ? 1 : count, size == 0 ? 1 : size); }
inline void* RMRealloc(void* p, size_t n) { return std::realloc(p, n == 0 ? 1 : n); }
inline void RMFree(void* p) { std::free(p); }

#else

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _RL_ALLOC_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _RL_ALLOC_API_DEFINED
#undef VALKEYMODULE_API
#undef _RL_ALLOC_API_DEFINED
#endif

inline void* RMAlloc(size_t n) { return ValkeyModule_Alloc(n == 0 ? 1 : n); }
inline void* RMCalloc(size_t count, size_t size) {
  return ValkeyModule_Calloc(count == 0 ? 1 : count, size == 0 ? 1 : size);
}
inline void* RMRealloc(void* p, size_t n) { return ValkeyModule_Realloc(p, n == 0 ? 1 : n); }
inline void RMFree(void* p) { ValkeyModule_Free(p); }

#endif

namespace gemini_ratelimit {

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

using RmString = std::basic_string<char, std::char_traits<char>, RmAllocator<char>>;

}  // namespace gemini_ratelimit
