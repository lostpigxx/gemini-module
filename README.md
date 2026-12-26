# gemini-module

> **Status: Early Iteration / Unstable (No Releases Planned Yet)** — The repository is under active early-stage iteration on `main`. Commands, configuration keys, and internal RDB/AOF/AUX/RPC binary formats may change incompatibly between commits without legacy upgrade shims. Always run the same commit build across all nodes in a replication or cluster deployment.
>
> **Target: Valkey 9.1+** (`9.1.1+`) · C++20 · [Changelog](CHANGELOG.md) · *(Need Redis 7 support? See archive branch `archive/redis7-valkey9`)*

A collection of nine native **Valkey 9.1+** modules built from scratch in C++20: probabilistic data structures (`gemini-bloom`), a SIMD-accelerated JSON engine (`gemini-json`), a clean-room full-text, vector, and hybrid search engine with native Cluster support (`gemini-search`), a 64-bit Adaptive Roaring Bitmap engine (`gemini-bitmap`), a Gorilla-compressed Time Series engine (`gemini-timeseries`), a Bi-Temporal Property Graph engine for AI Agents & GraphRAG (`gemini-graph`), an AI Gateway Composite Rate Limiter & Quota Engine (`gemini-ratelimit`), a Native Delayed / Priority / DAG Task Queue (`gemini-queue`), and conflict-free replicated data types for multi-active deployments (`gemini-crdt`). Every `.so` uses the official Valkey 9.1 `valkeymodule.h` (`ValkeyModule_OnLoad`) and supports Valkey 9 atomic slot migration (`CLUSTER MIGRATESLOTS`).

## Modules

| Module | Library | Scope | Docs |
|---|---|---|---|
| **gemini-bloom** | `gemini_bloom.so` | Bloom Filter, Cuckoo Filter, Count-Min Sketch, Top-K, T-Digest | [Commands](modules/gemini-bloom/README.md) · [Design](modules/gemini-bloom/DESIGN.md) |
| **gemini-json** | `gemini_json.so` | RedisJSON-compatible JSON data type with RFC 9535 JSONPath | [Commands](modules/gemini-json/README.md) · [Design](modules/gemini-json/DESIGN.md) |
| **gemini-search** | `gemini_search.so` | Clean-room Full-Text, Vector (HNSW/FLAT), Hybrid & Cluster Search | [Commands](modules/gemini-search/README.md) · [Design](modules/gemini-search/DESIGN.md) |
| **gemini-bitmap** | `gemini_bitmap.so` | 64-bit Adaptive Roaring Bitmap with SIMD Analytics (`RB.*`) | [Commands](modules/gemini-bitmap/README.md) · [Design](modules/gemini-bitmap/DESIGN.md) |
| **gemini-timeseries** | `gemini_timeseries.so` | Clean-room Time Series (`TS.*`) with Gorilla Compression, Compaction Rules & Label Index | [Commands](modules/gemini-timeseries/README.md) · [Design](modules/gemini-timeseries/DESIGN.md) |
| **gemini-graph** | `gemini_graph.so` | Clean-room Bi-Temporal Property Graph (`G.*`) with Subgraph, ShortestPath & PPR for AI Agents | [Commands](modules/gemini-graph/README.md) · [Design](modules/gemini-graph/DESIGN.md) |
| **gemini-ratelimit** | `gemini_ratelimit.so` | AI Gateway Composite Rate Limiter & Quota Engine (`RL.*`) with GCRA, Token Bucket (Debt), Sliding Window & Concurrency Leases | [Commands](modules/gemini-ratelimit/README.md) · [Design](modules/gemini-ratelimit/DESIGN.md) |
| **gemini-queue** | `gemini_queue.so` | Native Delayed, Priority & DAG Task Queue (`Q.*`) with Visibility Leases, Exp Backoff, Dedup, DLQ & Zero-Polling Blocking Dequeue | [Commands](modules/gemini-queue/README.md) · [Design](modules/gemini-queue/DESIGN.md) |
| **gemini-crdt** | `gemini_crdt.so` | Conflict-free replicated data types (`CRDT.*`): PN-Counter, OR-Set, LWW/MV-Register, OR-Map with delta synchronization and cross-site syncer (`tools/crdt-syncer`) | [Commands](modules/gemini-crdt/README.md) · [Design](doc/gemini-crdt/crdt-design.md) · [Syncer](tools/crdt-syncer/README.md) |

