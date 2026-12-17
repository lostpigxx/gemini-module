extern "C" {
#include "redismodule.h"
}

#include "gemini_version.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ts_chunk.h"
#include "ts_commands.h"
#include "ts_label_index.h"
#include "ts_series.h"
#include "ts_simd.h"
#include "ts_type.h"

using namespace gemini_ts;

namespace {

// RENAME unlinks the overwritten target first, then the original key. Only
// the latter keeps its bindings. MOVE never carries rules across databases.
std::optional<RemovedSeries> renaming;
// MIGRATE sends "del" notifications with the original key arguments. Match
// the argument object, not its name: a transaction may DEL a key and then
// issue MIGRATE for the same name. Hold arguments until execution/discard
// so their addresses cannot be recycled by intervening commands.
struct ReleaseArgument {
  void operator()(RedisModuleString* arg) const { RedisModule_FreeString(nullptr, arg); }
};
using MigrationKeys =
    std::unordered_map<RedisModuleString*, std::unique_ptr<RedisModuleString, ReleaseArgument>>;
MigrationKeys g_migrating_keys;
std::unordered_map<uint64_t, MigrationKeys> g_multi_migrate_keys;

RedisModuleCtx* g_info_query_ctx = nullptr;

enum class ActivePersistenceKind : uint8_t {
  kNone = 0,
  kRdb = 1,
  kAof = 2,
};
std::vector<ActivePersistenceKind> g_active_persistence_stack;

struct ServerPersistenceSnapshot {
  bool has_rdb_saves = false;
  bool has_aof_rewrites = false;
  uint64_t rdb_saves = 0;
  uint64_t aof_rewrites = 0;
  uint64_t aof_rewrites_consecutive_failures = 0;
  bool has_aof_failures = false;
  std::string rdb_last_bgsave_status;
  std::string aof_last_bgrewrite_status;
};

ServerPersistenceSnapshot QueryServerPersistence() {
  ServerPersistenceSnapshot snap;
  if (!g_info_query_ctx || !RedisModule_GetServerInfo || !RedisModule_FreeServerInfo) {
    return snap;
  }
  RedisModuleServerInfoData* info = RedisModule_GetServerInfo(g_info_query_ctx, "persistence");
  if (!info) return snap;

  if (RedisModule_ServerInfoGetFieldUnsigned) {
    int err = 0;
    unsigned long long v = RedisModule_ServerInfoGetFieldUnsigned(info, "rdb_saves", &err);
    if (err == 0) {
      snap.rdb_saves = v;
      snap.has_rdb_saves = true;
    }
    err = 0;
    v = RedisModule_ServerInfoGetFieldUnsigned(info, "aof_rewrites", &err);
    if (err == 0) {
      snap.aof_rewrites = v;
      snap.has_aof_rewrites = true;
    }
    err = 0;
    v = RedisModule_ServerInfoGetFieldUnsigned(info, "aof_rewrites_consecutive_failures", &err);
    if (err == 0) {
      snap.aof_rewrites_consecutive_failures = v;
      snap.has_aof_failures = true;
    }
  }
  if (RedisModule_ServerInfoGetFieldC) {
    if (const char* s = RedisModule_ServerInfoGetFieldC(info, "rdb_last_bgsave_status")) {
      snap.rdb_last_bgsave_status = s;
    }
    if (const char* s = RedisModule_ServerInfoGetFieldC(info, "aof_last_bgrewrite_status")) {
      snap.aof_last_bgrewrite_status = s;
    }
  }
  RedisModule_FreeServerInfo(g_info_query_ctx, info);
  return snap;
}

bool EqCaseMem(const char* p, size_t len, const char* lit) {
  size_t lit_len = std::strlen(lit);
  if (len != lit_len) return false;
  for (size_t i = 0; i < len; i++) {
    if (std::toupper(static_cast<unsigned char>(p[i])) !=
        std::toupper(static_cast<unsigned char>(lit[i]))) {
      return false;
    }
  }
  return true;
}

void OnCommandFilter(RedisModuleCommandFilterCtx* fctx) {
  int argc = RedisModule_CommandFilterArgsCount(fctx);
  if (argc <= 0) return;
  RedisModuleString* cmd_arg = RedisModule_CommandFilterArgGet(fctx, 0);
  if (!cmd_arg) return;
  size_t len = 0;
  const char* p = RedisModule_StringPtrLen(cmd_arg, &len);
  const uint64_t cid =
      RedisModule_CommandFilterGetClientId ? static_cast<uint64_t>(RedisModule_CommandFilterGetClientId(fctx)) : 0;

  if (len == 4 && EqCaseMem(p, len, "EXEC")) {
    auto it = g_multi_migrate_keys.find(cid);
    if (it != g_multi_migrate_keys.end()) {
      g_migrating_keys.merge(it->second);
      g_multi_migrate_keys.erase(it);
    }
    return;
  }

  // Filters run on nested calls as well (e.g. EVAL before MIGRATE in
  // EXEC). Leave unused arguments for the end-of-event-loop cleanup.
  if (len == 5 && EqCaseMem(p, len, "MULTI")) {
    g_multi_migrate_keys.try_emplace(cid);
    return;
  }
  if (EqCaseMem(p, len, "DISCARD") || EqCaseMem(p, len, "RESET")) {
    g_multi_migrate_keys.erase(cid);
    return;
  }
  if (argc < 6 || len != 7 || !EqCaseMem(p, len, "MIGRATE")) return;

  // MIGRATE host port key|"" destination-db timeout [COPY] [REPLACE] [AUTH ...] [AUTH2 ...] [KEYS key ...]
  bool is_copy = false;
  int keys_idx = -1;
  for (int i = 6; i < argc; i++) {
    RedisModuleString* arg = RedisModule_CommandFilterArgGet(fctx, i);
    if (!arg) continue;
    size_t alen = 0;
    const char* ap = RedisModule_StringPtrLen(arg, &alen);
    if (EqCaseMem(ap, alen, "COPY")) {
      is_copy = true;
    } else if (EqCaseMem(ap, alen, "AUTH")) {
      i += 1;
    } else if (EqCaseMem(ap, alen, "AUTH2")) {
      i += 2;
    } else if (EqCaseMem(ap, alen, "KEYS")) {
      keys_idx = i + 1;
      break;
    }
  }
  if (is_copy) return;

  auto it = g_multi_migrate_keys.find(cid);
  auto& target = (it != g_multi_migrate_keys.end()) ? it->second : g_migrating_keys;
  const int start = keys_idx >= 0 ? keys_idx : 3;
  const int end = keys_idx >= 0 ? argc : 4;
  for (int j = start; j < end; ++j) {
    auto* arg = RedisModule_CommandFilterArgGet(fctx, j);
    if (arg && !target.contains(arg)) target[arg].reset(RedisModule_HoldString(nullptr, arg));
  }
}

void OnClientChangeEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != REDISMODULE_SUBEVENT_CLIENT_CHANGE_DISCONNECTED || !data) return;
  auto* ci = static_cast<RedisModuleClientInfo*>(data);
  const uint64_t cid = static_cast<uint64_t>(ci->id);
  g_multi_migrate_keys.erase(cid);
}

void OnEventLoopEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t subevent, void* /*data*/) {
  if (subevent == REDISMODULE_SUBEVENT_EVENTLOOP_BEFORE_SLEEP && !g_migrating_keys.empty()) {
    g_migrating_keys.clear();
  }
}

// The server propagates a successful MIGRATE as DEL. On replay, forget
// links only on the departing endpoint immediately before that DEL, so its
// unlink callback leaves peers intact just as it did on the primary.
constexpr char kMigrateOut[] = "TS._MIGRATEOUT";

int ReplayMigrateOut(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 2) return RedisModule_WrongArity(ctx);
  const int flags = RedisModule_GetContextFlags(ctx);
  if (!(flags & (REDISMODULE_CTX_FLAGS_REPLICATED | REDISMODULE_CTX_FLAGS_LOADING))) {
    return RedisModule_ReplyWithError(ctx, "ERR TSDB: internal migration replay only");
  }
  auto* key = RedisModule_OpenKey(ctx, argv[1], REDISMODULE_WRITE | REDISMODULE_OPEN_KEY_NOEFFECTS);
  if (key && RedisModule_ModuleTypeGetType(key) == TsModuleType) {
    auto* ts = static_cast<TimeSeries*>(RedisModule_ModuleTypeGetValue(key));
    ts->ClearSourceKey();
    ts->MutableRules().clear();
  }
  if (key) RedisModule_CloseKey(key);
  // A replica also needs the marker in its own incremental AOF.
  if (!(flags & REDISMODULE_CTX_FLAGS_LOADING)) RedisModule_ReplicateVerbatim(ctx);
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

