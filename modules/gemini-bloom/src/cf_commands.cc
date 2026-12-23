#include "cf_commands.h"
#include "bloom_mem_guard.h"
#include "cf_rdb.h"
#include "cf_config.h"
#include "cf_chain.h"
#include "cuckoo_filter.h"
#include "bloom_filter.h"
#include "gemini_alloc.h"

#include <climits>
#include <cstring>
#include <strings.h>
#include <string_view>
#include <vector>

// --- Helpers ---

static CuckooChain* GetFilter(ValkeyModuleKey* key) {
  if (ValkeyModule_ModuleTypeGetType(key) != CuckooType) return nullptr;
  return static_cast<CuckooChain*>(ValkeyModule_ModuleTypeGetValue(key));
}

static CuckooChain* AllocFilter(uint64_t capacity, uint32_t bucketSize, uint32_t maxIterations,
                                 uint32_t expansion, uint32_t maxExpansions) {
  auto* mem = static_cast<CuckooChain*>(RMAlloc(sizeof(CuckooChain)));
  if (!mem) return nullptr;
  new (mem) CuckooChain(capacity, bucketSize, maxIterations, expansion, maxExpansions);
  if (!mem->IsValid()) {
    mem->~CuckooChain();
    RMFree(mem);
    return nullptr;
  }
  return mem;
}

struct CfCreateParams {
  uint64_t capacity = 0;
  uint32_t bucketSize = 0;
  uint32_t maxIterations = 0;
  uint32_t expansion = 0;
  uint32_t maxExpansions = 0;
};

static void ReplicateCfReserve(ValkeyModuleCtx* ctx, ValkeyModuleString* key,
                               const CfCreateParams& params) {
  ValkeyModule_Replicate(ctx, "CF.RESERVE", "slclclclcl",
                        key, static_cast<long long>(params.capacity),
                        "BUCKETSIZE", static_cast<long long>(params.bucketSize),
                        "MAXITERATIONS", static_cast<long long>(params.maxIterations),
                        "EXPANSION", static_cast<long long>(params.expansion),
                        "MAXEXPANSIONS", static_cast<long long>(params.maxExpansions));
}

static CuckooChain* OpenOrCreate(ValkeyModuleCtx* ctx, ValkeyModuleString* keyName,
                                  ValkeyModuleKey** outKey, bool* created,
                                  CfCreateParams* outParams) {
  *created = false;
  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, keyName, VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  *outKey = key;

  int type = ValkeyModule_KeyType(key);
  if (type == VALKEYMODULE_KEYTYPE_EMPTY) {
    CfCreateParams params{
      g_cfConfig.defaultCapacity,
      g_cfConfig.defaultBucketSize,
      g_cfConfig.defaultMaxIterations,
      g_cfConfig.defaultExpansion,
      g_cfConfig.defaultMaxExpansions,
    };
    CreationBudget budget(ctx);
    auto* filter = budget.Create([&] {
      return AllocFilter(params.capacity, params.bucketSize, params.maxIterations,
                         params.expansion, params.maxExpansions);
    });
    if (budget.Rejected()) return nullptr;
    if (!filter) {
      ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
      return nullptr;
    }
    if (ValkeyModule_ModuleTypeSetValue(key, CuckooType, filter) != VALKEYMODULE_OK) {
      filter->~CuckooChain();
      RMFree(filter);
      ValkeyModule_ReplyWithError(ctx, "ERR failed to set key value");
      return nullptr;
    }
    *created = true;
    if (outParams) *outParams = params;
    return filter;
  }

  if (type != VALKEYMODULE_KEYTYPE_MODULE) {
    ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    return nullptr;
  }

  auto* filter = GetFilter(key);
  if (!filter) {
    ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    return nullptr;
  }
  if (filter->IsLoading()) {
    ValkeyModule_ReplyWithError(ctx, "ERR filter is being loaded");
    return nullptr;
  }
  return filter;
}

static bool MatchArg(std::string_view arg, std::string_view target) {
  if (arg.size() != target.size()) return false;
  return strncasecmp(arg.data(), target.data(), arg.size()) == 0;
}

static bool RejectIfLoading(ValkeyModuleCtx* ctx, const CuckooChain* filter) {
  if (filter->IsLoading()) {
    ValkeyModule_ReplyWithError(ctx, "ERR filter is being loaded");
    return true;
  }
  return false;
}

