#include "rl_engine.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <limits>
#include <new>
#include <unordered_set>

#include "rm_alloc.h"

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
    state->tat_us = static_cast<int64_t>(tat / limit + (tat % limit > 0));
    state->tat_credit = static_cast<int64_t>(static_cast<__int128>(state->tat_us) * limit - tat);
    state->initialized = true;
  }
};

void RescaleCredit(Rule& rule, int64_t limit) {
  if (rule.config.limit != limit) {
    rule.state.tat_credit = static_cast<int64_t>(static_cast<__int128>(rule.state.tat_credit) * limit /
                                                 rule.config.limit);
  }
}

int64_t SaturatingAddI64(int64_t a, int64_t b) {
  return ClampI64(static_cast<__int128>(a) + static_cast<__int128>(b));
}

bool EqIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::toupper(static_cast<unsigned char>(a[i])) != std::toupper(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

bool IsReservedRuleName(std::string_view name) {
  static constexpr std::string_view kReserved[] = {
      "NOW", "LEASE", "TTL", "COST", "RULE", "ACTUAL", "ADJUST", "REFUND_ALL",
  };
  for (auto kw : kReserved) {
    if (EqIgnoreCase(name, kw)) return true;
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

__int128 RefillTokenBucket(const RuleConfig& cfg, const RuleState& st, int64_t now_ms, int64_t* new_last_refill_ms) {
  __int128 cap_scaled = static_cast<__int128>(cfg.limit) * kTokenScale;
  if (!st.initialized) {
    *new_last_refill_ms = now_ms;
    return cap_scaled;
  }
  __int128 cur = st.tokens_scaled;
  int64_t last_ms = st.last_refill_ms;
  if (now_ms > last_ms) {
    __int128 elapsed = static_cast<__int128>(now_ms) - static_cast<__int128>(last_ms);
    // Guard against __int128 overflow on huge elapsed * refill_rate * kTokenScale:
    // if elapsed >= period_ms and refill_rate >= (cap + max_debt), bucket is guaranteed full.
    __int128 max_needed = cap_scaled - cur;
    if (max_needed <= 0) {
      cur = cap_scaled;
      last_ms = now_ms;
    } else {
      __int128 rate_scaled = static_cast<__int128>(cfg.refill_rate) * kTokenScale;
      __int128 max_i128 = (static_cast<__int128>(1) << 126);
      __int128 added = 0;
      if (rate_scaled > 0 && elapsed > max_i128 / rate_scaled) {
        added = max_needed;
      } else {
        added = (elapsed * rate_scaled) / cfg.period_ms;
      }
      if (added > 0) {
        cur += added;
        if (cur > cap_scaled) cur = cap_scaled;
        last_ms = now_ms;
      }
    }
  }
  *new_last_refill_ms = last_ms;
  return cur;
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

RlErr QuotaLimiter::SetRule(const RuleConfig& cfg, uint32_t max_rules) {
  RlErr err = ValidateRuleConfig(cfg);
  if (err != RlErr::kOk) return err;

  int idx = FindRuleIndex(cfg.name);
  if (idx >= 0) {
    Rule& existing = rules_[static_cast<size_t>(idx)];
    bool same_type = (existing.config.type == cfg.type);
    if (same_type && cfg.type == RuleType::kGcra) RescaleCredit(existing, cfg.limit);
    existing.config = cfg;
    if (!same_type) {
      existing.state = RuleState{};
      for (auto& [id, rec] : leases_) {
        auto& entries = rec.entries;
        entries.erase(std::remove_if(entries.begin(), entries.end(),
                                     [&cfg](const LeaseRuleEntry& e) { return e.rule_name == cfg.name; }),
                      entries.end());
      }
    } else if (cfg.type == RuleType::kTokenBucket && existing.state.initialized) {
      __int128 cap_scaled = static_cast<__int128>(cfg.limit) * kTokenScale;
      __int128 min_scaled = -static_cast<__int128>(cfg.max_debt) * kTokenScale;
      if (existing.state.tokens_scaled > cap_scaled) {
        existing.state.tokens_scaled = ClampI64(cap_scaled);
      } else if (existing.state.tokens_scaled < min_scaled) {
        existing.state.tokens_scaled = ClampI64(min_scaled);
      }
    }
    return RlErr::kOk;
  }

  if (rules_.size() >= max_rules) return RlErr::kTooManyRules;

  Rule rule;
  rule.config = cfg;
  rule.state = RuleState{};
  rules_.push_back(std::move(rule));
  return RlErr::kOk;
}

RlErr QuotaLimiter::DeleteRule(std::string_view name) {
  int idx = FindRuleIndex(name);
  if (idx < 0) return RlErr::kRuleNotFound;

  rules_.erase(rules_.begin() + idx);
  for (auto& [id, rec] : leases_) {
    auto& entries = rec.entries;
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [name](const LeaseRuleEntry& e) { return e.rule_name == name; }),
                  entries.end());
  }
  return RlErr::kOk;
}

RlErr QuotaLimiter::Reset(std::string_view rule_name, int64_t /*now_ms*/) {
  if (rule_name.empty()) {
    for (auto& r : rules_) {
      r.state = RuleState{};
    }
    leases_.clear();
    while (!expiry_heap_.empty()) expiry_heap_.pop();
    return RlErr::kOk;
  }

  int idx = FindRuleIndex(rule_name);
  if (idx < 0) return RlErr::kRuleNotFound;
  rules_[static_cast<size_t>(idx)].state = RuleState{};
  for (auto& [id, rec] : leases_) {
    auto& entries = rec.entries;
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [rule_name](const LeaseRuleEntry& e) { return e.rule_name == rule_name; }),
                  entries.end());
  }
  return RlErr::kOk;
}

