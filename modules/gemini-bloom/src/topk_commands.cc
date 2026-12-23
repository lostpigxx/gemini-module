#include "topk_commands.h"
#include "bloom_mem_guard.h"
#include "topk_rdb.h"
#include "topk_sketch.h"
#include "bloom_filter.h"
#include "gemini_alloc.h"

#include <climits>
#include <cmath>
#include <cstring>
#include <strings.h>
#include <string_view>

// Defaults per the public TOPK.RESERVE documentation (redis.io): width=8,
// depth=7, decay=0.9.
constexpr uint32_t kTopkDefaultWidth = 8;
constexpr uint32_t kTopkDefaultDepth = 7;
constexpr double kTopkDefaultDecay = 0.9;
// Per the public TOPK.INCRBY documentation: increment must be in [1, 100000]
// "to avoid server freeze".
constexpr long long kTopkMaxIncrement = 100000;

// --- Helpers ---

static TopkSketch* GetSketch(ValkeyModuleKey* key) {
  if (ValkeyModule_ModuleTypeGetType(key) != TopkType) return nullptr;
  return static_cast<TopkSketch*>(ValkeyModule_ModuleTypeGetValue(key));
}

static bool MatchArg(std::string_view arg, std::string_view target) {
  if (arg.size() != target.size()) return false;
  return strncasecmp(arg.data(), target.data(), arg.size()) == 0;
}

static TopkSketch* SetKeyValue(ValkeyModuleCtx* ctx, ValkeyModuleKey* key, std::optional<TopkSketch>&& maybeSketch) {
  if (!maybeSketch) {
    ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    return nullptr;
  }
  auto* sketch = static_cast<TopkSketch*>(RMAlloc(sizeof(TopkSketch)));
  if (!sketch) {
    ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    return nullptr;
  }
  new (sketch) TopkSketch(std::move(*maybeSketch));
  if (ValkeyModule_ModuleTypeSetValue(key, TopkType, sketch) != VALKEYMODULE_OK) {
    sketch->~TopkSketch();
    RMFree(sketch);
    ValkeyModule_ReplyWithError(ctx, "ERR failed to set key value");
    return nullptr;
  }
  return sketch;
}

static void ReplyWithEvicted(ValkeyModuleCtx* ctx, const std::optional<std::string>& evicted) {
  if (evicted.has_value()) {
    ValkeyModule_ReplyWithStringBuffer(ctx, evicted->data(), evicted->size());
  } else {
    ValkeyModule_ReplyWithNull(ctx);
  }
}

// --- TOPK.RESERVE ---
static int CmdReserve(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3 && argc != 6) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  long long k;
  if (ValkeyModule_StringToLongLong(argv[2], &k) != VALKEYMODULE_OK || k <= 0 ||
      static_cast<uint64_t>(k) > kTopkMaxK) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid topk");
  }

  long long width = kTopkDefaultWidth;
  long long depth = kTopkDefaultDepth;
  double decay = kTopkDefaultDecay;

  if (argc == 6) {
    if (ValkeyModule_StringToLongLong(argv[3], &width) != VALKEYMODULE_OK || width <= 0 ||
        static_cast<uint64_t>(width) > kTopkMaxWidth) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid width");
    }
    if (ValkeyModule_StringToLongLong(argv[4], &depth) != VALKEYMODULE_OK || depth <= 0 ||
        static_cast<uint64_t>(depth) > kTopkMaxDepth) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid depth");
    }
    if (ValkeyModule_StringToDouble(argv[5], &decay) != VALKEYMODULE_OK ||
        !std::isfinite(decay) || decay <= 0.0 || decay >= 1.0) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid decay");
    }
  }

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key already exists");
  }

  CreationBudget budget(ctx);
  auto maybeSketch = budget.Create([&] {
    return TopkSketch::Create(static_cast<uint32_t>(k), static_cast<uint32_t>(width),
                              static_cast<uint32_t>(depth), decay);
  });
  if (budget.Rejected()) return VALKEYMODULE_OK;
  if (!maybeSketch) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid parameters");
  }
  if (!SetKeyValue(ctx, key, std::move(maybeSketch))) return VALKEYMODULE_OK;

  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- TOPK.ADD ---
