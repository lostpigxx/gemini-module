#include "tdigest_commands.h"
#include "tdigest_rdb.h"
#include "tdigest_sketch.h"
#include "gemini_alloc.h"
#include "sketch_merge.h"
#include "bloom_mem_guard.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <strings.h>
#include <string_view>

using gemini_bloom::SmallBuf;

// --- Helpers ---

static TdigestSketch* GetSketch(ValkeyModuleKey* key) {
  if (ValkeyModule_ModuleTypeGetType(key) != TdigestType) return nullptr;
  return static_cast<TdigestSketch*>(ValkeyModule_ModuleTypeGetValue(key));
}

static bool MatchArg(std::string_view arg, std::string_view target) {
  if (arg.size() != target.size()) return false;
  return strncasecmp(arg.data(), target.data(), arg.size()) == 0;
}

static TdigestSketch* SetKeyValue(ValkeyModuleCtx* ctx, ValkeyModuleKey* key,
                                   std::optional<TdigestSketch>&& maybeSketch) {
  if (!maybeSketch) {
    ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    return nullptr;
  }
  auto* sketch = static_cast<TdigestSketch*>(RMAlloc(sizeof(TdigestSketch)));
  if (!sketch) {
    ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    return nullptr;
  }
  new (sketch) TdigestSketch(std::move(*maybeSketch));
  if (ValkeyModule_ModuleTypeSetValue(key, TdigestType, sketch) != VALKEYMODULE_OK) {
    sketch->~TdigestSketch();
    RMFree(sketch);
    ValkeyModule_ReplyWithError(ctx, "ERR failed to set key value");
    return nullptr;
  }
  return sketch;
}

// --- TDIGEST.CREATE ---
static int CmdCreate(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2 && argc != 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  double compression = kTdigestDefaultCompression;
  if (argc == 4) {
    size_t len;
    const char* opt = ValkeyModule_StringPtrLen(argv[2], &len);
    if (!MatchArg({opt, len}, "COMPRESSION")) {
      return ValkeyModule_ReplyWithError(ctx, "ERR unrecognized option");
    }
    if (ValkeyModule_StringToDouble(argv[3], &compression) != VALKEYMODULE_OK) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid compression");
    }
  }

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key already exists");
  }

  auto maybeSketch = TdigestSketch::Create(compression);
  if (!maybeSketch) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid compression");
  }
  if (!SetKeyValue(ctx, key, std::move(maybeSketch))) return VALKEYMODULE_OK;

  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- TDIGEST.ADD ---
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

  size_t numValues = static_cast<size_t>(argc - 2);
  SmallBuf<double> values;
  if (!values.Init(numValues)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
  }
  for (size_t i = 0; i < numValues; i++) {
    if (ValkeyModule_StringToDouble(argv[2 + i], &values[i]) != VALKEYMODULE_OK ||
        !std::isfinite(values[i])) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid value");
    }
  }

  if (!sketch->AddBatch({values.data(), numValues})) {
    return ValkeyModule_ReplyWithError(ctx, "ERR cannot append or compress digest");
  }

  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// A read must not advance the sweep direction or change persisted centroids.
// Build at most one merged view for all arguments in this command.
static bool PrepareReadView(ValkeyModuleCtx* ctx, TdigestSketch*& sketch, std::optional<TdigestSketch>& scratch) {
  if (!sketch->NumBuffered()) return true;
  scratch = sketch->Clone();
  if (!scratch || !scratch->Compress()) {
    ValkeyModule_ReplyWithError(ctx, "ERR cannot prepare merged digest");
    return false;
  }
  sketch = &*scratch;
  return true;
}

// AutoMemory keeps the borrowed sketch alive until the command returns.
// Check arity first, then the key, then the query arguments.
template <class Reply>
static int WithReadSketch(ValkeyModuleCtx* ctx, ValkeyModuleString* name, Reply reply) {
  ValkeyModule_AutoMemory(ctx);
  auto* key = ValkeyModule_OpenKey(ctx, name, VALKEYMODULE_READ);
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  return reply(sketch);
}