// --- CF.RESERVE ---
static int CmdReserve(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  long long capacity;
  if (ValkeyModule_StringToLongLong(argv[2], &capacity) != VALKEYMODULE_OK || capacity <= 0 ||
      static_cast<uint64_t>(capacity) > kCfMaxBuckets) {
    return ValkeyModule_ReplyWithError(ctx, "ERR expected a positive capacity value");
  }

  uint32_t bucketSize = g_cfConfig.defaultBucketSize;
  uint32_t maxIterations = g_cfConfig.defaultMaxIterations;
  uint32_t expansion = g_cfConfig.defaultExpansion;
  uint32_t maxExpansions = g_cfConfig.defaultMaxExpansions;
  bool bucketSizeSet = false, maxIterationsSet = false, expansionSet = false;
  bool maxExpansionsSet = false;

  for (int i = 3; i < argc; i++) {
    size_t len;
    const char* arg = ValkeyModule_StringPtrLen(argv[i], &len);
    auto sv = std::string_view{arg, len};

    if (MatchArg(sv, "BUCKETSIZE")) {
      if (bucketSizeSet) return ValkeyModule_ReplyWithError(ctx, "ERR duplicate BUCKETSIZE option");
      bucketSizeSet = true;
      if (++i >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR BUCKETSIZE expects a numeric argument");
      long long val;
      if (ValkeyModule_StringToLongLong(argv[i], &val) != VALKEYMODULE_OK || val <= 0 ||
          static_cast<uint64_t>(val) > kCfMaxBucketSize) {
        return ValkeyModule_ReplyWithError(ctx, "ERR bad bucket size");
      }
      bucketSize = static_cast<uint32_t>(val);
    } else if (MatchArg(sv, "MAXITERATIONS")) {
      if (maxIterationsSet) return ValkeyModule_ReplyWithError(ctx, "ERR duplicate MAXITERATIONS option");
      maxIterationsSet = true;
      if (++i >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR MAXITERATIONS expects a numeric argument");
      long long val;
      if (ValkeyModule_StringToLongLong(argv[i], &val) != VALKEYMODULE_OK || val <= 0 ||
          static_cast<uint64_t>(val) > kCfMaxIterations) {
        return ValkeyModule_ReplyWithError(ctx, "ERR bad max iterations");
      }
      maxIterations = static_cast<uint32_t>(val);
    } else if (MatchArg(sv, "EXPANSION")) {
      if (expansionSet) return ValkeyModule_ReplyWithError(ctx, "ERR duplicate EXPANSION option");
      expansionSet = true;
      if (++i >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR EXPANSION expects a numeric argument");
      long long val;
      if (ValkeyModule_StringToLongLong(argv[i], &val) != VALKEYMODULE_OK || val < 0 || val > 32768) {
        return ValkeyModule_ReplyWithError(ctx, "ERR bad expansion");
      }
      expansion = static_cast<uint32_t>(val);
    } else if (MatchArg(sv, "MAXEXPANSIONS")) {
      if (maxExpansionsSet) return ValkeyModule_ReplyWithError(ctx, "ERR duplicate MAXEXPANSIONS option");
      maxExpansionsSet = true;
      if (++i >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR MAXEXPANSIONS expects a numeric argument");
      long long val;
      if (ValkeyModule_StringToLongLong(argv[i], &val) != VALKEYMODULE_OK || val <= 0 ||
          static_cast<uint64_t>(val) > kCfMaxLayers) {
        return ValkeyModule_ReplyWithError(ctx, "ERR bad max expansions");
      }
      maxExpansions = static_cast<uint32_t>(val);
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR unrecognized option");
    }
  }

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  int keyType = ValkeyModule_KeyType(key);
  if (keyType != VALKEYMODULE_KEYTYPE_EMPTY) {
    if (keyType == VALKEYMODULE_KEYTYPE_MODULE && GetFilter(key))
      return ValkeyModule_ReplyWithError(ctx, "ERR item exists");
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }

  CfCreateParams createdParams{
    static_cast<uint64_t>(capacity), bucketSize, maxIterations, expansion, maxExpansions,
  };
  CreationBudget budget(ctx);
  auto* filter = budget.Create([&] {
    return AllocFilter(createdParams.capacity, createdParams.bucketSize,
                       createdParams.maxIterations, createdParams.expansion,
                       createdParams.maxExpansions);
  });
  if (budget.Rejected()) return VALKEYMODULE_OK;
  if (!filter) {
    return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
  }

  if (ValkeyModule_ModuleTypeSetValue(key, CuckooType, filter) != VALKEYMODULE_OK) {
    filter->~CuckooChain();
    RMFree(filter);
    return ValkeyModule_ReplyWithError(ctx, "ERR failed to set key value");
  }
  ReplicateCfReserve(ctx, argv[1], createdParams);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

static const char* FilterFullError() { return "ERR filter is full"; }

// --- CF.ADD / CF.ADDNX ---
static int AddCommon(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, bool nx) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  ValkeyModuleKey* key;
  bool created;
  CfCreateParams createdParams;
  auto* filter = OpenOrCreate(ctx, argv[1], &key, &created, &createdParams);
  if (!filter) return VALKEYMODULE_OK;

  size_t len;
  const char* item = ValkeyModule_StringPtrLen(argv[2], &len);
  auto itemSpan = AsBytes(item, len);

  if (nx && !created && filter->Contains(itemSpan)) {
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  auto result = filter->Add(itemSpan);
  if (!result.has_value()) {
    if (created) ValkeyModule_DeleteKey(key);
    return ValkeyModule_ReplyWithError(ctx, FilterFullError());
  }

  if (created) {
    ReplicateCfReserve(ctx, argv[1], createdParams);
    ValkeyModule_Replicate(ctx, nx ? "CF.ADDNX" : "CF.ADD", "ss", argv[1], argv[2]);
  } else {
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, 1);
}

static int CmdAdd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return AddCommon(ctx, argv, argc, false);
}

static int CmdAddnx(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return AddCommon(ctx, argv, argc, true);
}

// --- CF.INSERT / CF.INSERTNX ---
struct CfInsertOptions {
  uint64_t capacity;
  bool noCreate = false;
  int itemsStart = -1;
};

static bool ParseInsertOptions(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc,
                                CfInsertOptions& opts) {
  opts.capacity = g_cfConfig.defaultCapacity;
  bool capacitySet = false;

  for (int i = 2; i < argc; i++) {
    size_t len;
    const char* arg = ValkeyModule_StringPtrLen(argv[i], &len);
    auto sv = std::string_view{arg, len};

    if (MatchArg(sv, "CAPACITY")) {
      if (capacitySet) {
        ValkeyModule_ReplyWithError(ctx, "ERR duplicate CAPACITY option");
        return false;
      }
      if (++i >= argc) { ValkeyModule_WrongArity(ctx); return false; }
      long long val;
      if (ValkeyModule_StringToLongLong(argv[i], &val) != VALKEYMODULE_OK || val <= 0 ||
          static_cast<uint64_t>(val) > kCfMaxBuckets) {
        ValkeyModule_ReplyWithError(ctx, "ERR expected a positive capacity value");
        return false;
      }
      opts.capacity = static_cast<uint64_t>(val);
      capacitySet = true;
    } else if (MatchArg(sv, "NOCREATE")) {
      opts.noCreate = true;
    } else if (MatchArg(sv, "ITEMS")) {
      opts.itemsStart = i + 1;
      break;
    } else {
      ValkeyModule_ReplyWithError(ctx, "ERR unrecognized option");
      return false;
    }
  }

  if (opts.noCreate && capacitySet) {
    ValkeyModule_ReplyWithError(ctx, "ERR NOCREATE cannot be used with CAPACITY");
    return false;
  }
  if (opts.itemsStart < 0) {
    ValkeyModule_ReplyWithError(ctx, "ERR ITEMS keyword not found");
    return false;
  }
  return true;
}

static int InsertCommon(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, bool nx) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  CfInsertOptions opts;
  if (!ParseInsertOptions(ctx, argv, argc, opts)) return VALKEYMODULE_OK;
  if (opts.itemsStart >= argc) {
    return ValkeyModule_WrongArity(ctx);
  }

  int count = argc - opts.itemsStart;

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));

  CuckooChain* filter = nullptr;
  int keyType = ValkeyModule_KeyType(key);
  CfCreateParams createdParams{};

  if (keyType == VALKEYMODULE_KEYTYPE_EMPTY) {
    if (opts.noCreate) {
      return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
    }
    createdParams = {
      opts.capacity,
      g_cfConfig.defaultBucketSize,
      g_cfConfig.defaultMaxIterations,
      g_cfConfig.defaultExpansion,
      g_cfConfig.defaultMaxExpansions,
    };
    CreationBudget budget(ctx);
    filter = budget.Create([&] {
      return AllocFilter(createdParams.capacity, createdParams.bucketSize,
                         createdParams.maxIterations, createdParams.expansion,
                         createdParams.maxExpansions);
    });
    if (budget.Rejected()) return VALKEYMODULE_OK;
    if (!filter) {
      return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    }
    if (ValkeyModule_ModuleTypeSetValue(key, CuckooType, filter) != VALKEYMODULE_OK) {
      filter->~CuckooChain();
      RMFree(filter);
      return ValkeyModule_ReplyWithError(ctx, "ERR failed to set key value");
    }
  } else if (keyType == VALKEYMODULE_KEYTYPE_MODULE) {
    filter = GetFilter(key);
    if (!filter) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    if (RejectIfLoading(ctx, filter)) return VALKEYMODULE_OK;
  } else {
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }

  ValkeyModule_ReplyWithArray(ctx, count);

  bool changed = (keyType == VALKEYMODULE_KEYTYPE_EMPTY);
  for (int i = 0; i < count; i++) {
    size_t len;
    const char* item = ValkeyModule_StringPtrLen(argv[opts.itemsStart + i], &len);
    auto itemSpan = AsBytes(item, len);

    if (nx && filter->Contains(itemSpan)) {
      ValkeyModule_ReplyWithLongLong(ctx, 0);
      continue;
    }

    auto result = filter->Add(itemSpan);
    if (!result.has_value()) {
      // Unlike BF.INSERT, CF.INSERT/CF.INSERTNX do not stop early on a full
      // filter — each remaining item is reported individually as -1 and the
      // loop continues, per the public CF.INSERT documentation.
      ValkeyModule_ReplyWithLongLong(ctx, -1);
      continue;
    }
    ValkeyModule_ReplyWithLongLong(ctx, 1);
    changed = true;
  }

  if (keyType == VALKEYMODULE_KEYTYPE_EMPTY) {
    ReplicateCfReserve(ctx, argv[1], createdParams);
    std::vector<ValkeyModuleString*> args;
    args.reserve(static_cast<size_t>(count) + 3);
    args.push_back(argv[1]);
    args.push_back(ValkeyModule_CreateString(ctx, "NOCREATE", 8));
    args.push_back(ValkeyModule_CreateString(ctx, "ITEMS", 5));
    for (int i = 0; i < count; i++) {
      args.push_back(argv[opts.itemsStart + i]);
    }
    ValkeyModule_Replicate(ctx, nx ? "CF.INSERTNX" : "CF.INSERT", "v", args.data(), args.size());
  } else if (changed) {
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return VALKEYMODULE_OK;
}

static int CmdInsert(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return InsertCommon(ctx, argv, argc, false);
}

static int CmdInsertnx(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return InsertCommon(ctx, argv, argc, true);
}

// --- CF.EXISTS ---
static int CmdExists(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  auto* filter = GetFilter(key);
  if (!filter) return ValkeyModule_ReplyWithLongLong(ctx, 0);
  if (RejectIfLoading(ctx, filter)) return VALKEYMODULE_OK;

  size_t len;
  const char* item = ValkeyModule_StringPtrLen(argv[2], &len);
  return ValkeyModule_ReplyWithLongLong(ctx, filter->Contains(AsBytes(item, len)) ? 1 : 0);
}

// --- CF.MEXISTS ---
static int CmdMexists(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  int count = argc - 2;

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    ValkeyModule_ReplyWithArray(ctx, count);
    for (int i = 0; i < count; i++) ValkeyModule_ReplyWithLongLong(ctx, 0);
    return VALKEYMODULE_OK;
  }

  auto* filter = GetFilter(key);
  if (!filter) {
    ValkeyModule_ReplyWithArray(ctx, count);
    for (int i = 0; i < count; i++) ValkeyModule_ReplyWithLongLong(ctx, 0);
    return VALKEYMODULE_OK;
  }
  if (RejectIfLoading(ctx, filter)) return VALKEYMODULE_OK;

  ValkeyModule_ReplyWithArray(ctx, count);
  for (int i = 0; i < count; i++) {
    size_t len;
    const char* item = ValkeyModule_StringPtrLen(argv[i + 2], &len);
    ValkeyModule_ReplyWithLongLong(ctx, filter->Contains(AsBytes(item, len)) ? 1 : 0);
  }
  return VALKEYMODULE_OK;
}

// --- CF.DEL ---
static int CmdDel(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }

  auto* filter = GetFilter(key);
  if (!filter) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  if (RejectIfLoading(ctx, filter)) return VALKEYMODULE_OK;

  size_t len;
  const char* item = ValkeyModule_StringPtrLen(argv[2], &len);
  bool deleted = filter->Delete(AsBytes(item, len));

  if (deleted) ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithLongLong(ctx, deleted ? 1 : 0);
}

