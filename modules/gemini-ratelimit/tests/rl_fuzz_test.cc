#include <gtest/gtest.h>

#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "rl_codec.h"
#include "rl_engine.h"

using namespace gemini_ratelimit;

TEST(RlFuzzTest, RandomWorkloadInvariantsAndSerializationEquivalence) {
  std::mt19937_64 rng(20261210ULL);
  QuotaLimiter lim;

  RuleConfig r_rpm{"rpm", RuleType::kGcra, 120, 60000, 20, 0, 0, 0};
  RuleConfig r_tpm{"tpm", RuleType::kTokenBucket, 50000, 60000, 0, 50000, 10000, 0};
  RuleConfig r_win{"win", RuleType::kSlidingWindow, 200, 30000, 0, 0, 0, 0};
  RuleConfig r_conc{"conc", RuleType::kConcurrency, 20, 0, 0, 0, 0, 5000};
  ASSERT_EQ(lim.SetRule(r_rpm), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(r_tpm), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(r_win), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(r_conc), RlErr::kOk);

  LimiterLimits limits;
  int64_t now_ms = 100000;
  uint64_t lease_counter = 0;
  std::vector<std::string> active_ids;

  for (int step = 0; step < 3000; ++step) {
    now_ms += static_cast<int64_t>(rng() % 400);
    int op = static_cast<int>(rng() % 10);

    if (op < 5) {
      // Composite Acquire
      std::string lid = "L" + std::to_string(++lease_counter);
      int64_t tpm_cost = static_cast<int64_t>(100 + (rng() % 4000));
      int64_t ttl = static_cast<int64_t>(500 + (rng() % 5000));
      AcquireResult res;
      RlErr err = lim.Acquire({{"rpm", 1}, {"tpm", tpm_cost}, {"win", 1}, {"conc", 1}}, lid, ttl, now_ms, false,
                              limits, &res);
      ASSERT_EQ(err, RlErr::kOk);
      if (res.allowed) {
        active_ids.push_back(lid);
      }
    } else if (op < 8 && !active_ids.empty()) {
      // Settle random lease
      size_t idx = rng() % active_ids.size();
      std::string lid = active_ids[idx];
      active_ids.erase(active_ids.begin() + static_cast<ptrdiff_t>(idx));
      int64_t actual_tpm = static_cast<int64_t>(rng() % 5000);
      SettleResult sres;
      ASSERT_EQ(lim.Settle(lid, SettleMode::kActual, {{"tpm", actual_tpm}}, now_ms, &sres), RlErr::kOk);
    } else if (op == 8 && !active_ids.empty()) {
      // Release with refund_all
      size_t idx = rng() % active_ids.size();
      std::string lid = active_ids[idx];
      active_ids.erase(active_ids.begin() + static_cast<ptrdiff_t>(idx));
      SettleResult rres;
      ASSERT_EQ(lim.Release(lid, (rng() % 2) == 0, now_ms, &rres), RlErr::kOk);
    } else if (!active_ids.empty()) {
      // Renew
      size_t idx = rng() % active_ids.size();
      int64_t new_exp = 0;
      (void)lim.Renew(active_ids[idx], 3000, now_ms, &new_exp);
    }

    // Invariant check: active_slots == sum of concurrency entries in active leases, and never exceeds limit.
    int64_t expected_slots = 0;
    lim.ForEachLease([&](const LeaseRecord& rec) {
      for (const auto& e : rec.entries) {
        if (e.is_concurrency && e.rule_name == "conc") expected_slots += e.reserved_cost;
      }
    });
    const Rule* conc_rule = nullptr;
    for (const auto& r : lim.Rules()) {
      if (r.config.name == "conc") conc_rule = &r;
    }
    ASSERT_NE(conc_rule, nullptr);
    EXPECT_EQ(conc_rule->state.active_slots, expected_slots);
    EXPECT_LE(conc_rule->state.active_slots, conc_rule->config.limit);
    EXPECT_GE(conc_rule->state.active_slots, 0);

    // Periodic codec round-trip equivalence check
    if (step % 250 == 0) {
      std::string encoded;
      EncodeLimiter(lim, &encoded);
      QuotaLimiter decoded;
      ASSERT_EQ(DecodeLimiter(encoded, &decoded), RlErr::kOk);
      uint8_t d1[16], d2[16];
      ComputeCanonicalDigest(lim, d1);
      ComputeCanonicalDigest(decoded, d2);
      ASSERT_EQ(std::memcmp(d1, d2, 16), 0);
    }
  }
}
