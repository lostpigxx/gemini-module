#include "q_commands.h"
#include "module_key_spec.h"

#include <array>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "gemini_alloc.h"
#include "gemini_chunk_staging.h"
#include "gemini_str.h"
#include "q_codec.h"
#include "q_engine.h"
#include "q_timer.h"
#include "q_type.h"

namespace gemini_queue {

namespace {

inline constexpr uint32_t kInlineTickBatchLimit = 256;
inline constexpr int64_t kMaxBlockTimeoutMs = 365LL * 86400000LL;

using gemini::EqIgnoreCase;

std::string_view ArgView(ValkeyModuleString* s) {
  size_t len = 0;
  const char* ptr = ValkeyModule_StringPtrLen(s, &len);
  return std::string_view(ptr, len);
}

bool ParseI64(ValkeyModuleString* s, int64_t* out) {
  long long v = 0;
  if (ValkeyModule_StringToLongLong(s, &v) != VALKEYMODULE_OK) return false;
  *out = static_cast<int64_t>(v);
  return true;
}

bool ParseU64(ValkeyModuleString* s, uint64_t* out) {
  long long v = 0;
  if (ValkeyModule_StringToLongLong(s, &v) != VALKEYMODULE_OK || v < 0) return false;
  *out = static_cast<uint64_t>(v);
  return true;
}

int64_t ResolveNow(bool has_now, int64_t explicit_now) {
  return has_now ? explicit_now : static_cast<int64_t>(ValkeyModule_Milliseconds());
}

bool IsReplaying(ValkeyModuleCtx* ctx) {
  return (ValkeyModule_GetContextFlags(ctx) &
          (VALKEYMODULE_CTX_FLAGS_REPLICATED | VALKEYMODULE_CTX_FLAGS_LOADING |
           VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
}

QueueLimits SnapshotEffectiveLimits(ValkeyModuleCtx* ctx) {
  QueueLimits lim = SnapshotQueueLimits();
  if (IsReplaying(ctx)) {
    lim.enforce_max_jobs = false;
  }
  return lim;
}

struct ScopedRepArgs {
  ValkeyModuleCtx* ctx = nullptr;
  std::vector<ValkeyModuleString*> args;
  std::vector<ValkeyModuleString*> owned;

  explicit ScopedRepArgs(ValkeyModuleCtx* c) : ctx(c) {}
  ~ScopedRepArgs() {
    for (auto* s : owned) {
      ValkeyModule_FreeString(ctx, s);
    }
  }

  void AddRef(ValkeyModuleString* s) { args.push_back(s); }
  void AddCStr(const char* s) {
    auto* rs = ValkeyModule_CreateString(ctx, s, std::strlen(s));
    owned.push_back(rs);
    args.push_back(rs);
  }
  void AddStr(std::string_view sv) {
    auto* rs = ValkeyModule_CreateString(ctx, sv.data(), sv.size());
    owned.push_back(rs);
    args.push_back(rs);
  }
  void AddI64(int64_t v) {
    auto* rs = ValkeyModule_CreateStringFromLongLong(ctx, static_cast<long long>(v));
    owned.push_back(rs);
    args.push_back(rs);
  }
  void AddIntOption(const char* name, int64_t value) {
    AddCStr(name);
    AddI64(value);
  }
};

void ReplyKVStr(ValkeyModuleCtx* ctx, const char* k, std::string_view v) {
  ValkeyModule_ReplyWithSimpleString(ctx, k);
  ValkeyModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
}

void ReplyKVI64(ValkeyModuleCtx* ctx, const char* k, int64_t v) {
  ValkeyModule_ReplyWithSimpleString(ctx, k);
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(v));
}

void ReplyKVU64(ValkeyModuleCtx* ctx, const char* k, uint64_t v) {
  ValkeyModule_ReplyWithSimpleString(ctx, k);
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(v));
}

void ReplyKVBool(ValkeyModuleCtx* ctx, const char* k, bool v) {
  ValkeyModule_ReplyWithSimpleString(ctx, k);
  ValkeyModule_ReplyWithBool(ctx, v ? 1 : 0);
}

void ReplyJobSnapshot(ValkeyModuleCtx* ctx, const JobSnapshot& j) {
  ValkeyModule_ReplyWithMap(ctx, 24);
  ReplyKVStr(ctx, "id", j.job_id);
  ReplyKVStr(ctx, "state", JobStateName(j.state));
  ReplyKVStr(ctx, "payload", j.payload);
  ReplyKVStr(ctx, "result", j.result);
  ReplyKVStr(ctx, "last_error", j.last_error);
  ReplyKVStr(ctx, "worker_id", j.worker_id);
  ReplyKVStr(ctx, "dedup_key", j.dedup_key);
  ReplyKVI64(ctx, "priority", j.priority);
  ReplyKVI64(ctx, "created_at_ms", j.created_at_ms);
  ReplyKVI64(ctx, "visible_at_ms", j.visible_at_ms);
  ReplyKVI64(ctx, "delay_ms", j.delay_ms);
  ReplyKVI64(ctx, "completed_at_ms", j.completed_at_ms);
  ReplyKVU64(ctx, "attempts", j.attempts);
  ReplyKVU64(ctx, "max_attempts", j.max_attempts);
  ReplyKVStr(ctx, "backoff_type", BackoffTypeName(j.backoff_type));
  ReplyKVI64(ctx, "backoff_base_ms", j.backoff_base_ms);
  ReplyKVI64(ctx, "backoff_max_ms", j.backoff_max_ms);
  ReplyKVU64(ctx, "lease_id", j.lease_id);
  ReplyKVI64(ctx, "lease_ttl_ms", j.lease_ttl_ms);
  ReplyKVI64(ctx, "lease_expire_at_ms", j.lease_expire_at_ms);
  ReplyKVU64(ctx, "pending_deps", j.pending_deps);
  ReplyKVStr(ctx, "on_dep_fail", OnDepFailName(j.on_dep_fail));

  ValkeyModule_ReplyWithSimpleString(ctx, "deps");
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(j.deps.size()));
  for (const auto& d : j.deps) {
    ValkeyModule_ReplyWithStringBuffer(ctx, d.data(), d.size());
  }

  ValkeyModule_ReplyWithSimpleString(ctx, "dependents");
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(j.dependents.size()));
  for (const auto& d : j.dependents) {
    ValkeyModule_ReplyWithStringBuffer(ctx, d.data(), d.size());
  }
}

void ReplyDequeuedJobs(ValkeyModuleCtx* ctx, const DequeuedJobView* jobs, size_t count) {
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(count));
  for (size_t i = 0; i < count; ++i) {
    const auto& j = jobs[i];
    ValkeyModule_ReplyWithMap(ctx, 7);
    ReplyKVStr(ctx, "id", j.job_id);
    ReplyKVStr(ctx, "payload", j.payload);
    ReplyKVU64(ctx, "lease_id", j.lease_id);
    ReplyKVU64(ctx, "attempts", j.attempts);
    ReplyKVU64(ctx, "max_attempts", j.max_attempts);
    ReplyKVI64(ctx, "priority", j.priority);
    ReplyKVI64(ctx, "lease_expire_at_ms", j.lease_expire_at_ms);
  }
}

// An explicit NOW is logical time. Scheduling must always use wall time.
void SyncTracker(ValkeyModuleCtx* ctx, ValkeyModuleString* key_str, const QueueEngine& q, bool has_explicit_now = false,
                 int64_t real_now_ms = -1) {
  if (!has_explicit_now && real_now_ms >= 0) {
    TrackQueueKey(ValkeyModule_GetSelectedDb(ctx), ArgView(key_str), q.NextWakeMs(), q.Counts().TotalTerminal(),
                  real_now_ms);
  } else {
    TrackQueueKey(ValkeyModule_GetSelectedDb(ctx), ArgView(key_str), q.NextWakeMs(), q.Counts().TotalTerminal());
  }
}

void RecordTickMetrics(const TickResult& tr) {
  auto& m = GetQueueMetrics();
  if (tr.delayed_promoted > 0) m.delayed_promoted.fetch_add(tr.delayed_promoted, std::memory_order_relaxed);
  uint32_t exp_leases = tr.leases_requeued_ready + tr.leases_requeued_delayed + tr.leases_dead_lettered;
  if (exp_leases > 0) m.expired_leases.fetch_add(exp_leases, std::memory_order_relaxed);
  if (tr.leases_dead_lettered > 0) m.dead_lettered.fetch_add(tr.leases_dead_lettered, std::memory_order_relaxed);
  if (tr.cascaded_dead > 0) {
    m.dead_lettered.fetch_add(tr.cascaded_dead, std::memory_order_relaxed);
    m.dag_cascaded_dead.fetch_add(tr.cascaded_dead, std::memory_order_relaxed);
  }
  uint32_t total_unblocked = tr.unblocked_ready + tr.unblocked_delayed;
  if (total_unblocked > 0) m.dag_unblocked.fetch_add(total_unblocked, std::memory_order_relaxed);
}

