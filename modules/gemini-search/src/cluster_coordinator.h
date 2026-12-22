#pragma once

#include "cluster_codec.h"
#include "cluster_merger.h"
#include "cluster_topology.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct IndexEntry;

namespace gemini_search {

// Registers Phase 67+ RPC handlers (DDL, Schema Sync, Search Phase 1, Fetch Docs) on ClusterManager.
void RegisterClusterCoordinatorHandlers();
// Called under the server lock, like prepare/commit and schema sync.
bool HasDdlReservation();

// Executes a DDL command across all healthy remote master shards + local Coordinator
// using prepare followed by a commit or abort decision.
// Caller must have already pre-validated arguments on the main thread.
int ExecuteClusterDdl(ValkeyModuleCtx* ctx, RpcOpCode opcode, const std::string& cmd_name,
                      const std::vector<std::string>& args, bool reply_integer);

// Checks if any healthy peer advertises a higher schema_epoch and asynchronously
// pulls full Schema metadata via kRpcSchemaSyncReq/Resp.
void TriggerSchemaSyncIfNeeded(ValkeyModuleCtx* ctx);

struct SlotSkipMembersFetchResult {
  bool ok = false;
  std::vector<RpcSkipSyncUpstream> upstreams;
  std::vector<RpcSlotSkipIndexMembers> members;
};

// Synchronously fetches SKIPINITIALSCAN index membership for a specific ASM job_name from a source peer
// (or locally when source_peer.is_myself) using cursor pagination (4 MiB per page).
SlotSkipMembersFetchResult FetchSlotSkipMembersFromPeerSync(
    const ShardNodeInfo& source_peer,
    const std::string& job_name,
    const std::vector<std::pair<uint16_t, uint16_t>>& slot_ranges,
    int64_t timeout_ms);

// Sends fire-and-forget slot-scoped ACK to source node after target has durably applied or
// advanced past skip members for slot_ranges.
void SendSlotSkipMembersAckAsync(const std::string& target_node_id, const std::string& job_name,
                                 const std::vector<std::pair<uint16_t, uint16_t>>& slot_ranges);

// Plan for Phase 68 FT.SEARCH Query-Then-Fetch Scatter-Gather execution.
struct ClusterSearchPlan {
  RpcSearchPhase1Request phase1_req;
  RpcFetchDocsRequest fetch_template;
  bool is_knn = false;
  size_t knn_k = 0;
  std::string knn_score_alias;
  bool has_limit = false;
  size_t limit_offset = 0;
  size_t limit_count = 0;
  bool withscores = false;
  bool explainscore = false;
  std::string scorer_name = "BM25";
  bool withsortkeys = false;
  bool has_sortby = false;
  bool withpayloads = false;
  bool nocontent = false;
  int64_t timeout_ms = 5000;
};

// Executes FT.SEARCH across all healthy Master shards using Query-Then-Fetch:
//   Phase 1: Scatter metadata-only query (local SearchExecutor + remote kRpcSearchPhase1)
//   Merge:   M-way heap merge + doc_id dedup + LIMIT slice
//   Phase 2: Targeted Fetch of winning doc_ids only (skipped for LIMIT 0 0 / NOCONTENT)
int ExecuteClusterSearch(ValkeyModuleCtx* ctx, ClusterSearchPlan plan);

// Phase 69: Plan for FT.HYBRID global Scatter-Gather + RRF/LINEAR fusion
struct ClusterHybridPlan {
  RpcHybridPhase1Request phase1_req;
  RpcFetchDocsRequest fetch_template;
  HybridConfig hcfg;
  bool has_limit = false;
  size_t limit_offset = 0;
  size_t limit_count = 0;
  bool count_only = false;
  bool withscores = false;
  bool explainscore = false;
  bool withpayloads = false;
  bool nocontent = false;
  int64_t timeout_ms = 5000;
};

int ExecuteClusterHybrid(ValkeyModuleCtx* ctx, ClusterHybridPlan plan);

// Phase 69: Cluster FT.INFO aggregation across all healthy master shards
int ExecuteClusterInfo(ValkeyModuleCtx* ctx, const std::string& index_name);

// Phase 69: Cluster FT.TAGVALS global union/dedup across all healthy master shards
int ExecuteClusterTagVals(ValkeyModuleCtx* ctx, const std::string& index_name,
                          const std::string& field_name);

// Phase 69: Cluster FT.SPELLCHECK global known-term union & suggestion score aggregation
int ExecuteClusterSpellCheck(ValkeyModuleCtx* ctx, RpcSpellCheckRequest req);

// Phase 69: Cluster FT.SUG* transparent forwarding to slot-owning Master
struct ClusterSuggestPlan {
  std::string cmd_name;
  std::vector<std::string> args;
  std::string dict_name;
  bool is_write = false;
  bool sugget_withscores = false;
  bool sugget_withpayloads = false;
};

int ExecuteClusterSuggest(ValkeyModuleCtx* ctx, ClusterSuggestPlan plan);

// Phase 69: Cluster FT.PROFILE <idx> SEARCH ... with Coordinator + per-shard timing breakdown
struct ClusterProfileSearchPlan {
  size_t knn_k = 0;
  RpcSearchPhase1Request phase1_req;
  bool has_limit = false;
  size_t limit_offset = 0;
  size_t limit_count = 0;
  double parse_time_us = 0.0;
  int64_t timeout_ms = 5000;
};

int ExecuteClusterProfileSearch(ValkeyModuleCtx* ctx, ClusterProfileSearchPlan plan);

// Cluster FT.PROFILE <idx> AGGREGATE ... with Coordinator + per-shard timing breakdown
struct ClusterProfileAggPlan {
  RpcAggMapRequest map_req;
  AggListFields list_fields;
  std::vector<PipelineStage> reduce_stages;
  bool is_knn = false;
  size_t knn_k = 0;
  double parse_time_us = 0.0;
  int64_t timeout_ms = 5000;
};

int ExecuteClusterProfileAggregate(ValkeyModuleCtx* ctx, ClusterProfileAggPlan plan);

// Phase 70: Distributed FT.AGGREGATE Map-Reduce + Coordinator-hosted cursors
struct ClusterAggPlan {
  std::weak_ptr<IndexEntry> cursor_owner;
  RpcAggMapRequest map_req;
  AggListFields list_fields;
  std::vector<PipelineStage> reduce_stages;
  bool is_knn = false;
  size_t knn_k = 0;
  bool with_cursor = false;
  size_t cursor_count = 1000;
  int64_t cursor_max_idle_ms = 300000;
  int64_t timeout_ms = 5000;
};

int ExecuteClusterAggregate(ValkeyModuleCtx* ctx, ClusterAggPlan plan);

// Phase 70: Cluster FT.CURSOR cross-node READ/DEL forwarding
int ExecuteClusterCursor(ValkeyModuleCtx* ctx, RpcCursorRequest req);

}  // namespace gemini_search
