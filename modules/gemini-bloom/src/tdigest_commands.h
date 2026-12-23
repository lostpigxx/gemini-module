#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _TDIGEST_COMMANDS_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _TDIGEST_COMMANDS_API_DEFINED
#undef VALKEYMODULE_API
#undef _TDIGEST_COMMANDS_API_DEFINED
#endif

int RegisterTdigestCommands(ValkeyModuleCtx* ctx);
