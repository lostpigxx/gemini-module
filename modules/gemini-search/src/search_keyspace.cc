#include "cluster_coordinator.h"
#include "cluster_topology.h"
#include "search_internal.h"
#include "gemini_json_api.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

static bool g_is_loading = false;
static bool g_is_aof_loading = false;
// Only replay JSON writes into indexes that existed at the time of the
// event. A later SKIPINITIALSCAN index may reuse both name and prefix.
using PendingJsonWrites = std::map<std::weak_ptr<IndexEntry>, std::unordered_set<std::string>, std::owner_less<>>;
static PendingJsonWrites g_aof_dirty_json_keys;
struct PendingJsonRetry {
  int attempts = 0;
  int64_t next_retry_ms = 0;
};
static std::unordered_map<std::string, PendingJsonRetry> g_pending_json_key_retries;
static std::deque<std::string> g_pending_json_key_retry_order;
static bool g_json_key_retry_timer_armed = false;
static ValkeyModuleTimerID g_json_key_retry_timer_id = 0;
static int64_t g_json_key_retry_timer_due_ms = 0;
static std::array<std::atomic<uint16_t>, 16384> g_asm_importing_slots{};
static std::unordered_map<int, std::unordered_set<std::string>> g_asm_deferred_keys;
static std::unordered_map<int, gemini_search::ShardNodeInfo> g_asm_import_sources;

struct ActiveExportJob {
  std::vector<std::pair<uint16_t, uint16_t>> slot_ranges;
};
static std::unordered_map<std::string, ActiveExportJob> g_asm_active_exports;
static std::unordered_map<std::string, int64_t> g_asm_acked_export_jobs;
static bool g_skip_sync_retry_timer_armed = false;

static void SkipSyncRetryTimerCallback(ValkeyModuleCtx* ctx, void* data);

static std::string ExtractAsmJobName(const ValkeyModuleAtomicSlotMigrationInfo* info) {
  if (!info || info->version != 1) return {};
  size_t n = strnlen(info->job_name, sizeof(info->job_name));
  return std::string(info->job_name, n);
}

static bool SlotRangesOverlap(const std::vector<std::pair<uint16_t, uint16_t>>& a,
                              const std::vector<std::pair<uint16_t, uint16_t>>& b) {
  for (const auto& [alo, ahi] : a) {
    for (const auto& [blo, bhi] : b) {
      if (alo <= bhi && blo <= ahi) return true;
    }
  }
  return false;
}

static void ArmSkipSyncRetryTimer(ValkeyModuleCtx* ctx, mstime_t delay_ms = 100) {
  if (!ctx || g_skip_sync_retry_timer_armed) return;
  g_skip_sync_retry_timer_armed = true;
  ValkeyModule_CreateTimer(ctx, delay_ms, SkipSyncRetryTimerCallback, nullptr);
}

static void RebindPinnedEntriesForPendingJobsLocked() {
  for (auto& [jname, job] : GetPersistedPendingSkipJobs()) {
    for (const auto& iname : job.index_names) {
      if (job.pinned_entries.find(iname) != job.pinned_entries.end()) continue;
      auto entry = GetIndexEntryShared(iname);
      if (entry && entry->spec.skip_initial_scan) {
        job.pinned_entries.emplace(iname, entry);
      }
    }
  }
}

static void EmitSkipPendingPersist(ValkeyModuleCtx* ctx, const PersistedPendingSkipJob& job) {
  if (!ctx) return;
  constexpr size_t kBatchSize = 256;
  std::vector<std::string> begin_args;
  begin_args.reserve(5 + job.slot_ranges.size() * 2 + job.index_names.size());
  begin_args.push_back("BEGIN");
  begin_args.push_back(job.job_name);
  begin_args.push_back(job.source_node_id);
  begin_args.push_back(std::to_string(job.slot_ranges.size()));
  for (const auto& [lo, hi] : job.slot_ranges) {
    begin_args.push_back(std::to_string(lo));
    begin_args.push_back(std::to_string(hi));
  }
  begin_args.push_back(std::to_string(job.index_names.size()));
  for (const auto& iname : job.index_names) begin_args.push_back(iname);
  ReplicateDdlCommand(ctx, "FT._SKIPPENDING", begin_args);

  std::vector<std::string> sorted_keys(job.deferred_keys.begin(), job.deferred_keys.end());
  std::sort(sorted_keys.begin(), sorted_keys.end());
  for (size_t off = 0; off < sorted_keys.size(); off += kBatchSize) {
    size_t end = std::min(sorted_keys.size(), off + kBatchSize);
    std::vector<std::string> args;
    args.reserve(2 + (end - off));
    args.push_back("KEYS");
    args.push_back(job.job_name);
    for (size_t k = off; k < end; ++k) args.push_back(sorted_keys[k]);
    ReplicateDdlCommand(ctx, "FT._SKIPPENDING", args);
  }

  for (const auto& [iname, docs] : job.pre_collected_members) {
    if (docs.empty()) continue;
    std::vector<std::string> sorted_docs(docs.begin(), docs.end());
    std::sort(sorted_docs.begin(), sorted_docs.end());
    for (size_t off = 0; off < sorted_docs.size(); off += kBatchSize) {
      size_t end = std::min(sorted_docs.size(), off + kBatchSize);
      std::vector<std::string> args;
      args.reserve(3 + (end - off));
      args.push_back("PRE");
      args.push_back(job.job_name);
      args.push_back(iname);
      for (size_t k = off; k < end; ++k) args.push_back(sorted_docs[k]);
      ReplicateDdlCommand(ctx, "FT._SKIPPENDING", args);
    }
  }
}

static void EmitSkipPendingClear(ValkeyModuleCtx* ctx, const std::string& job_name) {
  if (!ctx || job_name.empty()) return;
  ReplicateDdlCommand(ctx, "FT._SKIPPENDING", {"CLEAR", job_name});
}

static void EmitSkipSnapPersist(ValkeyModuleCtx* ctx, const std::string& job_name,
                                const PersistedExportSkipSnapshot& snap) {
  if (!ctx || job_name.empty()) return;
  constexpr size_t kBatchSize = 256;
  std::vector<std::string> begin_args;
  begin_args.reserve(6 + snap.slot_ranges.size() * 2);
  begin_args.push_back("BEGIN");
  begin_args.push_back(job_name);
  begin_args.push_back(snap.incomplete ? "1" : "0");
  begin_args.push_back(snap.upstream_job_name);
  begin_args.push_back(snap.upstream_source_node_id);
  begin_args.push_back(std::to_string(snap.slot_ranges.size()));
  for (const auto& [lo, hi] : snap.slot_ranges) {
    begin_args.push_back(std::to_string(lo));
    begin_args.push_back(std::to_string(hi));
  }
  ReplicateDdlCommand(ctx, "FT._SKIPSNAP", begin_args);

  std::map<std::string, std::vector<std::string>> by_idx;
  for (const auto& [iname, doc_id] : snap.entries) {
    by_idx[iname].push_back(doc_id);
  }
  for (const auto& [iname, docs] : by_idx) {
    for (size_t off = 0; off < docs.size(); off += kBatchSize) {
      size_t end = std::min(docs.size(), off + kBatchSize);
      std::vector<std::string> args;
      args.reserve(3 + (end - off));
      args.push_back("ADD");
      args.push_back(job_name);
      args.push_back(iname);
      for (size_t k = off; k < end; ++k) args.push_back(docs[k]);
      ReplicateDdlCommand(ctx, "FT._SKIPSNAP", args);
    }
  }
}

static void EmitSkipSnapClear(ValkeyModuleCtx* ctx, const std::string& job_name) {
  if (!ctx || job_name.empty()) return;
  ReplicateDdlCommand(ctx, "FT._SKIPSNAP", {"CLEAR", job_name});
}

bool IsAsmSlotImportingByIndex(int slot) {
  return slot >= 0 && slot < static_cast<int>(g_asm_importing_slots.size()) &&
         g_asm_importing_slots[static_cast<size_t>(slot)].load(std::memory_order_acquire) > 0;
}

bool IsAsmSlotImporting(std::string_view key, int* slot_out) {
  int slot = ValkeyModule_ClusterKeySlotC(key.data(), key.size());
  if (slot_out) *slot_out = slot;
  return IsAsmSlotImportingByIndex(slot);
}

bool IsAnyAssignedSlotSkipSyncPending(
    const std::vector<std::pair<uint16_t, uint16_t>>& assigned_slots) {
  const auto& slots = GetAsmSkipSyncIncompleteSlots();
  if (assigned_slots.empty()) {
    for (const auto& c : slots) {
      if (c.load(std::memory_order_acquire) > 0) return true;
    }
    return false;
  }
  for (const auto& [lo, hi] : assigned_slots) {
    uint16_t end = std::min<uint16_t>(hi, 16383);
    for (uint16_t s = lo; s <= end; ++s) {
      if (slots[static_cast<size_t>(s)].load(std::memory_order_acquire) > 0) {
        return true;
      }
    }
  }
  return false;
}

bool HasPendingSkipSyncForIndex(const std::string& index_name) {
  std::lock_guard<std::mutex> lk(GetAsmSkipSyncMutex());
  const auto& jobs = GetPersistedPendingSkipJobs();
  if (jobs.empty()) return false;
  for (const auto& [jname, job] : jobs) {
    for (const auto& iname : job.index_names) {
      if (iname == index_name) return true;
    }
  }
  auto entry = GetIndexEntryShared(index_name);
  return entry && entry->spec.skip_initial_scan;
}

void HandleLocalSlotSkipMembersAck(ValkeyModuleCtx* ctx, const std::string& job_name) {
  if (job_name.empty()) return;
  bool erased = false;
  {
    std::lock_guard<std::mutex> lk(GetAsmSkipSyncMutex());
    erased = (GetPersistedExportSkipSnapshots().erase(job_name) > 0);
    if (!erased) {
      // ACK may arrive before source processes EXPORT_COMPLETED; remember it briefly so
      // EXPORT_COMPLETED can skip persisting a snapshot that target already applied.
      g_asm_acked_export_jobs[job_name] = NowMs();
    }
  }
  if (erased && ctx) {
    const int ctx_flags = ValkeyModule_GetContextFlags(ctx);
    const bool is_loading_or_replica =
        g_is_loading || g_is_aof_loading ||
        (ctx_flags & (VALKEYMODULE_CTX_FLAGS_LOADING | VALKEYMODULE_CTX_FLAGS_REPLICA)) != 0;
    if (!is_loading_or_replica) {
      EmitSkipSnapClear(ctx, job_name);
    }
  }
}

void PruneExpiredExportSkipSnapshots(int64_t now_ms) {
  // Snapshots are normally cleared immediately upon target ACK; keep a generous 24h
  // safety ceiling so prolonged outages (>120s) never lose recoverable membership data.
  constexpr int64_t kSnapshotSafetyRetentionMs = 24LL * 60LL * 60LL * 1000LL;
  constexpr int64_t kAckRetentionMs = 120000;
  std::lock_guard<std::mutex> lk(GetAsmSkipSyncMutex());
  auto& snaps = GetPersistedExportSkipSnapshots();
  for (auto it = snaps.begin(); it != snaps.end();) {
    if (it->second.created_ms > 0 && now_ms - it->second.created_ms > kSnapshotSafetyRetentionMs) {
      it = snaps.erase(it);
    } else {
      ++it;
    }
  }
  for (auto it = g_asm_acked_export_jobs.begin(); it != g_asm_acked_export_jobs.end();) {
    if (now_ms - it->second > kAckRetentionMs) {
      it = g_asm_acked_export_jobs.erase(it);
    } else {
      ++it;
    }
  }
}

static void PaginateSkipMemberEntries(
    const std::vector<std::pair<std::string, std::string>>& entries,
    uint64_t offset, size_t page_budget,
    gemini_search::RpcSlotSkipMembersResponse& resp) {
  resp.ok = true;
  resp.has_more = false;
  resp.next_offset = entries.size();
  if (offset >= entries.size()) return;

  std::map<std::string, std::vector<std::string>> page_map;
  size_t page_bytes = 0;
  size_t idx = static_cast<size_t>(offset);
  bool added_any = false;
  while (idx < entries.size()) {
    const auto& [idx_name, doc_id] = entries[idx];
    const size_t item_bytes = idx_name.size() + doc_id.size() + 16;
    if (added_any && page_bytes + item_bytes > page_budget) {
      resp.has_more = true;
      resp.next_offset = idx;
      break;
    }
    page_map[idx_name].push_back(doc_id);
    page_bytes += item_bytes;
    added_any = true;
    ++idx;
  }
  resp.index_members.reserve(page_map.size());
  for (auto& [idx_name, docs] : page_map) {
    resp.index_members.emplace_back(idx_name, std::move(docs));
  }
}

