#include "rl_engine.h"

#include <algorithm>
#include <limits>
#include <new>
#include <unordered_set>

#include "rm_alloc.h"

namespace gemini_ratelimit {

namespace {

int64_t CeilDiv128(__int128 num, __int128 den) {
  if (num <= 0 || den <= 0) return 0;
  __int128 q = (num + den - 1) / den;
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

int64_t AlignWindow(int64_t now_ms, int64_t period_ms) {
  if (now_ms >= 0) {
    return (now_ms / period_ms) * period_ms;
  }
  int64_t q = (now_ms - period_ms + 1) / period_ms;
  return q * period_ms;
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
    __int128 elapsed = static_cast<__int128>(now_ms - last_ms);
    __int128 added = (elapsed * static_cast<__int128>(cfg.refill_rate) * kTokenScale) / cfg.period_ms;
    if (added > 0) {
      cur += added;
      if (cur > cap_scaled) cur = cap_scaled;
      // Advance last_refill_ms only by the exact time accounted for to prevent sub-ms refill loss.
      __int128 consumed_ms = (added * cfg.period_ms) / (static_cast<__int128>(cfg.refill_rate) * kTokenScale);
      if (cur == cap_scaled) {
        last_ms = now_ms;
      } else {
        last_ms += static_cast<int64_t>(consumed_ms);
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
  if (win <= st.window_start_ms) {
    *win_start = st.window_start_ms;
    *prev_cnt = st.prev_count;
    *curr_cnt = st.curr_count;
  } else if (win == st.window_start_ms + cfg.period_ms) {
    *win_start = win;
    *prev_cnt = st.curr_count;
    *curr_cnt = 0;
  } else {
    *win_start = win;
    *prev_cnt = 0;
    *curr_cnt = 0;
  }
}

}  // namespace

RlErr QuotaLimiter::ValidateRuleConfig(const RuleConfig& cfg) {
  if (cfg.name.empty() || cfg.name.size() > 128) return RlErr::kInvalidArg;
  switch (cfg.type) {
    case RuleType::kGcra:
      if (cfg.limit <= 0 || cfg.period_ms <= 0 || cfg.burst <= 0) return RlErr::kInvalidArg;
      return RlErr::kOk;
    case RuleType::kTokenBucket:
      if (cfg.limit <= 0 || cfg.refill_rate <= 0 || cfg.period_ms <= 0 || cfg.max_debt < 0) {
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
    existing.config = cfg;
    if (!same_type) {
      existing.state = RuleState{};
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
  // Strip references to this rule from active leases.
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
    // Ignore stale heap entries from renewed leases.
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
      if (e.is_concurrency && e.rule_name == rule_name) {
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
      if (e.is_concurrency && e.rule_name == rule_name) {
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
      __int128 now_us = static_cast<__int128>(now_ms) * 1000;
      __int128 period_us = static_cast<__int128>(cfg.period_ms) * 1000;
      __int128 dvt_us = (static_cast<__int128>(cfg.burst) * period_us) / cfg.limit;
      __int128 inc_us = (static_cast<__int128>(cost) * period_us) / cfg.limit;
      if (cost > 0 && inc_us == 0) inc_us = 1;

      __int128 base_tat = rule.state.initialized ? std::max<__int128>(rule.state.tat_us, now_us) : now_us;
      __int128 new_tat = base_tat + inc_us;
      __int128 allow_at = new_tat - dvt_us;

      if (now_us >= allow_at) {
        eval_out->allowed = true;
        __int128 diff_us = dvt_us - (new_tat - now_us);
        eval_out->remaining =
            diff_us <= 0 ? 0 : static_cast<int64_t>((diff_us * cfg.limit) / period_us);
        eval_out->retry_after_ms = 0;
        eval_out->reset_after_ms = CeilDiv128(new_tat - now_us, 1000);
        next_state->tat_us = ClampI64(new_tat);
        next_state->initialized = true;
      } else {
        eval_out->allowed = false;
        __int128 cur_diff_us = dvt_us - (base_tat - now_us);
        eval_out->remaining =
            cur_diff_us <= 0 ? 0 : static_cast<int64_t>((cur_diff_us * cfg.limit) / period_us);
        eval_out->retry_after_ms = CeilDiv128(allow_at - now_us, 1000);
        eval_out->reset_after_ms = CeilDiv128(base_tat - now_us, 1000);
      }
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
        eval_out->reset_after_ms =
            CeilDiv128((cap_scaled - rem_scaled) * cfg.period_ms, static_cast<__int128>(cfg.refill_rate) * kTokenScale);
        next_state->tokens_scaled = ClampI64(rem_scaled);
        next_state->last_refill_ms = new_last_ms;
        next_state->initialized = true;
      } else {
        eval_out->allowed = false;
        eval_out->remaining = cur_scaled <= 0 ? 0 : static_cast<int64_t>(cur_scaled / kTokenScale);
        __int128 deficit = cost_scaled - cur_scaled;
        eval_out->retry_after_ms =
            CeilDiv128(deficit * cfg.period_ms, static_cast<__int128>(cfg.refill_rate) * kTokenScale);
        eval_out->reset_after_ms =
            CeilDiv128((cap_scaled - cur_scaled) * cfg.period_ms, static_cast<__int128>(cfg.refill_rate) * kTokenScale);
      }
      return;
    }

    case RuleType::kSlidingWindow: {
      int64_t win_start = 0;
      int64_t prev_cnt = 0;
      int64_t curr_cnt = 0;
      AdvanceSlidingWindow(cfg, rule.state, now_ms, &win_start, &prev_cnt, &curr_cnt);

      int64_t elapsed = std::clamp<int64_t>(now_ms - win_start, 0, cfg.period_ms);
      __int128 prev_weight = cfg.period_ms - elapsed;
      __int128 eff_scaled = static_cast<__int128>(prev_cnt) * prev_weight +
                            static_cast<__int128>(curr_cnt) * cfg.period_ms;
      __int128 limit_scaled = static_cast<__int128>(cfg.limit) * cfg.period_ms;
      __int128 cost_scaled = static_cast<__int128>(cost) * cfg.period_ms;

      if (eff_scaled + cost_scaled <= limit_scaled) {
        __int128 new_eff = eff_scaled + cost_scaled;
        eval_out->allowed = true;
        eval_out->remaining = static_cast<int64_t>((limit_scaled - new_eff) / cfg.period_ms);
        eval_out->retry_after_ms = 0;
        eval_out->reset_after_ms = (curr_cnt + cost > 0 || prev_cnt > 0) ? (cfg.period_ms - elapsed) : 0;
        next_state->window_start_ms = win_start;
        next_state->prev_count = prev_cnt;
        next_state->curr_count = curr_cnt + cost;
        next_state->initialized = true;
      } else {
        eval_out->allowed = false;
        eval_out->remaining =
            eff_scaled >= limit_scaled ? 0 : static_cast<int64_t>((limit_scaled - eff_scaled) / cfg.period_ms);
        if (prev_cnt > 0 && curr_cnt + cost <= cfg.limit) {
          __int128 excess = eff_scaled + cost_scaled - limit_scaled;
          eval_out->retry_after_ms = std::min<int64_t>(cfg.period_ms - elapsed, CeilDiv128(excess, prev_cnt));
        } else {
          eval_out->retry_after_ms = std::max<int64_t>(1, cfg.period_ms - elapsed);
        }
        eval_out->reset_after_ms = cfg.period_ms - elapsed;
      }
      return;
    }

    case RuleType::kConcurrency: {
      int64_t active = rule.state.active_slots;
      if (active + cost <= cfg.limit) {
        eval_out->allowed = true;
        eval_out->remaining = cfg.limit - (active + cost);
        eval_out->retry_after_ms = 0;
        eval_out->reset_after_ms = std::max<int64_t>(0, latest_conc_exp - now_ms);
        next_state->active_slots = active + cost;
        next_state->initialized = true;
      } else {
        eval_out->allowed = false;
        eval_out->remaining = std::max<int64_t>(0, cfg.limit - active);
        eval_out->retry_after_ms = std::max<int64_t>(1, earliest_conc_exp - now_ms);
        eval_out->reset_after_ms = std::max<int64_t>(0, latest_conc_exp - now_ms);
      }
      return;
    }
  }
}

RlErr QuotaLimiter::Acquire(const std::vector<RuleCost>& costs, std::string_view lease_id, int64_t lease_ttl_ms,
                            int64_t now_ms, bool dry_run, const LimiterLimits& limits, AcquireResult* out) {
  if (!out || costs.empty()) return RlErr::kInvalidArg;
  *out = AcquireResult{};

  // Validate costs and resolve indices without mutating yet.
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

  // Compute effective active_slots considering leases expired at now_ms without mutating on dry_run or rejection.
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

  // Phase 1: Evaluate every requested rule.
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

  // Phase 2: Commit only if allowed and not dry_run.
  if (!out->allowed || dry_run) {
    return RlErr::kOk;
  }

  // Actually evict expired leases now that we are committing.
  out->expired_leases_evicted = EvictExpiredLeases(now_ms);

  for (size_t i = 0; i < costs.size(); ++i) {
    rules_[static_cast<size_t>(indices[i])].state = next_states[i];
  }

  if (!lease_id.empty()) {
    int64_t ttl = lease_ttl_ms > 0 ? lease_ttl_ms : (conc_default_ttl > 0 ? conc_default_ttl : limits.default_lease_ttl_ms);
    LeaseRecord rec;
    rec.lease_id = std::string(lease_id);
    rec.acquired_ms = now_ms;
    rec.expire_ms = now_ms + ttl;
    rec.seq = next_lease_seq_++;
    rec.entries.reserve(costs.size());
    for (size_t i = 0; i < costs.size(); ++i) {
      const Rule& r = rules_[static_cast<size_t>(indices[i])];
      rec.entries.push_back(
          LeaseRuleEntry{r.config.name, costs[i].cost, r.config.type == RuleType::kConcurrency});
    }
    expiry_heap_.push(ExpiryEntry{rec.expire_ms, rec.seq, rec.lease_id});
    leases_.emplace(rec.lease_id, std::move(rec));
    out->lease_id = std::string(lease_id);

    // Update reset_after_ms for concurrency rules with the newly added lease.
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
                             RuleEvalResult* out) {
  if (!out || limit <= 0 || period_ms <= 0 || burst <= 0 || cost < 0) return RlErr::kInvalidArg;

  RuleConfig cfg;
  cfg.name = "default";
  cfg.type = RuleType::kGcra;
  cfg.limit = limit;
  cfg.period_ms = period_ms;
  cfg.burst = burst;

  int idx = FindRuleIndex("default");
  Rule temp_rule;
  if (idx >= 0 && rules_[static_cast<size_t>(idx)].config.type == RuleType::kGcra) {
    temp_rule = rules_[static_cast<size_t>(idx)];
    temp_rule.config = cfg;
  } else {
    temp_rule.config = cfg;
  }

  RuleState next_state;
  EvaluateRule(temp_rule, cost, now_ms, now_ms, now_ms, out, &next_state);
  if (out->allowed) {
    if (idx < 0) {
      temp_rule.state = next_state;
      rules_.push_back(std::move(temp_rule));
    } else {
      rules_[static_cast<size_t>(idx)].config = cfg;
      rules_[static_cast<size_t>(idx)].state = next_state;
    }
  }
  return RlErr::kOk;
}

int64_t QuotaLimiter::ApplyQuotaDelta(Rule* rule, int64_t delta, int64_t now_ms, int64_t* remaining_out) {
  const RuleConfig& cfg = rule->config;
  switch (cfg.type) {
    case RuleType::kGcra: {
      __int128 now_us = static_cast<__int128>(now_ms) * 1000;
      __int128 period_us = static_cast<__int128>(cfg.period_ms) * 1000;
      __int128 dvt_us = (static_cast<__int128>(cfg.burst) * period_us) / cfg.limit;
      __int128 base_tat = rule->state.initialized ? std::max<__int128>(rule->state.tat_us, now_us) : now_us;
      __int128 delta_us = (static_cast<__int128>(delta) * period_us) / cfg.limit;
      __int128 new_tat = std::max<__int128>(now_us, base_tat + delta_us);
      rule->state.tat_us = ClampI64(new_tat);
      rule->state.initialized = true;
      __int128 diff_us = dvt_us - (new_tat - now_us);
      *remaining_out = diff_us <= 0 ? 0 : static_cast<int64_t>((diff_us * cfg.limit) / period_us);
      return delta;
    }

    case RuleType::kTokenBucket: {
      int64_t new_last_ms = now_ms;
      __int128 cur_scaled = RefillTokenBucket(cfg, rule->state, now_ms, &new_last_ms);
      __int128 cap_scaled = static_cast<__int128>(cfg.limit) * kTokenScale;
      __int128 min_scaled = -static_cast<__int128>(cfg.max_debt) * kTokenScale;
      __int128 target = cur_scaled - static_cast<__int128>(delta) * kTokenScale;
      if (target > cap_scaled) target = cap_scaled;
      if (target < min_scaled) target = min_scaled;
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
      int64_t new_curr = std::max<int64_t>(0, curr_cnt + delta);
      rule->state.window_start_ms = win_start;
      rule->state.prev_count = prev_cnt;
      rule->state.curr_count = new_curr;
      rule->state.initialized = true;

      int64_t elapsed = std::clamp<int64_t>(now_ms - win_start, 0, cfg.period_ms);
      __int128 eff_scaled = static_cast<__int128>(prev_cnt) * (cfg.period_ms - elapsed) +
                            static_cast<__int128>(new_curr) * cfg.period_ms;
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

  for (const auto& item : items) {
    if (mode == SettleMode::kActual && item.value < 0) return RlErr::kInvalidArg;
    if (FindRuleIndex(item.rule_name) < 0) return RlErr::kRuleNotFound;
  }

  // Check if the lease exists before eviction so we can distinguish "expired" vs "not_found".
  bool existed_before = false;
  bool expired_now = false;
  {
    auto it = leases_.find(std::string(lease_id));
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

  auto it = leases_.find(std::string(lease_id));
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

  // Release any concurrency slots held by this lease.
  for (const auto& entry : rec.entries) {
    if (!entry.is_concurrency) continue;
    int idx = FindRuleIndex(entry.rule_name);
    if (idx >= 0) {
      Rule& r = rules_[static_cast<size_t>(idx)];
      r.state.active_slots = std::max<int64_t>(0, r.state.active_slots - entry.reserved_cost);
    }
  }

  // Apply quota adjustments for requested rules.
  for (const auto& item : items) {
    int idx = FindRuleIndex(item.rule_name);
    if (idx < 0) continue;
    Rule& r = rules_[static_cast<size_t>(idx)];
    if (r.config.type == RuleType::kConcurrency) continue;

    int64_t delta = item.value;
    if (mode == SettleMode::kActual) {
      int64_t reserved = 0;
      for (const auto& e : rec.entries) {
        if (e.rule_name == item.rule_name) {
          reserved = e.reserved_cost;
          break;
        }
      }
      delta = item.value - reserved;
    }

    int64_t remaining = 0;
    ApplyQuotaDelta(&r, delta, now_ms, &remaining);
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
    auto it = leases_.find(std::string(lease_id));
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

  auto it = leases_.find(std::string(lease_id));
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
      ApplyQuotaDelta(&r, -entry.reserved_cost, now_ms, &remaining);
      out->adjustments.push_back(SettleRuleDelta{r.config.name, -entry.reserved_cost, remaining});
    }
  }

  out->settled = true;
  out->status = "settled";
  return RlErr::kOk;
}

RlErr QuotaLimiter::Renew(std::string_view lease_id, int64_t new_ttl_ms, int64_t now_ms, int64_t* new_expire_ms,
                          uint64_t* evicted_out) {
  if (lease_id.empty() || new_ttl_ms <= 0 || !new_expire_ms) return RlErr::kInvalidArg;

  bool existed_before = false;
  bool expired_now = false;
  {
    auto it = leases_.find(std::string(lease_id));
    if (it != leases_.end()) {
      existed_before = true;
      expired_now = (it->second.expire_ms <= now_ms);
    }
  }

  uint64_t evicted = EvictExpiredLeases(now_ms);
  if (evicted_out) *evicted_out = evicted;

  if (!existed_before) return RlErr::kLeaseNotFound;
  if (expired_now) return RlErr::kLeaseExpired;

  auto it = leases_.find(std::string(lease_id));
  if (it == leases_.end()) return RlErr::kLeaseExpired;

  it->second.expire_ms = now_ms + new_ttl_ms;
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
  for (const auto& r : rules) {
    RlErr err = ValidateRuleConfig(r.config);
    if (err != RlErr::kOk) return err;
  }
  Clear();
  rules_ = std::move(rules);
  for (auto& rec : leases) {
    std::string id = rec.lease_id;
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
    bytes += r.config.name.capacity();
  }
  bytes += leases_.bucket_count() * sizeof(void*);
  for (const auto& [id, rec] : leases_) {
    bytes += sizeof(std::pair<const std::string, LeaseRecord>) + id.capacity() + rec.lease_id.capacity();
    bytes += rec.entries.capacity() * sizeof(LeaseRuleEntry);
    for (const auto& e : rec.entries) {
      bytes += e.rule_name.capacity();
    }
  }
  bytes += expiry_heap_.size() * (sizeof(ExpiryEntry) + 24);
  return bytes;
}

QuotaLimiter* QuotaLimiter::Clone() const {
  void* raw = RMAlloc(sizeof(QuotaLimiter));
  if (!raw) return nullptr;
  return new (raw) QuotaLimiter(*this);
}

}  // namespace gemini_ratelimit
