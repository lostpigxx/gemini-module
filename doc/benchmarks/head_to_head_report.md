# Head-to-Head Benchmark Report (`gemini-module` on Valkey 9.1.1 · `6578f27`)

> Generated: `2026-12-26 11:58:13 CST`<br>
> Server: `Valkey server v=9.1.1 sha=00000000:0 malloc=jemalloc-5.3.0 bits=64 build=37a23674462732a2`<br>
> Environment: `Apple M5 Pro` · Container kernel `Linux 7.2.12-orbstack-00394-gbecdd6130068 aarch64` · `jemalloc-5.3.0` · Linux `127.0.0.1` loopback (`--network container`)<br>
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
| **gemini-bloom (Valkey 9.1.1)** | 114,140.3 (0.017 ms) | 114,357.7 (0.013 ms) | 115,830.5 (0.012 ms) | 0.209 MB |
| Valkey Bloom 1.0.1 | 114,213.5 (0.015 ms) | 117,285.1 (0.012 ms) | 118,265.8 (0.012 ms) | 0.179 MB |
| RedisBloom 2.6.25 | 118,768.6 (0.014 ms) | 120,053.4 (0.012 ms) | 120,787.1 (0.011 ms) | 0.208 MB |
| Redis Stack | 119,856.3 (0.015 ms) | 121,229.8 (0.012 ms) | 121,625.5 (0.012 ms) | 0.182 MB |

---

## 2. `gemini-json`

![JSON Comparison](json_comparison.svg)

Dataset: 10,000 nested documents + 100k-int Typed Numeric Array.

| Engine | `JSON.SET` QPS (P99) | `JSON.GET $.path` QPS (P99) | JSONPath Filter QPS (P99) | 10k Docs Mem Δ | 100k Int Array Mem Δ |
|---|---:|---:|---:|---:|---:|
| **gemini-json (Valkey 9.1.1)** | 95,297.0 (0.015 ms) | 111,917.1 (0.013 ms) | 110,190.9 (0.013 ms) | 5.04 MB | **0.76 MB** |
| Valkey JSON 1.0.2 | 98,833.2 (0.014 ms) | 105,861.7 (0.013 ms) | 100,073.2 (0.021 ms) | 5.60 MB | **1.75 MB** |
| Redis Stack | 98,523.5 (0.014 ms) | 107,529.0 (0.013 ms) | 97,585.2 (0.014 ms) | 10.90 MB | **1.38 MB** |

---

## 3. `gemini-search`

### 3.1 Vector Search: `QPS @ Recall@10` & Filtered HNSW

![Vector QPS vs Recall](vector_qps_recall.svg)

| Engine / Variant | Index Speed | `used_memory` Δ | `ef=32` QPS / Recall@10 / P99 | `ef=64` QPS / Recall@10 / P99 | `ef=128` QPS / Recall@10 / P99 | Filtered KNN (`ef=64`) QPS (P99) |
|---|---:|---:|---:|---:|---:|---:|
| **gemini-search (FP32)** | 8,874 docs/s | 16.99 MB | 15,226 / 0.5652 / 0.10ms | 12,288 / 0.7580 / 0.10ms | 9,029 / 0.9128 / 0.14ms | 9,872 (0.12ms) |
| **gemini-search (SQ8)** | 7,196 docs/s | 9.00 MB | 13,728 / 0.5712 / 0.10ms | 10,466 / 0.7564 / 0.12ms | 7,184 / 0.9060 / 0.18ms | 10,008 (0.12ms) |
| **gemini-search (BQ+FP16)** | 12,694 docs/s | 10.25 MB | 14,981 / 0.4456 / 0.10ms | 8,419 / 0.6100 / 0.16ms | 5,329 / 0.7656 / 0.23ms | 10,190 (0.14ms) |
| **gemini-search (RaBitQ)** | 11,021 docs/s | 8.41 MB | 27,635 / 0.2072 / 0.05ms | 20,571 / 0.2408 / 0.08ms | 14,003 / 0.2468 / 0.10ms | 14,132 (0.10ms) |
| **gemini-search (RaBitQ+FP16)** | 11,054 docs/s | 10.45 MB | 13,071 / 0.7092 / 0.10ms | 8,002 / 0.8680 / 0.16ms | 5,030 / 0.9512 / 0.24ms | 13,612 (0.10ms) |
| Valkey Search 1.0.3 (FP32) | 3,418 docs/s | 20.66 MB | 7,852 / 0.4744 / 0.16ms | 5,760 / 0.6844 / 0.20ms | 3,960 / 0.8592 / 0.30ms | 1,095 (1.12ms) |
| Redis Stack (FP32) | 10,171 docs/s | 15.24 MB | 24,320 / 0.4744 / 0.06ms | 17,204 / 0.6844 / 0.07ms | 11,136 / 0.8592 / 0.12ms | 8,482 (0.14ms) |

