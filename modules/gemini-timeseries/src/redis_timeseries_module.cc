extern "C" {
#include "valkeymodule.h"
}

#include "gemini_export.h"
#include "gemini_version.h"

#include <algorithm>
#include <array>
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
  void operator()(ValkeyModuleString* arg) const { ValkeyModule_FreeString(nullptr, arg); }
};
using MigrationKeys =
    std::unordered_map<ValkeyModuleString*, std::unique_ptr<ValkeyModuleString, ReleaseArgument>>;
MigrationKeys g_migrating_keys;
std::unordered_map<uint64_t, MigrationKeys> g_multi_migrate_keys;

ValkeyModuleCtx* g_info_query_ctx = nullptr;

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
  if (!g_info_query_ctx) {
    return snap;
  }
  ValkeyModuleServerInfoData* info = ValkeyModule_GetServerInfo(g_info_query_ctx, "persistence");
  if (!info) return snap;

  int err = 0;
  unsigned long long v = ValkeyModule_ServerInfoGetFieldUnsigned(info, "rdb_saves", &err);
  if (err == 0) {
    snap.rdb_saves = v;
    snap.has_rdb_saves = true;
  }
  err = 0;
  v = ValkeyModule_ServerInfoGetFieldUnsigned(info, "aof_rewrites", &err);
  if (err == 0) {
    snap.aof_rewrites = v;
    snap.has_aof_rewrites = true;
  }
  err = 0;
  v = ValkeyModule_ServerInfoGetFieldUnsigned(info, "aof_rewrites_consecutive_failures", &err);
  if (err == 0) {
    snap.aof_rewrites_consecutive_failures = v;
    snap.has_aof_failures = true;
  }
  if (const char* s = ValkeyModule_ServerInfoGetFieldC(info, "rdb_last_bgsave_status")) {
    snap.rdb_last_bgsave_status = s;
  }
  if (const char* s = ValkeyModule_ServerInfoGetFieldC(info, "aof_last_bgrewrite_status")) {
    snap.aof_last_bgrewrite_status = s;
  }
  ValkeyModule_FreeServerInfo(g_info_query_ctx, info);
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

void OnCommandFilter(ValkeyModuleCommandFilterCtx* fctx) {
  int argc = ValkeyModule_CommandFilterArgsCount(fctx);
  if (argc <= 0) return;
  ValkeyModuleString* cmd_arg = ValkeyModule_CommandFilterArgGet(fctx, 0);
  if (!cmd_arg) return;
  size_t len = 0;
  const char* p = ValkeyModule_StringPtrLen(cmd_arg, &len);
  const uint64_t cid = static_cast<uint64_t>(ValkeyModule_CommandFilterGetClientId(fctx));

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
    ValkeyModuleString* arg = ValkeyModule_CommandFilterArgGet(fctx, i);
    if (!arg) continue;
    size_t alen = 0;
    const char* ap = ValkeyModule_StringPtrLen(arg, &alen);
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
    auto* arg = ValkeyModule_CommandFilterArgGet(fctx, j);
    if (arg && !target.contains(arg)) target[arg].reset(ValkeyModule_HoldString(nullptr, arg));
  }
}

void OnClientChangeEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != VALKEYMODULE_SUBEVENT_CLIENT_CHANGE_DISCONNECTED || !data) return;
  auto* ci = static_cast<ValkeyModuleClientInfo*>(data);
  const uint64_t cid = static_cast<uint64_t>(ci->id);
  g_multi_migrate_keys.erase(cid);
}

void OnEventLoopEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* /*data*/) {
  if (subevent == VALKEYMODULE_SUBEVENT_EVENTLOOP_BEFORE_SLEEP && !g_migrating_keys.empty()) {
    g_migrating_keys.clear();
  }
}

// The server propagates a successful MIGRATE as DEL. On replay, forget
// links only on the departing endpoint immediately before that DEL, so its
// unlink callback leaves peers intact just as it did on the primary.
constexpr char kMigrateOut[] = "TS._MIGRATEOUT";

int ReplayMigrateOut(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  const int flags = ValkeyModule_GetContextFlags(ctx);
  if (!(flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED | VALKEYMODULE_CTX_FLAGS_LOADING |
                 VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT))) {
    return ValkeyModule_ReplyWithError(ctx, "ERR TSDB: internal migration replay only");
  }
  auto* key = ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_WRITE | VALKEYMODULE_OPEN_KEY_NOEFFECTS);
  if (key && ValkeyModule_ModuleTypeGetType(key) == TsModuleType) {
    auto* ts = static_cast<TimeSeries*>(ValkeyModule_ModuleTypeGetValue(key));
    ts->ClearSourceKey();
    ts->MutableRules().clear();
  }
  if (key) ValkeyModule_CloseKey(key);
  // A replica also needs the marker in its own incremental AOF.
  if (!(flags & VALKEYMODULE_CTX_FLAGS_LOADING)) ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

