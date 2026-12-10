# Head-to-Head Benchmark Report (`gemini-module v1.5.0`)

> Generated: `2026-12-10 16:52:46 CST`  
> Environment: `Apple M5 Pro` · Container kernel `Linux 7.2.12-orbstack-00394-gbecdd6130068 aarch64` · `jemalloc-5.3.0` · Linux `127.0.0.1` loopback (`--network container`)  
> Raw data: [head_to_head_results.json](head_to_head_results.json) · Reproducible script: [ci/head_to_head_bench.py](../../ci/head_to_head_bench.py)

**Modules**: [1. `gemini-bloom`](#1-gemini-bloom) · [2. `gemini-json`](#2-gemini-json) · [3. `gemini-search`](#3-gemini-search) · [4. `gemini-bitmap`](#4-gemini-bitmap) · [5. `gemini-timeseries`](#5-gemini-timeseries) · [6. `gemini-graph`](#6-gemini-graph)

## Reproduce

```bash
# Full suite (gemini-module vs Valkey Bundle 9.0.5 vs RedisBloom 2.6.25 vs Redis Stack 7.2.0)
python3 ci/head_to_head_bench.py --redis-stack-image redis/redis-stack-server:7.2.0-v18

# Single-module incremental runs
python3 ci/head_to_head_bench.py --only-bitmap
python3 ci/head_to_head_bench.py --only-timeseries
```

---

## 1. `gemini-bloom`

![Bloom Filter Comparison](bloom_comparison.svg)

Dataset: Scalable Bloom Filter (`cap=100,000`, `err=0.01`, 50,000 items loaded).

| Engine | `BF.ADD` QPS (P99) | `BF.EXISTS` Hit QPS (P99) | `BF.EXISTS` Miss QPS (P99) | `used_memory` Δ |
|---|---:|---:|---:|---:|
| **gemini-bloom v1.5.0** | 71,917.9 (0.022 ms) | 71,738.1 (0.022 ms) | 70,571.9 (0.022 ms) | 0.190 MB |
| Valkey Bloom 1.0.1 | 73,078.0 (0.022 ms) | 73,986.2 (0.020 ms) | 72,827.6 (0.021 ms) | 0.178 MB |
| RedisBloom 2.6.25 | 74,931.9 (0.021 ms) | 75,449.3 (0.021 ms) | 75,005.5 (0.021 ms) | 0.188 MB |
| Redis Stack | 69,992.4 (0.028 ms) | 69,442.2 (0.025 ms) | 69,018.8 (0.027 ms) | 0.182 MB |

---

## 2. `gemini-json`

![JSON Comparison](json_comparison.svg)

Dataset: 10,000 nested documents + 100k-int Typed Numeric Array.

| Engine | `JSON.SET` QPS (P99) | `JSON.GET $.path` QPS (P99) | JSONPath Filter QPS (P99) | 10k Docs Mem Δ | 100k Int Array Mem Δ |
|---|---:|---:|---:|---:|---:|
| **gemini-json v1.5.0** | 60,525.1 (0.025 ms) | 68,233.4 (0.022 ms) | 67,697.3 (0.023 ms) | 5.34 MB | **0.76 MB** |
| Valkey JSON 1.0.2 | 64,300.8 (0.023 ms) | 68,283.5 (0.021 ms) | 65,924.0 (0.022 ms) | 5.60 MB | **1.75 MB** |
| Redis Stack | 57,364.2 (0.031 ms) | 61,933.9 (0.031 ms) | 58,789.3 (0.029 ms) | 10.90 MB | **1.38 MB** |

---

## 3. `gemini-search`

### 3.1 Vector Search: `QPS @ Recall@10` & Filtered HNSW

![Vector QPS vs Recall](vector_qps_recall.svg)

| Engine / Variant | Index Speed | `used_memory` Δ | `ef=32` QPS / Recall@10 / P99 | `ef=64` QPS / Recall@10 / P99 | `ef=128` QPS / Recall@10 / P99 | Filtered KNN (`ef=64`) QPS (P99) |
|---|---:|---:|---:|---:|---:|---:|
| **gemini-search (FP32)** | 8,184 docs/s | 17.27 MB | 10,142 / 0.5652 / 0.13ms | 8,319 / 0.7580 / 0.15ms | 6,087 / 0.9128 / 0.21ms | 8,022 (0.15ms) |
| **gemini-search (SQ8)** | 6,637 docs/s | 14.22 MB | 13,344 / 0.5712 / 0.10ms | 9,809 / 0.7564 / 0.14ms | 6,613 / 0.9060 / 0.19ms | 10,444 (0.13ms) |
| **gemini-search (BQ+FP16)** | 11,154 docs/s | 15.29 MB | 9,740 / 0.4456 / 0.14ms | 6,077 / 0.6100 / 0.21ms | 4,189 / 0.7656 / 0.29ms | 10,436 (0.13ms) |
| Valkey Search 1.0.3 (FP32) | 3,352 docs/s | 20.80 MB | 7,135 / 0.4744 / 0.18ms | 5,206 / 0.6844 / 0.27ms | 3,325 / 0.8592 / 0.41ms | 1,036 (1.36ms) |
| Redis Stack (FP32) | 8,817 docs/s | 15.25 MB | 12,435 / 0.4744 / 0.11ms | 9,974 / 0.6844 / 0.15ms | 7,318 / 0.8592 / 0.18ms | 6,094 (0.21ms) |

### 3.2 Full-Text BM25, `FT.HYBRID` & `FT.AGGREGATE`

> Note: `valkey-search 1.0.3` (in `valkey/valkey-bundle:9.0`) currently supports `VECTOR`, `TAG`, and `NUMERIC` fields only (`TEXT`, `FT.HYBRID`, and `FT.AGGREGATE` are not yet supported).

| Engine | Index Throughput | `used_memory` Δ | BM25 Single QPS (P99) | BM25 + TAG QPS (P99) | `FT.AGGREGATE` QPS (P99) | `FT.HYBRID` RRF QPS (P99) |
|---|---:|---:|---:|---:|---:|---:|
| **gemini-search v1.5.0** | 6,630 docs/s | 39.66 MB | 9,251.9 (0.22 ms) | 4,824.4 (0.25 ms) | 3,848.8 (0.38 ms) | 592.8 (1.99 ms) |
| Redis Stack | 7,526 docs/s | 28.74 MB | 8,037.0 (0.18 ms) | 5,111.2 (0.28 ms) | 1,265.0 (1.42 ms) | — |

### 3.3 3-Node Cluster Scaling (6 Concurrent Workers)

![Cluster Scaling](cluster_scaling.svg)

| Engine | Workload | 1-Node QPS (P99) | 3-Node Cluster QPS (P99) | Scaling |
|---|---|---:|---:|---:|
| **gemini-search v1.5.0** | HNSW KNN (`ef=64`) | 16,697.7 (1.04 ms) | 10,978.6 (1.37 ms) | **0.66×** |
| **gemini-search v1.5.0** | Filtered KNN (`ef=64`) | 16,670.4 (1.02 ms) | 11,168.2 (1.41 ms) | **0.67×** |
| **gemini-search v1.5.0** | BM25 Full-Text | 6,840.2 (1.94 ms) | 7,445.2 (1.64 ms) | **1.09×** |
| **gemini-search v1.5.0** | `FT.HYBRID` RRF | 5,129.6 (2.54 ms) | 2,756.9 (3.73 ms) | **0.54×** |
| **gemini-search v1.5.0** | `FT.AGGREGATE` Map-Reduce | 4,961.4 (2.56 ms) | 3,889.8 (3.16 ms) | **0.78×** |
| Valkey Search 1.0.3 | HNSW KNN (`ef=64`) | 15,444.5 (1.06 ms) | 4,620.5 (1.37 ms) | 0.30× |
| Valkey Search 1.0.3 | Filtered KNN (`ef=64`) | 4,385.2 (2.90 ms) | 2,258.3 (1.93 ms) | 0.51× |

---

## 4. `gemini-bitmap` (vs Redis Native Bitmap)

![Bitmap Comparison](bitmap_comparison.svg)

### Throughput on 1M-bit Dense Sets (Same Redis 7.2.11 + `jemalloc` Container)

| Operation | **`gemini-bitmap` (`RB.*`)** QPS (P99) | **Redis Native** QPS (P99) | Speedup |
|---|---:|---:|---:|
| Point Write (`RB.ADD` vs `SETBIT`) | **71,434.5** (0.021 ms) | 70,844.5 (0.021 ms) | **1.01×** |
| Point Read (`RB.GET` vs `GETBIT`) | **72,201.8** (0.021 ms) | 73,272.4 (0.021 ms) | **0.99×** |
| Cardinality (`RB.CARD` vs `BITCOUNT`) | **73,819.6** (0.020 ms) | 37,620.7 (0.038 ms) | **1.96×** |
| Intersection Count (`RB.OPCARD AND` vs `BITOP AND` + `BITCOUNT`) | **56,271.2** (0.028 ms) | 25,684.8 (0.051 ms) | **2.19×** |
| Materialized AND (`RB.OP AND` vs `BITOP AND`) | **43,769.7** (0.030 ms) | 45,583.9 (0.032 ms) | **0.96×** |

### Memory Footprint (`MEMORY USAGE`)

| Dataset | **`gemini-bitmap`** | **Redis Native Bitmap** | Savings |
|---|---:|---:|---:|
| Dense 1M bits (500k set in `[0, 1M)`) | **128 KB** | 128 KB | 1.00× (parity) |
| Sparse 10k bits in 100M ID space | **83.8 KB** | 12.00 MB | **147× smaller** |
| Contiguous Range 10M bits (`[0, 10M)`) | **5.8 KB** | 1.25 MB | **222× smaller** |
| 64-bit Snowflake IDs (10k bits up to `2^62 + 10^12`) | **508 KB** | Unsupported (`> 2^32` error) | **Native 64-bit** |

---

## 5. `gemini-timeseries` (vs `RedisTimeSeries`)

![TimeSeries Comparison](timeseries_comparison.svg)

### Throughput & Latency (Gorilla Compressed, 100k-sample series + 50 labeled series)

| Operation | **`gemini-timeseries v1.5.0`** QPS (P99) | **RedisTimeSeries (Redis Stack 7.2.0)** QPS (P99) | Speedup |
|---|---:|---:|---:|
| Single Write (`TS.ADD`) | **66,335.8** (0.034 ms) | 69,069.7 (0.031 ms) | **0.96×** |
| Latest Read (`TS.GET`) | **73,030.5** (0.021 ms) | 72,067.0 (0.021 ms) | **1.01×** |
| Batch Write (`TS.MADD` × 50 samples/call) | **11,050.3** (0.135 ms) · 553k samples/s | 11,012.4 (0.117 ms) · 551k samples/s | **1.00×** |
| Range Scan (`TS.RANGE`, 1,000-sample window) | **874.0** (1.218 ms) | 876.5 (1.312 ms) | **1.00×** |
| Full Aggregation (`TS.RANGE AGGREGATION avg`, 100k → 100 buckets) | **1,618.7** (0.664 ms) | 1,234.3 (0.890 ms) | **1.31×** |
| Multi-Series Label Query (`TS.MRANGE AGGREGATION avg`, 50 series) | **885.5** (1.185 ms) | 855.1 (1.231 ms) | **1.04×** |

### Compression & Memory Footprint

| Metric | **`gemini-timeseries v1.5.0`** | **RedisTimeSeries** | Diff |
|---|---:|---:|---:|
| 100k-sample series (`MEMORY USAGE`) | **683.5 KB** | 729.5 KB | -6.3% |
| Compression density (`bytes / sample`) | **7.00 B/sample** | 7.47 B/sample | 1.07× |
| 50 labeled series × 1k samples (`used_memory` Δ) | **0.44 MB** | 0.48 MB | -7.1% |

---

## 6. `gemini-graph`

`gemini-graph` is a clean-room Bi-Temporal Property Graph module tailored for AI Agent memory and GraphRAG (`G.NODE.*`, `G.EDGE.EXPIRE`/`SUPERSEDE`, `G.SUBGRAPH`, `G.SHORTESTPATH`, `G.PPR`).

- **Built-in C++ microbenchmark**: run `cmake --build build --target graph_bench && ./build/modules/gemini-graph/graph_bench` (covers node/edge ingestion, temporal adjacency traversal, shortest path, and 3.3× unit-weight PPR fast path).
- **Combined Search + Graph E2E**: `modules/gemini-graph/tests/tcl/graph_agent_e2e_test.tcl` (`gemini-search` `FT.HYBRID` → `gemini-graph` `G.PPR WEIGHTED_SEEDS`).
