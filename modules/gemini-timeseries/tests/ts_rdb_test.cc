#define REDISMODULE_EXPERIMENTAL_API
extern "C" {
#include "redismodule.h"
}
#include "mock_redismodule_io.h"

#include <gtest/gtest.h>

#include <cmath>
#include <vector>

#include "ts_aggregation.h"
#include "ts_codec.h"
#include "ts_series.h"
#include "ts_type.h"

using namespace gemini_ts;

class TsRdbTest : public ::testing::Test {
 protected:
  void SetUp() override { InstallMockRedisModuleIO(); }
};

TEST_F(TsRdbTest, RoundTripCompressedAndUncompressedAndOpenRule) {
  for (ChunkEncoding enc : {ChunkEncoding::kCompressed, ChunkEncoding::kUncompressed}) {
    TimeSeriesOptions opts;
    opts.retention_ms = 60000;
    opts.chunk_size_bytes = 128;
    opts.encoding = enc;
    opts.duplicate_policy = DuplicatePolicy::kLast;
    opts.ignore_max_time_diff = 5;
    opts.ignore_max_val_diff = 0.25;
    opts.labels = {{"env", "prod"}, {"sensor", "cpu"}};

    TimeSeries* ts = TimeSeries::Create(opts);
    ASSERT_TRUE(ts->AddRule("cpu:avg:1m", AggType::kAvg, 60000, 0));

    for (int i = 0; i < 200; i++) {
      ASSERT_EQ(ts->AddSample(100000 + i * 100, 50.0 + (i % 13) * 0.5, DuplicatePolicy::kDefault), AddStatus::kOk);
    }

    MockRdbStream stream;
    RdbSaveTimeSeries(stream.IO(), ts);
    stream.Rewind();

    void* raw = RdbLoadTimeSeries(stream.IO(), kTsRdbEncVer);
    ASSERT_NE(raw, nullptr);
    auto* loaded = static_cast<TimeSeries*>(raw);

    EXPECT_EQ(loaded->RetentionMs(), ts->RetentionMs());
    EXPECT_EQ(loaded->ChunkSizeBytes(), ts->ChunkSizeBytes());
    EXPECT_EQ(loaded->Encoding(), ts->Encoding());
    EXPECT_EQ(loaded->GetDuplicatePolicy(), ts->GetDuplicatePolicy());
    EXPECT_EQ(loaded->TotalSamples(), ts->TotalSamples());
    EXPECT_EQ(loaded->Labels().size(), 2U);
    ASSERT_EQ(loaded->Rules().size(), 1U);
    EXPECT_TRUE(loaded->Rules()[0].has_open_bucket);

    Sample s1, s2;
    ASSERT_TRUE(ts->Rules()[0].GetLatestSample(&s1));
    ASSERT_TRUE(loaded->Rules()[0].GetLatestSample(&s2));
    EXPECT_EQ(s1.ts, s2.ts);
    EXPECT_DOUBLE_EQ(s1.val, s2.val);

    // Canonical Digest must match
    MockDigest d1, d2;
    DigestTimeSeries(d1.Handle(), ts);
    DigestTimeSeries(d2.Handle(), loaded);
    EXPECT_TRUE(d1.ended);
    EXPECT_EQ(d1.bytes, d2.bytes);

    TimeSeries::Destroy(loaded);
    TimeSeries::Destroy(ts);
  }
}

TEST_F(TsRdbTest, CanonicalDigestIndependentOfEncoding) {
  TimeSeriesOptions o1;
  o1.encoding = ChunkEncoding::kCompressed;
  o1.chunk_size_bytes = 64;
  TimeSeriesOptions o2 = o1;
  o2.encoding = ChunkEncoding::kUncompressed;
  o2.chunk_size_bytes = 4096;

  TimeSeries* t1 = TimeSeries::Create(o1);
  TimeSeries* t2 = TimeSeries::Create(o2);

  for (int i = 0; i < 100; i++) {
    ASSERT_EQ(t1->AddSample(1000 + i * 10, i * 1.25, DuplicatePolicy::kDefault), AddStatus::kOk);
    ASSERT_EQ(t2->AddSample(1000 + i * 10, i * 1.25, DuplicatePolicy::kDefault), AddStatus::kOk);
  }

  MockDigest d1, d2;
  DigestTimeSeries(d1.Handle(), t1);
  DigestTimeSeries(d2.Handle(), t2);
  EXPECT_EQ(d1.bytes, d2.bytes);

  TimeSeries::Destroy(t1);
  TimeSeries::Destroy(t2);
}

