extern "C" {
#include "valkeymodule.h"
}
#include "mock_valkeymodule_io.h"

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
  void SetUp() override { InstallMockValkeyModuleIO(); }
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

TEST_F(TsRdbTest, EmptySourceKeyAndOpenBucketDigestAndStreamingAofBounds) {
  // 1. Empty string source key vs no source key round-trips cleanly in RDB v2 & AOF v2
  TimeSeriesOptions o1;
  TimeSeries* s_none = TimeSeries::Create(o1);
  TimeSeries* s_empty = TimeSeries::Create(o1);
  s_empty->SetSourceKey("");

  MockDigest dn, de;
  DigestTimeSeries(dn.Handle(), s_none);
  DigestTimeSeries(de.Handle(), s_empty);
  EXPECT_NE(dn.bytes, de.bytes);

  MockRdbStream stream;
  RdbSaveTimeSeries(stream.IO(), s_empty);
  stream.Rewind();
  auto* rdb_empty = static_cast<TimeSeries*>(RdbLoadTimeSeries(stream.IO(), kTsRdbEncVer));
  ASSERT_NE(rdb_empty, nullptr);
  EXPECT_TRUE(rdb_empty->HasSourceKey());
  EXPECT_EQ(rdb_empty->SourceKey(), "");

  TimeSeries* aof_empty = nullptr;
  for (const auto& pkt : EncodeTimeSeriesAofChunks(*s_empty, 4096)) {
    ASSERT_TRUE(ApplyTimeSeriesAofChunk(reinterpret_cast<const uint8_t*>(pkt.data()), pkt.size(), &aof_empty));
  }
  ASSERT_NE(aof_empty, nullptr);
  EXPECT_TRUE(aof_empty->HasSourceKey());
  EXPECT_EQ(aof_empty->SourceKey(), "");

  TimeSeries::Destroy(aof_empty);
  TimeSeries::Destroy(rdb_empty);
  TimeSeries::Destroy(s_empty);
  TimeSeries::Destroy(s_none);

  // 2. Digest covers open bucket max/min/first/last/m2/twa (Issue #106 #16)
  TimeSeriesOptions o_max;
  o_max.retention_ms = 5;
  o_max.chunk_size_bytes = 48;
  o_max.encoding = ChunkEncoding::kUncompressed;
  TimeSeries* t1 = TimeSeries::Create(o_max);
  TimeSeries* t2 = TimeSeries::Create(o_max);
  ASSERT_TRUE(t1->AddRule("d", AggType::kMax, 100, 0));
  ASSERT_TRUE(t2->AddRule("d", AggType::kMax, 100, 0));
  for (auto [ts_v, v1, v2] : std::vector<std::tuple<int64_t, double, double>>{
           {1, 7.0, 4.0}, {2, 1.0, 4.0}, {3, 1.0, 1.0}, {11, 1.0, 1.0}}) {
    ASSERT_EQ(t1->AddSample(ts_v, v1, DuplicatePolicy::kDefault), AddStatus::kOk);
    ASSERT_EQ(t2->AddSample(ts_v, v2, DuplicatePolicy::kDefault), AddStatus::kOk);
  }
  MockDigest dm1, dm2;
  DigestTimeSeries(dm1.Handle(), t1);
  DigestTimeSeries(dm2.Handle(), t2);
  EXPECT_NE(dm1.bytes, dm2.bytes);
  TimeSeries::Destroy(t1);
  TimeSeries::Destroy(t2);

  // 3. Streaming AOF splits oversized uncompressed/compressed chunks to <= aof_chunk_bytes (Issue #106 #15)
  for (ChunkEncoding enc : {ChunkEncoding::kUncompressed, ChunkEncoding::kCompressed}) {
    TimeSeriesOptions o_big;
    o_big.chunk_size_bytes = 16384;
    o_big.encoding = enc;
    TimeSeries* big = TimeSeries::Create(o_big);
    for (int i = 0; i < 1025; i++) {
      ASSERT_EQ(big->AddSample(1000 + i, static_cast<double>(i) * 1.37 + std::sin(i * 0.7), DuplicatePolicy::kDefault),
                AddStatus::kOk);
    }
    size_t max_pkt = 0;
    size_t pkt_count = 0;
    TimeSeries* rebuilt = nullptr;
    StreamTimeSeriesAofChunks(*big, 4096, [&](const char* data, size_t len) {
      max_pkt = std::max(max_pkt, len);
      pkt_count++;
      ASSERT_TRUE(ApplyTimeSeriesAofChunk(reinterpret_cast<const uint8_t*>(data), len, &rebuilt));
    });
    ASSERT_NE(rebuilt, nullptr);
    EXPECT_LE(max_pkt, 4096U);
    EXPECT_GE(pkt_count, 2U);
    EXPECT_EQ(rebuilt->TotalSamples(), 1025U);
    EXPECT_EQ(rebuilt->ChunkCount(), big->ChunkCount());

    // Digest must match AND subsequent appends must succeed
    MockDigest db1, db2;
    DigestTimeSeries(db1.Handle(), big);
    DigestTimeSeries(db2.Handle(), rebuilt);
    EXPECT_EQ(db1.bytes, db2.bytes);
    ASSERT_EQ(rebuilt->AddSample(5000, 42.0, DuplicatePolicy::kDefault), AddStatus::kOk);
    EXPECT_EQ(rebuilt->TotalSamples(), 1026U);

    TimeSeries::Destroy(rebuilt);
    TimeSeries::Destroy(big);
  }
}

