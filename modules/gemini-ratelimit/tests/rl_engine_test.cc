#include <gtest/gtest.h>

#include <limits>

#include "rl_engine.h"

using namespace gemini_ratelimit;

namespace {

RuleConfig MakeGcra(const std::string& name, int64_t limit, int64_t period_ms, int64_t burst) {
  RuleConfig c;
  c.name = name;
  c.type = RuleType::kGcra;
  c.limit = limit;
  c.period_ms = period_ms;
  c.burst = burst;
  return c;
}

RuleConfig MakeTokenBucket(const std::string& name, int64_t cap, int64_t refill, int64_t period_ms,
                           int64_t max_debt = 0) {
  RuleConfig c;
  c.name = name;
  c.type = RuleType::kTokenBucket;
  c.limit = cap;
  c.refill_rate = refill;
  c.period_ms = period_ms;
  c.max_debt = max_debt;
  return c;
}

RuleConfig MakeSlidingWindow(const std::string& name, int64_t limit, int64_t period_ms) {
  RuleConfig c;
  c.name = name;
  c.type = RuleType::kSlidingWindow;
  c.limit = limit;
  c.period_ms = period_ms;
  return c;
}

RuleConfig MakeConcurrency(const std::string& name, int64_t limit, int64_t default_ttl_ms = 30000) {
  RuleConfig c;
  c.name = name;
  c.type = RuleType::kConcurrency;
  c.limit = limit;
  c.default_ttl_ms = default_ttl_ms;
  return c;
}

}  // namespace

TEST(RlEngineTest, ExtremePeriodsAndCostsSaturateWithoutWrapping) {
  QuotaLimiter lim;
  constexpr int64_t max = std::numeric_limits<int64_t>::max();
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("tb", 1, 1, max)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeSlidingWindow("sw", max, max)), RlErr::kOk);
  AcquireResult result;
  LimiterLimits limits;
  ASSERT_EQ(lim.Acquire({{"tb", max}}, "", 0, 0, false, limits, &result), RlErr::kOk);
  EXPECT_FALSE(result.allowed);
  EXPECT_EQ(result.retry_after_ms, max);
  ASSERT_EQ(lim.Acquire({{"sw", max}}, "a", 100, 0, false, limits, &result), RlErr::kOk);
  EXPECT_TRUE(result.allowed);
  ASSERT_EQ(lim.Acquire({{"sw", max}}, "", 0, 0, false, limits, &result), RlErr::kOk);
  EXPECT_FALSE(result.allowed);
  EXPECT_EQ(result.retry_after_ms, max);
}

TEST(RlEngineTest, FractionalMicrosecondsPreserveBurstAndRefill) {
  for (int64_t rate : {600000, 1500000}) {
    QuotaLimiter lim;
    RuleEvalResult result;
    for (int now = 0; now < 4; ++now) {
      int allowed = 0;
      for (int i = 0; i < 2 * rate / 1000; ++i) {
        ASSERT_EQ(lim.Throttle(rate, 1000, rate / 1000, 1, now, &result), RlErr::kOk);
        allowed += result.allowed;
      }
      EXPECT_EQ(allowed, rate / 1000);
      EXPECT_EQ(result.remaining, 0);
      EXPECT_EQ(result.retry_after_ms, 1);
    }
  }
}

TEST(RlEngineTest, GcraBurstAndRecovery) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeGcra("rpm", 60, 60000, 10)), RlErr::kOk);

  LimiterLimits limits;
  AcquireResult res;
  // Consume full burst of 10 at t=1000
  ASSERT_EQ(lim.Acquire({{"rpm", 10}}, "", 0, 1000, false, limits, &res), RlErr::kOk);
  EXPECT_TRUE(res.allowed);
  EXPECT_EQ(res.rules[0].remaining, 0);
  EXPECT_EQ(res.rules[0].retry_after_ms, 0);
  EXPECT_EQ(res.rules[0].reset_after_ms, 10000);

  // Next request at t=1000 is rejected with retry_after_ms == 1000
  ASSERT_EQ(lim.Acquire({{"rpm", 1}}, "", 0, 1000, false, limits, &res), RlErr::kOk);
  EXPECT_FALSE(res.allowed);
  EXPECT_EQ(res.blocking_rule, "rpm");
  EXPECT_EQ(res.retry_after_ms, 1000);

  // At t=1999 still rejected (retry_after_ms == 1)
  ASSERT_EQ(lim.Acquire({{"rpm", 1}}, "", 0, 1999, false, limits, &res), RlErr::kOk);
  EXPECT_FALSE(res.allowed);
  EXPECT_EQ(res.retry_after_ms, 1);

  // At t=2000 allowed!
  ASSERT_EQ(lim.Acquire({{"rpm", 1}}, "", 0, 2000, false, limits, &res), RlErr::kOk);
  EXPECT_TRUE(res.allowed);
  EXPECT_EQ(res.rules[0].remaining, 0);
}

