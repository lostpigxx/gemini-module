#include "rl_engine.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <new>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

#include "gemini_alloc.h"
#include "gemini_str.h"

namespace gemini_ratelimit {

namespace {

__extension__ using Int128 = __int128;
__extension__ using UInt128 = unsigned __int128;

constexpr size_t kStackRuleBuf = 16;

int64_t CeilDiv128(Int128 num, Int128 den) {
  if (num <= 0 || den <= 0) return 0;
  Int128 q = num / den + (num % den != 0);
  if (q > std::numeric_limits<int64_t>::max()) {
    return std::numeric_limits<int64_t>::max();
  }
  return static_cast<int64_t>(q);
}

int64_t ClampI64(Int128 v) {
  if (v > std::numeric_limits<int64_t>::max()) return std::numeric_limits<int64_t>::max();
  if (v < std::numeric_limits<int64_t>::min()) return std::numeric_limits<int64_t>::min();
  return static_cast<int64_t>(v);
}

// Keep absolute times in units of 1/limit microseconds. Each absolute
// timestamp and each charge fit in 126 bits, so their sum fits in int128.
struct GcraClock {
  const int64_t limit;
  const Int128 interval;
  const Int128 now;
  const Int128 base;
  const Int128 deadline;

  GcraClock(const Rule& rule, int64_t now_ms)
      : limit(rule.config.limit),
        interval(static_cast<Int128>(rule.config.period_ms) * 1000),
        now(static_cast<Int128>(ClampI64(static_cast<Int128>(now_ms) * 1000)) * limit),
        base(rule.state.initialized
                 ? std::max(now, static_cast<Int128>(rule.state.tat_us) * limit - rule.state.tat_credit)
                 : now),
        deadline(now + rule.config.burst * interval) {}

  int64_t Delay(Int128 end, Int128 start) const {
    if (end <= start) return 0;
    const auto diff = static_cast<UInt128>(end) - static_cast<UInt128>(start);
    const auto scale = static_cast<UInt128>(limit) * 1000;
    return ClampI64(static_cast<Int128>(diff / scale + (diff % scale != 0)));
  }

