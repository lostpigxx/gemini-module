#include "cf_commands.h"
#include "filter_creation.h"
#include "cf_rdb.h"
#include "cf_config.h"
#include "cf_chain.h"
#include "cuckoo_filter.h"
#include "bloom_filter.h"
#include "gemini_alloc.h"
#include "membership_commands.h"
#include "filter_transfer.h"

#include <algorithm>
#include <climits>
#include <iterator>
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

static bool MatchArg(std::string_view arg, std::string_view target) {
  if (arg.size() != target.size()) return false;
  return strncasecmp(arg.data(), target.data(), arg.size()) == 0;
}

using gemini_bloom::MembershipReply;
using gemini_bloom::RejectIfLoading;

// --- CF.RESERVE ---
using gemini_bloom::FilterWrite;

static CfCreateParams CuckooDefaults() {
  return {g_cfConfig.defaultCapacity, g_cfConfig.defaultBucketSize, g_cfConfig.defaultMaxIterations,
          g_cfConfig.defaultExpansion, g_cfConfig.defaultMaxExpansions};
}

static auto OpenCuckoo(ValkeyModuleCtx* ctx, ValkeyModuleString* name, FilterWrite mode, const CfCreateParams& params) {
  return gemini_bloom::OpenFilter(ctx, name, mode, CuckooType, GetFilter, [&] {
    return AllocFilter(params.capacity, params.bucketSize, params.maxIterations, params.expansion,
                       params.maxExpansions);
  });
}

static const char* ParseCuckooReserve(ValkeyModuleString** argv, int argc, CfCreateParams& params) {
  if (!gemini_bloom::ParseCapacity(argv[2], kCfMaxBuckets, params.capacity)) {
    return "ERR expected a positive capacity value";
  }
  struct Option {
    const char* name;
    uint32_t& value;
    long long min, max;
    const char* duplicate;
    const char* missing;
    const char* invalid;
    bool seen = false;
  };
  Option options[] = {
      {"BUCKETSIZE", params.bucketSize, 1, kCfMaxBucketSize, "ERR duplicate BUCKETSIZE option",
       "ERR BUCKETSIZE expects a numeric argument", "ERR bad bucket size"},
      {"MAXITERATIONS", params.maxIterations, 1, kCfMaxIterations, "ERR duplicate MAXITERATIONS option",
       "ERR MAXITERATIONS expects a numeric argument", "ERR bad max iterations"},
      {"EXPANSION", params.expansion, 0, 32768, "ERR duplicate EXPANSION option",
       "ERR EXPANSION expects a numeric argument", "ERR bad expansion"},
      {"MAXEXPANSIONS", params.maxExpansions, 1, kCfMaxLayers, "ERR duplicate MAXEXPANSIONS option",
       "ERR MAXEXPANSIONS expects a numeric argument", "ERR bad max expansions"},
  };
  for (int i = 3; i < argc; ++i) {
    size_t len;
    const char* data = ValkeyModule_StringPtrLen(argv[i], &len);
    auto* option = std::find_if(std::begin(options), std::end(options),
                                [&](const Option& opt) { return MatchArg({data, len}, opt.name); });
    if (option == std::end(options)) return "ERR unrecognized option";
    if (option->seen) return option->duplicate;
    if (++i >= argc) return option->missing;
    long long value;
    if (ValkeyModule_StringToLongLong(argv[i], &value) != VALKEYMODULE_OK || value < option->min || value > option->max)
      return option->invalid;
    option->value = static_cast<uint32_t>(value);
    option->seen = true;
  }
  return nullptr;
}

static int CmdReserve(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);
  auto params = CuckooDefaults();
  if (const auto* error = ParseCuckooReserve(argv, argc, params)) return ValkeyModule_ReplyWithError(ctx, error);
  if (!OpenCuckoo(ctx, argv[1], FilterWrite::kReserve, params).filter) return VALKEYMODULE_OK;
  ReplicateCfReserve(ctx, argv[1], params);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

static const char* FilterFullError() { return "ERR filter is full"; }

