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
  // Last 4 bytes of this single-job zero-dedup stream are dep_cnt (0x00000000); forge to 0xFFFFFFFF
  ASSERT_GE(good.size(), 4u);
  for (size_t i = good.size() - 4; i < good.size(); ++i) {
    good[i] = static_cast<char>(0xFF);
  }
  QueueEngine dst;
  EXPECT_EQ(DecodeQueue(good, &dst), QErr::kCorruptStream);
}

}  // namespace
}  // namespace gemini_queue
