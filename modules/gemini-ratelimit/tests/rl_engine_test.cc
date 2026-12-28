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
  EXPECT_EQ(settle.adjustments[0].debt, 3000);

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

  int64_t new_exp = 0;
  EXPECT_EQ(lim.ActiveLeaseCount(), 0u);
  EXPECT_EQ(lim.Renew("L1", 10000, 1000, &new_exp), RlErr::kLeaseNotFound);

  // Renew churn (80+ times) triggers RebuildExpiryHeap() without premature eviction.
  ASSERT_EQ(lim.Acquire({{"default", 1}}, "L2", 10000, 1000, false, limits, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);
  for (int i = 1; i <= 80; ++i) {
    ASSERT_EQ(lim.Renew("L2", 10000, 1000 + i * 100, &new_exp), RlErr::kOk);
  }
  EXPECT_EQ(new_exp, 19000);
  // Advance past initial expiry (11000) -> L2 must still be active
  EXPECT_EQ(lim.EvictExpiredLeases(15000), 0u);
  EXPECT_EQ(lim.ActiveLeaseCount(), 1u);
  // Advance to 19000 -> L2 expires
  EXPECT_EQ(lim.EvictExpiredLeases(19000), 1u);
  EXPECT_EQ(lim.ActiveLeaseCount(), 0u);
}

TEST(RlEngineTest, SlidingPeriodCannotDiscardCountsOrReassignRefunds) {
  for (auto period : {500, 1500}) {
    QuotaLimiter lim;
    ASSERT_EQ(lim.SetRule(MakeSlidingWindow("w", 10, 1000)), RlErr::kOk);
    AcquireResult acq;
    ASSERT_EQ(lim.Acquire({{"w", 10}}, "old", 5000, 1500, false, {}, &acq), RlErr::kOk);
    ASSERT_TRUE(acq.allowed);
    auto replacement = MakeSlidingWindow("w", 10, period);
    EXPECT_EQ(lim.SetRule(replacement, 1, 1500), RlErr::kActiveReservation);
    ASSERT_EQ(lim.Acquire({{"w", 10}}, "", 0, 1500, false, {}, &acq), RlErr::kOk);
    EXPECT_FALSE(acq.allowed);
    SettleResult release;
    ASSERT_EQ(lim.Release("old", true, 1500, &release), RlErr::kOk);
    ASSERT_EQ(release.adjustments.size(), 1u);
    EXPECT_EQ(release.adjustments[0].delta, -10);
    ASSERT_EQ(lim.Acquire({{"w", 10}}, "", 0, 1500, false, {}, &acq), RlErr::kOk);
    ASSERT_TRUE(acq.allowed);
    EXPECT_EQ(lim.SetRule(replacement, 1, 2000), RlErr::kActiveReservation);
    EXPECT_EQ(lim.SetRule(replacement, 1, 3000), RlErr::kOk);
    EXPECT_EQ(lim.Inspect(3000)[0].remaining, 10);
  }
}

TEST(RlEngineTest, RateChangesProtectReservationsAndRepriceOnlyOutstandingUsage) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("b", 10, 10, 1000, 10)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeGcra("default", 10, 1000, 10)), RlErr::kOk);
  AcquireResult acq;
  const std::vector<RuleCost> costs{{"b", 10}, {"default", 10}};
  ASSERT_EQ(lim.Acquire(costs, "old", 5000, 0, false, {}, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);
  ASSERT_EQ(lim.Acquire(costs, "", 0, 1000, false, {}, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);
  auto slower = MakeTokenBucket("b", 10, 1, 1000, 10);
  EXPECT_EQ(lim.SetRule(slower, 2, 1000), RlErr::kActiveReservation);
  EXPECT_EQ(lim.SetRule(MakeGcra("default", 1, 1000, 10), 2, 1000), RlErr::kActiveReservation);
  RuleEvalResult result;
  EXPECT_EQ(lim.Throttle(1, 1000, 10, 1, 1000, &result), RlErr::kActiveReservation);
  SettleResult refund;
  auto copy = lim;
  ASSERT_EQ(copy.Settle("old", SettleMode::kActual, {{"b", 0}, {"default", 0}}, 1000, &refund), RlErr::kOk);
  ASSERT_EQ(refund.adjustments.size(), 2u);
  for (const auto& adj : refund.adjustments) EXPECT_EQ(adj.delta, 0);
  ASSERT_EQ(lim.Release("old", true, 1000, &refund), RlErr::kOk);
  ASSERT_EQ(refund.adjustments.size(), 2u);
  for (const auto& adj : refund.adjustments) EXPECT_EQ(adj.delta, 0);

  ASSERT_EQ(lim.SetRule(slower, 2, 1250), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeGcra("default", 1, 1000, 10), 2, 1250), RlErr::kOk);
  for (const auto& rule : lim.Inspect(1250)) {
    EXPECT_EQ(rule.remaining, 2);
    EXPECT_EQ(rule.reset_after_ms, 7500);
  }
  ASSERT_EQ(lim.Throttle(10, 1000, 10, 3, 1250, &result), RlErr::kOk);
  EXPECT_FALSE(result.allowed);
  EXPECT_EQ(lim.Inspect(1250)[1].reset_after_ms, 7500);
  ASSERT_EQ(lim.Throttle(10, 1000, 10, 1, 1250, &result), RlErr::kOk);
  EXPECT_TRUE(result.allowed);
  EXPECT_EQ(result.reset_after_ms, 850);

  ASSERT_EQ(lim.Acquire({{"b", 10}}, "debt", 5000, 8750, false, {}, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);
  ASSERT_EQ(lim.Settle("debt", SettleMode::kActual, {{"b", 20}}, 8750, &refund), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("b", 10, 20, 1000, 10), 2, 9750), RlErr::kOk);
  EXPECT_EQ(lim.Inspect(9750)[0].debt, 9);
  EXPECT_EQ(lim.Inspect(10250)[0].remaining, 1);
}

