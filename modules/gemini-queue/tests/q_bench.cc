#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include "q_engine.h"

using namespace gemini_queue;

namespace {

bool BenchmarkDagAck(uint32_t parents, uint32_t children) {
  using Clock = std::chrono::steady_clock;
  std::array<double, 3> samples{};
  for (auto& elapsed : samples) {
    QueueEngine q;
    QueueLimits limits;
    limits.max_jobs = parents + children;
    EnqueueOpts parent, child;
    parent.keep_completed = false;
    child.depends_on.reserve(parents);
    for (uint32_t i = 0; i < parents; ++i) {
      auto r = q.Enqueue(parent, 1000, limits);
      if (r.err != QErr::kOk) return false;
      child.depends_on.push_back(r.job_id);
    }
    for (uint32_t i = 0; i < children; ++i) {
      if (q.Enqueue(child, 1000, limits).err != QErr::kOk) return false;
    }
    auto active = q.Dequeue(parents, "worker", 0, 1000, limits);
    if (active.size() != parents || q.Counts().pending != children) return false;
    auto start = Clock::now();
    for (const auto& job : active) {
      if (q.Ack(job.job_id, job.lease_id, true, "", 1001, limits).err != QErr::kOk) return false;
    }
    elapsed = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
    if (q.ReadyCount() != children || q.TotalJobs() != children) return false;
  }
  std::sort(samples.begin(), samples.end());
  std::printf("DAG %u->%u ACK median: %.3f ms", parents, children, samples[1] / 1e6);
  if (children) std::printf(" (%.1f ns/edge)", samples[1] / (parents * children));
  std::puts("");
  return true;
}

}  // namespace

int main() {
  using Clock = std::chrono::steady_clock;

  // 1. Steady-state ENQUEUE + DEQUEUE + ACK lifecycle (keep_completed=false)
  {
    QueueEngine q;
    QueueLimits lim;
    lim.max_completed = 0;
    lim.completed_ttl_ms = 0;

    constexpr int kIters = 200000;
    EnqueueOpts opts;
    opts.payload = "{\"task\":\"embed\",\"doc_id\":42}";
    opts.priority = 5;
    opts.keep_completed = false;

    auto t0 = Clock::now();
    for (int i = 0; i < kIters; ++i) {
      int64_t now = 10000 + i;
      auto er = q.Enqueue(opts, now, lim);
      auto dq = q.Dequeue(1, "w1", 0, now, lim);
      if (!dq.empty()) {
        q.Ack(er.job_id, dq[0].lease_id, true, "", now, lim);
      }
    }
    auto t1 = Clock::now();
    double sec = std::chrono::duration<double>(t1 - t0).count();
    std::printf("ENQUEUE+DEQUEUE+ACK lifecycle: %.2f M cycles/sec (%.1f ns/cycle), idle mem=%zu B\n",
                (kIters / 1e6) / sec, (sec * 1e9) / kIters, q.MemoryUsage());
  }

  // 2. Priority queue batch fill + drain (50k jobs)
  {
    QueueEngine q;
    QueueLimits lim;
    lim.max_jobs = 100000;
    constexpr int kJobs = 50000;

    auto t0 = Clock::now();
    for (int i = 0; i < kJobs; ++i) {
      EnqueueOpts opts;
      opts.payload = "job_payload_data_1234567890";
      opts.priority = (i * 2654435761u) & 0xFF;
      q.Enqueue(opts, 10000, lim);
    }
    size_t mem_full = q.MemoryUsage();
    auto t1 = Clock::now();
    int drained = 0;
    while (true) {
      auto dq = q.Dequeue(32, "w1", 0, 10000, lim);
      if (dq.empty()) break;
      drained += static_cast<int>(dq.size());
    }
    auto t2 = Clock::now();
    double fill_sec = std::chrono::duration<double>(t1 - t0).count();
    double drain_sec = std::chrono::duration<double>(t2 - t1).count();
    std::printf("50k Priority Fill: %.2f M ops/sec (%.1f B/job) | Batch-32 Dequeue (%d): %.2f M ops/sec\n",
                (kJobs / 1e6) / fill_sec, static_cast<double>(mem_full) / kJobs, drained, (kJobs / 1e6) / drain_sec);
  }

  // 3. DAG 1->10 fanout workflows (5,000 DAGs = 55,000 jobs)
  {
    QueueEngine q;
    QueueLimits lim;
    lim.max_jobs = 100000;
    lim.max_completed = 200;
    constexpr int kDags = 5000;
    constexpr int kFanout = 10;

    auto t0 = Clock::now();
    for (int d = 0; d < kDags; ++d) {
      int64_t now = 10000 + d;
      EnqueueOpts root;
      root.payload = "plan";
      auto rr = q.Enqueue(root, now, lim);
      for (int c = 0; c < kFanout; ++c) {
        EnqueueOpts child;
        child.payload = "step";
        child.depends_on = {rr.job_id};
        child.keep_completed = false;
        q.Enqueue(child, now, lim);
      }
      auto dq_root = q.Dequeue(1, "agent", 0, now, lim);
      q.Ack(dq_root[0].job_id, dq_root[0].lease_id, true, "plan_ok", now, lim);
      auto dq_children = q.Dequeue(kFanout, "agent", 0, now, lim);
      for (const auto& cj : dq_children) {
        q.Ack(cj.job_id, cj.lease_id, true, "", now, lim);
      }
    }
    auto t1 = Clock::now();
    double sec = std::chrono::duration<double>(t1 - t0).count();
    double total_jobs = static_cast<double>(kDags) * (1 + kFanout);
    std::printf("DAG 1->10 fanout (5k workflows, 55k jobs): %.1f k workflows/sec (%.2f M jobs/sec)\n",
                (kDags / 1e3) / sec, (total_jobs / 1e6) / sec);
  }

  // Only time ACK. Compare the no-edge baseline, high fan-in and high fan-out.
  for (uint32_t n : {4000u, 8000u, 16000u}) {
    if (!BenchmarkDagAck(n, 0) || !BenchmarkDagAck(n, 1) || !BenchmarkDagAck(1, n)) {
      std::fprintf(stderr, "Unexpected queue state in DAG ACK benchmark (n=%u)\n", n);
      return 1;
    }
  }
  return 0;
}
