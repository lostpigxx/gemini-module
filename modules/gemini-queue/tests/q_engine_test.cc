#include "q_engine.h"
#include "q_schedule.h"

#include <gtest/gtest.h>

#include <limits>
#include <set>
#include <string>
#include <vector>

namespace gemini_queue {
namespace {

QueueLimits DefaultLimits() {
  QueueLimits lim;
  lim.max_jobs = 10000;
  lim.default_lease_ttl_ms = 5000;
  lim.completed_ttl_ms = 60000;
  lim.max_completed = 1000;
  return lim;
}

TEST(QueueEngineTest, BasicEnqueueDequeueAckAndResult) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  EnqueueOpts o1;
  o1.payload = "hello";
  auto r1 = q.Enqueue(o1, 1000, lim);
  ASSERT_EQ(r1.err, QErr::kOk);
  EXPECT_EQ(r1.job_id, "j1");
  EXPECT_EQ(r1.state, JobState::kReady);
  EXPECT_TRUE(r1.became_ready);
  EXPECT_FALSE(r1.is_duplicate);

  auto jobs = q.Dequeue(1, "worker-1", 0, 1010, lim);
  ASSERT_EQ(jobs.size(), 1u);
  EXPECT_EQ(jobs[0].job_id, "j1");
  EXPECT_EQ(jobs[0].payload, "hello");
  EXPECT_EQ(jobs[0].attempts, 1u);
  EXPECT_EQ(jobs[0].lease_expire_at_ms, 6010);

  // Wrong lease rejected
  auto bad_ack = q.Ack("j1", jobs[0].lease_id + 1, true, "res", 1020, lim);
  EXPECT_EQ(bad_ack.err, QErr::kLeaseMismatch);

  // Correct lease succeeds
  auto ok_ack = q.Ack("j1", jobs[0].lease_id, true, "{\"ok\":true}", 1020, lim);
  EXPECT_EQ(ok_ack.err, QErr::kOk);

  JobSnapshot snap;
  ASSERT_TRUE(q.GetJob("j1", &snap));
  EXPECT_EQ(snap.state, JobState::kCompleted);
  EXPECT_EQ(snap.result, "{\"ok\":true}");
  EXPECT_EQ(q.Counts().completed, 1u);
  EXPECT_EQ(q.Counts().active, 0u);
}

TEST(QueueEngineTest, LeaseSeedDeadlineAndDeliverySpecificRenewal) {
  auto lim = DefaultLimits();
  QueueEngine q;
  EXPECT_TRUE(q.Dequeue(1, "", 0, 100, lim, nullptr, 99).empty());
  EXPECT_EQ(q.NextLeaseId(), 0u);
  EnqueueOpts job;
  job.lease_ttl_ms = 200;
  ASSERT_EQ(q.Enqueue(job, 100, lim).err, QErr::kOk);
  auto first = q.Dequeue(1, "", 1000, 100, lim, nullptr, 1234);
  ASSERT_EQ(first.size(), 1u);
  EXPECT_EQ(first.front().lease_id, 1235u);
  int64_t deadline = 0;
  EXPECT_EQ(q.Renew("j1", 1235, 0, 101, lim, &deadline), QErr::kOk);
  EXPECT_EQ(deadline, 1101);
  EXPECT_EQ(q.Renew("j1", 1235, 300, 102, lim, &deadline), QErr::kOk);
  EXPECT_EQ(deadline, 402);
  EXPECT_EQ(q.Renew("j1", 1235, 0, 103, lim, &deadline), QErr::kOk);
  EXPECT_EQ(deadline, 403);
  EXPECT_EQ(q.Renew("j1", 1235, 0, 102, lim, &deadline), QErr::kOk);
  EXPECT_EQ(deadline, 403);
  for (int64_t now : {403, 404}) {
    EXPECT_EQ(q.Renew("j1", 1235, 0, now, lim, &deadline), QErr::kLeaseExpired);
    EXPECT_EQ(q.Ack("j1", 1235, true, "", now, lim).err, QErr::kLeaseExpired);
    EXPECT_EQ(q.Nack("j1", 0, false, "", -1, true, now, lim).err, QErr::kLeaseExpired);
    EXPECT_EQ(q.Counts().active, 1u);
  }
  ASSERT_EQ(q.Nack("j1", 1235, true, "", 0, false, 402, lim).err, QErr::kOk);
  auto second = q.Dequeue(1, "", 0, 500, lim, nullptr, 7777);
  ASSERT_EQ(second.size(), 1u);
  EXPECT_EQ(second.front().lease_id, 1236u);
  EXPECT_EQ(second.front().lease_expire_at_ms, 700);
  EXPECT_EQ(q.Ack("j1", 1236, true, "", 701, lim).err, QErr::kLeaseExpired);
  EXPECT_EQ(q.Ack("j1", 1236, true, "", 699, lim).err, QErr::kOk);
}

TEST(QueueEngineTest, PriorityAppliesToReadySetAfterBoundedPromotion) {
  auto lim = DefaultLimits();
  for (int n : {256, 257}) {
    for (uint32_t count : {1u, 300u}) {
      QueueEngine q;
      for (int i = 1; i <= n; ++i) {
        EnqueueOpts job;
        job.priority = i == n ? 999 : 0;
        job.delay_ms = 100;
        ASSERT_EQ(q.Enqueue(job, 1000, lim).err, QErr::kOk);
      }
      auto first = q.Dequeue(count, "", 0, 1100, lim);
      ASSERT_EQ(first.size(), std::min(count, 256u));
      EXPECT_EQ(first.front().job_id, n == 256 ? "j256" : "j1");
      if (count > 1) EXPECT_EQ(first[1].job_id, n == 256 ? "j1" : "j2");
      if (n == 257) {
        EXPECT_EQ(q.Counts().delayed, 1u);
        auto second = q.Dequeue(1, "", 0, 1100, lim);
        ASSERT_EQ(second.size(), 1u);
        EXPECT_EQ(second.front().job_id, "j257");
      }
    }
  }
}

TEST(QueueEngineTest, PriorityAndFifoOrdering) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  auto enq = [&](const char* id, int32_t prio) {
    EnqueueOpts o;
    o.job_id = id;
    o.payload = id;
    o.priority = prio;
    ASSERT_EQ(q.Enqueue(o, 1000, lim).err, QErr::kOk);
  };

  enq("low1", 1);
  enq("high1", 10);
  enq("mid1", 5);
  enq("high2", 10);
  enq("low2", 1);

  auto jobs = q.Dequeue(5, "w", 0, 1000, lim);
  ASSERT_EQ(jobs.size(), 5u);
  EXPECT_EQ(jobs[0].job_id, "high1");
  EXPECT_EQ(jobs[1].job_id, "high2");
  EXPECT_EQ(jobs[2].job_id, "mid1");
  EXPECT_EQ(jobs[3].job_id, "low1");
  EXPECT_EQ(jobs[4].job_id, "low2");
}

TEST(QueueEngineTest, DelayedJobsAndTickPromotion) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  EnqueueOpts o;
  o.job_id = "d1";
  o.payload = "later";
  o.delay_ms = 500;
  auto r = q.Enqueue(o, 1000, lim);
  ASSERT_EQ(r.err, QErr::kOk);
  EXPECT_EQ(r.state, JobState::kDelayed);
  EXPECT_FALSE(r.became_ready);
  EXPECT_EQ(q.NextWakeMs(), 1500);

  // Before delay expires
  EXPECT_TRUE(q.Dequeue(1, "w", 0, 1499, lim).empty());

  // At delay expiry
  auto tr = q.Tick(1500, 100, lim);
  EXPECT_EQ(tr.delayed_promoted, 1u);
  EXPECT_TRUE(tr.AnyBecameReady());

  auto jobs = q.Dequeue(1, "w", 0, 1500, lim);
  ASSERT_EQ(jobs.size(), 1u);
  EXPECT_EQ(jobs[0].job_id, "d1");
}

TEST(QueueEngineTest, LeaseExpiryExpBackoffAndDlq) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  EnqueueOpts o;
  o.job_id = "retry1";
  o.payload = "flaky";
  o.max_attempts = 3;
  o.lease_ttl_ms = 1000;
  o.backoff_type = BackoffType::kExp;
  o.backoff_base_ms = 200;
  o.backoff_max_ms = 1000;
  ASSERT_EQ(q.Enqueue(o, 1000, lim).err, QErr::kOk);

  // Attempt 1: expires at 2000 -> exp backoff = 200ms -> visible at 2200
  auto j1 = q.Dequeue(1, "w1", 0, 1000, lim);
  ASSERT_EQ(j1.size(), 1u);
  EXPECT_EQ(j1[0].attempts, 1u);
  EXPECT_EQ(j1[0].lease_expire_at_ms, 2000);

  auto t1 = q.Tick(2000, 100, lim);
  EXPECT_EQ(t1.leases_requeued_delayed, 1u);
  JobSnapshot snap;
  ASSERT_TRUE(q.GetJob("retry1", &snap));
  EXPECT_EQ(snap.state, JobState::kDelayed);
  EXPECT_EQ(snap.visible_at_ms, 2200);

  // Attempt 2 at 2200: NACK -> exp backoff = 200 * 2 = 400ms -> visible at 2600
  auto j2 = q.Dequeue(1, "w2", 0, 2200, lim);
  ASSERT_EQ(j2.size(), 1u);
  EXPECT_EQ(j2[0].attempts, 2u);
  auto nr = q.Nack("retry1", j2[0].lease_id, true, "transient err", -1, false, 2250, lim);
  ASSERT_EQ(nr.err, QErr::kOk);
  EXPECT_EQ(nr.new_state, JobState::kDelayed);
  EXPECT_EQ(nr.next_visible_at_ms, 2650);

  // Attempt 3 at 2650: lease expires at 3650 -> max_attempts reached -> DEAD
  auto j3 = q.Dequeue(1, "w3", 0, 2650, lim);
  ASSERT_EQ(j3.size(), 1u);
  EXPECT_EQ(j3[0].attempts, 3u);
  auto t3 = q.Tick(3650, 100, lim);
  EXPECT_EQ(t3.leases_dead_lettered, 1u);

  ASSERT_TRUE(q.GetJob("retry1", &snap));
  EXPECT_EQ(snap.state, JobState::kDead);
  EXPECT_EQ(q.Counts().dead, 1u);

  // DLQ list & replay
  auto dlq = q.DlqList(0, 10);
  ASSERT_EQ(dlq.size(), 1u);
  EXPECT_EQ(dlq[0].job_id, "retry1");

  bool ready = false;
  EXPECT_EQ(q.DlqReplayCount(1, 0, 4000, &ready), 1u);
  EXPECT_TRUE(ready);
  auto j4 = q.Dequeue(1, "w4", 0, 4000, lim);
  ASSERT_EQ(j4.size(), 1u);
  EXPECT_EQ(j4[0].attempts, 1u);
}

TEST(QueueEngineTest, RenewExtendsLease) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  EnqueueOpts o;
  o.job_id = "long";
  o.lease_ttl_ms = 1000;
  ASSERT_EQ(q.Enqueue(o, 1000, lim).err, QErr::kOk);

  auto jobs = q.Dequeue(1, "w", 0, 1000, lim);
  ASSERT_EQ(jobs.size(), 1u);

  int64_t new_exp = 0;
  ASSERT_EQ(q.Renew("long", jobs[0].lease_id, 3000, 1800, lim, &new_exp), QErr::kOk);
  EXPECT_EQ(new_exp, 4800);

  // Old expiry (2000) should NOT reclaim lease
  auto t1 = q.Tick(2500, 100, lim);
  EXPECT_EQ(t1.TotalTransitions(), 0u);
  EXPECT_EQ(q.Counts().active, 1u);

  // New expiry (4800) reclaims lease
  auto t2 = q.Tick(4800, 100, lim);
  EXPECT_EQ(t2.leases_requeued_ready, 1u);
}

