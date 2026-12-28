#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <string_view>
#include <utility>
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

inline constexpr uint32_t kQueueNoSlot = std::numeric_limits<uint32_t>::max();

// 16-byte compact exact-size string with 15-byte inline SSO, zero capacity
// over-allocation for >15B strings, strict-aliasing safe storage, and defrag support.
class CompactRmString {
 public:
  static constexpr size_t kSsoMax = 15;
  static constexpr uint8_t kHeapFlag = 0x80u;

  CompactRmString() noexcept { raw_[15] = 0; }
  CompactRmString(const char* p, size_t n) {
    raw_[15] = 0;
    assign(p, n);
  }
  explicit CompactRmString(std::string_view sv) : CompactRmString(sv.data(), sv.size()) {}
  ~CompactRmString() noexcept { ResetHeap(); }

  CompactRmString(const CompactRmString& o) {
    raw_[15] = 0;
    assign(o.View());
  }
  CompactRmString& operator=(const CompactRmString& o) {
    if (this != &o) assign(o.View());
    return *this;
  }
  CompactRmString(CompactRmString&& o) noexcept {
    std::memcpy(raw_, o.raw_, sizeof(raw_));
    o.raw_[15] = 0;
  }
  CompactRmString& operator=(CompactRmString&& o) noexcept {
    if (this != &o) {
      ResetHeap();
      std::memcpy(raw_, o.raw_, sizeof(raw_));
      o.raw_[15] = 0;
    }
    return *this;
  }

  void assign(std::string_view sv) { assign(sv.data(), sv.size()); }
  void assign(const char* p, size_t n) {
    if (n <= kSsoMax) {
      uint8_t tmp[kSsoMax];
      if (n > 0) std::memcpy(tmp, p, n);
      ResetHeap();
      if (n > 0) std::memcpy(raw_, tmp, n);
      raw_[15] = static_cast<uint8_t>(n);
      return;
    }
    if (n > std::numeric_limits<uint32_t>::max()) std::abort();
    if (IsHeap() && HeapLen() == n) {
      if (HeapPtr() != p) std::memmove(HeapPtr(), p, n);
      return;
    }
    char* buf = static_cast<char*>(RMAlloc(n));
    if (!buf) std::abort();
    std::memcpy(buf, p, n);
    ResetHeap();
    SetHeap(buf, static_cast<uint32_t>(n));
  }

  void clear() noexcept {
    ResetHeap();
    raw_[15] = 0;
  }

  const char* data() const noexcept { return IsHeap() ? HeapPtr() : reinterpret_cast<const char*>(raw_); }
  size_t size() const noexcept { return IsHeap() ? static_cast<size_t>(HeapLen()) : static_cast<size_t>(raw_[15]); }
  bool empty() const noexcept { return size() == 0; }
  std::string_view View() const noexcept { return std::string_view(data(), size()); }

  size_t HeapBytes() const noexcept { return IsHeap() ? RMMallocSize(HeapPtr(), HeapLen()) : 0; }

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    if (!IsHeap() || !fn) return;
    char* p = HeapPtr();
    if (void* moved = fn(ctx, p)) {
      uintptr_t addr = reinterpret_cast<uintptr_t>(moved);
      std::memcpy(raw_, &addr, sizeof(addr));
    }
  }

  bool operator==(std::string_view sv) const noexcept { return View() == sv; }
  bool operator==(const CompactRmString& o) const noexcept { return View() == o.View(); }

 private:
  bool IsHeap() const noexcept { return (raw_[15] & kHeapFlag) != 0; }
  char* HeapPtr() const noexcept {
    uintptr_t addr = 0;
    std::memcpy(&addr, raw_, sizeof(addr));
    return reinterpret_cast<char*>(addr);
  }
  uint32_t HeapLen() const noexcept {
    uint32_t n = 0;
    std::memcpy(&n, raw_ + sizeof(char*), sizeof(n));
    return n;
  }
  void SetHeap(char* p, uint32_t n) noexcept {
    uintptr_t addr = reinterpret_cast<uintptr_t>(p);
    std::memcpy(raw_, &addr, sizeof(addr));
    std::memcpy(raw_ + sizeof(char*), &n, sizeof(n));
    raw_[12] = raw_[13] = raw_[14] = 0;
    raw_[15] = kHeapFlag;
  }
  void ResetHeap() noexcept {
    if (IsHeap()) {
      RMFreeSized(HeapPtr(), HeapLen());
      raw_[15] = 0;
    }
  }

  alignas(char*) uint8_t raw_[16];
};
static_assert(sizeof(char*) == 8, "CompactRmString requires 64-bit pointers");
static_assert(sizeof(CompactRmString) == 16, "CompactRmString must stay 16 bytes");