TEST(RlEngineTest, UpdateEvictsExpiredLeasesOnlyOnSuccess) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeConcurrency("c", 1)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeGcra("g", 1, 1000, 1)), RlErr::kOk);
  AcquireResult acq;
  ASSERT_EQ(lim.Acquire({{"c", 1}}, "old", 10, 0, false, {}, &acq), RlErr::kOk);
  ASSERT_EQ(lim.Acquire({{"g", 1}}, "live", 30, 0, false, {}, &acq), RlErr::kOk);
  uint64_t evicted = 0;
  auto faster = MakeGcra("g", 2, 1000, 2);
  EXPECT_EQ(lim.SetRule(faster, 2, 20, nullptr, &evicted), RlErr::kActiveReservation);
  EXPECT_EQ(evicted, 0u);
  EXPECT_EQ(lim.ActiveLeaseCount(), 2u);
  ASSERT_EQ(lim.SetRule(MakeConcurrency("c", 2), 2, 20, nullptr, &evicted), RlErr::kOk);
  EXPECT_EQ(evicted, 1u);
  EXPECT_EQ(lim.Inspect(20)[0].active_slots, 0);
  ASSERT_EQ(lim.Acquire({{"c", 2}}, "new", 20, 20, false, {}, &acq), RlErr::kOk);
  EXPECT_TRUE(acq.allowed);
  ASSERT_EQ(lim.SetRule(faster, 2, 30, nullptr, &evicted), RlErr::kOk);
  EXPECT_EQ(evicted, 1u);
}

TEST(RlEngineTest, RuleRemovalInvalidatesOnlyItsOwnReservations) {
  for (int action : {0, 1, 2}) {
    QuotaLimiter lim;
    auto window = MakeSlidingWindow("w", 10, 1000);
    ASSERT_EQ(lim.SetRule(window), RlErr::kOk);
    ASSERT_EQ(lim.SetRule(MakeConcurrency("c", 1)), RlErr::kOk);
    AcquireResult acq;
    ASSERT_EQ(lim.Acquire({{"w", 8}, {"c", 1}}, "mixed", 100, 0, false, {}, &acq), RlErr::kOk);
    ASSERT_EQ(lim.Acquire({{"w", 2}}, "only", 100, 0, false, {}, &acq), RlErr::kOk);
    if (action == 0) ASSERT_EQ(lim.DeleteRule("w"), RlErr::kOk);
    if (action == 1) ASSERT_EQ(lim.Reset("w", 0), RlErr::kOk);
    if (action == 2) ASSERT_EQ(lim.SetRule(MakeGcra("w", 1, 1000, 1)), RlErr::kOk);
    ASSERT_EQ(lim.SetRule(window), RlErr::kOk);
    EXPECT_EQ(lim.ActiveLeaseCount(), 1u);
    int64_t until;
    EXPECT_EQ(lim.Renew("only", 100, 0, &until), RlErr::kLeaseNotFound);
    SettleResult result;
    EXPECT_EQ(lim.Settle("mixed", SettleMode::kActual, {{"w", 8}}, 0, &result), RlErr::kUnreservedRule);
    EXPECT_EQ(lim.Settle("mixed", SettleMode::kAdjust, {{"w", 8}}, 0, &result), RlErr::kUnreservedRule);
    EXPECT_EQ(lim.ActiveLeaseCount(), 1u);
    ASSERT_EQ(lim.Settle("mixed", SettleMode::kActual, {}, 0, &result), RlErr::kOk);
    EXPECT_TRUE(result.settled);
    ASSERT_EQ(lim.Acquire({{"w", 10}, {"c", 1}}, "next", 100, 0, false, {}, &acq), RlErr::kOk);
    EXPECT_TRUE(acq.allowed);
  }
}

