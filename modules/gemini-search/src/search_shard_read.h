#pragma once

#include "cluster_topology.h"
#include "search_internal.h"

#include <bitset>
#include <memory>
#include <shared_mutex>
#include <utility>

inline std::bitset<16384> BuildAssignedSlotMask(const std::vector<std::pair<uint16_t, uint16_t>>& assigned_slots) {
  std::bitset<16384> mask;
  for (const auto& [lo, hi] : assigned_slots) {
    uint16_t end = std::min<uint16_t>(hi, 16383);
    for (uint16_t s = lo; s <= end; ++s) mask.set(s);
  }
  gemini_search::ClusterManager::Instance().MergeLocalLegacyImportingSlots(mask);
  return mask;
}

template <class T, class DocId>
inline void FilterAssignedSlots(std::vector<T>& rows, const std::vector<std::pair<uint16_t, uint16_t>>& slots,
                                DocId id) {
  if (slots.empty() || rows.empty()) return;
  auto& cluster = gemini_search::ClusterManager::Instance();
  if (rows.size() <= 256 || slots.size() <= 8) {
    std::erase_if(rows, [&](const T& r) {
      uint16_t s = gemini_search::ComputeClusterHashSlot(id(r));
      return !SlotInRanges(s, slots) && !cluster.FastLocalHasLegacyImportingSlot(s);
    });
    return;
  }
  const auto allowed = BuildAssignedSlotMask(slots);
  std::erase_if(rows, [&](const T& r) { return !allowed.test(gemini_search::ComputeClusterHashSlot(id(r))); });
}

// Pin the index and hold its read lock through local query execution. On failure
// the caller returns the supplied RPC response, including any command-specific fields.
class ShardIndexRead {
 public:
  template <class Request, class Response>
  ShardIndexRead(const Request& req, Response& resp, bool refresh_legacy_slots = false) {
    auto& cluster = gemini_search::ClusterManager::Instance();
    const auto& slots = req.assigned_slots;
    // Topology refresh may take the Valkey lock. Do it before acquiring the index lock.
    if (!slots.empty() && (refresh_legacy_slots || cluster.HasAnyLocalLegacyMigrationSlots())) {
      cluster.RefreshLocalLegacyImportingSlotsWithLock();
    }
    if (!slots.empty() && !cluster.VerifyLocalOwnsSlotsWithRefresh(slots)) {
      resp.ok = true;
      resp.slot_moved = true;
      return;
    }

    auto entry = GetIndexEntryShared(req.index_name);
    if (!entry) {
      resp.ok = false;
      resp.error_msg = "ERR index not found";
      return;
    }
    const auto& spec = entry->spec;
    if (spec.skip_initial_scan && IsIndexSkipSyncPendingForSlots(spec.name, spec.instance_id, slots)) {
      resp.ok = false;
      resp.error_msg = "ERR SKIPINITIALSCAN index membership sync pending after slot migration";
      return;
    }

    TouchIndex(*entry);
    std::shared_lock lock(entry->Mutex());
    // A cutover may have completed while waiting for the lock. Only read the local bitmap here.
    if (!slots.empty() && !cluster.FastLocalOwnsSlots(slots)) {
      resp.ok = true;
      resp.slot_moved = true;
      return;
    }

    entry_ = std::move(entry);
    lock_ = std::move(lock);
  }

  ShardIndexRead(const ShardIndexRead&) = delete;
  ShardIndexRead& operator=(const ShardIndexRead&) = delete;
  explicit operator bool() const { return entry_ != nullptr; }
  const IndexEntry& operator*() const { return *entry_; }

 private:
  // Destroy the lock before releasing the index that owns its mutex.
  std::shared_ptr<const IndexEntry> entry_;
  std::shared_lock<std::shared_mutex> lock_;
};
