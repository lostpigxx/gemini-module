#include "q_timer.h"

#include <algorithm>
#include <array>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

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
uint32_t g_importing_slot_count = 0;
std::array<uint16_t, 16384> g_importing_slots{};
std::unordered_map<int, std::set<std::pair<int, std::string>>> g_deferred_import_queues;

int QueueKeySlot(std::string_view key) {
  return ValkeyModule_ClusterKeySlotC(key.data(), key.size());
}

void QueueTimerCallback(ValkeyModuleCtx* ctx, void* /*data*/);

void ArmTimer(ValkeyModuleCtx* ctx) {
  if (!ctx) return;
  int64_t interval = GetQueueConfig().tick_interval_ms.load(std::memory_order_relaxed);
  if (interval < 10) interval = 10;
  ValkeyModule_CreateTimer(ctx, static_cast<mstime_t>(interval), QueueTimerCallback, nullptr);
  g_timer_armed = true;
}

// Recheck the schedule's snapshot against the borrowed key. Entries that no longer
// need work are refreshed or removed without spending any of this round's budget.
bool RecheckDueQueue(QueueSchedule& reg, const TrackedQueueId& id, ValkeyModuleKey* key, int64_t now_ms, uint32_t cap) {
  const QueueEngine* q = nullptr;
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_MODULE &&
      ValkeyModule_ModuleTypeGetType(key) == QueueModuleType) {
    q = static_cast<const QueueEngine*>(ValkeyModule_ModuleTypeGetValue(key));
  }
  if (!q) {
    reg.Erase(id);
    return false;
  }

  const int64_t wake = q->NextWakeMs();
  if (wake <= now_ms) return true;
  const uint32_t terminals = q->Counts().TotalTerminal();
  if (terminals > cap) return true;
  reg.Track(id.db, id.key, wake, terminals, now_ms, cap);
  return false;
}

// The command reports transitions, but the timer must also pay for cleanup.
// Even a failed or empty call costs one unit. "!" propagates writes to replicas and AOF.
uint32_t CallQueueTick(ValkeyModuleCtx* ctx, ValkeyModuleString* key, int64_t now_ms, uint32_t limit) {
  ResetLastTickWork();
  auto* reply = ValkeyModule_Call(ctx, "Q.TICK", "sclcl!", key, "NOW", static_cast<long long>(now_ms), "LIMIT",
                                  static_cast<long long>(limit));
  uint32_t work = ConsumeLastTickWork();
  if (!reply) return 1;
  if (work == 0 && ValkeyModule_CallReplyType(reply) == VALKEYMODULE_REPLY_INTEGER) {
    const long long transitions = ValkeyModule_CallReplyInteger(reply);
    if (transitions > 0) work = static_cast<uint32_t>(transitions);
  }
  ValkeyModule_FreeCallReply(reply);
  return std::max(1u, work);
}

void RunQueueTimerRound(ValkeyModuleCtx* ctx, int64_t now_ms) {
  auto& reg = GetTrackedQueues();
  const uint32_t cap = GetQueueConfig().max_completed_per_key.load(std::memory_order_relaxed);
  uint32_t budget = GetQueueConfig().tick_batch_limit.load(std::memory_order_relaxed);
  if (budget == 0) budget = kDefaultTickBatchLimit;
  const auto due_keys = reg.Due(now_ms, budget, cap);
  if (due_keys.empty()) return;

  const int orig_db = ValkeyModule_GetSelectedDb(ctx);
  int cur_db = orig_db;
  const uint32_t initial_budget = budget;
  size_t visited = 0;
  for (; visited < due_keys.size() && budget > 0; ++visited) {
    const auto& id = due_keys[visited];
    if (IsQueueSlotImporting(id.key)) continue;
    if (id.db != cur_db) {
      if (ValkeyModule_SelectDb(ctx, id.db) != VALKEYMODULE_OK) {
        reg.Erase(id);
        continue;
      }
      cur_db = id.db;
    }

    auto* name = ValkeyModule_CreateString(ctx, id.key.data(), id.key.size());
    auto* key = ValkeyModule_OpenKey(ctx, name, VALKEYMODULE_READ);
    const bool due = RecheckDueQueue(reg, id, key, now_ms, cap);
    // Q.TICK reopens the key for writing and may change the schedule.
    ValkeyModule_CloseKey(key);
    if (due) {
      const auto remaining = static_cast<uint32_t>(due_keys.size() - visited);
      const uint32_t spent = CallQueueTick(ctx, name, now_ms, std::max(1u, budget / remaining));
      // One atomic DAG cascade can exceed even the remaining round budget.
      budget -= std::min(budget, spent);
    }
    ValkeyModule_FreeString(ctx, name);
  }

  reg.FinishRound(due_keys, visited, now_ms, initial_budget);
  if (cur_db != orig_db) ValkeyModule_SelectDb(ctx, orig_db);
}

