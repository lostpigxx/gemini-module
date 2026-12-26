#include "cluster_coordinator.h"
#include "cluster_topology.h"
#include "search_internal.h"
#include "search_rdb.h"

#include <pthread.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

// BGSAVE fork safety: lock all global & per-index shared_mutexes exclusively across fork()
// so no SearchExecutor or ClusterRpc reader thread can leave an internal shared_mutex lock
// permanently wedged in the forked child process when AuxSaveSearch runs.
//
// Canonical global lock order (MUST be respected everywhere to prevent AB-BA deadlocks):
//   1. GetIndicesMutex()
//   2. IndexEntry::Mutex() (sorted by index name when locking multiple)
//   3. GetAliasesMutex()
//   4. GetTermDictsMutex()
//   5. GetConfigMutex()
//   6. GetCursorsMutex()
// Worker threads (SearchExecutor / ClusterRpc) hold IndexEntry::Mutex() while reading
// GetTermDictsMutex() and GetConfigMutex(), so SearchAtForkPrepare MUST acquire
// IndexEntry::Mutex() BEFORE GetAliasesMutex() / GetTermDictsMutex() / GetConfigMutex().
std::vector<std::shared_ptr<IndexEntry>> g_fork_locked_entries;

void SearchAtForkPrepare() {
  GetIndicesMutex().lock();
  g_fork_locked_entries.clear();
  std::vector<std::string> names;
  names.reserve(GetIndices().size());
  for (const auto& [name, entry_ptr] : GetIndices()) {
    if (entry_ptr) names.push_back(name);
  }
  std::sort(names.begin(), names.end());
  g_fork_locked_entries.reserve(names.size());
  for (const auto& name : names) {
    auto& entry_ptr = GetIndices().at(name);
    if (entry_ptr) {
      entry_ptr->Mutex().lock();
      g_fork_locked_entries.push_back(entry_ptr);
    }
  }
  GetAliasesMutex().lock();
  GetTermDictsMutex().lock();
  GetConfigMutex().lock();
  GetAsmSkipSyncMutex().lock();
}

void SearchAtForkParent() {
  GetAsmSkipSyncMutex().unlock();
  GetConfigMutex().unlock();
  GetTermDictsMutex().unlock();
  GetAliasesMutex().unlock();
  for (auto it = g_fork_locked_entries.rbegin(); it != g_fork_locked_entries.rend(); ++it) {
    (*it)->Mutex().unlock();
  }
  g_fork_locked_entries.clear();
  GetIndicesMutex().unlock();
}

void SearchAtForkChild() {
  // Do NOT unlock std::shared_mutex (pthread_rwlock_t) or free heap memory in the forked child:
  // unlocking a parent-owned rwlock in a child is UB and deadlocks on Linux glibc.
  // The forked child is strictly single-threaded and holds a consistent point-in-time snapshot
  // guaranteed by SearchAtForkPrepare(); RDB/AOF save paths bypass shared_mutex locks when
  // IsInForkedChild() is true.
  MarkForkedChild();
}

