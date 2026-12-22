#pragma once

#include <cstdlib>

#ifdef REDIS_BITMAP_TESTING

#include <atomic>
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
  return std::malloc(n);
}
inline void* RMCalloc(size_t count, size_t size) {
  RMTestAllocCalls().fetch_add(1, std::memory_order_relaxed);
  return std::calloc(count, size);
}
inline void* RMRealloc(void* p, size_t n) {
  RMTestAllocCalls().fetch_add(1, std::memory_order_relaxed);
  return std::realloc(p, n);
}
inline void RMFree(void* p) { std::free(p); }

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
#define _BITMAP_ALLOC_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _BITMAP_ALLOC_API_DEFINED
#undef VALKEYMODULE_API
#undef _BITMAP_ALLOC_API_DEFINED
#endif

inline void* RMAlloc(size_t n) { return ValkeyModule_Alloc(n); }
inline void* RMCalloc(size_t count, size_t size) { return ValkeyModule_Calloc(count, size); }
inline void* RMRealloc(void* p, size_t n) { return ValkeyModule_Realloc(p, n); }
inline void RMFree(void* p) { ValkeyModule_Free(p); }

inline size_t RMMallocSize(const void* p, size_t fallback) {
  if (!p) return 0;
  if (ValkeyModule_MallocSize) {
    size_t usable = ValkeyModule_MallocSize(const_cast<void*>(p));
    if (usable > 0) return usable;
  }
  return fallback;
}

#endif
