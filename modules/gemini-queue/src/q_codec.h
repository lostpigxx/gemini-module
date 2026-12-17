#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "q_engine.h"

namespace gemini_queue {

inline constexpr uint8_t kQueueCodecVersion = 2;

void EncodeQueue(const QueueEngine& q, std::string* out);
QErr DecodeQueue(std::string_view data, QueueEngine* out);

std::vector<std::string_view> SplitIntoChunks(std::string_view data, size_t chunk_size);
void ComputeCanonicalDigest(const QueueEngine& q, uint8_t out[16]);

}  // namespace gemini_queue
