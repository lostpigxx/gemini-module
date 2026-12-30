#include "cf_rdb.h"
#include "bloom_rdb.h"
#include "cf_chain.h"
#include "cuckoo_filter.h"
#include "gemini_alloc.h"

#include <cstring>

// --- Field validation ---
// Rejects states that would cause UB (divide-by-zero, shift overflow) or
// silent corruption, whether coming from RDB load or SCANDUMP/LOADCHUNK.

static bool ValidateCfLayerFields(uint64_t numBuckets, uint32_t bucketSize, uint64_t dataSize) {
  const uint64_t expected = CfLayerDataSize(numBuckets, bucketSize);
  return expected != 0 && dataSize == expected;
}

static bool ValidateCfChainFields(uint32_t numLayers, uint32_t bucketSize, uint32_t maxIterations,
                                   uint32_t expansion, uint32_t maxExpansions) {
  if (numLayers == 0 || numLayers > kCfMaxLayers) return false;
  if (bucketSize == 0 || bucketSize > kCfMaxBucketSize) return false;
  if (maxIterations == 0 || maxIterations > kCfMaxIterations) return false;
  if (maxExpansions > kCfMaxLayers) return false;
  (void)expansion;  // 0 is valid (fixed-size, no auto-expansion)
  return true;
}

// --- CuckooChain RDB serialization ---
// Chain-level field order: totalItems, totalDeleted, numLayers, bucketSize,
// maxIterations, expansion, maxExpansions, layers[] is this module's own
// RDB wire-format protocol (command-level compatibility only; no byte
// format compatibility with any external cuckoo filter is required).

static void WriteCfChain(const CuckooChain& chain, RdbWriter& w) {
  w.PutUint(chain.TotalItems());
  w.PutUint(chain.TotalDeleted());
  w.PutUint(chain.NumLayers());
  w.PutUint(chain.BucketSize());
  w.PutUint(chain.MaxIterations());
  w.PutUint(chain.Expansion());
  w.PutUint(chain.MaxExpansions());
  // A chain that is still mid-LOADCHUNK has layers whose bucket arrays
  // aren't populated yet; the item count recomputed on load will not
  // match totalItems_. Persist the loading state so ReadCfChain can skip
  // that cross-check and keep treating the reloaded chain as loading,
  // instead of rejecting it as corrupted.
  w.PutUint(chain.IsLoading() ? 1 : 0);
  w.PutUint(chain.IsLoading() ? chain.ChunksLoaded() : 0);

  for (const auto& layer : chain.Layers()) {
    w.PutUint(layer.cuckoo.NumBuckets());
    w.PutBlob(layer.cuckoo.GetBucketArray(), layer.cuckoo.GetDataSize());
  }
}

