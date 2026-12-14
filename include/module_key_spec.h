#pragma once

extern "C" {
#include "redismodule.h"
}

namespace gemini {

// Convert legacy absolute key positions to a range relative to the first
// key. Negative positions remain relative to the end of the argument list.
inline int SetRangeKeySpec(RedisModuleCtx* ctx, const char* name, int first, int last,
                           int step, uint64_t flags, int arity = 0) {
  if (!RedisModule_GetCommand || !RedisModule_SetCommandInfo) return REDISMODULE_OK;
  auto* command = RedisModule_GetCommand(ctx, name);
  if (!command) return REDISMODULE_ERR;
  RedisModuleCommandKeySpec specs[2]{};
  specs[0].flags = flags;
  specs[0].begin_search_type = REDISMODULE_KSPEC_BS_INDEX;
  specs[0].bs.index.pos = first;
  specs[0].find_keys_type = REDISMODULE_KSPEC_FK_RANGE;
  specs[0].fk.range.lastkey = last < 0 ? last : last - first;
  specs[0].fk.range.keystep = step;
  RedisModuleCommandInfo info{};
  info.version = REDISMODULE_COMMAND_INFO_VERSION;
  info.arity = arity;
  info.key_specs = specs;
  return RedisModule_SetCommandInfo(command, &info);
}

}  // namespace gemini