### gemini-bloom — Probabilistic Data Structures

Five RedisBloom-family data structures served by a single `gemini_bloom.so`:

- **Scalable Bloom Filter** (`BF.*`): RDB-compatible with RedisBloom (`MBbloom--`), supporting bidirectional RDB migration.
- **Scaling Cuckoo Filter** (`CF.*`), **Count-Min Sketch** (`CMS.*`), **Top-K HeavyKeeper** (`TOPK.*`), and **T-Digest** (`TDIGEST.*`): command-compatible with RedisBloom, using private RDB formats and `*.LOADCHUNK` AOF rewrite replay.

### gemini-json — JSON Data Type

RedisJSON-compatible `JSON.*` command suite (`JSON.SET`, `JSON.GET`, `JSON.DEL`, `JSON.MGET`, `JSON.MSET`, `JSON.MERGE`, array/object/numeric/string ops, `JSON.DEBUG`, `JSON.RESP`, `JSON.FORGET`):

- Compact DOM with inline SSO strings and contiguous typed numeric arrays (`int64_t` / `double`) with lazy boxing.
- SIMD-accelerated parser and serializer (ARM NEON / x86-64 SSE2 / SWAR).
- RFC 9535 JSONPath filter functions (`length`, `count`, `match`, `search`) with LRU path cache.
- Dual-mode RDB (native binary & RedisJSON `COMPAT` text), dynamic KeySpecs, and keyspace notifications for `gemini-search` (`ON JSON`).

### gemini-search — Full-Text, Vector & Hybrid Search

Clean-room search engine indexing Redis Hash (`ON HASH`) and JSON (`ON JSON`) documents:

- **Field types**: `TEXT` (BM25 + WAND pruning, TFIDF/DISMAX/DOCSCORE, multi-language stemming, CJK bigram + custom dictionary FMM, phonetics), `TAG`, `NUMERIC`, `VECTOR` (`FLAT` & flattened-Layer-0 `HNSW` with NEON/AVX2 SIMD, `FP32`/`FP64`/`FP16`/`BF16`, `SQ8`, 1-bit `BQ` & zero-training `RABITQ` (FWHT + 4-bit asymmetric SIMD) with optional two-stage `RERANK FP16|SQ8`, and Adaptive Filtered HNSW), `GEO`, and `GEOSHAPE`.
- **Query & aggregation**: boolean expressions, phrase (`SLOP`/`INORDER`), fuzzy/prefix/suffix/infix, synonyms, `GEOFILTER`, KNN & `VECTOR_RANGE`, **`FT.HYBRID`** (BM25 + Vector RRF/LINEAR fusion), `FT.AGGREGATE` + `FT.CURSOR`, `HIGHLIGHT`/`SUMMARIZE`, autocomplete (`FT.SUG*`), and spellcheck (`FT.SPELLCHECK`).
- **Concurrency & persistence**: non-blocking async query execution, background incremental indexing on `FT.CREATE`, direct HNSW RDB persistence, and full Master-Replica `PSYNC` replication.
- **Redis Cluster**: distributed scatter-gather `FT.SEARCH`, `FT.HYBRID` (with optional 2-phase BM25 DFS), and two-phase Map-Reduce `FT.AGGREGATE` + cross-node `FT.CURSOR`, DDL broadcast/self-healing, live `MIGRATE` deduplication, failover handling, and optional HMAC-SHA256 RPC auth.

### gemini-bitmap — 64-bit Adaptive Roaring Bitmap

Clean-room C++20 64-bit Adaptive Roaring Bitmap (`RB.*` command suite) in `gemini_bitmap.so`:

- **Adaptive 32/64-bit & 3-Container Compression**: zero-overhead inline 32-bit fast path (`high32 == 0`) with on-demand 64-bit sharding (`0 .. 2^64 - 1`), adapting across `Array` ($\le 4096$), `Bitset` (8 KB), and `Run` (RLE) containers.
- **Zero-Materialization SIMD Analytics**: `RB.OPCARD`, `RB.INTERSECTS`, `RB.SUBSET`, and `RB.JACCARD` with ARM64 NEON / x86-64 runtime CPUID AVX2 fused bitset popcount, plus min-heap multi-way `RB.OP` set algebra (`AND`/`OR`/`XOR`/`DIFF`/`SYMDIFF`/`ANDOR`/`NOT`).
- **Full Persistence & Operations**: private binary RDB (`GmBitmap-`), 64 KB chunked AOF rewrite (`RB.LOADCHUNK`), canonical representation-independent `DEBUG DIGEST`, `mem_usage2`/`copy2`/`defrag`, RESP3 Maps (`RB.STAT`), ACL `@bitmap`, `KeySpecs`/`getkeys-api`, and `INFO GeminiBitmap` runtime metrics.

