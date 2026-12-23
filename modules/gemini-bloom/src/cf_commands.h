#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _CF_CMD_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _CF_CMD_API_DEFINED
#undef VALKEYMODULE_API
#undef _CF_CMD_API_DEFINED
#endif

int RegisterCuckooCommands(ValkeyModuleCtx* ctx);
