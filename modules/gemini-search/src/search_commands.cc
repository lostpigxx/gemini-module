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
// permanently wedged in the forked child process when AuxSaveSearch / RdbSaveSearch runs.
//
// Canonical global lock order (MUST be respected everywhere to prevent AB-BA deadlocks):
//   1. GetIndicesMutex()
//   2. IndexEntry::Mutex() (sorted by index name when locking multiple)
//   3. GetAliasesMutex()
//   4. GetTermDictsMutex()
//   5. GetSuggestDictsMutex()
//   6. GetConfigMutex()
//   7. GetCursorsMutex()
// Worker threads (SearchExecutor / ClusterRpc) hold IndexEntry::Mutex() while reading
// GetTermDictsMutex() and GetConfigMutex(), so SearchAtForkPrepare MUST acquire
// IndexEntry::Mutex() BEFORE GetAliasesMutex() / GetTermDictsMutex() / GetSuggestDictsMutex() /
// GetConfigMutex().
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
  GetSuggestDictsMutex().lock();
  GetConfigMutex().lock();
}

void SearchAtForkParent() {
  GetConfigMutex().unlock();
  GetSuggestDictsMutex().unlock();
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
// via RDB aux_save2 rather than keyspace anchor keys. In Redis 7, BGREWRITEAOF only invokes
// aux_save2 when aof-use-rdb-preamble is enabled; with aof-use-rdb-preamble=no, BGREWRITEAOF
// would silently drop all search metadata. Enforce aof-use-rdb-preamble=yes at load time and
// whenever CONFIG SET attempts to disable it.
void EnsureAofRdbPreamble(RedisModuleCtx* ctx, const char* trigger) {
  static bool in_fixup = false;
  if (in_fixup || !ctx || !RedisModule_Call) return;
  in_fixup = true;

  bool is_disabled = false;
  RedisModuleCallReply* get_rep =
      RedisModule_Call(ctx, "CONFIG", "cc", "GET", "aof-use-rdb-preamble");
  if (get_rep) {
    if (RedisModule_CallReplyType(get_rep) == REDISMODULE_REPLY_ARRAY &&
        RedisModule_CallReplyLength(get_rep) >= 2) {
      RedisModuleCallReply* val_rep = RedisModule_CallReplyArrayElement(get_rep, 1);
      if (val_rep && RedisModule_CallReplyType(val_rep) == REDISMODULE_REPLY_STRING) {
        size_t vlen = 0;
        const char* vptr = RedisModule_CallReplyStringPtr(val_rep, &vlen);
        if (vptr && vlen == 2 &&
            (vptr[0] == 'n' || vptr[0] == 'N') &&
            (vptr[1] == 'o' || vptr[1] == 'O')) {
          is_disabled = true;
        }
      }
    }
    RedisModule_FreeCallReply(get_rep);
  }

  if (is_disabled) {
    RedisModule_Log(
        ctx, "warning",
        "GeminiSearch (%s): 'aof-use-rdb-preamble' is 'no'; automatically enforcing "
        "'aof-use-rdb-preamble yes' so BGREWRITEAOF preserves search indices and metadata via aux_save2",
        trigger);
    RedisModuleCallReply* set_rep =
        RedisModule_Call(ctx, "CONFIG", "ccc", "SET", "aof-use-rdb-preamble", "yes");
    if (set_rep) {
      if (RedisModule_CallReplyType(set_rep) == REDISMODULE_REPLY_ERROR) {
        size_t elen = 0;
        const char* eptr = RedisModule_CallReplyStringPtr(set_rep, &elen);
        RedisModule_Log(ctx, "warning",
                        "GeminiSearch (%s): failed to enforce aof-use-rdb-preamble=yes: %.*s",
                        trigger, static_cast<int>(elen), eptr ? eptr : "");
      }
      RedisModule_FreeCallReply(set_rep);
    }
  }

  in_fixup = false;
}

void OnConfigChangeEvent(RedisModuleCtx* ctx, RedisModuleEvent eid,
                         uint64_t subevent, void* data) {
  (void)eid;
  if (subevent != REDISMODULE_SUBEVENT_CONFIG_CHANGE || !data) return;
  auto* change = static_cast<RedisModuleConfigChangeV1*>(data);
  for (uint32_t i = 0; i < change->num_changes; ++i) {
    if (change->config_names && change->config_names[i] &&
        std::strcmp(change->config_names[i], "aof-use-rdb-preamble") == 0) {
      EnsureAofRdbPreamble(ctx, "CONFIG SET");
      break;
    }
  }
}

void OnSearchShutdownEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/,
                           uint64_t /*subevent*/, void* /*data*/) {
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

static void MaintenanceTimerCallback(RedisModuleCtx* ctx, void* /*data*/) {
  int64_t now_ms = NowMs();

  // 1. Purge idle aggregation cursors
  PurgeExpiredCursors(now_ms);

  // Replica reads must not independently extend or expire an index.
  const int flags = RedisModule_GetContextFlags(ctx);
  std::vector<std::string> expired;
  if ((flags & REDISMODULE_CTX_FLAGS_MASTER) && !(flags & REDISMODULE_CTX_FLAGS_LOADING) &&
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
        SetPersistedSchemaEpoch(gemini_search::ClusterManager::Instance().AdvanceSchemaEpoch());
      }
    }
  }

  auto& mgr = gemini_search::ClusterManager::Instance();
  if (!expired.empty() && mgr.IsClusterMode()) mgr.BroadcastHello(ctx, false);

  if (RedisModule_CreateTimer) {
    RedisModule_CreateTimer(ctx, 1000, MaintenanceTimerCallback, nullptr);
  }
}

