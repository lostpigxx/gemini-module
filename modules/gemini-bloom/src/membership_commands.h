#pragma once

#include "bloom_filter.h"
#include "gemini_alloc.h"

namespace gemini_bloom {

template <typename Filter>
bool RejectIfLoading(ValkeyModuleCtx* ctx, const Filter* filter) {
  if (!filter->IsLoading()) return false;
  ValkeyModule_ReplyWithError(ctx, "ERR filter is being loaded");
  return true;
}

inline std::span<const std::byte> ItemBytes(ValkeyModuleString* arg) {
  size_t len;
  const char* data = ValkeyModule_StringPtrLen(arg, &len);
  return AsBytes(data, len);
}

enum class MembershipReply { kSingle, kArray };

// The lookup borrows the key for this command only. Reject partial imports
// before emitting an array header. Missing or mismatched keys are all misses.
template <typename Lookup, typename Batch>
int ReplyMembership(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, MembershipReply reply, Lookup lookup,
                    Batch batch) {
  const bool single = reply == MembershipReply::kSingle;
  if (argc < 3 || (single && argc != 3)) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);
  auto* key = ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ);
  const auto* filter = ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY ? nullptr : lookup(key);
  if (filter && RejectIfLoading(ctx, filter)) return VALKEYMODULE_OK;
  if (single) return ValkeyModule_ReplyWithLongLong(ctx, filter && filter->Contains(ItemBytes(argv[2])) ? 1 : 0);

  const int count = argc - 2;
  ValkeyModule_ReplyWithArray(ctx, count);
  if (filter) {
    batch(ctx, *filter, argv + 2, count);
  } else {
    for (int i = 0; i < count; ++i) ValkeyModule_ReplyWithLongLong(ctx, 0);
  }
  return VALKEYMODULE_OK;
}

}  // namespace gemini_bloom