// --- CF.COUNT ---
static int CmdCount(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  auto* filter = GetFilter(key);
  if (!filter) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  if (RejectIfLoading(ctx, filter)) return VALKEYMODULE_OK;

  size_t len;
  const char* item = ValkeyModule_StringPtrLen(argv[2], &len);
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(filter->Count(AsBytes(item, len))));
}

// --- CF.INFO ---
// Field order/names are mandated by the public CF.INFO documentation
// (https://redis.io/commands/cf.info) for client compatibility.
static int CmdInfo(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }

  auto* filter = GetFilter(key);
  if (!filter) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  if (RejectIfLoading(ctx, filter)) return VALKEYMODULE_OK;

  if (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_RESP3) {
    ValkeyModule_ReplyWithMap(ctx, 8);
  } else {
    ValkeyModule_ReplyWithArray(ctx, 16);
  }
  ValkeyModule_ReplyWithSimpleString(ctx, "Size");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(filter->BytesUsed()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Number of buckets");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(filter->TotalBuckets()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Number of filters");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(filter->NumLayers()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Number of items inserted");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(filter->TotalItems()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Number of items deleted");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(filter->TotalDeleted()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Bucket size");
  ValkeyModule_ReplyWithLongLong(ctx, filter->BucketSize());
  ValkeyModule_ReplyWithSimpleString(ctx, "Expansion rate");
  ValkeyModule_ReplyWithLongLong(ctx, filter->Expansion());
  ValkeyModule_ReplyWithSimpleString(ctx, "Max iterations");
  ValkeyModule_ReplyWithLongLong(ctx, filter->MaxIterations());
  return VALKEYMODULE_OK;
}

