#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#endif
extern "C" {
#include "redismodule.h"
}

#include "crdt_hlc.h"
#include "crdt_object.h"
#include "crdt_types.h"

namespace gemini_crdt {

inline constexpr const char* kCrdtTypeName = "GmCRDT---";
inline constexpr int kCrdtRdbEncVer = 2;
inline constexpr long long kDefaultMaxClockDriftMs = 5000;
inline constexpr long long kDefaultMaxTombstones = 10000;
inline constexpr long long kMaxTombstonesConfigLimit = 10000000;
inline constexpr long long kDefaultWriterCompactThreshold = 256;
inline constexpr long long kMaxWriterCompactThreshold = 65536;

extern RedisModuleType* CrdtModuleType;

struct CrdtModuleConfig {
  std::string site_id;  // immutable after load; empty = not configured
  std::atomic<uint64_t> max_clock_drift_ms{static_cast<uint64_t>(kDefaultMaxClockDriftMs)};
  std::atomic<bool> auto_gc{true};
  std::atomic<uint64_t> max_tombstones{static_cast<uint64_t>(kDefaultMaxTombstones)};
  std::atomic<uint64_t> writer_compact_threshold{static_cast<uint64_t>(kDefaultWriterCompactThreshold)};
};

// Remembered generation & peer-membership metadata for a deleted key (persisted via RDB AUX).
struct DeletedGenInfo {
  uint64_t write_gen = 0;
  uint64_t folded_gen = 0;
  bool had_peers = false;

  void MergeFrom(const DeletedGenInfo& o) {
    if (o.write_gen > write_gen) write_gen = o.write_gen;
    if (o.folded_gen > folded_gen) folded_gen = o.folded_gen;
    if (o.had_peers) had_peers = true;
  }
  bool Empty() const { return write_gen == 0 && folded_gen == 0 && !had_peers; }
};

// Process-level state touched mostly from the main thread (gen cache is mutex-protected for lazyfree).
struct CrdtProcessState {
  static constexpr size_t kMaxRememberedWriteGens = 4096;
  uint64_t epoch = 0;  // primary epoch: +1 on load and on every replication role change
  HybridClock clock;   // node_hlc

  void RememberGen(uint64_t binding, const DeletedGenInfo& info) {
    if (binding == 0 || (info.write_gen == 0 && info.folded_gen == 0)) return;
    std::lock_guard<std::mutex> lk(wg_mu_);
    auto it = remembered_gen_.find(binding);
    if (it != remembered_gen_.end()) {
      it->second.MergeFrom(info);
      return;
    }
    if (remembered_gen_.size() >= kMaxRememberedWriteGens && !remembered_order_.empty()) {
      uint64_t oldest = remembered_order_.front();
      remembered_order_.pop_front();
      auto oit = remembered_gen_.find(oldest);
      if (oit != remembered_gen_.end()) {
        // Evicted entries raise the node-wide monotonic floor so a deleted key never regresses below
        // its folded generation even after > 4096 unrelated key deletions.
        evicted_gen_.MergeFrom(oit->second);
        remembered_gen_.erase(oit);
      }
    }
    remembered_gen_.emplace(binding, info);
    remembered_order_.push_back(binding);
  }

  void RememberWriteGen(uint64_t binding, uint64_t wg) {
    RememberGen(binding, DeletedGenInfo{wg, 0, false});
  }

  void MergeEvictedFloor(const DeletedGenInfo& info) {
    std::lock_guard<std::mutex> lk(wg_mu_);
    evicted_gen_.MergeFrom(info);
  }

  DeletedGenInfo RecallGen(uint64_t binding) {
    std::lock_guard<std::mutex> lk(wg_mu_);
    DeletedGenInfo out = evicted_gen_;
    if (binding != 0) {
      auto it = remembered_gen_.find(binding);
      if (it != remembered_gen_.end()) out.MergeFrom(it->second);
    }
    return out;
  }

  uint64_t RecallWriteGen(uint64_t binding) { return RecallGen(binding).write_gen; }

  void SnapshotRememberedGens(DeletedGenInfo* evicted_out,
                              std::vector<std::pair<uint64_t, DeletedGenInfo>>* entries_out) {
    std::lock_guard<std::mutex> lk(wg_mu_);
    *evicted_out = evicted_gen_;
    entries_out->clear();
    entries_out->reserve(remembered_order_.size());
    for (uint64_t b : remembered_order_) {
      auto it = remembered_gen_.find(b);
      if (it != remembered_gen_.end()) entries_out->emplace_back(b, it->second);
    }
  }

  void ClearRememberedGens() {
    std::lock_guard<std::mutex> lk(wg_mu_);
    evicted_gen_ = DeletedGenInfo{};
    remembered_gen_.clear();
    remembered_order_.clear();
  }

 private:
  std::mutex wg_mu_;
  DeletedGenInfo evicted_gen_;
  std::unordered_map<uint64_t, DeletedGenInfo> remembered_gen_;
  std::deque<uint64_t> remembered_order_;
};

struct CrdtModuleMetrics {
  std::atomic<uint64_t> writers_created{0};
  std::atomic<uint64_t> local_events{0};
  std::atomic<uint64_t> merges{0};
  std::atomic<uint64_t> merges_changed{0};
  std::atomic<uint64_t> stale_base_rejections{0};
  std::atomic<uint64_t> invalid_delta_rejections{0};
  std::atomic<uint64_t> key_binding_rejections{0};
  std::atomic<uint64_t> writer_limit_rejections{0};
  std::atomic<uint64_t> deltas_served{0};
  std::atomic<uint64_t> full_deltas_served{0};
  std::atomic<uint64_t> tombstones_collected{0};
  std::atomic<uint64_t> tombstone_cap_compactions{0};
  std::atomic<uint64_t> writers_reclaimed{0};
  std::atomic<uint64_t> writer_compactions{0};
  std::atomic<uint64_t> clock_drift_clamps{0};
  std::atomic<uint64_t> dot_conflicts{0};
  std::atomic<uint64_t> loadchunks_executed{0};
  std::atomic<uint64_t> loadchunk_incomplete_keys{0};
  std::atomic<uint64_t> rdb_loads{0};
  std::atomic<uint64_t> rdb_saves{0};
  std::atomic<uint64_t> aof_rewrites{0};
};

CrdtModuleConfig& GetCrdtConfig();
CrdtProcessState& GetCrdtProcessState();
CrdtModuleMetrics& GetCrdtMetrics();

CrdtObject* NewCrdtObject(CrdtType type);
// Destroys a CrdtObject without recording remembered write_gen (use for error/discard paths).
void DestroyCrdtObject(CrdtObject* obj);

void* RdbLoadCrdt(RedisModuleIO* rdb, int encver);
void RdbSaveCrdt(RedisModuleIO* rdb, void* value);
void AuxSaveCrdt2(RedisModuleIO* rdb, int when);
int AuxLoadCrdt(RedisModuleIO* rdb, int encver, int when);
void AofRewriteCrdt(RedisModuleIO* aof, RedisModuleString* key, void* value);
void FreeCrdt(void* value);
void UnlinkCrdt2(RedisModuleKeyOptCtx* ctx, const void* value);
size_t CrdtMemUsage2(RedisModuleKeyOptCtx* ctx, const void* value, size_t sample_size);
void DigestCrdt(RedisModuleDigest* md, void* value);
void* CopyCrdt2(RedisModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortCrdt2(RedisModuleKeyOptCtx* ctx, const void* value);
int DefragCrdt(RedisModuleDefragCtx* ctx, RedisModuleString* key, void** value);

}  // namespace gemini_crdt
