#include "cluster_coordinator.h"
#include "search_internal.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <ctime>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace gemini_search {

namespace {

struct DdlPeerEndpoint {
  std::string node_id;
  std::string ip;
  int rpc_port = 0;
};

struct ClusterDdlContext {
  ValkeyModuleBlockedClient* bc = nullptr;
  RpcOpCode opcode = RpcOpCode::kRpcDdlCreate;
  RpcDdlRequest req;
  std::vector<DdlPeerEndpoint> peers;
  bool reply_integer = false;
  int64_t int_reply = 0;
  std::mutex mu;
  size_t pending = 0;
  bool cancelled = false;
  std::string failure;
  uint64_t highest_epoch = 0;
};

BlockedClientRegistry<ClusterDdlContext> g_active_ddls;

std::atomic<bool> g_schema_sync_in_flight{false};
std::atomic<int64_t> g_last_schema_sync_ms{0};
constexpr int64_t kSchemaSyncRetryCooldownMs = 500;

// TIMEOUT 0 disables query evaluation deadlines. Keep a finite transport
// timeout so an unreachable peer cannot retain a blocked client indefinitely.
int64_t RpcBudget(int64_t query_ms) {
  return query_ms > 0 ? query_ms : static_cast<int64_t>(GetClusterQueryTimeoutMs());
}

bool ContainsTimeoutPhrase(const std::string& msg) {
  std::string lower;
  lower.reserve(msg.size());
  for (unsigned char c : msg) lower.push_back(static_cast<char>(std::tolower(c)));
  return lower.find("timeout") != std::string::npos ||
         lower.find("timed out") != std::string::npos ||
         lower.find("unavailable") != std::string::npos ||
         lower.find("server busy") != std::string::npos;
}

bool IsTransientRpcFailure(RpcStatus status, uint16_t flags, const std::string& err_msg) {
  if (status != RpcStatus::kOk) {
    return status == RpcStatus::kTimeout || status == RpcStatus::kDisconnected ||
           status == RpcStatus::kConnectFailed || status == RpcStatus::kShutdown;
  }
  if ((flags & kRpcFlagError) != 0) {
    return ContainsTimeoutPhrase(err_msg);
  }
  return false;
}

bool IsTransientAppError(const std::string& err_msg) {
  return ContainsTimeoutPhrase(err_msg);
}

bool FieldSpecsEqual(const FieldSpec& a, const FieldSpec& b) {
  if (a.name != b.name || a.type != b.type || a.nostem != b.nostem ||
      a.json_path != b.json_path || a.sortable != b.sortable || a.noindex != b.noindex ||
      a.weight != b.weight || a.phonetic != b.phonetic || a.tag_separator != b.tag_separator ||
      a.case_sensitive != b.case_sensitive || a.geoshape_coord != b.geoshape_coord ||
      a.index_missing != b.index_missing || a.index_empty != b.index_empty) {
    return false;
  }
  if (a.type == FieldType::kVector) {
    const auto& va = a.vector_params;
    const auto& vb = b.vector_params;
    if (va.algorithm != vb.algorithm || va.dim != vb.dim || va.metric != vb.metric ||
        va.m != vb.m || va.ef_construction != vb.ef_construction || va.data_type != vb.data_type ||
        va.quantization != vb.quantization || va.rerank != vb.rerank ||
        va.bq_oversample != vb.bq_oversample) {
      return false;
    }
  }
  return true;
}

// Returns true iff `target` is identical to `cur` or a pure FT.ALTER (only new fields appended).
bool IsAppendOnlyAlterSpec(const IndexSpec& cur, const IndexSpec& target) {
  if (cur.instance_id != target.instance_id ||
      cur.source_type != target.source_type || cur.prefixes != target.prefixes ||
      cur.language != target.language || cur.has_custom_stopwords != target.has_custom_stopwords ||
      cur.custom_stopwords != target.custom_stopwords || cur.nofreqs != target.nofreqs ||
      cur.nooffsets != target.nooffsets || cur.nohl != target.nohl ||
      cur.temporary_ttl != target.temporary_ttl || cur.filter_expr != target.filter_expr ||
      cur.skip_initial_scan != target.skip_initial_scan ||
      cur.language_field != target.language_field || cur.custom_dict != target.custom_dict) {
    return false;
  }
  if (target.fields.size() < cur.fields.size()) return false;
  for (const auto& cf : cur.fields) {
    const FieldSpec* tf = target.FindField(cf.name);
    if (!tf || !FieldSpecsEqual(cf, *tf)) return false;
  }
  return true;
}

// Every access to the pending reservation and schema runs under the Redis
// server lock (command callback or DetachedCtxGuard). Preparation never
// changes the schema, consumes an epoch, or propagates a write.
RpcDdlRequest reservation;
// Peers retain their prepared state for one additional decision RPC window.
// Keep the original deadline in the request as part of the transaction identity.
int64_t reservation_until = 0;
uint64_t next_transaction = 0;

RpcSchemaSyncResponse ReadSchemaSnapshot() {
  auto& mgr = ClusterManager::Instance();
  RpcSchemaSyncResponse resp;
  resp.schema_epoch = mgr.GetSchemaEpoch();

  {
    std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
    std::vector<std::string> names;
    names.reserve(GetIndices().size());
    for (const auto& [name, ptr] : GetIndices()) {
      if (ptr) names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    resp.indices.reserve(names.size());
    for (const auto& name : names) {
      const auto& entry = *GetIndices().at(name);
      std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
      SchemaIndexSnapshot snap;
      snap.spec = entry.spec;
      snap.synonyms = entry.synonyms.Dump();
      resp.indices.push_back(std::move(snap));
    }
  }

  {
    std::shared_lock<std::shared_mutex> alk(GetAliasesMutex());
    for (const auto& [alias, target] : GetAliases()) {
      resp.aliases.emplace_back(alias, target);
    }
  }
  std::sort(resp.aliases.begin(), resp.aliases.end());

  {
    std::shared_lock<std::shared_mutex> dlk(GetTermDictsMutex());
    for (const auto& [dname, tdict] : GetTermDicts()) {
      resp.term_dicts.emplace_back(dname, tdict.Dump());
    }
  }
  std::sort(resp.term_dicts.begin(), resp.term_dicts.end());
  return resp;
}

uint64_t SchemaDigest(RpcSchemaSyncResponse& snapshot) {
  const auto epoch = snapshot.schema_epoch;
  snapshot.schema_epoch = 0;
  std::string bytes;
  EncodeSchemaSyncResponse(snapshot, bytes);
  snapshot.schema_epoch = epoch;
  uint64_t hash = 14695981039346656037ULL;
  for (unsigned char c : bytes) hash = (hash ^ c) * 1099511628211ULL;
  return hash ? hash : 1;
}

uint64_t CurrentSchemaDigest() {
  auto snapshot = ReadSchemaSnapshot();
  return SchemaDigest(snapshot);
}

bool DdlReserved() {
  if (reservation.transaction && reservation_until <= ValkeyModule_Milliseconds()) reservation = {};
  return reservation.transaction != 0;
}

bool OwnsReservation(const RpcDdlRequest& req) {
  return reservation.transaction == req.transaction && reservation.coordinator_node_id == req.coordinator_node_id &&
         req.transaction && reservation.deadline_ms == req.deadline_ms && reservation.cmd_name == req.cmd_name &&
         reservation.args == req.args && reservation.schema_digest == req.schema_digest;
}

bool ApplyDdlPhase(ValkeyModuleCtx* ctx, const RpcDdlRequest& req, int64_t& reply, std::string& err) {
  auto& mgr = ClusterManager::Instance();
  if (req.flags == kDdlAbort) {
    if (OwnsReservation(req)) reservation = {};
    return true;
  }
  if (!req.transaction || !mgr.IsClusterEnabled() ||
      (req.flags == kDdlPrepare && req.deadline_ms <= ValkeyModule_Milliseconds())) {
    err = "expired or unsupported DDL request, or cluster execution disabled";
    return false;
  }
  if (req.flags == kDdlPrepare) {
    if (DdlReserved() && !OwnsReservation(req)) {
      err = "another DDL is in progress";
      return false;
    }
    if (CurrentSchemaDigest() != req.schema_digest) {
      err = "schema mismatch during prepare";
      return false;
    }
    if (MatchArg(req.cmd_name, "FT.DROPINDEX") && req.args.size() >= 2 &&
        MatchArg(req.args[1], "DD") && HasPendingSkipSyncForIndex(req.args[0])) {
      err = "ERR cannot execute FT.DROPINDEX DD while SKIPINITIALSCAN membership sync is pending";
      return false;
    }
    reservation = req;
    reservation_until = SaturatingAddMs(req.deadline_ms, GetClusterQueryTimeoutMs());
    return true;
  }
  if (req.flags != kDdlCommit || !DdlReserved() || !OwnsReservation(req) ||
      req.schema_epoch <= mgr.GetSchemaEpoch()) {
    err = "unprepared or stale DDL commit";
    return false;
  }
  reservation = {};
  if (CurrentSchemaDigest() != req.schema_digest || reservation_until <= ValkeyModule_Milliseconds()) {
    err = "schema changed or deadline elapsed during prepare";
    return false;
  }
  if (!ApplyLocalDdlCommand(ctx, req.cmd_name, req.args, true, false, reply, err, req.schema_epoch)) {
    return false;
  }
  ReplicateDdlCommand(ctx, req.cmd_name, req.args);
  if (MatchArg(req.cmd_name, "FT.CREATE") && !req.args.empty()) {
    ReplicateDdlCommand(ctx, "FT._IDXID", {req.args[0], std::to_string(req.schema_epoch)});
  }
  PersistAndReplicateSchemaEpoch(ctx, req.schema_epoch);
  return true;
}

int ClusterDdlReplyCallback(ValkeyModuleCtx* ctx, ValkeyModuleString**, int) {
  auto* holder = static_cast<std::shared_ptr<ClusterDdlContext>*>(ValkeyModule_GetBlockedClientPrivateData(ctx));
  if (!holder || !*holder) return ValkeyModule_ReplyWithError(ctx, "ERR internal cluster DDL state missing");
  auto& ddl = **holder;
  std::lock_guard<std::mutex> lock(ddl.mu);
  if (!ddl.failure.empty()) return ValkeyModule_ReplyWithError(ctx, ddl.failure.c_str());
  if (ddl.reply_integer) return ValkeyModule_ReplyWithLongLong(ctx, ddl.int_reply);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

int ClusterDdlTimeoutCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  return ValkeyModule_ReplyWithError(ctx, "ERR cluster DDL timed out");
}

void ClusterDdlFreePrivData(ValkeyModuleCtx* /*ctx*/, void* privdata) {
  auto* holder = static_cast<std::shared_ptr<ClusterDdlContext>*>(privdata);
  delete holder;
}

void ClusterDdlDisconnectCallback(ValkeyModuleCtx* /*ctx*/, ValkeyModuleBlockedClient* bc) {
  g_active_ddls.OnDisconnect(bc);
}

void HandleRemoteDdlRequest(const RpcFrame& req_frame, const std::string& /*peer_ip*/,
                            ClusterRpcServer::ResponseSender send_resp) {
  RpcDdlRequest req;
  if (!DecodeDdlRequest(req_frame.payload, req)) {
    RpcDdlResponse resp;
    resp.ok = false;
    resp.error_msg = "malformed DDL request payload";
    std::string out;
    EncodeDdlResponse(resp, out);
    send_resp(RpcOpCode::kRpcDdlResp, kRpcFlagNone, std::move(out));
    return;
  }

  // Offload GIL-requiring DDL execution to SearchExecutor so RPC I/O thread never blocks
  GetSearchExecutor().Submit(
      [req = std::move(req), send_resp = std::move(send_resp)]() mutable {
        auto& mgr = ClusterManager::Instance();
        RpcDdlResponse resp;
        if (mgr.IsShuttingDown()) {
          resp.ok = false;
          resp.error_msg = "node shutting down";
          std::string out;
          EncodeDdlResponse(resp, out);
          send_resp(RpcOpCode::kRpcDdlResp, kRpcFlagNone, std::move(out));
          return;
        }

        bool ok = false;
        int64_t int_reply = 0;
        std::string err;
        uint64_t cur_epoch = 0;
        {
          DetachedCtxGuard guard(mgr);
          if (!guard) {
            resp.ok = false;
            resp.error_msg = "detached context unavailable";
            std::string out;
            EncodeDdlResponse(resp, out);
            send_resp(RpcOpCode::kRpcDdlResp, kRpcFlagNone, std::move(out));
            return;
          }
          ValkeyModuleCtx* tctx = guard.get();
          ValkeyModule_SelectDb(tctx, 0);

          ok = ApplyDdlPhase(tctx, req, int_reply, err);
          cur_epoch = mgr.GetSchemaEpoch();
        }

        resp.ok = ok;
        resp.int_reply = int_reply;
        resp.applied_epoch = cur_epoch;
        resp.error_msg = std::move(err);

        std::string out;
        EncodeDdlResponse(resp, out);
        send_resp(RpcOpCode::kRpcDdlResp, kRpcFlagNone, std::move(out));
      });
}

void HandleSchemaSyncRequest(const RpcFrame& req_frame, const std::string& /*peer_ip*/,
                             ClusterRpcServer::ResponseSender send_resp) {
  RpcSchemaSyncRequest req;
  if (!DecodeSchemaSyncRequest(req_frame.payload, req)) {
    RpcErrorPayload err{400, "malformed SchemaSync request"};
    std::string out;
    EncodeErrorPayload(err, out);
    send_resp(RpcOpCode::kRpcSchemaSyncResp, kRpcFlagError, std::move(out));
    return;
  }

  GetSearchExecutor().Submit([req, send_resp = std::move(send_resp)]() mutable {
    auto& mgr = ClusterManager::Instance();
    if (mgr.IsShuttingDown()) {
      RpcErrorPayload err{503, "node shutting down"};
      std::string out;
      EncodeErrorPayload(err, out);
      send_resp(RpcOpCode::kRpcSchemaSyncResp, kRpcFlagError, std::move(out));
      return;
    }

    RpcSchemaSyncResponse resp;
    {
      DetachedCtxGuard guard(mgr);
      if (!guard) {
        RpcErrorPayload err{503, "detached context unavailable"};
        std::string out;
        EncodeErrorPayload(err, out);
        send_resp(RpcOpCode::kRpcSchemaSyncResp, kRpcFlagError, std::move(out));
        return;
      }
      resp = ReadSchemaSnapshot();
      if (req.local_schema_epoch == resp.schema_epoch && req.schema_digest == SchemaDigest(resp)) {
        send_resp(RpcOpCode::kRpcSchemaSyncResp, kRpcFlagNone, {});
        return;
      }
    }

    std::string encoded;
    EncodeSchemaSyncResponse(resp, encoded);
    send_resp(RpcOpCode::kRpcSchemaSyncResp, kRpcFlagNone, std::move(encoded));
  });
}

void ApplySchemaSyncSnapshot(RpcSchemaSyncResponse resp, const std::string& source) {
  auto& mgr = ClusterManager::Instance();
  if (mgr.IsShuttingDown()) {
    g_schema_sync_in_flight.store(false, std::memory_order_release);
    return;
  }

  DetachedCtxGuard guard(mgr);
  if (!guard) {
    g_schema_sync_in_flight.store(false, std::memory_order_release);
    return;
  }
  ValkeyModuleCtx* tctx = guard.get();
  ValkeyModule_SelectDb(tctx, 0);

  const auto epoch = mgr.GetSchemaEpoch();
  const bool repair = resp.schema_epoch == epoch && source < mgr.MyNodeId() &&
                      SchemaDigest(resp) != CurrentSchemaDigest();
  if (mgr.IsClusterEnabled() && !DdlReserved() && (resp.schema_epoch > epoch || repair)) {
    // 1. Sync term dictionaries first (indices may reference DICT) and replicate deltas
    std::vector<std::pair<std::string, std::vector<std::string>>> dict_dels;
    std::vector<std::pair<std::string, std::vector<std::string>>> dict_adds;
    {
      std::unique_lock<std::shared_mutex> dlk(GetTermDictsMutex());
      for (const auto& [dname, tdict] : GetTermDicts()) {
        auto old_terms = tdict.Dump();
        if (!old_terms.empty()) dict_dels.emplace_back(dname, std::move(old_terms));
      }
      GetTermDicts().clear();
      for (const auto& [dname, terms] : resp.term_dicts) {
        GetTermDicts()[dname].Add(terms);
        if (!terms.empty()) dict_adds.emplace_back(dname, terms);
      }
    }
    for (const auto& [dname, terms] : dict_dels) {
      std::vector<std::string> args;
      args.reserve(1 + terms.size());
      args.push_back(dname);
      args.insert(args.end(), terms.begin(), terms.end());
      ReplicateDdlCommand(tctx, "FT.DICTDEL", args);
    }
    for (const auto& [dname, terms] : dict_adds) {
      std::vector<std::string> args;
      args.reserve(1 + terms.size());
      args.push_back(dname);
      args.insert(args.end(), terms.begin(), terms.end());
      ReplicateDdlCommand(tctx, "FT.DICTADD", args);
    }

    // 2. Sync indices: drop stale ones, replace recreated/mismatched ones, alter or create others
    std::unordered_set<std::string> remote_names;
    remote_names.reserve(resp.indices.size());
    for (const auto& snap : resp.indices) {
      remote_names.insert(snap.spec.name);
    }

    std::vector<std::shared_ptr<IndexEntry>> to_scan;
    std::vector<std::pair<std::string, std::vector<std::string>>> ddl_to_replicate;
    std::vector<std::pair<std::string, uint64_t>> dropped_skip_indices;
    {
      std::unique_lock<std::shared_mutex> lk(GetIndicesMutex());
      for (auto it = GetIndices().begin(); it != GetIndices().end();) {
        if (remote_names.count(it->first) == 0) {
          if (it->second && it->second->spec.skip_initial_scan) {
            dropped_skip_indices.emplace_back(it->first, it->second->spec.instance_id);
          }
          StopBackgroundIndexing(tctx, it->first);
          ddl_to_replicate.emplace_back("FT.DROPINDEX", std::vector<std::string>{it->first});
          RemoveIndexCursors(it->first);
          it = GetIndices().erase(it);
        } else {
          ++it;
        }
      }

      for (auto& snap : resp.indices) {
        auto it = GetIndices().find(snap.spec.name);
        if (it == GetIndices().end()) {
          auto entry = std::make_shared<IndexEntry>();
          entry->spec = std::move(snap.spec);
          if (entry->spec.instance_id == 0) entry->spec.instance_id = NextIndexGeneration();
          entry->RefreshQuerySchema();
          for (const auto& [gid, terms] : snap.synonyms) {
            entry->synonyms.Update(gid, terms);
          }
          TouchIndex(*entry);
          ddl_to_replicate.emplace_back("FT.CREATE", BuildFtCreateArgs(entry->spec));
          ddl_to_replicate.emplace_back(
              "FT._IDXID", std::vector<std::string>{entry->spec.name,
                                                    std::to_string(entry->spec.instance_id)});
          for (const auto& [gid, terms] : snap.synonyms) {
            std::vector<std::string> sargs;
            sargs.reserve(2 + terms.size());
            sargs.push_back(entry->spec.name);
            sargs.push_back(gid);
            sargs.insert(sargs.end(), terms.begin(), terms.end());
            ddl_to_replicate.emplace_back("FT.SYNUPDATE", std::move(sargs));
          }
          GetIndices().emplace(entry->spec.name, entry);
          if (entry->spec.HasPrefixes() && !entry->spec.skip_initial_scan) {
            to_scan.push_back(entry);
          }
        } else {
          auto& cur_entry = *it->second;
          bool append_only = false;
          {
            std::shared_lock<std::shared_mutex> idx_lk(cur_entry.Mutex());
            append_only = IsAppendOnlyAlterSpec(cur_entry.spec, snap.spec);
          }
          if (!append_only) {
            // Index was dropped and recreated with a different schema or instance_id: replace cleanly!
            if (cur_entry.spec.skip_initial_scan) {
              dropped_skip_indices.emplace_back(cur_entry.spec.name, cur_entry.spec.instance_id);
            }
            StopBackgroundIndexing(tctx, snap.spec.name);
            ddl_to_replicate.emplace_back("FT.DROPINDEX", std::vector<std::string>{snap.spec.name});
            auto entry = std::make_shared<IndexEntry>();
            entry->spec = std::move(snap.spec);
            if (entry->spec.instance_id == 0) entry->spec.instance_id = NextIndexGeneration();
            entry->RefreshQuerySchema();
            for (const auto& [gid, terms] : snap.synonyms) {
              entry->synonyms.Update(gid, terms);
            }
            TouchIndex(*entry);
            ddl_to_replicate.emplace_back("FT.CREATE", BuildFtCreateArgs(entry->spec));
            ddl_to_replicate.emplace_back(
                "FT._IDXID", std::vector<std::string>{entry->spec.name,
                                                      std::to_string(entry->spec.instance_id)});
            for (const auto& [gid, terms] : snap.synonyms) {
              std::vector<std::string> sargs;
              sargs.reserve(2 + terms.size());
              sargs.push_back(entry->spec.name);
              sargs.push_back(gid);
              sargs.insert(sargs.end(), terms.begin(), terms.end());
              ddl_to_replicate.emplace_back("FT.SYNUPDATE", std::move(sargs));
            }
            RemoveIndexCursors(it->first);
            it->second = entry;
            if (entry->spec.HasPrefixes() && !entry->spec.skip_initial_scan) {
              to_scan.push_back(entry);
            }
          } else {
            std::unique_lock<std::shared_mutex> idx_lk(cur_entry.Mutex());
            std::vector<FieldSpec> added_fields;
            for (const auto& f : snap.spec.fields) {
              if (!cur_entry.spec.FindField(f.name)) {
                cur_entry.spec.fields.push_back(f);
                added_fields.push_back(f);
              }
            }
            if (!added_fields.empty()) {
              cur_entry.RefreshQuerySchema();
              std::vector<std::string> aargs = {cur_entry.spec.name, "SCHEMA", "ADD"};
              for (const auto& af : added_fields) {
                AppendFieldSpecArgs(af, aargs);
              }
              ddl_to_replicate.emplace_back("FT.ALTER", std::move(aargs));
            }
            std::unordered_map<std::string, std::vector<std::string>> prev_syns;
            for (const auto& [pgid, pterms] : cur_entry.synonyms.Dump()) {
              prev_syns[pgid] = pterms;
            }
            cur_entry.synonyms.Clear();
            for (const auto& [gid, terms] : snap.synonyms) {
              cur_entry.synonyms.Update(gid, terms);
              auto pit = prev_syns.find(gid);
              if (pit == prev_syns.end() || pit->second != terms) {
                std::vector<std::string> sargs;
                sargs.reserve(2 + terms.size());
                sargs.push_back(cur_entry.spec.name);
                sargs.push_back(gid);
                sargs.insert(sargs.end(), terms.begin(), terms.end());
                ddl_to_replicate.emplace_back("FT.SYNUPDATE", std::move(sargs));
              }
            }
            if (!added_fields.empty() && cur_entry.spec.HasPrefixes()) {
              to_scan.push_back(it->second);
            }
          }
        }
      }
    }

    for (const auto& [dname, did] : dropped_skip_indices) {
      OnSkipIndexDropped(tctx, dname, did);
    }

    for (const auto& [cmd, args] : ddl_to_replicate) {
      ReplicateDdlCommand(tctx, cmd, args);
    }

    // 3. Sync aliases (protected by GetAliasesMutex()) and replicate deltas
    std::vector<std::string> removed_aliases;
    std::vector<std::pair<std::string, std::string>> upserted_aliases;
    {
      std::unique_lock<std::shared_mutex> alk(GetAliasesMutex());
      std::unordered_set<std::string> new_alias_names;
      new_alias_names.reserve(resp.aliases.size());
      for (const auto& [alias, target] : resp.aliases) {
        new_alias_names.insert(alias);
      }
      for (const auto& [alias, target] : GetAliases()) {
        if (new_alias_names.count(alias) == 0) removed_aliases.push_back(alias);
      }
      for (const auto& [alias, target] : resp.aliases) {
        auto it = GetAliases().find(alias);
        if (it == GetAliases().end() || it->second != target) {
          upserted_aliases.emplace_back(alias, target);
        }
      }
      GetAliases().clear();
      for (const auto& [alias, target] : resp.aliases) {
        GetAliases()[alias] = target;
      }
    }
    for (const auto& alias : removed_aliases) {
      ReplicateDdlCommand(tctx, "FT.ALIASDEL", {alias});
    }
    for (const auto& [alias, target] : upserted_aliases) {
      ReplicateDdlCommand(tctx, "FT.ALIASUPDATE", {alias, target});
    }

    // 4. Advance local epoch and trigger Phase 64 background incremental scan for new indices
    PersistAndReplicateSchemaEpoch(tctx, resp.schema_epoch);

    for (const auto& entry : to_scan) {
      if (entry->spec.skip_initial_scan) RefreshIndexMembers(tctx, *entry);
      else StartOrRunInitialScan(tctx, *entry);
    }

    mgr.BroadcastHello(tctx, /*request_reply=*/false);
    ValkeyModule_Log(tctx, "notice",
                    "GeminiSearch cluster: synced schema to epoch %llu (%zu indices)",
                    static_cast<unsigned long long>(resp.schema_epoch), resp.indices.size());
  }

  g_schema_sync_in_flight.store(false, std::memory_order_release);
}

// ============================================================================
// Phase 68: FT.SEARCH Query-Then-Fetch Shard Handlers & Coordinator Machine
// ============================================================================

void HandleSearchPhase1Request(const RpcFrame& req_frame, const std::string& /*peer_ip*/,
                               ClusterRpcServer::ResponseSender send_resp) {
  RpcSearchPhase1Request req;
  if (!DecodeSearchPhase1Request(req_frame.payload, req)) {
    RpcSearchPhase1Response resp;
    resp.ok = false;
    resp.error_msg = "malformed SearchPhase1 request";
    std::string out;
    EncodeSearchPhase1Response(resp, out);
    send_resp(RpcOpCode::kRpcSearchPhase1Resp, kRpcFlagNone, std::move(out));
    return;
  }

  // Pure read-only offload on SearchExecutor: ZERO remote Redis main thread touch!
  GetSearchExecutor().Submit(
      [req = std::move(req), send_resp = std::move(send_resp)]() mutable {
        RpcSearchPhase1Response resp = ExecuteLocalSearchPhase1(req);
        std::string out;
        EncodeSearchPhase1Response(resp, out);
        send_resp(RpcOpCode::kRpcSearchPhase1Resp, kRpcFlagNone, std::move(out));
      });
}

void HandleFetchDocsRequest(const RpcFrame& req_frame, const std::string& /*peer_ip*/,
                            ClusterRpcServer::ResponseSender send_resp) {
  RpcFetchDocsRequest req;
  if (!DecodeFetchDocsRequest(req_frame.payload, req)) {
    RpcFetchDocsResponse resp;
    resp.ok = false;
    resp.error_msg = "malformed FetchDocs request";
    std::string out;
    EncodeFetchDocsResponse(resp, out);
    send_resp(RpcOpCode::kRpcFetchDocsResp, kRpcFlagNone, std::move(out));
    return;
  }

  // Pure read-only offload on SearchExecutor: ZERO remote Redis main thread touch!
  GetSearchExecutor().Submit(
      [req = std::move(req), send_resp = std::move(send_resp)]() mutable {
        RpcFetchDocsResponse resp = ExecuteLocalFetchDocs(req);
        std::string out;
        EncodeFetchDocsResponse(resp, out);
        send_resp(RpcOpCode::kRpcFetchDocsResp, kRpcFlagNone, std::move(out));
      });
}

struct SearchShardEndpoint {
  uint32_t shard_idx = 0;
  std::string node_id;
  std::string ip;
  int rpc_port = 0;
  bool is_myself = false;
  std::vector<std::pair<uint16_t, uint16_t>> assigned_slots;
};

constexpr int kMaxSlotMovedRetries = 16;

struct ClusterSearchFinalRow {
  std::string doc_id;
  double score = 0.0;
  std::string sort_str;
  bool has_yield_dist = false;
  double yield_dist = 0;
  bool fetched = false;
  bool has_payload = false;
  std::string payload;
  std::vector<std::pair<std::string, std::string>> fields;
};

struct ClusterSearchContext {
  ValkeyModuleBlockedClient* bc = nullptr;
  ClusterSearchPlan plan;
  std::vector<SearchShardEndpoint> shards;
  int64_t start_ms = 0;
  bool on_timeout_return = false;

  std::mutex mu;
  size_t phase0_pending = 0;
  size_t phase1_pending = 0;
  size_t phase2_pending = 0;
  bool cancelled = false;
  bool finished = false;
  std::string error_msg;

  // Phase 0 collected DFS term stats (optional)
  std::vector<std::vector<RpcFieldBm25Stats>> dfs_shard_stats;

  // Phase 1 collected slices
  bool saw_slot_moved = false;
  int slot_moved_retries = 0;
  std::vector<ShardPhase1Slice> slices;
  MergeSortMode sort_mode = MergeSortMode::kDocIdAsc;
  bool sort_mode_set = false;
  std::string score_alias;

  // Final reply data
  bool count_only = false;
  uint64_t global_total = 0;
  std::vector<ClusterSearchFinalRow> final_rows;
};

BlockedClientRegistry<ClusterSearchContext> g_active_searches;

void UnblockSearchClient(const std::shared_ptr<ClusterSearchContext>& sctx,
                         ValkeyModuleBlockedClient* bc) {
  g_active_searches.Unblock(sctx, bc);
}

int ClusterSearchReplyCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  auto* holder = static_cast<std::shared_ptr<ClusterSearchContext>*>(
      ValkeyModule_GetBlockedClientPrivateData(ctx));
  if (!holder || !(*holder)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR internal cluster search state missing");
  }
  auto& sctx = **holder;
  std::lock_guard<std::mutex> lk(sctx.mu);

  if (!sctx.error_msg.empty()) {
    return ValkeyModule_ReplyWithError(ctx, sctx.error_msg.c_str());
  }

  if (sctx.count_only) {
    if (IsResp3Client(ctx)) {
      ValkeyModule_ReplyWithMap(ctx, 3);
      ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sctx.global_total));
      ValkeyModule_ReplyWithSimpleString(ctx, "results");
      ValkeyModule_ReplyWithArray(ctx, 0);
      ValkeyModule_ReplyWithSimpleString(ctx, "warning");
      ValkeyModule_ReplyWithArray(ctx, 0);
    } else {
      ValkeyModule_ReplyWithArray(ctx, 1);
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sctx.global_total));
    }
    return VALKEYMODULE_OK;
  }

  const auto& plan = sctx.plan;
  long returned = static_cast<long>(sctx.final_rows.size());
  long long total_hits = static_cast<long long>(
      std::max<uint64_t>(sctx.global_total, sctx.final_rows.size()));

  if (plan.is_knn) {
    if (IsResp3Client(ctx)) {
      ValkeyModule_ReplyWithMap(ctx, 3);
      ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
      ValkeyModule_ReplyWithLongLong(ctx, total_hits);
      ValkeyModule_ReplyWithSimpleString(ctx, "results");
      ValkeyModule_ReplyWithArray(ctx, returned);
      for (const auto& row : sctx.final_rows) {
        long doc_pairs = 1 + (plan.withpayloads ? 1 : 0) + (plan.nocontent ? 0 : 1);
        ValkeyModule_ReplyWithMap(ctx, doc_pairs);
        ValkeyModule_ReplyWithSimpleString(ctx, "id");
        ValkeyModule_ReplyWithStringBuffer(ctx, row.doc_id.data(), row.doc_id.size());
        if (plan.withpayloads) {
          ValkeyModule_ReplyWithSimpleString(ctx, "payload");
          if (row.has_payload) {
            ValkeyModule_ReplyWithStringBuffer(ctx, row.payload.data(), row.payload.size());
          } else {
            ValkeyModule_ReplyWithNull(ctx);
          }
        }
        if (!plan.nocontent) {
          ValkeyModule_ReplyWithSimpleString(ctx, "extra_attributes");
          ValkeyModule_ReplyWithMap(ctx, static_cast<long>(row.fields.size()));
          for (const auto& [k, v] : row.fields) {
            ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
            ValkeyModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
          }
        }
      }
      ValkeyModule_ReplyWithSimpleString(ctx, "warning");
      ValkeyModule_ReplyWithArray(ctx, 0);
      return VALKEYMODULE_OK;
    }
    long mult = 1 + (plan.withpayloads ? 1 : 0) + (plan.nocontent ? 0 : 1);
    ValkeyModule_ReplyWithArray(ctx, 1 + returned * mult);
    ValkeyModule_ReplyWithLongLong(ctx, total_hits);
    for (const auto& row : sctx.final_rows) {
      ValkeyModule_ReplyWithStringBuffer(ctx, row.doc_id.data(), row.doc_id.size());
      if (plan.withpayloads) {
        if (row.has_payload) {
          ValkeyModule_ReplyWithStringBuffer(ctx, row.payload.data(), row.payload.size());
        } else {
          ValkeyModule_ReplyWithNull(ctx);
        }
      }
      if (!plan.nocontent) {
        ValkeyModule_ReplyWithArray(ctx, static_cast<long>(row.fields.size()) * 2);
        for (const auto& [k, v] : row.fields) {
          ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
          ValkeyModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
        }
      }
    }
    return VALKEYMODULE_OK;
  }

  bool emit_sortkey = !plan.withscores && plan.withsortkeys && plan.has_sortby;
  if (IsResp3Client(ctx)) {
    ValkeyModule_ReplyWithMap(ctx, 3);
    ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
    ValkeyModule_ReplyWithLongLong(ctx, total_hits);
    ValkeyModule_ReplyWithSimpleString(ctx, "results");
    ValkeyModule_ReplyWithArray(ctx, returned);
    for (const auto& row : sctx.final_rows) {
      long doc_pairs = 1 + (plan.withscores ? 1 : 0) + (emit_sortkey ? 1 : 0) +
                       (plan.withpayloads ? 1 : 0) + (plan.nocontent ? 0 : 1);
      ValkeyModule_ReplyWithMap(ctx, doc_pairs);
      ValkeyModule_ReplyWithSimpleString(ctx, "id");
      ValkeyModule_ReplyWithStringBuffer(ctx, row.doc_id.data(), row.doc_id.size());
      if (plan.withscores) {
        ValkeyModule_ReplyWithSimpleString(ctx, "score");
        ValkeyModule_ReplyWithDouble(ctx, row.score);
      }
      if (emit_sortkey) {
        ValkeyModule_ReplyWithSimpleString(ctx, "sortkey");
        ValkeyModule_ReplyWithStringBuffer(ctx, row.sort_str.data(), row.sort_str.size());
      }
      if (plan.withpayloads) {
        ValkeyModule_ReplyWithSimpleString(ctx, "payload");
        if (row.has_payload) {
          ValkeyModule_ReplyWithStringBuffer(ctx, row.payload.data(), row.payload.size());
        } else {
          ValkeyModule_ReplyWithNull(ctx);
        }
      }
      if (!plan.nocontent) {
        ValkeyModule_ReplyWithSimpleString(ctx, "extra_attributes");
        ValkeyModule_ReplyWithMap(ctx, static_cast<long>(row.fields.size()));
        for (const auto& [k, v] : row.fields) {
          ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
          ValkeyModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
        }
      }
    }
    ValkeyModule_ReplyWithSimpleString(ctx, "warning");
    ValkeyModule_ReplyWithArray(ctx, 0);
    return VALKEYMODULE_OK;
  }
  long mult = 1 + (plan.withscores ? 1 : 0) + (emit_sortkey ? 1 : 0) +
              (plan.withpayloads ? 1 : 0) + (plan.nocontent ? 0 : 1);
  ValkeyModule_ReplyWithArray(ctx, 1 + returned * mult);
  ValkeyModule_ReplyWithLongLong(ctx, total_hits);

  for (const auto& row : sctx.final_rows) {
    ValkeyModule_ReplyWithStringBuffer(ctx, row.doc_id.data(), row.doc_id.size());
    if (plan.withscores) {
      std::string score_str = std::to_string(row.score);
      if (plan.explainscore) {
        ValkeyModule_ReplyWithArray(ctx, 2);
        ValkeyModule_ReplyWithStringBuffer(ctx, score_str.data(), score_str.size());
        std::string expl = plan.scorer_name + "(score=" + score_str + ")";
        ValkeyModule_ReplyWithArray(ctx, 1);
        ValkeyModule_ReplyWithStringBuffer(ctx, expl.data(), expl.size());
      } else {
        ValkeyModule_ReplyWithStringBuffer(ctx, score_str.data(), score_str.size());
      }
    }
    if (emit_sortkey) {
      ValkeyModule_ReplyWithStringBuffer(ctx, row.sort_str.data(), row.sort_str.size());
    }
    if (plan.withpayloads) {
      if (row.has_payload) {
        ValkeyModule_ReplyWithStringBuffer(ctx, row.payload.data(), row.payload.size());
      } else {
        ValkeyModule_ReplyWithNull(ctx);
      }
    }
    if (!plan.nocontent) {
      ValkeyModule_ReplyWithArray(ctx, static_cast<long>(row.fields.size()) * 2);
      for (const auto& [k, v] : row.fields) {
        ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
        ValkeyModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
      }
    }
  }
  return VALKEYMODULE_OK;
}

int ClusterSearchTimeoutCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  if (IsOnTimeoutReturn()) {
    ValkeyModule_ReplyWithArray(ctx, 1);
    ValkeyModule_ReplyWithLongLong(ctx, 0);
    return VALKEYMODULE_OK;
  }
  return ValkeyModule_ReplyWithError(ctx, "ERR cluster search timed out");
}

void ClusterSearchFreePrivData(ValkeyModuleCtx* /*ctx*/, void* privdata) {
  auto* holder = static_cast<std::shared_ptr<ClusterSearchContext>*>(privdata);
  delete holder;
}

void ClusterSearchDisconnectCallback(ValkeyModuleCtx* /*ctx*/, ValkeyModuleBlockedClient* bc) {
  g_active_searches.OnDisconnect(bc);
}

void OnPhase2FetchDone(const std::shared_ptr<ClusterSearchContext>& sctx,
                       const std::vector<size_t>& winner_indices, const std::string& node_id,
                       bool ok, bool is_transient, const std::string& err,
                       RpcFetchDocsResponse&& resp) {
  ValkeyModuleBlockedClient* to_unblock = nullptr;
  {
    std::lock_guard<std::mutex> lk(sctx->mu);
    if (sctx->finished || sctx->cancelled) return;

    if (!ok || !resp.ok) {
      bool allow_partial =
          sctx->on_timeout_return && (ok ? IsTransientAppError(resp.error_msg) : is_transient);
      if (!allow_partial) {
        if (sctx->error_msg.empty()) {
          std::string reason = !ok ? err : resp.error_msg;
          sctx->error_msg = "ERR cluster shard fetch failed (" +
                            (node_id.size() > 8 ? node_id.substr(0, 8) : node_id) + "): " + reason;
        }
      } else {
        ClusterManager::Instance().RecordPartialResult();
      }
    } else {
      size_t n = std::min(winner_indices.size(), resp.docs.size());
      for (size_t i = 0; i < n; i++) {
        size_t wi = winner_indices[i];
        if (wi < sctx->final_rows.size()) {
          auto& dst = sctx->final_rows[wi];
          auto& src = resp.docs[i];
          if (src.found) {
            dst.fetched = true;
            dst.has_payload = src.has_payload;
            dst.payload = std::move(src.payload);
            dst.fields = std::move(src.fields);
            const auto& plan = sctx->plan;
            if (!plan.nocontent && (plan.is_knn || dst.has_yield_dist)) {
              const auto& name = sctx->score_alias.empty() ? plan.knn_score_alias : sctx->score_alias;
              ProjectDistance(dst.fields, DistanceOutputName(plan.fetch_template, name),
                              static_cast<float>(plan.is_knn ? dst.score : dst.yield_dist),
                              plan.explainscore, plan.scorer_name);
            }
          }
        }
      }
    }

    if (sctx->phase2_pending > 0) sctx->phase2_pending--;
    if (sctx->phase2_pending == 0 && !sctx->finished) {
      if (sctx->error_msg.empty()) {
        // Filter out docs missing on shard (deleted/migrated mid-query) or skipped on partial fetch
        sctx->final_rows.erase(
            std::remove_if(sctx->final_rows.begin(), sctx->final_rows.end(),
                           [](const ClusterSearchFinalRow& r) { return !r.fetched; }),
            sctx->final_rows.end());
      }
      sctx->finished = true;
      to_unblock = sctx->bc;
      sctx->bc = nullptr;
    }
  }
  UnblockSearchClient(sctx, to_unblock);
}

void DispatchSearchPhase2(const std::shared_ptr<ClusterSearchContext>& sctx,
                          std::unordered_map<uint32_t, std::vector<size_t>> fetch_plan) {
  auto& mgr = ClusterManager::Instance();
  int64_t elapsed = ClusterNowMs() - sctx->start_ms;
  int64_t rem_timeout = std::max<int64_t>(200, RpcBudget(sctx->plan.timeout_ms) - elapsed);

  for (auto& [sidx, winner_indices] : fetch_plan) {
    if (sidx >= sctx->shards.size()) {
      OnPhase2FetchDone(sctx, winner_indices, "unknown", false, false, "invalid shard index", {});
      continue;
    }
    const auto& ep = sctx->shards[sidx];
    RpcFetchDocsRequest freq = sctx->plan.fetch_template;
    freq.doc_ids.reserve(winner_indices.size());
    {
      std::lock_guard<std::mutex> lk(sctx->mu);
      for (size_t wi : winner_indices) {
        freq.doc_ids.push_back(sctx->final_rows[wi].doc_id);
      }
    }

    if (ep.is_myself) {
      GetSearchExecutor().Submit(
          [sctx, winner_indices = std::move(winner_indices), nid = ep.node_id,
           freq = std::move(freq)]() mutable {
            RpcFetchDocsResponse fresp = ExecuteLocalFetchDocs(freq);
            OnPhase2FetchDone(sctx, winner_indices, nid, true, false, "", std::move(fresp));
          });
    } else {
      std::string encoded_fetch;
      EncodeFetchDocsRequest(freq, encoded_fetch);
      mgr.RpcClient().SendAsync(
          ep.node_id, ep.ip, ep.rpc_port, RpcOpCode::kRpcFetchDocs, encoded_fetch, rem_timeout,
          [sctx, winner_indices = std::move(winner_indices), nid = ep.node_id](RpcResponse r) {
            if (r.status != RpcStatus::kOk) {
              OnPhase2FetchDone(sctx, winner_indices, nid, false,
                                IsTransientRpcFailure(r.status, r.flags, r.error_msg),
                                std::string(RpcStatusToString(r.status)) +
                                    (r.error_msg.empty() ? "" : (": " + r.error_msg)),
                                {});
              return;
            }
            if (r.flags & kRpcFlagError) {
              std::string emsg = r.error_msg.empty() ? "remote fetch error" : r.error_msg;
              OnPhase2FetchDone(sctx, winner_indices, nid, false,
                                IsTransientRpcFailure(r.status, r.flags, emsg), emsg, {});
              return;
            }
            RpcFetchDocsResponse fresp;
            if (!DecodeFetchDocsResponse(r.payload, fresp)) {
              OnPhase2FetchDone(sctx, winner_indices, nid, false, false, "malformed fetch response",
                                {});
              return;
            }
            OnPhase2FetchDone(sctx, winner_indices, nid, true, false, "", std::move(fresp));
          });
    }
  }
}

void DispatchSearchPhase1(const std::shared_ptr<ClusterSearchContext>& sctx);
bool CollectHealthyMasterShards(ValkeyModuleCtx* ctx, bool on_timeout_return,
                                std::vector<SearchShardEndpoint>& out_shards, std::string& err_out,
                                bool force_refresh = false);

void OnPhase1ShardDone(const std::shared_ptr<ClusterSearchContext>& sctx, uint32_t shard_idx,
                       const std::string& node_id, bool ok, bool is_transient,
                       const std::string& err, RpcSearchPhase1Response&& resp) {
  bool offload_merge = false;
  bool inline_merge = false;
  bool retry_moved = false;
  int retry_attempt = 0;
  ValkeyModuleBlockedClient* to_unblock = nullptr;

  {
    std::lock_guard<std::mutex> lk(sctx->mu);
    if (sctx->finished || sctx->cancelled) return;

    if (!ok || !resp.ok) {
      bool allow_partial =
          sctx->on_timeout_return && (ok ? IsTransientAppError(resp.error_msg) : is_transient);
      if (!allow_partial) {
        if (sctx->error_msg.empty()) {
          std::string reason = !ok ? err : resp.error_msg;
          sctx->error_msg = "ERR cluster shard query failed (" +
                            (node_id.size() > 8 ? node_id.substr(0, 8) : node_id) + "): " + reason;
        }
      } else {
        ClusterManager::Instance().RecordPartialResult();
      }
    } else if (resp.slot_moved) {
      sctx->saw_slot_moved = true;
    } else {
      if (!sctx->sort_mode_set) {
        sctx->sort_mode = static_cast<MergeSortMode>(resp.sort_mode);
        sctx->sort_mode_set = true;
      }
      if (sctx->score_alias.empty() && !resp.score_alias.empty()) {
        sctx->score_alias = resp.score_alias;
      }

      ShardPhase1Slice slice;
      slice.shard_idx = shard_idx;
      slice.total_hits = resp.total_hits;
      slice.items.reserve(resp.items.size());
      for (auto& it : resp.items) {
        MergeCandidate c;
        c.doc_id = std::move(it.doc_id);
        c.shard_idx = shard_idx;
        c.score = it.score;
        c.sort_num = it.sort_num;
        c.sort_str = std::move(it.sort_str);
        c.has_yield_dist = it.has_yield_dist;
        c.yield_dist = it.yield_dist;
        slice.items.push_back(std::move(c));
      }
      sctx->slices.push_back(std::move(slice));
    }

    if (sctx->phase1_pending > 0) sctx->phase1_pending--;
    if (sctx->phase1_pending == 0 && !sctx->finished) {
      if (!sctx->error_msg.empty()) {
        sctx->finished = true;
        to_unblock = sctx->bc;
        sctx->bc = nullptr;
      } else if (sctx->saw_slot_moved) {
        if (sctx->slot_moved_retries < kMaxSlotMovedRetries &&
            (ClusterNowMs() - sctx->start_ms) < RpcBudget(sctx->plan.timeout_ms)) {
          retry_moved = true;
          retry_attempt = ++sctx->slot_moved_retries;
        } else if (!sctx->on_timeout_return) {
          sctx->error_msg = "ERR cluster query timed out during slot migration";
          sctx->finished = true;
          to_unblock = sctx->bc;
          sctx->bc = nullptr;
        } else {
          ClusterManager::Instance().RecordPartialResult();
          offload_merge = true;
        }
      } else {
        size_t total_items = 0;
        for (const auto& sl : sctx->slices) total_items += sl.items.size();
        if (total_items <= 256) {
          inline_merge = true;
        } else {
          offload_merge = true;
        }
      }
    }
  }

  if (to_unblock) {
    UnblockSearchClient(sctx, to_unblock);
    return;
  }
  if (retry_moved) {
    GetSearchExecutor().Submit([sctx, retry_attempt]() {
      if (retry_attempt >= 2) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
      }
      auto& mgr = ClusterManager::Instance();
      std::vector<SearchShardEndpoint> new_shards;
      std::string rerr;
      bool collected = false;
      {
        DetachedCtxGuard guard(mgr);
        if (guard) {
          collected = CollectHealthyMasterShards(guard.get(), sctx->on_timeout_return, new_shards, rerr,
                                                 /*force_refresh=*/true);
        } else {
          rerr = "ERR detached context unavailable during slot cutover retry";
        }
      }
      ValkeyModuleBlockedClient* fail_bc = nullptr;
      bool dispatch = false;
      {
        std::lock_guard<std::mutex> lk(sctx->mu);
        if (sctx->finished || sctx->cancelled) return;
        if (!collected || new_shards.empty()) {
          if (rerr.empty()) rerr = "ERR cluster topology unavailable during slot cutover retry";
          sctx->error_msg = std::move(rerr);
          sctx->finished = true;
          fail_bc = sctx->bc;
          sctx->bc = nullptr;
        } else {
          sctx->shards = std::move(new_shards);
          sctx->slices.clear();
          sctx->sort_mode_set = false;
          sctx->score_alias.clear();
          sctx->saw_slot_moved = false;
          dispatch = true;
        }
      }
      if (fail_bc) {
        UnblockSearchClient(sctx, fail_bc);
      } else if (dispatch) {
        DispatchSearchPhase1(sctx);
      }
    });
    return;
  }
  if (!inline_merge && !offload_merge) return;

  auto finish_merge = [sctx]() {
    std::vector<ShardPhase1Slice> slices;
    MergeSortMode sort_mode = MergeSortMode::kDocIdAsc;
    {
      std::lock_guard<std::mutex> lk(sctx->mu);
      if (sctx->finished || sctx->cancelled) return;
      slices = std::move(sctx->slices);
      sort_mode = sctx->sort_mode;
    }

    // sctx->plan is immutable once Phase 1 has completed.
    const auto& plan_ref = sctx->plan;
    size_t knn_cap = plan_ref.is_knn ? plan_ref.knn_k : 0;
    MergedSearchResult merged = MergeSearchShards(slices, sort_mode, plan_ref.limit_offset, plan_ref.limit_count,
                                                  plan_ref.has_limit, GetMaxSearchResults(), knn_cap);

    bool start_phase2 = false;
    std::unordered_map<uint32_t, std::vector<size_t>> fetch_plan;
    ValkeyModuleBlockedClient* unblock_bc = nullptr;
    {
      std::lock_guard<std::mutex> lk(sctx->mu);
      if (sctx->finished || sctx->cancelled) return;
      if (plan_ref.phase1_req.count_only) {
        sctx->count_only = true;
        sctx->global_total = merged.global_total;
        sctx->finished = true;
        unblock_bc = sctx->bc;
        sctx->bc = nullptr;
      } else {
        sctx->global_total = merged.global_total;
        sctx->final_rows.reserve(merged.winners.size());
        for (auto& w : merged.winners) {
          ClusterSearchFinalRow row;
          row.doc_id = std::move(w.doc_id);
          row.score = w.score;
          row.sort_str = std::move(w.sort_str);
          row.has_yield_dist = w.has_yield_dist;
          row.yield_dist = w.yield_dist;
          sctx->final_rows.push_back(std::move(row));
        }

        bool skip_fetch = sctx->final_rows.empty() || (plan_ref.nocontent && !plan_ref.withpayloads);
        if (skip_fetch || merged.winners_by_shard.empty()) {
          sctx->finished = true;
          unblock_bc = sctx->bc;
          sctx->bc = nullptr;
        } else {
          fetch_plan = std::move(merged.winners_by_shard);
          sctx->phase2_pending = fetch_plan.size();
          start_phase2 = true;
        }
      }
    }
    if (unblock_bc) {
      UnblockSearchClient(sctx, unblock_bc);
      return;
    }
    if (start_phase2) {
      DispatchSearchPhase2(sctx, std::move(fetch_plan));
    }
  };

  if (inline_merge) {
    finish_merge();
    return;
  }
  // Offload large MergeSearchShards to SearchExecutor so ClusterRpcClient::IoLoop never blocks on CPU
  GetSearchExecutor().Submit(std::move(finish_merge));
}

