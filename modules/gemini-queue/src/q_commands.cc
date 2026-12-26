#include "q_commands.h"
#include "module_key_spec.h"

#include <cstring>
#include <limits>
#include <new>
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

void SyncTracker(ValkeyModuleCtx* ctx, ValkeyModuleString* key_str, const QueueEngine& q, int64_t real_now_ms = -1) {
  if (real_now_ms >= 0) {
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

// ── Blocking Q.DEQUEUE callbacks ──────────────────────────────────────────

struct BlockedDequeueReq {
  uint32_t count = 1;
  std::string worker;
  int64_t lease_ttl_override = 0;
  bool has_now = false;
  int64_t explicit_now = 0;
  bool has_max_completed = false;
  uint32_t max_completed_override = 0;
};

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

int DequeueReplyCb(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  auto* req = static_cast<BlockedDequeueReq*>(ValkeyModule_GetBlockedClientPrivateData(ctx));
  ValkeyModuleString* key_str = ValkeyModule_GetBlockedClientReadyKey(ctx);
  if (!req || !key_str) return VALKEYMODULE_ERR;

  ValkeyModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, key_str, VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    ValkeyModule_CloseKey(key);
    return VALKEYMODULE_ERR;  // stay blocked
  }

  int64_t now_ms = ResolveNow(req->has_now, req->explicit_now);
  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  if (req->has_max_completed) {
    limits.max_completed = req->max_completed_override;
  }
  TickResult tr;
  uint64_t seed = LeaseSeed(ctx, *q);
  DequeuedJobView stack_views[64];
  std::vector<DequeuedJobView> heap_views;
  DequeuedJobView* view_buf = stack_views;
  if (req->count > 64) {
    heap_views.resize(req->count);
    view_buf = heap_views.data();
  }
  size_t got = q->DequeueViews(req->count, req->worker, req->lease_ttl_override, now_ms, limits, view_buf, &tr, seed);
  bool has_more_ready = !q->IsPaused() && q->ReadyCount() > 0;
  SyncTracker(ctx, key_str, *q, req->has_now ? -1 : now_ms);
  if (got > 0) {
    ReplyDequeuedJobs(ctx, view_buf, got);
  }
  ValkeyModule_CloseKey(key);

  RecordTickMetrics(tr);

  if (got == 0) {
    if (TickMutated(tr)) {
      ValkeyModule_SignalModifiedKey(ctx, key_str);
      ValkeyModule_Replicate(ctx, "Q.TICK", "sclclcl", key_str, "NOW", static_cast<long long>(now_ms), "LIMIT",
                            static_cast<long long>(kInlineTickBatchLimit), "MAX_COMPLETED",
                            static_cast<long long>(limits.max_completed));
    }
    return VALKEYMODULE_ERR;  // another consumer won the job; remain blocked
  }

  ReplicateDequeue(ctx, key_str, req->count, req->worker, nullptr, req->lease_ttl_override, limits.max_completed,
                   now_ms, seed);
  if (tr.AnyBecameReady() && has_more_ready) {
    ValkeyModule_SignalKeyAsReady(ctx, key_str);
  }
  GetQueueMetrics().dequeued.fetch_add(got, std::memory_order_relaxed);
  GetQueueMetrics().blocked_waiters_served.fetch_add(1, std::memory_order_relaxed);
  return VALKEYMODULE_OK;
}

// ── Command implementations ───────────────────────────────────────────────

// Q.ENQUEUE key payload [ID id] [PRIORITY p] [DELAY ms] [MAX_ATTEMPTS n]
//   [BACKOFF FIXED|EXP base_ms [MAX max_ms]] [LEASE_TTL ms]
//   [DEDUP_KEY dk] [DEDUP_TTL ms] [DEPENDS_ON count id1 ... [ON_DEP_FAIL FAIL|IGNORE]]
//   [KEEP_COMPLETED 0|1] [NOW ms]
int CmdEnqueue(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  EnqueueOpts opts;
  opts.payload = std::string(ArgView(argv[2]));
  bool has_now = false;
  int64_t explicit_now = 0;
  bool force_evict_terminals = false;
  uint32_t evict_max_completed = 0;

  int pos = 3;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "ID")) {
      if (pos + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: missing ID value");
      opts.job_id = std::string(ArgView(argv[pos + 1]));
      if (opts.job_id.empty()) return ValkeyModule_ReplyWithError(ctx, "ERR ID cannot be empty");
      pos += 2;
    } else if (EqIgnoreCase(kw, "PRIORITY")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < std::numeric_limits<int32_t>::min() ||
          v > std::numeric_limits<int32_t>::max()) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid PRIORITY");
      }
      opts.priority = static_cast<int32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "DELAY")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid DELAY");
      }
      opts.delay_ms = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "MAX_ATTEMPTS")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 1 || v > 1000000) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid MAX_ATTEMPTS");
      }
      opts.max_attempts = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "BACKOFF")) {
      if (pos + 2 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: BACKOFF requires type and base");
      std::string_view bt = ArgView(argv[pos + 1]);
      if (EqIgnoreCase(bt, "FIXED")) {
        opts.backoff_type = BackoffType::kFixed;
      } else if (EqIgnoreCase(bt, "EXP")) {
        opts.backoff_type = BackoffType::kExp;
      } else if (EqIgnoreCase(bt, "NONE")) {
        opts.backoff_type = BackoffType::kNone;
      } else {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid BACKOFF type");
      }
      int64_t base = 0;
      if (!ParseI64(argv[pos + 2], &base) || base < 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid BACKOFF base_ms");
      }
      opts.backoff_base_ms = base;
      pos += 3;
      if (pos < argc && EqIgnoreCase(ArgView(argv[pos]), "MAX")) {
        int64_t mx = 0;
        if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &mx) || mx < 0) {
          return ValkeyModule_ReplyWithError(ctx, "ERR invalid BACKOFF MAX");
        }
        opts.backoff_max_ms = mx;
        pos += 2;
      }
    } else if (EqIgnoreCase(kw, "LEASE_TTL")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid LEASE_TTL");
      }
      opts.lease_ttl_ms = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "DEDUP_KEY")) {
      if (pos + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: missing DEDUP_KEY value");
      opts.dedup_key = std::string(ArgView(argv[pos + 1]));
      if (opts.dedup_key.empty()) return ValkeyModule_ReplyWithError(ctx, "ERR DEDUP_KEY cannot be empty");
      pos += 2;
    } else if (EqIgnoreCase(kw, "DEDUP_TTL")) {
      int64_t ttl = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &ttl) || ttl < 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid DEDUP_TTL");
      }
      opts.dedup_ttl_ms = ttl;
      pos += 2;
    } else if (EqIgnoreCase(kw, "DEPENDS_ON")) {
      int64_t cnt = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &cnt) || cnt < 0 ||
          cnt > static_cast<int64_t>(argc - pos - 2)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid DEPENDS_ON count");
      }
      pos += 2;
      for (int64_t i = 0; i < cnt; ++i) {
        opts.depends_on.emplace_back(ArgView(argv[pos++]));
      }
    } else if (EqIgnoreCase(kw, "ON_DEP_FAIL")) {
      if (pos + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR missing ON_DEP_FAIL value");
      std::string_view pol = ArgView(argv[pos + 1]);
      if (EqIgnoreCase(pol, "FAIL")) {
        opts.on_dep_fail = OnDepFail::kFail;
      } else if (EqIgnoreCase(pol, "IGNORE")) {
        opts.on_dep_fail = OnDepFail::kIgnore;
      } else {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid ON_DEP_FAIL policy");
      }
      pos += 2;
    } else if (EqIgnoreCase(kw, "KEEP_COMPLETED")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || (v != 0 && v != 1)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid KEEP_COMPLETED (expected 0 or 1)");
      }
      opts.keep_completed = (v != 0);
      pos += 2;
    } else if (EqIgnoreCase(kw, "EVICT_TERMINALS")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > 10000000) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid EVICT_TERMINALS");
      }
      force_evict_terminals = true;
      evict_max_completed = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error in Q.ENQUEUE");
    }
  }

  if (opts.dedup_ttl_ms > 0 && opts.dedup_key.empty()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR DEDUP_TTL requires DEDUP_KEY");
  }

  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  if (force_evict_terminals) {
    limits.max_completed = evict_max_completed;
  }
  // Resolve effective default lease TTL at enqueue time so replicas with different default-lease-ttl-ms stay identical
  if (opts.lease_ttl_ms == 0) {
    opts.lease_ttl_ms = limits.default_lease_ttl_ms;
  }

  int64_t now_ms = ResolveNow(has_now, explicit_now);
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

  EnqueueResult res = q->Enqueue(opts, now_ms, limits, force_evict_terminals);
  bool paused = q->IsPaused();
  if (res.err == QErr::kOk) {
    SyncTracker(ctx, argv[1], *q, has_now ? -1 : now_ms);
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

    // Replicate canonical Q.ENQUEUE with deterministic NOW & resolved LEASE_TTL (omit ID when auto-generated)
    ScopedRepArgs rep(ctx);
    rep.AddRef(argv[1]);
    rep.AddRef(argv[2]);
    if (!opts.job_id.empty()) {
      rep.AddCStr("ID");
      rep.AddStr(opts.job_id);
    }
    if (opts.priority != 0) {
      rep.AddCStr("PRIORITY");
      rep.AddI64(opts.priority);
    }
    if (opts.delay_ms > 0) {
      rep.AddCStr("DELAY");
      rep.AddI64(opts.delay_ms);
    }
    if (opts.max_attempts != kDefaultMaxAttempts) {
      rep.AddCStr("MAX_ATTEMPTS");
      rep.AddI64(opts.max_attempts);
    }
    if (opts.backoff_type != BackoffType::kNone) {
      rep.AddCStr("BACKOFF");
      rep.AddCStr(BackoffTypeName(opts.backoff_type));
      rep.AddI64(opts.backoff_base_ms);
      if (opts.backoff_max_ms != kDefaultBackoffMaxMs) {
        rep.AddCStr("MAX");
        rep.AddI64(opts.backoff_max_ms);
      }
    }
    if (opts.lease_ttl_ms > 0) {
      rep.AddCStr("LEASE_TTL");
      rep.AddI64(opts.lease_ttl_ms);
    }
    if (!opts.dedup_key.empty()) {
      rep.AddCStr("DEDUP_KEY");
      rep.AddStr(opts.dedup_key);
      if (opts.dedup_ttl_ms > 0) {
        rep.AddCStr("DEDUP_TTL");
        rep.AddI64(opts.dedup_ttl_ms);
      }
    }
    if (!opts.depends_on.empty()) {
      rep.AddCStr("DEPENDS_ON");
      rep.AddI64(static_cast<int64_t>(opts.depends_on.size()));
      for (const auto& d : opts.depends_on) {
        rep.AddStr(d);
      }
      if (opts.on_dep_fail != OnDepFail::kFail) {
        rep.AddCStr("ON_DEP_FAIL");
        rep.AddCStr(OnDepFailName(opts.on_dep_fail));
      }
    }
    if (!opts.keep_completed) {
      rep.AddCStr("KEEP_COMPLETED");
      rep.AddI64(0);
    }
    if (res.evicted_terminals > 0) {
      rep.AddCStr("EVICT_TERMINALS");
      rep.AddI64(limits.max_completed);
    }
    rep.AddCStr("NOW");
    rep.AddI64(now_ms);
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    ValkeyModule_Replicate(ctx, "Q.ENQUEUE", "v", rep.args.data(), rep.args.size());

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

// Q.DEQUEUE key [COUNT n] [WORKER w] [LEASE_TTL ms] [BLOCK ms] [NOW ms]
int CmdDequeue(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);

  uint32_t count = 1;
  std::string_view worker;
  ValkeyModuleString* worker_arg = nullptr;
  uint64_t seed = 0;
  int64_t lease_ttl_override = 0;
  bool has_block = false;
  int64_t block_ms = 0;
  bool has_max_completed = false;
  uint32_t max_completed_override = 0;
  bool has_now = false;
  int64_t explicit_now = 0;

  int pos = 2;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "COUNT")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 1 || v > 10000) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid COUNT");
      }
      count = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "LEASE_SEED") && IsReplaying(ctx)) {
      if (pos + 1 >= argc || !ParseU64(argv[pos + 1], &seed) || seed > kMaxLeaseSeed) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid LEASE_SEED");
      }
      pos += 2;
    } else if (EqIgnoreCase(kw, "WORKER")) {
      if (pos + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR missing WORKER value");
      worker_arg = argv[pos + 1];
      worker = ArgView(worker_arg);
      pos += 2;
    } else if (EqIgnoreCase(kw, "LEASE_TTL")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v <= 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid LEASE_TTL");
      }
      lease_ttl_override = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "BLOCK")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > kMaxBlockTimeoutMs) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid BLOCK timeout");
      }
      has_block = true;
      block_ms = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "MAX_COMPLETED")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > 10000000) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid MAX_COMPLETED");
      }
      has_max_completed = true;
      max_completed_override = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error in Q.DEQUEUE");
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

  DequeuedJobView stack_views[64];
  std::vector<DequeuedJobView> heap_views;
  DequeuedJobView* view_buf = stack_views;
  if (count > 64) {
    heap_views.resize(count);
    view_buf = heap_views.data();
  }
  size_t got = 0;
  TickResult tr;
  bool has_more_ready = false;
  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  if (has_max_completed) {
    limits.max_completed = max_completed_override;
  }
  if (q) {
    seed = LeaseSeed(ctx, *q, seed);
    got = q->DequeueViews(count, worker, lease_ttl_override, now_ms, limits, view_buf, &tr, seed);
    has_more_ready = !q->IsPaused() && q->ReadyCount() > 0;
    SyncTracker(ctx, argv[1], *q, has_now ? -1 : now_ms);
    if (got > 0) {
      ReplyDequeuedJobs(ctx, view_buf, got);
    }
  }
  ValkeyModule_CloseKey(key);

  RecordTickMetrics(tr);

  if (got > 0) {
    ReplicateDequeue(ctx, argv[1], count, worker, worker_arg, lease_ttl_override, limits.max_completed, now_ms, seed);
    if (tr.AnyBecameReady() && has_more_ready) {
      ValkeyModule_SignalKeyAsReady(ctx, argv[1]);
    }
    GetQueueMetrics().dequeued.fetch_add(got, std::memory_order_relaxed);
    return VALKEYMODULE_OK;
  }

  if (TickMutated(tr)) {
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    ValkeyModule_Replicate(ctx, "Q.TICK", "sclclcl", argv[1], "NOW", static_cast<long long>(now_ms), "LIMIT",
                          static_cast<long long>(kInlineTickBatchLimit), "MAX_COMPLETED",
                          static_cast<long long>(limits.max_completed));
    if (tr.AnyBecameReady() && has_more_ready) {
      ValkeyModule_SignalKeyAsReady(ctx, argv[1]);
    }
  }

  if (has_block) {
    int flags = ValkeyModule_GetContextFlags(ctx);
    if ((flags & VALKEYMODULE_CTX_FLAGS_DENY_BLOCKING) == 0) {
      void* raw = RMAlloc(sizeof(BlockedDequeueReq));
      if (!raw) return ValkeyModule_ReplyWithError(ctx, "ERR out of memory");
      auto* req = new (raw) BlockedDequeueReq{count,        std::string(worker), lease_ttl_override,    has_now,
                                              explicit_now, has_max_completed,   max_completed_override};
      ValkeyModule_BlockClientOnKeys(ctx, DequeueReplyCb, DequeueTimeoutCb, DequeueFreeCb,
                                    static_cast<long long>(block_ms), &argv[1], 1, req);
      return VALKEYMODULE_OK;
    }
  }

  return ValkeyModule_ReplyWithArray(ctx, 0);
}

