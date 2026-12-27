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

// --- TDIGEST.QUANTILE ---
static int CmdQuantile(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  size_t count = static_cast<size_t>(argc - 2);
  SmallBuf<double> qs;
  if (!qs.Init(count)) return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
  for (size_t i = 0; i < count; i++) {
    if (ValkeyModule_StringToDouble(argv[2 + i], &qs[i]) != VALKEYMODULE_OK) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid quantile");
    }
    if (!(qs[i] >= 0 && qs[i] <= 1)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR T-Digest: quantile should be in [0,1]");
    }
  }

  std::optional<TdigestSketch> scratch;
  if (!PrepareReadView(ctx, sketch, scratch)) return VALKEYMODULE_OK;
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(count));
  for (size_t i = 0; i < count; i++) {
    ValkeyModule_ReplyWithDouble(ctx, sketch->Quantile(qs[i]));
  }
  return VALKEYMODULE_OK;
}

// --- TDIGEST.CDF ---
static int CmdCdf(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  size_t count = static_cast<size_t>(argc - 2);
  SmallBuf<double> values;
  if (!values.Init(count)) return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
  for (size_t i = 0; i < count; i++) {
    if (ValkeyModule_StringToDouble(argv[2 + i], &values[i]) != VALKEYMODULE_OK) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid value");
    }
  }

  std::optional<TdigestSketch> scratch;
  if (!PrepareReadView(ctx, sketch, scratch)) return VALKEYMODULE_OK;
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(count));
  for (size_t i = 0; i < count; i++) {
    ValkeyModule_ReplyWithDouble(ctx, sketch->Cdf(values[i]));
  }
  return VALKEYMODULE_OK;
}

// --- TDIGEST.RANK ---
static int CmdRank(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  size_t count = static_cast<size_t>(argc - 2);
  SmallBuf<double> values;
  if (!values.Init(count)) return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
  for (size_t i = 0; i < count; i++) {
    if (ValkeyModule_StringToDouble(argv[2 + i], &values[i]) != VALKEYMODULE_OK) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid value");
    }
  }

  std::optional<TdigestSketch> scratch;
  if (!PrepareReadView(ctx, sketch, scratch)) return VALKEYMODULE_OK;
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(count));
  for (size_t i = 0; i < count; i++) {
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sketch->Rank(values[i])));
  }
  return VALKEYMODULE_OK;
}

// --- TDIGEST.REVRANK ---
static int CmdRevrank(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  size_t count = static_cast<size_t>(argc - 2);
  SmallBuf<double> values;
  if (!values.Init(count)) return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
  for (size_t i = 0; i < count; i++) {
    if (ValkeyModule_StringToDouble(argv[2 + i], &values[i]) != VALKEYMODULE_OK) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid value");
    }
  }

  std::optional<TdigestSketch> scratch;
  if (!PrepareReadView(ctx, sketch, scratch)) return VALKEYMODULE_OK;
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(count));
  for (size_t i = 0; i < count; i++) {
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sketch->RevRank(values[i])));
  }
  return VALKEYMODULE_OK;
}

// --- TDIGEST.BYRANK ---
static int CmdByrank(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  size_t count = static_cast<size_t>(argc - 2);
  SmallBuf<long long> ranks;
  if (!ranks.Init(count)) return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
  for (size_t i = 0; i < count; i++) {
    if (ValkeyModule_StringToLongLong(argv[2 + i], &ranks[i]) != VALKEYMODULE_OK) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid rank");
    }
    if (ranks[i] < 0) {
      return ValkeyModule_ReplyWithError(ctx, "ERR T-Digest: rank needs to be non negative");
    }
  }

  std::optional<TdigestSketch> scratch;
  if (!PrepareReadView(ctx, sketch, scratch)) return VALKEYMODULE_OK;
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(count));
  for (size_t i = 0; i < count; i++) {
    ValkeyModule_ReplyWithDouble(ctx, sketch->ByRank(static_cast<double>(ranks[i])));
  }
  return VALKEYMODULE_OK;
}

// --- TDIGEST.BYREVRANK ---
static int CmdByrevrank(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  size_t count = static_cast<size_t>(argc - 2);
  SmallBuf<long long> ranks;
  if (!ranks.Init(count)) return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
  for (size_t i = 0; i < count; i++) {
    if (ValkeyModule_StringToLongLong(argv[2 + i], &ranks[i]) != VALKEYMODULE_OK) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid rank");
    }
    if (ranks[i] < 0) {
      return ValkeyModule_ReplyWithError(ctx, "ERR T-Digest: rank needs to be non negative");
    }
  }

  std::optional<TdigestSketch> scratch;
  if (!PrepareReadView(ctx, sketch, scratch)) return VALKEYMODULE_OK;
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(count));
  for (size_t i = 0; i < count; i++) {
    ValkeyModule_ReplyWithDouble(ctx, sketch->ByRevRank(static_cast<double>(ranks[i])));
  }
  return VALKEYMODULE_OK;
}

// --- TDIGEST.TRIMMED_MEAN ---
static int CmdTrimmedMean(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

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
}

// --- TDIGEST.MIN / TDIGEST.MAX ---
static int CmdMin(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  return ValkeyModule_ReplyWithDouble(ctx, sketch->Min());
}

static int CmdMax(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ));

  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY) {
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }
  auto* sketch = GetSketch(key);
  if (!sketch) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  return ValkeyModule_ReplyWithDouble(ctx, sketch->Max());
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
    {"TDIGEST.CREATE",       CmdCreate,       "write deny-oom"},
    {"TDIGEST.ADD",          CmdAdd,          "write deny-oom"},
    {"TDIGEST.QUANTILE",     CmdQuantile,     "readonly"},
    {"TDIGEST.CDF",          CmdCdf,          "readonly"},
    {"TDIGEST.RANK",         CmdRank,         "readonly"},
    {"TDIGEST.REVRANK",      CmdRevrank,      "readonly"},
    {"TDIGEST.BYRANK",       CmdByrank,       "readonly"},
    {"TDIGEST.BYREVRANK",    CmdByrevrank,    "readonly"},
    {"TDIGEST.TRIMMED_MEAN", CmdTrimmedMean,  "readonly"},
    {"TDIGEST.MIN",          CmdMin,          "readonly"},
    {"TDIGEST.MAX",          CmdMax,          "readonly"},
    {"TDIGEST.RESET",        CmdReset,        "write deny-oom"},
    {"TDIGEST.MERGE",        CmdMerge,        "write deny-oom getkeys-api"},
    {"TDIGEST.INFO",         CmdInfo,         "readonly"},
    {"TDIGEST.LOADCHUNK",    CmdLoadchunk,    "write deny-oom"},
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
