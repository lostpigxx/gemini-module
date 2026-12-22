#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _TS_CMD_API_DEFINED
#endif
extern "C" {
#include "valkeymodule.h"
}
#ifdef _TS_CMD_API_DEFINED
#undef VALKEYMODULE_API
#undef _TS_CMD_API_DEFINED
#endif

namespace gemini_ts {

int RegisterTsCommands(ValkeyModuleCtx* ctx);

}  // namespace gemini_ts
