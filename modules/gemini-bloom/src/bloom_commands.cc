#include "bloom_commands.h"
#include "bloom_mem_guard.h"
#include "bloom_rdb.h"
#include "bloom_config.h"
#include "sb_chain.h"
#include "gemini_alloc.h"

#include <climits>
#include <cmath>
#include <cstring>
#include <string>
#include <strings.h>
#include <string_view>
#include <vector>

// --- Helpers ---

static ScalingBloomFilter* GetFilter(ValkeyModuleKey* key) {
  if (ValkeyModule_ModuleTypeGetType(key) != BloomType) return nullptr;
  return static_cast<ScalingBloomFilter*>(ValkeyModule_ModuleTypeGetValue(key));
}

static ScalingBloomFilter* AllocFilter(uint64_t cap, double rate,
                                        unsigned expansion, bool fixed) {
  auto flg = BloomFlags::Use64Bit | BloomFlags::NoRound;
  if (fixed) flg = flg | BloomFlags::FixedSize;
  auto* mem = static_cast<ScalingBloomFilter*>(RMAlloc(sizeof(ScalingBloomFilter)));
  if (!mem) return nullptr;
  new (mem) ScalingBloomFilter(cap, rate, flg, expansion);
  if (!mem->IsValid()) {
    mem->~ScalingBloomFilter();
    RMFree(mem);
    return nullptr;
  }
  return mem;
}

struct BloomCreateParams {
  uint64_t capacity = 0;
  double errorRate = 0.0;
  unsigned expansion = 0;
  bool fixed = false;
};

static void ReplicateBloomInsert(ValkeyModuleCtx* ctx, ValkeyModuleString* key,
                                 const BloomCreateParams& params,
                                 ValkeyModuleString** items, int count) {
  std::string rateStr = FormatDoubleRoundTrip(params.errorRate);
  std::vector<ValkeyModuleString*> args;
  args.reserve(static_cast<size_t>(count) + 8);
  args.push_back(key);
  args.push_back(ValkeyModule_CreateString(ctx, "ERROR", 5));
  args.push_back(ValkeyModule_CreateString(ctx, rateStr.data(), rateStr.size()));
  args.push_back(ValkeyModule_CreateString(ctx, "CAPACITY", 8));
  args.push_back(ValkeyModule_CreateStringFromLongLong(ctx, static_cast<long long>(params.capacity)));
  if (params.fixed) {
    args.push_back(ValkeyModule_CreateString(ctx, "NONSCALING", 10));
  } else {
    args.push_back(ValkeyModule_CreateString(ctx, "EXPANSION", 9));
    args.push_back(ValkeyModule_CreateStringFromLongLong(ctx, static_cast<long long>(params.expansion)));
  }
  args.push_back(ValkeyModule_CreateString(ctx, "ITEMS", 5));
  for (int i = 0; i < count; i++) {
    args.push_back(items[i]);
  }
  ValkeyModule_Replicate(ctx, "BF.INSERT", "v", args.data(), args.size());
}

