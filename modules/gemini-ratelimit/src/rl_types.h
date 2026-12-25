#pragma once

#include "gemini_alloc.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace gemini_ratelimit {

using gemini::DefragAllocFn;
using gemini::DefragBTreeMap;
using gemini::DefragHashMap;
using gemini::RmAllocator;
using RmString = gemini::DefragString;
template <typename T>
using RmVector = gemini::DefragVector<T>;

inline constexpr int64_t kTokenScale = 1000000LL;
inline constexpr int64_t kMaxTokenBucketValue = 9000000000000LL;  // <= INT64_MAX / kTokenScale
inline constexpr int64_t kMaxGcraPeriodMs = 9000000000000000LL;   // <= INT64_MAX / 1000
inline constexpr size_t kMaxRuleNameLen = 128;
inline constexpr size_t kMaxLeaseIdLen = 512;
inline constexpr uint32_t kMaxRulesPerKey = 256;
inline constexpr uint32_t kMaxLeasesPerKey = 1000000;
inline constexpr uint32_t kDefaultMaxRulesPerKey = 16;
inline constexpr uint32_t kDefaultMaxLeasesPerKey = 4096;
inline constexpr int64_t kDefaultLeaseTtlMs = 60000;
inline constexpr size_t kDefaultAofChunkSize = 64 * 1024;

enum class RuleType : uint8_t {
  kGcra = 0,
  kTokenBucket = 1,
  kSlidingWindow = 2,
  kConcurrency = 3,
};

inline const char* RuleTypeToString(RuleType t) {
  switch (t) {
    case RuleType::kGcra:
      return "GCRA";
    case RuleType::kTokenBucket:
      return "TOKEN_BUCKET";
    case RuleType::kSlidingWindow:
      return "SLIDING_WINDOW";
    case RuleType::kConcurrency:
      return "CONCURRENCY";
  }
  return "UNKNOWN";
}

enum class RlErr : uint8_t {
  kOk = 0,
  kInvalidArg,
  kRuleNotFound,
  kDuplicateRule,
  kTooManyRules,
  kTooManyLeases,
  kActiveReservation,
  kUnreservedRule,
  kLeaseRequired,
  kDuplicateLease,
  kLeaseNotFound,
  kLeaseExpired,
  kCorruptData,
  kUnsupportedVersion,
};

inline const char* RlErrToMessage(RlErr err) {
  switch (err) {
    case RlErr::kOk:
      return "OK";
    case RlErr::kInvalidArg:
      return "ERR invalid ratelimit argument";
    case RlErr::kRuleNotFound:
      return "ERR ratelimit rule not found";
    case RlErr::kDuplicateRule:
      return "ERR duplicate ratelimit rule name";
    case RlErr::kTooManyRules:
      return "ERR max rules per key exceeded";
    case RlErr::kTooManyLeases:
      return "ERR max active leases per key exceeded";
    case RlErr::kActiveReservation:
      return "ERR rule has outstanding reservations or window counts";
    case RlErr::kUnreservedRule:
      return "ERR rule is not reserved by this lease";
    case RlErr::kLeaseRequired:
      return "ERR LEASE <id> is required when acquiring a CONCURRENCY rule";
    case RlErr::kDuplicateLease:
      return "ERR lease id already active";
    case RlErr::kLeaseNotFound:
      return "ERR lease id not found";
    case RlErr::kLeaseExpired:
      return "ERR lease already expired";
    case RlErr::kCorruptData:
      return "ERR corrupt ratelimit data";
    case RlErr::kUnsupportedVersion:
      return "ERR unsupported ratelimit encoding version";
  }
  return "ERR ratelimit error";
}

struct RuleConfig {
  bool operator==(const RuleConfig&) const = default;
  RmString name;
  RuleType type = RuleType::kGcra;
  // GCRA: limit = count per period, period_ms = period, burst = max burst capacity (>= 1)
  // TOKEN_BUCKET: limit = capacity, refill_rate = refill per period, period_ms = period, max_debt = max negative tokens
  // SLIDING_WINDOW: limit = max count per period, period_ms = window size
  // CONCURRENCY: limit = max concurrent slots, default_ttl_ms = default lease ttl
  int64_t limit = 0;
  int64_t period_ms = 0;
  int64_t burst = 0;
  int64_t refill_rate = 0;
  int64_t max_debt = 0;
  int64_t default_ttl_ms = kDefaultLeaseTtlMs;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { name.Defrag(fn, ctx); }
};