// --- CF.SCANDUMP ---
// Cursor protocol mirrors BF.SCANDUMP's shape but is independently
// formatted (no byte-format compatibility requirement — see cf_rdb.h).
//   SCANDUMP key 0   -> [1, header]
//   SCANDUMP key 1   -> [2, layer0_buckets]
//   ...
//   SCANDUMP key N+1 -> [0, ""]   (end)
static int CmdScandump(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }

  auto* filter = GetFilter(key);
  if (!filter) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  if (RejectIfLoading(ctx, filter)) return VALKEYMODULE_OK;

  long long cursor;
  if (ValkeyModule_StringToLongLong(argv[2], &cursor) != VALKEYMODULE_OK || cursor < 0) {
    return ValkeyModule_ReplyWithError(ctx, "ERR cursor must be non-negative");
  }

  if (cursor == 0) {
    size_t hdrBytes = CfComputeHeaderSize(*filter);
    auto* hdrBuf = static_cast<char*>(RMAlloc(hdrBytes));
    if (!hdrBuf) {
      return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure during SCANDUMP");
    }
    ValkeyModule_ReplyWithArray(ctx, 2);
    CfSerializeHeader(*filter, hdrBuf);
    ValkeyModule_ReplyWithLongLong(ctx, 1);
    ValkeyModule_ReplyWithStringBuffer(ctx, hdrBuf, hdrBytes);
    RMFree(hdrBuf);
  } else if (cursor >= 1 && static_cast<size_t>(cursor - 1) < filter->NumLayers()) {
    ValkeyModule_ReplyWithArray(ctx, 2);
    size_t idx = static_cast<size_t>(cursor - 1);
    const auto& layer = filter->Layers()[idx];
    ValkeyModule_ReplyWithLongLong(ctx, cursor + 1);
    ValkeyModule_ReplyWithStringBuffer(ctx,
      reinterpret_cast<const char*>(layer.cuckoo.GetBucketArray()), layer.cuckoo.GetDataSize());
  } else {
    ValkeyModule_ReplyWithArray(ctx, 2);
    ValkeyModule_ReplyWithLongLong(ctx, 0);
    ValkeyModule_ReplyWithStringBuffer(ctx, "", 0);
  }
  return VALKEYMODULE_OK;
}