static ScalingBloomFilter* OpenOrCreate(ValkeyModuleCtx* ctx, ValkeyModuleString* keyName,
                                         ValkeyModuleKey** outKey, bool* created,
                                         BloomCreateParams* outParams) {
  *created = false;
  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, keyName, VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  *outKey = key;

  int type = ValkeyModule_KeyType(key);
  if (type == VALKEYMODULE_KEYTYPE_EMPTY) {
    BloomCreateParams params{
      g_bloomConfig.defaultCapacity,
      g_bloomConfig.defaultErrorRate,
      g_bloomConfig.defaultExpansion,
      false,
    };
    CreationBudget budget(ctx);
    auto* filter = budget.Create([&] {
      return AllocFilter(params.capacity, params.errorRate, params.expansion, params.fixed);
    });
    if (budget.Rejected()) return nullptr;
    if (!filter) {
      ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
      return nullptr;
    }
    if (ValkeyModule_ModuleTypeSetValue(key, BloomType, filter) != VALKEYMODULE_OK) {
      filter->~ScalingBloomFilter();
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

static const char* FilterFullError(const ScalingBloomFilter* filter) {
  return HasFlag(filter->Flags(), BloomFlags::FixedSize)
    ? "ERR non scaling filter is full"
    : "ERR filter expansion failed";
}

static void NotifyBloomEvent(ValkeyModuleCtx* ctx, const char* event, ValkeyModuleString* key) {
  ValkeyModule_NotifyKeyspaceEvent(ctx, VALKEYMODULE_NOTIFY_MODULE, event, key);
}

static bool RejectIfLoading(ValkeyModuleCtx* ctx, const ScalingBloomFilter* filter) {
  if (filter->IsLoading()) {
    ValkeyModule_ReplyWithError(ctx, "ERR filter is being loaded");
    return true;
  }
  return false;
}

// --- BF.RESERVE ---
static int CmdReserve(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  double rate;
  if (ValkeyModule_StringToDouble(argv[2], &rate) != VALKEYMODULE_OK ||
      !std::isfinite(rate) || rate <= 0.0 || rate >= 1.0) {
    return ValkeyModule_ReplyWithError(ctx, "ERR false positive rate must be in (0, 1)");
  }

  long long cap;
  if (ValkeyModule_StringToLongLong(argv[3], &cap) != VALKEYMODULE_OK || cap <= 0 ||
      static_cast<uint64_t>(cap) > kMaxCapacity) {
    return ValkeyModule_ReplyWithError(ctx, "ERR expected a positive capacity value");
  }

  unsigned expansion = g_bloomConfig.defaultExpansion;
  bool fixed = false;
  bool expansionSeen = false;
  bool expansionSet = false;
  bool nonscalingSet = false;

  for (int i = 4; i < argc; i++) {
    size_t len;
    const char* arg = ValkeyModule_StringPtrLen(argv[i], &len);
    auto sv = std::string_view{arg, len};

    if (MatchArg(sv, "EXPANSION")) {
      if (expansionSeen)
        return ValkeyModule_ReplyWithError(ctx, "ERR duplicate EXPANSION option");
      expansionSeen = true;
      if (++i >= argc)
        return ValkeyModule_ReplyWithError(ctx, "ERR EXPANSION expects a numeric argument");
      long long val;
      if (ValkeyModule_StringToLongLong(argv[i], &val) != VALKEYMODULE_OK ||
          val < 0 || static_cast<unsigned long long>(val) > kMaxExpansion) {
        return ValkeyModule_ReplyWithError(ctx, "ERR bad expansion");
      }
      if (val == 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR expansion should be greater or equal to 1");
      }
      expansion = static_cast<unsigned>(val);
      expansionSet = true;
    } else if (MatchArg(sv, "NONSCALING")) {
      if (nonscalingSet)
        return ValkeyModule_ReplyWithError(ctx, "ERR duplicate NONSCALING option");
      nonscalingSet = true;
      fixed = true;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR unrecognized option");
    }
  }

  if (fixed && expansionSet) {
    return ValkeyModule_ReplyWithError(ctx, "ERR Nonscaling filters cannot expand");
  }

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  int keyType = ValkeyModule_KeyType(key);
  if (keyType != VALKEYMODULE_KEYTYPE_EMPTY) {
    if (keyType == VALKEYMODULE_KEYTYPE_MODULE && GetFilter(key))
      return ValkeyModule_ReplyWithError(ctx, "ERR item exists");
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }

  CreationBudget budget(ctx);
  auto* filter = budget.Create([&] {
    return AllocFilter(static_cast<uint64_t>(cap), rate, expansion, fixed);
  });
  if (budget.Rejected()) return VALKEYMODULE_OK;
  if (!filter) {
    return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
  }

  if (ValkeyModule_ModuleTypeSetValue(key, BloomType, filter) != VALKEYMODULE_OK) {
    filter->~ScalingBloomFilter();
    RMFree(filter);
    return ValkeyModule_ReplyWithError(ctx, "ERR failed to set key value");
  }
  if (fixed) {
    ValkeyModule_Replicate(ctx, "BF.RESERVE", "sssc", argv[1], argv[2], argv[3], "NONSCALING");
  } else {
    ValkeyModule_Replicate(ctx, "BF.RESERVE", "ssscl", argv[1], argv[2], argv[3], "EXPANSION",
                          static_cast<long long>(expansion));
  }
  NotifyBloomEvent(ctx, "bf.reserve", argv[1]);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- BF.ADD ---
static int CmdAdd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  ValkeyModuleKey* key;
  bool created;
  BloomCreateParams createdParams;
  auto* filter = OpenOrCreate(ctx, argv[1], &key, &created, &createdParams);
  if (!filter) return VALKEYMODULE_OK;

  size_t len;
  const char* item = ValkeyModule_StringPtrLen(argv[2], &len);
  auto result = filter->Put(AsBytes(item, len));

  if (!result.has_value()) {
    const char* err = FilterFullError(filter);
    if (created) ValkeyModule_DeleteKey(key);
    return ValkeyModule_ReplyWithError(ctx, err);
  }

  if (created) {
    ReplicateBloomInsert(ctx, argv[1], createdParams, argv + 2, 1);
    NotifyBloomEvent(ctx, "bf.add", argv[1]);
  } else if (*result) {
    ValkeyModule_ReplicateVerbatim(ctx);
    NotifyBloomEvent(ctx, "bf.add", argv[1]);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, *result ? 1 : 0);
}

// --- BF.MADD ---
static int CmdMadd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  ValkeyModuleKey* key;
  bool created;
  BloomCreateParams createdParams;
  auto* filter = OpenOrCreate(ctx, argv[1], &key, &created, &createdParams);
  if (!filter) return VALKEYMODULE_OK;

  int count = argc - 2;
  ValkeyModule_ReplyWithArray(ctx, VALKEYMODULE_POSTPONED_ARRAY_LEN);

  bool changed = created;
  long replied = 0;
  for (int i = 0; i < count; i++) {
    size_t len;
    const char* item = ValkeyModule_StringPtrLen(argv[i + 2], &len);
    auto result = filter->Put(AsBytes(item, len));
    if (!result.has_value()) {
      ValkeyModule_ReplyWithError(ctx, FilterFullError(filter));
      replied++;
      break;
    }
    ValkeyModule_ReplyWithLongLong(ctx, *result ? 1 : 0);
    if (*result) changed = true;
    replied++;
  }
  ValkeyModule_ReplySetArrayLength(ctx, replied);

  if (created) {
    ReplicateBloomInsert(ctx, argv[1], createdParams, argv + 2, count);
    NotifyBloomEvent(ctx, "bf.madd", argv[1]);
  } else if (changed) {
    ValkeyModule_ReplicateVerbatim(ctx);
    NotifyBloomEvent(ctx, "bf.madd", argv[1]);
  }
  return VALKEYMODULE_OK;
}

// --- BF.INSERT ---
// Parsed options are collected into a struct before any Redis state is touched.
struct InsertOptions {
  double errorRate;
  uint64_t capacity;
  unsigned expansion;
  bool noCreate = false;
  bool fixedSize = false;
  int itemsStart = -1;
};

// Returns true on success; on failure, replies to the client and returns false.
static bool ParseInsertOptions(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                                int argc, InsertOptions& opts) {
  opts.errorRate = g_bloomConfig.defaultErrorRate;
  opts.capacity = g_bloomConfig.defaultCapacity;
  opts.expansion = g_bloomConfig.defaultExpansion;
  bool expansionSeen = false;
  bool expansionPositive = false;
  bool capacitySet = false;
  bool errorSet = false;
  bool nonscalingSet = false;

  for (int i = 2; i < argc; i++) {
    size_t len;
    const char* arg = ValkeyModule_StringPtrLen(argv[i], &len);
    auto sv = std::string_view{arg, len};

    if (MatchArg(sv, "ERROR")) {
      if (errorSet) {
        ValkeyModule_ReplyWithError(ctx, "ERR duplicate ERROR option");
        return false;
      }
      if (++i >= argc) { ValkeyModule_WrongArity(ctx); return false; }
      double val;
      if (ValkeyModule_StringToDouble(argv[i], &val) != VALKEYMODULE_OK ||
          !std::isfinite(val) || val <= 0.0 || val >= 1.0) {
        ValkeyModule_ReplyWithError(ctx, "ERR false positive rate must be in (0, 1)");
        return false;
      }
      opts.errorRate = val;
      errorSet = true;
    } else if (MatchArg(sv, "CAPACITY")) {
      if (capacitySet) {
        ValkeyModule_ReplyWithError(ctx, "ERR duplicate CAPACITY option");
        return false;
      }
      if (++i >= argc) { ValkeyModule_WrongArity(ctx); return false; }
      long long val;
      if (ValkeyModule_StringToLongLong(argv[i], &val) != VALKEYMODULE_OK || val <= 0 ||
          static_cast<uint64_t>(val) > kMaxCapacity) {
        ValkeyModule_ReplyWithError(ctx, "ERR expected a positive capacity value");
        return false;
      }
      opts.capacity = static_cast<uint64_t>(val);
      capacitySet = true;
    } else if (MatchArg(sv, "EXPANSION")) {
      if (expansionSeen) {
        ValkeyModule_ReplyWithError(ctx, "ERR duplicate EXPANSION option");
        return false;
      }
      expansionSeen = true;
      if (++i >= argc) { ValkeyModule_WrongArity(ctx); return false; }
      long long val;
      if (ValkeyModule_StringToLongLong(argv[i], &val) != VALKEYMODULE_OK ||
          val < 0 || static_cast<unsigned long long>(val) > kMaxExpansion) {
        ValkeyModule_ReplyWithError(ctx, "ERR bad expansion");
        return false;
      }
      if (val == 0) {
        ValkeyModule_ReplyWithError(ctx, "ERR expansion should be greater or equal to 1");
        return false;
      }
      opts.expansion = static_cast<unsigned>(val);
      expansionPositive = true;
    } else if (MatchArg(sv, "NOCREATE")) {
      opts.noCreate = true;
    } else if (MatchArg(sv, "NONSCALING")) {
      if (nonscalingSet) {
        ValkeyModule_ReplyWithError(ctx, "ERR duplicate NONSCALING option");
        return false;
      }
      nonscalingSet = true;
      opts.fixedSize = true;
    } else if (MatchArg(sv, "ITEMS")) {
      opts.itemsStart = i + 1;
      break;
    } else {
      ValkeyModule_ReplyWithError(ctx, "ERR unrecognized option");
      return false;
    }
  }

  if (opts.fixedSize && expansionPositive) {
    ValkeyModule_ReplyWithError(ctx, "ERR NONSCALING and EXPANSION are mutually exclusive");
    return false;
  }
  if (opts.noCreate && (capacitySet || errorSet)) {
    ValkeyModule_ReplyWithError(ctx, "ERR NOCREATE cannot be used with CAPACITY or ERROR");
    return false;
  }
  if (opts.itemsStart < 0) {
    ValkeyModule_ReplyWithError(ctx, "ERR ITEMS keyword not found");
    return false;
  }
  return true;
}

static int CmdInsert(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  InsertOptions opts;
  if (!ParseInsertOptions(ctx, argv, argc, opts)) return VALKEYMODULE_OK;
  if (opts.itemsStart >= argc) {
    return ValkeyModule_WrongArity(ctx);
  }

  int count = argc - opts.itemsStart;

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));

  ScalingBloomFilter* filter = nullptr;
  int keyType = ValkeyModule_KeyType(key);

  if (keyType == VALKEYMODULE_KEYTYPE_EMPTY) {
    if (opts.noCreate) {
      return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
    }
    CreationBudget budget(ctx);
    filter = budget.Create([&] {
      return AllocFilter(opts.capacity, opts.errorRate, opts.expansion, opts.fixedSize);
    });
    if (budget.Rejected()) return VALKEYMODULE_OK;
    if (!filter) {
      return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    }
    if (ValkeyModule_ModuleTypeSetValue(key, BloomType, filter) != VALKEYMODULE_OK) {
      filter->~ScalingBloomFilter();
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

  ValkeyModule_ReplyWithArray(ctx, VALKEYMODULE_POSTPONED_ARRAY_LEN);

  bool changed = (keyType == VALKEYMODULE_KEYTYPE_EMPTY);
  long replied = 0;
  for (int i = 0; i < count; i++) {
    size_t len;
    const char* item = ValkeyModule_StringPtrLen(argv[opts.itemsStart + i], &len);
    auto result = filter->Put(AsBytes(item, len));
    if (!result.has_value()) {
      ValkeyModule_ReplyWithError(ctx, FilterFullError(filter));
      replied++;
      break;
    }
    ValkeyModule_ReplyWithLongLong(ctx, *result ? 1 : 0);
    if (*result) changed = true;
    replied++;
  }
  ValkeyModule_ReplySetArrayLength(ctx, replied);

  if (keyType == VALKEYMODULE_KEYTYPE_EMPTY) {
    BloomCreateParams createdParams{opts.capacity, opts.errorRate, opts.expansion, opts.fixedSize};
    ReplicateBloomInsert(ctx, argv[1], createdParams, argv + opts.itemsStart, count);
    NotifyBloomEvent(ctx, "bf.insert", argv[1]);
  } else if (changed) {
    ValkeyModule_ReplicateVerbatim(ctx);
    NotifyBloomEvent(ctx, "bf.insert", argv[1]);
  }
  return VALKEYMODULE_OK;
}

// --- BF.EXISTS ---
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

// --- BF.MEXISTS ---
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
  constexpr int kChunk = 8;
  std::span<const std::byte> spans[kChunk];
  uint8_t exists[kChunk];
  for (int base = 0; base < count; base += kChunk) {
    int n = (count - base < kChunk) ? (count - base) : kChunk;
    for (int j = 0; j < n; j++) {
      size_t len;
      const char* item = ValkeyModule_StringPtrLen(argv[base + j + 2], &len);
      spans[j] = AsBytes(item, len);
    }
    filter->ContainsBatch({spans, static_cast<size_t>(n)}, {exists, static_cast<size_t>(n)});
    for (int j = 0; j < n; j++) {
      ValkeyModule_ReplyWithLongLong(ctx, exists[j]);
    }
  }
  return VALKEYMODULE_OK;
}

// --- BF.INFO ---
// Response labels are mandated by the BF.INFO protocol specification
// (https://redis.io/commands/bf.info) for client compatibility.
static int CmdInfo(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2 || argc > 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }

  auto* filter = GetFilter(key);
  if (!filter) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  if (RejectIfLoading(ctx, filter)) return VALKEYMODULE_OK;

  if (argc == 3) {
    size_t len;
    const char* field = ValkeyModule_StringPtrLen(argv[2], &len);
    auto sv = std::string_view{field, len};

    auto ReplyWithSingleField = [&](auto value) {
      ValkeyModule_ReplyWithArray(ctx, 1);
      return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(value));
    };

    if (MatchArg(sv, "Capacity")) {
      return ReplyWithSingleField(filter->TotalCapacity());
    } else if (MatchArg(sv, "Size")) {
      return ReplyWithSingleField(filter->BytesUsed());
    } else if (MatchArg(sv, "Filters")) {
      return ReplyWithSingleField(filter->NumLayers());
    } else if (MatchArg(sv, "Items")) {
      return ReplyWithSingleField(filter->TotalItems());
    } else if (MatchArg(sv, "Expansion")) {
      if (HasFlag(filter->Flags(), BloomFlags::FixedSize)) {
        ValkeyModule_ReplyWithArray(ctx, 1);
        return ValkeyModule_ReplyWithNull(ctx);
      }
      return ReplyWithSingleField(filter->ExpansionFactor());
    }
    return ValkeyModule_ReplyWithError(ctx, "ERR unknown subcommand for BF.INFO");
  }

  if (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_RESP3) {
    ValkeyModule_ReplyWithMap(ctx, 5);
  } else {
    ValkeyModule_ReplyWithArray(ctx, 10);
  }
  ValkeyModule_ReplyWithSimpleString(ctx, "Capacity");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(filter->TotalCapacity()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Size");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(filter->BytesUsed()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Number of filters");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(filter->NumLayers()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Number of items inserted");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(filter->TotalItems()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Expansion rate");
  if (HasFlag(filter->Flags(), BloomFlags::FixedSize)) {
    ValkeyModule_ReplyWithNull(ctx);
  } else {
    ValkeyModule_ReplyWithLongLong(ctx, filter->ExpansionFactor());
  }
  return VALKEYMODULE_OK;
}

