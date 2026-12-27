#pragma once

#include "value_install.h"

#include <cstddef>
#include <new>
#include <optional>
#include <utility>

namespace gemini_bloom {

// For a new sketch the caller controls the budget for backing storage.
// Allocate the outer object only after construction or merge has succeeded.
template <class Sketch>
inline bool InstallSketch(ValkeyModuleCtx* ctx, ValkeyModuleKey* key, ValkeyModuleType* type,
                          std::optional<Sketch>&& sketch) {
  void* storage = sketch ? RMAlloc(sizeof(Sketch)) : nullptr;
  if (!storage) {
    ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    return false;
  }
  return InstallValue(ctx, key, type, new (storage) Sketch(std::move(*sketch))) != nullptr;
}

// Only CMS and Top-K support split command-AOF payloads. The header creates
// the key and subsequent slices borrow it, at one-based byte offsets.
// LOADCHUNK key payload              (complete sketch)
// LOADCHUNK key 0 header             (CMS header or Top-K metadata)
// LOADCHUNK key <byteOffset+1> bytes (counters or cells)
template <class Sketch>
struct SketchSlices {
  Sketch* (*lookup)(ValkeyModuleKey*);
  Sketch* (*decodeHeader)(const void*, size_t);
  bool (*apply)(Sketch&, size_t, const void*, size_t);
  const char* headerError;
  const char* sliceError;
};

// Complete payloads and split headers both create a new key. On failure
// the key remains unchanged and the caller must not send another reply.
template <class Sketch>
inline bool RestoreSketch(ValkeyModuleCtx* ctx, ValkeyModuleKey* key, ValkeyModuleType* type, const char* data,
                          size_t size, Sketch* (*decode)(const void*, size_t), const char* error) {
  if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY) {
    ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    return false;
  }
  return CreateAndInstallValue(ctx, key, type, [&] { return decode(data, size); }, error) != nullptr;
}

template <class Sketch>
int LoadSketch(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, ValkeyModuleType* type,
               Sketch* (*decode)(const void*, size_t), const SketchSlices<Sketch>* slices = nullptr) {
  if (argc != 3 && (argc != 4 || !slices)) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);
  auto* key = ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE);

  size_t size;
  if (argc == 3) {
    const char* data = ValkeyModule_StringPtrLen(argv[2], &size);
    if (!RestoreSketch(ctx, key, type, data, size, decode, "ERR corrupted payload")) return VALKEYMODULE_OK;
  } else {
    long long cursor;
    if (ValkeyModule_StringToLongLong(argv[2], &cursor) != VALKEYMODULE_OK || cursor < 0) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid offset");
    }
    const char* data = ValkeyModule_StringPtrLen(argv[3], &size);
    if (cursor == 0) {
      if (!RestoreSketch(ctx, key, type, data, size, slices->decodeHeader, slices->headerError)) return VALKEYMODULE_OK;
    } else {
      if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
        return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
      }
      auto* sketch = slices->lookup(key);
      if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
      if (!slices->apply(*sketch, static_cast<size_t>(cursor - 1), data, size)) {
        return ValkeyModule_ReplyWithError(ctx, slices->sliceError);
      }
    }
  }

  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

}  // namespace gemini_bloom
