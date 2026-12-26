#!/usr/bin/env python3
"""Reproducible Head-to-Head Benchmark Suite for gemini-module (All 9 Modules, Valkey 9.1.5).

Compares in identical Linux Docker containers (Valkey 9.1.5 + jemalloc-5.3.0, pure
127.0.0.1 loopback via `--network container:<target>`):
  - gemini-module (HEAD on Valkey 9.1.5 + all 9 gemini_*.so modules + Rust crdt-syncer)
  - Valkey Bundle 9.0.5  (valkey/valkey-bundle:9.0: valkey-bloom, valkey-json, valkey-search)
  - RedisBloom 2.6.25    (bundled in gemini-module:valkey9 at /opt/redisbloom.so)
  - Redis Stack          (optional: pass --redis-stack-image redis/redis-stack-server:7.2.0-v18)
  - In-container Valkey 9.1.5 Native / EVALSHA Lua baselines (bitmap, ratelimit, queue, crdt, graph)

Benchmarks (All 9 Modules):
  1. Bloom Filter (gemini-bloom): BF.ADD / BF.EXISTS + memory
  2. JSON (gemini-json): JSON.SET / JSON.GET / JSONPath Filter + 100k-int Typed Array memory
  3. Search (gemini-search): Vector HNSW (FP32/SQ8/BQ/RaBitQ), BM25, FT.HYBRID, FT.AGGREGATE, 3-Node Cluster
  4. Bitmap (gemini-bitmap): RB.* vs Valkey Native Bitmap (SETBIT/BITCOUNT/BITOP)
  5. TimeSeries (gemini-timeseries): TS.* vs RedisTimeSeries
  6. Graph (gemini-graph): Bi-temporal KG ops + G.SUBGRAPH vs Lua Set-BFS + G.PPR
  7. RateLimit (gemini-ratelimit): RL.* vs GCRA & Composite 3D EVALSHA Lua + Active Lease Scaling
  8. Queue (gemini-queue): Q.* vs BullMQ-style Multi-Key Lua (FIFO/Priority/DAG/Delayed/Depth Scaling)
  9. CRDT (gemini-crdt + Rust crdt-syncer): CRDT.* vs Native + Tombstone GC + Rust vs Python Cross-DC Sync

Usage:
  python3 ci/head_to_head_bench.py --redis-stack-image redis/redis-stack-server:7.2.0-v18
  python3 ci/head_to_head_bench.py --only-ratelimit --only-queue --only-crdt --only-graph
"""

from __future__ import annotations

import argparse
import json
import math
import os
import platform
import random
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any

from valkey_runtime import require_runtime


# ---------------------------------------------------------------------------
# Deterministic dataset generators (shared across all targets via fixed seed)
# ---------------------------------------------------------------------------

# Avoid stalling Valkey Bundle during bulk indexing of 128-D vectors.
# Use the same small pipeline on every target, including cluster loads.
VECTOR_BATCH = 16
CLUSTER_SLOTS = ((0, 5460), (5461, 10922), (10923, 16383))
CATEGORIES = ["tech", "science", "finance", "health", "sports", "gaming", "music", "travel"]
VOCAB = [
    "redis", "search", "vector", "hybrid", "cluster", "memory", "latency", "throughput",
    "index", "query", "filter", "bloom", "json", "hnsw", "quantization", "compression",
    "distributed", "replica", "failover", "snapshot", "stream", "cache", "engine", "simd",
    "scalable", "realtime", "analytics", "pipeline", "ranking", "scoring", "bm25", "cosine",
    "storage", "network", "protocol", "benchmark", "production", "reliable", "compact", "fast",
]


def gen_unit_vectors(n: int, dim: int, seed: int) -> list[tuple[list[float], bytes]]:
    rng = random.Random(seed)
    out: list[tuple[list[float], bytes]] = []
    fmt = f"<{dim}f"
    for _ in range(n):
        v = [rng.gauss(0.0, 1.0) for _ in range(dim)]
        norm = math.sqrt(sum(x * x for x in v)) or 1.0
        v = [x / norm for x in v]
        out.append((v, struct.pack(fmt, *v)))
    return out


def exact_topk_cosine(
    corpus: list[tuple[list[float], bytes]],
    queries: list[tuple[list[float], bytes]],
    k: int,
) -> list[set[str]]:
    """Compute exact top-K doc IDs (v:<idx>) for each query vector (unit-normalized)."""
    gt: list[set[str]] = []
    for qv, _ in queries:
        scores: list[tuple[float, int]] = []
        for idx, (cv, _) in enumerate(corpus):
            dot = sum(a * b for a, b in zip(qv, cv))
            scores.append((dot, idx))
        scores.sort(key=lambda x: x[0], reverse=True)
        gt.append({f"v:{idx}" for _, idx in scores[:k]})
    return gt


def pct(sorted_ms: list[float], p: float) -> float:
    if not sorted_ms:
        return 0.0
    idx = min(len(sorted_ms) - 1, max(0, int(math.ceil(p * len(sorted_ms))) - 1))
    return round(sorted_ms[idx], 3)


def measure_ops(fn, n_ops: int, warmup: int = 50) -> dict[str, float]:
    for i in range(warmup):
        fn(i)
    lat_ms: list[float] = []
    t0 = time.perf_counter()
    for i in range(n_ops):
        s = time.perf_counter()
        fn(i)
        lat_ms.append((time.perf_counter() - s) * 1000.0)
    elapsed = time.perf_counter() - t0
    lat_ms.sort()
    return {
        "ops": n_ops,
        "elapsed_s": round(elapsed, 4),
        "qps": round(n_ops / elapsed, 1),
        "p50_ms": pct(lat_ms, 0.50),
        "p95_ms": pct(lat_ms, 0.95),
        "p99_ms": pct(lat_ms, 0.99),
    }


def measure_concurrent(worker_fn, threads: int, duration_s: float) -> dict[str, float]:
    stop_at = time.perf_counter() + duration_s
    counts = [0] * threads
    lats: list[list[float]] = [[] for _ in range(threads)]
    failures: list[Exception | None] = [None] * threads

    def run(tid: int):
        c = 0
        local_lats = lats[tid]
        i = tid * 100000
        while time.perf_counter() < stop_at:
            s = time.perf_counter()
            try:
                worker_fn(tid, i)
                local_lats.append((time.perf_counter() - s) * 1000.0)
                c += 1
            except Exception as exc:
                failures[tid] = exc
                break
            i += 1
        counts[tid] = c

    ts = [threading.Thread(target=run, args=(t,)) for t in range(threads)]
    t0 = time.perf_counter()
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    elapsed = time.perf_counter() - t0
    for tid, failure in enumerate(failures):
        if failure is not None:
            raise RuntimeError(f"Cluster worker {tid} failed, refusing to report partial throughput") from failure
        if counts[tid] == 0:
            raise RuntimeError(f"Cluster worker {tid} completed no queries")
    total = sum(counts)
    all_lats = [x for sub in lats for x in sub]
    all_lats.sort()
    return {
        "threads": threads,
        "ops": total,
        "errors": sum(failure is not None for failure in failures),
        "elapsed_s": round(elapsed, 3),
        "qps": round(total / elapsed, 1) if elapsed > 0 else 0.0,
        "p50_ms": pct(all_lats, 0.50),
        "p99_ms": pct(all_lats, 0.99),
    }


def get_mem_mb(r) -> dict[str, float]:
    info = r.info("memory")
    return {
        "used_mb": round(info["used_memory"] / (1024 * 1024), 3),
        "rss_mb": round(info["used_memory_rss"] / (1024 * 1024), 3),
    }


def extract_search_doc_ids(res: Any) -> list[str]:
    """Extract doc IDs from FT.SEARCH response across RESP2 list or RESP3 dict."""
    if isinstance(res, dict):
        docs = res.get("results") or res.get(b"results") or []
        out = []
        for d in docs:
            if isinstance(d, dict):
                did = d.get("id") or d.get(b"id")
                if isinstance(did, bytes):
                    did = did.decode("utf-8", "replace")
                if did:
                    out.append(did)
        return out
    if isinstance(res, list) and len(res) >= 1:
        out = []
        i = 1
        while i < len(res):
            did = res[i]
            if isinstance(did, bytes):
                did = did.decode("utf-8", "replace")
            out.append(str(did))
            # Skip fields list if present (NOCONTENT omits it)
            if i + 1 < len(res) and isinstance(res[i + 1], (list, dict)):
                i += 2
            else:
                i += 1
        return out
    return []