TEST(RlEngineTest, WeightedSlotsAndActualRejectedBalances) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeConcurrency("c", 4)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeGcra("g", 1, 200, 1)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("b", 10, 1, 1000)), RlErr::kOk);
  AcquireResult acq;
  ASSERT_EQ(lim.Acquire({{"c", 0}}, "zero", 999, 0, false, {}, &acq), RlErr::kOk);
  EXPECT_EQ(acq.reset_after_ms, 0);
  ASSERT_EQ(lim.Acquire({{"c", 1}, {"g", 1}}, "x", 100, 0, false, {}, &acq), RlErr::kOk);
  ASSERT_EQ(lim.Acquire({{"c", 1}}, "y", 100, 0, false, {}, &acq), RlErr::kOk);
  ASSERT_EQ(lim.Acquire({{"c", 2}}, "z", 500, 0, false, {}, &acq), RlErr::kOk);
  const std::vector<RuleCost> costs{{"c", 3}, {"g", 1}, {"b", 8}};
  for (bool dry_run : {true, false}) {
    ASSERT_EQ(lim.Acquire(costs, "test", 1000, 0, dry_run, {}, &acq), RlErr::kOk);
    EXPECT_FALSE(acq.allowed);
    EXPECT_EQ(acq.blocking_rule, "c");
    EXPECT_EQ(acq.retry_after_ms, 500);
    EXPECT_EQ(acq.reset_after_ms, 500);
    const auto infos = lim.Inspect(0);
    for (size_t i = 0; i < infos.size(); ++i) {
      EXPECT_EQ(acq.rules[i].remaining, infos[i].remaining);
      EXPECT_EQ(acq.rules[i].reset_after_ms, infos[i].reset_after_ms);
    }
  }
  int64_t until;
  ASSERT_EQ(lim.Renew("z", 700, 0, &until), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeConcurrency("c", 3)), RlErr::kOk);
  ASSERT_EQ(lim.Acquire({{"c", 2}}, "", 0, 0, true, {}, &acq), RlErr::kOk);
  EXPECT_FALSE(acq.allowed);
  EXPECT_EQ(acq.retry_after_ms, 700);
  ASSERT_EQ(lim.Acquire({{"c", 2}}, "", 0, acq.retry_after_ms, true, {}, &acq), RlErr::kOk);
  EXPECT_TRUE(acq.allowed);
}

TEST(RlEngineTest, UnrepresentableTimeRejectsBeforeAnyMutation) {
  constexpr int64_t max = std::numeric_limits<int64_t>::max();
  constexpr int64_t period = 1000000000000LL;
  QuotaLimiter lim;
  RuleEvalResult throttle;
  EXPECT_EQ(lim.Throttle(1, period, 10000, 10000, 0, &throttle), RlErr::kOverflow);
  EXPECT_EQ(lim.RuleCount(), 0u);
  ASSERT_EQ(lim.SetRule(MakeGcra("g", 1, period, 10000)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeConcurrency("c", 2)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("b", 10, 1, 1000)), RlErr::kOk);
  AcquireResult acq;
  EXPECT_EQ(lim.Acquire({{"b", 8}, {"g", 10000}}, "", 0, 0, false, {}, &acq), RlErr::kOverflow);
  ASSERT_EQ(lim.Acquire({{"c", 1}, {"g", 0}, {"b", 0}}, "valid", 100, 0, false, {}, &acq), RlErr::kOk);
  SettleResult settle;
  EXPECT_EQ(lim.Settle("valid", SettleMode::kAdjust, {{"b", 8}, {"g", 10000}}, 0, &settle), RlErr::kOverflow);
  EXPECT_EQ(lim.Inspect(0)[1].active_slots, 1);
  EXPECT_EQ(lim.Inspect(0)[2].remaining, 10);
  for (auto now : {max - 999, max}) {
    EXPECT_EQ(lim.Acquire({{"b", 8}, {"c", 1}}, "bad", 1000, now, false, {}, &acq), RlErr::kOverflow);
  }
  EXPECT_EQ(lim.ActiveLeaseCount(), 1u);
  int64_t until;
  EXPECT_EQ(lim.Renew("valid", max, 1, &until), RlErr::kOverflow);
  ASSERT_NE(lim.FindLease("valid"), nullptr);
  EXPECT_EQ(lim.FindLease("valid")->expire_ms, 100);
  EXPECT_EQ(lim.Renew("valid", max - 1, 1, &until), RlErr::kOk);
  EXPECT_EQ(until, max);
  ASSERT_EQ(lim.Acquire({{"b", 10}, {"c", 1}}, "last", 1000, max - 1000, false, {}, &acq), RlErr::kOk);
  EXPECT_TRUE(acq.allowed);
  EXPECT_EQ(lim.Inspect(max - 1)[1].active_slots, 2);
  EXPECT_EQ(lim.Inspect(max)[1].active_slots, 0);

  ASSERT_EQ(lim.Throttle(1, 1, 1, 1, max / 1000 - 1, &throttle), RlErr::kOk);
  EXPECT_TRUE(throttle.allowed);
  EXPECT_EQ(throttle.remaining, 0);
  ASSERT_EQ(lim.Throttle(1, 1, 1, 1, max / 1000 - 1, &throttle), RlErr::kOk);
  EXPECT_FALSE(throttle.allowed);
  EXPECT_EQ(lim.Throttle(1, 1, 1, 1, max / 1000, &throttle), RlErr::kOverflow);
}

