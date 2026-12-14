#include <gtest/gtest.h>

#include <cstring>
#include <string>

#include "rl_codec.h"

using namespace gemini_ratelimit;

TEST(RlCodecTest, GcraFractionSurvivesRoundTrip) {
  QuotaLimiter original, restored;
  RuleEvalResult result;
  ASSERT_EQ(original.Throttle(3, 1, 3, 1, 0, &result), RlErr::kOk);
  ASSERT_TRUE(result.allowed);
  std::string encoded;
  EncodeLimiter(original, &encoded);
  ASSERT_EQ(DecodeLimiter(encoded, &restored), RlErr::kOk);
  ASSERT_EQ(restored.Throttle(3, 1, 3, 2, 0, &result), RlErr::kOk);
  EXPECT_TRUE(result.allowed);
  EXPECT_EQ(result.remaining, 0);
  ASSERT_EQ(restored.Throttle(3, 1, 3, 1, 0, &result), RlErr::kOk);
  EXPECT_FALSE(result.allowed);
}

TEST(RlCodecTest, RoundTripAndCanonicalDigest) {
  QuotaLimiter lim;
  RuleConfig r1;
  r1.name = "rpm";
  r1.type = RuleType::kGcra;
  r1.limit = 60;
  r1.period_ms = 60000;
  r1.burst = 10;

  RuleConfig r2;
  r2.name = "tpm";
  r2.type = RuleType::kTokenBucket;
  r2.limit = 100000;
  r2.refill_rate = 100000;
  r2.period_ms = 60000;
  r2.max_debt = 10000;

  RuleConfig r3;
  r3.name = "conc";
  r3.type = RuleType::kConcurrency;
  r3.limit = 4;
  r3.default_ttl_ms = 30000;

  RuleConfig r4;
  r4.name = "win";
  r4.type = RuleType::kSlidingWindow;
  r4.limit = 50;
  r4.period_ms = 10000;

  ASSERT_EQ(lim.SetRule(r1), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(r2), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(r3), RlErr::kOk);
  ASSERT_EQ(lim.SetRule(r4), RlErr::kOk);

  LimiterLimits limits;
  AcquireResult acq;
  ASSERT_EQ(lim.Acquire({{"rpm", 1}, {"tpm", 4000}, {"conc", 1}, {"win", 3}}, "lease-a", 15000, 5000, false, limits,
                        &acq),
            RlErr::kOk);
  ASSERT_TRUE(acq.allowed);

  std::string encoded;
  EncodeLimiter(lim, &encoded);
  ASSERT_GT(encoded.size(), 16u);

  QuotaLimiter decoded;
  ASSERT_EQ(DecodeLimiter(encoded, &decoded), RlErr::kOk);
  auto restricted = limits;
  restricted.max_rules = 3;
  EXPECT_EQ(DecodeLimiter(encoded, &decoded, &restricted), RlErr::kTooManyRules);
  restricted.max_rules = 4;
  restricted.max_leases = 0;
  EXPECT_EQ(DecodeLimiter(encoded, &decoded, &restricted), RlErr::kTooManyLeases);
  EXPECT_EQ(decoded.RuleCount(), 4u);
  EXPECT_EQ(decoded.ActiveLeaseCount(), 1u);

  uint8_t d1[16], d2[16];
  ComputeCanonicalDigest(lim, d1);
  ComputeCanonicalDigest(decoded, d2);
  EXPECT_EQ(std::memcmp(d1, d2, 16), 0);

  // Order-independence: insert rules & leases in reverse order -> identical canonical digest
  QuotaLimiter rev;
  ASSERT_EQ(rev.SetRule(r4), RlErr::kOk);
  ASSERT_EQ(rev.SetRule(r3), RlErr::kOk);
  ASSERT_EQ(rev.SetRule(r2), RlErr::kOk);
  ASSERT_EQ(rev.SetRule(r1), RlErr::kOk);
  ASSERT_EQ(rev.Acquire({{"win", 3}, {"conc", 1}, {"tpm", 4000}, {"rpm", 1}}, "lease-a", 15000, 5000, false, limits,
                        &acq),
            RlErr::kOk);
  uint8_t d3[16];
  ComputeCanonicalDigest(rev, d3);
  EXPECT_EQ(std::memcmp(d1, d3, 16), 0);

  // Lease order-independence (different seq values) and mutation sensitivity
  ASSERT_EQ(lim.Acquire({{"conc", 1}}, "lease-b", 15000, 5000, false, limits, &acq), RlErr::kOk);
  QuotaLimiter lease_rev;
  ASSERT_EQ(lease_rev.SetRule(r1), RlErr::kOk);
  ASSERT_EQ(lease_rev.SetRule(r2), RlErr::kOk);
  ASSERT_EQ(lease_rev.SetRule(r3), RlErr::kOk);
  ASSERT_EQ(lease_rev.SetRule(r4), RlErr::kOk);
  ASSERT_EQ(lease_rev.Acquire({{"conc", 1}}, "lease-b", 15000, 5000, false, limits, &acq), RlErr::kOk);
  ASSERT_EQ(lease_rev.Acquire({{"rpm", 1}, {"tpm", 4000}, {"conc", 1}, {"win", 3}}, "lease-a", 15000, 5000, false,
                              limits, &acq),
            RlErr::kOk);
  uint8_t d4[16], d5[16];
  ComputeCanonicalDigest(lim, d4);
  ComputeCanonicalDigest(lease_rev, d5);
  EXPECT_EQ(std::memcmp(d4, d5, 16), 0);
  EXPECT_NE(std::memcmp(d1, d4, 16), 0);  // mutating state changes digest
}

