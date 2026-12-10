#include <gtest/gtest.h>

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