gemini_search::RpcSlotSkipMembersResponse CollectLocalSlotSkipMembers(
    const gemini_search::RpcSlotSkipMembersRequest& req) {
  gemini_search::RpcSlotSkipMembersResponse resp;
  if (gemini_search::ClusterManager::Instance().FailSkipSyncForTest()) {
    resp.ok = false;
    resp.error_msg = "ERR skip member sync fault injected";
    return resp;
  }
  if (req.slot_ranges.empty()) {
    resp.ok = true;
    return resp;
  }
  if (req.job_name.empty()) {
    resp.ok = false;
    resp.error_msg = "ERR missing slot migration job_name";
    return resp;
  }

  constexpr size_t kDefaultPageBytes = 4ULL * 1024ULL * 1024ULL;
  constexpr size_t kMaxPageBytes = 8ULL * 1024ULL * 1024ULL;
  const size_t page_budget = (req.max_bytes == 0 || req.max_bytes > kMaxPageBytes)
                                 ? kDefaultPageBytes
                                 : static_cast<size_t>(req.max_bytes);

  bool is_active_export = false;
  bool live_incomplete = false;
  std::string live_upstream_job;
  std::string live_upstream_source;
  std::vector<std::pair<std::string, std::string>> pre_entries;
  {
    std::lock_guard<std::mutex> lk(GetAsmSkipSyncMutex());
    const auto& snaps = GetPersistedExportSkipSnapshots();
    auto sit = snaps.find(req.job_name);
    if (sit != snaps.end()) {
      resp.incomplete = sit->second.incomplete;
      resp.upstream_job_name = sit->second.upstream_job_name;
      resp.upstream_source_node_id = sit->second.upstream_source_node_id;
      PaginateSkipMemberEntries(sit->second.entries, req.offset, page_budget, resp);
      return resp;
    }
    is_active_export = (g_asm_active_exports.find(req.job_name) != g_asm_active_exports.end());
    if (is_active_export) {
      for (const auto& [pjname, pjob] : GetPersistedPendingSkipJobs()) {
        if (SlotRangesOverlap(pjob.slot_ranges, req.slot_ranges)) {
          live_incomplete = true;
          live_upstream_job = pjob.job_name;
          live_upstream_source = pjob.source_node_id;
          for (const auto& [iname, docs] : pjob.pre_collected_members) {
            for (const auto& d : docs) pre_entries.emplace_back(iname, d);
          }
          break;
        }
      }
    }
  }

  if (!is_active_export) {
    resp.ok = false;
    resp.error_msg = "ERR export job snapshot unavailable";
    return resp;
  }

  // Export is still active on this source node (delKeysInSlot has not run yet).
  // Collect live SKIPINITIALSCAN membership, then re-check if EXPORT_COMPLETED froze
  // a snapshot concurrently while we were scanning (if so, prefer the frozen snapshot).
  std::unordered_set<int> requested_slots;
  for (const auto& [lo, hi] : req.slot_ranges) {
    uint16_t end = std::min<uint16_t>(hi, 16383);
    for (uint16_t s = lo; s <= end; ++s) requested_slots.insert(static_cast<int>(s));
  }

  std::vector<std::shared_ptr<IndexEntry>> skip_entries;
  {
    std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
    for (const auto& [name, entry] : GetIndices()) {
      if (entry && entry->spec.skip_initial_scan) skip_entries.push_back(entry);
    }
  }
  std::vector<std::pair<std::string, std::string>> live_entries = std::move(pre_entries);
  for (const auto& entry : skip_entries) {
    std::shared_lock<std::shared_mutex> idx_lk(entry->Mutex());
    auto all_ids = entry->doc_store.AllIds();
    for (const auto& id : all_ids) {
      int slot = static_cast<int>(gemini_search::ComputeClusterHashSlot(id));
      if (requested_slots.count(slot)) {
        live_entries.emplace_back(entry->spec.name, id);
      }
    }
  }
  std::sort(live_entries.begin(), live_entries.end());
  live_entries.erase(std::unique(live_entries.begin(), live_entries.end()), live_entries.end());

  {
    std::lock_guard<std::mutex> lk(GetAsmSkipSyncMutex());
    const auto& snaps = GetPersistedExportSkipSnapshots();
    auto sit = snaps.find(req.job_name);
    if (sit != snaps.end()) {
      resp.incomplete = sit->second.incomplete;
      resp.upstream_job_name = sit->second.upstream_job_name;
      resp.upstream_source_node_id = sit->second.upstream_source_node_id;
      PaginateSkipMemberEntries(sit->second.entries, req.offset, page_budget, resp);
      return resp;
    }
  }

  resp.incomplete = live_incomplete;
  resp.upstream_job_name = std::move(live_upstream_job);
  resp.upstream_source_node_id = std::move(live_upstream_source);
  PaginateSkipMemberEntries(live_entries, req.offset, page_budget, resp);
  return resp;
}

static void ScheduleJsonKeyRetry(ValkeyModuleCtx* ctx, const std::string& key_name);
static void JsonKeyRetryTimerCallback(ValkeyModuleCtx* ctx, void* data);

static mstime_t JsonRetryBackoffMs(int attempts) {
  if (attempts < 25) return 20;
  if (attempts < 75) return 100;
  return 500;
}

static void ArmJsonKeyRetryTimer(ValkeyModuleCtx* ctx, mstime_t delay_ms) {
  if (!ctx) return;
  if (delay_ms < 20) delay_ms = 20;
  int64_t due_ms = DocumentStore::CurrentEpochMs() + static_cast<int64_t>(delay_ms);
  if (g_json_key_retry_timer_armed) {
    if (due_ms + 5 >= g_json_key_retry_timer_due_ms) return;
    ValkeyModule_StopTimer(ctx, g_json_key_retry_timer_id, nullptr);
    g_json_key_retry_timer_armed = false;
  }
  g_json_key_retry_timer_id =
      ValkeyModule_CreateTimer(ctx, delay_ms, JsonKeyRetryTimerCallback, nullptr);
  g_json_key_retry_timer_armed = true;
  g_json_key_retry_timer_due_ms = due_ms;
}

static void ClearPendingJsonRetries(ValkeyModuleCtx* ctx) {
  g_pending_json_key_retries.clear();
  g_pending_json_key_retry_order.clear();
  if (g_json_key_retry_timer_armed) {
    if (ctx) {
      ValkeyModule_StopTimer(ctx, g_json_key_retry_timer_id, nullptr);
    }
    g_json_key_retry_timer_armed = false;
    g_json_key_retry_timer_id = 0;
    g_json_key_retry_timer_due_ms = 0;
  }
}

static int64_t GetOpenKeyAbsExpireMs(ValkeyModuleKey* rkey) {
  if (!rkey) return 0;
  mstime_t abs_ms = ValkeyModule_GetAbsExpire(rkey);
  return abs_ms > 0 ? static_cast<int64_t>(abs_ms) : 0;
}

static int64_t GetKeyAbsExpireMs(ValkeyModuleCtx* ctx, const std::string& key_name,
                                 bool* exists_out = nullptr) {
  if (exists_out) *exists_out = false;
  if (!ctx) return 0;
  ValkeyModuleString* rms_key =
      ValkeyModule_CreateString(ctx, key_name.c_str(), key_name.size());
  auto* rkey = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(
      ctx, rms_key, VALKEYMODULE_READ | VALKEYMODULE_OPEN_KEY_NOEFFECTS));
  int64_t abs_ms = 0;
  if (rkey) {
    if (ValkeyModule_KeyType(rkey) != VALKEYMODULE_KEYTYPE_EMPTY) {
      if (exists_out) *exists_out = true;
      abs_ms = GetOpenKeyAbsExpireMs(rkey);
    }
    ValkeyModule_CloseKey(rkey);
  }
  ValkeyModule_FreeString(ctx, rms_key);
  return abs_ms;
}

static void RemoveIndexedKey(IndexEntry& entry, const std::string& key_name) {
  std::unique_lock<std::shared_mutex> idx_lk(entry.Mutex());
  entry.pending_members.erase(key_name);
  if (!entry.doc_store.Contains(key_name)) return;
  RemoveDocFromIndices(entry, key_name);
  entry.doc_store.Remove(key_name);
}

static std::unordered_map<std::string, std::string> FilterStoredFieldsForKeyspace(
    const IndexSpec& spec,
    const std::unordered_map<std::string, std::string>& doc_fields) {
  std::unordered_map<std::string, std::string> stored;
  stored.reserve(doc_fields.size());
  for (const auto& [fname, fval] : doc_fields) {
    const auto* fspec = spec.FindField(fname);
    // Prefix-backed ON HASH / ON JSON indices already store raw VECTOR blobs in
    // Redis keyspace and in VectorIndex/HnswIndex; omitting them from
    // DocumentStore avoids 3x memory amplification on vector workloads.
    if (fspec && fspec->type == FieldType::kVector) continue;
    stored.emplace(fname, fval);
  }
  return stored;
}

static void IndexHashKeyInternal(ValkeyModuleCtx* ctx, IndexEntry& entry,
                                 const std::string& key_name, bool preserve_existing_hnsw) {
  ValkeyModuleString* rms_key =
      ValkeyModule_CreateString(ctx, key_name.c_str(), key_name.size());
  auto* rkey = static_cast<ValkeyModuleKey*>(
      ValkeyModule_OpenKey(ctx, rms_key, VALKEYMODULE_READ));
  if (!rkey || ValkeyModule_KeyType(rkey) != VALKEYMODULE_KEYTYPE_HASH) {
    if (rkey) ValkeyModule_CloseKey(rkey);
    ValkeyModule_FreeString(ctx, rms_key);
    RemoveIndexedKey(entry, key_name);
    return;
  }

  int64_t expire_at_ms = GetOpenKeyAbsExpireMs(rkey);

  std::unordered_map<std::string, std::string> doc_fields;
  for (auto& fspec : entry.spec.fields) {
    ValkeyModuleString* val = nullptr;
    ValkeyModule_HashGet(rkey, VALKEYMODULE_HASH_CFIELDS, fspec.name.c_str(),
                        &val, NULL);
    if (val) {
      size_t len = 0;
      const char* data = ValkeyModule_StringPtrLen(val, &len);
      doc_fields[fspec.name] = std::string(data, len);
      ValkeyModule_FreeString(ctx, val);
    }
  }
  ValkeyModule_CloseKey(rkey);
  ValkeyModule_FreeString(ctx, rms_key);

  if (doc_fields.empty() || !PassesIndexFilter(entry.spec, doc_fields)) {
    RemoveIndexedKey(entry, key_name);
    return;
  }

  auto stored_fields = FilterStoredFieldsForKeyspace(entry.spec, doc_fields);
  {
    std::unique_lock<std::shared_mutex> idx_lk(entry.Mutex());
    RemoveDocFromIndices(entry, key_name);
    entry.doc_store.Add(key_name, stored_fields, {}, false, expire_at_ms);
    if (preserve_existing_hnsw) {
      AddDocToIndicesSkippingExistingHnsw(entry, key_name, doc_fields);
    } else {
      AddDocToIndices(entry, key_name, doc_fields);
    }
  }
}

void IndexHashKey(ValkeyModuleCtx* ctx, IndexEntry& entry,
                  const std::string& key_name) {
  IndexHashKeyInternal(ctx, entry, key_name, /*preserve_existing_hnsw=*/false);
}

static bool IsJsonWs(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static std::string TrimJsonWs(const std::string& s) {
  size_t b = 0;
  while (b < s.size() && IsJsonWs(s[b])) b++;
  size_t e = s.size();
  while (e > b && IsJsonWs(s[e - 1])) e--;
  return s.substr(b, e - b);
}

static std::string ParseJsonStringToken(const std::string& s, size_t& i) {
  std::string out;
  if (i >= s.size() || s[i] != '"') return out;
  i++;  // skip opening '"'
  while (i < s.size()) {
    char c = s[i++];
    if (c == '\\' && i < s.size()) {
      char esc = s[i++];
      switch (esc) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        default: out.push_back(esc); break;
      }
    } else if (c == '"') {
      break;
    } else {
      out.push_back(c);
    }
  }
  return out;
}

static void ExtractJsonValuesRec(const std::string& s, size_t& i,
                                 std::vector<std::string>& out) {
  while (i < s.size() && IsJsonWs(s[i])) i++;
  if (i >= s.size()) return;

  if (s[i] == '[') {
    i++;  // skip '['
    while (i < s.size()) {
      while (i < s.size() && (IsJsonWs(s[i]) || s[i] == ',')) i++;
      if (i >= s.size() || s[i] == ']') {
        if (i < s.size()) i++;
        break;
      }
      ExtractJsonValuesRec(s, i, out);
    }
    return;
  }

  if (s[i] == '"') {
    out.push_back(ParseJsonStringToken(s, i));
    return;
  }

  if (s[i] == '{') {
    // Skip nested JSON object
    int depth = 0;
    bool in_str = false;
    while (i < s.size()) {
      char c = s[i++];
      if (in_str) {
        if (c == '\\' && i < s.size()) i++;
        else if (c == '"') in_str = false;
      } else if (c == '"') {
        in_str = true;
      } else if (c == '{') {
        depth++;
      } else if (c == '}') {
        depth--;
        if (depth == 0) break;
      }
    }
    return;
  }

  size_t start = i;
  while (i < s.size() && s[i] != ',' && s[i] != ']' && s[i] != '}') i++;
  std::string val = TrimJsonWs(s.substr(start, i - start));
  if (!val.empty() && val != "null") out.push_back(std::move(val));
}

static std::vector<std::string> ExtractJsonArray(const std::string& raw) {
  std::string trimmed = TrimJsonWs(raw);
  std::vector<std::string> results;
  if (trimmed.empty()) return results;
  size_t i = 0;
  ExtractJsonValuesRec(trimmed, i, results);
  return results;
}

static std::string ExtractJsonScalar(const std::string& raw) {
  auto vals = ExtractJsonArray(raw);
  return vals.empty() ? std::string() : vals.front();
}

