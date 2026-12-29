#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>

#include "gemini_alloc.h"

namespace gemini {

inline constexpr size_t kDefaultChunkStagingMaxBytes = 256ULL * 1024 * 1024;  // 256 MiB
inline constexpr int64_t kDefaultChunkStagingTtlMs = 60LL * 1000LL;           // 60 s

struct ChunkStagingOptions {
  // Interactive (owner != 0) total buffered byte budget across all staged keys. 0 = unlimited.
  size_t max_total_bytes = kDefaultChunkStagingMaxBytes;
  // Interactive (owner != 0) max concurrent staged keys. 0 = unlimited.
  size_t max_entries = 0;
  // Stale entry eviction timeout in milliseconds. 0 = no automatic TTL eviction.
  int64_t ttl_ms = kDefaultChunkStagingTtlMs;
  // If true, staging keys are scoped by (db, owner, key) so concurrent clients never collide.
  // If false, staging keys are scoped by (db, key) with single-owner enforcement.
  bool client_scoped_keys = false;
  // If true (for key-scoped interactive transfers), repeating chunk 0 with the exact same
  // total and payload is treated as an idempotent retry; a conflicting chunk 0 aborts the stage.
  bool allow_exact_chunk0_retry = false;
  // If true, an out-of-order chunk_idx > 0 for an existing entry owned by the caller erases it.
  bool erase_on_out_of_order = true;
};

struct ChunkStageKey {
  int db = 0;
  uint64_t scope_client = 0;
  RmString key;

  bool operator==(const ChunkStageKey& o) const noexcept {
    return db == o.db && scope_client == o.scope_client && key == o.key;
  }
};

struct ChunkStageKeyHash {
  size_t operator()(const ChunkStageKey& k) const noexcept {
    size_t h = std::hash<int>{}(k.db);
    h ^= (std::hash<std::string_view>{}(std::string_view(k.key.data(), k.key.size())) << 1);
    h ^= (std::hash<uint64_t>{}(k.scope_client) * 0x9e3779b97f4a7c15ULL);
    return h;
  }
};

template <typename Extra = std::monostate>
struct ChunkStageEntry {
  uint64_t owner = 0;  // 0 = replay / loading / slot import; > 0 = interactive client id
  int64_t total = 0;
  int64_t next_idx = 0;
  int64_t last_update_ms = 0;
  RmString buffer;
  Extra extra{};
};

struct ChunkStageRequest {
  int db = 0;
  uint64_t owner = 0;  // 0 = replay / loading / slot import; > 0 = interactive client id
  std::string_view key;
  int64_t chunk_idx = 0;
  int64_t total_chunks = 0;
  std::string_view payload;
  int64_t now_ms = 0;
  bool buffer_payload = true;  // Set false when streaming chunks directly into `entry.extra`
};

enum class ChunkStageStatus {
  kIncomplete,
  kComplete,
  kDuplicateRetry,
  kOutOfOrder,
  kOwnedByOther,
  kConflict,
  kBudgetExceeded,
  kTooManyKeys,
  kCallbackFailed,
  kPrecheckFailed,
};

template <typename Extra = std::monostate>
struct ChunkStageResult {
  ChunkStageStatus status = ChunkStageStatus::kIncomplete;
  ChunkStageEntry<Extra> completed{};
};

struct ChunkSlotRange {
  int start = 0;
  int end = 0;
};

// Header-only LOADCHUNK staging state machine with interactive capacity limits,
// 60s TTL expiration, and full lifecycle cleanup for FLUSHDB, SWAPDB, LOADING,
// ATOMIC_SLOT_MIGRATION, and client disconnect events.
template <typename Extra = std::monostate>
class ChunkStagingTable {
 public:
  using Entry = ChunkStageEntry<Extra>;
  using Map = RmUnorderedMap<ChunkStageKey, Entry, ChunkStageKeyHash>;

  explicit ChunkStagingTable(ChunkStagingOptions opts = {}) : opts_(opts) {}

