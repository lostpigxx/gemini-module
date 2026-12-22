#pragma once

extern "C" {
#include "valkeymodule.h"
}

namespace gemini {

// Convert absolute key positions to a range relative to the first
// key. Negative positions remain relative to the end of the argument list.
inline int SetRangeKeySpec(ValkeyModuleCtx* ctx, const char* name, int first, int last,
                           int step, uint64_t flags, int arity = 0) {
  auto* command = ValkeyModule_GetCommand(ctx, name);
  if (!command) return VALKEYMODULE_ERR;
  ValkeyModuleCommandKeySpec specs[2]{};
  specs[0].flags = flags;
  specs[0].begin_search_type = VALKEYMODULE_KSPEC_BS_INDEX;
  specs[0].bs.index.pos = first;
  specs[0].find_keys_type = VALKEYMODULE_KSPEC_FK_RANGE;
  specs[0].fk.range.lastkey = last < 0 ? last : last - first;
  specs[0].fk.range.keystep = step;
  ValkeyModuleCommandInfo info{};
  info.version = VALKEYMODULE_COMMAND_INFO_VERSION;
  info.arity = arity;
  info.key_specs = specs;
  return ValkeyModule_SetCommandInfo(command, &info);
}

inline int RegisterSingleKeyCmd(ValkeyModuleCtx* ctx, const char* name, ValkeyModuleCmdFunc fn,
                                const char* flags, int arity, bool is_write) {
  if (ValkeyModule_CreateCommand(ctx, name, fn, flags, 1, 1, 1) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  // UPDATE and INSERT are mutually exclusive. These writes can also modify existing keys.
  const uint64_t key_flags = is_write ? VALKEYMODULE_CMD_KEY_RW | VALKEYMODULE_CMD_KEY_UPDATE
                                      : VALKEYMODULE_CMD_KEY_RO | VALKEYMODULE_CMD_KEY_ACCESS;
  return SetRangeKeySpec(ctx, name, 1, 1, 1, key_flags, arity);
}

}  // namespace gemini
