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
// Multi-site keys with recovery obligations are stored in `pending_recovery_` and are NEVER
// evicted by unrelated deletions; they are cleared only once the key recovers its folded_gen and
// all required peers. Single-site deleted keys (which have no peers) stay in a bounded 4096 FIFO.
struct DeletedGenInfo {
  uint64_t write_gen = 0;
  uint64_t folded_gen = 0;
  std::set<std::string> required_peers;
  bool require_any_peer = false;

  void MergeFrom(const DeletedGenInfo& o) {
    if (o.write_gen > write_gen) write_gen = o.write_gen;
    if (o.folded_gen > folded_gen) folded_gen = o.folded_gen;
    required_peers.insert(o.required_peers.begin(), o.required_peers.end());
    if (o.require_any_peer) require_any_peer = true;
  }
  void MergeFrom(DeletedGenInfo&& o) {
    if (o.write_gen > write_gen) write_gen = o.write_gen;
    if (o.folded_gen > folded_gen) folded_gen = o.folded_gen;
    if (required_peers.empty()) {
      required_peers = std::move(o.required_peers);
    } else {
      required_peers.merge(o.required_peers);
    }
    if (o.require_any_peer) require_any_peer = true;
  }
  bool HasRecovery() const { return !required_peers.empty() || require_any_peer; }
  bool Empty() const { return write_gen == 0 && folded_gen == 0 && !HasRecovery(); }
  // Estimated heap/node memory footprint for capacity observability.
  size_t EstimatedBytes() const {
    size_t bytes = sizeof(uint64_t) + sizeof(DeletedGenInfo) + 32;  // hash node overhead
    for (const std::string& p : required_peers) {
      bytes += 48 + sizeof(std::string) + (p.capacity() > 15 ? p.capacity() + 1 : 0);
    }
    return bytes;
  }
};

// Process-level state touched mostly from the main thread (recovery maps are mutex-protected for lazyfree).
struct CrdtProcessState {
  static constexpr size_t kMaxSingleSiteRemembered = 4096;
  uint64_t epoch = 0;  // primary epoch: +1 on load and on every replication role change
  HybridClock clock;   // node_hlc

  struct RecoveryStats {
    size_t pending_recovery_entries = 0;
    size_t pending_recovery_bytes = 0;
    size_t single_site_entries = 0;
    uint64_t legacy_evicted_write_gen = 0;
  };

  void RememberGen(uint64_t binding, const DeletedGenInfo& info) {
    if (binding == 0 || info.Empty()) return;
    std::lock_guard<std::mutex> lk(wg_mu_);
    RememberGenLocked(binding, info);
  }

  void RememberWriteGen(uint64_t binding, uint64_t wg) { RememberGen(binding, DeletedGenInfo{wg, 0, {}, false}); }

  // Bulk-merges entries loaded from RDB AUX under a single lock, avoiding per-entry copies.
  void MergeLoadedState(uint64_t legacy_evicted_wg, const std::vector<std::pair<uint64_t, uint64_t>>& single_site,
                        std::vector<std::pair<uint64_t, DeletedGenInfo>>* pending) {
    std::lock_guard<std::mutex> lk(wg_mu_);
    if (legacy_evicted_wg > legacy_evicted_write_gen_) legacy_evicted_write_gen_ = legacy_evicted_wg;
    for (const auto& [binding, wg] : single_site) {
      if (binding != 0 && wg > 0) RememberSingleSiteLocked(binding, wg);
    }
    if (pending && !pending->empty()) {
      pending_recovery_.reserve(pending_recovery_.size() + pending->size());
      for (auto& [binding, info] : *pending) {
        if (binding == 0 || info.Empty()) continue;
        if (info.HasRecovery()) {
          RememberPendingLocked(binding, std::move(info));
        } else if (info.write_gen > 0) {
          RememberSingleSiteLocked(binding, info.write_gen);
        }
      }
    }
  }

  // Per-key lookup across pending multi-site recovery and single-site write_gen cache.
  // Never returns legacy_evicted_write_gen_ as per-key recovery history.
  bool RecallKeyGen(uint64_t binding, DeletedGenInfo* out) {
    if (binding == 0) return false;
    std::lock_guard<std::mutex> lk(wg_mu_);
    auto pit = pending_recovery_.find(binding);
    if (pit != pending_recovery_.end()) {
      if (out) *out = pit->second;
      return true;
    }
    auto sit = single_site_wg_.find(binding);
    if (sit != single_site_wg_.end()) {
      if (out) *out = DeletedGenInfo{sit->second.write_gen, 0, {}, false};
      return true;
    }
    return false;
  }

  void SetPendingRecovery(uint64_t binding, uint64_t wg, const RecoveryObligation& ob) {
    if (binding == 0 || !ob.Active()) return;
    RememberGen(binding, DeletedGenInfo{wg, ob.required_folded_gen, ob.required_peers, ob.require_any_peer});
  }

  // Called once a live key has recovered both folded_gen and all required peers.
  void ClearPendingRecovery(uint64_t binding, uint64_t cur_write_gen = UINT64_MAX) {
    if (binding == 0) return;
    std::lock_guard<std::mutex> lk(wg_mu_);
    auto pit = pending_recovery_.find(binding);
    if (pit == pending_recovery_.end()) return;
    uint64_t rem_wg = pit->second.write_gen;
    size_t entry_bytes = pit->second.EstimatedBytes();
    pending_recovery_bytes_ = pending_recovery_bytes_ >= entry_bytes ? pending_recovery_bytes_ - entry_bytes : 0;
    pending_recovery_.erase(pit);
    if (cur_write_gen < rem_wg && rem_wg > 0) {
      // Preserve higher write_gen floor in single_site_wg_ if cur_write_gen hasn't reached it yet.
      RememberSingleSiteLocked(binding, rem_wg);
    }
  }