static CuckooChain* ReadCfChain(RdbReader& r) {
  CuckooChain::RdbShell shell{};
  shell.totalItems = r.GetUint();
  shell.totalDeleted = r.GetUint();

  uint64_t rawNumLayers = r.GetUint();
  uint64_t rawBucketSize = r.GetUint();
  uint64_t rawMaxIterations = r.GetUint();
  uint64_t rawExpansion = r.GetUint();
  uint64_t rawMaxExpansions = r.GetUint();
  uint64_t rawLoading = r.GetUint();
  uint64_t rawChunksLoaded = r.GetUint();

  if (!r.Ok()) return nullptr;
  if (rawNumLayers > UINT32_MAX || rawBucketSize > UINT32_MAX ||
      rawMaxIterations > UINT32_MAX || rawExpansion > UINT32_MAX ||
      rawMaxExpansions > UINT32_MAX || rawChunksLoaded > rawNumLayers) {
    return nullptr;
  }
  bool loading = rawLoading != 0;
  shell.numLayers = static_cast<uint32_t>(rawNumLayers);
  shell.bucketSize = static_cast<uint32_t>(rawBucketSize);
  shell.maxIterations = static_cast<uint32_t>(rawMaxIterations);
  shell.expansion = static_cast<uint32_t>(rawExpansion);
  shell.maxExpansions = static_cast<uint32_t>(rawMaxExpansions);

  if (!ValidateCfChainFields(shell.numLayers, shell.bucketSize, shell.maxIterations,
                              shell.expansion, shell.maxExpansions)) {
    return nullptr;
  }

  auto* chain = CuckooChain::FromRdbShell(shell);
  if (!chain) return nullptr;

  uint64_t totalDataSize = 0;
  for (uint32_t i = 0; i < shell.numLayers; i++) {
    uint64_t numBuckets = r.GetUint();
    auto [buf, bufLen] = r.GetBlob();
    if (!r.Ok() || !buf) {
      if (buf) ValkeyModule_Free(buf);
      chain->~CuckooChain();
      RMFree(chain);
      return nullptr;
    }
    if (!ValidateCfLayerFields(numBuckets, shell.bucketSize, static_cast<uint64_t>(bufLen)) ||
        static_cast<uint64_t>(bufLen) > kCfMaxTotalDataSize ||
        totalDataSize > kCfMaxTotalDataSize - static_cast<uint64_t>(bufLen)) {
      ValkeyModule_Free(buf);
      chain->~CuckooChain();
      RMFree(chain);
      return nullptr;
    }
    totalDataSize += static_cast<uint64_t>(bufLen);

    // Zero-copy adoption of ValkeyModule_LoadStringBuffer allocation.
    auto maybeFilter = CuckooFilter::FromLoadedBuffer(
      numBuckets, shell.bucketSize, shell.maxIterations, reinterpret_cast<uint8_t*>(buf));
    if (!maybeFilter) {
      ValkeyModule_Free(buf);
      chain->~CuckooChain();
      RMFree(chain);
      return nullptr;
    }

    chain->SetLayer(i, CfFilterLayer{std::move(*maybeFilter)});
  }

  // A chain saved mid-LOADCHUNK has layers whose bucket data was never
  // populated (still all-zero), so the recomputed count legitimately
  // disagrees with the item count carried over from the source filter's
  // header. Skip the cross-check in that case and restore the loading
  // state instead, so the reloaded key still rejects reads until the
  // remaining chunks arrive, matching pre-reload behavior.
  if (loading) {
    chain->RestoreLoadingState(true, rawChunksLoaded);
    return chain;
  }

  // totalItems_/totalDeleted_ are cumulative counters that never decrease
  // (see TotalItems()/TotalDeleted() in cf_chain.h); the number of items
  // actually present in the bucket arrays is their difference, not
  // totalItems_ alone.
  if (!chain->HasConsistentItemCount()) {
    chain->~CuckooChain();
    RMFree(chain);
    return nullptr;
  }

  return chain;
}

// --- SCANDUMP / LOADCHUNK wire format ---

size_t CfComputeHeaderSize(const CuckooChain& chain) {
  return sizeof(CfWireHeader) + chain.NumLayers() * sizeof(CfWireLayerMeta);
}

size_t CfSerializeHeader(const CuckooChain& chain, void* output) {
  CfWireHeader hdr{};
  hdr.totalItems = chain.TotalItems();
  hdr.totalDeleted = chain.TotalDeleted();
  hdr.numLayers = static_cast<uint32_t>(chain.NumLayers());
  hdr.bucketSize = chain.BucketSize();
  hdr.maxIterations = chain.MaxIterations();
  hdr.expansion = chain.Expansion();
  hdr.maxExpansions = chain.MaxExpansions();
  std::memcpy(output, &hdr, sizeof(hdr));

  auto* cursor = static_cast<char*>(output) + sizeof(CfWireHeader);
  for (size_t i = 0; i < chain.NumLayers(); i++) {
    const auto& layer = chain.Layers()[i];
    CfWireLayerMeta meta{layer.cuckoo.NumBuckets(), layer.cuckoo.GetDataSize()};
    std::memcpy(cursor, &meta, sizeof(meta));
    cursor += sizeof(meta);
  }

  return sizeof(CfWireHeader) + chain.NumLayers() * sizeof(CfWireLayerMeta);
}