// Search metadata (indices, aliases, suggest dicts, term dicts, synonyms, config) is persisted
// via RDB aux_save2. In Redis 7, BGREWRITEAOF only invokes
// aux_save2 when aof-use-rdb-preamble is enabled; with aof-use-rdb-preamble=no, BGREWRITEAOF
// would silently drop all search metadata. Enforce aof-use-rdb-preamble=yes at load time and
// whenever CONFIG SET attempts to disable it.
void EnsureAofRdbPreamble(ValkeyModuleCtx* ctx, const char* trigger) {
  static bool in_fixup = false;
  if (in_fixup || !ctx) return;
  in_fixup = true;

  bool is_disabled = false;
  ValkeyModuleCallReply* get_rep =
      ValkeyModule_Call(ctx, "CONFIG", "cc", "GET", "aof-use-rdb-preamble");
  if (get_rep) {
    if (ValkeyModule_CallReplyType(get_rep) == VALKEYMODULE_REPLY_ARRAY &&
        ValkeyModule_CallReplyLength(get_rep) >= 2) {
      ValkeyModuleCallReply* val_rep = ValkeyModule_CallReplyArrayElement(get_rep, 1);
      if (val_rep && ValkeyModule_CallReplyType(val_rep) == VALKEYMODULE_REPLY_STRING) {
        size_t vlen = 0;
        const char* vptr = ValkeyModule_CallReplyStringPtr(val_rep, &vlen);
        if (vptr && vlen == 2 &&
            (vptr[0] == 'n' || vptr[0] == 'N') &&
            (vptr[1] == 'o' || vptr[1] == 'O')) {
          is_disabled = true;
        }
      }
    }
    ValkeyModule_FreeCallReply(get_rep);
  }

  if (is_disabled) {
    ValkeyModule_Log(
        ctx, "warning",
        "GeminiSearch (%s): 'aof-use-rdb-preamble' is 'no'; automatically enforcing "
        "'aof-use-rdb-preamble yes' so BGREWRITEAOF preserves search indices and metadata via aux_save2",
        trigger);
    ValkeyModuleCallReply* set_rep =
        ValkeyModule_Call(ctx, "CONFIG", "ccc", "SET", "aof-use-rdb-preamble", "yes");
    if (set_rep) {
      if (ValkeyModule_CallReplyType(set_rep) == VALKEYMODULE_REPLY_ERROR) {
        size_t elen = 0;
        const char* eptr = ValkeyModule_CallReplyStringPtr(set_rep, &elen);
        ValkeyModule_Log(ctx, "warning",
                        "GeminiSearch (%s): failed to enforce aof-use-rdb-preamble=yes: %.*s",
                        trigger, static_cast<int>(elen), eptr ? eptr : "");
      }
      ValkeyModule_FreeCallReply(set_rep);
    }
  }

  in_fixup = false;
}

void OnConfigChangeEvent(ValkeyModuleCtx* ctx, ValkeyModuleEvent eid,
                         uint64_t subevent, void* data) {
  (void)eid;
  if (subevent != VALKEYMODULE_SUBEVENT_CONFIG_CHANGE || !data) return;
  auto* change = static_cast<ValkeyModuleConfigChangeV1*>(data);
  for (uint32_t i = 0; i < change->num_changes; ++i) {
    if (change->config_names && change->config_names[i] &&
        std::strcmp(change->config_names[i], "aof-use-rdb-preamble") == 0) {
      EnsureAofRdbPreamble(ctx, "CONFIG SET");
      break;
    }
  }
}

void OnSearchShutdownEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/,
                           uint64_t /*subevent*/, void* /*data*/) {
  SetPqAsyncTrainingEnabled(false);
  GetSearchExecutor().Shutdown();
}

}  // namespace

// Choose a single expiry writer among the primaries that actually receive
// scatter queries. Fail closed while ownership or schema freshness is uncertain.
static bool CanExpireTemporaryIndexes() {
  auto& mgr = gemini_search::ClusterManager::Instance();
  if (!mgr.IsClusterMode()) return true;
  const auto topo = mgr.GetTopology();
  if (!mgr.IsClusterEnabled() || !topo || !topo->has_slot_map) return false;
  const gemini_search::ShardNodeInfo* owner = nullptr;
  for (const auto& node : topo->masters) {
    if (!node.owns_slots) continue;
    if (!node.is_healthy || node.schema_epoch > mgr.GetSchemaEpoch()) return false;
    if (!owner || node.node_id < owner->node_id) owner = &node;
  }
  return owner && owner->is_myself;
}

static bool g_pq_commit_timer_armed = false;

static void PqTrainCommitTimerCallback(ValkeyModuleCtx* ctx, void* /*data*/) {
  g_pq_commit_timer_armed = false;
  DrainCompletedPqTrainJobs(ctx);
  if (HasPendingPqTrainWork()) {
    g_pq_commit_timer_armed = true;
    ValkeyModule_CreateTimer(ctx, 20, PqTrainCommitTimerCallback, nullptr);
  }
}

void ArmPqTrainCommitTimerIfNeeded(ValkeyModuleCtx* ctx) {
  if (!ctx || g_pq_commit_timer_armed || !HasPendingPqTrainWork()) return;
  g_pq_commit_timer_armed = true;
  ValkeyModule_CreateTimer(ctx, 20, PqTrainCommitTimerCallback, nullptr);
}