static std::string ExtractJsonVectorBlob(const std::string& raw, size_t dim,
                                         VectorDataType dtype) {
  if (dim == 0) return {};
  std::string trimmed = TrimJsonWs(raw);
  if (trimmed.empty() || trimmed.front() != '[') return {};

  size_t i = 1;  // skip outer '['
  while (i < trimmed.size() && IsJsonWs(trimmed[i])) i++;
  if (i >= trimmed.size()) return {};

  // JSONPath ($.vec) wraps matched values in an outer JSON array: [[v0, v1, ...]].
  // Unwrap one level to read the first matched vector array.
  if (trimmed[i] == '[') {
    i++;  // skip inner '['
    while (i < trimmed.size() && IsJsonWs(trimmed[i])) i++;
  }

  std::vector<double> vals;
  vals.reserve(dim);
  bool closed = false;
  while (i < trimmed.size()) {
    while (i < trimmed.size() && IsJsonWs(trimmed[i])) i++;
    if (i >= trimmed.size()) return {};
    if (trimmed[i] == ']') {
      closed = true;
      break;
    }
    if (trimmed[i] == '"' || trimmed[i] == '[' || trimmed[i] == '{') {
      return {};
    }
    size_t start = i;
    while (i < trimmed.size() && trimmed[i] != ',' && trimmed[i] != ']') i++;
    std::string tok = TrimJsonWs(trimmed.substr(start, i - start));
    double num = 0.0;
    if (!TryParseDouble(tok, num)) return {};
    vals.push_back(num);
    if (vals.size() > dim) return {};

    if (i < trimmed.size() && trimmed[i] == ',') {
      i++;
    } else if (i < trimmed.size() && trimmed[i] == ']') {
      closed = true;
      break;
    } else {
      return {};
    }
  }
  if (!closed || vals.size() != dim) return {};

  std::string blob;
  if (dtype == VectorDataType::kFloat64) {
    blob.resize(dim * sizeof(double));
    for (size_t k = 0; k < dim; k++) {
      std::memcpy(blob.data() + k * sizeof(double), &vals[k], sizeof(double));
    }
  } else if (dtype == VectorDataType::kFloat16) {
    blob.resize(dim * sizeof(uint16_t));
    for (size_t k = 0; k < dim; k++) {
      uint16_t h = Float32ToFloat16(static_cast<float>(vals[k]));
      std::memcpy(blob.data() + k * sizeof(uint16_t), &h, sizeof(uint16_t));
    }
  } else if (dtype == VectorDataType::kBFloat16) {
    blob.resize(dim * sizeof(uint16_t));
    for (size_t k = 0; k < dim; k++) {
      uint16_t bf = Float32ToBFloat16(static_cast<float>(vals[k]));
      std::memcpy(blob.data() + k * sizeof(uint16_t), &bf, sizeof(uint16_t));
    }
  } else {
    blob.resize(dim * sizeof(float));
    for (size_t k = 0; k < dim; k++) {
      float f = static_cast<float>(vals[k]);
      std::memcpy(blob.data() + k * sizeof(float), &f, sizeof(float));
    }
  }
  return blob;
}

// RESTORE-ASKING has already installed this key on the importing primary,
// but the notification's module client does not inherit the ASKING flag.
// Read only the key that raised this event. Scans, replicas and retries must
// still use the normal routed command. Resolve lazily for either load order.
static bool ReadImportingJsonField(ValkeyModuleCtx* ctx, ValkeyModuleString* event_key,
                                   const std::string& path, std::string& raw) {
  if (!event_key || !gemini_search::ClusterManager::Instance().IsClusterMode() ||
      !(ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_PRIMARY)) return false;
  auto* read = reinterpret_cast<GeminiJsonReadPath*>(ValkeyModule_GetSharedAPI(ctx, kGeminiJsonReadPath));
  if (!read) return false;
  auto* key = ValkeyModule_OpenKey(ctx, event_key, VALKEYMODULE_READ | VALKEYMODULE_OPEN_KEY_NOEFFECTS);
  if (!key) return false;
  ValkeyModuleString* result = nullptr;
  int status = read(ctx, key, path.data(), path.size(), &result);
  ValkeyModule_CloseKey(key);
  if (result) {
    size_t len = 0;
    const char* data = ValkeyModule_StringPtrLen(result, &len);
    raw.assign(data, len);
    ValkeyModule_FreeString(ctx, result);
  }
  return status == VALKEYMODULE_OK;
}

static bool IndexJsonKeyInternal(ValkeyModuleCtx* ctx, IndexEntry& entry,
                                 const std::string& key_name,
                                 bool preserve_existing_hnsw,
                                 bool schedule_on_moved = true,
                                 ValkeyModuleString* event_key = nullptr) {
  bool key_exists = false;
  int64_t expire_at_ms = GetKeyAbsExpireMs(ctx, key_name, &key_exists);
  if (!key_exists) {
    entry.pending_members.erase(key_name);
    RemoveIndexedKey(entry, key_name);
    return true;
  }

  std::unordered_map<std::string, std::string> doc_fields;

  // Record deferred JSON writes against this entry, not every index
  // that happens to match the same prefix at retry time.
  // Freshness rule: while JSON.GET extraction fails (e.g. reply byte limit or
  // cluster migration), keep any existing indexed document intact rather than
  // deleting it or committing a partial field set, and retry until readable.
  auto defer = [&]() {
    entry.pending_members.insert(key_name);
    if (schedule_on_moved) ScheduleJsonKeyRetry(ctx, key_name);
    return false;
  };
  gemini_search::FieldFailures malformed;
  for (auto& fspec : entry.spec.fields) {
    const std::string& path =
        fspec.json_path.empty() ? fspec.name : fspec.json_path;

    ValkeyModuleString* rms_key =
        ValkeyModule_CreateString(ctx, key_name.c_str(), key_name.size());
    ValkeyModuleString* rms_path =
        ValkeyModule_CreateString(ctx, path.c_str(), path.size());
    ValkeyModuleCallReply* reply =
        ValkeyModule_Call(ctx, "JSON.GET", "ssE", rms_key, rms_path);
    ValkeyModule_FreeString(ctx, rms_key);
    ValkeyModule_FreeString(ctx, rms_path);

    if (!reply) {
      if (schedule_on_moved && !gemini_search::ClusterManager::Instance().IsClusterMode() &&
          entry.stats) {
        entry.stats->json_errors.fetch_add(1, std::memory_order_relaxed);
      }
      return defer();
    }
    std::string raw;
    int rtype = ValkeyModule_CallReplyType(reply);
    if (rtype == VALKEYMODULE_REPLY_ERROR) {
      size_t elen = 0;
      const char* edata = ValkeyModule_CallReplyStringPtr(reply, &elen);
      std::string_view err_sv = (edata && elen > 0) ? std::string_view(edata, elen) : std::string_view();
      bool is_wrongtype = err_sv.find("WRONGTYPE") != std::string_view::npos;
      bool transient_cluster_err =
          err_sv.find("MOVED") != std::string_view::npos ||
          err_sv.find("ASK") != std::string_view::npos ||
          err_sv.find("CLUSTERDOWN") != std::string_view::npos ||
          err_sv.find("non local key") != std::string_view::npos;
      ValkeyModule_FreeCallReply(reply);
      if (is_wrongtype) {
        entry.pending_members.erase(key_name);
        RemoveIndexedKey(entry, key_name);
        return true;
      }
      if (!transient_cluster_err || !ReadImportingJsonField(ctx, event_key, path, raw)) {
        if (!transient_cluster_err && schedule_on_moved && entry.stats) {
          entry.stats->json_errors.fetch_add(1, std::memory_order_relaxed);
        }
        return defer();
      }
    } else {
      if (rtype == VALKEYMODULE_REPLY_STRING) {
        size_t len = 0;
        const char* data = ValkeyModule_CallReplyStringPtr(reply, &len);
        if (data) raw.assign(data, len);
      }
      ValkeyModule_FreeCallReply(reply);
    }
    // JSONPath wraps matches in an array. [] is absent, [[]] is a present empty array.
    const bool wrapped = !path.empty() && path.front() == '$';
    if (raw.empty() || raw == "null" || (wrapped && (raw == "[]" || raw == "[null]"))) continue;

    if (fspec.type == FieldType::kTag) {
      auto vals = ExtractJsonArray(raw);
      if (!vals.empty() && std::all_of(vals.begin(), vals.end(), [](const auto& v) { return v.empty(); })) {
        doc_fields.emplace(fspec.name, "");
      }
      // On JSON, default TAG semantics treat each string as an atomic value (not split on ','),
      // so join multiple JSON array elements with ASCII Unit Separator '\x1F' unless a custom
      // non-comma SEPARATOR was explicitly configured.
      char join_sep = (fspec.tag_separator == ',') ? '\x1F' : fspec.tag_separator;
      std::string sep(1, join_sep);
      for (auto& v : vals) {
        if (!v.empty()) {
          if (doc_fields.find(fspec.name) == doc_fields.end())
            doc_fields[fspec.name] = v;
          else
            doc_fields[fspec.name] += sep + v;
        }
      }
    } else if (fspec.type == FieldType::kText) {
      auto vals = ExtractJsonArray(raw);
      if (!vals.empty() && std::all_of(vals.begin(), vals.end(), [](const auto& v) { return v.empty(); })) {
        doc_fields.emplace(fspec.name, "");
      }
      for (auto& v : vals) {
        if (!v.empty()) {
          if (doc_fields.find(fspec.name) == doc_fields.end())
            doc_fields[fspec.name] = v;
          else
            doc_fields[fspec.name] += " " + v;
        }
      }
    } else if (fspec.type == FieldType::kNumeric) {
      auto vals = ExtractJsonArray(raw);
      for (auto& v : vals) {
        double num = 0;
        if (TryParseDouble(v, num)) {
          if (doc_fields.find(fspec.name) == doc_fields.end())
            doc_fields[fspec.name] = v;
          else
            doc_fields[fspec.name] += "," + v;
        }
      }
    } else if (fspec.type == FieldType::kVector) {
      std::string blob = ExtractJsonVectorBlob(
          raw, fspec.vector_params.dim, fspec.vector_params.data_type);
      if (!blob.empty()) doc_fields[fspec.name] = std::move(blob);
      else if (!fspec.noindex) ++malformed.vector;
    } else {
      const bool nested = wrapped ? raw.starts_with("[[") : raw.front() == '[';
      std::string scalar = nested ? std::string{} : ExtractJsonScalar(raw);
      if (!scalar.empty()) doc_fields[fspec.name] = std::move(scalar);
      else if (!fspec.noindex && fspec.type == FieldType::kGeo) ++malformed.geo;
      else if (!fspec.noindex && fspec.type == FieldType::kGeoShape) ++malformed.shape;
    }
  }

  entry.pending_members.erase(key_name);
  const bool accepted = PassesIndexFilter(entry.spec, doc_fields);
  // Only extraction failures need counting here. Parsed values are validated downstream.
  if (accepted && entry.stats) {
    if (malformed.vector) entry.stats->vector_errors.fetch_add(malformed.vector, std::memory_order_relaxed);
    if (malformed.geo) entry.stats->geo_errors.fetch_add(malformed.geo, std::memory_order_relaxed);
    if (malformed.shape) entry.stats->shape_errors.fetch_add(malformed.shape, std::memory_order_relaxed);
  }
  if (doc_fields.empty() || !accepted) {
    RemoveIndexedKey(entry, key_name);
    return true;
  }

  auto stored_fields = FilterStoredFieldsForKeyspace(entry.spec, doc_fields);
  {
    std::unique_lock<std::shared_mutex> idx_lk(entry.Mutex());
    RemoveDocFromIndices(entry, key_name);
    entry.doc_store.Add(key_name, stored_fields, {}, false, expire_at_ms);
    if (preserve_existing_hnsw) {
      AddDocToIndicesSkippingExistingHnsw(entry, key_name, doc_fields);
    } else {
      AddDocToIndices(entry, key_name, doc_fields);
    }
  }
  return true;
}

