#include "q_commands.h"

#include <cctype>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "q_codec.h"
#include "q_engine.h"
#include "q_timer.h"
#include "q_type.h"
#include "rm_alloc.h"

namespace gemini_queue {

namespace {

struct ChunkStageKey {
  int db = 0;
  std::string key;
  bool operator==(const ChunkStageKey& o) const { return db == o.db && key == o.key; }
};

struct ChunkStageKeyHash {
  size_t operator()(const ChunkStageKey& k) const {
    return std::hash<int>{}(k.db) ^ (std::hash<std::string>{}(k.key) << 1);
  }
};

struct ChunkStage {
  int64_t total = 0;
  int64_t next_idx = 0;
  int64_t last_update_ms = 0;
  std::string buffer;
};

inline constexpr size_t kMaxStagedKeys = 1024;
inline constexpr int64_t kMaxLoadChunkTotal = 4096;
inline constexpr size_t kMaxStagedPayloadBytes = 64 * 1024 * 1024;
inline constexpr size_t kMaxGlobalStagedBytes = 64 * 1024 * 1024;
inline constexpr int64_t kStageTimeoutMs = 60000;
inline constexpr uint32_t kInlineTickBatchLimit = 256;
inline constexpr int64_t kMaxBlockTimeoutMs = 365LL * 86400000LL;

struct ChunkStagingState {
  std::unordered_map<ChunkStageKey, ChunkStage, ChunkStageKeyHash> entries;
  size_t total_bytes = 0;
};

ChunkStagingState& GetChunkStaging() {
  static ChunkStagingState state;
  return state;
}

std::string_view ArgView(RedisModuleString* s) {
  size_t len = 0;
  const char* ptr = RedisModule_StringPtrLen(s, &len);
  return std::string_view(ptr, len);
}

bool EqIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::toupper(static_cast<unsigned char>(a[i])) != std::toupper(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

bool ParseI64(RedisModuleString* s, int64_t* out) {
  long long v = 0;
  if (RedisModule_StringToLongLong(s, &v) != REDISMODULE_OK) return false;
  *out = static_cast<int64_t>(v);
  return true;
}

bool ParseU64(RedisModuleString* s, uint64_t* out) {
  long long v = 0;
  if (RedisModule_StringToLongLong(s, &v) != REDISMODULE_OK || v < 0) return false;
  *out = static_cast<uint64_t>(v);
  return true;
}

int64_t ResolveNow(bool has_now, int64_t explicit_now) {
  return has_now ? explicit_now : static_cast<int64_t>(RedisModule_Milliseconds());
}

QueueLimits SnapshotEffectiveLimits(RedisModuleCtx* ctx) {
  QueueLimits lim = SnapshotQueueLimits();
  int flags = RedisModule_GetContextFlags ? RedisModule_GetContextFlags(ctx) : 0;
  if ((flags & (REDISMODULE_CTX_FLAGS_REPLICATED | REDISMODULE_CTX_FLAGS_LOADING)) != 0) {
    lim.enforce_max_jobs = false;
  }
  return lim;
}

struct ScopedRepArgs {
  RedisModuleCtx* ctx = nullptr;
  std::vector<RedisModuleString*> args;
  std::vector<RedisModuleString*> owned;

  explicit ScopedRepArgs(RedisModuleCtx* c) : ctx(c) {}
  ~ScopedRepArgs() {
    for (auto* s : owned) {
      RedisModule_FreeString(ctx, s);
    }
  }

  void AddRef(RedisModuleString* s) { args.push_back(s); }
  void AddCStr(const char* s) {
    auto* rs = RedisModule_CreateString(ctx, s, std::strlen(s));
    owned.push_back(rs);
    args.push_back(rs);
  }
  void AddStr(std::string_view sv) {
    auto* rs = RedisModule_CreateString(ctx, sv.data(), sv.size());
    owned.push_back(rs);
    args.push_back(rs);
  }
  void AddI64(int64_t v) {
    auto* rs = RedisModule_CreateStringFromLongLong(ctx, static_cast<long long>(v));
    owned.push_back(rs);
    args.push_back(rs);
  }
};

int ReplyMapLen(RedisModuleCtx* ctx, size_t pairs) {
  if (RedisModule_ReplyWithMap) {
    return RedisModule_ReplyWithMap(ctx, static_cast<long>(pairs));
  }
  return RedisModule_ReplyWithArray(ctx, static_cast<long>(pairs * 2));
}

void ReplyKVStr(RedisModuleCtx* ctx, const char* k, std::string_view v) {
  RedisModule_ReplyWithSimpleString(ctx, k);
  RedisModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
}

void ReplyKVI64(RedisModuleCtx* ctx, const char* k, int64_t v) {
  RedisModule_ReplyWithSimpleString(ctx, k);
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(v));
}

void ReplyKVU64(RedisModuleCtx* ctx, const char* k, uint64_t v) {
  RedisModule_ReplyWithSimpleString(ctx, k);
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(v));
}

void ReplyJobSnapshot(RedisModuleCtx* ctx, const JobSnapshot& j) {
  ReplyMapLen(ctx, 24);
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

  RedisModule_ReplyWithSimpleString(ctx, "deps");
  RedisModule_ReplyWithArray(ctx, static_cast<long>(j.deps.size()));
  for (const auto& d : j.deps) {
    RedisModule_ReplyWithStringBuffer(ctx, d.data(), d.size());
  }

  RedisModule_ReplyWithSimpleString(ctx, "dependents");
  RedisModule_ReplyWithArray(ctx, static_cast<long>(j.dependents.size()));
  for (const auto& d : j.dependents) {
    RedisModule_ReplyWithStringBuffer(ctx, d.data(), d.size());
  }
}

void ReplyDequeuedJobs(RedisModuleCtx* ctx, const std::vector<DequeuedJob>& jobs) {
  RedisModule_ReplyWithArray(ctx, static_cast<long>(jobs.size()));
  for (const auto& j : jobs) {
    ReplyMapLen(ctx, 7);
    ReplyKVStr(ctx, "id", j.job_id);
    ReplyKVStr(ctx, "payload", j.payload);
    ReplyKVU64(ctx, "lease_id", j.lease_id);
    ReplyKVU64(ctx, "attempt", j.attempt);
    ReplyKVU64(ctx, "max_attempts", j.max_attempts);
    ReplyKVI64(ctx, "priority", j.priority);
    ReplyKVI64(ctx, "lease_expire_at_ms", j.lease_expire_at_ms);
  }
}

void SignalReady(RedisModuleCtx* ctx, RedisModuleString* key_str) {
  if (RedisModule_SignalKeyAsReady) {
    RedisModule_SignalKeyAsReady(ctx, key_str);
  }
}

void SyncTracker(RedisModuleCtx* ctx, RedisModuleString* key_str, const QueueEngine& q) {
  TrackQueueKey(RedisModule_GetSelectedDb(ctx), ArgView(key_str), q.NextWakeMs());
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

void ReplicateDequeue(RedisModuleCtx* ctx, RedisModuleString* key_str, uint32_t count, std::string_view worker,
                      int64_t lease_ttl_override, uint32_t max_completed, int64_t now_ms) {
  ScopedRepArgs rep(ctx);
  rep.AddRef(key_str);
  rep.AddCStr("COUNT");
  rep.AddI64(count);
  if (!worker.empty()) {
    rep.AddCStr("WORKER");
    rep.AddStr(worker);
  }
  if (lease_ttl_override > 0) {
    rep.AddCStr("LEASE_TTL");
    rep.AddI64(lease_ttl_override);
  }
  rep.AddCStr("MAX_COMPLETED");
  rep.AddI64(max_completed);
  rep.AddCStr("NOW");
  rep.AddI64(now_ms);
  RedisModule_Replicate(ctx, "Q.DEQUEUE", "v", rep.args.data(), rep.args.size());
}

QueueEngine* OpenOrCreateQueue(RedisModuleCtx* ctx, RedisModuleString* key_str, RedisModuleKey** out_key,
                               bool* out_wrong_type, bool* out_created) {
  *out_wrong_type = false;
  if (out_created) *out_created = false;
  auto* key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, key_str, REDISMODULE_READ | REDISMODULE_WRITE));
  *out_key = key;
  int ktype = RedisModule_KeyType(key);
  if (ktype == REDISMODULE_KEYTYPE_EMPTY) {
    void* raw = RMAlloc(sizeof(QueueEngine));
    if (!raw) return nullptr;
    auto* q = new (raw) QueueEngine();
    RedisModule_ModuleTypeSetValue(key, QueueModuleType, q);
    if (out_created) *out_created = true;
    return q;
  }
  if (ktype != REDISMODULE_KEYTYPE_MODULE || RedisModule_ModuleTypeGetType(key) != QueueModuleType) {
    *out_wrong_type = true;
    return nullptr;
  }
  return static_cast<QueueEngine*>(RedisModule_ModuleTypeGetValue(key));
}

