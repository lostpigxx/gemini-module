#include "tdigest_rdb.h"
#include "bloom_rdb.h"
#include "bloom_filter.h"
#include "tdigest_sketch.h"
#include "gemini_alloc.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

// --- Field validation ---
// Rejects states that would cause UB (divide-by-zero, out-of-bounds) or
// silent corruption, whether coming from RDB load or LOADCHUNK.

static bool ValidateTdigestFields(double compression, uint64_t numCentroids, uint64_t numBuffered,
                                   double mergedWeight, double unmergedWeight, double rawMin, double rawMax) {
  if (!std::isfinite(compression) || compression < kTdigestMinCompression ||
      compression > kTdigestMaxCompression) {
    return false;
  }
  if (numCentroids > kTdigestMaxCentroids || numBuffered > kTdigestMaxCentroids) return false;
  if (!std::isfinite(mergedWeight) || mergedWeight < 0.0) return false;
  if (!std::isfinite(unmergedWeight) || unmergedWeight < 0.0) return false;
  bool empty = (mergedWeight + unmergedWeight) == 0.0;
  if (empty) {
    if (numCentroids != 0 || numBuffered != 0) return false;
  } else {
    if (!std::isfinite(rawMin) || !std::isfinite(rawMax) || rawMin > rawMax) return false;
  }
  return true;
}

// --- TdigestSketch RDB serialization ---
// Field order: compression, mergedWeight, unmergedWeight, min, max,
// numCompressions, numCentroids, centroid blob (mean/weight pairs),
// numBuffered, buffer blob (mean/weight pairs). This is this module's own
// RDB wire-format protocol (command-level compatibility only; no byte
// format compatibility with any external T-Digest sketch is required).

static void WriteTdigestSketch(const TdigestSketch& sketch, RdbWriter& w) {
  w.PutFloat(sketch.Compression());
  w.PutFloat(sketch.MergedWeight());
  w.PutFloat(sketch.UnmergedWeight());
  w.PutFloat(sketch.Min());
  w.PutFloat(sketch.Max());
  w.PutUint(sketch.NumCompressions());
  w.PutUint(sketch.NumCentroids());
  w.PutBlob(reinterpret_cast<const uint8_t*>(sketch.GetCentroidArray()),
            static_cast<uint64_t>(sketch.NumCentroids()) * sizeof(TdigestSketch::Centroid));
  w.PutUint(sketch.NumBuffered());
  w.PutBlob(reinterpret_cast<const uint8_t*>(sketch.GetBufferArray()),
            static_cast<uint64_t>(sketch.NumBuffered()) * sizeof(TdigestSketch::Centroid));
}

