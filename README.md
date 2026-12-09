# gemini-module

> **Release `v1.4.0`** · Target: **Redis 7** (7.2.11) & **Valkey 9** (9.0.5 / 9.1.1) · C++20 · [Changelog](CHANGELOG.md)

A collection of six native **Redis 7 & Valkey 9** modules built from scratch in C++20: probabilistic data structures (`gemini-bloom`), a SIMD-accelerated JSON engine (`gemini-json`), a clean-room full-text, vector, and hybrid search engine with native Cluster support (`gemini-search`), a 64-bit Adaptive Roaring Bitmap engine (`gemini-bitmap`), a Gorilla-compressed Time Series engine (`gemini-timeseries`), and a Bi-Temporal Property Graph engine for AI Agents & GraphRAG (`gemini-graph`). Each `.so` exports both `RedisModule_OnLoad` and `ValkeyModule_OnLoad`, supporting in-place Redis 7 → Valkey 9 RDB upgrades and live cross-engine `PSYNC` replication.

## Modules

| Module | Library | Scope | Docs |
|---|---|---|---|
| **gemini-bloom** | `gemini_bloom.so` | Bloom Filter, Cuckoo Filter, Count-Min Sketch, Top-K, T-Digest | [Commands](modules/gemini-bloom/README.md) · [Design](modules/gemini-bloom/DESIGN.md) |
| **gemini-json** | `gemini_json.so` | RedisJSON-compatible JSON data type with RFC 9535 JSONPath | [Commands](modules/gemini-json/README.md) · [Design](modules/gemini-json/DESIGN.md) |
| **gemini-search** | `gemini_search.so` | Clean-room Full-Text, Vector (HNSW/FLAT), Hybrid & Cluster Search | [Commands](modules/gemini-search/README.md) · [Design](modules/gemini-search/DESIGN.md) |
| **gemini-bitmap** | `gemini_bitmap.so` | 64-bit Adaptive Roaring Bitmap with SIMD Analytics (`RB.*`) | [Commands](modules/gemini-bitmap/README.md) · [Design](modules/gemini-bitmap/DESIGN.md) |
| **gemini-timeseries** | `gemini_timeseries.so` | Clean-room Time Series (`TS.*`) with Gorilla Compression, Compaction Rules & Label Index | [Commands](modules/gemini-timeseries/README.md) · [Design](modules/gemini-timeseries/DESIGN.md) |
| **gemini-graph** | `gemini_graph.so` | Clean-room Bi-Temporal Property Graph (`G.*`) with Subgraph, ShortestPath & PPR for AI Agents | [Commands](modules/gemini-graph/README.md) · [Design](modules/gemini-graph/DESIGN.md) |

### gemini-bloom — Probabilistic Data Structures

Five RedisBloom-family data structures served by a single `gemini_bloom.so`:

- **Scalable Bloom Filter** (`BF.*`): RDB-compatible with RedisBloom (`MBbloom--`), supporting bidirectional RDB migration.
- **Scaling Cuckoo Filter** (`CF.*`), **Count-Min Sketch** (`CMS.*`), **Top-K HeavyKeeper** (`TOPK.*`), and **T-Digest** (`TDIGEST.*`): command-compatible with RedisBloom, using private RDB formats and `*.LOADCHUNK` AOF rewrite replay.

### gemini-json — JSON Data Type

RedisJSON-compatible `JSON.*` command suite (`JSON.SET`, `JSON.GET`, `JSON.DEL`, `JSON.MGET`, `JSON.MSET`, `JSON.MERGE`, array/object/numeric/string ops, `JSON.DEBUG`, `JSON.RESP`, `JSON.FORGET`):

- Compact DOM with inline SSO strings and contiguous typed numeric arrays (`int64_t` / `double`) with lazy boxing.
- SIMD-accelerated parser and serializer (ARM NEON / x86-64 SSE2 / SWAR).
- RFC 9535 JSONPath filter functions (`length`, `count`, `match`, `search`) with LRU path cache.
- Dual-mode RDB (native binary & RedisJSON `COMPAT` text), Redis 7 KeySpecs, and keyspace notifications for `gemini-search` (`ON JSON`).