struct SlotRef {
  uint32_t slot_id = 0;
  uint32_t gen = 0;
};

// Cold optional fields allocated lazily via RMAlloc only when set (DAG, dedup,
// result, error, backoff, terminal timestamps, or DLQ metadata).
// Standard queued and active FIFO/priority/delayed jobs keep extra == nullptr.
struct JobExtra {
  RmString result;
  RmString last_error;
  RmString dedup_key;

  RmVector<RmString> deps;
  RmStringSet unresolved_deps;
  RmVector<SlotRef> dependents;

  int64_t backoff_base_ms = 0;
  int64_t backoff_max_ms = kDefaultBackoffMaxMs;
  int64_t completed_at_ms = 0;
  int64_t terminal_expire_at_ms = 0;
  uint64_t dlq_seq = 0;

  uint32_t pending_deps = 0;
  uint32_t stale_dependents = 0;
  // DEAD jobs form a FIFO linked by slot index. Replay by ID removes a node in constant time.
  uint32_t dlq_prev = kQueueNoSlot;
  uint32_t dlq_next = kQueueNoSlot;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    result.Defrag(fn, ctx);
    last_error.Defrag(fn, ctx);
    dedup_key.Defrag(fn, ctx);
    deps.Defrag(fn, ctx);
    unresolved_deps.Defrag(fn, ctx);
    dependents.Defrag(fn, ctx);
  }

  size_t MemoryUsage() const noexcept {
    size_t mem = sizeof(JobExtra);
    mem += result.HeapBytes() + last_error.HeapBytes() + dedup_key.HeapBytes();
    mem += deps.HeapBytes();
    for (const auto& d : deps) mem += d.HeapBytes();
    mem += unresolved_deps.HeapBytes();
    for (const auto& d : unresolved_deps) mem += d.HeapBytes();
    mem += dependents.HeapBytes();
    return mem;
  }
};

struct JobRecord {
  static constexpr uint8_t kFlagKeepCompleted = 1u << 0;
  static constexpr uint8_t kFlagHasLifecycleDedup = 1u << 1;

  CompactRmString job_id;
  CompactRmString payload;
  CompactRmString worker_id;
  JobExtra* extra = nullptr;

  uint64_t create_seq = 0;
  uint64_t ready_seq = 0;
  int64_t created_at_ms = 0;
  int64_t visible_at_ms = 0;
  int64_t delay_ms = 0;

  uint64_t lease_id = 0;
  int64_t lease_ttl_ms = 0;
  int64_t active_ttl_ms = 0;  // Per delivery, independent of the next attempt's default.
  int64_t lease_expire_at_ms = 0;

  int32_t priority = 0;
  uint32_t attempts = 0;
  uint32_t max_attempts = kDefaultMaxAttempts;
  JobState state = JobState::kPending;
  BackoffType backoff_type = BackoffType::kNone;
  OnDepFail on_dep_fail = OnDepFail::kFail;
  uint8_t flags = kFlagKeepCompleted;

  JobRecord() noexcept = default;
  ~JobRecord() noexcept { FreeExtra(); }

  JobRecord(const JobRecord&) = delete;
  JobRecord& operator=(const JobRecord&) = delete;

  JobRecord(JobRecord&& o) noexcept
      : job_id(std::move(o.job_id)),
        payload(std::move(o.payload)),
        worker_id(std::move(o.worker_id)),
        extra(o.extra),
        create_seq(o.create_seq),
        ready_seq(o.ready_seq),
        created_at_ms(o.created_at_ms),
        visible_at_ms(o.visible_at_ms),
        delay_ms(o.delay_ms),
        lease_id(o.lease_id),
        lease_ttl_ms(o.lease_ttl_ms),
        active_ttl_ms(o.active_ttl_ms),
        lease_expire_at_ms(o.lease_expire_at_ms),
        priority(o.priority),
        attempts(o.attempts),
        max_attempts(o.max_attempts),
        state(o.state),
        backoff_type(o.backoff_type),
        on_dep_fail(o.on_dep_fail),
        flags(o.flags) {
    o.extra = nullptr;
  }