void QueueTimerCallback(ValkeyModuleCtx* ctx, void* /*data*/) {
  g_timer_armed = false;
  if (!ctx) return;

  const int64_t now_ms = static_cast<int64_t>(ValkeyModule_Milliseconds());
  PruneStaleQueueChunkStaging(now_ms);

  constexpr int kSkipFlags =
      VALKEYMODULE_CTX_FLAGS_REPLICA | VALKEYMODULE_CTX_FLAGS_LOADING | VALKEYMODULE_CTX_FLAGS_ASYNC_LOADING;
  if ((ValkeyModule_GetContextFlags(ctx) & kSkipFlags) == 0) RunQueueTimerRound(ctx, now_ms);
  ArmTimer(ctx);
}

}  // namespace

void TrackQueueKey(int db_id, std::string_view key, int64_t next_wake_ms, uint32_t terminals, int64_t now_ms) {
  if (db_id < 0) return;
  if (IsQueueSlotImporting(key)) {
    int slot = QueueKeySlot(key);
    g_deferred_import_queues[slot].emplace(db_id, std::string(key));
    return;
  }
  auto cap = GetQueueConfig().max_completed_per_key.load(std::memory_order_relaxed);
  GetTrackedQueues().Track(db_id, key, next_wake_ms, terminals, now_ms, cap);
}

void TrackQueueKey(int db_id, std::string_view key, int64_t next_wake_ms, uint32_t terminals) {
  TrackQueueKey(db_id, key, next_wake_ms, terminals, static_cast<int64_t>(ValkeyModule_Milliseconds()));
}

void UntrackQueueKey(int db_id, std::string_view key) {
  if (db_id < 0) return;
  GetTrackedQueues().Erase(db_id, key);
  if (g_deferred_import_queues.empty()) return;
  int slot = QueueKeySlot(key);
  auto it = g_deferred_import_queues.find(slot);
  if (it != g_deferred_import_queues.end()) {
    it->second.erase({db_id, std::string(key)});
    if (it->second.empty()) g_deferred_import_queues.erase(it);
  }
}

void ClearTrackedQueues(int db_id) {
  GetTrackedQueues().Clear(db_id);
  if (db_id < 0) {
    g_deferred_import_queues.clear();
    return;
  }
  for (auto it = g_deferred_import_queues.begin(); it != g_deferred_import_queues.end();) {
    auto& keys = it->second;
    for (auto kit = keys.begin(); kit != keys.end();) {
      if (kit->first == db_id) kit = keys.erase(kit);
      else ++kit;
    }
    if (keys.empty()) it = g_deferred_import_queues.erase(it);
    else ++it;
  }
}

void SwapTrackedQueues(int db1, int db2) {
  GetTrackedQueues().Swap(db1, db2);
  for (auto& [slot, keys] : g_deferred_import_queues) {
    std::set<std::pair<int, std::string>> swapped;
    for (const auto& [db, k] : keys) {
      int new_db = db;
      if (db == db1) new_db = db2;
      else if (db == db2) new_db = db1;
      swapped.emplace(new_db, k);
    }
    keys = std::move(swapped);
  }
}