static void JsonKeyRetryTimerCallback(ValkeyModuleCtx* ctx, void* /*data*/) {
  g_json_key_retry_timer_armed = false;
  g_json_key_retry_timer_id = 0;
  g_json_key_retry_timer_due_ms = 0;
  if (g_pending_json_key_retries.empty() || !ctx) {
    g_pending_json_key_retry_order.clear();
    return;
  }

  // Process up to kMaxJsonRetryBatch due keys per tick in FIFO round-robin order
  // so large backlogs stay bounded on the main thread while each key respects its
  // own backoff deadline (preventing >64-key backlogs from spinning at 20ms).
  constexpr size_t kMaxJsonRetryBatch = 64;
  const int64_t now_ms = DocumentStore::CurrentEpochMs();
  std::vector<std::pair<std::string, int>> slice;
  slice.reserve(std::min(g_pending_json_key_retries.size(), kMaxJsonRetryBatch));
  size_t scanned = 0;
  const size_t initial_queue_len = g_pending_json_key_retry_order.size();
  while (scanned < initial_queue_len && !g_pending_json_key_retry_order.empty() &&
         slice.size() < kMaxJsonRetryBatch) {
    std::string key = std::move(g_pending_json_key_retry_order.front());
    g_pending_json_key_retry_order.pop_front();
    ++scanned;
    auto it = g_pending_json_key_retries.find(key);
    if (it == g_pending_json_key_retries.end()) continue;
    if (it->second.next_retry_ms > now_ms) {
      g_pending_json_key_retry_order.push_back(std::move(key));
      continue;
    }
    slice.emplace_back(std::move(key), it->second.attempts);
    g_pending_json_key_retries.erase(it);
  }

  if (!slice.empty()) {
    ValkeyModule_SelectDb(ctx, 0);
    std::vector<std::shared_ptr<IndexEntry>> json_indices;
    {
      std::shared_lock<std::shared_mutex> tbl_lk(GetIndicesMutex());
      for (const auto& [name, entry_ptr] : GetIndices()) {
        if (entry_ptr && entry_ptr->spec.HasPrefixes() &&
            entry_ptr->spec.source_type == IndexSourceType::kJson) {
          json_indices.push_back(entry_ptr);
        }
      }
    }

    for (const auto& [key_name, attempts] : slice) {
      bool exists = false;
      GetKeyAbsExpireMs(ctx, key_name, &exists);
      if (!exists) {
        for (const auto& entry_ptr : json_indices) {
          if (!entry_ptr->spec.MatchesPrefix(key_name)) continue;
          entry_ptr->pending_members.erase(key_name);
          RemoveIndexedKey(*entry_ptr, key_name);
        }
        continue;
      }

      bool still_deferred = false;
      for (const auto& entry_ptr : json_indices) {
        if (!entry_ptr->spec.MatchesPrefix(key_name)) continue;
        if (entry_ptr->spec.skip_initial_scan && !entry_ptr->pending_members.count(key_name)) continue;
        if (!IndexJsonKeyInternal(ctx, *entry_ptr, key_name,
                                  /*preserve_existing_hnsw=*/false,
                                  /*schedule_on_moved=*/false)) {
          still_deferred = true;
        }
      }
      if (still_deferred) {
        int next_attempts = (attempts < 1000) ? (attempts + 1) : 1000;
        int64_t next_due_ms =
            DocumentStore::CurrentEpochMs() + static_cast<int64_t>(JsonRetryBackoffMs(next_attempts));
        auto [it, inserted] = g_pending_json_key_retries.emplace(
            key_name, PendingJsonRetry{next_attempts, next_due_ms});
        if (inserted) {
          g_pending_json_key_retry_order.push_back(key_name);
        } else {
          it->second.attempts = next_attempts;
          it->second.next_retry_ms = next_due_ms;
        }
      }
    }
  }

  if (g_pending_json_key_retries.empty()) {
    g_pending_json_key_retry_order.clear();
  } else {
    int64_t now_after = DocumentStore::CurrentEpochMs();
    int64_t earliest_due = std::numeric_limits<int64_t>::max();
    for (const auto& [k, st] : g_pending_json_key_retries) {
      if (st.next_retry_ms < earliest_due) earliest_due = st.next_retry_ms;
    }
    int64_t wait_ms = (earliest_due <= now_after) ? 20 : (earliest_due - now_after);
    if (wait_ms < 20) wait_ms = 20;
    if (wait_ms > 500) wait_ms = 500;
    ArmJsonKeyRetryTimer(ctx, static_cast<mstime_t>(wait_ms));
  }
}

static void ScheduleJsonKeyRetry(ValkeyModuleCtx* ctx, const std::string& key_name) {
  if (!ctx) return;
  const int64_t due_ms = DocumentStore::CurrentEpochMs() + 20;
  auto [it, inserted] =
      g_pending_json_key_retries.emplace(key_name, PendingJsonRetry{0, due_ms});
  if (inserted) {
    g_pending_json_key_retry_order.push_back(key_name);
  } else {
    it->second.attempts = 0;
    it->second.next_retry_ms = due_ms;
  }
  ArmJsonKeyRetryTimer(ctx, 20);
}

void IndexJsonKey(ValkeyModuleCtx* ctx, IndexEntry& entry,
                  const std::string& key_name) {
  IndexJsonKeyInternal(ctx, entry, key_name, /*preserve_existing_hnsw=*/false);
}

void RefreshIndexMembers(ValkeyModuleCtx* ctx, IndexEntry& entry) {
  auto ids = entry.doc_store.AllIds();
  ids.insert(ids.end(), entry.pending_members.begin(), entry.pending_members.end());
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  for (const auto& id : ids) {
    if (!entry.spec.MatchesPrefix(id)) continue;
    if (entry.spec.source_type == IndexSourceType::kJson) IndexJsonKey(ctx, entry, id);
    else IndexHashKey(ctx, entry, id);
    // Unreadable JSON members remain pending until promotion or retry.
    if (entry.spec.source_type == IndexSourceType::kHash) entry.pending_members.erase(id);
  }
}

struct ScanPrivdata {
  ValkeyModuleCtx* ctx;
  IndexEntry* entry;
  size_t keys_seen = 0;
  bool preserve_existing_hnsw = false;
};

static void ScanCallback(ValkeyModuleCtx* /*ctx*/, ValkeyModuleString* keyname,
                         ValkeyModuleKey* /*key*/, void* privdata) {
  auto* pd = static_cast<ScanPrivdata*>(privdata);
  pd->keys_seen++;
  size_t len = 0;
  const char* data = ValkeyModule_StringPtrLen(keyname, &len);
  std::string key_str(data, len);
  int importing_slot = -1;
  if (IsAsmSlotImporting(key_str, &importing_slot)) {
    g_asm_deferred_keys[importing_slot].insert(std::move(key_str));
    return;
  }
  if (pd->entry->spec.MatchesPrefix(key_str)) {
    if (pd->entry->spec.source_type == IndexSourceType::kJson)
      IndexJsonKeyInternal(pd->ctx, *pd->entry, key_str, pd->preserve_existing_hnsw);
    else
      IndexHashKeyInternal(pd->ctx, *pd->entry, key_str, pd->preserve_existing_hnsw);
  }
}

void ScanExistingKeys(ValkeyModuleCtx* ctx, IndexEntry& entry) {
  auto* cursor = ValkeyModule_ScanCursorCreate();
  ScanPrivdata pd{ctx, &entry, 0, false};
  while (ValkeyModule_Scan(ctx, cursor, ScanCallback, &pd)) {}
  ValkeyModule_ScanCursorDestroy(cursor);
  std::unique_lock lock(entry.Mutex());
  entry.bg_indexing = false;
  entry.percent_indexed = 1.0;
}

void ScanExistingKeysPreservingHnsw(ValkeyModuleCtx* ctx, IndexEntry& entry) {
  auto* cursor = ValkeyModule_ScanCursorCreate();
  ScanPrivdata pd{ctx, &entry, 0, true};
  while (ValkeyModule_Scan(ctx, cursor, ScanCallback, &pd)) {}
  ValkeyModule_ScanCursorDestroy(cursor);
  std::unique_lock lock(entry.Mutex());
  entry.bg_indexing = false;
  entry.percent_indexed = 1.0;
}

namespace {

struct BgScanState {
  uint64_t generation = 0;
  int db_id = 0;
  ValkeyModuleScanCursor* cursor = nullptr;
  ValkeyModuleTimerID timer_id = 0;
};

struct BgTimerToken {
  std::string index_name;
  uint64_t generation = 0;
};

static std::unordered_map<std::string, BgScanState> g_bg_scans;

void BgScanTimerCallback(ValkeyModuleCtx* ctx, void* data) {
  std::unique_ptr<BgTimerToken> tok(static_cast<BgTimerToken*>(data));
  auto sit = g_bg_scans.find(tok->index_name);
  if (sit == g_bg_scans.end() || sit->second.generation != tok->generation) {
    return;
  }

  auto iit = GetIndices().find(tok->index_name);
  if (iit == GetIndices().end() || !iit->second || iit->second->generation != tok->generation) {
    if (sit->second.cursor) ValkeyModule_ScanCursorDestroy(sit->second.cursor);
    g_bg_scans.erase(sit);
    return;
  }

  auto& state = sit->second;
  auto& entry = *iit->second;
  ValkeyModule_SelectDb(ctx, state.db_id);

  const size_t batch_limit = GetBgIndexBatchKeys();
  const int64_t start_ms = NowMs();
  ScanPrivdata pd{ctx, &entry, 0};
  bool more = true;
  while (pd.keys_seen < batch_limit) {
    more = (ValkeyModule_Scan(ctx, state.cursor, ScanCallback, &pd) != 0);
    if (!more) break;
    if (NowMs() - start_ms >= 2) break;
  }

  std::unique_lock lock(entry.Mutex());
  entry.bg_scanned_keys += pd.keys_seen;
  if (!more) {
    entry.bg_indexing = false;
    entry.percent_indexed = 1.0;
    lock.unlock();
    if (state.cursor) ValkeyModule_ScanCursorDestroy(state.cursor);
    g_bg_scans.erase(sit);
    return;
  }

  double denom = static_cast<double>(
      entry.bg_total_keys > 0 ? entry.bg_total_keys : 1);
  double pct = static_cast<double>(entry.bg_scanned_keys) / denom;
  if (pct > 0.99) pct = 0.99;
  entry.percent_indexed = pct;
  lock.unlock();

  auto* next_tok = new BgTimerToken{tok->index_name, tok->generation};
  state.timer_id = ValkeyModule_CreateTimer(
      ctx, static_cast<mstime_t>(GetBgIndexTickMs()), BgScanTimerCallback, next_tok);
}

}  // namespace

void StopBackgroundIndexing(ValkeyModuleCtx* ctx, const std::string& index_name) {
  auto sit = g_bg_scans.find(index_name);
  if (sit == g_bg_scans.end()) return;
  if (ctx && sit->second.timer_id != 0) {
    void* timer_data = nullptr;
    if (ValkeyModule_StopTimer(ctx, sit->second.timer_id, &timer_data) == VALKEYMODULE_OK &&
        timer_data != nullptr) {
      delete static_cast<BgTimerToken*>(timer_data);
    }
  }
  if (sit->second.cursor) {
    ValkeyModule_ScanCursorDestroy(sit->second.cursor);
  }
  g_bg_scans.erase(sit);
}

void StopAllBackgroundIndexing(ValkeyModuleCtx* ctx) {
  for (auto& [name, state] : g_bg_scans) {
    if (ctx && state.timer_id != 0) {
      void* timer_data = nullptr;
      if (ValkeyModule_StopTimer(ctx, state.timer_id, &timer_data) == VALKEYMODULE_OK &&
          timer_data != nullptr) {
        delete static_cast<BgTimerToken*>(timer_data);
      }
    }
    if (state.cursor) {
      ValkeyModule_ScanCursorDestroy(state.cursor);
    }
  }
  g_bg_scans.clear();
}

static bool IsClusterStateOk(ValkeyModuleCtx* ctx);
static void ScheduleClusterJsonRecovery(ValkeyModuleCtx* ctx, const std::string& idx_name);

void StartOrRunInitialScan(ValkeyModuleCtx* ctx, IndexEntry& entry) {
  if (entry.spec.source_type == IndexSourceType::kJson &&
      gemini_search::ClusterManager::Instance().IsClusterMode() &&
      !IsClusterStateOk(ctx)) {
    ScheduleClusterJsonRecovery(ctx, entry.spec.name);
    return;
  }
  unsigned long long db_size = ValkeyModule_DbSize(ctx);
  size_t min_keys = GetBgIndexMinKeys();
  if (db_size == 0 || db_size < min_keys) {
    ScanExistingKeys(ctx, entry);
    return;
  }

  StopBackgroundIndexing(ctx, entry.spec.name);
  entry.generation = NextIndexGeneration();
  {
    std::unique_lock lock(entry.Mutex());
    entry.bg_indexing = true;
    entry.bg_scanned_keys = 0;
    entry.bg_total_keys = static_cast<uint64_t>(db_size);
    entry.percent_indexed = 0.0;
  }

  BgScanState state;
  state.generation = entry.generation;
  state.db_id = ValkeyModule_GetSelectedDb(ctx);
  state.cursor = ValkeyModule_ScanCursorCreate();
  auto* tok = new BgTimerToken{entry.spec.name, entry.generation};
  state.timer_id = ValkeyModule_CreateTimer(
      ctx, static_cast<mstime_t>(GetBgIndexTickMs()), BgScanTimerCallback, tok);
  g_bg_scans[entry.spec.name] = state;
}

