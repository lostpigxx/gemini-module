#pragma once

#include "filter_creation.h"

#include <cstddef>
#include <cstring>
#include <span>
#include <string_view>

namespace gemini_bloom {

// The codec supplies the wire header, layer storage and completion checks.
// Both filter families use cursor 0 for the header and return the next
// cursor with each payload. LOADCHUNK consumes that returned cursor.
template <class Codec>
int ScanFilter(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);
  auto* key = ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ);
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  const auto* filter = Codec::Lookup(key);
  if (!filter) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  if (RejectIfLoading(ctx, filter)) return VALKEYMODULE_OK;

  long long cursor;
  if (ValkeyModule_StringToLongLong(argv[2], &cursor) != VALKEYMODULE_OK || cursor < 0) {
    return ValkeyModule_ReplyWithError(ctx, "ERR cursor must be non-negative");
  }
  if (cursor == 0) {
    const size_t size = Codec::HeaderSize(*filter);
    auto* header = static_cast<char*>(RMAlloc(size));
    if (!header) return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure during SCANDUMP");
    Codec::Encode(*filter, header);
    ValkeyModule_ReplyWithArray(ctx, 2);
    ValkeyModule_ReplyWithLongLong(ctx, 1);
    ValkeyModule_ReplyWithStringBuffer(ctx, header, size);
    RMFree(header);
  } else if (static_cast<size_t>(cursor - 1) < filter->NumLayers()) {
    const auto bytes = Codec::Bytes(filter->Layers()[static_cast<size_t>(cursor - 1)]);
    ValkeyModule_ReplyWithArray(ctx, 2);
    ValkeyModule_ReplyWithLongLong(ctx, cursor + 1);
    ValkeyModule_ReplyWithStringBuffer(ctx, reinterpret_cast<const char*>(bytes.data()), bytes.size());
  } else {
    ValkeyModule_ReplyWithArray(ctx, 2);
    ValkeyModule_ReplyWithLongLong(ctx, 0);
    ValkeyModule_ReplyWithStringBuffer(ctx, "", 0);
  }
  return VALKEYMODULE_OK;
}

// Ownership passes to the key only on successful installation. Failures
// reply exactly once and never replace an existing value.
template <class Codec>
bool BeginFilterLoad(ValkeyModuleCtx* ctx, ValkeyModuleKey* key, std::string_view payload) {
  const auto type = ValkeyModule_KeyType(key);
  if (type != VALKEYMODULE_KEYTYPE_EMPTY) {
    const bool same = type == VALKEYMODULE_KEYTYPE_MODULE && Codec::Lookup(key);
    ValkeyModule_ReplyWithError(ctx, same ? "ERR received bad data" : VALKEYMODULE_ERRORMSG_WRONGTYPE);
    return false;
  }
  auto decode = [&] {
    auto* filter = Codec::Decode(payload.data(), payload.size());
    if (filter) filter->SetLoading();
    return filter;
  };
  return CreateAndInstallValue(ctx, key, Codec::Type(), decode, "ERR corrupted header payload") != nullptr;
}

// Only malformed data for a pending load invalidates the key. Replicate
// its deletion so a replica cannot retain a partial value.
template <class Codec>
bool LoadFilterLayer(ValkeyModuleCtx* ctx, ValkeyModuleKey* key, ValkeyModuleString* name, size_t index,
                     std::string_view payload) {
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
    return false;
  }
  auto* filter = Codec::Lookup(key);
  if (!filter || !filter->IsLoading()) {
    ValkeyModule_ReplyWithError(ctx, filter ? "ERR received bad data" : VALKEYMODULE_ERRORMSG_WRONGTYPE);
    return false;
  }
  auto discard = [&](const char* error) {
    ValkeyModule_DeleteKey(key);
    ValkeyModule_Replicate(ctx, "DEL", "s", name);
    ValkeyModule_ReplyWithError(ctx, error);
    return false;
  };
  if (index >= filter->NumLayers()) return discard("ERR cursor exceeds layer count");
  if (index != filter->ChunksLoaded()) return discard("ERR out-of-order chunk");
  auto& layer = filter->Layers()[index];
  auto bytes = Codec::Bytes(layer);
  if (bytes.size() != payload.size()) return discard("ERR data length mismatch for layer");
  std::memcpy(bytes.data(), payload.data(), bytes.size());
  Codec::AfterCopy(layer);
  filter->IncrementChunksLoaded();
  if (filter->ChunksLoaded() == filter->NumLayers()) {
    if (const char* error = Codec::Validate(*filter)) return discard(error);
    filter->ClearLoading();
  }
  return true;
}

template <class Codec>
int LoadFilter(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);
  long long cursor;
  if (ValkeyModule_StringToLongLong(argv[2], &cursor) != VALKEYMODULE_OK || cursor < 1) {
    return ValkeyModule_ReplyWithError(ctx, "ERR cursor must be a positive integer");
  }
  size_t size;
  const char* data = ValkeyModule_StringPtrLen(argv[3], &size);
  const std::string_view payload{data, size};
  auto* key = ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE);
  const bool ok = cursor == 1 ? BeginFilterLoad<Codec>(ctx, key, payload)
                              : LoadFilterLayer<Codec>(ctx, key, argv[1], static_cast<size_t>(cursor - 2), payload);
  if (!ok) return VALKEYMODULE_OK;
  ValkeyModule_ReplicateVerbatim(ctx);
  Codec::Notify(ctx, argv[1]);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

}  // namespace gemini_bloom