  void Store(Int128 tat, RuleState* state) const {
    tat = std::clamp(tat, now, static_cast<Int128>(std::numeric_limits<int64_t>::max()) * limit);
    // All fixed-period advances are whole ticks. The sub-tick credit
    // survives until the previous debt has fully elapsed or been refunded.
    if (base == now || tat == now) state->fractional_credit = {};
    state->tat_us = static_cast<int64_t>(tat / limit + (tat % limit > 0));
    state->tat_credit = static_cast<int64_t>(static_cast<Int128>(state->tat_us) * limit - tat);
    state->initialized = true;
  }
};

bool FitsMicros(int64_t ms) {
  return ms >= std::numeric_limits<int64_t>::min() / 1000 && ms <= std::numeric_limits<int64_t>::max() / 1000;
}

// Convert (whole + n/d) * to / from exactly, where whole < from.
// Split the integral product before incorporating d. Each remaining
// product uses two nonnegative int64 values, and their sum fits in int128.
bool ConvertCredit(int64_t from, int64_t to, int64_t& whole, FractionalCredit& credit) {
  if (from == to) return true;
  const Int128 product = static_cast<Int128>(whole) * to;
  const Int128 d = credit.denominator ? credit.denominator : 1;
  const Int128 tail = product % from * d + static_cast<Int128>(credit.numerator) * to;
  const Int128 denominator = from * d;
  const Int128 numerator = tail % denominator;
  FractionalCredit result;
  if (numerator != 0) {
    // std::gcd need not support __int128 in strict C++20 mode.
    auto divisor = denominator;
    auto remainder = numerator;
    while (remainder != 0) {
      const auto next = divisor % remainder;
      divisor = remainder;
      remainder = next;
    }
    if (denominator / divisor > std::numeric_limits<int64_t>::max()) return false;
    result = {static_cast<int64_t>(numerator / divisor), static_cast<int64_t>(denominator / divisor)};
  }
  whole = static_cast<int64_t>(product / from + tail / denominator);
  credit = result;
  return true;
}

RlErr RepriceGcra(Rule* rule, const RuleConfig& cfg, int64_t now_ms) {
  if (!FitsMicros(now_ms)) return RlErr::kOverflow;
  const GcraClock old(*rule, now_ms);
  const GcraClock next(Rule{cfg, {}}, now_ms);
  const auto outstanding = old.base - old.now;
  if (outstanding == 0) {
    next.Store(next.now, &rule->state);
    return RlErr::kOk;
  }

  // Split into whole requests and a final (possibly full) request.
  // Scale the unused part of that last request, including sub-tick credit.
  const auto units = (outstanding - 1) / old.interval;
  int64_t unused = static_cast<int64_t>(old.interval - 1 - (outstanding - 1) % old.interval);
  auto credit = rule->state.fractional_credit;
  if (!ConvertCredit(static_cast<int64_t>(old.interval), static_cast<int64_t>(next.interval), unused, credit)) {
    return RlErr::kOverflow;
  }
  const auto tail = next.interval - unused;
  const auto room = static_cast<Int128>(std::numeric_limits<int64_t>::max()) * cfg.limit - next.now;
  if (tail > room || units > (room - tail) / next.interval) return RlErr::kOverflow;
  next.Store(next.now + units * next.interval + tail, &rule->state);
  rule->state.fractional_credit = credit;
  return RlErr::kOk;
}

int64_t SaturatingAddI64(int64_t a, int64_t b) {
  return ClampI64(static_cast<Int128>(a) + static_cast<Int128>(b));
}

bool IsReservedRuleName(std::string_view name) {
  static constexpr std::string_view kReserved[] = {
      "NOW", "LEASE", "TTL", "COST", "RULE", "ACTUAL", "ADJUST", "REFUND_ALL",
  };
  for (auto kw : kReserved) {
    if (gemini::EqIgnoreCase(name, kw)) return true;
  }
  return false;
}

int64_t AlignWindow(int64_t now_ms, int64_t period_ms) {
  Int128 n = now_ms;
  Int128 p = period_ms;
  if (n >= 0) {
    return ClampI64((n / p) * p);
  }
  Int128 q = (n - p + 1) / p;
  return ClampI64(q * p);
}

void RefillTokenBucket(const RuleConfig& cfg, RuleState* state, int64_t now_ms) {
  const int64_t cap = cfg.limit * kTokenScale;
  if (!state->initialized) {
    state->initialized = true;
    state->tokens_scaled = cap;
    state->last_refill_ms = now_ms;
    state->refill_remainder = 0;
    state->fractional_credit = {};
    return;
  }
  if (now_ms <= state->last_refill_ms) return;

  // elapsed <= 2^64-1 and scaled rate <= 9e18. Their product plus
  // one period of carry fits in signed 128 bits even across time zero.
  const auto elapsed = static_cast<Int128>(now_ms) - state->last_refill_ms;
  const auto numerator = elapsed * cfg.refill_rate * kTokenScale + state->refill_remainder;
  const auto balance = state->tokens_scaled + numerator / cfg.period_ms;
  state->tokens_scaled = static_cast<int64_t>(std::min<Int128>(cap, balance));
  state->refill_remainder = balance >= cap ? 0 : static_cast<int64_t>(numerator % cfg.period_ms);
  if (balance >= cap) state->fractional_credit = {};
  state->last_refill_ms = now_ms;
}

void AdvanceSlidingWindow(const RuleConfig& cfg, const RuleState& st, int64_t now_ms, int64_t* win_start,
                          int64_t* prev_cnt, int64_t* curr_cnt) {
  int64_t win = AlignWindow(now_ms, cfg.period_ms);
  if (!st.initialized) {
    *win_start = win;
    *prev_cnt = 0;
    *curr_cnt = 0;
    return;
  }
  Int128 diff = static_cast<Int128>(win) - static_cast<Int128>(st.window_start_ms);
  if (diff <= 0) {
    *win_start = st.window_start_ms;
    *prev_cnt = st.prev_count;
    *curr_cnt = st.curr_count;
  } else if (diff == cfg.period_ms) {
    *win_start = win;
    *prev_cnt = st.curr_count;
    *curr_cnt = 0;
  } else {
    *win_start = win;
    *prev_cnt = 0;
    *curr_cnt = 0;
  }
}

size_t HeapBytes(const RmString& s) {
  return s.HeapBytes();
}

}  // namespace

QuotaLimiter::~QuotaLimiter() {
  DestroyIndexed();
}

QuotaLimiter::QuotaLimiter(const QuotaLimiter& other)
    : rules_(other.rules_), small_leases_(other.small_leases_), next_lease_seq_(other.next_lease_seq_) {
  if (other.indexed_) {
    void* raw = RMAlloc(sizeof(IndexedLeases));
    if (!raw) std::abort();
    indexed_ = new (raw) IndexedLeases(*other.indexed_);
  }
}

QuotaLimiter& QuotaLimiter::operator=(const QuotaLimiter& other) {
  if (this == &other) return *this;
  rules_ = other.rules_;
  small_leases_ = other.small_leases_;
  next_lease_seq_ = other.next_lease_seq_;
  if (other.indexed_) {
    if (indexed_) {
      *indexed_ = *other.indexed_;
    } else {
      void* raw = RMAlloc(sizeof(IndexedLeases));
      if (!raw) std::abort();
      indexed_ = new (raw) IndexedLeases(*other.indexed_);
    }
  } else {
    DestroyIndexed();
  }
  return *this;
}

QuotaLimiter::QuotaLimiter(QuotaLimiter&& other) noexcept
    : rules_(std::move(other.rules_)),
      small_leases_(std::move(other.small_leases_)),
      indexed_(other.indexed_),
      next_lease_seq_(other.next_lease_seq_) {
  other.indexed_ = nullptr;
  other.next_lease_seq_ = 1;
}

QuotaLimiter& QuotaLimiter::operator=(QuotaLimiter&& other) noexcept {
  if (this != &other) {
    DestroyIndexed();
    rules_ = std::move(other.rules_);
    small_leases_ = std::move(other.small_leases_);
    indexed_ = other.indexed_;
    next_lease_seq_ = other.next_lease_seq_;
    other.indexed_ = nullptr;
    other.next_lease_seq_ = 1;
  }
  return *this;
}

void QuotaLimiter::DestroyIndexed() noexcept {
  if (indexed_) {
    indexed_->~IndexedLeases();
    RMFree(indexed_);
    indexed_ = nullptr;
  }
}

void QuotaLimiter::PromoteToIndexed() {
  if (indexed_) return;
  void* raw = RMAlloc(sizeof(IndexedLeases));
  if (!raw) std::abort();
  indexed_ = new (raw) IndexedLeases();
  indexed_->leases.reserve(small_leases_.size() + 1);
  for (auto& rec : small_leases_) {
    indexed_->expiry_heap.Push(ExpiryEntry{rec.expire_ms, rec.seq, rec.lease_id});
    IndexLease(rec, 1);
    RmString key = rec.lease_id;
    indexed_->leases.emplace(std::move(key), std::move(rec));
  }
  small_leases_.clear();
  small_leases_.shrink_to_fit();
}

void QuotaLimiter::DemoteIfEmpty() noexcept {
  if (indexed_ && indexed_->leases.empty()) {
    DestroyIndexed();
  }
}

RlErr QuotaLimiter::ValidateRuleConfig(const RuleConfig& cfg) {
  if (cfg.name.empty() || cfg.name.size() > kMaxRuleNameLen || IsReservedRuleName(cfg.name)) {
    return RlErr::kInvalidArg;
  }
  switch (cfg.type) {
    case RuleType::kGcra:
      if (cfg.limit <= 0 || cfg.period_ms <= 0 || cfg.period_ms > kMaxGcraPeriodMs || cfg.burst <= 0) {
        return RlErr::kInvalidArg;
      }
      return RlErr::kOk;
    case RuleType::kTokenBucket:
      if (cfg.limit <= 0 || cfg.limit > kMaxTokenBucketValue || cfg.refill_rate <= 0 ||
          cfg.refill_rate > kMaxTokenBucketValue || cfg.period_ms <= 0 || cfg.max_debt < 0 ||
          cfg.max_debt > kMaxTokenBucketValue) {
        return RlErr::kInvalidArg;
      }
      return RlErr::kOk;
    case RuleType::kSlidingWindow:
      if (cfg.limit <= 0 || cfg.period_ms <= 0) return RlErr::kInvalidArg;
      return RlErr::kOk;
    case RuleType::kConcurrency:
      if (cfg.limit <= 0 || cfg.default_ttl_ms <= 0) return RlErr::kInvalidArg;
      return RlErr::kOk;
  }
  return RlErr::kInvalidArg;
}

int QuotaLimiter::FindRuleIndex(std::string_view name) const {
  for (size_t i = 0; i < rules_.size(); ++i) {
    if (rules_[i].config.name == name) return static_cast<int>(i);
  }
  return -1;
}

int QuotaLimiter::FindSmallLeaseIndex(std::string_view lease_id) const {
  for (size_t i = 0; i < small_leases_.size(); ++i) {
    if (small_leases_[i].lease_id == lease_id) return static_cast<int>(i);
  }
  return -1;
}

const LeaseRecord* QuotaLimiter::FindLease(std::string_view lease_id) const {
  if (!indexed_) {
    int idx = FindSmallLeaseIndex(lease_id);
    return idx >= 0 ? &small_leases_[static_cast<size_t>(idx)] : nullptr;
  }
  auto it = indexed_->leases.find(lease_id);
  return it == indexed_->leases.end() ? nullptr : &it->second;
}

bool QuotaLimiter::HasActiveReservation(std::string_view rule_name, int64_t now_ms) const {
  if (!indexed_) {
    for (const auto& lease : small_leases_) {
      if (lease.expire_ms <= now_ms) continue;
      for (const auto& entry : lease.entries) {
        if (entry.rule_name == rule_name && entry.reserved_cost > 0) return true;
      }
    }
    return false;
  }
  for (const auto& [id, lease] : indexed_->leases) {
    (void)id;
    if (lease.expire_ms <= now_ms) continue;
    for (const auto& entry : lease.entries) {
      if (entry.rule_name == rule_name && entry.reserved_cost > 0) return true;
    }
  }
  return false;
}

RlErr QuotaLimiter::PrepareUpdate(Rule* rule, const RuleConfig& cfg, int64_t now_ms) const {
  const auto& old = rule->config;
  auto& state = rule->state;
  if (old.type != cfg.type) {
    state = {};
  } else if (state.initialized) {
    const bool new_window = cfg.type == RuleType::kSlidingWindow && old.period_ms != cfg.period_ms;
    const bool new_rate = (cfg.type == RuleType::kTokenBucket &&
                           (cfg.refill_rate != old.refill_rate || cfg.period_ms != old.period_ms)) ||
                          (cfg.type == RuleType::kGcra && (cfg.limit != old.limit || cfg.period_ms != old.period_ms));
    if (new_rate || new_window) {
      if (HasActiveReservation(cfg.name, now_ms)) return RlErr::kActiveReservation;
      if (new_window) {
        int64_t start, prev, curr;
        AdvanceSlidingWindow(old, state, now_ms, &start, &prev, &curr);
        if (prev || curr) return RlErr::kActiveReservation;
        state = {};
      } else if (cfg.type == RuleType::kGcra) {
        auto err = RepriceGcra(rule, cfg, now_ms);
        if (err != RlErr::kOk) return err;
      }
    }
    if (cfg.type == RuleType::kTokenBucket) {
      RefillTokenBucket(old, &state, now_ms);
      const auto cap = cfg.limit * kTokenScale;
      const auto floor = -cfg.max_debt * kTokenScale;
      if (state.tokens_scaled >= cap || state.tokens_scaled < floor) {
        state.refill_remainder = 0;
        state.fractional_credit = {};
      } else if (!ConvertCredit(old.period_ms, cfg.period_ms, state.refill_remainder, state.fractional_credit)) {
        return RlErr::kOverflow;
      }
      state.tokens_scaled = std::clamp(state.tokens_scaled, floor, cap);
    }
  }
  rule->config = cfg;
  return RlErr::kOk;
}

RlErr QuotaLimiter::SetRule(const RuleConfig& cfg, uint32_t max_rules, int64_t now_ms, bool* changed,
                            uint64_t* evicted_out) {
  if (evicted_out) *evicted_out = 0;
  if (changed) *changed = false;
  RlErr err = ValidateRuleConfig(cfg);
  if (err != RlErr::kOk) return err;

  int idx = FindRuleIndex(cfg.name);
  if (idx >= 0) {
    Rule& existing = rules_[static_cast<size_t>(idx)];
    if (existing.config == cfg) return RlErr::kOk;
    Rule updated = existing;
    err = PrepareUpdate(&updated, cfg, now_ms);
    if (err != RlErr::kOk) return err;
    const auto evicted = EvictExpiredLeases(now_ms);
    if (evicted_out) *evicted_out = evicted;
    if (existing.config.type == RuleType::kConcurrency && cfg.type == RuleType::kConcurrency) {
      updated.state.active_slots = existing.state.active_slots;
    }
    if (existing.config.type != cfg.type) RemoveReservations(cfg.name);
    existing = std::move(updated);
  } else {
    if (rules_.size() >= max_rules) return RlErr::kTooManyRules;
    rules_.push_back(Rule{cfg, {}});
  }
  if (changed) *changed = true;
  return RlErr::kOk;
}

bool QuotaLimiter::RemoveReservations(std::string_view name) {
  bool removed = false;
  if (!indexed_) {
    size_t i = 0;
    while (i < small_leases_.size()) {
      auto& entries = small_leases_[i].entries;
      if (EraseIf(entries, [name](const LeaseRuleEntry& e) { return e.rule_name == name; })) {
        removed = true;
        if (!entries.empty() && entries.size() < entries.capacity()) {
          entries.shrink_to_fit();
        }
      }
      if (entries.empty()) {
        if (i + 1 < small_leases_.size()) {
          small_leases_[i] = std::move(small_leases_.back());
        }
        small_leases_.pop_back();
      } else {
        ++i;
      }
    }
    if (small_leases_.empty() && small_leases_.capacity() > 1) {
      small_leases_.shrink_to_fit();
    }
    return removed;
  }

  for (auto it = indexed_->leases.begin(); it != indexed_->leases.end();) {
    auto& entries = it->second.entries;
    if (EraseIf(entries, [name](const LeaseRuleEntry& e) { return e.rule_name == name; })) {
      removed = true;
      if (!entries.empty() && entries.size() < entries.capacity()) {
        entries.shrink_to_fit();
      }
    }
    if (entries.empty()) {
      it = indexed_->leases.erase(it);
    } else {
      ++it;
    }
  }
  if (removed) {
    if (indexed_->leases.empty()) {
      DemoteIfEmpty();
    } else {
      RebuildLeaseIndexes();
      RebuildExpiryHeap();
    }
  }
  return removed;
}

RlErr QuotaLimiter::DeleteRule(std::string_view name) {
  int idx = FindRuleIndex(name);
  if (idx < 0) return RlErr::kRuleNotFound;
  RemoveReservations(name);
  rules_.erase(rules_.begin() + idx);
  rules_.shrink_to_fit();
  return RlErr::kOk;
}

RlErr QuotaLimiter::Reset(std::string_view rule_name, int64_t /*now_ms*/, bool* changed) {
  if (changed) *changed = false;
  if (rule_name.empty()) {
    if (changed) *changed = ActiveLeaseCount() > 0;
    for (auto& r : rules_) {
      if (changed && r.state != RuleState{}) *changed = true;
      r.state = RuleState{};
    }
    small_leases_.clear();
    small_leases_.shrink_to_fit();
    DestroyIndexed();
    return RlErr::kOk;
  }

  int idx = FindRuleIndex(rule_name);
  if (idx < 0) return RlErr::kRuleNotFound;
  auto& state = rules_[static_cast<size_t>(idx)].state;
  if (changed) *changed = state != RuleState{};
  state = {};
  if (RemoveReservations(rule_name) && changed) *changed = true;
  return RlErr::kOk;
}

uint64_t QuotaLimiter::EvictExpiredLeases(int64_t now_ms) {
  uint64_t evicted = 0;
  if (!indexed_) {
    size_t i = 0;
    while (i < small_leases_.size()) {
      if (small_leases_[i].expire_ms <= now_ms) {
        for (const auto& entry : small_leases_[i].entries) {
          if (!entry.is_concurrency) continue;
          int idx = FindRuleIndex(entry.rule_name);
          if (idx >= 0) {
            Rule& r = rules_[static_cast<size_t>(idx)];
            r.state.active_slots = std::max<int64_t>(0, r.state.active_slots - entry.reserved_cost);
          }
        }
        if (i + 1 < small_leases_.size()) {
          small_leases_[i] = std::move(small_leases_.back());
        }
        small_leases_.pop_back();
        ++evicted;
      } else {
        ++i;
      }
    }
    if (evicted > 0 && small_leases_.empty() && small_leases_.capacity() > 1) {
      small_leases_.shrink_to_fit();
    }
    return evicted;
  }

  auto& heap = indexed_->expiry_heap;
  auto& leases = indexed_->leases;
  while (!heap.empty() && heap.top().expire_ms <= now_ms) {
    ExpiryEntry top = heap.top();
    heap.Pop();

    auto it = leases.find(top.lease_id);
    if (it == leases.end()) continue;
    if (it->second.seq != top.seq || it->second.expire_ms > now_ms) continue;

    for (const auto& entry : it->second.entries) {
      if (!entry.is_concurrency) continue;
      int idx = FindRuleIndex(entry.rule_name);
      if (idx >= 0) {
        Rule& r = rules_[static_cast<size_t>(idx)];
        r.state.active_slots = std::max<int64_t>(0, r.state.active_slots - entry.reserved_cost);
      }
    }
    IndexLease(it->second, -1);
    leases.erase(it);
    ++evicted;
  }
  if (leases.empty()) {
    DemoteIfEmpty();
  }
  return evicted;
}

void QuotaLimiter::ExpiryHeap::Push(ExpiryEntry entry) {
  id_bytes += HeapBytes(entry.lease_id);
  push(std::move(entry));
}

void QuotaLimiter::ExpiryHeap::Pop() {
  id_bytes -= HeapBytes(top().lease_id);
  pop();
}

// Group equal deadlines together. Read-only commands can skip all live
// leases without evicting anything or changing the replication digest.
void QuotaLimiter::IndexLease(const LeaseRecord& rec, int direction) {
  auto update = [&](Expiries& index, int64_t amount) {
    auto it = index.try_emplace(rec.expire_ms, 0).first;
    it->second += static_cast<Int128>(direction) * amount;
    if (it->second == 0) index.erase(it);
  };
  update(indexed_->lease_expiries, 1);
  size_t bytes = 2 * HeapBytes(rec.lease_id) + rec.entries.HeapBytes();
  for (const auto& entry : rec.entries) {
    bytes += HeapBytes(entry.rule_name);
    if (!entry.is_concurrency || !entry.reserved_cost) continue;
    auto it = indexed_->slot_expiries.try_emplace(entry.rule_name).first;
    update(it->second, entry.reserved_cost);
    if (it->second.empty()) indexed_->slot_expiries.erase(it);
  }
  if (direction > 0)
    indexed_->lease_bytes += bytes;
  else
    indexed_->lease_bytes -= bytes;
}

void QuotaLimiter::RebuildLeaseIndexes() {
  if (!indexed_) return;
  indexed_->lease_bytes = 0;
  indexed_->slot_expiries.clear();
  indexed_->lease_expiries.clear();
  for (const auto& [id, rec] : indexed_->leases) {
    (void)id;
    IndexLease(rec, 1);
  }
}

size_t QuotaLimiter::ActiveLeaseCountAt(int64_t now_ms) const {
  if (!indexed_) {
    size_t active = 0;
    for (const auto& rec : small_leases_) {
      if (rec.expire_ms > now_ms) ++active;
    }
    return active;
  }
  if (indexed_->lease_expiries.empty() || indexed_->lease_expiries.rbegin()->first <= now_ms) return 0;
  size_t active = indexed_->leases.size();
  for (const auto& [expiry, count] : indexed_->lease_expiries) {
    if (expiry > now_ms) break;
    active -= static_cast<size_t>(count);
  }
  return active;
}

int64_t QuotaLimiter::ReadConcurrency(const Rule& rule, int64_t now_ms, int64_t cost, int64_t& ready,
                                      int64_t& latest) const {
  ready = latest = now_ms;
  if (rule.config.type != RuleType::kConcurrency) return 0;

  int64_t active = rule.state.active_slots;
  if (!indexed_) {
    struct SlotExp {
      int64_t expire_ms;
      int64_t slots;
    };
    SlotExp live[kSmallLeaseCap];
    size_t live_n = 0;
    for (const auto& rec : small_leases_) {
      for (const auto& entry : rec.entries) {
        if (!entry.is_concurrency || !entry.reserved_cost || entry.rule_name != rule.config.name) continue;
        if (rec.expire_ms <= now_ms) {
          active = std::max<int64_t>(0, ClampI64(static_cast<Int128>(active) - entry.reserved_cost));
        } else {
          live[live_n++] = SlotExp{rec.expire_ms, entry.reserved_cost};
          if (rec.expire_ms > latest) latest = rec.expire_ms;
        }
        break;
      }
    }
    if (live_n == 0) return 0;

    // Insertion sort on <= kSmallLeaseCap elements.
    for (size_t i = 1; i < live_n; ++i) {
      SlotExp key = live[i];
      size_t j = i;
      while (j > 0 && live[j - 1].expire_ms > key.expire_ms) {
        live[j] = live[j - 1];
        --j;
      }
      live[j] = key;
    }

    auto missing = static_cast<Int128>(active) + cost - rule.config.limit;
    for (size_t i = 0; missing > 0 && i < live_n; ++i) {
      ready = live[i].expire_ms;
      missing -= live[i].slots;
    }
    return active;
  }

  auto index = indexed_->slot_expiries.find(rule.config.name);
  if (index == indexed_->slot_expiries.end()) return active;
  const auto& slots = index->second;
  const auto first = slots.upper_bound(now_ms);
  if (first == slots.end()) return 0;
  latest = slots.rbegin()->first;
  for (auto it = slots.begin(); it != first; ++it) {
    active = std::max<int64_t>(0, ClampI64(active - it->second));
  }
  // When a limit was lowered, include the excess slots already in use.
  auto missing = static_cast<Int128>(active) + cost - rule.config.limit;
  for (auto it = first; missing > 0 && it != slots.end(); ++it) {
    ready = it->first;
    missing -= it->second;
  }
  return active;
}

RlErr QuotaLimiter::EvaluateRule(const Rule& rule, int64_t cost, int64_t now_ms, int64_t active_slots,
                                 int64_t ready_conc_exp, int64_t latest_conc_exp, RuleEvalResult* eval_out,
                                 RuleState* next_state) {
  const RuleConfig& cfg = rule.config;
  *next_state = rule.state;
  eval_out->rule_name.assign(cfg.name.data(), cfg.name.size());
  eval_out->limit = (cfg.type == RuleType::kGcra) ? cfg.burst : cfg.limit;
  eval_out->allowed = true;
  eval_out->remaining = 0;
  eval_out->retry_after_ms = 0;
  eval_out->reset_after_ms = 0;

  switch (cfg.type) {
    case RuleType::kGcra: {
      const GcraClock clock(rule, now_ms);
      const auto next = clock.base + cost * clock.interval;
      eval_out->allowed = next <= clock.deadline;
      const auto tat = eval_out->allowed ? next : clock.base;
      eval_out->remaining = tat >= clock.deadline ? 0 : static_cast<int64_t>((clock.deadline - tat) / clock.interval);
      eval_out->retry_after_ms = clock.Delay(next, clock.deadline);
      eval_out->reset_after_ms = clock.Delay(tat, clock.now);
      if (eval_out->allowed) {
        if (cost > 0 &&
            (!FitsMicros(now_ms) || next > static_cast<Int128>(std::numeric_limits<int64_t>::max()) * clock.limit)) {
          return RlErr::kOverflow;
        }
        clock.Store(next, next_state);
      }
      return RlErr::kOk;
    }

    case RuleType::kTokenBucket: {
      RefillTokenBucket(cfg, next_state, now_ms);
      const Int128 cur_scaled = next_state->tokens_scaled;
      const auto carry = next_state->refill_remainder;
      Int128 cap_scaled = static_cast<Int128>(cfg.limit) * kTokenScale;
      Int128 cost_scaled = static_cast<Int128>(cost) * kTokenScale;

      if (cur_scaled >= cost_scaled) {
        Int128 rem_scaled = cur_scaled - cost_scaled;
        eval_out->allowed = true;
        eval_out->remaining = rem_scaled <= 0 ? 0 : static_cast<int64_t>(rem_scaled / kTokenScale);
        eval_out->retry_after_ms = 0;
        eval_out->reset_after_ms = CeilDiv128((cap_scaled - rem_scaled) * cfg.period_ms - carry,
                                              static_cast<Int128>(cfg.refill_rate) * kTokenScale);
        next_state->tokens_scaled = ClampI64(rem_scaled);
      } else {
        eval_out->allowed = false;
        eval_out->remaining = cur_scaled <= 0 ? 0 : static_cast<int64_t>(cur_scaled / kTokenScale);
        Int128 deficit = cost_scaled - cur_scaled;
        // A scaled cost can exceed int64. Check the largest representable
        // delay before multiplying by the period, even in 128-bit arithmetic.
        const Int128 rate = static_cast<Int128>(cfg.refill_rate) * kTokenScale;
        constexpr int64_t max_delay = std::numeric_limits<int64_t>::max();
        eval_out->retry_after_ms = deficit > (rate * max_delay + carry) / cfg.period_ms
                                       ? max_delay
                                       : CeilDiv128(deficit * cfg.period_ms - carry, rate);
        eval_out->reset_after_ms = CeilDiv128((cap_scaled - cur_scaled) * cfg.period_ms - carry,
                                              static_cast<Int128>(cfg.refill_rate) * kTokenScale);
      }
      return RlErr::kOk;
    }

    case RuleType::kSlidingWindow: {
      int64_t win_start = 0;
      int64_t prev_cnt = 0;
      int64_t curr_cnt = 0;
      AdvanceSlidingWindow(cfg, rule.state, now_ms, &win_start, &prev_cnt, &curr_cnt);

      Int128 raw_elapsed = static_cast<Int128>(now_ms) - static_cast<Int128>(win_start);
      int64_t elapsed = static_cast<int64_t>(std::clamp<Int128>(raw_elapsed, 0, cfg.period_ms));
      Int128 prev_weight = cfg.period_ms - elapsed;
      Int128 eff_scaled = static_cast<Int128>(prev_cnt) * prev_weight + static_cast<Int128>(curr_cnt) * cfg.period_ms;
      Int128 limit_scaled = static_cast<Int128>(cfg.limit) * cfg.period_ms;
      Int128 cost_scaled = static_cast<Int128>(cost) * cfg.period_ms;

      // Two window products fit in int128, but a third cost product might not.
      if (eff_scaled <= limit_scaled - cost_scaled) {
        Int128 new_eff = eff_scaled + cost_scaled;
        eval_out->allowed = true;
        eval_out->remaining = static_cast<int64_t>((limit_scaled - new_eff) / cfg.period_ms);
        eval_out->retry_after_ms = 0;
        eval_out->reset_after_ms = (curr_cnt + cost > 0 || prev_cnt > 0) ? (cfg.period_ms - elapsed) : 0;
        next_state->window_start_ms = win_start;
        next_state->prev_count = prev_cnt;
        next_state->curr_count = ClampI64(static_cast<Int128>(curr_cnt) + cost);
        next_state->initialized = true;
      } else {
        eval_out->allowed = false;
        eval_out->remaining =
            eff_scaled >= limit_scaled ? 0 : static_cast<int64_t>((limit_scaled - eff_scaled) / cfg.period_ms);
        Int128 curr_plus_cost = static_cast<Int128>(curr_cnt) + cost;
        if (prev_cnt > 0 && curr_plus_cost <= cfg.limit) {
          Int128 excess = eff_scaled - (limit_scaled - cost_scaled);
          eval_out->retry_after_ms = std::min<int64_t>(cfg.period_ms - elapsed, CeilDiv128(excess, prev_cnt));
        } else if (curr_cnt > 0 && cost <= cfg.limit) {
          // After current window ends, curr_cnt becomes prev_cnt with decaying weight; compute exact time in next win.
          Int128 rem_curr_win = cfg.period_ms - elapsed;
          Int128 next_win_excess = (curr_plus_cost - cfg.limit) * cfg.period_ms;
          eval_out->retry_after_ms =
              SaturatingAddI64(static_cast<int64_t>(rem_curr_win), CeilDiv128(next_win_excess, curr_cnt));
        } else {
          eval_out->retry_after_ms = std::max<int64_t>(1, cfg.period_ms - elapsed);
        }
        eval_out->reset_after_ms = cfg.period_ms - elapsed;
      }
      return RlErr::kOk;
    }

    case RuleType::kConcurrency: {
      if (cost <= cfg.limit && active_slots <= cfg.limit - cost) {
        eval_out->allowed = true;
        eval_out->remaining = cfg.limit - (active_slots + cost);
        eval_out->retry_after_ms = 0;
        eval_out->reset_after_ms = ClampI64(std::max<Int128>(0, static_cast<Int128>(latest_conc_exp) - now_ms));
        next_state->active_slots = active_slots + cost;
        next_state->initialized = true;
      } else {
        eval_out->allowed = false;
        eval_out->remaining = std::max<int64_t>(0, cfg.limit - active_slots);
        eval_out->retry_after_ms = ClampI64(std::max<Int128>(1, static_cast<Int128>(ready_conc_exp) - now_ms));
        eval_out->reset_after_ms = ClampI64(std::max<Int128>(0, static_cast<Int128>(latest_conc_exp) - now_ms));
      }
      return RlErr::kOk;
    }
  }
  return RlErr::kInvalidArg;
}

RlErr QuotaLimiter::Acquire(const std::vector<RuleCost>& costs, std::string_view lease_id, int64_t lease_ttl_ms,
                            int64_t now_ms, bool dry_run, const LimiterLimits& limits, AcquireResult* out) {
  InlineVec<RuleCostView, 8> views;
  views.reserve(costs.size());
  for (const auto& c : costs) {
    views.emplace_back(RuleCostView{c.rule_name, c.cost});
  }
  return Acquire(views.data(), views.size(), lease_id, lease_ttl_ms, now_ms, dry_run, limits, out);
}

RlErr QuotaLimiter::Acquire(const RuleCostView* costs, size_t num_costs, std::string_view lease_id,
                            int64_t lease_ttl_ms, int64_t now_ms, bool dry_run, const LimiterLimits& limits,
                            AcquireResult* out) {
  if (!out || num_costs == 0) return RlErr::kInvalidArg;
  if (lease_id.size() > kMaxLeaseIdLen) return RlErr::kInvalidArg;
  out->Reset();

  int stack_indices[kStackRuleBuf];
  std::vector<int> heap_indices;
  int* indices = stack_indices;
  if (num_costs > kStackRuleBuf) {
    heap_indices.resize(num_costs);
    indices = heap_indices.data();
  }

  bool has_concurrency = false;
  int64_t conc_default_ttl = 0;

  for (size_t i = 0; i < num_costs; ++i) {
    if (costs[i].cost < 0) return RlErr::kInvalidArg;
    int idx = FindRuleIndex(costs[i].rule_name);
    if (idx < 0) return RlErr::kRuleNotFound;
    for (size_t j = 0; j < i; ++j) {
      if (indices[j] == idx) return RlErr::kDuplicateRule;
    }
    indices[i] = idx;
    const Rule& rule = rules_[static_cast<size_t>(idx)];
    if (rule.config.type == RuleType::kConcurrency && costs[i].cost > 0) {
      has_concurrency = true;
      conc_default_ttl = std::max(conc_default_ttl, rule.config.default_ttl_ms);
    }
  }

  if (has_concurrency && lease_id.empty() && !dry_run) {
    return RlErr::kLeaseRequired;
  }
  if (!lease_id.empty() && lease_ttl_ms < 0) {
    return RlErr::kInvalidArg;
  }

  const int64_t ttl =
      lease_ttl_ms > 0 ? lease_ttl_ms : (conc_default_ttl > 0 ? conc_default_ttl : limits.default_lease_ttl_ms);
  if (!dry_run && !lease_id.empty()) {
    if (ttl <= 0) return RlErr::kInvalidArg;
    if (now_ms > std::numeric_limits<int64_t>::max() - ttl) return RlErr::kOverflow;
    const LeaseRecord* existing = FindLease(lease_id);
    if (existing && existing->expire_ms > now_ms) return RlErr::kDuplicateLease;
    if (ActiveLeaseCount() >= limits.max_leases && ActiveLeaseCountAt(now_ms) >= limits.max_leases) {
      return RlErr::kTooManyLeases;
    }
  }

  RuleState stack_states[kStackRuleBuf];
  std::vector<RuleState> heap_states;
  RuleState* next_states = stack_states;
  if (num_costs > kStackRuleBuf) {
    heap_states.resize(num_costs);
    next_states = heap_states.data();
  }

  out->rules.resize(num_costs);
  out->allowed = true;
  out->retry_after_ms = 0;
  out->reset_after_ms = 0;

  for (size_t i = 0; i < num_costs; ++i) {
    const Rule& rule = rules_[static_cast<size_t>(indices[i])];
    int64_t ready_exp = now_ms;
    int64_t latest_exp = now_ms;
    int64_t active_slots = ReadConcurrency(rule, now_ms, costs[i].cost, ready_exp, latest_exp);
    auto err =
        EvaluateRule(rule, costs[i].cost, now_ms, active_slots, ready_exp, latest_exp, &out->rules[i], &next_states[i]);
    if (err != RlErr::kOk) return err;
    if (!out->rules[i].allowed) {
      if (out->allowed) {
        out->allowed = false;
        out->blocking_rule = out->rules[i].rule_name;
      } else if (out->rules[i].retry_after_ms > out->retry_after_ms) {
        out->blocking_rule = out->rules[i].rule_name;
      }
      out->retry_after_ms = std::max(out->retry_after_ms, out->rules[i].retry_after_ms);
    }
    out->reset_after_ms = std::max(out->reset_after_ms, out->rules[i].reset_after_ms);
  }

  if (!out->allowed) {
    // Report actual balances after atomic rejection, retaining individual
    // admission and retry decisions.
    out->reset_after_ms = 0;
    for (size_t i = 0; i < num_costs; ++i) {
      auto& result = out->rules[i];
      if (costs[i].cost > 0) {
        const Rule& current = rules_[static_cast<size_t>(indices[i])];
        int64_t ready = now_ms;
        int64_t latest = now_ms;
        int64_t active_slots = ReadConcurrency(current, now_ms, 0, ready, latest);
        RuleEvalResult info;
        RuleState ignored;
        EvaluateRule(current, 0, now_ms, active_slots, ready, latest, &info, &ignored);
        result.remaining = info.remaining;
        result.reset_after_ms = info.reset_after_ms;
      }
      out->reset_after_ms = std::max(out->reset_after_ms, result.reset_after_ms);
    }
    return RlErr::kOk;
  }
  if (dry_run) return RlErr::kOk;

  out->expired_leases_evicted = EvictExpiredLeases(now_ms);
  out->changed = !lease_id.empty() || out->expired_leases_evicted > 0;
  for (size_t i = 0; i < num_costs; ++i) {
    auto& state = rules_[static_cast<size_t>(indices[i])].state;
    if (state != next_states[i]) out->changed = true;
    state = next_states[i];
  }

  if (!lease_id.empty()) {
    LeaseRecord rec;
    rec.lease_id = lease_id;
    rec.acquired_ms = now_ms;
    rec.expire_ms = now_ms + ttl;
    rec.seq = AllocateLeaseSeq();
    rec.entries.reserve_exact(num_costs);
    for (size_t i = 0; i < num_costs; ++i) {
      const Rule& r = rules_[static_cast<size_t>(indices[i])];
      rec.entries.emplace_back(LeaseRuleEntry{r.config.name, costs[i].cost, r.config.type == RuleType::kConcurrency});
    }
    if (!indexed_) {
      if (small_leases_.size() < kSmallLeaseCap) {
        small_leases_.push_back(std::move(rec));
      } else {
        PromoteToIndexed();
        indexed_->expiry_heap.Push(ExpiryEntry{rec.expire_ms, rec.seq, rec.lease_id});
        IndexLease(rec, 1);
        RmString key = rec.lease_id;
        indexed_->leases.emplace(std::move(key), std::move(rec));
      }
    } else {
      indexed_->expiry_heap.Push(ExpiryEntry{rec.expire_ms, rec.seq, rec.lease_id});
      IndexLease(rec, 1);
      RmString key = rec.lease_id;
      indexed_->leases.emplace(std::move(key), std::move(rec));
    }
    out->lease_id.assign(lease_id.data(), lease_id.size());
    out->lease_ttl_ms = ttl;

    for (size_t i = 0; i < num_costs; ++i) {
      if (costs[i].cost > 0 && rules_[static_cast<size_t>(indices[i])].config.type == RuleType::kConcurrency) {
        out->rules[i].reset_after_ms = std::max(out->rules[i].reset_after_ms, ttl);
        out->reset_after_ms = std::max(out->reset_after_ms, out->rules[i].reset_after_ms);
      }
    }
  }

  return RlErr::kOk;
}

RlErr QuotaLimiter::Throttle(int64_t limit, int64_t period_ms, int64_t burst, int64_t cost, int64_t now_ms,
                             RuleEvalResult* out, uint32_t max_rules, bool* changed, uint64_t* evicted_out) {
  if (evicted_out) *evicted_out = 0;
  if (changed) *changed = false;
  if (!out || limit <= 0 || period_ms <= 0 || period_ms > kMaxGcraPeriodMs || burst <= 0 || cost < 0) {
    return RlErr::kInvalidArg;
  }

  int idx = FindRuleIndex("default");
  if (idx < 0 && rules_.size() >= max_rules) {
    return RlErr::kTooManyRules;
  }

  // Fast path: existing "default" GCRA rule with identical config (zero Rule copy).
  if (idx >= 0) {
    Rule& existing = rules_[static_cast<size_t>(idx)];
    if (existing.config.type == RuleType::kGcra && existing.config.limit == limit &&
        existing.config.period_ms == period_ms && existing.config.burst == burst) {
      RuleState next_state;
      auto err = EvaluateRule(existing, cost, now_ms, 0, now_ms, now_ms, out, &next_state);
      if (err != RlErr::kOk || !out->allowed) return err;
      if (changed) *changed = existing.state != next_state;
      existing.state = next_state;
      return RlErr::kOk;
    }
  }

  RuleConfig cfg;
  cfg.name = "default";
  cfg.type = RuleType::kGcra;
  cfg.limit = limit;
  cfg.period_ms = period_ms;
  cfg.burst = burst;

  Rule temp_rule{cfg, {}};
  bool updating = false;
  if (idx >= 0) {
    temp_rule = rules_[static_cast<size_t>(idx)];
    updating = temp_rule.config != cfg;
    if (updating) {
      auto err = PrepareUpdate(&temp_rule, cfg, now_ms);
      if (err != RlErr::kOk) return err;
    }
  }

  RuleState next_state;
  auto err = EvaluateRule(temp_rule, cost, now_ms, 0, now_ms, now_ms, out, &next_state);
  if (err != RlErr::kOk || !out->allowed) return err;
  if (changed) *changed = idx < 0 || updating || temp_rule.state != next_state;
  temp_rule.state = next_state;
  if (idx < 0) {
    rules_.push_back(std::move(temp_rule));
  } else {
    Rule& existing = rules_[static_cast<size_t>(idx)];
    if (updating) {
      const auto evicted = EvictExpiredLeases(now_ms);
      if (evicted_out) *evicted_out = evicted;
      if (existing.config.type != cfg.type) RemoveReservations(cfg.name);
    }
    existing = std::move(temp_rule);
  }
  return RlErr::kOk;
}

int64_t QuotaLimiter::ApplyQuotaDelta(Rule* rule, int64_t delta, int64_t now_ms, int64_t acquired_ms, int64_t reserved,
                                      int64_t* remaining_out, int64_t* debt_out) {
  if (debt_out) *debt_out = 0;
  const RuleConfig& cfg = rule->config;
  if (delta < 0) {
    // Refund only whole units still outstanding on this reservation. Time
    // already repaid cannot be used to undo a subsequent caller's charge.
    if (cfg.type == RuleType::kTokenBucket || cfg.type == RuleType::kGcra) {
      const auto rate = cfg.type == RuleType::kGcra ? cfg.limit : cfg.refill_rate;
      const auto elapsed = std::max<Int128>(0, static_cast<Int128>(now_ms) - acquired_ms);
      reserved = std::max<int64_t>(0, reserved - CeilDiv128(elapsed * rate, cfg.period_ms));
    }
    delta = std::max(delta, -reserved);
  }
  switch (cfg.type) {
    case RuleType::kGcra: {
      const GcraClock clock(*rule, now_ms);
      const auto max_tat = static_cast<Int128>(std::numeric_limits<int64_t>::max()) * clock.limit;
      auto outstanding = clock.base - clock.now;
      if (outstanding > 0 && rule->state.fractional_credit.numerator) --outstanding;
      delta = std::clamp(delta, ClampI64(-outstanding / clock.interval),
                         ClampI64((max_tat - clock.base) / clock.interval));
      const auto tat = clock.base + delta * clock.interval;
      clock.Store(tat, &rule->state);
      *remaining_out = tat >= clock.deadline ? 0 : static_cast<int64_t>((clock.deadline - tat) / clock.interval);
      return delta;
    }

    case RuleType::kTokenBucket: {
      RefillTokenBucket(cfg, &rule->state, now_ms);
      const Int128 cur_scaled = rule->state.tokens_scaled;
      Int128 cap_scaled = static_cast<Int128>(cfg.limit) * kTokenScale;
      Int128 min_scaled = -static_cast<Int128>(cfg.max_debt) * kTokenScale;
      auto space = cap_scaled - cur_scaled;
      if (space > 0 && (rule->state.refill_remainder || rule->state.fractional_credit.numerator)) --space;
      delta = std::clamp(delta, ClampI64(-space / kTokenScale), ClampI64((cur_scaled - min_scaled) / kTokenScale));
      const auto target = cur_scaled - static_cast<Int128>(delta) * kTokenScale;
      rule->state.tokens_scaled = ClampI64(target);
      if (target == cap_scaled) {
        rule->state.refill_remainder = 0;
        rule->state.fractional_credit = {};
      }
      *remaining_out = target <= 0 ? 0 : static_cast<int64_t>(target / kTokenScale);
      if (debt_out) {
        *debt_out = target < 0 ? static_cast<int64_t>((-target + kTokenScale - 1) / kTokenScale) : 0;
      }
      return delta;
    }

    case RuleType::kSlidingWindow: {
      int64_t win_start = 0;
      int64_t prev_cnt = 0;
      int64_t curr_cnt = 0;
      AdvanceSlidingWindow(cfg, rule->state, now_ms, &win_start, &prev_cnt, &curr_cnt);
      int64_t* count = &curr_cnt;
      if (delta < 0) {
        const auto age = static_cast<Int128>(win_start) - AlignWindow(acquired_ms, cfg.period_ms);
        if (age == cfg.period_ms) count = &prev_cnt;
        else if (age != 0) delta = 0;
      }
      const auto updated = std::max<int64_t>(0, SaturatingAddI64(*count, delta));
      delta = updated - *count;
      *count = updated;
      rule->state.window_start_ms = win_start;
      rule->state.prev_count = prev_cnt;
      rule->state.curr_count = curr_cnt;
      rule->state.initialized = true;

      Int128 raw_elapsed = static_cast<Int128>(now_ms) - static_cast<Int128>(win_start);
      int64_t elapsed = static_cast<int64_t>(std::clamp<Int128>(raw_elapsed, 0, cfg.period_ms));
      Int128 eff_scaled =
          static_cast<Int128>(prev_cnt) * (cfg.period_ms - elapsed) + static_cast<Int128>(curr_cnt) * cfg.period_ms;
      Int128 limit_scaled = static_cast<Int128>(cfg.limit) * cfg.period_ms;
      *remaining_out =
          eff_scaled >= limit_scaled ? 0 : static_cast<int64_t>((limit_scaled - eff_scaled) / cfg.period_ms);
      return delta;
    }

    case RuleType::kConcurrency: {
      *remaining_out = std::max<int64_t>(0, cfg.limit - rule->state.active_slots);
      return 0;
    }
  }
  return 0;
}

RlErr QuotaLimiter::Settle(std::string_view lease_id, SettleMode mode, const std::vector<SettleItem>& items,
                           int64_t now_ms, SettleResult* out) {
  InlineVec<SettleItemView, 8> views;
  views.reserve(items.size());
  for (const auto& item : items) {
    views.emplace_back(SettleItemView{item.rule_name, item.value});
  }
  return Settle(lease_id, mode, views.data(), views.size(), now_ms, out);
}

RlErr QuotaLimiter::Settle(std::string_view lease_id, SettleMode mode, const SettleItemView* items, size_t num_items,
                           int64_t now_ms, SettleResult* out) {
  if (!out || lease_id.empty()) return RlErr::kInvalidArg;
  out->Reset();

  int stack_indices[kStackRuleBuf];
  std::vector<int> heap_indices;
  int* item_indices = stack_indices;
  if (num_items > kStackRuleBuf) {
    heap_indices.resize(num_items);
    item_indices = heap_indices.data();
  }

  for (size_t i = 0; i < num_items; ++i) {
    if (mode == SettleMode::kActual && items[i].value < 0) return RlErr::kInvalidArg;
    int idx = FindRuleIndex(items[i].rule_name);
    if (idx < 0) return RlErr::kRuleNotFound;
    for (size_t j = 0; j < i; ++j) {
      if (item_indices[j] == idx) return RlErr::kDuplicateRule;
    }
    item_indices[i] = idx;
  }

  int small_idx = -1;
  LeaseMap::iterator map_it;
  const LeaseRecord* target = nullptr;
  if (!indexed_) {
    small_idx = FindSmallLeaseIndex(lease_id);
    if (small_idx >= 0) target = &small_leases_[static_cast<size_t>(small_idx)];
  } else {
    map_it = indexed_->leases.find(lease_id);
    if (map_it != indexed_->leases.end()) target = &map_it->second;
  }

  if (!target || target->expire_ms <= now_ms) {
    out->status = !target ? "not_found" : "expired";
    out->expired_leases_evicted = EvictExpiredLeases(now_ms);
    return RlErr::kOk;
  }

  // Validate all adjustments before freeing slots, including reuse of a
  // deleted or reset rule name and GCRA charges beyond the TAT horizon.
  int64_t stack_res[kStackRuleBuf];
  std::vector<int64_t> heap_res;
  int64_t* reservations = stack_res;
  if (num_items > kStackRuleBuf) {
    heap_res.resize(num_items);
    reservations = heap_res.data();
  }

  const auto& entries = target->entries;
  for (size_t i = 0; i < num_items; ++i) {
    const Rule& rule = rules_[static_cast<size_t>(item_indices[i])];
    auto entry = std::find_if(entries.begin(), entries.end(),
                              [&](const LeaseRuleEntry& e) { return e.rule_name == rule.config.name; });
    // Every settled rule must have a surviving reservation on the lease, even if its cost is zero.
    if (entry == entries.end()) return RlErr::kUnreservedRule;
    const int64_t reserved = entry->reserved_cost;
    reservations[i] = reserved;
    const auto delta = mode == SettleMode::kActual ? items[i].value - reserved : items[i].value;
    if (rule.config.type == RuleType::kGcra && delta > 0) {
      const GcraClock clock(rule, now_ms);
      if (!FitsMicros(now_ms) || clock.base + delta * clock.interval >
                                     static_cast<Int128>(std::numeric_limits<int64_t>::max()) * clock.limit) {
        return RlErr::kOverflow;
      }
    }
  }

  LeaseRecord rec;
  if (!indexed_) {
    const size_t pos = static_cast<size_t>(small_idx);
    rec = std::move(small_leases_[pos]);
    if (pos + 1 < small_leases_.size()) {
      small_leases_[pos] = std::move(small_leases_.back());
    }
    small_leases_.pop_back();
    out->expired_leases_evicted = EvictExpiredLeases(now_ms);
    if (small_leases_.empty() && small_leases_.capacity() > 1) {
      small_leases_.shrink_to_fit();
    }
  } else {
    IndexLease(map_it->second, -1);
    rec = std::move(map_it->second);
    indexed_->leases.erase(map_it);
    out->expired_leases_evicted = EvictExpiredLeases(now_ms);
    if (indexed_) {
      if (indexed_->leases.empty()) {
        DemoteIfEmpty();
      } else if (indexed_->expiry_heap.size() > std::max<size_t>(64, indexed_->leases.size() * 4)) {
        RebuildExpiryHeap();
      }
    }
  }

  for (const auto& entry : rec.entries) {
    if (!entry.is_concurrency) continue;
    int idx = FindRuleIndex(entry.rule_name);
    if (idx >= 0) {
      Rule& r = rules_[static_cast<size_t>(idx)];
      r.state.active_slots = std::max<int64_t>(0, r.state.active_slots - entry.reserved_cost);
    }
  }

  for (size_t i = 0; i < num_items; ++i) {
    const auto& item = items[i];
    Rule& r = rules_[static_cast<size_t>(item_indices[i])];
    if (r.config.type == RuleType::kConcurrency) continue;

    const auto reserved = reservations[i];
    const auto requested = mode == SettleMode::kActual ? item.value - reserved : item.value;
    int64_t remaining = 0;
    int64_t debt = 0;
    const auto delta = ApplyQuotaDelta(&r, requested, now_ms, rec.acquired_ms, reserved, &remaining, &debt);
    out->adjustments.emplace_back(SettleRuleDelta{r.config.name, delta, remaining, debt});
  }

  out->settled = true;
  out->status = "settled";
  return RlErr::kOk;
}

RlErr QuotaLimiter::Release(std::string_view lease_id, bool refund_all, int64_t now_ms, SettleResult* out) {
  if (!out || lease_id.empty()) return RlErr::kInvalidArg;
  out->Reset();

  int small_idx = -1;
  LeaseMap::iterator map_it;
  const LeaseRecord* target = nullptr;
  if (!indexed_) {
    small_idx = FindSmallLeaseIndex(lease_id);
    if (small_idx >= 0) target = &small_leases_[static_cast<size_t>(small_idx)];
  } else {
    map_it = indexed_->leases.find(lease_id);
    if (map_it != indexed_->leases.end()) target = &map_it->second;
  }

  if (!target || target->expire_ms <= now_ms) {
    const bool existed = target != nullptr;
    out->expired_leases_evicted = EvictExpiredLeases(now_ms);
    out->settled = false;
    out->status = existed ? "expired" : "not_found";
    return RlErr::kOk;
  }

  LeaseRecord rec;
  if (!indexed_) {
    const size_t pos = static_cast<size_t>(small_idx);
    rec = std::move(small_leases_[pos]);
    if (pos + 1 < small_leases_.size()) {
      small_leases_[pos] = std::move(small_leases_.back());
    }
    small_leases_.pop_back();
    out->expired_leases_evicted = EvictExpiredLeases(now_ms);
    if (small_leases_.empty() && small_leases_.capacity() > 1) {
      small_leases_.shrink_to_fit();
    }
  } else {
    IndexLease(map_it->second, -1);
    rec = std::move(map_it->second);
    indexed_->leases.erase(map_it);
    out->expired_leases_evicted = EvictExpiredLeases(now_ms);
    if (indexed_) {
      if (indexed_->leases.empty()) {
        DemoteIfEmpty();
      } else if (indexed_->expiry_heap.size() > std::max<size_t>(64, indexed_->leases.size() * 4)) {
        RebuildExpiryHeap();
      }
    }
  }

  for (const auto& entry : rec.entries) {
    int idx = FindRuleIndex(entry.rule_name);
    if (idx < 0) continue;
    Rule& r = rules_[static_cast<size_t>(idx)];
    if (entry.is_concurrency) {
      r.state.active_slots = std::max<int64_t>(0, r.state.active_slots - entry.reserved_cost);
    } else if (refund_all && entry.reserved_cost > 0) {
      int64_t remaining = 0;
      int64_t debt = 0;
      const auto delta =
          ApplyQuotaDelta(&r, -entry.reserved_cost, now_ms, rec.acquired_ms, entry.reserved_cost, &remaining, &debt);
      out->adjustments.emplace_back(SettleRuleDelta{r.config.name, delta, remaining, debt});
    }
  }

  out->settled = true;
  out->status = "settled";
  return RlErr::kOk;
}

RlErr QuotaLimiter::Renew(std::string_view lease_id, int64_t new_ttl_ms, int64_t now_ms, int64_t* new_expire_ms,
                          uint64_t* evicted_out, bool* changed) {
  if (changed) *changed = false;
  if (lease_id.empty() || new_ttl_ms <= 0 || !new_expire_ms) return RlErr::kInvalidArg;
  if (evicted_out) *evicted_out = 0;
  if (now_ms > std::numeric_limits<int64_t>::max() - new_ttl_ms) return RlErr::kOverflow;

  // Validate lease existence & expiry BEFORE mutating state so failing RL.RENEW is side-effect-free for replication.
  const LeaseRecord* existing = FindLease(lease_id);
  if (!existing) return RlErr::kLeaseNotFound;
  if (existing->expire_ms <= now_ms) return RlErr::kLeaseExpired;

  uint64_t evicted = EvictExpiredLeases(now_ms);
  if (evicted_out) *evicted_out = evicted;

  const int64_t target_exp = now_ms + new_ttl_ms;
  if (!indexed_) {
    int idx = FindSmallLeaseIndex(lease_id);
    if (idx < 0) return RlErr::kLeaseExpired;
    LeaseRecord& rec = small_leases_[static_cast<size_t>(idx)];
    if (rec.expire_ms == target_exp) {
      *new_expire_ms = rec.expire_ms;
      if (changed) *changed = evicted > 0;
      return RlErr::kOk;
    }
    if (changed) *changed = true;
    rec.expire_ms = target_exp;
    rec.seq = AllocateLeaseSeq();
    *new_expire_ms = rec.expire_ms;
    return RlErr::kOk;
  }

  auto it = indexed_->leases.find(lease_id);
  if (it == indexed_->leases.end()) return RlErr::kLeaseExpired;
  if (it->second.expire_ms == target_exp) {
    *new_expire_ms = it->second.expire_ms;
    if (changed) *changed = evicted > 0;
    return RlErr::kOk;
  }
  if (changed) *changed = true;
  IndexLease(it->second, -1);
  it->second.expire_ms = target_exp;
  IndexLease(it->second, 1);
  it->second.seq = AllocateLeaseSeq();
  indexed_->expiry_heap.Push(ExpiryEntry{it->second.expire_ms, it->second.seq, it->second.lease_id});
  if (indexed_->expiry_heap.size() > std::max<size_t>(64, indexed_->leases.size() * 4)) {
    RebuildExpiryHeap();
  }
  *new_expire_ms = it->second.expire_ms;
  return RlErr::kOk;
}

std::vector<RuleInfo> QuotaLimiter::Inspect(int64_t now_ms) const {
  std::vector<RuleInfo> out;
  out.reserve(rules_.size());
  for (const auto& r : rules_) {
    int64_t earliest_exp = now_ms;
    int64_t latest_exp = now_ms;
    int64_t active_slots = ReadConcurrency(r, now_ms, 0, earliest_exp, latest_exp);
    RuleEvalResult ev;
    RuleState dummy;
    EvaluateRule(r, 0, now_ms, active_slots, earliest_exp, latest_exp, &ev, &dummy);

    RuleInfo info;
    info.config = r.config;
    info.remaining = ev.remaining;
    info.reset_after_ms = ev.reset_after_ms;
    info.active_slots = (r.config.type == RuleType::kConcurrency) ? active_slots : 0;
    if (r.config.type == RuleType::kTokenBucket && r.state.initialized) {
      const Int128 cur_scaled = dummy.tokens_scaled;
      info.debt = cur_scaled < 0 ? static_cast<int64_t>((-cur_scaled + kTokenScale - 1) / kTokenScale) : 0;
    }
    out.push_back(std::move(info));
  }
  return out;
}

void QuotaLimiter::Clear() {
  rules_.clear();
  rules_.shrink_to_fit();
  small_leases_.clear();
  small_leases_.shrink_to_fit();
  DestroyIndexed();
  next_lease_seq_ = 1;
}

uint64_t QuotaLimiter::AllocateLeaseSeq() {
  if (next_lease_seq_ == 0 || next_lease_seq_ == std::numeric_limits<uint64_t>::max()) {
    std::vector<LeaseRecord*> live;
    live.reserve(ActiveLeaseCount());
    if (!indexed_) {
      for (auto& rec : small_leases_) live.push_back(&rec);
    } else {
      for (auto& [id, rec] : indexed_->leases) {
        (void)id;
        live.push_back(&rec);
      }
    }
    std::sort(live.begin(), live.end(), [](const LeaseRecord* a, const LeaseRecord* b) {
      if (a->seq != b->seq) return a->seq < b->seq;
      return a->lease_id < b->lease_id;
    });
    uint64_t seq = 1;
    for (LeaseRecord* rec : live) {
      rec->seq = seq++;
    }
    next_lease_seq_ = seq;
    if (indexed_) RebuildExpiryHeap();
  }
  return next_lease_seq_++;
}

void QuotaLimiter::RebuildExpiryHeap() {
  if (!indexed_) return;
  while (!indexed_->expiry_heap.empty()) indexed_->expiry_heap.Pop();
  for (const auto& [id, rec] : indexed_->leases) {
    (void)id;
    indexed_->expiry_heap.Push(ExpiryEntry{rec.expire_ms, rec.seq, rec.lease_id});
  }
}

RlErr QuotaLimiter::RestoreState(std::vector<Rule> rules, std::vector<LeaseRecord> leases, uint64_t next_seq) {
  std::unordered_map<std::string_view, size_t> rule_index;
  rule_index.reserve(rules.size());
  for (size_t i = 0; i < rules.size(); ++i) {
    const auto& r = rules[i];
    if (ValidateRuleConfig(r.config) != RlErr::kOk) return RlErr::kCorruptData;
    if (!rule_index.emplace(r.config.name, i).second) return RlErr::kCorruptData;
    const auto& credit = r.state.fractional_credit;
    if (credit != FractionalCredit{} &&
        (!r.state.initialized || (r.config.type != RuleType::kGcra && r.config.type != RuleType::kTokenBucket) ||
         credit.numerator <= 0 || credit.numerator >= credit.denominator ||
         std::gcd(credit.numerator, credit.denominator) != 1)) {
      return RlErr::kCorruptData;
    }
    if (r.state.active_slots < 0 || r.state.prev_count < 0 || r.state.curr_count < 0) {
      return RlErr::kCorruptData;
    }
    if (r.config.type != RuleType::kConcurrency && r.state.active_slots != 0) {
      return RlErr::kCorruptData;
    }
    if (r.config.type == RuleType::kTokenBucket && r.state.initialized) {
      const Int128 cap = static_cast<Int128>(r.config.limit) * kTokenScale;
      const Int128 floor = -static_cast<Int128>(r.config.max_debt) * kTokenScale;
      const Int128 cur = static_cast<Int128>(r.state.tokens_scaled);
      if (cur < floor || cur > cap) return RlErr::kCorruptData;
      if (cur == cap && (r.state.refill_remainder != 0 || credit != FractionalCredit{})) {
        return RlErr::kCorruptData;
      }
    }
  }

  const uint64_t effective_next_seq = std::max<uint64_t>(1, next_seq);
  std::vector<Int128> expected_active_slots(rules.size(), 0);
  std::unordered_set<std::string_view> seen_leases;
  std::unordered_set<uint64_t> seen_seqs;
  seen_leases.reserve(leases.size());
  seen_seqs.reserve(leases.size());
  for (const auto& rec : leases) {
    if (rec.lease_id.empty() || rec.lease_id.size() > kMaxLeaseIdLen || rec.entries.empty()) {
      return RlErr::kCorruptData;
    }
    if (!seen_leases.insert(rec.lease_id).second) return RlErr::kCorruptData;
    if (rec.seq == 0 || rec.seq >= effective_next_seq || !seen_seqs.insert(rec.seq).second) {
      return RlErr::kCorruptData;
    }
    std::unordered_set<std::string_view> seen_entry_rules;
    seen_entry_rules.reserve(rec.entries.size());
    for (const auto& e : rec.entries) {
      if (e.reserved_cost < 0) return RlErr::kCorruptData;
      if (!seen_entry_rules.insert(e.rule_name).second) return RlErr::kCorruptData;
      auto it = rule_index.find(e.rule_name);
      if (it == rule_index.end()) return RlErr::kCorruptData;
      const Rule& target = rules[it->second];
      const bool target_is_conc = (target.config.type == RuleType::kConcurrency);
      if (e.is_concurrency != target_is_conc) return RlErr::kCorruptData;
      if (e.is_concurrency) {
        expected_active_slots[it->second] += static_cast<Int128>(e.reserved_cost);
      }
    }
  }

  for (size_t i = 0; i < rules.size(); ++i) {
    if (rules[i].config.type == RuleType::kConcurrency &&
        expected_active_slots[i] != static_cast<Int128>(rules[i].state.active_slots)) {
      return RlErr::kCorruptData;
    }
  }

  Clear();
  rules_.assign(std::make_move_iterator(rules.begin()), std::make_move_iterator(rules.end()));
  if (leases.size() <= kSmallLeaseCap) {
    small_leases_.assign(std::make_move_iterator(leases.begin()), std::make_move_iterator(leases.end()));
  } else {
    void* raw = RMAlloc(sizeof(IndexedLeases));
    if (!raw) std::abort();
    indexed_ = new (raw) IndexedLeases();
    indexed_->leases.reserve(leases.size());
    for (auto& rec : leases) {
      RmString id = rec.lease_id;
      indexed_->leases.emplace(std::move(id), std::move(rec));
    }
    RebuildLeaseIndexes();
    RebuildExpiryHeap();
  }
  next_lease_seq_ = effective_next_seq;
  return RlErr::kOk;
}

size_t QuotaLimiter::MemoryUsage() const {
  size_t bytes = sizeof(QuotaLimiter);
  bytes += rules_.HeapBytes();
  for (const auto& r : rules_) {
    bytes += HeapBytes(r.config.name);
  }
  if (!indexed_) {
    bytes += small_leases_.HeapBytes();
    for (const auto& rec : small_leases_) {
      bytes += HeapBytes(rec.lease_id) + rec.entries.HeapBytes();
      for (const auto& entry : rec.entries) {
        bytes += HeapBytes(entry.rule_name);
      }
    }
  } else {
    bytes += sizeof(IndexedLeases);
    bytes += indexed_->leases.HeapBytes();
    bytes += indexed_->lease_bytes + indexed_->expiry_heap.Bytes();
    bytes += indexed_->lease_expiries.HeapBytes();
    bytes += indexed_->slot_expiries.HeapBytes();
    for (const auto& [name, deadlines] : indexed_->slot_expiries) {
      bytes += HeapBytes(name) + deadlines.HeapBytes();
    }
  }
  return bytes;
}

QuotaLimiter* QuotaLimiter::Clone() const {
  void* raw = RMAlloc(sizeof(QuotaLimiter));
  if (!raw) return nullptr;
  return new (raw) QuotaLimiter(*this);
}

void QuotaLimiter::Defrag(DefragAllocFn fn, void* ctx) noexcept {
  if (!fn) return;
  rules_.Defrag(fn, ctx);
  small_leases_.Defrag(fn, ctx);
  if (indexed_) {
    if (void* np = fn(ctx, indexed_)) {
      indexed_ = static_cast<IndexedLeases*>(np);
    }
    indexed_->Defrag(fn, ctx);
  }
}

}  // namespace gemini_ratelimit
