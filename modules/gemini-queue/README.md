# gemini-queue

Native **Redis 7 & Valkey 9** Delayed, Priority, and DAG Task Queue module (`gemini_queue.so`, module name `GeminiQueue`, RDB type `GmQueue--`, command prefix `Q.*`).

Replaces multi-key + Lua-heavy client queues (BullMQ / Celery / Asynq) with a single-key native C++20 state machine supporting delayed delivery, priority scheduling, lease-based visibility timeouts, exponential/fixed backoff retries, deduplication, Dead-Letter Queues (DLQ), **DAG task dependencies** for AI Agent orchestration & ETL pipelines, and zero-polling blocking consumption (`Q.DEQUEUE ... BLOCK`).

## Quick Start

```bash
redis-server --loadmodule ./build/gemini_queue.so
# or Valkey 9:
valkey-server --loadmodule ./build/gemini_queue.so
```

```redis
# 1. Enqueue a DAG workflow (plan -> search & fetch -> summarize)
Q.ENQUEUE jobs '{"step":"plan"}' ID plan PRIORITY 10
Q.ENQUEUE jobs '{"step":"search"}' ID search DEPENDS_ON 1 plan
Q.ENQUEUE jobs '{"step":"fetch"}' ID fetch DEPENDS_ON 1 plan
Q.ENQUEUE jobs '{"step":"summarize"}' ID summarize DEPENDS_ON 2 search fetch

# 2. Zero-polling blocking consumer
Q.DEQUEUE jobs WORKER agent-1 LEASE_TTL 30000 BLOCK 5000

# 3. Acknowledge with output payload (automatically unblocks search & fetch)
Q.ACK jobs plan LEASE 1 RESULT '{"queries":["redis","valkey"]}'

# 4. Inspect upstream output & queue metrics
Q.GET jobs plan
Q.INFO jobs
```

## Command Reference

| Command | Syntax | Description |
| :--- | :--- | :--- |
| **`Q.ENQUEUE`** | `Q.ENQUEUE key payload [ID id] [PRIORITY p] [DELAY ms] [MAX_ATTEMPTS n] [BACKOFF FIXED\|EXP base_ms [MAX max_ms]] [LEASE_TTL ms] [DEDUP_KEY dk [DEDUP_TTL ms]] [DEPENDS_ON count id1 ... [ON_DEP_FAIL FAIL\|IGNORE]] [KEEP_COMPLETED 0\|1] [NOW ms]` | Enqueue a job into `PENDING`, `DELAYED`, or `READY`. Returns `{id, state, duplicate}`. |
| **`Q.DEQUEUE`** | `Q.DEQUEUE key [COUNT n] [WORKER w] [LEASE_TTL ms] [BLOCK ms] [NOW ms]` | Pop up to `n` highest-priority FIFO jobs into `ACTIVE` with leases. Supports zero-polling `BLOCK <ms>` (`0` = indefinite). |
| **`Q.ACK`** | `Q.ACK key job_id [LEASE lease_id] [RESULT payload] [NOW ms]` | Complete an active job, optionally store `RESULT`, and unblock DAG dependents. |
| **`Q.NACK`** | `Q.NACK key job_id [LEASE lease_id] [ERROR msg] [DELAY ms] [DEAD] [NOW ms]` | Reject an active job; retries with backoff or explicit `DELAY`, or moves to DLQ (`DEAD`) and cascades DAG failures. |
| **`Q.RENEW`** | `Q.RENEW key job_id LEASE lease_id [TTL ms] [NOW ms]` | Heartbeat-extend an active job lease; returns new `lease_expire_at_ms`. |
| **`Q.CANCEL`** | `Q.CANCEL key job_id [FORCE] [NOW ms]` | Cancel a `PENDING`/`DELAYED`/`READY` job (or `ACTIVE` with `FORCE`) and cascade DAG dependencies. |
| **`Q.GET`** | `Q.GET key job_id` | Inspect full job state, payload, result, error, lease, attempts, and DAG edges. |
| **`Q.INFO`** | `Q.INFO key` | Return per-state counts, `paused`, `next_wake_ms`, and cumulative throughput stats. |
| **`Q.PAUSE`** | `Q.PAUSE key` | Pause dequeueing on the queue (enqueue/ack/timers remain operational). |
| **`Q.RESUME`** | `Q.RESUME key` | Resume dequeueing and wake blocked consumers if `READY` jobs exist. |
| **`Q.DLQ.LIST`** | `Q.DLQ.LIST key [OFFSET n] [COUNT n]` | Paginated inspection of `DEAD` jobs. |
| **`Q.DLQ.REPLAY`** | `Q.DLQ.REPLAY key [ID id1 [id2 ...] \| ID id1 ID id2 ... \| COUNT n] [DELAY ms] [NOW ms]` | Reset attempts and re-enqueue dead-lettered jobs into `READY` or `DELAYED`. Repeated `ID <id>` unambiguously handles keyword-named IDs. |
| **`Q.DLQ.PURGE`** | `Q.DLQ.PURGE key [COUNT n]` | Delete all (or up to `n`) dead-lettered jobs. |
| **`Q.TICK`** | `Q.TICK key [NOW ms] [LIMIT n]` | Advance due delayed jobs, reclaim expired leases, and evict expired terminal/dedup entries within shared budget `n`. Note: a single failing parent's DAG cascade (`FAIL` or `IGNORE`) executes atomically as one group (so a single high-fanout group may exceed the remaining `LIMIT`, after which no further groups run in that tick and the full work is charged to the background timer budget). |
| **`Q.LOADCHUNK`** | `Q.LOADCHUNK key chunk_idx total_chunks data` | Internal 64 KB chunked AOF rewrite replay command. |

## Configuration (`CONFIG GET/SET/REWRITE`)

- `GeminiQueue.max-jobs-per-key` (default `100000`, `1..10000000`)
- `GeminiQueue.default-lease-ttl-ms` (default `30000`, `100..86400000`)
- `GeminiQueue.completed-ttl-ms` (default `3600000`, `0..604800000`)
- `GeminiQueue.max-completed-per-key` (default `10000`, `0..1000000`)
- `GeminiQueue.tick-interval-ms` (default `50`, `10..10000`)
- `GeminiQueue.tick-batch-limit` (default `256`, `1..10000`)

## Observability

Run `INFO GeminiQueue` to inspect module counters (`enqueued`, `dedup_hits`, `dequeued`, `acked`, `nacked`, `dead_lettered`, `cancelled`, `replayed`, `expired_leases`, `delayed_promoted`, `dag_unblocked`, `dag_cascaded_dead`, `blocked_waiters_served`, `ticks_executed`, `rdb_loads`, `rdb_saves`, `aof_rewrites`).