TEST(RlEngineTest, TokenBucketRefillAndDebtSettlement) {
  QuotaLimiter lim;
  // 10000 tokens capacity, 10000 tokens/60s, max_debt 5000
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("tpm", 10000, 10000, 60000, 5000)), RlErr::kOk);

  LimiterLimits limits;
  AcquireResult acq;
  // Reserve 8000 tokens with lease
  ASSERT_EQ(lim.Acquire({{"tpm", 8000}}, "req1", 30000, 1000, false, limits, &acq), RlErr::kOk);
  EXPECT_TRUE(acq.allowed);
  EXPECT_EQ(acq.rules[0].remaining, 2000);

  // Settle with actual=3000 -> refunds 5000 tokens -> remaining = 7000
  SettleResult settle;
  ASSERT_EQ(lim.Settle("req1", SettleMode::kActual, {{"tpm", 3000}}, 1000, &settle), RlErr::kOk);
  EXPECT_TRUE(settle.settled);
  EXPECT_EQ(settle.status, "settled");
  ASSERT_EQ(settle.adjustments.size(), 1u);
  EXPECT_EQ(settle.adjustments[0].delta, -5000);
  EXPECT_EQ(settle.adjustments[0].remaining, 7000);

  // Idempotent second settle returns not_found and does not double-refund
  ASSERT_EQ(lim.Settle("req1", SettleMode::kActual, {{"tpm", 3000}}, 1000, &settle), RlErr::kOk);
  EXPECT_FALSE(settle.settled);
  EXPECT_EQ(settle.status, "not_found");

  // Reserve 7000, then actual=10000 -> goes 3000 into debt (within max_debt=5000)
  ASSERT_EQ(lim.Acquire({{"tpm", 7000}}, "req2", 30000, 1000, false, limits, &acq), RlErr::kOk);
  EXPECT_TRUE(acq.allowed);
  ASSERT_EQ(lim.Settle("req2", SettleMode::kActual, {{"tpm", 10000}}, 1000, &settle), RlErr::kOk);
  EXPECT_TRUE(settle.settled);
  EXPECT_EQ(settle.adjustments[0].delta, 3000);
  EXPECT_EQ(settle.adjustments[0].remaining, 0);

  auto info = lim.Inspect(1000);
  ASSERT_EQ(info.size(), 1u);
  EXPECT_EQ(info[0].debt, 3000);

  // At t=1000, requesting 1000 tokens requires waiting for 4000 tokens to refill = 24000ms
  ASSERT_EQ(lim.Acquire({{"tpm", 1000}}, "", 0, 1000, false, limits, &acq), RlErr::kOk);
  EXPECT_FALSE(acq.allowed);
  EXPECT_EQ(acq.retry_after_ms, 24000);

  // At t=25000 (24s later), 4000 tokens refilled -> balance is +1000 -> allowed!
  ASSERT_EQ(lim.Acquire({{"tpm", 1000}}, "", 0, 25000, false, limits, &acq), RlErr::kOk);
  EXPECT_TRUE(acq.allowed);
  EXPECT_EQ(acq.rules[0].remaining, 0);
}

TEST(RlEngineTest, SlidingWindowWeightedTransition) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeSlidingWindow("rpd", 10, 10000)), RlErr::kOk);

  LimiterLimits limits;
  AcquireResult res;
  // Fill window [0, 10000) with 10 requests at t=5000
  ASSERT_EQ(lim.Acquire({{"rpd", 10}}, "", 0, 5000, false, limits, &res), RlErr::kOk);
  EXPECT_TRUE(res.allowed);
  EXPECT_EQ(res.rules[0].remaining, 0);

  // At t=15000 (halfway into next window [10000, 20000)), prev_count=10 has weight 0.5 -> effective=5
  ASSERT_EQ(lim.Acquire({{"rpd", 5}}, "", 0, 15000, false, limits, &res), RlErr::kOk);
  EXPECT_TRUE(res.allowed);
  EXPECT_EQ(res.rules[0].remaining, 0);

  // 1 more at t=15000 is rejected; needs prev weight to drop by 1/10 = 1000ms
  ASSERT_EQ(lim.Acquire({{"rpd", 1}}, "", 0, 15000, false, limits, &res), RlErr::kOk);
  EXPECT_FALSE(res.allowed);
  EXPECT_EQ(res.retry_after_ms, 1000);

  // At t=16000, allowed!
  ASSERT_EQ(lim.Acquire({{"rpd", 1}}, "", 0, 16000, false, limits, &res), RlErr::kOk);
  EXPECT_TRUE(res.allowed);
}

