#include "q_engine.h"

#include <algorithm>
#include <charconv>
#include <limits>
#include <memory>
#include <new>
#include <type_traits>
#include <unordered_set>

namespace gemini_queue {

namespace {

inline constexpr size_t kMinCompactThreshold = 64;
inline constexpr uint32_t kDefaultInlineTickBatch = 256;
inline constexpr uint32_t kDefaultInlineEvictLimit = 64;
inline constexpr size_t kSlotShrinkCapacityThreshold = 1024;
inline constexpr int64_t kNoExpirySentinel = std::numeric_limits<int64_t>::max();
inline constexpr int64_t kMaxValidTimestamp = std::numeric_limits<int64_t>::max() - 1;

template <typename Entry, typename Compare>
inline void PopHeapTop(RmVector<Entry>& heap, Compare compare) {
  std::pop_heap(heap.begin(), heap.end(), compare);
  heap.pop_back();
}

// Tick and the wake-up index must agree about which heap entries are live.
// Skipping an obsolete entry does not consume a unit of scheduled work.
template <typename Entry, typename Compare, typename IsLive>
inline const Entry* PeekLive(RmVector<Entry>& heap, Compare compare, IsLive is_live) {
  while (!heap.empty()) {
    if (is_live(heap.front())) return &heap.front();
    PopHeapTop(heap, compare);
  }
  return nullptr;
}

RmString ToRmString(std::string_view sv) { return RmString(sv.data(), sv.size()); }

bool ValidEnqueueOptions(const EnqueueOpts& opts) {
  return opts.max_attempts > 0 && opts.delay_ms >= 0 && opts.backoff_base_ms >= 0 && opts.backoff_max_ms >= 0 &&
         opts.lease_ttl_ms >= 0 && opts.dedup_ttl_ms >= 0;
}

int64_t SaturatingAddI64(int64_t a, int64_t b) {
  constexpr int64_t kMinTs = std::numeric_limits<int64_t>::min();
  if (b > 0 && a > kMaxValidTimestamp - b) return kMaxValidTimestamp;
  if (b < 0 && a < kMinTs - b) return kMinTs;
  int64_t r = a + b;
  return r == kNoExpirySentinel ? kMaxValidTimestamp : r;
}

}  // namespace

uint32_t QueueEngine::AllocSlot() {
  if (!free_slots_.empty()) {
    uint32_t id = free_slots_.back();
    free_slots_.pop_back();
    JobSlot& slot = slots_[id];
    slot.occupied = true;
    return id;
  }
  uint32_t id = static_cast<uint32_t>(slots_.size());
  slots_.emplace_back();
  slots_[id].occupied = true;
  slots_[id].gen = 1;
  return id;
}

void QueueEngine::FreeSlot(uint32_t slot_id) {
  static_assert(std::is_nothrow_default_constructible_v<JobRecord>,
                "JobRecord default construction must not throw for in-place reset");
  if (slot_id >= slots_.size() || !slots_[slot_id].occupied) return;
  JobSlot& slot = slots_[slot_id];
  // Preserve true terminal state on any still-bound TTL dedup record before releasing the slot
  std::string_view dk = slot.job.DedupKeyView();
  if (!dk.empty()) {
    auto dit = dedup_map_.find(dk);
    if (dit != dedup_map_.end() && dit->second.expire_at_ms > 0 &&
        dit->second.job_create_seq == slot.job.create_seq) {
      dit->second.last_known_state = slot.job.state;
    }
  }
  if (slot.job.state == JobState::kDead) UnlinkDlq(slot_id);
  DecCount(slot.job.state);
  id_index_.Erase(slots_, slot.job.job_id.View());
  slot.occupied = false;
  slot.gen++;
  if (slot.gen == 0) slot.gen = 1;
  // Destroy and reconstruct JobRecord in-place so dynamic string/vector/JobExtra heap buffers are released immediately.
  std::destroy_at(&slot.job);
  std::construct_at(&slot.job);
  free_slots_.push_back(slot_id);
  MaybeShrinkSlots();
}

void QueueEngine::MaybeShrinkSlots() {
  if (counts_.TotalLive() == 0 && dedup_map_.empty() && slots_.capacity() > kSlotShrinkCapacityThreshold) {
    // Swap with empty containers to release backing buffers immediately.
    decltype(slots_){}.swap(slots_);
    decltype(free_slots_){}.swap(free_slots_);
    id_index_.ShrinkAndClear();
    ready_heap_.clear();
    delay_heap_.clear();
    lease_heap_.clear();
    terminal_heap_.clear();
    dedup_heap_.clear();
  }
}

void QueueEngine::IncCount(JobState s) {
  switch (s) {
    case JobState::kPending:
      counts_.pending++;
      break;
    case JobState::kDelayed:
      counts_.delayed++;
      break;
    case JobState::kReady:
      counts_.ready++;
      break;
    case JobState::kActive:
      counts_.active++;
      break;
    case JobState::kCompleted:
      counts_.completed++;
      break;
    case JobState::kDead:
      counts_.dead++;
      break;
    case JobState::kCancelled:
      counts_.cancelled++;
      break;
  }
}

void QueueEngine::DecCount(JobState s) {
  switch (s) {
    case JobState::kPending:
      if (counts_.pending > 0) counts_.pending--;
      break;
    case JobState::kDelayed:
      if (counts_.delayed > 0) counts_.delayed--;
      break;
    case JobState::kReady:
      if (counts_.ready > 0) counts_.ready--;
      break;
    case JobState::kActive:
      if (counts_.active > 0) counts_.active--;
      break;
    case JobState::kCompleted:
      if (counts_.completed > 0) counts_.completed--;
      break;
    case JobState::kDead:
      if (counts_.dead > 0) counts_.dead--;
      break;
    case JobState::kCancelled:
      if (counts_.cancelled > 0) counts_.cancelled--;
      break;
  }
}

void QueueEngine::PushReady(uint32_t slot_id) {
  const JobSlot& slot = slots_[slot_id];
  ready_heap_.push_back(ReadyEntry{slot.job.ready_seq, slot.job.priority, slot_id});
  std::push_heap(ready_heap_.begin(), ready_heap_.end(), ReadyCmp{});
}

void QueueEngine::PushDelay(uint32_t slot_id) {
  const JobSlot& slot = slots_[slot_id];
  delay_heap_.push_back(TimeEntry{slot.job.visible_at_ms, slot.job.create_seq, slot_id, slot.gen});
  std::push_heap(delay_heap_.begin(), delay_heap_.end(), TimeMinCmp{});
}

void QueueEngine::PushLease(uint32_t slot_id) {
  const JobSlot& slot = slots_[slot_id];
  lease_heap_.push_back(TimeEntry{slot.job.lease_expire_at_ms, slot.job.lease_id, slot_id, slot.gen});
  std::push_heap(lease_heap_.begin(), lease_heap_.end(), TimeMinCmp{});
}

void QueueEngine::PushTerminal(uint32_t slot_id) {
  const JobSlot& slot = slots_[slot_id];
  terminal_heap_.push_back(TimeEntry{slot.job.TerminalExpireAtMs(), slot.job.create_seq, slot_id, slot.gen});
  std::push_heap(terminal_heap_.begin(), terminal_heap_.end(), TimeMinCmp{});
}

void QueueEngine::PushDlq(uint32_t slot_id) {
  JobSlot& slot = slots_[slot_id];
  slot.job.EnsureExtra()->dlq_seq = ++next_dlq_seq_;
  LinkDlqTail(slot_id);
}

void QueueEngine::LinkDlqTail(uint32_t slot_id) {
  JobExtra* ex = slots_[slot_id].job.EnsureExtra();
  ex->dlq_prev = dlq_tail_;
  ex->dlq_next = kNoSlot;
  if (dlq_tail_ == kNoSlot) {
    dlq_head_ = slot_id;
  } else {
    slots_[dlq_tail_].job.EnsureExtra()->dlq_next = slot_id;
  }
  dlq_tail_ = slot_id;
}

void QueueEngine::UnlinkDlq(uint32_t slot_id) {
  JobExtra* ex = slots_[slot_id].job.extra;
  if (!ex) return;
  if (ex->dlq_prev == kNoSlot) {
    dlq_head_ = ex->dlq_next;
  } else {
    slots_[ex->dlq_prev].job.extra->dlq_next = ex->dlq_next;
  }
  if (ex->dlq_next == kNoSlot) {
    dlq_tail_ = ex->dlq_prev;
  } else {
    slots_[ex->dlq_next].job.extra->dlq_prev = ex->dlq_prev;
  }
  ex->dlq_prev = ex->dlq_next = kNoSlot;
}

void QueueEngine::MaybeCompactReadyHeap() {
  if (counts_.ready == 0) {
    ready_heap_.clear();
    return;
  }
  size_t threshold = std::max(kMinCompactThreshold, static_cast<size_t>(counts_.ready) * 4);
  if (ready_heap_.size() <= threshold) return;
  RmVector<ReadyEntry> fresh;
  fresh.reserve(counts_.ready);
  for (uint32_t i = 0; i < slots_.size(); ++i) {
    if (slots_[i].occupied && slots_[i].job.state == JobState::kReady) {
      fresh.push_back(ReadyEntry{slots_[i].job.ready_seq, slots_[i].job.priority, i});
    }
  }
  std::make_heap(fresh.begin(), fresh.end(), ReadyCmp{});
  ready_heap_.swap(fresh);
}

void QueueEngine::MaybeCompactDelayHeap() {
  if (counts_.delayed == 0) {
    delay_heap_.clear();
    return;
  }
  size_t threshold = std::max(kMinCompactThreshold, static_cast<size_t>(counts_.delayed) * 4);
  if (delay_heap_.size() <= threshold) return;
  RmVector<TimeEntry> fresh;
  fresh.reserve(counts_.delayed);
  for (uint32_t i = 0; i < slots_.size(); ++i) {
    if (slots_[i].occupied && slots_[i].job.state == JobState::kDelayed) {
      fresh.push_back(TimeEntry{slots_[i].job.visible_at_ms, slots_[i].job.create_seq, i, slots_[i].gen});
    }
  }
  std::make_heap(fresh.begin(), fresh.end(), TimeMinCmp{});
  delay_heap_.swap(fresh);
}

void QueueEngine::MaybeCompactLeaseHeap() {
  if (counts_.active == 0) {
    lease_heap_.clear();
    return;
  }
  size_t threshold = std::max(kMinCompactThreshold, static_cast<size_t>(counts_.active) * 4);
  if (lease_heap_.size() <= threshold) return;
  RmVector<TimeEntry> fresh;
  fresh.reserve(counts_.active);
  for (uint32_t i = 0; i < slots_.size(); ++i) {
    if (slots_[i].occupied && slots_[i].job.state == JobState::kActive) {
      fresh.push_back(TimeEntry{slots_[i].job.lease_expire_at_ms, slots_[i].job.lease_id, i, slots_[i].gen});
    }
  }
  std::make_heap(fresh.begin(), fresh.end(), TimeMinCmp{});
  lease_heap_.swap(fresh);
}

void QueueEngine::MaybeCompactTerminalHeap() {
  uint32_t term = counts_.TotalTerminal();
  if (term == 0) {
    terminal_heap_.clear();
    return;
  }
  size_t threshold = std::max(kMinCompactThreshold, static_cast<size_t>(term) * 4);
  if (terminal_heap_.size() <= threshold) return;
  RmVector<TimeEntry> fresh;
  fresh.reserve(term);
  for (uint32_t i = 0; i < slots_.size(); ++i) {
    if (slots_[i].occupied &&
        (slots_[i].job.state == JobState::kCompleted || slots_[i].job.state == JobState::kCancelled)) {
      fresh.push_back(TimeEntry{slots_[i].job.TerminalExpireAtMs(), slots_[i].job.create_seq, i, slots_[i].gen});
    }
  }
  std::make_heap(fresh.begin(), fresh.end(), TimeMinCmp{});
  terminal_heap_.swap(fresh);
}

void QueueEngine::MaybeCompactDedupHeap() {
  if (dedup_map_.empty()) {
    dedup_heap_.clear();
    return;
  }
  size_t threshold = std::max(kMinCompactThreshold, dedup_map_.size() * 4);
  if (dedup_heap_.size() <= threshold) return;
  RmVector<DedupHeapEntry> fresh;
  fresh.reserve(dedup_map_.size());
  for (const auto& kv : dedup_map_) {
    if (kv.second.expire_at_ms > 0) {
      fresh.push_back(DedupHeapEntry{kv.second.expire_at_ms, kv.first});
    }
  }
  std::make_heap(fresh.begin(), fresh.end(), DedupMinCmp{});
  dedup_heap_.swap(fresh);
}

void QueueEngine::CompactParentDependents(uint32_t parent_slot) {
  if (parent_slot >= slots_.size() || !slots_[parent_slot].occupied) return;
  JobExtra* pex = slots_[parent_slot].job.extra;
  if (!pex) return;
  RmVector<SlotRef> fresh;
  fresh.reserve(pex->dependents.size() > pex->stale_dependents ? pex->dependents.size() - pex->stale_dependents : 0);
  for (const SlotRef& ref : pex->dependents) {
    if (IsValidRef(ref.slot_id, ref.gen) && slots_[ref.slot_id].job.state == JobState::kPending) {
      fresh.push_back(ref);
    }
  }
  pex->dependents.swap(fresh);
  pex->stale_dependents = 0;
}

void QueueEngine::DetachCancelledChildFromParents(uint32_t child_slot, uint32_t child_gen) {
  JobExtra* cex = slots_[child_slot].job.extra;
  if (!cex) return;
  RmStringSet parents_copy;
  parents_copy.swap(cex->unresolved_deps);
  cex->pending_deps = 0;

  for (const auto& dep_id : parents_copy) {
    uint32_t pslot = FindSlot(dep_id.View());
    if (pslot == kNoSlot) continue;
    JobExtra* pex = slots_[pslot].job.extra;
    if (!pex) continue;
    if (pex->dependents.size() <= kMinCompactThreshold) {
      for (auto it = pex->dependents.begin(); it != pex->dependents.end(); ++it) {
        if (it->slot_id == child_slot && it->gen == child_gen) {
          pex->dependents.erase(it);
          break;
        }
      }
    } else {
      pex->stale_dependents++;
      if (pex->stale_dependents * 2 >= pex->dependents.size()) {
        CompactParentDependents(pslot);
      }
    }
  }
}

void QueueEngine::RemoveUnresolvedDep(JobRecord& child, const RmString& parent_id) {
  if (!child.extra) return;
  child.extra->unresolved_deps.erase(parent_id);
  child.extra->pending_deps = static_cast<uint32_t>(child.extra->unresolved_deps.size());
}

void QueueEngine::ClearLifecycleDedup(uint32_t slot_id) {
  const JobSlot& slot = slots_[slot_id];
  std::string_view dk = slot.job.DedupKeyView();
  if (dk.empty()) return;
  auto it = dedup_map_.find(dk);
  if (it != dedup_map_.end() && it->second.expire_at_ms == 0 && it->second.slot_id == slot_id &&
      it->second.gen == slot.gen) {
    dedup_map_.erase(it);
  }
}

bool QueueEngine::IsDedupActive(const DedupRecord& record, int64_t now_ms) const {
  if (record.expire_at_ms > 0) {
    return now_ms < record.expire_at_ms;
  }
  if (!IsValidRef(record.slot_id, record.gen)) return false;
  JobState st = slots_[record.slot_id].job.state;
  return st == JobState::kPending || st == JobState::kDelayed || st == JobState::kReady || st == JobState::kActive;
}

// The job owns the key. A TTL survives immediate failure, a lifecycle binding does not.
void QueueEngine::RegisterDedup(uint32_t slot_id, int64_t expire_at_ms) {
  const JobSlot& slot = slots_[slot_id];
  const JobRecord& job = slot.job;
  if (expire_at_ms == 0 && job.state == JobState::kDead) return;
  const auto& key = job.extra->dedup_key;
  DedupRecord rec{slot_id, slot.gen, job.create_seq, expire_at_ms, job.state, ToRmString(job.job_id.View())};
  dedup_map_.insert_or_assign(key, std::move(rec));
  if (expire_at_ms > 0) {
    dedup_heap_.push_back(DedupHeapEntry{expire_at_ms, key});
    std::push_heap(dedup_heap_.begin(), dedup_heap_.end(), DedupMinCmp{});
    MaybeCompactDedupHeap();
  }
}

// The caller supplies unique live parents and the child's final generation.
void QueueEngine::AttachPendingParents(uint32_t slot_id, const std::vector<uint32_t>& parents) {
  JobSlot& slot = slots_[slot_id];
  slot.job.state = JobState::kPending;
  JobExtra* ex = slot.job.EnsureExtra();
  ex->pending_deps = static_cast<uint32_t>(parents.size());
  ex->unresolved_deps.reserve(parents.size());
  for (uint32_t pslot : parents) {
    ex->unresolved_deps.insert(ToRmString(slots_[pslot].job.job_id.View()));
    slots_[pslot].job.EnsureExtra()->dependents.push_back(SlotRef{slot_id, slot.gen});
  }
  IncCount(JobState::kPending);
}

// Start the delay only after all parents are satisfied. Replay may supply a one-off delay.
void QueueEngine::ScheduleRunnable(uint32_t slot_id, int64_t delay_ms, int64_t now_ms) {
  JobRecord& job = slots_[slot_id].job;
  if (delay_ms > 0) {
    job.state = JobState::kDelayed;
    job.visible_at_ms = SaturatingAddI64(now_ms, delay_ms);
    IncCount(JobState::kDelayed);
    PushDelay(slot_id);
  } else {
    job.state = JobState::kReady;
    job.visible_at_ms = now_ms;
    job.ready_seq = ++next_ready_seq_;
    IncCount(JobState::kReady);
    PushReady(slot_id);
  }
}

// Only jobs dead before their first attempt can have failed through a dependency.
// Check every original parent before making any changes. Reused IDs always have a later create_seq.
bool QueueEngine::CollectReplayParents(const JobRecord& job, std::vector<uint32_t>& parents) const {
  if (job.attempts != 0 || !job.extra) return true;
  for (const auto& dep : job.extra->deps) {
    uint32_t pslot = FindSlot(dep.View());
    if (pslot == kNoSlot) return false;
    const JobRecord& parent = slots_[pslot].job;
    if (parent.create_seq >= job.create_seq) return false;
    if (parent.state == JobState::kCompleted) continue;
    if (parent.state == JobState::kDead || parent.state == JobState::kCancelled) {
      if (job.on_dep_fail == OnDepFail::kFail) return false;
      continue;
    }
    parents.push_back(pslot);
  }
  return true;
}

bool QueueEngine::TryReplayDeadSlot(uint32_t slot_id, int64_t delay_ms, int64_t now_ms, bool* became_ready,
                                    ReplayPolicy policy) {
  JobSlot& slot = slots_[slot_id];
  JobRecord& job = slot.job;
  if (job.state != JobState::kDead) return false;

  // An unexpired window owned by this job remains valid. Never displace a newer owner.
  std::string_view dk = job.DedupKeyView();
  auto owner = dk.empty() ? dedup_map_.end() : dedup_map_.find(dk);
  bool owns_window = owner != dedup_map_.end() && owner->second.job_create_seq == job.create_seq;
  if (owner != dedup_map_.end() && !owns_window && IsDedupActive(owner->second, now_ms)) {
    return false;
  }

  std::vector<uint32_t> parents;
  if (policy == ReplayPolicy::kRespectDeps && !CollectReplayParents(job, parents)) return false;

  UnlinkDlq(slot_id);
  DecCount(JobState::kDead);
  job.attempts = 0;
  if (job.extra) {
    job.extra->dlq_seq = 0;
    job.extra->last_error.clear();
    job.extra->completed_at_ms = 0;
  }
  if (!parents.empty()) {
    // Cancelled edges in large reverse lists are lazy tombstones. Keep them stale when reattaching.
    if (++slot.gen == 0) slot.gen = 1;
    if (owns_window) owner->second.gen = slot.gen;
    job.visible_at_ms = 0;
    job.delay_ms = delay_ms;
    AttachPendingParents(slot_id, parents);
  } else {
    ScheduleRunnable(slot_id, delay_ms, now_ms);
    if (became_ready && job.state == JobState::kReady) *became_ready = true;
  }
  if (job.HasLifecycleDedup() && !dk.empty()) RegisterDedup(slot_id, 0);
  stats_.replayed++;
  return true;
}

const QueueEngine::TimeEntry* QueueEngine::PeekDelay(int64_t through_ms) const {
  const auto* top = PeekLive(delay_heap_, TimeMinCmp{}, [&](const TimeEntry& entry) {
    if (!IsValidRef(entry.slot_id, entry.gen)) return false;
    const auto& job = slots_[entry.slot_id].job;
    return job.state == JobState::kDelayed && job.visible_at_ms == entry.at_ms;
  });
  return top && top->at_ms <= through_ms ? top : nullptr;
}

const QueueEngine::TimeEntry* QueueEngine::PeekLease(int64_t through_ms) const {
  const auto* top = PeekLive(lease_heap_, TimeMinCmp{}, [&](const TimeEntry& entry) {
    if (!IsValidRef(entry.slot_id, entry.gen)) return false;
    const auto& job = slots_[entry.slot_id].job;
    return job.state == JobState::kActive && job.lease_expire_at_ms == entry.at_ms && job.lease_id == entry.order_seq;
  });
  return top && top->at_ms <= through_ms ? top : nullptr;
}

const QueueEngine::TimeEntry* QueueEngine::PeekTerminal() const {
  return PeekLive(terminal_heap_, TimeMinCmp{}, [&](const TimeEntry& entry) {
    if (!IsValidRef(entry.slot_id, entry.gen)) return false;
    const auto& job = slots_[entry.slot_id].job;
    return (job.state == JobState::kCompleted || job.state == JobState::kCancelled) &&
           job.TerminalExpireAtMs() == entry.at_ms;
  });
}

const DedupHeapEntry* QueueEngine::PeekDedup() const {
  return PeekLive(dedup_heap_, DedupMinCmp{}, [&](const DedupHeapEntry& entry) {
    auto it = dedup_map_.find(entry.key);
    return it != dedup_map_.end() && it->second.expire_at_ms == entry.expire_at_ms && entry.expire_at_ms > 0;
  });
}

bool QueueEngine::HasDueTerminal(int64_t now_ms, const QueueLimits& limits) const {
  const auto* top = PeekTerminal();
  return top &&
         (counts_.TotalTerminal() > limits.max_completed || (top->at_ms != kNoExpirySentinel && top->at_ms <= now_ms));
}

bool QueueEngine::HasEnoughEvictableTerminals(int64_t now_ms, const QueueLimits& limits, uint32_t needed) const {
  if (needed == 0) return true;
  if (needed > kDefaultInlineEvictLimit || counts_.TotalTerminal() < needed) return false;
  if (needed == 1) return HasDueTerminal(now_ms, limits);

  // Rare path: max-jobs-per-key was lowered below current live count; verify eviction can actually free >= needed.
  uint32_t expired_cnt = 0;
  uint32_t total_term = 0;
  for (const auto& slot : slots_) {
    if (!slot.occupied) continue;
    if (slot.job.state == JobState::kCompleted || slot.job.state == JobState::kCancelled) {
      total_term++;
      int64_t exp = slot.job.TerminalExpireAtMs();
      if (exp != kNoExpirySentinel && exp <= now_ms) {
        expired_cnt++;
      }
    }
  }
  uint32_t remaining = total_term - expired_cnt;
  uint32_t over_cap = (remaining > limits.max_completed) ? (remaining - limits.max_completed) : 0;
  return (expired_cnt + over_cap) >= needed;
}

void QueueEngine::EvictTerminalsIfNeeded(int64_t now_ms, const QueueLimits& limits, uint32_t limit,
                                         uint32_t* evicted_out) {
  if (limit == 0) limit = kDefaultInlineEvictLimit;
  uint32_t evicted = 0;
  while (evicted < limit && HasDueTerminal(now_ms, limits)) {
    const uint32_t slot_id = terminal_heap_.front().slot_id;
    PopHeapTop(terminal_heap_, TimeMinCmp{});
    FreeSlot(slot_id);
    evicted++;
  }
  MaybeCompactTerminalHeap();
  if (evicted_out) *evicted_out += evicted;
}

void QueueEngine::ExpireDedupEntries(int64_t now_ms, uint32_t limit, uint32_t* expired_out) {
  if (limit == 0) limit = kDefaultInlineEvictLimit;
  uint32_t expired = 0;
  while (!dedup_heap_.empty() && expired < limit) {
    const DedupHeapEntry& top = dedup_heap_.front();
    if (top.expire_at_ms > now_ms) break;
    // The heap owns its key. Use it before popping, and leave a newer binding intact.
    auto it = dedup_map_.find(top.key);
    if (it != dedup_map_.end() && it->second.expire_at_ms == top.expire_at_ms) {
      dedup_map_.erase(it);
      expired++;
    }
    PopHeapTop(dedup_heap_, DedupMinCmp{});
  }
  MaybeCompactDedupHeap();
  if (expired > 0) MaybeShrinkSlots();
  if (expired_out) *expired_out += expired;
}

int64_t QueueEngine::ComputeRetryDelayMs(const JobRecord& job) const {
  int64_t base_ms = job.BackoffBaseMs();
  if (job.backoff_type == BackoffType::kNone || base_ms <= 0) {
    return 0;
  }
  int64_t cfg_max = job.BackoffMaxMs();
  int64_t max_ms = cfg_max > 0 ? cfg_max : kDefaultBackoffMaxMs;
  if (job.backoff_type == BackoffType::kFixed) {
    return base_ms > max_ms ? max_ms : base_ms;
  }
  // Exponential backoff: base * 2^(attempts - 1), clamped to backoff_max_ms (overflow-safe ISO C++20)
  uint32_t exp = job.attempts > 0 ? (job.attempts - 1) : 0;
  int64_t delay = base_ms;
  for (uint32_t i = 0; i < exp && delay < max_ms; ++i) {
    if (delay > max_ms / 2) {
      delay = max_ms;
      break;
    }
    delay *= 2;
  }
  return delay > max_ms ? max_ms : delay;
}

// New children normally arrive in creation order. Replay can append an
// older child, and reload rebuilds links in slot order. Use the same order
// in all three cases so siblings receive the same ready sequence numbers.
void QueueEngine::OrderDependents(RmVector<SlotRef>& dependents) const {
  if (dependents.size() < 2) return;
  const auto before = [&](const SlotRef& a, const SlotRef& b) {
    const bool va = IsValidRef(a.slot_id, a.gen);
    const bool vb = IsValidRef(b.slot_id, b.gen);
    if (va != vb) return va;
    if (!va) return a.slot_id < b.slot_id;
    return slots_[a.slot_id].job.create_seq < slots_[b.slot_id].job.create_seq;
  };
  for (size_t i = 1; i < dependents.size(); ++i) {
    if (!before(dependents[i - 1], dependents[i])) {
      std::sort(dependents.begin(), dependents.end(), before);
      return;
    }
  }
}

RmVector<SlotRef> QueueEngine::TakeOrderedDependents(JobExtra& parent) {
  RmVector<SlotRef> dependents;
  dependents.swap(parent.dependents);
  parent.stale_dependents = 0;

  OrderDependents(dependents);
  return dependents;
}

void QueueEngine::ResolveDependency(uint32_t slot_id, const RmString& parent_id, int64_t now_ms,
                                    uint32_t* unblocked_ready, uint32_t* unblocked_delayed) {
  JobRecord& child = slots_[slot_id].job;
  RemoveUnresolvedDep(child, parent_id);
  if (child.PendingDeps() != 0) return;
  DecCount(JobState::kPending);
  stats_.dag_unblocked++;
  ScheduleRunnable(slot_id, child.delay_ms, now_ms);
  if (child.state == JobState::kDelayed) {
    if (unblocked_delayed) (*unblocked_delayed)++;
  } else if (unblocked_ready) {
    (*unblocked_ready)++;
  }
}

// Resolve children before ACK releases the parent's slot. Scheduling only
// updates indexes, so the parent's ID remains valid throughout the loop.
void QueueEngine::HandleParentCompleted(JobRecord& parent, int64_t now_ms, AckResult& result) {
  if (!parent.extra || parent.extra->dependents.empty()) return;
  RmString parent_id = ToRmString(parent.job_id.View());
  for (const SlotRef& ref : TakeOrderedDependents(*parent.extra)) {
    if (!IsValidRef(ref.slot_id, ref.gen)) continue;
    if (slots_[ref.slot_id].job.state != JobState::kPending) continue;
    ResolveDependency(ref.slot_id, parent_id, now_ms, &result.unblocked_ready, &result.unblocked_delayed);
  }
}

void QueueEngine::HandleParentFailed(uint32_t initial_parent_slot, int64_t now_ms, uint32_t* cascaded_dead,
                                     uint32_t* unblocked_ready, uint32_t* unblocked_delayed) {
  if (initial_parent_slot >= slots_.size() || !slots_[initial_parent_slot].occupied) return;
  if (!slots_[initial_parent_slot].job.extra || slots_[initial_parent_slot].job.extra->dependents.empty()) return;

  RmVector<uint32_t> stack;
  stack.push_back(initial_parent_slot);

  while (!stack.empty()) {
    uint32_t pslot = stack.back();
    stack.pop_back();
    if (pslot >= slots_.size() || !slots_[pslot].occupied) continue;
    JobExtra* pex = slots_[pslot].job.extra;
    if (!pex || pex->dependents.empty()) continue;
    RmString parent_id = ToRmString(slots_[pslot].job.job_id.View());
    for (const SlotRef& ref : TakeOrderedDependents(*pex)) {
      if (!IsValidRef(ref.slot_id, ref.gen)) continue;
      JobRecord& child = slots_[ref.slot_id].job;
      if (child.state != JobState::kPending) continue;

      if (child.on_dep_fail == OnDepFail::kIgnore) {
        ResolveDependency(ref.slot_id, parent_id, now_ms, unblocked_ready, unblocked_delayed);
      } else {
        // Cascade to DEAD: also detach child from any OTHER remaining parents
        RemoveUnresolvedDep(child, parent_id);
        DetachCancelledChildFromParents(ref.slot_id, ref.gen);
        DecCount(JobState::kPending);
        child.state = JobState::kDead;
        JobExtra* cex = child.EnsureExtra();
        cex->completed_at_ms = now_ms;
        cex->last_error = ToRmString("dependency failed: ");
        cex->last_error.append(parent_id.data(), parent_id.size());
        IncCount(JobState::kDead);
        PushDlq(ref.slot_id);
        ClearLifecycleDedup(ref.slot_id);
        stats_.dead_lettered++;
        stats_.dag_cascaded_dead++;
        if (cascaded_dead) (*cascaded_dead)++;
        stack.push_back(ref.slot_id);
      }
    }
  }
}

// Resolve against the pre-eviction queue. IDs borrow opts until commit because
// terminal parents can be evicted and their slots reused for the new job.
struct QueueEngine::EnqueueParents {
  std::vector<std::string_view> ids;
  std::vector<uint32_t> active_slots;
  std::string_view first_failed;
};

QErr QueueEngine::CollectEnqueueParents(const EnqueueOpts& opts, std::string_view job_id,
                                        EnqueueParents& parents) const {
  std::unordered_set<std::string_view> seen;
  seen.reserve(opts.depends_on.size());
  parents.ids.reserve(opts.depends_on.size());
  for (const auto& id : opts.depends_on) {
    if (id.empty()) return QErr::kInvalidArg;
    if (id == job_id) return QErr::kDepCycle;
    if (!seen.insert(id).second) continue;
    uint32_t pslot = FindSlot(id);
    if (pslot == kNoSlot) return QErr::kDepNotFound;
    parents.ids.push_back(id);
    JobState state = slots_[pslot].job.state;
    if (state == JobState::kCompleted) continue;
    if (state == JobState::kDead || state == JobState::kCancelled) {
      // Keep the first failure but still validate every remaining dependency.
      if (opts.on_dep_fail == OnDepFail::kFail && parents.first_failed.empty()) parents.first_failed = id;
    } else {
      parents.active_slots.push_back(pslot);
    }
  }
  return QErr::kOk;
}

uint32_t QueueEngine::CreateEnqueuedJob(const EnqueueOpts& opts, std::string_view job_id, const EnqueueParents& parents,
                                        int64_t now_ms) {
  uint32_t slot_id = AllocSlot();
  JobRecord& job = slots_[slot_id].job;
  job.job_id.assign(job_id);
  job.payload.assign(opts.payload);
  job.priority = opts.priority;
  job.create_seq = ++next_create_seq_;
  job.created_at_ms = now_ms;
  job.delay_ms = opts.delay_ms;
  job.max_attempts = opts.max_attempts;
  job.backoff_type = opts.backoff_type;
  if (opts.backoff_type != BackoffType::kNone &&
      (opts.backoff_base_ms != 0 || opts.backoff_max_ms != kDefaultBackoffMaxMs)) {
    JobExtra* ex = job.EnsureExtra();
    ex->backoff_base_ms = opts.backoff_base_ms;
    ex->backoff_max_ms = opts.backoff_max_ms;
  }
  job.lease_ttl_ms = opts.lease_ttl_ms;
  if (!opts.dedup_key.empty()) {
    job.EnsureExtra()->dedup_key = ToRmString(opts.dedup_key);
    job.SetHasLifecycleDedup(opts.dedup_ttl_ms == 0);
  } else {
    job.SetHasLifecycleDedup(false);
  }
  job.on_dep_fail = parents.ids.empty() ? OnDepFail::kFail : opts.on_dep_fail;
  job.SetKeepCompleted(opts.keep_completed);
  if (!parents.ids.empty()) {
    JobExtra* ex = job.EnsureExtra();
    ex->deps.reserve(parents.ids.size());
    for (const auto& dep_id : parents.ids) {
      ex->deps.push_back(ToRmString(dep_id));
    }
  }

  id_index_.Insert(slots_, job.job_id.View(), slot_id);

  if (!parents.first_failed.empty()) {
    job.state = JobState::kDead;
    JobExtra* ex = job.EnsureExtra();
    ex->completed_at_ms = now_ms;
    ex->last_error = ToRmString("dependency failed: ");
    ex->last_error.append(parents.first_failed.data(), parents.first_failed.size());
    IncCount(JobState::kDead);
    PushDlq(slot_id);
    stats_.dead_lettered++;
    stats_.dag_cascaded_dead++;
  } else if (!parents.active_slots.empty()) {
    AttachPendingParents(slot_id, parents.active_slots);
  } else {
    ScheduleRunnable(slot_id, opts.delay_ms, now_ms);
  }
  return slot_id;
}

EnqueueResult QueueEngine::Enqueue(const EnqueueOpts& opts, int64_t now_ms, const QueueLimits& limits,
                                   bool force_evict_terminals) {
  EnqueueResult res;
  if (!ValidEnqueueOptions(opts)) {
    res.err = QErr::kInvalidArg;
    return res;
  }

  // A duplicate only affects local hit accounting, even if the queue is full.
  int64_t expire_at_ms = 0;
  bool has_stale_dedup = false;
  if (!opts.dedup_key.empty()) {
    if (opts.dedup_ttl_ms > 0) {
      expire_at_ms = SaturatingAddI64(now_ms, opts.dedup_ttl_ms);
      if (expire_at_ms <= 0) {  // Zero is reserved for lifecycle dedup.
        res.err = QErr::kInvalidArg;
        return res;
      }
    }
    auto it = dedup_map_.find(std::string_view(opts.dedup_key));
    if (it != dedup_map_.end()) {
      if (IsDedupActive(it->second, now_ms)) {
        local_dedup_hits_++;
        res.job_id.assign(it->second.job_id.data(), it->second.job_id.size());
        res.state = EffectiveDedupState(it->second);
        res.is_duplicate = true;
        return res;
      }
      has_stale_dedup = true;
    }
  }

  // Borrow the explicit ID or format the candidate in place. Reserve 'j' plus every decimal digit of a uint64_t.
  char generated[std::numeric_limits<uint64_t>::digits10 + 2];
  uint64_t candidate_seq = next_job_seq_;
  std::string_view job_id = opts.job_id;
  if (job_id.empty()) {
    generated[0] = 'j';
    do {
      auto end = std::to_chars(generated + 1, generated + sizeof(generated), ++candidate_seq).ptr;
      job_id = std::string_view(generated, end - generated);
    } while (FindSlot(job_id) != kNoSlot);
  } else if (FindSlot(job_id) != kNoSlot) {
    res.err = QErr::kJobExists;
    return res;
  }

  EnqueueParents parents;
  if (!opts.depends_on.empty()) {
    res.err = CollectEnqueueParents(opts, job_id, parents);
    if (res.err != QErr::kOk) return res;
  }
  bool need_evict = force_evict_terminals;
  if (limits.enforce_max_jobs && counts_.TotalLive() >= limits.max_jobs) {
    uint32_t needed = counts_.TotalLive() - limits.max_jobs + 1;
    if (!HasEnoughEvictableTerminals(now_ms, limits, needed)) {
      res.err = QErr::kMaxJobsExceeded;
      return res;
    }
    need_evict = true;
  }

  // Finish the reply's ID allocation before changing the queue.
  res.job_id = job_id;
  // Replay can request cleanup independently of its local limits.
  if (need_evict) {
    EvictTerminalsIfNeeded(now_ms, limits, kDefaultInlineEvictLimit, &res.evicted_terminals);
  }
  if (has_stale_dedup) {
    auto dit = dedup_map_.find(std::string_view(opts.dedup_key));
    if (dit != dedup_map_.end()) dedup_map_.erase(dit);
  }

  next_job_seq_ = candidate_seq;
  const uint32_t slot_id = CreateEnqueuedJob(opts, job_id, parents, now_ms);
  if (!opts.dedup_key.empty()) RegisterDedup(slot_id, expire_at_ms);
  if (!dedup_heap_.empty() && dedup_heap_.front().expire_at_ms <= now_ms) {
    ExpireDedupEntries(now_ms, 8, nullptr);
  }

  stats_.enqueued++;
  res.state = slots_[slot_id].job.state;
  res.became_ready = res.state == JobState::kReady;
  return res;
}

size_t QueueEngine::DequeueViews(uint32_t count, std::string_view worker_id, int64_t lease_ttl_override_ms,
                                 int64_t now_ms, const QueueLimits& limits, DequeuedJobView* out, TickResult* tick_out,
                                 uint64_t lease_seed) {
  if (count == 0 || paused_) return 0;

  if (HasDueBackgroundWork(now_ms, limits)) {
    TickResult tr = Tick(now_ms, kDefaultInlineTickBatch, limits);
    if (tick_out) *tick_out = tr;
  } else if (tick_out) {
    *tick_out = TickResult{};
  }

  if (counts_.ready == 0) return 0;

  const uint32_t target = std::min(count, counts_.ready);
  if (lease_heap_.capacity() < lease_heap_.size() + target) {
    lease_heap_.reserve(lease_heap_.size() + target);
  }

  size_t got = 0;
  const bool has_worker = !worker_id.empty();
  while (got < count && !ready_heap_.empty()) {
    ReadyEntry top = ready_heap_.front();
    std::pop_heap(ready_heap_.begin(), ready_heap_.end(), ReadyCmp{});
    ready_heap_.pop_back();

    if (top.slot_id >= slots_.size() || !slots_[top.slot_id].occupied) continue;
    JobRecord& job = slots_[top.slot_id].job;
    if (job.state != JobState::kReady || job.ready_seq != top.ready_seq) continue;

    DecCount(JobState::kReady);
    job.state = JobState::kActive;
    job.attempts++;
    if (next_lease_id_ == 0) next_lease_id_ = lease_seed;
    if (++next_lease_id_ == 0) next_lease_id_ = 1;
    job.lease_id = next_lease_id_;
    int64_t ttl = lease_ttl_override_ms > 0
                      ? lease_ttl_override_ms
                      : (job.lease_ttl_ms > 0 ? job.lease_ttl_ms : limits.default_lease_ttl_ms);
    job.active_ttl_ms = ttl;
    job.lease_expire_at_ms = SaturatingAddI64(now_ms, ttl);
    if (has_worker) {
      job.worker_id.assign(worker_id);
    } else {
      job.worker_id.clear();
    }
    IncCount(JobState::kActive);
    PushLease(top.slot_id);
    stats_.dequeued++;

    out[got++] = DequeuedJobView{job.job_id.View(), job.payload.View(), job.lease_id,          job.attempts,
                                 job.max_attempts,  job.priority,       job.lease_expire_at_ms};
  }

  MaybeCompactReadyHeap();
  return got;
}

std::vector<DequeuedJob> QueueEngine::Dequeue(uint32_t count, std::string_view worker_id, int64_t lease_ttl_override_ms,
                                              int64_t now_ms, const QueueLimits& limits, TickResult* tick_out,
                                              uint64_t lease_seed) {
  std::vector<DequeuedJob> out;
  if (count == 0 || paused_) return out;

  DequeuedJobView stack_views[64];
  std::vector<DequeuedJobView> heap_views;
  DequeuedJobView* buf = stack_views;
  if (count > 64) {
    heap_views.resize(count);
    buf = heap_views.data();
  }
  size_t got = DequeueViews(count, worker_id, lease_ttl_override_ms, now_ms, limits, buf, tick_out, lease_seed);
  if (got == 0) return out;

  out.reserve(got);
  for (size_t i = 0; i < got; ++i) {
    auto& dj = out.emplace_back();
    dj.job_id.assign(buf[i].job_id.data(), buf[i].job_id.size());
    dj.payload.assign(buf[i].payload.data(), buf[i].payload.size());
    dj.lease_id = buf[i].lease_id;
    dj.attempts = buf[i].attempts;
    dj.max_attempts = buf[i].max_attempts;
    dj.priority = buf[i].priority;
    dj.lease_expire_at_ms = buf[i].lease_expire_at_ms;
  }
  return out;
}

QErr QueueEngine::CheckLease(uint32_t slot_id, uint64_t lease_id, bool check_lease, int64_t now_ms) const {
  if (slot_id == kNoSlot) return QErr::kJobNotFound;
  const JobRecord& job = slots_[slot_id].job;
  if (job.state != JobState::kActive) return QErr::kInvalidState;
  if (check_lease && job.lease_id != lease_id) return QErr::kLeaseMismatch;
  if (now_ms >= job.lease_expire_at_ms) return QErr::kLeaseExpired;
  return QErr::kOk;
}

AckResult QueueEngine::Ack(std::string_view job_id, uint64_t lease_id, bool check_lease,
                           std::string_view result_payload, int64_t now_ms, const QueueLimits& limits) {
  AckResult res;
  uint32_t slot_id = FindSlot(job_id);
  res.err = CheckLease(slot_id, lease_id, check_lease, now_ms);
  if (res.err != QErr::kOk) return res;
  JobRecord& job = slots_[slot_id].job;

  DecCount(JobState::kActive);
  job.lease_id = 0;
  job.active_ttl_ms = 0;
  job.lease_expire_at_ms = 0;
  job.worker_id.clear();
  stats_.acked++;

  ClearLifecycleDedup(slot_id);
  HandleParentCompleted(job, now_ms, res);

  if (!job.KeepCompleted() || (limits.completed_ttl_ms == 0 && limits.max_completed == 0)) {
    job.state = JobState::kCompleted;
    IncCount(JobState::kCompleted);
    FreeSlot(slot_id);
  } else {
    JobExtra* ex = job.EnsureExtra();
    ex->result.assign(result_payload);
    ex->completed_at_ms = now_ms;
    ex->terminal_expire_at_ms =
        limits.completed_ttl_ms > 0 ? SaturatingAddI64(now_ms, limits.completed_ttl_ms) : kNoExpirySentinel;
    job.state = JobState::kCompleted;
    IncCount(JobState::kCompleted);
    PushTerminal(slot_id);
    EvictTerminalsIfNeeded(now_ms, limits, kDefaultInlineEvictLimit, nullptr);
  }

  MaybeCompactLeaseHeap();
  res.err = QErr::kOk;
  return res;
}

NackResult QueueEngine::Nack(std::string_view job_id, uint64_t lease_id, bool check_lease, std::string_view error_msg,
                             int64_t delay_override_ms, bool force_dead, int64_t now_ms,
                             const QueueLimits& /*limits*/) {
  NackResult res;
  uint32_t slot_id = FindSlot(job_id);
  res.err = CheckLease(slot_id, lease_id, check_lease, now_ms);
  if (res.err != QErr::kOk) return res;
  JobRecord& job = slots_[slot_id].job;

  DecCount(JobState::kActive);
  job.lease_id = 0;
  job.active_ttl_ms = 0;
  job.lease_expire_at_ms = 0;
  job.worker_id.clear();
  if (!error_msg.empty()) {
    job.EnsureExtra()->last_error.assign(error_msg);
  }
  stats_.nacked++;

  if (force_dead || job.attempts >= job.max_attempts) {
    job.state = JobState::kDead;
    job.EnsureExtra()->completed_at_ms = now_ms;
    IncCount(JobState::kDead);
    PushDlq(slot_id);
    ClearLifecycleDedup(slot_id);
    stats_.dead_lettered++;
    HandleParentFailed(slot_id, now_ms, &res.cascaded_dead, &res.unblocked_ready, &res.unblocked_delayed);
    res.new_state = JobState::kDead;
    res.next_visible_at_ms = 0;
  } else {
    int64_t retry_delay = delay_override_ms >= 0 ? delay_override_ms : ComputeRetryDelayMs(job);
    if (retry_delay > 0) {
      job.state = JobState::kDelayed;
      job.visible_at_ms = SaturatingAddI64(now_ms, retry_delay);
      IncCount(JobState::kDelayed);
      PushDelay(slot_id);
      res.new_state = JobState::kDelayed;
      res.next_visible_at_ms = job.visible_at_ms;
    } else {
      job.state = JobState::kReady;
      job.visible_at_ms = now_ms;
      job.ready_seq = ++next_ready_seq_;
      IncCount(JobState::kReady);
      PushReady(slot_id);
      res.new_state = JobState::kReady;
      res.next_visible_at_ms = now_ms;
    }
  }

  MaybeCompactLeaseHeap();
  res.err = QErr::kOk;
  return res;
}

QErr QueueEngine::Renew(std::string_view job_id, uint64_t lease_id, int64_t ttl_override_ms, int64_t now_ms,
                        const QueueLimits& limits, int64_t* new_expire_at_ms, int64_t* effective_ttl_ms, bool* changed) {
  if (changed) *changed = false;
  if (ttl_override_ms < 0) return QErr::kInvalidArg;
  uint32_t slot_id = FindSlot(job_id);
  QErr err = CheckLease(slot_id, lease_id, true, now_ms);
  if (err != QErr::kOk) return err;
  JobRecord& job = slots_[slot_id].job;

  // An implicit heartbeat reuses the delivery TTL and never shortens the current deadline.
  int64_t ttl = ttl_override_ms > 0 ? ttl_override_ms : job.active_ttl_ms;
  if (ttl == 0) ttl = job.lease_ttl_ms > 0 ? job.lease_ttl_ms : limits.default_lease_ttl_ms;
  int64_t deadline = SaturatingAddI64(now_ms, ttl);
  if (ttl_override_ms == 0 && deadline <= job.lease_expire_at_ms) {
    if (new_expire_at_ms) *new_expire_at_ms = job.lease_expire_at_ms;
    if (effective_ttl_ms) *effective_ttl_ms = ttl;
    return QErr::kOk;
  }
  if (deadline != job.lease_expire_at_ms || job.active_ttl_ms != ttl) {
    if (changed) *changed = true;
    job.active_ttl_ms = ttl;
    job.lease_expire_at_ms = deadline;
    PushLease(slot_id);
    MaybeCompactLeaseHeap();
  }
  if (new_expire_at_ms) *new_expire_at_ms = job.lease_expire_at_ms;
  if (effective_ttl_ms) *effective_ttl_ms = ttl;
  return QErr::kOk;
}

CancelResult QueueEngine::Cancel(std::string_view job_id, bool force_active, int64_t now_ms,
                                 const QueueLimits& limits) {
  CancelResult res;
  uint32_t slot_id = FindSlot(job_id);
  if (slot_id == kNoSlot) {
    res.err = QErr::kJobNotFound;
    return res;
  }
  uint32_t slot_gen = slots_[slot_id].gen;
  JobRecord& job = slots_[slot_id].job;
  bool cancellable = (job.state == JobState::kPending || job.state == JobState::kDelayed ||
                      job.state == JobState::kReady || (force_active && job.state == JobState::kActive));
  if (!cancellable) {
    res.err = QErr::kInvalidState;
    return res;
  }

  JobState old_state = job.state;
  if (old_state == JobState::kPending) {
    DetachCancelledChildFromParents(slot_id, slot_gen);
  }
  DecCount(old_state);
  job.lease_id = 0;
  job.active_ttl_ms = 0;
  job.lease_expire_at_ms = 0;
  job.worker_id.clear();
  stats_.cancelled++;
  ClearLifecycleDedup(slot_id);

  HandleParentFailed(slot_id, now_ms, &res.cascaded_dead, &res.unblocked_ready, &res.unblocked_delayed);

  if (!job.KeepCompleted() || (limits.completed_ttl_ms == 0 && limits.max_completed == 0)) {
    job.state = JobState::kCancelled;
    IncCount(JobState::kCancelled);
    FreeSlot(slot_id);
  } else {
    JobExtra* ex = job.EnsureExtra();
    ex->completed_at_ms = now_ms;
    ex->terminal_expire_at_ms =
        limits.completed_ttl_ms > 0 ? SaturatingAddI64(now_ms, limits.completed_ttl_ms) : kNoExpirySentinel;
    job.state = JobState::kCancelled;
    IncCount(JobState::kCancelled);
    PushTerminal(slot_id);
    EvictTerminalsIfNeeded(now_ms, limits, kDefaultInlineEvictLimit, nullptr);
  }

  if (old_state == JobState::kReady) MaybeCompactReadyHeap();
  if (old_state == JobState::kDelayed) MaybeCompactDelayHeap();
  if (old_state == JobState::kActive) MaybeCompactLeaseHeap();

  res.err = QErr::kOk;
  return res;
}

// Consume the validated heap head. The tick budget also pays for any DAG transitions.
uint32_t QueueEngine::ExpireDueLease(int64_t now_ms, TickResult& res) {
  const uint32_t slot_id = lease_heap_.front().slot_id;
  PopHeapTop(lease_heap_, TimeMinCmp{});

  JobRecord& job = slots_[slot_id].job;
  DecCount(JobState::kActive);
  job.lease_id = 0;
  job.active_ttl_ms = 0;
  job.lease_expire_at_ms = 0;
  JobExtra* ex = job.EnsureExtra();
  job.worker_id.clear();
  ex->last_error.assign("lease expired");
  stats_.expired_leases++;

  if (job.attempts >= job.max_attempts) {
    job.state = JobState::kDead;
    ex->completed_at_ms = now_ms;
    IncCount(JobState::kDead);
    PushDlq(slot_id);
    ClearLifecycleDedup(slot_id);
    stats_.dead_lettered++;
    res.leases_dead_lettered++;
    uint32_t prev_cascaded = res.cascaded_dead;
    uint32_t prev_ur = res.unblocked_ready;
    uint32_t prev_ud = res.unblocked_delayed;
    HandleParentFailed(slot_id, now_ms, &res.cascaded_dead, &res.unblocked_ready, &res.unblocked_delayed);
    return 1u + (res.cascaded_dead - prev_cascaded) + (res.unblocked_ready - prev_ur) +
           (res.unblocked_delayed - prev_ud);
  }
  int64_t retry_delay = ComputeRetryDelayMs(job);
  if (retry_delay > 0) {
    job.state = JobState::kDelayed;
    job.visible_at_ms = SaturatingAddI64(now_ms, retry_delay);
    IncCount(JobState::kDelayed);
    PushDelay(slot_id);
    res.leases_requeued_delayed++;
  } else {
    job.state = JobState::kReady;
    job.visible_at_ms = now_ms;
    job.ready_seq = ++next_ready_seq_;
    IncCount(JobState::kReady);
    PushReady(slot_id);
    res.leases_requeued_ready++;
  }
  return 1u;
}

void QueueEngine::RunTickTransitions(int64_t now_ms, uint32_t budget, TickResult& res) {
  auto promote_delay = [&]() {
    const uint32_t slot_id = delay_heap_.front().slot_id;
    PopHeapTop(delay_heap_, TimeMinCmp{});

    JobRecord& job = slots_[slot_id].job;
    DecCount(JobState::kDelayed);
    job.state = JobState::kReady;
    job.ready_seq = ++next_ready_seq_;
    IncCount(JobState::kReady);
    PushReady(slot_id);
    ++res.delayed_promoted;
    ++stats_.delayed_promoted;
  };

  const uint32_t half_hi = (budget + 1) / 2;
  const uint32_t half_lo = budget / 2;
  uint32_t remaining = budget;
  uint32_t delays = 0;
  while (remaining > 0) {
    const auto* delay = PeekDelay(now_ms);
    const auto* lease = PeekLease(now_ms);
    if (!delay && !lease) break;

    // When both queues are backlogged, reserve half for each. Otherwise
    // choose by deadline, breaking ties with the persisted transition counts.
    bool pick_lease = !delay;
    if (delay && lease) {
      const uint32_t leases = budget - remaining - delays;
      if (delays >= half_hi && leases < half_lo) {
        pick_lease = true;
      } else if (leases >= half_hi && delays < half_lo) {
        pick_lease = false;
      } else if (lease->at_ms != delay->at_ms) {
        pick_lease = lease->at_ms < delay->at_ms;
      } else {
        pick_lease = ((stats_.delayed_promoted + stats_.expired_leases) & 1u) == 0;
      }
    }

    if (pick_lease) {
      // An atomic dependency cascade can cost more than the remaining budget.
      const uint32_t cost = ExpireDueLease(now_ms, res);
      if (cost >= remaining) break;
      remaining -= cost;
    } else {
      promote_delay();
      ++delays;
      --remaining;
    }
  }
}

namespace {

struct CleanupSlice {
  uint32_t budget = 0;
  bool dedup_first = false;
};

// A nonempty slice consumes work immediately, so its next phase is persisted
// together with the mutations. Phase 0 selects transitions, 1 terminals, 2 dedup.
CleanupSlice PlanCleanup(uint32_t limit, bool reserve_transitions, bool terminals, bool dedup, uint8_t& phase) {
  if (!terminals && !dedup) return {};
  if (reserve_transitions && limit == 1) {
    // Rotate through the three kinds of work, skipping unavailable cleanup.
    if (phase == 0 || (phase == 2 && !dedup)) {
      phase = terminals ? 1 : 2;
      return {};
    }
    const bool take_terminal = phase == 1 && terminals;
    phase = take_terminal && dedup ? 2 : 0;
    return {1, !take_terminal};
  }

  if (reserve_transitions) {
    // At LIMIT 2 reserve one unit for each side. Larger batches keep room
    // for both a delayed promotion and a lease expiry.
    const uint32_t kinds = terminals && dedup ? 2u : 1u;
    const uint32_t per_kind = std::max(1u, limit / 8);
    limit = limit == 2 ? 1 : std::min(kinds * per_kind, limit - 2);
  }
  if (!terminals || !dedup) return {limit, dedup};
  const bool dedup_first = phase == 2;
  if (limit % 2 != 0) phase = dedup_first ? 1 : 2;
  return {limit, dedup_first};
}

}  // namespace

uint32_t QueueEngine::RunTickCleanup(int64_t now_ms, uint32_t budget, const QueueLimits& limits,
                                     bool reserve_transitions, TickResult& res) {
  const bool terminals = HasDueTerminal(now_ms, limits);
  const auto* entry = PeekDedup();
  const bool dedup = entry && entry->expire_at_ms <= now_ms;
  const auto slice = PlanCleanup(budget, reserve_transitions, terminals, dedup, tick_rr_phase_);
  if (!slice.budget) return 0;

  uint32_t remaining = slice.budget;
  auto spend = [&](bool expire_dedup, uint32_t share) {
    auto& count = expire_dedup ? res.dedups_expired : res.terminals_evicted;
    const uint32_t before = count;
    if (expire_dedup)
      ExpireDedupEntries(now_ms, share, &count);
    else
      EvictTerminalsIfNeeded(now_ms, limits, share, &count);
    remaining -= count - before;
  };

  if (!terminals || !dedup) {
    spend(slice.dedup_first, remaining);
  } else {
    // The first kind gets the odd unit. Hand unused capacity to the other
    // kind, then give the first kind a chance to consume any remainder.
    spend(slice.dedup_first, (remaining + 1) / 2);
    if (remaining) spend(!slice.dedup_first, remaining);
    if (remaining) spend(slice.dedup_first, remaining);
  }
  return slice.budget - remaining;
}

TickResult QueueEngine::Tick(int64_t now_ms, uint32_t batch_limit, const QueueLimits& limits) {
  TickResult res;
  if (batch_limit == 0) batch_limit = kDefaultTickBatchLimit;

  // Only a competing cleanup needs an advance look at transition deadlines.
  // Otherwise the transition loop can inspect each heap just once.
  bool transitions = !delay_heap_.empty() || !lease_heap_.empty();
  const bool cleanup_pending = !terminal_heap_.empty() || !dedup_heap_.empty();
  if (!transitions && !cleanup_pending) return res;
  uint32_t used = 0;
  if (cleanup_pending) {
    transitions = PeekDelay(now_ms) || PeekLease(now_ms);
    used = RunTickCleanup(now_ms, batch_limit, limits, transitions, res);
  }
  if (transitions && used < batch_limit) {
    RunTickTransitions(now_ms, batch_limit - used, res);
    used = res.TotalWork();
  }
  if (cleanup_pending && used > 0 && used < batch_limit) {
    RunTickCleanup(now_ms, batch_limit - used, limits, false, res);
  }

  MaybeCompactDelayHeap();
  MaybeCompactLeaseHeap();
  return res;
}

bool QueueEngine::Pause() {
  bool was = paused_;
  paused_ = true;
  return !was;
}

bool QueueEngine::Resume() {
  bool was = paused_;
  paused_ = false;
  return was;
}

JobSnapshot QueueEngine::BuildSnapshot(uint32_t slot_id) const {
  const JobRecord& job = slots_[slot_id].job;
  JobSnapshot s;
  s.job_id.assign(job.job_id.data(), job.job_id.size());
  s.payload.assign(job.payload.data(), job.payload.size());
  std::string_view res_sv = job.ResultView();
  s.result.assign(res_sv.data(), res_sv.size());
  std::string_view err_sv = job.LastErrorView();
  s.last_error.assign(err_sv.data(), err_sv.size());
  std::string_view w_sv = job.WorkerIdView();
  s.worker_id.assign(w_sv.data(), w_sv.size());
  std::string_view dk_sv = job.DedupKeyView();
  s.dedup_key.assign(dk_sv.data(), dk_sv.size());
  s.state = job.state;
  s.priority = job.priority;
  s.ready_seq = job.ready_seq;
  s.created_at_ms = job.created_at_ms;
  s.visible_at_ms = job.visible_at_ms;
  s.delay_ms = job.delay_ms;
  s.completed_at_ms = job.CompletedAtMs();
  s.attempts = job.attempts;
  s.max_attempts = job.max_attempts;
  s.backoff_type = job.backoff_type;
  s.backoff_base_ms = job.BackoffBaseMs();
  s.backoff_max_ms = job.BackoffMaxMs();
  s.lease_id = job.lease_id;
  s.lease_ttl_ms = job.active_ttl_ms > 0 ? job.active_ttl_ms : job.lease_ttl_ms;
  s.lease_expire_at_ms = job.lease_expire_at_ms;
  s.pending_deps = job.PendingDeps();
  s.on_dep_fail = job.on_dep_fail;
  s.keep_completed = job.KeepCompleted();
  if (job.extra) {
    s.deps.reserve(job.extra->deps.size());
    for (const auto& d : job.extra->deps) {
      s.deps.emplace_back(d.data(), d.size());
    }
    s.dependents.reserve(job.extra->dependents.size());
    uint64_t last_seq = 0;
    bool ordered = true;
    for (const SlotRef& ref : job.extra->dependents) {
      if (IsValidRef(ref.slot_id, ref.gen) && slots_[ref.slot_id].job.state == JobState::kPending) {
        uint64_t seq = slots_[ref.slot_id].job.create_seq;
        if (seq < last_seq) ordered = false;
        last_seq = seq;
        const auto& cid = slots_[ref.slot_id].job.job_id;
        s.dependents.emplace_back(cid.data(), cid.size());
      }
    }
    if (!ordered) {
      // Replayed children may have been reattached after newer ones. Match the order after restore.
      auto seq = [&](const auto& id) { return slots_[FindSlot(id)].job.create_seq; };
      std::sort(s.dependents.begin(), s.dependents.end(),
                [&](const auto& a, const auto& b) { return seq(a) < seq(b); });
    }
  }
  return s;
}

bool QueueEngine::GetJob(std::string_view job_id, JobSnapshot* out) const {
  uint32_t slot_id = FindSlot(job_id);
  if (slot_id == kNoSlot) return false;
  if (out) *out = BuildSnapshot(slot_id);
  return true;
}

size_t QueueEngine::FreeSlotRetainedHeapBytes() const {
  size_t retained = 0;
  for (const auto& slot : slots_) {
    if (slot.occupied) continue;
    retained += slot.job.HeapBytes();
  }
  return retained;
}

size_t QueueEngine::ParentDependentsVectorSize(std::string_view job_id) const {
  uint32_t slot_id = FindSlot(job_id);
  if (slot_id == kNoSlot) return 0;
  const JobExtra* ex = slots_[slot_id].job.extra;
  return ex ? ex->dependents.size() : 0;
}

int64_t QueueEngine::NextWakeMs() const {
  int64_t best = kNoExpirySentinel;
  if (const auto* entry = PeekDelay(kNoExpirySentinel)) best = entry->at_ms;
  if (const auto* entry = PeekLease(kNoExpirySentinel)) best = std::min(best, entry->at_ms);
  if (const auto* entry = PeekTerminal()) best = std::min(best, entry->at_ms);
  if (const auto* entry = PeekDedup()) best = std::min(best, entry->expire_at_ms);
  return best;
}

QueueInfoSnapshot QueueEngine::GetInfo() const {
  QueueInfoSnapshot info;
  info.pending = counts_.pending;
  info.delayed = counts_.delayed;
  info.ready = counts_.ready;
  info.active = counts_.active;
  info.completed = counts_.completed;
  info.dead = counts_.dead;
  info.cancelled = counts_.cancelled;
  info.dedup_entries = static_cast<uint32_t>(dedup_map_.size());
  info.paused = paused_;
  int64_t nw = NextWakeMs();
  info.next_wake_ms = (nw == kNoExpirySentinel) ? 0 : nw;
  info.stats = stats_;
  info.stats.dedup_hits = local_dedup_hits_;
  return info;
}

std::vector<JobSnapshot> QueueEngine::DlqList(uint32_t offset, uint32_t count) const {
  std::vector<JobSnapshot> out;
  if (count == 0 || counts_.dead == 0) return out;
  for (uint32_t i = dlq_head_; i != kNoSlot; i = slots_[i].job.extra ? slots_[i].job.extra->dlq_next : kNoSlot) {
    if (offset > 0) {
      --offset;
      continue;
    }
    out.push_back(BuildSnapshot(i));
    if (out.size() >= count) break;
  }
  return out;
}

uint32_t QueueEngine::DlqReplayByIds(const std::vector<std::string>& ids, int64_t delay_ms, int64_t now_ms,
                                     bool* any_became_ready, ReplayPolicy policy) {
  if (delay_ms < 0) delay_ms = 0;
  uint32_t replayed = 0;
  bool ready_flag = false;
  for (const auto& id : ids) {
    uint32_t slot_id = FindSlot(id);
    if (slot_id == kNoSlot) continue;
    if (TryReplayDeadSlot(slot_id, delay_ms, now_ms, &ready_flag, policy)) {
      replayed++;
    }
  }
  if (any_became_ready) *any_became_ready = ready_flag;
  return replayed;
}

uint32_t QueueEngine::DlqReplayCount(uint32_t count, int64_t delay_ms, int64_t now_ms, bool* any_became_ready,
                                     std::vector<std::string>* replayed_ids, ReplayPolicy policy) {
  if (count == 0 || counts_.dead == 0) {
    if (any_became_ready) *any_became_ready = false;
    return 0;
  }
  if (delay_ms < 0) delay_ms = 0;
  uint32_t replayed = 0;
  bool ready_flag = false;
  for (uint32_t i = dlq_head_; i != kNoSlot && replayed < count;) {
    uint32_t next = slots_[i].job.extra ? slots_[i].job.extra->dlq_next : kNoSlot;  // Replay unlinks this node.
    if (TryReplayDeadSlot(i, delay_ms, now_ms, &ready_flag, policy)) {
      if (replayed_ids) {
        const auto& id = slots_[i].job.job_id;
        replayed_ids->emplace_back(id.data(), id.size());
      }
      replayed++;
    }
    i = next;
  }
  if (any_became_ready) *any_became_ready = ready_flag;
  return replayed;
}

uint32_t QueueEngine::DlqPurge(uint32_t count, bool purge_all, std::vector<std::string>* purged_ids) {
  if (counts_.dead == 0 || (!purge_all && count == 0)) return 0;
  uint32_t limit = purge_all ? counts_.dead : count;
  uint32_t purged = 0;
  while (dlq_head_ != kNoSlot && purged < limit) {
    if (purged_ids) {
      const auto& id = slots_[dlq_head_].job.job_id;
      purged_ids->emplace_back(id.data(), id.size());
    }
    FreeSlot(dlq_head_);
    purged++;
  }
  return purged;
}

size_t QueueEngine::MemoryUsage() const {
  size_t mem = sizeof(QueueEngine);
  mem += slots_.HeapBytes();
  mem += free_slots_.HeapBytes();
  mem += ready_heap_.HeapBytes();
  mem += delay_heap_.HeapBytes();
  mem += lease_heap_.HeapBytes();
  mem += terminal_heap_.HeapBytes();
  mem += dedup_heap_.HeapBytes();
  for (const auto& entry : dedup_heap_) {
    mem += entry.key.HeapBytes();
  }
  mem += id_index_.HeapBytes();
  mem += dedup_map_.HeapBytes();
  for (const auto& kv : dedup_map_) {
    mem += kv.first.HeapBytes() + kv.second.job_id.HeapBytes();
  }
  for (const auto& slot : slots_) {
    if (!slot.occupied) continue;
    mem += slot.job.HeapBytes();
  }
  return mem;
}

bool QueueEngine::DefragStep(DefragAllocFn fn, DefragShouldStopFn should_stop, void* ctx, uint64_t* cursor) noexcept {
  if (!fn) return true;
  constexpr uint64_t kPhaseShift = 56;
  constexpr uint64_t kIndexMask = (1ULL << kPhaseShift) - 1;
  constexpr size_t kCheckInterval = 256;

  uint64_t cur = cursor ? *cursor : 0;
  uint64_t phase = cur >> kPhaseShift;
  size_t idx = static_cast<size_t>(cur & kIndexMask);

  if (phase == 0) {
    free_slots_.Defrag(fn, ctx);
    ready_heap_.Defrag(fn, ctx);
    delay_heap_.Defrag(fn, ctx);
    lease_heap_.Defrag(fn, ctx);
    terminal_heap_.Defrag(fn, ctx);
    dedup_heap_.Defrag(fn, ctx);
    phase = 1;
    idx = 0;
    if (should_stop && should_stop(ctx)) {
      if (cursor) *cursor = (phase << kPhaseShift) | static_cast<uint64_t>(idx);
      return false;
    }
  }

  if (phase == 1) {
    id_index_.Defrag(fn, ctx);
    phase = 2;
    idx = 0;
    if (should_stop && should_stop(ctx)) {
      if (cursor) *cursor = (phase << kPhaseShift) | static_cast<uint64_t>(idx);
      return false;
    }
  }

  if (phase == 2) {
    if (!dedup_map_.DefragStep(fn, should_stop, ctx, &idx, kCheckInterval)) {
      if (cursor) *cursor = (phase << kPhaseShift) | static_cast<uint64_t>(idx);
      return false;
    }
    phase = 3;
    idx = 0;
  }

  if (phase == 3) {
    size_t work = 0;
    for (; idx < slots_.size(); ++idx) {
      slots_[idx].Defrag(fn, ctx);
      if (++work >= kCheckInterval) {
        work = 0;
        if (should_stop && should_stop(ctx)) {
          if (cursor) *cursor = (phase << kPhaseShift) | static_cast<uint64_t>(idx + 1);
          return false;
        }
      }
    }
    slots_.DefragBuffer(fn, ctx);
  }

  if (cursor) *cursor = 0;
  return true;
}

void QueueEngine::Defrag(DefragAllocFn fn, void* ctx) noexcept {
  uint64_t cursor = 0;
  DefragStep(fn, nullptr, ctx, &cursor);
}

QueueEngine* QueueEngine::Clone() const {
  void* raw = RMAlloc(sizeof(QueueEngine));
  if (!raw) return nullptr;
  auto* copy = new (raw) QueueEngine();
  copy->ResetForDecode(paused_, tick_rr_phase_, next_job_seq_, next_create_seq_, next_ready_seq_, next_lease_id_,
                       next_dlq_seq_, stats_);
  for (const auto& slot : slots_) {
    if (!slot.occupied) continue;
    copy->LoadDecodedJob(slot.job.CloneWithoutDependents());
  }
  for (const auto& kv : dedup_map_) {
    copy->LoadDecodedDedup(RmString(kv.first), kv.second.expire_at_ms, kv.second.job_create_seq,
                           EffectiveDedupState(kv.second), RmString(kv.second.job_id));
  }
  if (copy->FinalizeDecode() != QErr::kOk) {
    copy->~QueueEngine();
    RMFree(copy);
    return nullptr;
  }
  copy->local_dedup_hits_ = local_dedup_hits_;
  return copy;
}

void QueueEngine::ResetForDecode(bool paused, uint8_t tick_rr_phase, uint64_t next_job_seq, uint64_t next_create_seq,
                                 uint64_t next_ready_seq, uint64_t next_lease_id, uint64_t next_dlq_seq,
                                 const QueueStats& stats) {
  id_index_.Clear();
  slots_.clear();
  free_slots_.clear();
  dedup_map_.clear();
  ready_heap_.clear();
  delay_heap_.clear();
  lease_heap_.clear();
  terminal_heap_.clear();
  dedup_heap_.clear();
  dlq_head_ = dlq_tail_ = kNoSlot;
  counts_ = StateCounts{};
  paused_ = paused;
  tick_rr_phase_ = tick_rr_phase % 3;
  next_job_seq_ = next_job_seq;
  next_create_seq_ = next_create_seq;
  next_ready_seq_ = next_ready_seq;
  next_lease_id_ = next_lease_id;
  next_dlq_seq_ = next_dlq_seq;
  stats_ = stats;
  stats_.dedup_hits = 0;
  local_dedup_hits_ = 0;
}

static bool ValidDecodedDependencies(const JobRecord& job) {
  const uint32_t pending_deps = job.PendingDeps();
  if (job.state == JobState::kPending && pending_deps == 0) return false;
  const size_t dep_cnt = job.extra ? job.extra->deps.size() : 0;
  const size_t unres_cnt = job.extra ? job.extra->unresolved_deps.size() : 0;
  if (dep_cnt > 0 || unres_cnt > 0) {
    std::unordered_set<std::string_view> seen;
    seen.reserve(dep_cnt);
    for (const auto& d : job.extra->deps) {
      if (d.empty() || d.View() == job.job_id.View() || !seen.insert(d.View()).second) {
        return false;
      }
    }
    for (const auto& d : job.extra->unresolved_deps) {
      if (seen.find(d.View()) == seen.end()) {
        return false;
      }
    }
  }
  if (job.state == JobState::kPending && unres_cnt != pending_deps) {
    return false;
  }
  if (job.state != JobState::kPending && (unres_cnt != 0 || pending_deps != 0)) {
    return false;
  }
  return true;
}

QErr QueueEngine::LoadDecodedJob(JobRecord&& job) {
  if (job.job_id.empty()) return QErr::kCorruptStream;
  if (job.delay_ms < 0 || job.BackoffBaseMs() < 0 || job.BackoffMaxMs() < 0 || job.lease_ttl_ms < 0) {
    return QErr::kCorruptStream;
  }
  if (job.state == JobState::kActive && job.lease_id == 0) return QErr::kCorruptStream;
  if (FindSlot(job.job_id.View()) != kNoSlot) return QErr::kCorruptStream;

  if (!ValidDecodedDependencies(job)) return QErr::kCorruptStream;

  uint32_t slot_id = AllocSlot();
  slots_[slot_id].job = std::move(job);
  if (slots_[slot_id].job.extra) {
    slots_[slot_id].job.extra->dependents.clear();
    slots_[slot_id].job.extra->stale_dependents = 0;
    slots_[slot_id].job.extra->dlq_prev = kNoSlot;
    slots_[slot_id].job.extra->dlq_next = kNoSlot;
  }
  id_index_.Insert(slots_, slots_[slot_id].job.job_id.View(), slot_id);
  IncCount(slots_[slot_id].job.state);
  return QErr::kOk;
}

void QueueEngine::LoadDecodedDedup(RmString&& key, int64_t expire_at_ms, uint64_t job_create_seq,
                                   JobState last_known_state, RmString&& job_id) {
  DedupRecord rec;
  rec.job_create_seq = job_create_seq;
  rec.expire_at_ms = expire_at_ms;
  rec.last_known_state = last_known_state;
  rec.job_id = std::move(job_id);
  if (job_create_seq != 0) {
    uint32_t sid = FindSlot(rec.job_id.View());
    if (sid != kNoSlot && slots_[sid].job.create_seq == job_create_seq) {
      rec.slot_id = sid;
      rec.gen = slots_[sid].gen;
    }
  }
  RmString key_copy = key;
  dedup_map_.insert_or_assign(std::move(key), std::move(rec));
  if (expire_at_ms > 0) {
    dedup_heap_.push_back(DedupHeapEntry{expire_at_ms, std::move(key_copy)});
  }
}

QErr QueueEngine::FinalizeDecode() {
  std::vector<uint32_t> dead_slots;
  dead_slots.reserve(counts_.dead);

  for (uint32_t i = 0; i < slots_.size(); ++i) {
    if (!slots_[i].occupied) continue;
    const JobRecord& job = slots_[i].job;
    switch (job.state) {
      case JobState::kPending:
        break;
      case JobState::kDelayed:
        delay_heap_.push_back(TimeEntry{job.visible_at_ms, job.create_seq, i, slots_[i].gen});
        break;
      case JobState::kReady:
        if (job.ready_seq > next_ready_seq_) next_ready_seq_ = job.ready_seq;
        ready_heap_.push_back(ReadyEntry{job.ready_seq, job.priority, i});
        break;
      case JobState::kActive:
        lease_heap_.push_back(TimeEntry{job.lease_expire_at_ms, job.lease_id, i, slots_[i].gen});
        break;
      case JobState::kCompleted:
      case JobState::kCancelled:
        terminal_heap_.push_back(TimeEntry{job.TerminalExpireAtMs(), job.create_seq, i, slots_[i].gen});
        break;
      case JobState::kDead:
        dead_slots.push_back(i);
        break;
    }

    // Re-attach DAG reverse edges strictly from persisted unresolved_deps (immune to replayed failed parents)
    if (job.state == JobState::kPending && job.extra) {
      SlotRef child_ref{i, slots_[i].gen};
      for (const auto& dep_id : job.extra->unresolved_deps) {
        uint32_t pslot = FindSlot(dep_id.View());
        if (pslot == kNoSlot) return QErr::kCorruptStream;
        JobState pst = slots_[pslot].job.state;
        if (pst != JobState::kPending && pst != JobState::kDelayed && pst != JobState::kReady &&
            pst != JobState::kActive) {
          return QErr::kCorruptStream;
        }
        slots_[pslot].job.EnsureExtra()->dependents.push_back(child_ref);
      }
    }
  }

  for (auto& slot : slots_) {
    if (slot.occupied && slot.job.extra) OrderDependents(slot.job.extra->dependents);
  }

  // Reconstruct DLQ FIFO order deterministically via dlq_seq
  std::sort(dead_slots.begin(), dead_slots.end(), [&](uint32_t a, uint32_t b) {
    const auto& ja = slots_[a].job;
    const auto& jb = slots_[b].job;
    if (ja.DlqSeq() != jb.DlqSeq()) return ja.DlqSeq() < jb.DlqSeq();
    return ja.job_id.View() < jb.job_id.View();
  });
  for (uint32_t s : dead_slots) LinkDlqTail(s);

  std::make_heap(ready_heap_.begin(), ready_heap_.end(), ReadyCmp{});
  std::make_heap(delay_heap_.begin(), delay_heap_.end(), TimeMinCmp{});
  std::make_heap(lease_heap_.begin(), lease_heap_.end(), TimeMinCmp{});
  std::make_heap(terminal_heap_.begin(), terminal_heap_.end(), TimeMinCmp{});
  std::make_heap(dedup_heap_.begin(), dedup_heap_.end(), DedupMinCmp{});
  return QErr::kOk;
}

}  // namespace gemini_queue