TEST(QueueEngineTest, DeduplicationLifecycleAndTtl) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  // Lifecycle dedup (ttl = 0)
  EnqueueOpts o;
  o.job_id = "j_a";
  o.dedup_key = "order-123";
  auto r1 = q.Enqueue(o, 1000, lim);
  ASSERT_EQ(r1.err, QErr::kOk);
  EXPECT_FALSE(r1.is_duplicate);

  o.job_id = "j_b";
  auto r2 = q.Enqueue(o, 1010, lim);
  ASSERT_EQ(r2.err, QErr::kOk);
  EXPECT_TRUE(r2.is_duplicate);
  EXPECT_EQ(r2.job_id, "j_a");

  // After ACK, lifecycle dedup is released
  auto dj = q.Dequeue(1, "w", 0, 1020, lim);
  ASSERT_EQ(dj.size(), 1u);
  ASSERT_EQ(q.Ack("j_a", dj[0].lease_id, true, "", 1030, lim).err, QErr::kOk);

  o.job_id = "j_c";
  auto r3 = q.Enqueue(o, 1040, lim);
  ASSERT_EQ(r3.err, QErr::kOk);
  EXPECT_FALSE(r3.is_duplicate);
  EXPECT_EQ(r3.job_id, "j_c");

  // Timed dedup (ttl = 500ms)
  EnqueueOpts t;
  t.job_id = "t1";
  t.dedup_key = "evt-1";
  t.dedup_ttl_ms = 500;
  ASSERT_EQ(q.Enqueue(t, 2000, lim).err, QErr::kOk);
  auto dt = q.Dequeue(2, "w", 0, 2010, lim);
  for (const auto& j : dt) {
    ASSERT_EQ(q.Ack(j.job_id, j.lease_id, true, "", 2020, lim).err, QErr::kOk);
  }

  // Still deduped before 2500 even though completed
  t.job_id = "t2";
  auto r4 = q.Enqueue(t, 2400, lim);
  EXPECT_TRUE(r4.is_duplicate);
  EXPECT_EQ(r4.job_id, "t1");

  // Allowed at 2500
  auto r5 = q.Enqueue(t, 2500, lim);
  EXPECT_FALSE(r5.is_duplicate);
  EXPECT_EQ(r5.job_id, "t2");
}

TEST(QueueEngineTest, DagDiamondDependenciesAndCascade) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  // Missing dependency rejected
  EnqueueOpts bad;
  bad.job_id = "orphan";
  bad.depends_on = {"nonexistent"};
  EXPECT_EQ(q.Enqueue(bad, 1000, lim).err, QErr::kDepNotFound);

  // Build Diamond: A -> B, A -> C, (B, C) -> D (with 100ms delay)
  EnqueueOpts a;
  a.job_id = "A";
  ASSERT_EQ(q.Enqueue(a, 1000, lim).err, QErr::kOk);

  EnqueueOpts b;
  b.job_id = "B";
  b.depends_on = {"A"};
  auto rb = q.Enqueue(b, 1000, lim);
  ASSERT_EQ(rb.err, QErr::kOk);
  EXPECT_EQ(rb.state, JobState::kPending);

  EnqueueOpts c;
  c.job_id = "C";
  c.depends_on = {"A"};
  ASSERT_EQ(q.Enqueue(c, 1000, lim).state, JobState::kPending);

  EnqueueOpts d;
  d.job_id = "D";
  d.depends_on = {"B", "C"};
  d.delay_ms = 100;
  ASSERT_EQ(q.Enqueue(d, 1000, lim).state, JobState::kPending);

  // Only A is ready
  auto da = q.Dequeue(10, "w", 0, 1000, lim);
  ASSERT_EQ(da.size(), 1u);
  EXPECT_EQ(da[0].job_id, "A");

  auto ack_a = q.Ack("A", da[0].lease_id, true, "resA", 1010, lim);
  ASSERT_EQ(ack_a.err, QErr::kOk);
  EXPECT_EQ(ack_a.unblocked_ready, 2u);

  // Now B and C are ready
  auto dbc = q.Dequeue(10, "w", 0, 1010, lim);
  ASSERT_EQ(dbc.size(), 2u);

  auto ack_b = q.Ack(dbc[0].job_id, dbc[0].lease_id, true, "resB", 1020, lim);
  EXPECT_EQ(ack_b.unblocked_ready, 0u);
  EXPECT_EQ(ack_b.unblocked_delayed, 0u);

  auto ack_c = q.Ack(dbc[1].job_id, dbc[1].lease_id, true, "resC", 1030, lim);
  EXPECT_EQ(ack_c.unblocked_delayed, 1u);

  // D is DELAYED until 1130
  JobSnapshot snap_d;
  ASSERT_TRUE(q.GetJob("D", &snap_d));
  EXPECT_EQ(snap_d.state, JobState::kDelayed);
  EXPECT_EQ(snap_d.visible_at_ms, 1130);

  auto dd = q.Dequeue(1, "w", 0, 1130, lim);
  ASSERT_EQ(dd.size(), 1u);
  EXPECT_EQ(dd[0].job_id, "D");
}

TEST(QueueEngineTest, DagFailureCascadeAndIgnorePolicy) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  EnqueueOpts p;
  p.job_id = "P";
  p.max_attempts = 1;
  ASSERT_EQ(q.Enqueue(p, 1000, lim).err, QErr::kOk);

  EnqueueOpts c_fail;
  c_fail.job_id = "C_FAIL";
  c_fail.depends_on = {"P"};
  c_fail.on_dep_fail = OnDepFail::kFail;
  ASSERT_EQ(q.Enqueue(c_fail, 1000, lim).err, QErr::kOk);

  EnqueueOpts gc_fail;
  gc_fail.job_id = "GC_FAIL";
  gc_fail.depends_on = {"C_FAIL"};
  ASSERT_EQ(q.Enqueue(gc_fail, 1000, lim).err, QErr::kOk);

  EnqueueOpts c_ignore;
  c_ignore.job_id = "C_IGNORE";
  c_ignore.depends_on = {"P"};
  c_ignore.on_dep_fail = OnDepFail::kIgnore;
  ASSERT_EQ(q.Enqueue(c_ignore, 1000, lim).err, QErr::kOk);

  auto dp = q.Dequeue(1, "w", 0, 1000, lim);
  ASSERT_EQ(dp.size(), 1u);
  auto nr = q.Nack("P", dp[0].lease_id, true, "boom", -1, true, 1010, lim);
  ASSERT_EQ(nr.err, QErr::kOk);
  EXPECT_EQ(nr.new_state, JobState::kDead);
  EXPECT_EQ(nr.cascaded_dead, 2u);    // C_FAIL + GC_FAIL
  EXPECT_EQ(nr.unblocked_ready, 1u);  // C_IGNORE

  JobSnapshot s1, s2, s3;
  ASSERT_TRUE(q.GetJob("C_FAIL", &s1));
  ASSERT_TRUE(q.GetJob("GC_FAIL", &s2));
  ASSERT_TRUE(q.GetJob("C_IGNORE", &s3));
  EXPECT_EQ(s1.state, JobState::kDead);
  EXPECT_EQ(s2.state, JobState::kDead);
  EXPECT_EQ(s3.state, JobState::kReady);
}

TEST(QueueEngineTest, PauseResumeCancelAndCompletedEviction) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();
  lim.max_completed = 2;
  lim.completed_ttl_ms = 5000;

  EnqueueOpts o;
  o.job_id = "j1";
  ASSERT_EQ(q.Enqueue(o, 1000, lim).err, QErr::kOk);

  EXPECT_TRUE(q.Pause());
  EXPECT_TRUE(q.Dequeue(1, "w", 0, 1000, lim).empty());
  EXPECT_TRUE(q.Resume());

  auto d = q.Dequeue(1, "w", 0, 1000, lim);
  ASSERT_EQ(d.size(), 1u);

  // Cancel active requires FORCE
  EXPECT_EQ(q.Cancel("j1", false, 1010, lim).err, QErr::kInvalidState);
  EXPECT_EQ(q.Cancel("j1", true, 1010, lim).err, QErr::kOk);
  EXPECT_EQ(q.Counts().cancelled, 1u);

  // Complete 3 jobs -> max_completed=2 evicts oldest terminals
  for (int i = 2; i <= 4; ++i) {
    EnqueueOpts oi;
    oi.job_id = "j" + std::to_string(i);
    ASSERT_EQ(q.Enqueue(oi, 1000 + i * 10, lim).err, QErr::kOk);
    auto dj = q.Dequeue(1, "w", 0, 1000 + i * 10, lim);
    ASSERT_EQ(dj.size(), 1u);
    ASSERT_EQ(q.Ack(dj[0].job_id, dj[0].lease_id, true, "", 1005 + i * 10, lim).err, QErr::kOk);
  }
  EXPECT_LE(q.Counts().TotalTerminal(), 2u);
}

TEST(QueueEngineTest, HeapCompactionUnderHighChurn) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();
  lim.max_completed = 0;
  lim.completed_ttl_ms = 0;

  for (int i = 0; i < 2000; ++i) {
    EnqueueOpts o;
    o.payload = "p";
    o.keep_completed = false;
    ASSERT_EQ(q.Enqueue(o, 1000 + i, lim).err, QErr::kOk);
    auto d = q.Dequeue(1, "w", 0, 1000 + i, lim);
    ASSERT_EQ(d.size(), 1u);
    ASSERT_EQ(q.Ack(d[0].job_id, d[0].lease_id, true, "", 1000 + i, lim).err, QErr::kOk);
  }
  EXPECT_EQ(q.TotalJobs(), 0u);
  EXPECT_EQ(q.ReadyHeapSize(), 0u);
  EXPECT_EQ(q.LeaseHeapSize(), 0u);
  EXPECT_EQ(q.DelayHeapSize(), 0u);
}

TEST(QueueEngineTest, SlotReuseDoesNotCorruptUnrelatedDagDependents) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  EnqueueOpts p1;
  p1.job_id = "P1";
  ASSERT_EQ(q.Enqueue(p1, 1000, lim).err, QErr::kOk);

  EnqueueOpts c1;
  c1.job_id = "C1";
  c1.depends_on = {"P1"};
  c1.keep_completed = false;
  ASSERT_EQ(q.Enqueue(c1, 1000, lim).err, QErr::kOk);

  // Cancel C1 -> frees C1's slot and bumps generation
  ASSERT_EQ(q.Cancel("C1", false, 1010, lim).err, QErr::kOk);

  // Enqueue unrelated P2 and C2 (reuses C1's freed slot!)
  EnqueueOpts p2;
  p2.job_id = "P2";
  ASSERT_EQ(q.Enqueue(p2, 1020, lim).err, QErr::kOk);

  EnqueueOpts c2;
  c2.job_id = "C2";
  c2.depends_on = {"P2"};
  ASSERT_EQ(q.Enqueue(c2, 1020, lim).err, QErr::kOk);

  // Complete P1: must NOT touch C2!
  auto dq = q.Dequeue(1, "w", 0, 1030, lim);
  ASSERT_EQ(dq.size(), 1u);
  ASSERT_EQ(dq[0].job_id, "P1");
  auto ack = q.Ack("P1", dq[0].lease_id, true, "", 1040, lim);
  ASSERT_EQ(ack.err, QErr::kOk);
  EXPECT_EQ(ack.unblocked_ready, 0u);

  JobSnapshot snap_c2;
  ASSERT_TRUE(q.GetJob("C2", &snap_c2));
  EXPECT_EQ(snap_c2.state, JobState::kPending);
  EXPECT_EQ(snap_c2.pending_deps, 1u);
}

TEST(QueueEngineTest, NextWakeMsExactWhenMinHeapRootStale) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  // Build delay_heap = [A(1100), B(3601000), C(1200)]
  EnqueueOpts a, b, c;
  a.job_id = "A";
  a.delay_ms = 100;
  b.job_id = "B";
  b.delay_ms = 3600000;
  c.job_id = "C";
  c.delay_ms = 200;
  ASSERT_EQ(q.Enqueue(a, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q.Enqueue(b, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q.Enqueue(c, 1000, lim).err, QErr::kOk);

  // Cancel A -> heap[0] becomes stale, heap[1]=B(3601000), heap[2]=C(1200)
  ASSERT_EQ(q.Cancel("A", false, 1010, lim).err, QErr::kOk);
  EXPECT_EQ(q.NextWakeMs(), 1200);
}

TEST(QueueEngineTest, FailedEnqueueHasZeroSideEffects) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  EnqueueOpts bad;
  bad.depends_on = {"missing"};
  EXPECT_EQ(q.Enqueue(bad, 1000, lim).err, QErr::kDepNotFound);
  EXPECT_EQ(q.NextJobSeq(), 0u);

  EnqueueOpts good;
  auto r = q.Enqueue(good, 1000, lim);
  ASSERT_EQ(r.err, QErr::kOk);
  EXPECT_EQ(r.job_id, "j1");
}

