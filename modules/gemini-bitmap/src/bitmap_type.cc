#include "bitmap_type.h"

#include <cstring>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "bitmap_codec.h"
#include "bitmap_ops.h"
#include "gemini_alloc.h"
#include "roaring_bitmap.h"

namespace gemini_bitmap {

ValkeyModuleType* BitmapModuleType = nullptr;

BitmapModuleConfig& GetBitmapConfig() {
  static BitmapModuleConfig cfg;
  return cfg;
}

BitmapModuleMetrics& GetBitmapMetrics() {
  static BitmapModuleMetrics metrics;
  return metrics;
}

namespace {

bool HasIoError(ValkeyModuleIO* rdb) {
  return ValkeyModule_IsIOError && ValkeyModule_IsIOError(rdb) != 0;
}

void SaveContainerRdb(ValkeyModuleIO* rdb, const Container& c) {
  ValkeyModule_SaveUnsigned(rdb, static_cast<uint64_t>(c.type));
  switch (c.type) {
    case ContainerType::kArray: {
      const auto* ac = c.AsArray();
      ValkeyModule_SaveUnsigned(rdb, ac->size);
      ValkeyModule_SaveStringBuffer(rdb, reinterpret_cast<const char*>(ac->data),
                                   static_cast<size_t>(ac->size) * sizeof(uint16_t));
      break;
    }
    case ContainerType::kBitset: {
      const auto* bc = c.AsBitset();
      ValkeyModule_SaveUnsigned(rdb, c.Cardinality());
      ValkeyModule_SaveStringBuffer(rdb, reinterpret_cast<const char*>(bc->words), sizeof(bc->words));
      break;
    }
    case ContainerType::kRun: {
      const auto* rc = c.AsRun();
      ValkeyModule_SaveUnsigned(rdb, rc->n_runs);
      ValkeyModule_SaveStringBuffer(rdb, reinterpret_cast<const char*>(rc->runs),
                                   static_cast<size_t>(rc->n_runs) * sizeof(Run16));
      break;
    }
  }
}

bool LoadContainerRdb(ValkeyModuleIO* rdb, Container* out) {
  uint64_t tag = ValkeyModule_LoadUnsigned(rdb);
  if (HasIoError(rdb)) return false;

  if (tag == static_cast<uint64_t>(ContainerType::kArray)) {
    uint64_t count = ValkeyModule_LoadUnsigned(rdb);
    if (HasIoError(rdb) || count == 0 || count > kArrayMaxSize) return false;
    size_t blen = 0;
    char* buf = ValkeyModule_LoadStringBuffer(rdb, &blen);
    if (!buf || HasIoError(rdb) || blen != count * sizeof(uint16_t)) {
      if (buf) ValkeyModule_Free(buf);
      return false;
    }
    std::vector<uint16_t> vals(count);
    std::memcpy(vals.data(), buf, blen);
    ValkeyModule_Free(buf);
    for (size_t i = 1; i < vals.size(); i++) {
      if (vals[i] <= vals[i - 1]) return false;
    }
    *out = Container::MakeArrayFromSorted(vals.data(), static_cast<uint32_t>(count));
    return true;
  }

  if (tag == static_cast<uint64_t>(ContainerType::kBitset)) {
    uint64_t card = ValkeyModule_LoadUnsigned(rdb);
    if (HasIoError(rdb) || card == 0 || card > kContainerMaxCard) return false;
    size_t blen = 0;
    char* buf = ValkeyModule_LoadStringBuffer(rdb, &blen);
    if (!buf || HasIoError(rdb) || blen != kBitsetWords * sizeof(uint64_t)) {
      if (buf) ValkeyModule_Free(buf);
      return false;
    }
    uint64_t words[kBitsetWords];
    std::memcpy(words, buf, blen);
    ValkeyModule_Free(buf);
    uint32_t actual = BitsetPopcnt(words);
    if (actual != card) return false;
    *out = Container::MakeBitsetFromWords(words, actual);
    out->Normalize();
    return true;
  }

  if (tag == static_cast<uint64_t>(ContainerType::kRun)) {
    uint64_t n_runs = ValkeyModule_LoadUnsigned(rdb);
    if (HasIoError(rdb) || n_runs == 0 || n_runs > 32768) return false;
    size_t blen = 0;
    char* buf = ValkeyModule_LoadStringBuffer(rdb, &blen);
    if (!buf || HasIoError(rdb) || blen != n_runs * sizeof(Run16)) {
      if (buf) ValkeyModule_Free(buf);
      return false;
    }
    std::vector<Run16> runs(n_runs);
    std::memcpy(runs.data(), buf, blen);
    ValkeyModule_Free(buf);
    uint32_t card = 0;
    for (size_t i = 0; i < runs.size(); i++) {
      if (runs[i].End() > 65535) return false;
      if (i > 0 && runs[i].start <= runs[i - 1].End() + 1) return false;
      card += runs[i].Card();
    }
    *out = Container::MakeRunFromRuns(runs.data(), static_cast<uint16_t>(n_runs), card);
    out->Normalize();
    return true;
  }

  return false;
}

void SaveShardRdb(ValkeyModuleIO* rdb, uint32_t high32, const Roaring32& shard) {
  ValkeyModule_SaveUnsigned(rdb, high32);
  ValkeyModule_SaveUnsigned(rdb, shard.NumContainers());
  for (uint32_t i = 0; i < shard.NumContainers(); i++) {
    ValkeyModule_SaveUnsigned(rdb, shard.KeyAt(i));
    SaveContainerRdb(rdb, shard.ContainerAt(i));
  }
}

void DigestShard(ValkeyModuleDigest* digest, uint32_t high32, const Roaring32& shard) {
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(high32));
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(shard.NumContainers()));
  std::vector<uint16_t> buf;
  for (uint32_t i = 0; i < shard.NumContainers(); i++) {
    const Container& c = shard.ContainerAt(i);
    uint32_t cc = c.Cardinality();
    ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(shard.KeyAt(i)));
    ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(cc));
    buf.resize(cc);
    ContainerToSortedArray(c, buf.data());
    ValkeyModule_DigestAddStringBuffer(digest, reinterpret_cast<const char*>(buf.data()),
                                      buf.size() * sizeof(uint16_t));
  }
}

