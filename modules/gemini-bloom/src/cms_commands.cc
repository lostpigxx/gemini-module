#include "cms_commands.h"
#include "bloom_mem_guard.h"
#include "cms_rdb.h"
#include "cms_sketch.h"
#include "bloom_filter.h"
#include "gemini_alloc.h"
#include "sketch_merge.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <strings.h>
#include <string_view>

using gemini_bloom::SmallBuf;

// --- Helpers ---

static CmsSketch* GetSketch(ValkeyModuleKey* key) {
  if (ValkeyModule_ModuleTypeGetType(key) != CmsType) return nullptr;
  return static_cast<CmsSketch*>(ValkeyModule_ModuleTypeGetValue(key));
}

static bool MatchArg(std::string_view arg, std::string_view target) {
  if (arg.size() != target.size()) return false;
  return strncasecmp(arg.data(), target.data(), arg.size()) == 0;
}

static CmsSketch* SetKeyValue(ValkeyModuleCtx* ctx, ValkeyModuleKey* key, std::optional<CmsSketch>&& maybeSketch) {
  if (!maybeSketch) {
    ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    return nullptr;
  }
  auto* sketch = static_cast<CmsSketch*>(RMAlloc(sizeof(CmsSketch)));
  if (!sketch) {
    ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    return nullptr;
  }
  new (sketch) CmsSketch(std::move(*maybeSketch));
  if (ValkeyModule_ModuleTypeSetValue(key, CmsType, sketch) != VALKEYMODULE_OK) {
    sketch->~CmsSketch();
    RMFree(sketch);
    ValkeyModule_ReplyWithError(ctx, "ERR failed to set key value");
    return nullptr;
  }
  return sketch;
}

// --- CMS.INITBYDIM ---
static int CmdInitbydim(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  long long width, depth;
  if (ValkeyModule_StringToLongLong(argv[2], &width) != VALKEYMODULE_OK || width <= 0 ||
      static_cast<uint64_t>(width) > kCmsMaxWidth) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid width");
  }
  if (ValkeyModule_StringToLongLong(argv[3], &depth) != VALKEYMODULE_OK || depth <= 0 ||
      static_cast<uint64_t>(depth) > kCmsMaxDepth) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid depth");
  }

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key already exists");
  }

  CreationBudget budget(ctx);
  auto maybeSketch = budget.Create([&] {
    return CmsSketch::Create(static_cast<uint32_t>(width), static_cast<uint32_t>(depth));
  });
  if (budget.Rejected()) return VALKEYMODULE_OK;
  if (!SetKeyValue(ctx, key, std::move(maybeSketch))) return VALKEYMODULE_OK;

  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- CMS.INITBYPROB ---
static int CmdInitbyprob(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  double error, probability;
  if (ValkeyModule_StringToDouble(argv[2], &error) != VALKEYMODULE_OK) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid error rate");
  }
  if (ValkeyModule_StringToDouble(argv[3], &probability) != VALKEYMODULE_OK) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid probability");
  }

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key already exists");
  }

  CreationBudget budget(ctx);
  auto maybeSketch = budget.Create([&] {
    return CmsSketch::CreateByProb(error, probability);
  });
  if (budget.Rejected()) return VALKEYMODULE_OK;
  if (!maybeSketch) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid error/probability values");
  }
  if (!SetKeyValue(ctx, key, std::move(maybeSketch))) return VALKEYMODULE_OK;

  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- CMS.INCRBY ---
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

  size_t numItems = static_cast<size_t>((argc - 2) / 2);
  SmallBuf<std::span<const std::byte>> items;
  SmallBuf<int64_t> deltas;
  SmallBuf<uint64_t> results;
  if (!items.Init(numItems) || !deltas.Init(numItems) || !results.Init(numItems)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
  }
  for (size_t i = 0; i < numItems; i++) {
    long long delta;
    if (ValkeyModule_StringToLongLong(argv[3 + i * 2], &delta) != VALKEYMODULE_OK) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid increment");
    }
    deltas[i] = delta;
    size_t len;
    const char* item = ValkeyModule_StringPtrLen(argv[2 + i * 2], &len);
    items[i] = AsBytes(item, len);
  }

  if (!sketch->IncrByBatch({items.data(), numItems}, {deltas.data(), numItems}, {results.data(), numItems})) {
    return ValkeyModule_ReplyWithError(ctx, "ERR overflow error");
  }

  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(numItems));
  for (size_t i = 0; i < numItems; i++) {
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(results[i]));
  }

  ValkeyModule_ReplicateVerbatim(ctx);
  return VALKEYMODULE_OK;
}