TEST(QueueEngineTest, EnqueueKeepsCreationOrderWhenReplayAttachesAnOlderChildLast) {
  QueueEngine q;
  const auto lim = DefaultLimits();
  EnqueueOpts opts;
  opts.job_id = "first-parent-with-a-long-id";
  const auto first = opts.job_id;
  ASSERT_EQ(q.Enqueue(opts, 1000, lim).err, QErr::kOk);
  opts.job_id = "second-parent-with-a-long-id";
  const auto second = opts.job_id;
  ASSERT_EQ(q.Enqueue(opts, 1000, lim).err, QErr::kOk);
  opts.job_id = "older";
  opts.depends_on = {first, second};
  ASSERT_EQ(q.Enqueue(opts, 1000, lim).state, JobState::kPending);
  auto active = q.Dequeue(2, "w", 0, 1000, lim);
  ASSERT_EQ(active.size(), 2u);
  ASSERT_EQ(q.Nack(first, active[0].lease_id, true, "fail", -1, true, 1001, lim).err, QErr::kOk);

  opts.job_id = "younger";
  opts.depends_on = {second};
  ASSERT_EQ(q.Enqueue(opts, 1002, lim).state, JobState::kPending);
  ASSERT_EQ(q.DlqReplayByIds({first, "older"}, 0, 1003, nullptr), 2u);
  auto retry = q.Dequeue(1, "w", 0, 1004, lim);
  ASSERT_EQ(retry.size(), 1u);
  ASSERT_EQ(q.Ack(first, retry[0].lease_id, true, "", 1005, lim).err, QErr::kOk);
  ASSERT_EQ(q.Ack(second, active[1].lease_id, true, "", 1006, lim).unblocked_ready, 2u);
  auto children = q.Dequeue(2, "w", 0, 1007, lim);
  ASSERT_EQ(children.size(), 2u);
  EXPECT_EQ(children[0].job_id, "older");
  EXPECT_EQ(children[1].job_id, "younger");
}

TEST(QueueEngineTest, EnqueueUsesTheFullAutomaticIdRangeAndSkipsOccupiedIds) {
  QueueEngine q;
  const auto lim = DefaultLimits();
  const auto last = std::numeric_limits<uint64_t>::max();
  q.ResetForDecode(false, 0, last - 1, 0, 0, 0, 0, {});
  ASSERT_EQ(q.FinalizeDecode(), QErr::kOk);
  EnqueueOpts explicit_id;
  explicit_id.job_id = "j0";
  ASSERT_EQ(q.Enqueue(explicit_id, 1000, lim).err, QErr::kOk);
  EXPECT_EQ(q.Enqueue({}, 1000, lim).job_id, "j18446744073709551615");
  EXPECT_EQ(q.NextJobSeq(), last);
  EXPECT_EQ(q.Enqueue({}, 1000, lim).job_id, "j1");
  EXPECT_EQ(q.NextJobSeq(), 1u);
}

TEST(QueueEngineTest, EnqueueChecksDedupAndDependenciesBeforeEviction) {
  for (bool forced : {false, true}) {
    SCOPED_TRACE(forced);
    QueueEngine q;
    auto lim = DefaultLimits();
    lim.max_jobs = 2;
    lim.completed_ttl_ms = 100;
    EnqueueOpts opts;
    opts.job_id = "j1";
    opts.dedup_key = "key";
    opts.dedup_ttl_ms = 101;
    ASSERT_EQ(q.Enqueue(opts, 1000, lim).err, QErr::kOk);
    ASSERT_EQ(q.Cancel("j1", false, 1001, lim).err, QErr::kOk);
    EnqueueOpts parent;
    parent.job_id = "parent";
    ASSERT_EQ(q.Enqueue(parent, 1001, lim).err, QErr::kOk);

    // A hit precedes ID, dependency and capacity checks, but never option validation.
    opts.depends_on = {"missing"};
    EXPECT_EQ(q.Enqueue(opts, -101, lim).err, QErr::kInvalidArg);
    auto hit = q.Enqueue(opts, 1100, lim);
    ASSERT_TRUE(hit.is_duplicate);
    EXPECT_EQ(hit.state, JobState::kCancelled);
    EXPECT_FALSE(hit.became_ready);
    EXPECT_EQ(q.GetInfo().stats.dedup_hits, 1u);

    // Both the TTL and the terminal expire at 1101. Even forced replay must wait for validation.
    EXPECT_EQ(q.Enqueue(opts, 1101, lim, true).err, QErr::kJobExists);
    opts.job_id.clear();
    opts.depends_on = {"j2"};
    EXPECT_EQ(q.Enqueue(opts, 1101, lim).err, QErr::kDepCycle);
    opts.depends_on = {"j1", "parent", "missing"};
    EXPECT_EQ(q.Enqueue(opts, 1101, lim).err, QErr::kDepNotFound);
    opts.depends_on = {"j1", "parent", "j1", "parent"};
    lim.max_jobs = 1;
    EXPECT_EQ(q.Enqueue(opts, 1101, lim).err, QErr::kMaxJobsExceeded);
    EXPECT_EQ(q.NextJobSeq(), 0u);
    EXPECT_EQ(q.NextCreateSeq(), 2u);
    EXPECT_EQ(q.Counts().cancelled, 1u);
    EXPECT_EQ(q.GetInfo().dedup_entries, 1u);
    EXPECT_EQ(q.ParentDependentsVectorSize("parent"), 0u);

    // Primary and replay must resolve the same ID and parents before reusing j1's slot.
    lim.max_jobs = 2;
    opts.on_dep_fail = OnDepFail::kIgnore;
    lim.enforce_max_jobs = !forced;
    auto result = q.Enqueue(opts, 1101, lim, forced);
    ASSERT_EQ(result.err, QErr::kOk);
    EXPECT_EQ(result.job_id, "j2");
    EXPECT_EQ(result.state, JobState::kPending);
    EXPECT_EQ(result.evicted_terminals, 1u);
    EXPECT_FALSE(q.GetJob("j1", nullptr));
    JobSnapshot job;
    ASSERT_TRUE(q.GetJob("j2", &job));
    EXPECT_EQ(job.deps, (std::vector<std::string>{"j1", "parent"}));
    EXPECT_EQ(job.pending_deps, 1u);
    EXPECT_EQ(q.ParentDependentsVectorSize("parent"), 1u);
    EXPECT_EQ(q.Cancel("parent", false, 1102, lim).unblocked_ready, 1u);
    EXPECT_TRUE(q.Enqueue(opts, 1102, lim).is_duplicate);
  }
}

TEST(QueueEngineTest, EnqueueFirstFailedParentWinsAndOnlyTtlSurvivesImmediateDeath) {
  for (int64_t ttl : {0, 10}) {
    QueueEngine q;
    auto lim = DefaultLimits();
    for (auto id : {"a", "b", "live"}) {
      EnqueueOpts parent;
      parent.job_id = id;
      ASSERT_EQ(q.Enqueue(parent, 1000, lim).err, QErr::kOk);
    }
    ASSERT_EQ(q.Cancel("a", false, 1001, lim).err, QErr::kOk);
    ASSERT_EQ(q.Cancel("b", false, 1001, lim).err, QErr::kOk);
    EnqueueOpts child;
    child.depends_on = {"b", "live", "b", "a"};
    child.dedup_key = "child";
    child.dedup_ttl_ms = ttl;
    child.delay_ms = 5;
    auto result = q.Enqueue(child, 1002, lim);
    ASSERT_EQ(result.err, QErr::kOk);
    EXPECT_EQ(result.state, JobState::kDead);
    EXPECT_FALSE(result.became_ready);
    JobSnapshot snap;
    ASSERT_TRUE(q.GetJob(result.job_id, &snap));
    EXPECT_EQ(snap.last_error, "dependency failed: b");
    EXPECT_EQ(snap.deps, (std::vector<std::string>{"b", "live", "a"}));
    EXPECT_EQ(q.ParentDependentsVectorSize("live"), 0u);
    EXPECT_EQ(q.Stats().dag_cascaded_dead, 1u);
    EXPECT_EQ(q.GetInfo().dedup_entries, ttl > 0 ? 1u : 0u);
    EXPECT_EQ(q.Enqueue(child, 1003, lim).is_duplicate, ttl > 0);
  }
}

TEST(QueueEngineTest, ReplayedFailedParentDoesNotDoubleDecrementDagChild) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  EnqueueOpts p1, p2, c;
  p1.job_id = "P1";
  p1.max_attempts = 1;
  p2.job_id = "P2";
  c.job_id = "C";
  c.depends_on = {"P1", "P2"};
  c.on_dep_fail = OnDepFail::kIgnore;
  ASSERT_EQ(q.Enqueue(p1, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q.Enqueue(p2, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q.Enqueue(c, 1000, lim).err, QErr::kOk);

  auto d1 = q.Dequeue(1, "w", 0, 1000, lim);
  ASSERT_EQ(d1[0].job_id, "P1");
  ASSERT_EQ(q.Nack("P1", d1[0].lease_id, true, "fail", -1, true, 1010, lim).err, QErr::kOk);

  JobSnapshot sc;
  ASSERT_TRUE(q.GetJob("C", &sc));
  EXPECT_EQ(sc.state, JobState::kPending);
  EXPECT_EQ(sc.pending_deps, 1u);

  // Replay P1 and complete it: must NOT decrement C.pending_deps a second time!
  bool ready = false;
  ASSERT_EQ(q.DlqReplayByIds({"P1"}, 0, 1020, &ready), 1u);
  auto d2 = q.Dequeue(2, "w", 0, 1020, lim);
  for (const auto& j : d2) {
    if (j.job_id == "P1") {
      auto ack = q.Ack("P1", j.lease_id, true, "", 1030, lim);
      EXPECT_EQ(ack.unblocked_ready, 0u);
    }
  }
  ASSERT_TRUE(q.GetJob("C", &sc));
  EXPECT_EQ(sc.state, JobState::kPending);
  EXPECT_EQ(sc.pending_deps, 1u);
}

TEST(QueueEngineTest, TimestampSaturationAndFairTickBudget) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  // INT64_MAX delay and lease TTL must saturate cleanly without UB/negative wrap
  EnqueueOpts huge;
  huge.job_id = "huge";
  huge.delay_ms = std::numeric_limits<int64_t>::max();
  huge.lease_ttl_ms = std::numeric_limits<int64_t>::max();
  ASSERT_EQ(q.Enqueue(huge, 10000, lim).err, QErr::kOk);
  JobSnapshot sh;
  ASSERT_TRUE(q.GetJob("huge", &sh));
  EXPECT_GT(sh.visible_at_ms, 10000);
  EXPECT_LT(sh.visible_at_ms, std::numeric_limits<int64_t>::max());

  // Fair budget split between delayed jobs and expired leases
  for (int i = 0; i < 4; ++i) {
    EnqueueOpts o;
    o.job_id = "act_" + std::to_string(i);
    o.lease_ttl_ms = 50;
    ASSERT_EQ(q.Enqueue(o, 1000, lim).err, QErr::kOk);
  }
  auto d = q.Dequeue(4, "w", 0, 1000, lim);
  ASSERT_EQ(d.size(), 4u);
  for (int i = 0; i < 4; ++i) {
    EnqueueOpts o;
    o.job_id = "del_" + std::to_string(i);
    o.delay_ms = 50;
    ASSERT_EQ(q.Enqueue(o, 1000, lim).err, QErr::kOk);
  }
  auto tr = q.Tick(1100, 2, lim);
  EXPECT_EQ(tr.delayed_promoted, 1u);
  EXPECT_EQ(tr.leases_requeued_ready, 1u);
}

