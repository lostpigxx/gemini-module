#pragma once

#include <cstdint>

// Pre-allocation guard against single-command maxmemory blowthrough (e.g.,
// BF.RESERVE / CF.RESERVE / CMS.INITBYDIM / TOPK.RESERVE requesting tens or
// hundreds of MiB when Redis maxmemory is configured tightly).
inline bool RejectIfExceedsMaxMemory(RedisModuleCtx* ctx, uint64_t estimatedBytes) {
  if (!ctx || estimatedBytes < (1ULL << 20) || !RedisModule_GetServerInfo ||
      !RedisModule_ServerInfoGetFieldUnsigned || !RedisModule_FreeServerInfo) {
    return false;
  }
  auto* info = RedisModule_GetServerInfo(ctx, "memory");
  if (!info) return false;
  int errMax = 0;
  int errUsed = 0;
  unsigned long long maxmem =
      RedisModule_ServerInfoGetFieldUnsigned(info, "maxmemory", &errMax);
  unsigned long long used =
      RedisModule_ServerInfoGetFieldUnsigned(info, "used_memory", &errUsed);
  RedisModule_FreeServerInfo(ctx, info);
  if (errMax != REDISMODULE_OK || maxmem == 0) return false;
  if (estimatedBytes > maxmem ||
      (errUsed == REDISMODULE_OK && used + estimatedBytes > maxmem)) {
    RedisModule_ReplyWithError(
        ctx, "OOM command not allowed when allocation would exceed 'maxmemory'.");
    return true;
  }
  return false;
}