QueueEngine* OpenExistingQueue(RedisModuleCtx* ctx, RedisModuleString* key_str, int mode, RedisModuleKey** out_key,
                               bool* out_wrong_type) {
  *out_wrong_type = false;
  auto* key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, key_str, mode));
  *out_key = key;
  int ktype = RedisModule_KeyType(key);
  if (ktype == REDISMODULE_KEYTYPE_EMPTY) {
    return nullptr;
  }
  if (ktype != REDISMODULE_KEYTYPE_MODULE || RedisModule_ModuleTypeGetType(key) != QueueModuleType) {
    *out_wrong_type = true;
    return nullptr;
  }
  return static_cast<QueueEngine*>(RedisModule_ModuleTypeGetValue(key));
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

void DequeueFreeCb(RedisModuleCtx* /*ctx*/, void* privdata) {
  if (!privdata) return;
  auto* req = static_cast<BlockedDequeueReq*>(privdata);
  req->~BlockedDequeueReq();
  RMFree(req);
}

int DequeueTimeoutCb(RedisModuleCtx* ctx, RedisModuleString** /*argv*/, int /*argc*/) {
  return RedisModule_ReplyWithArray(ctx, 0);
}

int DequeueReplyCb(RedisModuleCtx* ctx, RedisModuleString** /*argv*/, int /*argc*/) {
  auto* req = static_cast<BlockedDequeueReq*>(RedisModule_GetBlockedClientPrivateData(ctx));
  RedisModuleString* key_str = RedisModule_GetBlockedClientReadyKey(ctx);
  if (!req || !key_str) return REDISMODULE_ERR;

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, key_str, REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    RedisModule_CloseKey(key);
    return REDISMODULE_ERR;  // stay blocked
  }

  int64_t now_ms = ResolveNow(req->has_now, req->explicit_now);
  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  if (req->has_max_completed) {
    limits.max_completed = req->max_completed_override;
  }
  TickResult tr;
  auto jobs = q->Dequeue(req->count, req->worker, req->lease_ttl_override, now_ms, limits, &tr);
  bool has_more_ready = !q->IsPaused() && q->ReadyCount() > 0;
  SyncTracker(ctx, key_str, *q);
  RedisModule_CloseKey(key);

  RecordTickMetrics(tr);

  if (jobs.empty()) {
    if (TickMutated(tr)) {
      RedisModule_Replicate(ctx, "Q.TICK", "sclclcl", key_str, "NOW", static_cast<long long>(now_ms), "LIMIT",
                            static_cast<long long>(kInlineTickBatchLimit), "MAX_COMPLETED",
                            static_cast<long long>(limits.max_completed));
    }
    return REDISMODULE_ERR;  // another consumer won the job; remain blocked
  }

  ReplicateDequeue(ctx, key_str, req->count, req->worker, req->lease_ttl_override, limits.max_completed, now_ms);
  if (tr.AnyBecameReady() && has_more_ready) {
    SignalReady(ctx, key_str);
  }
  GetQueueMetrics().dequeued.fetch_add(jobs.size(), std::memory_order_relaxed);
  GetQueueMetrics().blocked_waiters_served.fetch_add(1, std::memory_order_relaxed);
  ReplyDequeuedJobs(ctx, jobs);
  return REDISMODULE_OK;
}