TEST(RlEngineTest, SettleRejectsUnreservedRuleWithoutMutatingState) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeConcurrency("c", 1)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("t", 20, 1, 1000)), RlErr::kOk);
  AcquireResult acq;
  ASSERT_EQ(lim.Acquire({{"c", 1}}, "y", 60000, 1000, false, {}, &acq), RlErr::kOk);
  SettleResult result;
  EXPECT_EQ(lim.Settle("y", SettleMode::kActual, {{"t", 12}}, 1000, &result), RlErr::kUnreservedRule);
  EXPECT_EQ(lim.Settle("y", SettleMode::kAdjust, {{"t", 12}}, 1000, &result), RlErr::kUnreservedRule);
  EXPECT_EQ(lim.ActiveLeaseCount(), 1u);
  EXPECT_EQ(lim.Inspect(1000)[1].remaining, 20);
}

TEST(RlEngineTest, RoundTripPeriodsAdmitExactlyAtTheRecoveryBoundary) {
  struct Scenario {
    int64_t slow, fast, switch_at;
  };
  for (auto [slow, fast, start] : {Scenario{86400000, 1, 80000}, Scenario{60000, 1000, 20000},
                                   Scenario{60000, 1000, 30000}}) {
    SCOPED_TRACE(start);
    QuotaLimiter lim;
    RuleEvalResult gcra;
    AcquireResult bucket;
    ASSERT_EQ(lim.Throttle(1, slow, 2, 2, 0, &gcra), RlErr::kOk);
    ASSERT_TRUE(gcra.allowed);
    ASSERT_EQ(lim.SetRule(MakeTokenBucket("b", 2, 1, slow)), RlErr::kOk);
    ASSERT_EQ(lim.Acquire({{"b", 2}}, "", 0, 0, false, {}, &bucket), RlErr::kOk);
    ASSERT_TRUE(bucket.allowed);

    ASSERT_EQ(lim.Throttle(1, fast, 2, 0, start, &gcra), RlErr::kOk);
    ASSERT_TRUE(gcra.allowed);
    ASSERT_EQ(lim.SetRule(MakeTokenBucket("b", 2, 1, fast), 2, start), RlErr::kOk);
    for (const auto& r : lim.Rules()) {
      EXPECT_EQ(r.state.fractional_credit.numerator != 0, start != 30000);
    }
    ASSERT_EQ(lim.Throttle(1, slow, 2, 0, start + fast, &gcra), RlErr::kOk);
    ASSERT_TRUE(gcra.allowed);
    ASSERT_EQ(lim.SetRule(MakeTokenBucket("b", 2, 1, slow), 2, start + fast), RlErr::kOk);
    const int64_t ready = slow + fast;
    for (auto& info : lim.Inspect(start + fast)) EXPECT_EQ(info.reset_after_ms, slow - start);

    ASSERT_EQ(lim.Throttle(1, slow, 2, 2, ready - 1, &gcra), RlErr::kOk);
    ASSERT_EQ(lim.Acquire({{"b", 2}}, "", 0, ready - 1, false, {}, &bucket), RlErr::kOk);
    EXPECT_FALSE(gcra.allowed);
    EXPECT_FALSE(bucket.allowed);
    EXPECT_EQ(gcra.retry_after_ms, 1);
    EXPECT_EQ(bucket.retry_after_ms, 1);
    ASSERT_EQ(lim.Throttle(1, slow, 2, 2, ready, &gcra), RlErr::kOk);
    ASSERT_EQ(lim.Acquire({{"b", 2}}, "", 0, ready, false, {}, &bucket), RlErr::kOk);
    EXPECT_TRUE(gcra.allowed);
    EXPECT_TRUE(bucket.allowed);
    EXPECT_EQ(gcra.remaining, 0);
    EXPECT_EQ(bucket.rules[0].remaining, 0);
  }
}