### gemini-search — Full-Text, Vector & Hybrid Search

Clean-room search engine indexing Redis Hash (`ON HASH`) and JSON (`ON JSON`) documents:

- **Field types**: `TEXT` (BM25 + WAND pruning, TFIDF/DISMAX/DOCSCORE, multi-language stemming, CJK bigram + custom dictionary FMM, phonetics), `TAG`, `NUMERIC`, `VECTOR` (`FLAT` & `HNSW` with NEON/AVX2 SIMD, `FP32`/`FP64`/`FP16`/`BF16`, `SQ8` & 1-bit `BQ` quantization with two-stage `RERANK`, and Adaptive Filtered HNSW), `GEO`, and `GEOSHAPE`.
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

---

## Head-to-Head Benchmarks

Reproducible Linux container benchmarks (`jemalloc-5.3.0`, pure `127.0.0.1` loopback via `--network container`, Apple M5 Pro arm64) comparing **`gemini-module v1.5.0`** against **`Valkey Bundle 9.0.5`** (`valkey-bloom 1.0.1`, `valkey-json 1.0.2`, `valkey-search 1.0.3`), **`Redis Stack 7.2.0-v18`** (`RedisBloom`, `RedisJSON`, `RediSearch`), **`RedisBloom 2.6.25`**, and **Redis Native Bitmaps**:

| Benchmark | **gemini-module v1.5.0** | Valkey Bundle 9.0.5 | Redis Stack 7.2.0 | Highlight |
|---|---:|---:|---:|---|
| `BF.ADD` / `BF.EXISTS` (cap=100k) | **74.8k / 75.1k QPS** (0.021ms P99) | 73.1k / 74.0k QPS | 70.0k / 69.4k QPS *(RB 2.6.25: 74.9k / 75.4k)* | **+7–8% vs Redis Stack**, parity with standalone RedisBloom |
| `JSON.GET $.path` / JSONPath Filter | **70.8k / 71.8k QPS** (0.020ms P99) | 68.3k / 65.9k QPS | 61.9k / 58.8k QPS | **+22.2% vs Redis Stack**, **+9.0% vs Valkey** on JSONPath filter |
| JSON 100k-int Array (`MEMORY USAGE`) | **0.76 MB** | 1.75 MB | 1.38 MB | **-44.9% vs Redis Stack**, **-56.6% vs Valkey** (Typed Numeric Arrays) |
| HNSW 128D Index Throughput (FP32) | **7,156 docs/s** | 3,352 docs/s | 8,817 docs/s | **2.13× vs Valkey** (BQ+FP16: **10,906 docs/s**) |
| HNSW KNN (`ef=64`, QPS / Recall@10) | **7,182 / 0.758** *(SQ8: 9,097 / 0.756)* | 5,206 / 0.684 | 9,974 / 0.684 | **+7.4% higher Recall@10** at same `ef=64` |
| HNSW KNN (`ef=128`, QPS / Recall@10) | **5,202 / 0.913** *(SQ8: 5,900 / 0.906)* | 3,325 / 0.859 | 7,318 / 0.859 | **+5.4% higher Recall@10** at same `ef=128` |
| Filtered HNSW KNN (`ef=64`, QPS / P99) | **3,130 QPS (0.38ms)** | 1,036 QPS (1.36ms) | 6,094 QPS (0.21ms) | **3.02× vs Valkey** (`3.6×` lower P99) |
| Full-Text BM25 Single-Term QPS | **9,050 QPS** (0.22ms P99) | N/A (`TEXT` unsupported) | 8,037 QPS (0.18ms) | **+12.6% faster** single-term BM25 vs Redis Stack |
| 1-Node Concurrent HNSW / Filtered KNN (6w) | **14,990 / 10,083 QPS** | 15,445 / 4,385 QPS | — *(OSS single-node)* | **2.30× faster** concurrent Filtered KNN vs Valkey |
| 3-Node Cluster HNSW / Filtered KNN (6w) | **10,019 / 9,795 QPS** | 4,621 / 2,258 QPS | N/A *(Enterprise only)* | **2.17× / 4.34×** higher 3-node throughput vs Valkey |
| 3-Node Cluster BM25 / `FT.AGGREGATE` (6w) | **7,215 / 3,679 QPS** | N/A (`TEXT` unsupported) | N/A *(Enterprise only)* | Full OSS distributed scatter-gather & Map-Reduce |
| `RB.CARD` / `RB.OPCARD AND` (1M-bit dense) | **75.5k / 59.2k QPS** (0.020 / 0.025ms) | 38.5k / 26.2k QPS *(Redis Native)* | — | **1.96× / 2.26× faster** than native `BITCOUNT`/`BITOP` |
| Bitmap Memory (Sparse 10k@100M / Range 10M) | **83.8 KB / 5.8 KB** | 12.00 MB / 1.25 MB *(Redis Native)* | — | **147× / 222× smaller** + native 64-bit (`2^64-1`) |