// --- CF.ADD / CF.ADDNX ---
static int AddCommon(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, bool nx) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto createdParams = CuckooDefaults();
  auto [key, filter, created] = OpenCuckoo(ctx, argv[1], FilterWrite::kCreateIfMissing, createdParams);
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
      if (!gemini_bloom::ParseCapacity(argv[i], kCfMaxBuckets, opts.capacity)) {
        ValkeyModule_ReplyWithError(ctx, "ERR expected a positive capacity value");
        return false;
      }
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

  const auto mode = opts.noCreate ? FilterWrite::kExistingOnly : FilterWrite::kCreateIfMissing;
  auto createdParams = CuckooDefaults();
  createdParams.capacity = opts.capacity;
  auto [key, filter, created] = OpenCuckoo(ctx, argv[1], mode, createdParams);
  if (!filter) return VALKEYMODULE_OK;

  ValkeyModule_ReplyWithArray(ctx, count);

  bool changed = created;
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

  if (created) {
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

static void ReplyBatch(ValkeyModuleCtx* ctx, const CuckooChain& filter, ValkeyModuleString** items, int count) {
  for (int i = 0; i < count; ++i) {
    ValkeyModule_ReplyWithLongLong(ctx, filter.Contains(gemini_bloom::ItemBytes(items[i])) ? 1 : 0);
  }
}

static int CmdExists(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return gemini_bloom::ReplyMembership(ctx, argv, argc, MembershipReply::kSingle, GetFilter, ReplyBatch);
}

static int CmdMexists(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return gemini_bloom::ReplyMembership(ctx, argv, argc, MembershipReply::kArray, GetFilter, ReplyBatch);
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
namespace {

struct CuckooTransfer {
  static constexpr auto Lookup = GetFilter;
  static constexpr auto HeaderSize = CfComputeHeaderSize;
  static constexpr auto Encode = CfSerializeHeader;
  static CuckooChain* Decode(const void* data, size_t size) {
    auto* filter = CfDeserializeHeader(data, size);
    // Valkey can continue loading an AOF after a command returns an error.
    // Surface an actionable warning only during recovery, never on client input.
    if (!filter && (ValkeyModule_GetContextFlags(nullptr) & VALKEYMODULE_CTX_FLAGS_LOADING)) {
      ValkeyModule_Log(nullptr, "warning",
                       "GeminiBloom: CF.LOADCHUNK header rejected during recovery. CF keys may be missing. "
                       "Only v2 dumps are supported. Rebuild old filters from source data.");
    }
    return filter;
  }
  static ValkeyModuleType* Type() { return CuckooType; }

  static auto Bytes(auto& layer) {
    return std::span(layer.cuckoo.GetBucketArray(), static_cast<size_t>(layer.cuckoo.GetDataSize()));
  }

  static void AfterCopy(CfFilterLayer& layer) { layer.cuckoo.RecountItems(); }
  static const char* Validate(const CuckooChain& filter) {
    // A live source can change between SCANDUMP calls. Reject a count
    // mismatch before publishing a value that would fail on restart.
    return filter.HasConsistentItemCount() ? nullptr : "ERR layer item count does not match header";
  }
  static void Notify(ValkeyModuleCtx*, ValkeyModuleString*) {}
};

}  // namespace

// --- Command Registration ---
int RegisterCuckooCommands(ValkeyModuleCtx* ctx) {
  struct CmdEntry {
    const char* name;
    ValkeyModuleCmdFunc handler;
    const char* flags;
  };

  CmdEntry commands[] = {
      {"CF.RESERVE", CmdReserve, "write deny-oom"},
      {"CF.ADD", CmdAdd, "write deny-oom"},
      {"CF.ADDNX", CmdAddnx, "write deny-oom"},
      {"CF.INSERT", CmdInsert, "write deny-oom"},
      {"CF.INSERTNX", CmdInsertnx, "write deny-oom"},
      {"CF.EXISTS", CmdExists, "readonly"},
      {"CF.MEXISTS", CmdMexists, "readonly"},
      {"CF.DEL", CmdDel, "write"},
      {"CF.COUNT", CmdCount, "readonly"},
      {"CF.INFO", CmdInfo, "readonly"},
      {"CF.SCANDUMP", gemini_bloom::ScanFilter<CuckooTransfer>, "readonly fast"},
      {"CF.LOADCHUNK", gemini_bloom::LoadFilter<CuckooTransfer>, "write deny-oom"},
  };

  for (auto& cmd : commands) {
    if (ValkeyModule_CreateCommand(ctx, cmd.name, cmd.handler, cmd.flags, 1, 1, 1) == VALKEYMODULE_ERR) {
      return VALKEYMODULE_ERR;
    }
  }
  return VALKEYMODULE_OK;
}
