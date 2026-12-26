#pragma once

#include <cstdint>
#include <string_view>

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#endif
extern "C" {
#include "valkeymodule.h"
}

namespace gemini_queue {

void TrackQueueKey(int db_id, std::string_view key, int64_t next_wake_ms, uint32_t terminals);
void TrackQueueKey(int db_id, std::string_view key, int64_t next_wake_ms, uint32_t terminals, int64_t now_ms);
void UntrackQueueKey(int db_id, std::string_view key);
void ClearTrackedQueues(int db_id);
void SwapTrackedQueues(int db1, int db2);
bool IsQueueSlotImporting(std::string_view key);
void MarkQueueSlotsImporting(const ValkeyModuleSlotRange* ranges, uint32_t count);
void UnmarkQueueSlotsImporting(ValkeyModuleCtx* ctx, const ValkeyModuleSlotRange* ranges, uint32_t count,
                               bool completed);

void StartQueueTimer(ValkeyModuleCtx* ctx);

}  // namespace gemini_queue