  JobRecord& operator=(JobRecord&& o) noexcept {
    if (this != &o) {
      FreeExtra();
      job_id = std::move(o.job_id);
      payload = std::move(o.payload);
      worker_id = std::move(o.worker_id);
      extra = o.extra;
      o.extra = nullptr;
      create_seq = o.create_seq;
      ready_seq = o.ready_seq;
      created_at_ms = o.created_at_ms;
      visible_at_ms = o.visible_at_ms;
      delay_ms = o.delay_ms;
      lease_id = o.lease_id;
      lease_ttl_ms = o.lease_ttl_ms;
      active_ttl_ms = o.active_ttl_ms;
      lease_expire_at_ms = o.lease_expire_at_ms;
      priority = o.priority;
      attempts = o.attempts;
      max_attempts = o.max_attempts;
      state = o.state;
      backoff_type = o.backoff_type;
      on_dep_fail = o.on_dep_fail;
      flags = o.flags;
    }
    return *this;
  }

  JobExtra* EnsureExtra() {
    if (!extra) {
      void* raw = RMAlloc(sizeof(JobExtra));
      if (!raw) std::abort();
      extra = ::new (raw) JobExtra();
    }
    return extra;
  }

  void FreeExtra() noexcept {
    if (extra) {
      extra->~JobExtra();
      RMFree(extra);
      extra = nullptr;
    }
  }

  bool KeepCompleted() const noexcept { return (flags & kFlagKeepCompleted) != 0; }
  void SetKeepCompleted(bool v) noexcept {
    if (v) {
      flags |= kFlagKeepCompleted;
    } else {
      flags &= static_cast<uint8_t>(~kFlagKeepCompleted);
    }
  }

  bool HasLifecycleDedup() const noexcept { return (flags & kFlagHasLifecycleDedup) != 0; }
  void SetHasLifecycleDedup(bool v) noexcept {
    if (v) {
      flags |= kFlagHasLifecycleDedup;
    } else {
      flags &= static_cast<uint8_t>(~kFlagHasLifecycleDedup);
    }
  }

  std::string_view ResultView() const noexcept { return extra ? extra->result.View() : std::string_view{}; }
  std::string_view LastErrorView() const noexcept { return extra ? extra->last_error.View() : std::string_view{}; }
  std::string_view WorkerIdView() const noexcept { return worker_id.View(); }
  std::string_view DedupKeyView() const noexcept { return extra ? extra->dedup_key.View() : std::string_view{}; }
  int64_t BackoffBaseMs() const noexcept { return extra ? extra->backoff_base_ms : 0; }
  int64_t BackoffMaxMs() const noexcept { return extra ? extra->backoff_max_ms : kDefaultBackoffMaxMs; }
  int64_t CompletedAtMs() const noexcept { return extra ? extra->completed_at_ms : 0; }
  int64_t TerminalExpireAtMs() const noexcept { return extra ? extra->terminal_expire_at_ms : 0; }
  uint64_t DlqSeq() const noexcept { return extra ? extra->dlq_seq : 0; }
  uint32_t PendingDeps() const noexcept { return extra ? extra->pending_deps : 0; }
  uint32_t StaleDependents() const noexcept { return extra ? extra->stale_dependents : 0; }

  size_t HeapBytes() const noexcept {
    return job_id.HeapBytes() + payload.HeapBytes() + worker_id.HeapBytes() + (extra ? extra->MemoryUsage() : 0);
  }