TEST(RlEngineTest, CompositeAllOrNothingAndConcurrencyLeaseLifecycle) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeGcra("rpm", 60, 60000, 5)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("tpm", 10000, 10000, 60000, 2000)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeConcurrency("conc", 2, 10000)), RlErr::kOk);

  LimiterLimits limits;
  AcquireResult res;

  // Missing lease_id when acquiring CONCURRENCY fails with kLeaseRequired
  EXPECT_EQ(lim.Acquire({{"rpm", 1}, {"tpm", 2000}, {"conc", 1}}, "", 0, 1000, false, limits, &res),
            RlErr::kLeaseRequired);

  // Acquire 1st composite request
  ASSERT_EQ(lim.Acquire({{"rpm", 1}, {"tpm", 4000}, {"conc", 1}}, "L1", 5000, 1000, false, limits, &res), RlErr::kOk);
  EXPECT_TRUE(res.allowed);
  EXPECT_EQ(lim.ActiveLeaseCount(), 1u);

  // Acquire 2nd composite request
  ASSERT_EQ(lim.Acquire({{"rpm", 1}, {"tpm", 4000}, {"conc", 1}}, "L2", 8000, 1000, false, limits, &res), RlErr::kOk);
  EXPECT_TRUE(res.allowed);
  EXPECT_EQ(lim.ActiveLeaseCount(), 2u);

  // 3rd request fails on CONCURRENCY -> RPM and TPM must NOT be deducted!
  ASSERT_EQ(lim.Acquire({{"rpm", 1}, {"tpm", 1000}, {"conc", 1}}, "L3", 5000, 1000, false, limits, &res), RlErr::kOk);
  EXPECT_FALSE(res.allowed);
  EXPECT_EQ(res.blocking_rule, "conc");
  EXPECT_EQ(res.retry_after_ms, 5000);  // L1 expires at 6000 (5000ms from 1000)

  // Verify RPM still has 3 remaining and TPM still has 2000 remaining
  auto info = lim.Inspect(1000);
  EXPECT_EQ(info[0].remaining, 3);
  EXPECT_EQ(info[1].remaining, 2000);
  EXPECT_EQ(info[2].active_slots, 2);

  // Renew L1 to expire at 1000 + 15000 = 16000
  int64_t new_exp = 0;
  ASSERT_EQ(lim.Renew("L1", 15000, 2000, &new_exp), RlErr::kOk);
  EXPECT_EQ(new_exp, 17000);

  // At t=9000, L2 (expired at 9000) is auto-evicted, freeing 1 slot; L1 still active until 17000
  ASSERT_EQ(lim.Acquire({{"rpm", 1}, {"tpm", 1000}, {"conc", 1}}, "L3", 5000, 9000, false, limits, &res), RlErr::kOk);
  EXPECT_TRUE(res.allowed);
  EXPECT_EQ(res.expired_leases_evicted, 1u);
  EXPECT_EQ(lim.ActiveLeaseCount(), 2u);

  // Release L3 with REFUND_ALL -> frees slot and refunds 1000 tokens
  SettleResult rel;
  ASSERT_EQ(lim.Release("L3", true, 9000, &rel), RlErr::kOk);
  EXPECT_TRUE(rel.settled);
  EXPECT_EQ(lim.ActiveLeaseCount(), 1u);
}

TEST(RlEngineTest, ThrottleFastPath) {
  QuotaLimiter lim;
  RuleEvalResult ev;
  ASSERT_EQ(lim.Throttle(10, 10000, 3, 2, 1000, &ev), RlErr::kOk);
  EXPECT_TRUE(ev.allowed);
  EXPECT_EQ(ev.remaining, 1);

  ASSERT_EQ(lim.Throttle(10, 10000, 3, 2, 1000, &ev), RlErr::kOk);
  EXPECT_FALSE(ev.allowed);
  EXPECT_EQ(ev.retry_after_ms, 1000);
}

TEST(RlEngineTest, RegressionTokenBucketNoInfiniteRefillAtSameMs) {
  // P0 #1: Fractional rate 10000 / 60000 ms at elapsed == 1ms must NOT grant free tokens on repeated calls.
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("tpm", 100, 10000, 60000, 0)), RlErr::kOk);
  LimiterLimits limits;
  AcquireResult res;

  ASSERT_EQ(lim.Acquire({{"tpm", 100}}, "", 0, 1000, false, limits, &res), RlErr::kOk);
  EXPECT_TRUE(res.allowed);
  EXPECT_EQ(res.rules[0].remaining, 0);

  // Repeatedly call at t=1001 (1ms elapsed -> ~0.166 tokens refilled, < 1 token).
  for (int i = 0; i < 100; ++i) {
    ASSERT_EQ(lim.Acquire({{"tpm", 1}}, "", 0, 1001, false, limits, &res), RlErr::kOk);
    EXPECT_FALSE(res.allowed);
  }

  // Repeatedly call with cost=0 at t=1001 -> must NOT accumulate extra tokens!
  for (int i = 0; i < 100; ++i) {
    ASSERT_EQ(lim.Acquire({{"tpm", 0}}, "", 0, 1001, false, limits, &res), RlErr::kOk);
    EXPECT_TRUE(res.allowed);
    EXPECT_EQ(res.rules[0].remaining, 0);
  }
}