bool IsQueueSlotImporting(std::string_view key) {
  if (g_importing_slot_count == 0) return false;
  int slot = QueueKeySlot(key);
  return slot >= 0 && slot < static_cast<int>(g_importing_slots.size()) &&
         g_importing_slots[static_cast<size_t>(slot)] > 0;
}

template <typename Visit>
static void ForEachQueueSlot(const ValkeyModuleSlotRange* ranges, uint32_t count, Visit visit) {
  for (uint32_t i = 0; i < count; ++i) {
    int lo = std::max(0, ranges[i].start);
    int hi = std::min(static_cast<int>(g_importing_slots.size()) - 1, ranges[i].end);
    for (int s = lo; s <= hi; ++s) {
      visit(s);
    }
  }
}

void MarkQueueSlotsImporting(const ValkeyModuleSlotRange* ranges, uint32_t count) {
  if (!ranges) return;
  ForEachQueueSlot(ranges, count, [](int s) {
    if (g_importing_slots[static_cast<size_t>(s)]++ == 0) ++g_importing_slot_count;
  });
}

void UnmarkQueueSlotsImporting(ValkeyModuleCtx* ctx, const ValkeyModuleSlotRange* ranges, uint32_t count,
                               bool completed) {
  std::vector<std::pair<int, std::string>> to_track;
  auto drain_slot = [&](int s) {
    auto it = g_deferred_import_queues.find(s);
    if (it == g_deferred_import_queues.end()) return;
    if (completed) {
      for (const auto& entry : it->second) to_track.push_back(entry);
    }
    g_deferred_import_queues.erase(it);
  };

  if (!ranges || count == 0) {
    g_importing_slots.fill(0);
    g_importing_slot_count = 0;
    for (const auto& [s, keys] : g_deferred_import_queues) {
      if (completed) {
        for (const auto& entry : keys) to_track.push_back(entry);
      }
    }
    g_deferred_import_queues.clear();
  } else {
    ForEachQueueSlot(ranges, count, [&](int s) {
      auto& ref = g_importing_slots[static_cast<size_t>(s)];
      if (ref == 0) return;
      --ref;
      if (ref != 0) return;
      if (g_importing_slot_count > 0) --g_importing_slot_count;
      drain_slot(s);
    });
  }

  if (completed && ctx && !to_track.empty()) {
    int orig_db = ValkeyModule_GetSelectedDb(ctx);
    int cur_db = orig_db;
    for (const auto& [db, k] : to_track) {
      if (db != cur_db) {
        if (ValkeyModule_SelectDb(ctx, db) != VALKEYMODULE_OK) continue;
        cur_db = db;
      }
      ValkeyModuleString* kstr = ValkeyModule_CreateString(ctx, k.data(), k.size());
      auto* rkey = static_cast<ValkeyModuleKey*>(
          ValkeyModule_OpenKey(ctx, kstr, VALKEYMODULE_READ | VALKEYMODULE_OPEN_KEY_NOEFFECTS));
      if (rkey && ValkeyModule_KeyType(rkey) == VALKEYMODULE_KEYTYPE_MODULE &&
          ValkeyModule_ModuleTypeGetType(rkey) == QueueModuleType) {
        auto* q = static_cast<const QueueEngine*>(ValkeyModule_ModuleTypeGetValue(rkey));
        if (q) TrackQueueKey(db, k, q->NextWakeMs(), q->Counts().TotalTerminal());
      }
      if (rkey) ValkeyModule_CloseKey(rkey);
      ValkeyModule_FreeString(ctx, kstr);
    }
    if (cur_db != orig_db) ValkeyModule_SelectDb(ctx, orig_db);
  }
}

void StartQueueTimer(ValkeyModuleCtx* ctx) {
  if (!g_timer_armed) {
    ArmTimer(ctx);
  }
}

}  // namespace gemini_queue
