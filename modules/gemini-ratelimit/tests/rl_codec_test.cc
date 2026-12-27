#include <gtest/gtest.h>

#include <cstring>
#include <random>
#include <string>

#include "gemini_binary.h"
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

TEST(RlCodecTest, IncrementalErrorsWaitForTheDecidingByte) {
  const LimiterLimits limits{1, 1};
  auto check = [&](std::string_view bytes, RlErr error) {
    LimiterDecoder decoder;
    ASSERT_FALSE(bytes.empty());
    ASSERT_EQ(decoder.Feed(bytes.substr(0, bytes.size() - 1), &limits), RlErr::kOk);
    ASSERT_EQ(decoder.Feed({}, &limits), RlErr::kOk);
    EXPECT_EQ(decoder.Feed(bytes.substr(bytes.size() - 1), &limits), error);
  };
  check("BAD!", RlErr::kCorruptData);
  std::string header = "GMRL";
  gemini::BinWriter writer(&header);
  writer.WriteU16(kRlCodecVersion + 1);
  check(header, RlErr::kUnsupportedVersion);

  header.resize(4);
  writer.WriteU16(kRlCodecVersion);
  writer.WriteU64(1);
  auto counted = [&](uint32_t rules, uint32_t leases = 0) {
    std::string bytes = header;
    gemini::BinWriter counts(&bytes);
    counts.WriteU32(rules);
    if (rules == 0) counts.WriteU32(leases);
    return bytes;
  };
  // A wire-format violation takes precedence over the client's lower cap.
  check(counted(2), RlErr::kTooManyRules);
  check(counted(kMaxRulesPerKey + 1), RlErr::kCorruptData);
  check(counted(0, 2), RlErr::kTooManyLeases);
  check(counted(0, kMaxLeasesPerKey + 1), RlErr::kCorruptData);
  std::string record = counted(1);
  gemini::BinWriter rule(&record);
  rule.WriteBytes("a");
  rule.WriteU8(4);
  check(record, RlErr::kCorruptData);

  QuotaLimiter empty;
  ASSERT_EQ(DecodeLimiter(counted(0), &empty, &limits), RlErr::kOk);
  check(counted(0) + "x", RlErr::kCorruptData);
  LimiterDecoder trailing;
  ASSERT_EQ(trailing.Feed(counted(0) + "x"), RlErr::kCorruptData);
  EXPECT_EQ(trailing.Finish(&empty), RlErr::kCorruptData);
}

