#include "bloom_commands.h"
#include "filter_creation.h"
#include "bloom_rdb.h"
#include "bloom_config.h"
#include "sb_chain.h"
#include "gemini_alloc.h"
#include "membership_commands.h"
#include "filter_transfer.h"

#include <algorithm>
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

using gemini_bloom::MembershipReply;
using gemini_bloom::RejectIfLoading;

// --- BF.RESERVE ---
static BloomCreateParams BloomDefaults() {
  return {g_bloomConfig.defaultCapacity, g_bloomConfig.defaultErrorRate, g_bloomConfig.defaultExpansion, false};
}

using gemini_bloom::FilterWrite;

static auto OpenBloom(ValkeyModuleCtx* ctx, ValkeyModuleString* name, FilterWrite mode,
                      const BloomCreateParams& params) {
  return gemini_bloom::OpenFilter(ctx, name, mode, BloomType, GetFilter, [&] {
    return AllocFilter(params.capacity, params.errorRate, params.expansion, params.fixed);
  });
}

static const char* ParseRate(ValkeyModuleString* arg, double& rate) {
  if (ValkeyModule_StringToDouble(arg, &rate) != VALKEYMODULE_OK || !std::isfinite(rate) || rate <= 0 || rate >= 1) {
    return "ERR false positive rate must be in (0, 1)";
  }
  return nullptr;
}

struct BloomOptions {
  BloomCreateParams params = BloomDefaults();
  bool noCreate = false;
  int itemsStart = -1;
  bool expansionSet = false;
  bool capacitySet = false;
  bool errorSet = false;

  const char* Capacity(ValkeyModuleString* arg) {
    if (!gemini_bloom::ParseCapacity(arg, kMaxCapacity, params.capacity))
      return "ERR expected a positive capacity value";
    return nullptr;
  }

  const char* Expansion(ValkeyModuleString* arg) {
    long long value;
    if (ValkeyModule_StringToLongLong(arg, &value) != VALKEYMODULE_OK || value < 0 ||
        static_cast<uint64_t>(value) > kMaxExpansion)
      return "ERR bad expansion";
    if (!value) return "ERR expansion should be greater or equal to 1";
    params.expansion = static_cast<unsigned>(value);
    return nullptr;
  }

  const char* InsertValue(std::string_view arg, ValkeyModuleString** argv, int& i, int argc) {
    const bool rate = MatchArg(arg, "ERROR");
    if (!rate && !MatchArg(arg, "CAPACITY")) return "ERR unrecognized option";
    auto& seen = rate ? errorSet : capacitySet;
    if (seen) return rate ? "ERR duplicate ERROR option" : "ERR duplicate CAPACITY option";
    seen = true;
    if (++i >= argc) {
      missingValue = true;
      return nullptr;
    }
    return rate ? ParseRate(argv[i], params.errorRate) : Capacity(argv[i]);
  }

  bool missingValue = false;

  // Duplicate checks precede missing-value errors. INSERT consumes ITEMS
  // and leaves every remaining argument untouched, even if it is a keyword.
  const char* Parse(ValkeyModuleString** argv, int argc, bool insert) {
    for (int i = insert ? 2 : 4; i < argc; ++i) {
      size_t len;
      const char* data = ValkeyModule_StringPtrLen(argv[i], &len);
      const std::string_view arg{data, len};
      if (insert && MatchArg(arg, "ITEMS")) {
        itemsStart = i + 1;
        break;
      }
      if (MatchArg(arg, "NONSCALING")) {
        if (params.fixed) return "ERR duplicate NONSCALING option";
        params.fixed = true;
      } else if (MatchArg(arg, "EXPANSION")) {
        if (expansionSet) return "ERR duplicate EXPANSION option";
        expansionSet = true;
        if (++i >= argc) {
          if (!insert) return "ERR EXPANSION expects a numeric argument";
          missingValue = true;
          return nullptr;
        }
        if (auto* error = Expansion(argv[i])) return error;
      } else if (insert && MatchArg(arg, "NOCREATE")) {
        noCreate = true;
      } else if (insert) {
        auto* error = InsertValue(arg, argv, i, argc);
        if (error || missingValue) return error;
      } else {
        return "ERR unrecognized option";
      }
    }
    return Validate(insert);
  }

  const char* Validate(bool insert) const {
    if (params.fixed && expansionSet) {
      return insert ? "ERR NONSCALING and EXPANSION are mutually exclusive" : "ERR Nonscaling filters cannot expand";
    }
    if (noCreate && (capacitySet || errorSet)) return "ERR NOCREATE cannot be used with CAPACITY or ERROR";
    if (insert && itemsStart < 0) return "ERR ITEMS keyword not found";
    return nullptr;
  }
};

static int CmdReserve(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);
  BloomOptions opts;
  if (auto* error = ParseRate(argv[2], opts.params.errorRate)) return ValkeyModule_ReplyWithError(ctx, error);
  if (auto* error = opts.Capacity(argv[3])) return ValkeyModule_ReplyWithError(ctx, error);
  if (auto* error = opts.Parse(argv, argc, false)) return ValkeyModule_ReplyWithError(ctx, error);
  if (!OpenBloom(ctx, argv[1], FilterWrite::kReserve, opts.params).filter) return VALKEYMODULE_OK;
  if (opts.params.fixed) {
    ValkeyModule_Replicate(ctx, "BF.RESERVE", "sssc", argv[1], argv[2], argv[3], "NONSCALING");
  } else {
    ValkeyModule_Replicate(ctx, "BF.RESERVE", "ssscl", argv[1], argv[2], argv[3], "EXPANSION",
                           static_cast<long long>(opts.params.expansion));
  }
  NotifyBloomEvent(ctx, "bf.reserve", argv[1]);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- BF.ADD ---
