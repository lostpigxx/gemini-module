#pragma once

#include <cstdlib>

#ifdef REDIS_TIMESERIES_TESTING

inline void* RMAlloc(size_t n) { return std::malloc(n); }
inline void* RMCalloc(size_t count, size_t size) { return std::calloc(count, size); }
inline void* RMRealloc(void* p, size_t n) { return std::realloc(p, n); }
inline void RMFree(void* p) { std::free(p); }

#else

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _TS_ALLOC_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _TS_ALLOC_API_DEFINED
#undef VALKEYMODULE_API
#undef _TS_ALLOC_API_DEFINED
#endif

inline void* RMAlloc(size_t n) { return ValkeyModule_Alloc(n); }
inline void* RMCalloc(size_t count, size_t size) { return ValkeyModule_Calloc(count, size); }
inline void* RMRealloc(void* p, size_t n) { return ValkeyModule_Realloc(p, n); }
inline void RMFree(void* p) { ValkeyModule_Free(p); }

#endif
