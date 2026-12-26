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
  ~QuotaLimiter();

  QuotaLimiter(const QuotaLimiter& other);
  QuotaLimiter& operator=(const QuotaLimiter& other);
  QuotaLimiter(QuotaLimiter&& other) noexcept;
  QuotaLimiter& operator=(QuotaLimiter&& other) noexcept;

  static RlErr ValidateRuleConfig(const RuleConfig& cfg);

  void ReserveRules(size_t n) { rules_.reserve_exact(n); }

  RlErr SetRule(const RuleConfig& cfg, uint32_t max_rules = kDefaultMaxRulesPerKey, int64_t now_ms = 0,
                bool* changed = nullptr, uint64_t* evicted_out = nullptr);
  RlErr DeleteRule(std::string_view name);
  RlErr Reset(std::string_view rule_name, int64_t now_ms, bool* changed = nullptr);

  // Two-phase atomic acquire across one or more rules.
  // If dry_run is true (RL.PEEK), evaluates without mutating state.
  RlErr Acquire(const RuleCostView* costs, size_t num_costs, std::string_view lease_id, int64_t lease_ttl_ms,
                int64_t now_ms, bool dry_run, const LimiterLimits& limits, AcquireResult* out);
  RlErr Acquire(const std::vector<RuleCost>& costs, std::string_view lease_id, int64_t lease_ttl_ms, int64_t now_ms,
                bool dry_run, const LimiterLimits& limits, AcquireResult* out);

  // Single-rule GCRA fast path (RL.THROTTLE). Auto-configures rule "default".
  RlErr Throttle(int64_t limit, int64_t period_ms, int64_t burst, int64_t cost, int64_t now_ms, RuleEvalResult* out,
                 uint32_t max_rules = kDefaultMaxRulesPerKey, bool* changed = nullptr, uint64_t* evicted_out = nullptr);

  // Two-phase settlement: releases lease and adjusts rule quotas by ACTUAL or ADJUST.
  RlErr Settle(std::string_view lease_id, SettleMode mode, const SettleItemView* items, size_t num_items,
               int64_t now_ms, SettleResult* out);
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
  const CompactVec<Rule>& Rules() const { return rules_; }
  const LeaseRecord* FindLease(std::string_view lease_id) const;
  template <typename Fn>
  void ForEachLease(Fn&& fn) const {
    if (!indexed_) {
      for (const auto& rec : small_leases_) fn(rec);
    } else {
      for (const auto& [id, rec] : indexed_->leases) {
        (void)id;
        fn(rec);
      }
    }
  }
  bool IsIndexedLeases() const { return indexed_ != nullptr; }
  uint64_t NextLeaseSeq() const { return next_lease_seq_; }
  size_t RuleCount() const { return rules_.size(); }
  size_t ActiveLeaseCount() const { return indexed_ ? indexed_->leases.size() : small_leases_.size(); }
  size_t ActiveLeaseCountAt(int64_t now_ms) const;
  size_t MemoryUsage() const;

  // Used by codec decoder to restore exact persisted state.
  void Clear();
  RlErr RestoreState(std::vector<Rule> rules, std::vector<LeaseRecord> leases, uint64_t next_seq);

  QuotaLimiter* Clone() const;
  void Defrag(DefragAllocFn fn, void* ctx) noexcept;

 private:
  using ExpiryEntry = RateLimitExpiryEntry;
  __extension__ using Int128 = __int128;

  struct ExpiryHeap : std::priority_queue<ExpiryEntry, RmVector<ExpiryEntry>, std::greater<ExpiryEntry>> {
    size_t id_bytes = 0;
    void Push(ExpiryEntry entry);
    void Pop();
    size_t Bytes() const { return c.HeapBytes() + id_bytes; }
    void Defrag(DefragAllocFn fn, void* ctx) noexcept { c.Defrag(fn, ctx); }
  };

  using Expiries = DefragBTreeMap<int64_t, Int128, std::less<>>;
  using SlotExpiries = DefragBTreeMap<RmString, Expiries, std::less<>>;

  struct IndexedLeases {
    LeaseMap leases;
    Expiries lease_expiries;
    SlotExpiries slot_expiries;
    ExpiryHeap expiry_heap;
    size_t lease_bytes = 0;

    void Defrag(DefragAllocFn fn, void* ctx) noexcept {
      lease_expiries.Defrag(fn, ctx);
      slot_expiries.Defrag(fn, ctx);
      leases.Defrag(fn, ctx);
      expiry_heap.Defrag(fn, ctx);
    }
  };

  struct LeasePosition {
    int small_idx = -1;
    LeaseMap::iterator map_it;
  };
  const LeaseRecord* LookupActiveLease(std::string_view lease_id, int64_t now_ms, LeasePosition& pos,
                                       SettleResult* out);
  LeaseRecord TakeLease(LeasePosition pos, int64_t now_ms, SettleResult* out);
  void InsertLease(LeaseRecord&& rec);
  RlErr CheckAcquire(const RuleCostView* costs, size_t num_costs, std::string_view lease_id, int64_t lease_ttl_ms,
                     int64_t now_ms, bool dry_run, const LimiterLimits& limits, int* indices, int64_t& ttl) const;
  RlErr EvaluateCosts(const RuleCostView* costs, size_t num_costs, const int* indices, int64_t now_ms,
                      RuleState* next_states, AcquireResult* out) const;
  int FindRuleIndex(std::string_view name) const;
  int FindSmallLeaseIndex(std::string_view lease_id) const;
  bool HasActiveReservation(std::string_view rule_name, int64_t now_ms) const;
  uint64_t AllocateLeaseSeq();
  void DestroyIndexed() noexcept;
  void PromoteToIndexed();
  void DemoteIfEmpty() noexcept;
  void RebuildExpiryHeap();
  bool RemoveReservations(std::string_view name);
  RlErr PrepareUpdate(Rule* rule, const RuleConfig& cfg, int64_t now_ms) const;
  void IndexLease(const LeaseRecord& lease, int direction);
  void RebuildLeaseIndexes();
  int64_t ReadConcurrency(const Rule& rule, int64_t now_ms, int64_t cost, int64_t& ready, int64_t& latest) const;

  static RlErr EvaluateRule(const Rule& rule, int64_t cost, int64_t now_ms, int64_t active_slots,
                            int64_t ready_conc_exp, int64_t latest_conc_exp, RuleEvalResult* eval_out,
                            RuleState* next_state);
  static int64_t ApplyQuotaDelta(Rule* rule, int64_t delta, int64_t now_ms, int64_t acquired_ms, int64_t reserved,
                                 int64_t* remaining_out, int64_t* debt_out = nullptr);

  CompactVec<Rule> rules_;
  CompactVec<LeaseRecord> small_leases_;
  IndexedLeases* indexed_ = nullptr;
  uint64_t next_lease_seq_ = 1;
};

}  // namespace gemini_ratelimit

GEMINI_TRIVIALLY_RELOCATABLE(::gemini_ratelimit::RateLimitExpiryEntry);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_ratelimit::QuotaLimiter);
