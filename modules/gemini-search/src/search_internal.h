#pragma once

#include "cluster_codec.h"
#include "hybrid_fusion.h"
#include "search_commands.h"
#include "search_executor.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Document attributes stay strings in both protocols. Use a round-trip
// representation so the attribute and the numeric score agree for small RRFs.
inline std::string HybridScoreString(double score) {
  char buf[64];
  const auto result = std::to_chars(buf, buf + sizeof(buf), score, std::chars_format::general);
  return std::string(buf, result.ptr);
}

// RESP3 puts scores in the result map. RESP2 carries a score next to the id
// only for NOCONTENT, otherwise the existing document fields carry it.
template <class Options>
inline long HybridRowWidth(const Options& opts) {
  return 1 + (opts.withscores && opts.nocontent) + opts.withpayloads + !opts.nocontent;
}

template <class Options>
inline void ReplyHybridHit(ValkeyModuleCtx* ctx, const Options& opts, std::string_view id, double score, bool resp3) {
  if (resp3) {
    ValkeyModule_ReplyWithMap(ctx, 1 + opts.withscores + opts.withpayloads + !opts.nocontent);
    ValkeyModule_ReplyWithSimpleString(ctx, "id");
  }
  ValkeyModule_ReplyWithStringBuffer(ctx, id.data(), id.size());
  if (opts.withscores && (resp3 || opts.nocontent)) {
    if (resp3) ValkeyModule_ReplyWithSimpleString(ctx, "score");
    ValkeyModule_ReplyWithDouble(ctx, score);
  }
}

void ReplyAggFieldValue(ValkeyModuleCtx* ctx, std::string_view value, bool is_list);

// A computed distance participates in RETURN and AS just like a stored
// field. It replaces the missing-field placeholder produced by a fetch.
template <class Options>
inline std::string DistanceOutputName(const Options& opts, const std::string& name) {
  if (!opts.has_return) return name;
  if (std::find(opts.return_fields.begin(), opts.return_fields.end(), name) ==
      opts.return_fields.end()) return {};
  for (const auto& [field, alias] : opts.return_aliases) {
    if (field == name) return alias;
  }
  return name;
}

inline void ProjectDistance(std::vector<std::pair<std::string, std::string>>& fields,
                            const std::string& name, float distance,
                            bool explain, const std::string& scorer) {
  if (name.empty()) return;
  std::erase_if(fields, [&](const auto& kv) {
    return kv.first == name || (explain && kv.first == "__score_explanation");
  });
  auto value = std::to_string(distance);
  if (explain) fields.insert(fields.begin(), {"__score_explanation", scorer + "(score=" + value + ")"});
  fields.insert(fields.begin(), {name, std::move(value)});
}

struct AggCursorOptions {
  const std::string& index_name;
  std::shared_ptr<IndexEntry> owner;
  size_t count;
  int64_t max_idle_ms;
  bool cluster;
};

int ReplyAggregateCursor(ValkeyModuleCtx* ctx, const AggCursorOptions& opts,
                         const std::vector<gemini_search::AggRow>& rows, gemini_search::AggListFields lists);
int ReplyAggregateRows(ValkeyModuleCtx* ctx, const std::vector<gemini_search::AggRow>& rows,
                       const gemini_search::AggListFields& lists, const std::vector<std::string>& order);

struct AggCursor {
  gemini_search::AggListFields list_fields;
  std::string index_name;
  gemini_search::RmVector<gemini_search::RmStringMap<gemini_search::RmString>> rows;
  size_t pos = 0;
  size_t batch_size = 1000;
  int64_t last_access_ms = 0;
  int64_t max_idle_ms = 300000;
};

constexpr size_t kMaxCursorsPerIndex = 128;

// Global state accessors (defined in search_state.cc)
std::unordered_map<std::string, std::shared_ptr<IndexEntry>>& GetIndices();
std::shared_mutex& GetIndicesMutex();
std::shared_mutex& GetAliasesMutex();
std::shared_mutex& GetConfigMutex();
std::shared_mutex& GetTermDictsMutex();

// Caller holds the index read lock. Keep the dictionary snapshot owned by
// the request and bind its address only during parsing or evaluation.
inline std::optional<std::unordered_set<std::string>> CopyDictionaryLocked(const IndexEntry& entry) {
  if (entry.spec.custom_dict.empty()) return std::nullopt;
  std::shared_lock lock(GetTermDictsMutex());
  auto it = GetTermDicts().find(entry.spec.custom_dict);
  if (it == GetTermDicts().end()) return std::nullopt;
  return it->second.Terms();
}