### 3.2 Full-Text BM25, `FT.HYBRID` & `FT.AGGREGATE`

> Note: `valkey-search 1.0.3` (in `valkey/valkey-bundle:9.0`) currently supports `VECTOR`, `TAG`, and `NUMERIC` fields only (`TEXT`, `FT.HYBRID`, and `FT.AGGREGATE` are not yet supported).

| Engine | Index Throughput | `used_memory` Δ | BM25 Single QPS (P99) | BM25 + TAG QPS (P99) | `FT.AGGREGATE` QPS (P99) | `FT.HYBRID` RRF QPS (P99) |
|---|---:|---:|---:|---:|---:|---:|
| **gemini-search (Valkey 9.1.1)** | 7,228 docs/s | 39.92 MB | 24,853.5 (0.08 ms) | 13,995.5 (0.09 ms) | 5,407.3 (0.26 ms) | 664.4 (1.74 ms) |
| Redis Stack | 8,578 docs/s | 28.74 MB | 12,539.0 (0.11 ms) | 7,659.3 (0.17 ms) | 1,687.6 (0.98 ms) | — |

### 3.3 3-Node Cluster Scaling (6 Concurrent Workers)

![Cluster Scaling](cluster_scaling.svg)

| Engine | Workload | 1-Node QPS (P99) | 3-Node Cluster QPS (P99) | Scaling |
|---|---|---:|---:|---:|
| **gemini-search (Valkey 9.1.1)** | HNSW KNN (`ef=64`) | 39,749.9 (0.34 ms) | 20,607.5 (0.53 ms) | **0.52×** |
| **gemini-search (Valkey 9.1.1)** | Filtered KNN (`ef=64`) | 36,098.7 (0.36 ms) | 23,304.2 (0.46 ms) | **0.65×** |
| **gemini-search (Valkey 9.1.1)** | BM25 Full-Text | 15,278.6 (0.57 ms) | 13,366.5 (0.83 ms) | **0.87×** |
| **gemini-search (Valkey 9.1.1)** | `FT.HYBRID` RRF | 6,212.6 (1.77 ms) | 3,111.9 (3.18 ms) | **0.50×** |
| **gemini-search (Valkey 9.1.1)** | `FT.AGGREGATE` Map-Reduce | 5,541.2 (1.95 ms) | 4,426.8 (2.56 ms) | **0.80×** |
| Valkey Search 1.0.3 | HNSW KNN (`ef=64`) | 18,547.5 (0.86 ms) | 9,579.6 (1.42 ms) | 0.52× |
| Valkey Search 1.0.3 | Filtered KNN (`ef=64`) | 4,708.6 (2.65 ms) | 3,590.0 (3.40 ms) | 0.76× |

---

## 4. `gemini-bitmap` (vs Redis Native Bitmap)

![Bitmap Comparison](bitmap_comparison.svg)

### Throughput on 1M-bit Dense Sets (Same Valkey 9.1.1 + `jemalloc` Container)

