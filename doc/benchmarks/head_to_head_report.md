# Head-to-Head Benchmark Report (`gemini-module` on Valkey 9.1.5 · `148d352`)

> Generated: `2026-12-26 15:30:49 CST`<br>
> Server: `Valkey server v=9.1.5 sha=00000000:0 malloc=jemalloc-5.3.0 bits=64 build=fa6800e3aed42924`<br>
> Environment: `Apple M5 Pro` · Container kernel `Linux 7.2.12-orbstack-00394-gbecdd6130068 aarch64` · `jemalloc-5.3.0` · Linux `127.0.0.1` loopback (`--network container`)<br>
> Raw data: [head_to_head_results.json](head_to_head_results.json) · Reproducible script: [ci/head_to_head_bench.py](../../ci/head_to_head_bench.py)

**All 9 Modules**: [1. `gemini-bloom`](#1-gemini-bloom) · [2. `gemini-json`](#2-gemini-json) · [3. `gemini-search`](#3-gemini-search) · [4. `gemini-bitmap`](#4-gemini-bitmap) · [5. `gemini-timeseries`](#5-gemini-timeseries) · [6. `gemini-graph`](#6-gemini-graph) · [7. `gemini-ratelimit`](#7-gemini-ratelimit) · [8. `gemini-queue`](#8-gemini-queue) · [9. `gemini-crdt` & `crdt-syncer`](#9-gemini-crdt--rust-crdt-syncer) · [Hotspots](#10-measured-performance-hotspots--watchlist)

## Reproduce

```bash
# Full 9-module Valkey 9.1.5 suite
python3 ci/head_to_head_bench.py --redis-stack-image redis/redis-stack-server:7.2.0-v18

# Single-module incremental runs
python3 ci/head_to_head_bench.py --only-ratelimit --only-queue --only-crdt --only-graph
```

---

## 1. `gemini-bloom`

![Bloom Filter Comparison](bloom_comparison.svg)

Dataset: Scalable Bloom Filter (`cap=100,000`, `err=0.01`, 50,000 items loaded).

| Engine | `BF.ADD` QPS (P99) | `BF.EXISTS` Hit QPS (P99) | `BF.EXISTS` Miss QPS (P99) | `used_memory` Δ |
|---|---:|---:|---:|---:|
| **gemini-bloom (Valkey 9.1.5)** | 92,445.0 (0.032 ms) | 93,087.3 (0.035 ms) | 79,426.6 (0.047 ms) | 0.208 MB |
| Valkey Bloom 1.0.1 | 106,305.4 (0.019 ms) | 110,184.5 (0.014 ms) | 112,196.0 (0.015 ms) | 0.178 MB |
| RedisBloom 2.6.25 | 102,231.1 (0.024 ms) | 105,508.9 (0.024 ms) | 71,192.5 (0.053 ms) | 0.209 MB |
| Redis Stack | 113,670.2 (0.017 ms) | 113,311.9 (0.016 ms) | 113,846.4 (0.015 ms) | 0.182 MB |

---

## 2. `gemini-json`

![JSON Comparison](json_comparison.svg)

Dataset: 10,000 nested documents + 100k-int Typed Numeric Array.

| Engine | `JSON.SET` QPS (P99) | `JSON.GET $.path` QPS (P99) | JSONPath Filter QPS (P99) | 10k Docs Mem Δ | 100k Int Array Mem Δ |
|---|---:|---:|---:|---:|---:|
| **gemini-json (Valkey 9.1.5)** | 81,406.1 (0.031 ms) | 71,466.9 (0.061 ms) | 67,762.1 (0.067 ms) | 5.04 MB | **0.76 MB** |
| Valkey JSON 1.0.2 | 92,938.1 (0.018 ms) | 98,987.1 (0.022 ms) | 95,450.6 (0.020 ms) | 5.60 MB | **1.75 MB** |
| Redis Stack | 90,272.6 (0.018 ms) | 101,964.5 (0.016 ms) | 91,285.4 (0.020 ms) | 10.90 MB | **1.38 MB** |

---

## 3. `gemini-search`

### 3.1 Vector Search: `QPS @ Recall@10` & Filtered HNSW

![Vector QPS vs Recall](vector_qps_recall.svg)

| Engine / Variant | Index Speed | `used_memory` Δ | `ef=32` QPS / Recall@10 / P99 | `ef=64` QPS / Recall@10 / P99 | `ef=128` QPS / Recall@10 / P99 | Filtered KNN (`ef=64`) QPS (P99) |
|---|---:|---:|---:|---:|---:|---:|
| **gemini-search (FP32)** | 7,225 docs/s | 16.99 MB | 9,653 / 0.5652 / 0.23ms | 5,714 / 0.7580 / 0.56ms | 6,164 / 0.9128 / 0.29ms | 7,426 (0.26ms) |
| **gemini-search (SQ8)** | 5,935 docs/s | 9.09 MB | 7,761 / 0.5712 / 0.30ms | 6,152 / 0.7564 / 0.38ms | 5,870 / 0.9060 / 0.37ms | 8,187 (0.25ms) |
| **gemini-search (BQ+FP16)** | 9,892 docs/s | 10.60 MB | 12,940 / 0.4456 / 0.13ms | 7,263 / 0.6100 / 0.28ms | 4,744 / 0.7656 / 0.34ms | 10,772 (0.16ms) |
| **gemini-search (RaBitQ)** | 9,758 docs/s | 13.07 MB | 23,213 / 0.2072 / 0.11ms | 18,029 / 0.2408 / 0.10ms | 11,547 / 0.2468 / 0.17ms | 10,093 (0.29ms) |
| **gemini-search (RaBitQ+FP16)** | 9,916 docs/s | 9.95 MB | 11,649 / 0.7092 / 0.13ms | 6,496 / 0.8680 / 0.26ms | 4,294 / 0.9512 / 0.37ms | 10,674 (0.17ms) |
| Valkey Search 1.0.3 (FP32) | 3,179 docs/s | 20.75 MB | 7,534 / 0.4744 / 0.17ms | 5,585 / 0.6844 / 0.22ms | 3,874 / 0.8592 / 0.29ms | 1,074 (1.28ms) |
| Redis Stack (FP32) | 8,062 docs/s | 15.24 MB | 11,326 / 0.4744 / 0.23ms | 12,223 / 0.6844 / 0.19ms | 8,633 / 0.8592 / 0.24ms | 4,299 (0.56ms) |

### 3.2 Full-Text BM25, `FT.HYBRID` & `FT.AGGREGATE`

> Note: `valkey-search 1.0.3` (in `valkey/valkey-bundle:9.0`) currently supports `VECTOR`, `TAG`, and `NUMERIC` fields only (`TEXT`, `FT.HYBRID`, and `FT.AGGREGATE` are not yet supported).

| Engine | Index Throughput | `used_memory` Δ | BM25 Single QPS (P99) | BM25 + TAG QPS (P99) | `FT.AGGREGATE` QPS (P99) | `FT.HYBRID` RRF QPS (P99) |
|---|---:|---:|---:|---:|---:|---:|
| **gemini-search (Valkey 9.1.5)** | 6,636 docs/s | 39.92 MB | 22,314.6 (0.09 ms) | 12,954.4 (0.10 ms) | 4,934.4 (0.30 ms) | 568.7 (2.19 ms) |
| Redis Stack | 4,910 docs/s | 28.74 MB | 6,402.7 (0.36 ms) | 4,375.9 (0.44 ms) | 1,297.8 (1.70 ms) | — |

### 3.3 3-Node Cluster Scaling (6 Concurrent Workers)

![Cluster Scaling](cluster_scaling.svg)

| Engine | Workload | 1-Node QPS (P99) | 3-Node Cluster QPS (P99) | Scaling |
|---|---|---:|---:|---:|
| **gemini-search (Valkey 9.1.5)** | HNSW KNN (`ef=64`) | 31,545.1 (0.54 ms) | 17,403.5 (0.73 ms) | **0.55×** |
| **gemini-search (Valkey 9.1.5)** | Filtered KNN (`ef=64`) | 28,647.5 (0.54 ms) | 17,959.3 (0.71 ms) | **0.63×** |
| **gemini-search (Valkey 9.1.5)** | BM25 Full-Text | 13,557.3 (0.71 ms) | 9,617.5 (1.58 ms) | **0.71×** |
| **gemini-search (Valkey 9.1.5)** | `FT.HYBRID` RRF | 5,349.3 (2.08 ms) | 2,559.5 (3.90 ms) | **0.48×** |
| **gemini-search (Valkey 9.1.5)** | `FT.AGGREGATE` Map-Reduce | 4,778.6 (2.31 ms) | 3,461.2 (3.38 ms) | **0.72×** |
| Valkey Search 1.0.3 | HNSW KNN (`ef=64`) | 18,358.5 (0.96 ms) | 8,704.6 (1.52 ms) | 0.47× |
| Valkey Search 1.0.3 | Filtered KNN (`ef=64`) | 4,341.6 (2.95 ms) | 3,059.7 (3.96 ms) | 0.70× |

---

## 4. `gemini-bitmap` (vs Redis Native Bitmap)

![Bitmap Comparison](bitmap_comparison.svg)

### Throughput on 1M-bit Dense Sets (Same Valkey 9.1.5 + `jemalloc` Container)

| Operation | **`gemini-bitmap` (`RB.*`)** QPS (P99) | **Valkey Native** QPS (P99) | Speedup |
|---|---:|---:|---:|
| Point Write (`RB.ADD` vs `SETBIT`) | **107,023.8** (0.020 ms) | 108,853.1 (0.019 ms) | **0.98×** |
| Point Read (`RB.GET` vs `GETBIT`) | **111,015.4** (0.019 ms) | 113,384.4 (0.017 ms) | **0.98×** |
| Cardinality (`RB.CARD` vs `BITCOUNT`) | **121,891.5** (0.015 ms) | 102,605.4 (0.018 ms) | **1.19×** |
| Intersection Count (`RB.OPCARD AND` vs `BITOP AND` + `BITCOUNT`) | **82,640.4** (0.022 ms) | 49,663.8 (0.031 ms) | **1.66×** |
| Materialized AND (`RB.OP AND` vs `BITOP AND`) | **45,112.1** (0.031 ms) | 60,848.2 (0.025 ms) | **0.74×** |

### Memory Footprint (`MEMORY USAGE`)

| Dataset | **`gemini-bitmap`** | **Redis Native Bitmap** | Savings |
|---|---:|---:|---:|
| Dense 1M bits (500k set in `[0, 1M)`) | **160 KB** | 128 KB | 0.80× (parity) |
| Sparse 10k bits in 100M ID space | **83.8 KB** | 12.00 MB | **147× smaller** |
| Contiguous Range 10M bits (`[0, 10M)`) | **6.5 KB** | 1.25 MB | **198× smaller** |
| 64-bit Snowflake IDs (10k bits up to `2^62 + 10^12`) | **508 KB** | Unsupported (`> 2^32` error) | **Native 64-bit** |

---

## 5. `gemini-timeseries` (vs `RedisTimeSeries`)

![TimeSeries Comparison](timeseries_comparison.svg)

### Throughput & Latency (Gorilla Compressed, 100k-sample series + 50 labeled series)

| Operation | **`gemini-timeseries` (Valkey 9.1.5)** QPS (P99) | **RedisTimeSeries (Redis Stack 7.2.0)** QPS (P99) | Speedup |
|---|---:|---:|---:|
| Single Write (`TS.ADD`) | **98,124.6** (0.023 ms) | 83,890.1 (0.055 ms) | **1.17×** |
| Latest Read (`TS.GET`) | **103,489.1** (0.021 ms) | 94,117.9 (0.046 ms) | **1.10×** |
| Batch Write (`TS.MADD` × 50 samples/call) | **13,350.3** (0.151 ms) · 668k samples/s | 12,446.7 (0.215 ms) · 622k samples/s | **1.07×** |
| Range Scan (`TS.RANGE`, 1,000-sample window) | **1,271.5** (1.131 ms) | 1,427.3 (1.058 ms) | **0.89×** |
| Full Aggregation (`TS.RANGE AGGREGATION avg`, 100k → 100 buckets) | **1,711.3** (0.869 ms) | 1,088.3 (2.653 ms) | **1.57×** |
| Multi-Series Label Query (`TS.MRANGE AGGREGATION avg`, 50 series) | **1,087.2** (1.298 ms) | 950.2 (4.381 ms) | **1.14×** |

### Compression & Memory Footprint

| Metric | **`gemini-timeseries` (Valkey 9.1.5)** | **RedisTimeSeries** | Diff |
|---|---:|---:|---:|
| 100k-sample series (`MEMORY USAGE`) | **684.7 KB** | 729.5 KB | -6.1% |
| Compression density (`bytes / sample`) | **7.01 B/sample** | 7.47 B/sample | 1.07× |
| 50 labeled series × 1k samples (`used_memory` Δ) | **0.45 MB** | 0.47 MB | -6.1% |

---

## 6. `gemini-graph` (vs Lua Set-BFS)

![Graph Comparison](graph_comparison.svg)

Dataset: 5,000 nodes, 25,000 bi-temporal edges (1,000 superseded at T2).
All 5,000 outgoing neighbor sets matched after supersession. Full, COMPACT and Lua returned identical node IDs and directed endpoint pairs for all 1,200 seed triples before timing. The returned metadata differs. COMPACT includes edge types and Lua returns endpoint pairs.

| Operation | **`gemini-graph` (Valkey 9.1.5)** QPS (P50 / P99) | **Lua Set-BFS Baseline** QPS (P99) | Speedup |
|---|---:|---:|---:|
| `G.NODE.SET` | **49,241.5** (0.013 / 0.120 ms) | — | — |
| `G.EDGE.ADD` | **50,900.4** (0.014 / 0.116 ms) | — | — |
| `G.EDGE.SUPERSEDE` | **77,378.5** (0.012 / 0.040 ms) | — | — |
| `G.NEIGHBORS` (`CURRENT`) | **40,479.1** (0.023 / 0.075 ms) | — | — |
| `G.NEIGHBORS` (`AT <ts>`) | **39,218.8** (0.023 / 0.083 ms) | — | — |
| `G.SHORTESTPATH` (BFS) | **20,266.2** (0.046 / 0.155 ms) | — | — |
| `G.SHORTESTPATH` (`WEIGHTED`) | **7,502.9** (0.121 / 0.359 ms) | — | — |
| `G.PPR` (Unit, 3 seeds, 20 iters) | **1,863.1** (0.499 / 0.951 ms) | — | — |
| `G.PPR` (`WEIGHTED_SEEDS`, 3 seeds) | **1,288.6** (0.596 / 2.200 ms) | — | — |
| `G.SUBGRAPH` Full (3 seeds, d=2, max 100n/100e) | **2,152.1** (0.435 / 0.824 ms) | 4,991.0 (0.444 ms) | **0.43×** |
| `G.SUBGRAPH COMPACT` (3 seeds, d=2, max 100n/100e) | **5,778.4** (0.155 / 0.367 ms) | 4,991.0 (0.444 ms) | **1.16×** |

- **Memory (`MEMORY USAGE` vs native Sets)**: `gemini-graph` single key = **5.715 MB** (includes bi-temporal intervals, dual IN/OUT adjacency & properties) vs Lua adjacency Sets = **0.467 MB**.

---

## 7. `gemini-ratelimit` (vs Production EVALSHA Lua)

![RateLimit Comparison](ratelimit_comparison.svg)

| Workload | **`gemini-ratelimit` (`RL.*`)** QPS (P50 / P99) | **EVALSHA Lua Baseline** QPS (P99) | Speedup |
|---|---:|---:|---:|
| Single-Rule GCRA (`RL.THROTTLE` vs Lua GCRA) | **63,902.8** (0.013 / 0.074 ms) | 57,189.6 (0.065 ms) | **1.12×** |
| 3D AI Gateway (`RL.ACQUIRE` + `RL.SETTLE` vs 3-key Lua) | **22,298.6** (0.040 / 0.139 ms) | 25,945.5 (0.115 ms) | **0.86×** |
| Read-only Simulation (`RL.PEEK`) | **45,468.2** (0.021 / 0.051 ms) | — | — |

- **Multi-Tenant Memory (5,000 tenants × 3 rules + 2 leases)**: `gemini-ratelimit` = **5.651 MB** vs 3-key Lua = **1.136 MB** (**0.20× smaller**).

### Active Concurrency Lease Scaling Probe (Single Key)

| Active Leases | `RL.ACQUIRE` Allow QPS (P99) | `RL.ACQUIRE` Reject-Conc QPS (P99) | `RL.INFO` QPS (P99) | `MEMORY USAGE` |
|---:|---:|---:|---:|---:|
| 100 | 51,493.1 (0.031 ms) | 57,050.6 (0.027 ms) | 37,505.1 (0.075 ms) | 55.1 KB |
| 1,000 | 52,894.0 (0.039 ms) | 55,020.6 (0.056 ms) | 37,998.8 (0.060 ms) | 365.4 KB |
| 3,500 | 50,488.5 (0.056 ms) | 54,162.6 (0.058 ms) | 35,194.6 (0.093 ms) | 1360.3 KB |

---

## 8. `gemini-queue` (vs BullMQ-Style Multi-Key Lua)

![Queue Comparison](queue_comparison.svg)

| Workload | **`gemini-queue` (`Q.*`)** Throughput (P50 / P99) | **BullMQ-Style Lua** Throughput (P99) | Speedup |
|---|---:|---:|---:|
| 1-Job Lifecycle (`ENQUEUE`→`DEQUEUE`→`ACK`) | **21,389.5 cycles/s** (0.042 / 0.135 ms) | 18,788.8 cycles/s (0.147 ms) | **1.14×** |
| Batch Dequeue (`COUNT 16`) | **235,614 jobs/s** (0.064 / 0.147 ms) | 298,522 jobs/s (0.099 ms) | **0.79×** |
| 5-Node AI Agent DAG (`plan→[t1,t2,t3]→sum`) | **32,134 jobs/s** (6,426.7 DAGs/s, P99 0.284 ms) | 19,710 jobs/s (3,942.0 DAGs/s, P99 0.642 ms) | **1.63×** |

- **Delayed Burst Promotion (`Q.TICK LIMIT 256`)**: promoted **4,000** simultaneous jobs in **0.0005 s** (**7,539,501 jobs/s**, tick P50=0.024 ms, P99=0.086 ms).

### Backlog Depth Scaling & Memory Footprint

| Depth | `Q.ENQUEUE` QPS (P99) | `Q.DEQUEUE` QPS (P99) | `Q.INFO` QPS (P99) | `gemini-queue` Mem | BullMQ-Style Lua Mem |
|---:|---:|---:|---:|---:|---:|
| 1,000 | 67,405.6 (0.051 ms) | 64,813.7 (0.046 ms) | 58,230.8 (0.029 ms) | **0.298 MB** | 0.181 MB |
| 10,000 | 74,007.3 (0.022 ms) | 64,538.1 (0.035 ms) | 43,606.4 (0.094 ms) | **3.983 MB** | 1.635 MB |
| 30,000 | 72,064.3 (0.038 ms) | 67,191.2 (0.022 ms) | 60,660.0 (0.020 ms) | **9.275 MB** | 5.824 MB |

---

## 9. `gemini-crdt` & Rust `crdt-syncer`

### Single-Node CRDT Ops vs Valkey Native & Delta Protocol

| Operation | **`gemini-crdt` (`CRDT.*`)** QPS (P50 / P99) | **Valkey Native** QPS (P99) | Overhead / Ratio |
|---|---:|---:|---:|
| Counter (`CRDT.COUNTER.INCRBY` vs `INCRBY`) | **88,649.8** (0.010 / 0.031 ms) | 102,684.9 (0.026 ms) | 0.86× |
| Set Add (`CRDT.SET.ADD` vs `SADD`) | **84,462.5** (0.011 / 0.030 ms) | 99,992.2 (0.027 ms) | 0.84× |
| Map Set (`CRDT.MAP.SET` vs `HSET`) | **64,358.6** (0.012 / 0.076 ms) | 91,923.7 (0.036 ms) | 0.70× |
| `CRDT.DELTA` (100 missing events, 1665 B) | **35,814.5** (0.025 / 0.096 ms) | — | — |
| `CRDT.MERGE` (fresh 1-event delta) | **73,269.5** (0.012 / 0.039 ms) | — | — |

### Tombstone Accumulation & `CRDT.GC` Impact (3,200 tombstones / 4,000 added)

- `CRDT.GC FLOOR` took **0.441 ms**: `MEMORY USAGE` **410.1 KB → 132.8 KB** (-67.6%), `CRDT.DELTA` payload **81,677 B → 14,497 B**, `CRDT.DELTA` QPS **2,480.0 → 7,402.0** (P99 0.942 → 0.282 ms).

### Cross-DC Sync Throughput: Rust `gemini-crdt-syncer` vs Python Reference

![CRDT Syncer Comparison](crdt_syncer_comparison.svg)

| Syncer & Transport | Keys Synced | Elapsed | Throughput | Speedup vs Python |
|---|---:|---:|---:|---:|
| Python (Direct RESP) | 3,000 | 0.267 s | **11,237.5 keys/s** | 1.00× (baseline) |
| Rust (Direct Pipeline) | 3,000 | 0.052 s | **57,808.6 keys/s** | **5.14×** |
| Python (HTTP/1.1) | 3,000 | 128.060 s | **23.4 keys/s** | 1.00× (baseline) |
| Rust (HTTP/2 Batch+zstd) | 3,000 | 0.049 s | **61,265.6 keys/s** | **2618.19×** |

- **Rust `redb` Checkpoint Incremental Resume** (1,500 total keys, 100 mutated): cold sync **0.047 s** → incremental restart resume **0.028 s**, `full_deltas_served` on resume = **0**.

---

## 10. Measured Performance Hotspots & Watchlist

- **`gemini-ratelimit` lease scaling (100 → 3500 active leases)**: `RL.ACQUIRE` reject-conc P99 `0.027 ms → 0.058 ms` (2.15×), `RL.INFO` P99 `0.075 ms → 0.093 ms` (1.24×).
- **`gemini-queue` backlog depth (1,000 → 30,000 jobs)**: `Q.ENQUEUE` P99 `0.051 → 0.038 ms` (0.75×), `Q.DEQUEUE` P99 `0.046 → 0.022 ms` (0.48×); memory at 30,000: `9.275 MB` vs Lua `5.824 MB`.
- **`gemini-crdt` tombstone amplification (3,200 tombstones)**: before `CRDT.GC`, `CRDT.DELTA` P99 is `0.942 ms` (81,677 B) vs `0.282 ms` (14,497 B) after GC.
- **`gemini-graph` traversal latency**: `G.PPR` weighted P99 `2.200 ms` vs unit-weight `0.951 ms`; `G.SUBGRAPH d=2` P99 `0.824 ms` vs Lua Set-BFS `0.444 ms`.
