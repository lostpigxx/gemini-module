#!/usr/bin/env python3
"""Cross-Engine Migration & Replication Test: Redis 7.2.11 -> Valkey 9.0.5.

Verifies all 4 gemini-module shared libraries (single .so exporting both
RedisModule_OnLoad and ValkeyModule_OnLoad):
  - gemini_bloom.so  (BF / CF / CMS / Top-K / T-Digest)
  - gemini_json.so   (JSON.*)
  - gemini_search.so (FT.* ON HASH & ON JSON, HNSW, Alias, Suggest, Synonym)
  - gemini_bitmap.so (RB.* 32/64-bit Array/Bitset/Run, SIMD analytics, RDB/AOF)

Stages:
  1. In-place RDB Upgrade: write rich 4-module dataset on Redis 7.2.11, SAVE,
     mount the exact same dump.rdb + .so binaries into Valkey 9.0.5, and assert
     100% logical + DEBUG DIGEST parity.
  2. Live Cross-Engine PSYNC: Redis 7.2.11 Master -> Valkey 9.0.5 Replica
     (full RDB sync + incremental streaming mutations across all 4 modules)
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

MODULES = ("gemini_bloom.so", "gemini_json.so", "gemini_search.so", "gemini_bitmap.so")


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
        "cmake --build /src/build_linux --target gemini_bloom gemini_json gemini_search gemini_bitmap -j$(nproc)"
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


def populate_4module_dataset(r) -> dict:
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

    # Capture ground truth digests & query outputs
    digest_keys = [
        "ce:bf", "ce:cf", "ce:cms", "ce:topk", "ce:td",
        "ce:json:1",
        "ce:rb:sparse64", "ce:rb:dense", "ce:rb:run", "ce:rb:union",
    ]
    digests = {k: r.execute_command("DEBUG", "DIGEST-VALUE", k)[0].decode() for k in digest_keys}
    return {
        "digests": digests,
        "rb_union_card": int(r.execute_command("RB.CARD", "ce:rb:union")),
        "rb_and_card": int(r.execute_command("RB.OPCARD", "AND", "ce:rb:dense", "ce:rb:union")),
        "rb_jaccard": round(float(r.execute_command("RB.JACCARD", "ce:rb:dense", "ce:rb:union")), 6),
        "rb_max": r.execute_command("RB.MAX", "ce:rb:sparse64").decode(),
        "topk": [x.decode() if isinstance(x, bytes) else str(x) for x in r.execute_command("TOPK.LIST", "ce:topk")],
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


def verify_4module_dataset(r, expected: dict, label: str) -> None:
    import struct

    # Verify DEBUG DIGEST-VALUE parity across all 4 module key types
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


def worker_populate_and_save(port: int) -> None:
    r = wait_ready(port)
    meta = populate_4module_dataset(r)
    r.save()
    print(json.dumps(meta))


def worker_verify_rdb(port: int, meta_json: str) -> None:
    r = wait_ready(port)
    info = r.info("server")
    assert "valkey_version" in info or b"valkey_version" in info, f"Expected Valkey server, got {info}"
    verify_4module_dataset(r, json.loads(meta_json), label="RDB-Upgrade-Valkey9")
    print("RDB_UPGRADE_OK")


def worker_psync(master_port: int, replica_port: int) -> None:
    m = wait_ready(master_port)
    rep = wait_ready(replica_port)

    # 1. Populate initial data on Redis 7 Master
    meta = populate_4module_dataset(m)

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

    m.execute_command("WAIT", "1", "10000")
    verify_4module_dataset(rep, meta, label="PSYNC-Full-Valkey9")

    # 3. Stream incremental mutations across all 4 modules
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

    m.execute_command("WAIT", "1", "10000")

    # Verify incremental parity on Valkey 9 Replica
    for k in ("ce:rb:sparse64", "ce:rb:run", "ce:rb:xored", "ce:rb:imported", "ce:bf", "ce:json:1"):
        dm = m.execute_command("DEBUG", "DIGEST-VALUE", k)[0].decode()
        dr = rep.execute_command("DEBUG", "DIGEST-VALUE", k)[0].decode()
        assert dm == dr, f"[PSYNC-Incr] DEBUG DIGEST mismatch on {k}: master={dm} replica={dr}"

    assert rep.execute_command("BF.EXISTS", "ce:bf", "live_stream_item") == 1
    assert json.loads(rep.execute_command("JSON.GET", "ce:json:1", "$.nested.live")) == [True]
    tot, ids = ft_search_total_and_ids(rep.execute_command("FT.SEARCH", "ce:idx:hash", "delta", "NOCONTENT"))
    assert tot == 1 and ids == [b"ce:doc:3"], f"[PSYNC-Incr] Search mismatch: {(tot, ids)}"
    assert int(rep.execute_command("RB.OPCARD", "SYMDIFF", "ce:rb:xored", "ce:rb:imported")) == 0
    print("PSYNC_OK")


# ---------------------------------------------------------------------------
# Host orchestrator
# ---------------------------------------------------------------------------

def loadmodule_args() -> list[str]:
    args: list[str] = []
    for m in MODULES:
        args.extend(["--loadmodule", f"/mods/{m}"])
    return args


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
        print("  PASS: In-place RDB upgrade (all 4 modules + DEBUG DIGEST parity)")
        docker_rm_f(v9_name)

        # ── Stage 2: Live Cross-Engine PSYNC (Redis 7 Master -> Valkey 9 Replica) ──
        print(f"=== [2/2] Live Cross-Engine PSYNC: {args.redis_image} Master -> {args.valkey_image} Replica ===")
        sh([
            "docker", "run", "-d", "--name", r7_name,
            "-v", f"{repo_root / 'build_linux'}:/mods:ro",
            args.redis_image,
            "redis-server", "--bind", "127.0.0.1", "--port", "6379",
            "--save", "", "--appendonly", "no", "--loglevel", "warning",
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
            "--enable-debug-command", "local",
            *loadmodule_args(),
        ], capture=True)
        out = run_worker_in_net(repo_root, args.redis_image, r7_name, "psync", 6379, 6380)
        assert "PSYNC_OK" in out, out
        print("  PASS: Live cross-engine PSYNC (full + incremental streaming across all 4 modules)")
        print("\nAll cross-engine Redis 7 -> Valkey 9 migration & replication tests PASSED!")
        return 0
    finally:
        docker_rm_f(r7_name)
        docker_rm_f(v9_name)
        shutil.rmtree(data_dir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