TEST(RlEngineTest, RegressionOverflowAndBoundarySafety) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeConcurrency("conc", 2, 10000)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("tpm", 1000, 1000, 60000, 500)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeSlidingWindow("win", 10, 10000)), RlErr::kOk);

  LimiterLimits limits;
  AcquireResult res;

  // P0 #2: Concurrency cost = INT64_MAX must be rejected, not overflow active_slots
  ASSERT_EQ(lim.Acquire({{"conc", 1}}, "L1", 10000, 1000, false, limits, &res), RlErr::kOk);
  EXPECT_TRUE(res.allowed);
  ASSERT_EQ(lim.Acquire({{"conc", std::numeric_limits<int64_t>::max()}}, "L_evil", 10000, 1000, false, limits, &res),
            RlErr::kOk);
  EXPECT_FALSE(res.allowed);
  EXPECT_EQ(lim.Inspect(1000)[0].active_slots, 1);

  // P1 #5: Oversized lease_id > 512 rejected
  std::string huge_id(513, 'x');
  EXPECT_EQ(lim.Acquire({{"conc", 1}}, huge_id, 10000, 1000, false, limits, &res), RlErr::kInvalidArg);

  // P1 #6: Duplicate rule name in Settle rejected
  SettleResult sres;
  EXPECT_EQ(lim.Settle("L1", SettleMode::kActual, {{"tpm", 0}, {"tpm", 0}}, 1000, &sres), RlErr::kDuplicateRule);

  // P0 #3: Failing Renew must NOT mutate state (expired leases stay intact until a mutating op)
  ASSERT_EQ(lim.Acquire({{"conc", 1}}, "L2", 2000, 1000, false, limits, &res), RlErr::kOk);
  EXPECT_TRUE(res.allowed);
  int64_t new_exp = 0;
  uint64_t evicted = 99;
  EXPECT_EQ(lim.Renew("nonexistent", 5000, 5000, &new_exp, &evicted), RlErr::kLeaseNotFound);
  EXPECT_EQ(evicted, 0u);
  EXPECT_EQ(lim.ActiveLeaseCount(), 2u);
  EXPECT_EQ(lim.Renew("L2", 5000, 5000, &new_exp, &evicted), RlErr::kLeaseExpired);
  EXPECT_EQ(evicted, 0u);
  EXPECT_EQ(lim.ActiveLeaseCount(), 2u);

  // P2 #10 & #15: Reserved rule names & huge token bucket limits rejected
  EXPECT_EQ(lim.SetRule(MakeGcra("NOW", 10, 1000, 10)), RlErr::kInvalidArg);
  EXPECT_EQ(lim.SetRule(MakeGcra("lease", 10, 1000, 10)), RlErr::kInvalidArg);
  EXPECT_EQ(lim.SetRule(MakeTokenBucket("huge", kMaxTokenBucketValue + 1, 10, 1000, 0)), RlErr::kInvalidArg);

  // P2 #10: Backward clock jump and huge TTL saturating add
  ASSERT_EQ(lim.Acquire({{"tpm", 100}, {"win", 1}}, "", 0, 5000, false, limits, &res), RlErr::kOk);
  EXPECT_TRUE(res.allowed);
  ASSERT_EQ(lim.Acquire({{"tpm", 100}, {"win", 1}}, "", 0, 2000, false, limits, &res), RlErr::kOk);
  EXPECT_TRUE(res.allowed);

  // P2 #11: Rule type change strips stale lease entries; Throttle checks max_rules
  ASSERT_EQ(lim.SetRule(MakeGcra("conc", 10, 1000, 10)), RlErr::kOk);
  RuleEvalResult tev;
  EXPECT_EQ(lim.Throttle(10, 1000, 10, 1, 1000, &tev, 3), RlErr::kTooManyRules);
}

