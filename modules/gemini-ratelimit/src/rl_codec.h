#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "rl_engine.h"

namespace gemini_ratelimit {

inline constexpr uint16_t kRlCodecVersion = 1;

void EncodeLimiter(const QuotaLimiter& limiter, std::string* out);
RlErr DecodeLimiter(std::string_view data, QuotaLimiter* out, const LimiterLimits* limits = nullptr);

std::vector<std::string> SplitIntoChunks(std::string_view payload, size_t chunk_size);
void ComputeCanonicalDigest(const QuotaLimiter& limiter, uint8_t out_digest[16]);

}  // namespace gemini_ratelimit