void* DefragAllocCallback(void* ctx, void* ptr) {
  if (!ValkeyModule_DefragAlloc || !ptr) return nullptr;
  return ValkeyModule_DefragAlloc(static_cast<ValkeyModuleDefragCtx*>(ctx), ptr);
}

bool DefragShouldStopCallback(void* ctx) {
  if (!ValkeyModule_DefragShouldStop || !ctx) return false;
  return ValkeyModule_DefragShouldStop(static_cast<ValkeyModuleDefragCtx*>(ctx)) != 0;
}

}  // namespace

void RdbSaveBitmap(ValkeyModuleIO* rdb, void* value) {
  GetBitmapMetrics().rdb_keys_saved_in_process.fetch_add(1, std::memory_order_relaxed);
  const auto* bm = static_cast<const RoaringBitmap*>(value);
  uint64_t num_shards = (bm->LowShard().Empty() ? 0ULL : 1ULL) + bm->HighShardCount();
  ValkeyModule_SaveUnsigned(rdb, num_shards);
  if (!bm->LowShard().Empty()) {
    SaveShardRdb(rdb, 0, bm->LowShard());
  }
  for (uint32_t i = 0; i < bm->HighShardCount(); i++) {
    SaveShardRdb(rdb, bm->HighShardAt(i).high32, *bm->HighShardAt(i).shard);
  }
}

void* RdbLoadBitmap(ValkeyModuleIO* rdb, int encver) {
  if (encver != kBitmapRdbEncVer) {
    if (ValkeyModule_LogIOError) {
      ValkeyModule_LogIOError(rdb, "warning", "Unsupported GeminiBitmap RDB version %d", encver);
    }
    return nullptr;
  }

  uint64_t num_shards = ValkeyModule_LoadUnsigned(rdb);
  if (HasIoError(rdb) || num_shards == 0 || num_shards > (1ULL << 32)) return nullptr;

  void* mem = RMAlloc(sizeof(RoaringBitmap));
  auto* bm = new (mem) RoaringBitmap();

  uint32_t prev_high = 0;
  for (uint64_t s = 0; s < num_shards; s++) {
    uint64_t high64 = ValkeyModule_LoadUnsigned(rdb);
    uint64_t n_containers = ValkeyModule_LoadUnsigned(rdb);
    if (HasIoError(rdb) || high64 > 0xFFFFFFFFULL || n_containers == 0 || n_containers > 65536) {
      DestroyBitmap(bm);
      return nullptr;
    }
    uint32_t high32 = static_cast<uint32_t>(high64);
    if (s > 0 && high32 <= prev_high) {
      DestroyBitmap(bm);
      return nullptr;
    }
    prev_high = high32;

    Roaring32 shard;
    uint16_t prev_key = 0;
    for (uint64_t c = 0; c < n_containers; c++) {
      uint64_t key64 = ValkeyModule_LoadUnsigned(rdb);
      if (HasIoError(rdb) || key64 > 0xFFFFULL) {
        DestroyBitmap(bm);
        return nullptr;
      }
      uint16_t key16 = static_cast<uint16_t>(key64);
      if (c > 0 && key16 <= prev_key) {
        DestroyBitmap(bm);
        return nullptr;
      }
      prev_key = key16;

      Container cont;
      if (!LoadContainerRdb(rdb, &cont)) {
        DestroyBitmap(bm);
        return nullptr;
      }
      shard.AppendContainer(key16, std::move(cont));
    }
    if (high32 == 0) {
      bm->LowShard() = std::move(shard);
    } else {
      bm->AppendHighShard(high32, std::move(shard));
    }
  }
  bm->RecomputeCardinality();
  GetBitmapMetrics().rdb_loads.fetch_add(1, std::memory_order_relaxed);
  return bm;
}