std::mutex& GetCursorsMutex();

// Thread-blocked handles require exactly one UnblockClient even after a
// disconnect. Removing the registration transfers that duty to the winner.
// A late worker may still hold the old address after Redis reuses it, so
// completion must match both the handle and its original context.
template <typename CtxT>
struct BlockedClientRegistry {
  std::mutex mu;
  std::unordered_map<ValkeyModuleBlockedClient*, std::shared_ptr<CtxT>> active;

  void Register(ValkeyModuleBlockedClient* bc, const std::shared_ptr<CtxT>& ctx) {
    if (!bc) return;
    std::lock_guard<std::mutex> lk(mu);
    active[bc] = ctx;
  }

  bool Unblock(const std::shared_ptr<CtxT>& ctx, ValkeyModuleBlockedClient* bc) {
    if (!bc) return false;
    std::lock_guard<std::mutex> lk(mu);
    auto it = active.find(bc);
    if (it == active.end() || it->second != ctx) {
      return false;
    }
    active.erase(it);
    auto* holder = new std::shared_ptr<CtxT>(ctx);
    ValkeyModule_UnblockClient(bc, holder);
    return true;
  }

  void OnDisconnect(ValkeyModuleBlockedClient* bc) {
    std::shared_ptr<CtxT> ctx;
    {
      std::lock_guard<std::mutex> lk(mu);
      auto it = active.find(bc);
      if (it != active.end()) {
        ctx = std::move(it->second);
        active.erase(it);
      }
    }
    if (ctx) {
      {
        std::lock_guard<std::mutex> lk(ctx->mu);
        ctx->cancelled = true;
        ctx->bc = nullptr;
      }
      // Disconnect owns the registration. Workers retain their shared
      // contexts and need no reply holder for the disconnected client.
      ValkeyModule_UnblockClient(bc, nullptr);
    }
  }
};

// Overflow-safe saturating deadline helper (returns INT64_MAX on overflow).
inline int64_t SaturatingAddMs(int64_t base_ms, int64_t delta_ms) {
  if (delta_ms <= 0) return base_ms;
  if (base_ms > INT64_MAX - delta_ms) return INT64_MAX;
  return base_ms + delta_ms;
}

// Unfiltered KNN that excludes logically expired docs when the index has expiring docs.
inline std::vector<KnnResult> KnnQueryUnfilteredLive(
    const VectorIndexBase& vidx, const DocumentStore& doc_store,
    const float* query, size_t k, size_t ef_runtime, size_t oversample) {
  if (doc_store.HasExpiringDocs()) {
    int64_t now_ms = DocumentStore::CurrentEpochMs();
    if (doc_store.HasAnyExpired(now_ms)) {
      auto live = doc_store.NonExpiredIds(now_ms);
      return vidx.KnnQueryFiltered(query, k, live, ef_runtime, oversample);
    }
  }
  return vidx.KnnQueryEf(query, k, ef_runtime, oversample);
}

// A worker must use the entry whose schema decoded its arguments. A DROP
// followed by CREATE can reuse the same name while a query is queued.
inline bool IsCurrentIndex(const std::string& name, const std::shared_ptr<IndexEntry>& expected) {
  std::shared_lock<std::shared_mutex> lock(GetIndicesMutex());
  auto it = GetIndices().find(name);
  return it != GetIndices().end() && it->second == expected;
}

struct ParsedQuery;
struct QueryOptions;
namespace gemini_search {
struct ClusterAggPlanBase;
}
void PrepareClusterAggregate(gemini_search::ClusterAggPlanBase& plan, const std::string& name, const std::string& query,
                             const std::vector<gemini_search::PipelineStage>& stages, const ParsedQuery& parsed,
                             const std::unordered_map<std::string, std::string>& params, const QueryOptions& opts,
                             int64_t timeout_ms);
const char* DecodeKnnQuery(const IndexSpec& spec, const ParsedQuery& parsed,
                           const std::unordered_map<std::string, std::string>& params,
                           std::vector<float>& qvec);
std::vector<KnnResult> RunKnnQuery(
    const IndexEntry& entry, const ParsedQuery& parsed, const QueryOptions& qopts,
    const std::unordered_map<std::string, std::string>& params,
    const std::vector<float>& qvec, std::string& error, const std::vector<std::string>* inkeys = nullptr);

