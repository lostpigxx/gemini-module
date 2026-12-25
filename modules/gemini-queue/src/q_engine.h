#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "gemini_alloc.h"
#include "q_types.h"

namespace gemini_queue {

using gemini::DefragAllocFn;
using gemini::DefragShouldStopFn;
using gemini::RmAllocator;
using RmString = gemini::DefragString;
using gemini::RmStringEq;
using gemini::RmStringHash;
template <typename V>
using RmStringMap = gemini::DefragStringMap<V>;
using RmStringSet = gemini::DefragStringSet;
template <typename T>
using RmVector = gemini::DefragVector<T>;

struct SlotRef {
  uint32_t slot_id = 0;
  uint32_t gen = 0;
};

struct JobRecord {
  RmString job_id;
  RmString payload;
  RmString result;
  RmString last_error;
  RmString worker_id;
  RmString dedup_key;

  JobState state = JobState::kPending;
  int32_t priority = 0;
  uint64_t create_seq = 0;
  uint64_t ready_seq = 0;
  uint64_t dlq_seq = 0;

  int64_t created_at_ms = 0;
  int64_t visible_at_ms = 0;
  int64_t delay_ms = 0;
  int64_t completed_at_ms = 0;
  int64_t terminal_expire_at_ms = 0;

  uint32_t attempts = 0;
  uint32_t max_attempts = kDefaultMaxAttempts;
  BackoffType backoff_type = BackoffType::kNone;
  int64_t backoff_base_ms = 0;
  int64_t backoff_max_ms = kDefaultBackoffMaxMs;

  uint64_t lease_id = 0;
  int64_t lease_ttl_ms = 0;
  int64_t active_ttl_ms = 0;  // Per delivery, independent of the next attempt's default.
  int64_t lease_expire_at_ms = 0;

  uint32_t pending_deps = 0;
  OnDepFail on_dep_fail = OnDepFail::kFail;
  bool keep_completed = true;
  bool has_lifecycle_dedup = false;

  RmVector<RmString> deps;
  RmStringSet unresolved_deps;
  RmVector<SlotRef> dependents;
  uint32_t stale_dependents = 0;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    job_id.Defrag(fn, ctx);
    payload.Defrag(fn, ctx);
    result.Defrag(fn, ctx);
    last_error.Defrag(fn, ctx);
    worker_id.Defrag(fn, ctx);
    dedup_key.Defrag(fn, ctx);
    deps.Defrag(fn, ctx);
    unresolved_deps.Defrag(fn, ctx);
    dependents.Defrag(fn, ctx);
  }
};

struct DedupRecord {
  uint32_t slot_id = 0;
  uint32_t gen = 0;
  uint64_t job_create_seq = 0;  // Original job's create_seq; 0 or mismatch => original job freed/replaced
  int64_t expire_at_ms = 0;     // 0 => bound to job's non-terminal lifecycle
  JobState last_known_state = JobState::kCompleted;  // Preserved terminal state when original slot is freed
  RmString job_id;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { job_id.Defrag(fn, ctx); }
};

inline constexpr uint32_t kQueueNoSlot = std::numeric_limits<uint32_t>::max();

struct QueueJobSlot {
  bool occupied = false;
  uint32_t gen = 1;
  // DEAD jobs form a FIFO linked by slot index. Replay by ID removes a node in constant time.
  uint32_t dlq_prev = kQueueNoSlot;
  uint32_t dlq_next = kQueueNoSlot;
  JobRecord job;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { job.Defrag(fn, ctx); }
};

struct DedupHeapEntry {
  int64_t expire_at_ms = 0;
  RmString key;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { key.Defrag(fn, ctx); }
};

enum class ReplayPolicy { kRespectDeps, kForce };

struct StateCounts {
  uint32_t pending = 0;
  uint32_t delayed = 0;
  uint32_t ready = 0;
  uint32_t active = 0;
  uint32_t completed = 0;
  uint32_t dead = 0;
  uint32_t cancelled = 0;

  uint32_t TotalLive() const { return pending + delayed + ready + active + completed + dead + cancelled; }
  uint32_t TotalTerminal() const { return completed + cancelled; }
};

class QueueEngine {
 public:
  QueueEngine() = default;
  ~QueueEngine() = default;

  QueueEngine(const QueueEngine&) = delete;
  QueueEngine& operator=(const QueueEngine&) = delete;
  QueueEngine(QueueEngine&&) noexcept = default;
  QueueEngine& operator=(QueueEngine&&) noexcept = default;

  EnqueueResult Enqueue(const EnqueueOpts& opts, int64_t now_ms, const QueueLimits& limits,
                        bool force_evict_terminals = false);

  std::vector<DequeuedJob> Dequeue(uint32_t count, std::string_view worker_id, int64_t lease_ttl_override_ms,
                                   int64_t now_ms, const QueueLimits& limits, TickResult* tick_out = nullptr,
                                   uint64_t lease_seed = 0);

  AckResult Ack(std::string_view job_id, uint64_t lease_id, bool check_lease, std::string_view result_payload,
                int64_t now_ms, const QueueLimits& limits);