void DispatchSearchPhase1(const std::shared_ptr<ClusterSearchContext>& sctx) {
  auto& mgr = ClusterManager::Instance();
  std::vector<SearchShardEndpoint> shards_copy;
  RpcSearchPhase1Request base_req;
  int64_t rem_timeout = 5000;
  {
    std::lock_guard<std::mutex> lk(sctx->mu);
    if (sctx->finished || sctx->cancelled) return;
    int64_t elapsed = ClusterNowMs() - sctx->start_ms;
    rem_timeout = std::max<int64_t>(200, (RpcBudget(sctx->plan.timeout_ms)) -
                                             elapsed);
    sctx->plan.phase1_req.remaining_timeout_ms = sctx->plan.timeout_ms > 0 ? rem_timeout : 0;
    sctx->phase1_pending = sctx->shards.size();
    sctx->saw_slot_moved = false;
    shards_copy = sctx->shards;
    base_req = sctx->plan.phase1_req;
  }

  for (const auto& ep : shards_copy) {
    RpcSearchPhase1Request shard_req = base_req;
    shard_req.assigned_slots = ep.assigned_slots;
    if (ep.is_myself) {
      GetSearchExecutor().Submit(
          [sctx, sidx = ep.shard_idx, nid = ep.node_id, local_req = std::move(shard_req)]() {
            RpcSearchPhase1Response resp = ExecuteLocalSearchPhase1(local_req);
            OnPhase1ShardDone(sctx, sidx, nid, true, false, "", std::move(resp));
          });
    } else {
      std::string encoded_p1;
      EncodeSearchPhase1Request(shard_req, encoded_p1);
      mgr.RpcClient().SendAsync(
          ep.node_id, ep.ip, ep.rpc_port, RpcOpCode::kRpcSearchPhase1, encoded_p1, rem_timeout,
          [sctx, sidx = ep.shard_idx, nid = ep.node_id](RpcResponse r) {
            if (r.status != RpcStatus::kOk) {
              OnPhase1ShardDone(sctx, sidx, nid, false,
                                IsTransientRpcFailure(r.status, r.flags, r.error_msg),
                                std::string(RpcStatusToString(r.status)) +
                                    (r.error_msg.empty() ? "" : (": " + r.error_msg)),
                                {});
              return;
            }
            if (r.flags & kRpcFlagError) {
              std::string emsg = r.error_msg.empty() ? "remote query error" : r.error_msg;
              OnPhase1ShardDone(sctx, sidx, nid, false,
                                IsTransientRpcFailure(r.status, r.flags, emsg), emsg, {});
              return;
            }
            RpcSearchPhase1Response p1resp;
            if (!DecodeSearchPhase1Response(r.payload, p1resp)) {
              OnPhase1ShardDone(sctx, sidx, nid, false, false, "malformed Phase1 response", {});
              return;
            }
            OnPhase1ShardDone(sctx, sidx, nid, true, false, "", std::move(p1resp));
          });
    }
  }
}

void OnSearchPhase0DfsDone(const std::shared_ptr<ClusterSearchContext>& sctx,
                           const std::string& node_id, bool ok, bool is_transient,
                           const std::string& err, RpcDfsTermStatsResponse&& resp) {
  bool launch_p1 = false;
  ValkeyModuleBlockedClient* to_unblock = nullptr;
  {
    std::lock_guard<std::mutex> lk(sctx->mu);
    if (sctx->finished || sctx->cancelled) return;
    if (!ok || !resp.ok) {
      bool allow_partial =
          sctx->on_timeout_return && (ok ? IsTransientAppError(resp.error_msg) : is_transient);
      if (!allow_partial) {
        if (sctx->error_msg.empty()) {
          std::string reason = !ok ? err : resp.error_msg;
          sctx->error_msg = "ERR cluster shard DFS stats failed (" +
                            (node_id.size() > 8 ? node_id.substr(0, 8) : node_id) + "): " + reason;
        }
      } else {
        ClusterManager::Instance().RecordPartialResult();
      }
    } else {
      sctx->dfs_shard_stats.push_back(std::move(resp.fields));
    }

    if (sctx->phase0_pending > 0) sctx->phase0_pending--;
    if (sctx->phase0_pending == 0 && !sctx->finished) {
      if (!sctx->error_msg.empty()) {
        sctx->finished = true;
        to_unblock = sctx->bc;
        sctx->bc = nullptr;
      } else {
        sctx->plan.phase1_req.global_bm25_stats =
            AggregateGlobalBm25FieldStats(sctx->dfs_shard_stats);
        launch_p1 = true;
      }
    }
  }
  if (to_unblock) {
    UnblockSearchClient(sctx, to_unblock);
    return;
  }
  if (launch_p1) {
    DispatchSearchPhase1(sctx);
  }
}

// ============================================================================
// Phase 69: Generic Shared Holder & Shard RPC Handlers
// ============================================================================

template <typename CtxT>
void FreeSharedHolder(ValkeyModuleCtx* /*ctx*/, void* privdata) {
  delete static_cast<std::shared_ptr<CtxT>*>(privdata);
}

int GenericTimeoutCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  return ValkeyModule_ReplyWithError(ctx, "ERR cluster request timed out");
}

bool CollectHealthyMasterShards(ValkeyModuleCtx* ctx, bool on_timeout_return,
                                std::vector<SearchShardEndpoint>& out_shards, std::string& err_out,
                                bool force_refresh) {
  constexpr int64_t kTopoCacheTtlMs = 50;
  auto& mgr = ClusterManager::Instance();
  auto topo = mgr.GetTopology();
  bool need_refresh = force_refresh || !topo || !topo->has_slot_map || topo->masters.empty() ||
                      (ClusterNowMs() - topo->refreshed_ms >= kTopoCacheTtlMs);
  if (!need_refresh) {
    for (const auto& m : topo->masters) {
      if (m.owns_slots &&
          (!m.is_healthy || (!m.is_myself && (!m.rpc_port_discovered || m.rpc_port <= 0 || m.ip.empty())))) {
        need_refresh = true;
        break;
      }
    }
  }
  if (need_refresh) {
    mgr.RefreshTopology(ctx);
    topo = mgr.GetTopology();
  }
  out_shards.clear();
  if (!topo) return true;
  bool skipped_unavailable = false;
  uint32_t sidx = 0;
  out_shards.reserve(topo->masters.size());
  for (size_t mi = 0; mi < topo->masters.size(); ++mi) {
    const auto& m = topo->masters[mi];
    // Skip masters that own 0 slots (e.g., dead old master after Replica failover or empty node)
    if (topo->has_slot_map && !m.owns_slots) continue;
    if (!m.is_healthy) {
      if (!on_timeout_return) {
        err_out = "ERR cluster shard unavailable (" +
                  (m.node_id.size() > 8 ? m.node_id.substr(0, 8) : m.node_id) + ")";
        return false;
      }
      skipped_unavailable = true;
      continue;
    }
    if (!m.is_myself && (!m.rpc_port_discovered || m.rpc_port <= 0 || m.ip.empty())) {
      if (!on_timeout_return) {
        err_out = "ERR cluster shard RPC endpoint not ready (" +
                  (m.node_id.size() > 8 ? m.node_id.substr(0, 8) : m.node_id) + ")";
        return false;
      }
      skipped_unavailable = true;
      continue;
    }
    const auto& assigned = topo->SlotRangesForMaster(static_cast<int16_t>(mi));
    out_shards.push_back({sidx++, m.node_id, m.ip, m.rpc_port, m.is_myself, assigned});
    if (out_shards.size() >= kMaxClusterFanout) break;
  }
  if (skipped_unavailable) {
    mgr.RecordPartialResult();
  }
  return true;
}

int64_t MonotonicUs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000LL + static_cast<int64_t>(ts.tv_nsec) / 1000LL;
}

// ── Phase 69 Shard RPC Handlers ──

void HandleDfsTermStatsRequest(const RpcFrame& req_frame, const std::string& /*peer_ip*/,
                               ClusterRpcServer::ResponseSender send_resp) {
  RpcDfsTermStatsRequest req;
  if (!DecodeDfsTermStatsRequest(req_frame.payload, req)) {
    RpcDfsTermStatsResponse resp;
    resp.ok = false;
    resp.error_msg = "malformed DfsTermStats request";
    std::string out;
    EncodeDfsTermStatsResponse(resp, out);
    send_resp(RpcOpCode::kRpcDfsTermStatsResp, kRpcFlagNone, std::move(out));
    return;
  }
  GetSearchExecutor().Submit(
      [req = std::move(req), send_resp = std::move(send_resp)]() mutable {
        RpcDfsTermStatsResponse resp = ExecuteLocalDfsTermStats(req);
        std::string out;
        EncodeDfsTermStatsResponse(resp, out);
        send_resp(RpcOpCode::kRpcDfsTermStatsResp, kRpcFlagNone, std::move(out));
      });
}

void HandleHybridPhase1Request(const RpcFrame& req_frame, const std::string& /*peer_ip*/,
                               ClusterRpcServer::ResponseSender send_resp) {
  RpcHybridPhase1Request req;
  if (!DecodeHybridPhase1Request(req_frame.payload, req)) {
    RpcHybridPhase1Response resp;
    resp.ok = false;
    resp.error_msg = "malformed HybridPhase1 request";
    std::string out;
    EncodeHybridPhase1Response(resp, out);
    send_resp(RpcOpCode::kRpcHybridPhase1Resp, kRpcFlagNone, std::move(out));
    return;
  }
  GetSearchExecutor().Submit(
      [req = std::move(req), send_resp = std::move(send_resp)]() mutable {
        RpcHybridPhase1Response resp = ExecuteLocalHybridPhase1(req);
        std::string out;
        EncodeHybridPhase1Response(resp, out);
        send_resp(RpcOpCode::kRpcHybridPhase1Resp, kRpcFlagNone, std::move(out));
      });
}

void HandleInfoStatsRequest(const RpcFrame& req_frame, const std::string& /*peer_ip*/,
                            ClusterRpcServer::ResponseSender send_resp) {
  RpcInfoStatsRequest req;
  if (!DecodeInfoStatsRequest(req_frame.payload, req)) {
    RpcInfoStatsResponse resp;
    resp.ok = false;
    resp.error_msg = "malformed InfoStats request";
    std::string out;
    EncodeInfoStatsResponse(resp, out);
    send_resp(RpcOpCode::kRpcInfoStatsResp, kRpcFlagNone, std::move(out));
    return;
  }
  GetSearchExecutor().Submit(
      [req = std::move(req), send_resp = std::move(send_resp)]() mutable {
        RpcInfoStatsResponse resp = ExecuteLocalInfoStats(req);
        std::string out;
        EncodeInfoStatsResponse(resp, out);
        send_resp(RpcOpCode::kRpcInfoStatsResp, kRpcFlagNone, std::move(out));
      });
}

void HandleTagValsRequest(const RpcFrame& req_frame, const std::string& /*peer_ip*/,
                          ClusterRpcServer::ResponseSender send_resp) {
  RpcTagValsRequest req;
  if (!DecodeTagValsRequest(req_frame.payload, req)) {
    RpcTagValsResponse resp;
    resp.ok = false;
    resp.error_msg = "malformed TagVals request";
    std::string out;
    EncodeTagValsResponse(resp, out);
    send_resp(RpcOpCode::kRpcTagValsResp, kRpcFlagNone, std::move(out));
    return;
  }
  GetSearchExecutor().Submit(
      [req = std::move(req), send_resp = std::move(send_resp)]() mutable {
        RpcTagValsResponse resp = ExecuteLocalTagVals(req);
        std::string out;
        EncodeTagValsResponse(resp, out);
        send_resp(RpcOpCode::kRpcTagValsResp, kRpcFlagNone, std::move(out));
      });
}

void HandleSpellCheckRequest(const RpcFrame& req_frame, const std::string& /*peer_ip*/,
                             ClusterRpcServer::ResponseSender send_resp) {
  RpcSpellCheckRequest req;
  if (!DecodeSpellCheckRequest(req_frame.payload, req)) {
    RpcSpellCheckResponse resp;
    resp.ok = false;
    resp.error_msg = "malformed SpellCheck request";
    std::string out;
    EncodeSpellCheckResponse(resp, out);
    send_resp(RpcOpCode::kRpcSpellCheckResp, kRpcFlagNone, std::move(out));
    return;
  }
  GetSearchExecutor().Submit(
      [req = std::move(req), send_resp = std::move(send_resp)]() mutable {
        RpcSpellCheckResponse resp = ExecuteLocalSpellCheck(req);
        std::string out;
        EncodeSpellCheckResponse(resp, out);
        send_resp(RpcOpCode::kRpcSpellCheckResp, kRpcFlagNone, std::move(out));
      });
}

void HandleSlotSkipMembersRequest(const RpcFrame& req_frame, const std::string& /*peer_ip*/,
                                  ClusterRpcServer::ResponseSender send_resp) {
  RpcSlotSkipMembersRequest req;
  if (!DecodeSlotSkipMembersRequest(req_frame.payload, req)) {
    RpcSlotSkipMembersResponse resp;
    resp.ok = false;
    resp.error_msg = "malformed SlotSkipMembers request";
    std::string out;
    EncodeSlotSkipMembersResponse(resp, out);
    send_resp(RpcOpCode::kRpcSlotSkipMembersResp, kRpcFlagNone, std::move(out));
    return;
  }
  // Pure in-memory read (zero Valkey GIL): deadlock-free even when target waits in IMPORT_COMPLETED.
  GetSearchExecutor().Submit(
      [req = std::move(req), send_resp = std::move(send_resp)]() mutable {
        RpcSlotSkipMembersResponse resp = CollectLocalSlotSkipMembers(req);
        std::string out;
        EncodeSlotSkipMembersResponse(resp, out);
        send_resp(RpcOpCode::kRpcSlotSkipMembersResp, kRpcFlagNone, std::move(out));
      });
}

void HandleSlotSkipMembersAckRequest(const RpcFrame& req_frame, const std::string& /*peer_ip*/,
                                     ClusterRpcServer::ResponseSender send_resp) {
  RpcSlotSkipMembersAckRequest req;
  if (!DecodeSlotSkipMembersAckRequest(req_frame.payload, req)) {
    RpcSlotSkipMembersAckResponse resp{false};
    std::string out;
    EncodeSlotSkipMembersAckResponse(resp, out);
    send_resp(RpcOpCode::kRpcSlotSkipMembersAckResp, kRpcFlagNone, std::move(out));
    return;
  }
  GetSearchExecutor().Submit(
      [job_name = std::move(req.job_name), slot_ranges = std::move(req.slot_ranges),
       sender_node_id = std::move(req.sender_node_id),
       send_resp = std::move(send_resp)]() mutable {
        auto& mgr = ClusterManager::Instance();
        DetachedCtxGuard guard(mgr);
        if (guard) {
          mgr.RefreshTopology(guard.get());
          HandleLocalSlotSkipMembersAck(guard.get(), job_name, slot_ranges, sender_node_id);
        }
        RpcSlotSkipMembersAckResponse resp{true};
        std::string out;
        EncodeSlotSkipMembersAckResponse(resp, out);
        send_resp(RpcOpCode::kRpcSlotSkipMembersAckResp, kRpcFlagNone, std::move(out));
      });
}

void HandleSuggestRequest(const RpcFrame& req_frame, const std::string& /*peer_ip*/,
                          ClusterRpcServer::ResponseSender send_resp) {
  RpcSuggestRequest req;
  if (!DecodeSuggestRequest(req_frame.payload, req)) {
    RpcSuggestResponse resp;
    resp.ok = false;
    resp.error_msg = "malformed Suggest request";
    std::string out;
    EncodeSuggestResponse(resp, out);
    send_resp(RpcOpCode::kRpcSuggestResp, kRpcFlagNone, std::move(out));
    return;
  }

  GetSearchExecutor().Submit(
      [req = std::move(req), send_resp = std::move(send_resp)]() mutable {
        RpcSuggestResponse resp;
        bool mutated = false;
        auto& mgr = ClusterManager::Instance();
        if (mgr.IsShuttingDown()) {
          resp.ok = false;
          resp.error_msg = "ERR node shutting down";
        } else {
          DetachedCtxGuard guard(mgr);
          if (!guard) {
            resp.ok = false;
            resp.error_msg = "ERR node thread-safe context unavailable";
          } else {
            ValkeyModuleCtx* dctx = guard.get();
            ValkeyModule_SelectDb(dctx, 0);
            ApplyLocalSuggestCommand(dctx, req.cmd_name, req.args, mutated, resp);
          }
        }
        std::string out;
        EncodeSuggestResponse(resp, out);
        send_resp(RpcOpCode::kRpcSuggestResp, kRpcFlagNone, std::move(out));
      });
}

// ── Phase 69: FT.HYBRID Coordinator State Machine ──

struct ClusterHybridFinalRow {
  HybridHit hit;
  bool fetched = false;
  bool has_payload = false;
  std::string payload;
  std::vector<std::pair<std::string, std::string>> fields;
};

struct ClusterHybridContext {
  ValkeyModuleBlockedClient* bc = nullptr;
  ClusterHybridPlan plan;
  std::vector<SearchShardEndpoint> shards;
  int64_t start_ms = 0;
  bool on_timeout_return = false;

  std::mutex mu;
  size_t phase0_pending = 0;
  size_t phase1_pending = 0;
  size_t phase2_pending = 0;
  bool cancelled = false;
  bool finished = false;
  std::string error_msg;

  std::vector<std::vector<RpcFieldBm25Stats>> dfs_shard_stats;
  bool saw_slot_moved = false;
  int slot_moved_retries = 0;
  std::vector<ShardHybridSlice> slices;

  bool count_only = false;
  uint64_t total_fused = 0;
  std::vector<ClusterHybridFinalRow> final_rows;
};

BlockedClientRegistry<ClusterHybridContext> g_active_hybrids;

void ClusterHybridDisconnectCallback(ValkeyModuleCtx* /*ctx*/, ValkeyModuleBlockedClient* bc) {
  g_active_hybrids.OnDisconnect(bc);
}

int ClusterHybridReplyCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  auto* holder = static_cast<std::shared_ptr<ClusterHybridContext>*>(
      ValkeyModule_GetBlockedClientPrivateData(ctx));
  if (!holder || !(*holder)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR internal cluster hybrid state missing");
  }
  auto& hctx = **holder;
  std::lock_guard<std::mutex> lk(hctx.mu);
  if (!hctx.error_msg.empty()) {
    return ValkeyModule_ReplyWithError(ctx, hctx.error_msg.c_str());
  }
  if (hctx.count_only) {
    ValkeyModule_ReplyWithArray(ctx, 1);
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(hctx.total_fused));
    return VALKEYMODULE_OK;
  }

  const auto& plan = hctx.plan;
  long returned = static_cast<long>(hctx.final_rows.size());
  long long total_hits = static_cast<long long>(
      std::max<uint64_t>(hctx.total_fused, hctx.final_rows.size()));
  if (IsResp3Client(ctx)) {
    ValkeyModule_ReplyWithMap(ctx, 3);
    ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
    ValkeyModule_ReplyWithLongLong(ctx, total_hits);
    ValkeyModule_ReplyWithSimpleString(ctx, "results");
    ValkeyModule_ReplyWithArray(ctx, returned);
    for (const auto& row : hctx.final_rows) {
      const auto& h = row.hit;
      long doc_pairs = 1 + (plan.withscores ? 1 : 0) + (plan.withpayloads ? 1 : 0) + (plan.nocontent ? 0 : 1);
      ValkeyModule_ReplyWithMap(ctx, doc_pairs);
      ValkeyModule_ReplyWithSimpleString(ctx, "id");
      ValkeyModule_ReplyWithStringBuffer(ctx, h.doc_id.data(), h.doc_id.size());
      if (plan.withscores) {
        ValkeyModule_ReplyWithSimpleString(ctx, "score");
        ValkeyModule_ReplyWithDouble(ctx, h.score);
      }
      if (plan.withpayloads) {
        ValkeyModule_ReplyWithSimpleString(ctx, "payload");
        if (row.has_payload) {
          ValkeyModule_ReplyWithStringBuffer(ctx, row.payload.data(), row.payload.size());
        } else {
          ValkeyModule_ReplyWithNull(ctx);
        }
      }
      if (!plan.nocontent) {
        ValkeyModule_ReplyWithSimpleString(ctx, "extra_attributes");
        long extra_pairs = plan.withscores ? (plan.explainscore ? 2 : 1) : 0;
        ValkeyModule_ReplyWithMap(ctx, static_cast<long>(row.fields.size()) + extra_pairs);
        if (plan.withscores) {
          std::string score_str = std::to_string(h.score);
          ValkeyModule_ReplyWithCString(ctx, "__hybrid_score");
          ValkeyModule_ReplyWithStringBuffer(ctx, score_str.data(), score_str.size());
          if (plan.explainscore) {
            std::string expl =
                (plan.hcfg.method == FusionMethod::kRrf)
                    ? ("RRF(k=" + std::to_string(plan.hcfg.rrf_k) +
                       ",text_rank=" + std::to_string(h.text_rank) +
                       ",vec_rank=" + std::to_string(h.vector_rank) + ")")
                    : ("LINEAR(alpha=" + std::to_string(plan.hcfg.alpha) +
                       ",text_score=" + std::to_string(h.text_score) +
                       ",vec_dist=" + std::to_string(h.vector_distance) + ")");
            ValkeyModule_ReplyWithCString(ctx, "__score_explanation");
            ValkeyModule_ReplyWithStringBuffer(ctx, expl.data(), expl.size());
          }
        }
        for (const auto& [k, v] : row.fields) {
          ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
          ValkeyModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
        }
      }
    }
    ValkeyModule_ReplyWithSimpleString(ctx, "warning");
    ValkeyModule_ReplyWithArray(ctx, 0);
    return VALKEYMODULE_OK;
  }
  bool emit_resp2_inline_score = plan.withscores && plan.nocontent;
  long mult = 1 + (emit_resp2_inline_score ? 1 : 0) + (plan.withpayloads ? 1 : 0) + (plan.nocontent ? 0 : 1);
  ValkeyModule_ReplyWithArray(ctx, 1 + returned * mult);
  ValkeyModule_ReplyWithLongLong(ctx, total_hits);

  for (const auto& row : hctx.final_rows) {
    const auto& h = row.hit;
    ValkeyModule_ReplyWithStringBuffer(ctx, h.doc_id.data(), h.doc_id.size());
    if (emit_resp2_inline_score) {
      std::string score_str = std::to_string(h.score);
      ValkeyModule_ReplyWithStringBuffer(ctx, score_str.data(), score_str.size());
    }
    if (plan.withpayloads) {
      if (row.has_payload) {
        ValkeyModule_ReplyWithStringBuffer(ctx, row.payload.data(), row.payload.size());
      } else {
        ValkeyModule_ReplyWithNull(ctx);
      }
    }
    if (!plan.nocontent) {
      long extra = plan.withscores ? (plan.explainscore ? 4 : 2) : 0;
      ValkeyModule_ReplyWithArray(ctx, static_cast<long>(row.fields.size()) * 2 + extra);
      if (plan.withscores) {
        std::string score_str = std::to_string(h.score);
        ValkeyModule_ReplyWithCString(ctx, "__hybrid_score");
        ValkeyModule_ReplyWithStringBuffer(ctx, score_str.data(), score_str.size());
        if (plan.explainscore) {
          std::string expl =
              (plan.hcfg.method == FusionMethod::kRrf)
                  ? ("RRF(k=" + std::to_string(plan.hcfg.rrf_k) +
                     ",text_rank=" + std::to_string(h.text_rank) +
                     ",vec_rank=" + std::to_string(h.vector_rank) + ")")
                  : ("LINEAR(alpha=" + std::to_string(plan.hcfg.alpha) +
                     ",text_score=" + std::to_string(h.text_score) +
                     ",vec_dist=" + std::to_string(h.vector_distance) + ")");
          ValkeyModule_ReplyWithCString(ctx, "__score_explanation");
          ValkeyModule_ReplyWithStringBuffer(ctx, expl.data(), expl.size());
        }
      }
      for (const auto& [k, v] : row.fields) {
        ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
        ValkeyModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
      }
    }
  }
  return VALKEYMODULE_OK;
}

