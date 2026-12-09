#include "graph_type.h"

#include <cstring>
#include <string>

#include "graph_codec.h"
#include "graph_store.h"

namespace gemini_graph {

RedisModuleType* GraphModuleType = nullptr;

GraphModuleConfig& GetGraphConfig() {
  static GraphModuleConfig cfg;
  return cfg;
}

GraphModuleMetrics& GetGraphMetrics() {
  static GraphModuleMetrics metrics;
  return metrics;
}

namespace {

bool HasIoError(RedisModuleIO* rdb) { return RedisModule_IsIOError && RedisModule_IsIOError(rdb) != 0; }

}  // namespace

void RdbSaveGraph(RedisModuleIO* rdb, void* value) {
  GetGraphMetrics().rdb_saves.fetch_add(1, std::memory_order_relaxed);
  const auto* g = static_cast<const Graph*>(value);
  std::string encoded;
  EncodeGraph(*g, &encoded);
  RedisModule_SaveStringBuffer(rdb, encoded.data(), encoded.size());
}

void* RdbLoadGraph(RedisModuleIO* rdb, int encver) {
  if (encver != kGraphRdbEncVer) {
    return nullptr;
  }
  size_t len = 0;
  char* buf = RedisModule_LoadStringBuffer(rdb, &len);
  if (!buf || HasIoError(rdb)) {
    if (buf) RedisModule_Free(buf);
    return nullptr;
  }

  void* raw = RMAlloc(sizeof(Graph));
  if (!raw) {
    RedisModule_Free(buf);
    return nullptr;
  }
  auto* g = new (raw) Graph();
  GraphErr err = DecodeGraph(std::string_view(buf, len), g);
  RedisModule_Free(buf);

  if (err != GraphErr::kOk) {
    g->~Graph();
    RMFree(g);
    return nullptr;
  }

  GetGraphMetrics().rdb_loads.fetch_add(1, std::memory_order_relaxed);
  return g;
}

void AofRewriteGraph(RedisModuleIO* aof, RedisModuleString* key, void* value) {
  GetGraphMetrics().aof_rewrites.fetch_add(1, std::memory_order_relaxed);
  const auto* g = static_cast<const Graph*>(value);
  std::string encoded;
  EncodeGraph(*g, &encoded);
  auto chunks = SplitIntoChunks(encoded, kDefaultAofChunkSize);
  uint64_t total = chunks.size();
  for (uint64_t idx = 0; idx < total; ++idx) {
    RedisModule_EmitAOF(aof, "G.LOADCHUNK", "sllb", key, static_cast<long long>(idx), static_cast<long long>(total),
                        chunks[static_cast<size_t>(idx)].data(), chunks[static_cast<size_t>(idx)].size());
  }
}

void FreeGraph(void* value) {
  if (!value) return;
  auto* g = static_cast<Graph*>(value);
  g->~Graph();
  RMFree(g);
}

size_t GraphMemUsage2(RedisModuleKeyOptCtx* /*ctx*/, const void* value, size_t /*sample_size*/) {
  if (!value) return 0;
  return static_cast<const Graph*>(value)->MemoryUsage();
}

void DigestGraph(RedisModuleDigest* md, void* value) {
  if (!value) return;
  const auto* g = static_cast<const Graph*>(value);
  uint8_t digest[16];
  ComputeCanonicalDigest(*g, digest);
  RedisModule_DigestAddStringBuffer(md, reinterpret_cast<const char*>(digest), sizeof(digest));
  RedisModule_DigestEndSequence(md);
}

void* CopyGraph2(RedisModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return nullptr;
  return static_cast<const Graph*>(value)->Clone();
}

size_t FreeEffortGraph2(RedisModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return 1;
  const auto* g = static_cast<const Graph*>(value);
  return static_cast<size_t>(g->NodeCount() + g->EdgeCount() + 1);
}

int DefragGraph(RedisModuleDefragCtx* /*ctx*/, RedisModuleString* /*key*/, void** /*value*/) {
  // Graph owns STL hash tables with internal pointers; avoid raw DefragAlloc relocation.
  return 0;
}

}  // namespace gemini_graph