// A period change can create a credit smaller than one native integer
// tick. Store that fraction in lowest terms, with 0/0 denoting zero.
struct FractionalCredit {
  int64_t numerator = 0;
  int64_t denominator = 0;
  bool operator==(const FractionalCredit&) const = default;
};

struct RuleState {
  bool operator==(const RuleState&) const = default;
  // GCRA
  // TAT = tat_us - (tat_credit + fractional_credit) / config.limit.
  int64_t tat_us = 0;
  int64_t tat_credit = 0;
  // TOKEN_BUCKET
  int64_t tokens_scaled = 0;
  int64_t last_refill_ms = 0;
  // Scaled balance = tokens_scaled + (refill_remainder + fractional_credit) / period_ms.
  int64_t refill_remainder = 0;
  FractionalCredit fractional_credit;  // Shared by GCRA and TOKEN_BUCKET.
  // SLIDING_WINDOW
  int64_t window_start_ms = 0;
  int64_t prev_count = 0;
  int64_t curr_count = 0;
  // CONCURRENCY
  int64_t active_slots = 0;
  // Common
  bool initialized = false;
};

struct Rule {
  RuleConfig config;
  RuleState state;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { config.Defrag(fn, ctx); }
};

struct RuleCost {
  std::string rule_name;
  int64_t cost = 0;
};

struct LeaseRuleEntry {
  RmString rule_name;
  int64_t reserved_cost = 0;
  bool is_concurrency = false;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { rule_name.Defrag(fn, ctx); }
};

struct LeaseRecord {
  RmString lease_id;
  int64_t acquired_ms = 0;
  int64_t expire_ms = 0;
  uint64_t seq = 0;
  RmVector<LeaseRuleEntry> entries;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    lease_id.Defrag(fn, ctx);
    entries.Defrag(fn, ctx);
  }
};

struct RuleEvalResult {
  std::string rule_name;
  bool allowed = true;
  int64_t limit = 0;
  int64_t remaining = 0;
  int64_t retry_after_ms = 0;
  int64_t reset_after_ms = 0;
};

struct AcquireResult {
  bool changed = false;
  bool allowed = true;
  std::string blocking_rule;
  int64_t retry_after_ms = 0;
  int64_t reset_after_ms = 0;
  std::string lease_id;
  uint64_t expired_leases_evicted = 0;
  std::vector<RuleEvalResult> rules;
};

enum class SettleMode : uint8_t {
  kActual = 0,
  kAdjust = 1,
};

struct SettleItem {
  std::string rule_name;
  int64_t value = 0;  // actual cost (kActual) or signed delta (kAdjust)
};

struct SettleRuleDelta {
  RmString rule_name;
  int64_t delta = 0;  // negative = refunded, positive = extra debited
  int64_t remaining = 0;
};

struct SettleResult {
  bool settled = false;
  std::string status;  // "settled", "not_found", "expired"
  uint64_t expired_leases_evicted = 0;
  std::vector<SettleRuleDelta> adjustments;
};

struct RuleInfo {
  RuleConfig config;
  int64_t remaining = 0;
  int64_t reset_after_ms = 0;
  int64_t active_slots = 0;
  int64_t debt = 0;
};

struct LimiterLimits {
  uint32_t max_rules = kDefaultMaxRulesPerKey;
  uint32_t max_leases = kDefaultMaxLeasesPerKey;
  int64_t default_lease_ttl_ms = kDefaultLeaseTtlMs;
};

}  // namespace gemini_ratelimit

GEMINI_TRIVIALLY_RELOCATABLE(::gemini_ratelimit::RuleConfig);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_ratelimit::Rule);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_ratelimit::LeaseRuleEntry);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_ratelimit::LeaseRecord);
