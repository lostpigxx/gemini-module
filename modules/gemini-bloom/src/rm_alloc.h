#pragma once

#include <cstdlib>
#include <cstdint>

#ifdef REDIS_BLOOM_TESTING

inline void* RMAlloc(size_t n) { return malloc(n); }
inline void* RMCalloc(size_t count, size_t size) { return calloc(count, size); }
inline void* RMRealloc(void* p, size_t n) { return realloc(p, n); }
inline void RMFree(void* p) { free(p); }

#else

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#define _RM_ALLOC_API_DEFINED
#endif

extern "C" {
#include "redismodule.h"
}

#ifdef _RM_ALLOC_API_DEFINED
#undef REDISMODULE_API
#undef _RM_ALLOC_API_DEFINED
#endif

struct AllocationBudget {
  static inline thread_local AllocationBudget* active = nullptr;
  size_t remaining = SIZE_MAX;
  bool rejected = false;

  static bool Charge(size_t bytes) {
    if (!active) return true;
    if (bytes > active->remaining) {
      active->rejected = true;
      return false;
    }
    active->remaining -= bytes;
    return true;
  }
};

inline void* RMAlloc(size_t n) {
  return AllocationBudget::Charge(n) ? RedisModule_Alloc(n) : nullptr;
}
inline void* RMCalloc(size_t count, size_t size) {
  if (size && count > SIZE_MAX / size) return nullptr;
  return AllocationBudget::Charge(count * size) ? RedisModule_Calloc(count, size) : nullptr;
}
inline void* RMRealloc(void* p, size_t n) {
  return AllocationBudget::Charge(n) ? RedisModule_Realloc(p, n) : nullptr;
}
inline void RMFree(void* p) { RedisModule_Free(p); }

#endif