// --- CMS.QUERY ---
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
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sketch->Query(AsBytes(item, len))));
  }
  return VALKEYMODULE_OK;
}

// --- CMS.MERGE ---
static bool ParseWeights(ValkeyModuleCtx* ctx, const gemini_bloom::MergeArguments& args, SmallBuf<double>& weights) {
  if (!weights.Init(args.sources.size())) {
    ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    return false;
  }
  const auto options = args.options;
  if (options.empty()) {
    std::fill_n(weights.data(), weights.size(), 1.0);
    return true;
  }
  size_t len;
  const char* name = ValkeyModule_StringPtrLen(options.front(), &len);
  if (!MatchArg({name, len}, "WEIGHTS")) {
    ValkeyModule_ReplyWithError(ctx, "ERR unrecognized option");
    return false;
  }
  if (options.size() - 1 != weights.size()) {
    ValkeyModule_WrongArity(ctx);
    return false;
  }
  for (size_t i = 0; i < weights.size(); ++i) {
    if (ValkeyModule_StringToDouble(options[1 + i], &weights[i]) != VALKEYMODULE_OK || !std::isfinite(weights[i]) ||
        weights[i] < 0) {
      ValkeyModule_ReplyWithError(ctx, "ERR invalid weight");
      return false;
    }
  }
  return true;
}

static int CmdMerge(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  auto args = gemini_bloom::ParseMergeArguments(ctx, argv, argc);
  if (!args) return VALKEYMODULE_OK;
  SmallBuf<double> weights;
  if (!ParseWeights(ctx, *args, weights)) return VALKEYMODULE_OK;

  // CMS requires a pre-existing destination and checks it before the sources.
  auto* key = ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE);
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* dest = GetSketch(key);
  if (!dest) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  SmallBuf<const CmsSketch*> sources;
  if (!gemini_bloom::ReadMergeSources(ctx, *args, GetSketch, sources)) return VALKEYMODULE_OK;

  switch (dest->MergeWithStatus(sources.Values(), weights.Values())) {
    case CmsSketch::MergeStatus::DimensionMismatch:
      return ValkeyModule_ReplyWithError(ctx, "ERR width/depth mismatch");
    case CmsSketch::MergeStatus::InvalidWeight:
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid weight");
    case CmsSketch::MergeStatus::Overflow:
      return ValkeyModule_ReplyWithError(ctx, "ERR overflow error");
    case CmsSketch::MergeStatus::AllocFailure:
      return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    case CmsSketch::MergeStatus::Ok:
      break;
  }
  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- CMS.INFO ---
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
    ValkeyModule_ReplyWithMap(ctx, 3);
  } else {
    ValkeyModule_ReplyWithArray(ctx, 6);
  }
  ValkeyModule_ReplyWithSimpleString(ctx, "width");
  ValkeyModule_ReplyWithLongLong(ctx, sketch->Width());
  ValkeyModule_ReplyWithSimpleString(ctx, "depth");
  ValkeyModule_ReplyWithLongLong(ctx, sketch->Depth());
  ValkeyModule_ReplyWithSimpleString(ctx, "count");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sketch->TotalCount()));
  return VALKEYMODULE_OK;
}