uint64_t QuotaLimiter::EvictExpiredLeases(int64_t now_ms) {
  uint64_t evicted = 0;
  while (!expiry_heap_.empty() && expiry_heap_.top().expire_ms <= now_ms) {
    ExpiryEntry top = expiry_heap_.top();
    expiry_heap_.pop();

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
    leases_.erase(it);
    ++evicted;
  }
  return evicted;
}

int64_t QuotaLimiter::EarliestConcurrencyExpiry(std::string_view rule_name, int64_t now_ms) const {
  int64_t earliest = std::numeric_limits<int64_t>::max();
  for (const auto& [id, rec] : leases_) {
    if (rec.expire_ms <= now_ms) continue;
    for (const auto& e : rec.entries) {
      if (e.is_concurrency && e.reserved_cost > 0 && e.rule_name == rule_name) {
        earliest = std::min(earliest, rec.expire_ms);
        break;
      }
    }
  }
  return earliest == std::numeric_limits<int64_t>::max() ? now_ms : earliest;
}

int64_t QuotaLimiter::LatestConcurrencyExpiry(std::string_view rule_name, int64_t now_ms) const {
  int64_t latest = now_ms;
  for (const auto& [id, rec] : leases_) {
    if (rec.expire_ms <= now_ms) continue;
    for (const auto& e : rec.entries) {
      if (e.is_concurrency && e.reserved_cost > 0 && e.rule_name == rule_name) {
        latest = std::max(latest, rec.expire_ms);
        break;
      }
    }
  }
  return latest;
}

