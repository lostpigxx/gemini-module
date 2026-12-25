#pragma once

#include <cstdint>
#include <queue>
#include <string>
#include <string_view>
#include <vector>

#include "rl_types.h"

namespace gemini_ratelimit {

struct LeaseHash {
  using is_transparent = void;
  size_t operator()(std::string_view id) const noexcept { return std::hash<std::string_view>{}(id); }
};

using LeaseMap = DefragHashMap<RmString, LeaseRecord, LeaseHash, std::equal_to<>>;

struct RateLimitExpiryEntry {
  int64_t expire_ms = 0;
  uint64_t seq = 0;
  RmString lease_id;

  bool operator>(const RateLimitExpiryEntry& other) const {
    if (expire_ms != other.expire_ms) return expire_ms > other.expire_ms;
    return seq > other.seq;
  }

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { lease_id.Defrag(fn, ctx); }
};

class QuotaLimiter {
 public:
  QuotaLimiter() = default;
  ~QuotaLimiter() = default;

  QuotaLimiter(const QuotaLimiter&) = default;
  QuotaLimiter& operator=(const QuotaLimiter&) = default;
  QuotaLimiter(QuotaLimiter&&) noexcept = default;
  QuotaLimiter& operator=(QuotaLimiter&&) noexcept = default;

  static RlErr ValidateRuleConfig(const RuleConfig& cfg);

  RlErr SetRule(const RuleConfig& cfg, uint32_t max_rules = kDefaultMaxRulesPerKey,
                int64_t now_ms = 0, bool* changed = nullptr, uint64_t* evicted_out = nullptr);
  RlErr DeleteRule(std::string_view name);
  RlErr Reset(std::string_view rule_name, int64_t now_ms, bool* changed = nullptr);

  // Two-phase atomic acquire across one or more rules.
  // If dry_run is true (RL.PEEK), evaluates without mutating state.
  RlErr Acquire(const std::vector<RuleCost>& costs, std::string_view lease_id, int64_t lease_ttl_ms, int64_t now_ms,
                bool dry_run, const LimiterLimits& limits, AcquireResult* out);

  // Single-rule GCRA fast path (RL.THROTTLE). Auto-configures rule "default".
  RlErr Throttle(int64_t limit, int64_t period_ms, int64_t burst, int64_t cost, int64_t now_ms, RuleEvalResult* out,
                 uint32_t max_rules = kDefaultMaxRulesPerKey, bool* changed = nullptr, uint64_t* evicted_out = nullptr);

  // Two-phase settlement: releases lease and adjusts rule quotas by ACTUAL or ADJUST.
  RlErr Settle(std::string_view lease_id, SettleMode mode, const std::vector<SettleItem>& items, int64_t now_ms,
               SettleResult* out);

  // Release an active lease and optionally refund outstanding non-concurrency costs.
  RlErr Release(std::string_view lease_id, bool refund_all, int64_t now_ms, SettleResult* out);

  // Extend an active lease's TTL to now_ms + new_ttl_ms.
  RlErr Renew(std::string_view lease_id, int64_t new_ttl_ms, int64_t now_ms, int64_t* new_expire_ms,
              uint64_t* evicted_out = nullptr, bool* changed = nullptr);

  // Evict all leases with expire_ms <= now_ms. Returns number of evicted leases.
  uint64_t EvictExpiredLeases(int64_t now_ms);

  // Read-only inspection of all rules at now_ms.
  std::vector<RuleInfo> Inspect(int64_t now_ms) const;

  // Accessors for codec / testing / module callbacks.
  const RmVector<Rule>& Rules() const { return rules_; }
  const LeaseMap& Leases() const { return leases_; }
  uint64_t NextLeaseSeq() const { return next_lease_seq_; }
  size_t RuleCount() const { return rules_.size(); }
  size_t ActiveLeaseCount() const { return leases_.size(); }
  size_t ActiveLeaseCountAt(int64_t now_ms) const;
  size_t MemoryUsage() const;

  // Used by codec decoder to restore exact persisted state.
  void Clear();
  RlErr RestoreState(std::vector<Rule> rules, std::vector<LeaseRecord> leases, uint64_t next_seq);

  QuotaLimiter* Clone() const;
  void Defrag(DefragAllocFn fn, void* ctx) noexcept;

 private:
  using ExpiryEntry = RateLimitExpiryEntry;

  int FindRuleIndex(std::string_view name) const;
  uint64_t AllocateLeaseSeq();
  void RebuildExpiryHeap();
  bool RemoveReservations(std::string_view name);
  RlErr PrepareUpdate(Rule* rule, const RuleConfig& cfg, int64_t now_ms) const;
  void IndexLease(const LeaseRecord& lease, int direction);
  void RebuildLeaseIndexes();
  void ReadConcurrency(Rule& rule, int64_t now_ms, int64_t cost, int64_t& ready, int64_t& latest) const;

  static RlErr EvaluateRule(const Rule& rule, int64_t cost, int64_t now_ms, int64_t ready_conc_exp,
                           int64_t latest_conc_exp, RuleEvalResult* eval_out, RuleState* next_state);
  static int64_t ApplyQuotaDelta(Rule* rule, int64_t delta, int64_t now_ms, int64_t acquired_ms,
                                 int64_t reserved, int64_t* remaining_out);

  struct ExpiryHeap : std::priority_queue<ExpiryEntry, RmVector<ExpiryEntry>, std::greater<ExpiryEntry>> {
    size_t id_bytes = 0;
    void Push(ExpiryEntry entry);
    void Pop();
    size_t Bytes() const { return c.HeapBytes() + id_bytes; }
    void Defrag(DefragAllocFn fn, void* ctx) noexcept { c.Defrag(fn, ctx); }
  };
  using Expiries = DefragBTreeMap<int64_t, __int128, std::less<>>;
  using SlotExpiries = DefragBTreeMap<RmString, Expiries, std::less<>>;
  Expiries lease_expiries_;
  SlotExpiries slot_expiries_;
  size_t lease_bytes_ = 0;
  RmVector<Rule> rules_;
  LeaseMap leases_;
  ExpiryHeap expiry_heap_;
  uint64_t next_lease_seq_ = 1;
};

}  // namespace gemini_ratelimit

GEMINI_TRIVIALLY_RELOCATABLE(::gemini_ratelimit::RateLimitExpiryEntry);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_ratelimit::QuotaLimiter);
