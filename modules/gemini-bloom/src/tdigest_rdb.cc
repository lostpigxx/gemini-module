#include "tdigest_rdb.h"
#include "bloom_rdb.h"
#include "bloom_filter.h"
#include "tdigest_sketch.h"
#include "gemini_alloc.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <utility>

// Both readers use the packed LOADCHUNK header as a local value. RDB decodes
// its variable-width counts separately, before narrowing them to 32 bits.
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

static uint64_t CentroidBytes(uint32_t count) {
  return static_cast<uint64_t>(count) * sizeof(TdigestSketch::Centroid);
}

static bool ValidateTdigestFields(const TdigestWireHeader& hdr) {
  if (!std::isfinite(hdr.compression) || hdr.compression < kTdigestMinCompression ||
      hdr.compression > kTdigestMaxCompression) {
    return false;
  }
  if (hdr.numCentroids > kTdigestMaxCentroids || hdr.numBuffered > kTdigestMaxCentroids) return false;
  if (!std::isfinite(hdr.mergedWeight) || hdr.mergedWeight < 0.0) return false;
  if (!std::isfinite(hdr.unmergedWeight) || hdr.unmergedWeight < 0.0) return false;
  if (hdr.mergedWeight + hdr.unmergedWeight == 0.0) {
    return hdr.numCentroids == 0 && hdr.numBuffered == 0;
  }
  return std::isfinite(hdr.rawMin) && std::isfinite(hdr.rawMax) && hdr.rawMin <= hdr.rawMax;
}

enum class TdigestPart { kMerged, kBuffered };

// The caller has checked the byte length and reserved space in a temporary
// sketch. Only merged centroids must be ordered. Discard the sketch on failure.
static bool LoadTdigestPoints(TdigestSketch& sketch, TdigestPart part, const char* bytes, uint32_t count,
                              double expectedWeight) {
  if ((count == 0) != (expectedWeight == 0.0)) return false;
  double sum = 0.0;
  double prevMean = -std::numeric_limits<double>::infinity();
  for (uint32_t i = 0; i < count; ++i) {
    TdigestSketch::Centroid c{};
    std::memcpy(&c, bytes + static_cast<size_t>(i) * sizeof(c), sizeof(c));
    if (!std::isfinite(c.mean) || !std::isfinite(c.weight) || c.weight <= 0.0) return false;
    sum += c.weight;
    if (part == TdigestPart::kMerged) {
      if (c.mean < prevMean) return false;
      prevMean = c.mean;
      sketch.AppendCentroidForLoad(c.mean, c.weight);
    } else {
      sketch.AppendBufferedForLoad(c.mean, c.weight);
    }
  }
  return std::isfinite(sum) && std::fabs(sum - expectedWeight) <= 1e-6 * std::max(1.0, expectedWeight);
}

// Both input arrays are borrowed. Only a complete, validated sketch escapes
// the local owner, and the caller releases it with FreeTdigest.
static TdigestSketch* RestoreTdigest(const TdigestWireHeader& hdr, const char* centroids, const char* buffered) {
  if (!ValidateTdigestFields(hdr)) return nullptr;
  auto sketch = TdigestSketch::Create(hdr.compression);
  if (!sketch || !sketch->AllocateForLoad(hdr.numCentroids, hdr.numBuffered)) return nullptr;
  if (!LoadTdigestPoints(*sketch, TdigestPart::kMerged, centroids, hdr.numCentroids, hdr.mergedWeight) ||
      !LoadTdigestPoints(*sketch, TdigestPart::kBuffered, buffered, hdr.numBuffered, hdr.unmergedWeight)) {
    return nullptr;
  }
  sketch->SetBookkeepingForLoad(hdr.mergedWeight, hdr.unmergedWeight, hdr.rawMin, hdr.rawMax, hdr.numCompressions);

  auto* storage = RMAlloc(sizeof(TdigestSketch));
  if (!storage) return nullptr;
  return new (storage) TdigestSketch(std::move(*sketch));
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

struct RdbTdigestBlob {
  uint32_t count;
  std::unique_ptr<char, decltype(ValkeyModule_Free)> bytes;
};

static std::optional<RdbTdigestBlob> ReadTdigestBlob(RdbReader& r) {
  const uint64_t count = r.GetUint();
  if (!r.Ok() || count > UINT32_MAX) return std::nullopt;

  auto [data, len] = r.GetBlob();
  RdbTdigestBlob blob{static_cast<uint32_t>(count), {data, ValkeyModule_Free}};
  if (!r.Ok() || len != CentroidBytes(blob.count) || (len && !data)) return std::nullopt;
  return blob;
}

static TdigestSketch* ReadTdigestSketch(RdbReader& r) {
  TdigestWireHeader hdr{};
  hdr.compression = r.GetFloat();
  hdr.mergedWeight = r.GetFloat();
  hdr.unmergedWeight = r.GetFloat();
  hdr.rawMin = r.GetFloat();
  hdr.rawMax = r.GetFloat();
  hdr.numCompressions = r.GetUint();

  auto centroids = ReadTdigestBlob(r);
  if (!centroids) return nullptr;
  auto buffered = ReadTdigestBlob(r);
  if (!buffered) return nullptr;
  hdr.numCentroids = centroids->count;
  hdr.numBuffered = buffered->count;
  return RestoreTdigest(hdr, centroids->bytes.get(), buffered->bytes.get());
}

// --- LOADCHUNK wire format ---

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

  // Compute in 64 bits and reject truncation or trailing bytes before
  // splitting the contiguous payload into its two borrowed arrays.
  const uint64_t centroidBytes = CentroidBytes(hdr.numCentroids);
  if (length - sizeof(hdr) != centroidBytes + CentroidBytes(hdr.numBuffered)) return nullptr;
  const auto* centroids = static_cast<const char*>(data) + sizeof(hdr);
  return RestoreTdigest(hdr, centroids, centroids + centroidBytes);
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