// Reconstructs FT.CREATE / FT.ALTER field arguments from IndexSpec/FieldSpec (for SchemaSync & AOF).
void AppendFieldSpecArgs(const FieldSpec& f, std::vector<std::string>& out);
std::vector<std::string> BuildFtCreateArgs(const IndexSpec& spec);
// Async PQ training lifecycle (SearchExecutor worker -> main-thread commit timer)
void SetPqAsyncTrainingEnabled(bool enabled);
enum class PqLoadMode { kIdle, kRestore, kReplayAof };
void SetPqLoadMode(PqLoadMode mode);
void SetPqReplica(bool replica);
void PushPqLoadingSuppress();
void PopPqLoadingSuppress();
struct ScopedPqLoadingSuppress {
  ScopedPqLoadingSuppress() { PushPqLoadingSuppress(); }
  ~ScopedPqLoadingSuppress() { PopPqLoadingSuppress(); }
  ScopedPqLoadingSuppress(const ScopedPqLoadingSuppress&) = delete;
  ScopedPqLoadingSuppress& operator=(const ScopedPqLoadingSuppress&) = delete;
};
void MaybeDispatchPqTrainLocked(IndexEntry& entry, const std::string& field_name, VectorIndexBase& vidx);
bool HasPendingPqTrainWork();
void DrainCompletedPqTrainJobs(ValkeyModuleCtx* ctx);
bool ReplayPqBook(const std::string& name, uint64_t instance_id, const std::string& field_name, std::string_view book);
void ArmPqTrainCommitTimerIfNeeded(ValkeyModuleCtx* ctx);
void TriggerPendingPqTrainsForIndex(ValkeyModuleCtx* ctx, IndexEntry& entry);
void TriggerPendingPqTrainsAfterLoading(ValkeyModuleCtx* ctx);
SearchExecutor& GetSearchExecutor();
std::unordered_map<uint64_t, AggCursor>& GetCursors();
uint64_t NextCursorId();
std::string ResolveAlias(const std::string& name);
int64_t NowMs();

inline bool IsResp3Client(ValkeyModuleCtx* ctx) {
  return ctx && (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_RESP3) != 0;
}

inline void ReplyWithMapOrArray(ValkeyModuleCtx* ctx, long num_pairs) {
  if (IsResp3Client(ctx)) {
    ValkeyModule_ReplyWithMap(ctx, num_pairs);
  } else {
    ValkeyModule_ReplyWithArray(ctx, num_pairs * 2);
  }
}

inline std::string ExplainHybridScore(const HybridConfig& cfg, const HybridHit& h) {
  if (cfg.method == FusionMethod::kRrf) {
    return "RRF(k=" + std::to_string(cfg.rrf_k) + ",text_rank=" + std::to_string(h.text_rank) +
           ",vec_rank=" + std::to_string(h.vector_rank) + ")";
  }
  return "LINEAR(alpha=" + std::to_string(cfg.alpha) + ",text_score=" + std::to_string(h.text_score) +
         ",vec_dist=" + std::to_string(h.vector_distance) + ")";
}

struct FetchedHybridRow {
  // Fetched results always have an attribute list, even when no fields were found.
  static constexpr bool empty_array = false;
  HybridHit hit;
  bool has_payload = false;
  std::string payload;
  std::vector<std::pair<std::string, std::string>> fields;
};

