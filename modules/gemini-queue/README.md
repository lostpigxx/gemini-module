# gemini-queue

Native **Valkey 9.1.5+** Delayed, Priority, and DAG Task Queue module (`gemini_queue.so`, module name `GeminiQueue`, RDB type `GmQueue--`, command prefix `Q.*`).

Replaces multi-key + Lua-heavy client queues (BullMQ / Celery / Asynq) with a single-key native C++20 state machine supporting delayed delivery, priority scheduling, lease-based visibility timeouts, exponential/fixed backoff retries, deduplication, Dead-Letter Queues (DLQ), **DAG task dependencies** for AI Agent orchestration & ETL pipelines, and zero-polling blocking consumption (`Q.DEQUEUE ... BLOCK`).

## Quick Start

```bash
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

# 3. Replace <lease_id> with the integer returned for plan by Q.DEQUEUE
Q.ACK jobs plan LEASE <lease_id> RESULT '{"queries":["redis","valkey"]}'

# 4. Inspect upstream output & queue metrics
Q.GET jobs plan
Q.INFO jobs
```

## Command Reference

| Command | Syntax | Description |
| :--- | :--- | :--- |
| **`Q.ENQUEUE`** | `Q.ENQUEUE key payload [ID id] [PRIORITY p] [DELAY ms] [MAX_ATTEMPTS n] [BACKOFF FIXED\|EXP base_ms [MAX max_ms]] [LEASE_TTL ms] [DEDUP_KEY dk [DEDUP_TTL ms]] [DEPENDS_ON count id1 ... [ON_DEP_FAIL FAIL\|IGNORE]] [KEEP_COMPLETED 0\|1] [NOW ms]` | Enqueue a job into `PENDING`, `DELAYED`, or `READY`. Returns `{id, state, duplicate}`. |
| **`Q.DEQUEUE`** | `Q.DEQUEUE key [COUNT n] [WORKER w] [LEASE_TTL ms] [BLOCK ms] [NOW ms]` | Lease up to `n` jobs from the `READY` set by descending priority, then FIFO. Each item includes `id`, `payload`, `lease_id`, `attempts`, `max_attempts`, `priority`, `lease_expire_at_ms`. Supports zero-polling `BLOCK <ms>` (`0` = indefinite). |
| **`Q.ACK`** | `Q.ACK key job_id [LEASE lease_id] [RESULT payload] [NOW ms]` | Complete an active job, optionally store `RESULT`, and unblock DAG dependents. |
| **`Q.NACK`** | `Q.NACK key job_id [LEASE lease_id] [ERROR msg] [DELAY ms] [DEAD] [NOW ms]` | Retry with backoff or explicit `DELAY`, or move the job to the DLQ (`DEAD`) and cascade DAG failures. |
| **`Q.RENEW`** | `Q.RENEW key job_id LEASE lease_id [TTL ms] [NOW ms]` | Renew the active delivery and return its new `lease_expire_at_ms`. Omit `TTL` to reuse the current delivery duration. |
| **`Q.CANCEL`** | `Q.CANCEL key job_id [FORCE] [NOW ms]` | Cancel a `PENDING`/`DELAYED`/`READY` job (or `ACTIVE` with `FORCE`) and cascade DAG dependencies. |
| **`Q.GET`** | `Q.GET key job_id` | Inspect full job state, payload, result, error, lease, attempts, and DAG edges. |
| **`Q.INFO`** | `Q.INFO key` | Return per-state counts, `paused`, `next_wake_ms`, and cumulative throughput stats. |
| **`Q.PAUSE`** | `Q.PAUSE key` | Pause dequeueing on the queue (enqueue/ack/timers remain operational). |
| **`Q.RESUME`** | `Q.RESUME key` | Resume dequeueing and wake blocked consumers if `READY` jobs exist. |
| **`Q.DLQ.LIST`** | `Q.DLQ.LIST key [OFFSET n] [COUNT n]` | Paginated inspection of `DEAD` jobs. |
| **`Q.DLQ.REPLAY`** | `Q.DLQ.REPLAY key [FORCE] [ID id1 [id2 ...] \| ID id1 ID id2 ... \| COUNT n] [DELAY ms] [NOW ms]` | Retry eligible dead letters, restoring pending dependencies by default. Returns the number replayed. Place `FORCE` before the ID list to bypass dependencies. |
| **`Q.DLQ.PURGE`** | `Q.DLQ.PURGE key [COUNT n]` | Delete all (or up to `n`) dead-lettered jobs. |
| **`Q.TICK`** | `Q.TICK key [NOW ms] [LIMIT n]` | Advance due delayed jobs, reclaim expired leases, and evict expired terminal/dedup entries within shared budget `n`. A single failing parent's DAG cascade (`FAIL` or `IGNORE`) executes atomically as one group (so a single high-fanout group may exceed the remaining `LIMIT`, after which no further groups run in that tick and the full work is charged to the background timer budget). |
| **`Q.LOADCHUNK`** | `Q.LOADCHUNK key chunk_idx total_chunks data` | Internal 64 KiB AOF chunks. Accepted only during AOF loading or replication. |