### gemini-timeseries — Time Series

Clean-room C++20 Time Series engine (`TS.*` command suite, `redis-py` `r.ts()` compatible) in `gemini_timeseries.so`:

- **Gorilla Compression & SIMD Reductions**: Delta-of-Delta timestamps + XOR IEEE-754 float bitstreams (~4.29 B/sample on 1s metrics, ~74% savings vs uncompressed), O(1) `ChunkSummary` zero-decompression aggregation fast path, and ARM64 NEON / x86-64 runtime CPUID AVX2 uncompressed chunk reductions.
- **13 Aggregators, Compaction Rules & Label Index**: `avg`/`sum`/`min`/`max`/`range`/`count`/`first`/`last`/`std.p`/`std.s`/`var.p`/`var.s`/`twa`, automatic downsampling via `TS.CREATERULE` (`LATEST` open-bucket reads), and LazyFree-safe per-DB multi-label inverted indexing (`TS.MRANGE`/`TS.MREVRANGE`/`TS.MGET`/`TS.QUERYINDEX` with `GROUPBY ... REDUCE ...`).
- **Persistence & Operations**: `GmTSeries` binary RDB (preserving live `OpenBucket` state), 64 KB chunked AOF rewrite (`TS.LOADCHUNK`), deterministic `*` timestamp `PSYNC` replication, native `CONFIG GET/SET/REWRITE` (`GeminiTimeSeries.*`), `KeySpecs`, and `INFO GeminiTimeSeries`.

### gemini-graph — Bi-Temporal Property Graph

Clean-room C++20 Bi-Temporal Property Graph engine (`G.*` command suite) in `gemini_graph.so`, built for AI Agent memory and GraphRAG:

- **Compact LPG Storage**: `uint32_t` dense IDs, graph-local `SymbolTable` interning, 24-byte SSO `PropValue`, and 16-byte cache-aligned dual adjacency lists (`OUT` + `IN`) with automatic dead-entry compaction.
- **First-Class Bi-Temporal Edges & AI Agent Primitives**: `VALID_FROM`/`VALID_TO` intervals, historical time-slicing (`AT <ts>` / `AT ALL` / `CURRENT`), `G.EDGE.EXPIRE`, atomic `G.EDGE.SUPERSEDE`, bounded multi-seed `G.SUBGRAPH`, BFS/Dijkstra `G.SHORTESTPATH`, and active-frontier `G.PPR` (`WEIGHTED_SEEDS` composable with `gemini-search` `FT.HYBRID`).
- **Persistence & Operations**: `GmGraph--` binary RDB preserving `EdgeId` across reload/`COPY`/`PSYNC`, 64 KB chunked AOF rewrite (`G.LOADCHUNK`), representation-independent canonical 128-bit `DEBUG DIGEST`, native `CONFIG GET/SET/REWRITE` (`GeminiGraph.*`), `KeySpecs`, ACL categories, and `INFO GeminiGraph`.

### gemini-ratelimit — AI Gateway Rate Limiter & Quota Engine

Clean-room C++20 composite rate limiter & quota engine (`RL.*` command suite) in `gemini_ratelimit.so`, built for LLM Gateways and multi-tenant APIs:

- **Four Native Rule Engines in One Key**: microsecond `__int128` **GCRA**, **Token Bucket** with controllable `MAX_DEBT` overage, O(1) two-bucket **Sliding Window Counter**, and TTL-leased **Concurrency** slot pools with automatic expiry-heap compaction (~696 B/key idle).
- **Atomic Multi-Dimensional Deduction & Two-Phase LLM Settlement** — `RL.ACQUIRE` applies RPM, TPM, concurrency and RPD together. Reserve every rule you plan to settle, using a cost of zero for later charges. Use a fresh lease ID per request so retries of `RL.SETTLE`, `RL.RELEASE` and `RL.RENEW` cannot affect another request. The module also supports read-only `RL.PEEK` and zero-setup `RL.THROTTLE`.
- **Persistence & Operations**: `GmRLimit-` binary RDB (`GMRL` v1), 64 KB chunked AOF rewrite (`RL.LOADCHUNK`) with `FLUSHDB`/`SWAPDB` hooks, representation-independent 128-bit `DEBUG DIGEST`, deterministic `NOW` + canonical rule + `PEXPIREAT` `PSYNC` replication, native `CONFIG GET/SET/REWRITE` (`GeminiRateLimit.*`), `KeySpecs`, and `INFO GeminiRateLimit`.