void OnHybridPhase2FetchDone(const std::shared_ptr<ClusterHybridContext>& hctx,
                             const std::vector<size_t>& winner_indices, const std::string& node_id,
                             bool ok, bool is_transient, const std::string& err,
                             RpcFetchDocsResponse&& resp) {
  ValkeyModuleBlockedClient* to_unblock = nullptr;
  {
    std::lock_guard<std::mutex> lk(hctx->mu);
    if (hctx->finished || hctx->cancelled) return;
    if (!ok || !resp.ok) {
      bool allow_partial =
          hctx->on_timeout_return && (ok ? IsTransientAppError(resp.error_msg) : is_transient);
      if (!allow_partial) {
        if (hctx->error_msg.empty()) {
          std::string reason = !ok ? err : resp.error_msg;
          hctx->error_msg = "ERR cluster hybrid fetch failed (" +
                            (node_id.size() > 8 ? node_id.substr(0, 8) : node_id) + "): " + reason;
        }
      } else {
        ClusterManager::Instance().RecordPartialResult();
      }
    } else {
      size_t n = std::min(winner_indices.size(), resp.docs.size());
      for (size_t i = 0; i < n; i++) {
        size_t wi = winner_indices[i];
        if (wi < hctx->final_rows.size() && resp.docs[i].found) {
          hctx->final_rows[wi].fetched = true;
          hctx->final_rows[wi].has_payload = resp.docs[i].has_payload;
          hctx->final_rows[wi].payload = std::move(resp.docs[i].payload);
          hctx->final_rows[wi].fields = std::move(resp.docs[i].fields);
        }
      }
    }
    if (hctx->phase2_pending > 0) hctx->phase2_pending--;
    if (hctx->phase2_pending == 0 && !hctx->finished) {
      if (hctx->error_msg.empty()) {
        hctx->final_rows.erase(
            std::remove_if(hctx->final_rows.begin(), hctx->final_rows.end(),
                           [](const ClusterHybridFinalRow& r) { return !r.fetched; }),
            hctx->final_rows.end());
      }
      hctx->finished = true;
      to_unblock = hctx->bc;
      hctx->bc = nullptr;
    }
  }
  g_active_hybrids.Unblock(hctx, to_unblock);
}

void DispatchHybridPhase2(const std::shared_ptr<ClusterHybridContext>& hctx,
                          std::unordered_map<uint32_t, std::vector<size_t>> fetch_plan) {
  auto& mgr = ClusterManager::Instance();
  int64_t elapsed = ClusterNowMs() - hctx->start_ms;
  int64_t rem_timeout = std::max<int64_t>(200, RpcBudget(hctx->plan.timeout_ms) - elapsed);

  for (auto& [sidx, winner_indices] : fetch_plan) {
    if (sidx >= hctx->shards.size()) {
      OnHybridPhase2FetchDone(hctx, winner_indices, "unknown", false, false, "invalid shard index",
                              {});
      continue;
    }
    const auto& ep = hctx->shards[sidx];
    RpcFetchDocsRequest freq = hctx->plan.fetch_template;
    freq.doc_ids.reserve(winner_indices.size());
    {
      std::lock_guard<std::mutex> lk(hctx->mu);
      for (size_t wi : winner_indices) {
        freq.doc_ids.push_back(hctx->final_rows[wi].hit.doc_id);
      }
    }

    if (ep.is_myself) {
      GetSearchExecutor().Submit(
          [hctx, winner_indices = std::move(winner_indices), nid = ep.node_id,
           freq = std::move(freq)]() mutable {
            RpcFetchDocsResponse fresp = ExecuteLocalFetchDocs(freq);
            OnHybridPhase2FetchDone(hctx, winner_indices, nid, true, false, "", std::move(fresp));
          });
    } else {
      std::string encoded_fetch;
      EncodeFetchDocsRequest(freq, encoded_fetch);
      mgr.RpcClient().SendAsync(
          ep.node_id, ep.ip, ep.rpc_port, RpcOpCode::kRpcFetchDocs, encoded_fetch, rem_timeout,
          [hctx, winner_indices = std::move(winner_indices), nid = ep.node_id](RpcResponse r) {
            if (r.status != RpcStatus::kOk) {
              OnHybridPhase2FetchDone(hctx, winner_indices, nid, false,
                                      IsTransientRpcFailure(r.status, r.flags, r.error_msg),
                                      std::string(RpcStatusToString(r.status)) +
                                          (r.error_msg.empty() ? "" : (": " + r.error_msg)),
                                      {});
              return;
            }
            if (r.flags & kRpcFlagError) {
              std::string emsg = r.error_msg.empty() ? "remote fetch error" : r.error_msg;
              OnHybridPhase2FetchDone(hctx, winner_indices, nid, false,
                                      IsTransientRpcFailure(r.status, r.flags, emsg), emsg, {});
              return;
            }
            RpcFetchDocsResponse fresp;
            if (!DecodeFetchDocsResponse(r.payload, fresp)) {
              OnHybridPhase2FetchDone(hctx, winner_indices, nid, false, false,
                                      "malformed fetch response", {});
              return;
            }
            OnHybridPhase2FetchDone(hctx, winner_indices, nid, true, false, "", std::move(fresp));
          });
    }
  }
}

void DispatchHybridPhase1(const std::shared_ptr<ClusterHybridContext>& hctx);

void OnHybridPhase1ShardDone(const std::shared_ptr<ClusterHybridContext>& hctx, uint32_t shard_idx,
                             const std::string& node_id, bool ok, bool is_transient,
                             const std::string& err, RpcHybridPhase1Response&& resp) {
  bool offload_merge = false;
  bool retry_moved = false;
  int retry_attempt = 0;
  ValkeyModuleBlockedClient* to_unblock = nullptr;

  {
    std::lock_guard<std::mutex> lk(hctx->mu);
    if (hctx->finished || hctx->cancelled) return;
    if (!ok || !resp.ok) {
      bool allow_partial =
          hctx->on_timeout_return && (ok ? IsTransientAppError(resp.error_msg) : is_transient);
      if (!allow_partial) {
        if (hctx->error_msg.empty()) {
          std::string reason = !ok ? err : resp.error_msg;
          hctx->error_msg = "ERR cluster hybrid shard query failed (" +
                            (node_id.size() > 8 ? node_id.substr(0, 8) : node_id) + "): " + reason;
        }
      } else {
        ClusterManager::Instance().RecordPartialResult();
      }
    } else if (resp.slot_moved) {
      hctx->saw_slot_moved = true;
    } else {
      ShardHybridSlice slice;
      slice.shard_idx = shard_idx;
      slice.text_hits.reserve(resp.text_hits.size());
      for (auto& [id, sc] : resp.text_hits) slice.text_hits.push_back({std::move(id), sc});
      slice.vec_hits.reserve(resp.vec_hits.size());
      for (auto& [id, d] : resp.vec_hits) slice.vec_hits.push_back({std::move(id), d});
      hctx->slices.push_back(std::move(slice));
    }

    if (hctx->phase1_pending > 0) hctx->phase1_pending--;
    if (hctx->phase1_pending == 0 && !hctx->finished) {
      if (!hctx->error_msg.empty()) {
        hctx->finished = true;
        to_unblock = hctx->bc;
        hctx->bc = nullptr;
      } else if (hctx->saw_slot_moved) {
        if (hctx->slot_moved_retries < kMaxSlotMovedRetries &&
            (ClusterNowMs() - hctx->start_ms) < RpcBudget(hctx->plan.timeout_ms)) {
          retry_moved = true;
          retry_attempt = ++hctx->slot_moved_retries;
        } else if (!hctx->on_timeout_return) {
          hctx->error_msg = "ERR cluster hybrid query timed out during slot migration";
          hctx->finished = true;
          to_unblock = hctx->bc;
          hctx->bc = nullptr;
        } else {
          ClusterManager::Instance().RecordPartialResult();
          offload_merge = true;
        }
      } else {
        offload_merge = true;
      }
    }
  }

  if (to_unblock) {
    g_active_hybrids.Unblock(hctx, to_unblock);
    return;
  }
  if (retry_moved) {
    GetSearchExecutor().Submit([hctx, retry_attempt]() {
      if (retry_attempt >= 2) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
      }
      auto& mgr = ClusterManager::Instance();
      std::vector<SearchShardEndpoint> new_shards;
      std::string rerr;
      bool collected = false;
      {
        DetachedCtxGuard guard(mgr);
        if (guard) {
          collected = CollectHealthyMasterShards(guard.get(), hctx->on_timeout_return, new_shards, rerr,
                                                 /*force_refresh=*/true);
        } else {
          rerr = "ERR detached context unavailable during slot cutover retry";
        }
      }
      ValkeyModuleBlockedClient* fail_bc = nullptr;
      bool dispatch = false;
      {
        std::lock_guard<std::mutex> lk(hctx->mu);
        if (hctx->finished || hctx->cancelled) return;
        if (!collected || new_shards.empty()) {
          if (rerr.empty()) rerr = "ERR cluster topology unavailable during slot cutover retry";
          hctx->error_msg = std::move(rerr);
          hctx->finished = true;
          fail_bc = hctx->bc;
          hctx->bc = nullptr;
        } else {
          hctx->shards = std::move(new_shards);
          hctx->slices.clear();
          hctx->saw_slot_moved = false;
          dispatch = true;
        }
      }
      if (fail_bc) {
        g_active_hybrids.Unblock(hctx, fail_bc);
      } else if (dispatch) {
        DispatchHybridPhase1(hctx);
      }
    });
    return;
  }
  if (!offload_merge) return;

  // Offload MergeHybridShards to SearchExecutor so ClusterRpcClient::IoLoop never blocks on CPU
  GetSearchExecutor().Submit([hctx]() {
    std::vector<ShardHybridSlice> slices;
    ClusterHybridPlan plan_copy;
    {
      std::lock_guard<std::mutex> lk(hctx->mu);
      if (hctx->finished || hctx->cancelled) return;
      slices = std::move(hctx->slices);
      plan_copy = hctx->plan;
    }

    MergedHybridResult merged = MergeHybridShards(
        slices, plan_copy.phase1_req.text_limit, static_cast<size_t>(plan_copy.phase1_req.knn_k),
        plan_copy.hcfg, plan_copy.limit_offset, plan_copy.limit_count, plan_copy.has_limit);

    bool start_phase2 = false;
    std::unordered_map<uint32_t, std::vector<size_t>> fetch_plan;
    ValkeyModuleBlockedClient* unblock_bc = nullptr;
    {
      std::lock_guard<std::mutex> lk(hctx->mu);
      if (hctx->finished || hctx->cancelled) return;
      hctx->total_fused = merged.total_fused;
      if (plan_copy.count_only) {
        hctx->count_only = true;
        hctx->finished = true;
        unblock_bc = hctx->bc;
        hctx->bc = nullptr;
      } else {
        hctx->final_rows.reserve(merged.winners.size());
        for (auto& w : merged.winners) {
          ClusterHybridFinalRow row;
          row.hit = std::move(w);
          hctx->final_rows.push_back(std::move(row));
        }
        bool skip_fetch = hctx->final_rows.empty() ||
                          (plan_copy.nocontent && !plan_copy.withpayloads);
        if (skip_fetch || merged.winners_by_shard.empty()) {
          hctx->finished = true;
          unblock_bc = hctx->bc;
          hctx->bc = nullptr;
        } else {
          fetch_plan = std::move(merged.winners_by_shard);
          hctx->phase2_pending = fetch_plan.size();
          start_phase2 = true;
        }
      }
    }
    if (unblock_bc) {
      g_active_hybrids.Unblock(hctx, unblock_bc);
      return;
    }
    if (start_phase2) {
      DispatchHybridPhase2(hctx, std::move(fetch_plan));
    }
  });
}

void DispatchHybridPhase1(const std::shared_ptr<ClusterHybridContext>& hctx) {
  auto& mgr = ClusterManager::Instance();
  std::vector<SearchShardEndpoint> shards_copy;
  RpcHybridPhase1Request base_req;
  int64_t rem_timeout = 5000;
  {
    std::lock_guard<std::mutex> lk(hctx->mu);
    if (hctx->finished || hctx->cancelled) return;
    int64_t elapsed = ClusterNowMs() - hctx->start_ms;
    rem_timeout = std::max<int64_t>(200, (RpcBudget(hctx->plan.timeout_ms)) -
                                             elapsed);
    hctx->plan.phase1_req.remaining_timeout_ms = hctx->plan.timeout_ms > 0 ? rem_timeout : 0;
    hctx->phase1_pending = hctx->shards.size();
    hctx->saw_slot_moved = false;
    shards_copy = hctx->shards;
    base_req = hctx->plan.phase1_req;
  }

  for (const auto& ep : shards_copy) {
    RpcHybridPhase1Request shard_req = base_req;
    shard_req.assigned_slots = ep.assigned_slots;
    if (ep.is_myself) {
      GetSearchExecutor().Submit(
          [hctx, sidx = ep.shard_idx, nid = ep.node_id, local_req = std::move(shard_req)]() {
            RpcHybridPhase1Response resp = ExecuteLocalHybridPhase1(local_req);
            OnHybridPhase1ShardDone(hctx, sidx, nid, true, false, "", std::move(resp));
          });
    } else {
      std::string encoded_p1;
      EncodeHybridPhase1Request(shard_req, encoded_p1);
      mgr.RpcClient().SendAsync(
          ep.node_id, ep.ip, ep.rpc_port, RpcOpCode::kRpcHybridPhase1, encoded_p1, rem_timeout,
          [hctx, sidx = ep.shard_idx, nid = ep.node_id](RpcResponse r) {
            if (r.status != RpcStatus::kOk) {
              OnHybridPhase1ShardDone(hctx, sidx, nid, false,
                                      IsTransientRpcFailure(r.status, r.flags, r.error_msg),
                                      std::string(RpcStatusToString(r.status)) +
                                          (r.error_msg.empty() ? "" : (": " + r.error_msg)),
                                      {});
              return;
            }
            if (r.flags & kRpcFlagError) {
              std::string emsg = r.error_msg.empty() ? "remote hybrid error" : r.error_msg;
              OnHybridPhase1ShardDone(hctx, sidx, nid, false,
                                      IsTransientRpcFailure(r.status, r.flags, emsg), emsg, {});
              return;
            }
            RpcHybridPhase1Response hresp;
            if (!DecodeHybridPhase1Response(r.payload, hresp)) {
              OnHybridPhase1ShardDone(hctx, sidx, nid, false, false, "malformed hybrid response",
                                      {});
              return;
            }
            OnHybridPhase1ShardDone(hctx, sidx, nid, true, false, "", std::move(hresp));
          });
    }
  }
}

void OnHybridPhase0DfsDone(const std::shared_ptr<ClusterHybridContext>& hctx,
                           const std::string& node_id, bool ok, bool is_transient,
                           const std::string& err, RpcDfsTermStatsResponse&& resp) {
  bool launch_p1 = false;
  ValkeyModuleBlockedClient* to_unblock = nullptr;
  {
    std::lock_guard<std::mutex> lk(hctx->mu);
    if (hctx->finished || hctx->cancelled) return;
    if (!ok || !resp.ok) {
      bool allow_partial =
          hctx->on_timeout_return && (ok ? IsTransientAppError(resp.error_msg) : is_transient);
      if (!allow_partial) {
        if (hctx->error_msg.empty()) {
          std::string reason = !ok ? err : resp.error_msg;
          hctx->error_msg = "ERR cluster hybrid DFS failed (" +
                            (node_id.size() > 8 ? node_id.substr(0, 8) : node_id) + "): " + reason;
        }
      } else {
        ClusterManager::Instance().RecordPartialResult();
      }
    } else {
      hctx->dfs_shard_stats.push_back(std::move(resp.fields));
    }
    if (hctx->phase0_pending > 0) hctx->phase0_pending--;
    if (hctx->phase0_pending == 0 && !hctx->finished) {
      if (!hctx->error_msg.empty()) {
        hctx->finished = true;
        to_unblock = hctx->bc;
        hctx->bc = nullptr;
      } else {
        hctx->plan.phase1_req.global_bm25_stats =
            AggregateGlobalBm25FieldStats(hctx->dfs_shard_stats);
        launch_p1 = true;
      }
    }
  }
  if (to_unblock) {
    g_active_hybrids.Unblock(hctx, to_unblock);
    return;
  }
  if (launch_p1) {
    DispatchHybridPhase1(hctx);
  }
}

// ── Phase 69: FT.INFO Coordinator State Machine ──

struct ClusterInfoContext {
  ValkeyModuleBlockedClient* bc = nullptr;
  std::string index_name;
  bool on_timeout_return = false;

  std::mutex mu;
  size_t pending = 0;
  bool cancelled = false;
  bool finished = false;
  std::string error_msg;

  struct ShardInfoRow {
    std::string node_id;
    RpcInfoStatsResponse stats;
  };
  std::vector<ShardInfoRow> shard_rows;
};

BlockedClientRegistry<ClusterInfoContext> g_active_infos;

void ClusterInfoDisconnectCallback(ValkeyModuleCtx* /*ctx*/, ValkeyModuleBlockedClient* bc) {
  g_active_infos.OnDisconnect(bc);
}

int ClusterInfoReplyCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  auto* holder = static_cast<std::shared_ptr<ClusterInfoContext>*>(
      ValkeyModule_GetBlockedClientPrivateData(ctx));
  if (!holder || !(*holder)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR internal cluster info state missing");
  }
  auto& ictx = **holder;
  std::lock_guard<std::mutex> lk(ictx.mu);
  if (!ictx.error_msg.empty()) {
    return ValkeyModule_ReplyWithError(ctx, ictx.error_msg.c_str());
  }

  auto entry_ptr = GetIndexEntryShared(ictx.index_name);
  if (!entry_ptr) {
    return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
  }

  uint64_t total_docs = 0;
  uint64_t total_terms = 0;
  uint64_t total_inv_bytes = 0;
  uint64_t total_vec_bytes = 0;
  uint64_t total_cursor_idle = 0;
  uint64_t total_cursor_created = 0;
  uint64_t total_cursor_expired = 0;
  FieldFailures failures;
  bool any_indexing = false;
  double weighted_done = 0.0;
  double weighted_total = 0.0;

  std::sort(ictx.shard_rows.begin(), ictx.shard_rows.end(),
            [](const auto& a, const auto& b) { return a.node_id < b.node_id; });

  std::vector<std::tuple<std::string, uint64_t, bool, double>> shard_summary;
  shard_summary.reserve(ictx.shard_rows.size());

  for (const auto& sr : ictx.shard_rows) {
    const auto& st = sr.stats;
    total_docs += st.num_docs;
    total_terms += st.num_terms;
    total_inv_bytes += st.inverted_bytes;
    total_vec_bytes += st.vector_bytes;
    total_cursor_idle += st.cursor_idle;
    total_cursor_created += st.cursor_total_created;
    total_cursor_expired += st.cursor_total_expired;
    failures.vector += st.failures.vector;
    failures.geo += st.failures.geo;
    failures.shape += st.failures.shape;
    failures.json += st.failures.json;
    if (st.bg_indexing) any_indexing = true;

    if (st.bg_indexing && st.bg_total_keys > 0) {
      weighted_done += static_cast<double>(std::min(st.bg_scanned_keys, st.bg_total_keys));
      weighted_total += static_cast<double>(st.bg_total_keys);
    } else if (!st.bg_indexing) {
      double w = static_cast<double>(std::max<uint64_t>(st.num_docs, 1));
      weighted_done += w;
      weighted_total += w;
    } else {
      weighted_done += std::clamp(st.percent_indexed, 0.0, 1.0);
      weighted_total += 1.0;
    }

    shard_summary.emplace_back(sr.node_id, st.num_docs, st.bg_indexing, st.percent_indexed);
  }

  double global_pct = 1.0;
  if (any_indexing) {
    global_pct = (weighted_total > 0.0) ? (weighted_done / weighted_total) : 0.0;
    if (global_pct < 0.0) global_pct = 0.0;
    if (global_pct > 0.99) global_pct = 0.99;
  }

  std::shared_lock<std::shared_mutex> idx_lk(entry_ptr->Mutex());
  ReplyWithIndexInfo(ctx, *entry_ptr, total_docs, total_terms, total_inv_bytes, total_vec_bytes,
                     any_indexing, global_pct, total_cursor_idle, total_cursor_created,
                     total_cursor_expired, failures, &shard_summary);
  return VALKEYMODULE_OK;
}

// ── Phase 69: FT.TAGVALS Coordinator State Machine ──

struct ClusterTagValsContext {
  ValkeyModuleBlockedClient* bc = nullptr;
  bool on_timeout_return = false;

  std::mutex mu;
  size_t pending = 0;
  bool cancelled = false;
  bool finished = false;
  std::string error_msg;
  std::set<std::string> all_tags;
};

BlockedClientRegistry<ClusterTagValsContext> g_active_tagvals;

void ClusterTagValsDisconnectCallback(ValkeyModuleCtx* /*ctx*/, ValkeyModuleBlockedClient* bc) {
  g_active_tagvals.OnDisconnect(bc);
}

int ClusterTagValsReplyCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  auto* holder = static_cast<std::shared_ptr<ClusterTagValsContext>*>(
      ValkeyModule_GetBlockedClientPrivateData(ctx));
  if (!holder || !(*holder)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR internal cluster tagvals state missing");
  }
  auto& tctx = **holder;
  std::lock_guard<std::mutex> lk(tctx.mu);
  if (!tctx.error_msg.empty()) {
    return ValkeyModule_ReplyWithError(ctx, tctx.error_msg.c_str());
  }
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(tctx.all_tags.size()));
  for (const auto& t : tctx.all_tags) {
    ValkeyModule_ReplyWithStringBuffer(ctx, t.data(), t.size());
  }
  return VALKEYMODULE_OK;
}

// ── Phase 69: FT.SPELLCHECK Coordinator State Machine ──

struct ClusterSpellCheckContext {
  ValkeyModuleBlockedClient* bc = nullptr;
  RpcSpellCheckRequest req;
  bool on_timeout_return = false;

  std::mutex mu;
  size_t pending = 0;
  bool cancelled = false;
  bool finished = false;
  std::string error_msg;

  std::unordered_set<std::string> known_terms;
  std::unordered_map<std::string, std::unordered_map<std::string, double>> scores_by_term;

  struct SpellOut {
    std::string term;
    std::vector<std::pair<double, std::string>> suggestions;
  };
  std::vector<SpellOut> final_results;
};

BlockedClientRegistry<ClusterSpellCheckContext> g_active_spellchecks;