TEST_F(TsRdbTest, AofRewriteAndLoadChunkRoundTrip) {
  TimeSeriesOptions opts;
  opts.chunk_size_bytes = 128;
  opts.labels = {{"host", "node1"}};
  TimeSeries* ts = TimeSeries::Create(opts);
  for (int i = 0; i < 500; i++) {
    ASSERT_EQ(ts->AddSample(1000 + i * 10, std::sin(i * 0.1) * 100.0, DuplicatePolicy::kDefault), AddStatus::kOk);
  }

  MockAofStream aof;
  AofRewriteTimeSeries(aof.IO(), nullptr, ts);
  ASSERT_GE(aof.commands.size(), 2U);

  TimeSeries* rebuilt = nullptr;
  for (const auto& cmd : aof.commands) {
    ASSERT_EQ(cmd.cmdname, "TS.LOADCHUNK");
    ASSERT_EQ(cmd.args.size(), 2U);
    ASSERT_TRUE(ApplyTimeSeriesAofChunk(reinterpret_cast<const uint8_t*>(cmd.args[1].data()),
                                        cmd.args[1].size(), &rebuilt));
  }
  ASSERT_NE(rebuilt, nullptr);
  EXPECT_EQ(rebuilt->TotalSamples(), ts->TotalSamples());

  MockDigest d1, d2;
  DigestTimeSeries(d1.Handle(), ts);
  DigestTimeSeries(d2.Handle(), rebuilt);
  EXPECT_EQ(d1.bytes, d2.bytes);

  TimeSeries::Destroy(rebuilt);
  TimeSeries::Destroy(ts);
}

TEST_F(TsRdbTest, TruncatedRdbAndBadEncverRejected) {
  TimeSeriesOptions opts;
  TimeSeries* ts = TimeSeries::Create(opts);
  ts->AddSample(100, 1.0, DuplicatePolicy::kDefault);

  MockRdbStream stream;
  RdbSaveTimeSeries(stream.IO(), ts);
  TimeSeries::Destroy(ts);

  // Wrong encver
  stream.Rewind();
  EXPECT_EQ(RdbLoadTimeSeries(stream.IO(), 99), nullptr);

  // Truncated at various points
  for (size_t cut = 0; cut < stream.buf.size(); cut += std::max<size_t>(1, stream.buf.size() / 15)) {
    MockRdbStream trunc;
    trunc.buf.assign(stream.buf.begin(), stream.buf.begin() + static_cast<ptrdiff_t>(cut));
    EXPECT_EQ(RdbLoadTimeSeries(trunc.IO(), kTsRdbEncVer), nullptr);
  }
}

TEST_F(TsRdbTest, DefragPreservesDataAndPointers) {
  TimeSeriesOptions opts;
  opts.chunk_size_bytes = 64;
  opts.labels = {{"env", "prod"}};
  TimeSeries* ts = TimeSeries::Create(opts);
  for (int i = 0; i < 150; i++) {
    ASSERT_EQ(ts->AddSample(1000 + i * 10, i * 0.5, DuplicatePolicy::kDefault), AddStatus::kOk);
  }

  MockDigest before;
  DigestTimeSeries(before.Handle(), ts);

  ts->Defrag([](void*, void* ptr) -> void* { return Mock_DefragAlloc(nullptr, ptr); }, nullptr);

  MockDigest after;
  DigestTimeSeries(after.Handle(), ts);
  EXPECT_EQ(before.bytes, after.bytes);
  TimeSeries::Destroy(ts);
}