TEST(RlEngineTest, ResetFullAndSingleRule) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeGcra("rpm", 60, 60000, 5)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("tpm", 10000, 10000, 60000, 2000)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeSlidingWindow("win", 10, 10000)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeConcurrency("conc", 2, 10000)), RlErr::kOk);

  LimiterLimits limits;
  AcquireResult acq;
  ASSERT_EQ(lim.Acquire({{"rpm", 2}, {"tpm", 4000}, {"win", 3}, {"conc", 1}}, "L1", 10000, 1000, false, limits, &acq),
            RlErr::kOk);
  ASSERT_TRUE(acq.allowed);
  ASSERT_EQ(lim.Acquire({{"rpm", 1}, {"tpm", 2000}, {"win", 2}, {"conc", 1}}, "L2", 10000, 1000, false, limits, &acq),
            RlErr::kOk);
  ASSERT_TRUE(acq.allowed);

  // Unknown rule reset returns kRuleNotFound
  EXPECT_EQ(lim.Reset("missing", 1000), RlErr::kRuleNotFound);

  // Single-rule reset clears conc state and conc entries, keeps other rules and leases intact
  ASSERT_EQ(lim.Reset("conc", 1000), RlErr::kOk);
  auto infos = lim.Inspect(1000);
  EXPECT_EQ(infos[0].remaining, 2);       // rpm unchanged
  EXPECT_EQ(infos[1].remaining, 4000);    // tpm unchanged
  EXPECT_EQ(infos[2].remaining, 5);       // win unchanged
  EXPECT_EQ(infos[3].active_slots, 0);    // conc reset
  EXPECT_EQ(lim.ActiveLeaseCount(), 2u);  // leases kept for non-conc rules

  // Full reset clears all rule states and all leases
  ASSERT_EQ(lim.Reset("", 1000), RlErr::kOk);
  infos = lim.Inspect(1000);
  EXPECT_EQ(infos[0].remaining, 5);
  EXPECT_EQ(infos[1].remaining, 10000);
  EXPECT_EQ(infos[2].remaining, 10);
  EXPECT_EQ(infos[3].active_slots, 0);
  EXPECT_EQ(lim.ActiveLeaseCount(), 0u);
}

TEST(RlEngineTest, DeleteRuleCleansLeaseEntries) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("tpm", 10000, 10000, 60000, 0)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeConcurrency("conc", 2, 10000)), RlErr::kOk);

  LimiterLimits limits;
  AcquireResult acq;
  ASSERT_EQ(lim.Acquire({{"tpm", 3000}, {"conc", 1}}, "L1", 5000, 1000, false, limits, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);

  EXPECT_EQ(lim.DeleteRule("no_such_rule"), RlErr::kRuleNotFound);
  ASSERT_EQ(lim.DeleteRule("conc"), RlErr::kOk);
  EXPECT_EQ(lim.RuleCount(), 1u);

  // Settling L1 after conc deletion still refunds tpm cleanly without crashing
  SettleResult sres;
  ASSERT_EQ(lim.Settle("L1", SettleMode::kActual, {{"tpm", 1000}}, 1000, &sres), RlErr::kOk);
  EXPECT_TRUE(sres.settled);
  EXPECT_EQ(sres.adjustments[0].delta, -2000);
  EXPECT_EQ(sres.adjustments[0].remaining, 9000);
}

