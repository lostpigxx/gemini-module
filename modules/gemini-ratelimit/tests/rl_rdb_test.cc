#define REDISMODULE_EXPERIMENTAL_API
extern "C" {
#include "redismodule.h"
}
#include "mock_redismodule_io.h"

#include <gtest/gtest.h>

#include <cstring>
#include <new>
#include <string>

#include "rl_codec.h"
#include "rl_engine.h"
#include "rl_type.h"
#include "rm_alloc.h"

using namespace gemini_ratelimit;

class RateLimitRdbTest : public ::testing::Test {
 protected:
  void SetUp() override { InstallMockRedisModuleIO(); }
};

TEST_F(RateLimitRdbTest, RdbSaveLoadCopyDigestAndMemUsage) {
  auto* lim = new (RMAlloc(sizeof(QuotaLimiter))) QuotaLimiter();

  RuleConfig r1{"rpm", RuleType::kGcra, 60, 60000, 10, 0, 0, 0};
  RuleConfig r2{"tpm", RuleType::kTokenBucket, 100000, 60000, 0, 100000, 5000, 0};
  RuleConfig r3{"conc", RuleType::kConcurrency, 4, 0, 0, 0, 0, 30000};
  RuleConfig r4{"win", RuleType::kSlidingWindow, 50, 10000, 0, 0, 0, 0};
  ASSERT_EQ(lim->SetRule(r1), RlErr::kOk);
  ASSERT_EQ(lim->SetRule(r2), RlErr::kOk);
  ASSERT_EQ(lim->SetRule(r3), RlErr::kOk);
  ASSERT_EQ(lim->SetRule(r4), RlErr::kOk);

  LimiterLimits limits;
  AcquireResult acq;
  ASSERT_EQ(lim->Acquire({{"rpm", 1}, {"tpm", 4000}, {"conc", 1}, {"win", 5}}, "req-1", 10000, 5000, false, limits,
                         &acq),
            RlErr::kOk);
  ASSERT_TRUE(acq.allowed);

  MockRdbStream stream;
  RdbSaveRateLimit(stream.IO(), lim);
  stream.Rewind();

  void* raw = RdbLoadRateLimit(stream.IO(), kRateLimitRdbEncVer);
  ASSERT_NE(raw, nullptr);
  auto* loaded = static_cast<QuotaLimiter*>(raw);

  EXPECT_EQ(loaded->RuleCount(), lim->RuleCount());
  EXPECT_EQ(loaded->ActiveLeaseCount(), lim->ActiveLeaseCount());
  EXPECT_GT(RateLimitMemUsage2(nullptr, loaded, 0), 0u);
  EXPECT_EQ(FreeEffortRateLimit2(nullptr, loaded), loaded->RuleCount() + loaded->ActiveLeaseCount() + 1);

  MockDigest d1, d2, d3;
  DigestRateLimit(d1.Handle(), lim);
  DigestRateLimit(d2.Handle(), loaded);
  EXPECT_TRUE(d1.ended);
  EXPECT_EQ(d1.bytes, d2.bytes);

  void* copied_raw = CopyRateLimit2(nullptr, lim);
  ASSERT_NE(copied_raw, nullptr);
  DigestRateLimit(d3.Handle(), copied_raw);
  EXPECT_EQ(d1.bytes, d3.bytes);

  // Verify deep-copy isolation: mutating copied limiter does not affect original
  auto* copied_lim = static_cast<QuotaLimiter*>(copied_raw);
  SettleResult copy_settle;
  ASSERT_EQ(copied_lim->Settle("req-1", SettleMode::kActual, {{"tpm", 1000}}, 5000, &copy_settle), RlErr::kOk);
  EXPECT_EQ(copied_lim->ActiveLeaseCount(), 0u);
  EXPECT_EQ(lim->ActiveLeaseCount(), 1u);
  MockDigest d_orig_after, d_copy_after;
  DigestRateLimit(d_orig_after.Handle(), lim);
  DigestRateLimit(d_copy_after.Handle(), copied_lim);
  EXPECT_EQ(d_orig_after.bytes, d1.bytes);
  EXPECT_NE(d_copy_after.bytes, d1.bytes);

  // Unsupported encver
  stream.Rewind();
  EXPECT_EQ(RdbLoadRateLimit(stream.IO(), kRateLimitRdbEncVer + 1), nullptr);

  // Null-pointer safety
  EXPECT_EQ(RateLimitMemUsage2(nullptr, nullptr, 0), 0u);
  EXPECT_EQ(CopyRateLimit2(nullptr, nullptr), nullptr);
  EXPECT_EQ(FreeEffortRateLimit2(nullptr, nullptr), 1u);
  MockDigest d_null;
  DigestRateLimit(d_null.Handle(), nullptr);
  EXPECT_FALSE(d_null.ended);
  FreeRateLimit(nullptr);

  // Defrag callback
  void* defrag_val = lim;
  EXPECT_EQ(DefragRateLimit(nullptr, nullptr, &defrag_val), 0);

  // AOF rewrite
  MockAofStream aof;
  AofRewriteRateLimit(aof.IO(), nullptr, lim);
  ASSERT_EQ(aof.commands.size(), 1u);
  EXPECT_EQ(aof.commands[0].cmdname, "RL.LOADCHUNK");
  ASSERT_EQ(aof.commands[0].args.size(), 4u);
  EXPECT_EQ(aof.commands[0].args[1], "0");
  EXPECT_EQ(aof.commands[0].args[2], "1");

  // Corrupt RDB payload & empty stream
  MockRdbStream corrupt;
  const char* bad = "not_valid_rl";
  Mock_SaveStringBuffer(corrupt.IO(), bad, std::strlen(bad));
  corrupt.Rewind();
  EXPECT_EQ(RdbLoadRateLimit(corrupt.IO(), kRateLimitRdbEncVer), nullptr);

  MockRdbStream empty;
  EXPECT_EQ(RdbLoadRateLimit(empty.IO(), kRateLimitRdbEncVer), nullptr);

  FreeRateLimit(copied_raw);
  FreeRateLimit(loaded);
  FreeRateLimit(lim);
}

