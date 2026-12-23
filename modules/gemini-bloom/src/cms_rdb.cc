#include "cms_rdb.h"
#include "bloom_rdb.h"
#include "cms_sketch.h"
#include "gemini_alloc.h"

#include <algorithm>
#include <cstring>

// --- Field validation ---
// Rejects states that would cause UB (divide-by-zero, out-of-bounds) or
// silent corruption, whether coming from RDB load or LOADCHUNK.

static bool ValidateCmsFields(uint64_t width, uint64_t depth, uint64_t dataSize) {
  if (width == 0 || width > kCmsMaxWidth) return false;
  if (depth == 0 || depth > kCmsMaxDepth) return false;
  if (width * depth > kCmsMaxCounters) return false;
  if (dataSize != width * depth * sizeof(uint32_t)) return false;
  return true;
}

// --- CmsSketch RDB serialization ---
// Field order: width, depth, totalCount, counters blob. This is this
// module's own RDB wire-format protocol (command-level compatibility only;
// no byte format compatibility with any external sketch is required).

static void WriteCmsSketch(const CmsSketch& sketch, RdbWriter& w) {
  w.PutUint(sketch.Width());
  w.PutUint(sketch.Depth());
  w.PutUint(sketch.TotalCount());
  w.PutBlob(reinterpret_cast<const uint8_t*>(sketch.GetCounterArray()), sketch.GetDataSize());
}

static CmsSketch* ReadCmsSketch(RdbReader& r) {
  uint64_t rawWidth = r.GetUint();
  uint64_t rawDepth = r.GetUint();
  uint64_t totalCount = r.GetUint();

  if (!r.Ok()) return nullptr;
  if (rawWidth > UINT32_MAX || rawDepth > UINT32_MAX || totalCount > kCmsMaxTotalCount) {
    return nullptr;
  }

  auto [buf, bufLen] = r.GetBlob();
  if (!r.Ok() || !buf) {
    if (buf) ValkeyModule_Free(buf);
    return nullptr;
  }
  if (!ValidateCmsFields(rawWidth, rawDepth, static_cast<uint64_t>(bufLen))) {
    ValkeyModule_Free(buf);
    return nullptr;
  }

  // Zero-copy adoption of ValkeyModule_LoadStringBuffer allocation.
  auto maybeSketch = CmsSketch::FromLoadedBuffer(
    static_cast<uint32_t>(rawWidth), static_cast<uint32_t>(rawDepth),
    reinterpret_cast<uint32_t*>(buf), totalCount);
  if (!maybeSketch) {
    ValkeyModule_Free(buf);
    return nullptr;
  }

  auto* sketch = static_cast<CmsSketch*>(RMAlloc(sizeof(CmsSketch)));
  if (!sketch) return nullptr;
  new (sketch) CmsSketch(std::move(*maybeSketch));
  return sketch;
}

// --- LOADCHUNK wire format ---

#pragma pack(push, 1)
struct CmsWireHeader {
  uint32_t width;
  uint32_t depth;
  uint64_t totalCount;
};
#pragma pack(pop)

size_t CmsComputeChunkSize(const CmsSketch& sketch) {
  return sizeof(CmsWireHeader) + sketch.GetDataSize();
}

size_t CmsSerializeChunk(const CmsSketch& sketch, void* output) {
  CmsWireHeader hdr{};
  hdr.width = sketch.Width();
  hdr.depth = sketch.Depth();
  hdr.totalCount = sketch.TotalCount();
  std::memcpy(output, &hdr, sizeof(hdr));

  uint64_t dataSize = sketch.GetDataSize();
  if (dataSize > 0) {
    std::memcpy(static_cast<char*>(output) + sizeof(CmsWireHeader), sketch.GetCounterArray(), dataSize);
  }

  return sizeof(CmsWireHeader) + dataSize;
}

CmsSketch* CmsDeserializeChunk(const void* data, size_t length) {
  if (length < sizeof(CmsWireHeader)) return nullptr;

  CmsWireHeader hdr{};
  std::memcpy(&hdr, data, sizeof(hdr));
  uint64_t dataSize = length - sizeof(CmsWireHeader);
  if (hdr.totalCount > kCmsMaxTotalCount) return nullptr;
  if (!ValidateCmsFields(hdr.width, hdr.depth, dataSize)) return nullptr;

  auto maybeSketch = CmsSketch::Create(hdr.width, hdr.depth);
  if (!maybeSketch) return nullptr;

  if (dataSize > 0) {
    std::memcpy(maybeSketch->GetCounterArray(), static_cast<const char*>(data) + sizeof(CmsWireHeader),
                dataSize);
  }
  maybeSketch->SetTotalCount(hdr.totalCount);

  auto* sketch = static_cast<CmsSketch*>(RMAlloc(sizeof(CmsSketch)));
  if (!sketch) return nullptr;
  new (sketch) CmsSketch(std::move(*maybeSketch));
  return sketch;
}

size_t CmsSerializeHeaderOnly(const CmsSketch& sketch, void* output) {
  CmsWireHeader hdr{};
  hdr.width = sketch.Width();
  hdr.depth = sketch.Depth();
  hdr.totalCount = sketch.TotalCount();
  std::memcpy(output, &hdr, sizeof(hdr));
  return sizeof(hdr);
}

