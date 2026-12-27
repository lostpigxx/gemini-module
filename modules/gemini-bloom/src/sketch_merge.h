#pragma once

#include "sketch_buffer.h"
#include <optional>
#include <span>

namespace gemini_bloom {

// Both commands take destination, source count, sources, then options.
// Preflight (including Valkey prefetch) has no client to receive errors.
// A missing result means the request was fully handled, including GETKEYS.
struct MergeArguments {
  std::span<ValkeyModuleString*> sources;
  std::span<ValkeyModuleString*> options;
};

inline std::optional<MergeArguments> ParseMergeArguments(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  const bool positions = ValkeyModule_IsKeysPositionRequest(ctx);
  if (argc < 4) {
    if (!positions) ValkeyModule_WrongArity(ctx);
    return std::nullopt;
  }
  long long count = 0;
  if (ValkeyModule_StringToLongLong(argv[2], &count) != VALKEYMODULE_OK || count <= 0) {
    if (!positions) ValkeyModule_ReplyWithError(ctx, "ERR invalid numKeys");
    return std::nullopt;
  }
  if (count > argc - 3) {
    if (!positions) ValkeyModule_WrongArity(ctx);
    return std::nullopt;
  }
  const int n = static_cast<int>(count);
  if (positions) {
    ValkeyModule_KeyAtPos(ctx, 1);
    for (int i = 0; i < n; ++i) ValkeyModule_KeyAtPos(ctx, 3 + i);
    return std::nullopt;
  }
  ValkeyModule_AutoMemory(ctx);
  std::span<ValkeyModuleString*> rest(argv + 3, static_cast<size_t>(argc - 3));
  return MergeArguments{rest.first(n), rest.subspan(n)};
}

// Keep aliases and repeats in their original order. AutoMemory pins the
// source keys through the command. On failure the error has already been sent.
template <class Sketch>
bool ReadMergeSources(ValkeyModuleCtx* ctx, const MergeArguments& args, Sketch* (*get)(ValkeyModuleKey*),
                      SmallBuf<const Sketch*>& sources) {
  if (!sources.Init(args.sources.size())) {
    ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    return false;
  }
  for (size_t i = 0; i < sources.size(); ++i) {
    auto* key = ValkeyModule_OpenKey(ctx, args.sources[i], VALKEYMODULE_READ);
    if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
      ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
      return false;
    }
    sources[i] = get(key);
    if (!sources[i]) {
      ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
      return false;
    }
  }
  return true;
}

}  // namespace gemini_bloom