void SignalKeyModified(RedisModuleCtx* ctx, RedisModuleString* key_str) {
  if (RedisModule_SignalModifiedKey && key_str) {
    RedisModule_SignalModifiedKey(ctx, key_str);
  }
}

template <typename Func>
void WithSeries(RedisModuleCtx* ctx, const std::string& name, Func fn) {
  auto* str = RedisModule_CreateString(ctx, name.data(), name.size());
  auto* key = RedisModule_OpenKey(ctx, str, REDISMODULE_READ | REDISMODULE_OPEN_KEY_NOEFFECTS);
  bool modified = false;
  if (key && RedisModule_ModuleTypeGetType(key) == TsModuleType) {
    if constexpr (std::is_same_v<decltype(fn(*static_cast<TimeSeries*>(RedisModule_ModuleTypeGetValue(key)))), bool>) {
      modified = fn(*static_cast<TimeSeries*>(RedisModule_ModuleTypeGetValue(key)));
    } else {
      fn(*static_cast<TimeSeries*>(RedisModule_ModuleTypeGetValue(key)));
    }
  }
  if (key) RedisModule_CloseKey(key);
  if (modified) SignalKeyModified(ctx, str);
  RedisModule_FreeString(ctx, str);
}

void UpdatePeers(RedisModuleCtx* ctx, const RemovedSeries& old, const std::string* replacement) {
  if (old.source.has_value()) {
    WithSeries(ctx, *old.source, [&](TimeSeries& src) -> bool {
      if (replacement && *replacement != *old.source) {
        if (auto* rule = src.FindRuleToMutable(old.name)) {
          rule->dest_key = *replacement;
          return true;
        }
        return false;
      }
      return src.DeleteRule(old.name);
    });
  }
  for (const auto& dest : old.destinations) {
    WithSeries(ctx, dest, [&](TimeSeries& dst) -> bool {
      if (!dst.HasSourceKey() || dst.SourceKey() != old.name) return false;
      if (replacement && *replacement != dest) {
        dst.SetSourceKey(*replacement);
      } else {
        dst.ClearSourceKey();
      }
      return true;
    });
  }
}

void DetachUnmatchedLinks(RedisModuleCtx* ctx, RemovedSeries& old, const TimeSeries& restored) {
  if (old.source == restored.SourceKeyOpt()) old.source.reset();
  std::unordered_set<std::string_view> live;
  for (const auto& rule : restored.Rules()) live.emplace(rule.dest_key);
  std::erase_if(old.destinations, [&](const auto& dst) { return live.contains(dst); });
  UpdatePeers(ctx, old, nullptr);
}