bool TickMutated(const TickResult& tr) {
  return tr.TotalTransitions() > 0 || tr.terminals_evicted > 0 || tr.dedups_expired > 0;
}

// Randomize the start of each queue's monotonic sequence. Reserve at least
// 2^52 further deliveries before the limit for exact Lua/JS integers.
constexpr uint64_t kMaxLeaseSeed = (1ULL << 52) - 1;

uint64_t LeaseSeed(ValkeyModuleCtx* ctx, const QueueEngine& q, uint64_t replay_seed = 0) {
  if (q.NextLeaseId() != 0) return 0;
  if (IsReplaying(ctx)) return replay_seed;  // Zero for pre-seed command AOF streams.
  uint64_t seed;
  ValkeyModule_GetRandomBytes(reinterpret_cast<unsigned char*>(&seed), sizeof(seed));
  return (seed % kMaxLeaseSeed) + 1;
}

void ReplicateDequeue(ValkeyModuleCtx* ctx, ValkeyModuleString* key_str, uint32_t count, std::string_view worker,
                      ValkeyModuleString* worker_arg, int64_t lease_ttl_override, uint32_t max_completed,
                      int64_t now_ms, uint64_t lease_seed) {
  ValkeyModule_SignalModifiedKey(ctx, key_str);
  if (lease_seed == 0) {
    if (lease_ttl_override == 0) {
      if (worker.empty()) {
        ValkeyModule_Replicate(ctx, "Q.DEQUEUE", "sclclcl", key_str, "COUNT", static_cast<long long>(count),
                               "MAX_COMPLETED", static_cast<long long>(max_completed), "NOW",
                               static_cast<long long>(now_ms));
      } else if (worker_arg != nullptr) {
        ValkeyModule_Replicate(ctx, "Q.DEQUEUE", "sclcsclcl", key_str, "COUNT", static_cast<long long>(count), "WORKER",
                               worker_arg, "MAX_COMPLETED", static_cast<long long>(max_completed), "NOW",
                               static_cast<long long>(now_ms));
      } else {
        ValkeyModule_Replicate(ctx, "Q.DEQUEUE", "sclcbclcl", key_str, "COUNT", static_cast<long long>(count), "WORKER",
                               worker.data(), worker.size(), "MAX_COMPLETED", static_cast<long long>(max_completed),
                               "NOW", static_cast<long long>(now_ms));
      }
      return;
    }
    if (worker.empty()) {
      ValkeyModule_Replicate(ctx, "Q.DEQUEUE", "sclclclcl", key_str, "COUNT", static_cast<long long>(count),
                             "LEASE_TTL", static_cast<long long>(lease_ttl_override), "MAX_COMPLETED",
                             static_cast<long long>(max_completed), "NOW", static_cast<long long>(now_ms));
    } else if (worker_arg != nullptr) {
      ValkeyModule_Replicate(ctx, "Q.DEQUEUE", "sclcsclclcl", key_str, "COUNT", static_cast<long long>(count), "WORKER",
                             worker_arg, "LEASE_TTL", static_cast<long long>(lease_ttl_override), "MAX_COMPLETED",
                             static_cast<long long>(max_completed), "NOW", static_cast<long long>(now_ms));
    } else {
      ValkeyModule_Replicate(ctx, "Q.DEQUEUE", "sclcbclclcl", key_str, "COUNT", static_cast<long long>(count), "WORKER",
                             worker.data(), worker.size(), "LEASE_TTL", static_cast<long long>(lease_ttl_override),
                             "MAX_COMPLETED", static_cast<long long>(max_completed), "NOW",
                             static_cast<long long>(now_ms));
    }
    return;
  }

  ScopedRepArgs rep(ctx);
  rep.AddRef(key_str);
  rep.AddCStr("COUNT");
  rep.AddI64(count);
  rep.AddCStr("LEASE_SEED");
  rep.AddI64(static_cast<int64_t>(lease_seed));
  if (!worker.empty()) {
    rep.AddCStr("WORKER");
    if (worker_arg != nullptr) {
      rep.AddRef(worker_arg);
    } else {
      rep.AddStr(worker);
    }
  }
  if (lease_ttl_override > 0) {
    rep.AddCStr("LEASE_TTL");
    rep.AddI64(lease_ttl_override);
  }
  rep.AddCStr("MAX_COMPLETED");
  rep.AddI64(max_completed);
  rep.AddCStr("NOW");
  rep.AddI64(now_ms);
  ValkeyModule_Replicate(ctx, "Q.DEQUEUE", "v", rep.args.data(), rep.args.size());
}

QueueEngine* OpenOrCreateQueue(ValkeyModuleCtx* ctx, ValkeyModuleString* key_str, ValkeyModuleKey** out_key,
                               bool* out_wrong_type, bool* out_created) {
  *out_wrong_type = false;
  if (out_created) *out_created = false;
  auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, key_str, VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  *out_key = key;
  int ktype = ValkeyModule_KeyType(key);
  if (ktype == VALKEYMODULE_KEYTYPE_EMPTY) {
    void* raw = RMAlloc(sizeof(QueueEngine));
    if (!raw) return nullptr;
    auto* q = new (raw) QueueEngine();
    ValkeyModule_ModuleTypeSetValue(key, QueueModuleType, q);
    if (out_created) *out_created = true;
    return q;
  }
  if (ktype != VALKEYMODULE_KEYTYPE_MODULE || ValkeyModule_ModuleTypeGetType(key) != QueueModuleType) {
    *out_wrong_type = true;
    return nullptr;
  }
  return static_cast<QueueEngine*>(ValkeyModule_ModuleTypeGetValue(key));
}

QueueEngine* OpenExistingQueue(ValkeyModuleCtx* ctx, ValkeyModuleString* key_str, int mode, ValkeyModuleKey** out_key,
                               bool* out_wrong_type) {
  *out_wrong_type = false;
  auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, key_str, mode));
  *out_key = key;
  int ktype = ValkeyModule_KeyType(key);
  if (ktype == VALKEYMODULE_KEYTYPE_EMPTY) {
    return nullptr;
  }
  if (ktype != VALKEYMODULE_KEYTYPE_MODULE || ValkeyModule_ModuleTypeGetType(key) != QueueModuleType) {
    *out_wrong_type = true;
    return nullptr;
  }
  return static_cast<QueueEngine*>(ValkeyModule_ModuleTypeGetValue(key));
}

class DequeueBuffer {
 public:
  explicit DequeueBuffer(size_t count) {
    if (count > kInlineCount) {
      overflow_.resize(count);
    } else if (count > 1) {
      batch_.emplace();
    }
  }
  DequeuedJobView* Data() {
    if (batch_) return batch_->data();
    return overflow_.empty() ? &single_ : overflow_.data();
  }

 private:
  // Avoid initializing a full batch for the default single-job poll.
  static constexpr size_t kInlineCount = 64;
  DequeuedJobView single_;
  std::optional<std::array<DequeuedJobView, kInlineCount>> batch_;
  std::vector<DequeuedJobView> overflow_;
};

// ── Immediate and blocking Q.DEQUEUE ────────────────────────────────────

// Only these scalar options survive a wait. An implicit clock and the
// effective retention limit must be resolved again on each wakeup.
struct DequeueOptions {
  uint32_t count = 1;
  int64_t lease_ttl_override = 0;
  bool has_now = false;
  int64_t explicit_now = 0;
  bool has_max_completed = false;
  uint32_t max_completed_override = 0;
};

struct BlockedDequeueReq {
  DequeueOptions options;
  std::string worker;
};

// The worker view borrows argv on the initial attempt and the blocked
// request's owned string on wakeup. Only the initial attempt can reuse argv.
struct DequeueRequest {
  DequeueOptions options;
  std::string_view worker;
  ValkeyModuleString* worker_arg = nullptr;
  uint64_t replay_seed = 0;
  int64_t block_ms = -1;  // BLOCK 0 waits indefinitely.
};

enum class DequeueSource { kCommand, kWakeup };