void SignalKeyModified(ValkeyModuleCtx* ctx, ValkeyModuleString* key_str) {
  if (key_str) {
    ValkeyModule_SignalModifiedKey(ctx, key_str);
  }
}

template <typename Func>
void WithSeries(ValkeyModuleCtx* ctx, const std::string& name, Func fn) {
  auto* str = ValkeyModule_CreateString(ctx, name.data(), name.size());
  auto* key = ValkeyModule_OpenKey(ctx, str, VALKEYMODULE_READ | VALKEYMODULE_OPEN_KEY_NOEFFECTS);
  bool modified = false;
  if (key && ValkeyModule_ModuleTypeGetType(key) == TsModuleType) {
    if constexpr (std::is_same_v<decltype(fn(*static_cast<TimeSeries*>(ValkeyModule_ModuleTypeGetValue(key)))), bool>) {
      modified = fn(*static_cast<TimeSeries*>(ValkeyModule_ModuleTypeGetValue(key)));
    } else {
      fn(*static_cast<TimeSeries*>(ValkeyModule_ModuleTypeGetValue(key)));
    }
  }
  if (key) ValkeyModule_CloseKey(key);
  if (modified) SignalKeyModified(ctx, str);
  ValkeyModule_FreeString(ctx, str);
}

void UpdatePeers(ValkeyModuleCtx* ctx, const RemovedSeries& old, const std::string* replacement) {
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

void DetachUnmatchedLinks(ValkeyModuleCtx* ctx, RemovedSeries& old, const TimeSeries& restored) {
  if (old.source == restored.SourceKeyOpt()) old.source.reset();
  std::unordered_set<std::string_view> live;
  for (const auto& rule : restored.Rules()) live.emplace(rule.dest_key);
  std::erase_if(old.destinations, [&](const auto& dst) { return live.contains(dst); });
  UpdatePeers(ctx, old, nullptr);
}

int OnKeyspaceEvent(ValkeyModuleCtx* ctx, int type, const char* event, ValkeyModuleString* key) {
  if (!event || !key) return VALKEYMODULE_OK;
  if (removed_series.empty() && !(type & (VALKEYMODULE_NOTIFY_GENERIC | VALKEYMODULE_NOTIFY_LOADED))) {
    return VALKEYMODULE_OK;
  }
  int dbid = ValkeyModule_GetSelectedDb(ctx);
  size_t klen = 0;
  const char* kptr = ValkeyModule_StringPtrLen(key, &klen);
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
      ValkeyModule_Replicate(ctx, kMigrateOut, "s", key);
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
  return VALKEYMODULE_OK;
}

void OnPersistenceEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* /*data*/) {
  auto& m = GetTsMetrics();
  switch (subevent) {
    case VALKEYMODULE_SUBEVENT_PERSISTENCE_RDB_START:
    case VALKEYMODULE_SUBEVENT_PERSISTENCE_SYNC_RDB_START:
      g_active_persistence_stack.push_back(ActivePersistenceKind::kRdb);
      break;
    case VALKEYMODULE_SUBEVENT_PERSISTENCE_AOF_START:
    case VALKEYMODULE_SUBEVENT_PERSISTENCE_SYNC_AOF_START:
      g_active_persistence_stack.push_back(ActivePersistenceKind::kAof);
      break;
    case VALKEYMODULE_SUBEVENT_PERSISTENCE_ENDED: {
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
    case VALKEYMODULE_SUBEVENT_PERSISTENCE_FAILED:
      if (!g_active_persistence_stack.empty()) g_active_persistence_stack.pop_back();
      m.persistence_failures.fetch_add(1, std::memory_order_relaxed);
      break;
    default:
      break;
  }
}

void OnFlushDbEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != VALKEYMODULE_SUBEVENT_FLUSHDB_START) return;
  auto* fi = static_cast<ValkeyModuleFlushInfo*>(data);
  std::erase_if(removed_series, [&](const auto& old) { return !fi || fi->dbnum < 0 || old.db == fi->dbnum; });
  if (renaming && (!fi || fi->dbnum < 0 || renaming->db == fi->dbnum)) renaming.reset();
  if (!fi || fi->dbnum < 0) {
    LabelIndexManager::Instance().ClearAll();
  } else {
    LabelIndexManager::Instance().ClearDb(fi->dbnum);
  }
}

void OnSwapDbEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t /*subevent*/, void* data) {
  auto* si = static_cast<ValkeyModuleSwapDbInfo*>(data);
  if (si) {
    for (auto& old : removed_series) {
      if (old.db == si->dbnum_first) old.db = si->dbnum_second;
      else if (old.db == si->dbnum_second) old.db = si->dbnum_first;
    }
    LabelIndexManager::Instance().SwapDb(si->dbnum_first, si->dbnum_second);
  }
}

std::array<uint16_t, 16384> g_ts_importing_slots{};

void OnAtomicSlotMigrationEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/, uint64_t subevent, void* data) {
  auto* info = static_cast<ValkeyModuleAtomicSlotMigrationInfo*>(data);
  const bool has_ranges = info && info->slot_ranges && info->num_slot_ranges > 0;
  if (subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_STARTED) {
    if (!has_ranges) return;
    for (uint32_t i = 0; i < info->num_slot_ranges; ++i) {
      int lo = std::max(0, info->slot_ranges[i].start);
      int hi = std::min(static_cast<int>(g_ts_importing_slots.size()) - 1, info->slot_ranges[i].end);
      for (int s = lo; s <= hi; ++s) {
        ++g_ts_importing_slots[static_cast<size_t>(s)];
      }
    }
  } else if (subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_COMPLETED ||
             subevent == VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_ABORTED) {
    if (!has_ranges) {
      g_ts_importing_slots.fill(0);
      return;
    }
    for (uint32_t i = 0; i < info->num_slot_ranges; ++i) {
      int lo = std::max(0, info->slot_ranges[i].start);
      int hi = std::min(static_cast<int>(g_ts_importing_slots.size()) - 1, info->slot_ranges[i].end);
      for (int s = lo; s <= hi; ++s) {
        auto& ref = g_ts_importing_slots[static_cast<size_t>(s)];
        if (ref > 0) --ref;
      }
    }
  }
}

struct CachedTsRmString {
  std::string text;
  ValkeyModuleString* handle = nullptr;

  ValkeyModuleString* Get(const std::string& current) {
    if (!handle || text != current) {
      if (handle) ValkeyModule_FreeString(nullptr, handle);
      text = current;
      handle = ValkeyModule_CreateString(nullptr, text.data(), text.size());
    }
    return handle;
  }
};

CachedTsRmString g_cached_ignore_max_val_diff;

}  // namespace

bool gemini_ts::IsTsSlotImporting(std::string_view key) {
  int slot = ValkeyModule_ClusterKeySlotC(key.data(), key.size());
  return slot >= 0 && slot < static_cast<int>(g_ts_importing_slots.size()) &&
         g_ts_importing_slots[static_cast<size_t>(slot)] > 0;
}

// ModuleTypeSetValue unlinks the old series without a matching keyspace event.
// Detach only links absent from the replacement header.
void gemini_ts::ReconcileReload(ValkeyModuleCtx* ctx, const std::string& name, const TimeSeries& restored) {
  const int db = ValkeyModule_GetSelectedDb(ctx);
  std::erase_if(removed_series, [&](RemovedSeries& old) {
    if (old.db != db || old.name != name) return false;
    DetachUnmatchedLinks(ctx, old, restored);
    return true;
  });
}