static TdigestSketch* ReadTdigestSketch(RdbReader& r) {
  double compression = r.GetFloat();
  double mergedWeight = r.GetFloat();
  double unmergedWeight = r.GetFloat();
  double rawMin = r.GetFloat();
  double rawMax = r.GetFloat();
  uint64_t numCompressions = r.GetUint();
  uint64_t rawNumCentroids = r.GetUint();

  if (!r.Ok()) return nullptr;
  if (rawNumCentroids > UINT32_MAX) return nullptr;

  auto [centroidBuf, centroidBufLen] = r.GetBlob();
  if (!r.Ok()) {
    if (centroidBuf) ValkeyModule_Free(centroidBuf);
    return nullptr;
  }
  uint64_t rawNumBuffered = r.GetUint();
  if (!r.Ok() || rawNumBuffered > UINT32_MAX) {
    if (centroidBuf) ValkeyModule_Free(centroidBuf);
    return nullptr;
  }
  auto [bufferBuf, bufferBufLen] = r.GetBlob();
  if (!r.Ok()) {
    if (centroidBuf) ValkeyModule_Free(centroidBuf);
    if (bufferBuf) ValkeyModule_Free(bufferBuf);
    return nullptr;
  }

  if (static_cast<uint64_t>(centroidBufLen) != rawNumCentroids * sizeof(TdigestSketch::Centroid) ||
      static_cast<uint64_t>(bufferBufLen) != rawNumBuffered * sizeof(TdigestSketch::Centroid) ||
      !ValidateTdigestFields(compression, rawNumCentroids, rawNumBuffered, mergedWeight, unmergedWeight,
                              rawMin, rawMax)) {
    if (centroidBuf) ValkeyModule_Free(centroidBuf);
    if (bufferBuf) ValkeyModule_Free(bufferBuf);
    return nullptr;
  }

  auto maybeSketch = TdigestSketch::Create(compression);
  if (!maybeSketch) {
    if (centroidBuf) ValkeyModule_Free(centroidBuf);
    if (bufferBuf) ValkeyModule_Free(bufferBuf);
    return nullptr;
  }
  if (!maybeSketch->AllocateForLoad(static_cast<uint32_t>(rawNumCentroids),
                                     static_cast<uint32_t>(rawNumBuffered))) {
    if (centroidBuf) ValkeyModule_Free(centroidBuf);
    if (bufferBuf) ValkeyModule_Free(bufferBuf);
    return nullptr;
  }

  double sumMerged = 0.0;
  double prevMean = -std::numeric_limits<double>::infinity();
  for (uint64_t i = 0; i < rawNumCentroids; i++) {
    TdigestSketch::Centroid c{};
    std::memcpy(&c, centroidBuf + i * sizeof(TdigestSketch::Centroid), sizeof(c));
    if (!std::isfinite(c.mean) || !std::isfinite(c.weight) || c.weight <= 0.0 || c.mean < prevMean) {
      if (centroidBuf) ValkeyModule_Free(centroidBuf);
      if (bufferBuf) ValkeyModule_Free(bufferBuf);
      return nullptr;
    }
    prevMean = c.mean;
    sumMerged += c.weight;
    maybeSketch->AppendCentroidForLoad(c.mean, c.weight);
  }
  double sumBuffered = 0.0;
  for (uint64_t i = 0; i < rawNumBuffered; i++) {
    TdigestSketch::Centroid c{};
    std::memcpy(&c, bufferBuf + i * sizeof(TdigestSketch::Centroid), sizeof(c));
    if (!std::isfinite(c.mean) || !std::isfinite(c.weight) || c.weight <= 0.0) {
      if (centroidBuf) ValkeyModule_Free(centroidBuf);
      if (bufferBuf) ValkeyModule_Free(bufferBuf);
      return nullptr;
    }
    sumBuffered += c.weight;
    maybeSketch->AppendBufferedForLoad(c.mean, c.weight);
  }
  if (centroidBuf) ValkeyModule_Free(centroidBuf);
  if (bufferBuf) ValkeyModule_Free(bufferBuf);

  if (!std::isfinite(sumMerged) || !std::isfinite(sumBuffered)) return nullptr;
  if ((rawNumCentroids == 0 && mergedWeight != 0.0) || (rawNumCentroids > 0 && mergedWeight == 0.0)) {
    return nullptr;
  }
  if ((rawNumBuffered == 0 && unmergedWeight != 0.0) || (rawNumBuffered > 0 && unmergedWeight == 0.0)) {
    return nullptr;
  }
  if (rawNumCentroids > 0 && std::fabs(sumMerged - mergedWeight) > 1e-6 * std::max(1.0, mergedWeight)) {
    return nullptr;
  }
  if (rawNumBuffered > 0 && std::fabs(sumBuffered - unmergedWeight) > 1e-6 * std::max(1.0, unmergedWeight)) {
    return nullptr;
  }

  maybeSketch->SetBookkeepingForLoad(mergedWeight, unmergedWeight, rawMin, rawMax, numCompressions);

  auto* sketch = static_cast<TdigestSketch*>(RMAlloc(sizeof(TdigestSketch)));
  if (!sketch) return nullptr;
  new (sketch) TdigestSketch(std::move(*maybeSketch));
  return sketch;
}

// --- LOADCHUNK wire format ---

#pragma pack(push, 1)
struct TdigestWireHeader {
  double compression;
  double mergedWeight;
  double unmergedWeight;
  double rawMin;
  double rawMax;
  uint64_t numCompressions;
  uint32_t numCentroids;
  uint32_t numBuffered;
};
#pragma pack(pop)

size_t TdigestComputeChunkSize(const TdigestSketch& sketch) {
  return sizeof(TdigestWireHeader) +
         static_cast<size_t>(sketch.NumCentroids()) * sizeof(TdigestSketch::Centroid) +
         static_cast<size_t>(sketch.NumBuffered()) * sizeof(TdigestSketch::Centroid);
}

size_t TdigestSerializeChunk(const TdigestSketch& sketch, void* output) {
  auto* cursor = static_cast<char*>(output);

  TdigestWireHeader hdr{};
  hdr.compression = sketch.Compression();
  hdr.mergedWeight = sketch.MergedWeight();
  hdr.unmergedWeight = sketch.UnmergedWeight();
  hdr.rawMin = sketch.Min();
  hdr.rawMax = sketch.Max();
  hdr.numCompressions = sketch.NumCompressions();
  hdr.numCentroids = sketch.NumCentroids();
  hdr.numBuffered = sketch.NumBuffered();
  std::memcpy(cursor, &hdr, sizeof(hdr));
  cursor += sizeof(TdigestWireHeader);

  size_t centroidBytes = static_cast<size_t>(sketch.NumCentroids()) * sizeof(TdigestSketch::Centroid);
  if (centroidBytes > 0) {
    std::memcpy(cursor, sketch.GetCentroidArray(), centroidBytes);
    cursor += centroidBytes;
  }

  size_t bufferBytes = static_cast<size_t>(sketch.NumBuffered()) * sizeof(TdigestSketch::Centroid);
  if (bufferBytes > 0) {
    std::memcpy(cursor, sketch.GetBufferArray(), bufferBytes);
    cursor += bufferBytes;
  }

  return static_cast<size_t>(cursor - static_cast<char*>(output));
}

