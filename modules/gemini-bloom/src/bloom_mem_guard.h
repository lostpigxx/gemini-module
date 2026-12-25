#pragma once

#include "gemini_alloc.h"

// Charge the actual allocation requests, including bucket rounding and
// additional layers, only while a client command constructs a new value.
class CreationBudget {
 public:
  explicit CreationBudget(ValkeyModuleCtx* ctx) : ctx_(ctx) {
    if (ValkeyModule_GetContextFlags(ctx) &
        (VALKEYMODULE_CTX_FLAGS_LOADING | VALKEYMODULE_CTX_FLAGS_REPLICATED |
         VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) {
      return;
    }
    // Avoid constructing INFO memory for every small key on unlimited servers.
    if (ValkeyModule_GetUsedMemoryRatio() == 0) return;
    auto* info = ValkeyModule_GetServerInfo(ctx, "memory");
    if (!info) return;
    int errMax, errUsed;
    auto limit = ValkeyModule_ServerInfoGetFieldUnsigned(info, "maxmemory", &errMax);
    auto used = ValkeyModule_ServerInfoGetFieldUnsigned(info, "used_memory", &errUsed);
    ValkeyModule_FreeServerInfo(ctx, info);
    if (errMax == VALKEYMODULE_OK && errUsed == VALKEYMODULE_OK && limit) {
      budget_.remaining = used >= limit ? 0 : limit - used;
      budget_.limit = budget_.remaining;
    }
  }

  template <typename Factory>
  auto Create(Factory factory) {
    auto* previous = AllocationBudget::active;
    AllocationBudget::active = &budget_;
    auto value = factory();
    AllocationBudget::active = previous;
    if (budget_.rejected) {
      ValkeyModule_ReplyWithError(ctx_, "OOM command not allowed when allocation would exceed 'maxmemory'.");
    }
    return value;
  }

  bool Rejected() const { return budget_.rejected; }

 private:
  ValkeyModuleCtx* ctx_;
  AllocationBudget budget_;
};