TEST(QueueEngineTest, DlqReplayAndReFailHasNoDuplicatesAndPreservesFifo) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  EnqueueOpts a, b;
  a.job_id = "A";
  a.max_attempts = 1;
  b.job_id = "B";
  b.max_attempts = 1;
  ASSERT_EQ(q.Enqueue(a, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q.Enqueue(b, 1000, lim).err, QErr::kOk);

  auto d1 = q.Dequeue(2, "w", 0, 1000, lim);
  ASSERT_EQ(d1.size(), 2u);
  ASSERT_EQ(q.Nack("A", d1[0].lease_id, true, "e1", -1, true, 1010, lim).err, QErr::kOk);
  ASSERT_EQ(q.Nack("B", d1[1].lease_id, true, "e2", -1, true, 1020, lim).err, QErr::kOk);

  // Replay A and fail A again -> DLQ order MUST be [B, A], NOT [A, B, A]
  bool ready = false;
  ASSERT_EQ(q.DlqReplayByIds({"A"}, 0, 1030, &ready), 1u);
  auto d2 = q.Dequeue(1, "w", 0, 1030, lim);
  ASSERT_EQ(d2.size(), 1u);
  ASSERT_EQ(d2[0].job_id, "A");
  ASSERT_EQ(q.Nack("A", d2[0].lease_id, true, "e3", -1, true, 1040, lim).err, QErr::kOk);

  auto dlq = q.DlqList(0, 10);
  ASSERT_EQ(dlq.size(), 2u);
  EXPECT_EQ(dlq[0].job_id, "B");
  EXPECT_EQ(dlq[1].job_id, "A");

  // Purge 1 MUST remove B and leave A
  EXPECT_EQ(q.DlqPurge(1), 1u);
  auto dlq_after = q.DlqList(0, 10);
  ASSERT_EQ(dlq_after.size(), 1u);
  EXPECT_EQ(dlq_after[0].job_id, "A");
}

TEST(QueueEngineTest, ReplayCascadeRestoresLiveParentsAndIgnoresStaleReverseEdges) {
  auto lim = DefaultLimits();
  QueueEngine q;
  EnqueueOpts parent;
  parent.job_id = "A";
  ASSERT_EQ(q.Enqueue(parent, 1000, lim).err, QErr::kOk);
  parent.job_id = "B";
  ASSERT_EQ(q.Enqueue(parent, 1000, lim).err, QErr::kOk);
  EnqueueOpts child;
  child.job_id = "C";
  child.priority = 99;
  child.depends_on = {"A", "B"};
  ASSERT_EQ(q.Enqueue(child, 1000, lim).err, QErr::kOk);
  for (int i = 0; i < 80; ++i) {
    EnqueueOpts other;
    other.depends_on = {"B"};
    ASSERT_EQ(q.Enqueue(other, 1000, lim).err, QErr::kOk);
  }
  auto first = q.Dequeue(1, "", 0, 1000, lim);
  ASSERT_EQ(first.size(), 1u);
  ASSERT_EQ(q.Nack("A", first[0].lease_id, true, "", -1, true, 1010, lim).err, QErr::kOk);
  bool ready = false;
  EXPECT_EQ(q.DlqReplayByIds({"C"}, 0, 1020, &ready), 0u);
  EXPECT_EQ(q.DlqReplayCount(2, 0, 1020, &ready), 2u);
  JobSnapshot snap;
  ASSERT_TRUE(q.GetJob("B", &snap));
  ASSERT_EQ(snap.dependents.size(), 81u);
  EXPECT_EQ(snap.dependents.front(), "C");
  ASSERT_TRUE(q.GetJob("C", &snap));
  EXPECT_EQ(snap.pending_deps, 2u);
  auto roots = q.Dequeue(2, "", 0, 1030, lim);
  ASSERT_EQ(roots.size(), 2u);
  EXPECT_EQ(roots[0].job_id, "B");
  EXPECT_EQ(roots[1].job_id, "A");
  ASSERT_EQ(q.Ack("B", roots[0].lease_id, true, "", 1040, lim).err, QErr::kOk);
  ASSERT_TRUE(q.GetJob("C", &snap));
  EXPECT_EQ(snap.pending_deps, 1u);
  ASSERT_EQ(q.Ack("A", roots[1].lease_id, true, "", 1050, lim).err, QErr::kOk);
  ASSERT_TRUE(q.GetJob("C", &snap));
  EXPECT_EQ(snap.state, JobState::kReady);
}

TEST(QueueEngineTest, ReplayRejectsMissingOrReusedParentsUnlessForced) {
  auto lim = DefaultLimits();
  QueueEngine q;
  EnqueueOpts parent, child;
  parent.job_id = "P";
  parent.keep_completed = false;
  child.depends_on = {"P"};
  child.job_id = "C";
  ASSERT_EQ(q.Enqueue(parent, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q.Enqueue(child, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q.Cancel("P", false, 1001, lim).err, QErr::kOk);
  EXPECT_EQ(q.DlqReplayCount(1, 0, 1002, nullptr), 0u);
  ASSERT_EQ(q.Enqueue(parent, 1003, lim).err, QErr::kOk);
  EXPECT_EQ(q.DlqReplayByIds({"C"}, 0, 1004, nullptr), 0u);
  EXPECT_EQ(q.DlqReplayByIds({"C"}, 0, 1005, nullptr, ReplayPolicy::kForce), 1u);
}

TEST(QueueEngineTest, ReplayTtlDedupAllowsSelfAndBlocksNewerOwners) {
  auto lim = DefaultLimits();
  for (int64_t ttl : {0, 300}) {
    QueueEngine q;
    EnqueueOpts job;
    job.job_id = "old";
    job.dedup_key = "same";
    job.dedup_ttl_ms = 100;
    ASSERT_EQ(q.Enqueue(job, 1000, lim).err, QErr::kOk);
    for (int i = 0; i < 2; ++i) {
      auto first = q.Dequeue(1, "", 0, 1000, lim);
      ASSERT_EQ(first.size(), 1u);
      ASSERT_EQ(q.Nack("old", first[0].lease_id, true, "", -1, true, 1000, lim).err, QErr::kOk);
      if (i == 0) EXPECT_EQ(q.DlqReplayCount(1, 0, 1000, nullptr), 1u);
    }
    job.job_id = "new";
    job.dedup_ttl_ms = ttl;
    ASSERT_EQ(q.Enqueue(job, 1100, lim).err, QErr::kOk);
    EXPECT_EQ(q.DlqReplayByIds({"old"}, 0, 1101, nullptr), 0u);
    EXPECT_EQ(q.DlqReplayCount(1, 0, 1101, nullptr), 0u);
    EXPECT_EQ(q.DlqReplayByIds({"old"}, 0, 1101, nullptr, ReplayPolicy::kForce), 0u);
  }
}

TEST(QueueEngineTest, IncrementalDlqOperationsRetainFifo) {
  QueueEngine q;
  auto lim = DefaultLimits();
  for (int i = 0; i < 1024; ++i) {
    ASSERT_EQ(q.Enqueue({}, 1000, lim).err, QErr::kOk);
    auto d = q.Dequeue(1, "", 0, 1000, lim);
    ASSERT_EQ(d.size(), 1u);
    ASSERT_EQ(q.Nack(d[0].job_id, d[0].lease_id, true, "", -1, true, 1000, lim).err, QErr::kOk);
  }
  for (int i = 1; i <= 1024; ++i) {
    std::vector<std::string> ids;
    if (i % 2) {
      ASSERT_EQ(q.DlqPurge(1, false, &ids), 1u);
    } else {
      ASSERT_EQ(q.DlqReplayCount(1, 0, 1020, nullptr, &ids), 1u);
    }
    ASSERT_EQ(ids.size(), 1u);
    EXPECT_EQ(ids[0], "j" + std::to_string(i));
  }
  EXPECT_EQ(q.Counts().dead, 0u);
  EXPECT_EQ(q.Counts().ready, 512u);
}

TEST(QueueEngineTest, BlockedDlqHeadKeepsPriorityAfterIncrementalReplay) {
  QueueEngine q;
  auto lim = DefaultLimits();
  EnqueueOpts first;
  first.job_id = "first";
  first.dedup_key = "held";
  ASSERT_EQ(q.Enqueue(first, 1000, lim).err, QErr::kOk);
  for (int i = 0; i < 1024; ++i) ASSERT_EQ(q.Enqueue({}, 1000, lim).err, QErr::kOk);
  auto dead = q.Dequeue(1025, "", 0, 1000, lim);
  ASSERT_EQ(dead.size(), 1025u);
  for (const auto& job : dead) {
    ASSERT_EQ(q.Nack(job.job_id, job.lease_id, true, "", -1, true, 1000, lim).err, QErr::kOk);
  }
  first.job_id = "owner";
  ASSERT_EQ(q.Enqueue(first, 1010, lim).err, QErr::kOk);
  std::vector<std::string> ids;
  for (int i = 1; i <= 1023; ++i) {
    ASSERT_EQ(q.DlqReplayCount(1, 0, 1020, nullptr, &ids), 1u);
    EXPECT_EQ(ids.back(), "j" + std::to_string(i));
  }
  ASSERT_EQ(q.Cancel("owner", false, 1030, lim).err, QErr::kOk);
  ASSERT_EQ(q.DlqReplayCount(1, 0, 1040, nullptr, &ids), 1u);
  EXPECT_EQ(ids.back(), "first");
  ASSERT_EQ(q.DlqPurge(1, false, &ids), 1u);
  EXPECT_EQ(ids.back(), "j1024");
}

TEST(QueueEngineTest, DlqReplayRestoresLifecycleDedupAndSkipsConflict) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  EnqueueOpts o;
  o.job_id = "job1";
  o.dedup_key = "dk-life";
  o.dedup_ttl_ms = 0;
  o.max_attempts = 1;
  ASSERT_EQ(q.Enqueue(o, 1000, lim).err, QErr::kOk);

  auto d1 = q.Dequeue(1, "w", 0, 1000, lim);
  ASSERT_EQ(q.Nack("job1", d1[0].lease_id, true, "err", -1, true, 1010, lim).err, QErr::kOk);

  // Replay job1 -> restores lifecycle dedup mapping
  bool ready = false;
  ASSERT_EQ(q.DlqReplayByIds({"job1"}, 0, 1020, &ready), 1u);

  // Enqueuing another job with same dedup_key MUST hit dedup!
  EnqueueOpts o2;
  o2.job_id = "job2";
  o2.dedup_key = "dk-life";
  auto dup = q.Enqueue(o2, 1025, lim);
  EXPECT_EQ(dup.err, QErr::kOk);
  EXPECT_TRUE(dup.is_duplicate);
  EXPECT_EQ(dup.job_id, "job1");

  // Fail job1 again, then enqueue active job3 with same dedup_key -> replaying job1 MUST be skipped while job3 active
  auto d2 = q.Dequeue(1, "w", 0, 1030, lim);
  ASSERT_EQ(q.Nack("job1", d2[0].lease_id, true, "err2", -1, true, 1040, lim).err, QErr::kOk);

  EnqueueOpts o3;
  o3.job_id = "job3";
  o3.dedup_key = "dk-life";
  auto r3 = q.Enqueue(o3, 1050, lim);
  ASSERT_EQ(r3.err, QErr::kOk);
  EXPECT_FALSE(r3.is_duplicate);

  EXPECT_EQ(q.DlqReplayCount(1, 0, 1060, &ready), 0u);
  EXPECT_EQ(q.DlqReplayByIds({"job1"}, 0, 1060, &ready), 0u);
}

TEST(QueueEngineTest, LongLivedParentCompactsCancelledChildrenDependents) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  EnqueueOpts parent;
  parent.job_id = "long_parent";
  parent.delay_ms = 600000;
  ASSERT_EQ(q.Enqueue(parent, 1000, lim).err, QErr::kOk);

  for (int i = 0; i < 500; ++i) {
    EnqueueOpts child;
    child.job_id = "c_" + std::to_string(i);
    child.depends_on = {"long_parent"};
    child.keep_completed = false;
    ASSERT_EQ(q.Enqueue(child, 1000 + i, lim).err, QErr::kOk);
    ASSERT_EQ(q.Cancel(child.job_id, false, 1000 + i, lim).err, QErr::kOk);
  }
  EXPECT_LE(q.ParentDependentsVectorSize("long_parent"), 64u);
}

