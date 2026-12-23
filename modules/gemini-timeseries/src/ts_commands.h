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

#include <string_view>

namespace gemini_ts {

int RegisterTsCommands(ValkeyModuleCtx* ctx);
bool IsTsSlotImporting(std::string_view key);

}  // namespace gemini_ts