static int CmdAdd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  int numItems = argc - 2;
  for (int i = 0; i < numItems; i++) {
    size_t len;
    ValkeyModule_StringPtrLen(argv[2 + i], &len);
    if (len > kTopkMaxNameLen) {
      return ValkeyModule_ReplyWithError(ctx, "ERR item too large");
    }
  }

  ValkeyModule_ReplyWithArray(ctx, numItems);
  for (int i = 0; i < numItems; i++) {
    size_t len;
    const char* item = ValkeyModule_StringPtrLen(argv[2 + i], &len);
    ReplyWithEvicted(ctx, sketch->Add(AsBytes(item, len)));
  }

  ValkeyModule_ReplicateVerbatim(ctx);
  return VALKEYMODULE_OK;
}

// --- TOPK.INCRBY ---
static int CmdIncrby(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4 || (argc - 2) % 2 != 0) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  int numItems = (argc - 2) / 2;
  long long stackInc[32];
  long long* increments = stackInc;
  if (numItems > 32) {
    increments = static_cast<long long*>(RMAlloc(static_cast<size_t>(numItems) * sizeof(long long)));
    if (!increments) return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
  }
  for (int i = 0; i < numItems; i++) {
    size_t len;
    ValkeyModule_StringPtrLen(argv[2 + i * 2], &len);
    if (len > kTopkMaxNameLen) {
      if (increments != stackInc) RMFree(increments);
      return ValkeyModule_ReplyWithError(ctx, "ERR item too large");
    }
    long long increment;
    if (ValkeyModule_StringToLongLong(argv[3 + i * 2], &increment) != VALKEYMODULE_OK ||
        increment < 1 || increment > kTopkMaxIncrement) {
      if (increments != stackInc) RMFree(increments);
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid increment");
    }
    increments[i] = increment;
  }

  ValkeyModule_ReplyWithArray(ctx, numItems);
  for (int i = 0; i < numItems; i++) {
    size_t len;
    const char* item = ValkeyModule_StringPtrLen(argv[2 + i * 2], &len);
    auto evicted = sketch->IncrBy(AsBytes(item, len), static_cast<uint32_t>(increments[i]));
    ReplyWithEvicted(ctx, evicted);
  }
  if (increments != stackInc) RMFree(increments);

  ValkeyModule_ReplicateVerbatim(ctx);
  return VALKEYMODULE_OK;
}

// --- TOPK.QUERY ---
static int CmdQuery(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  int count = argc - 2;
  ValkeyModule_ReplyWithArray(ctx, count);
  for (int i = 0; i < count; i++) {
    size_t len;
    const char* item = ValkeyModule_StringPtrLen(argv[2 + i], &len);
    ValkeyModule_ReplyWithLongLong(ctx, sketch->Query(AsBytes(item, len)) ? 1 : 0);
  }
  return VALKEYMODULE_OK;
}

// --- TOPK.COUNT ---
static int CmdCount(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  int count = argc - 2;
  ValkeyModule_ReplyWithArray(ctx, count);
  for (int i = 0; i < count; i++) {
    size_t len;
    const char* item = ValkeyModule_StringPtrLen(argv[2 + i], &len);
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sketch->Count(AsBytes(item, len))));
  }
  return VALKEYMODULE_OK;
}

// --- TOPK.LIST ---
static int CmdList(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2 && argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  bool withCount = false;
  if (argc == 3) {
    size_t len;
    const char* arg = ValkeyModule_StringPtrLen(argv[2], &len);
    if (!MatchArg({arg, len}, "WITHCOUNT")) {
      return ValkeyModule_ReplyWithError(ctx, "ERR unrecognized option");
    }
    withCount = true;
  }

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  uint32_t n = sketch->NumActive();
  const auto* entries = sketch->GetEntries();
  ValkeyModule_ReplyWithArray(ctx, withCount ? static_cast<long>(n) * 2 : static_cast<long>(n));
  for (uint32_t i = 0; i < n; i++) {
    ValkeyModule_ReplyWithStringBuffer(ctx, entries[i].name, entries[i].nameLen);
    if (withCount) ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(entries[i].count));
  }
  return VALKEYMODULE_OK;
}