TEST(QueueEngineTest, DlqPurgeExplicitZeroLeavesRecordsIntact) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  EnqueueOpts a, b;
  a.job_id = "A";
  a.max_attempts = 1;
  b.job_id = "B";
  b.max_attempts = 1;
  ASSERT_EQ(q.Enqueue(a, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q.Enqueue(b, 1000, lim).err, QErr::kOk);
  auto dq = q.Dequeue(2, "w", 0, 1000, lim);
  ASSERT_EQ(q.Nack("A", dq[0].lease_id, true, "e1", -1, true, 1010, lim).err, QErr::kOk);
  ASSERT_EQ(q.Nack("B", dq[1].lease_id, true, "e2", -1, true, 1020, lim).err, QErr::kOk);

  // Explicit COUNT 0 (purge_all=false) must purge 0 and keep all DLQ items
  EXPECT_EQ(q.DlqPurge(0, false), 0u);
  EXPECT_EQ(q.Counts().dead, 2u);

  // Omitted COUNT (purge_all=true) purges all
  EXPECT_EQ(q.DlqPurge(0, true), 2u);
  EXPECT_EQ(q.Counts().dead, 0u);
}

TEST(QueueEngineTest, ExplicitDedupTtlRejectsNonPositiveExpiry) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  // now=-2, ttl=1 -> expire=-1 (rejected)
  EnqueueOpts o1;
  o1.job_id = "j_neg";
  o1.dedup_key = "dk";
  o1.dedup_ttl_ms = 1;
  EXPECT_EQ(q.Enqueue(o1, -2, lim).err, QErr::kInvalidArg);
  EXPECT_EQ(q.TotalJobs(), 0u);

  // now=-2, ttl=2 -> expire=0 (collides with lifecycle dedup sentinel -> rejected)
  o1.dedup_ttl_ms = 2;
  EXPECT_EQ(q.Enqueue(o1, -2, lim).err, QErr::kInvalidArg);
  EXPECT_EQ(q.TotalJobs(), 0u);

  // now=-2, ttl=3 -> expire=1 (valid)
  o1.dedup_ttl_ms = 3;
  EXPECT_EQ(q.Enqueue(o1, -2, lim).err, QErr::kOk);
  EXPECT_EQ(q.TotalJobs(), 1u);
}

TEST(QueueEngineTest, LoweredMaxJobsRejectsWhenEvictionInsufficient) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();
  lim.completed_ttl_ms = 100;

  EnqueueOpts o1, o2, o3;
  o1.job_id = "a1";
  o2.job_id = "a2";
  o3.job_id = "c1";
  ASSERT_EQ(q.Enqueue(o1, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q.Enqueue(o2, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q.Enqueue(o3, 1000, lim).err, QErr::kOk);
  auto dq = q.Dequeue(3, "w", 0, 1000, lim);
  ASSERT_EQ(dq.size(), 3u);
  // Complete only c1; a1 and a2 remain active
  ASSERT_EQ(q.Ack("c1", dq[2].lease_id, true, "", 1010, lim).err, QErr::kOk);

  // Lower max_jobs to 1: evicting c1 still leaves 2 active >= 1 -> MUST reject with zero mutation!
  lim.max_jobs = 1;
  EnqueueOpts o4;
  o4.job_id = "j4";
  EXPECT_EQ(q.Enqueue(o4, 2000, lim).err, QErr::kMaxJobsExceeded);
  EXPECT_EQ(q.TotalJobs(), 3u);
  EXPECT_EQ(q.Counts().completed, 1u);
}

TEST(QueueEngineTest, TimerRoundRobinCovers1000QueuesIn4Rounds) {
  QueueSchedule schedule;
  for (int i = 999; i >= 0; --i) schedule.Track({i % 4, "q_" + std::to_string(i)}, 100, 0, 90, 10);
  EXPECT_TRUE(schedule.Due(99, 256, 10).empty());
  std::set<std::string> covered;
  for (int round = 0; round < 4; ++round) {
    auto batch = schedule.Due(100 + round, 256, 10);
    ASSERT_EQ(batch.size(), 256u);
    for (const auto& key : batch) {
      covered.insert(key.key);
      schedule.Track(key, 50, 0, 100 + round, 10);  // Continuously overdue, still eligible next round
    }
    schedule.FinishRound(batch, batch.size(), 100 + round, 256);
    if (round < 3) EXPECT_EQ(covered.size(), static_cast<size_t>((round + 1) * 256));
  }
  EXPECT_EQ(covered.size(), 1000u);
}

TEST(QueueEngineTest, OddBudgetSharesExtraWorkAndLeavesUnvisitedKeysFirst) {
  QueueSchedule schedule;
  schedule.Track({0, "A"}, 100, 0, 90, 10);
  schedule.Track({1, "B"}, 100, 0, 90, 10);
  for (int i = 0; i < 6; ++i) {
    auto due = schedule.Due(100 + i, 3, 10);
    ASSERT_EQ(due.size(), 2u);
    EXPECT_EQ(due[1].key, i % 2 == 0 ? "B" : "A");
    schedule.FinishRound(due, due.size(), 100 + i, 3);
  }
  auto due = schedule.Due(110, 3, 10);
  schedule.FinishRound(due, 1, 110, 3);  // A single large DAG cascade exhausted the round.
  auto next = schedule.Due(111, 1, 10);
  ASSERT_EQ(next.size(), 1u);
  EXPECT_EQ(next[0].key, "B");
}

TEST(QueueEngineTest, ScheduleFindsDormantQueuesAfterCapChangeAndTracksSwaps) {
  const auto never = std::numeric_limits<int64_t>::max();
  QueueSchedule schedule;
  schedule.Track({0, "a"}, never, 5, 100, 6);
  schedule.Track({1, "a"}, 1000, 3, 100, 6);
  schedule.Track({0, "b"}, 2000, 6, 100, 6);
  EXPECT_TRUE(schedule.Due(200, 1, 6).empty());
  schedule.Swap(0, 1);
  auto first = schedule.Due(200, 1, 1);
  ASSERT_EQ(first.size(), 1u);
  EXPECT_EQ(first.front(), (TrackedQueueId{1, "b"}));
  schedule.Track(first.front(), 2000, 1, 200, 1);
  auto second = schedule.Due(201, 1, 1);
  ASSERT_EQ(second.size(), 1u);
  EXPECT_EQ(second.front(), (TrackedQueueId{1, "a"}));
  schedule.Clear(1);
  auto third = schedule.Due(202, 1, 1);
  ASSERT_EQ(third.size(), 1u);
  EXPECT_EQ(third.front(), (TrackedQueueId{0, "a"}));
  schedule.Erase(third.front());
  EXPECT_TRUE(schedule.Due(2500, 10, 1).empty());
}

TEST(QueueEngineTest, SingleStepTickDoesNotStarveEarlierOrSameExpiryLeases) {
  QueueLimits lim = DefaultLimits();

  // Case A: Lease expires strictly earlier (T+100) than 10 delayed jobs (T+101) -> LIMIT 1 at T+102 MUST reclaim lease
  {
    QueueEngine q;
    constexpr int64_t kT = 10000;
    EnqueueOpts act;
    act.job_id = "act";
    act.max_attempts = 1;
    act.lease_ttl_ms = 100;
    ASSERT_EQ(q.Enqueue(act, kT, lim).err, QErr::kOk);
    auto dq = q.Dequeue(1, "w", 100, kT, lim);
    ASSERT_EQ(dq.size(), 1u);

    for (int i = 0; i < 10; ++i) {
      EnqueueOpts del;
      del.job_id = "del_" + std::to_string(i);
      del.delay_ms = 101;
      ASSERT_EQ(q.Enqueue(del, kT, lim).err, QErr::kOk);
    }

    auto tr = q.Tick(kT + 102, 1, lim);
    EXPECT_EQ(tr.leases_dead_lettered, 1u);
    EXPECT_EQ(tr.delayed_promoted, 0u);
    EXPECT_EQ(q.Counts().active, 0u);
    EXPECT_EQ(q.Counts().dead, 1u);
    EXPECT_EQ(q.Counts().delayed, 10u);
  }

  // Case B: Same-timestamp expiry (1 lease + 100 delayed at T+100) with LIMIT 1 -> lease reclaimed within <= 2 ticks
  {
    QueueEngine q;
    constexpr int64_t kT = 20000;
    // Burn 1 delayed promotion first so parity starts ODD (worst-case for lease)
    EnqueueOpts warmup;
    warmup.job_id = "warmup";
    warmup.delay_ms = 1;
    ASSERT_EQ(q.Enqueue(warmup, kT - 10, lim).err, QErr::kOk);
    ASSERT_EQ(q.Tick(kT - 5, 1, lim).delayed_promoted, 1u);
    ASSERT_EQ(q.Dequeue(1, "w", 50000, kT - 5, lim).size(), 1u);

    EnqueueOpts act;
    act.job_id = "act_same";
    act.max_attempts = 1;
    ASSERT_EQ(q.Enqueue(act, kT, lim).err, QErr::kOk);
    ASSERT_EQ(q.Dequeue(1, "w", 100, kT, lim).size(), 1u);

    for (int i = 0; i < 100; ++i) {
      EnqueueOpts del;
      del.job_id = "same_del_" + std::to_string(i);
      del.delay_ms = 100;
      ASSERT_EQ(q.Enqueue(del, kT, lim).err, QErr::kOk);
    }

    auto t1 = q.Tick(kT + 100, 1, lim);
    auto t2 = q.Tick(kT + 100, 1, lim);
    EXPECT_EQ(t1.leases_dead_lettered + t2.leases_dead_lettered, 1u);
    EXPECT_EQ(t1.delayed_promoted + t2.delayed_promoted, 1u);
    EXPECT_EQ(q.Counts().dead, 1u);
  }

  // Case C: Reverse same-timestamp expiry (100 leases + 1 delayed at T+100) with LIMIT 1 -> delay promoted within <= 2
  {
    QueueEngine q;
    constexpr int64_t kT = 30000;
    for (int i = 0; i < 100; ++i) {
      EnqueueOpts act;
      act.job_id = "act_many_" + std::to_string(i);
      act.max_attempts = 1;
      ASSERT_EQ(q.Enqueue(act, kT, lim).err, QErr::kOk);
    }
    ASSERT_EQ(q.Dequeue(100, "w", 100, kT, lim).size(), 100u);

    EnqueueOpts del;
    del.job_id = "lonely_del";
    del.delay_ms = 100;
    ASSERT_EQ(q.Enqueue(del, kT, lim).err, QErr::kOk);

    auto t1 = q.Tick(kT + 100, 1, lim);
    auto t2 = q.Tick(kT + 100, 1, lim);
    EXPECT_EQ(t1.delayed_promoted + t2.delayed_promoted, 1u);
    EXPECT_EQ(t1.leases_dead_lettered + t2.leases_dead_lettered, 1u);
  }
}

TEST(QueueEngineTest, FailedParentUnblockingDelayedChildReportsUnblockedDelayed) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  auto setup_pair = [&](const std::string& pid, const std::string& cid) {
    EnqueueOpts p, c;
    p.job_id = pid;
    p.max_attempts = 1;
    p.lease_ttl_ms = 100;
    c.job_id = cid;
    c.depends_on = {pid};
    c.on_dep_fail = OnDepFail::kIgnore;
    c.delay_ms = 60000;
    ASSERT_EQ(q.Enqueue(p, 1000, lim).err, QErr::kOk);
    ASSERT_EQ(q.Enqueue(c, 1000, lim).err, QErr::kOk);
  };

  // Path 1: CANCEL
  setup_pair("p_cancel", "c_cancel");
  auto cr = q.Cancel("p_cancel", false, 1010, lim);
  ASSERT_EQ(cr.err, QErr::kOk);
  EXPECT_EQ(cr.unblocked_ready, 0u);
  EXPECT_EQ(cr.unblocked_delayed, 1u);

  // Path 2: NACK DEAD
  setup_pair("p_nack", "c_nack");
  auto dq1 = q.Dequeue(1, "w", 100, 1020, lim);
  ASSERT_EQ(dq1.size(), 1u);
  auto nr = q.Nack("p_nack", dq1[0].lease_id, true, "boom", -1, true, 1030, lim);
  ASSERT_EQ(nr.err, QErr::kOk);
  EXPECT_EQ(nr.unblocked_ready, 0u);
  EXPECT_EQ(nr.unblocked_delayed, 1u);

  // Path 3: Final lease expiry via Tick
  setup_pair("p_exp", "c_exp");
  auto dq2 = q.Dequeue(1, "w", 100, 1040, lim);
  ASSERT_EQ(dq2.size(), 1u);
  auto tr = q.Tick(1200, 10, lim);
  EXPECT_EQ(tr.leases_dead_lettered, 1u);
  EXPECT_EQ(tr.unblocked_ready, 0u);
  EXPECT_EQ(tr.unblocked_delayed, 1u);
  EXPECT_EQ(q.Stats().dag_unblocked, 3u);
  EXPECT_EQ(q.Counts().delayed, 3u);
}