<p align="center">
  <img src="doc/benchmarks/qps_comparison.svg" alt="Throughput Comparison" width="100%"/>
</p>
<p align="center">
  <img src="doc/benchmarks/vector_qps_recall.svg" alt="Vector QPS vs Recall@10" width="100%"/>
</p>
<p align="center">
  <img src="doc/benchmarks/memory_comparison.svg" alt="Memory Footprint Comparison" width="100%"/>
</p>
<p align="center">
  <img src="doc/benchmarks/cluster_scaling.svg" alt="3-Node Cluster Scaling" width="100%"/>
</p>
<p align="center">
  <img src="doc/benchmarks/bitmap_comparison.svg" alt="gemini-bitmap vs Redis Native Bitmap" width="100%"/>
</p>

> Full tables, raw JSON data, and optional Redis Stack comparison: **[Head-to-Head Benchmark Report](doc/benchmarks/head_to_head_report.md)**. Reproduce in one command:
> ```bash
> python3 ci/head_to_head_bench.py
> # Optional: include official Redis Stack
> python3 ci/head_to_head_bench.py --redis-stack-image redis/redis-stack-server:7.2.0-v18
> ```

---

## Quick Start

### Build

Requires **CMake 3.14+** and a **C++20** compiler:

```bash
cmake -B build
cmake --build build --parallel
```

Outputs: `build/gemini_bloom.so`, `build/gemini_json.so`, `build/gemini_search.so`, `build/gemini_bitmap.so`, `build/gemini_timeseries.so`, `build/gemini_graph.so`.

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

### Load into Redis 7 or Valkey 9

```bash
# Redis 7 (load gemini_json.so before gemini_search.so when indexing JSON documents)
redis-server \
  --loadmodule ./build/gemini_bloom.so \
  --loadmodule ./build/gemini_json.so \
  --loadmodule ./build/gemini_search.so \
  --loadmodule ./build/gemini_bitmap.so \
  --loadmodule ./build/gemini_timeseries.so \
  --loadmodule ./build/gemini_graph.so

# Valkey 9 (same .so binaries load natively via ValkeyModule_OnLoad)
valkey-server \
  --loadmodule ./build/gemini_bloom.so \
  --loadmodule ./build/gemini_json.so \
  --loadmodule ./build/gemini_search.so \
  --loadmodule ./build/gemini_bitmap.so \
  --loadmodule ./build/gemini_timeseries.so \
  --loadmodule ./build/gemini_graph.so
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

```bash
# Unit tests (Google Test; pass -DGTest_DIR=... to cmake if GTest is in a non-standard path)
cmake --build build --target bloom_test json_test search_test bitmap_test timeseries_test graph_test

