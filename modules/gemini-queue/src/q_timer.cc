#include "q_timer.h"

#include <algorithm>
#include <string>

#include "q_commands.h"
#include "q_engine.h"
#include "q_schedule.h"
#include "q_type.h"

namespace gemini_queue {

namespace {

QueueSchedule& GetTrackedQueues() {
  static QueueSchedule registry;
  return registry;
}

bool g_timer_armed = false;

void QueueTimerCallback(RedisModuleCtx* ctx, void* /*data*/);

void ArmTimer(RedisModuleCtx* ctx) {
  if (!ctx) return;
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

  int flags = RedisModule_GetContextFlags(ctx);
  constexpr int kSkipFlags =
      REDISMODULE_CTX_FLAGS_SLAVE | REDISMODULE_CTX_FLAGS_LOADING | REDISMODULE_CTX_FLAGS_ASYNC_LOADING;
  if ((flags & kSkipFlags) != 0) {
    ArmTimer(ctx);
    return;
  }

  auto& reg = GetTrackedQueues();
  const uint32_t cap = GetQueueConfig().max_completed_per_key.load(std::memory_order_relaxed);
  uint32_t budget = GetQueueConfig().tick_batch_limit.load(std::memory_order_relaxed);
  if (budget == 0) budget = kDefaultTickBatchLimit;
  const auto due_keys = reg.Due(now_ms, budget, cap);
  if (!due_keys.empty()) {
    int orig_db = RedisModule_GetSelectedDb(ctx);
    int cur_db = orig_db;
    const uint32_t initial_budget = budget;
    size_t visited = 0;
    for (size_t step = 0; step < due_keys.size() && budget > 0; ++step) {
      ++visited;
      const TrackedQueueId& tk = due_keys[step];
      size_t remaining_keys = due_keys.size() - step;
      uint32_t key_budget = std::max<uint32_t>(1, budget / static_cast<uint32_t>(remaining_keys));

      if (tk.db != cur_db) {
        if (RedisModule_SelectDb(ctx, tk.db) != REDISMODULE_OK) {
          reg.Erase(tk);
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
        reg.Erase(tk);
        continue;
      }

      auto* q = static_cast<const QueueEngine*>(RedisModule_ModuleTypeGetValue(rkey));
      if (!q || (q->NextWakeMs() > now_ms && q->Counts().TotalTerminal() <= cap)) {
        if (q) {
          reg.Track(tk, q->NextWakeMs(), q->Counts().TotalTerminal(), now_ms, cap);
        } else {
          reg.Erase(tk);
        }
        RedisModule_CloseKey(rkey);
        RedisModule_FreeString(ctx, kstr);
        continue;
      }
      RedisModule_CloseKey(rkey);

      // Invoke Q.TICK with "!" so its RedisModule_Replicate propagates to replicas and AOF
      ResetLastTickWork();
      RedisModuleCallReply* reply =
          RedisModule_Call(ctx, "Q.TICK", "sclcl!", kstr, "NOW", static_cast<long long>(now_ms), "LIMIT",
                           static_cast<long long>(key_budget));
      uint32_t work = ConsumeLastTickWork();
      if (reply) {
        if (work == 0 && RedisModule_CallReplyType(reply) == REDISMODULE_REPLY_INTEGER) {
          long long transitions = RedisModule_CallReplyInteger(reply);
          if (transitions > 0) work = static_cast<uint32_t>(transitions);
        }
        uint32_t spent = work > 0 ? work : 1u;
        budget = (spent >= budget) ? 0 : (budget - spent);
        RedisModule_FreeCallReply(reply);
      } else {
        budget = (budget > 0) ? (budget - 1) : 0;
      }
      RedisModule_FreeString(ctx, kstr);
    }

    reg.FinishRound(due_keys, visited, now_ms, initial_budget);
    if (cur_db != orig_db) {
      RedisModule_SelectDb(ctx, orig_db);
    }
  }

  ArmTimer(ctx);
}

}  // namespace

void TrackQueueKey(int db_id, std::string_view key, int64_t next_wake_ms, uint32_t terminals) {
  if (db_id < 0) return;
  auto cap = GetQueueConfig().max_completed_per_key.load(std::memory_order_relaxed);
  GetTrackedQueues().Track({db_id, std::string(key)}, next_wake_ms, terminals, RedisModule_Milliseconds(), cap);
}

void UntrackQueueKey(int db_id, std::string_view key) {
  if (db_id >= 0) GetTrackedQueues().Erase({db_id, std::string(key)});
}

void ClearTrackedQueues(int db_id) { GetTrackedQueues().Clear(db_id); }

void SwapTrackedQueues(int db1, int db2) { GetTrackedQueues().Swap(db1, db2); }

void StartQueueTimer(RedisModuleCtx* ctx) {
  if (!g_timer_armed) {
    ArmTimer(ctx);
  }
}

}  // namespace gemini_queue
