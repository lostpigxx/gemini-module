# gemini-module

> **Release `v1.4.0`** · Target: **Redis 7** (7.2.11) & **Valkey 9** (9.0.5 / 9.1.1) · C++20 · [Changelog](CHANGELOG.md)

A collection of native **Redis 7 & Valkey 9** modules built from scratch in C++20: probabilistic data structures, a SIMD-accelerated JSON engine, a clean-room full-text, vector, and hybrid search engine with native Cluster support, and a 64-bit Adaptive Roaring Bitmap engine. Each `.so` exports both `RedisModule_OnLoad` and `ValkeyModule_OnLoad`, supporting in-place Redis 7 → Valkey 9 RDB upgrades and live cross-engine `PSYNC` replication.

## Modules

| Module | Library | Scope | Docs |
|---|---|---|---|
| **gemini-bloom** | `redis_bloom.so` | Bloom Filter, Cuckoo Filter, Count-Min Sketch, Top-K, T-Digest | [Commands](modules/gemini-bloom/README.md) · [Design](modules/gemini-bloom/DESIGN.md) |
| **gemini-json** | `redis_json.so` | RedisJSON-compatible JSON data type with RFC 9535 JSONPath | [Commands](modules/gemini-json/README.md) · [Design](modules/gemini-json/DESIGN.md) |
| **gemini-search** | `redis_search.so` | Clean-room Full-Text, Vector (HNSW/FLAT), Hybrid & Cluster Search | [Commands](modules/gemini-search/README.md) · [Design](modules/gemini-search/DESIGN.md) |
| **gemini-bitmap** | `redis_bitmap.so` | 64-bit Adaptive Roaring Bitmap with SIMD Analytics (`RB.*`) | [Commands](modules/gemini-bitmap/README.md) · [Design](modules/gemini-bitmap/DESIGN.md) |
| **gemini-timeseries** | `redis_timeseries.so` | Clean-room Time Series (`TS.*`) with Gorilla Compression, Compaction Rules & Label Index | [Commands](modules/gemini-timeseries/README.md) · [Design](modules/gemini-timeseries/DESIGN.md) |
| **gemini-graph** | `redis_graph.so` | Clean-room Bi-Temporal Property Graph (`G.*`) with Subgraph, ShortestPath & PPR for AI Agents | [Commands](modules/gemini-graph/README.md) · [Design](modules/gemini-graph/DESIGN.md) |

### gemini-bloom — Probabilistic Data Structures

Five RedisBloom-family data structures served by a single `redis_bloom.so`:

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

Clean-room C++20 64-bit Adaptive Roaring Bitmap (`RB.*` command suite) in `redis_bitmap.so`:

- **Adaptive 32/64-bit & 3-Container Compression**: zero-overhead inline 32-bit fast path (`high32 == 0`) with on-demand 64-bit sharding (`0 .. 2^64 - 1`), adapting across `Array` ($\le 4096$), `Bitset` (8 KB), and `Run` (RLE) containers.
- **Zero-Materialization SIMD Analytics**: `RB.OPCARD`, `RB.INTERSECTS`, `RB.SUBSET`, and `RB.JACCARD` with ARM64 NEON / x86-64 runtime CPUID AVX2 fused bitset popcount, plus min-heap multi-way `RB.OP` set algebra (`AND`/`OR`/`XOR`/`DIFF`/`SYMDIFF`/`ANDOR`/`NOT`).
- **Full Persistence & Operations**: private binary RDB (`GmBitmap-`), 64 KB chunked AOF rewrite (`RB.LOADCHUNK`), canonical representation-independent `DEBUG DIGEST`, `mem_usage2`/`copy2`/`defrag`, RESP3 Maps (`RB.STAT`), ACL `@bitmap`, `KeySpecs`/`getkeys-api`, and `INFO GeminiBitmap` runtime metrics.

---

## Head-to-Head Benchmarks

Reproducible Linux container benchmarks (`jemalloc-5.3.0`, pure `127.0.0.1` loopback via `--network container`, Apple M5 Pro arm64) comparing **`gemini-module v1.3.0`** against **`Valkey Bundle 9.0.5`** (`valkey-bloom 1.0.1`, `valkey-json 1.0.2`, `valkey-search 1.0.3`) and **`RedisBloom 2.6.25`**:

| Benchmark | **gemini-module v1.3.0** | Valkey Bundle 9.0.5 | RedisBloom 2.6.25 | Highlight |
|---|---:|---:|---:|---|
| `BF.ADD` / `BF.EXISTS` (cap=100k) | **77.0k / 77.3k QPS** (0.021ms P99) | 74.8k / 74.9k QPS | 75.6k / 77.0k QPS | Parity + 5 structures (BF/CF/CMS/Top-K/T-Digest) |
| `JSON.GET $.path` / JSONPath Filter | **74.9k / 73.9k QPS** (0.021ms P99) | 69.7k / 67.5k QPS | — | **+9.5% faster** JSONPath filter |
| JSON 100k-int Array (`MEMORY USAGE`) | **0.76 MB** | 1.75 MB | — | **-56.4% memory** (Typed Numeric Arrays) |
| HNSW 128D Index Throughput | **7,231 docs/s** | 3,379 docs/s | — | **2.14× faster** indexing |
| HNSW KNN (`ef=64`, QPS / Recall@10 / P99) | **7,969 / 0.758 / 0.15ms** | 5,416 / 0.684 / 0.22ms | — | **1.47× QPS**, +7.4% Recall, **1.5× lower P99** |
| HNSW KNN (`ef=128`, QPS / Recall@10 / P99) | **5,924 / 0.913 / 0.20ms** | 3,754 / 0.859 / 0.35ms | — | **1.58× QPS**, +5.4% Recall, **1.8× lower P99** |
| Filtered HNSW KNN (`ef=64`, QPS / P99) | **3,036 QPS (0.39ms)** | 1,096 QPS (1.13ms) | — | **2.77× QPS**, **2.9× lower P99** |
| 1-Node Concurrent HNSW / Filtered KNN (6w) | **17,326 / 11,506 QPS** | 15,705 / 4,457 QPS | — | **1.10× / 2.58×** faster on 1-node concurrency |
| 3-Node Cluster HNSW / Filtered KNN (6w) | **11,205 / 10,223 QPS** | 4,735 / 2,273 QPS | — | **2.37× / 4.50×** higher 3-node throughput |
| 3-Node Cluster BM25 / `FT.AGGREGATE` (6w) | **7,484 / 3,828 QPS** | N/A (`TEXT` unsupported) | — | Full distributed scatter-gather & Map-Reduce |
| `RB.CARD` / `RB.OPCARD AND` (1M-bit dense) | **78.5k / 61.0k QPS** (0.019 / 0.026ms) | 37.6k / 27.5k QPS *(Redis Native)* | — | **2.09× / 2.21× faster** than native `BITCOUNT`/`BITOP` |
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

Outputs: `build/redis_bloom.so`, `build/redis_json.so`, `build/redis_search.so`, `build/redis_bitmap.so`, `build/redis_timeseries.so`, `build/redis_graph.so`.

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
# Redis 7 (load redis_json.so before redis_search.so when indexing JSON documents)
redis-server \
  --loadmodule ./build/redis_bloom.so \
  --loadmodule ./build/redis_json.so \
  --loadmodule ./build/redis_search.so \
  --loadmodule ./build/redis_bitmap.so \
  --loadmodule ./build/redis_timeseries.so

# Valkey 9 (same .so binaries load natively via ValkeyModule_OnLoad)
valkey-server \
  --loadmodule ./build/redis_bloom.so \
  --loadmodule ./build/redis_json.so \
  --loadmodule ./build/redis_search.so \
  --loadmodule ./build/redis_bitmap.so \
  --loadmodule ./build/redis_timeseries.so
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
```

---

## Testing & CI

```bash
# Unit tests (Google Test; pass -DGTest_DIR=... to cmake if GTest is in a non-standard path)
cmake --build build --target bloom_test json_test search_test bitmap_test timeseries_test graph_test

# Integration tests (TCL; requires redis-server in $PATH)
tclsh modules/gemini-bloom/tests/tcl/bloom_test.tcl ./build/redis_bloom.so
tclsh modules/gemini-json/tests/tcl/json_test.tcl ./build/redis_json.so
tclsh modules/gemini-search/tests/tcl/search_test.tcl ./build/redis_search.so
tclsh modules/gemini-bitmap/tests/tcl/bitmap_test.tcl ./build/redis_bitmap.so
tclsh modules/gemini-timeseries/tests/tcl/timeseries_test.tcl ./build/redis_timeseries.so
tclsh modules/gemini-graph/tests/tcl/graph_test.tcl ./build/redis_graph.so

# Full Docker CI (Redis 7.2.11 & Valkey 9.0.5: Normal + ASan + TSan, GTest, TCL, compat, Cluster, chaos, soak)
SOAK_DURATION_SEC=30 bash ci/run_all_envs.sh

# Test against Valkey 9.1 specifically
docker build --build-arg BASE_IMAGE=valkey/valkey:9.1 -f Dockerfile.valkey9 -t gemini-module:valkey91 .
docker run --rm -e SOAK_DURATION_SEC=30 gemini-module:valkey91

# Full-stack 3-module soak smoke test (~60s)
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

- **Module Command Guides**: [gemini-bloom](modules/gemini-bloom/README.md) · [gemini-json](modules/gemini-json/README.md) · [gemini-search](modules/gemini-search/README.md) · [gemini-bitmap](modules/gemini-bitmap/README.md) · [gemini-timeseries](modules/gemini-timeseries/README.md) · [gemini-graph](modules/gemini-graph/README.md)
- **Module Design Docs**: [gemini-bloom](modules/gemini-bloom/DESIGN.md) · [gemini-json](modules/gemini-json/DESIGN.md) · [gemini-search](modules/gemini-search/DESIGN.md) · [gemini-bitmap](modules/gemini-bitmap/DESIGN.md) · [gemini-timeseries](modules/gemini-timeseries/DESIGN.md) · [gemini-graph](modules/gemini-graph/DESIGN.md)
- **Testing, Benchmarks & Soak Guide**: [ci/README.md](ci/README.md) · [GitHub Actions CI/CD](doc/github_actions.md) · [Head-to-Head Benchmark Report](doc/benchmarks/head_to_head_report.md) · [Full-Stack Soak Design](doc/soak/full-stack-soak-design.md)
- **Architecture & Roadmaps**: [Project Roadmap](doc/roadmap.md) · [v1.1 Plan](doc/v1.1-development-plan.md) · [Cluster Scatter-Gather RFC](doc/gemini-search/cluster-scatter-gather-design.md)
- **Release Notes**: [CHANGELOG.md](CHANGELOG.md)