// ── Command implementations ───────────────────────────────────────────────

// Q.ENQUEUE key payload [ID id] [PRIORITY p] [DELAY ms] [MAX_ATTEMPTS n]
//   [BACKOFF FIXED|EXP base_ms [MAX max_ms]] [LEASE_TTL ms]
//   [DEDUP_KEY dk] [DEDUP_TTL ms] [DEPENDS_ON count id1 ... [ON_DEP_FAIL FAIL|IGNORE]]
//   [KEEP_COMPLETED 0|1] [NOW ms]
int CmdEnqueue(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 3) return RedisModule_WrongArity(ctx);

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
      if (pos + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR syntax error: missing ID value");
      opts.job_id = std::string(ArgView(argv[pos + 1]));
      if (opts.job_id.empty()) return RedisModule_ReplyWithError(ctx, "ERR ID cannot be empty");
      pos += 2;
    } else if (EqIgnoreCase(kw, "PRIORITY")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < std::numeric_limits<int32_t>::min() ||
          v > std::numeric_limits<int32_t>::max()) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid PRIORITY");
      }
      opts.priority = static_cast<int32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "DELAY")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid DELAY");
      }
      opts.delay_ms = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "MAX_ATTEMPTS")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 1 || v > 1000000) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid MAX_ATTEMPTS");
      }
      opts.max_attempts = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "BACKOFF")) {
      if (pos + 2 >= argc) return RedisModule_ReplyWithError(ctx, "ERR syntax error: BACKOFF requires type and base");
      std::string_view bt = ArgView(argv[pos + 1]);
      if (EqIgnoreCase(bt, "FIXED")) {
        opts.backoff_type = BackoffType::kFixed;
      } else if (EqIgnoreCase(bt, "EXP")) {
        opts.backoff_type = BackoffType::kExp;
      } else if (EqIgnoreCase(bt, "NONE")) {
        opts.backoff_type = BackoffType::kNone;
      } else {
        return RedisModule_ReplyWithError(ctx, "ERR invalid BACKOFF type");
      }
      int64_t base = 0;
      if (!ParseI64(argv[pos + 2], &base) || base < 0) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid BACKOFF base_ms");
      }
      opts.backoff_base_ms = base;
      pos += 3;
      if (pos < argc && EqIgnoreCase(ArgView(argv[pos]), "MAX")) {
        int64_t mx = 0;
        if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &mx) || mx < 0) {
          return RedisModule_ReplyWithError(ctx, "ERR invalid BACKOFF MAX");
        }
        opts.backoff_max_ms = mx;
        pos += 2;
      }
    } else if (EqIgnoreCase(kw, "LEASE_TTL")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid LEASE_TTL");
      }
      opts.lease_ttl_ms = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "DEDUP_KEY")) {
      if (pos + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR syntax error: missing DEDUP_KEY value");
      opts.dedup_key = std::string(ArgView(argv[pos + 1]));
      if (opts.dedup_key.empty()) return RedisModule_ReplyWithError(ctx, "ERR DEDUP_KEY cannot be empty");
      pos += 2;
    } else if (EqIgnoreCase(kw, "DEDUP_TTL")) {
      int64_t ttl = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &ttl) || ttl < 0) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid DEDUP_TTL");
      }
      opts.dedup_ttl_ms = ttl;
      pos += 2;
    } else if (EqIgnoreCase(kw, "DEPENDS_ON")) {
      int64_t cnt = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &cnt) || cnt < 0 ||
          cnt > static_cast<int64_t>(argc - pos - 2)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid DEPENDS_ON count");
      }
      pos += 2;
      for (int64_t i = 0; i < cnt; ++i) {
        opts.depends_on.emplace_back(ArgView(argv[pos++]));
      }
    } else if (EqIgnoreCase(kw, "ON_DEP_FAIL")) {
      if (pos + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR missing ON_DEP_FAIL value");
      std::string_view pol = ArgView(argv[pos + 1]);
      if (EqIgnoreCase(pol, "FAIL")) {
        opts.on_dep_fail = OnDepFail::kFail;
      } else if (EqIgnoreCase(pol, "IGNORE")) {
        opts.on_dep_fail = OnDepFail::kIgnore;
      } else {
        return RedisModule_ReplyWithError(ctx, "ERR invalid ON_DEP_FAIL policy");
      }
      pos += 2;
    } else if (EqIgnoreCase(kw, "KEEP_COMPLETED")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || (v != 0 && v != 1)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid KEEP_COMPLETED (expected 0 or 1)");
      }
      opts.keep_completed = (v != 0);
      pos += 2;
    } else if (EqIgnoreCase(kw, "EVICT_TERMINALS")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > 10000000) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid EVICT_TERMINALS");
      }
      force_evict_terminals = true;
      evict_max_completed = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error in Q.ENQUEUE");
    }
  }

  if (opts.dedup_ttl_ms > 0 && opts.dedup_key.empty()) {
    return RedisModule_ReplyWithError(ctx, "ERR DEDUP_TTL requires DEDUP_KEY");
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
  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  bool created = false;
  QueueEngine* q = OpenOrCreateQueue(ctx, argv[1], &key, &wrong_type, &created);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, "ERR out of memory");
  }

  EnqueueResult res = q->Enqueue(opts, now_ms, limits, force_evict_terminals);
  bool paused = q->IsPaused();
  if (res.err == QErr::kOk) {
    SyncTracker(ctx, argv[1], *q);
  } else if (created) {
    RedisModule_DeleteKey(key);
  }
  RedisModule_CloseKey(key);

  if (res.err != QErr::kOk) {
    return RedisModule_ReplyWithError(ctx, QErrMessage(res.err));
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
    RedisModule_Replicate(ctx, "Q.ENQUEUE", "v", rep.args.data(), rep.args.size());

    if (res.became_ready && !paused) {
      SignalReady(ctx, argv[1]);
    }
  }

  ReplyMapLen(ctx, 3);
  ReplyKVStr(ctx, "id", res.job_id);
  ReplyKVStr(ctx, "state", JobStateName(res.state));
  ReplyKVI64(ctx, "duplicate", res.is_duplicate ? 1 : 0);
  return REDISMODULE_OK;
}

