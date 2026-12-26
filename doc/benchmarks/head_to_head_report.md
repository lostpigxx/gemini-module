# Head-to-Head Benchmark Report (`gemini-module` on Valkey 9.1.1 · `9466b31`)

> Generated: `2026-12-26 09:50:47 CST`  
> Server: `Valkey server v=9.1.1 sha=00000000:0 malloc=jemalloc-5.3.0 bits=64 build=37a23674462732a2`  
> Environment: `Apple M5 Pro` · Container kernel `Linux 7.2.12-orbstack-00394-gbecdd6130068 aarch64` · `jemalloc-5.3.0` · Linux `127.0.0.1` loopback (`--network container`)  
> Raw data: [head_to_head_results.json](head_to_head_results.json) · Reproducible script: [ci/head_to_head_bench.py](../../ci/head_to_head_bench.py)

**All 9 Modules**: [1. `gemini-bloom`](#1-gemini-bloom) · [2. `gemini-json`](#2-gemini-json) · [3. `gemini-search`](#3-gemini-search) · [4. `gemini-bitmap`](#4-gemini-bitmap) · [5. `gemini-timeseries`](#5-gemini-timeseries) · [6. `gemini-graph`](#6-gemini-graph) · [7. `gemini-ratelimit`](#7-gemini-ratelimit) · [8. `gemini-queue`](#8-gemini-queue) · [9. `gemini-crdt` & `crdt-syncer`](#9-gemini-crdt--rust-crdt-syncer) · [Hotspots](#10-measured-performance-hotspots--watchlist)

## Reproduce

```bash
# Full 9-module Valkey 9.1.1 suite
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
| **gemini-bloom (Valkey 9.1.1)** | 92,662.5 (0.037 ms) | 102,659.6 (0.024 ms) | 68,757.1 (0.080 ms) | 0.210 MB |
| Valkey Bloom 1.0.1 | 73,078.0 (0.022 ms) | 73,986.2 (0.020 ms) | 72,827.6 (0.021 ms) | 0.178 MB |
| RedisBloom 2.6.25 | 74,931.9 (0.021 ms) | 75,449.3 (0.021 ms) | 75,005.5 (0.021 ms) | 0.188 MB |
| Redis Stack | 69,992.4 (0.028 ms) | 69,442.2 (0.025 ms) | 69,018.8 (0.027 ms) | 0.182 MB |

---

## 2. `gemini-json`

![JSON Comparison](json_comparison.svg)

Dataset: 10,000 nested documents + 100k-int Typed Numeric Array.

| Engine | `JSON.SET` QPS (P99) | `JSON.GET $.path` QPS (P99) | JSONPath Filter QPS (P99) | 10k Docs Mem Δ | 100k Int Array Mem Δ |
|---|---:|---:|---:|---:|---:|
| **gemini-json (Valkey 9.1.1)** | 84,799.9 (0.023 ms) | 99,149.8 (0.023 ms) | 98,854.7 (0.021 ms) | 5.04 MB | **0.76 MB** |
| Valkey JSON 1.0.2 | 64,300.8 (0.023 ms) | 68,283.5 (0.021 ms) | 65,924.0 (0.022 ms) | 5.60 MB | **1.75 MB** |
| Redis Stack | 57,364.2 (0.031 ms) | 61,933.9 (0.031 ms) | 58,789.3 (0.029 ms) | 10.90 MB | **1.38 MB** |

---

## 3. `gemini-search`

### 3.1 Vector Search: `QPS @ Recall@10` & Filtered HNSW

![Vector QPS vs Recall](vector_qps_recall.svg)

| Engine / Variant | Index Speed | `used_memory` Δ | `ef=32` QPS / Recall@10 / P99 | `ef=64` QPS / Recall@10 / P99 | `ef=128` QPS / Recall@10 / P99 | Filtered KNN (`ef=64`) QPS (P99) |
|---|---:|---:|---:|---:|---:|---:|
| **gemini-search (FP32)** | 8,319 docs/s | 16.99 MB | 13,099 / 0.5652 / 0.14ms | 11,076 / 0.7580 / 0.13ms | 7,916 / 0.9128 / 0.16ms | 9,478 (0.14ms) |
| **gemini-search (SQ8)** | 6,482 docs/s | 9.56 MB | 11,244 / 0.5712 / 0.23ms | 8,591 / 0.7564 / 0.28ms | 6,670 / 0.9060 / 0.18ms | 8,989 (0.15ms) |
| **gemini-search (BQ+FP16)** | 11,771 docs/s | 10.79 MB | 14,218 / 0.4456 / 0.10ms | 8,170 / 0.6100 / 0.16ms | 5,425 / 0.7656 / 0.23ms | 12,861 (0.10ms) |
| **gemini-search (RaBitQ)** | 10,326 docs/s | 8.60 MB | 26,167 / 0.2072 / 0.07ms | 18,977 / 0.2408 / 0.08ms | 11,821 / 0.2468 / 0.15ms | 13,025 (0.12ms) |
| **gemini-search (RaBitQ+FP16)** | 10,270 docs/s | 10.24 MB | 11,880 / 0.7092 / 0.12ms | 7,131 / 0.8680 / 0.20ms | 4,557 / 0.9512 / 0.29ms | 12,248 (0.12ms) |
| Valkey Search 1.0.3 (FP32) | 3,352 docs/s | 20.80 MB | 7,135 / 0.4744 / 0.18ms | 5,206 / 0.6844 / 0.27ms | 3,325 / 0.8592 / 0.41ms | 1,036 (1.36ms) |
| Redis Stack (FP32) | 8,817 docs/s | 15.25 MB | 12,435 / 0.4744 / 0.11ms | 9,974 / 0.6844 / 0.15ms | 7,318 / 0.8592 / 0.18ms | 6,094 (0.21ms) |

### 3.2 Full-Text BM25, `FT.HYBRID` & `FT.AGGREGATE`

> Note: `valkey-search 1.0.3` (in `valkey/valkey-bundle:9.0`) currently supports `VECTOR`, `TAG`, and `NUMERIC` fields only (`TEXT`, `FT.HYBRID`, and `FT.AGGREGATE` are not yet supported).

| Engine | Index Throughput | `used_memory` Δ | BM25 Single QPS (P99) | BM25 + TAG QPS (P99) | `FT.AGGREGATE` QPS (P99) | `FT.HYBRID` RRF QPS (P99) |
|---|---:|---:|---:|---:|---:|---:|
| **gemini-search (Valkey 9.1.1)** | 6,729 docs/s | 39.92 MB | 23,821.5 (0.09 ms) | 13,093.8 (0.11 ms) | 5,056.7 (0.30 ms) | 609.9 (1.99 ms) |
| Redis Stack | 7,526 docs/s | 28.74 MB | 8,037.0 (0.18 ms) | 5,111.2 (0.28 ms) | 1,265.0 (1.42 ms) | — |

### 3.3 3-Node Cluster Scaling (6 Concurrent Workers)

![Cluster Scaling](cluster_scaling.svg)

| Engine | Workload | 1-Node QPS (P99) | 3-Node Cluster QPS (P99) | Scaling |
|---|---|---:|---:|---:|
| **gemini-search (Valkey 9.1.1)** | HNSW KNN (`ef=64`) | 34,635.5 (0.44 ms) | 17,663.1 (0.77 ms) | **0.51×** |
| **gemini-search (Valkey 9.1.1)** | Filtered KNN (`ef=64`) | 33,268.0 (0.43 ms) | 22,852.4 (0.53 ms) | **0.69×** |
| **gemini-search (Valkey 9.1.1)** | BM25 Full-Text | 13,636.0 (0.71 ms) | 10,324.8 (1.43 ms) | **0.76×** |
| **gemini-search (Valkey 9.1.1)** | `FT.HYBRID` RRF | 4,738.3 (2.58 ms) | 2,140.1 (8.47 ms) | **0.45×** |
| **gemini-search (Valkey 9.1.1)** | `FT.AGGREGATE` Map-Reduce | 3,917.7 (3.96 ms) | 3,263.2 (4.49 ms) | **0.83×** |
| Valkey Search 1.0.3 | HNSW KNN (`ef=64`) | 15,444.5 (1.06 ms) | 4,620.5 (1.37 ms) | 0.30× |
| Valkey Search 1.0.3 | Filtered KNN (`ef=64`) | 4,385.2 (2.90 ms) | 2,258.3 (1.93 ms) | 0.51× |

---

## 4. `gemini-bitmap` (vs Redis Native Bitmap)

![Bitmap Comparison](bitmap_comparison.svg)

### Throughput on 1M-bit Dense Sets (Same Valkey 9.1.1 + `jemalloc` Container)

| Operation | **`gemini-bitmap` (`RB.*`)** QPS (P99) | **Valkey Native** QPS (P99) | Speedup |
|---|---:|---:|---:|
| Point Write (`RB.ADD` vs `SETBIT`) | **110,309.3** (0.019 ms) | 112,219.8 (0.017 ms) | **0.98×** |
| Point Read (`RB.GET` vs `GETBIT`) | **113,253.1** (0.018 ms) | 114,132.9 (0.018 ms) | **0.99×** |
| Cardinality (`RB.CARD` vs `BITCOUNT`) | **122,020.8** (0.015 ms) | 103,903.0 (0.018 ms) | **1.17×** |
| Intersection Count (`RB.OPCARD AND` vs `BITOP AND` + `BITCOUNT`) | **83,603.3** (0.023 ms) | 49,782.7 (0.033 ms) | **1.68×** |
| Materialized AND (`RB.OP AND` vs `BITOP AND`) | **44,965.0** (0.034 ms) | 61,583.0 (0.026 ms) | **0.73×** |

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

| Operation | **`gemini-timeseries` (Valkey 9.1.1)** QPS (P99) | **RedisTimeSeries (Redis Stack 7.2.0)** QPS (P99) | Speedup |
|---|---:|---:|---:|
| Single Write (`TS.ADD`) | **102,917.7** (0.022 ms) | 69,069.7 (0.031 ms) | **1.49×** |
| Latest Read (`TS.GET`) | **110,249.6** (0.019 ms) | 72,067.0 (0.021 ms) | **1.53×** |
| Batch Write (`TS.MADD` × 50 samples/call) | **13,999.7** (0.104 ms) · 700k samples/s | 11,012.4 (0.117 ms) · 551k samples/s | **1.27×** |
| Range Scan (`TS.RANGE`, 1,000-sample window) | **1,291.4** (0.875 ms) | 876.5 (1.312 ms) | **1.47×** |
| Full Aggregation (`TS.RANGE AGGREGATION avg`, 100k → 100 buckets) | **1,737.9** (0.644 ms) | 1,234.3 (0.890 ms) | **1.41×** |
| Multi-Series Label Query (`TS.MRANGE AGGREGATION avg`, 50 series) | **1,133.0** (0.945 ms) | 855.1 (1.231 ms) | **1.32×** |

### Compression & Memory Footprint

| Metric | **`gemini-timeseries` (Valkey 9.1.1)** | **RedisTimeSeries** | Diff |
|---|---:|---:|---:|
| 100k-sample series (`MEMORY USAGE`) | **684.7 KB** | 729.5 KB | -6.1% |
| Compression density (`bytes / sample`) | **7.01 B/sample** | 7.47 B/sample | 1.07× |
| 50 labeled series × 1k samples (`used_memory` Δ) | **0.45 MB** | 0.48 MB | -6.3% |

---

## 6. `gemini-graph` (vs Lua Set-BFS)

![Graph Comparison](graph_comparison.svg)

Dataset: 5,000 nodes, 25,000 bi-temporal edges (1,000 superseded at T2).

| Operation | **`gemini-graph` (Valkey 9.1.1)** QPS (P50 / P99) | **Lua Set-BFS Baseline** QPS (P99) | Speedup |
|---|---:|---:|---:|
| `G.NODE.SET` | **79,534.2** (0.012 / 0.027 ms) | — | — |
| `G.EDGE.ADD` | **83,506.9** (0.011 / 0.022 ms) | — | — |
| `G.EDGE.SUPERSEDE` | **88,234.7** (0.011 / 0.020 ms) | — | — |
| `G.NEIGHBORS` (`CURRENT`) | **44,660.0** (0.022 / 0.034 ms) | — | — |
| `G.NEIGHBORS` (`AT <ts>`) | **42,954.5** (0.023 / 0.034 ms) | — | — |
| `G.SHORTESTPATH` (BFS) | **25,288.2** (0.040 / 0.052 ms) | — | — |
| `G.SHORTESTPATH` (`WEIGHTED`) | **10,315.0** (0.098 / 0.129 ms) | — | — |
| `G.PPR` (Unit, 3 seeds, 20 iters) | **2,248.3** (0.440 / 0.504 ms) | — | — |
| `G.PPR` (`WEIGHTED_SEEDS`, 3 seeds) | **2,064.7** (0.446 / 0.784 ms) | — | — |
| `G.SUBGRAPH` Full (3 seeds, d=2, max 50n/100e) | **4,331.6** (0.228 / 0.272 ms) | 8,929.8 (0.145 ms) | **0.49×** |
| `G.SUBGRAPH COMPACT` (3 seeds, d=2, max 50n/100e) | **11,504.0** (0.085 / 0.115 ms) | 8,929.8 (0.145 ms) | **1.29×** |

- **Memory (`MEMORY USAGE` vs native Sets)**: `gemini-graph` single key = **5.715 MB** (includes bi-temporal intervals, dual IN/OUT adjacency & properties) vs Lua adjacency Sets = **0.442 MB**.

---

## 7. `gemini-ratelimit` (vs Production EVALSHA Lua)

![RateLimit Comparison](ratelimit_comparison.svg)

| Workload | **`gemini-ratelimit` (`RL.*`)** QPS (P50 / P99) | **EVALSHA Lua Baseline** QPS (P99) | Speedup |
|---|---:|---:|---:|
| Single-Rule GCRA (`RL.THROTTLE` vs Lua GCRA) | **66,945.9** (0.012 / 0.061 ms) | 57,877.0 (0.050 ms) | **1.16×** |
| 3D AI Gateway (`RL.ACQUIRE` + `RL.SETTLE` vs 3-key Lua) | **21,030.5** (0.038 / 0.140 ms) | 24,946.9 (0.090 ms) | **0.84×** |
| Read-only Simulation (`RL.PEEK`) | **44,867.4** (0.020 / 0.053 ms) | — | — |

- **Multi-Tenant Memory (5,000 tenants × 3 rules + 2 leases)**: `gemini-ratelimit` = **5.652 MB** vs 3-key Lua = **1.135 MB** (**0.20× smaller**).

### Active Concurrency Lease Scaling Probe (Single Key)

| Active Leases | `RL.ACQUIRE` Allow QPS (P99) | `RL.ACQUIRE` Reject-Conc QPS (P99) | `RL.INFO` QPS (P99) | `MEMORY USAGE` |
|---:|---:|---:|---:|---:|
| 100 | 54,847.7 (0.026 ms) | 59,555.0 (0.024 ms) | 40,618.3 (0.029 ms) | 55.1 KB |
| 1,000 | 56,555.2 (0.023 ms) | 61,534.7 (0.022 ms) | 39,184.8 (0.042 ms) | 365.4 KB |
| 3,500 | 54,577.2 (0.028 ms) | 61,474.0 (0.024 ms) | 39,979.4 (0.034 ms) | 1360.3 KB |

---

## 8. `gemini-queue` (vs BullMQ-Style Multi-Key Lua)

![Queue Comparison](queue_comparison.svg)

| Workload | **`gemini-queue` (`Q.*`)** Throughput (P50 / P99) | **BullMQ-Style Lua** Throughput (P99) | Speedup |
|---|---:|---:|---:|
| 1-Job Lifecycle (`ENQUEUE`→`DEQUEUE`→`ACK`) | **23,034.8 cycles/s** (0.041 / 0.080 ms) | 21,171.7 cycles/s (0.088 ms) | **1.09×** |
| Batch Dequeue (`COUNT 16`) | **248,826 jobs/s** (0.062 / 0.096 ms) | 314,061 jobs/s (0.079 ms) | **0.79×** |
| 5-Node AI Agent DAG (`plan→[t1,t2,t3]→sum`) | **35,784 jobs/s** (7,156.7 DAGs/s, P99 0.208 ms) | 28,762 jobs/s (5,752.5 DAGs/s, P99 0.253 ms) | **1.24×** |

- **Delayed Burst Promotion (`Q.TICK LIMIT 256`)**: promoted **3,897** simultaneous jobs in **0.0004 s** (**10,223,839 jobs/s**, tick P50=0.020 ms, P99=0.055 ms).

### Backlog Depth Scaling & Memory Footprint

| Depth | `Q.ENQUEUE` QPS (P99) | `Q.DEQUEUE` QPS (P99) | `Q.INFO` QPS (P99) | `gemini-queue` Mem | BullMQ-Style Lua Mem |
|---:|---:|---:|---:|---:|---:|
| 1,000 | 77,446.3 (0.021 ms) | 71,770.1 (0.019 ms) | 54,436.4 (0.035 ms) | **0.298 MB** | 0.177 MB |
| 10,000 | 76,720.0 (0.024 ms) | 68,050.4 (0.030 ms) | 56,719.3 (0.037 ms) | **3.983 MB** | 1.640 MB |
| 30,000 | 73,632.9 (0.024 ms) | 66,025.5 (0.030 ms) | 57,157.0 (0.025 ms) | **9.275 MB** | 5.825 MB |

---

## 9. `gemini-crdt` & Rust `crdt-syncer`

### Single-Node CRDT Ops vs Valkey Native & Delta Protocol

| Operation | **`gemini-crdt` (`CRDT.*`)** QPS (P50 / P99) | **Valkey Native** QPS (P99) | Overhead / Ratio |
|---|---:|---:|---:|
| Counter (`CRDT.COUNTER.INCRBY` vs `INCRBY`) | **77,977.6** (0.011 / 0.058 ms) | 100,019.2 (0.028 ms) | 0.78× |
| Set Add (`CRDT.SET.ADD` vs `SADD`) | **69,819.6** (0.011 / 0.053 ms) | 97,977.5 (0.031 ms) | 0.71× |
| Map Set (`CRDT.MAP.SET` vs `HSET`) | **60,754.8** (0.013 / 0.068 ms) | 94,089.8 (0.025 ms) | 0.65× |
| `CRDT.DELTA` (100 missing events, 1665 B) | **36,761.9** (0.025 / 0.080 ms) | — | — |
| `CRDT.MERGE` (fresh 1-event delta) | **77,583.8** (0.012 / 0.027 ms) | — | — |

### Tombstone Accumulation & `CRDT.GC` Impact (3,200 tombstones / 4,000 added)

- `CRDT.GC FLOOR` took **0.303 ms**: `MEMORY USAGE` **410.1 KB → 132.8 KB** (-67.6%), `CRDT.DELTA` payload **81,677 B → 14,497 B**, `CRDT.DELTA` QPS **2,689.1 → 3,326.4** (P99 0.643 → 3.002 ms).

### Cross-DC Sync Throughput: Rust `gemini-crdt-syncer` vs Python Reference

![CRDT Syncer Comparison](crdt_syncer_comparison.svg)

| Syncer & Transport | Keys Synced | Elapsed | Throughput | Speedup vs Python |
|---|---:|---:|---:|---:|
| Python (Direct RESP) | 3,000 | 0.223 s | **13,473.5 keys/s** | 1.00× (baseline) |
| Rust (Direct Pipeline) | 3,000 | 0.045 s | **66,079.7 keys/s** | **4.90×** |
| Python (HTTP/1.1) | 3,000 | 127.529 s | **23.5 keys/s** | 1.00× (baseline) |
| Rust (HTTP/2 Batch+zstd) | 3,000 | 0.043 s | **69,677.8 keys/s** | **2965.01×** |

- **Rust `redb` Checkpoint Incremental Resume** (1,500 total keys, 100 mutated): cold sync **0.051 s** → incremental restart resume **0.027 s**, `full_deltas_served` on resume = **0**.

---

## 10. Measured Performance Hotspots & Watchlist

- **`gemini-ratelimit` lease scaling (100 → 3500 active leases)**: `RL.ACQUIRE` reject-conc P99 `0.024 ms → 0.024 ms` (1.00×), `RL.INFO` P99 `0.029 ms → 0.034 ms` (1.17×).
- **`gemini-queue` backlog depth (1,000 → 30,000 jobs)**: `Q.ENQUEUE` P99 `0.021 → 0.024 ms` (1.14×), `Q.DEQUEUE` P99 `0.019 → 0.030 ms` (1.58×); memory at 30,000: `9.275 MB` vs Lua `5.825 MB`.
- **`gemini-crdt` tombstone amplification (3,200 tombstones)**: before `CRDT.GC`, `CRDT.DELTA` P99 is `0.643 ms` (81,677 B) vs `3.002 ms` (14,497 B) after GC.
- **`gemini-graph` traversal latency**: `G.PPR` weighted P99 `0.784 ms` vs unit-weight `0.504 ms`; `G.SUBGRAPH d=2` P99 `0.272 ms` vs Lua Set-BFS `0.145 ms`.