void ClusterSpellCheckDisconnectCallback(ValkeyModuleCtx* /*ctx*/, ValkeyModuleBlockedClient* bc) {
  g_active_spellchecks.OnDisconnect(bc);
}

int ClusterSpellCheckReplyCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/,
                                   int /*argc*/) {
  auto* holder = static_cast<std::shared_ptr<ClusterSpellCheckContext>*>(
      ValkeyModule_GetBlockedClientPrivateData(ctx));
  if (!holder || !(*holder)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR internal cluster spellcheck state missing");
  }
  auto& sctx = **holder;
  std::lock_guard<std::mutex> lk(sctx.mu);
  if (!sctx.error_msg.empty()) {
    return ValkeyModule_ReplyWithError(ctx, sctx.error_msg.c_str());
  }

  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(sctx.final_results.size()));
  for (const auto& ss : sctx.final_results) {
    ValkeyModule_ReplyWithArray(ctx, 3);
    ValkeyModule_ReplyWithSimpleString(ctx, "TERM");
    ValkeyModule_ReplyWithStringBuffer(ctx, ss.term.data(), ss.term.size());
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(ss.suggestions.size()));
    for (const auto& [sc, sug] : ss.suggestions) {
      ValkeyModule_ReplyWithArray(ctx, 2);
      auto score_str = std::to_string(sc);
      ValkeyModule_ReplyWithStringBuffer(ctx, score_str.data(), score_str.size());
      ValkeyModule_ReplyWithStringBuffer(ctx, sug.data(), sug.size());
    }
  }
  return VALKEYMODULE_OK;
}

// ── Phase 69: FT.SUG* Coordinator Forwarding State Machine ──

struct ClusterSuggestContext {
  ValkeyModuleBlockedClient* bc = nullptr;
  ClusterSuggestPlan plan;

  std::mutex mu;
  bool cancelled = false;
  bool finished = false;
  std::string error_msg;
  RpcSuggestResponse resp;
};

BlockedClientRegistry<ClusterSuggestContext> g_active_suggests;

void ClusterSuggestDisconnectCallback(ValkeyModuleCtx* /*ctx*/, ValkeyModuleBlockedClient* bc) {
  g_active_suggests.OnDisconnect(bc);
}

int ClusterSuggestReplyCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  auto* holder = static_cast<std::shared_ptr<ClusterSuggestContext>*>(
      ValkeyModule_GetBlockedClientPrivateData(ctx));
  if (!holder || !(*holder)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR internal cluster suggest state missing");
  }
  auto& sctx = **holder;
  std::lock_guard<std::mutex> lk(sctx.mu);
  if (!sctx.error_msg.empty()) {
    return ValkeyModule_ReplyWithError(ctx, sctx.error_msg.c_str());
  }
  if (MatchArg(sctx.plan.cmd_name, "FT.SUGGET")) {
    long mult = 1 + (sctx.plan.sugget_withscores ? 1 : 0) +
                (sctx.plan.sugget_withpayloads ? 1 : 0);
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(sctx.resp.entries.size()) * mult);
    for (const auto& e : sctx.resp.entries) {
      ValkeyModule_ReplyWithStringBuffer(ctx, e.str.data(), e.str.size());
      if (sctx.plan.sugget_withscores) {
        std::string sc = std::to_string(e.score);
        ValkeyModule_ReplyWithStringBuffer(ctx, sc.data(), sc.size());
      }
      if (sctx.plan.sugget_withpayloads) {
        ValkeyModule_ReplyWithStringBuffer(ctx, e.payload.data(), e.payload.size());
      }
    }
    return VALKEYMODULE_OK;
  }
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sctx.resp.int_reply));
}

// ── Phase 69: FT.PROFILE <idx> SEARCH Coordinator State Machine ──

struct ClusterProfileSearchContext {
  ValkeyModuleBlockedClient* bc = nullptr;
  ClusterProfileSearchPlan plan;
  std::vector<SearchShardEndpoint> shards;
  int64_t scatter_start_us = 0;
  bool on_timeout_return = false;

  std::mutex mu;
  size_t pending = 0;
  bool cancelled = false;
  bool finished = false;
  std::string error_msg;

  MergeSortMode sort_mode = MergeSortMode::kDocIdAsc;
  bool sort_mode_set = false;
  std::vector<ShardPhase1Slice> slices;

  struct ShardTiming {
    std::string node_id;
    uint64_t hits = 0;
    double elapsed_us = 0.0;
  };
  std::vector<ShardTiming> shard_timings;
  double scatter_time_us = 0.0;
  double merge_time_us = 0.0;
  uint64_t total_matched = 0;
  std::vector<std::string> winner_ids;
};

BlockedClientRegistry<ClusterProfileSearchContext> g_active_profiles;

void ClusterProfileDisconnectCallback(ValkeyModuleCtx* /*ctx*/, ValkeyModuleBlockedClient* bc) {
  g_active_profiles.OnDisconnect(bc);
}

int ClusterProfileReplyCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  auto* holder = static_cast<std::shared_ptr<ClusterProfileSearchContext>*>(
      ValkeyModule_GetBlockedClientPrivateData(ctx));
  if (!holder || !(*holder)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR internal cluster profile state missing");
  }
  auto& pctx = **holder;
  std::lock_guard<std::mutex> lk(pctx.mu);
  if (!pctx.error_msg.empty()) {
    return ValkeyModule_ReplyWithError(ctx, pctx.error_msg.c_str());
  }

  double total_us = pctx.plan.parse_time_us + pctx.scatter_time_us + pctx.merge_time_us;

  ValkeyModule_ReplyWithArray(ctx, 2);

  // Results (matching doc_ids)
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(pctx.winner_ids.size()));
  for (const auto& id : pctx.winner_ids) {
    ValkeyModule_ReplyWithStringBuffer(ctx, id.data(), id.size());
  }

  // Profile info (includes all standalone keys + cluster scatter/merge/per-shard breakdown)
  ValkeyModule_ReplyWithArray(ctx, 14);
  ValkeyModule_ReplyWithSimpleString(ctx, "parse_time_us");
  ValkeyModule_ReplyWithCString(ctx, std::to_string(pctx.plan.parse_time_us).c_str());
  ValkeyModule_ReplyWithSimpleString(ctx, "scatter_time_us");
  ValkeyModule_ReplyWithCString(ctx, std::to_string(pctx.scatter_time_us).c_str());
  ValkeyModule_ReplyWithSimpleString(ctx, "merge_time_us");
  ValkeyModule_ReplyWithCString(ctx, std::to_string(pctx.merge_time_us).c_str());
  ValkeyModule_ReplyWithSimpleString(ctx, "total_time_us");
  ValkeyModule_ReplyWithCString(ctx, std::to_string(total_us).c_str());
  ValkeyModule_ReplyWithSimpleString(ctx, "total_docs");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(pctx.total_matched));
  ValkeyModule_ReplyWithSimpleString(ctx, "result_count");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(pctx.winner_ids.size()));
  ValkeyModule_ReplyWithSimpleString(ctx, "shards");
  std::sort(pctx.shard_timings.begin(), pctx.shard_timings.end(),
            [](const auto& a, const auto& b) { return a.node_id < b.node_id; });
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(pctx.shard_timings.size()));
  for (const auto& st : pctx.shard_timings) {
    ValkeyModule_ReplyWithArray(ctx, 6);
    ValkeyModule_ReplyWithSimpleString(ctx, "node_id");
    ValkeyModule_ReplyWithCString(ctx, st.node_id.c_str());
    ValkeyModule_ReplyWithSimpleString(ctx, "hits");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(st.hits));
    ValkeyModule_ReplyWithSimpleString(ctx, "time_us");
    ValkeyModule_ReplyWithCString(ctx, std::to_string(st.elapsed_us).c_str());
  }
  return VALKEYMODULE_OK;
}

// ============================================================================
// Phase 70: FT.AGGREGATE Two-Phase Map-Reduce & FT.CURSOR Forwarding Handlers
// ============================================================================

void HandleAggMapRequest(const RpcFrame& req_frame, const std::string& /*peer_ip*/,
                         ClusterRpcServer::ResponseSender send_resp) {
  RpcAggMapRequest req;
  if (!DecodeAggMapRequest(req_frame.payload, req)) {
    RpcAggMapResponse resp;
    resp.ok = false;
    resp.error_msg = "malformed AggMap request";
    std::string out;
    EncodeAggMapResponse(resp, out);
    send_resp(RpcOpCode::kRpcAggMapResp, kRpcFlagNone, std::move(out));
    return;
  }
  GetSearchExecutor().Submit(
      [req = std::move(req), send_resp = std::move(send_resp)]() mutable {
        RpcAggMapResponse resp = ExecuteLocalAggMap(req);
        std::string out;
        EncodeAggMapResponse(resp, out);
        send_resp(RpcOpCode::kRpcAggMapResp, kRpcFlagNone, std::move(out));
      });
}

void HandleCursorRequest(const RpcFrame& req_frame, const std::string& /*peer_ip*/,
                         ClusterRpcServer::ResponseSender send_resp) {
  RpcCursorRequest req;
  if (!DecodeCursorRequest(req_frame.payload, req)) {
    RpcCursorResponse resp;
    resp.ok = false;
    resp.error_msg = "malformed Cursor request";
    std::string out;
    EncodeCursorResponse(resp, out);
    send_resp(RpcOpCode::kRpcCursorResp, kRpcFlagNone, std::move(out));
    return;
  }
  GetSearchExecutor().Submit(
      [req = std::move(req), send_resp = std::move(send_resp)]() mutable {
        RpcCursorResponse resp = ExecuteLocalCursorOp(req);
        std::string out;
        EncodeCursorResponse(resp, out);
        send_resp(RpcOpCode::kRpcCursorResp, kRpcFlagNone, std::move(out));
      });
}

struct ClusterAggContext {
  ValkeyModuleBlockedClient* bc = nullptr;
  ClusterAggPlan plan;
  std::vector<SearchShardEndpoint> shards;
  int64_t start_ms = 0;
  bool on_timeout_return = false;

  std::mutex mu;
  size_t pending = 0;
  bool cancelled = false;
  bool finished = false;
  std::string error_msg;

  struct ShardAggResult {
    uint32_t shard_idx = 0;
    RpcAggMapResponse resp;
  };
  bool saw_slot_moved = false;
  int slot_moved_retries = 0;
  std::vector<ShardAggResult> shard_results;

  // Final post-Reduce rows
  std::vector<AggRow> final_rows;
};

BlockedClientRegistry<ClusterAggContext> g_active_aggs;

void ClusterAggDisconnectCallback(ValkeyModuleCtx* /*ctx*/, ValkeyModuleBlockedClient* bc) {
  g_active_aggs.OnDisconnect(bc);
}

int ClusterAggReplyCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  auto* holder = static_cast<std::shared_ptr<ClusterAggContext>*>(
      ValkeyModule_GetBlockedClientPrivateData(ctx));
  if (!holder || !(*holder)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR internal cluster aggregate state missing");
  }
  auto& actx = **holder;
  std::lock_guard<std::mutex> lk(actx.mu);
  if (!actx.error_msg.empty()) {
    return ValkeyModule_ReplyWithError(ctx, actx.error_msg.c_str());
  }

  if (actx.plan.with_cursor) {
    if (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_OOM) {
      return ValkeyModule_ReplyWithError(
          ctx, "OOM command not allowed when used memory > 'maxmemory'.");
    }
    int64_t now_ms = NowMs();
    uint64_t cid = 0;
    {
      // A DROP followed by CREATE may have completed while shards were running.
      std::shared_lock<std::shared_mutex> table_lk(GetIndicesMutex());
      auto owner = GetIndices().find(actx.plan.map_req.index_name);
      if (owner == GetIndices().end() || owner->second != actx.plan.cursor_owner.lock()) {
        return ValkeyModule_ReplyWithError(ctx, "ERR index changed during aggregation");
      }
      std::lock_guard<std::mutex> clk(GetCursorsMutex());
      PurgeExpiredCursorsLocked(now_ms);
      size_t idx_cursors = 0;
      for (const auto& [id, c] : GetCursors()) {
        if (c.index_name == actx.plan.map_req.index_name) idx_cursors++;
      }
      if (idx_cursors >= kMaxCursorsPerIndex) {
        return ValkeyModule_ReplyWithError(ctx, "ERR too many active cursors");
      }
      cid = MakeClusterCursorId(ClusterManager::Instance().MyNodeId(), NextCursorId());
      AggCursor cursor;
      cursor.index_name = actx.plan.map_req.index_name;
      cursor.list_fields = actx.plan.list_fields;
      cursor.rows.reserve(actx.final_rows.size());
      for (const auto& r : actx.final_rows) {
        gemini_search::RmStringMap<gemini_search::RmString> rm_row;
        rm_row.reserve(r.size());
        for (const auto& [rk, rv] : r) {
          rm_row.emplace(gemini_search::ToRmString(rk), gemini_search::ToRmString(rv));
        }
        cursor.rows.push_back(std::move(rm_row));
      }
      cursor.pos = 0;
      cursor.batch_size = actx.plan.cursor_count;
      cursor.last_access_ms = now_ms;
      cursor.max_idle_ms = actx.plan.cursor_max_idle_ms;
      GetCursors()[cid] = std::move(cursor);
    }

    RpcCursorRequest rreq;
    rreq.op = kRpcCursorOpRead;
    rreq.index_name = actx.plan.map_req.index_name;
    rreq.cursor_id = cid;
    auto bresp = ExecuteLocalCursorOp(rreq);
    ValkeyModule_ReplyWithArray(ctx, 2);
    if (IsResp3Client(ctx)) {
      ValkeyModule_ReplyWithMap(ctx, 3);
      ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(bresp.rows.size()));
      ValkeyModule_ReplyWithSimpleString(ctx, "results");
      ValkeyModule_ReplyWithArray(ctx, static_cast<long>(bresp.rows.size()));
      for (const auto& row : bresp.rows) {
        ValkeyModule_ReplyWithMap(ctx, 1);
        ValkeyModule_ReplyWithSimpleString(ctx, "extra_attributes");
        ValkeyModule_ReplyWithMap(ctx, static_cast<long>(row.size()));
        for (const auto& [k, v] : row) {
          ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
          ReplyAggFieldValue(ctx, v, bresp.list_fields.count(k));
        }
      }
      ValkeyModule_ReplyWithSimpleString(ctx, "warning");
      ValkeyModule_ReplyWithArray(ctx, 0);
    } else {
      ValkeyModule_ReplyWithArray(ctx, 1 + static_cast<long>(bresp.rows.size()));
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(bresp.rows.size()));
      for (const auto& row : bresp.rows) {
        ValkeyModule_ReplyWithArray(ctx, static_cast<long>(row.size()) * 2);
        for (const auto& [k, v] : row) {
          ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
          ReplyAggFieldValue(ctx, v, bresp.list_fields.count(k));
        }
      }
    }
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(bresp.next_cursor_id));
    return VALKEYMODULE_OK;
  }

  if (IsResp3Client(ctx)) {
    ValkeyModule_ReplyWithMap(ctx, 3);
    ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(actx.final_rows.size()));
    ValkeyModule_ReplyWithSimpleString(ctx, "results");
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(actx.final_rows.size()));
    for (const auto& row : actx.final_rows) {
      std::vector<std::string> keys;
      keys.reserve(row.size());
      for (const auto& [k, v] : row) keys.push_back(k);
      std::sort(keys.begin(), keys.end());
      ValkeyModule_ReplyWithMap(ctx, 1);
      ValkeyModule_ReplyWithSimpleString(ctx, "extra_attributes");
      ValkeyModule_ReplyWithMap(ctx, static_cast<long>(keys.size()));
      for (const auto& k : keys) {
        ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
        ReplyAggFieldValue(ctx, row.at(k), actx.plan.list_fields.count(k));
      }
    }
    ValkeyModule_ReplyWithSimpleString(ctx, "warning");
    ValkeyModule_ReplyWithArray(ctx, 0);
    return VALKEYMODULE_OK;
  }
  ValkeyModule_ReplyWithArray(ctx, 1 + static_cast<long>(actx.final_rows.size()));
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(actx.final_rows.size()));
  for (const auto& row : actx.final_rows) {
    std::vector<std::string> keys;
    keys.reserve(row.size());
    for (const auto& [k, v] : row) keys.push_back(k);
    std::sort(keys.begin(), keys.end());
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(keys.size()) * 2);
    for (const auto& k : keys) {
      ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
      ReplyAggFieldValue(ctx, row.at(k), actx.plan.list_fields.count(k));
    }
  }
  return VALKEYMODULE_OK;
}

struct ClusterCursorContext {
  ValkeyModuleBlockedClient* bc = nullptr;
  uint8_t op = kRpcCursorOpRead;

  std::mutex mu;
  bool cancelled = false;
  bool finished = false;
  std::string error_msg;
  RpcCursorResponse resp;
};

BlockedClientRegistry<ClusterCursorContext> g_active_cursors;

void ClusterCursorDisconnectCallback(ValkeyModuleCtx* /*ctx*/, ValkeyModuleBlockedClient* bc) {
  g_active_cursors.OnDisconnect(bc);
}

int ClusterCursorReplyCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  auto* holder = static_cast<std::shared_ptr<ClusterCursorContext>*>(
      ValkeyModule_GetBlockedClientPrivateData(ctx));
  if (!holder || !(*holder)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR internal cluster cursor state missing");
  }
  auto& cctx = **holder;
  std::lock_guard<std::mutex> lk(cctx.mu);
  if (!cctx.error_msg.empty()) {
    return ValkeyModule_ReplyWithError(ctx, cctx.error_msg.c_str());
  }
  if (cctx.op == kRpcCursorOpDel) {
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }
  ValkeyModule_ReplyWithArray(ctx, 2);
  ValkeyModule_ReplyWithArray(ctx, 1 + static_cast<long>(cctx.resp.rows.size()));
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(cctx.resp.rows.size()));
  for (const auto& row : cctx.resp.rows) {
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(row.size()) * 2);
    for (const auto& [k, v] : row) {
      ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
      ReplyAggFieldValue(ctx, v, cctx.resp.list_fields.count(k));
    }
  }
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(cctx.resp.next_cursor_id));
  return VALKEYMODULE_OK;
}

}  // namespace

bool HasDdlReservation() { return DdlReserved(); }

void RegisterClusterCoordinatorHandlers() {
  auto& mgr = ClusterManager::Instance();
  mgr.RegisterRpcHandler(RpcOpCode::kRpcDdlCreate, HandleRemoteDdlRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcDdlDrop, HandleRemoteDdlRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcDdlAlter, HandleRemoteDdlRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcDdlAlias, HandleRemoteDdlRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcDdlSyn, HandleRemoteDdlRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcDdlDict, HandleRemoteDdlRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcSchemaSyncReq, HandleSchemaSyncRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcSearchPhase1, HandleSearchPhase1Request);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcFetchDocs, HandleFetchDocsRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcDfsTermStats, HandleDfsTermStatsRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcHybridPhase1, HandleHybridPhase1Request);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcInfoStats, HandleInfoStatsRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcTagVals, HandleTagValsRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcSpellCheck, HandleSpellCheckRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcSuggest, HandleSuggestRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcAggMap, HandleAggMapRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcCursor, HandleCursorRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcSlotSkipMembers, HandleSlotSkipMembersRequest);
  mgr.RegisterRpcHandler(RpcOpCode::kRpcSlotSkipMembersAck, HandleSlotSkipMembersAckRequest);
}

namespace {

void FinishDdl(const std::shared_ptr<ClusterDdlContext>& ddl) {
  ValkeyModuleBlockedClient* bc;
  {
    std::lock_guard<std::mutex> lock(ddl->mu);
    bc = ddl->bc;
    ddl->bc = nullptr;
  }
  g_active_ddls.Unblock(ddl, bc);
}

void SendDdlPhase(const std::shared_ptr<ClusterDdlContext>& ddl);

void DecideDdl(const std::shared_ptr<ClusterDdlContext>& ddl) {
  auto& mgr = ClusterManager::Instance();
  {
    DetachedCtxGuard guard(mgr);
    std::lock_guard<std::mutex> lock(ddl->mu);
    if (!guard) ddl->failure = "ERR detached context unavailable";
    if (ddl->cancelled) ddl->failure = "ERR client disconnected before commit";
    if (ddl->failure.empty()) {
      ValkeyModule_SelectDb(guard.get(), 0);
      ddl->req.schema_epoch = std::max(ddl->highest_epoch, mgr.GetSchemaEpoch()) + 1;
      ddl->req.flags = kDdlCommit;
      std::string err;
      if (!ApplyDdlPhase(guard.get(), ddl->req, ddl->int_reply, err)) {
        ddl->failure = "ERR cluster DDL failed on coordinator: " + err;
      }
    }
    if (!ddl->failure.empty()) {
      ddl->req.flags = kDdlAbort;
      if (guard && OwnsReservation(ddl->req)) reservation = {};
    }
  }
  SendDdlPhase(ddl);
}

void SendDdlPhase(const std::shared_ptr<ClusterDdlContext>& ddl) {
  auto& mgr = ClusterManager::Instance();
  const auto phase = ddl->req.flags;
  std::string payload;
  EncodeDdlRequest(ddl->req, payload);
  ddl->pending = ddl->peers.size();
  const auto remaining = phase == kDdlPrepare
      ? std::max<int64_t>(1, ddl->req.deadline_ms - ValkeyModule_Milliseconds())
      : static_cast<int64_t>(GetClusterQueryTimeoutMs());
  for (const auto& peer : ddl->peers) {
    mgr.RpcClient().SendAsync(peer.node_id, peer.ip, peer.rpc_port, ddl->opcode, payload, remaining,
        [ddl, phase, id = peer.node_id](RpcResponse response) {
          RpcDdlResponse ack;
          const bool ok = response.status == RpcStatus::kOk && !(response.flags & kRpcFlagError) &&
                          DecodeDdlResponse(response.payload, ack) && ack.ok;
          {
            std::lock_guard<std::mutex> lock(ddl->mu);
            if (!ok && ddl->failure.empty()) {
              const auto reason = ack.error_msg.empty() ? RpcStatusToString(response.status) : ack.error_msg;
              ddl->failure = phase == kDdlCommit
                  ? "ERR cluster DDL committed locally, acknowledgement missing from " + id + ": " + reason
                  : "ERR cluster DDL failed on " + id + ": " + reason;
            }
            ddl->highest_epoch = std::max(ddl->highest_epoch, ack.applied_epoch);
            if (--ddl->pending) return;
          }
          if (phase == kDdlPrepare) {
            GetSearchExecutor().Submit([ddl] { DecideDdl(ddl); });
          } else {
            // After the decision a lost acknowledgement cannot safely be
            // undone. The committed higher epoch is the recovery source.
            if (phase == kDdlCommit) {
              GetSearchExecutor().Submit([] {
                auto& manager = ClusterManager::Instance();
                DetachedCtxGuard guard(manager);
                if (guard) manager.BroadcastHello(guard.get(), false);
              });
            }
            FinishDdl(ddl);
          }
        });
  }
}

}  // namespace