// Q.DEQUEUE key [COUNT n] [WORKER w] [LEASE_TTL ms] [BLOCK ms] [NOW ms]
int CmdDequeue(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 2) return RedisModule_WrongArity(ctx);

  uint32_t count = 1;
  std::string worker;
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
        return RedisModule_ReplyWithError(ctx, "ERR invalid COUNT");
      }
      count = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "WORKER")) {
      if (pos + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR missing WORKER value");
      worker = std::string(ArgView(argv[pos + 1]));
      pos += 2;
    } else if (EqIgnoreCase(kw, "LEASE_TTL")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v <= 0) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid LEASE_TTL");
      }
      lease_ttl_override = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "BLOCK")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > kMaxBlockTimeoutMs) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid BLOCK timeout");
      }
      has_block = true;
      block_ms = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "MAX_COMPLETED")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > 10000000) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid MAX_COMPLETED");
      }
      has_max_completed = true;
      max_completed_override = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error in Q.DEQUEUE");
    }
  }

  int64_t now_ms = ResolveNow(has_now, explicit_now);
  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }

  std::vector<DequeuedJob> jobs;
  TickResult tr;
  bool has_more_ready = false;
  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  if (has_max_completed) {
    limits.max_completed = max_completed_override;
  }
  if (q) {
    jobs = q->Dequeue(count, worker, lease_ttl_override, now_ms, limits, &tr);
    has_more_ready = !q->IsPaused() && q->ReadyCount() > 0;
    SyncTracker(ctx, argv[1], *q);
  }
  RedisModule_CloseKey(key);

  RecordTickMetrics(tr);

  if (!jobs.empty()) {
    ReplicateDequeue(ctx, argv[1], count, worker, lease_ttl_override, limits.max_completed, now_ms);
    if (tr.AnyBecameReady() && has_more_ready) {
      SignalReady(ctx, argv[1]);
    }
    GetQueueMetrics().dequeued.fetch_add(jobs.size(), std::memory_order_relaxed);
    ReplyDequeuedJobs(ctx, jobs);
    return REDISMODULE_OK;
  }

  if (TickMutated(tr)) {
    RedisModule_Replicate(ctx, "Q.TICK", "sclclcl", argv[1], "NOW", static_cast<long long>(now_ms), "LIMIT",
                          static_cast<long long>(kInlineTickBatchLimit), "MAX_COMPLETED",
                          static_cast<long long>(limits.max_completed));
    if (tr.AnyBecameReady() && has_more_ready) {
      SignalReady(ctx, argv[1]);
    }
  }

  if (has_block && RedisModule_BlockClientOnKeys) {
    int flags = RedisModule_GetContextFlags ? RedisModule_GetContextFlags(ctx) : 0;
    if ((flags & REDISMODULE_CTX_FLAGS_DENY_BLOCKING) == 0) {
      void* raw = RMAlloc(sizeof(BlockedDequeueReq));
      if (!raw) return RedisModule_ReplyWithError(ctx, "ERR out of memory");
      auto* req = new (raw) BlockedDequeueReq{
          count, std::move(worker), lease_ttl_override, has_now, explicit_now, has_max_completed, max_completed_override};
      RedisModule_BlockClientOnKeys(ctx, DequeueReplyCb, DequeueTimeoutCb, DequeueFreeCb,
                                    static_cast<long long>(block_ms), &argv[1], 1, req);
      return REDISMODULE_OK;
    }
  }

  return RedisModule_ReplyWithArray(ctx, 0);
}

// Q.ACK key job_id [LEASE lease_id] [RESULT payload] [NOW ms]
int CmdAck(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 3) return RedisModule_WrongArity(ctx);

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
        return RedisModule_ReplyWithError(ctx, "ERR invalid LEASE id");
      }
      check_lease = true;
      pos += 2;
    } else if (EqIgnoreCase(kw, "RESULT")) {
      if (pos + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR missing RESULT payload");
      result_payload = ArgView(argv[pos + 1]);
      has_result = true;
      pos += 2;
    } else if (EqIgnoreCase(kw, "COMPLETED_TTL")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid COMPLETED_TTL");
      }
      has_completed_ttl = true;
      completed_ttl_override = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "MAX_COMPLETED")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > 10000000) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid MAX_COMPLETED");
      }
      has_max_completed = true;
      max_completed_override = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error in Q.ACK");
    }
  }

  int64_t now_ms = ResolveNow(has_now, explicit_now);
  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, QErrMessage(QErr::kJobNotFound));
  }

  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  if (has_completed_ttl) limits.completed_ttl_ms = completed_ttl_override;
  if (has_max_completed) limits.max_completed = max_completed_override;
  AckResult res = q->Ack(job_id, lease_id, check_lease, result_payload, now_ms, limits);
  bool paused = q->IsPaused();
  if (res.err == QErr::kOk) {
    SyncTracker(ctx, argv[1], *q);
  }
  RedisModule_CloseKey(key);

  if (res.err != QErr::kOk) {
    return RedisModule_ReplyWithError(ctx, QErrMessage(res.err));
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
  RedisModule_Replicate(ctx, "Q.ACK", "v", rep.args.data(), rep.args.size());

  if (res.unblocked_ready > 0 && !paused) {
    SignalReady(ctx, argv[1]);
  }

  ReplyMapLen(ctx, 3);
  ReplyKVI64(ctx, "ok", 1);
  ReplyKVU64(ctx, "unblocked_ready", res.unblocked_ready);
  ReplyKVU64(ctx, "unblocked_delayed", res.unblocked_delayed);
  return REDISMODULE_OK;
}