uint32_t g_last_tick_work = 0;

void DequeueFreeCb(ValkeyModuleCtx* /*ctx*/, void* privdata) {
  if (!privdata) return;
  auto* req = static_cast<BlockedDequeueReq*>(privdata);
  req->~BlockedDequeueReq();
  RMFree(req);
}

int DequeueTimeoutCb(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  return ValkeyModule_ReplyWithArray(ctx, 0);
}

// Return OK after replying (including WRONGTYPE), or ERR with no reply when
// the command may block or the waiting consumer lost the race for the job.
int TryDequeue(ValkeyModuleCtx* ctx, ValkeyModuleString* name, const DequeueRequest& req, DequeueSource source) {
  const auto& opts = req.options;
  const bool wakeup = source == DequeueSource::kWakeup;
  // Commands sample the clock on arrival. A wakeup samples it after finding the queue again.
  int64_t now_ms = wakeup ? 0 : ResolveNow(opts.has_now, opts.explicit_now);
  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, name, VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (!q) {
    ValkeyModule_CloseKey(key);
    if (wrong_type) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    return VALKEYMODULE_ERR;
  }

  if (wakeup) now_ms = ResolveNow(opts.has_now, opts.explicit_now);
  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  if (opts.has_max_completed) limits.max_completed = opts.max_completed_override;
  const uint64_t seed = LeaseSeed(ctx, *q, req.replay_seed);
  DequeueBuffer views(opts.count);
  auto* jobs = views.Data();
  TickResult tr;
  const size_t got = q->DequeueViews(opts.count, req.worker, opts.lease_ttl_override, now_ms, limits, jobs, &tr, seed);
  const bool has_more_ready = !q->IsPaused() && q->ReadyCount() > 0;
  SyncTracker(ctx, name, *q, opts.has_now, now_ms);
  // Job IDs and payloads point into the queue until the key is closed.
  if (got > 0) ReplyDequeuedJobs(ctx, jobs, got);
  ValkeyModule_CloseKey(key);
  RecordTickMetrics(tr);

  if (got > 0) {
    ReplicateDequeue(ctx, name, opts.count, req.worker, req.worker_arg, opts.lease_ttl_override, limits.max_completed,
                     now_ms, seed);
  } else if (TickMutated(tr)) {
    // A cleanup-only attempt is a write even when no job can be leased.
    ValkeyModule_SignalModifiedKey(ctx, name);
    ValkeyModule_Replicate(ctx, "Q.TICK", "sclclcl", name, "NOW", static_cast<long long>(now_ms), "LIMIT",
                           static_cast<long long>(kInlineTickBatchLimit), "MAX_COMPLETED",
                           static_cast<long long>(limits.max_completed));
  }
  if (tr.AnyBecameReady() && has_more_ready && (got > 0 || !wakeup)) {
    ValkeyModule_SignalKeyAsReady(ctx, name);
  }
  if (got == 0) return VALKEYMODULE_ERR;
  GetQueueMetrics().dequeued.fetch_add(got, std::memory_order_relaxed);
  if (wakeup) GetQueueMetrics().blocked_waiters_served.fetch_add(1, std::memory_order_relaxed);
  return VALKEYMODULE_OK;
}

int DequeueReplyCb(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  auto* blocked = static_cast<BlockedDequeueReq*>(ValkeyModule_GetBlockedClientPrivateData(ctx));
  auto* name = ValkeyModule_GetBlockedClientReadyKey(ctx);
  if (!blocked || !name) return VALKEYMODULE_ERR;
  const DequeueRequest req{blocked->options, blocked->worker};
  return TryDequeue(ctx, name, req, DequeueSource::kWakeup);
}

// ── Command implementations ───────────────────────────────────────────────

// The caller owns this request and discards it on any parsing error. Do not
// open the queue or resolve the clock until all options have been checked.
struct EnqueueRequest {
  EnqueueOpts opts;
  bool has_now = false;
  int64_t explicit_now = 0;
  bool force_evict_terminals = false;
  uint32_t evict_max_completed = 0;
};

// A null argument represents a missing value. Check the signed input before
// narrowing to a priority, an unsigned count or a boolean.
template <typename T>
bool ParseOptionInteger(ValkeyModuleString* arg, T& out, int64_t min = 0, int64_t max = std::numeric_limits<T>::max()) {
  int64_t value = 0;
  if (!arg || !ParseI64(arg, &value) || value < min || value > max) return false;
  out = static_cast<T>(value);
  return true;
}

bool ParseMaxCompleted(ValkeyModuleString** argv, int argc, int pos, uint32_t* out) {
  return pos + 1 < argc && ParseOptionInteger(argv[pos + 1], *out, 0, 10000000);
}

const char* ParseEnqueueName(ValkeyModuleString* arg, std::string& out, const char* missing, const char* empty) {
  if (!arg) return missing;
  out = ArgView(arg);
  return out.empty() ? empty : nullptr;
}

const char* ParseDepPolicy(ValkeyModuleString* arg, OnDepFail& policy) {
  if (!arg) return "ERR missing ON_DEP_FAIL value";
  const auto value = ArgView(arg);
  if (EqIgnoreCase(value, "FAIL")) {
    policy = OnDepFail::kFail;
  } else if (EqIgnoreCase(value, "IGNORE")) {
    policy = OnDepFail::kIgnore;
  } else {
    return "ERR invalid ON_DEP_FAIL policy";
  }
  return nullptr;
}

// BACKOFF owns only an immediately following MAX. A repeated BACKOFF
// without MAX keeps the previous ceiling.
const char* ParseBackoff(ValkeyModuleString** argv, int argc, int& pos, EnqueueOpts& opts) {
  if (argc - pos < 3) return "ERR syntax error: BACKOFF requires type and base";
  const auto type = ArgView(argv[pos + 1]);
  if (EqIgnoreCase(type, "FIXED")) {
    opts.backoff_type = BackoffType::kFixed;
  } else if (EqIgnoreCase(type, "EXP")) {
    opts.backoff_type = BackoffType::kExp;
  } else if (EqIgnoreCase(type, "NONE")) {
    opts.backoff_type = BackoffType::kNone;
  } else {
    return "ERR invalid BACKOFF type";
  }
  if (!ParseOptionInteger(argv[pos + 2], opts.backoff_base_ms)) return "ERR invalid BACKOFF base_ms";
  pos += 3;
  if (pos < argc && EqIgnoreCase(ArgView(argv[pos]), "MAX")) {
    if (pos + 1 >= argc || !ParseOptionInteger(argv[pos + 1], opts.backoff_max_ms)) return "ERR invalid BACKOFF MAX";
    pos += 2;
  }
  return nullptr;
}

// Counted IDs may themselves be keywords. Repeated lists append in order;
// the engine validates and deduplicates them only after checking DEDUP_KEY.
const char* ParseDependencies(ValkeyModuleString** argv, int argc, int& pos, EnqueueOpts& opts) {
  int count = 0;
  if (pos + 1 >= argc || !ParseOptionInteger(argv[pos + 1], count, 0, argc - pos - 2)) {
    return "ERR invalid DEPENDS_ON count";
  }
  pos += 2;
  for (int i = 0; i < count; ++i) opts.depends_on.emplace_back(ArgView(argv[pos++]));
  return nullptr;
}

