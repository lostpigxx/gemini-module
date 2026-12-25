#include "graph_type.h"

#include <cstring>
#include <string>

#include "graph_codec.h"
#include "graph_store.h"

namespace gemini_graph {

ValkeyModuleType* GraphModuleType = nullptr;

GraphModuleConfig& GetGraphConfig() {
  static GraphModuleConfig cfg;
  return cfg;
}

GraphModuleMetrics& GetGraphMetrics() {
  static GraphModuleMetrics metrics;
  return metrics;
}

namespace {

bool HasIoError(ValkeyModuleIO* rdb) { return ValkeyModule_IsIOError && ValkeyModule_IsIOError(rdb) != 0; }

void* DefragAllocCallback(void* ctx, void* ptr) {
  if (!ValkeyModule_DefragAlloc || !ptr) return nullptr;
  return ValkeyModule_DefragAlloc(static_cast<ValkeyModuleDefragCtx*>(ctx), ptr);
}

bool DefragShouldStopCallback(void* ctx) {
  if (!ValkeyModule_DefragShouldStop || !ctx) return false;
  return ValkeyModule_DefragShouldStop(static_cast<ValkeyModuleDefragCtx*>(ctx)) != 0;
}

}  // namespace

void RdbSaveGraph(ValkeyModuleIO* rdb, void* value) {
  GetGraphMetrics().rdb_saves.fetch_add(1, std::memory_order_relaxed);
  const auto* g = static_cast<const Graph*>(value);
  std::string encoded;
  EncodeGraph(*g, &encoded);
  ValkeyModule_SaveStringBuffer(rdb, encoded.data(), encoded.size());
}

void* RdbLoadGraph(ValkeyModuleIO* rdb, int encver) {
  if (encver != kGraphRdbEncVer) {
    return nullptr;
  }
  size_t len = 0;
  char* buf = ValkeyModule_LoadStringBuffer(rdb, &len);
  if (!buf || HasIoError(rdb)) {
    if (buf) ValkeyModule_Free(buf);
    return nullptr;
  }

  void* raw = RMAlloc(sizeof(Graph));
  if (!raw) {
    ValkeyModule_Free(buf);
    return nullptr;
  }
  auto* g = new (raw) Graph();
  GraphErr err = DecodeGraph(std::string_view(buf, len), g);
  ValkeyModule_Free(buf);

  if (err != GraphErr::kOk) {
    g->~Graph();
    RMFree(g);
    return nullptr;
  }

  GetGraphMetrics().rdb_loads.fetch_add(1, std::memory_order_relaxed);
  return g;
}

void AofRewriteGraph(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value) {
  GetGraphMetrics().aof_rewrites.fetch_add(1, std::memory_order_relaxed);
  const auto* g = static_cast<const Graph*>(value);
  std::string encoded;
  EncodeGraph(*g, &encoded);
  auto chunks = SplitIntoChunks(encoded, kDefaultAofChunkSize);
  uint64_t total = chunks.size();
  for (uint64_t idx = 0; idx < total; ++idx) {
    ValkeyModule_EmitAOF(aof, "G.LOADCHUNK", "sllb", key, static_cast<long long>(idx), static_cast<long long>(total),
                        chunks[static_cast<size_t>(idx)].data(), chunks[static_cast<size_t>(idx)].size());
  }
}

void FreeGraph(void* value) {
  if (!value) return;
  auto* g = static_cast<Graph*>(value);
  g->~Graph();
  RMFree(g);
}

size_t GraphMemUsage2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value, size_t /*sample_size*/) {
  if (!value) return 0;
  return static_cast<const Graph*>(value)->MemoryUsage();
}

void DigestGraph(ValkeyModuleDigest* md, void* value) {
  if (!value) return;
  const auto* g = static_cast<const Graph*>(value);
  uint8_t digest[16];
  ComputeCanonicalDigest(*g, digest);
  ValkeyModule_DigestAddStringBuffer(md, reinterpret_cast<const char*>(digest), sizeof(digest));
  ValkeyModule_DigestEndSequence(md);
}

void* CopyGraph2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return nullptr;
  return static_cast<const Graph*>(value)->Clone();
}

size_t FreeEffortGraph2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return 1;
  const auto* g = static_cast<const Graph*>(value);
  return static_cast<size_t>(g->NodeCount() + g->EdgeCount() + 1);
}

int DefragGraph(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* /*key*/, void** value) {
  if (!value || !*value || !ValkeyModule_DefragAlloc) return 0;
  auto* g = static_cast<Graph*>(*value);

  uint64_t cursor = 0;
  const bool can_yield = (ctx && ValkeyModule_DefragShouldStop && ValkeyModule_DefragCursorGet &&
                          ValkeyModule_DefragCursorSet);
  if (can_yield) {
    unsigned long raw_cursor = 0;
    if (ValkeyModule_DefragCursorGet(ctx, &raw_cursor) == VALKEYMODULE_OK) {
      cursor = static_cast<uint64_t>(raw_cursor);
    }
  }

  if (cursor == 0) {
    if (void* np = ValkeyModule_DefragAlloc(ctx, g)) {
      g = static_cast<Graph*>(np);
      *value = g;
    }
  }

  bool done = g->DefragStep(&DefragAllocCallback, can_yield ? &DefragShouldStopCallback : nullptr, ctx, &cursor);
  if (!done) {
    if (can_yield && ValkeyModule_DefragCursorSet(ctx, static_cast<unsigned long>(cursor)) == VALKEYMODULE_OK) {
      return 1;
    }
    g->DefragStep(&DefragAllocCallback, nullptr, ctx, &cursor);
  }
  return 0;
}

}  // namespace gemini_graph
