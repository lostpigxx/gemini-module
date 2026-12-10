#include <chrono>
#include <cstdio>
#include <string>

#include "rl_engine.h"

using namespace gemini_ratelimit;

int main() {
  constexpr int kOps = 500000;

  // 1. Single-rule GCRA Throttle fast path
  {
    QuotaLimiter lim;
    RuleEvalResult ev;
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kOps; ++i) {
      lim.Throttle(1000000, 1000, 1000000, 1, 1000000 + i, &ev);
    }
    auto t1 = std::chrono::steady_clock::now();
    double sec = std::chrono::duration<double>(t1 - t0).count();
    std::printf("GCRA Throttle:              %d ops in %.3f s (%.1f M ops/sec, %.1f ns/op)\n", kOps, sec,
                (kOps / sec) / 1e6, (sec * 1e9) / kOps);
  }

  // 2. AI Gateway 3D Composite ACQUIRE + SETTLE (RPM + TPM + Concurrency)
  {
    QuotaLimiter lim;
    lim.SetRule(RuleConfig{"rpm", RuleType::kGcra, 1000000, 60000, 1000000, 0, 0, 0});
    lim.SetRule(RuleConfig{"tpm", RuleType::kTokenBucket, 1000000000LL, 60000, 0, 1000000000LL, 10000000LL, 0});
    lim.SetRule(RuleConfig{"conc", RuleType::kConcurrency, 1000, 0, 0, 0, 0, 60000});

    LimiterLimits limits;
    AcquireResult acq;
    SettleResult settle;
    std::vector<RuleCost> costs = {{"rpm", 1}, {"tpm", 4000}, {"conc", 1}};
    std::vector<SettleItem> actuals = {{"tpm", 1200}};

    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kOps; ++i) {
      int64_t now = 1000000 + i;
      lim.Acquire(costs, "req", 30000, now, false, limits, &acq);
      lim.Settle("req", SettleMode::kActual, actuals, now, &settle);
    }
    auto t1 = std::chrono::steady_clock::now();
    double sec = std::chrono::duration<double>(t1 - t0).count();
    std::printf("3D ACQUIRE+SETTLE (pair):   %d pairs in %.3f s (%.2f M pairs/sec, %.1f ns/pair)\n", kOps, sec,
                (kOps / sec) / 1e6, (sec * 1e9) / kOps);
    std::printf("Composite Key MemoryUsage:  %zu bytes\n", lim.MemoryUsage());
  }

  return 0;
}