TEST(RlCodecTest, FragmentedRuleAndLeaseCommitOnlyAtFinish) {
  QuotaLimiter src;
  ASSERT_EQ(src.SetRule({"c", RuleType::kConcurrency, 1}), RlErr::kOk);
  AcquireResult acq;
  ASSERT_EQ(src.Acquire({{"c", 1}}, "l", 100, 0, false, {}, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);
  std::string bytes;
  EncodeLimiter(src, &bytes);
  const LimiterLimits limits{1, 1};
  for (size_t split = 0; split < bytes.size(); ++split) {
    SCOPED_TRACE(split);
    LimiterDecoder decoder;
    QuotaLimiter out;
    ASSERT_EQ(out.SetRule({"original", RuleType::kConcurrency, 2}), RlErr::kOk);
    const std::string_view input(bytes);
    ASSERT_EQ(decoder.Feed(input.substr(0, split), &limits), RlErr::kOk);
    EXPECT_EQ(decoder.Finish(&out), RlErr::kCorruptData);
    ASSERT_EQ(out.RuleCount(), 1u);
    EXPECT_EQ(out.Rules().front().config.name, "original");
    ASSERT_EQ(decoder.Feed(input.substr(split), &limits), RlErr::kOk);
    ASSERT_EQ(decoder.Finish(&out), RlErr::kOk);
    std::string restored;
    EncodeLimiter(out, &restored);
    EXPECT_EQ(restored, bytes);
  }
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

  // Concurrency active_slots must match leased concurrency reservations, and lease entries
  // must reference existing rules with matching concurrency type and no duplicates.
  Rule conc;
  conc.config = RuleConfig{"conc", RuleType::kConcurrency, 4, 0, 0, 0, 0, 5000};
  conc.state.active_slots = 2;
  EXPECT_EQ(lim.RestoreState({conc}, {}, 1), RlErr::kCorruptData);

  Rule non_conc_slots = r;
  non_conc_slots.state.active_slots = 1;
  EXPECT_EQ(lim.RestoreState({non_conc_slots}, {}, 1), RlErr::kCorruptData);

  LeaseRecord ghost_rule{"l_ghost", 100, 200, 1, {{"missing", 1, true}}};
  EXPECT_EQ(lim.RestoreState({conc}, {ghost_rule}, 1), RlErr::kCorruptData);

  LeaseRecord wrong_flag{"l_flag", 100, 200, 1, {{"conc", 2, false}}};
  EXPECT_EQ(lim.RestoreState({conc}, {wrong_flag}, 1), RlErr::kCorruptData);

  LeaseRecord dup_entry{"l_dup", 100, 200, 1, {{"conc", 1, true}, {"conc", 1, true}}};
  EXPECT_EQ(lim.RestoreState({conc}, {dup_entry}, 2), RlErr::kCorruptData);

  // Lease seq must be non-zero, unique, and strictly below next_seq.
  LeaseRecord zero_seq{"l_zero", 100, 200, 0, {{"conc", 2, true}}};
  EXPECT_EQ(lim.RestoreState({conc}, {zero_seq}, 2), RlErr::kCorruptData);

  LeaseRecord valid_conc{"l_ok", 100, 200, 1, {{"conc", 2, true}}};
  EXPECT_EQ(lim.RestoreState({conc}, {valid_conc}, 1), RlErr::kCorruptData);
  EXPECT_EQ(lim.RestoreState({conc}, {valid_conc}, 2), RlErr::kOk);

  LeaseRecord dup_seq_a{"l_a", 100, 200, 1, {{"conc", 1, true}}};
  LeaseRecord dup_seq_b{"l_b", 100, 200, 1, {{"conc", 1, true}}};
  EXPECT_EQ(lim.RestoreState({conc}, {dup_seq_a, dup_seq_b}, 3), RlErr::kCorruptData);

  // Initialized token bucket balance must stay within [-max_debt * kTokenScale, limit * kTokenScale].
  Rule tb;
  tb.config = RuleConfig{"tb", RuleType::kTokenBucket, 10, 1000, 0, 10, 5, 0};
  tb.state.initialized = true;
  tb.state.tokens_scaled = 10 * kTokenScale + 1;
  EXPECT_EQ(lim.RestoreState({tb}, {}, 1), RlErr::kCorruptData);
  tb.state.tokens_scaled = -5 * kTokenScale - 1;
  EXPECT_EQ(lim.RestoreState({tb}, {}, 1), RlErr::kCorruptData);
  tb.state.tokens_scaled = 10 * kTokenScale;
  tb.state.refill_remainder = 1;
  EXPECT_EQ(lim.RestoreState({tb}, {}, 1), RlErr::kCorruptData);
  tb.state.refill_remainder = 0;
  EXPECT_EQ(lim.RestoreState({tb}, {}, 1), RlErr::kOk);

  // Restoring next_seq == UINT64_MAX must not wrap lease seq to 0 on subsequent Acquire/Renew.
  ASSERT_EQ(lim.RestoreState({conc}, {valid_conc}, UINT64_MAX), RlErr::kOk);
  int64_t new_exp = 0;
  ASSERT_EQ(lim.Renew("l_ok", 5000, 150, &new_exp), RlErr::kOk);
  AcquireResult acq;
  ASSERT_EQ(lim.Acquire({{"conc", 1}}, "l_next", 5000, 150, false, {}, &acq), RlErr::kOk);
  ASSERT_TRUE(acq.allowed);
  std::string enc;
  EncodeLimiter(lim, &enc);
  QuotaLimiter roundtrip;
  EXPECT_EQ(DecodeLimiter(enc, &roundtrip), RlErr::kOk);

  // SplitIntoChunks edge cases
  auto empty_chunks = SplitIntoChunks("", 1024);
  ASSERT_EQ(empty_chunks.size(), 1u);
  EXPECT_TRUE(empty_chunks[0].empty());
  auto zero_size_chunks = SplitIntoChunks("abc", 0);
  ASSERT_EQ(zero_size_chunks.size(), 1u);
  EXPECT_EQ(zero_size_chunks[0], "abc");
}

TEST(RlCodecTest, TokenRemainderSurvivesSegmentedRefillSettlementAndReload) {
  QuotaLimiter lim;
  ASSERT_EQ(lim.SetRule({"b", RuleType::kTokenBucket, 3, 60000, 0, 1}), RlErr::kOk);
  AcquireResult result;
  for (int64_t t : {0, 20000, 40000, 60000}) {
    ASSERT_EQ(lim.Acquire({{"b", 1}}, "", 0, t, false, {}, &result), RlErr::kOk);
    ASSERT_TRUE(result.allowed);
    std::string data;
    EncodeLimiter(lim, &data);
    ASSERT_EQ(DecodeLimiter(data, &lim), RlErr::kOk);
  }
  EXPECT_EQ(lim.Rules()[0].state.refill_remainder, 0);

  constexpr int64_t day = 86400000;
  QuotaLimiter segmented;
  ASSERT_EQ(segmented.SetRule({"long", RuleType::kTokenBucket, 1, day, 0, 1}), RlErr::kOk);
  ASSERT_EQ(segmented.Acquire({{"long", 1}}, "", 0, 0, false, {}, &result), RlErr::kOk);
  auto batch = segmented;
  std::mt19937 rng(105);
  int64_t now = 0;
  for (int i = 0; i < 1000; ++i) {
    now += 1 + rng() % 200;
    ASSERT_EQ(segmented.Acquire({{"long", 0}}, "L", 100, now, false, {}, &result), RlErr::kOk);
    ASSERT_TRUE(result.allowed);
    SettleResult settled;
    ++now;
    ASSERT_EQ(segmented.Settle("L", SettleMode::kActual, {{"long", 0}}, now, &settled), RlErr::kOk);
    if (i % 11 == 0) {
      std::string bytes;
      EncodeLimiter(segmented, &bytes);
      ASSERT_EQ(DecodeLimiter(bytes, &segmented), RlErr::kOk);
    }
    AcquireResult reference;
    ASSERT_EQ(segmented.Acquire({{"long", 1}}, "", 0, now, true, {}, &result), RlErr::kOk);
    ASSERT_EQ(batch.Acquire({{"long", 1}}, "", 0, now, true, {}, &reference), RlErr::kOk);
    EXPECT_EQ(result.retry_after_ms, day - now);
    EXPECT_EQ(result.retry_after_ms, reference.retry_after_ms);
    EXPECT_EQ(result.reset_after_ms, reference.reset_after_ms);
    EXPECT_EQ(result.rules[0].remaining, reference.rules[0].remaining);
  }
  ASSERT_EQ(segmented.Acquire({{"long", 1}}, "", 0, day + 1, false, {}, &result), RlErr::kOk);
  EXPECT_TRUE(result.allowed);
  EXPECT_EQ(result.reset_after_ms, day);
  EXPECT_EQ(segmented.Rules()[0].state.refill_remainder, 0);
}

TEST(RlCodecTest, V1RecordBoundariesAndAtomicDecode) {
  static_assert(kMaxReplayChunks > 4096);
  QuotaLimiter source;
  std::vector<RuleCost> costs;
  for (uint32_t i = 0; i < kMaxRulesPerKey; ++i) {
    std::string name = std::to_string(i);
    name.resize(kMaxRuleNameLen, 'x');
    ASSERT_EQ(source.SetRule({RmString(name), RuleType::kSlidingWindow, 4, 1000}, kMaxRulesPerKey), RlErr::kOk);
    costs.push_back({name, 1});
  }
  AcquireResult acq;
  for (char c : {'a', 'b', 'c', 'd'}) {
    ASSERT_EQ(source.Acquire(costs, std::string(kMaxLeaseIdLen, c), 5000, 0, false, {}, &acq), RlErr::kOk);
    ASSERT_TRUE(acq.allowed);
  }
  std::string payload, rewritten;
  EncodeLimiter(source, &payload);
  ASSERT_EQ(payload.size(), kHeaderBytes + kMaxRulesPerKey * (kRuleBytes + kMaxRuleNameLen) + 4 * kMaxLeaseBytes);
  EncodeLimiterChunks(source, [&](size_t idx, size_t total, std::string_view chunk) {
    EXPECT_EQ(idx * kDefaultAofChunkSize, rewritten.size());
    EXPECT_EQ(total, (payload.size() + kDefaultAofChunkSize - 1) / kDefaultAofChunkSize);
    EXPECT_LE(chunk.size(), kDefaultAofChunkSize);
    rewritten.append(chunk);
  });
  EXPECT_EQ(rewritten, payload);
  for (size_t step : {4095, 65535, 65536}) {
    LimiterDecoder decoder;
    for (size_t i = 0; i < rewritten.size(); i += step) {
      ASSERT_EQ(decoder.Feed(std::string_view(rewritten).substr(i, step)), RlErr::kOk);
    }
    QuotaLimiter loaded;
    ASSERT_EQ(decoder.Finish(&loaded), RlErr::kOk);
    std::string bytes;
    EncodeLimiter(loaded, &bytes);
    EXPECT_EQ(bytes, payload);
  }
  LimiterDecoder incomplete;
  ASSERT_EQ(incomplete.Feed(std::string_view(payload).substr(0, payload.size() - 1)), RlErr::kOk);
  EXPECT_EQ(incomplete.Finish(&source), RlErr::kCorruptData);
  EXPECT_EQ(source.ActiveLeaseCount(), 4u);
  EXPECT_EQ(incomplete.Feed("xx"), RlErr::kCorruptData);
}

TEST(RlCodecTest, SingleByteChunksAndRejectsEmptyEntryLease) {
  QuotaLimiter source;
  ASSERT_EQ(source.SetRule({"c", RuleType::kConcurrency, 1}), RlErr::kOk);
  AcquireResult acq;
  ASSERT_EQ(source.Acquire({{"c", 1}}, "lease", 100, 0, false, {}, &acq), RlErr::kOk);
  std::string bytes;
  EncodeLimiter(source, &bytes);
  LimiterDecoder decoder;
  for (const char& byte : bytes) ASSERT_EQ(decoder.Feed({&byte, 1}), RlErr::kOk);
  QuotaLimiter decoded;
  ASSERT_EQ(decoder.Finish(&decoded), RlErr::kOk);
  EXPECT_EQ(decoded.ActiveLeaseCount(), 1u);
  EXPECT_EQ(decoded.RestoreState({}, {LeaseRecord{"orphan", 0, 100, 1, {}}}, 2), RlErr::kCorruptData);
  EXPECT_EQ(decoded.ActiveLeaseCount(), 1u);
}

TEST(RlCodecTest, PeriodCreditPersistsAndChangesCanonicalDigest) {
  for (const auto& original : {RuleConfig{"g", RuleType::kGcra, 1, 60000, 2},
                               RuleConfig{"b", RuleType::kTokenBucket, 2, 60000, 0, 1}}) {
    QuotaLimiter lim;
    ASSERT_EQ(lim.SetRule(original), RlErr::kOk);
    AcquireResult result;
    const std::vector<RuleCost> costs{{std::string(original.name), 2}};
    ASSERT_EQ(lim.Acquire(costs, "", 0, 0, false, {}, &result), RlErr::kOk);
    auto fast = original;
    fast.period_ms = 1000;
    ASSERT_EQ(lim.SetRule(fast, 1, 20000), RlErr::kOk);
    const auto& credit = lim.Rules()[0].state.fractional_credit;
    EXPECT_EQ(credit.numerator, 1);
    EXPECT_EQ(credit.denominator, 3);

    std::string encoded;
    EncodeLimiter(lim, &encoded);
    QuotaLimiter restored;
    ASSERT_EQ(DecodeLimiter(encoded, &restored), RlErr::kOk);
    EXPECT_EQ(restored.Rules()[0].state, lim.Rules()[0].state);
    uint8_t expected[16], digest[16];
    ComputeCanonicalDigest(lim, expected);
    ComputeCanonicalDigest(restored, digest);
    EXPECT_EQ(std::memcmp(expected, digest, sizeof(digest)), 0);

    // The last three v1 state words are the two window counters and active slots.
    const auto offset = encoded.size() - 4 - 3 * 8;
    for (auto invalid : {FractionalCredit{0, 3}, FractionalCredit{3, 3}, FractionalCredit{2, 4},
                         FractionalCredit{1, 0}}) {
      auto corrupted = encoded;
      corrupted[offset] = static_cast<char>(invalid.numerator);
      corrupted[offset + 8] = static_cast<char>(invalid.denominator);
      EXPECT_EQ(DecodeLimiter(corrupted, &restored), RlErr::kCorruptData);
      EXPECT_EQ(restored.Rules()[0].state, lim.Rules()[0].state);
    }
    encoded.replace(offset, 16, 16, '\0');
    QuotaLimiter legacy;
    ASSERT_EQ(DecodeLimiter(encoded, &legacy), RlErr::kOk);
    EXPECT_EQ(legacy.Rules()[0].state.fractional_credit, FractionalCredit{});
    ComputeCanonicalDigest(legacy, digest);
    EXPECT_NE(std::memcmp(expected, digest, sizeof(digest)), 0);
    ASSERT_EQ(restored.SetRule(original, 1, 21000), RlErr::kOk);
    ASSERT_EQ(restored.Acquire(costs, "", 0, 61000, false, {}, &result), RlErr::kOk);
    EXPECT_TRUE(result.allowed);
  }
}