TEST_F(TsRdbTest, ManyChunksAndCorruptHugeChunkCountHandledSafely) {
  // > 10,000 chunks round-trips cleanly without arbitrary cap (Issue #106 #5)
  TimeSeriesOptions opts;
  opts.encoding = ChunkEncoding::kUncompressed;
  opts.chunk_size_bytes = 48;  // 3 samples per chunk
  TimeSeries* ts = TimeSeries::Create(opts);
  for (int i = 0; i < 30003; i++) {
    ASSERT_EQ(ts->AddSample(i, static_cast<double>(i), DuplicatePolicy::kDefault), AddStatus::kOk);
  }
  ASSERT_EQ(ts->ChunkCount(), 10001U);

  MockRdbStream stream;
  RdbSaveTimeSeries(stream.IO(), ts);
  stream.Rewind();
  auto* loaded = static_cast<TimeSeries*>(RdbLoadTimeSeries(stream.IO(), kTsRdbEncVer));
  ASSERT_NE(loaded, nullptr);
  EXPECT_EQ(loaded->ChunkCount(), 10001U);
  EXPECT_EQ(loaded->TotalSamples(), 30003U);
  TimeSeries::Destroy(loaded);
  TimeSeries::Destroy(ts);

  // Truncated RDB claiming 20,000,000 chunks must fail cleanly without pre-allocating
  MockRdbStream bad;
  ValkeyModule_SaveUnsigned(bad.IO(), 0);      // retention
  ValkeyModule_SaveUnsigned(bad.IO(), 48);     // chunk_size
  ValkeyModule_SaveUnsigned(bad.IO(), 1);      // uncompressed
  ValkeyModule_SaveUnsigned(bad.IO(), 0);      // block
  ValkeyModule_SaveUnsigned(bad.IO(), 0);      // ignore_time
  ValkeyModule_SaveDouble(bad.IO(), 0.0);      // ignore_val
  ValkeyModule_SaveUnsigned(bad.IO(), 0);      // has_source_key = 0
  ValkeyModule_SaveUnsigned(bad.IO(), 0);      // n_labels
  ValkeyModule_SaveUnsigned(bad.IO(), 0);      // n_rules
  ValkeyModule_SaveUnsigned(bad.IO(), 20000000ULL);  // n_chunks (truncated right after!)
  bad.Rewind();
  EXPECT_EQ(RdbLoadTimeSeries(bad.IO(), kTsRdbEncVer), nullptr);
}