// Q.NACK key job_id [LEASE lease_id] [ERROR msg] [DELAY ms] [DEAD] [NOW ms]
int CmdNack(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 3) return RedisModule_WrongArity(ctx);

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
        return RedisModule_ReplyWithError(ctx, "ERR invalid LEASE id");
      }
      check_lease = true;
      pos += 2;
    } else if (EqIgnoreCase(kw, "ERROR")) {
      if (pos + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR missing ERROR message");
      err_msg = ArgView(argv[pos + 1]);
      has_err = true;
      pos += 2;
    } else if (EqIgnoreCase(kw, "DELAY")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid DELAY");
      }
      delay_override = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "DEAD")) {
      force_dead = true;
      pos += 1;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error in Q.NACK");
    }
  }

  int64_t now_ms = ResolveNow(has_now, explicit_now);
  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, QErrMessage(QErr::kJobNotFound));
  }

  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  NackResult res = q->Nack(job_id, lease_id, check_lease, err_msg, delay_override, force_dead, now_ms, limits);
  bool paused = q->IsPaused();
  if (res.err == QErr::kOk) {
    SyncTracker(ctx, argv[1], *q);
  }
  RedisModule_CloseKey(key);

  if (res.err != QErr::kOk) {
    return RedisModule_ReplyWithError(ctx, QErrMessage(res.err));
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
  RedisModule_Replicate(ctx, "Q.NACK", "v", rep.args.data(), rep.args.size());

  if ((res.new_state == JobState::kReady || res.unblocked_ready > 0) && !paused) {
    SignalReady(ctx, argv[1]);
  }

  ReplyMapLen(ctx, 4);
  ReplyKVStr(ctx, "state", JobStateName(res.new_state));
  ReplyKVI64(ctx, "next_visible_at_ms", res.next_visible_at_ms);
  ReplyKVU64(ctx, "cascaded_dead", res.cascaded_dead);
  ReplyKVU64(ctx, "unblocked_ready", res.unblocked_ready);
  return REDISMODULE_OK;
}

// Q.RENEW key job_id LEASE lease_id [TTL ms] [NOW ms]
int CmdRenew(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 5) return RedisModule_WrongArity(ctx);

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
        return RedisModule_ReplyWithError(ctx, "ERR invalid LEASE id");
      }
      has_lease = true;
      pos += 2;
    } else if (EqIgnoreCase(kw, "TTL")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v <= 0) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid TTL");
      }
      ttl_override = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error in Q.RENEW");
    }
  }
  if (!has_lease) return RedisModule_ReplyWithError(ctx, "ERR Q.RENEW requires LEASE <id>");

  int64_t now_ms = ResolveNow(has_now, explicit_now);
  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, QErrMessage(QErr::kJobNotFound));
  }

  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  int64_t new_exp = 0;
  int64_t effective_ttl = 0;
  QErr err = q->Renew(job_id, lease_id, ttl_override, now_ms, limits, &new_exp, &effective_ttl);
  if (err == QErr::kOk) {
    SyncTracker(ctx, argv[1], *q);
  }
  RedisModule_CloseKey(key);

  if (err != QErr::kOk) {
    return RedisModule_ReplyWithError(ctx, QErrMessage(err));
  }

  // Always replicate resolved effective TTL so replicas with different default-lease-ttl-ms stay identical
  ScopedRepArgs rep(ctx);
  rep.AddRef(argv[1]);
  rep.AddRef(argv[2]);
  rep.AddCStr("LEASE");
  rep.AddI64(static_cast<int64_t>(lease_id));
  rep.AddCStr("TTL");
  rep.AddI64(effective_ttl);
  rep.AddCStr("NOW");
  rep.AddI64(now_ms);
  RedisModule_Replicate(ctx, "Q.RENEW", "v", rep.args.data(), rep.args.size());

  return RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(new_exp));
}

// Q.CANCEL key job_id [FORCE] [NOW ms]
int CmdCancel(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 3) return RedisModule_WrongArity(ctx);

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
        return RedisModule_ReplyWithError(ctx, "ERR invalid COMPLETED_TTL");
      }
      has_completed_ttl = true;
      completed_ttl_override = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "MAX_COMPLETED")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > 10000000) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid MAX_COMPLETED");
      }
      has_max_completed = true;
      max_completed_override = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error in Q.CANCEL");
    }
  }

  int64_t now_ms = ResolveNow(has_now, explicit_now);
  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, QErrMessage(QErr::kJobNotFound));
  }

  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  if (has_completed_ttl) limits.completed_ttl_ms = completed_ttl_override;
  if (has_max_completed) limits.max_completed = max_completed_override;
  CancelResult res = q->Cancel(job_id, force, now_ms, limits);
  bool paused = q->IsPaused();
  if (res.err == QErr::kOk) {
    SyncTracker(ctx, argv[1], *q);
  }
  RedisModule_CloseKey(key);

  if (res.err != QErr::kOk) {
    return RedisModule_ReplyWithError(ctx, QErrMessage(res.err));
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
  RedisModule_Replicate(ctx, "Q.CANCEL", "v", rep.args.data(), rep.args.size());

  if (res.unblocked_ready > 0 && !paused) {
    SignalReady(ctx, argv[1]);
  }

  ReplyMapLen(ctx, 3);
  ReplyKVI64(ctx, "ok", 1);
  ReplyKVU64(ctx, "cascaded_dead", res.cascaded_dead);
  ReplyKVU64(ctx, "unblocked_ready", res.unblocked_ready);
  return REDISMODULE_OK;
}

// Q.GET key job_id
int CmdGet(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 3) return RedisModule_WrongArity(ctx);

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], REDISMODULE_READ, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithNull(ctx);
  }

  JobSnapshot snap;
  bool found = q->GetJob(ArgView(argv[2]), &snap);
  RedisModule_CloseKey(key);

  if (!found) return RedisModule_ReplyWithNull(ctx);
  ReplyJobSnapshot(ctx, snap);
  return REDISMODULE_OK;
}