static int CmdAdd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto createdParams = BloomDefaults();
  auto [key, filter, created] = OpenBloom(ctx, argv[1], FilterWrite::kCreateIfMissing, createdParams);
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

  auto createdParams = BloomDefaults();
  auto [key, filter, created] = OpenBloom(ctx, argv[1], FilterWrite::kCreateIfMissing, createdParams);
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
static int CmdInsert(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  BloomOptions opts;
  if (auto* error = opts.Parse(argv, argc, true)) return ValkeyModule_ReplyWithError(ctx, error);
  if (opts.missingValue || opts.itemsStart >= argc) {
    return ValkeyModule_WrongArity(ctx);
  }

  int count = argc - opts.itemsStart;

  const auto mode = opts.noCreate ? FilterWrite::kExistingOnly : FilterWrite::kCreateIfMissing;
  auto [key, filter, created] = OpenBloom(ctx, argv[1], mode, opts.params);
  if (!filter) return VALKEYMODULE_OK;

  ValkeyModule_ReplyWithArray(ctx, VALKEYMODULE_POSTPONED_ARRAY_LEN);

  bool changed = created;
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

  if (created) {
    ReplicateBloomInsert(ctx, argv[1], opts.params, argv + opts.itemsStart, count);
    NotifyBloomEvent(ctx, "bf.insert", argv[1]);
  } else if (changed) {
    ValkeyModule_ReplicateVerbatim(ctx);
    NotifyBloomEvent(ctx, "bf.insert", argv[1]);
  }
  return VALKEYMODULE_OK;
}

// Preserve Bloom's eight-item prefetch path, including the final short batch.
static void ReplyBatch(ValkeyModuleCtx* ctx, const ScalingBloomFilter& filter, ValkeyModuleString** items, int count) {
  constexpr int kChunk = 8;
  std::span<const std::byte> spans[kChunk];
  uint8_t exists[kChunk];
  for (int base = 0; base < count; base += kChunk) {
    const int n = std::min(count - base, kChunk);
    for (int j = 0; j < n; ++j) spans[j] = gemini_bloom::ItemBytes(items[base + j]);
    filter.ContainsBatch({spans, static_cast<size_t>(n)}, {exists, static_cast<size_t>(n)});
    for (int j = 0; j < n; ++j) ValkeyModule_ReplyWithLongLong(ctx, exists[j]);
  }
}

static int CmdExists(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return gemini_bloom::ReplyMembership(ctx, argv, argc, MembershipReply::kSingle, GetFilter, ReplyBatch);
}

static int CmdMexists(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return gemini_bloom::ReplyMembership(ctx, argv, argc, MembershipReply::kArray, GetFilter, ReplyBatch);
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
namespace {

struct BloomTransfer {
  static constexpr auto Lookup = GetFilter;
  static constexpr auto HeaderSize = ComputeHeaderSize;
  static constexpr auto Encode = SerializeHeader;
  static constexpr auto Decode = DeserializeHeader;
  static ValkeyModuleType* Type() { return BloomType; }

  static auto Bytes(auto& layer) {
    return std::span(layer.bloom.GetBitArray(), static_cast<size_t>(layer.bloom.GetDataSize()));
  }

  static void AfterCopy(FilterLayer&) {}
  static const char* Validate(const ScalingBloomFilter&) { return nullptr; }
  static void Notify(ValkeyModuleCtx* ctx, ValkeyModuleString* name) { NotifyBloomEvent(ctx, "bf.loadchunk", name); }
};

}  // namespace

// --- Command Registration ---
int RegisterBloomCommands(ValkeyModuleCtx* ctx) {
  struct CmdEntry {
    const char* name;
    ValkeyModuleCmdFunc handler;
    const char* flags;
  };

  CmdEntry commands[] = {
      {"BF.RESERVE", CmdReserve, "write deny-oom"},
      {"BF.ADD", CmdAdd, "write deny-oom"},
      {"BF.MADD", CmdMadd, "write deny-oom"},
      {"BF.INSERT", CmdInsert, "write deny-oom"},
      {"BF.EXISTS", CmdExists, "readonly"},
      {"BF.MEXISTS", CmdMexists, "readonly"},
      {"BF.INFO", CmdInfo, "readonly"},
      {"BF.CARD", CmdCard, "readonly"},
      {"BF.SCANDUMP", gemini_bloom::ScanFilter<BloomTransfer>, "readonly fast"},
      {"BF.LOADCHUNK", gemini_bloom::LoadFilter<BloomTransfer>, "write deny-oom"},
  };

  for (auto& cmd : commands) {
    if (ValkeyModule_CreateCommand(ctx, cmd.name, cmd.handler, cmd.flags, 1, 1, 1) == VALKEYMODULE_ERR) {
      return VALKEYMODULE_ERR;
    }
  }
  return VALKEYMODULE_OK;
}