  JobRecord CloneWithoutDependents() const {
    JobRecord dst;
    dst.job_id = job_id;
    dst.payload = payload;
    dst.worker_id = worker_id;
    dst.create_seq = create_seq;
    dst.ready_seq = ready_seq;
    dst.created_at_ms = created_at_ms;
    dst.visible_at_ms = visible_at_ms;
    dst.delay_ms = delay_ms;
    dst.lease_id = lease_id;
    dst.lease_ttl_ms = lease_ttl_ms;
    dst.active_ttl_ms = active_ttl_ms;
    dst.lease_expire_at_ms = lease_expire_at_ms;
    dst.priority = priority;
    dst.attempts = attempts;
    dst.max_attempts = max_attempts;
    dst.state = state;
    dst.backoff_type = backoff_type;
    dst.on_dep_fail = on_dep_fail;
    dst.flags = flags;
    if (extra) {
      const bool need_extra = !extra->result.empty() || !extra->last_error.empty() || !extra->dedup_key.empty() ||
                              !extra->deps.empty() || !extra->unresolved_deps.empty() || extra->backoff_base_ms != 0 ||
                              extra->backoff_max_ms != kDefaultBackoffMaxMs || extra->completed_at_ms != 0 ||
                              extra->terminal_expire_at_ms != 0 || extra->dlq_seq != 0 || extra->pending_deps != 0;
      if (need_extra) {
        JobExtra* dex = dst.EnsureExtra();
        dex->result = extra->result;
        dex->last_error = extra->last_error;
        dex->dedup_key = extra->dedup_key;
        dex->deps = extra->deps;
        dex->unresolved_deps = extra->unresolved_deps;
        dex->backoff_base_ms = extra->backoff_base_ms;
        dex->backoff_max_ms = extra->backoff_max_ms;
        dex->completed_at_ms = extra->completed_at_ms;
        dex->terminal_expire_at_ms = extra->terminal_expire_at_ms;
        dex->dlq_seq = extra->dlq_seq;
        dex->pending_deps = extra->pending_deps;
      }
    }
    return dst;
  }

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    job_id.Defrag(fn, ctx);
    payload.Defrag(fn, ctx);
    worker_id.Defrag(fn, ctx);
    if (extra) {
      if (fn) {
        if (void* np = fn(ctx, extra)) {
          extra = static_cast<JobExtra*>(np);
        }
      }
      extra->Defrag(fn, ctx);
    }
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

struct QueueJobSlot {
  JobRecord job;
  uint32_t gen = 1;
  bool occupied = false;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { job.Defrag(fn, ctx); }
};

static_assert(sizeof(JobRecord) == 144, "JobRecord must remain compact at 144 bytes");
static_assert(sizeof(QueueJobSlot) == 152, "QueueJobSlot must remain compact at 152 bytes");

// Compact H2-tagged open-addressing index mapping job_id -> slot_id (5 bytes/bucket,
// zero job_id string duplication, zero internal self-pointers, defrag-native).
class SlotIdIndex {
 public:
  static constexpr uint8_t kEmpty = 0x00;
  static constexpr uint8_t kTombstone = 0x01;
  static constexpr uint32_t kNotFound = kQueueNoSlot;

  bool empty() const noexcept { return size_ == 0; }
  size_t size() const noexcept { return size_; }
  size_t HeapBytes() const noexcept { return ctrl_.HeapBytes() + slot_ids_.HeapBytes(); }

  void Clear() noexcept {
    ctrl_.clear();
    slot_ids_.clear();
    size_ = 0;
    tombstones_ = 0;
  }

  void ShrinkAndClear() noexcept {
    RmVector<uint8_t>{}.swap(ctrl_);
    RmVector<uint32_t>{}.swap(slot_ids_);
    size_ = 0;
    tombstones_ = 0;
  }

  uint32_t Find(const RmVector<QueueJobSlot>& slots, std::string_view key) const noexcept {
    const size_t cap = ctrl_.size();
    if (cap == 0) return kNotFound;
    const size_t h = RmStringHash{}(key);
    const uint8_t tag = Tag(h);
    const size_t mask = cap - 1;
    size_t idx = h & mask;
    for (size_t step = 0; step < cap; ++step) {
      const uint8_t c = ctrl_[idx];
      if (c == kEmpty) return kNotFound;
      if (c == tag) {
        const uint32_t sid = slot_ids_[idx];
        if (slots[sid].job.job_id.View() == key) return sid;
      }
      idx = (idx + 1) & mask;
    }
    return kNotFound;
  }