int OnKeyspaceEvent(RedisModuleCtx* ctx, int type, const char* event, RedisModuleString* key) {
  if (!event || !key) return REDISMODULE_OK;
  if (removed_series.empty() && !(type & (REDISMODULE_NOTIFY_GENERIC | REDISMODULE_NOTIFY_LOADED))) {
    return REDISMODULE_OK;
  }
  int dbid = RedisModule_GetSelectedDb(ctx);
  size_t klen = 0;
  const char* kptr = RedisModule_StringPtrLen(key, &klen);
  std::string kname(kptr, klen);

  const bool is_rename_from = (std::strcmp(event, "rename_from") == 0);
  const bool is_rename_to = (std::strcmp(event, "rename_to") == 0);
  const bool is_restore = (std::strcmp(event, "restore") == 0);
  const bool is_migrate_del = (std::strcmp(event, "del") == 0) && g_migrating_keys.erase(key) > 0;

  std::erase_if(removed_series, [&](RemovedSeries& old) {
    if (old.db != dbid) return false;
    if (is_rename_from && old.name == kname) {
      renaming = std::move(old);
    } else if (is_migrate_del && old.name == kname) {
      // Split-batch slot MIGRATE deletes keys on the source shard one batch at a time;
      // preserve peer metadata on remaining keys so subsequent batches carry intact links.
      RedisModule_Replicate(ctx, kMigrateOut, "s", key);
    } else if (is_restore && old.name == kname) {
      bool reconciled = false;
      WithSeries(ctx, kname, [&](TimeSeries& restored) {
        DetachUnmatchedLinks(ctx, old, restored);
        reconciled = true;
      });
      if (!reconciled) {
        UpdatePeers(ctx, old, nullptr);
      }
    } else {
      UpdatePeers(ctx, old, nullptr);
    }
    return true;
  });

  if (is_rename_to && renaming) {
    if (renaming->db == dbid) UpdatePeers(ctx, *renaming, &kname);
    renaming.reset();
  }
  if (is_rename_from || std::strcmp(event, "move_from") == 0) {
    LabelIndexManager::Instance().GetDb(dbid).Remove(kname);
  } else if (is_rename_to || std::strcmp(event, "move_to") == 0 ||
             std::strcmp(event, "loaded") == 0 || is_restore ||
             std::strcmp(event, "copy_to") == 0) {
    WithSeries(ctx, kname, [&](TimeSeries& ts) -> bool {
      bool modified = false;
      if (is_rename_to || is_restore) {
        // Prevent self-loops if overwritten target or restored dump pointed to this key.
        if (ts.DeleteRule(kname)) modified = true;
        if (ts.HasSourceKey() && ts.SourceKey() == kname) {
          ts.ClearSourceKey();
          modified = true;
        }
      } else if (std::strcmp(event, "move_to") == 0) {
        if (ts.HasSourceKey()) {
          ts.ClearSourceKey();
          modified = true;
        }
        if (!ts.Rules().empty()) {
          ts.MutableRules().clear();
          modified = true;
        }
      }
      LabelIndexManager::Instance().GetDb(dbid).Upsert(kname, ts.Labels());
      return modified;
    });
  }
  return REDISMODULE_OK;
}

void OnPersistenceEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t subevent, void* /*data*/) {
  auto& m = GetTsMetrics();
  switch (subevent) {
    case REDISMODULE_SUBEVENT_PERSISTENCE_RDB_START:
    case REDISMODULE_SUBEVENT_PERSISTENCE_SYNC_RDB_START:
      g_active_persistence_stack.push_back(ActivePersistenceKind::kRdb);
      break;
    case REDISMODULE_SUBEVENT_PERSISTENCE_AOF_START:
    case REDISMODULE_SUBEVENT_PERSISTENCE_SYNC_AOF_START:
      g_active_persistence_stack.push_back(ActivePersistenceKind::kAof);
      break;
    case REDISMODULE_SUBEVENT_PERSISTENCE_ENDED: {
      if (!g_active_persistence_stack.empty()) {
        auto kind = g_active_persistence_stack.back();
        g_active_persistence_stack.pop_back();
        if (kind == ActivePersistenceKind::kRdb) {
          m.rdb_saves_completed.fetch_add(1, std::memory_order_relaxed);
        } else if (kind == ActivePersistenceKind::kAof) {
          m.aof_rewrites_completed.fetch_add(1, std::memory_order_relaxed);
        }
      }
      break;
    }
    case REDISMODULE_SUBEVENT_PERSISTENCE_FAILED:
      if (!g_active_persistence_stack.empty()) g_active_persistence_stack.pop_back();
      m.persistence_failures.fetch_add(1, std::memory_order_relaxed);
      break;
    default:
      break;
  }
}

void OnFlushDbEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != REDISMODULE_SUBEVENT_FLUSHDB_START) return;
  auto* fi = static_cast<RedisModuleFlushInfo*>(data);
  std::erase_if(removed_series, [&](const auto& old) { return !fi || fi->dbnum < 0 || old.db == fi->dbnum; });
  if (renaming && (!fi || fi->dbnum < 0 || renaming->db == fi->dbnum)) renaming.reset();
  if (!fi || fi->dbnum < 0) {
    LabelIndexManager::Instance().ClearAll();
  } else {
    LabelIndexManager::Instance().ClearDb(fi->dbnum);
  }
}

void OnSwapDbEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t /*subevent*/, void* data) {
  auto* si = static_cast<RedisModuleSwapDbInfo*>(data);
  if (si) {
    for (auto& old : removed_series) {
      if (old.db == si->dbnum_first) old.db = si->dbnum_second;
      else if (old.db == si->dbnum_second) old.db = si->dbnum_first;
    }
    LabelIndexManager::Instance().SwapDb(si->dbnum_first, si->dbnum_second);
  }
}

struct CachedTsRmString {
  std::string text;
  RedisModuleString* handle = nullptr;

  RedisModuleString* Get(const std::string& current) {
    if (!handle || text != current) {
      if (handle) RedisModule_FreeString(nullptr, handle);
      text = current;
      handle = RedisModule_CreateString(nullptr, text.data(), text.size());
    }
    return handle;
  }
};

CachedTsRmString g_cached_ignore_max_val_diff;

}  // namespace

// ModuleTypeSetValue unlinks the old series without a matching keyspace event.
// Detach only links absent from the replacement header.
void gemini_ts::ReconcileReload(RedisModuleCtx* ctx, const std::string& name, const TimeSeries& restored) {
  const int db = RedisModule_GetSelectedDb(ctx);
  std::erase_if(removed_series, [&](RemovedSeries& old) {
    if (old.db != db || old.name != name) return false;
    DetachUnmatchedLinks(ctx, old, restored);
    return true;
  });
}

