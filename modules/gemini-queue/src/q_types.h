#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace gemini_queue {

inline constexpr uint32_t kDefaultMaxJobsPerKey = 100000;
inline constexpr int64_t kDefaultLeaseTtlMs = 30000;
inline constexpr int64_t kDefaultCompletedTtlMs = 3600000;
inline constexpr uint32_t kDefaultMaxCompletedPerKey = 10000;
inline constexpr int64_t kDefaultTickIntervalMs = 50;
inline constexpr uint32_t kDefaultTickBatchLimit = 256;
inline constexpr uint32_t kDefaultMaxAttempts = 3;
inline constexpr int64_t kDefaultBackoffMaxMs = 3600000;
inline constexpr size_t kDefaultAofChunkSize = 65536;

enum class JobState : uint8_t {
  kPending = 0,
  kDelayed = 1,
  kReady = 2,
  kActive = 3,
  kCompleted = 4,
  kDead = 5,
  kCancelled = 6,
};

enum class BackoffType : uint8_t {
  kNone = 0,
  kFixed = 1,
  kExp = 2,
};

enum class OnDepFail : uint8_t {
  kFail = 0,
  kIgnore = 1,
};

enum class QErr : uint8_t {
  kOk = 0,
  kInvalidArg = 1,
  kJobNotFound = 2,
  kJobExists = 3,
  kInvalidState = 4,
  kLeaseMismatch = 5,
  kDepNotFound = 6,
  kMaxJobsExceeded = 7,
  kCorruptStream = 8,
  kUnsupportedVersion = 9,
};

inline const char* JobStateName(JobState s) {
  switch (s) {
    case JobState::kPending:
      return "PENDING";
    case JobState::kDelayed:
      return "DELAYED";
    case JobState::kReady:
      return "READY";
    case JobState::kActive:
      return "ACTIVE";
    case JobState::kCompleted:
      return "COMPLETED";
    case JobState::kDead:
      return "DEAD";
    case JobState::kCancelled:
      return "CANCELLED";
  }
  return "UNKNOWN";
}

inline const char* BackoffTypeName(BackoffType t) {
  switch (t) {
    case BackoffType::kNone:
      return "NONE";
    case BackoffType::kFixed:
      return "FIXED";
    case BackoffType::kExp:
      return "EXP";
  }
  return "NONE";
}

inline const char* OnDepFailName(OnDepFail p) {
  switch (p) {
    case OnDepFail::kFail:
      return "FAIL";
    case OnDepFail::kIgnore:
      return "IGNORE";
  }
  return "FAIL";
}

inline const char* QErrMessage(QErr err) {
  switch (err) {
    case QErr::kOk:
      return "OK";
    case QErr::kInvalidArg:
      return "ERR invalid argument";
    case QErr::kJobNotFound:
      return "ERR job not found";
    case QErr::kJobExists:
      return "ERR job id already exists";
    case QErr::kInvalidState:
      return "ERR invalid job state for operation";
    case QErr::kLeaseMismatch:
      return "ERR lease id mismatch";
    case QErr::kDepNotFound:
      return "ERR dependency job not found";
    case QErr::kMaxJobsExceeded:
      return "ERR max jobs per key exceeded";
    case QErr::kCorruptStream:
      return "ERR corrupt queue stream";
    case QErr::kUnsupportedVersion:
      return "ERR unsupported queue format version";
  }
  return "ERR unknown queue error";
}

struct QueueLimits {
  uint32_t max_jobs = kDefaultMaxJobsPerKey;
  int64_t default_lease_ttl_ms = kDefaultLeaseTtlMs;
  int64_t completed_ttl_ms = kDefaultCompletedTtlMs;
  uint32_t max_completed = kDefaultMaxCompletedPerKey;
  bool enforce_max_jobs = true;
};

struct QueueStats {
  uint64_t enqueued = 0;
  uint64_t dedup_hits = 0;
  uint64_t dequeued = 0;
  uint64_t acked = 0;
  uint64_t nacked = 0;
  uint64_t dead_lettered = 0;
  uint64_t cancelled = 0;
  uint64_t replayed = 0;
  uint64_t expired_leases = 0;
  uint64_t delayed_promoted = 0;
  uint64_t dag_unblocked = 0;
  uint64_t dag_cascaded_dead = 0;
};

struct EnqueueOpts {
  std::string job_id;  // empty => auto-generate deterministic "j<seq>"
  std::string payload;
  int32_t priority = 0;
  int64_t delay_ms = 0;
  uint32_t max_attempts = kDefaultMaxAttempts;
  BackoffType backoff_type = BackoffType::kNone;
  int64_t backoff_base_ms = 0;
  int64_t backoff_max_ms = kDefaultBackoffMaxMs;
  int64_t lease_ttl_ms = 0;  // 0 => use queue default
  std::string dedup_key;
  int64_t dedup_ttl_ms = 0;  // 0 => active lifecycle dedup
  std::vector<std::string> depends_on;
  OnDepFail on_dep_fail = OnDepFail::kFail;
  bool keep_completed = true;
};