const char* ParseEnqueuePair(std::string_view kw, ValkeyModuleString** argv, int argc, int pos, EnqueueRequest& req) {
  auto& opts = req.opts;
  auto* value = pos + 1 < argc ? argv[pos + 1] : nullptr;
  if (EqIgnoreCase(kw, "ID")) {
    return ParseEnqueueName(value, opts.job_id, "ERR syntax error: missing ID value", "ERR ID cannot be empty");
  }
  if (EqIgnoreCase(kw, "PRIORITY")) {
    return ParseOptionInteger(value, opts.priority, std::numeric_limits<int32_t>::min()) ? nullptr
                                                                                         : "ERR invalid PRIORITY";
  }
  if (EqIgnoreCase(kw, "DELAY")) {
    return ParseOptionInteger(value, opts.delay_ms) ? nullptr : "ERR invalid DELAY";
  }
  if (EqIgnoreCase(kw, "MAX_ATTEMPTS")) {
    return ParseOptionInteger(value, opts.max_attempts, 1, 1000000) ? nullptr : "ERR invalid MAX_ATTEMPTS";
  }
  if (EqIgnoreCase(kw, "LEASE_TTL")) {
    return ParseOptionInteger(value, opts.lease_ttl_ms) ? nullptr : "ERR invalid LEASE_TTL";
  }
  if (EqIgnoreCase(kw, "DEDUP_KEY")) {
    return ParseEnqueueName(value, opts.dedup_key, "ERR syntax error: missing DEDUP_KEY value",
                            "ERR DEDUP_KEY cannot be empty");
  }
  if (EqIgnoreCase(kw, "DEDUP_TTL")) {
    return ParseOptionInteger(value, opts.dedup_ttl_ms) ? nullptr : "ERR invalid DEDUP_TTL";
  }
  if (EqIgnoreCase(kw, "ON_DEP_FAIL")) return ParseDepPolicy(value, opts.on_dep_fail);
  if (EqIgnoreCase(kw, "KEEP_COMPLETED")) {
    return ParseOptionInteger(value, opts.keep_completed) ? nullptr : "ERR invalid KEEP_COMPLETED (expected 0 or 1)";
  }
  if (EqIgnoreCase(kw, "EVICT_TERMINALS")) {
    req.force_evict_terminals = ParseMaxCompleted(argv, argc, pos, &req.evict_max_completed);
    return req.force_evict_terminals ? nullptr : "ERR invalid EVICT_TERMINALS";
  }
  if (EqIgnoreCase(kw, "NOW")) {
    req.has_now = value && ParseI64(value, &req.explicit_now);
    return req.has_now ? nullptr : "ERR invalid NOW";
  }
  return "ERR syntax error in Q.ENQUEUE";
}

const char* ParseEnqueue(ValkeyModuleString** argv, int argc, EnqueueRequest& req) {
  req.opts.payload = ArgView(argv[2]);
  int pos = 3;
  while (pos < argc) {
    const auto kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "BACKOFF")) {
      if (const char* err = ParseBackoff(argv, argc, pos, req.opts)) return err;
    } else if (EqIgnoreCase(kw, "DEPENDS_ON")) {
      if (const char* err = ParseDependencies(argv, argc, pos, req.opts)) return err;
    } else {
      if (const char* err = ParseEnqueuePair(kw, argv, argc, pos, req)) return err;
      pos += 2;
    }
  }
  if (req.opts.dedup_ttl_ms > 0 && req.opts.dedup_key.empty()) return "ERR DEDUP_TTL requires DEDUP_KEY";
  return nullptr;
}

// Borrow the key and payload. ScopedRepArgs owns all normalized arguments.
// Replay regenerates automatic IDs, uses the primary's lease TTL and clock,
// and evicts terminals only when the original enqueue actually evicted them.
void ReplicateEnqueue(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, const EnqueueOpts& opts, int64_t now_ms,
                      const EnqueueResult& res, const QueueLimits& limits) {
  ScopedRepArgs rep(ctx);
  rep.args.reserve(16 + opts.depends_on.size());
  rep.owned.reserve(16 + opts.depends_on.size());
  rep.AddRef(argv[1]);
  rep.AddRef(argv[2]);
  if (!opts.job_id.empty()) {
    rep.AddCStr("ID");
    rep.AddStr(opts.job_id);
  }
  if (opts.priority != 0) rep.AddIntOption("PRIORITY", opts.priority);
  if (opts.delay_ms > 0) rep.AddIntOption("DELAY", opts.delay_ms);
  if (opts.max_attempts != kDefaultMaxAttempts) rep.AddIntOption("MAX_ATTEMPTS", opts.max_attempts);
  if (opts.backoff_type != BackoffType::kNone) {
    rep.AddCStr("BACKOFF");
    rep.AddCStr(BackoffTypeName(opts.backoff_type));
    rep.AddI64(opts.backoff_base_ms);
    if (opts.backoff_max_ms != kDefaultBackoffMaxMs) rep.AddIntOption("MAX", opts.backoff_max_ms);
  }
  if (opts.lease_ttl_ms > 0) rep.AddIntOption("LEASE_TTL", opts.lease_ttl_ms);
  if (!opts.dedup_key.empty()) {
    rep.AddCStr("DEDUP_KEY");
    rep.AddStr(opts.dedup_key);
    if (opts.dedup_ttl_ms > 0) rep.AddIntOption("DEDUP_TTL", opts.dedup_ttl_ms);
  }
  if (!opts.depends_on.empty()) {
    rep.AddIntOption("DEPENDS_ON", static_cast<int64_t>(opts.depends_on.size()));
    for (const auto& dep : opts.depends_on) rep.AddStr(dep);
    if (opts.on_dep_fail != OnDepFail::kFail) {
      rep.AddCStr("ON_DEP_FAIL");
      rep.AddCStr(OnDepFailName(opts.on_dep_fail));
    }
  }
  if (!opts.keep_completed) rep.AddIntOption("KEEP_COMPLETED", 0);
  if (res.evicted_terminals > 0) rep.AddIntOption("EVICT_TERMINALS", limits.max_completed);
  rep.AddIntOption("NOW", now_ms);
  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  ValkeyModule_Replicate(ctx, "Q.ENQUEUE", "v", rep.args.data(), rep.args.size());
}

// Q.ENQUEUE key payload [ID id] [PRIORITY p] [DELAY ms] [MAX_ATTEMPTS n]
//   [BACKOFF FIXED|EXP base_ms [MAX max_ms]] [LEASE_TTL ms]
//   [DEDUP_KEY dk] [DEDUP_TTL ms] [DEPENDS_ON count id1 ... [ON_DEP_FAIL FAIL|IGNORE]]
//   [KEEP_COMPLETED 0|1] [NOW ms]
int CmdEnqueue(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  EnqueueRequest req;
  if (const char* err = ParseEnqueue(argv, argc, req)) return ValkeyModule_ReplyWithError(ctx, err);

  auto& opts = req.opts;
  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  if (req.force_evict_terminals) {
    limits.max_completed = req.evict_max_completed;
  }
  // Resolve effective default lease TTL at enqueue time so replicas with different default-lease-ttl-ms stay identical
  if (opts.lease_ttl_ms == 0) {
    opts.lease_ttl_ms = limits.default_lease_ttl_ms;
  }

  int64_t now_ms = ResolveNow(req.has_now, req.explicit_now);
  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  bool created = false;
  QueueEngine* q = OpenOrCreateQueue(ctx, argv[1], &key, &wrong_type, &created);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR out of memory");
  }

  EnqueueResult res = q->Enqueue(opts, now_ms, limits, req.force_evict_terminals);
  bool paused = q->IsPaused();
  if (res.err == QErr::kOk) {
    SyncTracker(ctx, argv[1], *q, req.has_now, now_ms);
  } else if (created) {
    ValkeyModule_DeleteKey(key);
  }
  ValkeyModule_CloseKey(key);

  if (res.err != QErr::kOk) {
    return ValkeyModule_ReplyWithError(ctx, QErrMessage(res.err));
  }

  if (res.is_duplicate) {
    GetQueueMetrics().dedup_hits.fetch_add(1, std::memory_order_relaxed);
  } else {
    GetQueueMetrics().enqueued.fetch_add(1, std::memory_order_relaxed);
    if (res.state == JobState::kDead) {
      GetQueueMetrics().dead_lettered.fetch_add(1, std::memory_order_relaxed);
      GetQueueMetrics().dag_cascaded_dead.fetch_add(1, std::memory_order_relaxed);
    }

    ReplicateEnqueue(ctx, argv, opts, now_ms, res, limits);
    if (res.became_ready && !paused) {
      ValkeyModule_SignalKeyAsReady(ctx, argv[1]);
    }
  }

  ValkeyModule_ReplyWithMap(ctx, 3);
  ReplyKVStr(ctx, "id", res.job_id);
  ReplyKVStr(ctx, "state", JobStateName(res.state));
  ReplyKVBool(ctx, "duplicate", res.is_duplicate);
  return VALKEYMODULE_OK;
}