CuckooChain* CfDeserializeHeader(const void* data, size_t length) {
  if (length < sizeof(CfWireHeader)) return nullptr;

  CfWireHeader hdr{};
  std::memcpy(&hdr, data, sizeof(hdr));
  if (hdr.format != kCfWireFormat) return nullptr;
  if (!ValidateCfChainFields(hdr.numLayers, hdr.bucketSize, hdr.maxIterations, hdr.expansion,
                              hdr.maxExpansions)) {
    return nullptr;
  }
  if (hdr.totalDeleted > hdr.totalItems) return nullptr;
  size_t required = sizeof(CfWireHeader) + static_cast<size_t>(hdr.numLayers) * sizeof(CfWireLayerMeta);
  if (length != required) return nullptr;

  const char* metaBase = static_cast<const char*>(data) + sizeof(CfWireHeader);

  uint64_t totalDataSize = 0;
  for (uint32_t i = 0; i < hdr.numLayers; i++) {
    CfWireLayerMeta m{};
    std::memcpy(&m, metaBase + static_cast<size_t>(i) * sizeof(CfWireLayerMeta), sizeof(m));
    if (!ValidateCfLayerFields(m.numBuckets, hdr.bucketSize, m.dataSize)) {
      return nullptr;
    }
    if (m.dataSize > kCfMaxTotalDataSize || totalDataSize > kCfMaxTotalDataSize - m.dataSize) {
      return nullptr;
    }
    totalDataSize += m.dataSize;
  }

  auto* chain = CuckooChain::FromRdbShell({
    .totalItems = hdr.totalItems,
    .totalDeleted = hdr.totalDeleted,
    .numLayers = hdr.numLayers,
    .bucketSize = hdr.bucketSize,
    .maxIterations = hdr.maxIterations,
    .expansion = hdr.expansion,
    .maxExpansions = hdr.maxExpansions,
  });
  if (!chain) return nullptr;

  for (uint32_t i = 0; i < hdr.numLayers; i++) {
    CfWireLayerMeta m{};
    std::memcpy(&m, metaBase + static_cast<size_t>(i) * sizeof(CfWireLayerMeta), sizeof(m));
    auto maybeFilter = CuckooFilter::Create(m.numBuckets, hdr.bucketSize, hdr.maxIterations);
    if (!maybeFilter) {
      chain->~CuckooChain();
      RMFree(chain);
      return nullptr;
    }
    chain->SetLayer(i, CfFilterLayer{std::move(*maybeFilter)});
  }

  return chain;
}

// --- Module type callbacks ---

ValkeyModuleType* CuckooType = nullptr;

void* RdbLoadCuckoo(ValkeyModuleIO* rdb, int encver) {
  if (encver != kCfEncVerCurrent) {
    if (ValkeyModule_GetContextFlags && (ValkeyModule_GetContextFlags(nullptr) & VALKEYMODULE_CTX_FLAGS_LOADING)) {
      ValkeyModule_LogIOError(rdb, "warning",
                              "GeminiBloom: unsupported CF encoding %d. Rebuild old filters from source data.", encver);
    }
    return nullptr;
  }
  RdbReader reader(rdb);
  return ReadCfChain(reader);
}

void RdbSaveCuckoo(ValkeyModuleIO* rdb, void* value) {
  RdbWriter writer(rdb);
  WriteCfChain(*static_cast<CuckooChain*>(value), writer);
}