# Integration tests (TCL; requires redis-server in $PATH)
tclsh modules/gemini-bloom/tests/tcl/bloom_test.tcl ./build/gemini_bloom.so
tclsh modules/gemini-json/tests/tcl/json_test.tcl ./build/gemini_json.so
tclsh modules/gemini-search/tests/tcl/search_test.tcl ./build/gemini_search.so
tclsh modules/gemini-bitmap/tests/tcl/bitmap_test.tcl ./build/gemini_bitmap.so
tclsh modules/gemini-timeseries/tests/tcl/timeseries_test.tcl ./build/gemini_timeseries.so
tclsh modules/gemini-graph/tests/tcl/graph_test.tcl ./build/gemini_graph.so

# Full Docker CI (Redis 7.2.11 & Valkey 9.0.5: Normal + ASan + TSan, GTest, TCL, compat, Cluster, chaos, soak)
SOAK_DURATION_SEC=30 bash ci/run_all_envs.sh

# Test against Valkey 9.1 specifically
docker build --build-arg BASE_IMAGE=valkey/valkey:9.1 -f Dockerfile.valkey9 -t gemini-module:valkey91 .
docker run --rm -e SOAK_DURATION_SEC=30 gemini-module:valkey91

# Full-stack 5-module soak smoke test (~60s)
ci/run_full_soak.sh smoke
```

For the full CI script inventory, RedisBloom compatibility & migration tests, Cluster tests, microbenchmarks, and all 8 full-stack soak profiles, see **[ci/README.md](ci/README.md)**.

---

## Project Structure

```text
gemini-module/
├── CMakeLists.txt         # Umbrella CMake build
├── Dockerfile.redis7      # Offline Redis 7.2.11 CI image
├── Dockerfile.valkey9     # Valkey 9 (9.0.5 / 9.1) CI image
├── ci/                    # CI runner, compat/Cluster tests, benchmarks & soak frameworks
├── deps/                  # Vendored tarballs for offline Docker builds
├── doc/                   # Roadmaps, RFCs, optimization & soak design docs
├── include/               # Shared headers (redismodule.h, test mocks)
└── modules/
    ├── gemini-bitmap/     # 64-bit Adaptive Roaring Bitmap (RB.*)
    ├── gemini-bloom/      # Bloom / CF / CMS / Top-K / T-Digest
    ├── gemini-graph/      # Bi-Temporal Property Graph (G.*) for AI Agents & GraphRAG
    ├── gemini-json/       # JSON data type & JSONPath
    ├── gemini-search/     # Full-text, Vector & Hybrid search
    └── gemini-timeseries/ # Time Series (TS.*) with Gorilla & Compaction Rules
```

---

## Documentation

- **Documentation Index**: [doc/README.md](doc/README.md) (categorized guide to active design/ops docs vs. historical plans & audits)
- **Module Command Guides**: [gemini-bloom](modules/gemini-bloom/README.md) · [gemini-json](modules/gemini-json/README.md) · [gemini-search](modules/gemini-search/README.md) · [gemini-bitmap](modules/gemini-bitmap/README.md) · [gemini-timeseries](modules/gemini-timeseries/README.md) · [gemini-graph](modules/gemini-graph/README.md)
- **Module Design Docs**: [gemini-bloom](modules/gemini-bloom/DESIGN.md) · [gemini-json](modules/gemini-json/DESIGN.md) · [gemini-search](modules/gemini-search/DESIGN.md) · [gemini-bitmap](modules/gemini-bitmap/DESIGN.md) · [gemini-timeseries](modules/gemini-timeseries/DESIGN.md) · [gemini-graph](modules/gemini-graph/DESIGN.md)
- **Testing, Benchmarks & Soak Guide**: [ci/README.md](ci/README.md) · [GitHub Actions CI/CD](doc/github_actions.md) · [Head-to-Head Benchmark Report](doc/benchmarks/head_to_head_report.md) · [Full-Stack Soak Design](doc/soak/full-stack-soak-design.md)
- **Architecture & Roadmaps**: [Project Roadmap](doc/roadmap.md) · [Cluster Scatter-Gather RFC](doc/gemini-search/cluster-scatter-gather-design.md) · [Production Readiness Audit (Resolved)](doc/PRODUCTION_READINESS_AUDIT.md)
- **Release Notes**: [CHANGELOG.md](CHANGELOG.md)