TEST_F(TsRdbTest, TwaPrevBucketLastPersistsAcrossRdbAndAof) {
  TimeSeriesOptions opts;
  TimeSeries* ts = TimeSeries::Create(opts);
  ASSERT_TRUE(ts->AddRule("twa:dst", AggType::kTwa, 100, 0));

  // First bucket [0, 100) flushes on sample at t=150, recording prev_bucket_last = {50, 10.0}
  std::vector<CompactionFlush> fl_orig;
  ASSERT_EQ(ts->AddSample(50, 10.0, DuplicatePolicy::kDefault, &fl_orig), AddStatus::kOk);
  ASSERT_EQ(ts->AddSample(150, 30.0, DuplicatePolicy::kDefault, &fl_orig), AddStatus::kOk);
  ASSERT_EQ(fl_orig.size(), 1U);
  ASSERT_TRUE(ts->Rules()[0].has_prev_bucket_last);

  // RDB round-trip
  MockRdbStream stream;
  RdbSaveTimeSeries(stream.IO(), ts);
  stream.Rewind();
  auto* rdb_loaded = static_cast<TimeSeries*>(RdbLoadTimeSeries(stream.IO(), kTsRdbEncVer));
  ASSERT_NE(rdb_loaded, nullptr);
  ASSERT_TRUE(rdb_loaded->Rules()[0].has_prev_bucket_last);

  // AOF chunk round-trip
  auto aof_chunks = EncodeTimeSeriesAofChunks(*ts, 4096);
  TimeSeries* aof_loaded = nullptr;
  for (const auto& c : aof_chunks) {
    ASSERT_TRUE(ApplyTimeSeriesAofChunk(reinterpret_cast<const uint8_t*>(c.data()), c.size(), &aof_loaded));
  }
  ASSERT_NE(aof_loaded, nullptr);
  ASSERT_TRUE(aof_loaded->Rules()[0].has_prev_bucket_last);

  // Next bucket flush on all three must produce identical TWA values (using prev_bucket_last)
  std::vector<CompactionFlush> f1, f2, f3;
  ASSERT_EQ(ts->AddSample(250, 50.0, DuplicatePolicy::kDefault, &f1), AddStatus::kOk);
  ASSERT_EQ(rdb_loaded->AddSample(250, 50.0, DuplicatePolicy::kDefault, &f2), AddStatus::kOk);
  ASSERT_EQ(aof_loaded->AddSample(250, 50.0, DuplicatePolicy::kDefault, &f3), AddStatus::kOk);
  ASSERT_EQ(f1.size(), 1U);
  ASSERT_EQ(f2.size(), 1U);
  ASSERT_EQ(f3.size(), 1U);
  EXPECT_DOUBLE_EQ(f1[0].value, f2[0].value);
  EXPECT_DOUBLE_EQ(f1[0].value, f3[0].value);

  TimeSeries::Destroy(aof_loaded);
  TimeSeries::Destroy(rdb_loaded);
  TimeSeries::Destroy(ts);
}

TEST_F(TsRdbTest, MetadataBeyondLegacyReadLimitsSurvivesRdbAndAof) {
  TimeSeriesOptions opts;
  for (int i = 0; i < 100001; ++i) opts.labels.push_back({"l" + std::to_string(i), "v"});
  auto* ts = TimeSeries::Create(opts);
  ASSERT_NE(ts, nullptr);
  for (int i = 0; i < 10001; ++i) ASSERT_TRUE(ts->AddRule("r" + std::to_string(i), AggType::kAvg, 1000, 0));
  MockRdbStream stream;
  RdbSaveTimeSeries(stream.IO(), ts);
  stream.Rewind();
  auto* rdb = static_cast<TimeSeries*>(RdbLoadTimeSeries(stream.IO(), kTsRdbEncVer));
  TimeSeries* aof = nullptr;
  for (const auto& chunk : EncodeTimeSeriesAofChunks(*ts, 65536)) {
    ASSERT_TRUE(ApplyTimeSeriesAofChunk(reinterpret_cast<const uint8_t*>(chunk.data()), chunk.size(), &aof));
  }
  for (auto* copy : {rdb, aof}) {
    ASSERT_NE(copy, nullptr);
    EXPECT_EQ(copy->Labels().size(), 100001u);
    EXPECT_EQ(copy->Rules().size(), 10001u);
    EXPECT_EQ(copy->Rules().back().dest_key, "r10000");
    TimeSeries::Destroy(copy);
  }
  TimeSeries::Destroy(ts);
}