extern "C" GEMINI_MODULE_EXPORT int ValkeyModule_OnLoad(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  if (ValkeyModule_Init(ctx, "GeminiTimeSeries", GEMINI_MODULE_VERSION_NUM, VALKEYMODULE_APIVER_1) == VALKEYMODULE_ERR) {
    return VALKEYMODULE_ERR;
  }

  ValkeyModule_SetModuleOptions(ctx, VALKEYMODULE_OPTIONS_HANDLE_IO_ERRORS |
                                         VALKEYMODULE_OPTION_NO_IMPLICIT_SIGNAL_MODIFIED |
                                         VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION);

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "retention-policy", 0, VALKEYMODULE_CONFIG_DEFAULT, 0, 3153600000000LL,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetTsConfig().retention_policy.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetTsConfig().retention_policy.store(static_cast<uint64_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "chunk-size-bytes", kDefaultChunkSizeBytes,
          VALKEYMODULE_CONFIG_DEFAULT | VALKEYMODULE_CONFIG_MEMORY, kMinChunkSizeBytes, kMaxChunkSizeBytes,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetTsConfig().chunk_size_bytes.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            if (val % 8 != 0) return VALKEYMODULE_ERR;
            GetTsConfig().chunk_size_bytes.store(static_cast<uint32_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  static const char* kChunkTypeNames[] = {"compressed", "uncompressed"};
  static const int kChunkTypeVals[] = {static_cast<int>(ChunkEncoding::kCompressed),
                                       static_cast<int>(ChunkEncoding::kUncompressed)};
  if (ValkeyModule_RegisterEnumConfig(
          ctx, "chunk-type", static_cast<int>(ChunkEncoding::kCompressed), VALKEYMODULE_CONFIG_DEFAULT,
          kChunkTypeNames, kChunkTypeVals, 2,
          [](const char*, void*) -> int {
            return static_cast<int>(GetTsConfig().chunk_type.load(std::memory_order_relaxed));
          },
          [](const char*, int val, void*, ValkeyModuleString**) -> int {
            GetTsConfig().chunk_type.store(static_cast<uint8_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  static const char* kDupPolicyNames[] = {"block", "first", "last", "min", "max", "sum"};
  static const int kDupPolicyVals[] = {
      static_cast<int>(DuplicatePolicy::kBlock), static_cast<int>(DuplicatePolicy::kFirst),
      static_cast<int>(DuplicatePolicy::kLast),  static_cast<int>(DuplicatePolicy::kMin),
      static_cast<int>(DuplicatePolicy::kMax),   static_cast<int>(DuplicatePolicy::kSum),
  };
  if (ValkeyModule_RegisterEnumConfig(
          ctx, "duplicate-policy", static_cast<int>(DuplicatePolicy::kBlock), VALKEYMODULE_CONFIG_DEFAULT,
          kDupPolicyNames, kDupPolicyVals, 6,
          [](const char*, void*) -> int {
            return static_cast<int>(GetTsConfig().duplicate_policy.load(std::memory_order_relaxed));
          },
          [](const char*, int val, void*, ValkeyModuleString**) -> int {
            GetTsConfig().duplicate_policy.store(static_cast<uint8_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "ignore-max-time-diff", 0, VALKEYMODULE_CONFIG_DEFAULT, 0, 3153600000000LL,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetTsConfig().ignore_max_time_diff.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetTsConfig().ignore_max_time_diff.store(static_cast<uint64_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterStringConfig(
          ctx, "ignore-max-val-diff", "0", VALKEYMODULE_CONFIG_DEFAULT,
          [](const char*, void*) -> ValkeyModuleString* {
            double v = GetTsConfig().ignore_max_val_diff.load(std::memory_order_relaxed);
            char buf[64];
            int n = std::snprintf(buf, sizeof(buf), "%.17g", v);
            std::string s = (n > 0) ? std::string(buf, static_cast<size_t>(n)) : "0";
            return g_cached_ignore_max_val_diff.Get(s);
          },
          [](const char*, ValkeyModuleString* val, void*, ValkeyModuleString**) -> int {
            double v = 0.0;
            if (ValkeyModule_StringToDouble(val, &v) != VALKEYMODULE_OK || v < 0.0 || v != v) {
              return VALKEYMODULE_ERR;
            }
            GetTsConfig().ignore_max_val_diff.store(v, std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "aof-chunk-bytes", kDefaultAofChunkBytes,
          VALKEYMODULE_CONFIG_DEFAULT | VALKEYMODULE_CONFIG_MEMORY, 4096, 16 * 1024 * 1024,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetTsConfig().aof_chunk_bytes.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetTsConfig().aof_chunk_bytes.store(static_cast<size_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  if (ValkeyModule_LoadConfigs(ctx) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  ValkeyModuleTypeMethods tm = {};
  tm.version = VALKEYMODULE_TYPE_METHOD_VERSION;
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

  TsModuleType = ValkeyModule_CreateDataType(ctx, kTsTypeName, kTsRdbEncVer, &tm);
  if (!TsModuleType) {
    ValkeyModule_Log(ctx, "warning", "Failed to register TimeSeries data type '%s'", kTsTypeName);
    return VALKEYMODULE_ERR;
  }

  if (RegisterTsCommands(ctx) != VALKEYMODULE_OK ||
      ValkeyModule_CreateCommand(ctx, kMigrateOut, ReplayMigrateOut, "write deny-script", 1, 1, 1) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "Failed to register TimeSeries commands");
    return VALKEYMODULE_ERR;
  }

  g_info_query_ctx = ValkeyModule_GetDetachedThreadSafeContext(ctx);

  ValkeyModule_SubscribeToKeyspaceEvents(ctx, VALKEYMODULE_NOTIFY_ALL | VALKEYMODULE_NOTIFY_LOADED,
                                        OnKeyspaceEvent);
  ValkeyModule_RegisterCommandFilter(ctx, OnCommandFilter, VALKEYMODULE_CMDFILTER_NOSELF);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_EventLoop, OnEventLoopEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_ClientChange, OnClientChangeEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_Persistence, OnPersistenceEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_FlushDB, OnFlushDbEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_SwapDB, OnSwapDbEvent);
  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_AtomicSlotMigration, OnAtomicSlotMigrationEvent);

  ValkeyModule_RegisterInfoFunc(ctx, [](ValkeyModuleInfoCtx* ictx, int for_crash_report) {
    const auto& m = GetTsMetrics();
    ServerPersistenceSnapshot persist;
    if (!for_crash_report) {
      persist = QueryServerPersistence();
    }
    const uint64_t rdb_saves =
        persist.has_rdb_saves ? persist.rdb_saves : m.rdb_saves_completed.load(std::memory_order_relaxed);
    const uint64_t aof_rewrites =
        persist.has_aof_rewrites ? persist.aof_rewrites : m.aof_rewrites_completed.load(std::memory_order_relaxed);

    ValkeyModule_InfoAddSection(ictx, "info");
    ValkeyModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
    ValkeyModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
    ValkeyModule_InfoAddFieldCString(ictx, "type", kTsTypeName);
    ValkeyModule_InfoAddFieldLongLong(ictx, "rdb_version", kTsRdbEncVer);
    ValkeyModule_InfoAddFieldCString(ictx, "simd_backend", TsSimdBackendName());
    ValkeyModule_InfoAddFieldULongLong(ictx, "compressed_chunks", TsChunk::LiveCompressedChunks());
    ValkeyModule_InfoAddFieldULongLong(ictx, "uncompressed_chunks", TsChunk::LiveUncompressedChunks());
    ValkeyModule_InfoAddFieldULongLong(ictx, "label_index_estimated_bytes",
                                      LabelIndexManager::Instance().EstimatedBytes());
    ValkeyModule_InfoAddFieldULongLong(ictx, "indexed_series", LabelIndexManager::Instance().TotalSeries());
    ValkeyModule_InfoAddFieldULongLong(ictx, "adds_executed", m.adds_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "madds_executed", m.madds_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "ranges_executed", m.ranges_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "mranges_executed", m.mranges_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "compactions_attempted",
                                      m.compactions_attempted.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "compactions_flushed",
                                      m.compactions_flushed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "compactions_skipped_retention",
                                      m.compactions_skipped_retention.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "compactions_deleted",
                                      m.compactions_deleted.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "loadchunks_executed",
                                      m.loadchunks_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "rdb_loads", m.rdb_loads.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "rdb_saves", rdb_saves);
    ValkeyModule_InfoAddFieldULongLong(ictx, "aof_rewrites", aof_rewrites);
    ValkeyModule_InfoAddFieldULongLong(ictx, "persistence_failures",
                                      m.persistence_failures.load(std::memory_order_relaxed));
    if (!persist.rdb_last_bgsave_status.empty()) {
      ValkeyModule_InfoAddFieldCString(ictx, "rdb_last_bgsave_status", persist.rdb_last_bgsave_status.c_str());
    }
    if (!persist.aof_last_bgrewrite_status.empty()) {
      ValkeyModule_InfoAddFieldCString(ictx, "aof_last_bgrewrite_status", persist.aof_last_bgrewrite_status.c_str());
    }
    if (persist.has_aof_failures) {
      ValkeyModule_InfoAddFieldULongLong(ictx, "aof_rewrites_consecutive_failures",
                                        persist.aof_rewrites_consecutive_failures);
    }
    ValkeyModule_InfoAddFieldULongLong(ictx, "rdb_keys_saved_in_process",
                                      m.rdb_keys_saved_in_process.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "aof_keys_rewritten_in_process",
                                      m.aof_keys_rewritten_in_process.load(std::memory_order_relaxed));
  });

  ValkeyModule_Log(ctx, "notice", "GeminiTimeSeries v%s loaded (type=%s, RDB=v%d, Gorilla DoD/XOR, simd=%s)",
                  GEMINI_MODULE_VERSION_STRING, kTsTypeName, kTsRdbEncVer, TsSimdBackendName());
  return VALKEYMODULE_OK;
}