TEST(RlEngineTest, FractionalCreditSurvivesDebitsRefundsAndRepeatedChanges) {
  for (bool settle : {true, false}) {
    QuotaLimiter lim;
    ASSERT_EQ(lim.SetRule(MakeGcra("g", 1, 60000, 5)), RlErr::kOk);
    ASSERT_EQ(lim.SetRule(MakeTokenBucket("b", 5, 1, 60000)), RlErr::kOk);
    AcquireResult acq;
    ASSERT_EQ(lim.Acquire({{"g", 2}, {"b", 2}}, "", 0, 0, false, {}, &acq), RlErr::kOk);
    ASSERT_TRUE(acq.allowed);
    for (auto period : {1000, 7, 11, 13, 1000}) {
      ASSERT_EQ(lim.SetRule(MakeGcra("g", 1, period, 5), 2, 20000), RlErr::kOk);
      ASSERT_EQ(lim.SetRule(MakeTokenBucket("b", 5, 1, period), 2, 20000), RlErr::kOk);
    }
    ASSERT_EQ(lim.Acquire({{"g", 2}, {"b", 2}}, "L", 1000, 20000, false, {}, &acq), RlErr::kOk);
    ASSERT_TRUE(acq.allowed);
    SettleResult result;
    if (settle) {
      ASSERT_EQ(lim.Settle("L", SettleMode::kAdjust, {{"g", -2}, {"b", -2}}, 20000, &result), RlErr::kOk);
    } else {
      ASSERT_EQ(lim.Release("L", true, 20000, &result), RlErr::kOk);
    }
    ASSERT_EQ(result.adjustments.size(), 2u);
    for (const auto& item : result.adjustments) EXPECT_EQ(item.delta, -2);
    for (const auto& r : lim.Rules()) EXPECT_NE(r.state.fractional_credit.numerator, 0);
    ASSERT_EQ(lim.SetRule(MakeGcra("g", 1, 60000, 5), 2, 21000), RlErr::kOk);
    ASSERT_EQ(lim.SetRule(MakeTokenBucket("b", 5, 1, 60000), 2, 21000), RlErr::kOk);
    for (const auto& r : lim.Rules()) EXPECT_EQ(r.state.fractional_credit, FractionalCredit{});
    ASSERT_EQ(lim.Acquire({{"g", 5}, {"b", 5}}, "", 0, 61000, false, {}, &acq), RlErr::kOk);
    EXPECT_TRUE(acq.allowed);
  }
}

TEST(RlEngineTest, FractionalCreditClearsOnRecoveryAndBalanceClamps) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeGcra("g", 1, 60000, 5)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("b", 5, 1, 60000, 3)), RlErr::kOk);
  AcquireResult acq;
  ASSERT_EQ(lim.Acquire({{"g", 1}, {"b", 1}}, "", 0, 0, false, {}, &acq), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeGcra("g", 1, 1000, 5), 2, 20000), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("b", 5, 1, 1000, 3), 2, 20000), RlErr::kOk);
  for (const auto& r : lim.Rules()) ASSERT_NE(r.state.fractional_credit.numerator, 0);
  auto clamped = lim;
  ASSERT_EQ(clamped.SetRule(MakeTokenBucket("b", 3, 1, 1000, 3), 2, 20000), RlErr::kOk);
  EXPECT_EQ(clamped.Rules()[1].state.fractional_credit, FractionalCredit{});
  EXPECT_EQ(clamped.Rules()[1].state.refill_remainder, 0);
  auto debt = lim;
  ASSERT_EQ(debt.Acquire({{"b", 1}}, "debt", 1000, 20000, false, {}, &acq), RlErr::kOk);
  SettleResult result;
  ASSERT_EQ(debt.Settle("debt", SettleMode::kAdjust, {{"b", 6}}, 20000, &result), RlErr::kOk);
  ASSERT_NE(debt.Rules()[1].state.fractional_credit.numerator, 0);
  ASSERT_EQ(debt.SetRule(MakeTokenBucket("b", 5, 1, 1000, 1), 2, 20000), RlErr::kOk);
  EXPECT_EQ(debt.Rules()[1].state.fractional_credit, FractionalCredit{});
  EXPECT_EQ(debt.Rules()[1].state.refill_remainder, 0);
  EXPECT_EQ(debt.Inspect(20000)[1].debt, 1);
  ASSERT_EQ(lim.Acquire({{"g", 5}, {"b", 5}}, "", 0, 20667, false, {}, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);
  for (const auto& r : lim.Rules()) EXPECT_EQ(r.state.fractional_credit, FractionalCredit{});
}