  NackResult Nack(std::string_view job_id, uint64_t lease_id, bool check_lease, std::string_view error_msg,
                  int64_t delay_override_ms, bool force_dead, int64_t now_ms, const QueueLimits& limits);

  QErr Renew(std::string_view job_id, uint64_t lease_id, int64_t ttl_override_ms, int64_t now_ms,
             const QueueLimits& limits, int64_t* new_expire_at_ms, int64_t* effective_ttl_ms = nullptr,
             bool* changed = nullptr);

  CancelResult Cancel(std::string_view job_id, bool force_active, int64_t now_ms, const QueueLimits& limits);

  TickResult Tick(int64_t now_ms, uint32_t batch_limit, const QueueLimits& limits);

  bool Pause();
  bool Resume();
  bool IsPaused() const { return paused_; }

  bool GetJob(std::string_view job_id, JobSnapshot* out) const;
  QueueInfoSnapshot GetInfo() const;

  std::vector<JobSnapshot> DlqList(uint32_t offset, uint32_t count) const;
  uint32_t DlqReplayByIds(const std::vector<std::string>& ids, int64_t delay_ms, int64_t now_ms,
                          bool* any_became_ready, ReplayPolicy policy = ReplayPolicy::kRespectDeps);
  uint32_t DlqReplayCount(uint32_t count, int64_t delay_ms, int64_t now_ms, bool* any_became_ready,
                          std::vector<std::string>* replayed_ids = nullptr,
                          ReplayPolicy policy = ReplayPolicy::kRespectDeps);
  uint32_t DlqPurge(uint32_t count, bool purge_all = false, std::vector<std::string>* purged_ids = nullptr);

  int64_t NextWakeMs() const;
  bool NeedsTimerTick() const { return NextWakeMs() != std::numeric_limits<int64_t>::max(); }
  uint32_t ReadyCount() const { return counts_.ready; }
  uint32_t TotalJobs() const { return counts_.TotalLive(); }
  const StateCounts& Counts() const { return counts_; }
  const QueueStats& Stats() const { return stats_; }

  size_t MemoryUsage() const;
  QueueEngine* Clone() const;
  void Defrag(DefragAllocFn fn, void* ctx) noexcept;
  bool DefragStep(DefragAllocFn fn, DefragShouldStopFn should_stop, void* ctx, uint64_t* cursor) noexcept;

  // Codec / Persistence accessors
  uint64_t NextJobSeq() const { return next_job_seq_; }
  uint64_t NextCreateSeq() const { return next_create_seq_; }
  uint64_t NextReadySeq() const { return next_ready_seq_; }
  uint64_t NextLeaseId() const { return next_lease_id_; }
  uint64_t NextDlqSeq() const { return next_dlq_seq_; }
  uint8_t TickRrPhase() const { return tick_rr_phase_; }

  template <typename Fn>
  void ForEachOccupiedJob(Fn&& fn) const {
    for (const auto& slot : slots_) {
      if (slot.occupied) {
        fn(slot.job);
      }
    }
  }

  template <typename Fn>
  void ForEachDedup(Fn&& fn) const {
    for (const auto& kv : dedup_map_) {
      fn(kv.first, kv.second);
    }
  }

  JobState EffectiveDedupState(const DedupRecord& rec) const {
    return IsValidRef(rec.slot_id, rec.gen) ? slots_[rec.slot_id].job.state : rec.last_known_state;
  }

  // Used by codec decoder to reconstruct engine cleanly
  void ResetForDecode(bool paused, uint8_t tick_rr_phase, uint64_t next_job_seq, uint64_t next_create_seq,
                      uint64_t next_ready_seq, uint64_t next_lease_id, uint64_t next_dlq_seq,
                      const QueueStats& stats);
  QErr LoadDecodedJob(JobRecord&& job);
  void LoadDecodedDedup(RmString&& key, int64_t expire_at_ms, uint64_t job_create_seq, JobState last_known_state,
                        RmString&& job_id);
  QErr FinalizeDecode();

  // Internal heap diagnostics (for tests)
  size_t ReadyHeapSize() const { return ready_heap_.size(); }
  size_t DelayHeapSize() const { return delay_heap_.size(); }
  size_t LeaseHeapSize() const { return lease_heap_.size(); }
  size_t TerminalHeapSize() const { return terminal_heap_.size(); }
  size_t DedupHeapSize() const { return dedup_heap_.size(); }
  size_t SlotCapacity() const { return slots_.capacity(); }
  size_t FreeSlotCapacity() const { return free_slots_.capacity(); }
  size_t FreeSlotRetainedHeapBytes() const;
  size_t ParentDependentsVectorSize(std::string_view job_id) const;

 private:
  static constexpr uint32_t kNoSlot = kQueueNoSlot;
  using JobSlot = QueueJobSlot;

  struct ReadyEntry {
    int32_t priority = 0;
    uint64_t ready_seq = 0;
    uint32_t slot_id = 0;
    uint32_t gen = 0;
  };