static const char* ParseQuantile(ValkeyModuleString* arg, double& value) {
  if (ValkeyModule_StringToDouble(arg, &value) != VALKEYMODULE_OK) return "ERR invalid quantile";
  if (!(value >= 0 && value <= 1)) return "ERR T-Digest: quantile should be in [0,1]";
  return nullptr;
}

static const char* ParseQueryValue(ValkeyModuleString* arg, double& value) {
  // CDF and both rank queries accept infinities as values outside the range.
  if (ValkeyModule_StringToDouble(arg, &value) != VALKEYMODULE_OK) return "ERR invalid value";
  return nullptr;
}

static const char* ParseRank(ValkeyModuleString* arg, long long& rank) {
  if (ValkeyModule_StringToLongLong(arg, &rank) != VALKEYMODULE_OK) return "ERR invalid rank";
  if (rank < 0) return "ERR T-Digest: rank needs to be non negative";
  return nullptr;
}

static void ReplyQueryValue(ValkeyModuleCtx* ctx, double value) {
  ValkeyModule_ReplyWithDouble(ctx, value);
}

static void ReplyQueryValue(ValkeyModuleCtx* ctx, int64_t rank) {
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(rank));
}

template <class Input, const char* (*Parse)(ValkeyModuleString*, Input&), auto Query>
static int CmdQuery(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  return WithReadSketch(ctx, argv[1], [=](TdigestSketch* sketch) {
    const size_t count = static_cast<size_t>(argc - 2);
    SmallBuf<Input> values;
    if (!values.Init(count)) return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    for (size_t i = 0; i < count; ++i) {
      if (const char* error = Parse(argv[2 + i], values[i])) return ValkeyModule_ReplyWithError(ctx, error);
    }

    // Prepare one view only after validating the whole batch. No error may
    // leave a partially emitted array or compress the stored sketch.
    std::optional<TdigestSketch> scratch;
    if (!PrepareReadView(ctx, sketch, scratch)) return VALKEYMODULE_OK;
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(count));
    for (size_t i = 0; i < count; ++i) {
      ReplyQueryValue(ctx, (sketch->*Query)(static_cast<double>(values[i])));
    }
    return VALKEYMODULE_OK;
  });
}

// --- TDIGEST.TRIMMED_MEAN ---
static int CmdTrimmedMean(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 4) return ValkeyModule_WrongArity(ctx);
  return WithReadSketch(ctx, argv[1], [=](TdigestSketch* sketch) {
    double lowQ, highQ;
    if (ValkeyModule_StringToDouble(argv[2], &lowQ) != VALKEYMODULE_OK) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid low cut quantile");
    }
    if (ValkeyModule_StringToDouble(argv[3], &highQ) != VALKEYMODULE_OK) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid high cut quantile");
    }
    if (!(lowQ >= 0 && lowQ < highQ && highQ <= 1)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR T-Digest: expected 0 <= low < high <= 1");
    }

    std::optional<TdigestSketch> scratch;
    if (!PrepareReadView(ctx, sketch, scratch)) return VALKEYMODULE_OK;
    return ValkeyModule_ReplyWithDouble(ctx, sketch->TrimmedMean(lowQ, highQ));
  });
}

// MIN and MAX read tracked endpoints directly, even with pending observations.
template <auto Bound>
static int CmdBound(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  return WithReadSketch(ctx, argv[1], [ctx](const TdigestSketch* sketch) {
    return ValkeyModule_ReplyWithDouble(ctx, (sketch->*Bound)());
  });
}

