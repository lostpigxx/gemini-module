#pragma once

#include "membership_commands.h"

namespace gemini_bloom {

// Callers check arity and command options first. AutoMemory keeps the read
// handle alive for the reply. Never start an array before validating the key.
template <class Lookup, class Reply>
int WithReadSketch(ValkeyModuleCtx* ctx, ValkeyModuleString* name, Lookup lookup, Reply reply) {
  ValkeyModule_AutoMemory(ctx);
  auto* key = ValkeyModule_OpenKey(ctx, name, VALKEYMODULE_READ);
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = lookup(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  return reply(sketch);
}

// CMS and Top-K accept arbitrary byte strings, including empty and repeated
// items. Each method is read-only and always yields one integer per item.
template <auto Query, class Lookup>
int ReplySketchItems(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, Lookup lookup) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  return WithReadSketch(ctx, argv[1], lookup, [=](const auto* sketch) {
    ValkeyModule_ReplyWithArray(ctx, argc - 2);
    for (int i = 2; i < argc; ++i) {
      const auto result = (sketch->*Query)(ItemBytes(argv[i]));
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(result));
    }
    return VALKEYMODULE_OK;
  });
}

inline void ReplySketchInfoHeader(ValkeyModuleCtx* ctx, long fields) {
  if (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_RESP3) {
    ValkeyModule_ReplyWithMap(ctx, fields);
  } else {
    ValkeyModule_ReplyWithArray(ctx, 2 * fields);
  }
}

}  // namespace gemini_bloom
