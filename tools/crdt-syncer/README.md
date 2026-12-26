# gemini-crdt-syncer

Production-grade, single-binary cross-datacenter synchronization daemon for [`gemini-crdt`](../../modules/gemini-crdt/README.md) on **Valkey 9.1.5+**.

It upgrades the zero-dependency Python reference implementation ([`examples/crdt_syncer/crdt_syncer.py`](../../examples/crdt_syncer/crdt_syncer.py)) with:

- **High throughput**: per-peer concurrent async workers, two-stage local Valkey pipelining (`CRDT.CONTEXT` -> filter -> `CRDT.DELTA`), bounded hot-key coalescing, and HTTP/2 binary batching (`/v1/merge-batch`) with zstd compression.
- **Crash/restart resume**: embedded [`redb`](https://github.com/cberner/redb) checkpoint store persisting `(peer, key) -> remote_ctx` and Kafka consumer offsets in batched ACID transactions so restarts resume incrementally without full-state resync storms.
- **Transport security**: `rustls` TLS & mTLS support for both `rediss://` Valkey connections and `https://` HTTP/2 receiver/client links.
- **Optional MQ transports**: pure-Rust NATS (Core + JetStream durable explicit-ack) and Kafka (`rskafka`) sender & receiver behind `--features nats,kafka,mq`.
- **Production operations**: `SIGHUP` dynamic hot-reload (add/replace/remove peers, rate limits, TTL), per-peer bytes/sec & keys/sec token-bucket rate limiters, runtime checkpoint TTL + offline `checkpoint inspect | prune | compact` CLI, Prometheus `/metrics` + `/healthz` + `/readyz`, and optional OpenTelemetry OTLP/HTTP trace export (`--features otel`).
- **Drop-in compatibility**: supports the same `run` / `serve` / `gc-floor` subcommands and automatically falls back from `/v1/merge-batch` to `/v1/merge?key=<b64>` when talking to the Python receiver.

## Build

```bash
cd tools/crdt-syncer

# Default build (Direct RESP + HTTP/2 batch + redb checkpoint + Prometheus; no MQ/OTel deps)
cargo build --release

# Optional features
cargo build --release --features nats      # NATS Core + JetStream
cargo build --release --features kafka     # pure-Rust Kafka (rskafka)
cargo build --release --features mq        # nats + kafka
cargo build --release --features otel      # OpenTelemetry OTLP/HTTP trace export
cargo build --release --features full      # mq + otel

# Output: ./target/release/gemini-crdt-syncer
```

### Container Build

```bash
docker build -t gemini-crdt-syncer:local tools/crdt-syncer
# Minimal build without MQ/OTel features:
docker build --build-arg CARGO_FEATURES="" -t gemini-crdt-syncer:minimal tools/crdt-syncer
```

## Quick Start

```bash
export CRDT_SYNCER_PASSWORD="strong-secret"

# Site dc1: direct RESP to dc2, HTTP/2 batch + zstd to dc3, redb checkpoint + Prometheus metrics
./target/release/gemini-crdt-syncer run \
  --site dc1 \
  --redis redis://syncer@127.0.0.1:6379 \
  --peer dc2=redis://syncer@10.0.2.10:6379 \
  --peer dc3=https://10.0.3.10:8443 \
  --events \
  --checkpoint-path /var/lib/crdt-syncer/dc1.redb \
  --metrics-listen 0.0.0.0:9090

# Site dc3: receive HTTPS/HTTP2 pushes and push local changes
./target/release/gemini-crdt-syncer run \
  --site dc3 \
  --redis rediss://syncer@127.0.0.1:6379 \
  --listen 0.0.0.0:8443 --listen-tls \
  --tls-ca /etc/crdt-syncer/ca.pem \
  --tls-cert /etc/crdt-syncer/server.pem \
  --tls-key /etc/crdt-syncer/server.key \
  --peer dc1=https://10.0.1.10:8443 \
  --events \
  --checkpoint-path /var/lib/crdt-syncer/dc3.redb \
  --metrics-listen 0.0.0.0:9090

# Decommissioned site cleanup: collect tombstones waiting for a retired site
./target/release/gemini-crdt-syncer gc-floor \
  --redis redis://dc1:6379 \
  --redis redis://dc2:6379 \
  --all
```

### Scans and finite runs

Each peer has its own SCAN cursor and waits only for its own bounded queue. A stalled peer holds at most one pending page and cannot block other peers' later scans. Plan for one traversal per peer per interval. Keyspace notifications can be coalesced or dropped under load. Each primary reconnects independently, and periodic scans repair missed notifications.

Sender checkpoints are scoped by peer name, the exact destination URL and direct cluster mode. A changed URL (including a different topic, subject or query string) starts a fresh sync. Existing checkpoints without a destination fingerprint are ignored on the first run after upgrade. Allow for this one-time replay. Inspect and prune still group all routes under their configured peer name. Kafka consumer offsets are stored separately.

`run --once N` waits for each pass to drain and retries failed keys on later passes. The local connection and each pass have a separate `--once-timeout-secs` budget (default 60 seconds). Increase it for large scans or low rate limits. Unresolved pushes, scan errors, timeouts, interrupted passes and final checkpoint write errors produce a nonzero exit. For MQ, success covers publication. It does not confirm remote application.

HTTP batches target 2 MiB before compression. The Rust receiver accepts up to 32 MiB for both the request body and the decoded frame. HTTP 413 and broker size rejections trigger smaller batches. A single oversized item fails independently and remains eligible for retry. For MQ deployments, configure the broker to accept the largest individual envelope. Each outbound MQ frame has a 10-second timeout covering connection and publication. NATS publishers wait for server INFO before checking the payload limit. Core NATS confirms a local flush only. Use JetStream for broker acknowledgements.

## Message-Queue Transports (NATS & Kafka, `--features mq`)

Both NATS (`--features nats`, Core NATS + JetStream) and pure-Rust Kafka (`--features kafka`, `rskafka`) are optional Cargo features. When disabled, direct RESP and HTTP/2 transports work with zero MQ dependencies.

### Topic Layout & Wire Format

- **Shared broadcast topic (recommended)**: all sites publish to and subscribe from one topic/subject (default `crdt.delta`, configurable via URL path or `?topic=`/`?subject=`). Receivers filter out self-originated messages (`origin == --site`) in O(1), apply `CRDT.MERGE` in pipelined batches, skip `CRDTSTALE` without retrying (closed by periodic anti-entropy or a direct/HTTP peer), and skip+count `CRDTKEY`.
- **Broadcast checkpoints** are separate from direct and HTTP checkpoints. Publishers always generate deltas without a receiver-specific base context.
- **Per-site topics**: also supported by passing distinct topic/subject paths per `--peer` (e.g. `dc2=kafka://broker:9092/crdt.delta.dc2`).
- **Envelope (`GMQE` v1 binary + JSON interop)**:
  - Binary (`GMQE` v1): `b"GMQE"` (4B) + `version=1` (u8) + `flags` (u8, bit 0 = zstd) + `u16_le(origin_len)` + `origin` + `u64_le(sent_unix_ms)` + batch payload `[u32_le(count), (u32_le(klen), key, u32_le(dlen), delta)*]`.
  - JSON fallback (external producers): `{"site": "<origin>", "key": "<base64>", "delta": "<base64>"}`.
- **Consumer Offset Resume**:
  - **Kafka**: stores the next offset per `(source, topic, partition)` in redb. Source defaults to the sorted, deduplicated bootstrap addresses. Use a unique, stable `?source=west` on each cluster's listener URL if addresses may change. On upgrade, legacy unscoped offsets cannot identify the cluster, so the first run replays from the earliest retained offset. Changing the source also triggers replay. Active Kafka receivers refresh metadata every two seconds and add readers for new partitions. Discovery failures leave existing readers running.
  - **NATS JetStream**: durable pull consumer (`?jetstream=true&stream=CRDT_DELTAS&durable=<site>`) with explicit `ack` after `CRDT.MERGE` succeeds.

### MQ conflict recovery (Kafka & NATS JetStream)

Transient errors retry the same offset / NAK the message. For deterministic record errors such as `WRONGTYPE`, a full CRDT writer table, an exhausted CRDT clock or an invalid envelope:
- **Kafka**: publishes the original record to `<topic>.dlq` on the source cluster with `crdt-source`, `crdt-site`, `crdt-topic`, `crdt-partition`, `crdt-offset` and `crdt-reason` headers. Only a broker acknowledgement allows the source partition to advance; a failed publication blocks that partition.
- **NATS JetStream**: publishes the original payload to `<msg.subject>.dlq` in stream `<stream>_DLQ` with `crdt-site`, `crdt-subject` and `crdt-reason` headers, and only ACKs the source message after the DLQ publish is acknowledged. Core NATS (which has no durable replay) logs the error and increments `outcome="permanent_error"`. Note: avoid `>` wildcards on the source stream when relying on automatic `<subject>.dlq` quarantine, as `<subject>.dlq` would overlap the source stream's subjects.
- **No recursive `.dlq.dlq`**: when replaying a `.dlq` topic or subject, permanent errors never re-quarantine to `.dlq.dlq`; instead they hold the Kafka offset / NAK the JetStream message and increment `outcome="quarantine_error"` until the conflict is resolved.

Alert on the `quarantined`, `quarantine_error` and `permanent_error` outcomes of `crdt_syncer_mq_messages_total`.

Pre-create dead-letter topics/streams with suitable replication, size and retention settings and grant the consumer write access. Automatic creation requires create permission and defaults to one partition and one replica for Kafka. After resolving a conflict, replay the affected records to the intended site (e.g. `--mq-listen kafka://broker:9092/crdt.delta.dlq` or `--mq-listen "nats://broker:4222/crdt.delta.dlq?jetstream=true&stream=CRDT_DELTAS_DLQ&durable=replay"`). For shared topics/subjects, select the affected site's records by header first. Replay can repeat healthy entries in the same batch; CRDT merges are idempotent.

### Examples

```bash
# NATS Core (shared broadcast subject `crdt.delta`)
./target/release/gemini-crdt-syncer run --site dc1 --redis redis://127.0.0.1:6379 \
  --peer mq=nats://10.0.0.10:4222/crdt.delta \
  --mq-listen nats://10.0.0.10:4222/crdt.delta --events

# NATS JetStream (durable explicit-ack consumer)
./target/release/gemini-crdt-syncer run --site dc1 --redis redis://127.0.0.1:6379 \
  --peer mq="nats://10.0.0.10:4222/crdt.delta?jetstream=true&stream=CRDT_DELTAS" \
  --mq-listen "nats://10.0.0.10:4222/crdt.delta?jetstream=true&stream=CRDT_DELTAS&durable=dc1" \
  --events

# Apache Kafka / Redpanda (with redb consumer offset resume)
./target/release/gemini-crdt-syncer run --site dc1 --redis redis://127.0.0.1:6379 \
  --peer mq=kafka://10.0.0.10:9092,10.0.0.11:9092/crdt.delta \
  --mq-listen kafka://10.0.0.10:9092,10.0.0.11:9092/crdt.delta \
  --checkpoint-path /var/lib/crdt-syncer/dc1.redb --events
```

## TOML Configuration (`--config syncer.toml`)

```toml
site = "dc1"
redis = "rediss://syncer@127.0.0.1:6379"
cluster = true
peers = [
  "dc2=rediss://syncer@10.0.2.10:6379",
  "dc3=https://10.0.3.10:8443",
]
peer_cluster = true
listen = "0.0.0.0:8443"
listen_tls = true
metrics_listen = "0.0.0.0:9090"
checkpoint_path = "/var/lib/crdt-syncer/dc1.redb"
checkpoint_max_entries = 1000000
checkpoint_flush_ms = 500
checkpoint_ttl_secs = 604800    # auto-prune entries older than 7 days (0 = disabled)
max_bytes_per_sec = 52428800    # per-peer bandwidth cap: 50 MiB/s (0 = unlimited)
max_keys_per_sec = 50000        # per-peer throughput cap: 50k keys/s (0 = unlimited)
otlp_endpoint = "http://127.0.0.1:4318/v1/traces"  # optional; requires --features otel
events = true
scan_interval = 5.0
refresh_interval = 60.0
concurrency = 16
batch_size = 128
coalesce_ms = 50
compress = true
tls_ca = "/etc/crdt-syncer/ca.pem"
tls_cert = "/etc/crdt-syncer/client.pem"
tls_key = "/etc/crdt-syncer/client.key"
```

Explicit CLI values, including zero and default values, override TOML at startup and on reload. A CLI `--peer` list takes precedence over the entire file list. To manage peers through TOML, omit `--peer`. An absent `peers` field keeps the live list on reload, while `peers = []` removes all peers. Passwords are never accepted in URLs; set the environment variable configured by `--password-env` (default `CRDT_SYNCER_PASSWORD`).

## Production Operations

### Dynamic Hot-Reload (`SIGHUP`)

When started with `--config syncer.toml`, sending `SIGHUP` reloads `peers`, `max_bytes_per_sec`, `max_keys_per_sec`, `checkpoint_ttl_secs`, and `refresh_interval` without restarting the daemon:
- **Added peers** immediately spawn a worker and trigger a catch-up `SCAN`;
- **Removed peers** drain inflight batches cleanly and mark `crdt_syncer_peer_up{peer=...} 0`;
- **Malformed configs** are rejected without affecting running workers (`crdt_syncer_config_reloads_total{result="error"}`).

### Per-Peer Rate Limiting

Set `--max-bytes-per-sec` and/or `--max-keys-per-sec` (or in TOML, hot-reloadable via `SIGHUP`) to cap cross-DC WAN bandwidth and Valkey load per peer. Concurrent batches share a one-second burst allowance. Larger batches wait for their full cost, even across rate changes. Throttle delays are exported via `crdt_syncer_rate_limited_total` and `crdt_syncer_rate_limit_wait_seconds`.

### Offline Checkpoint Maintenance (`checkpoint`)

```bash
# Inspect entry counts, per-peer breakdown, MQ consumer offsets, and sample keys
./target/release/gemini-crdt-syncer checkpoint inspect --path /var/lib/crdt-syncer/dc1.redb --limit 20

# Prune stale entries older than 7 days or belonging to a decommissioned peer (--dry-run supported)
./target/release/gemini-crdt-syncer checkpoint prune --path /var/lib/crdt-syncer/dc1.redb --older-than-secs 604800
./target/release/gemini-crdt-syncer checkpoint prune --path /var/lib/crdt-syncer/dc1.redb --peer dc_retired

# Reclaim unused pages in the redb file
./target/release/gemini-crdt-syncer checkpoint compact --path /var/lib/crdt-syncer/dc1.redb
```

### OpenTelemetry Tracing (`--features otel`)

Pass `--otlp-endpoint http://127.0.0.1:4318/v1/traces` (or `otlp_endpoint` in TOML) to export `sync_batch` spans over OTLP/HTTP protobuf with graceful flush on shutdown.

## Valkey 9 ACL

```text
ACL SETUSER crdt-syncer on >syncer-password -@all +@crdt-sync +scan +ping +psubscribe +cluster|slots &__keyevent@0__:crdt.* ~*
```

## Prometheus Metrics (`/metrics`)

- `crdt_syncer_pushes_total{peer, outcome}` (`pushed`, `unchanged`, `already_covered`, `stale`, `stale_deferred`, `key_binding`, `missing`, `error`, `local_error`)
- `crdt_syncer_delta_bytes_total{peer, direction}` / `crdt_syncer_wire_bytes_total{peer, direction}`
- `crdt_syncer_push_duration_seconds{peer}` / `crdt_syncer_merge_rtt_seconds{peer}` / `crdt_syncer_batch_size{peer}`
- `crdt_syncer_inflight_keys{peer}` / `crdt_syncer_dirty_queue_depth{peer}` / `crdt_syncer_peer_up{peer}`
- `crdt_syncer_events_received_total{source}` (`keyspace`, `scan`)
- `crdt_syncer_checkpoint_entries` / `crdt_syncer_checkpoint_flushes_total{result}` / `crdt_syncer_checkpoint_pruned_total`
- `crdt_syncer_http_requests_total{endpoint, status}` / `crdt_syncer_last_scan_timestamp_seconds`
- `crdt_syncer_mq_messages_total{backend, direction, outcome}` / `crdt_syncer_mq_consumer_offset{backend, source, topic, partition}`
- `crdt_syncer_config_reloads_total{result}` (`ok`, `error`)
- `crdt_syncer_rate_limited_total{peer, kind}` / `crdt_syncer_rate_limit_wait_seconds{peer, kind}` (`keys`, `bytes`)

Health endpoints: `GET /healthz` (process liveness) and `GET /readyz` (readiness + local Valkey `PING`).

## Testing

```bash
# Unit & property tests (default & full feature matrix)
cargo test
cargo test --features full

# Full multi-site soak test (Valkey 9.1.5 + gemini_crdt.so, direct + HTTP, AOF rewrite, restart, failover)
CRDT_SYNCER_BIN=./tools/crdt-syncer/target/release/gemini-crdt-syncer \
  SOAK_DURATION_SEC=30 python3 ci/crdt_soak_test.py ./build/gemini_crdt.so

# End-to-end checkpoint/resume, Prometheus, Python interop, Cluster + gc-floor, and throughput benchmark
python3 tools/crdt-syncer/tests/e2e_test.py \
  --syncer ./tools/crdt-syncer/target/release/gemini-crdt-syncer \
  --module ./build/gemini_crdt.so

# Failure-path regressions (full build, omit broker flags to skip the associated tests)
python3 tools/crdt-syncer/tests/regression_test.py \
  --syncer ./tools/crdt-syncer/target/release/gemini-crdt-syncer \
  --module ./build/gemini_crdt.so --nats 127.0.0.1:4222 --kafka 127.0.0.1:9092

# Peer isolation, endpoint changes, frame limits, writer exhaustion and live partition growth.
# Use disposable brokers. The Kafka test creates unique topics and expands one of them.
python3 tools/crdt-syncer/tests/isolation_test.py \
  --syncer ./tools/crdt-syncer/target/release/gemini-crdt-syncer \
  --module ./build/gemini_crdt.so --nats 127.0.0.1:4222 --kafka 127.0.0.1:9092

# 3-site MQ soak & chaos test (NATS Core, NATS JetStream, and Apache Kafka 3.9+)
python3 tools/crdt-syncer/tests/mq_soak_test.py \
  --backend nats --broker-host 127.0.0.1 --broker-port 4222 \
  --syncer ./tools/crdt-syncer/target/release/gemini-crdt-syncer \
  --module ./build/gemini_crdt.so --duration 20

python3 tools/crdt-syncer/tests/mq_soak_test.py \
  --backend kafka --broker-host 127.0.0.1 --broker-port 9092 \
  --syncer ./tools/crdt-syncer/target/release/gemini-crdt-syncer \
  --module ./build/gemini_crdt.so --duration 20

# Phase 3 operational E2E test (SIGHUP hot-reload, rate limiting, checkpoint CLI, OTLP export)
python3 tools/crdt-syncer/tests/ops_e2e_test.py \
  --syncer ./tools/crdt-syncer/target/release/gemini-crdt-syncer \
  --module ./build/gemini_crdt.so --test-otel
```

## Benchmark (Valkey 9.1.5, 3,000 CRDT OR-Map keys, Linux arm64)

These measurements use the same [nine-module run](../../doc/benchmarks/head_to_head_report.md#9-gemini-crdt--rust-crdt-syncer) and [raw data](../../doc/benchmarks/head_to_head_results.json) as the main README. Each transport uses the corresponding Python implementation as its baseline.

| Implementation & Transport | Wall Time | Throughput | Speedup |
| :--- | ---: | ---: | ---: |
| Python (Direct RESP) | 0.267 s | 11,237.5 keys/s | 1.00× |
| Rust (Direct Pipeline) | 0.052 s | 57,808.6 keys/s | 5.14× |
| Python (HTTP/1.1) | 128.060 s | 23.4 keys/s | 1.00× |
| Rust (HTTP/2 Batch+zstd) | 0.049 s | 61,265.6 keys/s | 2,618.19× |

## Roadmap

- **Phase 1 (Completed)**: Production core daemon — GMCD v2 codec, Standalone/Cluster Valkey pipelining, hot-key coalescing, per-peer async workers, Direct RESP + HTTP/2 batch/zstd transport (with `/v1/merge` fallback), `rustls` TLS/mTLS, `redb` checkpoint/resume, Prometheus `/metrics` + `/healthz` + `/readyz`, `gc-floor`, graceful shutdown, and Valkey 9.1.1 soak/E2E verification.
- **Phase 2 (Completed)**: Message-queue transports (`--features nats,kafka,mq`) — `async-nats` (Core + JetStream durable explicit-ack) and pure-Rust Kafka (`rskafka`) sender & receiver, `GMQE` v1 zstd batch envelope + JSON fallback, `redb` Kafka consumer offset resume, MQ Prometheus metrics, and 3-site Valkey 9.1.1 soak/chaos verification (duplication, out-of-order replay, TCP drops, live broker restart, AOF restart, failover).
- **Phase 3 (Completed)**: Operational hardening — `SIGHUP` dynamic peer/rate-limit/TTL hot-reload with safe rollback, per-peer bytes/sec & keys/sec token-bucket rate limiters, runtime checkpoint TTL pruning + offline `checkpoint inspect | prune | compact` CLI, and optional OpenTelemetry OTLP/HTTP trace export (`--features otel` / `--features full`).
- **Phase 4 (CI & Container Done; Release Deferred)**: GitHub Actions `linux-crdt-syncer` regression job (`ubuntu-22.04` + `valkey/valkey:9.1.5` + `nats:2-alpine`) and minimal multi-stage `Dockerfile` are in place; Release tarball packaging will be wired into `.github/workflows/release.yml` when releases are planned.
