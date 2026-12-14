#include "q_codec.h"

#include <gtest/gtest.h>

#include <cstring>
#include <string>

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

}  // namespace
}  // namespace gemini_queue
