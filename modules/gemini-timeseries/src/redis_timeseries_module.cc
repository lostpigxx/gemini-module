extern "C" {
#include "redismodule.h"
}

#include "gemini_version.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <optional>
#include <unordered_set>
#include <string>
#include <string_view>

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

template <typename Func>
void WithSeries(RedisModuleCtx* ctx, const std::string& name, Func fn) {
  auto* str = RedisModule_CreateString(ctx, name.data(), name.size());
  auto* key = RedisModule_OpenKey(ctx, str, REDISMODULE_READ | REDISMODULE_OPEN_KEY_NOEFFECTS);
  if (key && RedisModule_ModuleTypeGetType(key) == TsModuleType) {
    fn(*static_cast<TimeSeries*>(RedisModule_ModuleTypeGetValue(key)));
  }
  if (key) RedisModule_CloseKey(key);
  RedisModule_FreeString(ctx, str);
}

void UpdatePeers(RedisModuleCtx* ctx, const RemovedSeries& old, const std::string* replacement) {
  if (!old.source.empty()) {
    WithSeries(ctx, old.source, [&](TimeSeries& src) {
      if (replacement && *replacement != old.source) {
        if (auto* rule = src.FindRuleToMutable(old.name)) rule->dest_key = *replacement;
      } else {
        src.DeleteRule(old.name);
      }
    });
  }
  for (const auto& dest : old.destinations) {
    WithSeries(ctx, dest, [&](TimeSeries& dst) {
      if (dst.SourceKey() != old.name) return;
      if (replacement && *replacement != dest) dst.SetSourceKey(*replacement);
      else dst.ClearSourceKey();
    });
  }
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

  std::erase_if(removed_series, [&](RemovedSeries& old) {
    if (old.db != dbid) return false;
    if (std::strcmp(event, "rename_from") == 0 && old.name == kname) {
      renaming = std::move(old);
    } else {
      UpdatePeers(ctx, old, nullptr);
    }
    return true;
  });
  if (std::strcmp(event, "rename_to") == 0 && renaming) {
    if (renaming->db == dbid) UpdatePeers(ctx, *renaming, &kname);
    renaming.reset();
  }
  if (std::strcmp(event, "rename_from") == 0 || std::strcmp(event, "move_from") == 0) {
    LabelIndexManager::Instance().GetDb(dbid).Remove(kname);
  } else if (std::strcmp(event, "rename_to") == 0 || std::strcmp(event, "move_to") == 0 ||
             std::strcmp(event, "loaded") == 0 || std::strcmp(event, "restore") == 0 ||
             std::strcmp(event, "copy_to") == 0) {
    WithSeries(ctx, kname, [&](TimeSeries& ts) {
      if (std::strcmp(event, "rename_to") == 0) {
        // The target may itself have been the other endpoint.
        ts.DeleteRule(kname);
        if (ts.SourceKey() == kname) ts.ClearSourceKey();
      } else if (std::strcmp(event, "move_to") == 0) {
        ts.ClearSourceKey();
        ts.MutableRules().clear();
      }
      LabelIndexManager::Instance().GetDb(dbid).Upsert(kname, ts.Labels());
    });
  }
  return REDISMODULE_OK;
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
    if (old.source == restored.SourceKey()) old.source.clear();
    std::unordered_set<std::string_view> live;
    for (const auto& rule : restored.Rules()) live.emplace(rule.dest_key);
    std::erase_if(old.destinations, [&](const auto& dst) { return live.contains(dst); });
    UpdatePeers(ctx, old, nullptr);
    return true;
  });
}

extern "C" int RedisModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** /*argv*/, int /*argc*/) {
  if (RedisModule_Init(ctx, "GeminiTimeSeries", GEMINI_MODULE_VERSION_NUM, REDISMODULE_APIVER_1) == REDISMODULE_ERR) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_SetModuleOptions) {
    RedisModule_SetModuleOptions(ctx, REDISMODULE_OPTIONS_HANDLE_IO_ERRORS);
  }

  if (RedisModule_RegisterNumericConfig && RedisModule_RegisterStringConfig &&
      RedisModule_RegisterEnumConfig && RedisModule_LoadConfigs) {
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

  if (RegisterTsCommands(ctx) != REDISMODULE_OK) {
    RedisModule_Log(ctx, "warning", "Failed to register TimeSeries commands");
    return REDISMODULE_ERR;
  }

  if (RedisModule_SubscribeToKeyspaceEvents) {
    RedisModule_SubscribeToKeyspaceEvents(ctx, REDISMODULE_NOTIFY_ALL | REDISMODULE_NOTIFY_LOADED,
                                         OnKeyspaceEvent);
  }
  if (RedisModule_SubscribeToServerEvent) {
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_FlushDB, OnFlushDbEvent);
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_SwapDB, OnSwapDbEvent);
  }

  if (RedisModule_RegisterInfoFunc) {
    RedisModule_RegisterInfoFunc(ctx, [](RedisModuleInfoCtx* ictx, int /*for_crash_report*/) {
      const auto& m = GetTsMetrics();
      RedisModule_InfoAddSection(ictx, "info");
      RedisModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
      RedisModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
      RedisModule_InfoAddFieldCString(ictx, "type", kTsTypeName);
      RedisModule_InfoAddFieldLongLong(ictx, "rdb_version", kTsRdbEncVer);
      RedisModule_InfoAddFieldCString(ictx, "simd_backend", TsSimdBackendName());
      RedisModule_InfoAddFieldULongLong(ictx, "label_index_estimated_bytes",
                                       LabelIndexManager::Instance().EstimatedBytes());
      RedisModule_InfoAddFieldULongLong(ictx, "indexed_series", LabelIndexManager::Instance().TotalSeries());
      RedisModule_InfoAddFieldULongLong(ictx, "adds_executed", m.adds_executed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "madds_executed", m.madds_executed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "ranges_executed", m.ranges_executed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "mranges_executed", m.mranges_executed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "compactions_flushed",
                                        m.compactions_flushed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "loadchunks_executed",
                                        m.loadchunks_executed.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "rdb_loads", m.rdb_loads.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "rdb_saves", m.rdb_saves.load(std::memory_order_relaxed));
      RedisModule_InfoAddFieldULongLong(ictx, "aof_rewrites", m.aof_rewrites.load(std::memory_order_relaxed));
    });
  }

  RedisModule_Log(ctx, "notice", "GeminiTimeSeries v%s loaded (type=%s, RDB=v%d, Gorilla DoD/XOR, simd=%s)",
                  GEMINI_MODULE_VERSION_STRING, kTsTypeName, kTsRdbEncVer, TsSimdBackendName());
  return REDISMODULE_OK;
}

extern "C" int ValkeyModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return RedisModule_OnLoad(ctx, argv, argc);
}