TEST(QueueEngineTest, TtlDedupPreservesRealTerminalStateAfterCleanup) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();
  lim.completed_ttl_ms = 500;

  // 1) CANCEL with KEEP_COMPLETED=0
  {
    EnqueueOpts o;
    o.job_id = "x_c0";
    o.dedup_key = "dk_c0";
    o.dedup_ttl_ms = 60000;
    o.keep_completed = false;
    ASSERT_EQ(q.Enqueue(o, 1000, lim).err, QErr::kOk);
    ASSERT_EQ(q.Cancel("x_c0", false, 1010, lim).err, QErr::kOk);
    EXPECT_FALSE(q.GetJob("x_c0", nullptr));

    EnqueueOpts retry;
    retry.dedup_key = "dk_c0";
    auto r = q.Enqueue(retry, 1020, lim);
    EXPECT_EQ(r.err, QErr::kOk);
    EXPECT_TRUE(r.is_duplicate);
    EXPECT_EQ(r.job_id, "x_c0");
    EXPECT_EQ(r.state, JobState::kCancelled);
  }

  // 2) CANCEL with KEEP_COMPLETED=1 -> before and after terminal eviction at +500ms
  {
    EnqueueOpts o;
    o.job_id = "x_c1";
    o.dedup_key = "dk_c1";
    o.dedup_ttl_ms = 60000;
    o.keep_completed = true;
    ASSERT_EQ(q.Enqueue(o, 2000, lim).err, QErr::kOk);
    ASSERT_EQ(q.Cancel("x_c1", false, 2000, lim).err, QErr::kOk);

    EnqueueOpts retry;
    retry.dedup_key = "dk_c1";
    auto r_before = q.Enqueue(retry, 2499, lim);
    EXPECT_TRUE(r_before.is_duplicate);
    EXPECT_EQ(r_before.state, JobState::kCancelled);

    auto tr = q.Tick(2500, 10, lim);
    EXPECT_EQ(tr.terminals_evicted, 1u);
    EXPECT_FALSE(q.GetJob("x_c1", nullptr));

    auto r_after = q.Enqueue(retry, 2501, lim);
    EXPECT_TRUE(r_after.is_duplicate);
    EXPECT_EQ(r_after.job_id, "x_c1");
    EXPECT_EQ(r_after.state, JobState::kCancelled);
  }

  // 3) NACK DEAD + DLQ.PURGE -> before and after purge
  {
    EnqueueOpts o;
    o.job_id = "x_dead";
    o.dedup_key = "dk_dead";
    o.dedup_ttl_ms = 60000;
    o.max_attempts = 1;
    ASSERT_EQ(q.Enqueue(o, 3000, lim).err, QErr::kOk);
    auto dq = q.Dequeue(1, "w", 0, 3000, lim);
    ASSERT_EQ(dq.size(), 1u);
    ASSERT_EQ(q.Nack("x_dead", dq[0].lease_id, true, "err", -1, true, 3010, lim).err, QErr::kOk);

    EnqueueOpts retry;
    retry.dedup_key = "dk_dead";
    auto r_before = q.Enqueue(retry, 3020, lim);
    EXPECT_TRUE(r_before.is_duplicate);
    EXPECT_EQ(r_before.state, JobState::kDead);

    EXPECT_EQ(q.DlqPurge(1), 1u);
    EXPECT_FALSE(q.GetJob("x_dead", nullptr));

    auto r_after = q.Enqueue(retry, 3030, lim);
    EXPECT_TRUE(r_after.is_duplicate);
    EXPECT_EQ(r_after.job_id, "x_dead");
    EXPECT_EQ(r_after.state, JobState::kDead);
  }

  // 4) Normal ACK with KEEP_COMPLETED=0 -> returns COMPLETED
  {
    EnqueueOpts o;
    o.job_id = "x_ok";
    o.dedup_key = "dk_ok";
    o.dedup_ttl_ms = 60000;
    o.keep_completed = false;
    ASSERT_EQ(q.Enqueue(o, 4000, lim).err, QErr::kOk);
    auto dq = q.Dequeue(1, "w", 0, 4000, lim);
    ASSERT_EQ(dq.size(), 1u);
    ASSERT_EQ(q.Ack("x_ok", dq[0].lease_id, true, "", 4010, lim).err, QErr::kOk);

    EnqueueOpts retry;
    retry.dedup_key = "dk_ok";
    auto r = q.Enqueue(retry, 4020, lim);
    EXPECT_TRUE(r.is_duplicate);
    EXPECT_EQ(r.job_id, "x_ok");
    EXPECT_EQ(r.state, JobState::kCompleted);
  }
}

TEST(QueueEngineTest, TickSharesBudgetAcrossTransitionsTerminalsAndDedup) {
  QueueLimits lim = DefaultLimits();
  lim.completed_ttl_ms = 100;

  // Case A: Expired terminals + expired dedups share budget strictly (never 2x budget)
  {
    QueueEngine q;
    for (int i = 0; i < 20; ++i) {
      EnqueueOpts o;
      o.job_id = "c_" + std::to_string(i);
      o.dedup_key = "dk_" + std::to_string(i);
      o.dedup_ttl_ms = 100;
      o.keep_completed = true;
      ASSERT_EQ(q.Enqueue(o, 1000, lim).err, QErr::kOk);
      ASSERT_EQ(q.Cancel(o.job_id, false, 1000, lim).err, QErr::kOk);
    }

    auto tr = q.Tick(1100, 8, lim);
    EXPECT_EQ(tr.TotalWork(), 8u);
    EXPECT_EQ(tr.terminals_evicted, 4u);
    EXPECT_EQ(tr.dedups_expired, 4u);

    // At LIMIT 1, terminal eviction and dedup expiry strictly alternate (zero starvation)
    auto s1 = q.Tick(1100, 1, lim);
    auto s2 = q.Tick(1100, 1, lim);
    EXPECT_EQ(s1.TotalWork(), 1u);
    EXPECT_EQ(s2.TotalWork(), 1u);
    EXPECT_EQ(s1.terminals_evicted + s2.terminals_evicted, 1u);
    EXPECT_EQ(s1.dedups_expired + s2.dedups_expired, 1u);
  }

  // Case B: Transitions + expired terminals + expired dedups all make progress within shared budget
  {
    QueueEngine q;
    for (int i = 0; i < 20; ++i) {
      EnqueueOpts c;
      c.job_id = "tc_" + std::to_string(i);
      c.dedup_key = "tdk_" + std::to_string(i);
      c.dedup_ttl_ms = 100;
      c.keep_completed = true;
      ASSERT_EQ(q.Enqueue(c, 1000, lim).err, QErr::kOk);
      ASSERT_EQ(q.Cancel(c.job_id, false, 1000, lim).err, QErr::kOk);

      EnqueueOpts d;
      d.job_id = "del_" + std::to_string(i);
      d.delay_ms = 100;
      ASSERT_EQ(q.Enqueue(d, 1000, lim).err, QErr::kOk);
    }

    auto tr = q.Tick(1100, 16, lim);
    EXPECT_EQ(tr.TotalWork(), 16u);
    EXPECT_GT(tr.delayed_promoted, 0u);
    EXPECT_GT(tr.terminals_evicted, 0u);
    EXPECT_GT(tr.dedups_expired, 0u);
  }
}

TEST(QueueEngineTest, TickSkipsAnOlderDeliveryWithTheSameSlotAndDeadline) {
  const auto lim = DefaultLimits();
  for (bool inspect_wake : {false, true}) {
    QueueEngine q;
    for (auto id : {"first", "retry", "third"}) {
      EnqueueOpts job;
      job.job_id = id;
      ASSERT_EQ(q.Enqueue(job, 1000, lim).err, QErr::kOk);
    }
    const auto batch = q.Dequeue(3, "w", 100, 1000, lim);
    ASSERT_EQ(batch.size(), 3u);
    ASSERT_EQ(q.Nack("retry", batch[1].lease_id, true, "", 0, false, 1001, lim).err, QErr::kOk);
    const auto retry = q.Dequeue(1, "w", 99, 1001, lim);
    ASSERT_EQ(retry.size(), 1u);
    ASSERT_EQ(retry[0].lease_expire_at_ms, 1100);

    // The old delivery still sorts before "third". Only the new lease is live.
    ASSERT_EQ(q.Tick(1100, 1, lim).leases_requeued_ready, 1u);
    if (inspect_wake) {
      EXPECT_EQ(q.NextWakeMs(), 1100);
      EXPECT_EQ(q.LeaseHeapSize(), 2u);
    }
    ASSERT_EQ(q.Tick(1100, 1, lim).leases_requeued_ready, 1u);
    JobSnapshot job;
    ASSERT_TRUE(q.GetJob("retry", &job));
    EXPECT_EQ(job.state, JobState::kActive);
    EXPECT_EQ(job.lease_id, retry[0].lease_id);
  }
}

TEST(QueueEngineTest, TickReturnsUnusedTransitionAndCleanupShares) {
  for (bool fewer_terminals : {false, true}) {
    auto lim = DefaultLimits();
    lim.completed_ttl_ms = 100;
    QueueEngine q;
    for (int i = 0; i < 8; ++i) {
      EnqueueOpts job;
      job.job_id = "job" + std::to_string(i);
      job.keep_completed = !fewer_terminals || i < 2;
      if (fewer_terminals || i < 2) {
        job.dedup_key = job.job_id;
        job.dedup_ttl_ms = 100;
      }
      ASSERT_EQ(q.Enqueue(job, 1000, lim).err, QErr::kOk);
      ASSERT_EQ(q.Cancel(job.job_id, false, 1000, lim).err, QErr::kOk);
    }
    EnqueueOpts delay;
    delay.delay_ms = 100;
    ASSERT_EQ(q.Enqueue(delay, 1000, lim).err, QErr::kOk);
    EXPECT_EQ(q.Tick(1099, 8, lim).TotalWork(), 0u);
    // Reserve two for cleanup, promote one job, then spend the remaining five on cleanup.
    const auto result = q.Tick(1100, 8, lim);
    EXPECT_EQ(result.TotalWork(), 8u);
    EXPECT_EQ(result.TotalTransitions(), 1u);
    EXPECT_EQ(result.terminals_evicted, fewer_terminals ? 2u : 5u);
    EXPECT_EQ(result.dedups_expired, fewer_terminals ? 5u : 2u);
    EXPECT_EQ(q.TickRrPhase(), 2u);
  }
}