int ExecuteClusterDdl(ValkeyModuleCtx* ctx, RpcOpCode opcode, const std::string& cmd_name,
                      const std::vector<std::string>& args, bool reply_integer) {
  auto& mgr = ClusterManager::Instance();
  mgr.RefreshTopology(ctx);
  auto topo = mgr.GetTopology();

  if (!topo || topo->masters.empty()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR cluster DDL topology unavailable");
  }
  if (DdlReserved()) return ValkeyModule_ReplyWithError(ctx, "ERR cluster DDL already in progress");
  if (MatchArg(cmd_name, "FT.DROPINDEX") && args.size() >= 2 && MatchArg(args[1], "DD") &&
      HasPendingSkipSyncForIndex(args[0])) {
    return ValkeyModule_ReplyWithError(
        ctx, "ERR cannot execute FT.DROPINDEX DD while SKIPINITIALSCAN membership sync is pending");
  }
  std::vector<DdlPeerEndpoint> remote_masters;
  {
    for (const auto& m : topo->masters) {
      if (m.is_myself) continue;
      if (!m.is_healthy) return ValkeyModule_ReplyWithError(ctx, "ERR cluster DDL primary unavailable");
      if (!m.rpc_port_discovered || m.rpc_port <= 0 || m.ip.empty()) {
        std::string msg = "ERR cluster shard RPC endpoint not ready (" +
                          (m.node_id.size() > 8 ? m.node_id.substr(0, 8) : m.node_id) + ")";
        return ValkeyModule_ReplyWithError(ctx, msg.c_str());
      }
      remote_masters.push_back({m.node_id, m.ip, m.rpc_port});
    }
  }

  // Single-primary cluster.
  if (remote_masters.empty()) {
    int64_t int_reply = 0;
    std::string err;
    uint64_t next_epoch = mgr.GetSchemaEpoch() + 1;
    if (!ApplyLocalDdlCommand(ctx, cmd_name, args, /*is_cluster_mode=*/true,
                              /*is_rollback=*/false, int_reply, err, next_epoch)) {
      return ValkeyModule_ReplyWithError(ctx, err.c_str());
    }
    ReplicateDdlCommand(ctx, cmd_name, args);
    if (MatchArg(cmd_name, "FT.CREATE") && !args.empty()) {
      ReplicateDdlCommand(ctx, "FT._IDXID", {args[0], std::to_string(next_epoch)});
    }
    PersistAndReplicateSchemaEpoch(ctx, next_epoch);
    mgr.BroadcastHello(ctx, /*request_reply=*/false);
    if (reply_integer) {
      return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(int_reply));
    }
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  auto ddl = std::make_shared<ClusterDdlContext>();
  ddl->opcode = opcode;
  ddl->peers = std::move(remote_masters);
  ddl->reply_integer = reply_integer;
  const auto timeout_ms = static_cast<int64_t>(GetClusterQueryTimeoutMs());
  auto& req = ddl->req;
  req.coordinator_node_id = mgr.MyNodeId();
  req.cmd_name = cmd_name;
  req.args = args;
  req.flags = kDdlPrepare;
  req.transaction = ++next_transaction;
  req.schema_digest = CurrentSchemaDigest();
  req.deadline_ms = SaturatingAddMs(ValkeyModule_Milliseconds(), timeout_ms);
  auto* bc = ValkeyModule_BlockClient(ctx, ClusterDdlReplyCallback, ClusterDdlTimeoutCallback,
                                     ClusterDdlFreePrivData, 0);
  if (!bc) return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for cluster DDL");
  reservation = req;
  // The coordinator must still decide before its original prepare deadline.
  reservation_until = req.deadline_ms;
  ddl->bc = bc;
  g_active_ddls.Register(bc, ddl);
  ValkeyModule_SetDisconnectCallback(bc, ClusterDdlDisconnectCallback);
  SendDdlPhase(ddl);
  return VALKEYMODULE_OK;
}

SlotSkipMembersFetchResult FetchSlotSkipMembersFromPeerSync(
    const ShardNodeInfo& source_peer,
    const std::string& job_name,
    const std::vector<std::pair<uint16_t, uint16_t>>& slot_ranges,
    int64_t timeout_ms) {
  SlotSkipMembersFetchResult res;
  if (slot_ranges.empty()) {
    res.ok = true;
    return res;
  }
  if (job_name.empty()) return res;
  auto& mgr = ClusterManager::Instance();
  if (mgr.IsShuttingDown()) return res;

  const bool is_local = source_peer.is_myself || (source_peer.node_id == mgr.MyNodeId());
  if (!is_local &&
      (!source_peer.rpc_port_discovered || source_peer.rpc_port <= 0 || source_peer.ip.empty())) {
    return res;
  }

  constexpr uint64_t kDefaultPageBytes = 4ULL * 1024ULL * 1024ULL;
  constexpr size_t kMaxPagesPerPeer = 10000;
  const int64_t deadline_ms = ClusterNowMs() + std::max<int64_t>(200, timeout_ms);

  uint64_t offset = 0;
  std::map<SkipIndexRef, std::unordered_set<std::string>> merged_members;
  std::map<std::pair<std::string, std::string>, std::vector<std::pair<uint16_t, uint16_t>>>
      merged_upstreams;
  for (size_t page = 0; page < kMaxPagesPerPeer; ++page) {
    int64_t rem_ms = deadline_ms - ClusterNowMs();
    if (rem_ms <= 0) return res;

    RpcSlotSkipMembersRequest req;
    req.job_name = job_name;
    req.slot_ranges = slot_ranges;
    req.offset = offset;
    req.max_bytes = kDefaultPageBytes;

    RpcSlotSkipMembersResponse resp;
    if (is_local) {
      resp = CollectLocalSlotSkipMembers(req);
      if (!resp.ok) return res;
    } else {
      std::string encoded;
      EncodeSlotSkipMembersRequest(req, encoded);
      auto prom = std::make_shared<std::promise<std::pair<bool, RpcSlotSkipMembersResponse>>>();
      auto fut = prom->get_future();
      mgr.RpcClient().SendAsync(
          source_peer.node_id, source_peer.ip, source_peer.rpc_port,
          RpcOpCode::kRpcSlotSkipMembers, encoded, rem_ms,
          [prom](RpcResponse r) {
            RpcSlotSkipMembersResponse rresp;
            bool ok = (r.status == RpcStatus::kOk) && ((r.flags & kRpcFlagError) == 0) &&
                      DecodeSlotSkipMembersResponse(r.payload, rresp) && rresp.ok;
            prom->set_value({ok, std::move(rresp)});
          });
      if (fut.wait_for(std::chrono::milliseconds(rem_ms + 200)) != std::future_status::ready) {
        return res;
      }
      auto [ok, rresp] = fut.get();
      if (!ok) return res;
      resp = std::move(rresp);
    }

    for (auto& item : resp.index_members) {
      auto& dst = merged_members[SkipIndexRef{item.index_name, item.instance_id}];
      for (auto& d : item.doc_ids) dst.insert(std::move(d));
    }
    for (const auto& u : resp.upstreams) {
      if (u.job_name.empty() || u.slot_ranges.empty()) continue;
      auto& dst_ranges = merged_upstreams[{u.job_name, u.source_node_id}];
      dst_ranges = UnionSlotRanges(dst_ranges, u.slot_ranges);
    }
    if (!resp.has_more) {
      res.members.reserve(merged_members.size());
      for (auto& [ref, docs] : merged_members) {
        RpcSlotSkipIndexMembers item;
        item.index_name = ref.name;
        item.instance_id = ref.instance_id;
        item.doc_ids.assign(docs.begin(), docs.end());
        res.members.push_back(std::move(item));
      }
      res.upstreams.reserve(merged_upstreams.size());
      for (auto& [key, ranges] : merged_upstreams) {
        res.upstreams.push_back(RpcSkipSyncUpstream{key.first, key.second, std::move(ranges)});
      }
      res.ok = true;
      return res;
    }
    if (resp.next_offset <= offset || page + 1 == kMaxPagesPerPeer) return res;
    offset = resp.next_offset;
  }
  return res;
}

void SendSlotSkipMembersAckAsync(const std::string& target_node_id, const std::string& job_name,
                                 const std::vector<std::pair<uint16_t, uint16_t>>& slot_ranges) {
  if (target_node_id.empty() || job_name.empty()) return;
  auto& mgr = ClusterManager::Instance();
  if (mgr.IsShuttingDown()) return;
  auto topo = mgr.GetTopology();
  if (!topo) return;
  const ShardNodeInfo* peer = nullptr;
  for (const auto& n : topo->nodes) {
    if (n.node_id == target_node_id) {
      peer = &n;
      break;
    }
  }
  if (!peer || peer->is_myself || !peer->rpc_port_discovered || peer->rpc_port <= 0 ||
      peer->ip.empty()) {
    return;
  }
  RpcSlotSkipMembersAckRequest req{job_name, slot_ranges, mgr.MyNodeId()};
  std::string encoded;
  EncodeSlotSkipMembersAckRequest(req, encoded);
  mgr.RpcClient().SendAsync(peer->node_id, peer->ip, peer->rpc_port,
                            RpcOpCode::kRpcSlotSkipMembersAck, encoded, 2000,
                            [](RpcResponse) {});
}

void TriggerSchemaSyncIfNeeded(ValkeyModuleCtx* /*ctx*/) {
  auto& mgr = ClusterManager::Instance();
  if (!mgr.IsClusterMode() || mgr.IsShuttingDown()) return;

  auto topo = mgr.GetTopology();
  if (!topo) return;

  // Replicas receive schema mutations strictly via Redis replication stream from their Master.
  bool myself_is_master = false;
  for (const auto& m : topo->masters) {
    if (m.is_myself) {
      myself_is_master = true;
      break;
    }
  }
  if (!myself_is_master || !mgr.IsClusterEnabled() || DdlReserved()) return;

  uint64_t local_epoch = mgr.GetSchemaEpoch();
  const ShardNodeInfo* best_peer = nullptr;
  // Only sync schema from healthy Master nodes (never Replicas).
  for (const auto& n : topo->masters) {
    if (n.is_myself || !n.is_healthy || !n.rpc_port_discovered || n.rpc_port <= 0 || n.ip.empty()) {
      continue;
    }
    // For equal clocks choose a deterministic source, never a replica.
    if (n.schema_epoch > local_epoch || (n.schema_epoch == local_epoch && n.node_id < mgr.MyNodeId())) {
      if (!best_peer || n.schema_epoch > best_peer->schema_epoch ||
          (n.schema_epoch == best_peer->schema_epoch && n.node_id < best_peer->node_id)) {
        best_peer = &n;
      }
    }
  }
  if (!best_peer) return;

  int64_t now = ClusterNowMs();
  int64_t last = g_last_schema_sync_ms.load(std::memory_order_acquire);
  const bool equal_epoch = best_peer->schema_epoch == local_epoch;
  if (now - last < (equal_epoch ? 5000 : kSchemaSyncRetryCooldownMs)) return;

  bool expected = false;
  if (!g_schema_sync_in_flight.compare_exchange_strong(expected, true,
                                                       std::memory_order_acq_rel)) {
    return;
  }
  g_last_schema_sync_ms.store(now, std::memory_order_release);

  RpcSchemaSyncRequest req;
  req.requester_node_id = mgr.MyNodeId();
  req.local_schema_epoch = local_epoch;
  if (equal_epoch) req.schema_digest = CurrentSchemaDigest();
  std::string encoded;
  EncodeSchemaSyncRequest(req, encoded);

  int64_t timeout_ms = static_cast<int64_t>(GetClusterQueryTimeoutMs());
  mgr.RpcClient().SendAsync(
      best_peer->node_id, best_peer->ip, best_peer->rpc_port, RpcOpCode::kRpcSchemaSyncReq,
      encoded, timeout_ms, [source = best_peer->node_id](RpcResponse resp) {
        if (resp.status != RpcStatus::kOk || (resp.flags & kRpcFlagError) != 0) {
          g_schema_sync_in_flight.store(false, std::memory_order_release);
          return;
        }
        RpcSchemaSyncResponse sync_resp;
        if (resp.payload.empty() || !DecodeSchemaSyncResponse(resp.payload, sync_resp)) {
          g_schema_sync_in_flight.store(false, std::memory_order_release);
          return;
        }
        GetSearchExecutor().Submit([source, sync_resp = std::move(sync_resp)]() mutable {
          ApplySchemaSyncSnapshot(std::move(sync_resp), source);
        });
      });
}

