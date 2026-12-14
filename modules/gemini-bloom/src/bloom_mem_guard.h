#pragma once

#include "rm_alloc.h"

// Charge the actual allocation requests, including bucket rounding and
// additional layers, only while a client command constructs a new value.
class CreationBudget {
 public:
  explicit CreationBudget(RedisModuleCtx* ctx) : ctx_(ctx) {
    if (RedisModule_GetContextFlags(ctx) & (REDISMODULE_CTX_FLAGS_LOADING | REDISMODULE_CTX_FLAGS_REPLICATED)) return;
    // Avoid constructing INFO memory for every small key on unlimited servers.
    if (RedisModule_GetUsedMemoryRatio && RedisModule_GetUsedMemoryRatio() == 0) return;
    auto* info = RedisModule_GetServerInfo(ctx, "memory");
    if (!info) return;
    int errMax, errUsed;
    auto limit = RedisModule_ServerInfoGetFieldUnsigned(info, "maxmemory", &errMax);
    auto used = RedisModule_ServerInfoGetFieldUnsigned(info, "used_memory", &errUsed);
    RedisModule_FreeServerInfo(ctx, info);
    if (errMax == REDISMODULE_OK && errUsed == REDISMODULE_OK && limit) {
      budget_.remaining = used >= limit ? 0 : limit - used;
    }
  }

  template <typename Factory>
  auto Create(Factory factory) {
    auto* previous = AllocationBudget::active;
    AllocationBudget::active = &budget_;
    auto value = factory();
    AllocationBudget::active = previous;
    if (budget_.rejected) {
      RedisModule_ReplyWithError(ctx_, "OOM command not allowed when allocation would exceed 'maxmemory'.");
    }
    return value;
  }

  bool Rejected() const { return budget_.rejected; }

 private:
  RedisModuleCtx* ctx_;
  AllocationBudget budget_;
};
