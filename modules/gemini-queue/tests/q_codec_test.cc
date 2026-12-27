#include "q_codec.h"

#include <gtest/gtest.h>

#include <cstring>
#include <string>

#include "gemini_binary.h"

namespace gemini_queue {
namespace {

QueueLimits TestLimits() {
  QueueLimits lim;
  lim.max_jobs = 1000;
  lim.default_lease_ttl_ms = 5000;
  lim.completed_ttl_ms = 60000;
  lim.max_completed = 100;
  return lim;
}

TEST(QueueCodecTest, RoundTripPreservesDagLeasesDedupAndDigest) {
  QueueEngine q1;
  QueueLimits lim = TestLimits();

  EnqueueOpts a;
  a.job_id = "A";
  a.payload = "root";
  a.priority = 10;
  a.dedup_key = "dk_a";
  a.dedup_ttl_ms = 5000;
  ASSERT_EQ(q1.Enqueue(a, 1000, lim).err, QErr::kOk);

  EnqueueOpts b;
  b.job_id = "B";
  b.payload = "child";
  b.depends_on = {"A"};
  b.delay_ms = 250;
  b.backoff_type = BackoffType::kExp;
  b.backoff_base_ms = 100;
  b.backoff_max_ms = 2000;
  ASSERT_EQ(q1.Enqueue(b, 1000, lim).err, QErr::kOk);

  EnqueueOpts d;
  d.job_id = "D";
  d.payload = "delayed";
  d.delay_ms = 500;
  ASSERT_EQ(q1.Enqueue(d, 1000, lim).err, QErr::kOk);

  auto dq = q1.Dequeue(1, "worker-1", 0, 1010, lim);
  ASSERT_EQ(dq.size(), 1u);
  ASSERT_EQ(dq[0].job_id, "A");

  std::string encoded;
  EncodeQueue(q1, &encoded);
  ASSERT_GT(encoded.size(), 16u);

  QueueEngine q2;
  ASSERT_EQ(DecodeQueue(encoded, &q2), QErr::kOk);

  uint8_t d1[16], d2[16];
  ComputeCanonicalDigest(q1, d1);
  ComputeCanonicalDigest(q2, d2);
  EXPECT_EQ(std::memcmp(d1, d2, 16), 0);

  // Verify DAG reverse edges were rebuilt properly on q2
  auto ack = q2.Ack("A", dq[0].lease_id, true, "done", 1020, lim);
  ASSERT_EQ(ack.err, QErr::kOk);
  EXPECT_EQ(ack.unblocked_delayed, 1u);

  JobSnapshot snap_b;
  ASSERT_TRUE(q2.GetJob("B", &snap_b));
  EXPECT_EQ(snap_b.state, JobState::kDelayed);
  EXPECT_EQ(snap_b.visible_at_ms, 1270);
}

TEST(QueueCodecTest, ActiveDeliveryRetainsOverrideAndRejectsV1Stream) {
  auto lim = TestLimits();
  QueueEngine q;
  ASSERT_EQ(q.Enqueue({}, 1000, lim).err, QErr::kOk);
  auto first = q.Dequeue(1, "", 30000, 1000, lim, nullptr, 777);
  ASSERT_EQ(first.size(), 1u);
  ASSERT_EQ(first.front().lease_id, 778u);
  std::string bytes;
  EncodeQueue(q, &bytes);
  QueueEngine restored;
  ASSERT_EQ(DecodeQueue(bytes, &restored), QErr::kOk);
  int64_t deadline = 0;
  EXPECT_EQ(restored.Renew("j1", 778, 0, 1100, lim, &deadline), QErr::kOk);
  EXPECT_EQ(deadline, 31100);

  // GMQU v1 streams are no longer supported.
  bytes[4] = 1;
  bytes.erase(bytes.size() - 23 - 8, 8);
  QueueEngine legacy;
  EXPECT_EQ(DecodeQueue(bytes, &legacy), QErr::kUnsupportedVersion);
}

TEST(QueueCodecTest, DequeueWrapsMaxNextLeaseIdWithoutZeroLease) {
  auto lim = TestLimits();
  QueueEngine q;
  ASSERT_EQ(q.Enqueue({}, 1000, lim).err, QErr::kOk);
  std::string bytes;
  EncodeQueue(q, &bytes);

  // Header layout: magic(4) + ver(1) + paused(1) + rr(1) + next_job(8) + next_create(8) + next_ready(8) + next_lease(8)
  constexpr size_t kNextLeaseOffset = 4 + 1 + 1 + 1 + 8 + 8 + 8;
  uint64_t max_u64 = UINT64_MAX;
  std::memcpy(bytes.data() + kNextLeaseOffset, &max_u64, sizeof(max_u64));

  QueueEngine restored;
  ASSERT_EQ(DecodeQueue(bytes, &restored), QErr::kOk);
  auto deq = restored.Dequeue(1, "w", 0, 1010, lim);
  ASSERT_EQ(deq.size(), 1u);
  EXPECT_EQ(deq[0].lease_id, 1u);

  std::string reencoded;
  EncodeQueue(restored, &reencoded);
  QueueEngine roundtrip;
  EXPECT_EQ(DecodeQueue(reencoded, &roundtrip), QErr::kOk);
}

TEST(QueueCodecTest, RejectsCorruptAndUnsupportedStreams) {
  QueueEngine q;
  EXPECT_EQ(DecodeQueue("", &q), QErr::kCorruptStream);
  EXPECT_EQ(DecodeQueue("XXXX\x01\x00", &q), QErr::kCorruptStream);

  std::string bad_ver = std::string("GMQU", 4);
  bad_ver.push_back(static_cast<char>(99));
  bad_ver.push_back(0);
  EXPECT_EQ(DecodeQueue(bad_ver, &q), QErr::kUnsupportedVersion);

  QueueEngine src;
  QueueLimits lim = TestLimits();
  EnqueueOpts o;
  o.job_id = "x";
  o.payload = "y";
  ASSERT_EQ(src.Enqueue(o, 1000, lim).err, QErr::kOk);

  std::string good;
  EncodeQueue(src, &good);
  // Truncated
  EXPECT_EQ(DecodeQueue(std::string_view(good.data(), good.size() - 3), &q), QErr::kCorruptStream);
  // Trailing garbage
  std::string extra = good + "Z";
  EXPECT_EQ(DecodeQueue(extra, &q), QErr::kCorruptStream);
}

// Build the fixed GMQU v2 prefix independently of EncodeQueue so swapping
// fields in both directions cannot hide a change to persisted bytes.
std::string QueueHeader(uint8_t phase, uint32_t jobs, uint32_t dedups) {
  std::string bytes("GMQU");
  gemini::BinWriter w(&bytes);
  w.WriteU8(2);
  w.WriteU8(1);  // paused
  w.WriteU8(phase);
  for (uint64_t i = 1; i <= 5; ++i) w.WriteU64(i);
  for (uint64_t i = 1; i <= 12; ++i) w.WriteU64(i == 2 ? 0 : i);  // dedup hits are local
  w.WriteU32(jobs);
  w.WriteU32(dedups);
  return bytes;
}

TEST(QueueCodecTest, RejectsIncompleteHeaderAndImpossibleCountsBeforeReset) {
  QueueEngine dst;
  EnqueueOpts job;
  job.job_id = "before";
  ASSERT_EQ(dst.Enqueue(job, 1, TestLimits()).err, QErr::kOk);
  auto reject = [&](std::string_view input) {
    EXPECT_EQ(DecodeQueue(input, &dst), QErr::kCorruptStream);
    EXPECT_EQ(dst.TotalJobs(), 1u);
    EXPECT_FALSE(dst.IsPaused());
  };
  const std::string empty = QueueHeader(2, 0, 0);
  for (size_t len = 0; len < empty.size(); ++len) reject(std::string_view(empty).substr(0, len));
  reject(QueueHeader(3, 0, 0));
  reject(QueueHeader(0, UINT32_MAX, 0));
  reject(QueueHeader(0, 0, UINT32_MAX));
  // A job needs at least 165 bytes and a dedup entry 25. Each would fit separately.
  reject(QueueHeader(0, 1, 1) + std::string(189, '\0'));
  ASSERT_EQ(DecodeQueue(empty, &dst), QErr::kOk);
  EXPECT_EQ(dst.TotalJobs(), 0u);
  EXPECT_TRUE(dst.IsPaused());
  EXPECT_EQ(dst.TickRrPhase(), 2u);
  std::string encoded;
  EncodeQueue(dst, &encoded);
  EXPECT_EQ(encoded, empty);
}

TEST(QueueCodecTest, ChecksPersistedDedupRecordWithoutLiveJob) {
  auto record = [](std::string_view key, int64_t expiry, uint8_t state, std::string_view id) {
    auto bytes = QueueHeader(1, 0, 1);
    gemini::BinWriter w(&bytes);
    w.WriteBytes(key);
    w.WriteI64(expiry);
    w.WriteU64(42);
    w.WriteU8(state);
    w.WriteBytes(id);
    return bytes;
  };
  constexpr uint8_t cancelled = static_cast<uint8_t>(JobState::kCancelled);
  const std::string good = record("key", 5000, cancelled, "gone");
  QueueEngine dst;
  ASSERT_EQ(DecodeQueue(good, &dst), QErr::kOk);
  std::string encoded;
  EncodeQueue(dst, &encoded);
  EXPECT_EQ(encoded, good);
  for (const auto& bad : {record("", 5000, cancelled, "gone"), record("key", -1, cancelled, "gone"),
                          record("key", 5000, cancelled + 1, "gone"), record("key", 5000, cancelled, ""),
                          good.substr(0, good.size() - 1), good + "x"}) {
    QueueEngine invalid;
    EXPECT_EQ(DecodeQueue(bad, &invalid), QErr::kCorruptStream);
  }
}

TEST(QueueCodecTest, SplitIntoChunks) {
  std::string data(150, 'a');
  auto chunks = SplitIntoChunks(data, 64);
  ASSERT_EQ(chunks.size(), 3u);
  EXPECT_EQ(chunks[0].size(), 64u);
  EXPECT_EQ(chunks[1].size(), 64u);
  EXPECT_EQ(chunks[2].size(), 22u);
}

TEST(QueueCodecTest, PreservesDlqOrderAndDedupHitDoesNotChangeDigest) {
  QueueEngine q1;
  QueueLimits lim = TestLimits();

  // Enqueue z_job and a_job, dead-letter z_job BEFORE a_job
  EnqueueOpts z, a;
  z.job_id = "z_job";
  z.max_attempts = 1;
  z.dedup_key = "dk_z";
  z.dedup_ttl_ms = 5000;
  a.job_id = "a_job";
  a.max_attempts = 1;
  ASSERT_EQ(q1.Enqueue(z, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q1.Enqueue(a, 1000, lim).err, QErr::kOk);

  auto dq = q1.Dequeue(2, "w", 0, 1000, lim);
  ASSERT_EQ(dq.size(), 2u);
  ASSERT_EQ(q1.Nack("z_job", dq[0].lease_id, true, "e1", -1, true, 1010, lim).err, QErr::kOk);
  ASSERT_EQ(q1.Nack("a_job", dq[1].lease_id, true, "e2", -1, true, 1020, lim).err, QErr::kOk);

  uint8_t d_before[16], d_after_dup[16];
  ComputeCanonicalDigest(q1, d_before);
  auto dup = q1.Enqueue(z, 1030, lim);
  EXPECT_TRUE(dup.is_duplicate);
  ComputeCanonicalDigest(q1, d_after_dup);
  EXPECT_EQ(std::memcmp(d_before, d_after_dup, 16), 0);

  std::string enc;
  EncodeQueue(q1, &enc);
  QueueEngine q2;
  ASSERT_EQ(DecodeQueue(enc, &q2), QErr::kOk);

  auto dlq = q2.DlqList(0, 10);
  ASSERT_EQ(dlq.size(), 2u);
  EXPECT_EQ(dlq[0].job_id, "z_job");
  EXPECT_EQ(dlq[1].job_id, "a_job");
}

TEST(QueueCodecTest, RejectsForgedHugeDepCountWithoutOom) {
  QueueEngine src;
  QueueLimits lim = TestLimits();
  EnqueueOpts o;
  o.job_id = "x";
  o.payload = "y";
  ASSERT_EQ(src.Enqueue(o, 1000, lim).err, QErr::kOk);

  std::string good;
  EncodeQueue(src, &good);
  // Last 8 bytes of this single-job zero-dedup stream are dep_cnt (4B) + unres_cnt (4B); forge each to 0xFFFFFFFF
  ASSERT_GE(good.size(), 8u);
  QueueEngine dst;
  std::string bad_unres = good;
  for (size_t i = bad_unres.size() - 4; i < bad_unres.size(); ++i) bad_unres[i] = static_cast<char>(0xFF);
  EXPECT_EQ(DecodeQueue(bad_unres, &dst), QErr::kCorruptStream);

  std::string bad_deps = good;
  for (size_t i = bad_deps.size() - 8; i < bad_deps.size() - 4; ++i) bad_deps[i] = static_cast<char>(0xFF);
  EXPECT_EQ(DecodeQueue(bad_deps, &dst), QErr::kCorruptStream);
}

TEST(QueueCodecTest, MinimalSingleCharIdAndEmptyPayloadRoundTrip) {
  QueueLimits lim = TestLimits();
  for (const std::string& payload : {std::string(""), std::string("y")}) {
    QueueEngine q1;
    EnqueueOpts o;
    o.job_id = "x";
    o.payload = payload;
    ASSERT_EQ(q1.Enqueue(o, 1000, lim).err, QErr::kOk);

    std::string enc;
    EncodeQueue(q1, &enc);
    QueueEngine q2;
    ASSERT_EQ(DecodeQueue(enc, &q2), QErr::kOk);

    JobSnapshot s;
    ASSERT_TRUE(q2.GetJob("x", &s));
    EXPECT_EQ(s.payload, payload);
  }
}

TEST(QueueCodecTest, ReplayedFailedParentWithIgnoreChildReloadsCleanly) {
  QueueEngine q1;
  QueueLimits lim = TestLimits();

  EnqueueOpts p1, p2, c;
  p1.job_id = "P1";
  p1.max_attempts = 1;
  p2.job_id = "P2";
  c.job_id = "C";
  c.depends_on = {"P1", "P2"};
  c.on_dep_fail = OnDepFail::kIgnore;
  ASSERT_EQ(q1.Enqueue(p1, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q1.Enqueue(p2, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q1.Enqueue(c, 1000, lim).err, QErr::kOk);

  auto d1 = q1.Dequeue(1, "w", 0, 1000, lim);
  ASSERT_EQ(d1[0].job_id, "P1");
  ASSERT_EQ(q1.Nack("P1", d1[0].lease_id, true, "fail", -1, true, 1010, lim).err, QErr::kOk);

  bool ready = false;
  ASSERT_EQ(q1.DlqReplayByIds({"P1"}, 0, 1020, &ready), 1u);

  // Save & restore while P1 is replayed (READY) and C is still waiting only on P2
  std::string enc;
  EncodeQueue(q1, &enc);
  QueueEngine q2;
  ASSERT_EQ(DecodeQueue(enc, &q2), QErr::kOk);

  // Complete replayed P1 on q2: must NOT unblock C
  auto d2 = q2.Dequeue(2, "w", 0, 1020, lim);
  uint64_t p2_lease = 0;
  for (const auto& j : d2) {
    if (j.job_id == "P1") {
      auto ack1 = q2.Ack("P1", j.lease_id, true, "", 1030, lim);
      ASSERT_EQ(ack1.err, QErr::kOk);
      EXPECT_EQ(ack1.unblocked_ready, 0u);
    } else if (j.job_id == "P2") {
      p2_lease = j.lease_id;
    }
  }
  ASSERT_GT(p2_lease, 0u);
  // Complete P2 on q2: MUST unblock C
  auto ack2 = q2.Ack("P2", p2_lease, true, "", 1040, lim);
  ASSERT_EQ(ack2.err, QErr::kOk);
  EXPECT_EQ(ack2.unblocked_ready, 1u);
}

TEST(QueueCodecTest, SameExpiryDelayOrderAndDagDependentsOrderSurviveReload) {
  QueueEngine q1;
  QueueLimits lim = TestLimits();

  // Delayed jobs with identical expiry: z_job enqueued BEFORE a_job
  EnqueueOpts zd, ad;
  zd.job_id = "z_job";
  zd.delay_ms = 500;
  ad.job_id = "a_job";
  ad.delay_ms = 500;
  ASSERT_EQ(q1.Enqueue(zd, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q1.Enqueue(ad, 1000, lim).err, QErr::kOk);

  // DAG children with same priority: z_child enqueued BEFORE a_child
  EnqueueOpts root, zc, ac;
  root.job_id = "root";
  zc.job_id = "z_child";
  zc.depends_on = {"root"};
  ac.job_id = "a_child";
  ac.depends_on = {"root"};
  ASSERT_EQ(q1.Enqueue(root, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q1.Enqueue(zc, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q1.Enqueue(ac, 1000, lim).err, QErr::kOk);

  std::string enc;
  EncodeQueue(q1, &enc);
  QueueEngine q2;
  ASSERT_EQ(DecodeQueue(enc, &q2), QErr::kOk);

  // Both q1 and q2 MUST promote z_job first on LIMIT 1
  q1.Tick(1500, 1, lim);
  q2.Tick(1500, 1, lim);
  // Dequeue root (ready_seq=1) then z_job (ready_seq=2) on both
  auto r1 = q1.Dequeue(2, "w", 0, 1499, lim);
  auto r2 = q2.Dequeue(2, "w", 0, 1499, lim);
  ASSERT_EQ(r1.size(), 2u);
  ASSERT_EQ(r2.size(), 2u);
  EXPECT_EQ(r1[0].job_id, "root");
  EXPECT_EQ(r2[0].job_id, "root");
  EXPECT_EQ(r1[1].job_id, "z_job");
  EXPECT_EQ(r2[1].job_id, "z_job");

  // ACK root on both -> z_child MUST dequeue before a_child on BOTH q1 and q2
  ASSERT_EQ(q1.Ack("root", r1[0].lease_id, true, "", 1499, lim).err, QErr::kOk);
  ASSERT_EQ(q2.Ack("root", r2[0].lease_id, true, "", 1499, lim).err, QErr::kOk);
  auto c1 = q1.Dequeue(1, "w", 0, 1499, lim);
  auto c2 = q2.Dequeue(1, "w", 0, 1499, lim);
  ASSERT_EQ(c1.size(), 1u);
  ASSERT_EQ(c2.size(), 1u);
  EXPECT_EQ(c1[0].job_id, "z_child");
  EXPECT_EQ(c2[0].job_id, "z_child");
}

TEST(QueueCodecTest, SameExpiryDedupTieBreakMatchesAcrossReloadInBothOrders) {
  QueueLimits lim = TestLimits();
  for (bool reverse : {false, true}) {
    QueueEngine q1;
    EnqueueOpts o1, o2;
    o1.job_id = "j1";
    o1.dedup_key = reverse ? "z_dk" : "a_dk";
    o1.dedup_ttl_ms = 500;
    o2.job_id = "j2";
    o2.dedup_key = reverse ? "a_dk" : "z_dk";
    o2.dedup_ttl_ms = 500;
    ASSERT_EQ(q1.Enqueue(o1, 1000, lim).err, QErr::kOk);
    ASSERT_EQ(q1.Enqueue(o2, 1000, lim).err, QErr::kOk);

    std::string enc;
    EncodeQueue(q1, &enc);
    QueueEngine q2;
    ASSERT_EQ(DecodeQueue(enc, &q2), QErr::kOk);

    // Tick LIMIT 1 at expiry -> BOTH q1 and q2 must delete "a_dk" and have identical digest
    q1.Tick(1500, 1, lim);
    q2.Tick(1500, 1, lim);

    uint8_t d1[16], d2[16];
    ComputeCanonicalDigest(q1, d1);
    ComputeCanonicalDigest(q2, d2);
    EXPECT_EQ(std::memcmp(d1, d2, 16), 0);
  }
}

TEST(QueueCodecTest, StaleDedupHeapNodesDoNotDivergeTickDeletionCountAcrossReload) {
  QueueEngine q1;
  QueueLimits lim = TestLimits();

  // 7 lifecycle-dedup jobs -> enter DLQ
  for (int i = 0; i < 7; ++i) {
    EnqueueOpts o;
    o.job_id = "dlq_" + std::to_string(i);
    o.dedup_key = "shared_dk_" + std::to_string(i);
    o.dedup_ttl_ms = 0;
    o.max_attempts = 1;
    ASSERT_EQ(q1.Enqueue(o, 1000, lim).err, QErr::kOk);
  }
  auto d_dlq = q1.Dequeue(7, "w", 0, 1000, lim);
  ASSERT_EQ(d_dlq.size(), 7u);
  for (const auto& j : d_dlq) {
    ASSERT_EQ(q1.Nack(j.job_id, j.lease_id, true, "fail", -1, true, 1010, lim).err, QErr::kOk);
  }

  // 9 TTL-dedup jobs with strictly increasing expiry: first/last independent, middle 7 reuse shared_dk_0..6
  EnqueueOpts first;
  first.job_id = "ttl_first";
  first.dedup_key = "indep_first";
  first.dedup_ttl_ms = 100;  // exp = 1200
  ASSERT_EQ(q1.Enqueue(first, 1100, lim).err, QErr::kOk);

  for (int i = 0; i < 7; ++i) {
    EnqueueOpts mid;
    mid.job_id = "ttl_mid_" + std::to_string(i);
    mid.dedup_key = "shared_dk_" + std::to_string(i);
    mid.dedup_ttl_ms = 110 + i * 10;  // exp = 1210..1270
    ASSERT_EQ(q1.Enqueue(mid, 1100, lim).err, QErr::kOk);
  }

  EnqueueOpts last;
  last.job_id = "ttl_last";
  last.dedup_key = "indep_last";
  last.dedup_ttl_ms = 200;  // exp = 1300
  ASSERT_EQ(q1.Enqueue(last, 1100, lim).err, QErr::kOk);

  // After all expire (now=2000), replay the 7 DLQ jobs so shared_dk_0..6 overwrite dedup_map_ (leaving 7 stale heap nodes)
  bool ready = false;
  ASSERT_EQ(q1.DlqReplayCount(7, 0, 2000, &ready), 7u);

  // Save & restore replica (which has 0 stale heap nodes)
  std::string enc;
  EncodeQueue(q1, &enc);
  QueueEngine q2;
  ASSERT_EQ(DecodeQueue(enc, &q2), QErr::kOk);

  // Run Tick(..., LIMIT 2) on BOTH -> BOTH must expire indep_first AND indep_last and match digest!
  auto tr1 = q1.Tick(2000, 2, lim);
  auto tr2 = q2.Tick(2000, 2, lim);
  EXPECT_EQ(tr1.dedups_expired, 2u);
  EXPECT_EQ(tr2.dedups_expired, 2u);

  uint8_t d1[16], d2[16];
  ComputeCanonicalDigest(q1, d1);
  ComputeCanonicalDigest(q2, d2);
  EXPECT_EQ(std::memcmp(d1, d2, 16), 0);
}

TEST(QueueCodecTest, ReusedJobIdPreservesTtlDedupStateAcrossCloneAndCodecReload) {
  QueueEngine q1;
  QueueLimits lim = TestLimits();

  // Enqueue X with TTL dedup and KEEP_COMPLETED=0 -> ACK frees X while TTL dedup remains active
  EnqueueOpts o1;
  o1.job_id = "X";
  o1.payload = "a";
  o1.dedup_key = "k";
  o1.dedup_ttl_ms = 60000;
  o1.keep_completed = false;
  ASSERT_EQ(q1.Enqueue(o1, 1000, lim).err, QErr::kOk);

  auto dq = q1.Dequeue(1, "w", 0, 1010, lim);
  ASSERT_EQ(dq.size(), 1u);
  ASSERT_EQ(q1.Ack("X", dq[0].lease_id, true, "", 1020, lim).err, QErr::kOk);
  EXPECT_EQ(q1.TotalJobs(), 0u);

  // Reuse job ID "X" with a brand new job (create_seq=2, READY)
  EnqueueOpts o2;
  o2.job_id = "X";
  o2.payload = "b";
  ASSERT_EQ(q1.Enqueue(o2, 1030, lim).err, QErr::kOk);

  // Clone (COPY) and Encode/Decode (RDB/AOF/PSYNC)
  QueueEngine* q_clone = q1.Clone();
  ASSERT_NE(q_clone, nullptr);

  std::string enc;
  EncodeQueue(q1, &enc);
  QueueEngine q_decoded;
  ASSERT_EQ(DecodeQueue(enc, &q_decoded), QErr::kOk);

  uint8_t d_orig[16], d_clone[16], d_dec[16];
  ComputeCanonicalDigest(q1, d_orig);
  ComputeCanonicalDigest(*q_clone, d_clone);
  ComputeCanonicalDigest(q_decoded, d_dec);
  EXPECT_EQ(std::memcmp(d_orig, d_clone, 16), 0);
  EXPECT_EQ(std::memcmp(d_orig, d_dec, 16), 0);

  // Enqueue with same dedup_key on all three: MUST all return id="X", state=COMPLETED, duplicate=true
  EnqueueOpts dup_req;
  dup_req.payload = "new";
  dup_req.dedup_key = "k";
  auto r_orig = q1.Enqueue(dup_req, 1040, lim);
  auto r_clone = q_clone->Enqueue(dup_req, 1040, lim);
  auto r_dec = q_decoded.Enqueue(dup_req, 1040, lim);

  for (const auto& r : {r_orig, r_clone, r_dec}) {
    EXPECT_EQ(r.err, QErr::kOk);
    EXPECT_TRUE(r.is_duplicate);
    EXPECT_EQ(r.job_id, "X");
    EXPECT_EQ(r.state, JobState::kCompleted);
  }
  EXPECT_EQ(q1.TotalJobs(), 1u);
  EXPECT_EQ(q_clone->TotalJobs(), 1u);
  EXPECT_EQ(q_decoded.TotalJobs(), 1u);

  q_clone->~QueueEngine();
  RMFree(q_clone);
}

TEST(QueueCodecTest, TtlDedupTerminalStateAndDepsOrderSurviveCloneAndCodecReload) {
  QueueEngine q1;
  QueueLimits lim = TestLimits();

  // Cancelled (KEEP_COMPLETED=0) with TTL dedup
  EnqueueOpts c0;
  c0.job_id = "xc";
  c0.dedup_key = "dk_c";
  c0.dedup_ttl_ms = 60000;
  c0.keep_completed = false;
  ASSERT_EQ(q1.Enqueue(c0, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q1.Cancel("xc", false, 1010, lim).err, QErr::kOk);

  // Dead-lettered + DLQ purged with TTL dedup
  EnqueueOpts d0;
  d0.job_id = "xd";
  d0.dedup_key = "dk_d";
  d0.dedup_ttl_ms = 60000;
  d0.max_attempts = 1;
  ASSERT_EQ(q1.Enqueue(d0, 1020, lim).err, QErr::kOk);
  auto dq = q1.Dequeue(1, "w", 0, 1020, lim);
  ASSERT_EQ(dq.size(), 1u);
  ASSERT_EQ(q1.Nack("xd", dq[0].lease_id, true, "fail", -1, true, 1030, lim).err, QErr::kOk);
  ASSERT_EQ(q1.DlqPurge(1), 1u);

  // Unsorted DEPENDS_ON order: z, b, a
  for (const char* pid : {"z", "b", "a"}) {
    EnqueueOpts p;
    p.job_id = pid;
    ASSERT_EQ(q1.Enqueue(p, 1040, lim).err, QErr::kOk);
  }
  EnqueueOpts child;
  child.job_id = "child_zba";
  child.depends_on = {"z", "b", "a"};
  ASSERT_EQ(q1.Enqueue(child, 1050, lim).err, QErr::kOk);

  QueueEngine* q_clone = q1.Clone();
  ASSERT_NE(q_clone, nullptr);

  std::string enc;
  EncodeQueue(q1, &enc);
  QueueEngine q_dec;
  ASSERT_EQ(DecodeQueue(enc, &q_dec), QErr::kOk);

  uint8_t d_orig[16], d_clone[16], d_dec[16];
  ComputeCanonicalDigest(q1, d_orig);
  ComputeCanonicalDigest(*q_clone, d_clone);
  ComputeCanonicalDigest(q_dec, d_dec);
  EXPECT_EQ(std::memcmp(d_orig, d_clone, 16), 0);
  EXPECT_EQ(std::memcmp(d_orig, d_dec, 16), 0);

  const std::vector<std::string> expected_deps = {"z", "b", "a"};
  for (QueueEngine* qp : {&q1, q_clone, &q_dec}) {
    JobSnapshot snap;
    ASSERT_TRUE(qp->GetJob("child_zba", &snap));
    EXPECT_EQ(snap.deps, expected_deps);

    EnqueueOpts rc;
    rc.dedup_key = "dk_c";
    auto res_c = qp->Enqueue(rc, 1060, lim);
    EXPECT_TRUE(res_c.is_duplicate);
    EXPECT_EQ(res_c.job_id, "xc");
    EXPECT_EQ(res_c.state, JobState::kCancelled);

    EnqueueOpts rd;
    rd.dedup_key = "dk_d";
    auto res_d = qp->Enqueue(rd, 1060, lim);
    EXPECT_TRUE(res_d.is_duplicate);
    EXPECT_EQ(res_d.job_id, "xd");
    EXPECT_EQ(res_d.state, JobState::kDead);
  }

  q_clone->~QueueEngine();
  RMFree(q_clone);
}

TEST(QueueCodecTest, TickKeepsEqualDeadlineOrderWhenLimitsChangeAcrossReloads) {
  QueueEngine q;
  auto lim = TestLimits();
  lim.completed_ttl_ms = 100;
  for (auto id : {"lease1", "lease2"}) {
    EnqueueOpts job;
    job.job_id = id;
    ASSERT_EQ(q.Enqueue(job, 1000, lim).err, QErr::kOk);
  }
  ASSERT_EQ(q.Dequeue(2, "w", 100, 1000, lim).size(), 2u);
  for (auto id : {"z", "a"}) {
    EnqueueOpts job;
    job.job_id = id;
    job.dedup_key = id;
    job.dedup_ttl_ms = 100;
    ASSERT_EQ(q.Enqueue(job, 1000, lim).err, QErr::kOk);
    ASSERT_EQ(q.Cancel(id, false, 1000, lim).err, QErr::kOk);
  }
  for (auto id : {"delay1", "delay2"}) {
    EnqueueOpts job;
    job.job_id = id;
    job.delay_ms = 100;
    ASSERT_EQ(q.Enqueue(job, 1000, lim).err, QErr::kOk);
  }

  struct Step {
    uint32_t limit, leases, delays, terminals, dedups, phase;
  };
  const Step steps[] = {{1, 1, 0, 0, 0, 1}, {1, 0, 0, 1, 0, 2}, {1, 0, 0, 0, 1, 0},
                        {2, 0, 1, 1, 0, 2}, {1, 0, 0, 0, 1, 0}, {2, 1, 1, 0, 0, 0}};
  for (const auto& step : steps) {
    std::string encoded;
    EncodeQueue(q, &encoded);
    QueueEngine restored;
    ASSERT_EQ(DecodeQueue(encoded, &restored), QErr::kOk);
    for (auto* engine : {&q, &restored}) {
      EXPECT_EQ(engine->NextWakeMs(), 1100);
      const auto result = engine->Tick(1100, step.limit, lim);
      EXPECT_EQ(result.TotalWork(), step.limit);
      EXPECT_EQ(result.leases_requeued_ready, step.leases);
      EXPECT_EQ(result.delayed_promoted, step.delays);
      EXPECT_EQ(result.terminals_evicted, step.terminals);
      EXPECT_EQ(result.dedups_expired, step.dedups);
      EXPECT_EQ(engine->TickRrPhase(), step.phase);
      // Equal deadlines use creation order for terminal jobs but key order for dedup records.
      if (engine->Counts().cancelled == 1) {
        JobSnapshot job;
        EXPECT_TRUE(engine->GetJob("a", &job));
      }
      if (engine->GetInfo().dedup_entries == 1) {
        engine->ForEachDedup([](const auto& key, const auto&) { EXPECT_EQ(key.View(), "z"); });
      }
    }
    std::string after_reload;
    EncodeQueue(q, &encoded);
    EncodeQueue(restored, &after_reload);
    EXPECT_EQ(after_reload, encoded);
  }
  EXPECT_FALSE(q.NeedsTimerTick());
  const auto ready = q.Dequeue(4, "w", 100, 1100, lim);
  ASSERT_EQ(ready.size(), 4u);
  EXPECT_EQ(ready[0].job_id, "lease1");
  EXPECT_EQ(ready[1].job_id, "delay1");
  EXPECT_EQ(ready[2].job_id, "lease2");
  EXPECT_EQ(ready[3].job_id, "delay2");
}

TEST(QueueCodecTest, SmallLimitTickPhaseSurvivesCloneAndCodecReloadStepByStep) {
  QueueEngine q1;
  QueueLimits lim = TestLimits();
  lim.completed_ttl_ms = 100;
  constexpr int64_t kT = 50000;

  // Create 3 expired cancelled terminals + 3 expired dedups + 20 delayed jobs
  for (int i = 0; i < 3; ++i) {
    EnqueueOpts c;
    c.job_id = "C_" + std::to_string(i);
    c.dedup_key = "dk_" + std::to_string(i);
    c.dedup_ttl_ms = 100;
    c.keep_completed = true;
    ASSERT_EQ(q1.Enqueue(c, kT, lim).err, QErr::kOk);
    ASSERT_EQ(q1.Cancel(c.job_id, false, kT, lim).err, QErr::kOk);
  }
  for (int i = 0; i < 20; ++i) {
    EnqueueOpts d;
    d.job_id = "d_" + std::to_string(i);
    d.delay_ms = 101;
    ASSERT_EQ(q1.Enqueue(d, kT, lim).err, QErr::kOk);
  }

  // Advance 1 step with LIMIT 1 so tick_rr_phase_ becomes non-zero (1)
  auto t0 = q1.Tick(kT + 101, 1, lim);
  EXPECT_EQ(t0.delayed_promoted, 1u);
  EXPECT_EQ(q1.TickRrPhase(), 1u);

  QueueEngine* q_clone = q1.Clone();
  ASSERT_NE(q_clone, nullptr);

  std::string enc;
  EncodeQueue(q1, &enc);
  QueueEngine q_dec;
  ASSERT_EQ(DecodeQueue(enc, &q_dec), QErr::kOk);

  // Step all three identically with LIMIT 1 and verify exact per-step parity & digest parity
  for (int step = 0; step < 8; ++step) {
    auto r1 = q1.Tick(kT + 101, 1, lim);
    auto r2 = q_clone->Tick(kT + 101, 1, lim);
    auto r3 = q_dec.Tick(kT + 101, 1, lim);
    EXPECT_EQ(r1.delayed_promoted, r2.delayed_promoted);
    EXPECT_EQ(r1.delayed_promoted, r3.delayed_promoted);
    EXPECT_EQ(r1.terminals_evicted, r2.terminals_evicted);
    EXPECT_EQ(r1.terminals_evicted, r3.terminals_evicted);
    EXPECT_EQ(r1.dedups_expired, r2.dedups_expired);
    EXPECT_EQ(r1.dedups_expired, r3.dedups_expired);

    uint8_t d1[16], d2[16], d3[16];
    ComputeCanonicalDigest(q1, d1);
    ComputeCanonicalDigest(*q_clone, d2);
    ComputeCanonicalDigest(q_dec, d3);
    EXPECT_EQ(std::memcmp(d1, d2, 16), 0);
    EXPECT_EQ(std::memcmp(d1, d3, 16), 0);
  }
  EXPECT_EQ(q1.Counts().cancelled, 0u);
  EXPECT_EQ(q1.GetInfo().dedup_entries, 0u);

  q_clone->~QueueEngine();
  RMFree(q_clone);
}

TEST(QueueCodecTest, ContinuousWriteOddCleanupPhaseMatchesAcrossCloneAndCodecReload) {
  QueueEngine q1;
  QueueLimits lim = TestLimits();
  lim.completed_ttl_ms = 100;
  constexpr int64_t kT = 60000;

  // Two cancelled terminals + lifecycle dedup L so phase flips on round 0 and C1 survives until round 2
  for (const char* cid : {"C0", "C1"}) {
    EnqueueOpts c;
    c.job_id = cid;
    c.keep_completed = true;
    ASSERT_EQ(q1.Enqueue(c, kT, lim).err, QErr::kOk);
    ASSERT_EQ(q1.Cancel(cid, false, kT, lim).err, QErr::kOk);
  }
  EnqueueOpts l;
  l.job_id = "L";
  l.dedup_key = "life_L";
  l.dedup_ttl_ms = 0;
  ASSERT_EQ(q1.Enqueue(l, kT, lim).err, QErr::kOk);

  auto inject_round = [&](QueueEngine& q, int i) {
    int64_t t = kT + 100 * i;
    EnqueueOpts x;
    x.job_id = "X_" + std::to_string(i);
    x.dedup_key = "fresh";
    x.dedup_ttl_ms = 50;
    x.keep_completed = false;
    ASSERT_EQ(q.Enqueue(x, t, lim).err, QErr::kOk);
    ASSERT_EQ(q.Cancel(x.job_id, false, t, lim).err, QErr::kOk);
    for (int d = 0; d < 2; ++d) {
      EnqueueOpts dj;
      dj.job_id = "D_" + std::to_string(i) + "_" + std::to_string(d);
      dj.delay_ms = 50;
      ASSERT_EQ(q.Enqueue(dj, t, lim).err, QErr::kOk);
    }
  };

  // Round 0 advances tick_rr_phase_ to 2 (dedup next)
  inject_round(q1, 0);
  auto r0 = q1.Tick(kT + 100, 3, lim);
  EXPECT_EQ(r0.terminals_evicted, 1u);
  EXPECT_EQ(q1.TickRrPhase(), 2u);

  QueueEngine* q_clone = q1.Clone();
  ASSERT_NE(q_clone, nullptr);
  std::string enc;
  EncodeQueue(q1, &enc);
  QueueEngine q_dec;
  ASSERT_EQ(DecodeQueue(enc, &q_dec), QErr::kOk);

  // Rounds 1..3 under continuous writes MUST stay 100% identical across orig, clone, and decoded
  for (int i = 1; i <= 3; ++i) {
    int64_t t = kT + 100 * i;
    inject_round(q1, i);
    inject_round(*q_clone, i);
    inject_round(q_dec, i);

    auto a = q1.Tick(t + 100, 3, lim);
    auto b = q_clone->Tick(t + 100, 3, lim);
    auto c = q_dec.Tick(t + 100, 3, lim);
    EXPECT_EQ(a.terminals_evicted, b.terminals_evicted);
    EXPECT_EQ(a.terminals_evicted, c.terminals_evicted);
    EXPECT_EQ(a.dedups_expired, b.dedups_expired);
    EXPECT_EQ(a.dedups_expired, c.dedups_expired);
    EXPECT_EQ(a.delayed_promoted, b.delayed_promoted);
    EXPECT_EQ(a.delayed_promoted, c.delayed_promoted);

    uint8_t d1[16], d2[16], d3[16];
    ComputeCanonicalDigest(q1, d1);
    ComputeCanonicalDigest(*q_clone, d2);
    ComputeCanonicalDigest(q_dec, d3);
    EXPECT_EQ(std::memcmp(d1, d2, 16), 0);
    EXPECT_EQ(std::memcmp(d1, d3, 16), 0);
  }

  // Both C0 and C1 were cleaned up despite continuous fresh dedup writes every round
  EXPECT_EQ(q1.Counts().cancelled, 0u);
  EXPECT_EQ(q_clone->Counts().cancelled, 0u);
  EXPECT_EQ(q_dec.Counts().cancelled, 0u);

  q_clone->~QueueEngine();
  RMFree(q_clone);
}

}  // namespace
}  // namespace gemini_queue
