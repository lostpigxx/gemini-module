#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _TS_TYPE_API_DEFINED
#endif
extern "C" {
#include "valkeymodule.h"
}
#ifdef _TS_TYPE_API_DEFINED
#undef VALKEYMODULE_API
#undef _TS_TYPE_API_DEFINED
#endif

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "ts_types.h"

namespace gemini_ts {

struct TsModuleConfig {
  std::atomic<uint64_t> retention_policy{kDefaultRetentionMs};
  std::atomic<uint32_t> chunk_size_bytes{kDefaultChunkSizeBytes};
  std::atomic<uint8_t> chunk_type{static_cast<uint8_t>(ChunkEncoding::kCompressed)};
  std::atomic<uint8_t> duplicate_policy{static_cast<uint8_t>(DuplicatePolicy::kBlock)};
  std::atomic<uint64_t> ignore_max_time_diff{0};
  std::atomic<double> ignore_max_val_diff{0.0};
  std::atomic<size_t> aof_chunk_bytes{kDefaultAofChunkBytes};
};

struct TsModuleMetrics {
  std::atomic<uint64_t> adds_executed{0};
  std::atomic<uint64_t> madds_executed{0};
  std::atomic<uint64_t> ranges_executed{0};
  std::atomic<uint64_t> mranges_executed{0};
  std::atomic<uint64_t> compactions_attempted{0};
  std::atomic<uint64_t> compactions_flushed{0};
  std::atomic<uint64_t> compactions_skipped_retention{0};
  std::atomic<uint64_t> compactions_deleted{0};
  std::atomic<uint64_t> loadchunks_executed{0};
  std::atomic<uint64_t> rdb_loads{0};
  std::atomic<uint64_t> rdb_saves_completed{0};
  std::atomic<uint64_t> aof_rewrites_completed{0};
  std::atomic<uint64_t> persistence_failures{0};
  std::atomic<uint64_t> rdb_keys_saved_in_process{0};
  std::atomic<uint64_t> aof_keys_rewritten_in_process{0};
};

extern ValkeyModuleType* TsModuleType;

TsModuleConfig& GetTsConfig();
TsModuleMetrics& GetTsMetrics();

void RdbSaveTimeSeries(ValkeyModuleIO* rdb, void* value);
void* RdbLoadTimeSeries(ValkeyModuleIO* rdb, int encver);
void AofRewriteTimeSeries(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value);
void FreeTimeSeries(void* value);
size_t TimeSeriesMemUsage2(ValkeyModuleKeyOptCtx* ctx, const void* value, size_t sample_size);
void DigestTimeSeries(ValkeyModuleDigest* digest, void* value);
void* CopyTimeSeries2(ValkeyModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortTimeSeries2(ValkeyModuleKeyOptCtx* ctx, const void* value);
// unlink2 runs on the main thread before the keyspace event, with no ValkeyModuleCtx.
// Keep names only: the value may already be gone by the time we can open peers.
struct RemovedSeries {
  int db;
  std::string name;
  std::optional<std::string> source;
  std::vector<std::string> destinations;
};
extern std::vector<RemovedSeries> removed_series;
class TimeSeries;
void ReconcileReload(ValkeyModuleCtx* ctx, const std::string& name, const TimeSeries& restored);

void UnlinkTimeSeries2(ValkeyModuleKeyOptCtx* ctx, const void* value);
int DefragTimeSeries(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* key, void** value);

}  // namespace gemini_ts