TEST(RlEngineTest, RefundsRespectSubTickCreditAtWholeUnitBoundaries) {
  Rule gcra{MakeGcra("g", 1, 1000, 3), {}};
  Rule bucket{MakeTokenBucket("b", 3, 1, 1000), {}};
  gcra.state.initialized = bucket.state.initialized = true;
  gcra.state.tat_us = 1000000;
  bucket.state.tokens_scaled = 2 * kTokenScale;
  gcra.state.fractional_credit = bucket.state.fractional_credit = {1, 3};
  LeaseRecord lease{"x", 0, 1000, 1, {{"g", 1, false}, {"b", 1, false}}};
  QuotaLimiter lim;
  ASSERT_EQ(lim.RestoreState({gcra, bucket}, {lease}, 2), RlErr::kOk);
  SettleResult refund;
  ASSERT_EQ(lim.Release("x", true, 0, &refund), RlErr::kOk);
  ASSERT_EQ(refund.adjustments.size(), 2u);
  for (const auto& item : refund.adjustments) EXPECT_EQ(item.delta, 0);
  for (const auto& r : lim.Rules()) EXPECT_NE(r.state.fractional_credit.numerator, 0);
}

TEST(RlEngineTest, UnrepresentablePeriodChangeLeavesPriorStateAndLeasesUntouched) {
  constexpr int64_t a = 4000000007LL, b = 4000000009LL;
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule(MakeGcra("default", 1, a, 2)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("b", 2, 1, a)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeConcurrency("c", 1)), RlErr::kOk);
  AcquireResult acq;
  ASSERT_EQ(lim.Acquire({{"default", 2}, {"b", 2}}, "", 0, 0, false, {}, &acq), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeGcra("default", 1, b, 2), 3, 1), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("b", 2, 1, b), 3, 1), RlErr::kOk);
  ASSERT_EQ(lim.Acquire({{"c", 1}}, "expire", 1, 1, false, {}, &acq), RlErr::kOk);
  const auto before = lim.Rules();
  // After 1 ms at each rate, changing to 1 ms requires a denominator a*b.
  EXPECT_EQ(lim.SetRule(MakeGcra("default", 1, 1, 2), 3, 2), RlErr::kOverflow);
  EXPECT_EQ(lim.SetRule(MakeTokenBucket("b", 2, 1, 1), 3, 2), RlErr::kOverflow);
  RuleEvalResult result;
  EXPECT_EQ(lim.Throttle(1, 1, 2, 0, 2, &result), RlErr::kOverflow);
  EXPECT_EQ(lim.ActiveLeaseCount(), 1u);
  for (size_t i = 0; i < before.size(); ++i) {
    EXPECT_EQ(lim.Rules()[i].config, before[i].config);
    EXPECT_EQ(lim.Rules()[i].state, before[i].state);
  }
  // A change back to a cancels the large factor and must still work.
  EXPECT_EQ(lim.SetRule(MakeGcra("default", 1, a, 2), 3, 2), RlErr::kOk);
  EXPECT_EQ(lim.SetRule(MakeTokenBucket("b", 2, 1, a), 3, 2), RlErr::kOk);
}

TEST(RlEngineTest, NearMaximumPeriodsCancelBeforeNarrowing) {
  for (auto cfg : {MakeGcra("q", 1, kMaxGcraPeriodMs - 1, 1),
                   MakeTokenBucket("q", 1, 1, std::numeric_limits<int64_t>::max())}) {
    QuotaLimiter lim;
    ASSERT_EQ(lim.SetRule(cfg), RlErr::kOk);
    AcquireResult result;
    ASSERT_EQ(lim.Acquire({{"q", 1}}, "", 0, 0, false, {}, &result), RlErr::kOk);
    ASSERT_TRUE(result.allowed);
    const auto period = cfg.period_ms;
    // Both products in the second conversion approach the signed 128-bit
    // bound in aggregate. With no elapsed time their common factor cancels.
    for (int64_t offset : {2, 3, 0}) {
      cfg.period_ms = period - offset;
      ASSERT_EQ(lim.SetRule(cfg, 1, 1), RlErr::kOk);
      if (offset == 2) EXPECT_EQ(lim.Rules()[0].state.fractional_credit.denominator, period);
    }
    EXPECT_EQ(lim.Rules()[0].state.fractional_credit, FractionalCredit{});
    EXPECT_EQ(lim.Inspect(1)[0].reset_after_ms, period - 1);
    EXPECT_EQ(lim.Inspect(period - 1)[0].remaining, 0);
    EXPECT_EQ(lim.Inspect(period)[0].remaining, 1);
  }
}