| Operation | **`gemini-bitmap` (`RB.*`)** QPS (P99) | **Valkey Native** QPS (P99) | Speedup |
|---|---:|---:|---:|
| Point Write (`RB.ADD` vs `SETBIT`) | **120,410.1** (0.012 ms) | 119,252.1 (0.012 ms) | **1.01×** |
| Point Read (`RB.GET` vs `GETBIT`) | **123,569.8** (0.012 ms) | 123,852.7 (0.014 ms) | **1.00×** |
| Cardinality (`RB.CARD` vs `BITCOUNT`) | **124,451.0** (0.013 ms) | 110,392.8 (0.013 ms) | **1.13×** |
| Intersection Count (`RB.OPCARD AND` vs `BITOP AND` + `BITCOUNT`) | **88,971.0** (0.016 ms) | 53,188.4 (0.024 ms) | **1.67×** |
| Materialized AND (`RB.OP AND` vs `BITOP AND`) | **47,008.1** (0.028 ms) | 64,243.5 (0.020 ms) | **0.73×** |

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
| Single Write (`TS.ADD`) | **111,365.1** (0.016 ms) | 113,389.7 (0.018 ms) | **0.98×** |
| Latest Read (`TS.GET`) | **114,411.3** (0.013 ms) | 121,320.6 (0.011 ms) | **0.94×** |
| Batch Write (`TS.MADD` × 50 samples/call) | **14,204.0** (0.095 ms) · 710k samples/s | 14,456.6 (0.083 ms) · 723k samples/s | **0.98×** |
| Range Scan (`TS.RANGE`, 1,000-sample window) | **1,346.2** (0.803 ms) | 1,610.2 (0.660 ms) | **0.84×** |
| Full Aggregation (`TS.RANGE AGGREGATION avg`, 100k → 100 buckets) | **1,790.0** (0.620 ms) | 1,322.3 (0.809 ms) | **1.35×** |
| Multi-Series Label Query (`TS.MRANGE AGGREGATION avg`, 50 series) | **1,156.1** (0.912 ms) | 1,306.2 (0.809 ms) | **0.89×** |

### Compression & Memory Footprint

| Metric | **`gemini-timeseries` (Valkey 9.1.1)** | **RedisTimeSeries** | Diff |
|---|---:|---:|---:|
| 100k-sample series (`MEMORY USAGE`) | **684.7 KB** | 729.5 KB | -6.1% |
| Compression density (`bytes / sample`) | **7.01 B/sample** | 7.47 B/sample | 1.07× |
| 50 labeled series × 1k samples (`used_memory` Δ) | **0.45 MB** | 0.47 MB | -6.1% |

---

## 6. `gemini-graph` (vs Lua Set-BFS)

![Graph Comparison](graph_comparison.svg)

Dataset: 5,000 nodes, 25,000 bi-temporal edges (1,000 superseded at T2).
All 5,000 outgoing neighbor sets matched after supersession. Full, COMPACT and Lua returned identical node IDs and directed endpoint pairs for all 1,200 seed triples before timing. The returned metadata differs. COMPACT includes edge types and Lua returns endpoint pairs.

| Operation | **`gemini-graph` (Valkey 9.1.1)** QPS (P50 / P99) | **Lua Set-BFS Baseline** QPS (P99) | Speedup |
|---|---:|---:|---:|
| `G.NODE.SET` | **86,114.1** (0.011 / 0.021 ms) | — | — |
| `G.EDGE.ADD` | **89,151.3** (0.011 / 0.019 ms) | — | — |
| `G.EDGE.SUPERSEDE` | **92,674.4** (0.011 / 0.014 ms) | — | — |
| `G.NEIGHBORS` (`CURRENT`) | **45,105.5** (0.022 / 0.032 ms) | — | — |
| `G.NEIGHBORS` (`AT <ts>`) | **44,303.7** (0.023 / 0.026 ms) | — | — |
| `G.SHORTESTPATH` (BFS) | **25,797.7** (0.039 / 0.051 ms) | — | — |
| `G.SHORTESTPATH` (`WEIGHTED`) | **10,838.9** (0.094 / 0.118 ms) | — | — |
| `G.PPR` (Unit, 3 seeds, 20 iters) | **2,430.4** (0.414 / 0.451 ms) | — | — |
| `G.PPR` (`WEIGHTED_SEEDS`, 3 seeds) | **2,413.2** (0.416 / 0.452 ms) | — | — |
| `G.SUBGRAPH` Full (3 seeds, d=2, max 100n/100e) | **2,514.8** (0.400 / 0.437 ms) | 5,999.6 (0.205 ms) | **0.42×** |
| `G.SUBGRAPH COMPACT` (3 seeds, d=2, max 100n/100e) | **7,065.2** (0.142 / 0.173 ms) | 5,999.6 (0.205 ms) | **1.18×** |