struct EnqueueResult {
  QErr err = QErr::kOk;
  std::string job_id;
  JobState state = JobState::kReady;
  bool is_duplicate = false;
  bool became_ready = false;
  uint32_t evicted_terminals = 0;
};

struct DequeuedJob {
  std::string job_id;
  std::string payload;
  uint64_t lease_id = 0;
  uint32_t attempt = 0;
  uint32_t max_attempts = 0;
  int32_t priority = 0;
  int64_t lease_expire_at_ms = 0;
};

struct AckResult {
  QErr err = QErr::kOk;
  uint32_t unblocked_ready = 0;
  uint32_t unblocked_delayed = 0;
};

struct NackResult {
  QErr err = QErr::kOk;
  JobState new_state = JobState::kReady;
  int64_t next_visible_at_ms = 0;
  uint32_t cascaded_dead = 0;
  uint32_t unblocked_ready = 0;
  uint32_t unblocked_delayed = 0;
};

struct CancelResult {
  QErr err = QErr::kOk;
  uint32_t cascaded_dead = 0;
  uint32_t unblocked_ready = 0;
  uint32_t unblocked_delayed = 0;
};

struct TickResult {
  uint32_t delayed_promoted = 0;
  uint32_t leases_requeued_ready = 0;
  uint32_t leases_requeued_delayed = 0;
  uint32_t leases_dead_lettered = 0;
  uint32_t cascaded_dead = 0;
  uint32_t unblocked_ready = 0;
  uint32_t unblocked_delayed = 0;
  uint32_t terminals_evicted = 0;
  uint32_t dedups_expired = 0;

  uint32_t TotalTransitions() const {
    return delayed_promoted + leases_requeued_ready + leases_requeued_delayed + leases_dead_lettered + cascaded_dead +
           unblocked_ready + unblocked_delayed;
  }
  uint32_t TotalWork() const { return TotalTransitions() + terminals_evicted + dedups_expired; }
  bool AnyBecameReady() const { return delayed_promoted > 0 || leases_requeued_ready > 0 || unblocked_ready > 0; }
};

struct JobSnapshot {
  std::string job_id;
  std::string payload;
  std::string result;
  std::string last_error;
  std::string worker_id;
  std::string dedup_key;
  JobState state = JobState::kPending;
  int32_t priority = 0;
  uint64_t ready_seq = 0;
  int64_t created_at_ms = 0;
  int64_t visible_at_ms = 0;
  int64_t delay_ms = 0;
  int64_t completed_at_ms = 0;
  uint32_t attempts = 0;
  uint32_t max_attempts = 0;
  BackoffType backoff_type = BackoffType::kNone;
  int64_t backoff_base_ms = 0;
  int64_t backoff_max_ms = 0;
  uint64_t lease_id = 0;
  int64_t lease_ttl_ms = 0;
  int64_t lease_expire_at_ms = 0;
  uint32_t pending_deps = 0;
  OnDepFail on_dep_fail = OnDepFail::kFail;
  bool keep_completed = true;
  std::vector<std::string> deps;
  std::vector<std::string> dependents;
};

struct QueueInfoSnapshot {
  uint32_t pending = 0;
  uint32_t delayed = 0;
  uint32_t ready = 0;
  uint32_t active = 0;
  uint32_t completed = 0;
  uint32_t dead = 0;
  uint32_t cancelled = 0;
  uint32_t dedup_entries = 0;
  bool paused = false;
  int64_t next_wake_ms = 0;  // 0 if no delayed/active wake scheduled
  QueueStats stats;
};

struct TrackedQueueId {
  int db = 0;
  std::string key;
  bool operator==(const TrackedQueueId& o) const { return db == o.db && key == o.key; }
  bool operator<(const TrackedQueueId& o) const { return db != o.db ? db < o.db : key < o.key; }
};

class TimerRoundRobin {
 public:
  // Sorts due_keys in canonical (db, key) order and returns the index immediately after the last visited key.
  size_t PrepareOrder(std::vector<TrackedQueueId>* due_keys) const {
    if (!due_keys || due_keys->empty()) return 0;
    std::sort(due_keys->begin(), due_keys->end());
    if (!has_cursor_) return 0;
    auto it = std::upper_bound(due_keys->begin(), due_keys->end(), last_visited_);
    return (it == due_keys->end()) ? 0 : static_cast<size_t>(it - due_keys->begin());
  }

  // Advances cursor to resume right after the last visited key on the next tick.
  void Advance(const std::vector<TrackedQueueId>& due_keys, size_t start_idx, size_t visited_count) {
    if (due_keys.empty() || visited_count == 0) return;
    size_t n = due_keys.size();
    if (visited_count < n) {
      last_visited_ = due_keys[(start_idx + visited_count - 1) % n];
    } else {
      // Every due key was visited this tick; rotate start by 1 for odd-budget fairness next tick.
      last_visited_ = due_keys[start_idx % n];
    }
    has_cursor_ = true;
  }

  void Reset() {
    has_cursor_ = false;
    last_visited_ = {};
  }

 private:
  bool has_cursor_ = false;
  TrackedQueueId last_visited_;
};

}  // namespace gemini_queue