  const ChunkStagingOptions& Options() const noexcept { return opts_; }
  size_t Size() const noexcept { return entries_.size(); }
  bool Empty() const noexcept { return entries_.empty(); }
  size_t TotalInteractiveBytes() const noexcept { return total_interactive_bytes_; }

  size_t ReplayCount() const noexcept {
    size_t count = 0;
    for (const auto& [k, v] : entries_) {
      if (v.owner == 0) ++count;
    }
    return count;
  }

  // Feed one chunk into the staging table (buffered mode).
  ChunkStageResult<Extra> Feed(const ChunkStageRequest& req) {
    return FeedImpl(
        req, [](Extra&, std::string_view) { return true; }, []() { return true; });
  }

  // Feed one chunk with a precheck callback invoked only when starting a fresh multi-chunk
  // sequence (chunk_idx == 0 && total_chunks > 1), AFTER resolving ownership, retries, and conflicts.
  template <typename BeforeStartFn>
  ChunkStageResult<Extra> FeedWithPrecheck(const ChunkStageRequest& req, BeforeStartFn&& before_start) {
    return FeedImpl(
        req, [](Extra&, std::string_view) { return true; }, std::forward<BeforeStartFn>(before_start));
  }

  // Feed one chunk with a custom callback invoked when `req.buffer_payload == false`
  // (e.g., streaming decode during trusted replay). Returning false aborts and erases the entry.
  template <typename OnChunkFn>
  ChunkStageResult<Extra> Feed(const ChunkStageRequest& req, OnChunkFn&& on_chunk) {
    return FeedImpl(req, std::forward<OnChunkFn>(on_chunk), []() { return true; });
  }

  // Evicts entries whose age exceeds `opts_.ttl_ms`.
  // When `interactive_only` is true (default), replay entries (`owner == 0`) are preserved.
  size_t EvictExpired(int64_t now_ms, bool interactive_only = true) {
    return EvictExpired(now_ms, interactive_only, [](const ChunkStageKey&, const Entry&) { return false; });
  }

  template <typename SkipPred>
  size_t EvictExpired(int64_t now_ms, bool interactive_only, SkipPred&& should_skip) {
    if (opts_.ttl_ms <= 0) return 0;
    size_t removed = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
      const bool eligible = !interactive_only || it->second.owner != 0;
      if (eligible && !should_skip(it->first, it->second) && now_ms - it->second.last_update_ms > opts_.ttl_ms) {
        it = EraseEntry(it);
        ++removed;
      } else {
        ++it;
      }
    }
    return removed;
  }