void TriggerPendingPqTrainsForIndex(ValkeyModuleCtx* ctx, IndexEntry& entry) {
  {
    std::unique_lock<std::shared_mutex> idx_lk(entry.Mutex());
    for (const auto& f : entry.spec.fields) {
      if (f.type != FieldType::kVector || f.vector_params.quantization != VectorQuantization::kPq) {
        continue;
      }
      if (auto* vidx = entry.vector_indices.GetMutable(f.name)) {
        if (vidx->ReadyForPqTrain()) {
          MaybeDispatchPqTrainLocked(entry, f.name, *vidx);
        }
      }
    }
  }
  ArmPqTrainCommitTimerIfNeeded(ctx);
}

void TriggerPendingPqTrainsAfterLoading(ValkeyModuleCtx* ctx) {
  if (!ctx) return;
  std::vector<std::shared_ptr<IndexEntry>> entries;
  {
    std::shared_lock<std::shared_mutex> tbl_lk(GetIndicesMutex());
    entries.reserve(GetIndices().size());
    for (const auto& [name, ptr] : GetIndices()) {
      if (ptr) entries.push_back(ptr);
    }
  }
  for (const auto& entry : entries) {
    TriggerPendingPqTrainsForIndex(ctx, *entry);
  }
}

static void MaintenanceTimerCallback(ValkeyModuleCtx* ctx, void* /*data*/) {
  int64_t now_ms = NowMs();

  // 0. Drain any completed async PQ training jobs as a safety net
  DrainCompletedPqTrainJobs(ctx);
  ArmPqTrainCommitTimerIfNeeded(ctx);

  // 1. Purge idle aggregation cursors & expired ASM export skip snapshots
  PurgeExpiredCursors(now_ms);
  PruneExpiredExportSkipSnapshots(now_ms);

  // Replica reads must not independently extend or expire an index.
  const int flags = ValkeyModule_GetContextFlags(ctx);
  if ((flags & VALKEYMODULE_CTX_FLAGS_PRIMARY) && !(flags & VALKEYMODULE_CTX_FLAGS_LOADING)) {
    EnsureSkipSyncRetryTimerArmed(ctx);
  }
  std::vector<std::string> expired;
  if ((flags & VALKEYMODULE_CTX_FLAGS_PRIMARY) && !(flags & VALKEYMODULE_CTX_FLAGS_LOADING) &&
      !gemini_search::HasDdlReservation() && CanExpireTemporaryIndexes()) {
    std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
    for (const auto& [name, entry_ptr] : GetIndices()) {
      if (!entry_ptr) continue;
      const auto& entry = *entry_ptr;
      int64_t last_access = entry.LastAccessMs();
      if (entry.spec.temporary_ttl > 0 && last_access > 0 &&
          now_ms - last_access >=
              static_cast<int64_t>(entry.spec.temporary_ttl) * 1000LL) {
        expired.push_back(name);
      }
    }
  }
  for (const auto& name : expired) {
    std::string err;
    const bool cluster = gemini_search::ClusterManager::Instance().IsClusterMode();
    if (ApplyLocalDropIndex(ctx, {name}, cluster, false, err)) {
      // No DD: expiration only removes the index, aliases and cursors.
      ReplicateDdlCommand(ctx, "FT.DROPINDEX", {name});
      if (cluster) {
        PersistAndReplicateSchemaEpoch(
            ctx, gemini_search::ClusterManager::Instance().AdvanceSchemaEpoch());
      }
    }
  }

  auto& mgr = gemini_search::ClusterManager::Instance();
  if (!expired.empty() && mgr.IsClusterMode()) mgr.BroadcastHello(ctx, false);

  ValkeyModule_CreateTimer(ctx, 1000, MaintenanceTimerCallback, nullptr);
}

