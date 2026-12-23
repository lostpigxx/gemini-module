#pragma once

#include <atomic>
#include <cstdint>

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#endif
extern "C" {
#include "valkeymodule.h"
}

namespace gemini_graph {

inline constexpr const char* kGraphTypeName = "GmGraph--";
inline constexpr int kGraphRdbEncVer = 1;

extern ValkeyModuleType* GraphModuleType;

struct GraphModuleConfig {
  std::atomic<uint32_t> max_depth{10};
  std::atomic<uint32_t> default_max_nodes{1000};
  std::atomic<uint32_t> default_max_edges{5000};
  std::atomic<uint32_t> default_ppr_max_iters{50};
};

struct GraphModuleMetrics {
  std::atomic<uint64_t> node_sets{0};
  std::atomic<uint64_t> edge_adds{0};
  std::atomic<uint64_t> edge_supersedes{0};
  std::atomic<uint64_t> neighbors_queries{0};
  std::atomic<uint64_t> subgraph_queries{0};
  std::atomic<uint64_t> shortest_path_queries{0};
  std::atomic<uint64_t> ppr_queries{0};
  std::atomic<uint64_t> loadchunks_executed{0};
  std::atomic<uint64_t> rdb_loads{0};
  std::atomic<uint64_t> rdb_saves{0};
  std::atomic<uint64_t> aof_rewrites{0};
};

GraphModuleConfig& GetGraphConfig();
GraphModuleMetrics& GetGraphMetrics();

void* RdbLoadGraph(ValkeyModuleIO* rdb, int encver);
void RdbSaveGraph(ValkeyModuleIO* rdb, void* value);
void AofRewriteGraph(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value);
void FreeGraph(void* value);
size_t GraphMemUsage2(ValkeyModuleKeyOptCtx* ctx, const void* value, size_t sample_size);
void DigestGraph(ValkeyModuleDigest* md, void* value);
void* CopyGraph2(ValkeyModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortGraph2(ValkeyModuleKeyOptCtx* ctx, const void* value);
int DefragGraph(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* key, void** value);

}  // namespace gemini_graph