CmsSketch* CmsDeserializeHeaderOnly(const void* data, size_t length) {
  if (length != sizeof(CmsWireHeader)) return nullptr;
  CmsWireHeader hdr{};
  std::memcpy(&hdr, data, sizeof(hdr));
  if (hdr.totalCount > kCmsMaxTotalCount) return nullptr;
  uint64_t expectedData = static_cast<uint64_t>(hdr.width) * hdr.depth * sizeof(uint32_t);
  if (!ValidateCmsFields(hdr.width, hdr.depth, expectedData)) return nullptr;
  auto maybeSketch = CmsSketch::Create(hdr.width, hdr.depth);
  if (!maybeSketch) return nullptr;
  maybeSketch->SetTotalCount(hdr.totalCount);
  auto* sketch = static_cast<CmsSketch*>(RMAlloc(sizeof(CmsSketch)));
  if (!sketch) return nullptr;
  new (sketch) CmsSketch(std::move(*maybeSketch));
  return sketch;
}

bool CmsApplyCounterSlice(CmsSketch& sketch, size_t byteOffset, const void* data, size_t length) {
  uint64_t totalBytes = sketch.GetDataSize();
  if (byteOffset > totalBytes || length > totalBytes - byteOffset) return false;
  if (length > 0) {
    std::memcpy(reinterpret_cast<char*>(sketch.GetCounterArray()) + byteOffset, data, length);
  }
  return true;
}

// --- Module type callbacks ---

ValkeyModuleType* CmsType = nullptr;

void* RdbLoadCms(ValkeyModuleIO* rdb, int encver) {
  if (encver != kCmsEncVerCurrent) return nullptr;
  RdbReader reader(rdb);
  return ReadCmsSketch(reader);
}

void RdbSaveCms(ValkeyModuleIO* rdb, void* value) {
  RdbWriter writer(rdb);
  WriteCmsSketch(*static_cast<CmsSketch*>(value), writer);
}

void AofRewriteCms(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value) {
  auto* sketch = static_cast<CmsSketch*>(value);

  size_t chunkBytes = CmsComputeChunkSize(*sketch);
  if (chunkBytes <= kCmsAofChunkBytes) {
    auto* buf = static_cast<char*>(RMAlloc(chunkBytes));
    if (!buf) {
      ValkeyModule_LogIOError(aof, "warning",
        "GeminiBloom: CMS AOF rewrite allocation failure, key omitted");
      return;
    }
    CmsSerializeChunk(*sketch, buf);
    ValkeyModule_EmitAOF(aof, "CMS.LOADCHUNK", "sb", key, buf, chunkBytes);
    RMFree(buf);
    return;
  }

  // Large sketch (> 32 MiB): stream header + counter slices without allocating
  // a full copy and staying well under Redis proto-max-bulk-len (512 MiB).
  char hdrBuf[sizeof(CmsWireHeader)];
  size_t hdrLen = CmsSerializeHeaderOnly(*sketch, hdrBuf);
  ValkeyModule_EmitAOF(aof, "CMS.LOADCHUNK", "slb", key, (long long)0, hdrBuf, hdrLen);

  const char* raw = reinterpret_cast<const char*>(sketch->GetCounterArray());
  uint64_t totalBytes = sketch->GetDataSize();
  for (uint64_t off = 0; off < totalBytes; off += kCmsAofChunkBytes) {
    size_t sliceLen = static_cast<size_t>(std::min<uint64_t>(kCmsAofChunkBytes, totalBytes - off));
    ValkeyModule_EmitAOF(aof, "CMS.LOADCHUNK", "slb", key, static_cast<long long>(off + 1),
                        raw + off, sliceLen);
  }
}

void FreeCms(void* value) {
  if (auto* sketch = static_cast<CmsSketch*>(value)) {
    sketch->~CmsSketch();
    RMFree(sketch);
  }
}

size_t CmsMemUsage(const void* value) {
  if (!value) return 0;
  auto* sketch = static_cast<const CmsSketch*>(value);
  return sizeof(CmsSketch) + sketch->GetDataSize();
}

size_t CmsMemUsage2(ValkeyModuleKeyOptCtx* ctx, const void* value, size_t sample_size) {
  (void)ctx;
  (void)sample_size;
  return CmsMemUsage(value);
}

void DigestCms(ValkeyModuleDigest* digest, void* value) {
  auto* sketch = static_cast<CmsSketch*>(value);

  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(sketch->Width()));
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(sketch->Depth()));
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(sketch->TotalCount()));
  ValkeyModule_DigestAddStringBuffer(digest,
    reinterpret_cast<const char*>(sketch->GetCounterArray()), sketch->GetDataSize());

  ValkeyModule_DigestEndSequence(digest);
}

void* CopyCms2(ValkeyModuleKeyOptCtx* ctx, const void* value) {
  (void)ctx;
  auto maybeCopy = static_cast<const CmsSketch*>(value)->Clone();
  if (!maybeCopy) return nullptr;
  auto* sketch = static_cast<CmsSketch*>(RMAlloc(sizeof(CmsSketch)));
  if (!sketch) return nullptr;
  new (sketch) CmsSketch(std::move(*maybeCopy));
  return sketch;
}

size_t FreeEffortCms2(ValkeyModuleKeyOptCtx* ctx, const void* value) {
  (void)ctx;
  (void)value;
  return 2;  // sketch object + counters buffer
}

int DefragCms(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* key, void** value) {
  (void)key;
  auto* sketch = static_cast<CmsSketch*>(*value);

  if (auto* relocated = static_cast<CmsSketch*>(ValkeyModule_DefragAlloc(ctx, sketch))) {
    sketch = relocated;
    *value = sketch;
  }

  if (auto* relocatedCounters =
        static_cast<uint32_t*>(ValkeyModule_DefragAlloc(ctx, sketch->GetCounterArray()))) {
    sketch->AdoptCounterArray(relocatedCounters);
  }

  return 0;
}