// Q.ACK key job_id [LEASE lease_id] [RESULT payload] [NOW ms]
int CmdAck(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  std::string_view job_id = ArgView(argv[2]);
  bool check_lease = false;
  uint64_t lease_id = 0;
  std::string_view result_payload;
  bool has_result = false;
  bool has_completed_ttl = false;
  int64_t completed_ttl_override = 0;
  bool has_max_completed = false;
  uint32_t max_completed_override = 0;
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
    } else if (EqIgnoreCase(kw, "COMPLETED_TTL")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid COMPLETED_TTL");
      }
      has_completed_ttl = true;
      completed_ttl_override = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "MAX_COMPLETED")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > 10000000) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid MAX_COMPLETED");
      }
      has_max_completed = true;
      max_completed_override = static_cast<uint32_t>(v);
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
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, QErrMessage(QErr::kJobNotFound));
  }

  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  if (has_completed_ttl) limits.completed_ttl_ms = completed_ttl_override;
  if (has_max_completed) limits.max_completed = max_completed_override;
  AckResult res = q->Ack(job_id, lease_id, check_lease, result_payload, now_ms, limits);
  bool paused = q->IsPaused();
  if (res.err == QErr::kOk) {
    SyncTracker(ctx, argv[1], *q, has_now ? -1 : now_ms);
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

// Q.NACK key job_id [LEASE lease_id] [ERROR msg] [DELAY ms] [DEAD] [NOW ms]
int CmdNack(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  std::string_view job_id = ArgView(argv[2]);
  bool check_lease = false;
  uint64_t lease_id = 0;
  std::string_view err_msg;
  bool has_err = false;
  int64_t delay_override = -1;
  bool force_dead = false;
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
    } else if (EqIgnoreCase(kw, "ERROR")) {
      if (pos + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR missing ERROR message");
      err_msg = ArgView(argv[pos + 1]);
      has_err = true;
      pos += 2;
    } else if (EqIgnoreCase(kw, "DELAY")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid DELAY");
      }
      delay_override = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "DEAD")) {
      force_dead = true;
      pos += 1;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error in Q.NACK");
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
    return ValkeyModule_ReplyWithError(ctx, QErrMessage(QErr::kJobNotFound));
  }

  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  NackResult res = q->Nack(job_id, lease_id, check_lease, err_msg, delay_override, force_dead, now_ms, limits);
  bool paused = q->IsPaused();
  if (res.err == QErr::kOk) {
    SyncTracker(ctx, argv[1], *q, has_now ? -1 : now_ms);
  }
  ValkeyModule_CloseKey(key);

  if (res.err != QErr::kOk) {
    return ValkeyModule_ReplyWithError(ctx, QErrMessage(res.err));
  }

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

  ScopedRepArgs rep(ctx);
  rep.AddRef(argv[1]);
  rep.AddRef(argv[2]);
  if (check_lease) {
    rep.AddCStr("LEASE");
    rep.AddI64(static_cast<int64_t>(lease_id));
  }
  if (has_err) {
    rep.AddCStr("ERROR");
    rep.AddStr(err_msg);
  }
  if (delay_override >= 0) {
    rep.AddCStr("DELAY");
    rep.AddI64(delay_override);
  }
  if (force_dead) {
    rep.AddCStr("DEAD");
  }
  rep.AddCStr("NOW");
  rep.AddI64(now_ms);
  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  ValkeyModule_Replicate(ctx, "Q.NACK", "v", rep.args.data(), rep.args.size());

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
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, QErrMessage(QErr::kJobNotFound));
  }

  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  int64_t new_exp = 0;
  int64_t effective_ttl = 0;
  bool changed = false;
  QErr err = q->Renew(job_id, lease_id, ttl_override, now_ms, limits, &new_exp, &effective_ttl, &changed);
  if (err == QErr::kOk) {
    SyncTracker(ctx, argv[1], *q, has_now ? -1 : now_ms);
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
  bool has_completed_ttl = false;
  int64_t completed_ttl_override = 0;
  bool has_max_completed = false;
  uint32_t max_completed_override = 0;
  bool has_now = false;
  int64_t explicit_now = 0;

  int pos = 3;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "FORCE")) {
      force = true;
      pos += 1;
    } else if (EqIgnoreCase(kw, "COMPLETED_TTL")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid COMPLETED_TTL");
      }
      has_completed_ttl = true;
      completed_ttl_override = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "MAX_COMPLETED")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > 10000000) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid MAX_COMPLETED");
      }
      has_max_completed = true;
      max_completed_override = static_cast<uint32_t>(v);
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
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, QErrMessage(QErr::kJobNotFound));
  }

  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  if (has_completed_ttl) limits.completed_ttl_ms = completed_ttl_override;
  if (has_max_completed) limits.max_completed = max_completed_override;
  CancelResult res = q->Cancel(job_id, force, now_ms, limits);
  bool paused = q->IsPaused();
  if (res.err == QErr::kOk) {
    SyncTracker(ctx, argv[1], *q, has_now ? -1 : now_ms);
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

// Q.DLQ.REPLAY key [ID id [id2 ...] | ID id1 ID id2 ... | COUNT n] [DELAY ms] [NOW ms]
int CmdDlqReplay(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);

  // FORCE must precede an ID list so "ID a force" still names two jobs.
  ReplayPolicy policy = ReplayPolicy::kRespectDeps;
  std::vector<std::string> ids;
  bool by_ids = false;
  bool has_count = false;
  uint32_t count = 1;
  int64_t delay_ms = 0;
  bool has_now = false;
  int64_t explicit_now = 0;

  int pos = 2;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "FORCE")) {
      policy = ReplayPolicy::kForce;
      ++pos;
    } else if (EqIgnoreCase(kw, "ID")) {
      if (pos + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR missing ID value");
      by_ids = true;
      // Always consume the token immediately after ID as a literal job ID (even if named "count"/"now"/"delay")
      ids.emplace_back(ArgView(argv[pos + 1]));
      pos += 2;
      while (pos < argc) {
        std::string_view next_kw = ArgView(argv[pos]);
        if (EqIgnoreCase(next_kw, "ID") || EqIgnoreCase(next_kw, "DELAY") || EqIgnoreCase(next_kw, "NOW") ||
            EqIgnoreCase(next_kw, "COUNT")) {
          break;
        }
        ids.emplace_back(next_kw);
        pos++;
      }
    } else if (EqIgnoreCase(kw, "COUNT")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 1 || v > 100000) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid COUNT");
      }
      has_count = true;
      count = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "DELAY")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid DELAY");
      }
      delay_ms = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error in Q.DLQ.REPLAY");
    }
  }

  if (by_ids && has_count) {
    return ValkeyModule_ReplyWithError(ctx, "ERR ID and COUNT are mutually exclusive");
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
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  bool any_ready = false;
  uint32_t replayed = by_ids ? q->DlqReplayByIds(ids, delay_ms, now_ms, &any_ready, policy)
                             : q->DlqReplayCount(count, delay_ms, now_ms, &any_ready, nullptr, policy);
  bool paused = q->IsPaused();
  if (replayed > 0) {
    SyncTracker(ctx, argv[1], *q);
  }
  ValkeyModule_CloseKey(key);

  if (replayed > 0) {
    GetQueueMetrics().replayed.fetch_add(replayed, std::memory_order_relaxed);
    ScopedRepArgs rep(ctx);
    rep.AddRef(argv[1]);
    if (policy == ReplayPolicy::kForce) rep.AddCStr("FORCE");
    if (by_ids) {
      // Emit explicit "ID <id>" per job so replicated commands remain unambiguous even for keyword-named IDs
      for (const auto& id : ids) {
        rep.AddCStr("ID");
        rep.AddStr(id);
      }
    } else {
      rep.AddCStr("COUNT");
      rep.AddI64(count);
    }
    if (delay_ms > 0) {
      rep.AddCStr("DELAY");
      rep.AddI64(delay_ms);
    }
    rep.AddCStr("NOW");
    rep.AddI64(now_ms);
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    ValkeyModule_Replicate(ctx, "Q.DLQ.REPLAY", "v", rep.args.data(), rep.args.size());

    if (any_ready && !paused) {
      ValkeyModule_SignalKeyAsReady(ctx, argv[1]);
    }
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
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > 10000000) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid MAX_COMPLETED");
      }
      has_max_completed = true;
      max_completed_override = static_cast<uint32_t>(v);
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