TEST(RlEngineTest, LeaseLimitsDuplicateAndExpiredReuse) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeConcurrency("conc", 5, 5000)), RlErr::kOk);

  LimiterLimits limits;
  limits.max_leases = 2;
  AcquireResult acq;

  ASSERT_EQ(lim.Acquire({{"conc", 1}}, "L1", 3000, 1000, false, limits, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);

  // Duplicate active lease_id rejected
  EXPECT_EQ(lim.Acquire({{"conc", 1}}, "L1", 3000, 2000, false, limits, &acq), RlErr::kDuplicateLease);

  ASSERT_EQ(lim.Acquire({{"conc", 1}}, "L2", 10000, 1000, false, limits, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);

  // max_leases reached
  EXPECT_EQ(lim.Acquire({{"conc", 1}}, "L3", 3000, 2000, false, limits, &acq), RlErr::kTooManyLeases);

  // Once L1 expires at t=4000, L1 ID can be reused and L1 is evicted
  ASSERT_EQ(lim.Acquire({{"conc", 1}}, "L1", 5000, 4000, false, limits, &acq), RlErr::kOk);
  EXPECT_TRUE(acq.allowed);
  EXPECT_EQ(acq.expired_leases_evicted, 1u);

  // Valid Renew of L2 at t=9500 evicts expired L1 (expired at 9000)
  int64_t new_exp = 0;
  uint64_t evicted = 0;
  ASSERT_EQ(lim.Renew("L2", 5000, 9500, &new_exp, &evicted), RlErr::kOk);
  EXPECT_EQ(new_exp, 14500);
  EXPECT_EQ(evicted, 1u);
}

TEST(RlEngineTest, RefundsTrackReservationWindowAndElapsedRecovery) {
  for (bool release : {false, true}) {
    QuotaLimiter lim;
    ASSERT_EQ(lim.SetRule(MakeSlidingWindow("sw", 10, 1000)), RlErr::kOk);
    ASSERT_EQ(lim.SetRule(MakeTokenBucket("tb", 10, 10, 1000)), RlErr::kOk);
    ASSERT_EQ(lim.SetRule(MakeGcra("g", 10, 1000, 10)), RlErr::kOk);
    LimiterLimits limits;
    AcquireResult acq;
    SettleResult res;
    ASSERT_EQ(lim.Acquire({{"sw", 8}, {"tb", 10}, {"g", 10}}, "L", 5000, 0, false, limits, &acq), RlErr::kOk);
    ASSERT_TRUE(acq.allowed);
    ASSERT_EQ(lim.Acquire({{"sw", 6}, {"tb", 10}, {"g", 10}}, "", 0, 1500, false, limits, &acq), RlErr::kOk);
    ASSERT_TRUE(acq.allowed);
    if (release) {
      ASSERT_EQ(lim.Release("L", true, 1500, &res), RlErr::kOk);
    } else {
      ASSERT_EQ(lim.Settle("L", SettleMode::kActual, {{"sw", 0}, {"tb", 0}, {"g", 0}}, 1500, &res), RlErr::kOk);
    }
    ASSERT_EQ(res.adjustments.size(), 3u);
    for (const auto& adj : res.adjustments) {
      EXPECT_EQ(adj.delta, adj.rule_name == "sw" ? -8 : 0);
      EXPECT_EQ(adj.remaining, adj.rule_name == "sw" ? 4 : 0);
    }
    ASSERT_EQ(lim.Acquire({{"sw", 5}}, "", 0, 1500, false, limits, &acq), RlErr::kOk);
    EXPECT_FALSE(acq.allowed);
  }
}

TEST(RlEngineTest, OldWindowsAreIneligibleAndRecoveryIsPartial) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeSlidingWindow("sw", 10, 1000)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("tb", 10, 10, 1000)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeGcra("g", 10, 1000, 10)), RlErr::kOk);
  LimiterLimits limits;
  AcquireResult acq;
  SettleResult res;
  ASSERT_EQ(lim.Acquire({{"sw", 5}}, "old", 5000, 0, false, limits, &acq), RlErr::kOk);
  ASSERT_EQ(lim.Acquire({{"sw", 6}}, "", 0, 2000, false, limits, &acq), RlErr::kOk);
  ASSERT_EQ(lim.Release("old", true, 2000, &res), RlErr::kOk);
  ASSERT_EQ(res.adjustments.size(), 1u);
  EXPECT_EQ(res.adjustments[0].delta, 0);
  EXPECT_EQ(res.adjustments[0].remaining, 4);
  ASSERT_EQ(lim.Acquire({{"tb", 10}, {"g", 10}}, "half", 5000, 2000, false, limits, &acq), RlErr::kOk);
  ASSERT_EQ(lim.Acquire({{"tb", 5}, {"g", 5}}, "", 0, 2500, false, limits, &acq), RlErr::kOk);
  ASSERT_EQ(lim.Release("half", true, 2500, &res), RlErr::kOk);
  ASSERT_EQ(res.adjustments.size(), 2u);
  for (const auto& adj : res.adjustments) {
    EXPECT_EQ(adj.delta, -5);
    EXPECT_EQ(adj.remaining, 5);
  }
}

TEST(RlEngineTest, SettleAndReleaseAllModesAndClamping) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeGcra("rpm", 60, 60000, 5)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("tpm", 1000, 1000, 60000, 300)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeSlidingWindow("win", 10, 10000)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeConcurrency("conc", 2, 5000)), RlErr::kOk);

  LimiterLimits limits;
  AcquireResult acq;
  ASSERT_EQ(lim.Acquire({{"rpm", 3}, {"tpm", 500}, {"win", 4}, {"conc", 1}}, "L1", 5000, 1000, false, limits, &acq),
            RlErr::kOk);
  ASSERT_TRUE(acq.allowed);

  // Settle ADJUST across GCRA, TB (clamped at cap=1000), SW, and CONCURRENCY (ignored)
  SettleResult sres;
  ASSERT_EQ(lim.Settle("L1", SettleMode::kAdjust, {{"rpm", -2}, {"tpm", -9999}, {"win", -2}, {"conc", -1}}, 1000,
                       &sres),
            RlErr::kOk);
  EXPECT_TRUE(sres.settled);
  ASSERT_EQ(sres.adjustments.size(), 3u);  // conc is skipped
  EXPECT_EQ(sres.adjustments[0].remaining, 4);     // rpm refunded 2
  EXPECT_EQ(sres.adjustments[1].remaining, 1000);  // tpm clamped to cap
  EXPECT_EQ(sres.adjustments[2].remaining, 8);     // win refunded 2

  // Over-debit TB clamped at -max_debt (-300)
  ASSERT_EQ(lim.Acquire({{"tpm", 1000}, {"conc", 1}}, "L2", 5000, 1000, false, limits, &acq), RlErr::kOk);
  ASSERT_EQ(lim.Settle("L2", SettleMode::kAdjust, {{"tpm", 5000}}, 1000, &sres), RlErr::kOk);
  EXPECT_EQ(sres.adjustments[0].delta, 300);
  EXPECT_EQ(lim.Inspect(1000)[1].debt, 300);

  // Release without refund_all frees conc slot but keeps quota consumed
  ASSERT_EQ(lim.Acquire({{"win", 2}, {"conc", 1}}, "L3", 5000, 1000, false, limits, &acq), RlErr::kOk);
  ASSERT_EQ(lim.Release("L3", false, 1000, &sres), RlErr::kOk);
  EXPECT_TRUE(sres.settled);
  EXPECT_TRUE(sres.adjustments.empty());
  EXPECT_EQ(lim.Inspect(1000)[2].remaining, 6);
  EXPECT_EQ(lim.Inspect(1000)[3].active_slots, 0);

  // Release/Settle on expired lease returns settled=false, status="expired" and evicts it
  ASSERT_EQ(lim.Acquire({{"conc", 1}}, "L4", 1000, 1000, false, limits, &acq), RlErr::kOk);
  ASSERT_EQ(lim.Settle("L4", SettleMode::kActual, {}, 3000, &sres), RlErr::kOk);
  EXPECT_FALSE(sres.settled);
  EXPECT_EQ(sres.status, "expired");
  EXPECT_EQ(sres.expired_leases_evicted, 1u);

  ASSERT_EQ(lim.Acquire({{"conc", 1}}, "L5", 1000, 3000, false, limits, &acq), RlErr::kOk);
  ASSERT_EQ(lim.Release("L5", true, 5000, &sres), RlErr::kOk);
  EXPECT_FALSE(sres.settled);
  EXPECT_EQ(sres.status, "expired");
  EXPECT_EQ(sres.expired_leases_evicted, 1u);
}