// Q.INFO key
int CmdInfo(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 2) return RedisModule_WrongArity(ctx);

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], REDISMODULE_READ, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithNull(ctx);
  }

  QueueInfoSnapshot info = q->GetInfo();
  RedisModule_CloseKey(key);

  ReplyMapLen(ctx, 22);
  ReplyKVU64(ctx, "pending", info.pending);
  ReplyKVU64(ctx, "delayed", info.delayed);
  ReplyKVU64(ctx, "ready", info.ready);
  ReplyKVU64(ctx, "active", info.active);
  ReplyKVU64(ctx, "completed", info.completed);
  ReplyKVU64(ctx, "dead", info.dead);
  ReplyKVU64(ctx, "cancelled", info.cancelled);
  ReplyKVU64(ctx, "dedup_entries", info.dedup_entries);
  ReplyKVI64(ctx, "paused", info.paused ? 1 : 0);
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
  return REDISMODULE_OK;
}

// Q.PAUSE key
int CmdPause(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 2) return RedisModule_WrongArity(ctx);

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  bool created = false;
  QueueEngine* q = OpenOrCreateQueue(ctx, argv[1], &key, &wrong_type, &created);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, "ERR out of memory");
  }

  bool changed = q->Pause();
  RedisModule_CloseKey(key);
  if (changed) {
    RedisModule_ReplicateVerbatim(ctx);
  }
  return RedisModule_ReplyWithLongLong(ctx, changed ? 1 : 0);
}

// Q.RESUME key
int CmdResume(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 2) return RedisModule_WrongArity(ctx);

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithLongLong(ctx, 0);
  }

  bool changed = q->Resume();
  bool has_ready = q->ReadyCount() > 0;
  RedisModule_CloseKey(key);

  if (changed) {
    RedisModule_ReplicateVerbatim(ctx);
    if (has_ready) {
      SignalReady(ctx, argv[1]);
    }
  }
  return RedisModule_ReplyWithLongLong(ctx, changed ? 1 : 0);
}

// Q.DLQ.LIST key [OFFSET n] [COUNT n]
int CmdDlqList(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 2) return RedisModule_WrongArity(ctx);

  uint32_t offset = 0;
  uint32_t count = 50;
  int pos = 2;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "OFFSET")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 ||
          v > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid OFFSET");
      }
      offset = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "COUNT")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > 10000) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid COUNT");
      }
      count = static_cast<uint32_t>(v);
      pos += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error in Q.DLQ.LIST");
    }
  }

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], REDISMODULE_READ, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithArray(ctx, 0);
  }

  auto items = q->DlqList(offset, count);
  RedisModule_CloseKey(key);

  RedisModule_ReplyWithArray(ctx, static_cast<long>(items.size()));
  for (const auto& snap : items) {
    ReplyJobSnapshot(ctx, snap);
  }
  return REDISMODULE_OK;
}

// Q.DLQ.REPLAY key [ID id [id2 ...] | ID id1 ID id2 ... | COUNT n] [DELAY ms] [NOW ms]
int CmdDlqReplay(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 2) return RedisModule_WrongArity(ctx);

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
    if (EqIgnoreCase(kw, "ID")) {
      if (pos + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR missing ID value");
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
        return RedisModule_ReplyWithError(ctx, "ERR invalid COUNT");
      }
      has_count = true;
      count = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "DELAY")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid DELAY");
      }
      delay_ms = v;
      pos += 2;
    } else if (EqIgnoreCase(kw, "NOW")) {
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &explicit_now)) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error in Q.DLQ.REPLAY");
    }
  }

  if (by_ids && has_count) {
    return RedisModule_ReplyWithError(ctx, "ERR ID and COUNT are mutually exclusive");
  }

  int64_t now_ms = ResolveNow(has_now, explicit_now);
  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithLongLong(ctx, 0);
  }

  bool any_ready = false;
  uint32_t replayed = by_ids ? q->DlqReplayByIds(ids, delay_ms, now_ms, &any_ready)
                             : q->DlqReplayCount(count, delay_ms, now_ms, &any_ready);
  bool paused = q->IsPaused();
  if (replayed > 0) {
    SyncTracker(ctx, argv[1], *q);
  }
  RedisModule_CloseKey(key);

  if (replayed > 0) {
    GetQueueMetrics().replayed.fetch_add(replayed, std::memory_order_relaxed);
    ScopedRepArgs rep(ctx);
    rep.AddRef(argv[1]);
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
    RedisModule_Replicate(ctx, "Q.DLQ.REPLAY", "v", rep.args.data(), rep.args.size());

    if (any_ready && !paused) {
      SignalReady(ctx, argv[1]);
    }
  }

  return RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(replayed));
}

// Q.DLQ.PURGE key [COUNT n]
int CmdDlqPurge(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 2) return RedisModule_WrongArity(ctx);

  bool has_count = false;
  uint32_t count = 0;
  int pos = 2;
  while (pos < argc) {
    std::string_view kw = ArgView(argv[pos]);
    if (EqIgnoreCase(kw, "COUNT")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > 1000000) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid COUNT");
      }
      has_count = true;
      count = static_cast<uint32_t>(v);
      pos += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error in Q.DLQ.PURGE");
    }
  }

  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q || (has_count && count == 0)) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithLongLong(ctx, 0);
  }

  uint32_t purged = q->DlqPurge(count, !has_count);
  RedisModule_CloseKey(key);
  if (purged > 0) {
    RedisModule_ReplicateVerbatim(ctx);
  }
  return RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(purged));
}