TEST_F(RateLimitRdbTest, AofRewriteMultiChunk) {
  auto* lim = new (RMAlloc(sizeof(QuotaLimiter))) QuotaLimiter();
  RuleConfig conc{"conc", RuleType::kConcurrency, 2000, 0, 0, 0, 0, 60000};
  ASSERT_EQ(lim->SetRule(conc), RlErr::kOk);

  LimiterLimits limits;
  limits.max_leases = 4096;
  AcquireResult acq;
  for (int i = 0; i < 1500; ++i) {
    std::string lid = "lease_long_identifier_for_chunk_test_" + std::to_string(i);
    ASSERT_EQ(lim->Acquire({{"conc", 1}}, lid, 60000, 1000, false, limits, &acq), RlErr::kOk);
    ASSERT_TRUE(acq.allowed);
  }

  MockAofStream aof;
  AofRewriteRateLimit(aof.IO(), nullptr, lim);
  ASSERT_GT(aof.commands.size(), 1u);

  std::string reassembled;
  for (size_t i = 0; i < aof.commands.size(); ++i) {
    EXPECT_EQ(aof.commands[i].cmdname, "RL.LOADCHUNK");
    EXPECT_EQ(aof.commands[i].args[1], std::to_string(i));
    EXPECT_EQ(aof.commands[i].args[2], std::to_string(aof.commands.size()));
    reassembled += aof.commands[i].args[3];
  }

  QuotaLimiter decoded;
  ASSERT_EQ(DecodeLimiter(reassembled, &decoded), RlErr::kOk);
  EXPECT_EQ(decoded.ActiveLeaseCount(), 1500u);

  FreeRateLimit(lim);
}