TEST(RlEngineTest, SetRuleTokenBucketClamping) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("tpm", 10000, 10000, 60000, 5000)), RlErr::kOk);
  LimiterLimits limits;
  AcquireResult acq;
  ASSERT_EQ(lim.Acquire({{"tpm", 1000}}, "", 0, 1000, false, limits, &acq), RlErr::kOk);
  EXPECT_EQ(acq.rules[0].remaining, 9000);

  // Lower cap below current balance -> clamps to 4000
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("tpm", 4000, 4000, 60000, 5000)), RlErr::kOk);
  EXPECT_EQ(lim.Inspect(1000)[0].remaining, 4000);

  // Drive into debt -4000, then lower max_debt to 1000 -> clamps debt to 1000
  ASSERT_EQ(lim.Acquire({{"tpm", 4000}}, "L1", 5000, 1000, false, limits, &acq), RlErr::kOk);
  SettleResult sres;
  ASSERT_EQ(lim.Settle("L1", SettleMode::kAdjust, {{"tpm", 4000}}, 1000, &sres), RlErr::kOk);
  EXPECT_EQ(lim.Inspect(1000)[0].debt, 4000);

  ASSERT_EQ(lim.SetRule(MakeTokenBucket("tpm", 4000, 4000, 60000, 1000)), RlErr::kOk);
  EXPECT_EQ(lim.Inspect(1000)[0].debt, 1000);
}

TEST(RlEngineTest, SlidingWindowMultiJumpRetryBranchesAndNegativeTs) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeSlidingWindow("win", 10, 10000)), RlErr::kOk);
  LimiterLimits limits;
  AcquireResult acq;

  // Negative timestamp alignment
  ASSERT_EQ(lim.Acquire({{"win", 4}}, "", 0, -5000, false, limits, &acq), RlErr::kOk);
  EXPECT_TRUE(acq.allowed);
  EXPECT_EQ(acq.rules[0].remaining, 6);

  // Jump >= 2 windows -> full reset
  ASSERT_EQ(lim.Acquire({{"win", 8}}, "", 0, 50000, false, limits, &acq), RlErr::kOk);
  EXPECT_TRUE(acq.allowed);
  EXPECT_EQ(acq.rules[0].remaining, 2);

  // Branch 2: curr_cnt=8, cost=5 -> curr_cnt+cost > limit, cost <= limit -> wait into next window
  ASSERT_EQ(lim.Acquire({{"win", 5}}, "", 0, 52000, false, limits, &acq), RlErr::kOk);
  EXPECT_FALSE(acq.allowed);
  EXPECT_GT(acq.retry_after_ms, 8000);  // > remaining 8000ms of current window

  // Branch 3: cost > limit
  ASSERT_EQ(lim.Acquire({{"win", 15}}, "", 0, 52000, false, limits, &acq), RlErr::kOk);
  EXPECT_FALSE(acq.allowed);
  EXPECT_EQ(acq.retry_after_ms, 8000);
}