int ExecuteClusterSearch(ValkeyModuleCtx* ctx, ClusterSearchPlan plan) {
  auto& mgr = ClusterManager::Instance();
  bool on_timeout_return = IsOnTimeoutReturn();
  std::vector<SearchShardEndpoint> shards;
  std::string err;
  if (!CollectHealthyMasterShards(ctx, on_timeout_return, shards, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }

  if (shards.empty()) {
    ValkeyModule_ReplyWithArray(ctx, 1);
    ValkeyModule_ReplyWithLongLong(ctx, 0);
    return VALKEYMODULE_OK;
  }

  auto sctx = std::make_shared<ClusterSearchContext>();
  sctx->plan = std::move(plan);
  sctx->shards = std::move(shards);
  sctx->start_ms = ClusterNowMs();
  sctx->on_timeout_return = on_timeout_return;
  sctx->phase1_pending = sctx->shards.size();
  sctx->slices.reserve(sctx->shards.size());

  // Pass timeout=0 because ClusterRpcClient::SendAsync enforces timeout_ms on every peer
  ValkeyModuleBlockedClient* bc = ValkeyModule_BlockClient(
      ctx, ClusterSearchReplyCallback, ClusterSearchTimeoutCallback, ClusterSearchFreePrivData, 0);
  if (!bc) {
    return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for cluster search");
  }
  sctx->bc = bc;
  g_active_searches.Register(bc, sctx);
  ValkeyModule_SetDisconnectCallback(bc, ClusterSearchDisconnectCallback);

  // Phase 69: Optional 2-Phase BM25 DFS exact global IDF stats collection
  bool use_dfs = !sctx->plan.is_knn && !sctx->plan.phase1_req.count_only &&
                 sctx->plan.withscores && GetClusterBm25Dfs() &&
                 (sctx->plan.phase1_req.scorer == static_cast<uint8_t>(ScorerType::kBm25));

  if (use_dfs) {
    RpcDfsTermStatsRequest dfs_req;
    dfs_req.index_name = sctx->plan.phase1_req.index_name;
    dfs_req.query_str = sctx->plan.phase1_req.query_str;
    dfs_req.verbatim = sctx->plan.phase1_req.verbatim;
    dfs_req.nostopwords = sctx->plan.phase1_req.nostopwords;
    dfs_req.dialect = sctx->plan.phase1_req.dialect;
    dfs_req.has_language = sctx->plan.phase1_req.has_language;
    dfs_req.language = sctx->plan.phase1_req.language;
    dfs_req.infields = sctx->plan.phase1_req.infields;

    sctx->phase0_pending = sctx->shards.size();
    sctx->dfs_shard_stats.reserve(sctx->shards.size());
    std::string encoded_dfs;
    EncodeDfsTermStatsRequest(dfs_req, encoded_dfs);
    int64_t timeout_ms = RpcBudget(sctx->plan.timeout_ms);

    for (const auto& ep : sctx->shards) {
      if (ep.is_myself) {
        GetSearchExecutor().Submit([sctx, nid = ep.node_id, dfs_req]() {
          RpcDfsTermStatsResponse dresp = ExecuteLocalDfsTermStats(dfs_req);
          OnSearchPhase0DfsDone(sctx, nid, true, false, "", std::move(dresp));
        });
      } else {
        mgr.RpcClient().SendAsync(
            ep.node_id, ep.ip, ep.rpc_port, RpcOpCode::kRpcDfsTermStats, encoded_dfs, timeout_ms,
            [sctx, nid = ep.node_id](RpcResponse r) {
              if (r.status != RpcStatus::kOk) {
                OnSearchPhase0DfsDone(sctx, nid, false,
                                      IsTransientRpcFailure(r.status, r.flags, r.error_msg),
                                      std::string(RpcStatusToString(r.status)) +
                                          (r.error_msg.empty() ? "" : (": " + r.error_msg)),
                                      {});
                return;
              }
              if (r.flags & kRpcFlagError) {
                std::string emsg = r.error_msg.empty() ? "remote DFS error" : r.error_msg;
                OnSearchPhase0DfsDone(sctx, nid, false,
                                      IsTransientRpcFailure(r.status, r.flags, emsg), emsg, {});
                return;
              }
              RpcDfsTermStatsResponse dresp;
              if (!DecodeDfsTermStatsResponse(r.payload, dresp)) {
                OnSearchPhase0DfsDone(sctx, nid, false, false, "malformed DFS response", {});
                return;
              }
              OnSearchPhase0DfsDone(sctx, nid, true, false, "", std::move(dresp));
            });
      }
    }
    return VALKEYMODULE_OK;
  }

  DispatchSearchPhase1(sctx);
  return VALKEYMODULE_OK;
}

int ExecuteClusterHybrid(ValkeyModuleCtx* ctx, ClusterHybridPlan plan) {
  auto& mgr = ClusterManager::Instance();
  bool on_timeout_return = IsOnTimeoutReturn();
  std::vector<SearchShardEndpoint> shards;
  std::string err;
  if (!CollectHealthyMasterShards(ctx, on_timeout_return, shards, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  if (shards.empty()) {
    ValkeyModule_ReplyWithArray(ctx, 1);
    ValkeyModule_ReplyWithLongLong(ctx, 0);
    return VALKEYMODULE_OK;
  }

  auto hctx = std::make_shared<ClusterHybridContext>();
  hctx->plan = std::move(plan);
  hctx->shards = std::move(shards);
  hctx->start_ms = ClusterNowMs();
  hctx->on_timeout_return = on_timeout_return;
  hctx->slices.reserve(hctx->shards.size());

  ValkeyModuleBlockedClient* bc = ValkeyModule_BlockClient(
      ctx, ClusterHybridReplyCallback, ClusterSearchTimeoutCallback,
      FreeSharedHolder<ClusterHybridContext>, 0);
  if (!bc) {
    return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for cluster hybrid search");
  }
  hctx->bc = bc;
  g_active_hybrids.Register(bc, hctx);
  ValkeyModule_SetDisconnectCallback(bc, ClusterHybridDisconnectCallback);

  bool use_dfs = GetClusterBm25Dfs() &&
                 (hctx->plan.phase1_req.scorer == static_cast<uint8_t>(ScorerType::kBm25));
  if (use_dfs) {
    RpcDfsTermStatsRequest dfs_req;
    dfs_req.index_name = hctx->plan.phase1_req.index_name;
    dfs_req.query_str = hctx->plan.phase1_req.text_query;
    dfs_req.dialect = hctx->plan.phase1_req.dialect;

    hctx->phase0_pending = hctx->shards.size();
    hctx->dfs_shard_stats.reserve(hctx->shards.size());
    std::string encoded_dfs;
    EncodeDfsTermStatsRequest(dfs_req, encoded_dfs);
    int64_t timeout_ms = RpcBudget(hctx->plan.timeout_ms);

    for (const auto& ep : hctx->shards) {
      if (ep.is_myself) {
        GetSearchExecutor().Submit([hctx, nid = ep.node_id, dfs_req]() {
          RpcDfsTermStatsResponse dresp = ExecuteLocalDfsTermStats(dfs_req);
          OnHybridPhase0DfsDone(hctx, nid, true, false, "", std::move(dresp));
        });
      } else {
        mgr.RpcClient().SendAsync(
            ep.node_id, ep.ip, ep.rpc_port, RpcOpCode::kRpcDfsTermStats, encoded_dfs, timeout_ms,
            [hctx, nid = ep.node_id](RpcResponse r) {
              if (r.status != RpcStatus::kOk) {
                OnHybridPhase0DfsDone(hctx, nid, false,
                                      IsTransientRpcFailure(r.status, r.flags, r.error_msg),
                                      std::string(RpcStatusToString(r.status)) +
                                          (r.error_msg.empty() ? "" : (": " + r.error_msg)),
                                      {});
                return;
              }
              if (r.flags & kRpcFlagError) {
                std::string emsg = r.error_msg.empty() ? "remote DFS error" : r.error_msg;
                OnHybridPhase0DfsDone(hctx, nid, false,
                                      IsTransientRpcFailure(r.status, r.flags, emsg), emsg, {});
                return;
              }
              RpcDfsTermStatsResponse dresp;
              if (!DecodeDfsTermStatsResponse(r.payload, dresp)) {
                OnHybridPhase0DfsDone(hctx, nid, false, false, "malformed DFS response", {});
                return;
              }
              OnHybridPhase0DfsDone(hctx, nid, true, false, "", std::move(dresp));
            });
      }
    }
    return VALKEYMODULE_OK;
  }

  DispatchHybridPhase1(hctx);
  return VALKEYMODULE_OK;
}

int ExecuteClusterInfo(ValkeyModuleCtx* ctx, const std::string& index_name) {
  auto& mgr = ClusterManager::Instance();
  bool on_timeout_return = IsOnTimeoutReturn();
  std::vector<SearchShardEndpoint> shards;
  std::string err;
  if (!CollectHealthyMasterShards(ctx, on_timeout_return, shards, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  if (shards.empty()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR no healthy cluster shards available");
  }

  auto ictx = std::make_shared<ClusterInfoContext>();
  ictx->index_name = index_name;
  ictx->on_timeout_return = on_timeout_return;
  ictx->pending = shards.size();
  ictx->shard_rows.reserve(shards.size());

  ValkeyModuleBlockedClient* bc = ValkeyModule_BlockClient(
      ctx, ClusterInfoReplyCallback, GenericTimeoutCallback, FreeSharedHolder<ClusterInfoContext>,
      0);
  if (!bc) {
    return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for cluster info");
  }
  ictx->bc = bc;
  g_active_infos.Register(bc, ictx);
  ValkeyModule_SetDisconnectCallback(bc, ClusterInfoDisconnectCallback);

  RpcInfoStatsRequest req{index_name};
  std::string encoded;
  EncodeInfoStatsRequest(req, encoded);
  int64_t timeout_ms = static_cast<int64_t>(GetClusterQueryTimeoutMs());

  auto OnDone = [](const std::shared_ptr<ClusterInfoContext>& c, const std::string& nid, bool ok,
                   bool is_transient, const std::string& e, RpcInfoStatsResponse&& resp) {
    ValkeyModuleBlockedClient* to_unblock = nullptr;
    {
      std::lock_guard<std::mutex> lk(c->mu);
      if (c->finished || c->cancelled) return;
      if (!ok || !resp.ok) {
        bool allow_partial =
            c->on_timeout_return && (ok ? IsTransientAppError(resp.error_msg) : is_transient);
        if (!allow_partial) {
          if (c->error_msg.empty()) {
            std::string reason = !ok ? e : resp.error_msg;
            c->error_msg = "ERR cluster shard info failed (" +
                           (nid.size() > 8 ? nid.substr(0, 8) : nid) + "): " + reason;
          }
        } else {
          ClusterManager::Instance().RecordPartialResult();
        }
      } else {
        c->shard_rows.push_back({nid, std::move(resp)});
      }
      if (c->pending > 0) c->pending--;
      if (c->pending == 0 && !c->finished) {
        c->finished = true;
        to_unblock = c->bc;
        c->bc = nullptr;
      }
    }
    g_active_infos.Unblock(c, to_unblock);
  };

  for (const auto& ep : shards) {
    if (ep.is_myself) {
      GetSearchExecutor().Submit([ictx, nid = ep.node_id, req, OnDone]() {
        RpcInfoStatsResponse resp = ExecuteLocalInfoStats(req);
        OnDone(ictx, nid, true, false, "", std::move(resp));
      });
    } else {
      mgr.RpcClient().SendAsync(
          ep.node_id, ep.ip, ep.rpc_port, RpcOpCode::kRpcInfoStats, encoded, timeout_ms,
          [ictx, nid = ep.node_id, OnDone](RpcResponse r) {
            if (r.status != RpcStatus::kOk) {
              OnDone(ictx, nid, false, IsTransientRpcFailure(r.status, r.flags, r.error_msg),
                     std::string(RpcStatusToString(r.status)) +
                         (r.error_msg.empty() ? "" : (": " + r.error_msg)),
                     {});
              return;
            }
            if (r.flags & kRpcFlagError) {
              std::string emsg = r.error_msg.empty() ? "remote info error" : r.error_msg;
              OnDone(ictx, nid, false, IsTransientRpcFailure(r.status, r.flags, emsg), emsg, {});
              return;
            }
            RpcInfoStatsResponse iresp;
            if (!DecodeInfoStatsResponse(r.payload, iresp)) {
              OnDone(ictx, nid, false, false, "malformed info response", {});
              return;
            }
            OnDone(ictx, nid, true, false, "", std::move(iresp));
          });
    }
  }
  return VALKEYMODULE_OK;
}

int ExecuteClusterTagVals(ValkeyModuleCtx* ctx, const std::string& index_name,
                          const std::string& field_name) {
  auto& mgr = ClusterManager::Instance();
  bool on_timeout_return = IsOnTimeoutReturn();
  std::vector<SearchShardEndpoint> shards;
  std::string err;
  if (!CollectHealthyMasterShards(ctx, on_timeout_return, shards, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  if (shards.empty()) {
    ValkeyModule_ReplyWithArray(ctx, 0);
    return VALKEYMODULE_OK;
  }

  auto tctx = std::make_shared<ClusterTagValsContext>();
  tctx->on_timeout_return = on_timeout_return;
  tctx->pending = shards.size();

  ValkeyModuleBlockedClient* bc = ValkeyModule_BlockClient(
      ctx, ClusterTagValsReplyCallback, GenericTimeoutCallback,
      FreeSharedHolder<ClusterTagValsContext>, 0);
  if (!bc) {
    return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for cluster tagvals");
  }
  tctx->bc = bc;
  g_active_tagvals.Register(bc, tctx);
  ValkeyModule_SetDisconnectCallback(bc, ClusterTagValsDisconnectCallback);

  RpcTagValsRequest req{index_name, field_name};
  std::string encoded;
  EncodeTagValsRequest(req, encoded);
  int64_t timeout_ms = static_cast<int64_t>(GetClusterQueryTimeoutMs());

  auto OnDone = [](const std::shared_ptr<ClusterTagValsContext>& c, const std::string& nid,
                   bool ok, bool is_transient, const std::string& e, RpcTagValsResponse&& resp) {
    ValkeyModuleBlockedClient* to_unblock = nullptr;
    {
      std::lock_guard<std::mutex> lk(c->mu);
      if (c->finished || c->cancelled) return;
      if (!ok || !resp.ok) {
        bool allow_partial =
            c->on_timeout_return && (ok ? IsTransientAppError(resp.error_msg) : is_transient);
        if (!allow_partial) {
          if (c->error_msg.empty()) {
            std::string reason = !ok ? e : resp.error_msg;
            c->error_msg = "ERR cluster shard tagvals failed (" +
                           (nid.size() > 8 ? nid.substr(0, 8) : nid) + "): " + reason;
          }
        } else {
          ClusterManager::Instance().RecordPartialResult();
        }
      } else {
        for (auto& t : resp.tags) c->all_tags.insert(std::move(t));
      }
      if (c->pending > 0) c->pending--;
      if (c->pending == 0 && !c->finished) {
        c->finished = true;
        to_unblock = c->bc;
        c->bc = nullptr;
      }
    }
    g_active_tagvals.Unblock(c, to_unblock);
  };

  for (const auto& ep : shards) {
    if (ep.is_myself) {
      GetSearchExecutor().Submit([tctx, nid = ep.node_id, req, OnDone]() {
        RpcTagValsResponse resp = ExecuteLocalTagVals(req);
        OnDone(tctx, nid, true, false, "", std::move(resp));
      });
    } else {
      mgr.RpcClient().SendAsync(
          ep.node_id, ep.ip, ep.rpc_port, RpcOpCode::kRpcTagVals, encoded, timeout_ms,
          [tctx, nid = ep.node_id, OnDone](RpcResponse r) {
            if (r.status != RpcStatus::kOk) {
              OnDone(tctx, nid, false, IsTransientRpcFailure(r.status, r.flags, r.error_msg),
                     std::string(RpcStatusToString(r.status)) +
                         (r.error_msg.empty() ? "" : (": " + r.error_msg)),
                     {});
              return;
            }
            if (r.flags & kRpcFlagError) {
              std::string emsg = r.error_msg.empty() ? "remote tagvals error" : r.error_msg;
              OnDone(tctx, nid, false, IsTransientRpcFailure(r.status, r.flags, emsg), emsg, {});
              return;
            }
            RpcTagValsResponse tresp;
            if (!DecodeTagValsResponse(r.payload, tresp)) {
              OnDone(tctx, nid, false, false, "malformed tagvals response", {});
              return;
            }
            OnDone(tctx, nid, true, false, "", std::move(tresp));
          });
    }
  }
  return VALKEYMODULE_OK;
}

int ExecuteClusterSpellCheck(ValkeyModuleCtx* ctx, RpcSpellCheckRequest req) {
  auto& mgr = ClusterManager::Instance();
  bool on_timeout_return = IsOnTimeoutReturn();
  std::vector<SearchShardEndpoint> shards;
  std::string err;
  if (!CollectHealthyMasterShards(ctx, on_timeout_return, shards, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  if (shards.empty()) {
    ValkeyModule_ReplyWithArray(ctx, 0);
    return VALKEYMODULE_OK;
  }

  auto sctx = std::make_shared<ClusterSpellCheckContext>();
  sctx->req = std::move(req);
  sctx->on_timeout_return = on_timeout_return;
  sctx->pending = shards.size();

  ValkeyModuleBlockedClient* bc = ValkeyModule_BlockClient(
      ctx, ClusterSpellCheckReplyCallback, GenericTimeoutCallback,
      FreeSharedHolder<ClusterSpellCheckContext>, 0);
  if (!bc) {
    return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for cluster spellcheck");
  }
  sctx->bc = bc;
  g_active_spellchecks.Register(bc, sctx);
  ValkeyModule_SetDisconnectCallback(bc, ClusterSpellCheckDisconnectCallback);

  std::string encoded;
  EncodeSpellCheckRequest(sctx->req, encoded);
  int64_t timeout_ms = static_cast<int64_t>(GetClusterQueryTimeoutMs());

  auto OnDone = [](const std::shared_ptr<ClusterSpellCheckContext>& c, const std::string& nid,
                   bool ok, bool is_transient, const std::string& e,
                   RpcSpellCheckResponse&& resp) {
    bool offload_finalize = false;
    ValkeyModuleBlockedClient* to_unblock = nullptr;
    {
      std::lock_guard<std::mutex> lk(c->mu);
      if (c->finished || c->cancelled) return;
      if (!ok || !resp.ok) {
        bool allow_partial =
            c->on_timeout_return && (ok ? IsTransientAppError(resp.error_msg) : is_transient);
        if (!allow_partial) {
          if (c->error_msg.empty()) {
            std::string reason = !ok ? e : resp.error_msg;
            c->error_msg = "ERR cluster shard spellcheck failed (" +
                           (nid.size() > 8 ? nid.substr(0, 8) : nid) + "): " + reason;
          }
        } else {
          ClusterManager::Instance().RecordPartialResult();
        }
      } else {
        for (auto& kt : resp.known_terms) c->known_terms.insert(std::move(kt));
        for (auto& ts : resp.term_suggestions) {
          auto& dst = c->scores_by_term[ts.term];
          for (auto& [sug, sc] : ts.suggestions) {
            dst[sug] += sc;
          }
        }
      }
      if (c->pending > 0) c->pending--;
      if (c->pending == 0 && !c->finished) {
        if (!c->error_msg.empty()) {
          c->finished = true;
          to_unblock = c->bc;
          c->bc = nullptr;
        } else {
          offload_finalize = true;
        }
      }
    }
    if (to_unblock) {
      g_active_spellchecks.Unblock(c, to_unblock);
      return;
    }
    if (!offload_finalize) return;

    // Offload Levenshtein distance calculation & sorting to SearchExecutor (zero main-thread stall)
    GetSearchExecutor().Submit([c]() {
      RpcSpellCheckRequest req_copy;
      std::unordered_set<std::string> known;
      std::unordered_map<std::string, std::unordered_map<std::string, double>> scores_by_term;
      {
        std::lock_guard<std::mutex> lk(c->mu);
        if (c->finished || c->cancelled) return;
        req_copy = c->req;
        known = std::move(c->known_terms);
        scores_by_term = std::move(c->scores_by_term);
      }

      auto terms = TextIndex::Tokenize(req_copy.query_str);
      // Snapshot include/exclude dictionary contents under shared_lock
      std::vector<std::string> include_terms;
      std::unordered_set<std::string> exclude_terms;
      {
        std::shared_lock<std::shared_mutex> dlk(GetTermDictsMutex());
        for (const auto& dname : req_copy.include_dicts) {
          auto dit = GetTermDicts().find(dname);
          if (dit != GetTermDicts().end()) {
            for (const auto& term : terms) {
              if (dit->second.Contains(term)) known.insert(term);
            }
            for (auto& dt : dit->second.Dump()) {
              include_terms.push_back(std::move(dt));
            }
          }
        }
        for (const auto& dname : req_copy.exclude_dicts) {
          auto dit = GetTermDicts().find(dname);
          if (dit != GetTermDicts().end()) {
            for (auto& dt : dit->second.Dump()) {
              exclude_terms.insert(std::move(dt));
            }
          }
        }
      }

      std::vector<ClusterSpellCheckContext::SpellOut> results;
      for (const auto& term : terms) {
        if (known.count(term) || exclude_terms.count(term)) continue;
        std::unordered_map<std::string, double> sug_scores;
        auto tit = scores_by_term.find(term);
        if (tit != scores_by_term.end()) sug_scores = std::move(tit->second);

        for (const auto& dt : include_terms) {
          if (exclude_terms.count(dt)) continue;
          int dist = TextIndex::LevenshteinDistance(term, dt);
          if (dist <= req_copy.max_dist && dist > 0) {
            sug_scores[dt] += 1.0 / static_cast<double>(dist);
          }
        }

        ClusterSpellCheckContext::SpellOut out;
        out.term = term;
        for (auto& [sug, sc] : sug_scores) {
          if (!exclude_terms.count(sug)) out.suggestions.emplace_back(sc, sug);
        }
        std::sort(out.suggestions.begin(), out.suggestions.end(), [](const auto& a, const auto& b) {
          if (a.first != b.first) return a.first > b.first;
          return a.second < b.second;
        });
        results.push_back(std::move(out));
      }

      ValkeyModuleBlockedClient* unblock_bc = nullptr;
      {
        std::lock_guard<std::mutex> lk(c->mu);
        if (c->finished || c->cancelled) return;
        c->final_results = std::move(results);
        c->finished = true;
        unblock_bc = c->bc;
        c->bc = nullptr;
      }
      g_active_spellchecks.Unblock(c, unblock_bc);
    });
  };

  for (const auto& ep : shards) {
    if (ep.is_myself) {
      GetSearchExecutor().Submit([sctx, nid = ep.node_id, OnDone]() {
        RpcSpellCheckResponse resp = ExecuteLocalSpellCheck(sctx->req);
        OnDone(sctx, nid, true, false, "", std::move(resp));
      });
    } else {
      mgr.RpcClient().SendAsync(
          ep.node_id, ep.ip, ep.rpc_port, RpcOpCode::kRpcSpellCheck, encoded, timeout_ms,
          [sctx, nid = ep.node_id, OnDone](RpcResponse r) {
            if (r.status != RpcStatus::kOk) {
              OnDone(sctx, nid, false, IsTransientRpcFailure(r.status, r.flags, r.error_msg),
                     std::string(RpcStatusToString(r.status)) +
                         (r.error_msg.empty() ? "" : (": " + r.error_msg)),
                     {});
              return;
            }
            if (r.flags & kRpcFlagError) {
              std::string emsg = r.error_msg.empty() ? "remote spellcheck error" : r.error_msg;
              OnDone(sctx, nid, false, IsTransientRpcFailure(r.status, r.flags, emsg), emsg, {});
              return;
            }
            RpcSpellCheckResponse sresp;
            if (!DecodeSpellCheckResponse(r.payload, sresp)) {
              OnDone(sctx, nid, false, false, "malformed spellcheck response", {});
              return;
            }
            OnDone(sctx, nid, true, false, "", std::move(sresp));
          });
    }
  }
  return VALKEYMODULE_OK;
}

int ExecuteClusterSuggest(ValkeyModuleCtx* ctx, ClusterSuggestPlan plan) {
  auto& mgr = ClusterManager::Instance();
  mgr.RefreshTopology(ctx);
  auto topo = mgr.GetTopology();

  uint16_t slot = ComputeClusterHashSlot(plan.dict_name);
  const ShardNodeInfo* owner = topo ? topo->FindMasterForSlot(slot) : nullptr;

  // Local owner (or fallback if slots unmapped): execute directly on this node
  if (!owner || owner->is_myself) {
    bool mutated = false;
    RpcSuggestResponse resp;
    if (!ApplyLocalSuggestCommand(ctx, plan.cmd_name, plan.args, mutated, resp)) {
      return ValkeyModule_ReplyWithError(ctx, resp.error_msg.c_str());
    }
    if (MatchArg(plan.cmd_name, "FT.SUGGET")) {
      long mult = 1 + (plan.sugget_withscores ? 1 : 0) + (plan.sugget_withpayloads ? 1 : 0);
      ValkeyModule_ReplyWithArray(ctx, static_cast<long>(resp.entries.size()) * mult);
      for (const auto& e : resp.entries) {
        ValkeyModule_ReplyWithStringBuffer(ctx, e.str.data(), e.str.size());
        if (plan.sugget_withscores) {
          std::string sc = std::to_string(e.score);
          ValkeyModule_ReplyWithStringBuffer(ctx, sc.data(), sc.size());
        }
        if (plan.sugget_withpayloads) {
          ValkeyModule_ReplyWithStringBuffer(ctx, e.payload.data(), e.payload.size());
        }
      }
      return VALKEYMODULE_OK;
    }
    return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(resp.int_reply));
  }

  if (!owner->is_healthy || !owner->rpc_port_discovered || owner->rpc_port <= 0 ||
      owner->ip.empty()) {
    std::string msg = "ERR cluster suggest owner shard unavailable (" +
                      (owner->node_id.size() > 8 ? owner->node_id.substr(0, 8) : owner->node_id) +
                      ")";
    return ValkeyModule_ReplyWithError(ctx, msg.c_str());
  }

  auto sctx = std::make_shared<ClusterSuggestContext>();
  sctx->plan = std::move(plan);

  ValkeyModuleBlockedClient* bc = ValkeyModule_BlockClient(
      ctx, ClusterSuggestReplyCallback, GenericTimeoutCallback,
      FreeSharedHolder<ClusterSuggestContext>, 0);
  if (!bc) {
    return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for cluster suggest");
  }
  sctx->bc = bc;
  g_active_suggests.Register(bc, sctx);
  ValkeyModule_SetDisconnectCallback(bc, ClusterSuggestDisconnectCallback);

  RpcSuggestRequest req;
  req.cmd_name = sctx->plan.cmd_name;
  req.args = sctx->plan.args;
  std::string encoded;
  EncodeSuggestRequest(req, encoded);
  int64_t timeout_ms = static_cast<int64_t>(GetClusterQueryTimeoutMs());

  std::string target_id = owner->node_id;
  mgr.RpcClient().SendAsync(
      owner->node_id, owner->ip, owner->rpc_port, RpcOpCode::kRpcSuggest, encoded, timeout_ms,
      [sctx, target_id](RpcResponse r) {
        ValkeyModuleBlockedClient* to_unblock = nullptr;
        {
          std::lock_guard<std::mutex> lk(sctx->mu);
          if (sctx->finished || sctx->cancelled) return;
          if (r.status != RpcStatus::kOk) {
            sctx->error_msg = "ERR cluster suggest RPC failed (" +
                              (target_id.size() > 8 ? target_id.substr(0, 8) : target_id) + "): " +
                              std::string(RpcStatusToString(r.status)) +
                              (r.error_msg.empty() ? "" : (": " + r.error_msg));
          } else if (r.flags & kRpcFlagError) {
            sctx->error_msg = r.error_msg.empty() ? "ERR remote suggest error" : r.error_msg;
          } else if (!DecodeSuggestResponse(r.payload, sctx->resp)) {
            sctx->error_msg = "ERR malformed suggest response";
          } else if (!sctx->resp.ok) {
            sctx->error_msg =
                sctx->resp.error_msg.empty() ? "ERR remote suggest failed" : sctx->resp.error_msg;
          }
          sctx->finished = true;
          to_unblock = sctx->bc;
          sctx->bc = nullptr;
        }
        g_active_suggests.Unblock(sctx, to_unblock);
      });
  return VALKEYMODULE_OK;
}

int ExecuteClusterProfileSearch(ValkeyModuleCtx* ctx, ClusterProfileSearchPlan plan) {
  auto& mgr = ClusterManager::Instance();
  bool on_timeout_return = IsOnTimeoutReturn();
  std::vector<SearchShardEndpoint> shards;
  std::string err;
  if (!CollectHealthyMasterShards(ctx, on_timeout_return, shards, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  if (shards.empty()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR no healthy cluster shards available");
  }

  auto pctx = std::make_shared<ClusterProfileSearchContext>();
  pctx->plan = std::move(plan);
  pctx->shards = std::move(shards);
  pctx->scatter_start_us = MonotonicUs();
  pctx->on_timeout_return = on_timeout_return;
  pctx->pending = pctx->shards.size();
  pctx->slices.reserve(pctx->shards.size());
  pctx->shard_timings.reserve(pctx->shards.size());

  ValkeyModuleBlockedClient* bc = ValkeyModule_BlockClient(
      ctx, ClusterProfileReplyCallback, GenericTimeoutCallback,
      FreeSharedHolder<ClusterProfileSearchContext>, 0);
  if (!bc) {
    return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for cluster profile");
  }
  pctx->bc = bc;
  g_active_profiles.Register(bc, pctx);
  ValkeyModule_SetDisconnectCallback(bc, ClusterProfileDisconnectCallback);

  std::string encoded_p1;
  EncodeSearchPhase1Request(pctx->plan.phase1_req, encoded_p1);
  int64_t timeout_ms = RpcBudget(pctx->plan.timeout_ms);

  auto OnDone = [](const std::shared_ptr<ClusterProfileSearchContext>& c, uint32_t sidx,
                   const std::string& nid, int64_t shard_start_us, bool ok, bool is_transient,
                   const std::string& e, RpcSearchPhase1Response&& resp) {
    int64_t now_us = MonotonicUs();
    double shard_us = static_cast<double>(std::max<int64_t>(0, now_us - shard_start_us));
    bool offload_merge = false;
    ValkeyModuleBlockedClient* to_unblock = nullptr;
    {
      std::lock_guard<std::mutex> lk(c->mu);
      if (c->finished || c->cancelled) return;
      if (!ok || !resp.ok) {
        bool allow_partial =
            c->on_timeout_return && (ok ? IsTransientAppError(resp.error_msg) : is_transient);
        if (!allow_partial) {
          if (c->error_msg.empty()) {
            std::string reason = !ok ? e : resp.error_msg;
            c->error_msg = "ERR cluster profile shard failed (" +
                           (nid.size() > 8 ? nid.substr(0, 8) : nid) + "): " + reason;
          }
        } else {
          ClusterManager::Instance().RecordPartialResult();
        }
      } else {
        if (!c->sort_mode_set) {
          c->sort_mode = static_cast<MergeSortMode>(resp.sort_mode);
          c->sort_mode_set = true;
        }
        c->shard_timings.push_back({nid, resp.total_hits, shard_us});
        ShardPhase1Slice slice;
        slice.shard_idx = sidx;
        slice.total_hits = resp.total_hits;
        slice.items.reserve(resp.items.size());
        for (auto& it : resp.items) {
          MergeCandidate mc;
          mc.doc_id = std::move(it.doc_id);
          mc.shard_idx = sidx;
          mc.score = it.score;
          mc.sort_num = it.sort_num;
          mc.sort_str = std::move(it.sort_str);
          mc.has_yield_dist = it.has_yield_dist;
          slice.items.push_back(std::move(mc));
        }
        c->slices.push_back(std::move(slice));
      }

      if (c->pending > 0) c->pending--;
      if (c->pending == 0 && !c->finished) {
        c->scatter_time_us =
            static_cast<double>(std::max<int64_t>(0, now_us - c->scatter_start_us));
        if (!c->error_msg.empty()) {
          c->finished = true;
          to_unblock = c->bc;
          c->bc = nullptr;
        } else {
          offload_merge = true;
        }
      }
    }
    if (to_unblock) {
      g_active_profiles.Unblock(c, to_unblock);
      return;
    }
    if (!offload_merge) return;

    // Offload MergeSearchShards from ClusterRpcClient::IoLoop to SearchExecutor
    GetSearchExecutor().Submit([c]() {
      std::vector<ShardPhase1Slice> slices;
      MergeSortMode sort_mode = MergeSortMode::kDocIdAsc;
      ClusterProfileSearchPlan plan_copy;
      {
        std::lock_guard<std::mutex> lk(c->mu);
        if (c->finished || c->cancelled) return;
        slices = std::move(c->slices);
        sort_mode = c->sort_mode;
        plan_copy = c->plan;
      }

      int64_t m_start = MonotonicUs();
      MergedSearchResult merged = MergeSearchShards(
          slices, sort_mode, plan_copy.limit_offset, plan_copy.limit_count, plan_copy.has_limit,
          GetMaxSearchResults(), plan_copy.knn_k);
      double merge_us = static_cast<double>(std::max<int64_t>(0, MonotonicUs() - m_start));

      std::vector<std::string> winner_ids;
      winner_ids.reserve(merged.winners.size());
      for (auto& w : merged.winners) winner_ids.push_back(std::move(w.doc_id));

      ValkeyModuleBlockedClient* unblock_bc = nullptr;
      {
        std::lock_guard<std::mutex> lk(c->mu);
        if (c->finished || c->cancelled) return;
        c->merge_time_us = merge_us;
        c->total_matched = merged.global_total;
        c->winner_ids = std::move(winner_ids);
        c->finished = true;
        unblock_bc = c->bc;
        c->bc = nullptr;
      }
      g_active_profiles.Unblock(c, unblock_bc);
    });
  };

  for (const auto& ep : pctx->shards) {
    int64_t st_us = MonotonicUs();
    if (ep.is_myself) {
      GetSearchExecutor().Submit([pctx, sidx = ep.shard_idx, nid = ep.node_id, st_us, OnDone]() {
        RpcSearchPhase1Response resp = ExecuteLocalSearchPhase1(pctx->plan.phase1_req);
        OnDone(pctx, sidx, nid, st_us, true, false, "", std::move(resp));
      });
    } else {
      mgr.RpcClient().SendAsync(
          ep.node_id, ep.ip, ep.rpc_port, RpcOpCode::kRpcSearchPhase1, encoded_p1, timeout_ms,
          [pctx, sidx = ep.shard_idx, nid = ep.node_id, st_us, OnDone](RpcResponse r) {
            if (r.status != RpcStatus::kOk) {
              OnDone(pctx, sidx, nid, st_us, false,
                     IsTransientRpcFailure(r.status, r.flags, r.error_msg),
                     std::string(RpcStatusToString(r.status)) +
                         (r.error_msg.empty() ? "" : (": " + r.error_msg)),
                     {});
              return;
            }
            if (r.flags & kRpcFlagError) {
              std::string emsg = r.error_msg.empty() ? "remote profile error" : r.error_msg;
              OnDone(pctx, sidx, nid, st_us, false, IsTransientRpcFailure(r.status, r.flags, emsg),
                     emsg, {});
              return;
            }
            RpcSearchPhase1Response p1resp;
            if (!DecodeSearchPhase1Response(r.payload, p1resp)) {
              OnDone(pctx, sidx, nid, st_us, false, false, "malformed profile response", {});
              return;
            }
            OnDone(pctx, sidx, nid, st_us, true, false, "", std::move(p1resp));
          });
    }
  }
  return VALKEYMODULE_OK;
}

namespace {

void DispatchAggMap(const std::shared_ptr<ClusterAggContext>& c);

void OnAggShardDone(const std::shared_ptr<ClusterAggContext>& c, uint32_t sidx,
                    const std::string& nid, bool ok, bool is_transient, const std::string& e,
                    RpcAggMapResponse&& resp) {
  bool offload_reduce = false;
  bool retry_moved = false;
  int retry_attempt = 0;
  ValkeyModuleBlockedClient* to_unblock = nullptr;
  {
    std::lock_guard<std::mutex> lk(c->mu);
    if (c->finished || c->cancelled) return;
    if (!ok || !resp.ok) {
      bool allow_partial =
          c->on_timeout_return && (ok ? IsTransientAppError(resp.error_msg) : is_transient);
      if (!allow_partial) {
        if (c->error_msg.empty()) {
          std::string reason = !ok ? e : resp.error_msg;
          c->error_msg = "ERR cluster aggregate shard failed (" +
                         (nid.size() > 8 ? nid.substr(0, 8) : nid) + "): " + reason;
        }
      } else {
        ClusterManager::Instance().RecordPartialResult();
      }
    } else if (resp.slot_moved) {
      c->saw_slot_moved = true;
    } else {
      c->shard_results.push_back({sidx, std::move(resp)});
    }

    if (c->pending > 0) c->pending--;
    if (c->pending == 0 && !c->finished) {
      if (!c->error_msg.empty()) {
        c->finished = true;
        to_unblock = c->bc;
        c->bc = nullptr;
      } else if (c->saw_slot_moved) {
        if (c->slot_moved_retries < kMaxSlotMovedRetries &&
            (ClusterNowMs() - c->start_ms) < RpcBudget(c->plan.timeout_ms)) {
          retry_moved = true;
          retry_attempt = ++c->slot_moved_retries;
        } else if (!c->on_timeout_return) {
          c->error_msg = "ERR cluster aggregate timed out during slot migration";
          c->finished = true;
          to_unblock = c->bc;
          c->bc = nullptr;
        } else {
          ClusterManager::Instance().RecordPartialResult();
          offload_reduce = true;
        }
      } else {
        offload_reduce = true;
      }
    }
  }
  if (to_unblock) {
    g_active_aggs.Unblock(c, to_unblock);
    return;
  }
  if (retry_moved) {
    GetSearchExecutor().Submit([c, retry_attempt]() {
      if (retry_attempt >= 2) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
      }
      auto& mgr = ClusterManager::Instance();
      std::vector<SearchShardEndpoint> new_shards;
      std::string rerr;
      bool collected = false;
      {
        DetachedCtxGuard guard(mgr);
        if (guard) {
          collected =
              CollectHealthyMasterShards(guard.get(), c->on_timeout_return, new_shards, rerr, /*force_refresh=*/true);
        } else {
          rerr = "ERR detached context unavailable during slot cutover retry";
        }
      }
      ValkeyModuleBlockedClient* fail_bc = nullptr;
      bool dispatch = false;
      {
        std::lock_guard<std::mutex> lk(c->mu);
        if (c->finished || c->cancelled) return;
        if (!collected || new_shards.empty()) {
          if (rerr.empty()) rerr = "ERR cluster topology unavailable during slot cutover retry";
          c->error_msg = std::move(rerr);
          c->finished = true;
          fail_bc = c->bc;
          c->bc = nullptr;
        } else {
          c->shards = std::move(new_shards);
          c->shard_results.clear();
          c->saw_slot_moved = false;
          dispatch = true;
        }
      }
      if (fail_bc) {
        g_active_aggs.Unblock(c, fail_bc);
      } else if (dispatch) {
        DispatchAggMap(c);
      }
    });
    return;
  }
  if (!offload_reduce) return;

  // Offload MergeAndFinalizeGroups + ExecuteAggPipelineStages from IoLoop to SearchExecutor
  GetSearchExecutor().Submit([c]() {
    std::vector<ClusterAggContext::ShardAggResult> shard_results;
    ClusterAggPlan plan_copy;
    int64_t start_ms = 0;
    {
      std::lock_guard<std::mutex> lk(c->mu);
      if (c->finished || c->cancelled) return;
      shard_results = std::move(c->shard_results);
      plan_copy = c->plan;
      start_ms = c->start_ms;
    }

    std::sort(shard_results.begin(), shard_results.end(),
              [](const auto& a, const auto& b) { return a.shard_idx < b.shard_idx; });

    std::vector<AggRow> rows;
    std::string reduce_err;
    if (plan_copy.map_req.mode == 1) {
      std::vector<std::vector<PartialGroup>> all_groups;
      all_groups.reserve(shard_results.size());
      for (auto& sr : shard_results) {
        all_groups.push_back(std::move(sr.resp.partial_groups));
      }
      MergeAndFinalizeGroups(all_groups, plan_copy.map_req.groupby_stage.reducers,
                             static_cast<size_t>(plan_copy.map_req.max_groups), rows, reduce_err);
    } else {
      struct RawItem {
        std::string doc_id;
        bool has_knn_dist = false;
        double knn_dist = 0.0;
        AggRow row;
      };
      std::unordered_set<std::string> seen_ids;
      std::vector<RawItem> items;
      for (auto& sr : shard_results) {
        for (auto& rr : sr.resp.raw_rows) {
          if (!rr.doc_id.empty() && !seen_ids.insert(rr.doc_id).second) continue;
          RawItem item;
          item.doc_id = std::move(rr.doc_id);
          item.has_knn_dist = rr.has_knn_dist;
          item.knn_dist = rr.knn_dist;
          for (auto& [k, v] : rr.fields) item.row[k] = std::move(v);
          items.push_back(std::move(item));
        }
      }
      if (plan_copy.is_knn && plan_copy.knn_k > 0) {
        std::sort(items.begin(), items.end(), [](const RawItem& a, const RawItem& b) {
          if (a.knn_dist != b.knn_dist) return a.knn_dist < b.knn_dist;
          return a.doc_id < b.doc_id;
        });
        if (items.size() > plan_copy.knn_k) items.resize(plan_copy.knn_k);
      }
      rows.reserve(items.size());
      for (auto& it : items) rows.push_back(std::move(it.row));
    }

    if (reduce_err.empty() && !plan_copy.reduce_stages.empty()) {
      int64_t deadline_ms =
          (plan_copy.timeout_ms > 0) ? SaturatingAddMs(start_ms, plan_copy.timeout_ms) : 0;
      ExecuteAggPipelineStages(rows, plan_copy.reduce_stages, deadline_ms, reduce_err);
    }

    ValkeyModuleBlockedClient* unblock_bc = nullptr;
    {
      std::lock_guard<std::mutex> lk(c->mu);
      if (c->finished || c->cancelled) return;
      if (!reduce_err.empty()) {
        c->error_msg = std::move(reduce_err);
      } else {
        c->final_rows = std::move(rows);
      }
      c->finished = true;
      unblock_bc = c->bc;
      c->bc = nullptr;
    }
    g_active_aggs.Unblock(c, unblock_bc);
  });
}

void DispatchAggMap(const std::shared_ptr<ClusterAggContext>& c) {
  auto& mgr = ClusterManager::Instance();
  std::vector<SearchShardEndpoint> shards_copy;
  RpcAggMapRequest base_req;
  int64_t rem_timeout = 5000;
  {
    std::lock_guard<std::mutex> lk(c->mu);
    if (c->finished || c->cancelled) return;
    int64_t elapsed = ClusterNowMs() - c->start_ms;
    rem_timeout = std::max<int64_t>(200, RpcBudget(c->plan.timeout_ms) - elapsed);
    c->plan.map_req.remaining_timeout_ms = c->plan.timeout_ms > 0 ? rem_timeout : 0;
    c->pending = c->shards.size();
    c->saw_slot_moved = false;
    shards_copy = c->shards;
    base_req = c->plan.map_req;
  }

  for (const auto& ep : shards_copy) {
    RpcAggMapRequest shard_req = base_req;
    shard_req.assigned_slots = ep.assigned_slots;
    if (ep.is_myself) {
      GetSearchExecutor().Submit(
          [c, sidx = ep.shard_idx, nid = ep.node_id, local_req = std::move(shard_req)]() {
            RpcAggMapResponse resp = ExecuteLocalAggMap(local_req);
            OnAggShardDone(c, sidx, nid, true, false, "", std::move(resp));
          });
    } else {
      std::string encoded;
      EncodeAggMapRequest(shard_req, encoded);
      mgr.RpcClient().SendAsync(
          ep.node_id, ep.ip, ep.rpc_port, RpcOpCode::kRpcAggMap, encoded, rem_timeout,
          [c, sidx = ep.shard_idx, nid = ep.node_id](RpcResponse r) {
            if (r.status != RpcStatus::kOk) {
              OnAggShardDone(c, sidx, nid, false,
                             IsTransientRpcFailure(r.status, r.flags, r.error_msg),
                             std::string(RpcStatusToString(r.status)) +
                                 (r.error_msg.empty() ? "" : (": " + r.error_msg)),
                             {});
              return;
            }
            if (r.flags & kRpcFlagError) {
              std::string emsg = r.error_msg.empty() ? "remote aggregate error" : r.error_msg;
              OnAggShardDone(c, sidx, nid, false, IsTransientRpcFailure(r.status, r.flags, emsg),
                             emsg, {});
              return;
            }
            RpcAggMapResponse aresp;
            if (!DecodeAggMapResponse(r.payload, aresp)) {
              OnAggShardDone(c, sidx, nid, false, false, "malformed aggregate response", {});
              return;
            }
            OnAggShardDone(c, sidx, nid, true, false, "", std::move(aresp));
          });
    }
  }
}

}  // namespace

int ExecuteClusterAggregate(ValkeyModuleCtx* ctx, ClusterAggPlan plan) {
  bool on_timeout_return = IsOnTimeoutReturn();
  std::vector<SearchShardEndpoint> shards;
  std::string err;
  if (!CollectHealthyMasterShards(ctx, on_timeout_return, shards, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  if (shards.empty()) {
    if (plan.with_cursor) {
      ValkeyModule_ReplyWithArray(ctx, 2);
      ValkeyModule_ReplyWithArray(ctx, 0);
      ValkeyModule_ReplyWithLongLong(ctx, 0);
    } else {
      ValkeyModule_ReplyWithArray(ctx, 0);
    }
    return VALKEYMODULE_OK;
  }

  auto actx = std::make_shared<ClusterAggContext>();
  actx->plan = std::move(plan);
  actx->shards = std::move(shards);
  actx->start_ms = ClusterNowMs();
  actx->on_timeout_return = on_timeout_return;
  actx->pending = actx->shards.size();
  actx->shard_results.reserve(actx->shards.size());

  ValkeyModuleBlockedClient* bc = ValkeyModule_BlockClient(
      ctx, ClusterAggReplyCallback, GenericTimeoutCallback, FreeSharedHolder<ClusterAggContext>, 0);
  if (!bc) {
    return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for cluster aggregate");
  }
  actx->bc = bc;
  g_active_aggs.Register(bc, actx);
  ValkeyModule_SetDisconnectCallback(bc, ClusterAggDisconnectCallback);

  DispatchAggMap(actx);
  return VALKEYMODULE_OK;
}

namespace {

struct ClusterProfileAggContext {
  ValkeyModuleBlockedClient* bc = nullptr;
  ClusterProfileAggPlan plan;
  std::vector<SearchShardEndpoint> shards;
  int64_t start_ms = 0;
  int64_t scatter_start_us = 0;
  bool on_timeout_return = false;

  std::mutex mu;
  size_t pending = 0;
  bool cancelled = false;
  bool finished = false;
  std::string error_msg;

  struct ShardAggRow {
    uint32_t shard_idx = 0;
    std::string node_id;
    double elapsed_us = 0.0;
    RpcAggMapResponse resp;
  };
  std::vector<ShardAggRow> shard_results;

  struct ShardTiming {
    std::string node_id;
    uint64_t rows = 0;
    double elapsed_us = 0.0;
  };
  std::vector<ShardTiming> shard_timings;
  double scatter_time_us = 0.0;
  double reduce_time_us = 0.0;
  std::vector<AggRow> final_rows;
};

BlockedClientRegistry<ClusterProfileAggContext> g_active_profile_aggs;

void ClusterProfileAggDisconnectCallback(ValkeyModuleCtx* /*ctx*/, ValkeyModuleBlockedClient* bc) {
  g_active_profile_aggs.OnDisconnect(bc);
}

int ClusterProfileAggReplyCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/,
                                   int /*argc*/) {
  auto* holder = static_cast<std::shared_ptr<ClusterProfileAggContext>*>(
      ValkeyModule_GetBlockedClientPrivateData(ctx));
  if (!holder || !(*holder)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR internal cluster profile aggregate state missing");
  }
  auto& pctx = **holder;
  std::lock_guard<std::mutex> lk(pctx.mu);
  if (!pctx.error_msg.empty()) {
    return ValkeyModule_ReplyWithError(ctx, pctx.error_msg.c_str());
  }

  double total_us = pctx.plan.parse_time_us + pctx.scatter_time_us + pctx.reduce_time_us;
  ValkeyModule_ReplyWithArray(ctx, 2);

  // Results
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(pctx.final_rows.size()));
  for (const auto& row : pctx.final_rows) {
    std::vector<std::string> keys;
    keys.reserve(row.size());
    for (const auto& [k, v] : row) keys.push_back(k);
    std::sort(keys.begin(), keys.end());
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(keys.size()) * 2);
    for (const auto& k : keys) {
      ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
      ReplyAggFieldValue(ctx, row.at(k), pctx.plan.list_fields.count(k));
    }
  }

  // Profile info
  ValkeyModule_ReplyWithArray(ctx, 12);
  ValkeyModule_ReplyWithSimpleString(ctx, "parse_time_us");
  ValkeyModule_ReplyWithCString(ctx, std::to_string(pctx.plan.parse_time_us).c_str());
  ValkeyModule_ReplyWithSimpleString(ctx, "scatter_time_us");
  ValkeyModule_ReplyWithCString(ctx, std::to_string(pctx.scatter_time_us).c_str());
  ValkeyModule_ReplyWithSimpleString(ctx, "reduce_time_us");
  ValkeyModule_ReplyWithCString(ctx, std::to_string(pctx.reduce_time_us).c_str());
  ValkeyModule_ReplyWithSimpleString(ctx, "total_time_us");
  ValkeyModule_ReplyWithCString(ctx, std::to_string(total_us).c_str());
  ValkeyModule_ReplyWithSimpleString(ctx, "result_count");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(pctx.final_rows.size()));
  ValkeyModule_ReplyWithSimpleString(ctx, "shards");
  std::sort(pctx.shard_timings.begin(), pctx.shard_timings.end(),
            [](const auto& a, const auto& b) { return a.node_id < b.node_id; });
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(pctx.shard_timings.size()));
  for (const auto& st : pctx.shard_timings) {
    ValkeyModule_ReplyWithArray(ctx, 6);
    ValkeyModule_ReplyWithSimpleString(ctx, "node_id");
    ValkeyModule_ReplyWithCString(ctx, st.node_id.c_str());
    ValkeyModule_ReplyWithSimpleString(ctx, "rows");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(st.rows));
    ValkeyModule_ReplyWithSimpleString(ctx, "time_us");
    ValkeyModule_ReplyWithCString(ctx, std::to_string(st.elapsed_us).c_str());
  }
  return VALKEYMODULE_OK;
}

}  // namespace

int ExecuteClusterProfileAggregate(ValkeyModuleCtx* ctx, ClusterProfileAggPlan plan) {
  auto& mgr = ClusterManager::Instance();
  bool on_timeout_return = IsOnTimeoutReturn();
  std::vector<SearchShardEndpoint> shards;
  std::string err;
  if (!CollectHealthyMasterShards(ctx, on_timeout_return, shards, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  if (shards.empty()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR no healthy cluster shards available");
  }

  auto pctx = std::make_shared<ClusterProfileAggContext>();
  pctx->plan = std::move(plan);
  pctx->shards = std::move(shards);
  pctx->start_ms = ClusterNowMs();
  pctx->scatter_start_us = MonotonicUs();
  pctx->on_timeout_return = on_timeout_return;
  pctx->pending = pctx->shards.size();
  pctx->shard_results.reserve(pctx->shards.size());
  pctx->shard_timings.reserve(pctx->shards.size());

  ValkeyModuleBlockedClient* bc = ValkeyModule_BlockClient(
      ctx, ClusterProfileAggReplyCallback, GenericTimeoutCallback,
      FreeSharedHolder<ClusterProfileAggContext>, 0);
  if (!bc) {
    return ValkeyModule_ReplyWithError(ctx,
                                      "ERR failed to block client for cluster profile aggregate");
  }
  pctx->bc = bc;
  g_active_profile_aggs.Register(bc, pctx);
  ValkeyModule_SetDisconnectCallback(bc, ClusterProfileAggDisconnectCallback);

  std::string encoded;
  EncodeAggMapRequest(pctx->plan.map_req, encoded);
  int64_t timeout_ms = RpcBudget(pctx->plan.timeout_ms);

  auto OnDone = [](const std::shared_ptr<ClusterProfileAggContext>& c, uint32_t sidx,
                   const std::string& nid, int64_t shard_start_us, bool ok, bool is_transient,
                   const std::string& e, RpcAggMapResponse&& resp) {
    int64_t now_us = MonotonicUs();
    double shard_us = static_cast<double>(std::max<int64_t>(0, now_us - shard_start_us));
    bool offload_reduce = false;
    ValkeyModuleBlockedClient* to_unblock = nullptr;
    {
      std::lock_guard<std::mutex> lk(c->mu);
      if (c->finished || c->cancelled) return;
      if (!ok || !resp.ok) {
        bool allow_partial =
            c->on_timeout_return && (ok ? IsTransientAppError(resp.error_msg) : is_transient);
        if (!allow_partial) {
          if (c->error_msg.empty()) {
            std::string reason = !ok ? e : resp.error_msg;
            c->error_msg = "ERR cluster profile aggregate shard failed (" +
                           (nid.size() > 8 ? nid.substr(0, 8) : nid) + "): " + reason;
          }
        } else {
          ClusterManager::Instance().RecordPartialResult();
        }
      } else {
        uint64_t rcount = (resp.mode == 1) ? static_cast<uint64_t>(resp.partial_groups.size())
                                           : static_cast<uint64_t>(resp.raw_rows.size());
        c->shard_timings.push_back({nid, rcount, shard_us});
        c->shard_results.push_back({sidx, nid, shard_us, std::move(resp)});
      }
      if (c->pending > 0) c->pending--;
      if (c->pending == 0 && !c->finished) {
        c->scatter_time_us =
            static_cast<double>(std::max<int64_t>(0, now_us - c->scatter_start_us));
        if (!c->error_msg.empty()) {
          c->finished = true;
          to_unblock = c->bc;
          c->bc = nullptr;
        } else {
          offload_reduce = true;
        }
      }
    }
    if (to_unblock) {
      g_active_profile_aggs.Unblock(c, to_unblock);
      return;
    }
    if (!offload_reduce) return;

    GetSearchExecutor().Submit([c]() {
      std::vector<ClusterProfileAggContext::ShardAggRow> shard_results;
      ClusterProfileAggPlan plan_copy;
      int64_t start_ms = 0;
      {
        std::lock_guard<std::mutex> lk(c->mu);
        if (c->finished || c->cancelled) return;
        shard_results = std::move(c->shard_results);
        plan_copy = c->plan;
        start_ms = c->start_ms;
      }

      int64_t r_start = MonotonicUs();
      std::sort(shard_results.begin(), shard_results.end(),
                [](const auto& a, const auto& b) { return a.shard_idx < b.shard_idx; });

      std::vector<AggRow> rows;
      std::string reduce_err;
      if (plan_copy.map_req.mode == 1) {
        std::vector<std::vector<PartialGroup>> all_groups;
        all_groups.reserve(shard_results.size());
        for (auto& sr : shard_results) all_groups.push_back(std::move(sr.resp.partial_groups));
        MergeAndFinalizeGroups(all_groups, plan_copy.map_req.groupby_stage.reducers,
                               static_cast<size_t>(plan_copy.map_req.max_groups), rows, reduce_err);
      } else {
        struct RawItem {
          std::string doc_id;
          double knn_dist = 0.0;
          AggRow row;
        };
        std::unordered_set<std::string> seen_ids;
        std::vector<RawItem> items;
        for (auto& sr : shard_results) {
          for (auto& rr : sr.resp.raw_rows) {
            if (!rr.doc_id.empty() && !seen_ids.insert(rr.doc_id).second) continue;
            RawItem item;
            item.doc_id = std::move(rr.doc_id);
            item.knn_dist = rr.knn_dist;
            for (auto& [k, v] : rr.fields) item.row[k] = std::move(v);
            items.push_back(std::move(item));
          }
        }
        if (plan_copy.is_knn && plan_copy.knn_k > 0) {
          std::sort(items.begin(), items.end(), [](const RawItem& a, const RawItem& b) {
            if (a.knn_dist != b.knn_dist) return a.knn_dist < b.knn_dist;
            return a.doc_id < b.doc_id;
          });
          if (items.size() > plan_copy.knn_k) items.resize(plan_copy.knn_k);
        }
        rows.reserve(items.size());
        for (auto& it : items) rows.push_back(std::move(it.row));
      }

      if (reduce_err.empty() && !plan_copy.reduce_stages.empty()) {
        int64_t deadline_ms =
            (plan_copy.timeout_ms > 0) ? SaturatingAddMs(start_ms, plan_copy.timeout_ms) : 0;
        ExecuteAggPipelineStages(rows, plan_copy.reduce_stages, deadline_ms, reduce_err);
      }
      double reduce_us = static_cast<double>(std::max<int64_t>(0, MonotonicUs() - r_start));

      ValkeyModuleBlockedClient* unblock_bc = nullptr;
      {
        std::lock_guard<std::mutex> lk(c->mu);
        if (c->finished || c->cancelled) return;
        c->reduce_time_us = reduce_us;
        if (!reduce_err.empty()) {
          c->error_msg = std::move(reduce_err);
        } else {
          c->final_rows = std::move(rows);
        }
        c->finished = true;
        unblock_bc = c->bc;
        c->bc = nullptr;
      }
      g_active_profile_aggs.Unblock(c, unblock_bc);
    });
  };

  for (const auto& ep : pctx->shards) {
    int64_t st_us = MonotonicUs();
    if (ep.is_myself) {
      GetSearchExecutor().Submit([pctx, sidx = ep.shard_idx, nid = ep.node_id, st_us, OnDone]() {
        RpcAggMapResponse resp = ExecuteLocalAggMap(pctx->plan.map_req);
        OnDone(pctx, sidx, nid, st_us, true, false, "", std::move(resp));
      });
    } else {
      mgr.RpcClient().SendAsync(
          ep.node_id, ep.ip, ep.rpc_port, RpcOpCode::kRpcAggMap, encoded, timeout_ms,
          [pctx, sidx = ep.shard_idx, nid = ep.node_id, st_us, OnDone](RpcResponse r) {
            if (r.status != RpcStatus::kOk) {
              OnDone(pctx, sidx, nid, st_us, false,
                     IsTransientRpcFailure(r.status, r.flags, r.error_msg),
                     std::string(RpcStatusToString(r.status)) +
                         (r.error_msg.empty() ? "" : (": " + r.error_msg)),
                     {});
              return;
            }
            if (r.flags & kRpcFlagError) {
              std::string emsg =
                  r.error_msg.empty() ? "remote profile aggregate error" : r.error_msg;
              OnDone(pctx, sidx, nid, st_us, false, IsTransientRpcFailure(r.status, r.flags, emsg),
                     emsg, {});
              return;
            }
            RpcAggMapResponse aresp;
            if (!DecodeAggMapResponse(r.payload, aresp)) {
              OnDone(pctx, sidx, nid, st_us, false, false, "malformed profile aggregate response",
                     {});
              return;
            }
            OnDone(pctx, sidx, nid, st_us, true, false, "", std::move(aresp));
          });
    }
  }
  return VALKEYMODULE_OK;
}

int ExecuteClusterCursor(ValkeyModuleCtx* ctx, RpcCursorRequest req) {
  auto& mgr = ClusterManager::Instance();
  mgr.RefreshTopology(ctx);
  auto topo = mgr.GetTopology();

  uint32_t target_tag = ExtractCursorNodeTag(req.cursor_id);
  const ShardNodeInfo* owner = nullptr;
  if (topo && target_tag != 0) {
    for (const auto& n : topo->nodes) {
      if (n.is_myself) continue;
      if (ComputeCursorNodeTag(n.node_id) == target_tag) {
        owner = &n;
        break;
      }
    }
  }

  if (!owner) {
    return ValkeyModule_ReplyWithError(ctx, "ERR cursor not found");
  }
  if (!owner->is_healthy || !owner->rpc_port_discovered || owner->rpc_port <= 0 ||
      owner->ip.empty()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR cluster cursor owner unavailable");
  }

  auto cctx = std::make_shared<ClusterCursorContext>();
  cctx->op = req.op;

  ValkeyModuleBlockedClient* bc = ValkeyModule_BlockClient(
      ctx, ClusterCursorReplyCallback, GenericTimeoutCallback,
      FreeSharedHolder<ClusterCursorContext>, 0);
  if (!bc) {
    return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for cluster cursor");
  }
  cctx->bc = bc;
  g_active_cursors.Register(bc, cctx);
  ValkeyModule_SetDisconnectCallback(bc, ClusterCursorDisconnectCallback);

  std::string encoded;
  EncodeCursorRequest(req, encoded);
  int64_t timeout_ms = static_cast<int64_t>(GetClusterQueryTimeoutMs());
  std::string target_id = owner->node_id;

  mgr.RpcClient().SendAsync(
      owner->node_id, owner->ip, owner->rpc_port, RpcOpCode::kRpcCursor, encoded, timeout_ms,
      [cctx, target_id](RpcResponse r) {
        ValkeyModuleBlockedClient* to_unblock = nullptr;
        {
          std::lock_guard<std::mutex> lk(cctx->mu);
          if (cctx->finished || cctx->cancelled) return;
          if (r.status != RpcStatus::kOk) {
            cctx->error_msg = "ERR cluster cursor RPC failed (" +
                              (target_id.size() > 8 ? target_id.substr(0, 8) : target_id) + "): " +
                              std::string(RpcStatusToString(r.status)) +
                              (r.error_msg.empty() ? "" : (": " + r.error_msg));
          } else if (r.flags & kRpcFlagError) {
            cctx->error_msg = r.error_msg.empty() ? "ERR remote cursor error" : r.error_msg;
          } else if (!DecodeCursorResponse(r.payload, cctx->resp)) {
            cctx->error_msg = "ERR malformed cursor response";
          } else if (!cctx->resp.ok) {
            cctx->error_msg =
                cctx->resp.error_msg.empty() ? "ERR cursor not found" : cctx->resp.error_msg;
          }
          cctx->finished = true;
          to_unblock = cctx->bc;
          cctx->bc = nullptr;
        }
        g_active_cursors.Unblock(cctx, to_unblock);
      });
  return VALKEYMODULE_OK;
}

}  // namespace gemini_search
