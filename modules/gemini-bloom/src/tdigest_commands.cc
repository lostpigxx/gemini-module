#include "tdigest_commands.h"
#include "tdigest_rdb.h"
#include "tdigest_sketch.h"
#include "gemini_alloc.h"
#include "bloom_mem_guard.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <strings.h>
#include <string_view>

namespace {
template <typename T, size_t InlineCap = 32>
class SmallBuf {
public:
  SmallBuf() = default;
  ~SmallBuf() {
    if (heap_) RMFree(heap_);
  }
  SmallBuf(const SmallBuf&) = delete;
  SmallBuf& operator=(const SmallBuf&) = delete;

  bool Init(size_t n) {
    size_ = n;
    if (n <= InlineCap) {
      ptr_ = stack_;
      return true;
    }
    if (n > SIZE_MAX / sizeof(T)) return false;
    heap_ = static_cast<T*>(RMAlloc(n * sizeof(T)));
    if (!heap_) return false;
    ptr_ = heap_;
    return true;
  }

  T* data() { return ptr_; }
  size_t size() const { return size_; }
  T& operator[](size_t i) { return ptr_[i]; }

private:
  T stack_[InlineCap];
  T* heap_ = nullptr;
  T* ptr_ = stack_;
  size_t size_ = 0;
};
}  // namespace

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
static int CmdMerge(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  // Handle getkeys-api requests first: ctx->client is NULL during key-position
  // queries (including Valkey 9 command prefetching), so Reply/WrongArity APIs
  // must never be called before checking IsKeysPositionRequest.
  if (ValkeyModule_IsKeysPositionRequest(ctx)) {
    if (argc < 4) return VALKEYMODULE_OK;
    long long numKeys = 0;
    if (ValkeyModule_StringToLongLong(argv[2], &numKeys) != VALKEYMODULE_OK ||
        numKeys <= 0 || numKeys > argc - 3) {
      return VALKEYMODULE_OK;
    }
    ValkeyModule_KeyAtPos(ctx, 1);
    for (long long i = 0; i < numKeys; i++) {
      ValkeyModule_KeyAtPos(ctx, 3 + static_cast<int>(i));
    }
    return VALKEYMODULE_OK;
  }

  if (argc < 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  long long numKeys;
  if (ValkeyModule_StringToLongLong(argv[2], &numKeys) != VALKEYMODULE_OK || numKeys <= 0) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid numKeys");
  }

  int sourcesStart = 3;
  if (numKeys > argc - sourcesStart) return ValkeyModule_WrongArity(ctx);
  int cursor = sourcesStart + static_cast<int>(numKeys);

  bool override = false;
  bool haveCompression = false;
  double explicitCompression = kTdigestDefaultCompression;

  while (cursor < argc) {
    size_t len;
    const char* opt = ValkeyModule_StringPtrLen(argv[cursor], &len);
    if (MatchArg({opt, len}, "OVERRIDE")) {
      override = true;
      cursor++;
    } else if (MatchArg({opt, len}, "COMPRESSION")) {
      if (cursor + 1 >= argc) return ValkeyModule_WrongArity(ctx);
      if (ValkeyModule_StringToDouble(argv[cursor + 1], &explicitCompression) != VALKEYMODULE_OK) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid compression");
      }
      haveCompression = true;
      cursor += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR unrecognized option");
    }
  }

  SmallBuf<const TdigestSketch*> sources;
  if (!sources.Init(static_cast<size_t>(numKeys))) {
    return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
  }
  double maxSourceCompression = 0.0;
  for (long long i = 0; i < numKeys; i++) {
    auto* srcKey = static_cast<ValkeyModuleKey*>(
      ValkeyModule_OpenKey(ctx, argv[sourcesStart + i], VALKEYMODULE_READ));
    if (ValkeyModule_KeyType(srcKey) == VALKEYMODULE_KEYTYPE_EMPTY) {
      return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
    }
    auto* src = GetSketch(srcKey);
    if (!src) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    sources[static_cast<size_t>(i)] = src;
    maxSourceCompression = std::max(maxSourceCompression, src->Compression());
  }

  auto* destKey = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  bool destExists = ValkeyModule_KeyType(destKey) != VALKEYMODULE_KEYTYPE_EMPTY;

  if (!destExists) {
    double compression = haveCompression ? explicitCompression : maxSourceCompression;
    if (!std::isfinite(compression) || compression < kTdigestMinCompression ||
        compression > kTdigestMaxCompression) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid compression");
    }
    CreationBudget budget(ctx);
    auto maybeSketch = budget.Create([&]() -> std::optional<TdigestSketch> {
      auto s = TdigestSketch::Create(compression);
      if (!s) return std::nullopt;
      if (!s->Merge({sources.data(), static_cast<size_t>(numKeys)})) return std::nullopt;
      return s;
    });
    if (budget.Rejected()) return VALKEYMODULE_OK;
    if (!maybeSketch) return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    if (!SetKeyValue(ctx, destKey, std::move(maybeSketch))) return VALKEYMODULE_OK;
  } else if (override) {
    auto* dest = GetSketch(destKey);
    if (!dest) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    double compression = haveCompression ? explicitCompression : maxSourceCompression;
    if (!std::isfinite(compression) || compression < kTdigestMinCompression ||
        compression > kTdigestMaxCompression) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid compression");
    }
    // Build into a fresh sketch under CreationBudget so self-aliasing (dest
    // also listed in sources) and OOM failures leave dest completely untouched.
    CreationBudget budget(ctx);
    auto maybeFresh = budget.Create([&]() -> std::optional<TdigestSketch> {
      auto s = TdigestSketch::Create(compression);
      if (!s) return std::nullopt;
      if (!s->Merge({sources.data(), static_cast<size_t>(numKeys)})) return std::nullopt;
      return s;
    });
    if (budget.Rejected()) return VALKEYMODULE_OK;
    if (!maybeFresh) return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    *dest = std::move(*maybeFresh);
  } else {
    auto* dest = GetSketch(destKey);
    if (!dest) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    double savedCompression = dest->Compression();
    if (haveCompression && !dest->SetCompression(explicitCompression)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid compression");
    }
    CreationBudget budget(ctx);
    bool merged = budget.Create([&] {
      return dest->Merge({sources.data(), static_cast<size_t>(numKeys)});
    });
    if (budget.Rejected()) {
      (void)dest->SetCompression(savedCompression);
      return VALKEYMODULE_OK;
    }
    if (!merged) {
      (void)dest->SetCompression(savedCompression);
      return ValkeyModule_ReplyWithError(ctx, "ERR allocation failure");
    }
  }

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