# ---------------------------------------------------------------------------
# Worker mode (runs INSIDE Linux container over 127.0.0.1 loopback)
# ---------------------------------------------------------------------------

def verify_cluster_recall(clients, corpus) -> None:
    """Check each coordinator can return a known vector from each slot range."""
    from redis.crc import key_slot

    probes = {}
    for i, (_, blob) in enumerate(corpus):
        key = f"c:{i}"
        slot = key_slot(key.encode())
        shard = next(n for n, (lo, hi) in enumerate(CLUSTER_SLOTS) if lo <= slot <= hi)
        probes.setdefault(shard, (key, blob))
        if len(probes) == len(clients):
            break
    if len(probes) != len(clients):
        raise RuntimeError("Missing vector probe for a cluster shard")
    for node, client in enumerate(clients):
        for shard, (key, blob) in probes.items():
            reply = client.execute_command(
                "FT.SEARCH", "cidx", "*=>[KNN 10 @vec $v EF_RUNTIME 64]",
                "PARAMS", "2", "v", blob, "NOCONTENT", "DIALECT", "2",
            )
            if key not in extract_search_doc_ids(reply):
                raise RuntimeError(f"Coordinator {node} missed {key} on shard {shard}")


def server_metadata(r, target: str) -> dict[str, str]:
    server = r.info("server")
    # Valkey also advertises a Redis compatibility version.
    return {
        "target": target,
        "server_version": server.get("valkey_version") or server.get("redis_version", "unknown"),
        "mem_allocator": r.info("memory").get("mem_allocator", "unknown"),
    }