void AofRewriteBitmap(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value) {
  GetBitmapMetrics().aof_keys_rewritten_in_process.fetch_add(1, std::memory_order_relaxed);
  const auto* bm = static_cast<const RoaringBitmap*>(value);
  size_t chunk_bytes = GetBitmapConfig().aof_chunk_bytes.load(std::memory_order_relaxed);
  struct AofEmitCtx {
    ValkeyModuleIO* aof;
    ValkeyModuleString* key;
  } emit_ctx{aof, key};
  EncodeBitmapChunksStream(
      *bm, chunk_bytes,
      [](const char* data, size_t len, void* ud) {
        auto* c = static_cast<AofEmitCtx*>(ud);
        ValkeyModule_EmitAOF(c->aof, "RB.LOADCHUNK", "sb", c->key, data, len);
      },
      &emit_ctx);
}

void FreeBitmap(void* value) {
  DestroyBitmap(static_cast<RoaringBitmap*>(value));
}

size_t BitmapMemUsage2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value, size_t /*sample_size*/) {
  if (!value) return 0;
  return static_cast<const RoaringBitmap*>(value)->MemoryUsage(true);
}

void DigestBitmap(ValkeyModuleDigest* digest, void* value) {
  const auto* bm = static_cast<const RoaringBitmap*>(value);
  uint64_t num_shards = (bm->LowShard().Empty() ? 0ULL : 1ULL) + bm->HighShardCount();
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(num_shards));
  if (!bm->LowShard().Empty()) {
    DigestShard(digest, 0, bm->LowShard());
  }
  for (uint32_t i = 0; i < bm->HighShardCount(); i++) {
    DigestShard(digest, bm->HighShardAt(i).high32, *bm->HighShardAt(i).shard);
  }
  ValkeyModule_DigestEndSequence(digest);
}

void* CopyBitmap2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return nullptr;
  return static_cast<const RoaringBitmap*>(value)->Clone();
}

size_t FreeEffortBitmap2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return 1;
  return static_cast<const RoaringBitmap*>(value)->FreeEffort();
}

int DefragBitmap(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* /*key*/, void** value) {
  if (!value || !*value) return 0;
  auto* bm = static_cast<RoaringBitmap*>(*value);

  uint64_t cursor = 0;
  const bool can_yield = (ctx != nullptr && sizeof(unsigned long) >= 8 &&
                          ValkeyModule_DefragShouldStop && ValkeyModule_DefragCursorGet &&
                          ValkeyModule_DefragCursorSet);
  if (can_yield) {
    unsigned long raw_cursor = 0;
    if (ValkeyModule_DefragCursorGet(ctx, &raw_cursor) == VALKEYMODULE_OK) {
      cursor = static_cast<uint64_t>(raw_cursor);
    }
  }

  if (cursor == 0 && ValkeyModule_DefragAlloc) {
    if (void* np = ValkeyModule_DefragAlloc(ctx, bm)) {
      *value = np;
      bm = static_cast<RoaringBitmap*>(np);
    }
  }

  bool done = bm->DefragStep(&DefragAllocCallback, can_yield ? &DefragShouldStopCallback : nullptr, ctx, &cursor);
  if (!done) {
    if (can_yield && ValkeyModule_DefragCursorSet(ctx, static_cast<unsigned long>(cursor)) == VALKEYMODULE_OK) {
      return 1;  // Yielded within time budget; Redis will resume with saved cursor.
    }
    // Non-cursor mode: finish remaining work synchronously.
    bm->DefragStep(&DefragAllocCallback, nullptr, ctx, &cursor);
  }
  return 0;
}

}  // namespace gemini_bitmap