void QuotaLimiter::EvaluateRule(const Rule& rule, int64_t cost, int64_t now_ms, int64_t earliest_conc_exp,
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
      if (eval_out->allowed) clock.Store(next, next_state);
      return;
    }

    case RuleType::kTokenBucket: {
      int64_t new_last_ms = now_ms;
      __int128 cur_scaled = RefillTokenBucket(cfg, rule.state, now_ms, &new_last_ms);
      __int128 cap_scaled = static_cast<__int128>(cfg.limit) * kTokenScale;
      __int128 cost_scaled = static_cast<__int128>(cost) * kTokenScale;

      if (cur_scaled >= cost_scaled) {
        __int128 rem_scaled = cur_scaled - cost_scaled;
        eval_out->allowed = true;
        eval_out->remaining = rem_scaled <= 0 ? 0 : static_cast<int64_t>(rem_scaled / kTokenScale);
        eval_out->retry_after_ms = 0;
        eval_out->reset_after_ms = CeilDiv128((cap_scaled - rem_scaled) * cfg.period_ms,
                                              static_cast<__int128>(cfg.refill_rate) * kTokenScale);
        next_state->tokens_scaled = ClampI64(rem_scaled);
        next_state->last_refill_ms = new_last_ms;
        next_state->initialized = true;
      } else {
        eval_out->allowed = false;
        eval_out->remaining = cur_scaled <= 0 ? 0 : static_cast<int64_t>(cur_scaled / kTokenScale);
        __int128 deficit = cost_scaled - cur_scaled;
        // A scaled cost can exceed int64. Check the largest representable
        // delay before multiplying by the period, even in 128-bit arithmetic.
        const __int128 rate = static_cast<__int128>(cfg.refill_rate) * kTokenScale;
        constexpr int64_t max_delay = std::numeric_limits<int64_t>::max();
        eval_out->retry_after_ms = deficit > rate * max_delay / cfg.period_ms
                                       ? max_delay : CeilDiv128(deficit * cfg.period_ms, rate);
        eval_out->reset_after_ms = CeilDiv128((cap_scaled - cur_scaled) * cfg.period_ms,
                                              static_cast<__int128>(cfg.refill_rate) * kTokenScale);
      }
      return;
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
      return;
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
            ClampI64(std::max<__int128>(1, static_cast<__int128>(earliest_conc_exp) - now_ms));
        eval_out->reset_after_ms =
            ClampI64(std::max<__int128>(0, static_cast<__int128>(latest_conc_exp) - now_ms));
      }
      return;
    }
  }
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

  std::unordered_map<std::string_view, int64_t> expired_conc_slots;
  size_t active_lease_count = leases_.size();
  bool lease_already_active = false;
  for (const auto& [id, rec] : leases_) {
    if (rec.expire_ms <= now_ms) {
      --active_lease_count;
      for (const auto& e : rec.entries) {
        if (e.is_concurrency) {
          expired_conc_slots[e.rule_name] += e.reserved_cost;
        }
      }
    } else if (!lease_id.empty() && id == lease_id) {
      lease_already_active = true;
    }
  }

  if (!dry_run && lease_already_active) {
    return RlErr::kDuplicateLease;
  }
  if (!dry_run && !lease_id.empty() && active_lease_count >= limits.max_leases) {
    return RlErr::kTooManyLeases;
  }

  std::vector<RuleState> next_states(costs.size());
  out->rules.resize(costs.size());
  out->allowed = true;
  out->retry_after_ms = 0;
  out->reset_after_ms = 0;

  for (size_t i = 0; i < costs.size(); ++i) {
    Rule temp_rule = rules_[static_cast<size_t>(indices[i])];
    if (temp_rule.config.type == RuleType::kConcurrency) {
      auto it = expired_conc_slots.find(temp_rule.config.name);
      if (it != expired_conc_slots.end()) {
        temp_rule.state.active_slots = std::max<int64_t>(0, temp_rule.state.active_slots - it->second);
      }
    }
    int64_t earliest_exp = (temp_rule.config.type == RuleType::kConcurrency)
                               ? EarliestConcurrencyExpiry(temp_rule.config.name, now_ms)
                               : now_ms;
    int64_t latest_exp = (temp_rule.config.type == RuleType::kConcurrency)
                             ? LatestConcurrencyExpiry(temp_rule.config.name, now_ms)
                             : now_ms;

    EvaluateRule(temp_rule, costs[i].cost, now_ms, earliest_exp, latest_exp, &out->rules[i], &next_states[i]);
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

  if (!out->allowed || dry_run) {
    return RlErr::kOk;
  }

  out->expired_leases_evicted = EvictExpiredLeases(now_ms);

  for (size_t i = 0; i < costs.size(); ++i) {
    rules_[static_cast<size_t>(indices[i])].state = next_states[i];
  }

  if (!lease_id.empty()) {
    int64_t ttl =
        lease_ttl_ms > 0 ? lease_ttl_ms : (conc_default_ttl > 0 ? conc_default_ttl : limits.default_lease_ttl_ms);
    LeaseRecord rec;
    rec.lease_id = lease_id;
    rec.acquired_ms = now_ms;
    rec.expire_ms = SaturatingAddI64(now_ms, ttl);
    rec.seq = next_lease_seq_++;
    rec.entries.reserve(costs.size());
    for (size_t i = 0; i < costs.size(); ++i) {
      const Rule& r = rules_[static_cast<size_t>(indices[i])];
      rec.entries.push_back(LeaseRuleEntry{r.config.name, costs[i].cost, r.config.type == RuleType::kConcurrency});
    }
    expiry_heap_.push(ExpiryEntry{rec.expire_ms, rec.seq, rec.lease_id});
    leases_.emplace(rec.lease_id, std::move(rec));
    out->lease_id = std::string(lease_id);

    for (size_t i = 0; i < costs.size(); ++i) {
      if (rules_[static_cast<size_t>(indices[i])].config.type == RuleType::kConcurrency) {
        out->rules[i].reset_after_ms = std::max(out->rules[i].reset_after_ms, ttl);
        out->reset_after_ms = std::max(out->reset_after_ms, out->rules[i].reset_after_ms);
      }
    }
  }

  return RlErr::kOk;
}