// Q.TICK key [NOW ms] [LIMIT n]
int CmdTick(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 2) return RedisModule_WrongArity(ctx);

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
        return RedisModule_ReplyWithError(ctx, "ERR invalid NOW");
      }
      has_now = true;
      pos += 2;
    } else if (EqIgnoreCase(kw, "LIMIT")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 1 || v > 100000) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid LIMIT");
      }
      limit = static_cast<uint32_t>(v);
      pos += 2;
    } else if (EqIgnoreCase(kw, "MAX_COMPLETED")) {
      int64_t v = 0;
      if (pos + 1 >= argc || !ParseI64(argv[pos + 1], &v) || v < 0 || v > 10000000) {
        return RedisModule_ReplyWithError(ctx, "ERR invalid MAX_COMPLETED");
      }
      has_max_completed = true;
      max_completed_override = static_cast<uint32_t>(v);
      pos += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error in Q.TICK");
    }
  }

  int64_t now_ms = ResolveNow(has_now, explicit_now);
  RedisModuleKey* key = nullptr;
  bool wrong_type = false;
  QueueEngine* q = OpenExistingQueue(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key, &wrong_type);
  if (wrong_type) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  if (!q) {
    RedisModule_CloseKey(key);
    UntrackQueueKey(RedisModule_GetSelectedDb(ctx), ArgView(argv[1]));
    return RedisModule_ReplyWithLongLong(ctx, 0);
  }

  QueueLimits limits = SnapshotEffectiveLimits(ctx);
  if (has_max_completed) limits.max_completed = max_completed_override;
  TickResult tr = q->Tick(now_ms, limit, limits);
  bool paused = q->IsPaused();
  SyncTracker(ctx, argv[1], *q);
  RedisModule_CloseKey(key);

  GetQueueMetrics().ticks_executed.fetch_add(1, std::memory_order_relaxed);
  RecordTickMetrics(tr);
  g_last_tick_work = tr.TotalWork();

  if (TickMutated(tr)) {
    RedisModule_Replicate(ctx, "Q.TICK", "sclclcl", argv[1], "NOW", static_cast<long long>(now_ms), "LIMIT",
                          static_cast<long long>(limit), "MAX_COMPLETED",
                          static_cast<long long>(limits.max_completed));
  }
  if (tr.AnyBecameReady() && !paused) {
    SignalReady(ctx, argv[1]);
  }
  return RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(tr.TotalTransitions()));
}

// Q.LOADCHUNK key chunk_idx total_chunks data
int CmdLoadChunk(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 5) return RedisModule_WrongArity(ctx);

  int ctx_flags = RedisModule_GetContextFlags ? RedisModule_GetContextFlags(ctx) : 0;
  bool is_loading = (ctx_flags & (REDISMODULE_CTX_FLAGS_LOADING | REDISMODULE_CTX_FLAGS_REPLICATED)) != 0;

  int64_t idx = 0, total = 0;
  if (!ParseI64(argv[2], &idx) || !ParseI64(argv[3], &total) || total < 1 ||
      (!is_loading && total > kMaxLoadChunkTotal) || idx < 0 || idx >= total) {
    return RedisModule_ReplyWithError(ctx, "ERR invalid Q.LOADCHUNK index or total");
  }

  int64_t now_ms = static_cast<int64_t>(RedisModule_Milliseconds());
  std::string_view data = ArgView(argv[4]);
  int db = RedisModule_GetSelectedDb(ctx);
  ChunkStageKey skey{db, std::string(ArgView(argv[1]))};
  auto& st_state = GetChunkStaging();
  auto& staging = st_state.entries;

  if (idx == 0) {
    auto existing = staging.find(skey);
    size_t existing_sz = (existing != staging.end()) ? existing->second.buffer.size() : 0;
    if (!is_loading) {
      if (existing == staging.end() && staging.size() >= kMaxStagedKeys) {
        PruneStaleQueueChunkStaging(now_ms);
        if (staging.size() >= kMaxStagedKeys) {
          return RedisModule_ReplyWithError(ctx, "ERR too many staged Q.LOADCHUNK keys");
        }
      }
      if (data.size() > kMaxStagedPayloadBytes ||
          (st_state.total_bytes - existing_sz + data.size()) > kMaxGlobalStagedBytes) {
        return RedisModule_ReplyWithError(ctx, "ERR Q.LOADCHUNK payload exceeds limit");
      }
    }
    st_state.total_bytes -= existing_sz;
    ChunkStage st;
    st.total = total;
    st.next_idx = 1;
    st.last_update_ms = now_ms;
    st.buffer.assign(data.data(), data.size());
    st_state.total_bytes += st.buffer.size();
    staging[skey] = std::move(st);
  } else {
    auto it = staging.find(skey);
    if (it == staging.end() || it->second.total != total || it->second.next_idx != idx) {
      return RedisModule_ReplyWithError(ctx, "ERR out-of-order Q.LOADCHUNK");
    }
    if (!is_loading && (it->second.buffer.size() + data.size() > kMaxStagedPayloadBytes ||
                        st_state.total_bytes + data.size() > kMaxGlobalStagedBytes)) {
      st_state.total_bytes -= it->second.buffer.size();
      staging.erase(it);
      return RedisModule_ReplyWithError(ctx, "ERR Q.LOADCHUNK payload exceeds limit");
    }
    it->second.buffer.append(data.data(), data.size());
    it->second.next_idx = idx + 1;
    it->second.last_update_ms = now_ms;
    st_state.total_bytes += data.size();
  }

  if (idx + 1 < total) {
    return RedisModule_ReplyWithSimpleString(ctx, "OK");
  }

  // Final chunk: decode and commit atomically
  auto fin_it = staging.find(skey);
  std::string full_buf = std::move(fin_it->second.buffer);
  st_state.total_bytes -= full_buf.size();
  staging.erase(fin_it);

  void* raw = RMAlloc(sizeof(QueueEngine));
  if (!raw) return RedisModule_ReplyWithError(ctx, "ERR out of memory");
  auto* q = new (raw) QueueEngine();
  QErr err = DecodeQueue(full_buf, q);
  if (err != QErr::kOk) {
    q->~QueueEngine();
    RMFree(q);
    return RedisModule_ReplyWithError(ctx, QErrMessage(err));
  }

  auto* key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE));
  int ktype = RedisModule_KeyType(key);
  if (ktype != REDISMODULE_KEYTYPE_EMPTY &&
      (ktype != REDISMODULE_KEYTYPE_MODULE || RedisModule_ModuleTypeGetType(key) != QueueModuleType)) {
    RedisModule_CloseKey(key);
    q->~QueueEngine();
    RMFree(q);
    return RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
  }
  RedisModule_ModuleTypeSetValue(key, QueueModuleType, q);
  SyncTracker(ctx, argv[1], *q);
  bool has_ready = !q->IsPaused() && q->ReadyCount() > 0;
  RedisModule_CloseKey(key);

  GetQueueMetrics().loadchunks_executed.fetch_add(1, std::memory_order_relaxed);
  auto chunks = SplitIntoChunks(full_buf, kDefaultAofChunkSize);
  for (size_t i = 0; i < chunks.size(); ++i) {
    RedisModule_Replicate(ctx, "Q.LOADCHUNK", "sllb", argv[1], static_cast<long long>(i),
                          static_cast<long long>(chunks.size()), chunks[i].data(), chunks[i].size());
  }
  if (has_ready) {
    SignalReady(ctx, argv[1]);
  }
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

