# Head-to-Head Benchmark Report (`gemini-module v1.3.0`)

> Generated: `2026-12-04 16:52:27 CST`  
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
| **gemini-bloom v1.3.0** | 77,019.2 (0.022 ms) | 77,283.7 (0.021 ms) | 77,155.4 (0.022 ms) | 0.189 MB |
| Valkey Bloom 1.0.1 | 74,833.7 (0.021 ms) | 74,882.3 (0.020 ms) | 71,527.0 (0.036 ms) | 0.178 MB |
| RedisBloom 2.6.25 | 75,596.0 (0.022 ms) | 76,962.7 (0.020 ms) | 76,471.5 (0.021 ms) | 0.187 MB |

### JSON Engine (10,000 nested docs + 100k-int Typed Array)

| Engine | `JSON.SET` QPS (P99) | `JSON.GET $.path` QPS (P99) | JSONPath Filter QPS (P99) | 10k Docs Mem Δ | 100k Int Array Mem Δ |
|---|---:|---:|---:|---:|---:|
| **gemini-json v1.3.0** | 65,503.7 (0.025 ms) | 74,869.7 (0.021 ms) | 73,904.0 (0.021 ms) | 9.77 MB | **0.76 MB** |
| Valkey JSON 1.0.2 | 66,004.1 (0.022 ms) | 69,666.8 (0.022 ms) | 67,513.2 (0.022 ms) | 5.61 MB | **1.75 MB** |

---

## 2. Vector Search: `QPS @ Recall@10` & Filtered HNSW

![Vector QPS vs Recall](vector_qps_recall.svg)

| Engine / Variant | Index Speed | `used_memory` Δ | `ef=32` QPS / Recall@10 / P99 | `ef=64` QPS / Recall@10 / P99 | `ef=128` QPS / Recall@10 / P99 | Filtered KNN (`ef=64`) QPS (P99) |
|---|---:|---:|---:|---:|---:|---:|
| **gemini-search (FP32)** | 7,231 docs/s | 17.77 MB | 10,156 / 0.5652 / 0.13ms | 7,969 / 0.7580 / 0.15ms | 5,924 / 0.9128 / 0.20ms | 3,036 (0.39ms) |
| **gemini-search (SQ8)** | 7,079 docs/s | 14.77 MB | 13,897 / 0.5712 / 0.11ms | 8,449 / 0.7564 / 0.18ms | 6,214 / 0.9060 / 0.20ms | 3,010 (0.39ms) |
| **gemini-search (BQ+FP16)** | 12,051 docs/s | 15.83 MB | 7,799 / 0.4972 / 0.17ms | 7,366 / 0.4972 / 0.20ms | 7,723 / 0.4972 / 0.17ms | 2,736 (0.43ms) |
| Valkey Search 1.0.3 (FP32) | 3,379 docs/s | 20.80 MB | 7,371 / 0.4744 / 0.17ms | 5,416 / 0.6844 / 0.22ms | 3,754 / 0.8592 / 0.35ms | 1,096 (1.13ms) |

---

## 3. Memory Footprint Comparison

![Memory Comparison](memory_comparison.svg)

---

## 4. Full-Text BM25, `FT.HYBRID` & `FT.AGGREGATE`

> Note: `valkey-search 1.0.3` (in `valkey/valkey-bundle:9.0`) currently supports `VECTOR`, `TAG`, and `NUMERIC` fields only (`TEXT`, `FT.HYBRID`, and `FT.AGGREGATE` are not yet supported).

| Engine | Index Throughput | `used_memory` Δ | BM25 Single QPS (P99) | BM25 + TAG QPS (P99) | `FT.AGGREGATE` QPS (P99) | `FT.HYBRID` RRF QPS (P99) |
|---|---:|---:|---:|---:|---:|---:|
| **gemini-search v1.3.0** | 6,225 docs/s | 44.02 MB | 9,925.1 (0.20 ms) | 2,793.4 (0.44 ms) | 798.2 (2.63 ms) | 405.1 (2.72 ms) |

---

## 5. 3-Node Cluster Scaling (6 Concurrent Workers)

![Cluster Scaling](cluster_scaling.svg)

| Engine | Workload | 1-Node QPS (P99) | 3-Node Cluster QPS (P99) | Scaling |
|---|---|---:|---:|---:|
| **gemini-search v1.3.0** | HNSW KNN (`ef=64`) | 17,326.1 (0.99 ms) | 11,205.3 (1.30 ms) | **0.65×** |
| **gemini-search v1.3.0** | Filtered KNN (`ef=64`) | 11,506.0 (1.19 ms) | 10,223.4 (1.28 ms) | **0.89×** |
| **gemini-search v1.3.0** | BM25 Full-Text | 6,828.7 (1.91 ms) | 7,483.7 (1.61 ms) | **1.10×** |
| **gemini-search v1.3.0** | `FT.HYBRID` RRF | 4,355.0 (2.76 ms) | 2,801.9 (3.68 ms) | **0.64×** |
| **gemini-search v1.3.0** | `FT.AGGREGATE` Map-Reduce | 4,941.4 (2.52 ms) | 3,828.2 (3.17 ms) | **0.77×** |
| Valkey Search 1.0.3 | HNSW KNN (`ef=64`) | 15,704.9 (1.04 ms) | 4,734.7 (1.38 ms) | 0.30× |
| Valkey Search 1.0.3 | Filtered KNN (`ef=64`) | 4,457.0 (2.84 ms) | 2,272.9 (1.87 ms) | 0.51× |