  // Clears all staged entries for `dbnum` (or every DB when `dbnum < 0`).
  size_t ClearDb(int dbnum) {
    if (dbnum < 0) {
      size_t n = entries_.size();
      entries_.clear();
      total_interactive_bytes_ = 0;
      return n;
    }
    size_t removed = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
      if (it->first.db == dbnum) {
        it = EraseEntry(it);
        ++removed;
      } else {
        ++it;
      }
    }
    return removed;
  }

  // Remaps staged entries between `db1` and `db2` on SWAPDB.
  void SwapDb(int db1, int db2) {
    if (db1 == db2 || entries_.empty()) return;
    Map remapped;
    remapped.reserve(entries_.size());
    for (auto& [k, v] : entries_) {
      ChunkStageKey nk = k;
      if (nk.db == db1) {
        nk.db = db2;
      } else if (nk.db == db2) {
        nk.db = db1;
      }
      remapped.emplace(std::move(nk), std::move(v));
    }
    entries_.swap(remapped);
  }

  // Discards all interactive entries owned by `client_id` (e.g., on disconnect).
  size_t ClearClient(uint64_t client_id) {
    if (client_id == 0) return 0;
    size_t removed = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
      if (it->second.owner == client_id) {
        it = EraseEntry(it);
        ++removed;
      } else {
        ++it;
      }
    }
    return removed;
  }

  // Discards all replay (`owner == 0`) entries (e.g., on LOADING_START / ENDED / FAILED).
  size_t ClearReplay() {
    size_t removed = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
      if (it->second.owner == 0) {
        it = EraseEntry(it);
        ++removed;
      } else {
        ++it;
      }
    }
    return removed;
  }

  // Discards replay (`owner == 0`) entries belonging to any of `ranges` (or all replay entries
  // when `!ranges || count == 0`). `slot_fn(std::string_view key) -> int` maps key to hash slot.
  template <typename SlotFn>
  size_t ClearSlotRanges(const ChunkSlotRange* ranges, size_t count, SlotFn&& slot_fn) {
    if (entries_.empty()) return 0;
    if (!ranges || count == 0) return ClearReplay();
    size_t removed = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
      if (it->second.owner != 0) {
        ++it;
        continue;
      }
      int slot = slot_fn(std::string_view(it->first.key.data(), it->first.key.size()));
      bool matched = false;
      for (size_t i = 0; i < count; ++i) {
        if (slot >= ranges[i].start && slot <= ranges[i].end) {
          matched = true;
          break;
        }
      }
      if (matched) {
        it = EraseEntry(it);
        ++removed;
      } else {
        ++it;
      }
    }
    return removed;
  }

  void Clear() noexcept {
    entries_.clear();
    total_interactive_bytes_ = 0;
  }

 private:
  typename Map::iterator EraseEntry(typename Map::iterator it) noexcept {
    if (it->second.owner != 0) {
      total_interactive_bytes_ -= it->second.buffer.size();
    }
    return entries_.erase(it);
  }

  ChunkStageKey MakeKey(int db, uint64_t owner, std::string_view key) const {
    return ChunkStageKey{db, opts_.client_scoped_keys ? owner : 0, RmString(key.data(), key.size())};
  }

  // Checks key-scoped interactive ownership, idempotent chunk-0 retry, and conflict abort.
  // Inputs: `req` (caller request), `interactive` (`req.owner != 0`), `it` (lookup result in `entries_`).
  // Ownership: borrows `entries_` entry at `it`; on conflict calls `EraseEntry(it)` and updates byte accounting.
  // Returns `std::nullopt` to continue processing, or a terminal status:
  //   - `kOwnedByOther`: entry left intact.
  //   - `kDuplicateRetry`: `last_update_ms` refreshed, entry left intact.
  //   - `kConflict`: existing owned entry erased.
  std::optional<ChunkStageStatus> ResolveKeyScopedInteractive(const ChunkStageRequest& req, bool interactive,
                                                              typename Map::iterator it) {
    if (!interactive || opts_.client_scoped_keys || it == entries_.end()) {
      return std::nullopt;
    }
    if (it->second.owner != req.owner) {
      return ChunkStageStatus::kOwnedByOther;
    }
    if (req.chunk_idx == 0 && opts_.allow_exact_chunk0_retry) {
      auto& st = it->second;
      if (st.next_idx == 1 && st.total == req.total_chunks &&
          std::string_view(st.buffer.data(), st.buffer.size()) == req.payload) {
        st.last_update_ms = req.now_ms;
        return ChunkStageStatus::kDuplicateRetry;
      }
      EraseEntry(it);
      return ChunkStageStatus::kConflict;
    }
    return std::nullopt;
  }

  // Validates continuation chunk ordering (`chunk_idx > 0`) against the staged entry.
  // Inputs: `req`, `it` (lookup result in `entries_`).
  // Failure state: if `opts_.erase_on_out_of_order` is true and `it` is owned by `req.owner`,
  // erases `it` (and updates interactive byte accounting); foreign entries are never erased.
  bool ValidateContinuationOrder(const ChunkStageRequest& req, typename Map::iterator it) {
    if (req.chunk_idx == 0) {
      return true;
    }
    if (it == entries_.end() || it->second.owner != req.owner || it->second.total != req.total_chunks ||
        it->second.next_idx != req.chunk_idx) {
      if (opts_.erase_on_out_of_order && it != entries_.end() && it->second.owner == req.owner) {
        EraseEntry(it);
      }
      return false;
    }
    return true;
  }

  // Enforces interactive total byte budget (buffered mode) and concurrent entry cap.
  // Inputs: `req` (must have `req.owner != 0`), `it` (lookup result in `entries_`).
  // Failure state: on `kBudgetExceeded`, erases `it` if owned by `req.owner`;
  // on `kTooManyKeys`, leaves `entries_` unchanged.
  std::optional<ChunkStageStatus> CheckInteractiveLimits(const ChunkStageRequest& req, typename Map::iterator it) {
    if (req.buffer_payload && opts_.max_total_bytes > 0) {
      size_t staged = total_interactive_bytes_;
      if (req.chunk_idx == 0 && it != entries_.end() && it->second.owner != 0) {
        staged -= it->second.buffer.size();
      }
      if (req.payload.size() > opts_.max_total_bytes || staged > opts_.max_total_bytes - req.payload.size()) {
        if (it != entries_.end() && it->second.owner == req.owner) {
          EraseEntry(it);
        }
        return ChunkStageStatus::kBudgetExceeded;
      }
    }
    if (req.chunk_idx == 0 && opts_.max_entries > 0 && it == entries_.end() && entries_.size() >= opts_.max_entries) {
      return ChunkStageStatus::kTooManyKeys;
    }
    return std::nullopt;
  }

  // Handles `chunk_idx == 0` for both single-chunk completion and multi-chunk start.
  // Ownership: consumes `sk` only when inserting a multi-chunk entry into `entries_`;
  // returns the completed `Entry` by value on single-chunk fast path without touching `entries_`
  // or `total_interactive_bytes_`.
  // Failure state: any prior entry at `it` is erased before buffering or invoking `on_chunk`;
  // if `on_chunk` returns false, returns `kCallbackFailed` with no new entry inserted.
  template <typename OnChunkFn>
  ChunkStageResult<Extra> StartChunkSequence(ChunkStageKey&& sk, typename Map::iterator it,
                                             const ChunkStageRequest& req, OnChunkFn&& on_chunk) {
    ChunkStageResult<Extra> res;
    if (it != entries_.end()) {
      EraseEntry(it);
    }
    Entry entry;
    entry.owner = req.owner;
    entry.total = req.total_chunks;
    entry.next_idx = 1;
    entry.last_update_ms = req.now_ms;
    if (req.buffer_payload) {
      entry.buffer.assign(req.payload.data(), req.payload.size());
    } else if (!on_chunk(entry.extra, req.payload)) {
      res.status = ChunkStageStatus::kCallbackFailed;
      return res;
    }
    if (req.total_chunks == 1) {
      res.status = ChunkStageStatus::kComplete;
      res.completed = std::move(entry);
      return res;
    }
    const size_t added_bytes = entry.buffer.size();
    entries_.emplace(std::move(sk), std::move(entry));
    if (req.owner != 0) {
      total_interactive_bytes_ += added_bytes;
    }
    res.status = ChunkStageStatus::kIncomplete;
    return res;
  }

  // Appends a validated continuation chunk (`chunk_idx > 0`) to the entry at `it`.
  // Ownership: moves the entry out and erases `it` (releasing interactive bytes) on the final chunk.
  // Failure state: if `on_chunk` returns false, erases `it` (releasing interactive bytes) and
  // returns `kCallbackFailed`.
  template <typename OnChunkFn>
  ChunkStageResult<Extra> AppendContinuationChunk(typename Map::iterator it, const ChunkStageRequest& req,
                                                  OnChunkFn&& on_chunk) {
    ChunkStageResult<Extra> res;
    auto& stage = it->second;
    if (req.buffer_payload) {
      stage.buffer.append(req.payload.data(), req.payload.size());
      if (req.owner != 0) {
        total_interactive_bytes_ += req.payload.size();
      }
    } else if (!on_chunk(stage.extra, req.payload)) {
      EraseEntry(it);
      res.status = ChunkStageStatus::kCallbackFailed;
      return res;
    }
    stage.next_idx = req.chunk_idx + 1;
    stage.last_update_ms = req.now_ms;

    if (stage.next_idx < req.total_chunks) {
      res.status = ChunkStageStatus::kIncomplete;
      return res;
    }

    res.completed = std::move(stage);
    if (req.owner != 0) {
      total_interactive_bytes_ -= res.completed.buffer.size();
    }
    entries_.erase(it);
    res.status = ChunkStageStatus::kComplete;
    return res;
  }

  template <typename OnChunkFn, typename BeforeStartFn>
  ChunkStageResult<Extra> FeedImpl(const ChunkStageRequest& req, OnChunkFn&& on_chunk, BeforeStartFn&& before_start) {
    ChunkStageResult<Extra> res;
    if (req.total_chunks < 1 || req.chunk_idx < 0 || req.chunk_idx >= req.total_chunks) {
      res.status = ChunkStageStatus::kOutOfOrder;
      return res;
    }

    const bool interactive = (req.owner != 0);
    if (interactive) {
      EvictExpired(req.now_ms, /*interactive_only=*/true);
    }

    ChunkStageKey sk = MakeKey(req.db, req.owner, req.key);
    auto it = entries_.find(sk);

    if (auto status = ResolveKeyScopedInteractive(req, interactive, it)) {
      res.status = *status;
      return res;
    }

    // Validate continuation order before checking byte budgets so an out-of-order chunk
    // cannot trigger budget eviction of a recoverable transfer when erase_on_out_of_order is false.
    if (!ValidateContinuationOrder(req, it)) {
      res.status = ChunkStageStatus::kOutOfOrder;
      return res;
    }

    // Precheck for fresh multi-chunk starts (after ownership/retry/conflict resolution).
    if (req.chunk_idx == 0 && req.total_chunks > 1 && !before_start()) {
      res.status = ChunkStageStatus::kPrecheckFailed;
      return res;
    }

    if (interactive) {
      if (auto status = CheckInteractiveLimits(req, it)) {
        res.status = *status;
        return res;
      }
    }

    if (req.chunk_idx == 0) {
      return StartChunkSequence(std::move(sk), it, req, std::forward<OnChunkFn>(on_chunk));
    }
    return AppendContinuationChunk(it, req, std::forward<OnChunkFn>(on_chunk));
  }

  ChunkStagingOptions opts_;
  Map entries_;
  size_t total_interactive_bytes_ = 0;
};