int RegisterSearchCommands(ValkeyModuleCtx* ctx) {
  struct CmdEntry {
    const char* name;
    ValkeyModuleCmdFunc handler;
    const char* flags;
  };

  CmdEntry commands[] = {
      {"FT.CREATE", FtCreateCommand, "write deny-oom"},
      {"FT.DROPINDEX", FtDropIndexCommand, "write"},
      {"FT.INFO", FtInfoCommand, "readonly"},
      {"FT._LIST", FtListCommand, "readonly"},
      {"FT.ADD", FtAddCommand, "write deny-oom"},
      {"FT.DEL", FtDelCommand, "write"},
      {"FT.SEARCH", FtSearchCommand, "readonly"},
      {"FT.HYBRID", FtHybridCommand, "readonly"},
      {"FT.AGGREGATE", FtAggregateCommand, "readonly"},
      {"FT.ALTER", FtAlterCommand, "write deny-oom"},
      {"FT.ALIASADD", FtAliasAddCommand, "write deny-oom"},
      {"FT.ALIASDEL", FtAliasDelCommand, "write"},
      {"FT.ALIASUPDATE", FtAliasUpdateCommand, "write deny-oom"},
      {"FT.TAGVALS", FtTagvalsCommand, "readonly"},
      {"FT.EXPLAIN", FtExplainCommand, "readonly"},
      {"FT.EXPLAINCLI", FtExplainCliCommand, "readonly"},
      {"FT.CURSOR", FtCursorCommand, "readonly"},
      {"FT.SUGADD", FtSugAddCommand, "write deny-oom"},
      {"FT.SUGGET", FtSugGetCommand, "readonly"},
      {"FT.SUGDEL", FtSugDelCommand, "write"},
      {"FT.SUGLEN", FtSugLenCommand, "readonly"},
      {"FT.DICTADD", FtDictAddCommand, "write deny-oom"},
      {"FT.DICTDEL", FtDictDelCommand, "write"},
      {"FT.DICTDUMP", FtDictDumpCommand, "readonly"},
      {"FT.SYNUPDATE", FtSynUpdateCommand, "write deny-oom"},
      {"FT.SYNDUMP", FtSynDumpCommand, "readonly"},
      {"FT.SPELLCHECK", FtSpellCheckCommand, "readonly"},
      {"FT.CONFIG", FtConfigCommand, "admin"},
      {"FT.PROFILE", FtProfileCommand, "readonly"},
      {"FT._DEBUG", FtDebugCommand, "readonly admin"},
      {"FT._PQBOOK", FtPqBookCommand, "write"},
  };

  for (auto& cmd : commands) {
    if (ValkeyModule_CreateCommand(ctx, cmd.name, cmd.handler, cmd.flags, 0, 0,
                                  0) == VALKEYMODULE_ERR) {
      return VALKEYMODULE_ERR;
    }
  }

  // Bind the fixed document key and command permission to the same ACL selector.
  ValkeyModuleCommandKeySpec specs[2] = {};
  specs[0].flags = VALKEYMODULE_CMD_KEY_RM | VALKEYMODULE_CMD_KEY_DELETE;
  specs[0].begin_search_type = VALKEYMODULE_KSPEC_BS_INDEX;
  specs[0].bs.index.pos = 2;
  specs[0].find_keys_type = VALKEYMODULE_KSPEC_FK_RANGE;
  specs[0].fk.range.keystep = 1;
  ValkeyModuleCommandInfo info = {};
  info.version = VALKEYMODULE_COMMAND_INFO_VERSION;
  info.arity = -3;
  info.key_specs = specs;
  auto* del = ValkeyModule_GetCommand(ctx, "FT.DEL");
  if (!del || ValkeyModule_SetCommandInfo(del, &info) != VALKEYMODULE_OK) return VALKEYMODULE_ERR;

  // Register keyed internal suggestion replication & AOF/ASM chunk loader commands (firstkey=1),
  // plus internal SKIPINITIALSCAN post-import membership sync command for AOF/replica persistence.
  if (ValkeyModule_CreateCommand(ctx, "FT._SUGLOAD", FtSugLoadCommand, "write deny-oom", 1, 1, 1) ==
          VALKEYMODULE_ERR ||
      ValkeyModule_CreateCommand(ctx, "FT._SUGAPPLY", FtSugApplyCommand, "write deny-oom", 1, 1, 1) ==
          VALKEYMODULE_ERR ||
      ValkeyModule_CreateCommand(ctx, "FT._SKIPSYNC", FtSkipSyncCommand, "write", 0, 0, 0) ==
          VALKEYMODULE_ERR ||
      ValkeyModule_CreateCommand(ctx, "FT._SKIPSYNC_SET", FtSkipSyncSetCommand, "write", 0, 0, 0) ==
          VALKEYMODULE_ERR ||
      ValkeyModule_CreateCommand(ctx, "FT._SKIPPENDING", FtSkipPendingCommand, "write", 0, 0, 0) ==
          VALKEYMODULE_ERR ||
      ValkeyModule_CreateCommand(ctx, "FT._SKIPSNAP", FtSkipSnapCommand, "write", 0, 0, 0) ==
          VALKEYMODULE_ERR ||
      ValkeyModule_CreateCommand(ctx, "FT._IDXID", FtIdxIdCommand, "write", 0, 0, 0) ==
          VALKEYMODULE_ERR ||
      ValkeyModule_CreateCommand(ctx, "FT._EPOCH", FtEpochCommand, "write", 0, 0, 0) ==
          VALKEYMODULE_ERR) {
    return VALKEYMODULE_ERR;
  }
  {
    ValkeyModuleCommandKeySpec sug_specs[2] = {};
    sug_specs[0].flags = VALKEYMODULE_CMD_KEY_RW | VALKEYMODULE_CMD_KEY_UPDATE;
    sug_specs[0].begin_search_type = VALKEYMODULE_KSPEC_BS_INDEX;
    sug_specs[0].bs.index.pos = 1;
    sug_specs[0].find_keys_type = VALKEYMODULE_KSPEC_FK_RANGE;
    sug_specs[0].fk.range.keystep = 1;
    ValkeyModuleCommandInfo load_info = {};
    load_info.version = VALKEYMODULE_COMMAND_INFO_VERSION;
    load_info.arity = 5;
    load_info.key_specs = sug_specs;
    auto* sug_load = ValkeyModule_GetCommand(ctx, "FT._SUGLOAD");
    if (!sug_load || ValkeyModule_SetCommandInfo(sug_load, &load_info) != VALKEYMODULE_OK) {
      return VALKEYMODULE_ERR;
    }
    ValkeyModuleCommandInfo apply_info = {};
    apply_info.version = VALKEYMODULE_COMMAND_INFO_VERSION;
    apply_info.arity = -4;
    apply_info.key_specs = sug_specs;
    auto* sug_apply = ValkeyModule_GetCommand(ctx, "FT._SUGAPPLY");
    if (!sug_apply || ValkeyModule_SetCommandInfo(sug_apply, &apply_info) != VALKEYMODULE_OK) {
      return VALKEYMODULE_ERR;
    }
  }

  if (ValkeyModule_SubscribeToKeyspaceEvents(
          ctx,
          VALKEYMODULE_NOTIFY_ALL,
          OnKeyspaceEvent) == VALKEYMODULE_ERR) {
    ValkeyModule_Log(ctx, "warning", "Failed to subscribe to keyspace events");
  }

  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_FlushDB, OnFlushDbEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_SwapDB, OnSwapDbEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_Loading, OnLoadingEvent);
  ValkeyModule_SubscribeToServerEvent(
      ctx, ValkeyModuleEvent_ReplicationRoleChanged, OnReplicationRoleChanged);
  ValkeyModule_SubscribeToServerEvent(
      ctx, ValkeyModuleEvent_AtomicSlotMigration, OnAtomicSlotMigrationEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_Config, OnConfigChangeEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_Shutdown, OnSearchShutdownEvent);

  EnsureAofRdbPreamble(ctx, "OnLoad");

  static std::once_flag atfork_once;
  std::call_once(atfork_once, []() {
    pthread_atfork(SearchAtForkPrepare, SearchAtForkParent, SearchAtForkChild);
  });

  SetPqReplica(ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_REPLICA);
  SetPqAsyncTrainingEnabled(true);
  ValkeyModule_CreateTimer(ctx, 1000, MaintenanceTimerCallback, nullptr);

  return VALKEYMODULE_OK;
}
