#include "q_timer.h"

#include <algorithm>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

#include "q_commands.h"
#include "q_engine.h"
#include "q_type.h"

namespace gemini_queue {

namespace {

struct TrackedKey {
  int db = 0;
  std::string key;
  bool operator==(const TrackedKey& o) const { return db == o.db && key == o.key; }
};

struct TrackedKeyHash {
  size_t operator()(const TrackedKey& k) const {
    return std::hash<int>{}(k.db) ^ (std::hash<std::string>{}(k.key) << 1);
  }
};

std::unordered_map<TrackedKey, int64_t, TrackedKeyHash>& GetTrackedQueues() {
  static std::unordered_map<TrackedKey, int64_t, TrackedKeyHash> registry;
  return registry;
}

bool g_timer_armed = false;
size_t g_rr_cursor = 0;

void QueueTimerCallback(RedisModuleCtx* ctx, void* /*data*/);

void ArmTimer(RedisModuleCtx* ctx) {
  if (!ctx || !RedisModule_CreateTimer) return;
  int64_t interval = GetQueueConfig().tick_interval_ms.load(std::memory_order_relaxed);
  if (interval < 10) interval = 10;
  RedisModule_CreateTimer(ctx, static_cast<mstime_t>(interval), QueueTimerCallback, nullptr);
  g_timer_armed = true;
}

void QueueTimerCallback(RedisModuleCtx* ctx, void* /*data*/) {
  g_timer_armed = false;
  if (!ctx) return;

  int64_t now_ms = static_cast<int64_t>(RedisModule_Milliseconds());
  PruneStaleQueueChunkStaging(now_ms);

  int flags = RedisModule_GetContextFlags ? RedisModule_GetContextFlags(ctx) : 0;
  constexpr int kSkipFlags =
      REDISMODULE_CTX_FLAGS_SLAVE | REDISMODULE_CTX_FLAGS_LOADING | REDISMODULE_CTX_FLAGS_ASYNC_LOADING;
  if ((flags & kSkipFlags) != 0) {
    ArmTimer(ctx);
    return;
  }

  auto& reg = GetTrackedQueues();
  if (reg.empty()) {
    ArmTimer(ctx);
    return;
  }

  std::vector<TrackedKey> due_keys;
  for (const auto& [tk, wake_ms] : reg) {
    if (wake_ms <= now_ms) {
      due_keys.push_back(tk);
    }
  }

  if (!due_keys.empty()) {
    // Rotate starting offset across ticks and split budget fairly so no single busy queue starves others
    size_t n_due = due_keys.size();
    size_t start_idx = g_rr_cursor % n_due;
    g_rr_cursor = (start_idx + 1) % n_due;

    int orig_db = RedisModule_GetSelectedDb(ctx);
    int cur_db = orig_db;
    uint32_t budget = GetQueueConfig().tick_batch_limit.load(std::memory_order_relaxed);
    if (budget == 0) budget = kDefaultTickBatchLimit;

    for (size_t step = 0; step < n_due && budget > 0; ++step) {
      const TrackedKey& tk = due_keys[(start_idx + step) % n_due];
      size_t remaining_keys = n_due - step;
      uint32_t key_budget = std::max<uint32_t>(1, budget / static_cast<uint32_t>(remaining_keys));

      if (tk.db != cur_db) {
        if (RedisModule_SelectDb(ctx, tk.db) != REDISMODULE_OK) {
          reg.erase(tk);
          continue;
        }
        cur_db = tk.db;
      }

      RedisModuleString* kstr = RedisModule_CreateString(ctx, tk.key.data(), tk.key.size());
      auto* rkey = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, kstr, REDISMODULE_READ));
      int ktype = RedisModule_KeyType(rkey);
      if (ktype == REDISMODULE_KEYTYPE_EMPTY ||
          (ktype == REDISMODULE_KEYTYPE_MODULE && RedisModule_ModuleTypeGetType(rkey) != QueueModuleType) ||
          ktype != REDISMODULE_KEYTYPE_MODULE) {
        RedisModule_CloseKey(rkey);
        RedisModule_FreeString(ctx, kstr);
        reg.erase(tk);
        continue;
      }

      auto* q = static_cast<const QueueEngine*>(RedisModule_ModuleTypeGetValue(rkey));
      if (!q || !q->NeedsTimerTick()) {
        RedisModule_CloseKey(rkey);
        RedisModule_FreeString(ctx, kstr);
        reg.erase(tk);
        continue;
      }
      int64_t real_wake = q->NextWakeMs();
      RedisModule_CloseKey(rkey);
      if (real_wake > now_ms) {
        reg[tk] = real_wake;
        RedisModule_FreeString(ctx, kstr);
        continue;
      }

      // Invoke Q.TICK with "!" so its RedisModule_Replicate propagates to replicas and AOF
      RedisModuleCallReply* reply =
          RedisModule_Call(ctx, "Q.TICK", "sclcl!", kstr, "NOW", static_cast<long long>(now_ms), "LIMIT",
                           static_cast<long long>(key_budget));
      if (reply) {
        if (RedisModule_CallReplyType(reply) == REDISMODULE_REPLY_INTEGER) {
          long long transitions = RedisModule_CallReplyInteger(reply);
          uint32_t spent = transitions > 0 ? static_cast<uint32_t>(transitions) : 1u;
          budget = (spent >= budget) ? 0 : (budget - spent);
        } else {
          budget = (budget > 0) ? (budget - 1) : 0;
        }
        RedisModule_FreeCallReply(reply);
      } else {
        budget = (budget > 0) ? (budget - 1) : 0;
      }
      RedisModule_FreeString(ctx, kstr);
    }

    if (cur_db != orig_db) {
      RedisModule_SelectDb(ctx, orig_db);
    }
  }

  ArmTimer(ctx);
}

}  // namespace

void TrackQueueKey(int db_id, std::string_view key, int64_t next_wake_ms) {
  if (db_id < 0 || key.empty()) return;
  TrackedKey tk{db_id, std::string(key)};
  auto& reg = GetTrackedQueues();
  if (next_wake_ms == std::numeric_limits<int64_t>::max()) {
    reg.erase(tk);
  } else {
    reg[std::move(tk)] = next_wake_ms;
  }
}

void UntrackQueueKey(int db_id, std::string_view key) {
  if (db_id < 0 || key.empty()) return;
  GetTrackedQueues().erase(TrackedKey{db_id, std::string(key)});
}

void ClearTrackedQueues(int db_id) {
  auto& reg = GetTrackedQueues();
  if (db_id < 0) {
    reg.clear();
    return;
  }
  for (auto it = reg.begin(); it != reg.end();) {
    if (it->first.db == db_id) {
      it = reg.erase(it);
    } else {
      ++it;
    }
  }
}

void SwapTrackedQueues(int db1, int db2) {
  auto& reg = GetTrackedQueues();
  std::unordered_map<TrackedKey, int64_t, TrackedKeyHash> updated;
  for (auto& [k, v] : reg) {
    TrackedKey nk = k;
    if (nk.db == db1) {
      nk.db = db2;
    } else if (nk.db == db2) {
      nk.db = db1;
    }
    updated.emplace(std::move(nk), v);
  }
  reg = std::move(updated);
}

void StartQueueTimer(RedisModuleCtx* ctx) {
  if (!g_timer_armed) {
    ArmTimer(ctx);
  }
}

}  // namespace gemini_queue