int OnKeyspaceEvent(ValkeyModuleCtx* ctx, int type, const char* event,
                    ValkeyModuleString* key) {
  if (g_is_loading) return VALKEYMODULE_OK;
  // Search indices only track DB 0; ignore keyspace events originating from other DBs.
  if (ValkeyModule_GetSelectedDb(ctx) != 0) return VALKEYMODULE_OK;

  size_t len = 0;
  const char* data = ValkeyModule_StringPtrLen(key, &len);
  std::string key_str(data, len);

  bool is_del = (strcmp(event, "del") == 0 || strcmp(event, "unlink") == 0 ||
                 strcmp(event, "expired") == 0 || strcmp(event, "evicted") == 0 ||
                 strcmp(event, "rename_from") == 0 ||
                 strcmp(event, "move_from") == 0);
  bool is_expire_set = (strcmp(event, "expire") == 0);
  bool is_persist = (strcmp(event, "persist") == 0);
  bool is_generic_reindex = (strcmp(event, "rename_to") == 0 ||
                             strcmp(event, "move_to") == 0 ||
                             strcmp(event, "restore") == 0 ||
                             strcmp(event, "copy_to") == 0);
  bool is_hash_write = (strcmp(event, "hset") == 0 || strcmp(event, "hdel") == 0 ||
                        strcmp(event, "hincrby") == 0 ||
                        strcmp(event, "hincrbyfloat") == 0 ||
                        strcmp(event, "hmset") == 0 || strcmp(event, "hsetnx") == 0 ||
                        strcmp(event, "hexpired") == 0);
  bool is_json_write = (strcmp(event, "json.set") == 0 || strcmp(event, "json.del") == 0 ||
                        strcmp(event, "json.forget") == 0 ||
                        strcmp(event, "json.merge") == 0 ||
                        strcmp(event, "json.clear") == 0 ||
                        strcmp(event, "json.toggle") == 0 ||
                        strcmp(event, "json.arrappend") == 0 ||
                        strcmp(event, "json.arrinsert") == 0 ||
                        strcmp(event, "json.arrpop") == 0 ||
                        strcmp(event, "json.arrtrim") == 0 ||
                        strcmp(event, "json.numincrby") == 0 ||
                        strcmp(event, "json.nummultby") == 0 ||
                        strcmp(event, "json.strappend") == 0);

  // Defer indexing of keys in slots actively undergoing atomic slot import until
  // IMPORT_COMPLETED transfers slot ownership atomically. This prevents scatter-gather
  // FT.SEARCH / FT.AGGREGATE from double-counting importing documents while source still owns the slot.
  int importing_slot = -1;
  if (IsAsmSlotImporting(key_str, &importing_slot)) {
    if (is_del) {
      auto it = g_asm_deferred_keys.find(importing_slot);
      if (it != g_asm_deferred_keys.end()) it->second.erase(key_str);
    } else if (is_hash_write || is_json_write || is_generic_reindex || is_expire_set || is_persist) {
      g_asm_deferred_keys[importing_slot].insert(std::move(key_str));
    }
    return VALKEYMODULE_OK;
  }

  bool fetched_expire = false;
  int64_t key_abs_expire_ms = 0;

  // Pin matching entries, then release the table lock before calling Redis.
  std::vector<std::shared_ptr<IndexEntry>> matches;
  {
    std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
    for (const auto& [name, entry] : GetIndices()) {
      if (entry && entry->spec.HasPrefixes() && entry->spec.MatchesPrefix(key_str)) {
        matches.push_back(entry);
      }
    }
  }
  // SET and destination writes such as SUNIONSTORE can replace an indexed
  // key without emitting a separate deletion event. Check the destination
  // once, outside all index locks, even when multiple prefixes match.
  constexpr int other_types = VALKEYMODULE_NOTIFY_STRING | VALKEYMODULE_NOTIFY_LIST |
                              VALKEYMODULE_NOTIFY_SET | VALKEYMODULE_NOTIFY_ZSET |
                              VALKEYMODULE_NOTIFY_STREAM;
  if ((type & other_types) && !matches.empty()) {
    auto* current = ValkeyModule_OpenKey(ctx, key, VALKEYMODULE_READ | VALKEYMODULE_OPEN_KEY_NOTOUCH);
    int current_type = current ? ValkeyModule_KeyType(current) : VALKEYMODULE_KEYTYPE_EMPTY;
    if (current) ValkeyModule_CloseKey(current);
    if (current_type != VALKEYMODULE_KEYTYPE_HASH && current_type != VALKEYMODULE_KEYTYPE_MODULE) {
      is_del = true;
    }
  }
  for (const auto& entry_ptr : matches) {
    auto& entry = *entry_ptr;

    if (is_del || (is_hash_write && entry.spec.source_type == IndexSourceType::kJson) ||
        (is_json_write && entry.spec.source_type != IndexSourceType::kJson)) {
      RemoveIndexedKey(entry, key_str);
      if (g_is_aof_loading && entry.spec.source_type == IndexSourceType::kJson) {
        auto it = g_aof_dirty_json_keys.find(entry_ptr);
        if (it != g_aof_dirty_json_keys.end()) it->second.erase(key_str);
      }
    } else if (is_expire_set || is_persist) {
      if (!fetched_expire) {
        key_abs_expire_ms = is_persist ? 0 : GetKeyAbsExpireMs(ctx, key_str);
        fetched_expire = true;
      }
      std::unique_lock<std::shared_mutex> idx_lk(entry.Mutex());
      entry.doc_store.SetExpireAtMs(key_str, key_abs_expire_ms);
    } else if (entry.spec.source_type == IndexSourceType::kJson) {
      if (is_json_write || is_generic_reindex) {
        if (g_is_aof_loading) {
          // Defer JSON.GET until LOADING_ENDED so server.loading does not reject RM_Call.
          g_aof_dirty_json_keys[entry_ptr].insert(key_str);
        } else {
          IndexJsonKeyInternal(ctx, entry, key_str, /*preserve_existing_hnsw=*/false,
                               /*schedule_on_moved=*/true, key);
        }
      }
    } else if (is_hash_write || is_generic_reindex) {
      IndexHashKey(ctx, entry, key_str);
    }
  }

  return VALKEYMODULE_OK;
}

void OnFlushDbEvent(ValkeyModuleCtx* ctx, ValkeyModuleEvent /*eid*/,
                    uint64_t subevent, void* data) {
  auto* fi = static_cast<ValkeyModuleFlushInfo*>(data);
  // Search indices only track DB 0; ignore FLUSHDB on other databases (e.g. SELECT 1; FLUSHDB).
  if (fi != nullptr && fi->dbnum != -1 && fi->dbnum != 0) {
    return;
  }
  if (subevent == VALKEYMODULE_SUBEVENT_FLUSHDB_START) {
    g_asm_deferred_keys.clear();
    {
      std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
      GetPersistedPendingSkipJobs().clear();
      GetPersistedExportSkipSnapshots().clear();
      g_asm_active_exports.clear();
      g_asm_acked_export_jobs.clear();
      RecomputeAsmSkipSyncIncompleteSlotsLocked();
    }
    ClearSuggestChunkStaging(fi ? fi->dbnum : -1);
    ClearPendingJsonRetries(ctx);
    StopAllBackgroundIndexing(ctx);
  } else if (subevent == VALKEYMODULE_SUBEVENT_FLUSHDB_END) {
    g_asm_deferred_keys.clear();
    {
      std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
      GetPersistedPendingSkipJobs().clear();
      GetPersistedExportSkipSnapshots().clear();
      g_asm_active_exports.clear();
      g_asm_acked_export_jobs.clear();
      RecomputeAsmSkipSyncIncompleteSlotsLocked();
    }
    ClearSuggestChunkStaging(fi ? fi->dbnum : -1);
    ClearPendingJsonRetries(ctx);
    StopAllBackgroundIndexing(ctx);
    {
      std::lock_guard<std::mutex> lk(GetCursorsMutex());
      GetCursors().clear();
    }
    {
      std::unique_lock<std::shared_mutex> lk(GetAliasesMutex());
      GetAliases().clear();
    }
    {
      std::unique_lock<std::shared_mutex> lk(GetSuggestDictsMutex());
      GetSuggestDicts().clear();
    }
    {
      std::unique_lock<std::shared_mutex> lk(GetTermDictsMutex());
      GetTermDicts().clear();
    }
    if (!gemini_search::ClusterManager::Instance().IsClusterMode()) {
      // Standalone mode: FLUSHDB drops all index definitions (matching RediSearch 2.x).
      std::unique_lock<std::shared_mutex> tbl_lk(GetIndicesMutex());
      GetIndices().clear();
    } else {
      // Cluster mode: FLUSHDB deletes all underlying Hash/JSON keys without deleting index
      // definitions. Clear all indexed documents so no stale phantom documents remain in memory.
      std::shared_lock<std::shared_mutex> tbl_lk(GetIndicesMutex());
      for (auto& [name, entry_ptr] : GetIndices()) {
        if (!entry_ptr) continue;
        std::unique_lock<std::shared_mutex> idx_lk(entry_ptr->Mutex());
        entry_ptr->pending_members.clear();
        entry_ptr->doc_store.Clear();
        entry_ptr->tag_indices.Clear();
        entry_ptr->numeric_indices.Clear();
        entry_ptr->vector_indices.Clear();
        entry_ptr->text_indices.Clear();
        entry_ptr->geo_indices.Clear();
        entry_ptr->geoshape_indices.Clear();
        entry_ptr->sort_indices.Clear();
      }
    }
  }
}

void OnSwapDbEvent(ValkeyModuleCtx* ctx, ValkeyModuleEvent /*eid*/,
                   uint64_t /*subevent*/, void* data) {
  auto* si = static_cast<ValkeyModuleSwapDbInfo*>(data);
  if (!si || (si->dbnum_first != 0 && si->dbnum_second != 0)) {
    return;
  }
  ClearPendingJsonRetries(ctx);
  StopAllBackgroundIndexing(ctx);
  {
    std::lock_guard<std::mutex> lk(GetCursorsMutex());
    GetCursors().clear();
  }

  std::vector<std::shared_ptr<IndexEntry>> to_rescan;
  {
    std::shared_lock<std::shared_mutex> tbl_lk(GetIndicesMutex());
    for (auto& [name, entry_ptr] : GetIndices()) {
      if (!entry_ptr) continue;
      {
        std::unique_lock<std::shared_mutex> idx_lk(entry_ptr->Mutex());
        entry_ptr->pending_members.clear();
        entry_ptr->doc_store.Clear();
        entry_ptr->tag_indices.Clear();
        entry_ptr->numeric_indices.Clear();
        entry_ptr->vector_indices.Clear();
        entry_ptr->text_indices.Clear();
        entry_ptr->geo_indices.Clear();
        entry_ptr->geoshape_indices.Clear();
        entry_ptr->sort_indices.Clear();
      }
      if (entry_ptr->spec.HasPrefixes()) {
        to_rescan.push_back(entry_ptr);
      }
    }
  }

  if (!to_rescan.empty() && ctx) {
    int prev_db = ValkeyModule_GetSelectedDb(ctx);
    if (prev_db != 0) {
      ValkeyModule_SelectDb(ctx, 0);
    }
    for (auto& entry_ptr : to_rescan) {
      if (!entry_ptr->spec.skip_initial_scan) StartOrRunInitialScan(ctx, *entry_ptr);
    }
    if (prev_db != 0) {
      ValkeyModule_SelectDb(ctx, prev_db);
    }
  }
}

// A dropped and recreated index with the same name must not inherit a timer.
static std::vector<std::weak_ptr<IndexEntry>> g_pending_json_cluster_recoveries;
static bool g_json_recovery_timer_armed = false;

static bool IsClusterStateOk(ValkeyModuleCtx* ctx) {
  if (!ctx) return true;
  ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "CLUSTER", "c", "INFO");
  if (!rep) return false;
  bool ok = false;
  if (ValkeyModule_CallReplyType(rep) == VALKEYMODULE_REPLY_STRING) {
    size_t len = 0;
    const char* data = ValkeyModule_CallReplyStringPtr(rep, &len);
    if (data && std::string_view(data, len).find("cluster_state:ok") != std::string_view::npos) {
      ok = true;
    }
  }
  ValkeyModule_FreeCallReply(rep);
  return ok;
}

static void ClusterJsonRecoveryTimerCallback(ValkeyModuleCtx* ctx, void* /*data*/) {
  g_json_recovery_timer_armed = false;
  if (g_pending_json_cluster_recoveries.empty()) return;
  if (!IsClusterStateOk(ctx)) {
    g_json_recovery_timer_armed = true;
    ValkeyModule_CreateTimer(ctx, 50, ClusterJsonRecoveryTimerCallback, nullptr);
    return;
  }
  std::vector<std::weak_ptr<IndexEntry>> pending;
  pending.swap(g_pending_json_cluster_recoveries);
  ValkeyModule_SelectDb(ctx, 0);
  for (const auto& owner : pending) {
    auto entry = owner.lock();
    if (!entry || GetIndexEntryShared(entry->spec.name) != entry) continue;
    if (entry->spec.skip_initial_scan) RefreshIndexMembers(ctx, *entry);
    else ScanExistingKeysPreservingHnsw(ctx, *entry);
    std::unique_lock lock(entry->Mutex());
    entry->json_recovery_pending = false;
  }
}

static void ScheduleClusterJsonRecovery(ValkeyModuleCtx* ctx, const std::string& idx_name) {
  auto entry = GetIndexEntryShared(idx_name);
  if (!entry || !ctx) return;
  {
    std::unique_lock lock(entry->Mutex());
    if (entry->json_recovery_pending) return;
    entry->json_recovery_pending = true;
  }
  g_pending_json_cluster_recoveries.push_back(entry);
  if (!g_json_recovery_timer_armed) {
    g_json_recovery_timer_armed = true;
    ValkeyModule_CreateTimer(ctx, 50, ClusterJsonRecoveryTimerCallback, nullptr);
  }
}

