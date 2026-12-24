#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#endif
extern "C" {
#include "valkeymodule.h"
}

namespace gemini_ratelimit {

int RegisterRateLimitCommands(ValkeyModuleCtx* ctx);
void SubscribeRateLimitChunkStagingEvents(ValkeyModuleCtx* ctx);

}  // namespace gemini_ratelimit