  struct TimeEntry {
    int64_t at_ms = 0;
    uint64_t order_seq = 0;  // Persisted stable tie-breaker (create_seq / lease_id), invariant across RDB/PSYNC
    uint32_t slot_id = 0;
    uint32_t gen = 0;
  };

  struct ReadyCmp {
    bool operator()(const ReadyEntry& a, const ReadyEntry& b) const noexcept {
      if (a.priority != b.priority) return a.priority < b.priority;
      return a.ready_seq > b.ready_seq;
    }
  };

  struct TimeMinCmp {
    bool operator()(const TimeEntry& a, const TimeEntry& b) const noexcept {
      if (a.at_ms != b.at_ms) return a.at_ms > b.at_ms;
      return a.order_seq > b.order_seq;
    }
  };

  struct DedupMinCmp {
    bool operator()(const DedupHeapEntry& a, const DedupHeapEntry& b) const noexcept {
      if (a.expire_at_ms != b.expire_at_ms) return a.expire_at_ms > b.expire_at_ms;
      return std::string_view(a.key.data(), a.key.size()) > std::string_view(b.key.data(), b.key.size());
    }
  };

  bool IsValidRef(uint32_t slot_id, uint32_t gen) const {
    return slot_id < slots_.size() && slots_[slot_id].occupied && slots_[slot_id].gen == gen;
  }

  uint32_t AllocSlot();
  void FreeSlot(uint32_t slot_id);
  void MaybeShrinkSlots();
  void IncCount(JobState s);
  void DecCount(JobState s);

  void PushReady(uint32_t slot_id);
  void PushDelay(uint32_t slot_id);
  void PushLease(uint32_t slot_id);
  void PushTerminal(uint32_t slot_id);
  void PushDlq(uint32_t slot_id);
  void LinkDlqTail(uint32_t slot_id);
  void UnlinkDlq(uint32_t slot_id);

  void MaybeCompactReadyHeap();
  void MaybeCompactDelayHeap();
  void MaybeCompactLeaseHeap();
  void MaybeCompactTerminalHeap();
  void MaybeCompactDedupHeap();
  void CompactParentDependents(uint32_t parent_slot);
  void DetachCancelledChildFromParents(uint32_t child_slot, uint32_t child_gen);
  void RemoveUnresolvedDep(JobRecord& child, const RmString& parent_id);

  void ClearLifecycleDedup(uint32_t slot_id);
  bool HasActiveDedupConflict(std::string_view dedup_key, int64_t now_ms) const;
  bool TryReplayDeadSlot(uint32_t slot_id, int64_t delay_ms, int64_t now_ms, bool* became_ready,
                         ReplayPolicy policy);
  bool HasEnoughEvictableTerminals(int64_t now_ms, const QueueLimits& limits, uint32_t needed) const;
  void EvictTerminalsIfNeeded(int64_t now_ms, const QueueLimits& limits, uint32_t limit, uint32_t* evicted_out);
  void ExpireDedupEntries(int64_t now_ms, uint32_t limit, uint32_t* expired_out);

  void HandleParentCompleted(uint32_t parent_slot, int64_t now_ms, uint32_t* unblocked_ready,
                             uint32_t* unblocked_delayed);
  void HandleParentFailed(uint32_t initial_parent_slot, int64_t now_ms, uint32_t* cascaded_dead,
                          uint32_t* unblocked_ready, uint32_t* unblocked_delayed);
  int64_t ComputeRetryDelayMs(const JobRecord& job) const;
  JobSnapshot BuildSnapshot(uint32_t slot_id) const;

  RmVector<JobSlot> slots_;
  RmVector<uint32_t> free_slots_;
  RmStringMap<uint32_t> id_to_slot_;
  RmStringMap<DedupRecord> dedup_map_;

  RmVector<ReadyEntry> ready_heap_;
  mutable RmVector<TimeEntry> delay_heap_;
  mutable RmVector<TimeEntry> lease_heap_;
  mutable RmVector<TimeEntry> terminal_heap_;
  mutable RmVector<DedupHeapEntry> dedup_heap_;
  uint32_t dlq_head_ = kNoSlot;
  uint32_t dlq_tail_ = kNoSlot;

  StateCounts counts_;
  QueueStats stats_;
  uint64_t local_dedup_hits_ = 0;  // Node-local counter; excluded from RDB/Digest to keep dedup hits zero-replication
  bool paused_ = false;
  uint8_t tick_rr_phase_ = 0;  // Persisted 3-way RR phase (0=trans, 1=term, 2=dedup) for small-limit Tick fairness
  uint64_t next_job_seq_ = 0;
  uint64_t next_create_seq_ = 0;
  uint64_t next_ready_seq_ = 0;
  uint64_t next_lease_id_ = 0;
  uint64_t next_dlq_seq_ = 0;
};

}  // namespace gemini_queue

GEMINI_TRIVIALLY_RELOCATABLE(::gemini_queue::JobRecord);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_queue::DedupRecord);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_queue::QueueJobSlot);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_queue::DedupHeapEntry);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_queue::QueueEngine);
