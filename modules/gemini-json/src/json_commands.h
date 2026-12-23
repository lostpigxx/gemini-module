#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _JSON_CMD_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _JSON_CMD_API_DEFINED
#undef VALKEYMODULE_API
#undef _JSON_CMD_API_DEFINED
#endif

inline constexpr long long kDefaultJsonReplyLimit = 64LL << 20;
inline long long JsonReplyLimit = kDefaultJsonReplyLimit;

int RegisterJsonCommands(ValkeyModuleCtx* ctx);