// --- CF.LOADCHUNK ---
static int CmdLoadchunk(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  long long cursor;
  if (ValkeyModule_StringToLongLong(argv[2], &cursor) != VALKEYMODULE_OK || cursor < 1) {
    return ValkeyModule_ReplyWithError(ctx, "ERR cursor must be a positive integer");
  }

  size_t dataLen;
  const char* data = ValkeyModule_StringPtrLen(argv[3], &dataLen);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));

  if (cursor == 1) {
    int keyType = ValkeyModule_KeyType(key);
    if (keyType != VALKEYMODULE_KEYTYPE_EMPTY) {
      if (keyType == VALKEYMODULE_KEYTYPE_MODULE && GetFilter(key)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR received bad data");
      }
      return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    }
    CreationBudget budget(ctx);
    auto* filter = budget.Create([&] {
      return CfDeserializeHeader(data, dataLen);
    });
    if (budget.Rejected()) return VALKEYMODULE_OK;
    if (!filter) {
      return ValkeyModule_ReplyWithError(ctx, "ERR corrupted header payload");
    }
    filter->SetLoading();
    if (ValkeyModule_ModuleTypeSetValue(key, CuckooType, filter) != VALKEYMODULE_OK) {
      filter->~CuckooChain();
      RMFree(filter);
      return ValkeyModule_ReplyWithError(ctx, "ERR failed to set key value");
    }
  } else {
    if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
      return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
    }
    auto* filter = GetFilter(key);
    if (!filter) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    if (!filter->IsLoading()) {
      return ValkeyModule_ReplyWithError(ctx, "ERR received bad data");
    }

    size_t idx = static_cast<size_t>(cursor - 2);
    if (idx >= filter->NumLayers()) {
      ValkeyModule_DeleteKey(key);
      ValkeyModule_Replicate(ctx, "DEL", "s", argv[1]);
      return ValkeyModule_ReplyWithError(ctx, "ERR cursor exceeds layer count");
    }
    if (idx != filter->ChunksLoaded()) {
      ValkeyModule_DeleteKey(key);
      ValkeyModule_Replicate(ctx, "DEL", "s", argv[1]);
      return ValkeyModule_ReplyWithError(ctx, "ERR out-of-order chunk");
    }
    auto& layer = filter->Layers()[idx];
    if (dataLen != static_cast<size_t>(layer.cuckoo.GetDataSize())) {
      ValkeyModule_DeleteKey(key);
      ValkeyModule_Replicate(ctx, "DEL", "s", argv[1]);
      return ValkeyModule_ReplyWithError(ctx, "ERR data length mismatch for layer");
    }
    std::memcpy(layer.cuckoo.GetBucketArray(), data, dataLen);
    layer.cuckoo.RecountItems();
    filter->IncrementChunksLoaded();
    if (filter->ChunksLoaded() == filter->NumLayers()) {
      // A live source can change between SCANDUMP calls. Never publish a
      // completed key that the next full sync or restart would reject.
      if (!filter->HasConsistentItemCount()) {
        ValkeyModule_DeleteKey(key);
        ValkeyModule_Replicate(ctx, "DEL", "s", argv[1]);
        return ValkeyModule_ReplyWithError(ctx, "ERR layer item count does not match header");
      }
      filter->ClearLoading();
    }
  }

  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- Command Registration ---