void OnLoadingEvent(ValkeyModuleCtx* ctx, ValkeyModuleEvent /*eid*/,
                    uint64_t subevent, void* /*data*/) {
  if (subevent == VALKEYMODULE_SUBEVENT_LOADING_RDB_START ||
      subevent == VALKEYMODULE_SUBEVENT_LOADING_REPL_START) {
    g_is_loading = true;
    if (ctx) StopAllBackgroundIndexing(ctx);
  } else if (subevent == VALKEYMODULE_SUBEVENT_LOADING_AOF_START) {
    // Allow keyspace notifications during incremental AOF replay so mutations
    // after base.rdb are applied to search indices; JSON writes are deferred
    // until LOADING_ENDED because JSON.GET is rejected while server.loading=1.
    g_is_aof_loading = true;
    g_aof_dirty_json_keys.clear();
    if (ctx) StopAllBackgroundIndexing(ctx);
  } else if (subevent == VALKEYMODULE_SUBEVENT_LOADING_ENDED) {
    g_is_loading = false;
    g_is_aof_loading = false;
    PendingJsonWrites dirty_json;
    dirty_json.swap(g_aof_dirty_json_keys);
    auto& mgr = gemini_search::ClusterManager::Instance();
    mgr.SetClusterEnabled(GetClusterEnabledConfig());
    if (mgr.IsClusterMode()) {
      // AOF writes after the RDB preamble may target a new index.
      for (auto& [owner, keys] : dirty_json) {
        if (auto entry = owner.lock()) {
          if (entry->spec.skip_initial_scan) entry->pending_members.insert(keys.begin(), keys.end());
          ScheduleClusterJsonRecovery(ctx, entry->spec.name);
        }
      }
      uint64_t persisted_epoch = GetPersistedSchemaEpoch();
      if (persisted_epoch > mgr.GetSchemaEpoch()) {
        mgr.SetSchemaEpoch(persisted_epoch);
      }
      std::vector<std::string> pending;
      pending.swap(GetPendingClusterRecoveries());
      if (!pending.empty() && ctx) {
        ValkeyModule_SelectDb(ctx, 0);
        bool cluster_ok = IsClusterStateOk(ctx);
        for (const auto& idx_name : pending) {
          auto entry_ptr = GetIndexEntryShared(idx_name);
          if (!entry_ptr || !entry_ptr->spec.HasPrefixes()) {
            continue;
          }
          // ON JSON uses RM_Call("JSON.GET"), which Redis Cluster rejects with CLUSTERDOWN
          // until clusterUpdateState() marks cluster_state:ok after startup.
          if (entry_ptr->spec.source_type == IndexSourceType::kJson && !cluster_ok) {
            ScheduleClusterJsonRecovery(ctx, idx_name);
          } else if (entry_ptr->spec.skip_initial_scan) {
            RefreshIndexMembers(ctx, *entry_ptr);
          } else {
            ScanExistingKeysPreservingHnsw(ctx, *entry_ptr);
          }
        }
      }
      if (ctx) {
        mgr.BroadcastHello(ctx, /*request_reply=*/false);
        bool has_pending_skip = false;
        {
          std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
          RebindPinnedEntriesForPendingJobsLocked();
          RecomputeAsmSkipSyncIncompleteSlotsLocked();
          has_pending_skip = !GetPersistedPendingSkipJobs().empty();
        }
        const bool is_replica =
            (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_REPLICA) != 0;
        if (has_pending_skip && !is_replica) {
          ArmSkipSyncRetryTimer(ctx, 100);
        }
      }
    } else if (ctx) {
      // Standalone mode: refresh document TTLs from keyspace after RDB/AOF/REPL load,
      // and prune prefix-backed docs whose underlying keys expired during loading.
      ValkeyModule_SelectDb(ctx, 0);
      std::vector<std::shared_ptr<IndexEntry>> snapshot;
      {
        std::shared_lock<std::shared_mutex> tbl_lk(GetIndicesMutex());
        for (const auto& [name, entry_ptr] : GetIndices()) {
          if (entry_ptr && entry_ptr->spec.HasPrefixes()) {
            snapshot.push_back(entry_ptr);
          }
        }
      }
      for (const auto& entry_ptr : snapshot) {
        bool has_flat_vector = false;
        for (const auto& fspec : entry_ptr->spec.fields) {
          if (fspec.type == FieldType::kVector && !fspec.noindex &&
              fspec.vector_params.algorithm == VectorAlgorithm::kFlat) {
            has_flat_vector = true;
            break;
          }
        }
        if (!entry_ptr->pending_members.empty()) {
          if (entry_ptr->spec.source_type == IndexSourceType::kJson) {
            // Retry once against the final keyspace, including incremental AOF writes.
            // IndexJsonKey will put unreadable members back into pending_members.
            dirty_json[entry_ptr].merge(entry_ptr->pending_members);
          } else {
            RefreshIndexMembers(ctx, *entry_ptr);
          }
        }
        if (entry_ptr->bg_indexing) {
          // An AUX snapshot may be partial, or incremental AOF may have
          // scheduled a new scan. Finish exactly once against the final DB.
          StopBackgroundIndexing(ctx, entry_ptr->spec.name);
          ScanExistingKeysPreservingHnsw(ctx, *entry_ptr);
          has_flat_vector = false;
        }
        auto pending = dirty_json.find(entry_ptr);
        if (pending != dirty_json.end()) {
          for (const auto& k : pending->second) IndexJsonKey(ctx, *entry_ptr, k);
        }
        std::vector<std::string> ids;
        {
          std::shared_lock<std::shared_mutex> idx_lk(entry_ptr->Mutex());
          ids = entry_ptr->doc_store.AllIds();
        }
        std::vector<std::pair<std::string, int64_t>> ttls;
        std::vector<std::string> missing;
        for (const auto& id : ids) {
          if (!entry_ptr->spec.MatchesPrefix(id)) continue;
          // FLAT vectors are omitted from inline documents. Only rehydrate
          // known members so SKIPINITIALSCAN stays effective after restart.
          if (has_flat_vector && (pending == dirty_json.end() || !pending->second.count(id))) {
            if (entry_ptr->spec.source_type == IndexSourceType::kJson) {
              IndexJsonKeyInternal(ctx, *entry_ptr, id, true);
            } else {
              IndexHashKeyInternal(ctx, *entry_ptr, id, true);
            }
            continue;
          }
          bool exists = false;
          int64_t abs_ms = GetKeyAbsExpireMs(ctx, id, &exists);
          if (!exists) {
            missing.push_back(id);
          } else if (abs_ms > 0) {
            ttls.emplace_back(id, abs_ms);
          }
        }
        if (!missing.empty() || !ttls.empty()) {
          std::unique_lock<std::shared_mutex> idx_lk(entry_ptr->Mutex());
          for (const auto& id : missing) {
            if (entry_ptr->doc_store.Contains(id)) {
              RemoveDocFromIndices(*entry_ptr, id);
              entry_ptr->doc_store.Remove(id);
            }
          }
          for (const auto& [id, abs_ms] : ttls) {
            entry_ptr->doc_store.SetExpireAtMs(id, abs_ms);
          }
        }
      }
    }
  } else if (subevent == VALKEYMODULE_SUBEVENT_LOADING_FAILED) {
    g_is_loading = false;
    g_is_aof_loading = false;
    g_aof_dirty_json_keys.clear();
    GetPendingClusterRecoveries().clear();
    for (auto& owner : g_pending_json_cluster_recoveries) {
      if (auto entry = owner.lock()) {
        std::unique_lock lock(entry->Mutex());
        entry->json_recovery_pending = false;
      }
    }
    g_pending_json_cluster_recoveries.clear();
  }
}

void OnReplicationRoleChanged(ValkeyModuleCtx* ctx, ValkeyModuleEvent /*eid*/,
                              uint64_t subevent, void* /*data*/) {
  if (subevent != VALKEYMODULE_EVENT_REPLROLECHANGED_NOW_PRIMARY) return;
  if (!ctx) return;
  // Replicas do not observe reads on the old primary. Give a promoted
  // primary a full idle period, including in standalone replication.
  {
    std::shared_lock<std::shared_mutex> lock(GetIndicesMutex());
    for (const auto& [name, entry] : GetIndices()) {
      if (entry && entry->spec.temporary_ttl > 0) TouchIndex(*entry);
    }
  }
  auto& mgr = gemini_search::ClusterManager::Instance();
  if (!mgr.IsClusterMode()) return;

  // On a Redis Cluster replica, ValkeyModule_Call("JSON.GET", ...) is rejected
  // with -MOVED (module client lacks CLIENT_READONLY), so ON JSON indices miss
  // replicated writes while the node is a replica. Also, NOW_MASTER fires inside
  // replicationUnsetMaster() BEFORE clusterFailoverReplaceYourMaster() finishes
  // assigning slots to myself, so always defer rebuild to the next timer tick
  // once cluster_state:ok and slot ownership are finalized.
  std::vector<std::string> json_idx_names;
  {
    std::shared_lock<std::shared_mutex> tbl_lk(GetIndicesMutex());
    for (const auto& [name, entry_ptr] : GetIndices()) {
      if (entry_ptr && entry_ptr->spec.HasPrefixes() &&
          entry_ptr->spec.source_type == IndexSourceType::kJson) {
        json_idx_names.push_back(entry_ptr->spec.name);
      }
    }
  }
  for (const auto& name : json_idx_names) {
    ScheduleClusterJsonRecovery(ctx, name);
  }
  {
    bool has_pending_skip = false;
    {
      std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
      RebindPinnedEntriesForPendingJobsLocked();
      RecomputeAsmSkipSyncIncompleteSlotsLocked();
      has_pending_skip = !GetPersistedPendingSkipJobs().empty();
    }
    if (has_pending_skip) {
      ArmSkipSyncRetryTimer(ctx, 100);
    }
  }
  mgr.BroadcastHello(ctx, /*request_reply=*/false);
}

static void ApplySyncedSkipMembers(
    ValkeyModuleCtx* ctx,
    const std::unordered_map<std::string, std::weak_ptr<IndexEntry>>& pinned_entries,
    const std::unordered_set<std::string>& deferred_set,
    const std::unordered_map<std::string, std::unordered_set<std::string>>& skip_members) {
  if (!ctx) return;
  constexpr size_t kSkipSyncBatchSize = 256;
  for (const auto& [idx_name, weak_entry] : pinned_entries) {
    auto entry = weak_entry.lock();
    if (!entry || GetIndexEntryShared(idx_name) != entry) continue;
    auto mit = skip_members.find(idx_name);
    if (mit == skip_members.end()) continue;
    std::vector<std::string> synced_ids;
    synced_ids.reserve(mit->second.size());
    for (const auto& doc_id : mit->second) {
      if (!deferred_set.count(doc_id) || !entry->spec.MatchesPrefix(doc_id)) continue;
      if (entry->spec.source_type == IndexSourceType::kJson) {
        IndexJsonKeyInternal(ctx, *entry, doc_id, /*preserve_existing_hnsw=*/false,
                             /*schedule_on_moved=*/true);
      } else {
        IndexHashKey(ctx, *entry, doc_id);
      }
      synced_ids.push_back(doc_id);
    }
    if (!synced_ids.empty()) {
      std::sort(synced_ids.begin(), synced_ids.end());
      for (size_t off = 0; off < synced_ids.size(); off += kSkipSyncBatchSize) {
        size_t end = std::min(synced_ids.size(), off + kSkipSyncBatchSize);
        std::vector<std::string> args;
        args.reserve(1 + (end - off));
        args.push_back(idx_name);
        for (size_t k = off; k < end; ++k) args.push_back(synced_ids[k]);
        ReplicateDdlCommand(ctx, "FT._SKIPSYNC", args);
      }
    }
  }
}

static bool LookupNodeById(const std::shared_ptr<const gemini_search::ClusterTopology>& topo,
                           const std::unordered_map<std::string, gemini_search::ShardNodeInfo>& fallback,
                           const std::string& node_id,
                           gemini_search::ShardNodeInfo& out) {
  auto& mgr = gemini_search::ClusterManager::Instance();
  if (node_id == mgr.MyNodeId()) {
    out = gemini_search::ShardNodeInfo{};
    out.node_id = node_id;
    out.is_myself = true;
    return true;
  }
  if (topo) {
    for (const auto& n : topo->nodes) {
      if (n.node_id == node_id) {
        out = n;
        return true;
      }
    }
  }
  auto it = fallback.find(node_id);
  if (it != fallback.end()) {
    out = it->second;
    return true;
  }
  return false;
}

static bool ResolveSkipMembersChain(
    const std::string& start_job_name,
    const std::string& start_source_node_id,
    const std::vector<std::pair<uint16_t, uint16_t>>& slot_ranges,
    const std::unordered_map<std::string, gemini_search::ShardNodeInfo>& fallback_peers,
    int64_t timeout_ms,
    std::unordered_map<std::string, std::unordered_set<std::string>>& accum_members,
    std::vector<std::pair<std::string, std::string>>& jobs_to_ack,
    std::string& out_unresolved_job,
    std::string& out_unresolved_source) {
  auto& mgr = gemini_search::ClusterManager::Instance();
  auto topo = mgr.GetTopology();

  std::string cur_job = start_job_name;
  std::string cur_src = start_source_node_id;
  std::unordered_set<std::string> visited_jobs;
  constexpr int kMaxHops = 16;

  for (int hop = 0; hop < kMaxHops; ++hop) {
    out_unresolved_job = cur_job;
    out_unresolved_source = cur_src;
    if (cur_job.empty() || cur_src.empty() || visited_jobs.count(cur_job)) {
      return false;
    }
    visited_jobs.insert(cur_job);

    gemini_search::ShardNodeInfo peer;
    if (!LookupNodeById(topo, fallback_peers, cur_src, peer)) {
      return false;
    }
    auto fres = gemini_search::FetchSlotSkipMembersFromPeerSync(peer, cur_job, slot_ranges, timeout_ms);
    if (!fres.ok) {
      return false;
    }
    for (auto& [iname, docs] : fres.members) {
      auto& dst = accum_members[iname];
      for (auto& d : docs) dst.insert(std::move(d));
    }
    jobs_to_ack.emplace_back(cur_job, cur_src);
    if (!fres.incomplete) {
      return true;
    }
    cur_job = std::move(fres.upstream_job_name);
    cur_src = std::move(fres.upstream_source_node_id);
  }
  return false;
}

static void SendSkipSyncAcks(ValkeyModuleCtx* ctx,
                             const std::vector<std::pair<std::string, std::string>>& jobs_to_ack) {
  auto& mgr = gemini_search::ClusterManager::Instance();
  for (const auto& [jname, nid] : jobs_to_ack) {
    if (nid == mgr.MyNodeId()) {
      HandleLocalSlotSkipMembersAck(ctx, jname);
    } else {
      gemini_search::SendSlotSkipMembersAckAsync(nid, jname);
    }
  }
}

