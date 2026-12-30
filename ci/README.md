# Testing, Benchmarks & CI (`ci/`)

This directory contains the CI orchestration scripts, compatibility/migration tests, Cluster integration tests, benchmarks, and soak testing frameworks for `gemini-module`.

GitHub Actions runs seven Linux jobs. The [maintainability gate](../doc/maintainability.md) compares C++ and Rust with the PR base. Separate jobs run Clang checks and fuzzers, and test the Rust CRDT syncer. The x86_64 jobs cover GTest with sanitizers, AVX2 SIMD, and **Valkey 9.1.5** runtime tests including RedisBloom 2.6.25 comparisons. The ARM64 job builds all nine modules in Release mode, runs the full GTest suite, then loads those same binaries in a native Valkey 9.1.5 container. See [GitHub Actions](../doc/github_actions.md) for triggers, local commands, and release packages.

## Module build identity

[The version manifest](module-versions.csv) uses unquoted CSV with one row per module.
CMake maps `major.minor.patch` to `major * 10000 + minor * 100 + patch` for `MODULE LIST`.
Minor and patch must be 0–99 and the result must fit a signed 32-bit integer.
Leading zeros and suffixes are invalid. Use exact identity checks. The change from the
historical `10502` to `10000` says nothing about upgrade safety or persisted formats.
`acceptance_eligible` permits acceptance testing only. A CMake `Release` configuration
still produces a development build.

Both smoke and integration run `python3 ci/module_versions_test.py build`. It compares the
CSV with each linked library, its `.so.json` manifest and SHA256, `MODULE LIST`, module
`INFO` and startup logs. Run `python3 ci/module_versions_test.py --rebuild` with Ninja
to test a clean build and isolated JSON version changes in a temporary copy. This also
checks version carry, integer overflow, malformed records and unchanged encoding versions.

CMake uses Git HEAD or the GitHub Actions SHA when available. For a source tree without
Git metadata, pass the full commit as `-DGEMINI_MODULE_GIT_SHA=<sha>` or use
`--build-arg GEMINI_MODULE_GIT_SHA=<sha>` with Docker. The wrapper `ci/run_all_envs.sh`
passes HEAD automatically. A build with an unknown SHA is for development only.

Run `python3 ci/module_versions_test.py --git-head` with Git and Ninja to check automatic
SHA updates. It creates an isolated Git repository, configures once and makes two empty
commits. Both incremental builds must report the new HEAD in all nine generated headers,
build manifests, module `INFO` fields and load logs.

## Test runner limits and diagnostics

Runtime tests, full-stack soak and head-to-head benchmarks verify the exact server version in [valkey_runtime.py](valkey_runtime.py). They reject stale images even if `EXPECTED_SERVER` is unset. GTest-only builds do not need a server. Run the full benchmark after upgrading, before using any `--only-*` flags. This keeps results from different Valkey versions out of the same report.

`ci/run_tests.sh` uses GNU `timeout` (`gtimeout` from Homebrew coreutils on macOS).
By default, each parallel job has a 720-second limit and a 10-second termination grace period.
The Ubuntu x86-64 GTest workflow allows 1,200 seconds per parallel job, including configuration, compilation and CTest.
Set `JOB_TIMEOUT_SEC` to a positive integer for longer builds or soak runs.
The x86_64 GTest job shares a 2 GB ccache across normal, ASan/UBSan and TSan builds.
Sanitizer test builds use `-O1 -DNDEBUG` in Release mode. Regular builds keep the default optimization level.
Run `bash ci/run_ctest.sh build` to use the same CTest parallelism as CI. It uses up to four workers,
bounded by CPU count and one worker per 2 GiB of memory (at least one worker).
The runner prints complete failed-job logs and keeps the temporary log directory on failure.
Copy the logs before removing a test container. UBSan findings fail instrumented builds.

