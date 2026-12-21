#pragma once

#include <atomic>
#include <cstdint>
#include <list>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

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
// `required_peers` and `folded_gen` are strictly per-key; only `evicted_write_gen_` is elevated
// node-wide on cache eviction so unrelated brand-new keys never inherit another key's deletion state.
struct DeletedGenInfo {
  uint64_t write_gen = 0;
  uint64_t folded_gen = 0;
  std::set<std::string> required_peers;

  void MergeFrom(const DeletedGenInfo& o) {
    if (o.write_gen > write_gen) write_gen = o.write_gen;
    if (o.folded_gen > folded_gen) folded_gen = o.folded_gen;
    required_peers.insert(o.required_peers.begin(), o.required_peers.end());
  }
  bool Empty() const { return write_gen == 0 && folded_gen == 0 && required_peers.empty(); }
};

// Process-level state touched mostly from the main thread (gen cache is mutex-protected for lazyfree).
struct CrdtProcessState {
  static constexpr size_t kMaxRememberedWriteGens = 4096;
  uint64_t epoch = 0;  // primary epoch: +1 on load and on every replication role change
  HybridClock clock;   // node_hlc

  void RememberGen(uint64_t binding, const DeletedGenInfo& info) {
    if (binding == 0 || info.Empty()) return;
    std::lock_guard<std::mutex> lk(wg_mu_);
    auto it = remembered_gen_.find(binding);
    if (it != remembered_gen_.end()) {
      it->second.info.MergeFrom(info);
      return;
    }
    if (remembered_gen_.size() >= kMaxRememberedWriteGens && !remembered_order_.empty()) {
      uint64_t oldest = remembered_order_.front();
      remembered_order_.pop_front();
      auto oit = remembered_gen_.find(oldest);
      if (oit != remembered_gen_.end()) {
        // Evicted entries raise ONLY the node-wide monotonic write_gen floor so a deleted key
        // never regresses below its folded generation after > 4096 unrelated deletions, without
        // leaking per-key folded_gen / required_peers onto unrelated brand-new keys.
        if (oit->second.info.write_gen > evicted_write_gen_) evicted_write_gen_ = oit->second.info.write_gen;
        remembered_gen_.erase(oit);
      }
    }
    remembered_order_.push_back(binding);
    auto order_it = std::prev(remembered_order_.end());
    remembered_gen_.emplace(binding, RememberedEntry{info, order_it});
  }

  void RememberWriteGen(uint64_t binding, uint64_t wg) {
    RememberGen(binding, DeletedGenInfo{wg, 0, {}});
  }

  void MergeEvictedWriteGen(uint64_t wg) {
    std::lock_guard<std::mutex> lk(wg_mu_);
    if (wg > evicted_write_gen_) evicted_write_gen_ = wg;
  }

  // Exact per-key lookup in deleted-key cache (does NOT inherit evicted_write_gen_).
  bool RecallKeyGen(uint64_t binding, DeletedGenInfo* out) {
    if (binding == 0) return false;
    std::lock_guard<std::mutex> lk(wg_mu_);
    auto it = remembered_gen_.find(binding);
    if (it == remembered_gen_.end()) return false;
    if (out) *out = it->second.info;
    return true;
  }

  // Active recovery obligation for a LIVE key in the keyspace (never evicted by unrelated deletions).
  bool RecallActiveRecovery(uint64_t binding, RecoveryObligation* out) {
    if (binding == 0) return false;
    std::lock_guard<std::mutex> lk(wg_mu_);
    auto it = active_recovery_.find(binding);
    if (it == active_recovery_.end()) return false;
    if (out) *out = it->second;
    return true;
  }

  void SetActiveRecovery(uint64_t binding, const RecoveryObligation& ob) {
    if (binding == 0 || !ob.Active()) return;
    std::lock_guard<std::mutex> lk(wg_mu_);
    active_recovery_[binding].MergeFrom(ob.required_folded_gen, ob.required_peers);
  }

  bool TakeActiveRecovery(uint64_t binding, RecoveryObligation* out) {
    if (binding == 0) return false;
    std::lock_guard<std::mutex> lk(wg_mu_);
    auto it = active_recovery_.find(binding);
    if (it == active_recovery_.end()) return false;
    if (out) *out = std::move(it->second);
    active_recovery_.erase(it);
    return true;
  }

  void ClearActiveRecovery(uint64_t binding, uint64_t cur_write_gen = UINT64_MAX) {
    if (binding == 0) return;
    std::lock_guard<std::mutex> lk(wg_mu_);
    active_recovery_.erase(binding);
    auto it = remembered_gen_.find(binding);
    if (it != remembered_gen_.end()) {
      it->second.info.folded_gen = 0;
      it->second.info.required_peers.clear();
      if (cur_write_gen >= it->second.info.write_gen) {
        remembered_order_.erase(it->second.order_it);
        remembered_gen_.erase(it);
      }
    }
  }

  // Write-gen floor (includes node-wide evicted_write_gen_).
  uint64_t RecallWriteGen(uint64_t binding) {
    std::lock_guard<std::mutex> lk(wg_mu_);
    uint64_t wg = evicted_write_gen_;
    if (binding != 0) {
      auto it = remembered_gen_.find(binding);
      if (it != remembered_gen_.end() && it->second.info.write_gen > wg) wg = it->second.info.write_gen;
    }
    return wg;
  }

  void SnapshotRememberedGens(uint64_t* evicted_wg_out,
                              std::vector<std::pair<uint64_t, DeletedGenInfo>>* entries_out,
                              std::vector<std::pair<uint64_t, RecoveryObligation>>* active_out = nullptr) {
    std::lock_guard<std::mutex> lk(wg_mu_);
    *evicted_wg_out = evicted_write_gen_;
    entries_out->clear();
    entries_out->reserve(remembered_order_.size());
    for (uint64_t b : remembered_order_) {
      auto it = remembered_gen_.find(b);
      if (it != remembered_gen_.end()) entries_out->emplace_back(b, it->second.info);
    }
    if (active_out) {
      active_out->clear();
      active_out->reserve(active_recovery_.size());
      for (const auto& [b, ob] : active_recovery_) active_out->emplace_back(b, ob);
    }
  }

  void ClearRememberedGens() {
    std::lock_guard<std::mutex> lk(wg_mu_);
    evicted_write_gen_ = 0;
    remembered_gen_.clear();
    remembered_order_.clear();
    active_recovery_.clear();
  }

 private:
  struct RememberedEntry {
    DeletedGenInfo info;
    std::list<uint64_t>::iterator order_it;
  };
  std::mutex wg_mu_;
  uint64_t evicted_write_gen_ = 0;
  std::unordered_map<uint64_t, RememberedEntry> remembered_gen_;
  std::list<uint64_t> remembered_order_;
  std::unordered_map<uint64_t, RecoveryObligation> active_recovery_;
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