- **Memory (`MEMORY USAGE` vs native Sets)**: `gemini-graph` single key = **5.715 MB** (includes bi-temporal intervals, dual IN/OUT adjacency & properties) vs Lua adjacency Sets = **0.467 MB**.

---

## 7. `gemini-ratelimit` (vs Production EVALSHA Lua)

![RateLimit Comparison](ratelimit_comparison.svg)

| Workload | **`gemini-ratelimit` (`RL.*`)** QPS (P50 / P99) | **EVALSHA Lua Baseline** QPS (P99) | Speedup |
|---|---:|---:|---:|
| Single-Rule GCRA (`RL.THROTTLE` vs Lua GCRA) | **87,351.9** (0.011 / 0.017 ms) | 70,693.5 (0.023 ms) | **1.24×** |
| 3D AI Gateway (`RL.ACQUIRE` + `RL.SETTLE` vs 3-key Lua) | **28,924.0** (0.035 / 0.042 ms) | 31,957.3 (0.042 ms) | **0.91×** |
| Read-only Simulation (`RL.PEEK`) | **51,772.5** (0.019 / 0.024 ms) | — | — |

- **Multi-Tenant Memory (5,000 tenants × 3 rules + 2 leases)**: `gemini-ratelimit` = **5.652 MB** vs 3-key Lua = **1.136 MB** (**0.20× smaller**).

### Active Concurrency Lease Scaling Probe (Single Key)

| Active Leases | `RL.ACQUIRE` Allow QPS (P99) | `RL.ACQUIRE` Reject-Conc QPS (P99) | `RL.INFO` QPS (P99) | `MEMORY USAGE` |
|---:|---:|---:|---:|---:|
| 100 | 58,282.1 (0.021 ms) | 62,723.3 (0.025 ms) | 41,477.5 (0.027 ms) | 55.1 KB |
| 1,000 | 58,587.4 (0.021 ms) | 65,419.1 (0.019 ms) | 41,724.6 (0.028 ms) | 365.4 KB |
| 3,500 | 57,741.7 (0.022 ms) | 63,623.1 (0.019 ms) | 41,247.2 (0.028 ms) | 1360.3 KB |

---

## 8. `gemini-queue` (vs BullMQ-Style Multi-Key Lua)

![Queue Comparison](queue_comparison.svg)

| Workload | **`gemini-queue` (`Q.*`)** Throughput (P50 / P99) | **BullMQ-Style Lua** Throughput (P99) | Speedup |
|---|---:|---:|---:|
| 1-Job Lifecycle (`ENQUEUE`→`DEQUEUE`→`ACK`) | **26,010.8 cycles/s** (0.037 / 0.062 ms) | 23,283.0 cycles/s (0.061 ms) | **1.12×** |
| Batch Dequeue (`COUNT 16`) | **261,419 jobs/s** (0.060 / 0.088 ms) | 340,136 jobs/s (0.073 ms) | **0.77×** |
| 5-Node AI Agent DAG (`plan→[t1,t2,t3]→sum`) | **38,412 jobs/s** (7,682.4 DAGs/s, P99 0.174 ms) | 31,030 jobs/s (6,206.0 DAGs/s, P99 0.193 ms) | **1.24×** |

- **Delayed Burst Promotion (`Q.TICK LIMIT 256`)**: promoted **3,744** simultaneous jobs in **0.0004 s** (**10,651,458 jobs/s**, tick P50=0.020 ms, P99=0.033 ms).

### Backlog Depth Scaling & Memory Footprint

| Depth | `Q.ENQUEUE` QPS (P99) | `Q.DEQUEUE` QPS (P99) | `Q.INFO` QPS (P99) | `gemini-queue` Mem | BullMQ-Style Lua Mem |
|---:|---:|---:|---:|---:|---:|
| 1,000 | 83,803.6 (0.019 ms) | 73,625.0 (0.017 ms) | 61,632.2 (0.019 ms) | **0.298 MB** | 0.178 MB |
| 10,000 | 83,577.1 (0.017 ms) | 76,334.0 (0.017 ms) | 63,420.5 (0.019 ms) | **3.983 MB** | 1.635 MB |
| 30,000 | 85,531.0 (0.015 ms) | 73,203.1 (0.023 ms) | 61,872.9 (0.025 ms) | **9.275 MB** | 5.824 MB |