// Validate each pair in order. The caller discards the request on failure.
const char* ParseDequeue(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, DequeueRequest& req) {
  auto& opts = req.options;
  for (int pos = 2; pos < argc; pos += 2) {
    const auto kw = ArgView(argv[pos]);
    auto* value = pos + 1 < argc ? argv[pos + 1] : nullptr;
    if (EqIgnoreCase(kw, "COUNT")) {
      if (!ParseOptionInteger(value, opts.count, 1, 10000)) return "ERR invalid COUNT";
    } else if (EqIgnoreCase(kw, "LEASE_SEED") && IsReplaying(ctx)) {
      if (!value || !ParseU64(value, &req.replay_seed) || req.replay_seed > kMaxLeaseSeed) {
        return "ERR invalid LEASE_SEED";
      }
    } else if (EqIgnoreCase(kw, "WORKER")) {
      if (!value) return "ERR missing WORKER value";
      req.worker_arg = value;
      req.worker = ArgView(value);
    } else if (EqIgnoreCase(kw, "LEASE_TTL")) {
      if (!ParseOptionInteger(value, opts.lease_ttl_override, 1)) return "ERR invalid LEASE_TTL";
    } else if (EqIgnoreCase(kw, "BLOCK")) {
      if (!ParseOptionInteger(value, req.block_ms, 0, kMaxBlockTimeoutMs)) return "ERR invalid BLOCK timeout";
    } else if (EqIgnoreCase(kw, "MAX_COMPLETED")) {
      if (!ParseMaxCompleted(argv, argc, pos, &opts.max_completed_override)) return "ERR invalid MAX_COMPLETED";
      opts.has_max_completed = true;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (!value || !ParseI64(value, &opts.explicit_now)) return "ERR invalid NOW";
      opts.has_now = true;
    } else {
      return "ERR syntax error in Q.DEQUEUE";
    }
  }
  return nullptr;
}

// Q.DEQUEUE key [COUNT n] [WORKER w] [LEASE_TTL ms] [BLOCK ms] [NOW ms]
int CmdDequeue(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);

  DequeueRequest req;
  if (const char* err = ParseDequeue(ctx, argv, argc, req)) return ValkeyModule_ReplyWithError(ctx, err);
  if (TryDequeue(ctx, argv[1], req, DequeueSource::kCommand) == VALKEYMODULE_OK) return VALKEYMODULE_OK;
  if (req.block_ms < 0 || (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_DENY_BLOCKING)) {
    return ValkeyModule_ReplyWithArray(ctx, 0);
  }

  void* raw = RMAlloc(sizeof(BlockedDequeueReq));
  if (!raw) return ValkeyModule_ReplyWithError(ctx, "ERR out of memory");
  auto* blocked = new (raw) BlockedDequeueReq{req.options, std::string(req.worker)};
  ValkeyModule_BlockClientOnKeys(ctx, DequeueReplyCb, DequeueTimeoutCb, DequeueFreeCb,
                                 static_cast<long long>(req.block_ms), &argv[1], 1, blocked);
  return VALKEYMODULE_OK;
}

// On failure the key is closed and the caller's error reply is complete.
QueueEngine* OpenJobQueue(ValkeyModuleCtx* ctx, ValkeyModuleString* name, ValkeyModuleKey** key) {
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, name, VALKEYMODULE_READ | VALKEYMODULE_WRITE, key, &wrong_type);
  if (!q) {
    ValkeyModule_CloseKey(*key);
    ValkeyModule_ReplyWithError(ctx, wrong_type ? VALKEYMODULE_ERRORMSG_WRONGTYPE : QErrMessage(QErr::kJobNotFound));
  }
  return q;
}

struct CompletionOptions {
  bool has_completed_ttl = false;
  int64_t completed_ttl_override = 0;
  bool has_max_completed = false;
  uint32_t max_completed_override = 0;

  const char* Parse(std::string_view kw, ValkeyModuleString** argv, int argc, int pos) {
    if (EqIgnoreCase(kw, "COMPLETED_TTL")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &completed_ttl_override) || completed_ttl_override < 0) {
        return "ERR invalid COMPLETED_TTL";
      }
      has_completed_ttl = true;
    } else {
      if (!ParseMaxCompleted(argv, argc, pos, &max_completed_override)) return "ERR invalid MAX_COMPLETED";
      has_max_completed = true;
    }
    return nullptr;
  }
  void Apply(QueueLimits& limits) const {
    if (has_completed_ttl) limits.completed_ttl_ms = completed_ttl_override;
    if (has_max_completed) limits.max_completed = max_completed_override;
  }
};

// Q.ACK key job_id [LEASE lease_id] [RESULT payload] [NOW ms]
int CmdAck(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  std::string_view job_id = ArgView(argv[2]);
  bool check_lease = false;
  uint64_t lease_id = 0;
  std::string_view result_payload;
  bool has_result = false;
  CompletionOptions completion;
  bool has_now = false;
  int64_t explicit_now = 0;

  int pos = 3;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "LEASE")) {
      if (pos + 1 >= argc || !ParseU64(argv[pos + 1], &lease_id)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid LEASE id");
      }
      check_lease = true;
      pos += 2;
    } else if (EqIgnoreCase(kw, "RESULT")) {
      if (pos + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR missing RESULT payload");
      result_payload = ArgView(argv[pos + 1]);
      has_result = true;
      pos += 2;
    } else if (EqIgnoreCase(kw, "COMPLETED_TTL") || EqIgnoreCase(kw, "MAX_COMPLETED")) {
      if (const char* error = completion.Parse(kw, argv, argc, pos)) return ValkeyModule_ReplyWithError(ctx, error);
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error in Q.ACK");
    }
  }

  int64_t now_ms = ResolveNow(has_now, explicit_now);
  ValkeyModuleKey* key = nullptr;
  QueueEngine* q = OpenJobQueue(ctx, argv[1], &key);
  if (!q) return VALKEYMODULE_OK;

  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  completion.Apply(limits);
  AckResult res = q->Ack(job_id, lease_id, check_lease, result_payload, now_ms, limits);
  bool paused = q->IsPaused();
  if (res.err == QErr::kOk) {
    SyncTracker(ctx, argv[1], *q, has_now, now_ms);
  }
  ValkeyModule_CloseKey(key);

  if (res.err != QErr::kOk) {
    return ValkeyModule_ReplyWithError(ctx, QErrMessage(res.err));
  }

  GetQueueMetrics().acked.fetch_add(1, std::memory_order_relaxed);
  uint32_t total_unblocked = res.unblocked_ready + res.unblocked_delayed;
  if (total_unblocked > 0) {
    GetQueueMetrics().dag_unblocked.fetch_add(total_unblocked, std::memory_order_relaxed);
  }

  ScopedRepArgs rep(ctx);
  // The key and job ID are borrowed. ACK adds at most five option pairs
  // (lease, result, both retention settings and the primary's clock).
  rep.args.reserve(12);
  rep.owned.reserve(10);
  rep.AddRef(argv[1]);
  rep.AddRef(argv[2]);
  if (check_lease) {
    rep.AddCStr("LEASE");
    rep.AddI64(static_cast<int64_t>(lease_id));
  }
  if (has_result) {
    rep.AddCStr("RESULT");
    rep.AddStr(result_payload);
  }
  rep.AddCStr("COMPLETED_TTL");
  rep.AddI64(limits.completed_ttl_ms);
  rep.AddCStr("MAX_COMPLETED");
  rep.AddI64(limits.max_completed);
  rep.AddCStr("NOW");
  rep.AddI64(now_ms);
  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  ValkeyModule_Replicate(ctx, "Q.ACK", "v", rep.args.data(), rep.args.size());

  if (res.unblocked_ready > 0 && !paused) {
    ValkeyModule_SignalKeyAsReady(ctx, argv[1]);
  }

  ValkeyModule_ReplyWithMap(ctx, 3);
  ReplyKVBool(ctx, "ok", true);
  ReplyKVU64(ctx, "unblocked_ready", res.unblocked_ready);
  ReplyKVU64(ctx, "unblocked_delayed", res.unblocked_delayed);
  return VALKEYMODULE_OK;
}

// ERROR borrows the command argument through propagation. A null pointer
// denotes omission, so an explicit empty message still goes to replicas.
struct NackRequest {
  uint64_t lease_id = 0;
  ValkeyModuleString* error = nullptr;
  int64_t delay_ms = -1;  // Only an omitted delay uses the job's backoff.
  int64_t explicit_now = 0;
  bool check_lease = false;
  bool force_dead = false;
  bool has_now = false;
};

// Stop at the first malformed option before opening the queue. Repeated
// pairs overwrite their previous value, and DEAD has no argument.
const char* ParseNack(ValkeyModuleString** argv, int argc, NackRequest& req) {
  int pos = 3;
  while (pos < argc) {
    const auto kw = ArgView(argv[pos++]);
    auto* value = pos < argc ? argv[pos] : nullptr;
    if (EqIgnoreCase(kw, "LEASE")) {
      if (!value || !ParseU64(value, &req.lease_id)) return "ERR invalid LEASE id";
      req.check_lease = true;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (!value || !ParseI64(value, &req.explicit_now)) return "ERR invalid NOW";
      req.has_now = true;
    } else if (EqIgnoreCase(kw, "ERROR")) {
      if (!value) return "ERR missing ERROR message";
      req.error = value;
    } else if (EqIgnoreCase(kw, "DELAY")) {
      if (!ParseOptionInteger(value, req.delay_ms)) return "ERR invalid DELAY";
    } else if (EqIgnoreCase(kw, "DEAD")) {
      req.force_dead = true;
      continue;
    } else {
      return "ERR syntax error in Q.NACK";
    }
    ++pos;
  }
  return nullptr;
}

