#pragma once

#include <cstdlib>
#include <cstdint>

#ifdef REDIS_BLOOM_TESTING

inline void* RMAlloc(size_t n) { return malloc(n); }
inline void* RMCalloc(size_t count, size_t size) { return calloc(count, size); }
inline void* RMRealloc(void* p, size_t n) { return realloc(p, n); }
inline void* RMReallocSized(void* p, size_t /*oldSize*/, size_t newSize) { return realloc(p, newSize); }
inline void RMFree(void* p) { free(p); }
inline void RMFreeSized(void* p, size_t /*n*/) { free(p); }

#else

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _RM_ALLOC_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _RM_ALLOC_API_DEFINED
#undef VALKEYMODULE_API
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
    if (active->remaining != SIZE_MAX) {
      active->remaining -= bytes;
    }
    return true;
  }

  static void Release(size_t bytes) {
    if (!active || active->remaining == SIZE_MAX) return;
    active->remaining =
        (bytes > SIZE_MAX - active->remaining) ? SIZE_MAX : active->remaining + bytes;
  }
};

inline void* RMAlloc(size_t n) {
  if (!AllocationBudget::Charge(n)) return nullptr;
  void* p = ValkeyModule_Alloc(n);
  if (!p) AllocationBudget::Release(n);
  return p;
}
inline void* RMCalloc(size_t count, size_t size) {
  if (size && count > SIZE_MAX / size) return nullptr;
  size_t bytes = count * size;
  if (!AllocationBudget::Charge(bytes)) return nullptr;
  void* p = ValkeyModule_Calloc(count, size);
  if (!p) AllocationBudget::Release(bytes);
  return p;
}
inline void* RMRealloc(void* p, size_t n) {
  if (!AllocationBudget::Charge(n)) return nullptr;
  void* next = ValkeyModule_Realloc(p, n);
  if (!next) AllocationBudget::Release(n);
  return next;
}
inline void* RMReallocSized(void* p, size_t oldSize, size_t newSize) {
  if (!AllocationBudget::Charge(newSize)) return nullptr;
  void* next = ValkeyModule_Realloc(p, newSize);
  if (!next) {
    AllocationBudget::Release(newSize);
    return nullptr;
  }
  if (p) AllocationBudget::Release(oldSize);
  return next;
}
inline void RMFree(void* p) { ValkeyModule_Free(p); }
inline void RMFreeSized(void* p, size_t n) {
  if (p) {
    AllocationBudget::Release(n);
    ValkeyModule_Free(p);
  }
}

#endif