TEST(RlCodecTest, CorruptAndTruncatedInputs) {
  QuotaLimiter lim;
  RuleConfig r;
  r.name = "rpm";
  r.type = RuleType::kGcra;
  r.limit = 10;
  r.period_ms = 1000;
  r.burst = 5;
  ASSERT_EQ(lim.SetRule(r), RlErr::kOk);

  std::string encoded;
  EncodeLimiter(lim, &encoded);

  QuotaLimiter out;
  EXPECT_EQ(DecodeLimiter("", &out), RlErr::kCorruptData);
  EXPECT_EQ(DecodeLimiter("BAD!", &out), RlErr::kCorruptData);

  // Bad version
  std::string bad_ver = encoded;
  bad_ver[4] = 99;
  EXPECT_EQ(DecodeLimiter(bad_ver, &out), RlErr::kUnsupportedVersion);

  // Every truncation length fails cleanly
  for (size_t n = 0; n < encoded.size(); ++n) {
    EXPECT_NE(DecodeLimiter(std::string_view(encoded.data(), n), &out), RlErr::kOk);
  }

  // Trailing garbage fails
  std::string trailing = encoded + "X";
  EXPECT_EQ(DecodeLimiter(trailing, &out), RlErr::kCorruptData);
}

TEST(RlCodecTest, ChunkSplitting) {
  std::string payload(150000, 'Z');
  auto chunks = SplitIntoChunks(payload, kDefaultAofChunkSize);
  ASSERT_EQ(chunks.size(), 3u);
  std::string joined;
  for (const auto& c : chunks) joined += c;
  EXPECT_EQ(joined, payload);
}

TEST(RlCodecTest, RegressionReserveOomDosRejected) {
  // P0 #4: Tiny crafted payload claiming 1,000,000 leases must fail immediately without reserving.
  std::string crafted;
  crafted.append("GMRL", 4);
  crafted.push_back(1);
  crafted.push_back(0);  // version = 1
  crafted.append(8, '\0');  // next_seq = 0
  crafted.append(4, '\0');  // num_rules = 0
  // num_leases = 1,000,000 (0x000F4240 LE)
  crafted.push_back(static_cast<char>(0x40));
  crafted.push_back(static_cast<char>(0x42));
  crafted.push_back(static_cast<char>(0x0F));
  crafted.push_back(static_cast<char>(0x00));

  QuotaLimiter out;
  EXPECT_EQ(DecodeLimiter(crafted, &out), RlErr::kCorruptData);
}

TEST(RlCodecTest, RegressionRestoreStateInvariants) {
  // P2 #14: Reject duplicate rule names, negative counts, and empty/duplicate leases.
  QuotaLimiter lim;
  Rule r;
  r.config = RuleConfig{"rpm", RuleType::kGcra, 10, 1000, 10, 0, 0, 0};
  EXPECT_EQ(lim.RestoreState({r, r}, {}, 1), RlErr::kCorruptData);

  Rule neg = r;
  neg.state.active_slots = -1;
  EXPECT_EQ(lim.RestoreState({neg}, {}, 1), RlErr::kCorruptData);

  LeaseRecord empty_lease;
  EXPECT_EQ(lim.RestoreState({r}, {empty_lease}, 1), RlErr::kCorruptData);

  Rule neg_prev = r;
  neg_prev.state.prev_count = -1;
  EXPECT_EQ(lim.RestoreState({neg_prev}, {}, 1), RlErr::kCorruptData);

  Rule neg_curr = r;
  neg_curr.state.curr_count = -1;
  EXPECT_EQ(lim.RestoreState({neg_curr}, {}, 1), RlErr::kCorruptData);

  LeaseRecord l1{"dup", 100, 200, 1, {{"rpm", 1, false}}};
  EXPECT_EQ(lim.RestoreState({r}, {l1, l1}, 1), RlErr::kCorruptData);

  LeaseRecord neg_cost{"bad_cost", 100, 200, 1, {{"rpm", -1, false}}};
  EXPECT_EQ(lim.RestoreState({r}, {neg_cost}, 1), RlErr::kCorruptData);

  LeaseRecord huge_id{RmString(kMaxLeaseIdLen + 1, 'a'), 100, 200, 1, {}};
  EXPECT_EQ(lim.RestoreState({r}, {huge_id}, 1), RlErr::kCorruptData);

  // SplitIntoChunks edge cases
  auto empty_chunks = SplitIntoChunks("", 1024);
  ASSERT_EQ(empty_chunks.size(), 1u);
  EXPECT_TRUE(empty_chunks[0].empty());
  auto zero_size_chunks = SplitIntoChunks("abc", 0);
  ASSERT_EQ(zero_size_chunks.size(), 1u);
  EXPECT_EQ(zero_size_chunks[0], "abc");
}