---

## 9. `gemini-crdt` & Rust `crdt-syncer`

### Single-Node CRDT Ops vs Valkey Native & Delta Protocol

| Operation | **`gemini-crdt` (`CRDT.*`)** QPS (P50 / P99) | **Valkey Native** QPS (P99) | Overhead / Ratio |
|---|---:|---:|---:|
| Counter (`CRDT.COUNTER.INCRBY` vs `INCRBY`) | **103,275.1** (0.009 / 0.017 ms) | 119,735.5 (0.015 ms) | 0.86× |
| Set Add (`CRDT.SET.ADD` vs `SADD`) | **97,909.6** (0.010 / 0.014 ms) | 116,940.0 (0.015 ms) | 0.84× |
| Map Set (`CRDT.MAP.SET` vs `HSET`) | **87,276.7** (0.011 / 0.018 ms) | 109,998.5 (0.013 ms) | 0.79× |
| `CRDT.DELTA` (100 missing events, 1665 B) | **41,872.8** (0.024 / 0.031 ms) | — | — |
| `CRDT.MERGE` (fresh 1-event delta) | **87,930.6** (0.011 / 0.015 ms) | — | — |

### Tombstone Accumulation & `CRDT.GC` Impact (3,200 tombstones / 4,000 added)

- `CRDT.GC FLOOR` took **0.257 ms**: `MEMORY USAGE` **410.1 KB → 132.8 KB** (-67.6%), `CRDT.DELTA` payload **81,677 B → 14,497 B**, `CRDT.DELTA` QPS **2,931.8 → 8,324.2** (P99 0.402 → 0.135 ms).

### Cross-DC Sync Throughput: Rust `gemini-crdt-syncer` vs Python Reference

![CRDT Syncer Comparison](crdt_syncer_comparison.svg)

| Syncer & Transport | Keys Synced | Elapsed | Throughput | Speedup vs Python |
|---|---:|---:|---:|---:|
| Python (Direct RESP) | 3,000 | 0.164 s | **18,280.3 keys/s** | 1.00× (baseline) |
| Rust (Direct Pipeline) | 3,000 | 0.043 s | **69,453.7 keys/s** | **3.80×** |
| Python (HTTP/1.1) | 3,000 | 133.209 s | **22.5 keys/s** | 1.00× (baseline) |
| Rust (HTTP/2 Batch+zstd) | 3,000 | 0.053 s | **57,021.8 keys/s** | **2534.30×** |

- **Rust `redb` Checkpoint Incremental Resume** (1,500 total keys, 100 mutated): cold sync **0.060 s** → incremental restart resume **0.039 s**, `full_deltas_served` on resume = **0**.

---

## 10. Measured Performance Hotspots & Watchlist

- **`gemini-ratelimit` lease scaling (100 → 3500 active leases)**: `RL.ACQUIRE` reject-conc P99 `0.025 ms → 0.019 ms` (0.76×), `RL.INFO` P99 `0.027 ms → 0.028 ms` (1.04×).
- **`gemini-queue` backlog depth (1,000 → 30,000 jobs)**: `Q.ENQUEUE` P99 `0.019 → 0.015 ms` (0.79×), `Q.DEQUEUE` P99 `0.017 → 0.023 ms` (1.35×); memory at 30,000: `9.275 MB` vs Lua `5.824 MB`.
- **`gemini-crdt` tombstone amplification (3,200 tombstones)**: before `CRDT.GC`, `CRDT.DELTA` P99 is `0.402 ms` (81,677 B) vs `0.135 ms` (14,497 B) after GC.
- **`gemini-graph` traversal latency**: `G.PPR` weighted P99 `0.452 ms` vs unit-weight `0.451 ms`; `G.SUBGRAPH d=2` P99 `0.437 ms` vs Lua Set-BFS `0.205 ms`.