TEST(RlEngineTest, SmallLeaseModePromotionDemotionAndMemoryBudget) {
  // 1-rule small tenant with 1-2 active leases stays well under 500 bytes.
  {
    QuotaLimiter tiny;
    ASSERT_EQ(tiny.SetRule(MakeConcurrency("conc", 5, 30000)), RlErr::kOk);
    AcquireResult acq;
    ASSERT_EQ(tiny.Acquire({{"conc", 1}}, "a", 30000, 1000, false, {}, &acq), RlErr::kOk);
    ASSERT_TRUE(acq.allowed);
    EXPECT_FALSE(tiny.IsIndexedLeases());
    EXPECT_LT(tiny.MemoryUsage(), 500u);
    ASSERT_EQ(tiny.Acquire({{"conc", 1}}, "b", 30000, 1000, false, {}, &acq), RlErr::kOk);
    ASSERT_TRUE(acq.allowed);
    EXPECT_FALSE(tiny.IsIndexedLeases());
    EXPECT_LT(tiny.MemoryUsage(), 500u);
  }

  // 3-rule AI Gateway tenant with 1-2 active leases stays < 1024 bytes, promotes on > kSmallLeaseCap,
  // and demotes back to compact inline mode when drained to 0.
  QuotaLimiter lim;
  lim.ReserveRules(3);
  ASSERT_EQ(lim.SetRule(MakeGcra("rpm", 600, 60000, 100)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeTokenBucket("tpm", 100000, 100000, 60000, 10000)), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(MakeConcurrency("conc", 20, 30000)), RlErr::kOk);

  const size_t idle_mem = lim.MemoryUsage();
  EXPECT_LT(idle_mem, 700u);

  AcquireResult acq;
  LimiterLimits limits;
  const std::vector<RuleCost> costs = {{"rpm", 1}, {"tpm", 500}, {"conc", 1}};

  // Fill up to kSmallLeaseCap: remains in compact small-lease mode.
  for (size_t i = 0; i < kSmallLeaseCap; ++i) {
    ASSERT_EQ(
        lim.Acquire(costs, "L" + std::to_string(i), 10000 + static_cast<int64_t>(i) * 1000, 1000, false, limits, &acq),
        RlErr::kOk);
    ASSERT_TRUE(acq.allowed);
    EXPECT_FALSE(lim.IsIndexedLeases());
    if (i < 2) {
      EXPECT_LT(lim.MemoryUsage(), 1024u);
    }
  }
  EXPECT_EQ(lim.ActiveLeaseCount(), kSmallLeaseCap);
  EXPECT_EQ(lim.ActiveLeaseCountAt(1000), kSmallLeaseCap);
  EXPECT_EQ(lim.Inspect(1000)[2].active_slots, static_cast<int64_t>(kSmallLeaseCap));

  // Renew & duplicate check in small-lease mode.
  EXPECT_EQ(lim.Acquire(costs, "L0", 10000, 1000, false, limits, &acq), RlErr::kDuplicateLease);
  int64_t new_exp = 0;
  ASSERT_EQ(lim.Renew("L0", 25000, 2000, &new_exp), RlErr::kOk);
  EXPECT_EQ(new_exp, 27000);
  EXPECT_FALSE(lim.IsIndexedLeases());

  // Next lease crosses kSmallLeaseCap -> promotes to indexed mode seamlessly.
  ASSERT_EQ(lim.Acquire(costs, "L_promote", 20000, 2000, false, limits, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);
  EXPECT_TRUE(lim.IsIndexedLeases());
  EXPECT_EQ(lim.ActiveLeaseCount(), kSmallLeaseCap + 1);
  EXPECT_EQ(lim.Inspect(2000)[2].active_slots, static_cast<int64_t>(kSmallLeaseCap + 1));
  const size_t indexed_mem = lim.MemoryUsage();
  EXPECT_GT(indexed_mem, idle_mem);

  // Settle and release all leases back to 0 -> demotes out of indexed mode and frees all index slabs.
  SettleResult sres;
  ASSERT_EQ(lim.Settle("L_promote", SettleMode::kActual, {{"tpm", 200}}, 2000, &sres), RlErr::kOk);
  EXPECT_TRUE(sres.settled);
  EXPECT_TRUE(lim.IsIndexedLeases());

  for (size_t i = 0; i < kSmallLeaseCap; ++i) {
    ASSERT_EQ(lim.Release("L" + std::to_string(i), false, 2000, &sres), RlErr::kOk);
    EXPECT_TRUE(sres.settled);
  }
  EXPECT_EQ(lim.ActiveLeaseCount(), 0u);
  EXPECT_FALSE(lim.IsIndexedLeases());
  EXPECT_EQ(lim.Inspect(2000)[2].active_slots, 0);
  EXPECT_EQ(lim.MemoryUsage(), idle_mem);

  // Also verify drain-to-0 via EvictExpiredLeases demotes cleanly.
  for (size_t i = 0; i <= kSmallLeaseCap; ++i) {
    ASSERT_EQ(lim.Acquire({{"conc", 1}}, "E" + std::to_string(i), 5000, 3000, false, limits, &acq), RlErr::kOk);
    ASSERT_TRUE(acq.allowed);
  }
  EXPECT_TRUE(lim.IsIndexedLeases());
  EXPECT_EQ(lim.EvictExpiredLeases(9000), kSmallLeaseCap + 1);
  EXPECT_EQ(lim.ActiveLeaseCount(), 0u);
  EXPECT_FALSE(lim.IsIndexedLeases());
  EXPECT_EQ(lim.Inspect(9000)[2].active_slots, 0);
  EXPECT_EQ(lim.MemoryUsage(), idle_mem);
}

TEST(RateLimitEngineTest, HighLeaseConcurrencyRejectAndPartialExpiryFastPath) {
  QuotaLimiter lim;
  RuleConfig conc;
  conc.name = "conc";
  conc.type = RuleType::kConcurrency;
  conc.limit = 100;
  conc.default_ttl_ms = 60000;
  ASSERT_EQ(lim.SetRule(conc), RlErr::kOk);

  RuleConfig rpm;
  rpm.name = "rpm";
  rpm.type = RuleType::kGcra;
  rpm.limit = 10000;
  rpm.period_ms = 60000;
  rpm.burst = 10000;
  ASSERT_EQ(lim.SetRule(rpm), RlErr::kOk);

  LimiterLimits limits;
  AcquireResult acq;
  for (int i = 0; i < 100; ++i) {
    int64_t ttl = 10000 + (i % 10) * 1000;
    ASSERT_EQ(lim.Acquire({{"rpm", 1}, {"conc", 1}}, "L" + std::to_string(i), ttl, 1000, false, limits, &acq),
              RlErr::kOk);
    ASSERT_TRUE(acq.allowed);
  }
  EXPECT_TRUE(lim.IsIndexedLeases());

  // All 100 leases still live at t=1000 (earliest expiry is 11000): hits O(1) earliest-expiry fast path.
  EXPECT_EQ(lim.ActiveLeaseCountAt(1000), 100u);
  ASSERT_EQ(lim.Acquire({{"rpm", 1}, {"conc", 1}}, "rej1", 10000, 1000, false, limits, &acq), RlErr::kOk);
  EXPECT_FALSE(acq.allowed);
  EXPECT_EQ(acq.blocking_rule, "conc");
  EXPECT_EQ(acq.retry_after_ms, 10000);
  EXPECT_EQ(acq.rules[0].remaining, 9900);  // rpm balance preserved unmodified after atomic rejection
  EXPECT_EQ(acq.rules[1].remaining, 0);

  // At t=11500, the first 10 leases (expiring at 11000) have logically expired; next expiry is 12000.
  EXPECT_EQ(lim.ActiveLeaseCountAt(11500), 90u);
  auto info = lim.Inspect(11500);
  EXPECT_EQ(info[0].active_slots, 90);
  ASSERT_EQ(lim.Acquire({{"conc", 11}}, "rej2", 10000, 11500, false, limits, &acq), RlErr::kOk);
  EXPECT_FALSE(acq.allowed);
  EXPECT_EQ(acq.retry_after_ms, 500);  // Need 1 more slot -> ready at 12000 (500 ms away)
}

TEST(RateLimitEngineTest, IdleSlidingWindowRejectedWithCostOverLimitReportsZeroResetAfter) {
  QuotaLimiter lim;
  RuleConfig sw;
  sw.name = "sw";
  sw.type = RuleType::kSlidingWindow;
  sw.limit = 10;
  sw.period_ms = 60000;
  ASSERT_EQ(lim.SetRule(sw), RlErr::kOk);

  LimiterLimits limits;
  AcquireResult acq;

  // Idle sliding window rejected with cost > limit must match cost=0 inspection (reset_after_ms == 0).
  ASSERT_EQ(lim.Acquire({{"sw", 11}}, "", 0, 15000, false, limits, &acq), RlErr::kOk);
  EXPECT_FALSE(acq.allowed);
  EXPECT_EQ(acq.blocking_rule, "sw");
  EXPECT_EQ(acq.rules[0].remaining, 10);
  EXPECT_EQ(acq.rules[0].reset_after_ms, 0);
  EXPECT_EQ(acq.reset_after_ms, 0);

  // Same for dry_run (RL.PEEK).
  ASSERT_EQ(lim.Acquire({{"sw", 11}}, "", 0, 15000, true, limits, &acq), RlErr::kOk);
  EXPECT_FALSE(acq.allowed);
  EXPECT_EQ(acq.rules[0].reset_after_ms, 0);
  EXPECT_EQ(acq.reset_after_ms, 0);

  // Once non-empty, rejection reports period_ms - elapsed (60000 - 15000 = 45000).
  ASSERT_EQ(lim.Acquire({{"sw", 3}}, "", 0, 15000, false, limits, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);
  ASSERT_EQ(lim.Acquire({{"sw", 8}}, "", 0, 15000, false, limits, &acq), RlErr::kOk);
  EXPECT_FALSE(acq.allowed);
  EXPECT_EQ(acq.rules[0].remaining, 7);
  EXPECT_EQ(acq.rules[0].reset_after_ms, 45000);
  EXPECT_EQ(acq.reset_after_ms, 45000);
}