void ReplicateNack(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, const NackRequest& req, int64_t now_ms) {
  ScopedRepArgs rep(ctx);
  // Key, job ID and optional error are borrowed. Four pairs plus DEAD
  // require at most eight owned strings.
  rep.args.reserve(11);
  rep.owned.reserve(8);
  rep.AddRef(argv[1]);
  rep.AddRef(argv[2]);
  if (req.check_lease) rep.AddIntOption("LEASE", static_cast<int64_t>(req.lease_id));
  if (req.error) {
    rep.AddCStr("ERROR");
    rep.AddRef(req.error);
  }
  if (req.delay_ms >= 0) rep.AddIntOption("DELAY", req.delay_ms);
  if (req.force_dead) rep.AddCStr("DEAD");
  rep.AddIntOption("NOW", now_ms);
  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  ValkeyModule_Replicate(ctx, "Q.NACK", "v", rep.args.data(), rep.args.size());
}

// Q.NACK key job_id [LEASE lease_id] [ERROR msg] [DELAY ms] [DEAD] [NOW ms]
int CmdNack(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  NackRequest req;
  if (const char* err = ParseNack(argv, argc, req)) return ValkeyModule_ReplyWithError(ctx, err);

  const int64_t now_ms = ResolveNow(req.has_now, req.explicit_now);
  ValkeyModuleKey* key = nullptr;
  QueueEngine* q = OpenJobQueue(ctx, argv[1], &key);
  if (!q) return VALKEYMODULE_OK;

  const auto error = req.error ? ArgView(req.error) : std::string_view{};
  const auto res = q->Nack(ArgView(argv[2]), req.lease_id, req.check_lease, error, req.delay_ms, req.force_dead, now_ms,
                           SnapshotEffectiveLimits(ctx));
  if (res.err != QErr::kOk) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, QErrMessage(res.err));
  }
  const bool paused = q->IsPaused();
  SyncTracker(ctx, argv[1], *q, req.has_now, now_ms);
  ValkeyModule_CloseKey(key);

  auto& m = GetQueueMetrics();
  m.nacked.fetch_add(1, std::memory_order_relaxed);
  if (res.new_state == JobState::kDead) {
    m.dead_lettered.fetch_add(1 + res.cascaded_dead, std::memory_order_relaxed);
    if (res.cascaded_dead > 0) m.dag_cascaded_dead.fetch_add(res.cascaded_dead, std::memory_order_relaxed);
  }
  uint32_t total_unblocked = res.unblocked_ready + res.unblocked_delayed;
  if (total_unblocked > 0) {
    m.dag_unblocked.fetch_add(total_unblocked, std::memory_order_relaxed);
  }

  ReplicateNack(ctx, argv, req, now_ms);
  if ((res.new_state == JobState::kReady || res.unblocked_ready > 0) && !paused) {
    ValkeyModule_SignalKeyAsReady(ctx, argv[1]);
  }

  ValkeyModule_ReplyWithMap(ctx, 4);
  ReplyKVStr(ctx, "state", JobStateName(res.new_state));
  ReplyKVI64(ctx, "next_visible_at_ms", res.next_visible_at_ms);
  ReplyKVU64(ctx, "cascaded_dead", res.cascaded_dead);
  ReplyKVU64(ctx, "unblocked_ready", res.unblocked_ready);
  return VALKEYMODULE_OK;
}

// Q.RENEW key job_id LEASE lease_id [TTL ms] [NOW ms]
int CmdRenew(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 5) return ValkeyModule_WrongArity(ctx);

  std::string_view job_id = ArgView(argv[2]);
  bool has_lease = false;
  uint64_t lease_id = 0;
  int64_t ttl_override = 0;
  bool has_now = false;
  int64_t explicit_now = 0;

  int pos = 3;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "LEASE")) {
      if (pos + 1 >= argc || !ParseU64(argv[pos + 1], &lease_id)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid LEASE id");
      }
      has_lease = true;
      pos += 2;
    } else if (EqIgnoreCase(kw, "TTL")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v <= 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid TTL");
      }
      ttl_override = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error in Q.RENEW");
    }
  }
  if (!has_lease) return ValkeyModule_ReplyWithError(ctx, "ERR Q.RENEW requires LEASE <id>");

  int64_t now_ms = ResolveNow(has_now, explicit_now);
  ValkeyModuleKey* key = nullptr;
  QueueEngine* q = OpenJobQueue(ctx, argv[1], &key);
  if (!q) return VALKEYMODULE_OK;

  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  int64_t new_exp = 0;
  int64_t effective_ttl = 0;
  bool changed = false;
  QErr err = q->Renew(job_id, lease_id, ttl_override, now_ms, limits, &new_exp, &effective_ttl, &changed);
  if (err == QErr::kOk) {
    SyncTracker(ctx, argv[1], *q, has_now, now_ms);
  }
  ValkeyModule_CloseKey(key);

  if (err != QErr::kOk) {
    return ValkeyModule_ReplyWithError(ctx, QErrMessage(err));
  }

  // Always replicate resolved effective TTL so replicas with different default-lease-ttl-ms stay identical
  if (!changed) return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(new_exp));
  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  ScopedRepArgs rep(ctx);
  rep.AddRef(argv[1]);
  rep.AddRef(argv[2]);
  rep.AddCStr("LEASE");
  rep.AddI64(static_cast<int64_t>(lease_id));
  rep.AddCStr("TTL");
  rep.AddI64(effective_ttl);
  rep.AddCStr("NOW");
  rep.AddI64(now_ms);
  ValkeyModule_Replicate(ctx, "Q.RENEW", "v", rep.args.data(), rep.args.size());

  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(new_exp));
}

// Q.CANCEL key job_id [FORCE] [NOW ms]
int CmdCancel(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  std::string_view job_id = ArgView(argv[2]);
  bool force = false;
  CompletionOptions completion;
  bool has_now = false;
  int64_t explicit_now = 0;

  int pos = 3;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "FORCE")) {
      force = true;
      pos += 1;
    } else if (EqIgnoreCase(kw, "COMPLETED_TTL") || EqIgnoreCase(kw, "MAX_COMPLETED")) {
      if (const char* error = completion.Parse(kw, argv, argc, pos)) return ValkeyModule_ReplyWithError(ctx, error);
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error in Q.CANCEL");
    }
  }

  int64_t now_ms = ResolveNow(has_now, explicit_now);
  ValkeyModuleKey* key = nullptr;
  QueueEngine* q = OpenJobQueue(ctx, argv[1], &key);
  if (!q) return VALKEYMODULE_OK;

  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  completion.Apply(limits);
  CancelResult res = q->Cancel(job_id, force, now_ms, limits);
  bool paused = q->IsPaused();
  if (res.err == QErr::kOk) {
    SyncTracker(ctx, argv[1], *q, has_now, now_ms);
  }
  ValkeyModule_CloseKey(key);

  if (res.err != QErr::kOk) {
    return ValkeyModule_ReplyWithError(ctx, QErrMessage(res.err));
  }

  auto& m = GetQueueMetrics();
  m.cancelled.fetch_add(1, std::memory_order_relaxed);
  if (res.cascaded_dead > 0) {
    m.dead_lettered.fetch_add(res.cascaded_dead, std::memory_order_relaxed);
    m.dag_cascaded_dead.fetch_add(res.cascaded_dead, std::memory_order_relaxed);
  }
  uint32_t total_unblocked = res.unblocked_ready + res.unblocked_delayed;
  if (total_unblocked > 0) {
    m.dag_unblocked.fetch_add(total_unblocked, std::memory_order_relaxed);
  }

  ScopedRepArgs rep(ctx);
  rep.AddRef(argv[1]);
  rep.AddRef(argv[2]);
  if (force) rep.AddCStr("FORCE");
  rep.AddCStr("COMPLETED_TTL");
  rep.AddI64(limits.completed_ttl_ms);
  rep.AddCStr("MAX_COMPLETED");
  rep.AddI64(limits.max_completed);
  rep.AddCStr("NOW");
  rep.AddI64(now_ms);
  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  ValkeyModule_Replicate(ctx, "Q.CANCEL", "v", rep.args.data(), rep.args.size());

  if (res.unblocked_ready > 0 && !paused) {
    ValkeyModule_SignalKeyAsReady(ctx, argv[1]);
  }

  ValkeyModule_ReplyWithMap(ctx, 3);
  ReplyKVBool(ctx, "ok", true);
  ReplyKVU64(ctx, "cascaded_dead", res.cascaded_dead);
  ReplyKVU64(ctx, "unblocked_ready", res.unblocked_ready);
  return VALKEYMODULE_OK;
}

