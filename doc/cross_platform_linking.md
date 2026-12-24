# Cross-Platform Linking: macOS ld64 vs GNU ld

## Problem

Core unit-test binaries can link cleanly under optimized builds or macOS, yet fail on Linux (especially at `-O0` / `-O1` / sanitizer builds) with:

```
undefined reference to `ValkeyModule_GetApi'
undefined reference to `ValkeyModule_Init'
... (or other ValkeyModule_* function-pointer symbols)
```

## Root Cause

`valkeymodule.h` declares ~350 function pointers as global variables and defines `static` helper functions (such as `ValkeyModule_Init`) that reference them:

```c
#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API        // expands to nothing (tentative definitions)
#endif

VALKEYMODULE_API void * (*ValkeyModule_Alloc)(size_t bytes) VALKEYMODULE_ATTR;
```

When a header like `bloom_rdb.h` pre-defines `VALKEYMODULE_API` as `extern` before including `valkeymodule.h`, those function pointers become `extern` declarations with no definition in core unit-test binaries.

Whether linking fails depends on **references emitted into object code**, not bare declarations:

- **Bare declarations without emitted references** (for example, when `-O3` eliminates unused `static` helpers like `ValkeyModule_Init`) may link without error even on GNU ld.
- **Emitted references to undefined `extern` symbols** (for example, `ValkeyModule_Init` left un-elided at `-O0`, or any explicit call such as `ValkeyModule_Alloc`) fail to link whenever no translation unit defines the symbol.
- Because optimization level, dead-code elimination, and linker behavior differ between macOS (`ld64`) and Linux (`GNU ld`), an accidental `#include` of `valkeymodule.h` in a shared core file can pass locally and break in Linux Debug/ASan CI builds.

## Actual Case

`sb_chain.cc` had `#include "bloom_rdb.h"` without using anything from it. That transitively pulled `valkeymodule.h` (with `VALKEYMODULE_API` set to `extern`) into the `sb_chain_test` compilation unit. Although `GEMINI_TESTING` redirects `include/gemini_alloc.h` to `std::malloc`/`std::free` independently, `bloom_rdb.h` unconditionally included `valkeymodule.h`, causing emitted references from `valkeymodule.h` helpers to fail linking on Linux.

**Fix**: Removed the unnecessary `#include "bloom_rdb.h"` from `sb_chain.cc`.

## Rules

1. **Never include `valkeymodule.h` (directly or transitively) in pure core files shared with non-RDB unit tests or libFuzzer targets.** `GEMINI_TESTING` selects the standard allocator in `include/gemini_alloc.h` independently; keeping `valkeymodule.h` out of pure core files prevents accidental references to undefined `ValkeyModule_*` pointers across optimization levels and linkers.

2. **Intentional exception for RDB / IO mock tests (`*_rdb_test.cc`).** Dedicated RDB test binaries (such as `bloom_rdb_test.cc`, `json_rdb_test.cc`, and `crdt_rdb_test.cc`) intentionally define `VALKEYMODULE_API` (empty) before including `valkeymodule.h` in a single test translation unit and install mock function pointers via `include/mock_valkeymodule_io.h`. In `cmake/GeminiModule.cmake`, `RDB_TEST` isolates `*_type.cc` and `valkey_module_api` strictly to that executable so core test libraries remain independent.

3. **Keep includes minimal.** Only include what the file actually uses. A stale include that transitively pulls in `valkeymodule.h` can slip past `-O3` or macOS builds and break Linux Debug/ASan builds.

4. **Headers that wrap `valkeymodule.h`** (`bloom_rdb.h`, `bloom_commands.h`, `bloom_config.h`, `*_type.h`, `*_commands.h`) must not be included from pure core algorithm files (`bloom_filter.cc`, `sb_chain.cc`, `murmur2.cc`, etc.).

5. **Verify on Linux with GNU ld (including Debug / ASan builds) before merging.**