int RegisterSearchCommands(RedisModuleCtx* ctx) {
  struct CmdEntry {
    const char* name;
    RedisModuleCmdFunc handler;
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
  };

  for (auto& cmd : commands) {
    if (RedisModule_CreateCommand(ctx, cmd.name, cmd.handler, cmd.flags, 0, 0,
                                  0) == REDISMODULE_ERR) {
      return REDISMODULE_ERR;
    }
  }

  // Bind the fixed document key and command permission to the same ACL selector.
  RedisModuleCommandKeySpec specs[2] = {};
  specs[0].flags = REDISMODULE_CMD_KEY_RM | REDISMODULE_CMD_KEY_DELETE;
  specs[0].begin_search_type = REDISMODULE_KSPEC_BS_INDEX;
  specs[0].bs.index.pos = 2;
  specs[0].find_keys_type = REDISMODULE_KSPEC_FK_RANGE;
  specs[0].fk.range.keystep = 1;
  RedisModuleCommandInfo info = {};
  info.version = REDISMODULE_COMMAND_INFO_VERSION;
  info.arity = -3;
  info.key_specs = specs;
  auto* del = RedisModule_GetCommand(ctx, "FT.DEL");
  if (!del || RedisModule_SetCommandInfo(del, &info) != REDISMODULE_OK) return REDISMODULE_ERR;

  if (RedisModule_SubscribeToKeyspaceEvents(
          ctx,
          REDISMODULE_NOTIFY_ALL,
          OnKeyspaceEvent) == REDISMODULE_ERR) {
    RedisModule_Log(ctx, "warning", "Failed to subscribe to keyspace events");
  }

  if (RedisModule_SubscribeToServerEvent) {
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_FlushDB, OnFlushDbEvent);
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_SwapDB, OnSwapDbEvent);
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_Loading, OnLoadingEvent);
    RedisModule_SubscribeToServerEvent(
        ctx, RedisModuleEvent_ReplicationRoleChanged, OnReplicationRoleChanged);
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_Config, OnConfigChangeEvent);
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_Shutdown, OnSearchShutdownEvent);
  }

  EnsureAofRdbPreamble(ctx, "OnLoad");

  static std::once_flag atfork_once;
  std::call_once(atfork_once, []() {
    pthread_atfork(SearchAtForkPrepare, SearchAtForkParent, SearchAtForkChild);
  });

  if (RedisModule_CreateTimer) {
    RedisModule_CreateTimer(ctx, 1000, MaintenanceTimerCallback, nullptr);
  }

  return REDISMODULE_OK;
}