// Q.GET key job_id
int CmdGet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], VALKEYMODULE_READ, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithNull(ctx);
  }

  JobSnapshot snap;
  bool found = q->GetJob(ArgView(argv[2]), &snap);
  ValkeyModule_CloseKey(key);

  if (!found) return ValkeyModule_ReplyWithNull(ctx);
  ReplyJobSnapshot(ctx, snap);
  return VALKEYMODULE_OK;
}

// Q.INFO key
int CmdInfo(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], VALKEYMODULE_READ, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithNull(ctx);
  }

  QueueInfoSnapshot info = q->GetInfo();
  ValkeyModule_CloseKey(key);

  ValkeyModule_ReplyWithMap(ctx, 22);
  ReplyKVU64(ctx, "pending", info.pending);
  ReplyKVU64(ctx, "delayed", info.delayed);
  ReplyKVU64(ctx, "ready", info.ready);
  ReplyKVU64(ctx, "active", info.active);
  ReplyKVU64(ctx, "completed", info.completed);
  ReplyKVU64(ctx, "dead", info.dead);
  ReplyKVU64(ctx, "cancelled", info.cancelled);
  ReplyKVU64(ctx, "dedup_entries", info.dedup_entries);
  ReplyKVBool(ctx, "paused", info.paused);
  ReplyKVI64(ctx, "next_wake_ms", info.next_wake_ms);
  ReplyKVU64(ctx, "enqueued", info.stats.enqueued);
  ReplyKVU64(ctx, "dedup_hits", info.stats.dedup_hits);
  ReplyKVU64(ctx, "dequeued", info.stats.dequeued);
  ReplyKVU64(ctx, "acked", info.stats.acked);
  ReplyKVU64(ctx, "nacked", info.stats.nacked);
  ReplyKVU64(ctx, "dead_lettered", info.stats.dead_lettered);
  ReplyKVU64(ctx, "cancelled_total", info.stats.cancelled);
  ReplyKVU64(ctx, "replayed", info.stats.replayed);
  ReplyKVU64(ctx, "expired_leases", info.stats.expired_leases);
  ReplyKVU64(ctx, "delayed_promoted", info.stats.delayed_promoted);
  ReplyKVU64(ctx, "dag_unblocked", info.stats.dag_unblocked);
  ReplyKVU64(ctx, "dag_cascaded_dead", info.stats.dag_cascaded_dead);
  return VALKEYMODULE_OK;
}

// Q.PAUSE key
int CmdPause(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  bool created = false;
  QueueEngine* q = OpenOrCreateQueue(ctx, argv[1], &key, &wrong_type, &created);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR out of memory");
  }

  bool changed = q->Pause();
  ValkeyModule_CloseKey(key);
  if (changed) {
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, changed ? 1 : 0);
}

// Q.RESUME key
int CmdResume(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  bool changed = q->Resume();
  bool has_ready = q->ReadyCount() > 0;
  ValkeyModule_CloseKey(key);

  if (changed) {
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
    if (has_ready) {
      ValkeyModule_SignalKeyAsReady(ctx, argv[1]);
    }
  }
  return ValkeyModule_ReplyWithLongLong(ctx, changed ? 1 : 0);
}

// Q.DLQ.LIST key [OFFSET n] [COUNT n]
int CmdDlqList(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);

  uint32_t offset = 0;
  uint32_t count = 50;
  int pos = 2;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "OFFSET")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 ||
          v > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid OFFSET");
      }
      offset = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "COUNT")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > 10000) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid COUNT");
      }
      count = static_cast<uint32_t>(v);
      pos += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error in Q.DLQ.LIST");
    }
  }

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], VALKEYMODULE_READ, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithArray(ctx, 0);
  }

  auto items = q->DlqList(offset, count);
  ValkeyModule_CloseKey(key);

  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(items.size()));
  for (const auto& snap : items) {
    ReplyJobSnapshot(ctx, snap);
  }
  return VALKEYMODULE_OK;
}

// IDs are owned by this request through replication. A successful ID clause
// always contributes at least one entry, even if the literal ID is empty.
struct DlqReplayRequest {
  ReplayPolicy policy = ReplayPolicy::kRespectDeps;
  std::vector<std::string> ids;
  uint32_t count = 1;
  int64_t delay_ms = 0;
  bool has_now = false;
  int64_t explicit_now = 0;
};

// Validate the entire request before looking up the key. A malformed token
// takes precedence over the final check for conflicting selectors.
const char* ParseDlqReplay(ValkeyModuleString** argv, int argc, DlqReplayRequest& req) {
  bool in_ids = false;
  bool has_count = false;
  int pos = 2;
  while (pos < argc) {
    const auto token = ArgView(argv[pos++]);
    if (EqIgnoreCase(token, "ID")) {
      if (pos == argc) return "ERR missing ID value";
      req.ids.emplace_back(ArgView(argv[pos++]));  // Always literal, including ID, COUNT, DELAY and NOW.
      in_ids = true;
      continue;
    }

    auto* value = pos < argc ? argv[pos] : nullptr;
    if (EqIgnoreCase(token, "COUNT")) {
      if (!ParseOptionInteger(value, req.count, 1, 100000)) return "ERR invalid COUNT";
      has_count = true;
    } else if (EqIgnoreCase(token, "DELAY")) {
      if (!ParseOptionInteger(value, req.delay_ms)) return "ERR invalid DELAY";
    } else if (EqIgnoreCase(token, "NOW")) {
      if (!value || !ParseI64(value, &req.explicit_now)) return "ERR invalid NOW";
      req.has_now = true;
    } else if (in_ids) {
      req.ids.emplace_back(token);  // FORCE inside an ID list is another job ID.
      continue;
    } else if (EqIgnoreCase(token, "FORCE")) {
      req.policy = ReplayPolicy::kForce;
      continue;
    } else {
      return "ERR syntax error in Q.DLQ.REPLAY";
    }
    in_ids = false;
    ++pos;
  }

  if (has_count && !req.ids.empty()) return "ERR ID and COUNT are mutually exclusive";
  return nullptr;
}

// Replicate the original selection, including skipped IDs. Pair every ID
// with its own marker so keyword-named jobs remain literal on replay.
void ReplicateDlqReplay(ValkeyModuleCtx* ctx, ValkeyModuleString* key, const DlqReplayRequest& req, int64_t now_ms) {
  ScopedRepArgs rep(ctx);
  rep.args.reserve(8 + 2 * req.ids.size());
  rep.owned.reserve(7 + 2 * req.ids.size());
  rep.AddRef(key);
  if (req.policy == ReplayPolicy::kForce) rep.AddCStr("FORCE");
  if (req.ids.empty()) {
    rep.AddIntOption("COUNT", req.count);
  } else {
    for (const auto& id : req.ids) {
      rep.AddCStr("ID");
      rep.AddStr(id);
    }
  }
  if (req.delay_ms > 0) rep.AddIntOption("DELAY", req.delay_ms);
  rep.AddIntOption("NOW", now_ms);
  ValkeyModule_SignalModifiedKey(ctx, key);
  ValkeyModule_Replicate(ctx, "Q.DLQ.REPLAY", "v", rep.args.data(), rep.args.size());
}