static void SkipSyncRetryTimerCallback(ValkeyModuleCtx* ctx, void* /*data*/) {
  g_skip_sync_retry_timer_armed = false;
  if (!ctx) return;

  {
    std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
    if (GetPersistedPendingSkipJobs().empty()) return;
  }

  auto& mgr = gemini_search::ClusterManager::Instance();
  const bool is_replica =
      (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_REPLICA) != 0;
  if (is_replica) return;

  if (!IsClusterStateOk(ctx)) {
    ArmSkipSyncRetryTimer(ctx, 100);
    return;
  }

  mgr.RefreshTopology(ctx);

  int orig_db = ValkeyModule_GetSelectedDb(ctx);
  if (orig_db != 0 && ValkeyModule_SelectDb(ctx, 0) != VALKEYMODULE_OK) {
    ArmSkipSyncRetryTimer(ctx, 100);
    return;
  }

  std::vector<PersistedPendingSkipJob> work;
  {
    std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
    RebindPinnedEntriesForPendingJobsLocked();
    for (auto& [jname, job] : GetPersistedPendingSkipJobs()) {
      job.attempts++;
      work.push_back(job);
    }
  }

  std::unordered_map<std::string, gemini_search::ShardNodeInfo> empty_fallback;
  for (auto& job : work) {
    std::unordered_map<std::string, std::unordered_set<std::string>> merged =
        job.pre_collected_members;
    std::vector<std::pair<std::string, std::string>> jobs_to_ack;
    std::string unres_job, unres_src;
    if (ResolveSkipMembersChain(job.job_name, job.source_node_id, job.slot_ranges, empty_fallback,
                                1000, merged, jobs_to_ack, unres_job, unres_src)) {
      ApplySyncedSkipMembers(ctx, job.pinned_entries, job.deferred_keys, merged);
      bool still_present = false;
      {
        std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
        still_present = (GetPersistedPendingSkipJobs().erase(job.job_name) > 0);
        RecomputeAsmSkipSyncIncompleteSlotsLocked();
      }
      if (still_present) {
        EmitSkipPendingClear(ctx, job.job_name);
      }
      SendSkipSyncAcks(ctx, jobs_to_ack);
    } else if (!unres_job.empty() && !unres_src.empty() &&
               (unres_job != job.job_name || unres_src != job.source_node_id)) {
      // Advanced past an intermediate hop before hitting an unresolved upstream: persist progress!
      PersistedPendingSkipJob updated = job;
      updated.job_name = unres_job;
      updated.source_node_id = unres_src;
      updated.pre_collected_members = std::move(merged);
      {
        std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
        GetPersistedPendingSkipJobs().erase(job.job_name);
        GetPersistedPendingSkipJobs()[updated.job_name] = updated;
        RecomputeAsmSkipSyncIncompleteSlotsLocked();
      }
      EmitSkipPendingClear(ctx, job.job_name);
      EmitSkipPendingPersist(ctx, updated);
      SendSkipSyncAcks(ctx, jobs_to_ack);
    }
  }

  if (orig_db != 0) ValkeyModule_SelectDb(ctx, orig_db);

  bool more_pending = false;
  {
    std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
    more_pending = !GetPersistedPendingSkipJobs().empty();
  }
  if (more_pending) {
    ArmSkipSyncRetryTimer(ctx, 100);
  }
}

void OnAtomicSlotMigrationEvent(ValkeyModuleCtx* ctx, ValkeyModuleEvent /*eid*/,
                                uint64_t subevent, void* data) {
  const auto* info = static_cast<const ValkeyModuleAtomicSlotMigrationInfo*>(data);
  const bool has_ranges = (info && info->version == 1 && info->slot_ranges && info->num_slot_ranges > 0);
  const std::string job_name = ExtractAsmJobName(info);

  std::vector<std::pair<uint16_t, uint16_t>> event_ranges;
  if (has_ranges) {
    event_ranges.reserve(info->num_slot_ranges);
    for (uint32_t i = 0; i < info->num_slot_ranges; ++i) {
      int lo = std::max(0, info->slot_ranges[i].start);
      int hi = std::min(16383, info->slot_ranges[i].end);
      if (lo <= hi) {
        event_ranges.emplace_back(static_cast<uint16_t>(lo), static_cast<uint16_t>(hi));
      }
    }
  }

  auto in_ranges = [&](std::string_view key) {
    if (!has_ranges) return true;
    int slot = ValkeyModule_ClusterKeySlotC(key.data(), key.size());
    for (uint32_t i = 0; i < info->num_slot_ranges; ++i) {
      if (slot >= info->slot_ranges[i].start && slot <= info->slot_ranges[i].end) return true;
    }
    return false;
  };

  auto& mgr = gemini_search::ClusterManager::Instance();
  const int ctx_flags = ctx ? ValkeyModule_GetContextFlags(ctx) : 0;
  const bool is_loading_or_replica =
      g_is_loading || g_is_aof_loading ||
      (ctx_flags & (VALKEYMODULE_CTX_FLAGS_LOADING | VALKEYMODULE_CTX_FLAGS_REPLICA)) != 0;

  if (subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_EXPORT_STARTED) {
    if (!job_name.empty()) {
      std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
      g_asm_active_exports[job_name] = ActiveExportJob{event_ranges};
      GetPersistedExportSkipSnapshots().erase(job_name);
    }
    return;
  }

  if (subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_EXPORT_ABORTED) {
    if (!job_name.empty()) {
      std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
      g_asm_active_exports.erase(job_name);
    }
    return;
  }

  if (subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_STARTED) {
    if (has_ranges) {
      if (ctx) mgr.RefreshTopology(ctx);
      auto topo = mgr.GetTopology();
      for (uint32_t i = 0; i < info->num_slot_ranges; ++i) {
        int lo = std::max(0, info->slot_ranges[i].start);
        int hi = std::min(static_cast<int>(g_asm_importing_slots.size()) - 1, info->slot_ranges[i].end);
        for (int s = lo; s <= hi; ++s) {
          g_asm_importing_slots[static_cast<size_t>(s)].fetch_add(1, std::memory_order_acq_rel);
          if (topo) {
            const auto* owner = topo->FindMasterForSlot(static_cast<uint16_t>(s));
            if (owner && !owner->is_myself) {
              g_asm_import_sources[s] = *owner;
            }
          }
        }
      }
      mgr.SetLocalSlotsOwned(info->slot_ranges, info->num_slot_ranges, /*owned=*/false);
    }
    return;
  }

  if (subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_ABORTED ||
      subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_EXPORT_COMPLETED) {
    if (subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_EXPORT_COMPLETED) {
      // Snapshot SKIPINITIALSCAN membership keyed by job_name BEFORE Valkey runs
      // delKeysInSlot() immediately after clusterUpdateSlotExportsOnOwnershipChange(),
      // mark exported slots unowned, and carry forward any unresolved PendingSkipSyncJob
      // as an upstream chain so re-exporting while pending never publishes an empty set!
      if (has_ranges) {
        mgr.SetLocalSlotsOwned(info->slot_ranges, info->num_slot_ranges, /*owned=*/false);

        std::vector<std::shared_ptr<IndexEntry>> skip_entries;
        {
          std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
          for (const auto& [name, entry] : GetIndices()) {
            if (entry && entry->spec.skip_initial_scan) skip_entries.push_back(entry);
          }
        }
        std::unordered_set<int> exported_slots;
        for (const auto& [lo, hi] : event_ranges) {
          for (uint16_t s = lo; s <= hi; ++s) exported_slots.insert(static_cast<int>(s));
        }

        PersistedExportSkipSnapshot snap;
        snap.created_ms = NowMs();
        snap.slot_ranges = event_ranges;
        for (const auto& entry : skip_entries) {
          std::shared_lock<std::shared_mutex> idx_lk(entry->Mutex());
          auto all_ids = entry->doc_store.AllIds();
          for (const auto& id : all_ids) {
            int s = static_cast<int>(gemini_search::ComputeClusterHashSlot(id));
            if (exported_slots.count(s)) {
              snap.entries.emplace_back(entry->spec.name, id);
            }
          }
        }

        std::vector<std::string> cleared_pending_jobs;
        bool already_acked = false;
        {
          std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
          // Hand over any overlapping unresolved pending job to this export snapshot.
          auto& pjobs = GetPersistedPendingSkipJobs();
          for (auto it = pjobs.begin(); it != pjobs.end();) {
            if (SlotRangesOverlap(it->second.slot_ranges, event_ranges)) {
              if (!snap.incomplete) {
                snap.incomplete = true;
                snap.upstream_job_name = it->second.job_name;
                snap.upstream_source_node_id = it->second.source_node_id;
              }
              for (const auto& [iname, docs] : it->second.pre_collected_members) {
                for (const auto& d : docs) snap.entries.emplace_back(iname, d);
              }
              cleared_pending_jobs.push_back(it->first);
              it = pjobs.erase(it);
            } else {
              ++it;
            }
          }
          if (!cleared_pending_jobs.empty()) {
            RecomputeAsmSkipSyncIncompleteSlotsLocked();
          }

          std::sort(snap.entries.begin(), snap.entries.end());
          snap.entries.erase(std::unique(snap.entries.begin(), snap.entries.end()),
                             snap.entries.end());

          if (!job_name.empty()) {
            g_asm_active_exports.erase(job_name);
            already_acked = (g_asm_acked_export_jobs.erase(job_name) > 0);
            if (!already_acked && (!skip_entries.empty() || snap.incomplete)) {
              GetPersistedExportSkipSnapshots()[job_name] = snap;
            }
          }
        }

        if (!is_loading_or_replica && ctx) {
          for (const auto& pj : cleared_pending_jobs) {
            EmitSkipPendingClear(ctx, pj);
          }
          if (!job_name.empty() && !already_acked && (!skip_entries.empty() || snap.incomplete)) {
            EmitSkipSnapPersist(ctx, job_name, snap);
          }
        }
      }
    }

    if (subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_ABORTED) {
      ClearSuggestChunkStagingForSlotRanges(has_ranges ? info->slot_ranges : nullptr,
                                            has_ranges ? info->num_slot_ranges : 0);
      if (has_ranges) {
        for (uint32_t i = 0; i < info->num_slot_ranges; ++i) {
          int lo = std::max(0, info->slot_ranges[i].start);
          int hi = std::min(static_cast<int>(g_asm_importing_slots.size()) - 1, info->slot_ranges[i].end);
          for (int s = lo; s <= hi; ++s) {
            auto& ref = g_asm_importing_slots[static_cast<size_t>(s)];
            uint16_t cur = ref.load(std::memory_order_acquire);
            if (cur > 0) ref.store(static_cast<uint16_t>(cur - 1), std::memory_order_release);
            if (cur <= 1) {
              g_asm_deferred_keys.erase(s);
              g_asm_import_sources.erase(s);
            }
          }
        }
      } else {
        for (auto& ref : g_asm_importing_slots) ref.store(0, std::memory_order_release);
        g_asm_deferred_keys.clear();
        g_asm_import_sources.clear();
      }
    }

    for (auto it = g_pending_json_key_retries.begin(); it != g_pending_json_key_retries.end();) {
      if (in_ranges(it->first)) {
        it = g_pending_json_key_retries.erase(it);
      } else {
        ++it;
      }
    }
    std::erase_if(g_pending_json_key_retry_order, [&](const std::string& k) { return in_ranges(k); });

    std::vector<std::shared_ptr<IndexEntry>> snapshot;
    {
      std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
      for (const auto& [name, entry] : GetIndices()) {
        if (entry) snapshot.push_back(entry);
      }
    }
    for (const auto& entry : snapshot) {
      std::unique_lock<std::shared_mutex> idx_lk(entry->Mutex());
      for (auto it = entry->pending_members.begin(); it != entry->pending_members.end();) {
        if (in_ranges(*it)) it = entry->pending_members.erase(it);
        else ++it;
      }
    }
    return;
  }

  if (subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_COMPLETED) {
    ClearSuggestChunkStagingForSlotRanges(has_ranges ? info->slot_ranges : nullptr,
                                          has_ranges ? info->num_slot_ranges : 0);
    std::vector<std::string> deferred_to_index;
    std::unordered_map<std::string, gemini_search::ShardNodeInfo> source_by_id;
    std::vector<std::pair<uint16_t, uint16_t>> completed_ranges;

    auto drain_slot = [&](int s) {
      auto it = g_asm_deferred_keys.find(s);
      if (it != g_asm_deferred_keys.end()) {
        for (auto& k : it->second) deferred_to_index.push_back(k);
        g_asm_deferred_keys.erase(it);
      }
      auto sit = g_asm_import_sources.find(s);
      if (sit != g_asm_import_sources.end()) {
        source_by_id.emplace(sit->second.node_id, sit->second);
        g_asm_import_sources.erase(sit);
      }
    };

    if (has_ranges) {
      for (uint32_t i = 0; i < info->num_slot_ranges; ++i) {
        int lo = std::max(0, info->slot_ranges[i].start);
        int hi = std::min(static_cast<int>(g_asm_importing_slots.size()) - 1, info->slot_ranges[i].end);
        if (lo <= hi) {
          completed_ranges.emplace_back(static_cast<uint16_t>(lo), static_cast<uint16_t>(hi));
        }
        for (int s = lo; s <= hi; ++s) {
          auto& ref = g_asm_importing_slots[static_cast<size_t>(s)];
          uint16_t cur = ref.load(std::memory_order_acquire);
          if (cur > 0) ref.store(static_cast<uint16_t>(cur - 1), std::memory_order_release);
          if (cur <= 1) drain_slot(s);
        }
      }
    } else {
      for (auto& ref : g_asm_importing_slots) ref.store(0, std::memory_order_release);
      for (auto& [s, keys] : g_asm_deferred_keys) {
        for (const auto& k : keys) deferred_to_index.push_back(k);
      }
      g_asm_deferred_keys.clear();
      for (auto& [s, src] : g_asm_import_sources) {
        source_by_id.emplace(src.node_id, src);
      }
      g_asm_import_sources.clear();
    }

    if (ctx && !deferred_to_index.empty()) {
      int orig_db = ValkeyModule_GetSelectedDb(ctx);
      if (orig_db == 0 || ValkeyModule_SelectDb(ctx, 0) == VALKEYMODULE_OK) {
        std::vector<std::shared_ptr<IndexEntry>> normal_indices;
        std::vector<std::shared_ptr<IndexEntry>> skip_indices;
        {
          std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
          for (const auto& [name, entry] : GetIndices()) {
            if (!entry || !entry->spec.HasPrefixes()) continue;
            if (entry->spec.skip_initial_scan) skip_indices.push_back(entry);
            else normal_indices.push_back(entry);
          }
        }
        for (const auto& key_str : deferred_to_index) {
          for (const auto& entry : normal_indices) {
            if (!entry->spec.MatchesPrefix(key_str)) continue;
            if (entry->spec.source_type == IndexSourceType::kJson) {
              IndexJsonKeyInternal(ctx, *entry, key_str, /*preserve_existing_hnsw=*/false,
                                   /*schedule_on_moved=*/true);
            } else {
              IndexHashKey(ctx, *entry, key_str);
            }
          }
        }

        // For SKIPINITIALSCAN indexes, resolve exact membership chain by job_name.
        // If any hop fails, durably persist & replicate PendingSkipSyncJob via FT._SKIPPENDING
        // so restarts, replica failovers, re-exports, and FT.DROPINDEX DD all respect pending state.
        if (!is_loading_or_replica && !skip_indices.empty() && !completed_ranges.empty() &&
            !job_name.empty()) {
          std::unordered_map<std::string, std::weak_ptr<IndexEntry>> pinned_entries;
          std::vector<std::string> idx_names;
          idx_names.reserve(skip_indices.size());
          for (const auto& entry : skip_indices) {
            pinned_entries.emplace(entry->spec.name, entry);
            idx_names.push_back(entry->spec.name);
          }
          std::sort(idx_names.begin(), idx_names.end());
          std::unordered_set<std::string> deferred_set(deferred_to_index.begin(),
                                                       deferred_to_index.end());

          std::string source_node_id;
          if (!source_by_id.empty()) {
            source_node_id = source_by_id.begin()->first;
          }

          std::unordered_map<std::string, std::unordered_set<std::string>> skip_members;
          std::vector<std::pair<std::string, std::string>> jobs_to_ack;
          std::string unres_job = job_name;
          std::string unres_src = source_node_id;
          if (!source_node_id.empty() &&
              ResolveSkipMembersChain(job_name, source_node_id, completed_ranges, source_by_id,
                                      2000, skip_members, jobs_to_ack, unres_job, unres_src)) {
            ApplySyncedSkipMembers(ctx, pinned_entries, deferred_set, skip_members);
            SendSkipSyncAcks(ctx, jobs_to_ack);
          } else {
            PersistedPendingSkipJob pjob;
            pjob.job_name = unres_job.empty() ? job_name : unres_job;
            pjob.source_node_id = unres_src.empty() ? source_node_id : unres_src;
            pjob.slot_ranges = completed_ranges;
            pjob.index_names = std::move(idx_names);
            pjob.deferred_keys = std::move(deferred_set);
            pjob.pre_collected_members = std::move(skip_members);
            pjob.pinned_entries = std::move(pinned_entries);

            std::vector<std::string> replaced_jobs;
            {
              std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
              auto& pjobs = GetPersistedPendingSkipJobs();
              for (auto it = pjobs.begin(); it != pjobs.end();) {
                if (SlotRangesOverlap(it->second.slot_ranges, completed_ranges)) {
                  replaced_jobs.push_back(it->first);
                  it = pjobs.erase(it);
                } else {
                  ++it;
                }
              }
              pjobs[pjob.job_name] = pjob;
              RecomputeAsmSkipSyncIncompleteSlotsLocked();
            }
            for (const auto& rj : replaced_jobs) EmitSkipPendingClear(ctx, rj);
            EmitSkipPendingPersist(ctx, pjob);
            SendSkipSyncAcks(ctx, jobs_to_ack);
            ArmSkipSyncRetryTimer(ctx, 100);
          }
        }

        if (orig_db != 0) ValkeyModule_SelectDb(ctx, orig_db);
      }
    }

    // Only publish local slot ownership AFTER deferred indexing completes so concurrent
    // scatter-gather queries never observe a partially-indexed imported slot.
    if (has_ranges) {
      mgr.SetLocalSlotsOwned(info->slot_ranges, info->num_slot_ranges, /*owned=*/true);
    }

    bool wake_retries = false;
    for (auto& [k, retry] : g_pending_json_key_retries) {
      if (in_ranges(k)) {
        retry.attempts = 0;
        retry.next_retry_ms = 0;
        wake_retries = true;
      }
    }
    if (ctx && wake_retries) {
      ArmJsonKeyRetryTimer(ctx, 20);
    }
  }
}