TdigestSketch* TdigestDeserializeChunk(const void* data, size_t length) {
  if (length < sizeof(TdigestWireHeader)) return nullptr;

  TdigestWireHeader hdr{};
  std::memcpy(&hdr, data, sizeof(hdr));
  const char* cursor = static_cast<const char*>(data) + sizeof(TdigestWireHeader);
  size_t remaining = length - sizeof(TdigestWireHeader);

  if (!ValidateTdigestFields(hdr.compression, hdr.numCentroids, hdr.numBuffered, hdr.mergedWeight,
                              hdr.unmergedWeight, hdr.rawMin, hdr.rawMax)) {
    return nullptr;
  }

  size_t centroidBytes = static_cast<size_t>(hdr.numCentroids) * sizeof(TdigestSketch::Centroid);
  if (remaining < centroidBytes) return nullptr;
  const char* centroidPtr = cursor;
  cursor += centroidBytes;
  remaining -= centroidBytes;

  size_t bufferBytes = static_cast<size_t>(hdr.numBuffered) * sizeof(TdigestSketch::Centroid);
  if (remaining < bufferBytes) return nullptr;
  const char* bufferPtr = cursor;
  cursor += bufferBytes;
  remaining -= bufferBytes;

  if (remaining != 0) return nullptr;

  auto maybeSketch = TdigestSketch::Create(hdr.compression);
  if (!maybeSketch) return nullptr;
  if (!maybeSketch->AllocateForLoad(hdr.numCentroids, hdr.numBuffered)) return nullptr;

  double sumMerged = 0.0;
  double prevMean = -std::numeric_limits<double>::infinity();
  for (uint32_t i = 0; i < hdr.numCentroids; i++) {
    TdigestSketch::Centroid c{};
    std::memcpy(&c, centroidPtr + static_cast<size_t>(i) * sizeof(c), sizeof(c));
    if (!std::isfinite(c.mean) || !std::isfinite(c.weight) || c.weight <= 0.0 || c.mean < prevMean) {
      return nullptr;
    }
    prevMean = c.mean;
    sumMerged += c.weight;
    maybeSketch->AppendCentroidForLoad(c.mean, c.weight);
  }
  double sumBuffered = 0.0;
  for (uint32_t i = 0; i < hdr.numBuffered; i++) {
    TdigestSketch::Centroid c{};
    std::memcpy(&c, bufferPtr + static_cast<size_t>(i) * sizeof(c), sizeof(c));
    if (!std::isfinite(c.mean) || !std::isfinite(c.weight) || c.weight <= 0.0) {
      return nullptr;
    }
    sumBuffered += c.weight;
    maybeSketch->AppendBufferedForLoad(c.mean, c.weight);
  }

  if (!std::isfinite(sumMerged) || !std::isfinite(sumBuffered)) return nullptr;
  if ((hdr.numCentroids == 0 && hdr.mergedWeight != 0.0) || (hdr.numCentroids > 0 && hdr.mergedWeight == 0.0)) {
    return nullptr;
  }
  if ((hdr.numBuffered == 0 && hdr.unmergedWeight != 0.0) || (hdr.numBuffered > 0 && hdr.unmergedWeight == 0.0)) {
    return nullptr;
  }
  if (hdr.numCentroids > 0 && std::fabs(sumMerged - hdr.mergedWeight) > 1e-6 * std::max(1.0, hdr.mergedWeight)) {
    return nullptr;
  }
  if (hdr.numBuffered > 0 && std::fabs(sumBuffered - hdr.unmergedWeight) > 1e-6 * std::max(1.0, hdr.unmergedWeight)) {
    return nullptr;
  }

  maybeSketch->SetBookkeepingForLoad(hdr.mergedWeight, hdr.unmergedWeight, hdr.rawMin, hdr.rawMax,
                                      hdr.numCompressions);

  auto* sketch = static_cast<TdigestSketch*>(RMAlloc(sizeof(TdigestSketch)));
  if (!sketch) return nullptr;
  new (sketch) TdigestSketch(std::move(*maybeSketch));
  return sketch;
}

// --- Module type callbacks ---

ValkeyModuleType* TdigestType = nullptr;

void* RdbLoadTdigest(ValkeyModuleIO* rdb, int encver) {
  if (encver != kTdigestEncVerCurrent) return nullptr;
  RdbReader reader(rdb);
  return ReadTdigestSketch(reader);
}