// --- TDIGEST.RESET ---
static int CmdReset(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  sketch->Reset();

  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- TDIGEST.MERGE ---
struct MergeOptions {
  bool replace = false;
  std::optional<double> compression;
};

static bool ParseMergeOptions(ValkeyModuleCtx* ctx, std::span<ValkeyModuleString*> options, MergeOptions& out) {
  while (!options.empty()) {
    size_t len;
    const char* opt = ValkeyModule_StringPtrLen(options.front(), &len);
    options = options.subspan(1);
    if (MatchArg({opt, len}, "OVERRIDE")) {
      out.replace = true;
    } else if (MatchArg({opt, len}, "COMPRESSION")) {
      if (options.empty()) {
        ValkeyModule_WrongArity(ctx);
        return false;
      }
      double compression;
      if (ValkeyModule_StringToDouble(options.front(), &compression) != VALKEYMODULE_OK) {
        ValkeyModule_ReplyWithError(ctx, "ERR invalid compression");
        return false;
      }
      out.compression = compression;
      options = options.subspan(1);
    } else {
      ValkeyModule_ReplyWithError(ctx, "ERR unrecognized option");
      return false;
    }
  }
  return true;
}

using DigestSources = std::span<const TdigestSketch* const>;

// New and OVERRIDE both build a fresh sketch. Keep an aliased source live
// until the budgeted merge succeeds. Each failure sends its own reply.
static bool ReplaceDigest(ValkeyModuleCtx* ctx, ValkeyModuleKey* key, TdigestSketch* dest, DigestSources sources,
                          const MergeOptions& options) {
  double compression = 0;
  if (options.compression) {
    compression = *options.compression;
  } else {
    for (const auto* src : sources) compression = std::max(compression, src->Compression());
  }
  if (!std::isfinite(compression) || compression < kTdigestMinCompression || compression > kTdigestMaxCompression) {
    ValkeyModule_ReplyWithError(ctx, "ERR invalid compression");
    return false;
  }
  CreationBudget budget(ctx);
  auto fresh = budget.Create([&]() -> std::optional<TdigestSketch> {
    auto sketch = TdigestSketch::Create(compression);
    if (!sketch || !sketch->Merge(sources)) return std::nullopt;
    return sketch;
  });
  if (budget.Rejected()) return false;
  if (!dest) return SetKeyValue(ctx, key, std::move(fresh)) != nullptr;
  if (!fresh) {
    ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    return false;
  }
  *dest = std::move(*fresh);
  return true;
}

static bool MergeIntoDigest(ValkeyModuleCtx* ctx, TdigestSketch& dest, DigestSources sources,
                            const MergeOptions& options) {
  const double saved = dest.Compression();
  if (options.compression && !dest.SetCompression(*options.compression)) {
    ValkeyModule_ReplyWithError(ctx, "ERR invalid compression");
    return false;
  }
  CreationBudget budget(ctx);
  const bool merged = budget.Create([&] { return dest.Merge(sources); });
  if (merged && !budget.Rejected()) return true;
  (void)dest.SetCompression(saved);
  if (!budget.Rejected()) ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
  return false;
}

static int CmdMerge(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  auto args = gemini_bloom::ParseMergeArguments(ctx, argv, argc);
  if (!args) return VALKEYMODULE_OK;
  MergeOptions options;
  if (!ParseMergeOptions(ctx, args->options, options)) return VALKEYMODULE_OK;
  SmallBuf<const TdigestSketch*> sources;
  if (!gemini_bloom::ReadMergeSources(ctx, *args, GetSketch, sources)) return VALKEYMODULE_OK;

  auto* key = ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE);
  TdigestSketch* dest = nullptr;
  if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY) {
    dest = GetSketch(key);
    if (!dest) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  const bool ok = !dest || options.replace ? ReplaceDigest(ctx, key, dest, sources.Values(), options)
                                           : MergeIntoDigest(ctx, *dest, sources.Values(), options);
  if (!ok) return VALKEYMODULE_OK;
  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- TDIGEST.INFO ---
static int CmdInfo(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  if (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_RESP3) {
    ValkeyModule_ReplyWithMap(ctx, 9);
  } else {
    ValkeyModule_ReplyWithArray(ctx, 18);
  }
  ValkeyModule_ReplyWithSimpleString(ctx, "Compression");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sketch->Compression()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Capacity");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sketch->CentroidCapacity()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Merged nodes");
  ValkeyModule_ReplyWithLongLong(ctx, sketch->NumCentroids());
  ValkeyModule_ReplyWithSimpleString(ctx, "Unmerged nodes");
  ValkeyModule_ReplyWithLongLong(ctx, sketch->NumBuffered());
  ValkeyModule_ReplyWithSimpleString(ctx, "Merged weight");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sketch->MergedWeight()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Unmerged weight");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sketch->UnmergedWeight()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Observations");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sketch->TotalWeight()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Total compressions");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sketch->NumCompressions()));
  ValkeyModule_ReplyWithSimpleString(ctx, "Memory usage");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(TdigestMemUsage(sketch)));
  return VALKEYMODULE_OK;
}