#ifdef VALKEYMODULE_APIVER_1

// Valkey event helpers so every module handles FLUSHDB, SWAPDB, LOADING,
// ATOMIC_SLOT_MIGRATION, and CLIENT_CHANGE identically without missing edge cases.

template <typename Extra>
inline size_t ClearChunkStagingForValkeySlotRanges(ChunkStagingTable<Extra>& table,
                                                   const ValkeyModuleSlotRange* ranges, uint32_t count) {
  if (!ranges || count == 0) {
    return table.ClearReplay();
  }
  RmVector<ChunkSlotRange> converted;
  converted.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    converted.push_back(ChunkSlotRange{ranges[i].start, ranges[i].end});
  }
  return table.ClearSlotRanges(converted.data(), converted.size(), [](std::string_view key) -> int {
    return ValkeyModule_ClusterKeySlotC(key.data(), key.size());
  });
}

template <typename Extra>
inline size_t HandleChunkStagingFlushDb(ChunkStagingTable<Extra>& table, uint64_t subevent, void* data) {
  if (subevent != VALKEYMODULE_SUBEVENT_FLUSHDB_START) return 0;
  auto* fi = static_cast<ValkeyModuleFlushInfo*>(data);
  return table.ClearDb(fi ? fi->dbnum : -1);
}