// Project a borrowed row while the caller holds the index lock, or read an
// owned worker/shard row. The projection is consumed before the next row.
template <class Options, class Row, class Project>
inline int ReplyHybridRows(ValkeyModuleCtx* ctx, const Options& opts, const HybridConfig& cfg, long long total,
                           const std::vector<Row>& rows, Project project) {
  const bool resp3 = IsResp3Client(ctx);
  const long count = static_cast<long>(rows.size());
  if (resp3) {
    ValkeyModule_ReplyWithMap(ctx, 3);
    ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
    ValkeyModule_ReplyWithLongLong(ctx, total);
    ValkeyModule_ReplyWithSimpleString(ctx, "results");
    ValkeyModule_ReplyWithArray(ctx, count);
  } else {
    ValkeyModule_ReplyWithArray(ctx, 1 + count * HybridRowWidth(opts));
    ValkeyModule_ReplyWithLongLong(ctx, total);
  }
  for (const auto& source : rows) {
    const auto& row = project(source);
    const auto& hit = row.hit;
    ReplyHybridHit(ctx, opts, hit.doc_id, hit.score, resp3);
    if (opts.withpayloads) {
      if (resp3) ValkeyModule_ReplyWithSimpleString(ctx, "payload");
      if (row.has_payload) {
        ValkeyModule_ReplyWithStringBuffer(ctx, row.payload.data(), row.payload.size());
      } else {
        ValkeyModule_ReplyWithNull(ctx);
      }
    }
    if (opts.nocontent) continue;
    if (resp3) ValkeyModule_ReplyWithSimpleString(ctx, "extra_attributes");
    if (row.empty_array) {
      ValkeyModule_ReplyWithEmptyArray(ctx);
      continue;
    }
    const long extra = opts.withscores ? (opts.explainscore ? 2 : 1) : 0;
    ReplyWithMapOrArray(ctx, static_cast<long>(row.fields.size()) + extra);
    if (opts.withscores) {
      ValkeyModule_ReplyWithCString(ctx, "__hybrid_score");
      ValkeyModule_ReplyWithCString(ctx, HybridScoreString(hit.score).c_str());
      if (opts.explainscore) {
        ValkeyModule_ReplyWithCString(ctx, "__score_explanation");
        ValkeyModule_ReplyWithCString(ctx, ExplainHybridScore(cfg, hit).c_str());
      }
    }
    for (const auto& [k, v] : row.fields) {
      ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
      ValkeyModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
    }
  }
  if (resp3) {
    ValkeyModule_ReplyWithSimpleString(ctx, "warning");
    ValkeyModule_ReplyWithArray(ctx, 0);
  }
  return VALKEYMODULE_OK;
}

template <class Options, class Row>
inline int ReplyFetchedHybrid(ValkeyModuleCtx* ctx, const Options& opts, const HybridConfig& cfg, long long total,
                              const std::vector<Row>& rows) {
  return ReplyHybridRows(ctx, opts, cfg, total, rows, [](const Row& row) -> const Row& { return row; });
}

void TouchIndex(const IndexEntry& entry);
void SyncCachedConfigLocked();
int GetDefaultDialect();
std::string GetDefaultScorerName();
size_t GetMaxExpansions();
size_t GetMinStemLen();
size_t GetMaxSearchResults();
size_t GetAsyncMinDocs();
size_t GetBgIndexMinKeys();
size_t GetBgIndexBatchKeys();
uint64_t GetBgIndexTickMs();
bool GetClusterEnabledConfig();
int GetClusterRpcPortOffset();
long long GetQueryTimeoutMs(bool scatter);
uint64_t GetClusterQueryTimeoutMs();
size_t GetClusterMaxScatterLimit();
bool GetClusterBm25Dfs();
size_t GetClusterAggMaxGroups();
uint64_t NextIndexGeneration();
bool IsOnTimeoutReturn();
int ReplyQueryError(ValkeyModuleCtx* ctx, const char* error);
uint64_t GetTotalCursorsCreated();
uint64_t GetTotalCursorsExpired();
void PurgeExpiredCursors(int64_t now_ms);
void RemoveIndexCursors(const std::string& name);
void PurgeExpiredCursorsLocked(int64_t now_ms);

// Shared argument & indexing helpers (defined in search_state.cc)
bool TryParseDouble(const std::string& s, double& out);
std::string_view ArgView(ValkeyModuleString* s);
std::string ArgStr(ValkeyModuleString* s);
bool MatchArg(std::string_view arg, const char* target);
void RemoveDocFromIndices(IndexEntry& entry, const std::string& doc_id);
void AddDocToIndices(IndexEntry& entry, const std::string& doc_id,
                     const std::unordered_map<std::string, std::string>& fields);
void AddDocToIndicesSkippingExistingHnsw(
    IndexEntry& entry, const std::string& doc_id,
    const std::unordered_map<std::string, std::string>& fields);
bool PassesIndexFilter(const IndexSpec& spec,
                       const std::unordered_map<std::string, std::string>& fields);

// Local DDL validation & execution helpers (shared by standalone, Coordinator, and Shard RPC)
bool ParseCreateSpec(const std::vector<std::string>& args, IndexSpec& out_spec,
                     std::string& err_out);