def run_worker(args: argparse.Namespace) -> None:
    import redis
    from redis.cluster import RedisCluster

    target = args.target
    suite = args.suite
    quick = args.quick

    if suite == "standalone":
        r = redis.Redis(host="127.0.0.1", port=6379, decode_responses=False, socket_timeout=180.0)
        for _ in range(100):
            try:
                if r.ping():
                    break
            except Exception:
                time.sleep(0.05)

        result: dict[str, Any] = server_metadata(r, target)
        result["modules"] = str(r.execute_command("MODULE", "LIST"))

        # ---- 1. Bloom Filter ----
        if target in ("gemini", "valkey", "redisbloom", "redis_stack"):
            r.flushall()
            base_mem = get_mem_mb(r)
            bf_cap = 100000
            bf_n = 20000 if quick else 50000
            bf_q = 5000 if quick else 20000
            r.execute_command("BF.RESERVE", "bf:bench", "0.01", str(bf_cap))

            # Measure BF.ADD (batched pipeline + sequential single-op)
            add_seq = measure_ops(lambda i: r.execute_command("BF.ADD", "bf:bench", f"item:{i}"), bf_q, warmup=100)
            # Fill remaining to bf_n
            pipe = r.pipeline(transaction=False)
            for i in range(bf_q, bf_n):
                pipe.execute_command("BF.ADD", "bf:bench", f"item:{i}")
                if i % 1000 == 999:
                    pipe.execute()
            pipe.execute()

            after_mem = get_mem_mb(r)
            exists_hit = measure_ops(
                lambda i: r.execute_command("BF.EXISTS", "bf:bench", f"item:{i % bf_n}"),
                bf_q,
                warmup=100,
            )
            exists_miss = measure_ops(
                lambda i: r.execute_command("BF.EXISTS", "bf:bench", f"miss:{i}"),
                bf_q,
                warmup=100,
            )
            result["bloom"] = {
                "capacity": bf_cap,
                "items_loaded": bf_n,
                "bf_add": add_seq,
                "bf_exists_hit": exists_hit,
                "bf_exists_miss": exists_miss,
                "memory_delta_mb": round(after_mem["used_mb"] - base_mem["used_mb"], 3),
                "rss_delta_mb": round(after_mem["rss_mb"] - base_mem["rss_mb"], 3),
            }

        # ---- 2. JSON ----
        if target in ("gemini", "valkey", "redis_stack"):
            r.flushall()
            base_mem = get_mem_mb(r)
            n_docs = 4000 if quick else 10000
            n_ops = 3000 if quick else 10000
            rng = random.Random(42)
            docs = []
            for i in range(n_docs):
                docs.append(json.dumps({
                    "id": i,
                    "title": f"Product {i} {VOCAB[i % len(VOCAB)]} {VOCAB[(i * 7) % len(VOCAB)]}",
                    "category": CATEGORIES[i % len(CATEGORIES)],
                    "price": round(10.0 + (i % 500) * 1.25, 2),
                    "in_stock": (i % 3) != 0,
                    "tags": [CATEGORIES[i % len(CATEGORIES)], VOCAB[i % 10], f"tier{i % 4}"],
                    "metrics": {"views": rng.randint(10, 10000), "rating": round(3.0 + (i % 20) * 0.1, 1)},
                    "items": [
                        {"sku": f"s{i}a", "qty": (i % 5) + 1, "price": 19.99},
                        {"sku": f"s{i}b", "qty": (i % 3) + 1, "price": 49.50},
                    ],
                }, separators=(",", ":")))

            json_set = measure_ops(
                lambda i: r.execute_command("JSON.SET", f"j:{i % n_docs}", "$", docs[i % n_docs]),
                n_ops,
                warmup=100,
            )
            # Ensure all n_docs exist
            if n_ops < n_docs:
                pipe = r.pipeline(transaction=False)
                for i in range(n_ops, n_docs):
                    pipe.execute_command("JSON.SET", f"j:{i}", "$", docs[i])
                    if i % 500 == 499:
                        pipe.execute()
                pipe.execute()

            after_docs_mem = get_mem_mb(r)
            raw_bytes = sum(len(d) for d in docs)

            json_get_root = measure_ops(
                lambda i: r.execute_command("JSON.GET", f"j:{i % n_docs}", "$"),
                n_ops,
                warmup=100,
            )
            json_get_path = measure_ops(
                lambda i: r.execute_command("JSON.GET", f"j:{i % n_docs}", "$.metrics.views"),
                n_ops,
                warmup=100,
            )
            json_get_filter = measure_ops(
                lambda i: r.execute_command("JSON.GET", f"j:{i % n_docs}", "$.items[?(@.price > 30)].sku"),
                min(n_ops, 5000),
                warmup=100,
            )

            # Typed Numeric Array memory test (100k int array via exact MEMORY USAGE)
            r.flushall()
            arr_payload = json.dumps(list(range(100000)), separators=(",", ":"))
            r.execute_command("JSON.SET", "j:intarr", "$", arr_payload)
            arr_mem_bytes = r.memory_usage("j:intarr") or 0

            result["json"] = {
                "n_docs": n_docs,
                "raw_docs_mb": round(raw_bytes / (1024 * 1024), 3),
                "json_set": json_set,
                "json_get_root": json_get_root,
                "json_get_path": json_get_path,
                "json_get_filter": json_get_filter,
                "docs_memory_delta_mb": round(after_docs_mem["used_mb"] - base_mem["used_mb"], 3),
                "int100k_memory_delta_mb": round(arr_mem_bytes / (1024 * 1024), 3),
            }

        # ---- 3. Vector Search (10k x 128D COSINE HNSW: QPS @ Recall@10 + Filtered KNN + Memory) ----
        if target in ("gemini", "valkey", "redis_stack"):
            n_vecs = 5000 if quick else 8000
            dim = 128
            n_queries = 200 if quick else 250
            k = 10

            corpus = gen_unit_vectors(n_vecs, dim, seed=42)
            queries = gen_unit_vectors(n_queries, dim, seed=1337)
            gt = exact_topk_cosine(corpus, queries, k)

            def bench_vector_variant(idx_name: str, extra_vec_args: list[str], measure_ef_list: list[int]) -> dict[str, Any]:
                r.flushall()
                base_mem = get_mem_mb(r)
                vec_attrs = [
                    "TYPE", "FLOAT32", "DIM", str(dim), "DISTANCE_METRIC", "COSINE",
                    "M", "16", "EF_CONSTRUCTION", "200",
                ] + extra_vec_args
                r.execute_command(
                    "FT.CREATE", idx_name, "ON", "HASH", "PREFIX", "1", "v:",
                    "SCHEMA",
                    "cat", "TAG",
                    "price", "NUMERIC",
                    "vec", "VECTOR", "HNSW", str(len(vec_attrs)), *vec_attrs,
                )
                t_load0 = time.perf_counter()
                pipe = r.pipeline(transaction=False)
                for i, (_, blob) in enumerate(corpus):
                    pipe.hset(f"v:{i}", mapping={
                        "cat": CATEGORIES[i % len(CATEGORIES)],
                        "price": str(100 + (i % 900)),
                        "vec": blob,
                    })
                    if (i + 1) % VECTOR_BATCH == 0:
                        pipe.execute()
                pipe.execute()
                # Wait briefly for any async background indexing (Valkey Search indexes inline/background)
                for _ in range(50):
                    try:
                        info = r.execute_command("FT.INFO", idx_name)
                        if isinstance(info, list) and b"indexing" in info:
                            idx_flag = info[info.index(b"indexing") + 1]
                            if str(idx_flag) in ("0", "b'0'", "0.0"):
                                break
                        else:
                            break
                    except Exception:
                        break
                    time.sleep(0.05)
                load_s = time.perf_counter() - t_load0
                after_mem = get_mem_mb(r)

                ef_curve = []
                for ef in measure_ef_list:
                    # Measure Recall@10 on all n_queries
                    hits = 0
                    for qi, (_, qblob) in enumerate(queries):
                        res = r.execute_command(
                            "FT.SEARCH", idx_name,
                            f"*=>[KNN {k} @vec $v EF_RUNTIME {ef}]",
                            "PARAMS", "2", "v", qblob,
                            "NOCONTENT", "DIALECT", "2",
                        )
                        ids = set(extract_search_doc_ids(res)[:k])
                        hits += len(ids & gt[qi])
                    recall = round(hits / (n_queries * k), 4)

                    # Measure throughput & P99 (single-client sequential)
                    n_bench = 500 if quick else 1200
                    perf = measure_ops(
                        lambda i: r.execute_command(
                            "FT.SEARCH", idx_name,
                            f"*=>[KNN {k} @vec $v EF_RUNTIME {ef}]",
                            "PARAMS", "2", "v", queries[i % n_queries][1],
                            "NOCONTENT", "DIALECT", "2",
                        ),
                        n_bench,
                        warmup=40,
                    )
                    ef_curve.append({
                        "ef_runtime": ef,
                        "recall_at_10": recall,
                        **perf,
                    })

                # Filtered HNSW KNN (~5.5% selectivity: 1/8 cat * ~4/9 price)
                filt_perf = measure_ops(
                    lambda i: r.execute_command(
                        "FT.SEARCH", idx_name,
                        f"(@cat:{{{CATEGORIES[i % len(CATEGORIES)]}}} @price:[200 600])=>[KNN {k} @vec $v EF_RUNTIME 64]",
                        "PARAMS", "2", "v", queries[i % n_queries][1],
                        "NOCONTENT", "DIALECT", "2",
                    ),
                    400 if quick else 1000,
                    warmup=30,
                )

                return {
                    "n_vecs": n_vecs,
                    "dim": dim,
                    "load_s": round(load_s, 3),
                    "index_docs_per_sec": round(n_vecs / load_s, 1),
                    "memory_delta_mb": round(after_mem["used_mb"] - base_mem["used_mb"], 3),
                    "rss_delta_mb": round(after_mem["rss_mb"] - base_mem["rss_mb"], 3),
                    "ef_curve": ef_curve,
                    "filtered_knn_ef64": filt_perf,
                }

            vec_results: dict[str, Any] = {
                "hnsw_fp32": bench_vector_variant("vidx_fp32", [], [16, 32, 64, 128]),
            }
            if target == "gemini":
                vec_results["hnsw_sq8"] = bench_vector_variant(
                    "vidx_sq8", ["QUANTIZATION", "SQ8"], [16, 32, 64, 128]
                )
                vec_results["hnsw_bq_rerank"] = bench_vector_variant(
                    "vidx_bq", ["QUANTIZATION", "BQ", "RERANK", "FP16", "OVERSAMPLE", "16"], [32, 64, 128]
                )
                vec_results["hnsw_rabitq"] = bench_vector_variant(
                    "vidx_rabitq", ["QUANTIZATION", "RABITQ"], [32, 64, 128]
                )
                vec_results["hnsw_rabitq_rerank"] = bench_vector_variant(
                    "vidx_rabitq_fp16",
                    ["QUANTIZATION", "RABITQ", "RERANK", "FP16", "OVERSAMPLE", "16"],
                    [32, 64, 128],
                )
            result["vector"] = vec_results

        # ---- 4. Full-Text BM25, FT.HYBRID & FT.AGGREGATE (gemini-search & Redis Stack) ----
        if target in ("gemini", "redis_stack"):
            r.flushall()
            n_ft = 5000 if quick else 10000
            dim = 128
            corpus_ft = gen_unit_vectors(n_ft, dim, seed=99)
            q_ft = gen_unit_vectors(100, dim, seed=101)
            base_mem = get_mem_mb(r)
            r.execute_command(
                "FT.CREATE", "ftidx", "ON", "HASH", "PREFIX", "1", "d:",
                "SCHEMA",
                "title", "TEXT", "WEIGHT", "2.0",
                "body", "TEXT",
                "cat", "TAG", "SORTABLE",
                "price", "NUMERIC", "SORTABLE",
                "vec", "VECTOR", "HNSW", "10",
                "TYPE", "FLOAT32", "DIM", str(dim), "DISTANCE_METRIC", "COSINE",
                "M", "16", "EF_CONSTRUCTION", "200",
            )
            t0 = time.perf_counter()
            rng = random.Random(77)
            pipe = r.pipeline(transaction=False)
            for i, (_, blob) in enumerate(corpus_ft):
                w1, w2, w3 = rng.sample(VOCAB, 3)
                body_words = " ".join(rng.choices(VOCAB, k=18))
                pipe.hset(f"d:{i}", mapping={
                    "title": f"{w1} {w2} {w3} doc{i}",
                    "body": body_words,
                    "cat": CATEGORIES[i % len(CATEGORIES)],
                    "price": str(10 + (i % 990)),
                    "vec": blob,
                })
                if i % 250 == 249:
                    pipe.execute()
            pipe.execute()
            ft_load_s = time.perf_counter() - t0
            ft_mem = get_mem_mb(r)

            bm25_single = measure_ops(
                lambda i: r.execute_command(
                    "FT.SEARCH", "ftidx", f"@title:{VOCAB[i % len(VOCAB)]}",
                    "LIMIT", "0", "10", "NOCONTENT",
                ),
                400 if quick else 1000,
                warmup=30,
            )
            bm25_and = measure_ops(
                lambda i: r.execute_command(
                    "FT.SEARCH", "ftidx",
                    f"{VOCAB[i % len(VOCAB)]} {VOCAB[(i + 5) % len(VOCAB)]} @cat:{{{CATEGORIES[i % len(CATEGORIES)]}}}",
                    "LIMIT", "0", "10", "NOCONTENT",
                ),
                400 if quick else 1000,
                warmup=30,
            )
            agg_perf = measure_ops(
                lambda i: r.execute_command(
                    "FT.AGGREGATE", "ftidx", f"@price:[{(i % 5) * 100} 900]",
                    "GROUPBY", "1", "@cat",
                    "REDUCE", "COUNT", "0", "AS", "cnt",
                    "REDUCE", "AVG", "1", "@price", "AS", "avg_price",
                    "SORTBY", "2", "@cnt", "DESC",
                ),
                200 if quick else 500,
                warmup=20,
            )
            ft_res: dict[str, Any] = {
                "n_docs": n_ft,
                "load_s": round(ft_load_s, 3),
                "index_docs_per_sec": round(n_ft / ft_load_s, 1),
                "memory_delta_mb": round(ft_mem["used_mb"] - base_mem["used_mb"], 3),
                "bm25_single": bm25_single,
                "bm25_and_tag": bm25_and,
                "aggregate_groupby": agg_perf,
            }
            if target == "gemini":
                ft_res["hybrid_rrf"] = measure_ops(
                    lambda i: r.execute_command(
                        "FT.HYBRID", "ftidx",
                        "SEARCH", f"{VOCAB[i % len(VOCAB)]} {VOCAB[(i + 3) % len(VOCAB)]}",
                        "VSIM", "@vec", "$v", "KNN", "20",
                        "COMBINE", "RRF",
                        "PARAMS", "2", "v", q_ft[i % len(q_ft)][1],
                        "LIMIT", "0", "10", "DIALECT", "2",
                    ),
                    300 if quick else 800,
                    warmup=20,
                )
            result["fulltext"] = ft_res

        print("BENCH_JSON:" + json.dumps(result))
        return

    # ---- 4b. Bitmap: gemini-bitmap (RB.*) vs Redis Native Bitmap (SETBIT/GETBIT/BITCOUNT/BITOP) ----
    if suite == "bitmap":
        r = redis.Redis(host="127.0.0.1", port=6379, decode_responses=False)
        for _ in range(100):
            try:
                if r.ping():
                    break
            except Exception:
                time.sleep(0.05)

        n_point = 5000 if quick else 20000
        n_card = 3000 if quick else 10000
        n_op = 2000 if quick else 5000
        domain = 1_000_000

        # Deterministic 500k-bit sets A & B in [0, 1M) with ~50% overlap (Dense Bitset)
        r.flushall()
        # Populate Dense A (even offsets) & Dense B (offset % 3 != 0 -> ~666k bits)
        # Fast bulk setup: native via raw byte strings (125 KB each), roaring via RB.ADD batches
        bytes_a = bytearray(domain // 8)
        bytes_b = bytearray(domain // 8)
        for i in range(0, domain, 2):
            bytes_a[i >> 3] |= 1 << (7 - (i & 7))
        for i in range(domain):
            if (i % 3) != 0:
                bytes_b[i >> 3] |= 1 << (7 - (i & 7))
        r.set("nat:dense:a", bytes(bytes_a))
        r.set("nat:dense:b", bytes(bytes_b))

        # Populate Roaring Dense A & B via chunked RB.ADD (using 4096-element batches)
        pipe = r.pipeline(transaction=False)
        batch_a = [str(i) for i in range(0, domain, 2)]
        for off in range(0, len(batch_a), 4096):
            pipe.execute_command("RB.ADD", "rb:dense:a", *batch_a[off:off + 4096])
        pipe.execute()
        batch_b = [str(i) for i in range(domain) if (i % 3) != 0]
        for off in range(0, len(batch_b), 4096):
            pipe.execute_command("RB.ADD", "rb:dense:b", *batch_b[off:off + 4096])
        pipe.execute()

        # Verify exact cardinality parity before timing
        assert int(r.execute_command("BITCOUNT", "nat:dense:a")) == int(r.execute_command("RB.CARD", "rb:dense:a"))
        assert int(r.execute_command("BITCOUNT", "nat:dense:b")) == int(r.execute_command("RB.CARD", "rb:dense:b"))
        r.execute_command("BITOP", "AND", "nat:dense:check", "nat:dense:a", "nat:dense:b")
        assert int(r.execute_command("BITCOUNT", "nat:dense:check")) == int(
            r.execute_command("RB.OPCARD", "AND", "rb:dense:a", "rb:dense:b")
        )
        r.delete("nat:dense:check")

        mem_dense_native_kb = round(int(r.execute_command("MEMORY", "USAGE", "nat:dense:a")) / 1024.0, 2)
        mem_dense_roaring_kb = round(int(r.execute_command("MEMORY", "USAGE", "rb:dense:a")) / 1024.0, 2)

        # 1. Point Write (SETBIT vs RB.ADD)
        rng_pts = [((i * 2654435761) % domain) for i in range(n_point + 100)]
        nat_setbit = measure_ops(lambda i: r.execute_command("SETBIT", "nat:dense:a", rng_pts[i], 1), n_point, warmup=100)
        rb_add = measure_ops(lambda i: r.execute_command("RB.ADD", "rb:dense:a", rng_pts[i]), n_point, warmup=100)

        # 2. Point Read (GETBIT vs RB.GET)
        nat_getbit = measure_ops(lambda i: r.execute_command("GETBIT", "nat:dense:a", rng_pts[i]), n_point, warmup=100)
        rb_get = measure_ops(lambda i: r.execute_command("RB.GET", "rb:dense:a", rng_pts[i]), n_point, warmup=100)

        # 3. Cardinality (BITCOUNT vs RB.CARD)
        nat_bitcount = measure_ops(lambda i: r.execute_command("BITCOUNT", "nat:dense:a"), n_card, warmup=100)
        rb_card = measure_ops(lambda i: r.execute_command("RB.CARD", "rb:dense:a"), n_card, warmup=100)

        # 4. Intersection Count (BITOP AND + BITCOUNT vs zero-materialization SIMD RB.OPCARD AND)
        nat_pipe = r.pipeline(transaction=False)

        def nat_and_count(_i: int) -> None:
            nat_pipe.execute_command("BITOP", "AND", "nat:dense:tmp", "nat:dense:a", "nat:dense:b")
            nat_pipe.execute_command("BITCOUNT", "nat:dense:tmp")
            nat_pipe.execute()

        nat_opcard = measure_ops(nat_and_count, n_op, warmup=50)
        rb_opcard = measure_ops(
            lambda i: r.execute_command("RB.OPCARD", "AND", "rb:dense:a", "rb:dense:b"),
            n_op,
            warmup=50,
        )

        # 5. Materialized AND (BITOP AND vs RB.OP AND)
        nat_bitop = measure_ops(
            lambda i: r.execute_command("BITOP", "AND", "nat:dense:out", "nat:dense:a", "nat:dense:b"),
            n_op,
            warmup=50,
        )
        rb_op = measure_ops(
            lambda i: r.execute_command("RB.OP", "AND", "rb:dense:out", "rb:dense:a", "rb:dense:b"),
            n_op,
            warmup=50,
        )

        # 6. Memory Footprint across 3 distributions:
        #    (a) Dense 1M bits (measured above)
        #    (b) Sparse 10k bits in 100M ID space (stride 10,000)
        sparse_ids = [i * 10_000 for i in range(10_000)]
        pipe = r.pipeline(transaction=False)
        for off in range(0, len(sparse_ids), 1000):
            for x in sparse_ids[off:off + 1000]:
                pipe.execute_command("SETBIT", "nat:sparse", x, 1)
            pipe.execute()
        pipe = r.pipeline(transaction=False)
        for off in range(0, len(sparse_ids), 2000):
            pipe.execute_command("RB.ADD", "rb:sparse", *sparse_ids[off:off + 2000])
        pipe.execute()
        mem_sparse_native_kb = round(int(r.execute_command("MEMORY", "USAGE", "nat:sparse")) / 1024.0, 2)
        mem_sparse_roaring_kb = round(int(r.execute_command("MEMORY", "USAGE", "rb:sparse")) / 1024.0, 2)

        #    (c) Contiguous Range 10M bits [0 .. 9,999,999]
        r.set("nat:range10m", b"\xff" * (10_000_000 // 8))
        r.execute_command("RB.SETRANGE", "rb:range10m", 0, 9_999_999)
        r.execute_command("RB.OPTIMIZE", "rb:range10m")
        mem_range_native_kb = round(int(r.execute_command("MEMORY", "USAGE", "nat:range10m")) / 1024.0, 2)
        mem_range_roaring_kb = round(int(r.execute_command("MEMORY", "USAGE", "rb:range10m")) / 1024.0, 2)

        #    (d) 64-bit Snowflake IDs (10k IDs up to 2^62 + 10^12) — Native SETBIT unsupported (>2^32)
        sf_ids = [str((1 << 62) + i * 100_000_000) for i in range(10_000)]
        pipe = r.pipeline(transaction=False)
        for off in range(0, len(sf_ids), 2000):
            pipe.execute_command("RB.ADD", "rb:snowflake64", *sf_ids[off:off + 2000])
        pipe.execute()
        mem_sf64_roaring_kb = round(int(r.execute_command("MEMORY", "USAGE", "rb:snowflake64")) / 1024.0, 2)

        bm_result = {
            "domain_bits": domain,
            "throughput": {
                "point_write": {"roaring": rb_add, "native": nat_setbit},
                "point_read": {"roaring": rb_get, "native": nat_getbit},
                "cardinality": {"roaring": rb_card, "native": nat_bitcount},
                "and_card": {"roaring": rb_opcard, "native": nat_opcard},
                "and_store": {"roaring": rb_op, "native": nat_bitop},
            },
            "memory_kb": {
                "dense_1m": {"roaring": mem_dense_roaring_kb, "native": mem_dense_native_kb},
                "sparse_10k_in_100m": {"roaring": mem_sparse_roaring_kb, "native": mem_sparse_native_kb},
                "range_10m": {"roaring": mem_range_roaring_kb, "native": mem_range_native_kb},
                "snowflake_64bit_10k": {"roaring": mem_sf64_roaring_kb, "native": None},
            },
        }
        print("BENCH_JSON:" + json.dumps(bm_result))
        return

    # ---- 4c. TimeSeries: gemini-timeseries vs RedisTimeSeries (TS.*) ----
    if suite == "timeseries":
        r = redis.Redis(host="127.0.0.1", port=6379, decode_responses=False)
        for _ in range(100):
            try:
                if r.ping():
                    break
            except Exception:
                time.sleep(0.05)

        r.flushall()
        n_add = 5000 if quick else 20000
        n_get = 5000 if quick else 20000
        n_100k = 20000 if quick else 100000
        n_range = 200 if quick else 1000
        n_agg = 200 if quick else 1000
        n_series = 50
        n_madd_calls = 200 if quick else 1000
        n_mrange = 100 if quick else 300

        base_ts = 1_700_000_000_000

        # 1. Single-sample TS.ADD (compressed)
        r.execute_command("TS.CREATE", "ts:write", "ENCODING", "COMPRESSED", "DUPLICATE_POLICY", "LAST")
        ts_add_vals = [round(20.0 + 5.0 * math.sin(i * 0.01) + (i % 7) * 0.05, 3) for i in range(n_add + 200)]
        ts_add = measure_ops(
            lambda i: r.execute_command("TS.ADD", "ts:write", base_ts + i * 1000, ts_add_vals[i]),
            n_add,
            warmup=100,
        )

        # 2. TS.GET latest point read
        ts_get = measure_ops(lambda i: r.execute_command("TS.GET", "ts:write"), n_get, warmup=100)

        # 3. 100k-sample compressed series: MEMORY USAGE + bytes/sample + TS.RANGE + TS.RANGE AGGREGATION
        r.execute_command("TS.CREATE", "ts:100k", "ENCODING", "COMPRESSED", "DUPLICATE_POLICY", "LAST")
        pipe = r.pipeline(transaction=False)
        batch_sz = 200
        for off in range(0, n_100k, batch_sz):
            madd_args: list[Any] = []
            end = min(off + batch_sz, n_100k)
            for j in range(off, end):
                val = round(22.5 + 3.0 * math.sin(j * 0.005) + (j % 5) * 0.02, 3)
                madd_args.extend(["ts:100k", base_ts + j * 1000, val])
            pipe.execute_command("TS.MADD", *madd_args)
            if (off // batch_sz) % 25 == 24:
                pipe.execute()
        pipe.execute()

        mem_100k_bytes = int(r.execute_command("MEMORY", "USAGE", "ts:100k"))
        mem_100k_kb = round(mem_100k_bytes / 1024.0, 2)
        bytes_per_sample = round(mem_100k_bytes / float(n_100k), 2)

        # TS.RANGE 1,000-sample window
        win_ms = 999 * 1000
        max_win_start = max(1, n_100k - 1000)
        ts_range_1k = measure_ops(
            lambda i: r.execute_command(
                "TS.RANGE", "ts:100k",
                base_ts + ((i * 97) % max_win_start) * 1000,
                base_ts + ((i * 97) % max_win_start) * 1000 + win_ms,
            ),
            n_range,
            warmup=30,
        )

        # TS.RANGE AGGREGATION avg over full 100k samples -> 100 buckets (1000 samples/bucket = 1,000,000ms)
        bucket_ms = (n_100k // 100) * 1000
        ts_agg_100k = measure_ops(
            lambda i: r.execute_command("TS.RANGE", "ts:100k", "-", "+", "AGGREGATION", "avg", bucket_ms),
            n_agg,
            warmup=30,
        )

        # 4. 50 labeled series: TS.MADD (50 samples/call) + TS.MRANGE AGGREGATION + total memory
        base_m_mem = get_mem_mb(r)
        for s in range(n_series):
            r.execute_command(
                "TS.CREATE", f"ts:m:{s}", "ENCODING", "COMPRESSED", "DUPLICATE_POLICY", "LAST",
                "LABELS", "env", "prod", "host", f"h{s}", "region", f"r{s % 5}",
            )
        madd_payloads = []
        for i in range(n_madd_calls + 50):
            ts_val = base_ts + i * 1000
            args_i: list[Any] = []
            for s in range(n_series):
                args_i.extend([f"ts:m:{s}", ts_val, round(50.0 + (s % 10) + 2.0 * math.sin(i * 0.05), 3)])
            madd_payloads.append(args_i)

        ts_madd = measure_ops(
            lambda i: r.execute_command("TS.MADD", *madd_payloads[i]),
            n_madd_calls,
            warmup=20,
        )
        ts_madd["samples_per_sec"] = round(ts_madd["qps"] * n_series, 1)

        after_m_mem = get_mem_mb(r)
        m50_mem_delta_mb = round(after_m_mem["used_mb"] - base_m_mem["used_mb"], 3)

        m_bucket_ms = max(10000, (n_madd_calls // 10) * 1000)
        ts_mrange = measure_ops(
            lambda i: r.execute_command(
                "TS.MRANGE", "-", "+", "AGGREGATION", "avg", m_bucket_ms, "FILTER", "env=prod",
            ),
            n_mrange,
            warmup=20,
        )

        ts_result = {
            "target": args.target,
            "n_100k": n_100k,
            "n_series": n_series,
            "ts_add": ts_add,
            "ts_get": ts_get,
            "ts_madd_50": ts_madd,
            "ts_range_1k": ts_range_1k,
            "ts_agg_100k": ts_agg_100k,
            "ts_mrange_50": ts_mrange,
            "memory_100k_kb": mem_100k_kb,
            "bytes_per_sample": bytes_per_sample,
            "memory_50series_mb": m50_mem_delta_mb,
        }
        print("BENCH_JSON:" + json.dumps(ts_result))
        return

    # ---- 4d-4g. Extra Modules (ratelimit, queue, crdt + crdt-syncer, graph) ----
    if suite in ("ratelimit", "queue", "crdt", "graph"):
        script_dir = str(Path(__file__).resolve().parent)
        if script_dir not in sys.path:
            sys.path.insert(0, script_dir)
        from bench_extra_modules import (
            run_crdt_suite,
            run_graph_suite,
            run_queue_suite,
            run_ratelimit_suite,
        )

        r = redis.Redis(host="127.0.0.1", port=6379, decode_responses=False, socket_timeout=120.0)
        for _ in range(100):
            try:
                if r.ping():
                    break
            except Exception:
                time.sleep(0.05)

        meta = server_metadata(r, target)
        if suite == "ratelimit":
            out = {**meta, **run_ratelimit_suite(r, measure_ops, get_mem_mb, quick)}
        elif suite == "queue":
            out = {**meta, **run_queue_suite(r, measure_ops, get_mem_mb, quick)}
        elif suite == "crdt":
            out = {
                **meta,
                **run_crdt_suite(
                    r, measure_ops, get_mem_mb, quick,
                    so_path=args.crdt_so,
                    syncer_bin=args.crdt_syncer_bin,
                    py_syncer=args.py_syncer,
                ),
            }
        else:
            out = {**meta, **run_graph_suite(r, measure_ops, get_mem_mb, quick)}
        print("BENCH_JSON:" + json.dumps(out))
        return

    # ---- 5. 3-Node Cluster Scaling (1-node vs 3-node, 6 concurrent workers) ----
    if suite == "cluster":
        ports = [int(p) for p in args.ports.split(",")]
        is_cluster = len(ports) > 1
        n_docs = 6000 if quick else 8000
        dim = 128
        corpus = gen_unit_vectors(n_docs, dim, seed=42)
        queries = gen_unit_vectors(100, dim, seed=1337)
        dur = 3.0 if quick else 5.0
        n_threads = 6

        if is_cluster:
            clients = [redis.Redis(host="127.0.0.1", port=p, decode_responses=False) for p in ports]
            for c in clients:
                for _ in range(100):
                    try:
                        if c.ping():
                            break
                    except Exception:
                        time.sleep(0.05)
            # Create 3-master cluster if slots not yet assigned
            cinfo = clients[0].execute_command("CLUSTER", "INFO").decode()
            if "cluster_state:ok" not in cinfo:
                for c, (lo, hi) in zip(clients, CLUSTER_SLOTS):
                    c.execute_command("CLUSTER", "ADDSLOTS", *range(lo, hi + 1))
                for p in ports[1:]:
                    clients[0].execute_command("CLUSTER", "MEET", "127.0.0.1", p)
                for _ in range(150):
                    if all("cluster_state:ok" in c.execute_command("CLUSTER", "INFO").decode() for c in clients):
                        break
                    time.sleep(0.1)
                time.sleep(1.5)
            rc = RedisCluster(host="127.0.0.1", port=ports[0], decode_responses=False)
            coord = clients[0]
        else:
            coord = redis.Redis(host="127.0.0.1", port=ports[0], decode_responses=False)
            for _ in range(100):
                try:
                    if coord.ping():
                        break
                except Exception:
                    time.sleep(0.05)
            rc = coord

        # Create index (gemini supports TEXT+TAG+NUMERIC+VECTOR; valkey supports TAG+NUMERIC+VECTOR)
        schema = ["cat", "TAG", "price", "NUMERIC", "vec", "VECTOR", "HNSW", "10",
                  "TYPE", "FLOAT32", "DIM", str(dim), "DISTANCE_METRIC", "COSINE",
                  "M", "16", "EF_CONSTRUCTION", "200"]
        if target == "gemini":
            schema = ["title", "TEXT", "body", "TEXT"] + schema
        coord.execute_command("FT.CREATE", "cidx", "ON", "HASH", "PREFIX", "1", "c:", "SCHEMA", *schema)
        time.sleep(0.5)

        rng = random.Random(42)
        if is_cluster:
            # Batch writes per key via RedisCluster pipeline
            pipe = rc.pipeline(transaction=False)
            for i, (_, blob) in enumerate(corpus):
                m = {
                    "cat": CATEGORIES[i % len(CATEGORIES)],
                    "price": str(100 + (i % 900)),
                    "vec": blob,
                }
                if target == "gemini":
                    w1, w2 = rng.sample(VOCAB, 2)
                    m["title"] = f"{w1} {w2} doc{i}"
                    m["body"] = " ".join(rng.choices(VOCAB, k=12))
                pipe.hset(f"c:{i}", mapping=m)
                if (i + 1) % VECTOR_BATCH == 0:
                    pipe.execute()
            pipe.execute()
        else:
            pipe = coord.pipeline(transaction=False)
            for i, (_, blob) in enumerate(corpus):
                m = {
                    "cat": CATEGORIES[i % len(CATEGORIES)],
                    "price": str(100 + (i % 900)),
                    "vec": blob,
                }
                if target == "gemini":
                    w1, w2 = rng.sample(VOCAB, 2)
                    m["title"] = f"{w1} {w2} doc{i}"
                    m["body"] = " ".join(rng.choices(VOCAB, k=12))
                pipe.hset(f"c:{i}", mapping=m)
                if (i + 1) % VECTOR_BATCH == 0:
                    pipe.execute()
            pipe.execute()

        time.sleep(1.0)

        if is_cluster:
            verify_cluster_recall(clients, corpus)

        # Thread-local connections distributed round-robin across cluster nodes
        thread_conns = [
            redis.Redis(host="127.0.0.1", port=ports[t % len(ports)], decode_responses=False)
            for t in range(n_threads)
        ]

        out: dict[str, Any] = {
            "target": target,
            "nodes": len(ports),
            "n_docs": n_docs,
            "threads": n_threads,
        }

        out["knn_ef64"] = measure_concurrent(
            lambda tid, i: thread_conns[tid].execute_command(
                "FT.SEARCH", "cidx",
                "*=>[KNN 10 @vec $v EF_RUNTIME 64]",
                "PARAMS", "2", "v", queries[i % len(queries)][1],
                "NOCONTENT", "DIALECT", "2",
            ),
            n_threads,
            dur,
        )
        out["filtered_knn"] = measure_concurrent(
            lambda tid, i: thread_conns[tid].execute_command(
                "FT.SEARCH", "cidx",
                f"(@cat:{{{CATEGORIES[i % len(CATEGORIES)]}}} @price:[200 600])=>[KNN 10 @vec $v EF_RUNTIME 64]",
                "PARAMS", "2", "v", queries[i % len(queries)][1],
                "NOCONTENT", "DIALECT", "2",
            ),
            n_threads,
            dur,
        )
        if target == "gemini":
            out["bm25"] = measure_concurrent(
                lambda tid, i: thread_conns[tid].execute_command(
                    "FT.SEARCH", "cidx",
                    f"{VOCAB[i % len(VOCAB)]} {VOCAB[(i + 5) % len(VOCAB)]}",
                    "LIMIT", "0", "10", "NOCONTENT",
                ),
                n_threads,
                dur,
            )
            out["hybrid_rrf"] = measure_concurrent(
                lambda tid, i: thread_conns[tid].execute_command(
                    "FT.HYBRID", "cidx",
                    "SEARCH", f"{VOCAB[i % len(VOCAB)]}",
                    "VSIM", "@vec", "$v", "KNN", "20",
                    "COMBINE", "RRF",
                    "PARAMS", "2", "v", queries[i % len(queries)][1],
                    "LIMIT", "0", "10", "DIALECT", "2",
                ),
                n_threads,
                dur,
            )
            out["aggregate"] = measure_concurrent(
                lambda tid, i: thread_conns[tid].execute_command(
                    "FT.AGGREGATE", "cidx", "@price:[200 800]",
                    "GROUPBY", "1", "@cat",
                    "REDUCE", "COUNT", "0", "AS", "cnt",
                    "REDUCE", "AVG", "1", "@price", "AS", "avg_p",
                ),
                n_threads,
                dur,
            )

        print("BENCH_JSON:" + json.dumps(out))


# ---------------------------------------------------------------------------
# Orchestrator mode (runs on host, spawns isolated Linux containers)
# ---------------------------------------------------------------------------

def docker_image_exists(img: str) -> bool:
    p = subprocess.run(["docker", "image", "inspect", img], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return p.returncode == 0


def run_in_container_pair(
    repo_root: Path,
    client_image: str,
    server_image: str,
    server_cmd: list[str],
    worker_args: list[str],
    mount_repo: bool = False,
) -> dict[str, Any]:
    run_cmd = ["docker", "run", "-d", "--rm", "--entrypoint", "sh"]
    if mount_repo:
        run_cmd += ["-v", f"{repo_root}:/work:ro"]
    run_cmd += [server_image, "-c", " ".join(server_cmd)]
    cid = subprocess.check_output(run_cmd, text=True).strip()
    try:
        time.sleep(1.0)
        client_cmd = [
            "docker", "run", "--rm",
            "--network", f"container:{cid}",
            "-v", f"{repo_root}:/work:ro",
            "--entrypoint", "python3",
            client_image,
            "/work/ci/head_to_head_bench.py", "--worker",
        ] + worker_args
        try:
            out = subprocess.check_output(client_cmd, text=True, stderr=subprocess.STDOUT)
        except subprocess.CalledProcessError as e:
            print(f"\n[ERROR] worker failed (rc={e.returncode}):\n{e.output}", file=sys.stderr)
            raise
        for line in reversed(out.splitlines()):
            if line.startswith("BENCH_JSON:"):
                return json.loads(line[len("BENCH_JSON:"):])
        raise RuntimeError(f"Missing BENCH_JSON in output:\n{out}")
    finally:
        subprocess.run(["docker", "rm", "-f", cid], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def load_previous_results(path: Path) -> dict[str, Any]:
    previous = json.loads(path.read_text())
    try:
        require_runtime(previous.get("environment", {}).get("valkey_server", ""))
    except ValueError as error:
        raise ValueError(f"Run a full benchmark before merging partial results. {error}") from error
    return previous


def orchestrate(args: argparse.Namespace) -> None:
    repo_root = Path(__file__).resolve().parent.parent
    gemini_img = args.gemini_image
    valkey_img = args.valkey_image
    redis_stack_img = args.redis_stack_image

    if not docker_image_exists(gemini_img):
        raise SystemExit(
            f"Docker image '{gemini_img}' not found. Prepare dependencies once, then build offline.\n"
            "docker build -f ci/Dockerfile.valkey9-deps -t gemini-module:valkey9-deps-9.1.5 .\n"
            f"docker build --network=none --pull=false -f Dockerfile.valkey9 -t {gemini_img} ."
        )

    so_dir = "/work/build_linux"
    if not (repo_root / "build_linux" / "gemini_search.so").exists():
        print("[info] build_linux/*.so not found; using /src/build/*.so inside image")
        so_dir = "/src/build"

    # Collect host/container environment metadata
    cpu_brand = platform.processor() or platform.machine()
    try:
        if sys.platform == "darwin":
            cpu_brand = subprocess.check_output(["sysctl", "-n", "machdep.cpu.brand_string"], text=True).strip()
    except Exception:
        pass
    linux_uname = subprocess.check_output(
        ["docker", "run", "--rm", "--entrypoint", "uname", gemini_img, "-srm"], text=True
    ).strip()
    git_sha = "unknown"
    try:
        git_sha = subprocess.check_output(
            ["git", "rev-parse", "--short", "HEAD"], cwd=repo_root, text=True
        ).strip()
    except Exception:
        pass
    valkey_ver = subprocess.check_output(
        ["docker", "run", "--rm", "--entrypoint", "valkey-server", gemini_img, "--version"], text=True
    ).strip()

    require_runtime(valkey_ver)
    out_dir = repo_root / "doc" / "benchmarks"
    out_dir.mkdir(parents=True, exist_ok=True)
    out_json = out_dir / "head_to_head_results.json"

    selective_flags = [
        args.only_gemini, args.only_bitmap, args.only_timeseries,
        args.only_ratelimit, args.only_queue, args.only_crdt, args.only_graph,
    ]
    partial = any(selective_flags)
    existing: dict[str, Any] = {}
    if partial and out_json.exists():
        existing = load_previous_results(out_json)

    report: dict[str, Any] = {
        "timestamp": time.strftime("%Y-%m-%d %H:%M:%S %Z"),
        "environment": {
            "host_cpu": cpu_brand,
            "host_os": f"{platform.system()} {platform.release()} ({platform.machine()})",
            "container_kernel": linux_uname,
            "valkey_server": valkey_ver,
            "git_sha": git_sha,
            "quick_mode": args.quick,
        },
        "standalone": dict(existing.get("standalone", {})) if partial else {},
        "cluster": dict(existing.get("cluster", {})) if partial else {},
        "bitmap": dict(existing.get("bitmap", {})) if partial else {},
        "timeseries": dict(existing.get("timeseries", {})) if partial else {},
        "graph": dict(existing.get("graph", {})) if partial else {},
        "ratelimit": dict(existing.get("ratelimit", {})) if partial else {},
        "queue": dict(existing.get("queue", {})) if partial else {},
        "crdt": dict(existing.get("crdt", {})) if partial else {},
    }

    quick_flag = ["--quick"] if args.quick else []

    def checkpoint_save() -> None:
        out_json.write_text(json.dumps(report, indent=2) + "\n")

    def run_timeseries() -> None:
        ts_rs_img = redis_stack_img or "redis/redis-stack-server:7.2.0-v18"
        print("=== [TimeSeries 1/2] gemini-timeseries (Valkey 9.1.5 + jemalloc) ===")
        report["timeseries"]["gemini"] = run_in_container_pair(
            repo_root, gemini_img, gemini_img,
            [
                f"valkey-server --bind 127.0.0.1 --port 6379 --save '' --appendonly no --loglevel warning "
                f"--loadmodule {so_dir}/gemini_timeseries.so"
            ],
            ["--suite", "timeseries", "--target", "gemini"] + quick_flag,
            mount_repo=True,
        )
        checkpoint_save()
        if not args.only_gemini and docker_image_exists(ts_rs_img):
            print(f"=== [TimeSeries 2/2] RedisTimeSeries ({ts_rs_img}) ===")
            report["timeseries"]["redis_stack"] = run_in_container_pair(
                repo_root, gemini_img, ts_rs_img,
                [
                    "redis-server --bind 127.0.0.1 --port 6379 --save '' --appendonly no --loglevel warning "
                    "--loadmodule /opt/redis-stack/lib/redistimeseries.so"
                ],
                ["--suite", "timeseries", "--target", "redis_stack"] + quick_flag,
            )
            checkpoint_save()
        elif not args.only_gemini:
            print(f"[skip] Redis Stack image '{ts_rs_img}' not found locally")

    def run_bitmap() -> None:
        print("=== [Bitmap] gemini-bitmap (RB.*) vs Valkey 9.1.5 Native Bitmap ===")
        report["bitmap"] = run_in_container_pair(
            repo_root, gemini_img, gemini_img,
            [
                f"valkey-server --bind 127.0.0.1 --port 6379 --save '' --appendonly no --loglevel warning "
                f"--loadmodule {so_dir}/gemini_bitmap.so"
            ],
            ["--suite", "bitmap", "--target", "gemini"] + quick_flag,
            mount_repo=True,
        )
        checkpoint_save()

    def run_graph() -> None:
        print("=== [Graph] gemini-graph (G.*) vs Lua Set-BFS (Valkey 9.1.5 + jemalloc) ===")
        report["graph"] = run_in_container_pair(
            repo_root, gemini_img, gemini_img,
            [
                f"valkey-server --bind 127.0.0.1 --port 6379 --save '' --appendonly no --loglevel warning "
                f"--loadmodule {so_dir}/gemini_graph.so"
            ],
            ["--suite", "graph", "--target", "gemini"] + quick_flag,
            mount_repo=True,
        )
        checkpoint_save()

    def run_ratelimit() -> None:
        print("=== [RateLimit] gemini-ratelimit (RL.*) vs EVALSHA Lua (Valkey 9.1.5 + jemalloc) ===")
        report["ratelimit"] = run_in_container_pair(
            repo_root, gemini_img, gemini_img,
            [
                f"valkey-server --bind 127.0.0.1 --port 6379 --save '' --appendonly no --loglevel warning "
                f"--loadmodule {so_dir}/gemini_ratelimit.so"
            ],
            ["--suite", "ratelimit", "--target", "gemini"] + quick_flag,
            mount_repo=True,
        )
        checkpoint_save()

    def run_queue() -> None:
        print("=== [Queue] gemini-queue (Q.*) vs BullMQ-style Multi-Key Lua (Valkey 9.1.5 + jemalloc) ===")
        report["queue"] = run_in_container_pair(
            repo_root, gemini_img, gemini_img,
            [
                f"valkey-server --bind 127.0.0.1 --port 6379 --save '' --appendonly no --loglevel warning "
                f"--loadmodule {so_dir}/gemini_queue.so"
            ],
            ["--suite", "queue", "--target", "gemini"] + quick_flag,
            mount_repo=True,
        )
        checkpoint_save()

    def run_crdt() -> None:
        syncer_in_container = args.crdt_syncer_bin
        if not syncer_in_container:
            default_linux_bin = repo_root / "tools" / "crdt-syncer" / "target" / "linux" / "release" / "gemini-crdt-syncer"
            if default_linux_bin.exists():
                syncer_in_container = "/work/tools/crdt-syncer/target/linux/release/gemini-crdt-syncer"
        print("=== [CRDT + Syncer] gemini-crdt (CRDT.*) + Rust crdt-syncer (Valkey 9.1.5 + jemalloc) ===")
        report["crdt"] = run_in_container_pair(
            repo_root, gemini_img, gemini_img,
            [
                f"valkey-server --bind 127.0.0.1 --port 6379 --save '' --appendonly no --loglevel warning "
                f"--loadmodule {so_dir}/gemini_crdt.so --GeminiCRDT.site-id dc1"
            ],
            [
                "--suite", "crdt", "--target", "gemini",
                "--crdt-so", f"{so_dir}/gemini_crdt.so",
                "--crdt-syncer-bin", syncer_in_container or "",
                "--py-syncer", "/work/examples/crdt_syncer/crdt_syncer.py",
            ] + quick_flag,
            mount_repo=True,
        )
        checkpoint_save()

    # Incremental single/multi-module selection mode
    only_extra = any([
        args.only_bitmap, args.only_timeseries, args.only_graph,
        args.only_ratelimit, args.only_queue, args.only_crdt,
    ])
    if only_extra and not args.only_gemini:
        if args.only_bitmap:
            run_bitmap()
        if args.only_timeseries:
            run_timeseries()
        if args.only_graph:
            run_graph()
        if args.only_ratelimit:
            run_ratelimit()
        if args.only_queue:
            run_queue()
        if args.only_crdt:
            run_crdt()
        out_json.write_text(json.dumps(report, indent=2) + "\n")
        print(f"\nSaved raw results to {out_json}")
        gen_script = repo_root / "ci" / "gen_bench_charts.py"
        if gen_script.exists():
            subprocess.check_call([sys.executable, str(gen_script), str(out_json)])
        return

    # --- Full 9-Module Suite ---
    print("=== [1/9] Standalone: gemini-module (bloom/json/search/bitmap on Valkey 9.1.5 + jemalloc) ===")
    report["standalone"]["gemini"] = run_in_container_pair(
        repo_root, gemini_img, gemini_img,
        [
            f"valkey-server --bind 127.0.0.1 --port 6379 --save '' --appendonly no --loglevel warning "
            f"--loadmodule {so_dir}/gemini_bloom.so "
            f"--loadmodule {so_dir}/gemini_json.so "
            f"--loadmodule {so_dir}/gemini_search.so "
            f"--loadmodule {so_dir}/gemini_bitmap.so"
        ],
        ["--suite", "standalone", "--target", "gemini"] + quick_flag,
        mount_repo=True,
    )

    run_bitmap()
    run_timeseries()
    run_graph()
    run_ratelimit()
    run_queue()
    run_crdt()

    if not args.only_gemini:
        print("=== [2/5] Standalone: RedisBloom 2.6.25 (Valkey 9.1.5 + jemalloc) ===")
        report["standalone"]["redisbloom"] = run_in_container_pair(
            repo_root, gemini_img, gemini_img,
            [
                "valkey-server --bind 127.0.0.1 --port 6379 --save '' --appendonly no --loglevel warning "
                "--loadmodule /opt/redisbloom.so"
            ],
            ["--suite", "standalone", "--target", "redisbloom"] + quick_flag,
        )

        if docker_image_exists(valkey_img):
            print(f"=== [3/5] Standalone: Valkey Bundle ({valkey_img}, jemalloc) ===")
            report["standalone"]["valkey"] = run_in_container_pair(
                repo_root, gemini_img, valkey_img,
                [
                    "valkey-server --bind 127.0.0.1 --port 6379 --save '' --appendonly no --loglevel warning "
                    "--loadmodule /usr/lib/valkey/libvalkey_bloom.so "
                    "--loadmodule /usr/lib/valkey/libjson.so "
                    "--loadmodule /usr/lib/valkey/libsearch.so"
                ],
                ["--suite", "standalone", "--target", "valkey"] + quick_flag,
            )
        else:
            print(f"[skip] Valkey image '{valkey_img}' not found locally")

        if redis_stack_img and docker_image_exists(redis_stack_img):
            print(f"=== [3b/5] Standalone: Redis Stack ({redis_stack_img}) ===")
            report["standalone"]["redis_stack"] = run_in_container_pair(
                repo_root, gemini_img, redis_stack_img,
                [
                    "redis-server --bind 127.0.0.1 --port 6379 --save '' --appendonly no --loglevel warning "
                    "--loadmodule /opt/redis-stack/lib/redisearch.so "
                    "--loadmodule /opt/redis-stack/lib/rejson.so "
                    "--loadmodule /opt/redis-stack/lib/redisbloom.so"
                ],
                ["--suite", "standalone", "--target", "redis_stack"] + quick_flag,
            )

    # --- Cluster scaling benchmarks (1-node vs 3-node) ---
    print("=== [4/5] Cluster Scaling: gemini-search (1-node vs 3-node) ===")
    report["cluster"]["gemini_1n"] = run_in_container_pair(
        repo_root, gemini_img, gemini_img,
        [
            f"valkey-server --bind 127.0.0.1 --port 7001 --save '' --appendonly no --loglevel warning "
            f"--loadmodule {so_dir}/gemini_search.so"
        ],
        ["--suite", "cluster", "--target", "gemini", "--ports", "7001"] + quick_flag,
        mount_repo=True,
    )
    report["cluster"]["gemini_3n"] = run_in_container_pair(
        repo_root, gemini_img, gemini_img,
        [
            f"mkdir -p /tmp/n1 /tmp/n2 /tmp/n3 && "
            f"valkey-server --dir /tmp/n1 --bind 127.0.0.1 --port 7001 --save '' --appendonly no --loglevel warning "
            f"--cluster-enabled yes --cluster-config-file n1.conf --cluster-node-timeout 5000 "
            f"--loadmodule {so_dir}/gemini_search.so --daemonize yes && "
            f"valkey-server --dir /tmp/n2 --bind 127.0.0.1 --port 7002 --save '' --appendonly no --loglevel warning "
            f"--cluster-enabled yes --cluster-config-file n2.conf --cluster-node-timeout 5000 "
            f"--loadmodule {so_dir}/gemini_search.so --daemonize yes && "
            f"valkey-server --dir /tmp/n3 --bind 127.0.0.1 --port 7003 --save '' --appendonly no --loglevel warning "
            f"--cluster-enabled yes --cluster-config-file n3.conf --cluster-node-timeout 5000 "
            f"--loadmodule {so_dir}/gemini_search.so"
        ],
        ["--suite", "cluster", "--target", "gemini", "--ports", "7001,7002,7003"] + quick_flag,
        mount_repo=True,
    )

    if not args.only_gemini and docker_image_exists(valkey_img):
        print(f"=== [5/5] Cluster Scaling: Valkey Search ({valkey_img}, 1-node vs 3-node) ===")
        report["cluster"]["valkey_1n"] = run_in_container_pair(
            repo_root, gemini_img, valkey_img,
            [
                "valkey-server --bind 127.0.0.1 --port 7001 --save '' --appendonly no --loglevel warning "
                "--loadmodule /usr/lib/valkey/libsearch.so"
            ],
            ["--suite", "cluster", "--target", "valkey", "--ports", "7001"] + quick_flag,
        )
        report["cluster"]["valkey_3n"] = run_in_container_pair(
            repo_root, gemini_img, valkey_img,
            [
                # Valkey Search 1.0.3 requires the module flag in a config file.
                "echo 'loadmodule /usr/lib/valkey/libsearch.so --use-coordinator' > /tmp/search.conf && "
                "mkdir -p /tmp/n1 /tmp/n2 /tmp/n3 && "
                "valkey-server /tmp/search.conf --dir /tmp/n1 --bind 127.0.0.1 --port 7001 --save '' --appendonly no --loglevel warning "
                "--cluster-enabled yes --cluster-config-file n1.conf --cluster-node-timeout 5000 "
                "--daemonize yes && "
                "valkey-server /tmp/search.conf --dir /tmp/n2 --bind 127.0.0.1 --port 7002 --save '' --appendonly no --loglevel warning "
                "--cluster-enabled yes --cluster-config-file n2.conf --cluster-node-timeout 5000 "
                "--daemonize yes && "
                "valkey-server /tmp/search.conf --dir /tmp/n3 --bind 127.0.0.1 --port 7003 --save '' --appendonly no --loglevel warning "
                "--cluster-enabled yes --cluster-config-file n3.conf --cluster-node-timeout 5000"
            ],
            ["--suite", "cluster", "--target", "valkey", "--ports", "7001,7002,7003"] + quick_flag,
        )

    out_json.write_text(json.dumps(report, indent=2) + "\n")
    print(f"\nSaved raw results to {out_json}")

    # Generate SVG charts & Markdown report
    gen_script = repo_root / "ci" / "gen_bench_charts.py"
    if gen_script.exists():
        subprocess.check_call([sys.executable, str(gen_script), str(out_json)])


def main() -> None:
    parser = argparse.ArgumentParser(description="Reproducible Head-to-Head Benchmark for gemini-module (Valkey 9.1.5, All 9 Modules)")
    parser.add_argument("--worker", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument(
        "--suite",
        choices=["standalone", "cluster", "bitmap", "timeseries", "graph", "ratelimit", "queue", "crdt"],
        default="standalone",
    )
    parser.add_argument("--target", default="gemini")
    parser.add_argument("--ports", default="7001")
    parser.add_argument("--crdt-so", default="/src/build/gemini_crdt.so", help=argparse.SUPPRESS)
    parser.add_argument("--crdt-syncer-bin", default="", help="Path inside container to Linux gemini-crdt-syncer binary")
    parser.add_argument("--py-syncer", default="/work/examples/crdt_syncer/crdt_syncer.py", help=argparse.SUPPRESS)
    parser.add_argument("--quick", action="store_true", help="Shorter dataset/duration for quick smoke run")
    parser.add_argument("--gemini-image", default="gemini-module:valkey9")
    parser.add_argument("--valkey-image", default="valkey/valkey-bundle:9.0")
    parser.add_argument("--redis-stack-image", default="")
    parser.add_argument("--only-gemini", action="store_true", help="Re-run only gemini-module targets and merge with existing baseline JSON")
    parser.add_argument("--only-bitmap", action="store_true", help="Re-run only gemini-bitmap vs native Valkey bitmap and merge with existing JSON")
    parser.add_argument("--only-timeseries", action="store_true", help="Re-run only gemini-timeseries vs RedisTimeSeries and merge with existing JSON")
    parser.add_argument("--only-graph", action="store_true", help="Re-run only gemini-graph vs Lua Set-BFS and merge with existing JSON")
    parser.add_argument("--only-ratelimit", action="store_true", help="Re-run only gemini-ratelimit vs Lua and merge with existing JSON")
    parser.add_argument("--only-queue", action="store_true", help="Re-run only gemini-queue vs BullMQ-style Lua and merge with existing JSON")
    parser.add_argument("--only-crdt", action="store_true", help="Re-run only gemini-crdt + crdt-syncer and merge with existing JSON")
    args = parser.parse_args()

    if args.worker:
        run_worker(args)
    else:
        orchestrate(args)


if __name__ == "__main__":
    main()