TEST_F(TsRdbTest, RdbV1BackwardCompatAndCorruptM2ScaleAndMetaAppendComplete) {
  // 1. RDB v1 backward compatibility (twa_area integral -> mean conversion, empty source_key = no source)
  MockRdbStream v1;
  ValkeyModule_SaveUnsigned(v1.IO(), 0);       // retention
  ValkeyModule_SaveUnsigned(v1.IO(), 4096);    // chunk_size
  ValkeyModule_SaveUnsigned(v1.IO(), 0);       // compressed
  ValkeyModule_SaveUnsigned(v1.IO(), 0);       // block
  ValkeyModule_SaveUnsigned(v1.IO(), 0);       // ignore_time
  ValkeyModule_SaveDouble(v1.IO(), 0.0);       // ignore_val
  ValkeyModule_SaveStringBuffer(v1.IO(), "", 0);  // v1 empty source_key -> no source
  ValkeyModule_SaveUnsigned(v1.IO(), 0);       // n_labels
  ValkeyModule_SaveUnsigned(v1.IO(), 1);       // n_rules
  ValkeyModule_SaveStringBuffer(v1.IO(), "dst", 3);
  ValkeyModule_SaveUnsigned(v1.IO(), static_cast<uint64_t>(AggType::kTwa));
  ValkeyModule_SaveSigned(v1.IO(), 100);
  ValkeyModule_SaveSigned(v1.IO(), 0);
  ValkeyModule_SaveUnsigned(v1.IO(), 1);       // has_open_bucket
  // BucketAccumulator v1 layout (no m2_scale, twa_area = integral = 15.0 * 10 = 150.0)
  ValkeyModule_SaveSigned(v1.IO(), 0);         // bucket_start
  ValkeyModule_SaveSigned(v1.IO(), 100);       // bucket_end
  ValkeyModule_SaveSigned(v1.IO(), 10);        // first_ts
  ValkeyModule_SaveSigned(v1.IO(), 20);        // last_ts
  ValkeyModule_SaveDouble(v1.IO(), 10.0);      // first_val
  ValkeyModule_SaveDouble(v1.IO(), 20.0);      // last_val
  ValkeyModule_SaveDouble(v1.IO(), 10.0);      // min_val
  ValkeyModule_SaveDouble(v1.IO(), 20.0);      // max_val
  ValkeyModule_SaveDouble(v1.IO(), 30.0);      // sum
  ValkeyModule_SaveDouble(v1.IO(), 15.0);      // mean
  ValkeyModule_SaveDouble(v1.IO(), 50.0);      // m2
  ValkeyModule_SaveDouble(v1.IO(), 150.0);     // v1 twa_area (integral over dt=10 -> mean 15.0)
  ValkeyModule_SaveSigned(v1.IO(), 10);        // twa_start_ts
  ValkeyModule_SaveSigned(v1.IO(), 20);        // twa_end_ts
  ValkeyModule_SaveUnsigned(v1.IO(), 2);       // count
  ValkeyModule_SaveUnsigned(v1.IO(), 0);       // has_nan
  ValkeyModule_SaveUnsigned(v1.IO(), 0);       // has_prev_bucket_last
  ValkeyModule_SaveUnsigned(v1.IO(), 0);       // n_chunks
  v1.Rewind();

  auto* loaded_v1 = static_cast<TimeSeries*>(RdbLoadTimeSeries(v1.IO(), kTsRdbEncVerV1));
  ASSERT_NE(loaded_v1, nullptr);
  EXPECT_FALSE(loaded_v1->HasSourceKey());
  ASSERT_EQ(loaded_v1->Rules().size(), 1U);
  Sample lat{};
  ASSERT_TRUE(loaded_v1->Rules()[0].GetLatestSample(&lat));
  EXPECT_DOUBLE_EQ(lat.val, 15.0);
  EXPECT_DOUBLE_EQ(loaded_v1->Rules()[0].open_bucket.m2_scale, 1.0);
  TimeSeries::Destroy(loaded_v1);

  // 2. Corrupt m2_scale values (0, -1, subnormal, NaN, Inf) must be rejected in RDB v2
  for (double bad_scale : {0.0, -1.0, std::numeric_limits<double>::denorm_min(),
                           std::numeric_limits<double>::quiet_NaN(),
                           std::numeric_limits<double>::infinity()}) {
    MockRdbStream s;
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), 4096);
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveDouble(s.IO(), 0.0);
    ValkeyModule_SaveUnsigned(s.IO(), 0);  // has_source_key
    ValkeyModule_SaveUnsigned(s.IO(), 0);  // n_labels
    ValkeyModule_SaveUnsigned(s.IO(), 1);  // n_rules
    ValkeyModule_SaveStringBuffer(s.IO(), "dst", 3);
    ValkeyModule_SaveUnsigned(s.IO(), static_cast<uint64_t>(AggType::kAvg));
    ValkeyModule_SaveSigned(s.IO(), 100);
    ValkeyModule_SaveSigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), 1);
    ValkeyModule_SaveSigned(s.IO(), 0);
    ValkeyModule_SaveSigned(s.IO(), 100);
    ValkeyModule_SaveSigned(s.IO(), 10);
    ValkeyModule_SaveSigned(s.IO(), 10);
    ValkeyModule_SaveDouble(s.IO(), 1.0);
    ValkeyModule_SaveDouble(s.IO(), 1.0);
    ValkeyModule_SaveDouble(s.IO(), 1.0);
    ValkeyModule_SaveDouble(s.IO(), 1.0);
    ValkeyModule_SaveDouble(s.IO(), 1.0);
    ValkeyModule_SaveDouble(s.IO(), 1.0);
    ValkeyModule_SaveDouble(s.IO(), 0.0);
    ValkeyModule_SaveDouble(s.IO(), bad_scale);  // corrupt m2_scale
    ValkeyModule_SaveDouble(s.IO(), 0.0);
    ValkeyModule_SaveSigned(s.IO(), 10);
    ValkeyModule_SaveSigned(s.IO(), 10);
    ValkeyModule_SaveUnsigned(s.IO(), 1);
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    ValkeyModule_SaveUnsigned(s.IO(), 0);
    s.Rewind();
    EXPECT_EQ(RdbLoadTimeSeries(s.IO(), kTsRdbEncVer), nullptr);
  }

  // 3. Large labels forcing rule spill into kKindMetaAppend tracks out_meta_complete accurately
  TimeSeriesOptions o_meta;
  for (int i = 0; i < 300; i++) {
    o_meta.labels.push_back({"label_key_" + std::to_string(i), "label_val_" + std::to_string(i)});
  }
  TimeSeries* ts_meta = TimeSeries::Create(o_meta);
  ASSERT_TRUE(ts_meta->AddRule("spill:dst", AggType::kSum, 100, 0));
  auto pkts = EncodeTimeSeriesAofChunks(*ts_meta, 4096);
  ASSERT_GE(pkts.size(), 2U);

  TimeSeries* rebuilt = nullptr;
  std::vector<bool> complete_flags;
  for (const auto& p : pkts) {
    bool complete = false;
    ASSERT_TRUE(ApplyTimeSeriesAofChunk(reinterpret_cast<const uint8_t*>(p.data()), p.size(), &rebuilt, true, &complete));
    complete_flags.push_back(complete);
  }
  ASSERT_NE(rebuilt, nullptr);
  EXPECT_FALSE(complete_flags.front());  // Header had rules pending in kKindMetaAppend
  EXPECT_TRUE(complete_flags.back());    // Final meta chunk completed metadata
  EXPECT_EQ(rebuilt->Labels().size(), 300U);
  ASSERT_EQ(rebuilt->Rules().size(), 1U);
  EXPECT_EQ(rebuilt->Rules()[0].dest_key, "spill:dst");

  // Re-applying last meta chunk must not duplicate rule
  ASSERT_TRUE(ApplyTimeSeriesAofChunk(reinterpret_cast<const uint8_t*>(pkts.back().data()), pkts.back().size(), &rebuilt));
  EXPECT_EQ(rebuilt->Rules().size(), 1U);

  TimeSeries::Destroy(rebuilt);
  TimeSeries::Destroy(ts_meta);
}