### gemini-queue — Native Delayed, Priority & DAG Task Queue

Clean-room C++20 native task queue engine (`Q.*` command suite) in `gemini_queue.so`, built to replace Lua-heavy client queues (BullMQ/Celery/Asynq) and power AI Agent DAG orchestration:

- **Single-key state machine** maintains five auto-compacting heaps. Priority applies to ready jobs after bounded promotion. Consumers can block on `Q.DEQUEUE` and use the returned lease ID to acknowledge or renew a delivery before expiry.
- **DAG orchestration** uses a hash set of unresolved dependencies and propagates `ON_DEP_FAIL` policies iteratively. Dead-letter replay restores unfinished dependencies by default and checks current deduplication ownership.
- **Persistence and operations** include `GmQueue--` RDB snapshots (`GMQU` v2), internal chunked AOF rewrite (`Q.LOADCHUNK`), deterministic replication, Valkey 9 atomic slot migration, active defrag (`DefragQueue`), `CONFIG`, and `INFO GeminiQueue`.

### gemini-crdt — Multi-Active Conflict-Free Replicated Data Types

Delta-state CRDTs (`CRDT.*` command suite) in `gemini_crdt.so`. Every site accepts writes locally; sites converge by exchanging deltas, without changes to the server's replication protocol:

- **Five Types**: PN-Counter (values beyond `int64` as RESP3 big numbers), add-wins OR-Set, LWW-Register on a hybrid logical clock, MV-Register, and OR-Map with register and counter fields; `CRDT.CLEAR` for observed removes of a whole key.
- **Delta Synchronization**: `CRDT.CONTEXT` / `CRDT.DELTA` / `CRDT.MERGE` with per-writer dots, `CRDTSTALE` protection against deltas computed for a deleted and re-created key, key-name binding (`CRDTKEY` after `RENAME` / `COPY` / `RESTORE` under another name), causal-stability tombstone collection, and an operator floor for decommissioned sites (`CRDT.GC key FLOOR ctx`).
- **Persistence & Operations**: `GmCRDT---` RDB, 64 KiB chunked AOF rewrite (`CRDT.LOADCHUNK`), deterministic replication of event deltas, Valkey 9.1 atomic slot migration (`CLUSTER MIGRATESLOTS`), active defrag (`DefragCrdt`), `DEBUG DIGEST`, `KeySpecs`, `@crdt` / `@crdt-sync` ACL categories, native `CONFIG` (`GeminiCRDT.*`), `INFO GeminiCRDT`, a production Rust cross-site syncer daemon ([`tools/crdt-syncer`](tools/crdt-syncer/README.md), supporting pipelined RESP, HTTP/2 + zstd batching, optional NATS/Kafka MQ transports, `redb` checkpoints, TLS/mTLS, `SIGHUP` hot-reload, Prometheus `/metrics`, and OTLP tracing), and a standard-library Python reference syncer (`examples/crdt_syncer`).

---

## Benchmarks

All 9 modules are benchmarked on **Valkey 9.1.1** (`jemalloc-5.3.0`, Linux `127.0.0.1` loopback, Apple M5 Pro arm64) in the **[Head-to-Head Benchmark Report](doc/benchmarks/head_to_head_report.md)** and analyzed in **[Valkey 9.1.1 Hotspots & Multi-Module Agent Audit](doc/benchmarks/valkey91_hotspots_and_audit.md)**:

