#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _TOPK_COMMANDS_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _TOPK_COMMANDS_API_DEFINED
#undef VALKEYMODULE_API
#undef _TOPK_COMMANDS_API_DEFINED
#endif

int RegisterTopkCommands(ValkeyModuleCtx* ctx);