TEST(QueueEngineTest, TickCompletesAnOversizedFailureGroupBeforeStopping) {
  auto lim = DefaultLimits();
  lim.completed_ttl_ms = 100;
  QueueEngine q;
  for (auto id : {"parent", "other"}) {
    EnqueueOpts job;
    job.job_id = id;
    job.max_attempts = 1;
    ASSERT_EQ(q.Enqueue(job, 1000, lim).err, QErr::kOk);
  }
  ASSERT_EQ(q.Dequeue(2, "w", 100, 1000, lim).size(), 2u);
  for (auto id : {"fail", "ready", "delayed"}) {
    EnqueueOpts child;
    child.job_id = id;
    child.depends_on = {"parent"};
    if (child.job_id != "fail") child.on_dep_fail = OnDepFail::kIgnore;
    if (child.job_id == "delayed") child.delay_ms = 25;
    ASSERT_EQ(q.Enqueue(child, 1000, lim).err, QErr::kOk);
  }
  EnqueueOpts terminal;
  terminal.job_id = "terminal";
  terminal.dedup_key = "token";
  terminal.dedup_ttl_ms = 100;
  ASSERT_EQ(q.Enqueue(terminal, 1000, lim).err, QErr::kOk);
  ASSERT_EQ(q.Cancel(terminal.job_id, false, 1000, lim).err, QErr::kOk);

  // One eviction leaves only two units, but all three children must transition with their parent.
  const auto result = q.Tick(1100, 3, lim);
  EXPECT_EQ(result.terminals_evicted, 1u);
  EXPECT_EQ(result.leases_dead_lettered, 1u);
  EXPECT_EQ(result.cascaded_dead, 1u);
  EXPECT_EQ(result.unblocked_ready, 1u);
  EXPECT_EQ(result.unblocked_delayed, 1u);
  EXPECT_EQ(result.TotalTransitions(), 4u);
  EXPECT_EQ(result.TotalWork(), 5u);
  EXPECT_EQ(q.Counts().active, 1u);
  EXPECT_EQ(q.GetInfo().dedup_entries, 1u);
  EXPECT_EQ(q.Tick(1100, 1, lim).dedups_expired, 1u);
  EXPECT_EQ(q.Tick(1100, 1, lim).leases_dead_lettered, 1u);
  EXPECT_EQ(q.NextWakeMs(), 1125);
}

TEST(QueueEngineTest, TickChargesDagCascadeTransitionsAgainstBudget) {
  QueueLimits lim = DefaultLimits();
  for (uint32_t children_per_parent : {0u, 1u, 3u}) {
    QueueEngine q;
    constexpr int64_t kT = 10000;
    for (uint32_t p = 0; p < 256; ++p) {
      EnqueueOpts po;
      po.job_id = "p_" + std::to_string(p);
      po.max_attempts = 1;
      po.lease_ttl_ms = 100;
      ASSERT_EQ(q.Enqueue(po, kT, lim).err, QErr::kOk);
    }
    auto dq = q.Dequeue(256, "w", 100, kT, lim);
    ASSERT_EQ(dq.size(), 256u);

    for (uint32_t p = 0; p < 256; ++p) {
      std::string pid = "p_" + std::to_string(p);
      for (uint32_t c = 0; c < children_per_parent; ++c) {
        EnqueueOpts co;
        co.job_id = "c_" + std::to_string(p) + "_" + std::to_string(c);
        co.depends_on = {pid};
        co.on_dep_fail = OnDepFail::kFail;
        ASSERT_EQ(q.Enqueue(co, kT, lim).err, QErr::kOk);
      }
    }

    auto tr = q.Tick(kT + 100, 256, lim);
    uint32_t expected_groups = 256u / (1u + children_per_parent);
    EXPECT_EQ(tr.TotalTransitions(), 256u);
    EXPECT_EQ(tr.TotalWork(), 256u);
    EXPECT_EQ(tr.leases_dead_lettered, expected_groups);
    EXPECT_EQ(tr.cascaded_dead, expected_groups * children_per_parent);
    EXPECT_EQ(q.Counts().dead, 256u);
  }
}

TEST(QueueEngineTest, SmallLimitTickCleansExpiredRecordsUnderContinuousDelayBacklog) {
  for (uint32_t limit : {1u, 2u}) {
    QueueEngine q;
    QueueLimits lim = DefaultLimits();
    lim.completed_ttl_ms = 100;
    constexpr int64_t kT = 20000;

    EnqueueOpts c;
    c.job_id = "C";
    c.dedup_key = "dk_C";
    c.dedup_ttl_ms = 100;
    c.keep_completed = true;
    ASSERT_EQ(q.Enqueue(c, kT, lim).err, QErr::kOk);
    ASSERT_EQ(q.Cancel("C", false, kT, lim).err, QErr::kOk);

    for (int i = 0; i < 256; ++i) {
      EnqueueOpts d;
      d.job_id = "del_" + std::to_string(i);
      d.delay_ms = 101;
      ASSERT_EQ(q.Enqueue(d, kT, lim).err, QErr::kOk);
    }

    uint32_t total_promoted = 0, total_evicted = 0, total_dedup_exp = 0;
    for (int step = 0; step < 10; ++step) {
      auto tr = q.Tick(kT + 101, limit, lim);
      EXPECT_LE(tr.TotalWork(), limit);
      total_promoted += tr.delayed_promoted;
      total_evicted += tr.terminals_evicted;
      total_dedup_exp += tr.dedups_expired;
    }

    // Both expired records cleaned while >230 delayed jobs remain backlogged
    EXPECT_EQ(total_evicted, 1u);
    EXPECT_EQ(total_dedup_exp, 1u);
    EXPECT_GT(total_promoted, 0u);
    EXPECT_GT(q.Counts().delayed, 230u);
    EXPECT_EQ(q.Counts().cancelled, 0u);
    EXPECT_EQ(q.GetInfo().dedup_entries, 0u);

    // Job ID "C" is now immediately reusable
    EnqueueOpts reuse;
    reuse.job_id = "C";
    reuse.payload = "reused";
    EXPECT_EQ(q.Enqueue(reuse, kT + 101, lim).err, QErr::kOk);
  }
}

TEST(QueueEngineTest, OddCleanupBudgetWithContinuousDedupWritesDoesNotStarveTerminal) {
  for (bool with_transitions : {false, true}) {
    QueueEngine q;
    QueueLimits lim = DefaultLimits();
    lim.completed_ttl_ms = 100;
    constexpr int64_t kT = 30000;
    const uint32_t tick_limit = with_transitions ? 3u : 1u;

    // Create cancelled terminal C (keep=1) and READY job L with lifecycle dedup (pins old parity odd)
    EnqueueOpts c;
    c.job_id = "C";
    c.keep_completed = true;
    ASSERT_EQ(q.Enqueue(c, kT, lim).err, QErr::kOk);
    ASSERT_EQ(q.Cancel("C", false, kT, lim).err, QErr::kOk);

    EnqueueOpts l;
    l.job_id = "L";
    l.dedup_key = "life_L";
    l.dedup_ttl_ms = 0;
    ASSERT_EQ(q.Enqueue(l, kT, lim).err, QErr::kOk);

    // Continuously inject a short-lived TTL dedup record every round (and 2 delayed jobs in with_transitions mode)
    bool c_reused = false;
    for (int i = 0; i < 6; ++i) {
      int64_t t = kT + 100 * i;
      EnqueueOpts x;
      x.job_id = "X_" + std::to_string(i);
      x.dedup_key = "fresh";
      x.dedup_ttl_ms = 50;
      x.keep_completed = false;
      ASSERT_EQ(q.Enqueue(x, t, lim).err, QErr::kOk);
      ASSERT_EQ(q.Cancel(x.job_id, false, t, lim).err, QErr::kOk);

      if (with_transitions) {
        for (int d = 0; d < 2; ++d) {
          EnqueueOpts dj;
          dj.job_id = "D_" + std::to_string(i) + "_" + std::to_string(d);
          dj.delay_ms = 50;
          ASSERT_EQ(q.Enqueue(dj, t, lim).err, QErr::kOk);
        }
      }

      auto tr = q.Tick(t + 100, tick_limit, lim);
      EXPECT_LE(tr.TotalWork(), tick_limit);

      if (!c_reused && q.Counts().cancelled == 0) {
        EnqueueOpts reuse;
        reuse.job_id = "C";
        reuse.payload = "reused";
        EXPECT_EQ(q.Enqueue(reuse, t + 100, lim).err, QErr::kOk);
        c_reused = true;
      }
    }
    EXPECT_TRUE(c_reused);
  }
}

TEST(QueueEngineTest, MemoryUsageAccountsForTtlDedupKeyAndJobIdDynamicStrings) {
  QueueLimits lim = DefaultLimits();

  auto measure_dedup_mem = [&](size_t dedup_key_len, size_t job_id_len) -> size_t {
    QueueEngine q;
    std::string jid(job_id_len, 'j');
    for (int i = 0; i < 50; ++i) {
      std::string prefix = "k" + std::to_string(i) + "_";
      std::string dk = prefix;
      if (dk.size() < dedup_key_len) dk.append(dedup_key_len - dk.size(), 'd');

      EnqueueOpts o;
      o.job_id = jid;
      o.payload = "p";
      o.dedup_key = dk;
      o.dedup_ttl_ms = 60000;
      o.keep_completed = false;
      EXPECT_EQ(q.Enqueue(o, 1000 + i, lim).err, QErr::kOk);
      EXPECT_EQ(q.Cancel(jid, false, 1000 + i, lim).err, QErr::kOk);
    }
    EXPECT_EQ(q.TotalJobs(), 0u);
    EXPECT_EQ(q.GetInfo().dedup_entries, 50u);
    return q.MemoryUsage();
  };

  // Fixed record count (50) and short job ID (1 B): increasing dedup key length MUST increase MemoryUsage
  size_t mem_dk8 = measure_dedup_mem(8, 1);
  size_t mem_dk128 = measure_dedup_mem(128, 1);
  size_t mem_dk1024 = measure_dedup_mem(1024, 1);
  EXPECT_GT(mem_dk128, mem_dk8);
  EXPECT_GT(mem_dk1024, mem_dk128);
  // Both dedup_map_ key and dedup_heap_ key hold ~50 * 1024 bytes each (>= 90 KB delta over 8 B keys)
  EXPECT_GT(mem_dk1024 - mem_dk8, 90000u);

  // Fixed record count (50) and short dedup key (8 B): increasing job ID length MUST increase MemoryUsage
  size_t mem_id1024 = measure_dedup_mem(8, 1024);
  EXPECT_GT(mem_id1024, mem_dk8);
  // DedupRecord::job_id holds ~50 * 1024 bytes (>= 45 KB delta over 1 B job ID)
  EXPECT_GT(mem_id1024 - mem_dk8, 45000u);
}

TEST(QueueEngineTest, LargeQueueReleasesSlotsOnlyAfterLastJobAndDedupRecord) {
  const QueueLimits lim = DefaultLimits();
  for (bool with_ttl : {false, true}) {
    SCOPED_TRACE(with_ttl);
    QueueEngine q;
    EnqueueOpts o;
    o.payload = "x";
    o.keep_completed = false;
    for (int i = 0; i < 1025; ++i) {
      o.job_id = std::to_string(i);
      if (with_ttl && i == 1024) {
        o.dedup_key = "ttl";
        o.dedup_ttl_ms = 500;
      }
      ASSERT_EQ(q.Enqueue(o, 1000, lim).err, QErr::kOk);
    }
    const size_t peak = q.SlotCapacity();
    ASSERT_GT(peak, 1024u);
    auto first = q.Dequeue(1, "worker", 5000, 1010, lim);
    ASSERT_EQ(first.size(), 1u);
    const auto lease = first[0].lease_id;
    for (int i = 1; i < 1025; ++i) {
      ASSERT_EQ(q.Cancel(std::to_string(i), false, 1020, lim).err, QErr::kOk);
    }
    EXPECT_EQ(q.SlotCapacity(), peak);
    EXPECT_GE(q.FreeSlotCapacity(), 1024u);
    ASSERT_EQ(q.Ack("0", lease, true, "", 1030, lim).err, QErr::kOk);
    ASSERT_EQ(q.TotalJobs(), 0u);
    if (with_ttl) {
      EXPECT_EQ(q.GetInfo().dedup_entries, 1u);
      EXPECT_EQ(q.SlotCapacity(), peak);
      q.Tick(1600, 256, lim);
    }
    EXPECT_EQ(q.GetInfo().dedup_entries, 0u);
    EXPECT_EQ(q.SlotCapacity(), 0u);
    EXPECT_EQ(q.FreeSlotCapacity(), 0u);

    o.job_id = "0";
    o.dedup_key.clear();
    o.dedup_ttl_ms = 0;
    ASSERT_EQ(q.Enqueue(o, 1700, lim).err, QErr::kOk);
    auto next = q.Dequeue(1, "worker", 5000, 1710, lim);
    ASSERT_EQ(next.size(), 1u);
    EXPECT_EQ(q.Ack("0", lease, true, "", 1720, lim).err, QErr::kLeaseMismatch);
    EXPECT_EQ(q.Ack("0", next[0].lease_id, true, "", 1730, lim).err, QErr::kOk);
    EXPECT_EQ(q.TotalJobs(), 0u);
    EXPECT_GT(q.SlotCapacity(), 0u);  // Small queues retain reusable slots.
  }
}