int RegisterSingleKeyCmd(RedisModuleCtx* ctx, const char* name, RedisModuleCmdFunc fn, const char* flags, int arity,
                         bool is_write, bool is_insert) {
  if (RedisModule_CreateCommand(ctx, name, fn, flags, 1, 1, 1) == REDISMODULE_ERR) {
    return REDISMODULE_ERR;
  }
  if (RedisModule_GetCommand && RedisModule_SetCommandInfo) {
    RedisModuleCommand* cmd = RedisModule_GetCommand(ctx, name);
    if (cmd) {
      RedisModuleCommandInfo info = {};
      info.version = REDISMODULE_COMMAND_INFO_VERSION;
      info.arity = arity;
      RedisModuleCommandKeySpec spec = {};
      if (is_write) {
        spec.flags = REDISMODULE_CMD_KEY_RW | REDISMODULE_CMD_KEY_UPDATE;
        if (is_insert) spec.flags |= REDISMODULE_CMD_KEY_INSERT;
      } else {
        spec.flags = REDISMODULE_CMD_KEY_RO | REDISMODULE_CMD_KEY_ACCESS;
      }
      spec.begin_search_type = REDISMODULE_KSPEC_BS_INDEX;
      spec.bs.index.pos = 1;
      spec.find_keys_type = REDISMODULE_KSPEC_FK_RANGE;
      spec.fk.range.lastkey = 0;
      spec.fk.range.keystep = 1;
      spec.fk.range.limit = 0;
      RedisModuleCommandKeySpec specs[2] = {spec, {}};
      info.key_specs = specs;
      RedisModule_SetCommandInfo(cmd, &info);
    }
  }
  return REDISMODULE_OK;
}

}  // namespace

void ClearQueueChunkStaging(int dbnum) {
  auto& st_state = GetChunkStaging();
  auto& staging = st_state.entries;
  if (dbnum < 0) {
    staging.clear();
    st_state.total_bytes = 0;
    return;
  }
  for (auto it = staging.begin(); it != staging.end();) {
    if (it->first.db == dbnum) {
      st_state.total_bytes -= it->second.buffer.size();
      it = staging.erase(it);
    } else {
      ++it;
    }
  }
}

void SwapQueueChunkStaging(int db1, int db2) {
  auto& st_state = GetChunkStaging();
  std::unordered_map<ChunkStageKey, ChunkStage, ChunkStageKeyHash> updated;
  for (auto& [k, v] : st_state.entries) {
    ChunkStageKey nk = k;
    if (nk.db == db1) {
      nk.db = db2;
    } else if (nk.db == db2) {
      nk.db = db1;
    }
    updated.emplace(std::move(nk), std::move(v));
  }
  st_state.entries = std::move(updated);
}

void PruneStaleQueueChunkStaging(int64_t now_ms) {
  auto& st_state = GetChunkStaging();
  auto& staging = st_state.entries;
  for (auto it = staging.begin(); it != staging.end();) {
    if (now_ms - it->second.last_update_ms > kStageTimeoutMs) {
      st_state.total_bytes -= it->second.buffer.size();
      it = staging.erase(it);
    } else {
      ++it;
    }
  }
}

void ResetLastTickWork() { g_last_tick_work = 0; }

uint32_t ConsumeLastTickWork() {
  uint32_t w = g_last_tick_work;
  g_last_tick_work = 0;
  return w;
}

int RegisterQueueCommands(RedisModuleCtx* ctx) {
  if (RegisterSingleKeyCmd(ctx, "Q.ENQUEUE", CmdEnqueue, "write deny-oom", -3, true, true) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.DEQUEUE", CmdDequeue, "write", -2, true, false) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.ACK", CmdAck, "write", -3, true, false) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.NACK", CmdNack, "write", -3, true, false) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.RENEW", CmdRenew, "write fast", -5, true, false) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.CANCEL", CmdCancel, "write", -3, true, false) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.GET", CmdGet, "readonly fast", 3, false, false) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.INFO", CmdInfo, "readonly fast", 2, false, false) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.PAUSE", CmdPause, "write fast", 2, true, true) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.RESUME", CmdResume, "write fast", 2, true, false) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.DLQ.LIST", CmdDlqList, "readonly", -2, false, false) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.DLQ.REPLAY", CmdDlqReplay, "write", -2, true, false) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.DLQ.PURGE", CmdDlqPurge, "write", -2, true, false) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.TICK", CmdTick, "write", -2, true, false) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  if (RegisterSingleKeyCmd(ctx, "Q.LOADCHUNK", CmdLoadChunk, "write deny-oom", 5, true, true) != REDISMODULE_OK) {
    return REDISMODULE_ERR;
  }
  return REDISMODULE_OK;
}

}  // namespace gemini_queue
