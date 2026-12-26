#include "q_engine.h"

#include <gtest/gtest.h>

#include <random>
#include <string>
#include <vector>

namespace gemini_queue {
namespace {

void VerifyInvariants(const QueueEngine& q) {
  uint32_t pending = 0, delayed = 0, ready = 0, active = 0, completed = 0, dead = 0, cancelled = 0;
  q.ForEachOccupiedJob([&](const JobRecord& j) {
    switch (j.state) {
      case JobState::kPending:
        pending++;
        EXPECT_GT(j.PendingDeps(), 0u);
        break;
      case JobState::kDelayed:
        delayed++;
        break;
      case JobState::kReady:
        ready++;
        break;
      case JobState::kActive:
        active++;
        EXPECT_GT(j.lease_id, 0u);
        break;
      case JobState::kCompleted:
        completed++;
        break;
      case JobState::kDead:
        dead++;
        break;
      case JobState::kCancelled:
        cancelled++;
        break;
    }
  });
  const auto& c = q.Counts();
  EXPECT_EQ(c.pending, pending);
  EXPECT_EQ(c.delayed, delayed);
  EXPECT_EQ(c.ready, ready);
  EXPECT_EQ(c.active, active);
  EXPECT_EQ(c.completed, completed);
  EXPECT_EQ(c.dead, dead);
  EXPECT_EQ(c.cancelled, cancelled);
}

TEST(QueueFuzzTest, RandomizedOperationsPreserveInvariants) {
  std::mt19937_64 rng(0x51a0e991ULL);
  QueueEngine q;
  QueueLimits lim;
  lim.max_jobs = 500;
  lim.default_lease_ttl_ms = 200;
  lim.completed_ttl_ms = 1000;
  lim.max_completed = 64;

  int64_t now = 10000;
  std::vector<std::string> known_ids;
  std::vector<std::pair<std::string, uint64_t>> active_leases;

  for (int step = 0; step < 5000; ++step) {
    now += static_cast<int64_t>(rng() % 50);
    int op = static_cast<int>(rng() % 100);

    if (op < 35) {
      EnqueueOpts o;
      o.payload = "payload_" + std::to_string(step);
      o.priority = static_cast<int32_t>(rng() % 10) - 5;
      o.delay_ms = (rng() % 3 == 0) ? static_cast<int64_t>(rng() % 300) : 0;
      o.max_attempts = static_cast<uint32_t>(1 + (rng() % 3));
      o.backoff_type = static_cast<BackoffType>(rng() % 3);
      o.backoff_base_ms = 50;
      o.backoff_max_ms = 400;
      o.lease_ttl_ms = 100 + static_cast<int64_t>(rng() % 300);
      if (rng() % 5 == 0) {
        o.dedup_key = "dk_" + std::to_string(rng() % 40);
        o.dedup_ttl_ms = (rng() % 2 == 0) ? 0 : 250;
      }
      if (!known_ids.empty() && rng() % 4 == 0) {
        size_t dep_cnt = 1 + (rng() % 2);
        for (size_t d = 0; d < dep_cnt; ++d) {
          o.depends_on.push_back(known_ids[rng() % known_ids.size()]);
        }
        o.on_dep_fail = (rng() % 3 == 0) ? OnDepFail::kIgnore : OnDepFail::kFail;
      }
      auto r = q.Enqueue(o, now, lim);
      if (r.err == QErr::kOk && !r.is_duplicate) {
        known_ids.push_back(r.job_id);
        if (known_ids.size() > 200) known_ids.erase(known_ids.begin());
      }
    } else if (op < 55) {
      auto jobs = q.Dequeue(1 + static_cast<uint32_t>(rng() % 3), "w", 0, now, lim);
      for (const auto& j : jobs) {
        active_leases.emplace_back(j.job_id, j.lease_id);
      }
    } else if (op < 70 && !active_leases.empty()) {
      size_t idx = rng() % active_leases.size();
      auto [jid, lid] = active_leases[idx];
      active_leases.erase(active_leases.begin() + static_cast<ptrdiff_t>(idx));
      if (rng() % 3 != 0) {
        q.Ack(jid, lid, true, "ok", now, lim);
      } else {
        q.Nack(jid, lid, true, "err", (rng() % 2 == 0) ? -1 : 100, (rng() % 5 == 0), now, lim);
      }
    } else if (op < 78 && !active_leases.empty()) {
      size_t idx = rng() % active_leases.size();
      int64_t new_exp = 0;
      q.Renew(active_leases[idx].first, active_leases[idx].second, 250, now, lim, &new_exp);
    } else if (op < 84 && !known_ids.empty()) {
      const auto& id = known_ids[rng() % known_ids.size()];
      q.Cancel(id, (rng() % 2 == 0), now, lim);
    } else if (op < 92) {
      q.Tick(now, 32, lim);
    } else if (op < 96) {
      bool ready = false;
      q.DlqReplayCount(2, (rng() % 2 == 0) ? 0 : 100, now, &ready);
    } else if (op < 98) {
      q.DlqPurge(2);
    } else {
      if (q.IsPaused()) {
        q.Resume();
      } else {
        q.Pause();
      }
    }

    if (step % 250 == 0) {
      VerifyInvariants(q);
    }
  }
  VerifyInvariants(q);
}

}  // namespace
}  // namespace gemini_queue
