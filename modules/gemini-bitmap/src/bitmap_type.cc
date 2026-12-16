#include "bitmap_type.h"

#include <cstring>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "bitmap_codec.h"
#include "bitmap_ops.h"
#include "rm_alloc.h"
#include "roaring_bitmap.h"

namespace gemini_bitmap {

RedisModuleType* BitmapModuleType = nullptr;

BitmapModuleConfig& GetBitmapConfig() {
  static BitmapModuleConfig cfg;
  return cfg;
}

BitmapModuleMetrics& GetBitmapMetrics() {
  static BitmapModuleMetrics metrics;
  return metrics;
}

namespace {

bool HasIoError(RedisModuleIO* rdb) {
  return RedisModule_IsIOError && RedisModule_IsIOError(rdb) != 0;
}

void SaveContainerRdb(RedisModuleIO* rdb, const Container& c) {
  RedisModule_SaveUnsigned(rdb, static_cast<uint64_t>(c.type));
  switch (c.type) {
    case ContainerType::kArray: {
      const auto* ac = c.AsArray();
      RedisModule_SaveUnsigned(rdb, ac->size);
      RedisModule_SaveStringBuffer(rdb, reinterpret_cast<const char*>(ac->data),
                                   static_cast<size_t>(ac->size) * sizeof(uint16_t));
      break;
    }
    case ContainerType::kBitset: {
      const auto* bc = c.AsBitset();
      RedisModule_SaveUnsigned(rdb, bc->card);
      RedisModule_SaveStringBuffer(rdb, reinterpret_cast<const char*>(bc->words), sizeof(bc->words));
      break;
    }
    case ContainerType::kRun: {
      const auto* rc = c.AsRun();
      RedisModule_SaveUnsigned(rdb, rc->n_runs);
      RedisModule_SaveStringBuffer(rdb, reinterpret_cast<const char*>(rc->runs),
                                   static_cast<size_t>(rc->n_runs) * sizeof(Run16));
      break;
    }
  }
}

bool LoadContainerRdb(RedisModuleIO* rdb, Container* out) {
  uint64_t tag = RedisModule_LoadUnsigned(rdb);
  if (HasIoError(rdb)) return false;

  if (tag == static_cast<uint64_t>(ContainerType::kArray)) {
    uint64_t count = RedisModule_LoadUnsigned(rdb);
    if (HasIoError(rdb) || count == 0 || count > kArrayMaxSize) return false;
    size_t blen = 0;
    char* buf = RedisModule_LoadStringBuffer(rdb, &blen);
    if (!buf || HasIoError(rdb) || blen != count * sizeof(uint16_t)) {
      if (buf) RedisModule_Free(buf);
      return false;
    }
    std::vector<uint16_t> vals(count);
    std::memcpy(vals.data(), buf, blen);
    RedisModule_Free(buf);
    for (size_t i = 1; i < vals.size(); i++) {
      if (vals[i] <= vals[i - 1]) return false;
    }
    *out = Container::MakeArrayFromSorted(vals.data(), static_cast<uint32_t>(count));
    return true;
  }

  if (tag == static_cast<uint64_t>(ContainerType::kBitset)) {
    uint64_t card = RedisModule_LoadUnsigned(rdb);
    if (HasIoError(rdb) || card == 0 || card > kContainerMaxCard) return false;
    size_t blen = 0;
    char* buf = RedisModule_LoadStringBuffer(rdb, &blen);
    if (!buf || HasIoError(rdb) || blen != kBitsetWords * sizeof(uint64_t)) {
      if (buf) RedisModule_Free(buf);
      return false;
    }
    uint64_t words[kBitsetWords];
    std::memcpy(words, buf, blen);
    RedisModule_Free(buf);
    uint32_t actual = BitsetPopcnt(words);
    if (actual != card) return false;
    *out = Container::MakeBitsetFromWords(words, actual);
    out->Normalize();
    return true;
  }

  if (tag == static_cast<uint64_t>(ContainerType::kRun)) {
    uint64_t n_runs = RedisModule_LoadUnsigned(rdb);
    if (HasIoError(rdb) || n_runs == 0 || n_runs > 32768) return false;
    size_t blen = 0;
    char* buf = RedisModule_LoadStringBuffer(rdb, &blen);
    if (!buf || HasIoError(rdb) || blen != n_runs * sizeof(Run16)) {
      if (buf) RedisModule_Free(buf);
      return false;
    }
    std::vector<Run16> runs(n_runs);
    std::memcpy(runs.data(), buf, blen);
    RedisModule_Free(buf);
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

void SaveShardRdb(RedisModuleIO* rdb, uint32_t high32, const Roaring32& shard) {
  RedisModule_SaveUnsigned(rdb, high32);
  RedisModule_SaveUnsigned(rdb, shard.NumContainers());
  for (uint32_t i = 0; i < shard.NumContainers(); i++) {
    RedisModule_SaveUnsigned(rdb, shard.KeyAt(i));
    SaveContainerRdb(rdb, shard.ContainerAt(i));
  }
}

void DigestShard(RedisModuleDigest* digest, uint32_t high32, const Roaring32& shard) {
  RedisModule_DigestAddLongLong(digest, static_cast<long long>(high32));
  RedisModule_DigestAddLongLong(digest, static_cast<long long>(shard.NumContainers()));
  std::vector<uint16_t> buf;
  for (uint32_t i = 0; i < shard.NumContainers(); i++) {
    const Container& c = shard.ContainerAt(i);
    uint32_t cc = c.Cardinality();
    RedisModule_DigestAddLongLong(digest, static_cast<long long>(shard.KeyAt(i)));
    RedisModule_DigestAddLongLong(digest, static_cast<long long>(cc));
    buf.resize(cc);
    ContainerToSortedArray(c, buf.data());
    RedisModule_DigestAddStringBuffer(digest, reinterpret_cast<const char*>(buf.data()),
                                      buf.size() * sizeof(uint16_t));
  }
}

void* DefragAllocCallback(void* ctx, void* ptr) {
  if (!RedisModule_DefragAlloc || !ptr) return nullptr;
  return RedisModule_DefragAlloc(static_cast<RedisModuleDefragCtx*>(ctx), ptr);
}

bool DefragShouldStopCallback(void* ctx) {
  if (!RedisModule_DefragShouldStop || !ctx) return false;
  return RedisModule_DefragShouldStop(static_cast<RedisModuleDefragCtx*>(ctx)) != 0;
}

}  // namespace

void RdbSaveBitmap(RedisModuleIO* rdb, void* value) {
  GetBitmapMetrics().rdb_keys_saved_in_process.fetch_add(1, std::memory_order_relaxed);
  const auto* bm = static_cast<const RoaringBitmap*>(value);
  uint64_t num_shards = (bm->LowShard().Empty() ? 0ULL : 1ULL) + bm->HighShardCount();
  RedisModule_SaveUnsigned(rdb, num_shards);
  if (!bm->LowShard().Empty()) {
    SaveShardRdb(rdb, 0, bm->LowShard());
  }
  for (uint32_t i = 0; i < bm->HighShardCount(); i++) {
    SaveShardRdb(rdb, bm->HighShardAt(i).high32, *bm->HighShardAt(i).shard);
  }
}

void* RdbLoadBitmap(RedisModuleIO* rdb, int encver) {
  if (encver != kBitmapRdbEncVer) {
    if (RedisModule_LogIOError) {
      RedisModule_LogIOError(rdb, "warning", "Unsupported GeminiBitmap RDB version %d", encver);
    }
    return nullptr;
  }

  uint64_t num_shards = RedisModule_LoadUnsigned(rdb);
  if (HasIoError(rdb) || num_shards == 0 || num_shards > (1ULL << 32)) return nullptr;

  void* mem = RMAlloc(sizeof(RoaringBitmap));
  auto* bm = new (mem) RoaringBitmap();

  uint32_t prev_high = 0;
  for (uint64_t s = 0; s < num_shards; s++) {
    uint64_t high64 = RedisModule_LoadUnsigned(rdb);
    uint64_t n_containers = RedisModule_LoadUnsigned(rdb);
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
      uint64_t key64 = RedisModule_LoadUnsigned(rdb);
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

void AofRewriteBitmap(RedisModuleIO* aof, RedisModuleString* key, void* value) {
  GetBitmapMetrics().aof_keys_rewritten_in_process.fetch_add(1, std::memory_order_relaxed);
  const auto* bm = static_cast<const RoaringBitmap*>(value);
  size_t chunk_bytes = GetBitmapConfig().aof_chunk_bytes.load(std::memory_order_relaxed);
  struct AofEmitCtx {
    RedisModuleIO* aof;
    RedisModuleString* key;
  } emit_ctx{aof, key};
  EncodeBitmapChunksStream(
      *bm, chunk_bytes,
      [](const char* data, size_t len, void* ud) {
        auto* c = static_cast<AofEmitCtx*>(ud);
        RedisModule_EmitAOF(c->aof, "RB.LOADCHUNK", "sb", c->key, data, len);
      },
      &emit_ctx);
}

void FreeBitmap(void* value) {
  DestroyBitmap(static_cast<RoaringBitmap*>(value));
}

size_t BitmapMemUsage2(RedisModuleKeyOptCtx* /*ctx*/, const void* value, size_t /*sample_size*/) {
  if (!value) return 0;
  return static_cast<const RoaringBitmap*>(value)->MemoryUsage(true);
}

void DigestBitmap(RedisModuleDigest* digest, void* value) {
  const auto* bm = static_cast<const RoaringBitmap*>(value);
  uint64_t num_shards = (bm->LowShard().Empty() ? 0ULL : 1ULL) + bm->HighShardCount();
  RedisModule_DigestAddLongLong(digest, static_cast<long long>(num_shards));
  if (!bm->LowShard().Empty()) {
    DigestShard(digest, 0, bm->LowShard());
  }
  for (uint32_t i = 0; i < bm->HighShardCount(); i++) {
    DigestShard(digest, bm->HighShardAt(i).high32, *bm->HighShardAt(i).shard);
  }
  RedisModule_DigestEndSequence(digest);
}

void* CopyBitmap2(RedisModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return nullptr;
  return static_cast<const RoaringBitmap*>(value)->Clone();
}

size_t FreeEffortBitmap2(RedisModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return 1;
  return static_cast<const RoaringBitmap*>(value)->FreeEffort();
}

int DefragBitmap(RedisModuleDefragCtx* ctx, RedisModuleString* /*key*/, void** value) {
  if (!value || !*value) return 0;
  auto* bm = static_cast<RoaringBitmap*>(*value);

  uint64_t cursor = 0;
  const bool can_yield = (ctx != nullptr && sizeof(unsigned long) >= 8 &&
                          RedisModule_DefragShouldStop && RedisModule_DefragCursorGet &&
                          RedisModule_DefragCursorSet);
  if (can_yield) {
    unsigned long raw_cursor = 0;
    if (RedisModule_DefragCursorGet(ctx, &raw_cursor) == REDISMODULE_OK) {
      cursor = static_cast<uint64_t>(raw_cursor);
    }
  }

  if (cursor == 0 && RedisModule_DefragAlloc) {
    if (void* np = RedisModule_DefragAlloc(ctx, bm)) {
      *value = np;
      bm = static_cast<RoaringBitmap*>(np);
    }
  }

  bool done = bm->DefragStep(&DefragAllocCallback, can_yield ? &DefragShouldStopCallback : nullptr, ctx, &cursor);
  if (!done) {
    if (can_yield && RedisModule_DefragCursorSet(ctx, static_cast<unsigned long>(cursor)) == REDISMODULE_OK) {
      return 1;  // Yielded within time budget; Redis will resume with saved cursor.
    }
    // Non-cursor mode: finish remaining work synchronously.
    bm->DefragStep(&DefragAllocCallback, nullptr, ctx, &cursor);
  }
  return 0;
}

}  // namespace gemini_bitmap