extern "C" int RedisModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** /*argv*/, int /*argc*/) {
  if (RedisModule_Init(ctx, "GeminiTimeSeries", GEMINI_MODULE_VERSION_NUM, REDISMODULE_APIVER_1) == REDISMODULE_ERR) {
    return REDISMODULE_ERR;
  }

  RedisModule_SetModuleOptions(ctx, REDISMODULE_OPTIONS_HANDLE_IO_ERRORS |
                                    REDISMODULE_OPTION_NO_IMPLICIT_SIGNAL_MODIFIED);

  if (RedisModule_RegisterNumericConfig(
          ctx, "retention-policy", 0, REDISMODULE_CONFIG_DEFAULT, 0, 3153600000000LL,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetTsConfig().retention_policy.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            GetTsConfig().retention_policy.store(static_cast<uint64_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "chunk-size-bytes", kDefaultChunkSizeBytes,
          REDISMODULE_CONFIG_DEFAULT | REDISMODULE_CONFIG_MEMORY, kMinChunkSizeBytes, kMaxChunkSizeBytes,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetTsConfig().chunk_size_bytes.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            if (val % 8 != 0) return REDISMODULE_ERR;
            GetTsConfig().chunk_size_bytes.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  static const char* kChunkTypeNames[] = {"compressed", "uncompressed"};
  static const int kChunkTypeVals[] = {static_cast<int>(ChunkEncoding::kCompressed),
                                       static_cast<int>(ChunkEncoding::kUncompressed)};
  if (RedisModule_RegisterEnumConfig(
          ctx, "chunk-type", static_cast<int>(ChunkEncoding::kCompressed), REDISMODULE_CONFIG_DEFAULT,
          kChunkTypeNames, kChunkTypeVals, 2,
          [](const char*, void*) -> int {
            return static_cast<int>(GetTsConfig().chunk_type.load(std::memory_order_relaxed));
          },
          [](const char*, int val, void*, RedisModuleString**) -> int {
            GetTsConfig().chunk_type.store(static_cast<uint8_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  static const char* kDupPolicyNames[] = {"block", "first", "last", "min", "max", "sum"};
  static const int kDupPolicyVals[] = {
      static_cast<int>(DuplicatePolicy::kBlock), static_cast<int>(DuplicatePolicy::kFirst),
      static_cast<int>(DuplicatePolicy::kLast),  static_cast<int>(DuplicatePolicy::kMin),
      static_cast<int>(DuplicatePolicy::kMax),   static_cast<int>(DuplicatePolicy::kSum),
  };
  if (RedisModule_RegisterEnumConfig(
          ctx, "duplicate-policy", static_cast<int>(DuplicatePolicy::kBlock), REDISMODULE_CONFIG_DEFAULT,
          kDupPolicyNames, kDupPolicyVals, 6,
          [](const char*, void*) -> int {
            return static_cast<int>(GetTsConfig().duplicate_policy.load(std::memory_order_relaxed));
          },
          [](const char*, int val, void*, RedisModuleString**) -> int {
            GetTsConfig().duplicate_policy.store(static_cast<uint8_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "ignore-max-time-diff", 0, REDISMODULE_CONFIG_DEFAULT, 0, 3153600000000LL,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetTsConfig().ignore_max_time_diff.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            GetTsConfig().ignore_max_time_diff.store(static_cast<uint64_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterStringConfig(
          ctx, "ignore-max-val-diff", "0", REDISMODULE_CONFIG_DEFAULT,
          [](const char*, void*) -> RedisModuleString* {
            double v = GetTsConfig().ignore_max_val_diff.load(std::memory_order_relaxed);
            char buf[64];
            int n = std::snprintf(buf, sizeof(buf), "%.17g", v);
            std::string s = (n > 0) ? std::string(buf, static_cast<size_t>(n)) : "0";
            return g_cached_ignore_max_val_diff.Get(s);
          },
          [](const char*, RedisModuleString* val, void*, RedisModuleString**) -> int {
            double v = 0.0;
            if (RedisModule_StringToDouble(val, &v) != REDISMODULE_OK || v < 0.0 || v != v) {
              return REDISMODULE_ERR;
            }
            GetTsConfig().ignore_max_val_diff.store(v, std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_RegisterNumericConfig(
          ctx, "aof-chunk-bytes", kDefaultAofChunkBytes,
          REDISMODULE_CONFIG_DEFAULT | REDISMODULE_CONFIG_MEMORY, 4096, 16 * 1024 * 1024,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetTsConfig().aof_chunk_bytes.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, RedisModuleString**) -> int {
            GetTsConfig().aof_chunk_bytes.store(static_cast<size_t>(val), std::memory_order_relaxed);
            return REDISMODULE_OK;
          },
          nullptr, nullptr) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_LoadConfigs(ctx) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }

  RedisModuleTypeMethods tm = {};
  tm.version = REDISMODULE_TYPE_METHOD_VERSION;
  tm.rdb_load = RdbLoadTimeSeries;
  tm.rdb_save = RdbSaveTimeSeries;
  tm.aof_rewrite = AofRewriteTimeSeries;
  tm.free = FreeTimeSeries;
  tm.mem_usage2 = TimeSeriesMemUsage2;
  tm.digest = DigestTimeSeries;
  tm.copy2 = CopyTimeSeries2;
  tm.free_effort2 = FreeEffortTimeSeries2;
  tm.unlink2 = UnlinkTimeSeries2;
  tm.defrag = DefragTimeSeries;

  TsModuleType = RedisModule_CreateDataType(ctx, kTsTypeName, kTsRdbEncVer, &tm);
  if (!TsModuleType) {
    RedisModule_Log(ctx, "warning", "Failed to register TimeSeries data type '%s'", kTsTypeName);
    return REDISMODULE_ERR;
  }

  if (RegisterTsCommands(ctx) != REDISMODULE_OK ||
      RedisModule_CreateCommand(ctx, kMigrateOut, ReplayMigrateOut, "write deny-script", 1, 1, 1) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to register TimeSeries commands");
    return REDISMODULE_ERR;
  }

  g_info_query_ctx = RedisModule_GetDetachedThreadSafeContext(ctx);

  RedisModule_SubscribeToKeyspaceEvents(ctx, REDISMODULE_NOTIFY_ALL | REDISMODULE_NOTIFY_LOADED,
                                        OnKeyspaceEvent);
  RedisModule_RegisterCommandFilter(ctx, OnCommandFilter, REDISMODULE_CMDFILTER_NOSELF);
  RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_EventLoop, OnEventLoopEvent);
  RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_ClientChange, OnClientChangeEvent);
  RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_Persistence, OnPersistenceEvent);
  RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_FlushDB, OnFlushDbEvent);
  RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_SwapDB, OnSwapDbEvent);

  RedisModule_RegisterInfoFunc(ctx, [](RedisModuleInfoCtx* ictx, int for_crash_report) {
    const auto& m = GetTsMetrics();
    ServerPersistenceSnapshot persist;
    if (!for_crash_report) {
      persist = QueryServerPersistence();
    }
    const uint64_t rdb_saves =
        persist.has_rdb_saves ? persist.rdb_saves : m.rdb_saves_completed.load(std::memory_order_relaxed);
    const uint64_t aof_rewrites =
        persist.has_aof_rewrites ? persist.aof_rewrites : m.aof_rewrites_completed.load(std::memory_order_relaxed);

    RedisModule_InfoAddSection(ictx, "info");
    RedisModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
    RedisModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
    RedisModule_InfoAddFieldCString(ictx, "type", kTsTypeName);
    RedisModule_InfoAddFieldLongLong(ictx, "rdb_version", kTsRdbEncVer);
    RedisModule_InfoAddFieldCString(ictx, "simd_backend", TsSimdBackendName());
    RedisModule_InfoAddFieldULongLong(ictx, "compressed_chunks", TsChunk::LiveCompressedChunks());
    RedisModule_InfoAddFieldULongLong(ictx, "uncompressed_chunks", TsChunk::LiveUncompressedChunks());
    RedisModule_InfoAddFieldULongLong(ictx, "label_index_estimated_bytes",
                                      LabelIndexManager::Instance().EstimatedBytes());
    RedisModule_InfoAddFieldULongLong(ictx, "indexed_series", LabelIndexManager::Instance().TotalSeries());
    RedisModule_InfoAddFieldULongLong(ictx, "adds_executed", m.adds_executed.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "madds_executed", m.madds_executed.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "ranges_executed", m.ranges_executed.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "mranges_executed", m.mranges_executed.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "compactions_attempted",
                                      m.compactions_attempted.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "compactions_flushed",
                                      m.compactions_flushed.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "compactions_skipped_retention",
                                      m.compactions_skipped_retention.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "compactions_deleted",
                                      m.compactions_deleted.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "loadchunks_executed",
                                      m.loadchunks_executed.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "rdb_loads", m.rdb_loads.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "rdb_saves", rdb_saves);
    RedisModule_InfoAddFieldULongLong(ictx, "aof_rewrites", aof_rewrites);
    RedisModule_InfoAddFieldULongLong(ictx, "persistence_failures",
                                      m.persistence_failures.load(std::memory_order_relaxed));
    if (!persist.rdb_last_bgsave_status.empty()) {
      RedisModule_InfoAddFieldCString(ictx, "rdb_last_bgsave_status", persist.rdb_last_bgsave_status.c_str());
    }
    if (!persist.aof_last_bgrewrite_status.empty()) {
      RedisModule_InfoAddFieldCString(ictx, "aof_last_bgrewrite_status", persist.aof_last_bgrewrite_status.c_str());
    }
    if (persist.has_aof_failures) {
      RedisModule_InfoAddFieldULongLong(ictx, "aof_rewrites_consecutive_failures",
                                        persist.aof_rewrites_consecutive_failures);
    }
    RedisModule_InfoAddFieldULongLong(ictx, "rdb_keys_saved_in_process",
                                      m.rdb_keys_saved_in_process.load(std::memory_order_relaxed));
    RedisModule_InfoAddFieldULongLong(ictx, "aof_keys_rewritten_in_process",
                                      m.aof_keys_rewritten_in_process.load(std::memory_order_relaxed));
  });

  RedisModule_Log(ctx, "notice", "GeminiTimeSeries v%s loaded (type=%s, RDB=v%d, Gorilla DoD/XOR, simd=%s)",
                  GEMINI_MODULE_VERSION_STRING, kTsTypeName, kTsRdbEncVer, TsSimdBackendName());
  return REDISMODULE_OK;
}

extern "C" int ValkeyModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return RedisModule_OnLoad(ctx, argv, argc);
}