bool ApplyLocalCreate(ValkeyModuleCtx* ctx, const std::vector<std::string>& args,
                      bool is_cluster_mode, std::string& err_out, uint64_t instance_id = 0);
bool ApplyLocalDropIndex(ValkeyModuleCtx* ctx, const std::vector<std::string>& args,
                         bool is_cluster_mode, bool idempotent_missing, std::string& err_out);
bool ParseAlterFields(const IndexSpec& spec, const std::vector<std::string>& args,
                      std::vector<FieldSpec>& out_fields, std::string& err_out);
bool ApplyLocalAlter(ValkeyModuleCtx* ctx, const std::vector<std::string>& args,
                     std::string& err_out);
bool ApplyLocalAliasAdd(const std::vector<std::string>& args, std::string& err_out);
bool ApplyLocalAliasDel(const std::vector<std::string>& args, bool idempotent_missing,
                        std::string& err_out);
bool ApplyLocalAliasUpdate(const std::vector<std::string>& args, std::string& err_out);
bool ApplyLocalSynUpdate(const std::vector<std::string>& args, std::string& err_out);
bool ApplyLocalDictAdd(const std::vector<std::string>& args, int64_t& out_added,
                       std::string& err_out);
bool ApplyLocalDictDel(const std::vector<std::string>& args, int64_t& out_removed,
                       std::string& err_out);
bool ApplyLocalDdlCommand(ValkeyModuleCtx* ctx, const std::string& cmd_name,
                          const std::vector<std::string>& args, bool is_cluster_mode,
                          bool is_rollback, int64_t& out_int_reply, std::string& err_out,
                          uint64_t schema_epoch = 0);
void ReplicateDdlCommand(ValkeyModuleCtx* ctx, const std::string& cmd_name,
                         const std::vector<std::string>& args);

// Keyspace & server event helpers (defined in search_keyspace.cc)
void ScanExistingKeys(ValkeyModuleCtx* ctx, IndexEntry& entry);
void ScanExistingKeysPreservingHnsw(ValkeyModuleCtx* ctx, IndexEntry& entry);
void StartOrRunInitialScan(ValkeyModuleCtx* ctx, IndexEntry& entry);
void StopBackgroundIndexing(ValkeyModuleCtx* ctx, const std::string& index_name);
void StopAllBackgroundIndexing(ValkeyModuleCtx* ctx);
void IndexHashKey(ValkeyModuleCtx* ctx, IndexEntry& entry, const std::string& key_name);
void RefreshIndexMembers(ValkeyModuleCtx* ctx, IndexEntry& entry);
void IndexJsonKey(ValkeyModuleCtx* ctx, IndexEntry& entry, const std::string& key_name);
int OnKeyspaceEvent(ValkeyModuleCtx* ctx, int type, const char* event, ValkeyModuleString* key);
void OnFlushDbEvent(ValkeyModuleCtx* ctx, ValkeyModuleEvent eid, uint64_t subevent, void* data);
void OnSwapDbEvent(ValkeyModuleCtx* ctx, ValkeyModuleEvent eid, uint64_t subevent, void* data);
void OnLoadingEvent(ValkeyModuleCtx* ctx, ValkeyModuleEvent eid, uint64_t subevent, void* data);
void OnReplicationRoleChanged(ValkeyModuleCtx* ctx, ValkeyModuleEvent eid, uint64_t subevent, void* data);
void OnAtomicSlotMigrationEvent(ValkeyModuleCtx* ctx, ValkeyModuleEvent eid, uint64_t subevent, void* data);
// Durable ASM SKIPINITIALSCAN sync state shared between search_keyspace.cc and search_rdb.cc
struct SkipIndexRef {
  std::string name;
  uint64_t instance_id = 0;

  bool operator==(const SkipIndexRef& o) const {
    return instance_id == o.instance_id && name == o.name;
  }
  bool operator<(const SkipIndexRef& o) const {
    if (name != o.name) return name < o.name;
    return instance_id < o.instance_id;
  }
};

struct SkipMemberEntry {
  std::string index_name;
  uint64_t instance_id = 0;
  std::string doc_id;

  bool operator==(const SkipMemberEntry& o) const {
    return instance_id == o.instance_id && index_name == o.index_name && doc_id == o.doc_id;
  }
  bool operator<(const SkipMemberEntry& o) const {
    if (index_name != o.index_name) return index_name < o.index_name;
    if (instance_id != o.instance_id) return instance_id < o.instance_id;
    return doc_id < o.doc_id;
  }
};

