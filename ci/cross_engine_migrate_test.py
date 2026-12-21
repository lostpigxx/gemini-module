#!/usr/bin/env python3
"""Cross-Engine Migration & Replication Test: Redis 7.2.11 -> Valkey 9.0.5.

Verifies all 9 gemini-module shared libraries (single .so exporting both
RedisModule_OnLoad and ValkeyModule_OnLoad):
  - gemini_bloom.so      (BF / CF / CMS / Top-K / T-Digest)
  - gemini_json.so       (JSON.*)
  - gemini_search.so     (FT.* ON HASH & ON JSON, HNSW, Alias, Suggest, Synonym)
  - gemini_bitmap.so     (RB.* 32/64-bit Array/Bitset/Run, SIMD analytics, RDB/AOF)
  - gemini_timeseries.so (TS.* Gorilla compression, Compaction Rules, Label Index, OpenBucket RDB)
  - gemini_graph.so      (G.* Bi-Temporal Property Graph, SUPERSEDE/EXPIRE, Subgraph, ShortestPath, PPR)
  - gemini_ratelimit.so  (rules, leases and settlement)
  - gemini_queue.so      (leases, delayed jobs and dependencies)
  - gemini_crdt.so       (CRDT.* multi-active data types & delta-state sync)

Stages:
  1. In-place RDB Upgrade: write rich 9-module dataset on Redis 7.2.11, SAVE,
     mount the exact same dump.rdb + .so binaries into Valkey 9.0.5, and assert
     100% logical + DEBUG DIGEST parity.
  2. Live Cross-Engine PSYNC: Redis 7.2.11 Master -> Valkey 9.0.5 Replica
     (full RDB sync + incremental streaming mutations across all 9 modules)
     and assert 100% live parity.

Usage:
  python3 ci/cross_engine_migrate_test.py
  python3 ci/cross_engine_migrate_test.py --valkey-image valkey/valkey:9.1
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

MODULES = (
    "gemini_bloom.so",
    "gemini_json.so",
    "gemini_search.so",
    "gemini_bitmap.so",
    "gemini_timeseries.so",
    "gemini_graph.so",
    "gemini_ratelimit.so",
    "gemini_queue.so",
    "gemini_crdt.so",
)

# gemini-crdt accepts writes only on a server with a site identifier.
CRDT_SITE_ARGS = ["--GeminiCRDT.site-id", "ce1"]
CRDT_KEYS = ("ce:crdt:cnt", "ce:crdt:set", "ce:crdt:lww", "ce:crdt:mv", "ce:crdt:map")


def sh(cmd: list[str], check: bool = True, capture: bool = False) -> subprocess.CompletedProcess:
    res = subprocess.run(cmd, check=False, text=True, capture_output=capture)
    if check and res.returncode != 0:
        if capture:
            if res.stdout:
                sys.stderr.write(f"--- STDOUT ---\n{res.stdout}\n")
            if res.stderr:
                sys.stderr.write(f"--- STDERR ---\n{res.stderr}\n")
        res.check_returncode()
    return res


def ensure_linux_modules(repo_root: Path, redis_image: str, rebuild: bool) -> None:
    out_dir = repo_root / "build_linux"
    if not rebuild and all((out_dir / m).exists() for m in MODULES):
        return
    print(f"==> Building Linux Release modules in {redis_image} -> {out_dir}")
    build_cmd = (
        "cmake -B /src/build_linux -S /src -DCMAKE_BUILD_TYPE=Release && "
        "cmake --build /src/build_linux --target "
        "gemini_bloom gemini_json gemini_search gemini_bitmap gemini_timeseries gemini_graph gemini_ratelimit gemini_queue gemini_crdt -j$(nproc)"
    )
    sh([
        "docker", "run", "--rm",
        "-v", f"{repo_root}:/src",
        redis_image,
        "bash", "-lc", build_cmd,
    ])


def docker_rm_f(name: str) -> None:
    subprocess.run(["docker", "rm", "-f", name], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def run_worker_in_net(repo_root: Path, redis_image: str, net_container: str, mode: str,
                      port1: int, port2: int = 0) -> str:
    cmd = [
        "docker", "run", "--rm",
        "--network", f"container:{net_container}",
        "-v", f"{repo_root}:/src:ro",
        redis_image,
        "python3", "/src/ci/cross_engine_migrate_test.py",
        "--worker", mode,
        "--port1", str(port1),
        "--port2", str(port2),
    ]
    res = sh(cmd, check=True, capture=True)
    if res.stderr:
        sys.stderr.write(res.stderr)
    return res.stdout


# ---------------------------------------------------------------------------
# Worker code (executed inside container with redis-py over 127.0.0.1)
# ---------------------------------------------------------------------------

def wait_ready(port: int, timeout_s: float = 15.0):
    import redis
    deadline = time.time() + timeout_s
    last_err = None
    while time.time() < deadline:
        try:
            r = redis.Redis(host="127.0.0.1", port=port, decode_responses=False)
            if r.ping():
                return r
        except Exception as e:
            last_err = e
            time.sleep(0.1)
    raise RuntimeError(f"Server on port {port} not ready: {last_err}")


def populate_crdt_dataset(r) -> None:
    r.execute_command("CRDT.COUNTER.INCRBY", "ce:crdt:cnt", "9")
    r.execute_command("CRDT.COUNTER.DECRBY", "ce:crdt:cnt", "2")
    r.execute_command("CRDT.SET.ADD", "ce:crdt:set", *[f"m{i}" for i in range(50)])
    r.execute_command("CRDT.SET.REM", "ce:crdt:set", "m3", "m7")
    r.execute_command("CRDT.LWW.SET", "ce:crdt:lww", "v1")
    r.execute_command("CRDT.MVREG.SET", "ce:crdt:mv", "x")
    r.execute_command("CRDT.MAP.SET", "ce:crdt:map", "f1", "v1", "f2", "v2")
    r.execute_command("CRDT.MAP.INCRBY", "ce:crdt:map", "n", "4")
    r.execute_command("CRDT.MAP.DEL", "ce:crdt:map", "f2")


def crdt_info(r, key: str) -> dict:
    res = r.execute_command("CRDT.INFO", key)
    if isinstance(res, dict):
        items = list(res.items())
    else:
        items = list(zip(res[0::2], res[1::2]))
    return {(k.decode() if isinstance(k, bytes) else k): v for k, v in items}


def verify_crdt_dataset(r, label: str) -> None:
    assert int(r.execute_command("CRDT.COUNTER.GET", "ce:crdt:cnt")) == 7, f"[{label}] CRDT counter mismatch"
    assert int(r.execute_command("CRDT.SET.CARD", "ce:crdt:set")) == 48, f"[{label}] CRDT set mismatch"
    lww = r.execute_command("CRDT.LWW.GET", "ce:crdt:lww")
    assert lww in (b"v1", "v1"), f"[{label}] CRDT LWW mismatch: {lww!r}"
    for k in CRDT_KEYS:
        b = crdt_info(r, k)["binding"]
        assert b in (b"ok", "ok"), f"[{label}] CRDT key binding of {k} lost: {b!r}"


def verify_crdt_new_writer(r, label: str) -> None:
    """The first write after loading the RDB on another engine uses a new writer."""
    before = int(crdt_info(r, "ce:crdt:set")["writers"])
    assert int(r.execute_command("CRDT.SET.ADD", "ce:crdt:set", "after-load")) == 1
    after = int(crdt_info(r, "ce:crdt:set")["writers"])
    assert after == before + 1, f"[{label}] write after load did not allocate a new writer: {before} -> {after}"


def populate_dataset(r) -> dict:
    import struct

    # 1. gemini-bloom (all 5 structures)
    r.execute_command("BF.RESERVE", "ce:bf", "0.01", "1000")
    r.execute_command("BF.MADD", "ce:bf", "alpha", "beta", "gamma", "delta")
    r.execute_command("CF.RESERVE", "ce:cf", "1000")
    r.execute_command("CF.ADD", "ce:cf", "ck1")
    r.execute_command("CF.ADD", "ce:cf", "ck2")
    r.execute_command("CMS.INITBYDIM", "ce:cms", "256", "5")
    r.execute_command("CMS.INCRBY", "ce:cms", "hot", "42", "warm", "7")
    r.execute_command("TOPK.RESERVE", "ce:topk", "3", "64", "4", "0.9")
    for _ in range(10):
        r.execute_command("TOPK.ADD", "ce:topk", "top1", "top1", "top2", "top3")
    r.execute_command("TDIGEST.CREATE", "ce:td", "COMPRESSION", "100")
    r.execute_command("TDIGEST.ADD", "ce:td", *[str(i) for i in range(1, 201)])

    # 2. gemini-json
    r.execute_command("JSON.SET", "ce:json:1", "$", json.dumps({
        "title": "cross engine valkey migration",
        "tags": ["redis7", "valkey9", "bitmap"],
        "scores": [10, 20, 30, 40, 50],
        "nested": {"ok": True, "pi": 3.14159},
    }))

    # 3. gemini-search (ON HASH with HNSW + ON JSON + Alias + Suggest + Synonym)
    r.execute_command(
        "FT.CREATE", "ce:idx:hash", "ON", "HASH", "PREFIX", "1", "ce:doc:",
        "SCHEMA",
        "title", "TEXT",
        "cat", "TAG",
        "score", "NUMERIC", "SORTABLE",
        "vec", "VECTOR", "HNSW", "6", "TYPE", "FLOAT32", "DIM", "4", "DISTANCE_METRIC", "COSINE",
    )
    v1 = struct.pack("<4f", 1.0, 0.0, 0.0, 0.0)
    v2 = struct.pack("<4f", 0.0, 1.0, 0.0, 0.0)
    r.hset("ce:doc:1", mapping={"title": "roaring bitmap simd", "cat": "engine", "score": "99", "vec": v1})
    r.hset("ce:doc:2", mapping={"title": "valkey module migration", "cat": "ops", "score": "88", "vec": v2})
    r.execute_command("FT.ALIASADD", "ce:alias", "ce:idx:hash")
    r.execute_command("FT.SUGADD", "ce:sug", "roaring bitmap", "10.0")
    r.execute_command("FT.SYNUPDATE", "ce:idx:hash", "syn1", "simd", "avx2")

    r.execute_command(
        "FT.CREATE", "ce:idx:json", "ON", "JSON", "PREFIX", "1", "ce:json:",
        "SCHEMA", "$.title", "AS", "title", "TEXT", "$.tags[*]", "AS", "tags", "TAG",
    )

    # 4. gemini-bitmap (Array + Bitset + Run + 64-bit shards + UINT64_MAX)
    u64_max = str((1 << 64) - 1)
    i64_over = str(1 << 63)
    # Sparse 64-bit Array containers
    r.execute_command("RB.ADD", "ce:rb:sparse64", "0", "7", "42", str(1 << 32), i64_over, u64_max)
    # Dense Bitset container (>4096 scattered bits in chunk 0)
    dense_vals = [str(i * 3) for i in range(6000)]
    for off in range(0, len(dense_vals), 500):
        r.execute_command("RB.ADD", "ce:rb:dense", *dense_vals[off:off + 500])
    # Run (RLE) container
    r.execute_command("RB.SETRANGE", "ce:rb:run", "100000", "299999")
    r.execute_command("RB.OPTIMIZE", "ce:rb:run")
    # Multi-shard mixed + materialized op
    r.execute_command("RB.OP", "OR", "ce:rb:union", "ce:rb:sparse64", "ce:rb:dense", "ce:rb:run")

    # 5. gemini-timeseries (Gorilla compressed + uncompressed + Compaction Rule + OpenBucket + Label Index)
    r.execute_command(
        "TS.CREATE", "ce:ts:avg",
        "ENCODING", "COMPRESSED", "DUPLICATE_POLICY", "LAST",
        "LABELS", "metric", "temp_avg", "region", "us", "role", "compaction",
    )
    r.execute_command(
        "TS.CREATE", "ce:ts:raw1",
        "ENCODING", "COMPRESSED", "CHUNK_SIZE", "256", "DUPLICATE_POLICY", "LAST",
        "LABELS", "metric", "temp", "region", "us", "host", "h1",
    )
    r.execute_command(
        "TS.CREATE", "ce:ts:raw2",
        "ENCODING", "UNCOMPRESSED", "CHUNK_SIZE", "256", "DUPLICATE_POLICY", "LAST",
        "LABELS", "metric", "temp", "region", "eu", "host", "h2",
    )
    r.execute_command("TS.CREATERULE", "ce:ts:raw1", "ce:ts:avg", "AGGREGATION", "avg", "5000")
    for i in range(23):
        ts_ms = 1_700_000_000_000 + i * 1000
        r.execute_command("TS.ADD", "ce:ts:raw1", str(ts_ms), f"{20.0 + (i % 7) * 0.5:.3f}")
        r.execute_command("TS.ADD", "ce:ts:raw2", str(ts_ms), f"{15.0 + (i % 5) * 0.25:.3f}")

    # 6. gemini-graph (Bi-Temporal Property Graph: nodes, weighted edges, SUPERSEDE, EXPIRE, PPR)
    r.execute_command("G.NODE.SET", "ce:graph:1", "alice", "LABELS", "1", "Person", "PROPS", "1", "role", "lead")
    r.execute_command("G.NODE.SET", "ce:graph:1", "bob", "LABELS", "1", "Person", "PROPS", "1", "role", "eng")
    r.execute_command("G.NODE.SET", "ce:graph:1", "proj_a", "LABELS", "1", "Project", "PROPS", "1", "tier", "1")
    r.execute_command("G.NODE.SET", "ce:graph:1", "proj_b", "LABELS", "1", "Project", "PROPS", "1", "tier", "2")
    e0 = int(r.execute_command(
        "G.EDGE.ADD", "ce:graph:1", "alice", "proj_a", "WORKS_ON",
        "WEIGHT", "2.0", "VALID_FROM", "1000", "PROPS", "1", "sprint", "1",
    ))
    e1 = int(r.execute_command(
        "G.EDGE.ADD", "ce:graph:1", "alice", "bob", "COLLABS",
        "WEIGHT", "1.5", "VALID_FROM", "1000",
    ))
    e2 = int(r.execute_command(
        "G.EDGE.ADD", "ce:graph:1", "bob", "proj_b", "WORKS_ON",
        "WEIGHT", "1.0", "VALID_FROM", "1000",
    ))
    # Atomically supersede alice->proj_a with alice->proj_b at ts=2000, and expire e1 at ts=2500
    e_new = int(r.execute_command(
        "G.EDGE.SUPERSEDE", "ce:graph:1", str(e0), "alice", "proj_b", "WORKS_ON",
        "AT", "2000", "WEIGHT", "3.0", "PROPS", "1", "sprint", "2",
    ))
    r.execute_command("G.EDGE.EXPIRE", "ce:graph:1", str(e1), "AT", "2500")

    # 7. gemini-ratelimit (Composite RPM + TPM + SlidingWindow + Concurrency with active lease)
    r.execute_command(
        "RL.CREATE", "ce:rl:1",
        "RULE", "rpm", "GCRA", "LIMIT", "60", "PERIOD", "60000", "BURST", "10",
        "RULE", "tpm", "TOKEN_BUCKET", "CAPACITY", "50000", "REFILL", "50000", "PERIOD", "60000", "MAX_DEBT", "5000",
        "RULE", "win", "SLIDING_WINDOW", "LIMIT", "100", "PERIOD", "60000",
        "RULE", "conc", "CONCURRENCY", "LIMIT", "4", "DEFAULT_TTL", "60000",
    )
    r.execute_command(
        "RL.ACQUIRE", "ce:rl:1", "LEASE", "ce_l1", "TTL", "600000", "NOW", "10000",
        "COST", "rpm", "1", "tpm", "4000", "win", "2", "conc", "1",
    )

    # 8. gemini-queue (Priority + DAG + Active lease + Delayed job)
    r.execute_command("Q.ENQUEUE", "ce:q:1", "root_work", "ID", "root", "PRIORITY", "10", "LEASE_TTL", "600000")
    r.execute_command("Q.ENQUEUE", "ce:q:1", "child_work", "ID", "child", "DEPENDS_ON", "1", "root")
    r.execute_command("Q.ENQUEUE", "ce:q:1", "delayed_work", "ID", "del1", "DELAY", "600000")
    r.execute_command("Q.DEQUEUE", "ce:q:1", "WORKER", "ce_w")

    # 9. gemini-crdt (all five types, with removes and a deleted map field)
    populate_crdt_dataset(r)

    # Capture ground truth digests & query outputs
    digest_keys = [
        "ce:bf", "ce:cf", "ce:cms", "ce:topk", "ce:td",
        "ce:json:1",
        "ce:rb:sparse64", "ce:rb:dense", "ce:rb:run", "ce:rb:union",
        "ce:ts:raw1", "ce:ts:raw2", "ce:ts:avg",
        "ce:graph:1",
        "ce:rl:1",
        "ce:q:1",
        *CRDT_KEYS,
    ]
    digests = {k: r.execute_command("DEBUG", "DIGEST-VALUE", k)[0].decode() for k in digest_keys}
    ts_avg_latest = r.execute_command("TS.GET", "ce:ts:avg", "LATEST")
    ts_mrange = r.execute_command("TS.MRANGE", "-", "+", "FILTER", "metric=temp", "GROUPBY", "region", "REDUCE", "avg")
    g_nb_hist = r.execute_command("G.NEIGHBORS", "ce:graph:1", "alice", "DIR", "OUT", "AT", "1500")
    g_nb_cur = r.execute_command("G.NEIGHBORS", "ce:graph:1", "alice", "DIR", "OUT")
    g_ppr = r.execute_command(
        "G.PPR", "ce:graph:1", "SEEDS", "1", "alice", "1.0", "WEIGHTED_SEEDS",
        "ITER", "15", "TOPK", "3", "DIR", "OUT", "AT", "1500", "EXCLUDE_SEEDS",
    )
    return {
        "digests": digests,
        "rb_union_card": int(r.execute_command("RB.CARD", "ce:rb:union")),
        "rb_and_card": int(r.execute_command("RB.OPCARD", "AND", "ce:rb:dense", "ce:rb:union")),
        "rb_jaccard": round(float(r.execute_command("RB.JACCARD", "ce:rb:dense", "ce:rb:union")), 6),
        "rb_max": r.execute_command("RB.MAX", "ce:rb:sparse64").decode(),
        "topk": [x.decode() if isinstance(x, bytes) else str(x) for x in r.execute_command("TOPK.LIST", "ce:topk")],
        "ts_raw1_len": len(r.execute_command("TS.RANGE", "ce:ts:raw1", "-", "+")),
        "ts_avg_latest": [int(ts_avg_latest[0]), round(float(ts_avg_latest[1]), 6)],
        "ts_mrange_groups": len(ts_mrange),
        "ts_queryindex": sorted(x.decode() if isinstance(x, bytes) else str(x)
                                for x in r.execute_command("TS.QUERYINDEX", "metric=temp")),
        "g_e_new": e_new,
        "g_e2": e2,
        "g_nb_hist_len": len(g_nb_hist),
        "g_nb_cur_len": len(g_nb_cur),
        "g_ppr_len": len(g_ppr),
    }


def ft_search_total_and_ids(res) -> tuple[int, list[bytes]]:
    if isinstance(res, dict):
        total = int(res.get(b"total_results", res.get("total_results", 0)))
        docs = res.get(b"results", res.get("results", []))
        ids = []
        for d in docs:
            doc_id = d.get(b"id", d.get("id")) if isinstance(d, dict) else d
            ids.append(doc_id.encode() if isinstance(doc_id, str) else doc_id)
        return total, ids
    # RESP2 NOCONTENT: [total, id1, id2, ...]
    return int(res[0]), [x.encode() if isinstance(x, str) else x for x in res[1:]]


def verify_dataset(r, expected: dict, label: str) -> None:
    import struct

    # Verify DEBUG DIGEST-VALUE parity across all 9 module key types
    for k, exp_d in expected["digests"].items():
        got_d = r.execute_command("DEBUG", "DIGEST-VALUE", k)[0].decode()
        assert got_d == exp_d, f"[{label}] DEBUG DIGEST mismatch on {k}: got={got_d} expected={exp_d}"

    # Verify Bloom family
    assert r.execute_command("BF.EXISTS", "ce:bf", "gamma") == 1
    assert r.execute_command("BF.EXISTS", "ce:bf", "absent") == 0
    assert r.execute_command("CF.EXISTS", "ce:cf", "ck1") == 1
    assert r.execute_command("CMS.QUERY", "ce:cms", "hot") == [42]
    got_topk = [x.decode() if isinstance(x, bytes) else str(x) for x in r.execute_command("TOPK.LIST", "ce:topk")]
    assert got_topk == expected["topk"], f"[{label}] TOPK mismatch: {got_topk} != {expected['topk']}"
    q50 = float(r.execute_command("TDIGEST.QUANTILE", "ce:td", "0.5")[0])
    assert 95.0 <= q50 <= 106.0, f"[{label}] TDIGEST p50 out of range: {q50}"

    # Verify JSON
    j = json.loads(r.execute_command("JSON.GET", "ce:json:1", "$.scores"))
    assert j == [[10, 20, 30, 40, 50]], f"[{label}] JSON mismatch: {j}"

    # Verify Search (BM25 + Synonym + Alias + HNSW KNN + Suggest + ON JSON)
    tot, ids = ft_search_total_and_ids(r.execute_command("FT.SEARCH", "ce:alias", "avx2", "NOCONTENT"))
    assert tot == 1 and ids == [b"ce:doc:1"], f"[{label}] Search syn/alias mismatch: {(tot, ids)}"
    v1 = struct.pack("<4f", 1.0, 0.0, 0.0, 0.0)
    tot, ids = ft_search_total_and_ids(r.execute_command(
        "FT.SEARCH", "ce:idx:hash", "*=>[KNN 1 @vec $q]", "PARAMS", "2", "q", v1, "NOCONTENT", "DIALECT", "2"
    ))
    assert tot == 1 and ids == [b"ce:doc:1"], f"[{label}] Search KNN mismatch: {(tot, ids)}"
    tot, ids = ft_search_total_and_ids(r.execute_command("FT.SEARCH", "ce:idx:json", "@tags:{valkey9}", "NOCONTENT"))
    assert tot == 1 and ids == [b"ce:json:1"], f"[{label}] Search ON JSON mismatch: {(tot, ids)}"
    sugs = r.execute_command("FT.SUGGET", "ce:sug", "roar")
    assert sugs == [b"roaring bitmap"], f"[{label}] Suggest mismatch: {sugs}"

    # Verify Bitmap (64-bit, SIMD analytics, order stats, RB.STAT)
    assert int(r.execute_command("RB.CARD", "ce:rb:union")) == expected["rb_union_card"]
    assert int(r.execute_command("RB.OPCARD", "AND", "ce:rb:dense", "ce:rb:union")) == expected["rb_and_card"]
    got_jac = round(float(r.execute_command("RB.JACCARD", "ce:rb:dense", "ce:rb:union")), 6)
    assert abs(got_jac - expected["rb_jaccard"]) < 1e-6
    assert r.execute_command("RB.MAX", "ce:rb:sparse64").decode() == expected["rb_max"]
    assert r.execute_command("RB.GET", "ce:rb:run", "250000") == 1
    assert r.execute_command("RB.GET", "ce:rb:run", "300000") == 0

    # Verify TimeSeries (Gorilla range, OpenBucket LATEST, Label Index, MRANGE GROUPBY)
    assert len(r.execute_command("TS.RANGE", "ce:ts:raw1", "-", "+")) == expected["ts_raw1_len"], (
        f"[{label}] TS.RANGE length mismatch"
    )
    got_latest = r.execute_command("TS.GET", "ce:ts:avg", "LATEST")
    assert [int(got_latest[0]), round(float(got_latest[1]), 6)] == expected["ts_avg_latest"], (
        f"[{label}] TS.GET LATEST OpenBucket mismatch: {got_latest} != {expected['ts_avg_latest']}"
    )
    got_qidx = sorted(x.decode() if isinstance(x, bytes) else str(x)
                      for x in r.execute_command("TS.QUERYINDEX", "metric=temp"))
    assert got_qidx == expected["ts_queryindex"], f"[{label}] TS.QUERYINDEX mismatch: {got_qidx}"
    got_mrange = r.execute_command("TS.MRANGE", "-", "+", "FILTER", "metric=temp", "GROUPBY", "region", "REDUCE", "avg")
    assert len(got_mrange) == expected["ts_mrange_groups"], f"[{label}] TS.MRANGE group count mismatch"

    # Verify Graph (EdgeId preservation, Bi-Temporal slicing, Subgraph, ShortestPath, PPR)
    assert r.execute_command("G.NODE.EXISTS", "ce:graph:1", "alice") == 1
    edge_new = r.execute_command("G.EDGE.GET", "ce:graph:1", str(expected["g_e_new"]))
    assert edge_new is not None, f"[{label}] Graph EdgeId {expected['g_e_new']} lost after reload"
    nb_hist = r.execute_command("G.NEIGHBORS", "ce:graph:1", "alice", "DIR", "OUT", "AT", "1500")
    nb_cur = r.execute_command("G.NEIGHBORS", "ce:graph:1", "alice", "DIR", "OUT")
    assert len(nb_hist) == expected["g_nb_hist_len"], f"[{label}] Graph historical neighbors mismatch"
    assert len(nb_cur) == expected["g_nb_cur_len"], f"[{label}] Graph current neighbors mismatch"
    sp = r.execute_command("G.SHORTESTPATH", "ce:graph:1", "alice", "proj_b", "DIR", "OUT", "AT", "1500")
    assert sp is not None and len(sp) > 0, f"[{label}] Graph shortest path failed"
    ppr = r.execute_command(
        "G.PPR", "ce:graph:1", "SEEDS", "1", "alice", "1.0", "WEIGHTED_SEEDS",
        "ITER", "15", "TOPK", "3", "DIR", "OUT", "AT", "1500", "EXCLUDE_SEEDS",
    )
    assert len(ppr) == expected["g_ppr_len"], f"[{label}] Graph PPR length mismatch"

    # Verify RateLimit (active lease & rule state preserved across Redis 7 -> Valkey 9 RDB reload)
    rl_info = r.execute_command("RL.INFO", "ce:rl:1", "NOW", "10000")
    assert rl_info is not None and len(rl_info) > 0, f"[{label}] RL.INFO failed after reload"

    # Verify CRDT values and key binding
    verify_crdt_dataset(r, label)


def worker_populate_and_save(port: int) -> None:
    r = wait_ready(port)
    meta = populate_dataset(r)
    r.save()
    print(json.dumps(meta))


def worker_verify_rdb(port: int, meta_json: str) -> None:
    r = wait_ready(port)
    info = r.info("server")
    assert "valkey_version" in info or b"valkey_version" in info, f"Expected Valkey server, got {info}"
    verify_dataset(r, json.loads(meta_json), label="RDB-Upgrade-Valkey9")
    verify_crdt_new_writer(r, label="RDB-Upgrade-Valkey9")
    print("RDB_UPGRADE_OK")


def worker_psync(master_port: int, replica_port: int) -> None:
    m = wait_ready(master_port)
    rep = wait_ready(replica_port)

    # 1. Populate initial data on Redis 7 Master
    meta = populate_dataset(m)

    # 2. Attach Valkey 9 Replica (triggers full RDB PSYNC)
    rep.execute_command("REPLICAOF", "127.0.0.1", str(master_port))
    deadline = time.time() + 20.0
    while time.time() < deadline:
        info = rep.info("replication")
        if info.get("master_link_status") == "up":
            break
        time.sleep(0.1)
    else:
        raise RuntimeError(f"Replica failed to sync: {rep.info('replication')}")

    assert m.execute_command("WAIT", "1", "10000") == 1, rep.info("replication")
    verify_dataset(rep, meta, label="PSYNC-Full-Valkey9")

    # 3. Stream incremental mutations across all 9 modules
    m.execute_command("RB.ADD", "ce:rb:sparse64", "999999", str((1 << 63) + 77))
    m.execute_command("RB.REM", "ce:rb:sparse64", "7")
    m.execute_command("RB.CLEARRANGE", "ce:rb:run", "150000", "199999")
    m.execute_command("RB.FLIPRANGE", "ce:rb:run", "299990", "300010")
    m.execute_command("RB.OP", "XOR", "ce:rb:xored", "ce:rb:sparse64", "ce:rb:run")
    blob = m.execute_command("RB.EXPORT", "ce:rb:xored")
    m.execute_command("RB.IMPORT", "ce:rb:imported", blob)
    m.execute_command("BF.ADD", "ce:bf", "live_stream_item")
    m.execute_command("JSON.SET", "ce:json:1", "$.nested.live", "true")
    m.hset("ce:doc:3", mapping={"title": "live psync delta", "cat": "ops", "score": "77"})
    # TimeSeries incremental: deterministic '*' auto-timestamp + explicit TS.MADD + label update
    m.execute_command("TS.ADD", "ce:ts:raw1", "*", "42.5")
    m.execute_command("TS.MADD", "ce:ts:raw2", "1700000099000", "31.25")
    m.execute_command("TS.ALTER", "ce:ts:raw2", "LABELS", "metric", "temp", "region", "eu", "host", "h2", "live", "yes")
    # Graph incremental: node upsert + edge add + atomic supersede with explicit timestamp
    m.execute_command("G.NODE.SET", "ce:graph:1", "carol", "LABELS", "1", "Person", "PROPS", "1", "role", "pm")
    e_live = int(m.execute_command(
        "G.EDGE.ADD", "ce:graph:1", "carol", "proj_b", "MANAGES",
        "WEIGHT", "2.5", "VALID_FROM", "3000",
    ))
    m.execute_command(
        "G.EDGE.SUPERSEDE", "ce:graph:1", str(meta["g_e_new"]), "alice", "carol", "REPORTS_TO",
        "AT", "3500", "WEIGHT", "1.0",
    )
    # RateLimit incremental: settle active lease + acquire new lease + throttle
    m.execute_command("RL.SETTLE", "ce:rl:1", "ce_l1", "NOW", "12000", "ACTUAL", "tpm", "1500")
    m.execute_command("RL.ACQUIRE", "ce:rl:1", "LEASE", "ce_l2", "TTL", "60000", "COST", "rpm", "1", "tpm", "2000", "conc", "1")
    m.execute_command("Q.ENQUEUE", "ce:q:1", "streamed", "ID", "delta", "DEPENDS_ON", "1", "root")
    m.execute_command("RL.THROTTLE", "ce:rl:fast", "100", "60000", "10", "COST", "2")
    # CRDT incremental: writes on the master replicate as effect deltas
    m.execute_command("CRDT.SET.ADD", "ce:crdt:set", "live")
    m.execute_command("CRDT.SET.REM", "ce:crdt:set", "m1")
    m.execute_command("CRDT.COUNTER.INCRBY", "ce:crdt:cnt", "5")
    m.execute_command("CRDT.MAP.SET", "ce:crdt:map", "f3", "v3")

    assert m.execute_command("WAIT", "1", "10000") == 1, rep.info("replication")

    # Verify incremental parity on Valkey 9 Replica
    for k in (
        "ce:rb:sparse64", "ce:rb:run", "ce:rb:xored", "ce:rb:imported",
        "ce:bf", "ce:json:1",
        "ce:ts:raw1", "ce:ts:raw2", "ce:ts:avg",
        "ce:graph:1",
        "ce:rl:1", "ce:rl:fast", "ce:q:1",
        *CRDT_KEYS,
    ):
        dm = m.execute_command("DEBUG", "DIGEST-VALUE", k)[0].decode()
        dr = rep.execute_command("DEBUG", "DIGEST-VALUE", k)[0].decode()
        assert dm == dr, f"[PSYNC-Incr] DEBUG DIGEST mismatch on {k}: master={dm} replica={dr}"

    assert rep.execute_command("BF.EXISTS", "ce:bf", "live_stream_item") == 1
    assert json.loads(rep.execute_command("JSON.GET", "ce:json:1", "$.nested.live")) == [True]
    tot, ids = ft_search_total_and_ids(rep.execute_command("FT.SEARCH", "ce:idx:hash", "delta", "NOCONTENT"))
    assert tot == 1 and ids == [b"ce:doc:3"], f"[PSYNC-Incr] Search mismatch: {(tot, ids)}"
    assert int(rep.execute_command("RB.OPCARD", "SYMDIFF", "ce:rb:xored", "ce:rb:imported")) == 0
    assert rep.execute_command("TS.QUERYINDEX", "live=yes") == [b"ce:ts:raw2"]
    assert rep.execute_command("G.NODE.EXISTS", "ce:graph:1", "carol") == 1
    assert int(rep.execute_command("CRDT.COUNTER.GET", "ce:crdt:cnt")) == 12
    assert int(rep.execute_command("CRDT.SET.ISMEMBER", "ce:crdt:set", "live")) == 1
    assert rep.execute_command("G.EDGE.GET", "ce:graph:1", str(e_live)) is not None
    assert rep.execute_command("Q.GET", "ce:q:1", "delta")
    print("PSYNC_OK")


# ---------------------------------------------------------------------------
# Host orchestrator
# ---------------------------------------------------------------------------

def loadmodule_args() -> list[str]:
    args: list[str] = []
    for m in MODULES:
        args.extend(["--loadmodule", f"/mods/{m}"])
    return args + CRDT_SITE_ARGS


def main() -> int:
    ap = argparse.ArgumentParser(description="Cross-engine Redis 7 -> Valkey 9 migration & PSYNC test")
    ap.add_argument("--redis-image", default="gemini-module:redis7")
    ap.add_argument("--valkey-image", default="valkey/valkey:9.0.5")
    ap.add_argument("--rebuild", action="store_true", help="Force rebuild of build_linux/*.so")
    ap.add_argument("--worker", default="")
    ap.add_argument("--port1", type=int, default=6379)
    ap.add_argument("--port2", type=int, default=6380)
    ap.add_argument("--meta", default="")
    args = ap.parse_args()

    if args.worker == "populate":
        worker_populate_and_save(args.port1)
        return 0
    if args.worker == "verify_rdb":
        worker_verify_rdb(args.port1, os.environ["MIGRATE_META_JSON"])
        return 0
    if args.worker == "psync":
        worker_psync(args.port1, args.port2)
        return 0

    repo_root = Path(__file__).resolve().parent.parent
    ensure_linux_modules(repo_root, args.redis_image, args.rebuild)

    data_dir = Path(tempfile.mkdtemp(prefix="gemini_cross_engine_"))
    os.chmod(data_dir, 0o777)
    r7_name = f"gemini_ce_r7_{os.getpid()}"
    v9_name = f"gemini_ce_v9_{os.getpid()}"
    try:
        # ── Stage 1: In-place RDB Upgrade (Redis 7.2.11 -> Valkey 9.0.5) ──
        print(f"=== [1/2] In-place RDB Upgrade: {args.redis_image} -> {args.valkey_image} ===")
        sh([
            "docker", "run", "-d", "--name", r7_name,
            "-v", f"{repo_root / 'build_linux'}:/mods:ro",
            "-v", f"{data_dir}:/data",
            args.redis_image,
            "redis-server", "--bind", "127.0.0.1", "--port", "6379",
            "--dir", "/data", "--dbfilename", "dump.rdb",
            "--save", "", "--appendonly", "no", "--loglevel", "warning",
            "--enable-debug-command", "local",
            *loadmodule_args(),
        ], capture=True)
        meta_json = run_worker_in_net(repo_root, args.redis_image, r7_name, "populate", 6379).strip()
        docker_rm_f(r7_name)
        assert (data_dir / "dump.rdb").exists(), "dump.rdb was not written by Redis 7"

        sh([
            "docker", "run", "-d", "--name", v9_name,
            "-v", f"{repo_root / 'build_linux'}:/mods:ro",
            "-v", f"{data_dir}:/data",
            args.valkey_image,
            "valkey-server", "--bind", "127.0.0.1", "--port", "6379",
            "--dir", "/data", "--dbfilename", "dump.rdb",
            "--save", "", "--appendonly", "no", "--loglevel", "warning",
            "--enable-debug-command", "local",
            *loadmodule_args(),
        ], capture=True)
        res = sh([
            "docker", "run", "--rm",
            "--network", f"container:{v9_name}",
            "-e", f"MIGRATE_META_JSON={meta_json}",
            "-v", f"{repo_root}:/src:ro",
            args.redis_image,
            "python3", "/src/ci/cross_engine_migrate_test.py",
            "--worker", "verify_rdb", "--port1", "6379",
        ], capture=True)
        assert "RDB_UPGRADE_OK" in res.stdout, res.stdout + res.stderr
        print("  PASS: In-place RDB upgrade (all 9 modules + DEBUG DIGEST parity)")
        docker_rm_f(v9_name)

        # ── Stage 2: Live Cross-Engine PSYNC (Redis 7 Master -> Valkey 9 Replica) ──
        print(f"=== [2/2] Live Cross-Engine PSYNC: {args.redis_image} Master -> {args.valkey_image} Replica ===")
        sh([
            "docker", "run", "-d", "--name", r7_name,
            "-v", f"{repo_root / 'build_linux'}:/mods:ro",
            args.redis_image,
            "redis-server", "--bind", "127.0.0.1", "--port", "6379",
            "--save", "", "--appendonly", "no", "--loglevel", "warning",
            "--repl-diskless-sync-delay", "0",
            "--enable-debug-command", "local",
            *loadmodule_args(),
        ], capture=True)
        sh([
            "docker", "run", "-d", "--name", v9_name,
            "--network", f"container:{r7_name}",
            "-v", f"{repo_root / 'build_linux'}:/mods:ro",
            args.valkey_image,
            "valkey-server", "--bind", "127.0.0.1", "--port", "6380",
            "--save", "", "--appendonly", "no", "--loglevel", "warning",
            "--repl-diskless-sync-delay", "0",
            "--enable-debug-command", "local",
            *loadmodule_args(),
        ], capture=True)
        out = run_worker_in_net(repo_root, args.redis_image, r7_name, "psync", 6379, 6380)
        assert "PSYNC_OK" in out, out
        print("  PASS: Live cross-engine PSYNC (full + incremental streaming across all 9 modules)")
        print("\nAll cross-engine Redis 7 -> Valkey 9 migration & replication tests PASSED!")
        return 0
    finally:
        docker_rm_f(r7_name)
        docker_rm_f(v9_name)
        shutil.rmtree(data_dir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