void RdbSaveTdigest(ValkeyModuleIO* rdb, void* value) {
  RdbWriter writer(rdb);
  WriteTdigestSketch(*static_cast<TdigestSketch*>(value), writer);
}

void AofRewriteTdigest(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value) {
  auto* sketch = static_cast<TdigestSketch*>(value);

  size_t chunkBytes = TdigestComputeChunkSize(*sketch);
  auto* buf = static_cast<char*>(RMAlloc(chunkBytes));
  if (!buf) {
    ValkeyModule_LogIOError(aof, "warning",
      "GeminiBloom: T-Digest AOF rewrite allocation failure, key omitted");
    return;
  }
  TdigestSerializeChunk(*sketch, buf);
  ValkeyModule_EmitAOF(aof, "TDIGEST.LOADCHUNK", "sb", key, buf, chunkBytes);
  RMFree(buf);
}

void FreeTdigest(void* value) {
  if (auto* sketch = static_cast<TdigestSketch*>(value)) {
    sketch->~TdigestSketch();
    RMFree(sketch);
  }
}

size_t TdigestMemUsage(const void* value) {
  if (!value) return 0;
  auto* sketch = static_cast<const TdigestSketch*>(value);
  return sizeof(TdigestSketch) +
         static_cast<size_t>(sketch->CentroidCapacity()) * (sizeof(TdigestSketch::Centroid) + sizeof(double)) +
         static_cast<size_t>(sketch->BufferCapacity()) * sizeof(TdigestSketch::Centroid);
}

size_t TdigestMemUsage2(ValkeyModuleKeyOptCtx* ctx, const void* value, size_t sample_size) {
  (void)ctx;
  (void)sample_size;
  return TdigestMemUsage(value);
}

void DigestTdigest(ValkeyModuleDigest* digest, void* value) {
  auto* sketch = static_cast<TdigestSketch*>(value);

  auto addDouble = [&](double v) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(bits));
  };

  addDouble(sketch->Compression());
  addDouble(sketch->MergedWeight());
  addDouble(sketch->UnmergedWeight());
  if (!sketch->Empty()) {
    addDouble(sketch->Min());
    addDouble(sketch->Max());
  }
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(sketch->NumCompressions()));
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(sketch->NumCentroids()));
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(sketch->NumBuffered()));
  ValkeyModule_DigestAddStringBuffer(digest,
    reinterpret_cast<const char*>(sketch->GetCentroidArray()),
    static_cast<size_t>(sketch->NumCentroids()) * sizeof(TdigestSketch::Centroid));
  ValkeyModule_DigestAddStringBuffer(digest,
    reinterpret_cast<const char*>(sketch->GetBufferArray()),
    static_cast<size_t>(sketch->NumBuffered()) * sizeof(TdigestSketch::Centroid));

  ValkeyModule_DigestEndSequence(digest);
}

void* CopyTdigest2(ValkeyModuleKeyOptCtx* ctx, const void* value) {
  (void)ctx;
  auto maybeCopy = static_cast<const TdigestSketch*>(value)->Clone();
  if (!maybeCopy) return nullptr;
  auto* sketch = static_cast<TdigestSketch*>(RMAlloc(sizeof(TdigestSketch)));
  if (!sketch) return nullptr;
  new (sketch) TdigestSketch(std::move(*maybeCopy));
  return sketch;
}

size_t FreeEffortTdigest2(ValkeyModuleKeyOptCtx* ctx, const void* value) {
  (void)ctx;
  (void)value;
  return 3;  // sketch object + centroid array + buffer array
}

int DefragTdigest(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* key, void** value) {
  (void)key;
  auto* sketch = static_cast<TdigestSketch*>(*value);

  if (auto* relocated = static_cast<TdigestSketch*>(ValkeyModule_DefragAlloc(ctx, sketch))) {
    sketch = relocated;
    *value = sketch;
  }

  // Centroids and prefix weights are allocated on first compression. A
  // clone may also have no input buffer. Valkey requires an allocated block.
  auto relocate = [ctx]<typename T>(T* ptr) -> T* {
    return ptr ? static_cast<T*>(ValkeyModule_DefragAlloc(ctx, ptr)) : nullptr;
  };
  if (auto* relocatedCentroids = relocate(sketch->GetCentroidArray())) {
    sketch->AdoptCentroidArray(relocatedCentroids);
  }

  if (auto* relocatedPrefix = relocate(sketch->GetPrefixWeightsArray())) {
    sketch->AdoptPrefixWeightsArray(relocatedPrefix);
  }

  if (auto* relocatedBuffer = relocate(sketch->GetBufferArray())) {
    sketch->AdoptBufferArray(relocatedBuffer);
  }

  return 0;
}