struct PersistedPendingSkipJob {
  // Unique local job key (original IMPORT_COMPLETED job_name on this node).
  std::string job_name;
  // Canonical disjoint slot ranges owned by this pending job.
  std::vector<std::pair<uint16_t, uint16_t>> slot_ranges;
  // Remaining unresolved upstream (job_name, source_node_id, slot_ranges) dependencies.
  std::vector<gemini_search::RpcSkipSyncUpstream> upstreams;
  // Target SKIPINITIALSCAN index instances active when IMPORT_COMPLETED ran.
  std::vector<SkipIndexRef> target_indices;
  std::unordered_set<std::string> deferred_keys;
  // Members already collected from intermediate/partial hops (sorted & deduplicated).
  std::vector<SkipMemberEntry> pre_collected_members;
  // Runtime-only pinned IndexEntry instances keyed by (name, instance_id).
  std::map<SkipIndexRef, std::weak_ptr<IndexEntry>> pinned_entries;
  // True only when IMPORT_COMPLETED could not identify the source node at import time;
  // distinguishes "unconfirmed empty upstreams" from "all remaining slots already resolved".
  bool source_unknown = false;
  int attempts = 0;
};

struct PersistedExportSkipSnapshot {
  int64_t created_ms = 0;
  // Remaining un-acknowledged canonical disjoint slot ranges.
  std::vector<std::pair<uint16_t, uint16_t>> slot_ranges;
  // Zero or more unresolved upstream dependencies with exact intersecting slot ranges.
  std::vector<gemini_search::RpcSkipSyncUpstream> upstreams;
  // Sorted (index_name, instance_id, doc_id) entries for deterministic cursor pagination.
  std::vector<SkipMemberEntry> entries;
};

std::vector<std::pair<uint16_t, uint16_t>> NormalizeSlotRanges(
    std::vector<std::pair<uint16_t, uint16_t>> ranges);
std::vector<std::pair<uint16_t, uint16_t>> UnionSlotRanges(
    const std::vector<std::pair<uint16_t, uint16_t>>& a,
    const std::vector<std::pair<uint16_t, uint16_t>>& b);
std::vector<std::pair<uint16_t, uint16_t>> IntersectSlotRanges(
    const std::vector<std::pair<uint16_t, uint16_t>>& a,
    const std::vector<std::pair<uint16_t, uint16_t>>& b);
std::vector<std::pair<uint16_t, uint16_t>> SubtractSlotRanges(
    const std::vector<std::pair<uint16_t, uint16_t>>& a,
    const std::vector<std::pair<uint16_t, uint16_t>>& b);
bool SlotInRanges(uint16_t slot, const std::vector<std::pair<uint16_t, uint16_t>>& ranges);
bool SlotRangesOverlap(const std::vector<std::pair<uint16_t, uint16_t>>& a,
                       const std::vector<std::pair<uint16_t, uint16_t>>& b);

std::mutex& GetAsmSkipSyncMutex();
std::unordered_map<std::string, PersistedPendingSkipJob>& GetPersistedPendingSkipJobs();
std::unordered_map<std::string, PersistedExportSkipSnapshot>& GetPersistedExportSkipSnapshots();
std::array<std::atomic<uint16_t>, 16384>& GetAsmSkipSyncIncompleteSlots();
void RecomputeAsmSkipSyncIncompleteSlotsLocked();

bool IsAsmSlotImportingByIndex(int slot);
bool IsAsmSlotImporting(std::string_view key, int* out_slot = nullptr);
bool IsAnyAssignedSlotSkipSyncPending(const std::vector<std::pair<uint16_t, uint16_t>>& assigned_slots);
bool IsIndexSkipSyncPendingForSlots(const std::string& index_name, uint64_t instance_id,
                                    const std::vector<std::pair<uint16_t, uint16_t>>& assigned_slots);
bool HasPendingSkipSyncForIndex(const std::string& index_name);
void OnSkipIndexDropped(ValkeyModuleCtx* ctx, const std::string& index_name, uint64_t instance_id);
void PersistAndReplicateSchemaEpoch(ValkeyModuleCtx* ctx, uint64_t epoch);
gemini_search::RpcSlotSkipMembersResponse CollectLocalSlotSkipMembers(
    const gemini_search::RpcSlotSkipMembersRequest& req);