// --- BF.CARD ---
static int CmdCard(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  auto* filter = GetFilter(key);
  if (!filter) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  if (RejectIfLoading(ctx, filter)) return VALKEYMODULE_OK;

  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(filter->TotalItems()));
}

// --- BF.SCANDUMP ---
// Cursor protocol: SCANDUMP returns (iter, data) pairs. The returned iter is
// what the client passes to LOADCHUNK alongside data. iter=0 means end of
// iteration with empty data. cursor=0 starts the dump.
//   SCANDUMP key 0   → [1, header]
//   SCANDUMP key 1   → [2, layer0_bits]
//   SCANDUMP key 2   → [3, layer1_bits]
//   ...
//   SCANDUMP key N+1 → [0, ""]   (end)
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
    size_t hdrBytes = ComputeHeaderSize(*filter);
    auto* hdrBuf = static_cast<char*>(RMAlloc(hdrBytes));
    if (!hdrBuf) {
      return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure during SCANDUMP");
    }
    ValkeyModule_ReplyWithArray(ctx, 2);
    SerializeHeader(*filter, hdrBuf);
    ValkeyModule_ReplyWithLongLong(ctx, 1);
    ValkeyModule_ReplyWithStringBuffer(ctx, hdrBuf, hdrBytes);
    RMFree(hdrBuf);
  } else if (cursor >= 1 && static_cast<size_t>(cursor - 1) < filter->NumLayers()) {
    ValkeyModule_ReplyWithArray(ctx, 2);
    size_t idx = static_cast<size_t>(cursor - 1);
    const auto& layer = filter->Layers()[idx];
    ValkeyModule_ReplyWithLongLong(ctx, cursor + 1);
    ValkeyModule_ReplyWithStringBuffer(ctx,
      reinterpret_cast<const char*>(layer.bloom.GetBitArray()),
      layer.bloom.GetDataSize());
  } else {
    ValkeyModule_ReplyWithArray(ctx, 2);
    ValkeyModule_ReplyWithLongLong(ctx, 0);
    ValkeyModule_ReplyWithStringBuffer(ctx, "", 0);
  }
  return VALKEYMODULE_OK;
}