Use `CI_MODE=integration-and-soak SKIP_BUILD=1 bash ci/run_tests.sh` with prebuilt modules.
For the ARM64 subset, run `CI_MODE=smoke SKIP_BUILD=1 bash ci/run_tests.sh` with Valkey, redis-py and Tcl installed.
This runs the same nine-module RESP2/RESP3 SDK test and JSON RDB/AOF restart test as the full integration suite.
The PR workflow sets `SKIP_SOAK_ON_FAILURE=1` to skip Soak only after integration failures have been reported.
The default, main and Release runs collect both stages even on failure.
Only runtime modes accept `SKIP_BUILD=1`. Empty CTest selections, disabled Python assertions, invalid job limits and
missing OpenSSL for integration fail the run. Actions checks `EXPECTED_SERVER` (`Valkey server v=9.1.5 `) and sets `REQUIRE_REDISBLOOM=1`
for Valkey 9.1.5 integration (comparing against reference RedisBloom 2.6.25). Linux runtime jobs run under `run_isolated.py` to catch leaked daemons.
`runner_test.py` checks cleanup, port reservations, worker failures, restart negotiation, failover routing,
node suspension and deadlines for replication and persistence.
The nine-module migration test replays a copy of the replica's AOF without peers before rejoining.
Both cutover directions require fresh Search and Aggregate replies for Hash and JSON on each primary
during streaming and after cutover. Bloom RDB chains check the previous hop's generation on every load.
The three-site CRDT soak requires writes from each of six workers and propagates exceptions to the runner.
Cluster fixtures reserve a client port, its default bus, a separate test bus and the RPC port as a group.
Locks cover cooperating scripts only. MEET specifies the test bus explicitly. The six-node chaos test
assigns slots and replicas on verified connections and checks that all six nodes see the expected members.
`cluster_servers.py` verifies redis-py connections on first use and reconnect. A startup alarm interrupts
the handshake without entering the client's transport retry loop. For native MIGRATE, `cluster_migration.py`
relays one transfer over the same socket used to verify the destination PID and loading state.
The Search cluster soak checks the first query after moving 10, 65 and 4,096 JSON documents in a
single slot. Mixed traffic moves populated Hash and JSON slots in turn and compares exact document IDs.
The suite also reads back each deleted cursor on its owner and requires `cursor not found`.
An unexpected child exit fails the suite even if the other nodes answer requests. The PSYNC suites use `replication.tcl`
to check both ends of each full sync. `resp_deadline.tcl` bounds partial RESP2 replies. Explicit AOF rewrites
share one deadline across the initial counter, BGREWRITEAOF and confirmation that the counter advanced.
Queue, RateLimit, Bitmap, Graph and TimeSeries require a started reply, exactly one completed rewrite and
a successful child status. JSON, Search, Bitmap and TimeSeries check the BGSAVE reply, a single increment
of `rdb_saves` and a successful child before the next save. Search HA and P0 regressions also require
a new active RDB base in the AOF manifest. The multi-module test starts a save between each batch of
writes and verifies the 540 expected IDs per type before and after restarting in reverse module order.
Queue and RateLimit read Valkey `TIME` on the same connection before and after each renewal. The absolute
expiry must fall between those two millisecond timestamps plus the requested TTL, inclusive. The commands
still use the server's implicit clock. DAG enqueue, settlement and release need valid replies and actual successes.
Bloom BF checks that the active base changes for both preambles on isolated instances. CMS, Top-K and T-Digest
check LOADCHUNK records in the active base and verify data twice, after DEBUG LOADAOF and on a new PID.
CMS and Top-K also exceed the 32 MiB chunk boundary and check the sequence of byte offsets.
Search, JSON and Bloom use `restart.tcl` for server readiness. These probes and the Queue and RateLimit
replication probes discard a socket if its local IPv4 address and port match the loopback destination.
They still check the server PID under the original deadline. A malformed INFO reply fails immediately.
Shutdown and process exit share a deadline, and restarts require a new PID. Run
`tclsh ci/restart_test.tcl build/gemini_json.so` to exercise port conflicts, RDB and AOF restarts, paused INFO,
client disconnects during shutdown, abnormal exits and startup cleanup.
The BGSAVE marker is removed from memory before shutdown. The AOF marker is written after the new base is active.
For a promoted JSON shard, wait for `FT.INFO indexing=0` before asserting search parity. Both local promotion
and cluster checks bound blocking reads and reject late idle replies within their respective two-second budgets.
A mismatch at idle fails immediately. The combined chaos test checks JSON after migration and again after
failover. It verifies all 300 replicated seed hashes on their slot owners and in Search, then checks
the BGSAVE result on both surviving original primaries. It writes through the original client to each primary and to
every slot that saw a transient write error. It checks each result through both that client and the slot owner.
Search HA checks live Hash and JSON values and their text, tag and numeric matches on both nodes.
The fork regression samples executor counters while BGSAVE is active. It requires new work to finish
during at least one of the ten saves. The volatile-LRU test verifies successful TTL assignments,
the change in the eviction counter and the exact surviving permanent IDs.

Graph workers must each write nodes and edges. The test compares all expected graph keys and their
digests across AOF restart. Bloom requires all eight scenarios, complete batch replies and successful
SCANDUMP round trips. Search checks text and vector result counts, unique live IDs and grouped counts
across cursor pages. The HNSW test allows approximate ranking.

Search HA, eviction tests and the standalone socket-based soak clients use `soak_server.py` to verify each connection against the child
PID and loading state, and require a clean exit before a restart or success. Bloom also rejects automatic
redis-py reconnections after verifying its original connection. Search P0 uses the same PID and reconnect
checks as the redis-py cluster clients. Six cluster suites, Search HA and eviction tests share
the socket client in `soak_resp.py`, which checks lengths, bulk
terminators and RESP3 verbatim prefixes. Run `python3 ci/soak_server_test.py build` to exercise an occupied port,
node replacement during cluster creation, migration and pool reconnect, a divergent replica price,
failed graph writes, lease errors, a crash after SAVE and a
stopped child using disposable instances. Run `python3 ci/runner_test.py` on Linux for negative controls
including fragmented INFO and HELLO, invalid RESP lengths and stale RDB or AOF counters. See the
[investigation and validation report](../doc/ci-stability-2026-12-16.md).

## Bitmap command regression cases