// --- CMS.LOADCHUNK (private, AOF-only) ---
// Single-shot form: CMS.LOADCHUNK key payload
// Chunked form (for large sketches > 32 MiB):
//   CMS.LOADCHUNK key 0 <header>
//   CMS.LOADCHUNK key <byteOffset+1> <counterSlice>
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
      return CmsDeserializeChunk(data, dataLen);
    });
    if (budget.Rejected()) return VALKEYMODULE_OK;
    if (!sketch) {
      return ValkeyModule_ReplyWithError(ctx, "ERR corrupted payload");
    }
    if (ValkeyModule_ModuleTypeSetValue(key, CmsType, sketch) != VALKEYMODULE_OK) {
      sketch->~CmsSketch();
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
      return CmsDeserializeHeaderOnly(data, dataLen);
    });
    if (budget.Rejected()) return VALKEYMODULE_OK;
    if (!sketch) {
      return ValkeyModule_ReplyWithError(ctx, "ERR corrupted header payload");
    }
    if (ValkeyModule_ModuleTypeSetValue(key, CmsType, sketch) != VALKEYMODULE_OK) {
      sketch->~CmsSketch();
      RMFree(sketch);
      return ValkeyModule_ReplyWithError(ctx, "ERR failed to set key value");
    }
  } else {
    if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
      return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
    }
    auto* sketch = GetSketch(key);
    if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    if (!CmsApplyCounterSlice(*sketch, static_cast<size_t>(cursor - 1), data, dataLen)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR counter slice out of bounds");
    }
  }

  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- Command Registration ---
int RegisterCmsCommands(ValkeyModuleCtx* ctx) {
  struct CmdEntry {
    const char* name;
    ValkeyModuleCmdFunc handler;
    const char* flags;
  };

  CmdEntry commands[] = {
    {"CMS.INITBYDIM",  CmdInitbydim,  "write deny-oom"},
    {"CMS.INITBYPROB", CmdInitbyprob, "write deny-oom"},
    {"CMS.INCRBY",     CmdIncrby,     "write deny-oom"},
    {"CMS.QUERY",      CmdQuery,      "readonly"},
    {"CMS.MERGE",      CmdMerge,      "write deny-oom getkeys-api"},
    {"CMS.INFO",       CmdInfo,       "readonly"},
    {"CMS.LOADCHUNK",  CmdLoadchunk,  "write deny-oom"},
  };

  for (auto& cmd : commands) {
    int fk = (std::strcmp(cmd.name, "CMS.MERGE") == 0) ? 0 : 1;
    if (ValkeyModule_CreateCommand(ctx, cmd.name, cmd.handler, cmd.flags, fk, fk, fk) == VALKEYMODULE_ERR) {
      return VALKEYMODULE_ERR;
    }
  }

  // Redis 7 dynamic KeySpecs for CMS.MERGE:
  //   CMS.MERGE dest numKeys src1 [src2 ...] [WEIGHTS w1 [w2 ...]]
  ValkeyModuleCommand* mergeCmd = ValkeyModule_GetCommand(ctx, "CMS.MERGE");
  if (mergeCmd) {
    static ValkeyModuleCommandKeySpec kMergeKeySpecs[3] = {};
    kMergeKeySpecs[0].flags = VALKEYMODULE_CMD_KEY_RW | VALKEYMODULE_CMD_KEY_UPDATE;
    kMergeKeySpecs[0].begin_search_type = VALKEYMODULE_KSPEC_BS_INDEX;
    kMergeKeySpecs[0].bs.index.pos = 1;
    kMergeKeySpecs[0].find_keys_type = VALKEYMODULE_KSPEC_FK_RANGE;
    kMergeKeySpecs[0].fk.range.lastkey = 0;
    kMergeKeySpecs[0].fk.range.keystep = 1;
    kMergeKeySpecs[0].fk.range.limit = 0;

    kMergeKeySpecs[1].flags = VALKEYMODULE_CMD_KEY_RO | VALKEYMODULE_CMD_KEY_ACCESS;
    kMergeKeySpecs[1].begin_search_type = VALKEYMODULE_KSPEC_BS_INDEX;
    kMergeKeySpecs[1].bs.index.pos = 2;
    kMergeKeySpecs[1].find_keys_type = VALKEYMODULE_KSPEC_FK_KEYNUM;
    kMergeKeySpecs[1].fk.keynum.keynumidx = 0;
    kMergeKeySpecs[1].fk.keynum.firstkey = 1;
    kMergeKeySpecs[1].fk.keynum.keystep = 1;

    ValkeyModuleCommandInfo info = {};
    info.version = VALKEYMODULE_COMMAND_INFO_VERSION;
    info.arity = -4;
    info.key_specs = kMergeKeySpecs;
    if (ValkeyModule_SetCommandInfo(mergeCmd, &info) == VALKEYMODULE_ERR) {
      return VALKEYMODULE_ERR;
    }
  }
  return VALKEYMODULE_OK;
}