| Module | Compared Against | Key Highlights (Valkey 9.1.1) | Section |
|---|---|---|---|
| **gemini-bloom** | Valkey Bloom 1.0.1 · RedisBloom 2.6.25 · Redis Stack 7.2.0 | `BF.ADD` / `BF.EXISTS` **92.7k / 102.7k QPS** (P99 0.024–0.037 ms) + 5 probabilistic structures | [Bloom](doc/benchmarks/head_to_head_report.md#1-gemini-bloom) |
| **gemini-json** | Valkey JSON 1.0.2 · Redis Stack 7.2.0 | `JSON.SET` / `$.path` / Filter **84.8k / 99.1k / 98.9k QPS**; 10k docs **5.04 MB**; 100k-int array **0.76 MB** | [JSON](doc/benchmarks/head_to_head_report.md#2-gemini-json) |
| **gemini-search** | Valkey Search 1.0.3 · Redis Stack 7.2.0 | `BM25 Single` **23.8k QPS (2.96×)**, `BM25 + TAG` **13.1k QPS (2.56× vs Redis Stack)**, `FT.AGGREGATE` **5.06k QPS (4.0×)**, `RaBitQ+FP16` Recall@10 **0.9512**; 3-Node Cluster **3.82× / 10.1×** vs Valkey | [Search](doc/benchmarks/head_to_head_report.md#3-gemini-search) |
| **gemini-bitmap** | Valkey 9.1.1 Native Bitmap (`BITCOUNT` / `BITOP`) | `RB.CARD` **122.0k QPS (1.17×)**, `RB.OPCARD AND` **83.6k QPS (1.68×)**; **147×–198× smaller** sparse/range memory + native 64-bit | [Bitmap](doc/benchmarks/head_to_head_report.md#4-gemini-bitmap) |
| **gemini-timeseries** | RedisTimeSeries (Redis Stack 7.2.0) | `TS.ADD` **102.9k QPS (1.49×)**, `TS.RANGE AGGREGATION avg` **1.74k QPS (1.41×)**, `TS.MRANGE` **1.32×**, 100k memory **7.01 B/sample (-6.1%)** | [TimeSeries](doc/benchmarks/head_to_head_report.md#5-gemini-timeseries) |
| **gemini-graph** | Lua Set-BFS Baseline (5k nodes, 25k bi-temporal edges) | `G.NODE.SET` / `G.EDGE.ADD` / `G.EDGE.SUPERSEDE` **79.5k–88.2k QPS**; `G.SUBGRAPH COMPACT` **11.5k QPS (1.29× vs Lua)**; `G.PPR` **2,248 QPS (P99 0.50 ms, 5.85× speedup)** | [Graph](doc/benchmarks/head_to_head_report.md#6-gemini-graph) |
| **gemini-ratelimit** | Production EVALSHA Lua (GCRA + 3D Composite) | `RL.THROTTLE` **66.9k QPS (1.16× vs Lua)**; small-lease inline mode cuts 5k-tenant memory **-69.7%** (`5.65 MB`); flat **100 → 3,500** active leases (`0.024 ms` P99) | [RateLimit](doc/benchmarks/head_to_head_report.md#7-gemini-ratelimit) |
| **gemini-queue** | BullMQ-Style Multi-Key EVALSHA Lua | 1-Job lifecycle **1.09×**, 5-Node AI Agent DAG **35.8k jobs/s (1.24×)**, `Q.TICK` delayed burst **10.2M jobs/s**, cold-split `JobExtra` cuts 30k-job memory **-50.6%** (`9.28 MB`) | [Queue](doc/benchmarks/head_to_head_report.md#8-gemini-queue) |
| **gemini-crdt + syncer** | Valkey Native + Python `crdt_syncer.py` | Single-node `CRDT.*` **60.8k–78.0k QPS**; Rust `gemini-crdt-syncer` **66.1k keys/s Direct (4.90×)** & **69.7k keys/s HTTP/2+zstd (2,965×)**, `redb` resume `full_deltas=0` | [CRDT](doc/benchmarks/head_to_head_report.md#9-gemini-crdt--rust-crdt-syncer) |

Reproduce all 9-module head-to-head benchmarks locally:
```bash
python3 ci/head_to_head_bench.py --redis-stack-image redis/redis-stack-server:7.2.0-v18
```

---

## Quick Start

### Build

Requires **CMake 3.14+** and a **C++20** compiler:

```bash
cmake -B build
cmake --build build --parallel
```

Outputs: `build/gemini_bloom.so`, `build/gemini_json.so`, `build/gemini_search.so`, `build/gemini_bitmap.so`, `build/gemini_timeseries.so`, `build/gemini_graph.so`, `build/gemini_ratelimit.so`, `build/gemini_queue.so`, `build/gemini_crdt.so`.

<details>
<summary>Sanitizer builds (ASan / UBSan / TSan)</summary>

```bash
# AddressSanitizer + UndefinedBehaviorSanitizer
cmake -B build_asan -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
cmake --build build_asan --parallel

# ThreadSanitizer (mutually exclusive with ENABLE_ASAN)
cmake -B build_tsan -DENABLE_TSAN=ON
cmake --build build_tsan --parallel
```

</details>

### Load a source build into Valkey 9.1+

```bash
# Valkey 9.1+ (load gemini_json.so before gemini_search.so when indexing JSON documents)
valkey-server \
  --loadmodule ./build/gemini_bloom.so \
  --loadmodule ./build/gemini_json.so \
  --loadmodule ./build/gemini_search.so \
  --loadmodule ./build/gemini_bitmap.so \
  --loadmodule ./build/gemini_timeseries.so \
  --loadmodule ./build/gemini_graph.so \
  --loadmodule ./build/gemini_ratelimit.so \
  --loadmodule ./build/gemini_queue.so \
  --loadmodule ./build/gemini_crdt.so
```

### Example

```bash
# Bloom Filter
redis-cli BF.ADD seen alice
redis-cli BF.EXISTS seen alice

# JSON
redis-cli JSON.SET doc:1 '$' '{"title":"Redis Search","score":98}'
redis-cli JSON.GET doc:1 '$.title'

# Search (ON JSON)
redis-cli FT.CREATE idx ON JSON PREFIX 1 doc: SCHEMA '$.title' AS title TEXT '$.score' AS score NUMERIC
redis-cli FT.SEARCH idx '@title:redis @score:[90 100]'

# 64-bit Roaring Bitmap
redis-cli RB.ADD dau:2026-12-08 1001 4294967296 18446744073709551615
redis-cli RB.OPCARD AND dau:2026-12-08 active:vip

# Time Series
redis-cli TS.CREATE sensor:1 LABELS metric temp region us
redis-cli TS.ADD sensor:1 1000 22.5
redis-cli TS.MRANGE - + WITHLABELS FILTER metric=temp GROUPBY region REDUCE avg

# Bi-Temporal Property Graph
redis-cli G.EDGE.ADD mem:u1 alice proj_a WORKS_ON VALID_FROM 1000 AUTOCREATE
redis-cli G.EDGE.SUPERSEDE mem:u1 0 alice proj_b WORKS_ON AT 2000 AUTOCREATE
redis-cli G.NEIGHBORS mem:u1 alice DIR OUT AT 1500
```

---

## Testing & CI

See the [AI contribution guidelines](AGENTS.md) and [maintainability baseline](doc/maintainability.md) for the incremental C++ and Rust checks.

```bash
# Unit tests (Google Test; pass -DGTest_DIR=... to cmake if GTest is in a non-standard path)
cmake --build build --target gemini_tests --parallel
(cd build && ctest --output-on-failure)
# For a single module, use its target, e.g. cmake --build build --target ratelimit_test

# Integration tests (TCL; requires valkey-server 9.1+ in $PATH)
tclsh modules/gemini-bloom/tests/tcl/bloom_test.tcl ./build/gemini_bloom.so
tclsh modules/gemini-json/tests/tcl/json_test.tcl ./build/gemini_json.so
tclsh modules/gemini-search/tests/tcl/search_test.tcl ./build/gemini_search.so
tclsh modules/gemini-bitmap/tests/tcl/bitmap_test.tcl ./build/gemini_bitmap.so
tclsh modules/gemini-timeseries/tests/tcl/timeseries_test.tcl ./build/gemini_timeseries.so
tclsh modules/gemini-graph/tests/tcl/graph_test.tcl ./build/gemini_graph.so
tclsh modules/gemini-ratelimit/tests/tcl/ratelimit_test.tcl ./build/gemini_ratelimit.so
tclsh modules/gemini-ratelimit/tests/tcl/ratelimit_repl_test.tcl ./build/gemini_ratelimit.so
tclsh modules/gemini-queue/tests/tcl/queue_test.tcl ./build/gemini_queue.so
tclsh modules/gemini-crdt/tests/tcl/crdt_test.tcl ./build/gemini_crdt.so

# Full Docker CI (Valkey 9.1.1: Normal + ASan + TSan, GTest, TCL, RedisBloom compat, Cluster, ASM, chaos, soak)
# For offline builds, preload gemini-module:valkey9-deps-v1 as described in ci/README.md.
SOAK_DURATION_SEC=30 bash ci/run_all_envs.sh

# Manual full-stack smoke test with all 9 modules
ci/run_full_soak.sh smoke
```

For the full CI script inventory, RedisBloom compatibility & migration tests, Cluster tests, microbenchmarks, and all 8 full-stack soak profiles, see **[ci/README.md](ci/README.md)**.

---

## Project Structure

```text
gemini-module/
├── CMakeLists.txt         # Umbrella CMake build
├── Dockerfile.valkey9     # Valkey 9.1.1 offline CI image (uses preloaded valkey9-deps)
├── ci/                    # CI runner, compat/Cluster/ASM tests, benchmarks & soak frameworks
├── deps/                  # Vendored RedisBloom tarball for offline Docker compat builds
├── doc/                   # Roadmaps, RFCs, optimization & soak design docs
├── include/               # Shared headers (valkeymodule.h, defrag-native containers, test mocks, KeySpecs/ACL helpers)
├── modules/
│   ├── gemini-bitmap/     # 64-bit Adaptive Roaring Bitmap (RB.*)
│   ├── gemini-bloom/      # Bloom / CF / CMS / Top-K / T-Digest
│   ├── gemini-crdt/       # Multi-Active CRDTs (CRDT.*) with Delta Sync & Writer Reclamation
│   ├── gemini-graph/      # Bi-Temporal Property Graph (G.*) for AI Agents & GraphRAG
│   ├── gemini-json/       # JSON data type & JSONPath
│   ├── gemini-queue/      # Native Delayed, Priority & DAG Task Queue (Q.*)
│   ├── gemini-ratelimit/  # Composite quotas and concurrency leases (RL.*)
│   ├── gemini-search/     # Full-text, Vector & Hybrid search
│   └── gemini-timeseries/ # Time Series (TS.*) with Gorilla & Compaction Rules
└── tools/
    └── crdt-syncer/       # Production Rust cross-DC CRDT sync daemon (gemini-crdt-syncer)
```

---

## Documentation

- **Documentation Index**: [doc/README.md](doc/README.md) (categorized guide to active design/ops docs vs. historical plans & audits)
- **Module Command Guides**: [gemini-bloom](modules/gemini-bloom/README.md) · [gemini-json](modules/gemini-json/README.md) · [gemini-search](modules/gemini-search/README.md) · [gemini-bitmap](modules/gemini-bitmap/README.md) · [gemini-timeseries](modules/gemini-timeseries/README.md) · [gemini-graph](modules/gemini-graph/README.md) · [gemini-ratelimit](modules/gemini-ratelimit/README.md) · [gemini-queue](modules/gemini-queue/README.md) · [gemini-crdt](modules/gemini-crdt/README.md)
- **Module Design Docs**: [gemini-bloom](modules/gemini-bloom/DESIGN.md) · [gemini-json](modules/gemini-json/DESIGN.md) · [gemini-search](modules/gemini-search/DESIGN.md) · [gemini-bitmap](modules/gemini-bitmap/DESIGN.md) · [gemini-timeseries](modules/gemini-timeseries/DESIGN.md) · [gemini-graph](modules/gemini-graph/DESIGN.md) · [gemini-ratelimit](modules/gemini-ratelimit/DESIGN.md) · [gemini-queue](modules/gemini-queue/DESIGN.md) · [gemini-crdt](modules/gemini-crdt/DESIGN.md)
- **Companion Tools**: [gemini-crdt-syncer (Rust Cross-DC CRDT Sync Daemon)](tools/crdt-syncer/README.md)
- **Testing, Benchmarks & Soak Guide**: [ci/README.md](ci/README.md) · [GitHub Actions CI/CD](doc/github_actions.md) · [Head-to-Head Benchmark Report](doc/benchmarks/head_to_head_report.md) · [Full-Stack Soak Design](doc/soak/full-stack-soak-design.md)
- **End-to-End Examples**: [Bi-Temporal AI Agent Memory & GraphRAG Demo (`gemini-search` + `gemini-graph`)](examples/agent_graphrag/README.md)
- **Architecture & Roadmaps**: [Project Roadmap](doc/roadmap.md) · [Cluster Scatter-Gather RFC](doc/gemini-search/cluster-scatter-gather-design.md) · [Production Readiness Audit (Resolved)](doc/PRODUCTION_READINESS_AUDIT.md)
- **Release Notes**: [CHANGELOG.md](CHANGELOG.md)
