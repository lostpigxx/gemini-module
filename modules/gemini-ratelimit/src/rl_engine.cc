#include "rl_engine.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <limits>
#include <new>
#include <numeric>
#include <unordered_set>

#include "gemini_alloc.h"
#include "gemini_str.h"

namespace gemini_ratelimit {

namespace {

int64_t CeilDiv128(__int128 num, __int128 den) {
  if (num <= 0 || den <= 0) return 0;
  __int128 q = num / den + (num % den != 0);
  if (q > std::numeric_limits<int64_t>::max()) {
    return std::numeric_limits<int64_t>::max();
  }
  return static_cast<int64_t>(q);
}

int64_t ClampI64(__int128 v) {
  if (v > std::numeric_limits<int64_t>::max()) return std::numeric_limits<int64_t>::max();
  if (v < std::numeric_limits<int64_t>::min()) return std::numeric_limits<int64_t>::min();
  return static_cast<int64_t>(v);
}

// Keep absolute times in units of 1/limit microseconds. Each absolute
// timestamp and each charge fit in 126 bits, so their sum fits in int128.
struct GcraClock {
  const int64_t limit;
  const __int128 interval;
  const __int128 now;
  const __int128 base;
  const __int128 deadline;

  GcraClock(const Rule& rule, int64_t now_ms)
      : limit(rule.config.limit),
        interval(static_cast<__int128>(rule.config.period_ms) * 1000),
        now(static_cast<__int128>(ClampI64(static_cast<__int128>(now_ms) * 1000)) * limit),
        base(rule.state.initialized
                 ? std::max(now, static_cast<__int128>(rule.state.tat_us) * limit - rule.state.tat_credit)
                 : now),
        deadline(now + rule.config.burst * interval) {}

  int64_t Delay(__int128 end, __int128 start) const {
    if (end <= start) return 0;
    const auto diff = static_cast<unsigned __int128>(end) - static_cast<unsigned __int128>(start);
    const auto scale = static_cast<unsigned __int128>(limit) * 1000;
    return ClampI64(diff / scale + (diff % scale != 0));
  }

