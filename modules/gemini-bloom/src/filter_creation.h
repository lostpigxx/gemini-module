#pragma once

#include "bloom_mem_guard.h"
#include "membership_commands.h"

#include <memory>

namespace gemini_bloom {

// The factory returns an RM-allocated filter. Transfer ownership only on
// successful installation. All failure paths send exactly one reply.
template <class Factory>
auto InstallFilter(ValkeyModuleCtx* ctx, ValkeyModuleKey* key, ValkeyModuleType* type, Factory create,
                   const char* error = "ERR allocation failure") -> decltype(create()) {
  CreationBudget budget(ctx);
  auto* filter = budget.Create(create);
  if (budget.Rejected()) return nullptr;
  if (!filter) {
    ValkeyModule_ReplyWithError(ctx, error);
    return nullptr;
  }
  if (ValkeyModule_ModuleTypeSetValue(key, type, filter) == VALKEYMODULE_OK) return filter;
  std::destroy_at(filter);
  RMFree(filter);
  ValkeyModule_ReplyWithError(ctx, "ERR failed to set key value");
  return nullptr;
}

enum class FilterWrite { kReserve, kCreateIfMissing, kExistingOnly };

template <class Filter>
struct OpenFilterResult {
  ValkeyModuleKey* key;
  Filter* filter;
  bool created;
};

// The key and filter remain owned by Valkey. Callers use created to replicate
// the effective defaults or undo an unsuccessful first insertion.
template <class Filter, class Factory>
OpenFilterResult<Filter> OpenFilter(ValkeyModuleCtx* ctx, ValkeyModuleString* name, FilterWrite mode,
                                    ValkeyModuleType* type, Filter* (*lookup)(ValkeyModuleKey*), Factory create) {
  auto* key = ValkeyModule_OpenKey(ctx, name, VALKEYMODULE_READ | VALKEYMODULE_WRITE);
  const int keyType = ValkeyModule_KeyType(key);
  if (keyType == VALKEYMODULE_KEYTYPE_EMPTY) {
    if (mode == FilterWrite::kExistingOnly) {
      ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
      return {};
    }
    auto* filter = InstallFilter(ctx, key, type, create);
    return {key, filter, filter != nullptr};
  }

  auto* filter = keyType == VALKEYMODULE_KEYTYPE_MODULE ? lookup(key) : nullptr;
  if (!filter) {
    ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    return {};
  }
  if (mode == FilterWrite::kReserve) {
    ValkeyModule_ReplyWithError(ctx, "ERR item exists");
    return {};
  }
  if (RejectIfLoading(ctx, filter)) return {};
  return {key, filter, false};
}

inline bool ParseCapacity(ValkeyModuleString* arg, uint64_t limit, uint64_t& capacity) {
  long long value;
  if (ValkeyModule_StringToLongLong(arg, &value) != VALKEYMODULE_OK || value <= 0 ||
      static_cast<uint64_t>(value) > limit)
    return false;
  capacity = static_cast<uint64_t>(value);
  return true;
}

}  // namespace gemini_bloom
