# Cross-Platform Linking: macOS ld64 vs GNU ld

## Problem

Test binaries link successfully on macOS but fail on Linux with:

```
undefined reference to `ValkeyModule_Alloc'
undefined reference to `ValkeyModule_Free'
... (hundreds of similar errors)
```

## Root Cause

`valkeymodule.h` declares ~350 function pointers as global variables:

```c
#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API        // expands to nothing
#endif

VALKEYMODULE_API void * (*ValkeyModule_Alloc)(size_t bytes) VALKEYMODULE_ATTR;
```

When a header like `bloom_rdb.h` pre-defines `VALKEYMODULE_API` as `extern` before including `valkeymodule.h`, these become `extern` declarations that the linker must resolve.

The two linkers handle unresolved `extern` symbols differently:

| Linker | Behavior |
|--------|----------|
| **macOS ld64** | Silently drops unreferenced `extern` symbols — no error even if they have no definition |
| **GNU ld (Linux)** | Requires all `extern` symbols to be resolved, even if no code path references them |

## Actual Case

`sb_chain.cc` had `#include "bloom_rdb.h"` but used nothing from it. This pulled `valkeymodule.h` (with `extern` declarations) into the test compilation unit `sb_chain_test`. The test defines `GEMINI_TESTING` to avoid Valkey dependencies via `include/gemini_alloc.h`, but `bloom_rdb.h` had no such guard — it unconditionally included `valkeymodule.h`.

**Fix**: Removed the unnecessary `#include "bloom_rdb.h"` from `sb_chain.cc`.

## Rules

1. **Never include `valkeymodule.h` (directly or transitively) in files compiled into test binaries.** Test targets use `GEMINI_TESTING` to redirect allocators to `malloc`/`free`; any inclusion of `valkeymodule.h` defeats this by introducing unresolvable `extern` symbols on Linux.

2. **Keep includes minimal.** Only include what the file actually uses. A stale include that happens to pull in `valkeymodule.h` will silently pass on macOS and break on Linux.

3. **Headers that wrap `valkeymodule.h`** (`bloom_rdb.h`, `bloom_commands.h`, `bloom_config.h`) must not be included from pure-algorithm files (`bloom_filter.cc`, `sb_chain.cc`, `murmur2.cc`) that are shared with test targets.

4. **Verify on Linux (or with GNU ld) before merging.** macOS builds are not sufficient to catch linkage issues.
