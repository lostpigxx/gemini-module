#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "rl_engine.h"

namespace gemini_ratelimit {

inline constexpr uint16_t kRlCodecVersion = 1;

// Maximum v1 wire sizes including string lengths, counts and all state fields.
inline constexpr uint64_t kRuleBytes = 4 + 1 + 6 * 8 + 1 + 7 * 8;
inline constexpr uint64_t kEntryBytes = 4 + 8 + 1;
inline constexpr uint64_t kLeaseBytes = 4 + 3 * 8 + 4;
inline constexpr uint64_t kHeaderBytes = 4 + 2 + 8 + 4 + 4;
inline constexpr uint64_t kMaxLeaseBytes = kLeaseBytes + kMaxLeaseIdLen +
                                          kMaxRulesPerKey * (kEntryBytes + kMaxRuleNameLen);
inline constexpr uint64_t kMaxWireBytes = kHeaderBytes + kMaxRulesPerKey * (kRuleBytes + kMaxRuleNameLen) +
                                         kMaxLeasesPerKey * kMaxLeaseBytes;
inline constexpr int64_t kMaxReplayChunks = (kMaxWireBytes + kDefaultAofChunkSize - 1) / kDefaultAofChunkSize;

// Decode independently of chunk boundaries. Only the unfinished record stays
// in wire format. The destination remains untouched until Finish succeeds.
class LimiterDecoder {
 public:
  RlErr Feed(std::string_view data, const LimiterLimits* limits = nullptr);
  RlErr Finish(QuotaLimiter* out);

 private:
  RlErr ConsumeRecords(std::string_view& bytes, const LimiterLimits* limits);

  enum class Phase { kHeader, kRules, kLeaseCount, kLeases, kDone };
  Phase phase_ = Phase::kHeader;
  RmString pending_;
  uint64_t next_seq_ = 1;
  uint32_t num_rules_ = 0;
  uint32_t num_leases_ = 0;
  std::vector<Rule> rules_;
  std::vector<LeaseRecord> leases_;
};

using ChunkSink = std::function<void(size_t index, size_t total, std::string_view bytes)>;
void EncodeLimiterChunks(const QuotaLimiter& limiter, const ChunkSink& emit);
void EncodeLimiter(const QuotaLimiter& limiter, std::string* out);
RlErr DecodeLimiter(std::string_view data, QuotaLimiter* out, const LimiterLimits* limits = nullptr);

std::vector<std::string> SplitIntoChunks(std::string_view payload, size_t chunk_size);
void ComputeCanonicalDigest(const QuotaLimiter& limiter, uint8_t out_digest[16]);

}  // namespace gemini_ratelimit