void AofRewriteCuckoo(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value) {
  auto* chain = static_cast<CuckooChain*>(value);

  size_t hdrBytes = CfComputeHeaderSize(*chain);
  auto* hdrBuf = static_cast<char*>(RMAlloc(hdrBytes));
  if (!hdrBuf) {
    ValkeyModule_LogIOError(aof, "warning",
      "GeminiBloom: CF AOF rewrite allocation failure, key omitted");
    return;
  }
  CfSerializeHeader(*chain, hdrBuf);

  ValkeyModule_EmitAOF(aof, "CF.LOADCHUNK", "slb", key, (long long)1, hdrBuf, hdrBytes);
  RMFree(hdrBuf);

  long long cursor = 2;
  auto layers = chain->Layers();
  if (chain->IsLoading()) layers = layers.first(chain->ChunksLoaded());
  for (const auto& layer : layers) {
    ValkeyModule_EmitAOF(aof, "CF.LOADCHUNK", "slb", key, cursor++,
      reinterpret_cast<const char*>(layer.cuckoo.GetBucketArray()), layer.cuckoo.GetDataSize());
  }
}

void FreeCuckoo(void* value) {
  if (auto* chain = static_cast<CuckooChain*>(value)) {
    chain->~CuckooChain();
    RMFree(chain);
  }
}

size_t CuckooMemUsage(const void* value) {
  if (!value) return 0;
  return static_cast<const CuckooChain*>(value)->BytesUsed();
}

size_t CuckooMemUsage2(ValkeyModuleKeyOptCtx* ctx, const void* value, size_t sample_size) {
  (void)ctx;
  (void)sample_size;
  return CuckooMemUsage(value);
}

void DigestCuckoo(ValkeyModuleDigest* digest, void* value) {
  auto* chain = static_cast<CuckooChain*>(value);

  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(chain->TotalItems()));
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(chain->TotalDeleted()));
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(chain->NumLayers()));
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(chain->BucketSize()));
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(chain->Expansion()));
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(chain->MaxIterations()));
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(chain->MaxExpansions()));
  ValkeyModule_DigestAddLongLong(digest, chain->IsLoading() ? 1 : 0);

  if (chain->IsLoading()) {
    ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(chain->ChunksLoaded()));
  }
  for (const auto& layer : chain->Layers()) {
    ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(layer.cuckoo.NumBuckets()));
    ValkeyModule_DigestAddStringBuffer(digest,
      reinterpret_cast<const char*>(layer.cuckoo.GetBucketArray()), layer.cuckoo.GetDataSize());
  }

  ValkeyModule_DigestEndSequence(digest);
}

void* CopyCuckoo2(ValkeyModuleKeyOptCtx* ctx, const void* value) {
  (void)ctx;
  return static_cast<const CuckooChain*>(value)->Clone();
}

// Same "number of allocations" semantics as FreeEffortBloom2: the layers
// array plus one bucket-array buffer per layer.
size_t FreeEffortCuckoo2(ValkeyModuleKeyOptCtx* ctx, const void* value) {
  (void)ctx;
  return static_cast<const CuckooChain*>(value)->NumLayers() + 1;
}

int DefragCuckoo(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* key, void** value) {
  (void)key;
  auto* chain = static_cast<CuckooChain*>(*value);

  if (auto* relocated = static_cast<CuckooChain*>(ValkeyModule_DefragAlloc(ctx, chain))) {
    chain = relocated;
    *value = chain;
  }

  if (auto* relocatedLayers =
        static_cast<CfFilterLayer*>(ValkeyModule_DefragAlloc(ctx, chain->Layers().data()))) {
    chain->AdoptLayersArray(relocatedLayers);
  }

  for (auto& layer : chain->Layers()) {
    if (auto* relocatedBuckets =
          static_cast<uint8_t*>(ValkeyModule_DefragAlloc(ctx, layer.cuckoo.GetBucketArray()))) {
      layer.cuckoo.AdoptBucketArray(relocatedBuckets);
    }
  }

  return 0;
}