// Q.DLQ.REPLAY key [FORCE] [ID id [id2 ...] | ID id1 ID id2 ... | COUNT n] [DELAY ms] [NOW ms]
int CmdDlqReplay(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);

  DlqReplayRequest req;
  if (const char* err = ParseDlqReplay(argv, argc, req)) return ValkeyModule_ReplyWithError(ctx, err);

  const int64_t now_ms = ResolveNow(req.has_now, req.explicit_now);
  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  bool any_ready = false;
  const uint32_t replayed = req.ids.empty()
                                ? q->DlqReplayCount(req.count, req.delay_ms, now_ms, &any_ready, nullptr, req.policy)
                                : q->DlqReplayByIds(req.ids, req.delay_ms, now_ms, &any_ready, req.policy);
  const bool paused = q->IsPaused();
  if (replayed > 0) SyncTracker(ctx, argv[1], *q);
  ValkeyModule_CloseKey(key);

  if (replayed > 0) {
    GetQueueMetrics().replayed.fetch_add(replayed, std::memory_order_relaxed);
    ReplicateDlqReplay(ctx, argv[1], req, now_ms);
    if (any_ready && !paused) ValkeyModule_SignalKeyAsReady(ctx, argv[1]);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(replayed));
}

// Q.DLQ.PURGE key [COUNT n]
int CmdDlqPurge(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);

  bool has_count = false;
  uint32_t count = 0;
  int pos = 2;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "COUNT")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > 1000000) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid COUNT");
      }
      has_count = true;
      count = static_cast<uint32_t>(v);
      pos += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error in Q.DLQ.PURGE");
    }
  }

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q || (has_count && count == 0)) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  uint32_t purged = q->DlqPurge(count, !has_count);
  ValkeyModule_CloseKey(key);
  if (purged > 0) {
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(purged));
}

// Q.TICK key [NOW ms] [LIMIT n]
int CmdTick(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);

  bool has_now = false;
  int64_t explicit_now = 0;
  bool has_max_completed = false;
  uint32_t max_completed_override = 0;
  uint32_t limit = GetQueueConfig().tick_batch_limit.load(std::memory_order_relaxed);
  if (limit == 0) limit = kDefaultTickBatchLimit;

  int pos = 2;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else if (EqIgnoreCase(kw, "LIMIT")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 1 || v > 100000) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid LIMIT");
      }
      limit = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "MAX_COMPLETED")) {
      if (!ParseMaxCompleted(argv, argc, pos, &max_completed_override)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid MAX_COMPLETED");
      }
      has_max_completed = true;
      pos += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error in Q.TICK");
    }
  }

  int64_t now_ms = ResolveNow(has_now, explicit_now);
  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    ValkeyModule_CloseKey(key);
    UntrackQueueKey(ValkeyModule_GetSelectedDb(ctx), ArgView(argv[1]));
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  if (has_max_completed) limits.max_completed = max_completed_override;
  TickResult tr = q->Tick(now_ms, limit, limits);
  bool paused = q->IsPaused();
  SyncTracker(ctx, argv[1], *q);
  ValkeyModule_CloseKey(key);

  GetQueueMetrics().ticks_executed.fetch_add(1, std::memory_order_relaxed);
  RecordTickMetrics(tr);
  g_last_tick_work = tr.TotalWork();

  if (TickMutated(tr)) {
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    ValkeyModule_Replicate(ctx, "Q.TICK", "sclclcl", argv[1], "NOW", static_cast<long long>(now_ms), "LIMIT",
                          static_cast<long long>(limit), "MAX_COMPLETED",
                          static_cast<long long>(limits.max_completed));
  }
  if (tr.AnyBecameReady() && !paused) {
    ValkeyModule_SignalKeyAsReady(ctx, argv[1]);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(tr.TotalTransitions()));
}

// Q.LOADCHUNK key chunk_idx total_chunks data
int CmdLoadChunk(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 5) return ValkeyModule_WrongArity(ctx);

  // Internal replay is serialized by the server. Interactive uploads cannot
  // safely share a (db,key) buffer and have no whole-stream integrity check.
  if (!IsReplaying(ctx)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR Q.LOADCHUNK is reserved for AOF and replication");
  }

  int64_t idx = 0, total = 0;
  if (!ParseI64(argv[2], &idx) || !ParseI64(argv[3], &total) || total < 1 ||
      idx < 0 || idx >= total) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid Q.LOADCHUNK index or total");
  }

  gemini::ChunkStageRequest req;
  req.db = ValkeyModule_GetSelectedDb(ctx);
  req.owner = 0;  // Q.LOADCHUNK is strictly replay / loading / slot-import only.
  req.key = ArgView(argv[1]);
  req.chunk_idx = idx;
  req.total_chunks = total;
  req.payload = ArgView(argv[4]);
  req.now_ms = static_cast<int64_t>(ValkeyModule_Milliseconds());

  auto res = GetQueueChunkStaging().Feed(req);
  if (res.status == gemini::ChunkStageStatus::kOutOfOrder) {
    return ValkeyModule_ReplyWithError(ctx, "ERR out-of-order Q.LOADCHUNK");
  }
  if (res.status == gemini::ChunkStageStatus::kIncomplete) {
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  // Final chunk: decode and commit atomically
  std::string_view full_buf(res.completed.buffer.data(), res.completed.buffer.size());

  void* raw = RMAlloc(sizeof(QueueEngine));
  if (!raw) return ValkeyModule_ReplyWithError(ctx, "ERR out of memory");
  auto* q = new (raw) QueueEngine();
  QErr err = DecodeQueue(full_buf, q);
  if (err != QErr::kOk) {
    q->~QueueEngine();
    RMFree(q);
    return ValkeyModule_ReplyWithError(ctx, QErrMessage(err));
  }

  auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  int ktype = ValkeyModule_KeyType(key);
  if (ktype != VALKEYMODULE_KEYTYPE_EMPTY &&
      (ktype != VALKEYMODULE_KEYTYPE_MODULE || ValkeyModule_ModuleTypeGetType(key) != QueueModuleType)) {
    ValkeyModule_CloseKey(key);
    q->~QueueEngine();
    RMFree(q);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  ValkeyModule_ModuleTypeSetValue(key, QueueModuleType, q);
  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  SyncTracker(ctx, argv[1], *q);
  bool has_ready = !q->IsPaused() && q->ReadyCount() > 0;
  ValkeyModule_CloseKey(key);

  GetQueueMetrics().loadchunks_executed.fetch_add(1, std::memory_order_relaxed);
  auto chunks = SplitIntoChunks(full_buf, kDefaultAofChunkSize);
  for (size_t i = 0; i < chunks.size(); ++i) {
    ValkeyModule_Replicate(ctx, "Q.LOADCHUNK", "sllb", argv[1], static_cast<long long>(i),
                          static_cast<long long>(chunks.size()), chunks[i].data(), chunks[i].size());
  }
  const bool slot_import =
      (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT) != 0;
  if (has_ready && !slot_import) {
    ValkeyModule_SignalKeyAsReady(ctx, argv[1]);
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

}  // namespace

gemini::ChunkStagingTable<>& GetQueueChunkStaging() {
  static gemini::ChunkStagingTable<> staging([] {
    gemini::ChunkStagingOptions opts;
    opts.ttl_ms = gemini::kDefaultChunkStagingTtlMs;
    opts.erase_on_out_of_order = false;
    return opts;
  }());
  return staging;
}

void PruneStaleQueueChunkStaging(int64_t now_ms) {
  GetQueueChunkStaging().EvictExpired(
      now_ms, /*interactive_only=*/false, [](const gemini::ChunkStageKey& k, const auto&) {
        return IsQueueSlotImporting(std::string_view(k.key.data(), k.key.size()));
      });
}

void ResetLastTickWork() { g_last_tick_work = 0; }

uint32_t ConsumeLastTickWork() {
  uint32_t w = g_last_tick_work;
  g_last_tick_work = 0;
  return w;
}

int RegisterQueueCommands(ValkeyModuleCtx* ctx) {
  using gemini::RegisterSingleKeyCmd;
  if (RegisterSingleKeyCmd(ctx, "Q.ENQUEUE", CmdEnqueue, "write deny-oom", -3, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.DEQUEUE", CmdDequeue, "write", -2, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.ACK", CmdAck, "write", -3, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.NACK", CmdNack, "write", -3, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.RENEW", CmdRenew, "write fast", -5, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.CANCEL", CmdCancel, "write", -3, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.GET", CmdGet, "readonly fast", 3, false) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.INFO", CmdInfo, "readonly fast", 2, false) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.PAUSE", CmdPause, "write fast", 2, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.RESUME", CmdResume, "write fast", 2, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.DLQ.LIST", CmdDlqList, "readonly", -2, false) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.DLQ.REPLAY", CmdDlqReplay, "write", -2, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.DLQ.PURGE", CmdDlqPurge, "write", -2, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.TICK", CmdTick, "write", -2, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.LOADCHUNK", CmdLoadChunk, "write deny-oom", 5, true) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  return VALKEYMODULE_OK;
}

}  // namespace gemini_queue