// Internal command emitted after IMPORT_COMPLETED to persist SKIPINITIALSCAN membership
// into pure-command AOF and replicate it to replicas.
// FT._SKIPSYNC <index> <doc_id> [doc_id ...]
int FtSkipSyncCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  size_t ilen = 0;
  const char* idata = ValkeyModule_StringPtrLen(argv[1], &ilen);
  std::string idx_name(idata, ilen);
  auto entry = GetIndexEntryShared(idx_name);
  if (!entry || !entry->spec.HasPrefixes()) {
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  int orig_db = ValkeyModule_GetSelectedDb(ctx);
  if (orig_db == 0 || ValkeyModule_SelectDb(ctx, 0) == VALKEYMODULE_OK) {
    const int ctx_flags = ValkeyModule_GetContextFlags(ctx);
    const bool loading = g_is_loading || g_is_aof_loading ||
                         (ctx_flags & VALKEYMODULE_CTX_FLAGS_LOADING) != 0;
    for (int i = 2; i < argc; ++i) {
      size_t klen = 0;
      const char* kdata = ValkeyModule_StringPtrLen(argv[i], &klen);
      std::string doc_id(kdata, klen);
      if (!entry->spec.MatchesPrefix(doc_id)) continue;
      if (entry->spec.source_type == IndexSourceType::kJson) {
        if (loading) {
          {
            std::unique_lock<std::shared_mutex> idx_lk(entry->Mutex());
            entry->pending_members.insert(doc_id);
          }
          g_aof_dirty_json_keys[entry].insert(std::move(doc_id));
        } else {
          IndexJsonKeyInternal(ctx, *entry, doc_id, /*preserve_existing_hnsw=*/false,
                               /*schedule_on_moved=*/true);
        }
      } else {
        IndexHashKey(ctx, *entry, doc_id);
      }
    }
    if (orig_db != 0) ValkeyModule_SelectDb(ctx, orig_db);
  }

  if (!(ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_LOADING)) {
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// Internal command persisting/replicating unresolved SKIPINITIALSCAN pending jobs.
// FT._SKIPPENDING BEGIN <job> <src_node> <n_ranges> <lo> <hi>... <n_indices> <idx>...
// FT._SKIPPENDING KEYS <job> <key1> [key2 ...]
// FT._SKIPPENDING PRE <job> <idx> <doc1> [doc2 ...]
// FT._SKIPPENDING CLEAR <job>
int FtSkipPendingCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);
  std::string_view sub = ArgView(argv[1]);
  std::string job_name(ArgView(argv[2]));

  {
    std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
    auto& pjobs = GetPersistedPendingSkipJobs();
    if (MatchArg(sub, "CLEAR")) {
      pjobs.erase(job_name);
      RecomputeAsmSkipSyncIncompleteSlotsLocked();
    } else if (MatchArg(sub, "BEGIN")) {
      if (argc < 6) return ValkeyModule_WrongArity(ctx);
      PersistedPendingSkipJob job;
      job.job_name = job_name;
      job.source_node_id = ArgStr(argv[3]);
      long long nr = 0;
      if (ValkeyModule_StringToLongLong(argv[4], &nr) != VALKEYMODULE_OK || nr < 0 || nr > 16384) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid FT._SKIPPENDING range count");
      }
      int pos = 5;
      if (pos + nr * 2 + 1 > argc) return ValkeyModule_WrongArity(ctx);
      job.slot_ranges.reserve(static_cast<size_t>(nr));
      for (long long i = 0; i < nr; ++i) {
        long long lo = 0, hi = 0;
        if (ValkeyModule_StringToLongLong(argv[pos++], &lo) != VALKEYMODULE_OK ||
            ValkeyModule_StringToLongLong(argv[pos++], &hi) != VALKEYMODULE_OK ||
            lo < 0 || hi > 16383 || lo > hi) {
          return ValkeyModule_ReplyWithError(ctx, "ERR invalid FT._SKIPPENDING slot range");
        }
        job.slot_ranges.emplace_back(static_cast<uint16_t>(lo), static_cast<uint16_t>(hi));
      }
      long long ni = 0;
      if (ValkeyModule_StringToLongLong(argv[pos++], &ni) != VALKEYMODULE_OK || ni < 0 ||
          pos + ni > argc) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid FT._SKIPPENDING index count");
      }
      job.index_names.reserve(static_cast<size_t>(ni));
      for (long long i = 0; i < ni; ++i) {
        std::string iname = ArgStr(argv[pos++]);
        auto entry = GetIndexEntryShared(iname);
        if (entry && entry->spec.skip_initial_scan) {
          job.pinned_entries.emplace(iname, entry);
        }
        job.index_names.push_back(std::move(iname));
      }
      pjobs[job_name] = std::move(job);
      RecomputeAsmSkipSyncIncompleteSlotsLocked();
    } else if (MatchArg(sub, "KEYS")) {
      auto it = pjobs.find(job_name);
      if (it != pjobs.end()) {
        for (int i = 3; i < argc; ++i) {
          it->second.deferred_keys.insert(ArgStr(argv[i]));
        }
      }
    } else if (MatchArg(sub, "PRE")) {
      if (argc < 5) return ValkeyModule_WrongArity(ctx);
      auto it = pjobs.find(job_name);
      if (it != pjobs.end()) {
        std::string iname = ArgStr(argv[3]);
        auto& dst = it->second.pre_collected_members[iname];
        for (int i = 4; i < argc; ++i) dst.insert(ArgStr(argv[i]));
      }
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR unknown FT._SKIPPENDING subcommand");
    }
  }

  if (!(ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_LOADING)) {
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// Internal command persisting/replicating source-side SKIPINITIALSCAN export snapshots.
// FT._SKIPSNAP BEGIN <job> <incomplete:0|1> <upstream_job> <upstream_src> <n_ranges> <lo> <hi>...
// FT._SKIPSNAP ADD <job> <idx> <doc1> [doc2 ...]
// FT._SKIPSNAP CLEAR <job>
int FtSkipSnapCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);
  std::string_view sub = ArgView(argv[1]);
  std::string job_name(ArgView(argv[2]));

  {
    std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
    auto& snaps = GetPersistedExportSkipSnapshots();
    if (MatchArg(sub, "CLEAR")) {
      snaps.erase(job_name);
    } else if (MatchArg(sub, "BEGIN")) {
      if (argc < 7) return ValkeyModule_WrongArity(ctx);
      PersistedExportSkipSnapshot snap;
      snap.created_ms = NowMs();
      snap.incomplete = (ArgView(argv[3]) == "1");
      snap.upstream_job_name = ArgStr(argv[4]);
      snap.upstream_source_node_id = ArgStr(argv[5]);
      long long nr = 0;
      if (ValkeyModule_StringToLongLong(argv[6], &nr) != VALKEYMODULE_OK || nr < 0 || nr > 16384) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid FT._SKIPSNAP range count");
      }
      int pos = 7;
      if (pos + nr * 2 > argc) return ValkeyModule_WrongArity(ctx);
      snap.slot_ranges.reserve(static_cast<size_t>(nr));
      for (long long i = 0; i < nr; ++i) {
        long long lo = 0, hi = 0;
        if (ValkeyModule_StringToLongLong(argv[pos++], &lo) != VALKEYMODULE_OK ||
            ValkeyModule_StringToLongLong(argv[pos++], &hi) != VALKEYMODULE_OK ||
            lo < 0 || hi > 16383 || lo > hi) {
          return ValkeyModule_ReplyWithError(ctx, "ERR invalid FT._SKIPSNAP slot range");
        }
        snap.slot_ranges.emplace_back(static_cast<uint16_t>(lo), static_cast<uint16_t>(hi));
      }
      snaps[job_name] = std::move(snap);
    } else if (MatchArg(sub, "ADD")) {
      if (argc < 5) return ValkeyModule_WrongArity(ctx);
      auto it = snaps.find(job_name);
      if (it != snaps.end()) {
        std::string iname = ArgStr(argv[3]);
        for (int i = 4; i < argc; ++i) {
          it->second.entries.emplace_back(iname, ArgStr(argv[i]));
        }
        std::sort(it->second.entries.begin(), it->second.entries.end());
        it->second.entries.erase(std::unique(it->second.entries.begin(), it->second.entries.end()),
                                 it->second.entries.end());
      }
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR unknown FT._SKIPSNAP subcommand");
    }
  }

  if (!(ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_LOADING)) {
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}