void HandleLocalSlotSkipMembersAck(ValkeyModuleCtx* ctx, const std::string& job_name,
                                   const std::vector<std::pair<uint16_t, uint16_t>>& slot_ranges,
                                   const std::string& sender_node_id = {});
void EnsureSkipSyncRetryTimerArmed(ValkeyModuleCtx* ctx);
void PruneExpiredExportSkipSnapshots(int64_t now_ms);

// Aggregation cursor & profile helpers (defined in search_agg_cmds.cc)
bool ParseAggArgsForProfile(
    ValkeyModuleString** argv, int start_arg, int argc,
    std::vector<gemini_search::PipelineStage>& stages_out,
    std::unordered_map<std::string, std::string>& params_out,
    int& dialect_inout, long long& timeout_ms_out, bool& verbatim, std::string& error_out);
// Index management commands (search_index_cmds.cc)
int FtCreateCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtDropIndexCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtInfoCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtListCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtAddCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtDelCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtAlterCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtAliasAddCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtAliasDelCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtAliasUpdateCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtTagvalsCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);

// Query commands (search_query_cmds.cc)
int FtSearchCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtHybridCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtExplainCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtExplainCliCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtProfileCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);

// Lock-only shard search, doc fetch, DFS, hybrid & auxiliary helpers (no Redis GIL needed)
gemini_search::RpcSearchPhase1Response ExecuteLocalSearchPhase1(
    const gemini_search::RpcSearchPhase1Request& req);
gemini_search::RpcFetchDocsResponse ExecuteLocalFetchDocs(
    const gemini_search::RpcFetchDocsRequest& req);
gemini_search::RpcDfsTermStatsResponse ExecuteLocalDfsTermStats(
    const gemini_search::RpcDfsTermStatsRequest& req);
gemini_search::RpcHybridPhase1Response ExecuteLocalHybridPhase1(
    const gemini_search::RpcHybridPhase1Request& req);
gemini_search::RpcInfoStatsResponse ExecuteLocalInfoStats(
    const gemini_search::RpcInfoStatsRequest& req);
gemini_search::RpcTagValsResponse ExecuteLocalTagVals(
    const gemini_search::RpcTagValsRequest& req);
gemini_search::RpcSpellCheckResponse ExecuteLocalSpellCheck(
    const gemini_search::RpcSpellCheckRequest& req);
bool ApplyLocalSuggestCommand(ValkeyModuleCtx* ctx,
                              const std::string& cmd_name,
                              const std::vector<std::string>& args,
                              bool& out_mutated,
                              gemini_search::RpcSuggestResponse& resp);
bool RegisterSuggestDataType(ValkeyModuleCtx* ctx);
size_t GetLiveSuggestDictCount();
void ClearSuggestChunkStaging(int dbnum);
void ClearSuggestChunkStagingForSlotRanges(const ValkeyModuleSlotRange* ranges, uint32_t count);
int FtSugLoadCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtSugApplyCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtSkipSyncCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtSkipSyncSetCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtSkipPendingCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtSkipSnapCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtPqBookCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtIdxIdCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtEpochCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
gemini_search::RpcAggMapResponse ExecuteLocalAggMap(
    const gemini_search::RpcAggMapRequest& req);
gemini_search::RpcCursorResponse ExecuteLocalCursorOp(
    const gemini_search::RpcCursorRequest& req);

// Shared FT.INFO reply formatter (used by standalone and cluster FT.INFO)
void ReplyWithIndexInfo(
    ValkeyModuleCtx* ctx, const IndexEntry& entry, uint64_t num_docs, uint64_t num_terms,
    uint64_t inverted_bytes, uint64_t vector_bytes, bool bg_indexing, double percent_indexed,
    uint64_t cursor_idle, uint64_t cursor_created, uint64_t cursor_expired,
    const gemini_search::FieldFailures& failures,
    const std::vector<std::tuple<std::string, uint64_t, bool, double>>* cluster_shards = nullptr);

// Aggregation & cursor commands (search_agg_cmds.cc)
int FtAggregateCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtCursorCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);

// Auxiliary commands (search_aux_cmds.cc)
int FtSugAddCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtSugGetCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtSugDelCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtSugLenCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtDictAddCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtDictDelCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtDictDumpCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtSynUpdateCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtSynDumpCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtSpellCheckCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtConfigCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
int FtDebugCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);
