#include "q_timer.h"

#include <algorithm>
#include <array>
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
std::array<uint16_t, 16384> g_importing_slots{};

bool IsQueueSlotImporting(std::string_view key) {
  int slot = ValkeyModule_ClusterKeySlotC(key.data(), key.size());
  return slot >= 0 && slot < static_cast<int>(g_importing_slots.size()) &&
         g_importing_slots[static_cast<size_t>(slot)] > 0;
}

void QueueTimerCallback(ValkeyModuleCtx* ctx, void* /*data*/);

void ArmTimer(ValkeyModuleCtx* ctx) {
  if (!ctx) return;
  int64_t interval = GetQueueConfig().tick_interval_ms.load(std::memory_order_relaxed);
  if (interval < 10) interval = 10;
  ValkeyModule_CreateTimer(ctx, static_cast<mstime_t>(interval), QueueTimerCallback, nullptr);
  g_timer_armed = true;
}

void QueueTimerCallback(ValkeyModuleCtx* ctx, void* /*data*/) {
  g_timer_armed = false;
  if (!ctx) return;

  int64_t now_ms = static_cast<int64_t>(ValkeyModule_Milliseconds());
  PruneStaleQueueChunkStaging(now_ms);

  int flags = ValkeyModule_GetContextFlags(ctx);
  constexpr int kSkipFlags =
      VALKEYMODULE_CTX_FLAGS_REPLICA | VALKEYMODULE_CTX_FLAGS_LOADING | VALKEYMODULE_CTX_FLAGS_ASYNC_LOADING;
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
    int orig_db = ValkeyModule_GetSelectedDb(ctx);
    int cur_db = orig_db;
    const uint32_t initial_budget = budget;
    size_t visited = 0;
    for (size_t step = 0; step < due_keys.size() && budget > 0; ++step) {
      ++visited;
      const TrackedQueueId& tk = due_keys[step];
      if (IsQueueSlotImporting(tk.key)) continue;
      size_t remaining_keys = due_keys.size() - step;
      uint32_t key_budget = std::max<uint32_t>(1, budget / static_cast<uint32_t>(remaining_keys));

      if (tk.db != cur_db) {
        if (ValkeyModule_SelectDb(ctx, tk.db) != VALKEYMODULE_OK) {
          reg.Erase(tk);
          continue;
        }
        cur_db = tk.db;
      }

      ValkeyModuleString* kstr = ValkeyModule_CreateString(ctx, tk.key.data(), tk.key.size());
      auto* rkey = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, kstr, VALKEYMODULE_READ));
      int ktype = ValkeyModule_KeyType(rkey);
      if (ktype == VALKEYMODULE_KEYTYPE_EMPTY ||
          (ktype == VALKEYMODULE_KEYTYPE_MODULE && ValkeyModule_ModuleTypeGetType(rkey) != QueueModuleType) ||
          ktype != VALKEYMODULE_KEYTYPE_MODULE) {
        ValkeyModule_CloseKey(rkey);
        ValkeyModule_FreeString(ctx, kstr);
        reg.Erase(tk);
        continue;
      }

      auto* q = static_cast<const QueueEngine*>(ValkeyModule_ModuleTypeGetValue(rkey));
      if (!q || (q->NextWakeMs() > now_ms && q->Counts().TotalTerminal() <= cap)) {
        if (q) {
          reg.Track(tk, q->NextWakeMs(), q->Counts().TotalTerminal(), now_ms, cap);
        } else {
          reg.Erase(tk);
        }
        ValkeyModule_CloseKey(rkey);
        ValkeyModule_FreeString(ctx, kstr);
        continue;
      }
      ValkeyModule_CloseKey(rkey);

      // Invoke Q.TICK with "!" so its ValkeyModule_Replicate propagates to replicas and AOF
      ResetLastTickWork();
      ValkeyModuleCallReply* reply =
          ValkeyModule_Call(ctx, "Q.TICK", "sclcl!", kstr, "NOW", static_cast<long long>(now_ms), "LIMIT",
                           static_cast<long long>(key_budget));
      uint32_t work = ConsumeLastTickWork();
      if (reply) {
        if (work == 0 && ValkeyModule_CallReplyType(reply) == VALKEYMODULE_REPLY_INTEGER) {
          long long transitions = ValkeyModule_CallReplyInteger(reply);
          if (transitions > 0) work = static_cast<uint32_t>(transitions);
        }
        uint32_t spent = work > 0 ? work : 1u;
        budget = (spent >= budget) ? 0 : (budget - spent);
        ValkeyModule_FreeCallReply(reply);
      } else {
        budget = (budget > 0) ? (budget - 1) : 0;
      }
      ValkeyModule_FreeString(ctx, kstr);
    }

    reg.FinishRound(due_keys, visited, now_ms, initial_budget);
    if (cur_db != orig_db) {
      ValkeyModule_SelectDb(ctx, orig_db);
    }
  }

  ArmTimer(ctx);
}

}  // namespace

void TrackQueueKey(int db_id, std::string_view key, int64_t next_wake_ms, uint32_t terminals) {
  if (db_id < 0) return;
  auto cap = GetQueueConfig().max_completed_per_key.load(std::memory_order_relaxed);
  GetTrackedQueues().Track({db_id, std::string(key)}, next_wake_ms, terminals, ValkeyModule_Milliseconds(), cap);
}

void UntrackQueueKey(int db_id, std::string_view key) {
  if (db_id >= 0) GetTrackedQueues().Erase({db_id, std::string(key)});
}

void ClearTrackedQueues(int db_id) { GetTrackedQueues().Clear(db_id); }

void SwapTrackedQueues(int db1, int db2) { GetTrackedQueues().Swap(db1, db2); }

void MarkQueueSlotsImporting(const ValkeyModuleSlotRange* ranges, uint32_t count) {
  if (!ranges) return;
  for (uint32_t i = 0; i < count; ++i) {
    int lo = std::max(0, ranges[i].start);
    int hi = std::min(static_cast<int>(g_importing_slots.size()) - 1, ranges[i].end);
    for (int s = lo; s <= hi; ++s) {
      ++g_importing_slots[static_cast<size_t>(s)];
    }
  }
}

void UnmarkQueueSlotsImporting(const ValkeyModuleSlotRange* ranges, uint32_t count) {
  if (!ranges || count == 0) {
    g_importing_slots.fill(0);
    return;
  }
  for (uint32_t i = 0; i < count; ++i) {
    int lo = std::max(0, ranges[i].start);
    int hi = std::min(static_cast<int>(g_importing_slots.size()) - 1, ranges[i].end);
    for (int s = lo; s <= hi; ++s) {
      auto& ref = g_importing_slots[static_cast<size_t>(s)];
      if (ref > 0) --ref;
    }
  }
}

void StartQueueTimer(ValkeyModuleCtx* ctx) {
  if (!g_timer_armed) {
    ArmTimer(ctx);
  }
}

}  // namespace gemini_queue