`python3 ci/sdk_compat_test.py` runs the [Bitmap set checks](bitmap_commands.py) on both RESP2 and RESP3.
They compare replies and stored IDs with Python sets, including order statistics, both directions of
`RB.RANGE` and every `RB.SCAN` cursor through the final `"0"`. The same `RB.OP` cases run with
`GeminiBitmap.auto-optimize-on-op` off and on to exercise both in-place AND and general replacement.
Each case checks expiration and counts destination `del` events up to a marker on the same subscription.
The suite restores both module and notification settings.

## JSON command regression cases

Run `python3 ci/sdk_compat_test.py` with all nine modules built in `build/` and Valkey 9.1.5 on PATH.
Both the integration and ARM64 smoke jobs replay [420 cases](fixtures/json_commands.jsonl) over RESP2 and RESP3.
Each case sets key `k` to `initial`, sends `argv` and checks the reply or error plus the document read back
by `JSON.GET k`, including after failed writes. A JSONL `null` denotes a missing reply or key. The string
`"null"` denotes JSON text. Error strings follow redis-py, which strips the leading `ERR `.

The first 321 inputs come from [PR #109](https://github.com/lostpigxx/gemini-module/pull/109#issuecomment-7756421215).
The original comparison used Redis 8.12.2 with ReJSON 81200 and `json-auto-create-deep-paths=no`.
312 cases use those reference results. Nine pin the following GeminiJSON behavior explicitly.

- 204 and 205 update a repeated path target once. The numeric reply still includes both matches.
- 206 and 209 return object fields in request order.
- 208, 210, 211, 213 and 215 name the missing legacy path in the error.

Cases 322–420 check the GeminiJSON contract. Each protocol prints a coverage table against
`COMMAND LIST FILTERBY MODULE GeminiJSON`. It lists the original case count per command, the IDs of
the new cases by `scenario`, and actual high-level redis-py calls made in `test_json_sdk`. Setup and
readback commands are excluded. A zero in the SDK column means raw command coverage only.
Each registered command needs all three scenarios.

- `success` checks a matching path or a successful subcommand.
- `miss` checks the command's no-match result and unchanged document. A missing parent in
  `JSON.MERGE` reports `path does not exist` (356). An empty patch is a successful no-op (357).
- `error` checks the exact exception text and final state, including rejected regular expressions.

[Generated cases](json_limits.py) separately check nesting depth, regex cost, JSONPath steps and matches,
and reply limits at the threshold and one unit beyond it. Structured replies count RESP framing.
The test restores the previous byte budget. CI needs no reference server. Keep case IDs stable, append
inputs with independently checked expectations, and update the case count in `test_json_commands`.

## Script Reference

| Script / Directory | Category | Description | Standalone Usage |
|---|---|---|---|
| `ci/run_all_envs.sh` | Docker CI | Builds `Dockerfile.valkey9` offline (auto-preparing `ci/Dockerfile.valkey9-deps` when online) and runs the full `ci/run_tests.sh` suite. | `bash ci/run_all_envs.sh` (supports `OFFLINE=1`, `SOAK_DURATION_SEC=30`) |
| `ci/run_tests.sh` | Main CI Runner | Stage 1: Normal + ASan (+ TSan concurrency) parallel builds and Google Test. Stage 2: parallel integration, compat (when `/opt/redisbloom.so` is present), P0/P1 regression, Cluster, and combined chaos. Stage 3 runs lightweight soak jobs. | Executed in Docker; locally: `BUILD_DIR=build bash ci/run_tests.sh` (supports `SKIP_BUILD=1`) |
| `ci/bloom_compat_test.py` | Compat Test | Runs `gemini-bloom` alongside RedisBloom 2.6.25 and diffs `BF.*` responses (RESP2 & RESP3). | `python3 ci/bloom_compat_test.py ./build/gemini_bloom.so /opt/redisbloom.so` |
| `ci/bloom_migrate_test.py` | RDB Migration | 4-way RDB migration (`RedisBloom <-> gemini-bloom`, homogeneous, multi-hop chains) verifying `BF.EXISTS` parity. | `python3 ci/bloom_migrate_test.py ./build/gemini_bloom.so /opt/redisbloom.so` |
| `ci/sdk_compat_test.py` | SDK E2E | End-to-end verification of all 9 modules (`bloom`/`json`/`search`/`bitmap`/`timeseries`/`graph`/`ratelimit`/`queue`/`crdt`) via `redis-py` with strict RESP2 & RESP3 Map assertions. | `python3 ci/sdk_compat_test.py ./build/gemini_bloom.so ./build/gemini_json.so ./build/gemini_search.so ./build/gemini_bitmap.so ./build/gemini_timeseries.so ./build/gemini_graph.so ./build/gemini_ratelimit.so ./build/gemini_queue.so ./build/gemini_crdt.so` |
| `ci/config_tls_test.py` | Config & Cluster mTLS | Verifies native `CONFIG GET/SET/REWRITE` persistence across all 9 modules (`GeminiBloom.*`/`GeminiJSON.*`/`GeminiBitmap.*`/`GeminiSearch.*`/`GeminiTimeSeries.*`/`GeminiGraph.*`/`GeminiRateLimit.*`/`GeminiQueue.*`/`GeminiCRDT.*`) and 3-node Cluster RPC mTLS (`FT._DEBUG CLUSTER PING`, `FT.CREATE`, `FT.SEARCH`, `FT.AGGREGATE`). | `python3 ci/config_tls_test.py ./build/gemini_bloom.so ./build/gemini_json.so ./build/gemini_search.so ./build/gemini_bitmap.so ./build/gemini_timeseries.so ./build/gemini_graph.so ./build/gemini_ratelimit.so ./build/gemini_queue.so ./build/gemini_crdt.so` |
| `ci/all_modules_atomic_slot_migration_test.py` | 9-Module Atomic Slot Migration | Loads all 9 modules simultaneously on a 3-node Valkey 9.1.5 cluster (2 primaries + 1 replica, AOF on target) and verifies `CLUSTER MIGRATESLOTS` digest parity, replica sync, secondary index cleanup, post-migration ops, AOF reload, and cancelled migration cleanup. | `python3 ci/all_modules_atomic_slot_migration_test.py ./build` |
| `ci/search_eviction_oom_test.py` | Eviction & OOM | Verifies `allkeys-lru`/`volatile-lru` zero-ghost-doc parity and `noeviction` OOM boundary under `maxmemory`. | `python3 ci/search_eviction_oom_test.py ./build/gemini_search.so` |
| `ci/search_ha_multimodule_test.py` | HA & Multi-Module | Master→Replica `PSYNC`, `BGREWRITEAOF` replay, bidirectional `gemini_json.so` + `gemini_search.so` load-order & `BGSAVE` recovery. | `python3 ci/search_ha_multimodule_test.py ./build/gemini_json.so ./build/gemini_search.so` |
| `ci/search_p0_regression_test.py` | Audit Regression | Regression suite for `fork()` AB-BA deadlock, `aof-use-rdb-preamble`, OOM accounting, `FT.CONFIG` security, `SWAPDB`, Top-K `PSYNC`, and forced asynchronous INKEYS pipelines over RESP2 and RESP3. | `python3 ci/search_p0_regression_test.py ./build/gemini_search.so ./build/gemini_bloom.so` |
| `ci/json_cluster_test.py` | JSON Cluster | 3-node Valkey 9.1.5 Cluster routing, `MOVED`/`CROSSSLOT`, and live slot `MIGRATE` fidelity for `gemini-json`. | `python3 ci/json_cluster_test.py ./build/gemini_json.so` |
| `ci/bitmap_cluster_test.py` | Bitmap Cluster | 3-node Valkey 9.1.5 Cluster routing, `MOVED`/`CROSSSLOT`, `RB.OP`/`RB.OPCARD` slot validation, and live `MIGRATE` for `gemini-bitmap`. | `python3 ci/bitmap_cluster_test.py ./build/gemini_bitmap.so` |
| `ci/timeseries_cluster_test.py` | TimeSeries Cluster | 3-node Valkey 9.1.5 Cluster routing, `MOVED`/`CROSSSLOT`, Compaction Rules, and live `MIGRATE` for `gemini-timeseries`. | `python3 ci/timeseries_cluster_test.py ./build/gemini_timeseries.so` |
| `ci/graph_cluster_test.py` | Graph Cluster | 3-node Valkey 9.1.5 Cluster routing, `MOVED`, and live `MIGRATE` preserving `EdgeId` and canonical digest for `gemini-graph`. | `python3 ci/graph_cluster_test.py ./build/gemini_graph.so` |
| `ci/ratelimit_cluster_test.py` | RateLimit Cluster | Slot migration and settlement of active leases | `python3 ci/ratelimit_cluster_test.py ./build/gemini_ratelimit.so` |
| `ci/queue_cluster_test.py` | Queue Cluster | Routing, live slot migration and active lease state | `python3 ci/queue_cluster_test.py ./build/gemini_queue.so` |
| `ci/cluster_test.py` | Cluster Integration | 9-stage Valkey 9.1.5 Cluster suite: routing/`MOVED`/`CROSSSLOT`, 6-type `MIGRATE`, distributed `FT.SEARCH`/`FT.HYBRID`/DFS/`FT.AGGREGATE` (12 reducers + cross-node cursors), DDL broadcast/rollback/self-healing, 500-slot live `MIGRATE`, 6-node `SIGKILL` failover, and `CLUSTER_AUTH_TOKEN`. | `python3 ci/cluster_test.py ./build/gemini_bloom.so ./build/gemini_json.so ./build/gemini_search.so` |
| `ci/linux_combined_chaos_test.py` | Combined Chaos | 6-node (3M+3R) 3-module Cluster with `CLUSTER_AUTH_TOKEN` + `ASYNC_MIN_DOCS=1`, simultaneously injecting `BGSAVE`, live `MIGRATE`, and master `SIGKILL` failover under concurrent RESP3 traffic. | `python3 ci/linux_combined_chaos_test.py ./build/gemini_bloom.so ./build/gemini_json.so ./build/gemini_search.so` |
| `ci/*_soak_test.py` | Lightweight Soak | Per-module and Cluster soak scripts included in CI Stage 3 (see [Lightweight Soak](#1-lightweight-soak-included-in-ci)). | See table below |
| `ci/run_full_soak.sh` + `ci/soak_full/` | Full-Stack Soak | Manual 9-module soak framework with 6 scale modes and 8 stress profiles. | `ci/run_full_soak.sh <mode> [--profile <name>]` |
| `ci/bitmap_heavy_soak_test.py` | Heavy Bitmap Soak | Standalone 2 GB / 30-minute multi-workload soak for `gemini-bitmap` (RDB/AOF reload, `PSYNC`, `MIGRATE`, TTL/eviction). | `SOAK_DURATION_SEC=1800 TARGET_MEM_MB=2048 python3 ci/bitmap_heavy_soak_test.py ./build/gemini_bitmap.so` |
| `ci/run_benchmarks.sh` | Microbenchmarks | Builds and runs `bloom_bench`, `json_bench`, `search_bench`, `bitmap_bench`, `ts_bench`, `graph_bench`, and `rl_bench`, with optional Markdown report output. | `bash ci/run_benchmarks.sh [--out bench_report.md]` |
| `ci/search_cluster_bench.py` | Cluster Benchmark | Standalone vs 3-node Cluster benchmark (15k docs, 128d HNSW): throughput, coordination latency, and QTF bandwidth. | `python3 ci/search_cluster_bench.py ./build/gemini_search.so` |
| `ci/head_to_head_bench.py` + `ci/gen_bench_charts.py` | Head-to-Head Benchmark | Reproducible Docker container comparison (`gemini-module` vs `Valkey Bundle 9.0.5`, `RedisBloom 2.6.25`, and Valkey Native Bitmaps, optional `Redis Stack`) with SVG chart & report generation. | `python3 ci/head_to_head_bench.py [--only-bitmap]` |

---

## Docker CI

Use the [Valkey 9.1.5 API header](https://github.com/valkey-io/valkey/blob/9.1.5/src/valkeymodule.h) as the source for `include/third_party/valkeymodule.h`. Keep the vendored file byte-for-byte identical.

A single offline-capable Valkey 9.1.5 CI image is provided:
- [Dockerfile.valkey9](../Dockerfile.valkey9) builds from the preloaded [ci/Dockerfile.valkey9-deps](Dockerfile.valkey9-deps) image (`valkey/valkey:9.1.5`, Debian 13 / GCC 14), compiles reference `RedisBloom 2.6.25` from `deps/` offline, builds all 9 modules with Ninja, and runs the full `ci/run_tests.sh` suite with `EXPECTED_SERVER="Valkey server v=9.1.5 "` and `REQUIRE_REDISBLOOM=1`.

```bash
# On a connected builder for the target architecture (optional APT_MIRROR for faster Debian downloads)
docker build -f ci/Dockerfile.valkey9-deps -t gemini-module:valkey9-deps-9.1.5 .
docker save -o valkey9-deps.tar gemini-module:valkey9-deps-9.1.5

# Transfer the archive separately from the checkout. On the offline host:
docker load -i valkey9-deps.tar
docker build --pull=false --network=none --no-cache -f Dockerfile.valkey9 -t gemini-module:valkey9 .
docker run --rm \
  -e SOAK_DURATION_SEC=30 \
  -e JSON_SOAK_DURATION_SEC=30 \
  -e SEARCH_SOAK_DURATION_SEC=30 \
  -e CLUSTER_SOAK_DURATION_SEC=30 \
  gemini-module:valkey9

# One-step wrapper (prepares valkey9-deps online if missing, then builds Dockerfile.valkey9 offline)
SOAK_DURATION_SEC=30 bash ci/run_all_envs.sh
```

For strict offline runs use `OFFLINE=1 bash ci/run_all_envs.sh` (fails early if `VALKEY9_DEPS_IMAGE` is missing). For a local mirror, set `VALKEY9_BASE_IMAGE` to its exact 9.1.5 image. Rebuild the dependency image before going offline. The previous v1 image contains a server that can stall pipelined blocking commands.

---

## Benchmarks

```bash
# Release microbenchmarks for all 7 modules
bash ci/run_benchmarks.sh
bash ci/run_benchmarks.sh --out bench_report.md bloom json search bitmap timeseries graph ratelimit

# gemini-search Cluster vs Standalone benchmark (15k docs, 128d HNSW)
python3 ci/search_cluster_bench.py ./build/gemini_search.so
```

---

## Soak Testing

The repository provides two tiers of soak testing:

1. **Lightweight Soak (`ci/*_soak_test.py`)**: Integrated into `ci/run_tests.sh` Stage 3 and executed automatically in Docker CI (30s–300s).
2. **Full-Stack Soak (`ci/soak_full/`)** loads all nine modules together under sustained mixed workloads, fault injection, and optional sanitizer checks. Run it manually with `ci/run_full_soak.sh` or the [Soak workflow](../.github/workflows/soak.yml). Regular CI and Release keep the lightweight soaks. See [doc/soak/full-stack-soak-design.md](../doc/soak/full-stack-soak-design.md) for design details.

### 1. Lightweight Soak (Included in CI)

| Script | Coverage | Env Vars / Default Duration | Standalone Command |
|---|---|---|---|
| `ci/bloom_soak_test.py` | `BF`/`CF`/`CMS`/`TOPK`/`TDIGEST` randomized ops, invariants, memory stability | `SOAK_DURATION_SEC` (`300`), `RESP_PROTOCOL=2\|3` | `SOAK_DURATION_SEC=60 python3 ci/bloom_soak_test.py ./build/gemini_bloom.so` |
| `ci/json_soak_test.py` | Full `JSON.*` command set, JSONPath, RDB & memory consistency | `SOAK_DURATION_SEC` (`30`), `RESP_PROTOCOL=2\|3` | `SOAK_DURATION_SEC=30 python3 ci/json_soak_test.py ./build/gemini_json.so` |
| `ci/search_soak_test.py` | `FT.*` indexing, search, aggregation, cursors, vector invariants | `SOAK_DURATION_SEC` (`60`), `RESP_PROTOCOL=2\|3` | `SOAK_DURATION_SEC=60 python3 ci/search_soak_test.py ./build/gemini_search.so` |
| `ci/search_cluster_soak_test.py` | 3-node Cluster mixed R/W, distributed queries, cross-node cursors, `MIGRATE` | `SOAK_DURATION_SEC` (`30`) | `SOAK_DURATION_SEC=30 python3 ci/search_cluster_soak_test.py ./build/gemini_json.so ./build/gemini_search.so` |
| `ci/bitmap_soak_test.py` | Full `RB.*` command set, 32/64-bit containers, SIMD analytics, RDB/AOF & replica `PSYNC` parity | `BITMAP_SOAK_DURATION_SEC` / `SOAK_DURATION_SEC` (`30`), `RESP_PROTOCOL=2\|3` | `SOAK_DURATION_SEC=30 python3 ci/bitmap_soak_test.py ./build/gemini_bitmap.so` |
| `ci/timeseries_soak_test.py` | `TS.*` Gorilla/uncompressed chunks, compaction rules, multi-label queries, RDB/AOF & `PSYNC` parity | `TS_SOAK_DURATION_SEC` / `SOAK_DURATION_SEC` (`30`) | `SOAK_DURATION_SEC=30 python3 ci/timeseries_soak_test.py ./build/gemini_timeseries.so` |
| `ci/graph_soak_test.py` | `G.*` bi-temporal CRUD, `SUPERSEDE`, `SUBGRAPH`/`SHORTESTPATH`/`PPR`, RDB/AOF & `PSYNC` parity | `GRAPH_SOAK_DURATION_SEC` / `SOAK_DURATION_SEC` (`30`) | `SOAK_DURATION_SEC=30 python3 ci/graph_soak_test.py ./build/gemini_graph.so` |
| `ci/ratelimit_soak_test.py` | Concurrent lease operations and AOF replay | `RL_SOAK_DURATION_SEC` (30 in runner) | `python3 ci/ratelimit_soak_test.py ./build/gemini_ratelimit.so` |
| `ci/queue_soak_test.py` | Concurrent queue operations and persistence | `QUEUE_SOAK_DURATION_SEC` (30 in runner) | `python3 ci/queue_soak_test.py ./build/gemini_queue.so` |
| `ci/crdt_soak_test.py` | Concurrent writes and convergence across three sites | `CRDT_SOAK_DURATION_SEC` (30 in runner) | `python3 ci/crdt_soak_test.py ./build/gemini_crdt.so` |

### 2. Full-Stack Soak (`ci/soak_full/`)

For replication and failover tests, use the [Q1 recovery criteria](../doc/release-readiness.md#q1-故障与恢复预算) and [C2 evidence requirements](../doc/release-readiness.md#c2-按根因修复并证明能捕获回归).
Keep the raw failure, per-command replies, same-slot native controls and replication history.
Report lost writes (RPO) separately from time to restore service (RTO).
An old primary can acknowledge a write before asynchronous replication reaches the promoted replica.
Neither a `WAIT` result nor matching values after recovery can explain a rollback on its own.

For a one-hour run, open **Actions → Soak → Run workflow**, select `main` and start the workflow. Two native Linux runners build the modules and run `mini --profile default` in parallel on x86_64 and ARM64 with Valkey 9.1.5. Each job has a 90-minute timeout and continues independently if its peer fails. Soak has no schedule, push, PR or Release trigger.

Each job shows the report summary and uploads `soak-mini-linux-<arch>-attempt-<n>` for 14 days. The artifact includes `report.md`, `metrics.csv`, `metrics.sqlite`, `console.log` and any available failure diagnostics. The `disk.csv` file records free space in the workspace and `/tmp` every 30 seconds.

Driven by two orthogonal axes — `--mode` (scale/duration) and `--profile` (stress scenario). Requires a local `valkey-server` (9.1.5) binary and the Python `redis` package.

In every profile, Queue, RateLimit, and CRDT each receive 6% of the weighted workload selections. The remaining 82% preserves the profile's original ratios. Each writer rotates through a fixed number of keys. Seven additional control keys share a slot so the cluster profile migrates all seven together.

| Module | Sustained operations and assertions |
|---|---|
| Queue | Enqueue dependent jobs, lease and renew the parent, acknowledge it, check that the child becomes ready, then exercise dead-letter replay. The test server disables the default one-hour completed-job TTL. Each queue retains at most one completed parent. |
| RateLimit | Combine a token bucket and a concurrency rule. Check that a denied acquisition spends no tokens, renew a lease, settle actual cost once, refund a second lease, then check balances and free slots at a fixed logical time. |
| CRDT | Exercise counters, sets, LWW registers, multi-value registers and maps. Rebuild the same key from a delta, deliver it twice and check exact values, including removed entries. Primaries and replicas share one logical site. For concurrent multi-site convergence run `SOAK_DURATION_SEC=3600 python3 ci/crdt_soak_test.py ./build/gemini_crdt.so` separately. |

Checkpoints compare expected values with both the primary and its replica. During failover or allkeys eviction, separate pressure keys keep traffic flowing. Only confirmed allkeys evictions allow missing controls to be recreated. The report separates completed cycles, pressure operations and replica reads. A run fails if any of these three modules makes no progress during a steady interval of at least five seconds, or if a CRDT type never completes a cycle. The final cleanup checks every node for remaining keys and records dataset memory before and after releasing Valkey's per-command statistics.

During P5, Valkey can unblock a pending replica read when `REPLICAOF` demotes the temporary primary. The reader reconnects and records `replica.role_change_unblocked` only for the matching role-change error on a read that overlaps that command. The same error outside that window fails the run.

Run `python3 -m unittest ci.soak_full.test_state_workloads ci.soak_full.test_diagnostics` after building the modules to check replicated values, a simulated 73-hour Queue retention interval, crash log retention and replica role changes.

#### Scale Modes (`--mode`)

| Mode | `maxmemory` | Duration | Workers (Primary + Replica) | Initial Keys | Purpose |
|---|---|---|---|---|---|
| `smoke` | 128 MB | ~90s (1 round) | 4 + 2 | ~640 | Fast local end-to-end verification |
| `stress` | 512 MB | 5min (3–5 rounds) | 10 + 4 | ~8.9k | Medium-pressure multi-round soak (activates I10 leak regression & compound chaos) |
| `mini` | 1 GB | 1h | 8 + 2 | ~25.5k | Manual one-hour soak / ASan validation |
| `4g1h` | 4 GB | 1h | 16 + 4 | ~101k | Fast 4 GB full-capacity check |
| `full` | 4 GB | 24h | 16 + 4 | ~101k | Manual 24-hour soak (default) |
| `marathon` | 4 GB | 72h | 16 + 4 | ~101k | Pre-release extended soak |

#### Stress Profiles (`--profile`)

| Profile | Topology | Focus Areas |
|---|---|---|
| `default` | 1 Primary + 1 Replica | Balanced 9-module R/W, expiration, all 8 eviction policies, RDB/AOF persistence, replication, failover, admin commands, and active defragmentation. |
| `crash-recovery` | 1 Primary + 1 Replica | `WAIT 1` durability barriers, random `kill -9` primary AOF recovery, old-primary `kill -9` failover & resync, truncated AOF startup resilience. |
| `cluster-failover` | 3 Primary + 3 Replica Cluster | Concurrent R/W + expiration/eviction with live slot `MIGRATE`, shard `kill -9` failover, transient shard outage (`CLUSTERDOWN` recovery), cross-shard `FT.SEARCH` / `FT.AGGREGATE` / `FT.HYBRID` / `FT.CURSOR`. |
| `asan-concurrency` | 1 Primary + 1 Replica (ASan/UBSan/TSan) | Auto-detects sanitizer `.so` and injects runtime preload; stresses `CLIENT KILL` against in-flight `BlockClient`/`SearchExecutor`, `lazyfree` bio frees (`UNLINK`/`EXPIRE`/`FLUSHDB ASYNC` + `BGSAVE`), `FT.ALTER`/`FT.DROPINDEX DD` racing with async queries/cursors, and `activedefrag`/`MEMORY PURGE`. |
| `extreme-hnsw` | 1 Primary + 1 Replica | High-churn HNSW insert/delete with `recall@10` & memory checks (`dim=128` outside `smoke`), 256 MB Bloom + 4 MB JSON big-key latency spikes, 128-level deep JSON nesting & numeric boundaries, Zipf hot-key traffic (Top-K / `volatile-lfu`), and high-frequency DDL concurrent with writes. |
| `tx-script-edge` | 1 Primary + 1 Replica | Multi-DB isolation (DB 1 `FLUSHDB ASYNC`, `MOVE`/`RENAME`/`RESTORE ABSTTL`), `MULTI/EXEC` atomic batches across modules + `PEXPIRE 1` + `WATCH` aborts, Lua `EVAL` & Redis 7 `FUNCTION` (`FCALL`) replication, `MODULE UNLOAD` guard, and `COMMAND INFO` flags audit. |
| `quantized-search` | 1 Primary + 1 Replica | `SQ8` & 1-bit `BQ` vectors + two-stage `RERANK SQ8` + `OVERSAMPLE` + `BGSAVE`/replica parity, Adaptive Filtered HNSW (low/mid/high selectivity) + `VECTOR_RANGE`, `GEOSHAPE` (`FLAT`/`SPHERICAL`), CJK custom dictionary + `ismissing()` + `FILTER` index, `FT.HYBRID` (`RRF`/`LINEAR`) + 5-reducer `FT.AGGREGATE`. |
| `rdb-fuzz-restart` | 1 Primary + 1 Replica (ASan recommended) | Malformed/truncated `DUMP`/`RESTORE` fuzzing across all 6 module data types, multi-offset truncated `dump.rdb` cold-start resilience, and RDB integrity checks across all nine modules after a cold restart. |

#### Examples

```bash
# General syntax (auto-builds ./build if .so files are missing)
ci/run_full_soak.sh [smoke|stress|mini|4g1h|full|marathon] [--profile <name>] [extra args...]

# 0. Medium-pressure 5-minute multi-round soak (512 MB, 10+4 workers, I10 leak regression + compound chaos)
ci/run_full_soak.sh stress --profile default

# 1. Quick local smoke runs (~15-60s, 128 MB)
ci/run_full_soak.sh smoke
ci/run_full_soak.sh smoke --profile crash-recovery
ci/run_full_soak.sh smoke --profile cluster-failover
ci/run_full_soak.sh smoke --profile asan-concurrency
ci/run_full_soak.sh smoke --profile extreme-hnsw
ci/run_full_soak.sh smoke --profile tx-script-edge
ci/run_full_soak.sh smoke --profile quantized-search
ci/run_full_soak.sh smoke --profile rdb-fuzz-restart

# 2. ASan+UBSan / TSan soak runs (auto-injects DYLD_INSERT_LIBRARIES / LD_PRELOAD)
cmake -B build_asan -DENABLE_ASAN=ON -DENABLE_UBSAN=ON \
  && cmake --build build_asan --target gemini_bloom gemini_json gemini_search gemini_bitmap gemini_timeseries gemini_graph gemini_queue gemini_ratelimit gemini_crdt --parallel
BUILD_DIR=build_asan ci/run_full_soak.sh mini --profile asan-concurrency --duration 180 --steady-sec 15 --phase-sec 18
BUILD_DIR=build_asan ci/run_full_soak.sh smoke --profile rdb-fuzz-restart

cmake -B build_tsan -DENABLE_TSAN=ON \
  && cmake --build build_tsan --target gemini_bloom gemini_json gemini_search gemini_bitmap gemini_timeseries gemini_graph gemini_queue gemini_ratelimit gemini_crdt --parallel
BUILD_DIR=build_tsan ci/run_full_soak.sh smoke --profile asan-concurrency

# 3. High-density 4 GB HNSW & big-key stress run
ci/run_full_soak.sh 4g1h --profile extreme-hnsw --duration 300 --steady-sec 20 --phase-sec 30

# 4. Manual 1h, 24h and 72h runs
ci/run_full_soak.sh mini --profile cluster-failover --seed 12345 --keep-on-fail
ci/run_full_soak.sh full --maxmemory-mb 4096 --duration 86400
ci/run_full_soak.sh marathon

# 5. Direct Python entrypoint
python3 -m ci.soak_full.orchestrator --mode smoke --profile extreme-hnsw --build-dir build
```

#### Common Flags & Reports

- **Flags**: `--seed <int>` (reproducible RNG), `--duration <sec>`, `--steady-sec <sec>`, `--phase-sec <sec>`, `--maxmemory-mb <mb>`, `--workers <n>`, `--replica-readers <n>`, `--phases <list>`, `--sanitizer <auto|none|asan|tsan>`, `--keep-on-fail` (preserve Redis workdir & logs on failure).
- Reports under `soak_reports/<mode>_<profile>_<timestamp>/` include `report.md`, `metrics.csv` and `metrics.sqlite`. Each node writes its full Valkey log, process output and any sanitizer reports directly to a separate directory under `node_logs/`. These files survive instance cleanup. Failures also save `op_journal_tail.log`, `failure_info_snapshot.json` and short node log tails. Look in the full logs for the start of a crash report and its stack trace.

### Large persistence regression tests

Run `python3 ci/persistence_limits_test.py` in an isolated test container after building the modules.
The script uses redis-py, starts its own servers on loopback and runs one module at a time.
Pass one or more of `json`, `timeseries`, `graph`, `ratelimit`, and `bitmap` to select cases.
Allow several GiB of RAM and disk for the bitmap, graph and rate limiter cases.

These tests exercise writes, DUMP/RESTORE, an RDB restart, a full replica sync and a command-based
AOF rewrite and restart. Cases include 10,000,001 array elements or bitmap shards, a series with
100,001 labels and 10,001 rules, sparse graph edge IDs, and a graph exceeding 256 MiB.
The rate limiter case writes 16,384 leases covering 120 rules each. It checks the digest
and settlement on both sides of a restart with over 4,096 AOF chunks.
It also prints single-command timings from `INFO commandstats` for live and partially
expired leases, rule type changes, default rule replacement, reset and deletion.
These timings are diagnostic samples and have no pass threshold.