  void Insert(const RmVector<QueueJobSlot>& slots, std::string_view key, uint32_t slot_id) {
    const size_t cap = ctrl_.size();
    if (cap == 0 || (size_ + tombstones_ + 1) * 10 >= cap * 7) {
      size_t new_cap = cap == 0 ? 16 : cap;
      if (cap != 0 && size_ * 10 >= cap * 5) new_cap = cap * 2;
      Rehash(slots, new_cap);
    }
    const size_t h = RmStringHash{}(key);
    const uint8_t tag = Tag(h);
    const size_t mask = ctrl_.size() - 1;
    size_t idx = h & mask;
    size_t first_tomb = ctrl_.size();
    for (;;) {
      const uint8_t c = ctrl_[idx];
      if (c == kEmpty) {
        const size_t dst = (first_tomb < ctrl_.size()) ? first_tomb : idx;
        if (first_tomb < ctrl_.size()) --tombstones_;
        ctrl_[dst] = tag;
        slot_ids_[dst] = slot_id;
        ++size_;
        return;
      }
      if (c == kTombstone) {
        if (first_tomb == ctrl_.size()) first_tomb = idx;
      } else if (c == tag && slots[slot_ids_[idx]].job.job_id.View() == key) {
        slot_ids_[idx] = slot_id;
        return;
      }
      idx = (idx + 1) & mask;
    }
  }

  bool Erase(const RmVector<QueueJobSlot>& slots, std::string_view key) noexcept {
    const size_t cap = ctrl_.size();
    if (cap == 0) return false;
    const size_t h = RmStringHash{}(key);
    const uint8_t tag = Tag(h);
    const size_t mask = cap - 1;
    size_t idx = h & mask;
    for (size_t step = 0; step < cap; ++step) {
      const uint8_t c = ctrl_[idx];
      if (c == kEmpty) return false;
      if (c == tag && slots[slot_ids_[idx]].job.job_id.View() == key) {
        ctrl_[idx] = kTombstone;
        --size_;
        ++tombstones_;
        return true;
      }
      idx = (idx + 1) & mask;
    }
    return false;
  }

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    ctrl_.Defrag(fn, ctx);
    slot_ids_.Defrag(fn, ctx);
  }

 private:
  static uint8_t Tag(size_t h) noexcept {
    return static_cast<uint8_t>(0x80u | (((h >> 7) ^ (h >> 23) ^ (h >> 39)) & 0x7Fu));
  }

  void Rehash(const RmVector<QueueJobSlot>& slots, size_t new_cap) {
    RmVector<uint8_t> new_ctrl(new_cap, kEmpty);
    RmVector<uint32_t> new_ids(new_cap, kNotFound);
    const size_t mask = new_cap - 1;
    for (size_t i = 0; i < ctrl_.size(); ++i) {
      if ((ctrl_[i] & 0x80u) == 0) continue;
      const uint32_t sid = slot_ids_[i];
      const size_t h = RmStringHash{}(slots[sid].job.job_id.View());
      size_t dst = h & mask;
      while (new_ctrl[dst] != kEmpty) dst = (dst + 1) & mask;
      new_ctrl[dst] = ctrl_[i];
      new_ids[dst] = sid;
    }
    ctrl_.swap(new_ctrl);
    slot_ids_.swap(new_ids);
    tombstones_ = 0;
  }

  RmVector<uint8_t> ctrl_;
  RmVector<uint32_t> slot_ids_;
  size_t size_ = 0;
  size_t tombstones_ = 0;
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

