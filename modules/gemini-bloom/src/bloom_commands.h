#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _BF_CMD_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _BF_CMD_API_DEFINED
#undef VALKEYMODULE_API
#undef _BF_CMD_API_DEFINED
#endif

int RegisterBloomCommands(ValkeyModuleCtx* ctx);