  // Write generation floor for local writer allocation.
  // For fresh v4/v5 deployments legacy_evicted_write_gen_ is always 0 (strictly per-key).
  // When upgrading from a pre-release AUX v1-v3 snapshot that already evicted entries,
  // legacy_evicted_write_gen_ preserves the old write_gen floor so rebuilt keys write above folded_gen
  // without treating unrelated live keys as having missing recovery history.
  uint64_t RecallWriteGen(uint64_t binding) {
    std::lock_guard<std::mutex> lk(wg_mu_);
    uint64_t wg = legacy_evicted_write_gen_;
    if (binding == 0) return wg;
    auto pit = pending_recovery_.find(binding);
    if (pit != pending_recovery_.end()) {
      if (pit->second.write_gen > wg) wg = pit->second.write_gen;
      return wg;
    }
    auto sit = single_site_wg_.find(binding);
    if (sit != single_site_wg_.end() && sit->second.write_gen > wg) wg = sit->second.write_gen;
    return wg;
  }

  uint64_t LegacyEvictedWriteGen() const {
    std::lock_guard<std::mutex> lk(wg_mu_);
    return legacy_evicted_write_gen_;
  }

  RecoveryStats GetRecoveryStats() const {
    std::lock_guard<std::mutex> lk(wg_mu_);
    RecoveryStats st;
    st.pending_recovery_entries = pending_recovery_.size();
    st.pending_recovery_bytes =
        pending_recovery_.empty() ? 0 : pending_recovery_bytes_ + pending_recovery_.bucket_count() * sizeof(void*);
    st.single_site_entries = single_site_wg_.size();
    st.legacy_evicted_write_gen = legacy_evicted_write_gen_;
    return st;
  }

  void SnapshotRememberedGens(uint64_t* legacy_evicted_wg_out,
                              std::vector<std::pair<uint64_t, uint64_t>>* single_site_out,
                              std::vector<std::pair<uint64_t, DeletedGenInfo>>* pending_out) {
    std::lock_guard<std::mutex> lk(wg_mu_);
    if (legacy_evicted_wg_out) *legacy_evicted_wg_out = legacy_evicted_write_gen_;
    single_site_out->clear();
    single_site_out->reserve(single_site_order_.size());
    for (uint64_t b : single_site_order_) {
      auto it = single_site_wg_.find(b);
      if (it != single_site_wg_.end()) single_site_out->emplace_back(b, it->second.write_gen);
    }
    pending_out->clear();
    pending_out->reserve(pending_recovery_.size());
    for (const auto& [b, info] : pending_recovery_) pending_out->emplace_back(b, info);
  }

  void ClearRememberedGens() {
    std::lock_guard<std::mutex> lk(wg_mu_);
    single_site_wg_.clear();
    single_site_order_.clear();
    pending_recovery_.clear();
    pending_recovery_bytes_ = 0;
    legacy_evicted_write_gen_ = 0;
  }

 private:
  struct SingleSiteEntry {
    uint64_t write_gen = 0;
    std::list<uint64_t>::iterator order_it;
  };

  void RememberPendingLocked(uint64_t binding, DeletedGenInfo&& info) {
    auto [it, inserted] = pending_recovery_.emplace(binding, DeletedGenInfo{});
    if (!inserted) {
      size_t old_bytes = it->second.EstimatedBytes();
      pending_recovery_bytes_ = pending_recovery_bytes_ >= old_bytes ? pending_recovery_bytes_ - old_bytes : 0;
    }
    it->second.MergeFrom(std::move(info));
    // Fold any prior single-site write_gen into the non-evictable multi-site record.
    auto sit = single_site_wg_.find(binding);
    if (sit != single_site_wg_.end()) {
      if (sit->second.write_gen > it->second.write_gen) it->second.write_gen = sit->second.write_gen;
      single_site_order_.erase(sit->second.order_it);
      single_site_wg_.erase(sit);
    }
    pending_recovery_bytes_ += it->second.EstimatedBytes();
  }

  void RememberSingleSiteLocked(uint64_t binding, uint64_t wg) {
    // If a multi-site pending record already exists for this binding, merge write_gen into it.
    auto pit = pending_recovery_.find(binding);
    if (pit != pending_recovery_.end()) {
      if (wg > pit->second.write_gen) pit->second.write_gen = wg;
      return;
    }
    if (wg == 0) return;
    auto sit = single_site_wg_.find(binding);
    if (sit != single_site_wg_.end()) {
      if (wg > sit->second.write_gen) sit->second.write_gen = wg;
      return;
    }
    if (single_site_wg_.size() >= kMaxSingleSiteRemembered && !single_site_order_.empty()) {
      uint64_t oldest = single_site_order_.front();
      single_site_order_.pop_front();
      single_site_wg_.erase(oldest);
    }
    single_site_order_.push_back(binding);
    single_site_wg_.emplace(binding, SingleSiteEntry{wg, std::prev(single_site_order_.end())});
  }

  void RememberGenLocked(uint64_t binding, const DeletedGenInfo& info) {
    if (info.HasRecovery()) {
      DeletedGenInfo copy = info;
      RememberPendingLocked(binding, std::move(copy));
      return;
    }
    RememberSingleSiteLocked(binding, info.write_gen);
  }

  mutable std::mutex wg_mu_;
  std::unordered_map<uint64_t, SingleSiteEntry> single_site_wg_;
  std::list<uint64_t> single_site_order_;
  std::unordered_map<uint64_t, DeletedGenInfo> pending_recovery_;
  size_t pending_recovery_bytes_ = 0;
  uint64_t legacy_evicted_write_gen_ = 0;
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