// --- BF.LOADCHUNK ---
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
      return DeserializeHeader(data, dataLen);
    });
    if (budget.Rejected()) return VALKEYMODULE_OK;
    if (!filter) {
      return ValkeyModule_ReplyWithError(ctx, "ERR corrupted header payload");
    }
    filter->SetLoading();
    if (ValkeyModule_ModuleTypeSetValue(key, BloomType, filter) != VALKEYMODULE_OK) {
      filter->~ScalingBloomFilter();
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
    if (dataLen != static_cast<size_t>(layer.bloom.GetDataSize())) {
      ValkeyModule_DeleteKey(key);
      ValkeyModule_Replicate(ctx, "DEL", "s", argv[1]);
      return ValkeyModule_ReplyWithError(ctx, "ERR data length mismatch for layer");
    }
    std::memcpy(layer.bloom.GetBitArray(), data, dataLen);
    filter->IncrementChunksLoaded();
    if (filter->ChunksLoaded() == filter->NumLayers()) {
      filter->ClearLoading();
    }
  }

  ValkeyModule_ReplicateVerbatim(ctx);
  NotifyBloomEvent(ctx, "bf.loadchunk", argv[1]);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- Command Registration ---
int RegisterBloomCommands(ValkeyModuleCtx* ctx) {
  struct CmdEntry {
    const char* name;
    ValkeyModuleCmdFunc handler;
    const char* flags;
  };

  CmdEntry commands[] = {
    {"BF.RESERVE",   CmdReserve,   "write deny-oom"},
    {"BF.ADD",       CmdAdd,       "write deny-oom"},
    {"BF.MADD",      CmdMadd,      "write deny-oom"},
    {"BF.INSERT",    CmdInsert,    "write deny-oom"},
    {"BF.EXISTS",    CmdExists,    "readonly"},
    {"BF.MEXISTS",   CmdMexists,   "readonly"},
    {"BF.INFO",      CmdInfo,      "readonly"},
    {"BF.CARD",      CmdCard,      "readonly"},
    {"BF.SCANDUMP",  CmdScandump,  "readonly fast"},
    {"BF.LOADCHUNK", CmdLoadchunk, "write deny-oom"},
  };

  for (auto& cmd : commands) {
    if (ValkeyModule_CreateCommand(ctx, cmd.name, cmd.handler, cmd.flags, 1, 1, 1) == VALKEYMODULE_ERR) {
      return VALKEYMODULE_ERR;
    }
  }
  return VALKEYMODULE_OK;
}