int RegisterCuckooCommands(ValkeyModuleCtx* ctx) {
  struct CmdEntry {
    const char* name;
    ValkeyModuleCmdFunc handler;
    const char* flags;
  };

  CmdEntry commands[] = {
    {"CF.RESERVE",   CmdReserve,   "write deny-oom"},
    {"CF.ADD",       CmdAdd,       "write deny-oom"},
    {"CF.ADDNX",     CmdAddnx,     "write deny-oom"},
    {"CF.INSERT",    CmdInsert,    "write deny-oom"},
    {"CF.INSERTNX",  CmdInsertnx,  "write deny-oom"},
    {"CF.EXISTS",    CmdExists,    "readonly"},
    {"CF.MEXISTS",   CmdMexists,   "readonly"},
    {"CF.DEL",       CmdDel,       "write"},
    {"CF.COUNT",     CmdCount,     "readonly"},
    {"CF.INFO",      CmdInfo,      "readonly"},
    {"CF.SCANDUMP",  CmdScandump,  "readonly fast"},
    {"CF.LOADCHUNK", CmdLoadchunk, "write deny-oom"},
  };

  for (auto& cmd : commands) {
    if (ValkeyModule_CreateCommand(ctx, cmd.name, cmd.handler, cmd.flags, 1, 1, 1) == VALKEYMODULE_ERR) {
      return VALKEYMODULE_ERR;
    }
  }
  return VALKEYMODULE_OK;
}