template <typename Extra>
inline void HandleChunkStagingSwapDb(ChunkStagingTable<Extra>& table, void* data) {
  auto* si = static_cast<ValkeyModuleSwapDbInfo*>(data);
  if (si) table.SwapDb(si->dbnum_first, si->dbnum_second);
}

// Clears replay staging on any Loading subevent (START / ENDED / FAILED).
// Returns the number of incomplete replay keys discarded on ENDED or FAILED (0 on START).
template <typename Extra>
inline size_t HandleChunkStagingLoading(ChunkStagingTable<Extra>& table, uint64_t subevent) {
  const bool report_incomplete =
      (subevent == VALKEYMODULE_SUBEVENT_LOADING_ENDED || subevent == VALKEYMODULE_SUBEVENT_LOADING_FAILED);
  size_t cleared = table.ClearReplay();
  return report_incomplete ? cleared : 0;
}

// Clears replay staging for imported slot ranges on IMPORT_ABORTED / IMPORT_COMPLETED.
// Returns the number of incomplete replay keys discarded (0 for unrelated subevents).
template <typename Extra>
inline size_t HandleChunkStagingSlotMigration(ChunkStagingTable<Extra>& table, uint64_t subevent, void* data) {
  if (subevent != VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_ABORTED &&
      subevent != VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_COMPLETED) {
    return 0;
  }
  const auto* info = static_cast<const ValkeyModuleAtomicSlotMigrationInfo*>(data);
  if (info && info->version == 1 && info->slot_ranges && info->num_slot_ranges > 0) {
    return ClearChunkStagingForValkeySlotRanges(table, info->slot_ranges, info->num_slot_ranges);
  }
  return ClearChunkStagingForValkeySlotRanges(table, nullptr, 0);
}