RlErr QuotaLimiter::Throttle(int64_t limit, int64_t period_ms, int64_t burst, int64_t cost, int64_t now_ms,
                             RuleEvalResult* out, uint32_t max_rules) {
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

  Rule temp_rule;
  bool overwriting_other_type = false;
  if (idx >= 0 && rules_[static_cast<size_t>(idx)].config.type == RuleType::kGcra) {
    temp_rule = rules_[static_cast<size_t>(idx)];
    RescaleCredit(temp_rule, limit);
    temp_rule.config = cfg;
  } else {
    temp_rule.config = cfg;
    if (idx >= 0) overwriting_other_type = true;
  }

  RuleState next_state;
  EvaluateRule(temp_rule, cost, now_ms, now_ms, now_ms, out, &next_state);
  if (out->allowed) {
    if (idx < 0) {
      temp_rule.state = next_state;
      rules_.push_back(std::move(temp_rule));
    } else {
      if (overwriting_other_type) {
        for (auto& [id, rec] : leases_) {
          auto& entries = rec.entries;
          entries.erase(std::remove_if(entries.begin(), entries.end(),
                                       [](const LeaseRuleEntry& e) { return e.rule_name == "default"; }),
                        entries.end());
        }
      }
      rules_[static_cast<size_t>(idx)].config = cfg;
      rules_[static_cast<size_t>(idx)].state = next_state;
    }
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
      delta = std::clamp(delta, ClampI64((clock.now - clock.base) / clock.interval),
                         ClampI64((max_tat - clock.base) / clock.interval));
      const auto tat = clock.base + delta * clock.interval;
      clock.Store(tat, &rule->state);
      *remaining_out = tat >= clock.deadline ? 0 : static_cast<int64_t>((clock.deadline - tat) / clock.interval);
      return delta;
    }

    case RuleType::kTokenBucket: {
      int64_t new_last_ms = now_ms;
      __int128 cur_scaled = RefillTokenBucket(cfg, rule->state, now_ms, &new_last_ms);
      __int128 cap_scaled = static_cast<__int128>(cfg.limit) * kTokenScale;
      __int128 min_scaled = -static_cast<__int128>(cfg.max_debt) * kTokenScale;
      delta = std::clamp(delta, ClampI64((cur_scaled - cap_scaled) / kTokenScale),
                         ClampI64((cur_scaled - min_scaled) / kTokenScale));
      const auto target = cur_scaled - static_cast<__int128>(delta) * kTokenScale;
      rule->state.tokens_scaled = ClampI64(target);
      rule->state.last_refill_ms = std::max(new_last_ms, now_ms);
      rule->state.initialized = true;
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
                           int64_t now_ms, SettleResult* out) {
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

  LeaseRecord rec = std::move(it->second);
  leases_.erase(it);
  if (leases_.empty()) {
    while (!expiry_heap_.empty()) expiry_heap_.pop();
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

    int64_t reserved = 0;
    for (const auto& e : rec.entries) {
      if (e.rule_name == std::string_view(item.rule_name)) {
        reserved = e.reserved_cost;
        break;
      }
    }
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

  LeaseRecord rec = std::move(it->second);
  leases_.erase(it);
  if (leases_.empty()) {
    while (!expiry_heap_.empty()) expiry_heap_.pop();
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
                          uint64_t* evicted_out) {
  if (lease_id.empty() || new_ttl_ms <= 0 || !new_expire_ms) return RlErr::kInvalidArg;
  if (evicted_out) *evicted_out = 0;

  // Validate lease existence & expiry BEFORE mutating state so failing RL.RENEW is side-effect-free for replication.
  auto check_it = leases_.find(lease_id);
  if (check_it == leases_.end()) return RlErr::kLeaseNotFound;
  if (check_it->second.expire_ms <= now_ms) return RlErr::kLeaseExpired;

  uint64_t evicted = EvictExpiredLeases(now_ms);
  if (evicted_out) *evicted_out = evicted;

  auto it = leases_.find(lease_id);
  if (it == leases_.end()) return RlErr::kLeaseExpired;

  it->second.expire_ms = SaturatingAddI64(now_ms, new_ttl_ms);
  it->second.seq = next_lease_seq_++;
  expiry_heap_.push(ExpiryEntry{it->second.expire_ms, it->second.seq, it->second.lease_id});
  if (expiry_heap_.size() > std::max<size_t>(64, leases_.size() * 4)) {
    RebuildExpiryHeap();
  }
  *new_expire_ms = it->second.expire_ms;
  return RlErr::kOk;
}

std::vector<RuleInfo> QuotaLimiter::Inspect(int64_t now_ms) const {
  std::unordered_map<std::string_view, int64_t> expired_conc;
  for (const auto& [id, rec] : leases_) {
    if (rec.expire_ms <= now_ms) {
      for (const auto& e : rec.entries) {
        if (e.is_concurrency) expired_conc[e.rule_name] += e.reserved_cost;
      }
    }
  }

  std::vector<RuleInfo> out;
  out.reserve(rules_.size());
  for (const auto& r : rules_) {
    Rule temp = r;
    if (temp.config.type == RuleType::kConcurrency) {
      auto it = expired_conc.find(temp.config.name);
      if (it != expired_conc.end()) {
        temp.state.active_slots = std::max<int64_t>(0, temp.state.active_slots - it->second);
      }
    }
    int64_t earliest_exp = (temp.config.type == RuleType::kConcurrency)
                               ? EarliestConcurrencyExpiry(temp.config.name, now_ms)
                               : now_ms;
    int64_t latest_exp =
        (temp.config.type == RuleType::kConcurrency) ? LatestConcurrencyExpiry(temp.config.name, now_ms) : now_ms;

    RuleEvalResult ev;
    RuleState dummy;
    EvaluateRule(temp, 0, now_ms, earliest_exp, latest_exp, &ev, &dummy);

    RuleInfo info;
    info.config = r.config;
    info.remaining = ev.remaining;
    info.reset_after_ms = ev.reset_after_ms;
    info.active_slots = (temp.config.type == RuleType::kConcurrency) ? temp.state.active_slots : 0;
    if (temp.config.type == RuleType::kTokenBucket && temp.state.initialized) {
      int64_t dummy_ms = now_ms;
      __int128 cur_scaled = RefillTokenBucket(temp.config, temp.state, now_ms, &dummy_ms);
      info.debt = cur_scaled < 0 ? static_cast<int64_t>((-cur_scaled + kTokenScale - 1) / kTokenScale) : 0;
    }
    out.push_back(std::move(info));
  }
  return out;
}

void QuotaLimiter::Clear() {
  rules_.clear();
  leases_.clear();
  while (!expiry_heap_.empty()) expiry_heap_.pop();
  next_lease_seq_ = 1;
}

void QuotaLimiter::RebuildExpiryHeap() {
  while (!expiry_heap_.empty()) expiry_heap_.pop();
  for (const auto& [id, rec] : leases_) {
    expiry_heap_.push(ExpiryEntry{rec.expire_ms, rec.seq, rec.lease_id});
  }
}

RlErr QuotaLimiter::RestoreState(std::vector<Rule> rules, std::vector<LeaseRecord> leases, uint64_t next_seq) {
  std::unordered_set<std::string_view> seen_rules;
  seen_rules.reserve(rules.size());
  for (const auto& r : rules) {
    if (ValidateRuleConfig(r.config) != RlErr::kOk) return RlErr::kCorruptData;
    if (!seen_rules.insert(r.config.name).second) return RlErr::kCorruptData;
    if (r.state.active_slots < 0 || r.state.prev_count < 0 || r.state.curr_count < 0) {
      return RlErr::kCorruptData;
    }
  }

  std::unordered_set<std::string_view> seen_leases;
  seen_leases.reserve(leases.size());
  for (const auto& rec : leases) {
    if (rec.lease_id.empty() || rec.lease_id.size() > kMaxLeaseIdLen) return RlErr::kCorruptData;
    if (!seen_leases.insert(rec.lease_id).second) return RlErr::kCorruptData;
    for (const auto& e : rec.entries) {
      if (e.reserved_cost < 0) return RlErr::kCorruptData;
    }
  }

  Clear();
  rules_.assign(std::make_move_iterator(rules.begin()), std::make_move_iterator(rules.end()));
  for (auto& rec : leases) {
    RmString id = rec.lease_id;
    leases_.emplace(std::move(id), std::move(rec));
  }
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
  for (const auto& [id, rec] : leases_) {
    bytes += sizeof(LeaseMap::value_type) + sizeof(void*) + HeapBytes(id) + HeapBytes(rec.lease_id);
    bytes += rec.entries.capacity() * sizeof(LeaseRuleEntry);
    for (const auto& e : rec.entries) {
      bytes += HeapBytes(e.rule_name);
    }
  }
  bytes += expiry_heap_.Entries().capacity() * sizeof(ExpiryEntry);
  for (const auto& entry : expiry_heap_.Entries()) bytes += HeapBytes(entry.lease_id);
  return bytes;
}

QuotaLimiter* QuotaLimiter::Clone() const {
  void* raw = RMAlloc(sizeof(QuotaLimiter));
  if (!raw) return nullptr;
  return new (raw) QuotaLimiter(*this);
}

}  // namespace gemini_ratelimit
