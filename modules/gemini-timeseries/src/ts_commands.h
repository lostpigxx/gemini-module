#pragma once

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#define _TS_CMD_API_DEFINED
#endif
extern "C" {
#include "redismodule.h"
}
#ifdef _TS_CMD_API_DEFINED
#undef REDISMODULE_API
#undef _TS_CMD_API_DEFINED
#endif

namespace gemini_ts {

int RegisterTsCommands(RedisModuleCtx* ctx);

}  // namespace gemini_ts