TEST(RlEngineTest, CompositeBlockingRuleTieBreakDryRunAndConcurrencyEdges) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeGcra("rpm", 60, 60000, 1)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeConcurrency("conc", 4, 10000)), RlErr::kOk);

  LimiterLimits limits;
  AcquireResult acq;

  // CONCURRENCY cost == 0 does not require a lease
  ASSERT_EQ(lim.Acquire({{"conc", 0}}, "", 0, 1000, false, limits, &acq), RlErr::kOk);
  EXPECT_TRUE(acq.allowed);

  // Multi-slot CONCURRENCY acquire (cost=2 each) with different TTLs
  ASSERT_EQ(lim.Acquire({{"rpm", 1}, {"conc", 2}}, "L1", 5000, 1000, false, limits, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);
  ASSERT_EQ(lim.Acquire({{"conc", 2}}, "L2", 9000, 1000, false, limits, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);
  EXPECT_EQ(acq.rules[0].reset_after_ms, 9000);

  // Both rpm (retry=1000ms) and conc (retry=5000ms) fail -> blocking_rule picks conc (largest retry)
  ASSERT_EQ(lim.Acquire({{"rpm", 1}, {"conc", 1}}, "L3", 5000, 1000, false, limits, &acq), RlErr::kOk);
  EXPECT_FALSE(acq.allowed);
  EXPECT_EQ(acq.blocking_rule, "conc");
  EXPECT_EQ(acq.retry_after_ms, 5000);

  // Dry-run (PEEK) with CONCURRENCY and no lease_id succeeds and discounts expired L1 at t=6500 without mutating
  ASSERT_EQ(lim.Acquire({{"conc", 2}}, "", 0, 6500, true, limits, &acq), RlErr::kOk);
  EXPECT_TRUE(acq.allowed);
  EXPECT_EQ(lim.ActiveLeaseCount(), 2u);  // still unmutated
}

TEST(RlEngineTest, DeadlineIndexesFollowRenewReleaseAndPartialExpiration) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeConcurrency("c", 7, 1000)), RlErr::kOk);
  LimiterLimits limits;
  AcquireResult acq;
  ASSERT_EQ(lim.Acquire({{"c", 2}}, "a", 100, 0, false, limits, &acq), RlErr::kOk);
  ASSERT_EQ(lim.Acquire({{"c", 3}}, "b", 100, 0, false, limits, &acq), RlErr::kOk);
  ASSERT_EQ(lim.Acquire({{"c", 2}}, "c", 300, 0, false, limits, &acq), RlErr::kOk);
  int64_t until;
  ASSERT_EQ(lim.Renew("a", 200, 0, &until), RlErr::kOk);
  EXPECT_EQ(lim.ActiveLeaseCountAt(100), 2u);
  EXPECT_EQ(lim.Inspect(100)[0].active_slots, 4);
  ASSERT_EQ(lim.Acquire({{"c", 4}}, "", 0, 100, true, limits, &acq), RlErr::kOk);
  EXPECT_FALSE(acq.allowed);
  EXPECT_EQ(acq.retry_after_ms, 100);
  EXPECT_EQ(acq.reset_after_ms, 200);
  EXPECT_EQ(lim.ActiveLeaseCountAt(0), 3u);
  SettleResult res;
  ASSERT_EQ(lim.Release("c", false, 100, &res), RlErr::kOk);
  EXPECT_EQ(lim.ActiveLeaseCountAt(100), 1u);
  EXPECT_EQ(lim.Inspect(100)[0].active_slots, 2);
  EXPECT_EQ(lim.Inspect(200)[0].active_slots, 0);
  ASSERT_EQ(lim.Reset("c", 100), RlErr::kOk);
  EXPECT_EQ(lim.Inspect(100)[0].active_slots, 0);
}

TEST(RlEngineTest, ThrottleOverwriteNonGcraAndExpiryHeapRebuild) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeConcurrency("default", 2, 10000)), RlErr::kOk);
  LimiterLimits limits;
  AcquireResult acq;
  ASSERT_EQ(lim.Acquire({{"default", 1}}, "L1", 10000, 1000, false, limits, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);

  // Throttle overwrites non-GCRA "default" and strips lease entries
  RuleEvalResult tev;
  ASSERT_EQ(lim.Throttle(10, 1000, 5, 1, 1000, &tev), RlErr::kOk);
  EXPECT_TRUE(tev.allowed);
  EXPECT_EQ(lim.Throttle(10, kMaxGcraPeriodMs + 1, 5, 1, 1000, &tev), RlErr::kInvalidArg);

  // Renew churn (80+ times) triggers RebuildExpiryHeap() without premature eviction
  int64_t new_exp = 0;
  for (int i = 1; i <= 80; ++i) {
    ASSERT_EQ(lim.Renew("L1", 10000, 1000 + i * 100, &new_exp), RlErr::kOk);
  }
  EXPECT_EQ(new_exp, 19000);
  // Advance past initial expiry (11000) -> L1 must still be active
  EXPECT_EQ(lim.EvictExpiredLeases(15000), 0u);
  EXPECT_EQ(lim.ActiveLeaseCount(), 1u);
  // Advance to 19000 -> L1 expires
  EXPECT_EQ(lim.EvictExpiredLeases(19000), 1u);
  EXPECT_EQ(lim.ActiveLeaseCount(), 0u);
}
