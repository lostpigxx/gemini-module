extern "C" {
#include "redismodule.h"
}

#include <cctype>
#include <cstring>
#include <string>

#include "ts_commands.h"
#include "ts_label_index.h"
#include "ts_series.h"
#include "ts_simd.h"
#include "ts_type.h"

using namespace gemini_ts;

namespace {

int OnKeyspaceEvent(RedisModuleCtx* ctx, int /*type*/, const char* event, RedisModuleString* key) {
  if (!event || !key) return REDISMODULE_OK;
  int dbid = RedisModule_GetSelectedDb(ctx);
  size_t klen = 0;
  const char* kptr = RedisModule_StringPtrLen(key, &klen);
  std::string kname(kptr, klen);

  if (std::strcmp(event, "rename_from") == 0 || std::strcmp(event, "move_from") == 0) {
    LabelIndexManager::Instance().GetDb(dbid).Remove(kname);
  } else if (std::strcmp(event, "rename_to") == 0 || std::strcmp(event, "move_to") == 0 ||
             std::strcmp(event, "restore") == 0 || std::strcmp(event, "copy_to") == 0) {
    RedisModuleKey* rk = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, key, REDISMODULE_READ));
    if (RedisModule_KeyType(rk) != REDISMODULE_KEYTYPE_EMPTY &&
        RedisModule_ModuleTypeGetType(rk) == TsModuleType) {
      const auto* ts = static_cast<const TimeSeries*>(RedisModule_ModuleTypeGetValue(rk));
      LabelIndexManager::Instance().GetDb(dbid).Upsert(kname, ts->Labels());
    }
    RedisModule_CloseKey(rk);
  }
  return REDISMODULE_OK;
}

void OnFlushDbEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t subevent, void* data) {
  if (subevent != REDISMODULE_SUBEVENT_FLUSHDB_START) return;
  auto* fi = static_cast<RedisModuleFlushInfo*>(data);
  if (!fi || fi->dbnum < 0) {
    LabelIndexManager::Instance().ClearAll();
  } else {
    LabelIndexManager::Instance().ClearDb(fi->dbnum);
  }
}

void OnSwapDbEvent(RedisModuleCtx* /*ctx*/, RedisModuleEvent /*eid*/, uint64_t /*subevent*/, void* data) {
  auto* si = static_cast<RedisModuleSwapDbInfo*>(data);
  if (si) {
    LabelIndexManager::Instance().SwapDb(si->dbnum_first, si->dbnum_second);
  }
}

bool StrEqCase(const char* a, const char* b) {
  while (*a && *b) {
    if (std::tolower(static_cast<unsigned char>(*a)) != std::tolower(static_cast<unsigned char>(*b))) {
      return false;
    }
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

}  // namespace

extern "C" int RedisModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** /*argv*/, int /*argc*/) {
  if (RedisModule_Init(ctx, "GeminiTimeSeries", 1, REDISMODULE_APIVER_1) == REDISMODULE_ERR) {
    return REDISMODULE_ERR;
  }

  if (RedisModule_SetModuleOptions) {
    RedisModule_SetModuleOptions(ctx, REDISMODULE_OPTIONS_HANDLE_IO_ERRORS);
  }

  if (RedisModule_RegisterNumericConfig && RedisModule_RegisterStringConfig && RedisModule_LoadConfigs) {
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

    if (RedisModule_RegisterStringConfig(
            ctx, "chunk-type", "compressed", REDISMODULE_CONFIG_DEFAULT,
            [](const char*, void*) -> RedisModuleString* {
              auto enc = static_cast<ChunkEncoding>(GetTsConfig().chunk_type.load(std::memory_order_relaxed));
              return RedisModule_CreateString(nullptr, ChunkEncodingName(enc), std::strlen(ChunkEncodingName(enc)));
            },
            [](const char*, RedisModuleString* val, void*, RedisModuleString**) -> int {
              const char* s = RedisModule_StringPtrLen(val, nullptr);
              if (StrEqCase(s, "compressed")) {
                GetTsConfig().chunk_type.store(static_cast<uint8_t>(ChunkEncoding::kCompressed),
                                               std::memory_order_relaxed);
                return REDISMODULE_OK;
              }
              if (StrEqCase(s, "uncompressed")) {
                GetTsConfig().chunk_type.store(static_cast<uint8_t>(ChunkEncoding::kUncompressed),
                                               std::memory_order_relaxed);
                return REDISMODULE_OK;
              }
              return REDISMODULE_ERR;
            },
            nullptr, nullptr) != REDISMODULE_OK) {
      return REDISMODULE_ERR;
    }

    if (RedisModule_RegisterStringConfig(
            ctx, "duplicate-policy", "block", REDISMODULE_CONFIG_DEFAULT,
            [](const char*, void*) -> RedisModuleString* {
              auto dp = static_cast<DuplicatePolicy>(GetTsConfig().duplicate_policy.load(std::memory_order_relaxed));
              const char* name = DuplicatePolicyName(dp);
              return RedisModule_CreateString(nullptr, name, std::strlen(name));
            },
            [](const char*, RedisModuleString* val, void*, RedisModuleString**) -> int {
              const char* s = RedisModule_StringPtrLen(val, nullptr);
              DuplicatePolicy dp = DuplicatePolicy::kBlock;
              if (StrEqCase(s, "block")) dp = DuplicatePolicy::kBlock;
              else if (StrEqCase(s, "first")) dp = DuplicatePolicy::kFirst;
              else if (StrEqCase(s, "last")) dp = DuplicatePolicy::kLast;
              else if (StrEqCase(s, "min")) dp = DuplicatePolicy::kMin;
              else if (StrEqCase(s, "max")) dp = DuplicatePolicy::kMax;
              else if (StrEqCase(s, "sum")) dp = DuplicatePolicy::kSum;
              else return REDISMODULE_ERR;
              GetTsConfig().duplicate_policy.store(static_cast<uint8_t>(dp), std::memory_order_relaxed);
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
              std::string s = (v == 0.0) ? "0" : std::to_string(v);
              return RedisModule_CreateString(nullptr, s.data(), s.size());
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
    RedisModule_SubscribeToKeyspaceEvents(ctx, REDISMODULE_NOTIFY_GENERIC, OnKeyspaceEvent);
  }
  if (RedisModule_SubscribeToServerEvent) {
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_FlushDB, OnFlushDbEvent);
    RedisModule_SubscribeToServerEvent(ctx, RedisModuleEvent_SwapDB, OnSwapDbEvent);
  }

  if (RedisModule_RegisterInfoFunc) {
    RedisModule_RegisterInfoFunc(ctx, [](RedisModuleInfoCtx* ictx, int /*for_crash_report*/) {
      const auto& m = GetTsMetrics();
      RedisModule_InfoAddSection(ictx, "info");
      RedisModule_InfoAddFieldCString(ictx, "type", kTsTypeName);
      RedisModule_InfoAddFieldLongLong(ictx, "rdb_version", kTsRdbEncVer);
      RedisModule_InfoAddFieldCString(ictx, "simd_backend", TsSimdBackendName());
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

  RedisModule_Log(ctx, "notice", "GeminiTimeSeries loaded (type=%s, RDB=v%d, Gorilla DoD/XOR, simd=%s)",
                  kTsTypeName, kTsRdbEncVer, TsSimdBackendName());
  return REDISMODULE_OK;
}

extern "C" int ValkeyModule_OnLoad(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return RedisModule_OnLoad(ctx, argv, argc);
}