template <typename Extra>
inline size_t HandleChunkStagingClientChange(ChunkStagingTable<Extra>& table, uint64_t subevent, void* data) {
  if (subevent == VALKEYMODULE_SUBEVENT_CLIENT_CHANGE_DISCONNECTED && data) {
    return table.ClearClient(static_cast<ValkeyModuleClientInfo*>(data)->id);
  }
  return 0;
}

// Subscribes a module's static ChunkStagingTable to all 5 Valkey lifecycle events at once
// (FlushDB, SwapDB, Loading, AtomicSlotMigration, ClientChange).
template <auto GetTableFn>
inline void SubscribeChunkStagingEvents(ValkeyModuleCtx* ctx) {
  ValkeyModule_SubscribeToServerEvent(
      ctx, ValkeyModuleEvent_FlushDB,
      [](ValkeyModuleCtx*, ValkeyModuleEvent, uint64_t subevent, void* data) {
        HandleChunkStagingFlushDb(GetTableFn(), subevent, data);
      });
  ValkeyModule_SubscribeToServerEvent(
      ctx, ValkeyModuleEvent_SwapDB,
      [](ValkeyModuleCtx*, ValkeyModuleEvent, uint64_t, void* data) {
        HandleChunkStagingSwapDb(GetTableFn(), data);
      });
  ValkeyModule_SubscribeToServerEvent(
      ctx, ValkeyModuleEvent_Loading,
      [](ValkeyModuleCtx*, ValkeyModuleEvent, uint64_t subevent, void*) {
        HandleChunkStagingLoading(GetTableFn(), subevent);
      });
  ValkeyModule_SubscribeToServerEvent(
      ctx, ValkeyModuleEvent_AtomicSlotMigration,
      [](ValkeyModuleCtx*, ValkeyModuleEvent, uint64_t subevent, void* data) {
        HandleChunkStagingSlotMigration(GetTableFn(), subevent, data);
      });
  ValkeyModule_SubscribeToServerEvent(
      ctx, ValkeyModuleEvent_ClientChange,
      [](ValkeyModuleCtx*, ValkeyModuleEvent, uint64_t subevent, void* data) {
        HandleChunkStagingClientChange(GetTableFn(), subevent, data);
      });
}

#endif  // VALKEYMODULE_APIVER_1

}  // namespace gemini
