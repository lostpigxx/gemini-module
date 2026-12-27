#pragma once

#include "sketch_buffer.h"
#include <optional>
#include <span>

namespace gemini_bloom {

// CMS.MERGE and TDIGEST.MERGE both take dest numKeys src... options.
// Use the same positions for COMMAND INFO, key discovery and execution.
inline constexpr int kMergeDestination = 1;
inline constexpr int kMergeCount = 2;
inline constexpr int kMergeFirstSource = 3;
inline constexpr int kMergeMinArgs = kMergeFirstSource + 1;

inline int SetMergeKeySpecs(ValkeyModuleCtx* ctx, const char* name) {
  auto* command = ValkeyModule_GetCommand(ctx, name);
  if (!command) return VALKEYMODULE_OK;

  ValkeyModuleCommandKeySpec specs[3]{};  // Destination, counted sources, terminator.
  auto& dest = specs[0];
  dest.flags = VALKEYMODULE_CMD_KEY_RW | VALKEYMODULE_CMD_KEY_UPDATE;
  dest.begin_search_type = VALKEYMODULE_KSPEC_BS_INDEX;
  dest.bs.index.pos = kMergeDestination;
  dest.find_keys_type = VALKEYMODULE_KSPEC_FK_RANGE;
  dest.fk.range.keystep = 1;

  auto& sources = specs[1];
  sources.flags = VALKEYMODULE_CMD_KEY_RO | VALKEYMODULE_CMD_KEY_ACCESS;
  sources.begin_search_type = VALKEYMODULE_KSPEC_BS_INDEX;
  sources.bs.index.pos = kMergeCount;
  sources.find_keys_type = VALKEYMODULE_KSPEC_FK_KEYNUM;
  sources.fk.keynum.firstkey = kMergeFirstSource - kMergeCount;
  sources.fk.keynum.keystep = 1;

  ValkeyModuleCommandInfo info{};
  info.version = VALKEYMODULE_COMMAND_INFO_VERSION;
  info.arity = -kMergeMinArgs;
  info.key_specs = specs;
  return ValkeyModule_SetCommandInfo(command, &info);
}

struct SketchCommand {
  const char* name;
  ValkeyModuleCmdFunc handler;
  const char* flags;
  bool merge = false;
};

inline constexpr SketchCommand MergeCommand(const char* name, ValkeyModuleCmdFunc handler) {
  return {name, handler, "write deny-oom getkeys-api", true};
}

// Preserve table order. Only MERGE discovers its keys from the source count.
inline int RegisterSketchCommands(ValkeyModuleCtx* ctx, std::span<const SketchCommand> commands) {
  for (const auto& cmd : commands) {
    const int key = cmd.merge ? 0 : 1;
    if (ValkeyModule_CreateCommand(ctx, cmd.name, cmd.handler, cmd.flags, key, key, key) == VALKEYMODULE_ERR) {
      return VALKEYMODULE_ERR;
    }
    if (cmd.merge && SetMergeKeySpecs(ctx, cmd.name) == VALKEYMODULE_ERR) return VALKEYMODULE_ERR;
  }
  return VALKEYMODULE_OK;
}

// Preflight (including Valkey prefetch) has no client to receive errors.
// A missing result means the request was fully handled, including GETKEYS.
// A successful parse borrows all arguments for this command invocation.
struct MergeArguments {
  ValkeyModuleString* destination;
  std::span<ValkeyModuleString*> sources;
  std::span<ValkeyModuleString*> options;
};

inline std::optional<MergeArguments> ParseMergeArguments(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  const bool positions = ValkeyModule_IsKeysPositionRequest(ctx);
  if (argc < kMergeMinArgs) {
    if (!positions) ValkeyModule_WrongArity(ctx);
    return std::nullopt;
  }
  long long count = 0;
  if (ValkeyModule_StringToLongLong(argv[kMergeCount], &count) != VALKEYMODULE_OK || count <= 0) {
    if (!positions) ValkeyModule_ReplyWithError(ctx, "ERR invalid numKeys");
    return std::nullopt;
  }
  if (count > argc - kMergeFirstSource) {
    if (!positions) ValkeyModule_WrongArity(ctx);
    return std::nullopt;
  }
  const int n = static_cast<int>(count);
  if (positions) {
    ValkeyModule_KeyAtPos(ctx, kMergeDestination);
    for (int i = 0; i < n; ++i) ValkeyModule_KeyAtPos(ctx, kMergeFirstSource + i);
    return std::nullopt;
  }
  ValkeyModule_AutoMemory(ctx);
  std::span<ValkeyModuleString*> rest(argv + kMergeFirstSource, static_cast<size_t>(argc - kMergeFirstSource));
  return MergeArguments{argv[kMergeDestination], rest.first(n), rest.subspan(n)};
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
    // A read-only open can return null. For valid sketches the typed
    // lookup alone suffices, so classify missing vs wrong type on failure.
    sources[i] = key ? get(key) : nullptr;
    if (!sources[i]) {
      const bool missing = !key || ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY;
      ValkeyModule_ReplyWithError(ctx, missing ? "ERR key does not exist" : VALKEYMODULE_ERRORMSG_WRONGTYPE);
      return false;
    }
  }
  return true;
}

}  // namespace gemini_bloom