TEST(QueueEngineTest, FreeSlotReleasesDynamicBuffersAcrossAllReleasePathsAndReuse) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();
  const std::string big_payload(32768, 'P');
  const std::string big_worker(2048, 'W');
  const std::string big_result(4096, 'R');
  const std::string big_error(4096, 'E');
  const std::string big_id_prefix(1024, 'I');

  // 1) Normal ACK (KEEP_COMPLETED=0) with large payload, ID, worker, result, and TTL dedup
  std::string ack_id = big_id_prefix + "_ack";
  {
    EnqueueOpts o;
    o.job_id = ack_id;
    o.payload = big_payload;
    o.dedup_key = "dk_ack";
    o.dedup_ttl_ms = 60000;
    o.keep_completed = false;
    ASSERT_EQ(q.Enqueue(o, 1000, lim).err, QErr::kOk);
    auto dq = q.Dequeue(1, big_worker, 5000, 1010, lim);
    ASSERT_EQ(dq.size(), 1u);
    uint64_t old_lease = dq[0].lease_id;
    ASSERT_EQ(q.Ack(ack_id, old_lease, true, big_result, 1020, lim).err, QErr::kOk);
    EXPECT_EQ(q.FreeSlotRetainedHeapBytes(), 0u);

    // Reuse slot with same ID and verify old lease cannot affect new job
    EnqueueOpts o2;
    o2.job_id = ack_id;
    o2.payload = "small";
    o2.keep_completed = false;
    ASSERT_EQ(q.Enqueue(o2, 1030, lim).err, QErr::kOk);
    auto dq2 = q.Dequeue(1, "w2", 5000, 1040, lim);
    ASSERT_EQ(dq2.size(), 1u);
    EXPECT_NE(dq2[0].lease_id, old_lease);
    EXPECT_EQ(q.Ack(ack_id, old_lease, true, "", 1050, lim).err, QErr::kLeaseMismatch);
    EXPECT_EQ(q.Ack(ack_id, dq2[0].lease_id, true, "", 1050, lim).err, QErr::kOk);
    EXPECT_EQ(q.FreeSlotRetainedHeapBytes(), 0u);

    // TTL dedup still preserves COMPLETED state
    EnqueueOpts dup;
    dup.dedup_key = "dk_ack";
    auto rdup = q.Enqueue(dup, 1060, lim);
    EXPECT_TRUE(rdup.is_duplicate);
    EXPECT_EQ(rdup.job_id, ack_id);
    EXPECT_EQ(rdup.state, JobState::kCompleted);
  }

  // 2) CANCEL (KEEP_COMPLETED=0) with 256 large jobs
  std::vector<std::string> cancel_ids;
  cancel_ids.reserve(256);
  for (int i = 0; i < 256; ++i) {
    std::string id = big_id_prefix + "_c_" + std::to_string(i);
    cancel_ids.push_back(id);
    EnqueueOpts o;
    o.job_id = id;
    o.payload = big_payload;
    if (i == 0) {
      o.dedup_key = "dk_cancel";
      o.dedup_ttl_ms = 60000;
    }
    o.keep_completed = false;
    ASSERT_EQ(q.Enqueue(o, 2000 + i, lim).err, QErr::kOk);
  }
  for (int i = 0; i < 256; ++i) {
    ASSERT_EQ(q.Cancel(cancel_ids[i], false, 3000 + i, lim).err, QErr::kOk);
  }
  EXPECT_EQ(q.TotalJobs(), 0u);
  EXPECT_EQ(q.FreeSlotRetainedHeapBytes(), 0u);

  // 3) NACK DEAD + DLQ.PURGE with large payload, ID, worker, error, and TTL dedup
  std::string dead_id = big_id_prefix + "_dead";
  {
    EnqueueOpts o;
    o.job_id = dead_id;
    o.payload = big_payload;
    o.max_attempts = 1;
    o.dedup_key = "dk_dead";
    o.dedup_ttl_ms = 60000;
    ASSERT_EQ(q.Enqueue(o, 4000, lim).err, QErr::kOk);
    auto dq = q.Dequeue(1, big_worker, 5000, 4010, lim);
    ASSERT_EQ(dq.size(), 1u);
    uint64_t dead_lease = dq[0].lease_id;
    ASSERT_EQ(q.Nack(dead_id, dead_lease, true, big_error, -1, true, 4020, lim).err, QErr::kOk);
    ASSERT_EQ(q.DlqPurge(1), 1u);
    EXPECT_EQ(q.TotalJobs(), 0u);
    EXPECT_EQ(q.FreeSlotRetainedHeapBytes(), 0u);

    // Reuse slot and verify old lease fails and TTL dedup preserves CANCELLED & DEAD states
    EnqueueOpts r;
    r.job_id = dead_id;
    r.payload = "reused";
    ASSERT_EQ(q.Enqueue(r, 4030, lim).err, QErr::kOk);
    auto dqr = q.Dequeue(1, "w3", 5000, 4040, lim);
    ASSERT_EQ(dqr.size(), 1u);
    EXPECT_EQ(q.Nack(dead_id, dead_lease, true, "stale", -1, false, 4050, lim).err, QErr::kLeaseMismatch);

    EnqueueOpts dup_c, dup_d;
    dup_c.dedup_key = "dk_cancel";
    dup_d.dedup_key = "dk_dead";
    auto rc = q.Enqueue(dup_c, 4060, lim);
    auto rd = q.Enqueue(dup_d, 4060, lim);
    EXPECT_TRUE(rc.is_duplicate);
    EXPECT_EQ(rc.state, JobState::kCancelled);
    EXPECT_TRUE(rd.is_duplicate);
    EXPECT_EQ(rd.state, JobState::kDead);
  }
}

TEST(QueueEngineTest, ColdSplitJobExtraLazyAllocationAndTypedErrors) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  // Standard READY and DELAYED jobs must NOT allocate JobExtra.
  EnqueueOpts ready_o;
  ready_o.job_id = "r1";
  ready_o.payload = "simple_payload";
  ASSERT_EQ(q.Enqueue(ready_o, 1000, lim).err, QErr::kOk);

  EnqueueOpts delayed_o;
  delayed_o.job_id = "d1";
  delayed_o.payload = "delayed_payload";
  delayed_o.delay_ms = 5000;
  ASSERT_EQ(q.Enqueue(delayed_o, 1000, lim).err, QErr::kOk);

  q.ForEachOccupiedJob([](const JobRecord& j) { EXPECT_EQ(j.extra, nullptr); });

  // Self-dependency returns QErr::kDepCycle.
  EnqueueOpts self_dep;
  self_dep.job_id = "cyc";
  self_dep.depends_on = {"cyc"};
  EXPECT_EQ(q.Enqueue(self_dep, 1000, lim).err, QErr::kDepCycle);

  // Verify typed error prefixes.
  EXPECT_STREQ(QErrMessage(QErr::kJobNotFound), "QNOTFOUND job not found");
  EXPECT_STREQ(QErrMessage(QErr::kJobExists), "QEXISTS job id already exists");
  EXPECT_STREQ(QErrMessage(QErr::kInvalidState), "QBADSTATE invalid job state for operation");
  EXPECT_STREQ(QErrMessage(QErr::kLeaseMismatch), "QLEASEMISMATCH lease id mismatch");
  EXPECT_STREQ(QErrMessage(QErr::kLeaseExpired), "QLEASEEXPIRED lease expired");
  EXPECT_STREQ(QErrMessage(QErr::kMaxJobsExceeded), "QMAXJOBS max jobs per key reached");
  EXPECT_STREQ(QErrMessage(QErr::kDepNotFound), "QDEPNOTFOUND dependency job not found");
  EXPECT_STREQ(QErrMessage(QErr::kDepCycle), "QDEPCYCLE dependency cycle detected");
}

TEST(QueueEngineTest, InlineWorkerIdAvoidsJobExtraOnDequeueAndCompactStringIsExact) {
  QueueEngine q;
  QueueLimits lim = DefaultLimits();

  // Enqueue with 71-byte payload (>15B SSO) and short id (<=15B SSO).
  const std::string payload(71, 'x');
  for (int i = 0; i < 32; ++i) {
    EnqueueOpts o;
    o.job_id = "job_" + std::to_string(i);
    o.payload = payload;
    o.keep_completed = false;
    ASSERT_EQ(q.Enqueue(o, 1000, lim).err, QErr::kOk);
  }

  // Dequeue with both SSO worker_id and heap worker_id: neither allocates JobExtra.
  auto d1 = q.Dequeue(16, "worker-01", 30000, 1000, lim);
  ASSERT_EQ(d1.size(), 16u);
  auto d2 = q.Dequeue(16, "very-long-worker-identifier-exceeding-sso", 30000, 1000, lim);
  ASSERT_EQ(d2.size(), 16u);

  q.ForEachOccupiedJob([](const JobRecord& j) {
    EXPECT_EQ(j.extra, nullptr);
    EXPECT_EQ(j.job_id.HeapBytes(), 0u);
    EXPECT_GE(j.payload.HeapBytes(), 71u);
    EXPECT_LE(j.payload.HeapBytes(), 96u);  // Exact-size allocation (no 2x geometric growth to 128B)
  });

  JobSnapshot snap;
  ASSERT_TRUE(q.GetJob(d1[0].job_id, &snap));
  EXPECT_EQ(snap.worker_id, "worker-01");
  ASSERT_TRUE(q.GetJob(d2[0].job_id, &snap));
  EXPECT_EQ(snap.worker_id, "very-long-worker-identifier-exceeding-sso");

  // Ack clears worker_id and frees slot cleanly.
  for (const auto& j : d1) ASSERT_EQ(q.Ack(j.job_id, j.lease_id, true, "", 1010, lim).err, QErr::kOk);
  for (const auto& j : d2) ASSERT_EQ(q.Ack(j.job_id, j.lease_id, true, "", 1010, lim).err, QErr::kOk);
  EXPECT_EQ(q.TotalJobs(), 0u);
  EXPECT_EQ(q.FreeSlotRetainedHeapBytes(), 0u);
}

TEST(QueueEngineTest, CompactRmStringSelfAliasingAndSubstrings) {
  // 1) SSO self-assign and SSO -> SSO substring
  CompactRmString sso("hello_world");
  sso.assign(sso.View());
  EXPECT_EQ(sso.View(), "hello_world");
  sso.assign(sso.View().substr(2, 5));
  EXPECT_EQ(sso.View(), "llo_w");
  sso.assign(sso.View().substr(0, 0));
  EXPECT_TRUE(sso.empty());

  // 2) Heap self-assign (same length)
  const std::string long_val = "0123456789abcdef_heap_payload_xyz";
  CompactRmString heap(long_val);
  EXPECT_GT(heap.HeapBytes(), 0u);
  heap.assign(heap.View());
  EXPECT_EQ(heap.View(), long_val);

  // 3) Heap -> shorter heap substring
  heap.assign(heap.View().substr(4, 20));
  EXPECT_EQ(heap.View(), long_val.substr(4, 20));
  EXPECT_GT(heap.HeapBytes(), 0u);

  // 4) Heap -> SSO substring (must read slice before freeing heap buffer)
  heap.assign(heap.View().substr(2, 7));
  EXPECT_EQ(heap.View(), long_val.substr(6, 7));
  EXPECT_EQ(heap.HeapBytes(), 0u);

  // 5) Heap -> empty substring
  heap.assign(long_val);
  EXPECT_GT(heap.HeapBytes(), 0u);
  heap.assign(heap.View().substr(5, 0));
  EXPECT_TRUE(heap.empty());
  EXPECT_EQ(heap.HeapBytes(), 0u);
}

}  // namespace
}  // namespace gemini_queue