  void Store(__int128 tat, RuleState* state) const {
    tat = std::clamp(tat, now, static_cast<__int128>(std::numeric_limits<int64_t>::max()) * limit);
    // All fixed-period advances are whole ticks. The sub-tick credit
    // survives until the previous debt has fully elapsed or been refunded.
    if (base == now || tat == now) state->fractional_credit = {};
    state->tat_us = static_cast<int64_t>(tat / limit + (tat % limit > 0));
    state->tat_credit = static_cast<int64_t>(static_cast<__int128>(state->tat_us) * limit - tat);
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
  const __int128 product = static_cast<__int128>(whole) * to;
  const __int128 d = credit.denominator ? credit.denominator : 1;
  const __int128 tail = product % from * d + static_cast<__int128>(credit.numerator) * to;
  const __int128 denominator = from * d;
  const __int128 numerator = tail % denominator;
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
  if (!FitsMicros(now_ms)) return RlErr::kInvalidArg;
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
    return RlErr::kInvalidArg;
  }
  const auto tail = next.interval - unused;
  const auto room = static_cast<__int128>(std::numeric_limits<int64_t>::max()) * cfg.limit - next.now;
  if (tail > room || units > (room - tail) / next.interval) return RlErr::kInvalidArg;
  next.Store(next.now + units * next.interval + tail, &rule->state);
  rule->state.fractional_credit = credit;
  return RlErr::kOk;
}

int64_t SaturatingAddI64(int64_t a, int64_t b) {
  return ClampI64(static_cast<__int128>(a) + static_cast<__int128>(b));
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
  __int128 n = now_ms;
  __int128 p = period_ms;
  if (n >= 0) {
    return ClampI64((n / p) * p);
  }
  __int128 q = (n - p + 1) / p;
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
  const auto elapsed = static_cast<__int128>(now_ms) - state->last_refill_ms;
  const auto numerator = elapsed * cfg.refill_rate * kTokenScale + state->refill_remainder;
  const auto balance = state->tokens_scaled + numerator / cfg.period_ms;
  state->tokens_scaled = static_cast<int64_t>(std::min<__int128>(cap, balance));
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
  __int128 diff = static_cast<__int128>(win) - static_cast<__int128>(st.window_start_ms);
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
  // Short strings point inside their containing object on both libc++ and libstdc++.
  const auto ptr = reinterpret_cast<uintptr_t>(s.data());
  const auto obj = reinterpret_cast<uintptr_t>(&s);
  return ptr >= obj && ptr - obj < sizeof(s) ? 0 : s.capacity() + 1;
}

}  // namespace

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

RlErr QuotaLimiter::PrepareUpdate(Rule* rule, const RuleConfig& cfg, std::optional<int64_t> now_ms) const {
  const auto& old = rule->config;
  auto& state = rule->state;
  if (old.type != cfg.type) {
    state = {};
  } else if (state.initialized) {
    const bool new_window = cfg.type == RuleType::kSlidingWindow && old.period_ms != cfg.period_ms;
    const bool new_rate = (cfg.type == RuleType::kTokenBucket &&
                           (cfg.refill_rate != old.refill_rate || cfg.period_ms != old.period_ms)) ||
                          (cfg.type == RuleType::kGcra && (cfg.limit != old.limit || cfg.period_ms != old.period_ms));
    if (now_ms && (new_rate || new_window)) {
      for (const auto& [id, lease] : leases_) {
        if (lease.expire_ms <= *now_ms) continue;
        for (const auto& entry : lease.entries) {
          if (entry.rule_name == cfg.name && entry.reserved_cost > 0) return RlErr::kActiveReservation;
        }
      }
      if (new_window) {
        int64_t start, prev, curr;
        AdvanceSlidingWindow(old, state, *now_ms, &start, &prev, &curr);
        if (prev || curr) return RlErr::kActiveReservation;
        state = {};
      } else if (cfg.type == RuleType::kGcra) {
        auto err = RepriceGcra(rule, cfg, *now_ms);
        if (err != RlErr::kOk) return err;
      }
    }
    if (cfg.type == RuleType::kTokenBucket) {
      if (now_ms) RefillTokenBucket(old, &state, *now_ms);
      const auto cap = cfg.limit * kTokenScale;
      const auto floor = -cfg.max_debt * kTokenScale;
      if (state.tokens_scaled >= cap || state.tokens_scaled < floor) {
        state.refill_remainder = 0;
        state.fractional_credit = {};
      } else if (!ConvertCredit(old.period_ms, cfg.period_ms, state.refill_remainder, state.fractional_credit)) {
        return RlErr::kInvalidArg;
      }
      state.tokens_scaled = std::clamp(state.tokens_scaled, floor, cap);
    } else if (!now_ms && cfg.type == RuleType::kGcra) {
      // Older command AOFs had no update timestamp. Replay their original TAT scaling.
      state.tat_credit = static_cast<int64_t>(static_cast<__int128>(state.tat_credit) * cfg.limit / old.limit);
    }
  }
  rule->config = cfg;
  return RlErr::kOk;
}

RlErr QuotaLimiter::SetRule(const RuleConfig& cfg, uint32_t max_rules, std::optional<int64_t> now_ms,
                            bool* changed, uint64_t* evicted_out) {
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
    if (now_ms) {
      const auto evicted = EvictExpiredLeases(*now_ms);
      if (evicted_out) *evicted_out = evicted;
      if (existing.config.type == RuleType::kConcurrency && cfg.type == RuleType::kConcurrency) {
        updated.state.active_slots = existing.state.active_slots;
      }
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
  for (auto it = leases_.begin(); it != leases_.end();) {
    auto& entries = it->second.entries;
    if (std::erase_if(entries, [name](const LeaseRuleEntry& e) { return e.rule_name == name; })) removed = true;
    if (entries.empty()) it = leases_.erase(it);
    else ++it;
  }
  if (removed) {
    RebuildLeaseIndexes();
    RebuildExpiryHeap();
  }
  return removed;
}

RlErr QuotaLimiter::DeleteRule(std::string_view name) {
  int idx = FindRuleIndex(name);
  if (idx < 0) return RlErr::kRuleNotFound;
  RemoveReservations(name);
  rules_.erase(rules_.begin() + idx);
  return RlErr::kOk;
}

RlErr QuotaLimiter::Reset(std::string_view rule_name, int64_t /*now_ms*/, bool* changed) {
  if (changed) *changed = false;
  if (rule_name.empty()) {
    if (changed) *changed = !leases_.empty();
    for (auto& r : rules_) {
      if (changed && r.state != RuleState{}) *changed = true;
      r.state = RuleState{};
    }
    leases_.clear();
    RebuildLeaseIndexes();
    while (!expiry_heap_.empty()) expiry_heap_.Pop();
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
  while (!expiry_heap_.empty() && expiry_heap_.top().expire_ms <= now_ms) {
    ExpiryEntry top = expiry_heap_.top();
    expiry_heap_.Pop();

    auto it = leases_.find(top.lease_id);
    if (it == leases_.end()) continue;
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
    leases_.erase(it);
    ++evicted;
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
    it->second += static_cast<__int128>(direction) * amount;
    if (it->second == 0) index.erase(it);
  };
  update(lease_expiries_, 1);
  size_t bytes = sizeof(LeaseMap::value_type) + sizeof(void*) + 2 * HeapBytes(rec.lease_id);
  bytes += rec.entries.size() * sizeof(LeaseRuleEntry);
  for (const auto& entry : rec.entries) {
    bytes += HeapBytes(entry.rule_name);
    if (!entry.is_concurrency || !entry.reserved_cost) continue;
    auto it = slot_expiries_.try_emplace(entry.rule_name).first;
    update(it->second, entry.reserved_cost);
    if (it->second.empty()) slot_expiries_.erase(it);
  }
  if (direction > 0) lease_bytes_ += bytes;
  else lease_bytes_ -= bytes;
}

void QuotaLimiter::RebuildLeaseIndexes() {
  lease_bytes_ = 0;
  slot_expiries_.clear();
  lease_expiries_.clear();
  for (const auto& [id, rec] : leases_) IndexLease(rec, 1);
}

size_t QuotaLimiter::ActiveLeaseCountAt(int64_t now_ms) const {
  if (lease_expiries_.empty() || lease_expiries_.rbegin()->first <= now_ms) return 0;
  size_t active = leases_.size();
  for (const auto& [expiry, count] : lease_expiries_) {
    if (expiry > now_ms) break;
    active -= static_cast<size_t>(count);
  }
  return active;
}

void QuotaLimiter::ReadConcurrency(Rule& rule, int64_t now_ms, int64_t cost, int64_t& ready, int64_t& latest) const {
  ready = latest = now_ms;
  if (rule.config.type != RuleType::kConcurrency) return;
  auto index = slot_expiries_.find(rule.config.name);
  if (index == slot_expiries_.end()) return;
  const auto& slots = index->second;
  const auto first = slots.upper_bound(now_ms);
  if (first == slots.end()) {
    rule.state.active_slots = 0;
    return;
  }
  latest = slots.rbegin()->first;
  for (auto it = slots.begin(); it != first; ++it) {
    rule.state.active_slots = std::max<int64_t>(0, ClampI64(rule.state.active_slots - it->second));
  }
  // When a limit was lowered, include the excess slots already in use.
  auto missing = static_cast<__int128>(rule.state.active_slots) + cost - rule.config.limit;
  for (auto it = first; missing > 0 && it != slots.end(); ++it) {
    ready = it->first;
    missing -= it->second;
  }
}

RlErr QuotaLimiter::EvaluateRule(const Rule& rule, int64_t cost, int64_t now_ms, int64_t ready_conc_exp,
                                int64_t latest_conc_exp, RuleEvalResult* eval_out, RuleState* next_state) {
  const RuleConfig& cfg = rule.config;
  *next_state = rule.state;
  eval_out->rule_name = cfg.name;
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
        if (cost > 0 && (!FitsMicros(now_ms) ||
                         next > static_cast<__int128>(std::numeric_limits<int64_t>::max()) * clock.limit)) {
          return RlErr::kInvalidArg;
        }
        clock.Store(next, next_state);
      }
      return RlErr::kOk;
    }

    case RuleType::kTokenBucket: {
      RefillTokenBucket(cfg, next_state, now_ms);
      const __int128 cur_scaled = next_state->tokens_scaled;
      const auto carry = next_state->refill_remainder;
      __int128 cap_scaled = static_cast<__int128>(cfg.limit) * kTokenScale;
      __int128 cost_scaled = static_cast<__int128>(cost) * kTokenScale;

      if (cur_scaled >= cost_scaled) {
        __int128 rem_scaled = cur_scaled - cost_scaled;
        eval_out->allowed = true;
        eval_out->remaining = rem_scaled <= 0 ? 0 : static_cast<int64_t>(rem_scaled / kTokenScale);
        eval_out->retry_after_ms = 0;
        eval_out->reset_after_ms = CeilDiv128((cap_scaled - rem_scaled) * cfg.period_ms - carry,
                                              static_cast<__int128>(cfg.refill_rate) * kTokenScale);
        next_state->tokens_scaled = ClampI64(rem_scaled);
      } else {
        eval_out->allowed = false;
        eval_out->remaining = cur_scaled <= 0 ? 0 : static_cast<int64_t>(cur_scaled / kTokenScale);
        __int128 deficit = cost_scaled - cur_scaled;
        // A scaled cost can exceed int64. Check the largest representable
        // delay before multiplying by the period, even in 128-bit arithmetic.
        const __int128 rate = static_cast<__int128>(cfg.refill_rate) * kTokenScale;
        constexpr int64_t max_delay = std::numeric_limits<int64_t>::max();
        eval_out->retry_after_ms = deficit > (rate * max_delay + carry) / cfg.period_ms
                                       ? max_delay : CeilDiv128(deficit * cfg.period_ms - carry, rate);
        eval_out->reset_after_ms = CeilDiv128((cap_scaled - cur_scaled) * cfg.period_ms - carry,
                                              static_cast<__int128>(cfg.refill_rate) * kTokenScale);
      }
      return RlErr::kOk;
    }

    case RuleType::kSlidingWindow: {
      int64_t win_start = 0;
      int64_t prev_cnt = 0;
      int64_t curr_cnt = 0;
      AdvanceSlidingWindow(cfg, rule.state, now_ms, &win_start, &prev_cnt, &curr_cnt);

      __int128 raw_elapsed = static_cast<__int128>(now_ms) - static_cast<__int128>(win_start);
      int64_t elapsed = static_cast<int64_t>(std::clamp<__int128>(raw_elapsed, 0, cfg.period_ms));
      __int128 prev_weight = cfg.period_ms - elapsed;
      __int128 eff_scaled =
          static_cast<__int128>(prev_cnt) * prev_weight + static_cast<__int128>(curr_cnt) * cfg.period_ms;
      __int128 limit_scaled = static_cast<__int128>(cfg.limit) * cfg.period_ms;
      __int128 cost_scaled = static_cast<__int128>(cost) * cfg.period_ms;

      // Two window products fit in int128, but a third cost product might not.
      if (eff_scaled <= limit_scaled - cost_scaled) {
        __int128 new_eff = eff_scaled + cost_scaled;
        eval_out->allowed = true;
        eval_out->remaining = static_cast<int64_t>((limit_scaled - new_eff) / cfg.period_ms);
        eval_out->retry_after_ms = 0;
        eval_out->reset_after_ms = (curr_cnt + cost > 0 || prev_cnt > 0) ? (cfg.period_ms - elapsed) : 0;
        next_state->window_start_ms = win_start;
        next_state->prev_count = prev_cnt;
        next_state->curr_count = ClampI64(static_cast<__int128>(curr_cnt) + cost);
        next_state->initialized = true;
      } else {
        eval_out->allowed = false;
        eval_out->remaining =
            eff_scaled >= limit_scaled ? 0 : static_cast<int64_t>((limit_scaled - eff_scaled) / cfg.period_ms);
        __int128 curr_plus_cost = static_cast<__int128>(curr_cnt) + cost;
        if (prev_cnt > 0 && curr_plus_cost <= cfg.limit) {
          __int128 excess = eff_scaled - (limit_scaled - cost_scaled);
          eval_out->retry_after_ms = std::min<int64_t>(cfg.period_ms - elapsed, CeilDiv128(excess, prev_cnt));
        } else if (curr_cnt > 0 && cost <= cfg.limit) {
          // After current window ends, curr_cnt becomes prev_cnt with decaying weight; compute exact time in next win.
          __int128 rem_curr_win = cfg.period_ms - elapsed;
          __int128 next_win_excess = (curr_plus_cost - cfg.limit) * cfg.period_ms;
          eval_out->retry_after_ms = SaturatingAddI64(static_cast<int64_t>(rem_curr_win),
                                                      CeilDiv128(next_win_excess, curr_cnt));
        } else {
          eval_out->retry_after_ms = std::max<int64_t>(1, cfg.period_ms - elapsed);
        }
        eval_out->reset_after_ms = cfg.period_ms - elapsed;
      }
      return RlErr::kOk;
    }

    case RuleType::kConcurrency: {
      int64_t active = rule.state.active_slots;
      if (cost <= cfg.limit && active <= cfg.limit - cost) {
        eval_out->allowed = true;
        eval_out->remaining = cfg.limit - (active + cost);
        eval_out->retry_after_ms = 0;
        eval_out->reset_after_ms =
            ClampI64(std::max<__int128>(0, static_cast<__int128>(latest_conc_exp) - now_ms));
        next_state->active_slots = active + cost;
        next_state->initialized = true;
      } else {
        eval_out->allowed = false;
        eval_out->remaining = std::max<int64_t>(0, cfg.limit - active);
        eval_out->retry_after_ms =
            ClampI64(std::max<__int128>(1, static_cast<__int128>(ready_conc_exp) - now_ms));
        eval_out->reset_after_ms =
            ClampI64(std::max<__int128>(0, static_cast<__int128>(latest_conc_exp) - now_ms));
      }
      return RlErr::kOk;
    }
  }
  return RlErr::kInvalidArg;
}

