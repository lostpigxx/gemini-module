# Head-to-Head Benchmark Report (`gemini-module v1.3.0`)

> Generated: `2026-12-04 16:15:13 CST`  
> Environment: `Apple M5 Pro` · Container kernel `Linux 7.2.12-orbstack-00394-gbecdd6130068 aarch64` · `jemalloc-5.3.0` · Linux `127.0.0.1` loopback (`--network container`)  
> Raw data: [head_to_head_results.json](head_to_head_results.json) · Reproducible script: [ci/head_to_head_bench.py](../../ci/head_to_head_bench.py)

## Reproduce

```bash
# Runs gemini-module v1.3.0 vs Valkey Bundle 9.0.5 vs RedisBloom 2.6.25
python3 ci/head_to_head_bench.py

# Optional: include official Redis Stack in the same run
python3 ci/head_to_head_bench.py --redis-stack-image redis/redis-stack-server:7.2.0-v18
```

---

## 1. Throughput & P99 Latency Overview

![Throughput Comparison](qps_comparison.svg)

### Bloom Filter (`cap=100,000`, `err=0.01`, 50,000 items loaded)

| Engine | `BF.ADD` QPS (P99) | `BF.EXISTS` Hit QPS (P99) | `BF.EXISTS` Miss QPS (P99) | `used_memory` Δ |
|---|---:|---:|---:|---:|
| **gemini-bloom v1.3.0** | 76,681.9 (0.021 ms) | 77,301.5 (0.018 ms) | 77,260.5 (0.020 ms) | 0.190 MB |
| Valkey Bloom 1.0.1 | 74,833.7 (0.021 ms) | 74,882.3 (0.020 ms) | 71,527.0 (0.036 ms) | 0.178 MB |
| RedisBloom 2.6.25 | 75,596.0 (0.022 ms) | 76,962.7 (0.020 ms) | 76,471.5 (0.021 ms) | 0.187 MB |

### JSON Engine (10,000 nested docs + 100k-int Typed Array)

| Engine | `JSON.SET` QPS (P99) | `JSON.GET $.path` QPS (P99) | JSONPath Filter QPS (P99) | 10k Docs Mem Δ | 100k Int Array Mem Δ |
|---|---:|---:|---:|---:|---:|
| **gemini-json v1.3.0** | 64,921.2 (0.024 ms) | 73,745.3 (0.021 ms) | 73,795.3 (0.021 ms) | 11.44 MB | **0.76 MB** |
| Valkey JSON 1.0.2 | 66,004.1 (0.022 ms) | 69,666.8 (0.022 ms) | 67,513.2 (0.022 ms) | 5.61 MB | **1.75 MB** |

---

## 2. Vector Search: `QPS @ Recall@10` & Filtered HNSW

![Vector QPS vs Recall](vector_qps_recall.svg)

| Engine / Variant | Index Speed | `used_memory` Δ | `ef=32` QPS / Recall@10 / P99 | `ef=64` QPS / Recall@10 / P99 | `ef=128` QPS / Recall@10 / P99 | Filtered KNN (`ef=64`) QPS (P99) |
|---|---:|---:|---:|---:|---:|---:|
| **gemini-search (FP32)** | 7,262 docs/s | 17.77 MB | 15,895 / 0.5652 / 0.08ms | 11,561 / 0.7580 / 0.12ms | 7,720 / 0.9128 / 0.16ms | 3,226 (0.36ms) |
| **gemini-search (SQ8)** | 7,110 docs/s | 14.76 MB | 15,160 / 0.5712 / 0.09ms | 11,297 / 0.7564 / 0.11ms | 7,266 / 0.9060 / 0.17ms | 3,266 (0.35ms) |
| **gemini-search (BQ+FP16)** | 12,078 docs/s | 15.83 MB | 8,375 / 0.4972 / 0.15ms | 8,389 / 0.4972 / 0.14ms | 8,394 / 0.4972 / 0.15ms | 2,790 (0.41ms) |
| Valkey Search 1.0.3 (FP32) | 3,379 docs/s | 20.80 MB | 7,371 / 0.4744 / 0.17ms | 5,416 / 0.6844 / 0.22ms | 3,754 / 0.8592 / 0.35ms | 1,096 (1.13ms) |

---

## 3. Memory Footprint Comparison

![Memory Comparison](memory_comparison.svg)

---

## 4. Full-Text BM25, `FT.HYBRID` & `FT.AGGREGATE`

> Note: `valkey-search 1.0.3` (in `valkey/valkey-bundle:9.0`) currently supports `VECTOR`, `TAG`, and `NUMERIC` fields only (`TEXT`, `FT.HYBRID`, and `FT.AGGREGATE` are not yet supported).

| Engine | Index Throughput | `used_memory` Δ | BM25 Single QPS (P99) | BM25 + TAG QPS (P99) | `FT.AGGREGATE` QPS (P99) | `FT.HYBRID` RRF QPS (P99) |
|---|---:|---:|---:|---:|---:|---:|
| **gemini-search v1.3.0** | 6,372 docs/s | 44.03 MB | 10,004.8 (0.20 ms) | 605.5 (2.30 ms) | 415.8 (3.32 ms) | 403.2 (2.86 ms) |

---

## 5. 3-Node Cluster Scaling (6 Concurrent Workers)

![Cluster Scaling](cluster_scaling.svg)

| Engine | Workload | 1-Node QPS (P99) | 3-Node Cluster QPS (P99) | Scaling |
|---|---|---:|---:|---:|
| **gemini-search v1.3.0** | HNSW KNN (`ef=64`) | 12,201.6 (0.95 ms) | 11,367.1 (1.27 ms) | **0.93×** |
| **gemini-search v1.3.0** | Filtered KNN (`ef=64`) | 3,502.3 (2.84 ms) | 10,236.2 (1.26 ms) | **2.92×** |
| **gemini-search v1.3.0** | BM25 Full-Text | 1,462.5 (5.30 ms) | 6,730.3 (1.79 ms) | **4.60×** |
| **gemini-search v1.3.0** | `FT.HYBRID` RRF | 1,098.2 (9.29 ms) | 2,858.4 (3.55 ms) | **2.60×** |
| **gemini-search v1.3.0** | `FT.AGGREGATE` Map-Reduce | 582.7 (13.70 ms) | 2,882.2 (4.12 ms) | **4.95×** |
| Valkey Search 1.0.3 | HNSW KNN (`ef=64`) | 15,704.9 (1.04 ms) | 4,734.7 (1.38 ms) | 0.30× |
| Valkey Search 1.0.3 | Filtered KNN (`ef=64`) | 4,457.0 (2.84 ms) | 2,272.9 (1.87 ms) | 0.51× |