// --- TDIGEST.LOADCHUNK (private, AOF-only) ---
static int CmdLoadchunk(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  size_t dataLen;
  const char* data = ValkeyModule_StringPtrLen(argv[2], &dataLen);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }

  CreationBudget budget(ctx);
  auto* sketch = budget.Create([&] { return TdigestDeserializeChunk(data, dataLen); });
  if (budget.Rejected()) return VALKEYMODULE_OK;
  if (!sketch) {
    return ValkeyModule_ReplyWithError(ctx, "ERR corrupted payload");
  }
  if (ValkeyModule_ModuleTypeSetValue(key, TdigestType, sketch) != VALKEYMODULE_OK) {
    sketch->~TdigestSketch();
    RMFree(sketch);
    return ValkeyModule_ReplyWithError(ctx, "ERR failed to set key value");
  }

  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- Command Registration ---
int RegisterTdigestCommands(ValkeyModuleCtx* ctx) {
  struct CmdEntry {
    const char* name;
    ValkeyModuleCmdFunc handler;
    const char* flags;
  };

  CmdEntry commands[] = {
      {"TDIGEST.CREATE", CmdCreate, "write deny-oom"},
      {"TDIGEST.ADD", CmdAdd, "write deny-oom"},
      {"TDIGEST.QUANTILE", CmdQuery<double, ParseQuantile, &TdigestSketch::Quantile>, "readonly"},
      {"TDIGEST.CDF", CmdQuery<double, ParseQueryValue, &TdigestSketch::Cdf>, "readonly"},
      {"TDIGEST.RANK", CmdQuery<double, ParseQueryValue, &TdigestSketch::Rank>, "readonly"},
      {"TDIGEST.REVRANK", CmdQuery<double, ParseQueryValue, &TdigestSketch::RevRank>, "readonly"},
      {"TDIGEST.BYRANK", CmdQuery<long long, ParseRank, &TdigestSketch::ByRank>, "readonly"},
      {"TDIGEST.BYREVRANK", CmdQuery<long long, ParseRank, &TdigestSketch::ByRevRank>, "readonly"},
      {"TDIGEST.TRIMMED_MEAN", CmdTrimmedMean, "readonly"},
      {"TDIGEST.MIN", CmdBound<&TdigestSketch::Min>, "readonly"},
      {"TDIGEST.MAX", CmdBound<&TdigestSketch::Max>, "readonly"},
      {"TDIGEST.RESET", CmdReset, "write deny-oom"},
      {"TDIGEST.MERGE", CmdMerge, "write deny-oom getkeys-api"},
      {"TDIGEST.INFO", CmdInfo, "readonly"},
      {"TDIGEST.LOADCHUNK", CmdLoadchunk, "write deny-oom"},
  };

  for (auto& cmd : commands) {
    int fk = (std::strcmp(cmd.name, "TDIGEST.MERGE") == 0) ? 0 : 1;
    if (ValkeyModule_CreateCommand(ctx, cmd.name, cmd.handler, cmd.flags, fk, fk, fk) == VALKEYMODULE_ERR) {
      return VALKEYMODULE_ERR;
    }
  }

  // Redis 7 dynamic KeySpecs for TDIGEST.MERGE:
  //   TDIGEST.MERGE dest numKeys src1 [src2 ...] [COMPRESSION c] [OVERRIDE]
  ValkeyModuleCommand* mergeCmd = ValkeyModule_GetCommand(ctx, "TDIGEST.MERGE");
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