  // Zero-copy batch dequeue writing views valid until the next mutation of this QueueEngine.
  // `out` must have space for at least `count` entries.
  size_t DequeueViews(uint32_t count, std::string_view worker_id, int64_t lease_ttl_override_ms, int64_t now_ms,
                      const QueueLimits& limits, DequeuedJobView* out, TickResult* tick_out = nullptr,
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

  // 16-byte compact ready-heap entry (4 entries per 64B cache line).
  // Monotonic ready_seq uniquely identifies each ready transition across slot reuse.
  struct ReadyEntry {
    uint64_t ready_seq = 0;
    int32_t priority = 0;
    uint32_t slot_id = 0;
  };
  static_assert(sizeof(ReadyEntry) == 16, "ReadyEntry must stay compact at 16 bytes");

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

  uint32_t FindSlot(std::string_view job_id) const noexcept { return id_index_.Find(slots_, job_id); }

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
  bool IsDedupActive(const DedupRecord& record, int64_t now_ms) const;
  void RegisterDedup(uint32_t slot_id, int64_t expire_at_ms);
  struct EnqueueParents;
  QErr CollectEnqueueParents(const EnqueueOpts& opts, std::string_view job_id, EnqueueParents& parents) const;
  uint32_t CreateEnqueuedJob(const EnqueueOpts& opts, std::string_view job_id, const EnqueueParents& parents,
                             int64_t now_ms);
  void AttachPendingParents(uint32_t slot_id, const std::vector<uint32_t>& parents);
  void ScheduleRunnable(uint32_t slot_id, int64_t delay_ms, int64_t now_ms);
  bool CollectReplayParents(const JobRecord& job, std::vector<uint32_t>& parents) const;
  void OrderDependents(RmVector<SlotRef>& dependents) const;
  RmVector<SlotRef> TakeOrderedDependents(JobExtra& parent);
  void ResolveDependency(uint32_t slot_id, const RmString& parent_id, int64_t now_ms, uint32_t* unblocked_ready,
                         uint32_t* unblocked_delayed);
  QErr CheckLease(uint32_t slot_id, uint64_t lease_id, bool check_lease, int64_t now_ms) const;
  // Discard stale entries. A returned pointer is valid only until the heap changes.
  const TimeEntry* PeekDelay(int64_t through_ms) const;
  const TimeEntry* PeekLease(int64_t through_ms) const;
  const TimeEntry* PeekTerminal() const;
  const DedupHeapEntry* PeekDedup() const;
  bool HasDueTerminal(int64_t now_ms, const QueueLimits& limits) const;
  uint32_t ExpireDueLease(int64_t now_ms, TickResult& res);
  void RunTickTransitions(int64_t now_ms, uint32_t budget, TickResult& res);
  uint32_t RunTickCleanup(int64_t now_ms, uint32_t budget, const QueueLimits& limits, bool reserve_transitions,
                          TickResult& res);
  bool TryReplayDeadSlot(uint32_t slot_id, int64_t delay_ms, int64_t now_ms, bool* became_ready,
                         ReplayPolicy policy);
  bool HasEnoughEvictableTerminals(int64_t now_ms, const QueueLimits& limits, uint32_t needed) const;
  void EvictTerminalsIfNeeded(int64_t now_ms, const QueueLimits& limits, uint32_t limit, uint32_t* evicted_out);
  void ExpireDedupEntries(int64_t now_ms, uint32_t limit, uint32_t* expired_out);

  void HandleParentCompleted(JobRecord& parent, int64_t now_ms, AckResult& result);
  void HandleParentFailed(uint32_t initial_parent_slot, int64_t now_ms, uint32_t* cascaded_dead,
                          uint32_t* unblocked_ready, uint32_t* unblocked_delayed);
  int64_t ComputeRetryDelayMs(const JobRecord& job) const;
  JobSnapshot BuildSnapshot(uint32_t slot_id) const;

  bool HasDueBackgroundWork(int64_t now_ms, const QueueLimits& limits) const noexcept {
    return (!delay_heap_.empty() && delay_heap_.front().at_ms <= now_ms) ||
           (!lease_heap_.empty() && lease_heap_.front().at_ms <= now_ms) ||
           (!terminal_heap_.empty() && (counts_.TotalTerminal() > limits.max_completed ||
                                        (terminal_heap_.front().at_ms != std::numeric_limits<int64_t>::max() &&
                                         terminal_heap_.front().at_ms <= now_ms))) ||
           (!dedup_heap_.empty() && dedup_heap_.front().expire_at_ms <= now_ms);
  }

  RmVector<JobSlot> slots_;
  RmVector<uint32_t> free_slots_;
  SlotIdIndex id_index_;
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

GEMINI_TRIVIALLY_RELOCATABLE(::gemini_queue::CompactRmString);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_queue::JobExtra);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_queue::JobRecord);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_queue::DedupRecord);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_queue::QueueJobSlot);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_queue::SlotIdIndex);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_queue::DedupHeapEntry);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_queue::QueueEngine);
