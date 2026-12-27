#pragma once

#include "bloom_mem_guard.h"

#include <memory>

namespace gemini_bloom {

// Consume an RM-allocated object. Only a successful installation transfers
// ownership to Valkey. On failure, release the object and reply exactly once.
template <class Value>
Value* InstallValue(ValkeyModuleCtx* ctx, ValkeyModuleKey* key, ValkeyModuleType* type, Value* value) {
  if (ValkeyModule_ModuleTypeSetValue(key, type, value) == VALKEYMODULE_OK) return value;
  std::destroy_at(value);
  RMFree(value);
  ValkeyModule_ReplyWithError(ctx, "ERR failed to set key value");
  return nullptr;
}

// Filter factories and LOADCHUNK decoders allocate the entire value inside
// the budget. They clean up partial results and return nullptr on failure.
template <class Factory>
inline auto CreateAndInstallValue(ValkeyModuleCtx* ctx, ValkeyModuleKey* key, ValkeyModuleType* type, Factory create,
                                  const char* error = "ERR allocation failure") -> decltype(create()) {
  CreationBudget budget(ctx);
  auto* value = budget.Create(create);
  if (budget.Rejected()) return nullptr;
  if (!value) {
    ValkeyModule_ReplyWithError(ctx, error);
    return nullptr;
  }
  return InstallValue(ctx, key, type, value);
}

}  // namespace gemini_bloom
