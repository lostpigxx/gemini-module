#pragma once

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#define _BITMAP_CMD_API_DEFINED
#endif

extern "C" {
#include "redismodule.h"
}

#ifdef _BITMAP_CMD_API_DEFINED
#undef REDISMODULE_API
#undef _BITMAP_CMD_API_DEFINED
#endif

namespace gemini_bitmap {

int RegisterBitmapCommands(RedisModuleCtx* ctx);

}  // namespace gemini_bitmap