RlErr QuotaLimiter::Acquire(const std::vector<RuleCost>& costs, std::string_view lease_id, int64_t lease_ttl_ms,
                            int64_t now_ms, bool dry_run, const LimiterLimits& limits, AcquireResult* out) {
  if (!out || costs.empty()) return RlErr::kInvalidArg;
  if (lease_id.size() > kMaxLeaseIdLen) return RlErr::kInvalidArg;
  *out = AcquireResult{};

  std::vector<int> indices;
  indices.reserve(costs.size());
  bool has_concurrency = false;
  int64_t conc_default_ttl = 0;

  for (size_t i = 0; i < costs.size(); ++i) {
    if (costs[i].cost < 0) return RlErr::kInvalidArg;
    int idx = FindRuleIndex(costs[i].rule_name);
    if (idx < 0) return RlErr::kRuleNotFound;
    for (int prev : indices) {
      if (prev == idx) return RlErr::kDuplicateRule;
    }
    indices.push_back(idx);
    if (rules_[static_cast<size_t>(idx)].config.type == RuleType::kConcurrency && costs[i].cost > 0) {
      has_concurrency = true;
      conc_default_ttl = std::max(conc_default_ttl, rules_[static_cast<size_t>(idx)].config.default_ttl_ms);
    }
  }

  if (has_concurrency && lease_id.empty() && !dry_run) {
    return RlErr::kLeaseRequired;
  }
  if (!lease_id.empty() && lease_ttl_ms < 0) {
    return RlErr::kInvalidArg;
  }

  const int64_t ttl = lease_ttl_ms > 0 ? lease_ttl_ms :
                      (conc_default_ttl > 0 ? conc_default_ttl : limits.default_lease_ttl_ms);
  if (!dry_run && !lease_id.empty()) {
    if (ttl <= 0 || now_ms > std::numeric_limits<int64_t>::max() - ttl) return RlErr::kInvalidArg;
    auto it = leases_.find(lease_id);
    if (it != leases_.end() && it->second.expire_ms > now_ms) return RlErr::kDuplicateLease;
    if (leases_.size() >= limits.max_leases && ActiveLeaseCountAt(now_ms) >= limits.max_leases) {
      return RlErr::kTooManyLeases;
    }
  }

  std::vector<RuleState> next_states(costs.size());
  out->rules.resize(costs.size());
  out->allowed = true;
  out->retry_after_ms = 0;
  out->reset_after_ms = 0;

  for (size_t i = 0; i < costs.size(); ++i) {
    Rule temp_rule = rules_[static_cast<size_t>(indices[i])];
    int64_t ready_exp, latest_exp;
    ReadConcurrency(temp_rule, now_ms, costs[i].cost, ready_exp, latest_exp);
    auto err = EvaluateRule(temp_rule, costs[i].cost, now_ms, ready_exp, latest_exp, &out->rules[i], &next_states[i]);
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
    for (size_t i = 0; i < costs.size(); ++i) {
      auto& result = out->rules[i];
      if (costs[i].cost > 0) {
        Rule current = rules_[static_cast<size_t>(indices[i])];
        int64_t ready, latest;
        ReadConcurrency(current, now_ms, 0, ready, latest);
        RuleEvalResult info;
        RuleState ignored;
        EvaluateRule(current, 0, now_ms, ready, latest, &info, &ignored);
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
  for (size_t i = 0; i < costs.size(); ++i) {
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
    rec.entries.reserve(costs.size());
    for (size_t i = 0; i < costs.size(); ++i) {
      const Rule& r = rules_[static_cast<size_t>(indices[i])];
      rec.entries.push_back(LeaseRuleEntry{r.config.name, costs[i].cost, r.config.type == RuleType::kConcurrency});
    }
    expiry_heap_.Push(ExpiryEntry{rec.expire_ms, rec.seq, rec.lease_id});
    IndexLease(rec, 1);
    leases_.emplace(rec.lease_id, std::move(rec));
    out->lease_id = std::string(lease_id);

    for (size_t i = 0; i < costs.size(); ++i) {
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

  RuleConfig cfg;
  cfg.name = "default";
  cfg.type = RuleType::kGcra;
  cfg.limit = limit;
  cfg.period_ms = period_ms;
  cfg.burst = burst;

  int idx = FindRuleIndex("default");
  if (idx < 0 && rules_.size() >= max_rules) {
    return RlErr::kTooManyRules;
  }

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
  auto err = EvaluateRule(temp_rule, cost, now_ms, now_ms, now_ms, out, &next_state);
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

int64_t QuotaLimiter::ApplyQuotaDelta(Rule* rule, int64_t delta, int64_t now_ms, int64_t acquired_ms,
                                      int64_t reserved, int64_t* remaining_out) {
  const RuleConfig& cfg = rule->config;
  if (delta < 0) {
    // Refund only whole units still outstanding on this reservation. Time
    // already repaid cannot be used to undo a subsequent caller's charge.
    if (cfg.type == RuleType::kTokenBucket || cfg.type == RuleType::kGcra) {
      const auto rate = cfg.type == RuleType::kGcra ? cfg.limit : cfg.refill_rate;
      const auto elapsed = std::max<__int128>(0, static_cast<__int128>(now_ms) - acquired_ms);
      reserved = std::max<int64_t>(0, reserved - CeilDiv128(elapsed * rate, cfg.period_ms));
    }
    delta = std::max(delta, -reserved);
  }
  switch (cfg.type) {
    case RuleType::kGcra: {
      const GcraClock clock(*rule, now_ms);
      const auto max_tat = static_cast<__int128>(std::numeric_limits<int64_t>::max()) * clock.limit;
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
      const __int128 cur_scaled = rule->state.tokens_scaled;
      __int128 cap_scaled = static_cast<__int128>(cfg.limit) * kTokenScale;
      __int128 min_scaled = -static_cast<__int128>(cfg.max_debt) * kTokenScale;
      auto space = cap_scaled - cur_scaled;
      if (space > 0 && (rule->state.refill_remainder || rule->state.fractional_credit.numerator)) --space;
      delta = std::clamp(delta, ClampI64(-space / kTokenScale),
                         ClampI64((cur_scaled - min_scaled) / kTokenScale));
      const auto target = cur_scaled - static_cast<__int128>(delta) * kTokenScale;
      rule->state.tokens_scaled = ClampI64(target);
      if (target == cap_scaled) {
        rule->state.refill_remainder = 0;
        rule->state.fractional_credit = {};
      }
      *remaining_out = target <= 0 ? 0 : static_cast<int64_t>(target / kTokenScale);
      return delta;
    }

    case RuleType::kSlidingWindow: {
      int64_t win_start = 0;
      int64_t prev_cnt = 0;
      int64_t curr_cnt = 0;
      AdvanceSlidingWindow(cfg, rule->state, now_ms, &win_start, &prev_cnt, &curr_cnt);
      int64_t* count = &curr_cnt;
      if (delta < 0) {
        const auto age = static_cast<__int128>(win_start) - AlignWindow(acquired_ms, cfg.period_ms);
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

      __int128 raw_elapsed = static_cast<__int128>(now_ms) - static_cast<__int128>(win_start);
      int64_t elapsed = static_cast<int64_t>(std::clamp<__int128>(raw_elapsed, 0, cfg.period_ms));
      __int128 eff_scaled = static_cast<__int128>(prev_cnt) * (cfg.period_ms - elapsed) +
                            static_cast<__int128>(curr_cnt) * cfg.period_ms;
      __int128 limit_scaled = static_cast<__int128>(cfg.limit) * cfg.period_ms;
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
                           int64_t now_ms, SettleResult* out, bool replay) {
  if (!out || lease_id.empty()) return RlErr::kInvalidArg;
  *out = SettleResult{};

  std::vector<int> item_indices;
  item_indices.reserve(items.size());
  for (const auto& item : items) {
    if (mode == SettleMode::kActual && item.value < 0) return RlErr::kInvalidArg;
    int idx = FindRuleIndex(item.rule_name);
    if (idx < 0) return RlErr::kRuleNotFound;
    for (int prev : item_indices) {
      if (prev == idx) return RlErr::kDuplicateRule;
    }
    item_indices.push_back(idx);
  }

  auto it = leases_.find(lease_id);
  if (it == leases_.end() || it->second.expire_ms <= now_ms) {
    out->status = it == leases_.end() ? "not_found" : "expired";
    out->expired_leases_evicted = EvictExpiredLeases(now_ms);
    return RlErr::kOk;
  }

  // Validate all adjustments before freeing slots, including reuse of a
  // deleted or reset rule name and GCRA charges beyond the TAT horizon.
  const auto& entries = it->second.entries;
  std::vector<int64_t> reservations;
  reservations.reserve(items.size());
  for (size_t i = 0; i < items.size(); ++i) {
    const Rule& rule = rules_[static_cast<size_t>(item_indices[i])];
    auto entry = std::find_if(entries.begin(), entries.end(), [&](const LeaseRuleEntry& e) {
      return e.rule_name == rule.config.name;
    });
    // Pre-upgrade incremental AOFs could charge an unreserved rule.
    // New primary writes must have a surviving reservation, even if it is zero.
    if (entry == entries.end() && !replay) return RlErr::kUnreservedRule;
    const int64_t reserved = entry == entries.end() ? 0 : entry->reserved_cost;
    reservations.push_back(reserved);
    const auto delta = mode == SettleMode::kActual ? items[i].value - reserved : items[i].value;
    if (rule.config.type == RuleType::kGcra && delta > 0) {
      const GcraClock clock(rule, now_ms);
      if (!FitsMicros(now_ms) ||
          clock.base + delta * clock.interval > static_cast<__int128>(std::numeric_limits<int64_t>::max()) * clock.limit) {
        return RlErr::kInvalidArg;
      }
    }
  }

  out->expired_leases_evicted = EvictExpiredLeases(now_ms);
  IndexLease(it->second, -1);
  LeaseRecord rec = std::move(it->second);
  leases_.erase(it);
  if (leases_.empty()) {
    while (!expiry_heap_.empty()) expiry_heap_.Pop();
  } else if (expiry_heap_.size() > std::max<size_t>(64, leases_.size() * 4)) {
    RebuildExpiryHeap();
  }

  for (const auto& entry : rec.entries) {
    if (!entry.is_concurrency) continue;
    int idx = FindRuleIndex(entry.rule_name);
    if (idx >= 0) {
      Rule& r = rules_[static_cast<size_t>(idx)];
      r.state.active_slots = std::max<int64_t>(0, r.state.active_slots - entry.reserved_cost);
    }
  }

  for (size_t i = 0; i < items.size(); ++i) {
    const auto& item = items[i];
    Rule& r = rules_[static_cast<size_t>(item_indices[i])];
    if (r.config.type == RuleType::kConcurrency) continue;

    const auto reserved = reservations[i];
    const auto requested = mode == SettleMode::kActual ? item.value - reserved : item.value;
    int64_t remaining = 0;
    const auto delta = ApplyQuotaDelta(&r, requested, now_ms, rec.acquired_ms, reserved, &remaining);
    out->adjustments.push_back(SettleRuleDelta{r.config.name, delta, remaining});
  }

  out->settled = true;
  out->status = "settled";
  return RlErr::kOk;
}

RlErr QuotaLimiter::Release(std::string_view lease_id, bool refund_all, int64_t now_ms, SettleResult* out) {
  if (!out || lease_id.empty()) return RlErr::kInvalidArg;
  *out = SettleResult{};

  bool existed_before = false;
  bool expired_now = false;
  {
    auto it = leases_.find(lease_id);
    if (it != leases_.end()) {
      existed_before = true;
      expired_now = (it->second.expire_ms <= now_ms);
    }
  }

  out->expired_leases_evicted = EvictExpiredLeases(now_ms);

  if (!existed_before) {
    out->settled = false;
    out->status = "not_found";
    return RlErr::kOk;
  }
  if (expired_now) {
    out->settled = false;
    out->status = "expired";
    return RlErr::kOk;
  }

  auto it = leases_.find(lease_id);
  if (it == leases_.end()) {
    out->settled = false;
    out->status = "expired";
    return RlErr::kOk;
  }

  IndexLease(it->second, -1);
  LeaseRecord rec = std::move(it->second);
  leases_.erase(it);
  if (leases_.empty()) {
    while (!expiry_heap_.empty()) expiry_heap_.Pop();
  } else if (expiry_heap_.size() > std::max<size_t>(64, leases_.size() * 4)) {
    RebuildExpiryHeap();
  }

  for (const auto& entry : rec.entries) {
    int idx = FindRuleIndex(entry.rule_name);
    if (idx < 0) continue;
    Rule& r = rules_[static_cast<size_t>(idx)];
    if (entry.is_concurrency) {
      r.state.active_slots = std::max<int64_t>(0, r.state.active_slots - entry.reserved_cost);
    } else if (refund_all && entry.reserved_cost > 0) {
      int64_t remaining = 0;
      const auto delta = ApplyQuotaDelta(&r, -entry.reserved_cost, now_ms, rec.acquired_ms,
                                         entry.reserved_cost, &remaining);
      out->adjustments.push_back(SettleRuleDelta{r.config.name, delta, remaining});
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
  if (now_ms > std::numeric_limits<int64_t>::max() - new_ttl_ms) return RlErr::kInvalidArg;

  // Validate lease existence & expiry BEFORE mutating state so failing RL.RENEW is side-effect-free for replication.
  auto check_it = leases_.find(lease_id);
  if (check_it == leases_.end()) return RlErr::kLeaseNotFound;
  if (check_it->second.expire_ms <= now_ms) return RlErr::kLeaseExpired;

  uint64_t evicted = EvictExpiredLeases(now_ms);
  if (evicted_out) *evicted_out = evicted;

  auto it = leases_.find(lease_id);
  if (it == leases_.end()) return RlErr::kLeaseExpired;
  if (it->second.expire_ms == now_ms + new_ttl_ms) {
    *new_expire_ms = it->second.expire_ms;
    if (changed) *changed = evicted > 0;
    return RlErr::kOk;
  }
  if (changed) *changed = true;
  IndexLease(it->second, -1);
  it->second.expire_ms = now_ms + new_ttl_ms;
  IndexLease(it->second, 1);
  it->second.seq = AllocateLeaseSeq();
  expiry_heap_.Push(ExpiryEntry{it->second.expire_ms, it->second.seq, it->second.lease_id});
  if (expiry_heap_.size() > std::max<size_t>(64, leases_.size() * 4)) {
    RebuildExpiryHeap();
  }
  *new_expire_ms = it->second.expire_ms;
  return RlErr::kOk;
}

std::vector<RuleInfo> QuotaLimiter::Inspect(int64_t now_ms) const {
  std::vector<RuleInfo> out;
  out.reserve(rules_.size());
  for (const auto& r : rules_) {
    Rule temp = r;
    int64_t earliest_exp, latest_exp;
    ReadConcurrency(temp, now_ms, 0, earliest_exp, latest_exp);
    RuleEvalResult ev;
    RuleState dummy;
    EvaluateRule(temp, 0, now_ms, earliest_exp, latest_exp, &ev, &dummy);

    RuleInfo info;
    info.config = r.config;
    info.remaining = ev.remaining;
    info.reset_after_ms = ev.reset_after_ms;
    info.active_slots = (temp.config.type == RuleType::kConcurrency) ? temp.state.active_slots : 0;
    if (temp.config.type == RuleType::kTokenBucket && temp.state.initialized) {
      const __int128 cur_scaled = dummy.tokens_scaled;
      info.debt = cur_scaled < 0 ? static_cast<int64_t>((-cur_scaled + kTokenScale - 1) / kTokenScale) : 0;
    }
    out.push_back(std::move(info));
  }
  return out;
}

void QuotaLimiter::Clear() {
  rules_.clear();
  leases_.clear();
  RebuildLeaseIndexes();
  while (!expiry_heap_.empty()) expiry_heap_.Pop();
  next_lease_seq_ = 1;
}

uint64_t QuotaLimiter::AllocateLeaseSeq() {
  if (next_lease_seq_ == 0 || next_lease_seq_ == std::numeric_limits<uint64_t>::max()) {
    std::vector<LeaseRecord*> live;
    live.reserve(leases_.size());
    for (auto& [id, rec] : leases_) {
      (void)id;
      live.push_back(&rec);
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
    RebuildExpiryHeap();
  }
  return next_lease_seq_++;
}

void QuotaLimiter::RebuildExpiryHeap() {
  while (!expiry_heap_.empty()) expiry_heap_.Pop();
  for (const auto& [id, rec] : leases_) {
    expiry_heap_.Push(ExpiryEntry{rec.expire_ms, rec.seq, rec.lease_id});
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
      const __int128 cap = static_cast<__int128>(r.config.limit) * kTokenScale;
      const __int128 floor = -static_cast<__int128>(r.config.max_debt) * kTokenScale;
      const __int128 cur = static_cast<__int128>(r.state.tokens_scaled);
      if (cur < floor || cur > cap) return RlErr::kCorruptData;
      if (cur == cap && (r.state.refill_remainder != 0 || credit != FractionalCredit{})) {
        return RlErr::kCorruptData;
      }
    }
  }

  const uint64_t effective_next_seq = std::max<uint64_t>(1, next_seq);
  std::vector<__int128> expected_active_slots(rules.size(), 0);
  std::unordered_set<std::string_view> seen_leases;
  std::unordered_set<uint64_t> seen_seqs;
  seen_leases.reserve(leases.size());
  seen_seqs.reserve(leases.size());
  for (const auto& rec : leases) {
    if (rec.lease_id.empty() || rec.lease_id.size() > kMaxLeaseIdLen) return RlErr::kCorruptData;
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
        expected_active_slots[it->second] += static_cast<__int128>(e.reserved_cost);
      }
    }
  }

  for (size_t i = 0; i < rules.size(); ++i) {
    if (rules[i].config.type == RuleType::kConcurrency &&
        expected_active_slots[i] != static_cast<__int128>(rules[i].state.active_slots)) {
      return RlErr::kCorruptData;
    }
  }

  Clear();
  rules_.assign(std::make_move_iterator(rules.begin()), std::make_move_iterator(rules.end()));
  for (auto& rec : leases) {
    if (rec.entries.empty()) continue;  // Retire orphaned leases from older snapshots.
    RmString id = rec.lease_id;
    leases_.emplace(std::move(id), std::move(rec));
  }
  RebuildLeaseIndexes();
  next_lease_seq_ = std::max<uint64_t>(1, next_seq);
  RebuildExpiryHeap();
  return RlErr::kOk;
}

size_t QuotaLimiter::MemoryUsage() const {
  size_t bytes = sizeof(QuotaLimiter);
  bytes += rules_.capacity() * sizeof(Rule);
  for (const auto& r : rules_) {
    bytes += HeapBytes(r.config.name);
  }
  bytes += leases_.bucket_count() * sizeof(void*);
  bytes += lease_bytes_ + expiry_heap_.Bytes();
  constexpr size_t node = sizeof(Expiries::value_type) + 4 * sizeof(void*);
  bytes += lease_expiries_.size() * node;
  for (const auto& [name, deadlines] : slot_expiries_) {
    bytes += sizeof(SlotExpiries::value_type) + 4 * sizeof(void*) + HeapBytes(name) + deadlines.size() * node;
  }
  return bytes;
}

QuotaLimiter* QuotaLimiter::Clone() const {
  void* raw = RMAlloc(sizeof(QuotaLimiter));
  if (!raw) return nullptr;
  return new (raw) QuotaLimiter(*this);
}

}  // namespace gemini_ratelimit