TEST_F(TsRdbTest, FragmentedAofPreservesReductionOrderAndRejectsDiscontinuousData) {
  TimeSeriesOptions opts;
  opts.encoding = ChunkEncoding::kUncompressed;
  opts.chunk_size_bytes = 16384;
  auto* ts = TimeSeries::Create(opts);
  for (int i = 0; i < 256; ++i) {
    // A split after sample 253 changes (1e16 - 1e16) + 1 into 1e16 + (-1e16 + 1).
    const double v = i == 0 ? 1e16 : i == 254 ? -1e16 : i == 255 ? 1.0 : 0.0;
    ASSERT_EQ(ts->AddSample(i, v, DuplicatePolicy::kDefault), AddStatus::kOk);
  }
  auto packets = EncodeTimeSeriesAofChunks(*ts, 4096);
  ASSERT_EQ(packets.size(), 3U);
  TimeSeries* restored = nullptr;
  auto apply = [&](const std::string& pkt) {
    return ApplyTimeSeriesAofChunk(reinterpret_cast<const uint8_t*>(pkt.data()), pkt.size(), &restored);
  };
  ASSERT_TRUE(apply(packets[0]));
  EXPECT_FALSE(apply(packets[2]));
  ASSERT_TRUE(apply(packets[1]));
  EXPECT_FALSE(apply(packets[1]));
  EXPECT_FALSE(apply(packets[2].substr(0, 14)));
  EXPECT_TRUE(restored->Empty());
  ASSERT_TRUE(apply(packets[2]));
  EXPECT_EQ(restored->ChunkCount(), 1U);
  EXPECT_EQ(restored->TotalSamples(), 256U);
  RangeQueryOptions q;
  q.to_ts = 256;
  q.bucket_duration = 1000;
  q.agg_type = AggType::kSum;
  std::vector<Sample> result;
  ExecuteRangeQuery(*restored, q, nullptr, &result);
  ASSERT_EQ(result.size(), 1U);
  EXPECT_EQ(result[0].val, 1.0);
  TimeSeries::Destroy(restored);
  TimeSeries::Destroy(ts);
}