// --- TOPK.INFO ---
static int CmdInfo(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  if (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_RESP3) {
    ValkeyModule_ReplyWithMap(ctx, 4);
  } else {
    ValkeyModule_ReplyWithArray(ctx, 8);
  }
  ValkeyModule_ReplyWithSimpleString(ctx, "k");
  ValkeyModule_ReplyWithLongLong(ctx, sketch->K());
  ValkeyModule_ReplyWithSimpleString(ctx, "width");
  ValkeyModule_ReplyWithLongLong(ctx, sketch->Width());
  ValkeyModule_ReplyWithSimpleString(ctx, "depth");
  ValkeyModule_ReplyWithLongLong(ctx, sketch->Depth());
  ValkeyModule_ReplyWithSimpleString(ctx, "decay");
  ValkeyModule_ReplyWithDouble(ctx, sketch->Decay());
  return VALKEYMODULE_OK;
}

// --- TOPK.LOADCHUNK (private, AOF-only) ---
// Single-shot form: TOPK.LOADCHUNK key payload
// Chunked form (for large sketches > 32 MiB):
//   TOPK.LOADCHUNK key 0 <meta+entries>
//   TOPK.LOADCHUNK key <byteOffset+1> <cellSlice>
static int CmdLoadchunk(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3 && argc != 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));

  if (argc == 3) {
    size_t dataLen;
    const char* data = ValkeyModule_StringPtrLen(argv[2], &dataLen);
    if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY) {
      return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    }
    CreationBudget budget(ctx);
    auto* sketch = budget.Create([&] {
      return TopkDeserializeChunk(data, dataLen);
    });
    if (budget.Rejected()) return VALKEYMODULE_OK;
    if (!sketch) {
      return ValkeyModule_ReplyWithError(ctx, "ERR corrupted payload");
    }
    if (ValkeyModule_ModuleTypeSetValue(key, TopkType, sketch) != VALKEYMODULE_OK) {
      sketch->~TopkSketch();
      RMFree(sketch);
      return ValkeyModule_ReplyWithError(ctx, "ERR failed to set key value");
    }
    ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  long long cursor;
  if (ValkeyModule_StringToLongLong(argv[2], &cursor) != VALKEYMODULE_OK || cursor < 0) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid offset");
  }
  size_t dataLen;
  const char* data = ValkeyModule_StringPtrLen(argv[3], &dataLen);

  if (cursor == 0) {
    if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY) {
      return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    }
    CreationBudget budget(ctx);
    auto* sketch = budget.Create([&] {
      return TopkDeserializeMeta(data, dataLen);
    });
    if (budget.Rejected()) return VALKEYMODULE_OK;
    if (!sketch) {
      return ValkeyModule_ReplyWithError(ctx, "ERR corrupted meta payload");
    }
    if (ValkeyModule_ModuleTypeSetValue(key, TopkType, sketch) != VALKEYMODULE_OK) {
      sketch->~TopkSketch();
      RMFree(sketch);
      return ValkeyModule_ReplyWithError(ctx, "ERR failed to set key value");
    }
  } else {
    if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
      return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
    }
    auto* sketch = GetSketch(key);
    if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    if (!TopkApplyCellSlice(*sketch, static_cast<size_t>(cursor - 1), data, dataLen)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR cell slice out of bounds");
    }
  }

  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- Command Registration ---
int RegisterTopkCommands(ValkeyModuleCtx* ctx) {
  struct CmdEntry {
    const char* name;
    ValkeyModuleCmdFunc handler;
    const char* flags;
  };

  CmdEntry commands[] = {
    {"TOPK.RESERVE",   CmdReserve,   "write deny-oom"},
    {"TOPK.ADD",       CmdAdd,       "write deny-oom"},
    {"TOPK.INCRBY",    CmdIncrby,    "write deny-oom"},
    {"TOPK.QUERY",     CmdQuery,     "readonly"},
    {"TOPK.COUNT",     CmdCount,     "readonly"},
    {"TOPK.LIST",      CmdList,      "readonly"},
    {"TOPK.INFO",      CmdInfo,      "readonly"},
    {"TOPK.LOADCHUNK", CmdLoadchunk, "write deny-oom"},
  };

  for (auto& cmd : commands) {
    if (ValkeyModule_CreateCommand(ctx, cmd.name, cmd.handler, cmd.flags, 1, 1, 1) == VALKEYMODULE_ERR) {
      return VALKEYMODULE_ERR;
    }
  }
  return VALKEYMODULE_OK;
}