## Delivery and replay

- `Q.DEQUEUE` advances up to 256 units of due work before selecting from `READY`. Increasing `COUNT` only increases the number selected. Delayed jobs advance by deadline and creation order. If 257 jobs become due together, the last one can remain delayed even if it has the highest priority. Use `Q.TICK` to advance a backlog before dequeueing.
- Pass the delivery's `lease_id` to every `ACK`, `NACK`, and `RENEW`. A new queue starts its lease sequence at a random 52-bit offset on the first successful delivery. This reduces the chance of matching a stale lease after key recreation. `COPY` and snapshot restoration preserve the sequence. Omitting `LEASE` on `ACK` or `NACK` skips the owner check for compatibility.
- At or after `lease_expire_at_ms`, active deliveries reject these operations with `QLEASEEXPIRED lease expired`, even before reclamation. Once reclaimed, the state (`QBADSTATE`) or lease ID (`QLEASEMISMATCH`) check may fail first. Omit `NOW` to use server time. An explicit `NOW` supplies the operation's timestamp, including for deadline checks.
- A delivery uses the dequeue override or the job's configured TTL. An implicit renewal never shortens its deadline. An explicit `TTL` can shorten the lease and becomes the duration for subsequent heartbeats on this delivery. The next attempt starts from the job's original TTL unless overridden again.
- `Q.DLQ.REPLAY` processes jobs in ID order as supplied or in DLQ order for `COUNT`. A job that died before execution through dependency failure waits for its unfinished parents again. Completed parents are satisfied. The job is skipped if any required parent remains failed or cancelled, is missing (even if previously completed and evicted), or has been replaced under the same ID. Retry parents first. A replay `DELAY` starts after the last dependency resolves. Jobs that already ran have satisfied their dependencies, including failures handled by `ON_DEP_FAIL IGNORE`.
- Use `Q.DLQ.REPLAY jobs FORCE ID child` to run a job independently. In an ID list, `force` is a literal job ID. Repeat `ID <id>` for keyword-named jobs. Both replay modes skip a job when a different job holds a live lifecycle or TTL deduplication record. A job may reuse its own unexpired window. Replay restores lifecycle deduplication and leaves TTL windows unchanged.

## Domain Error Prefixes

Domain errors use typed uppercase prefixes so clients can match programmatically (syntax/arity errors remain `ERR ...` and type mismatches remain `WRONGTYPE`):

- `QNOTFOUND` — job not found
- `QEXISTS` — job id already exists
- `QBADSTATE` — invalid job state for operation
- `QLEASEMISMATCH` — lease id mismatch
- `QLEASEEXPIRED` — lease expired
- `QMAXJOBS` — max jobs per key reached
- `QDEPNOTFOUND` — dependency job not found
- `QDEPCYCLE` — dependency cycle detected

## Persistence

The module writes and loads `GMQU` v2 RDB snapshots and internal 64 KiB `Q.LOADCHUNK` AOF streams, preserving active delivery durations, lease sequences, deduplication windows, and DAG dependencies. Use the same module build across all primaries and replicas.

## Configuration (`CONFIG GET/SET/REWRITE`)

- `GeminiQueue.max-jobs-per-key` (default `100000`, `1..10000000`)
- `GeminiQueue.default-lease-ttl-ms` (default `30000`, `100..86400000`)
- `GeminiQueue.completed-ttl-ms` (default `3600000`, `0..604800000`)
- `GeminiQueue.max-completed-per-key` (default `10000`, `0..1000000`)
- `GeminiQueue.tick-interval-ms` (default `50`, `10..10000`)
- `GeminiQueue.tick-batch-limit` (default `256`, `1..10000`)

`completed-ttl-ms 0` disables time-based expiry. Lowering `max-completed-per-key` schedules background cleanup for existing completed and cancelled jobs, even on idle queues without deadlines. Cleanup can take several timer rounds. `Q.INFO next_wake_ms` reports timed work only. Use the state counts to monitor retention. The `Q.TICK` return value counts transitions and excludes cleanup.

## Observability

Run `INFO GeminiQueue` to inspect counters (`enqueued`, `dedup_hits`, `dequeued`, `acked`, `nacked`, `dead_lettered`, `cancelled`, `replayed`, `expired_leases`, `delayed_promoted`, `dag_unblocked`, `dag_cascaded_dead`, `blocked_waiters_served`, `ticks_executed`, `rdb_loads`, `rdb_saves`, `aof_rewrites`).

`rdb_loads` counts queue load callbacks. When available, `rdb_saves` and `aof_rewrites` mirror the **server-wide** counters in `INFO persistence`. For the latest background result inspect `rdb_last_bgsave_status` and `aof_last_bgrewrite_status`.
