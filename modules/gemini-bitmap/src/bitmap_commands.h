#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _BITMAP_CMD_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _BITMAP_CMD_API_DEFINED
#undef VALKEYMODULE_API
#undef _BITMAP_CMD_API_DEFINED
#endif

namespace gemini_bitmap {

int RegisterBitmapCommands(ValkeyModuleCtx* ctx);

}  // namespace gemini_bitmap
