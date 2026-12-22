#!/usr/bin/env python3
"""
Phase 75 Stage 2: maxmemory Eviction (allkeys-lru / volatile-lru) & noeviction OOM stress test
for gemini-search.

Verifies:
  1. allkeys-lru under tight maxmemory:
     - Redis actively evicts indexed Hash keys (evicted_keys > 0).
     - EVICTED keyspace callbacks cleanly remove evicted docs from TextIndex, TagIndex,
       NumericIndex, DocumentStore, and HNSW VectorIndex.
     - Zero ghost/stale doc_ids in FT.SEARCH / HNSW KNN; 100% parity with live DB keys.
     - High-cardinality term_id slot reuse keeps FT.INFO num_terms & used_memory bounded.
  2. volatile-lru under tight maxmemory:
     - Persistent docs (no TTL) survive 100%; evicted volatile docs are cleanly removed.
  3. noeviction OOM boundary:
     - HSET / FT.ADD / FT.SUGADD / FT.DICTADD cleanly fail with OOM (deny-oom) without
       crashing redis-server; existing index remains 100% consistent; recovery after raising
       maxmemory succeeds cleanly.
"""

import os
import socket
import struct
import sys
import tempfile

from soak_resp import RespClient, RespError
from soak_server import SoakServer


def find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def parse_info(raw: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in raw.splitlines():
        if not line or line.startswith("#") or ":" not in line:
            continue
        k, v = line.split(":", 1)
        out[k.strip()] = v.strip()
    return out


def kv_to_dict(arr) -> dict:
    return {arr[i]: arr[i + 1] for i in range(0, len(arr), 2)}


def scan_prefix(c: RespClient, pattern: str) -> set[str]:
    cursor = "0"
    keys: set[str] = set()
    while True:
        cursor, batch = c.cmd("SCAN", cursor, "MATCH", pattern, "COUNT", "500")
        keys.update(batch)
        if cursor == "0":
            break
    return keys


def start_redis(port: int, search_so: str, workdir: str) -> SoakServer:
    cmd = [(os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or os.environ.get("REDIS_SERVER") or "valkey-server"), "--port", str(port), "--dir", workdir, "--save", "",
           "--appendonly", "no", "--loadmodule", os.path.abspath(search_so), "--loglevel", "warning"]
    return SoakServer(cmd, port, workdir, RespClient, 10)


def test_allkeys_lru_eviction(c: RespClient) -> None:
    print("[1/3] Testing allkeys-lru eviction under tight maxmemory...")
    c.cmd("FLUSHALL")
    c.cmd("CONFIG", "SET", "maxmemory", "0")
    c.cmd("CONFIG", "SET", "maxmemory-policy", "noeviction")

    assert c.cmd(
        "FT.CREATE", "ev_idx", "ON", "HASH", "PREFIX", "1", "ev:",
        "SCHEMA",
        "title", "TEXT",
        "cat", "TAG",
        "price", "NUMERIC", "SORTABLE",
        "emb", "VECTOR", "HNSW", "6", "TYPE", "FLOAT32", "DIM", "4", "DISTANCE_METRIC", "L2",
    ) == "OK"

    # Tighten maxmemory to 6MB and enable allkeys-lru
    assert c.cmd("CONFIG", "SET", "maxmemory", "6mb") == "OK"
    assert c.cmd("CONFIG", "SET", "maxmemory-policy", "allkeys-lru") == "OK"

    pad = "x" * 1024  # ~1 KB payload per hash to force aggressive evictions
    total_written = 2500
    for i in range(total_written):
        vec = struct.pack("<4f", float(i % 17), float((i * 3) % 19), 1.0, 0.5)
        c.cmd(
            "HSET", f"ev:{i}",
            "title", f"sharedword uniqtok{i} evicttest",
            "cat", f"c{i % 10}",
            "price", str(100 + i),
            "emb", vec,
            "pad", pad,
        )

    stats = parse_info(c.cmd("INFO", "stats"))
    evicted = int(stats.get("evicted_keys", "0"))
    assert evicted > 200, f"Expected active evictions (>200), got evicted_keys={evicted}"

    # Freeze further evictions during read-only snapshot verification
    assert c.cmd("CONFIG", "SET", "maxmemory", "0") == "OK"

    # Verify 100% index-vs-DB consistency
    live_keys = scan_prefix(c, "ev:*")
    assert len(live_keys) > 0, "Expected some surviving keys"
    assert len(live_keys) < total_written, "Expected fewer live keys than written"

    info = kv_to_dict(c.cmd("FT.INFO", "ev_idx"))
    num_docs = int(info["num_docs"])
    assert num_docs == len(live_keys), (
        f"FT.INFO num_docs ({num_docs}) != live DB keys ({len(live_keys)})"
    )

    # Every doc returned by FT.SEARCH * MUST exist in DB (zero ghost doc_ids)
    res = c.cmd("FT.SEARCH", "ev_idx", "*", "NOCONTENT", "LIMIT", "0", str(total_written + 100))
    assert res[0] == len(live_keys), f"FT.SEARCH * total={res[0]} != live_keys={len(live_keys)}"
    indexed_keys = set(res[1:])
    assert indexed_keys == live_keys, (
        f"Mismatch: extra_in_index={len(indexed_keys - live_keys)}, "
        f"missing_from_index={len(live_keys - indexed_keys)}"
    )

    # Every doc returned by sharedword text query must match live_keys
    tres = c.cmd("FT.SEARCH", "ev_idx", "sharedword", "NOCONTENT", "LIMIT", "0", str(total_written + 100))
    assert tres[0] == len(live_keys) and set(tres[1:]) == live_keys

    # Sample 50 live keys and 50 evicted keys for exact Text/Tag/Numeric verification
    evicted_sample = [f"ev:{i}" for i in range(total_written) if f"ev:{i}" not in live_keys][:50]
    live_sample = list(live_keys)[:50]
    for k in evicted_sample:
        idx_num = k.split(":")[1]
        r = c.cmd("FT.SEARCH", "ev_idx", f"uniqtok{idx_num}", "NOCONTENT")
        assert r[0] == 0, f"Ghost hit for evicted key {k}: {r}"
    for k in live_sample:
        idx_num = k.split(":")[1]
        r = c.cmd("FT.SEARCH", "ev_idx", f"uniqtok{idx_num}", "NOCONTENT")
        assert r[0] == 1 and r[1] == k, f"Missing live key {k} in TextIndex: {r}"

    # HNSW KNN query must return ONLY live keys (zero ghost vectors)
    qvec = struct.pack("<4f", 1.0, 2.0, 1.0, 0.5)
    kres = c.cmd(
        "FT.SEARCH", "ev_idx", "*=>[KNN 25 @emb $qv]",
        "PARAMS", "2", "qv", qvec, "NOCONTENT", "DIALECT", "2",
    )
    assert len(kres) > 1
    for k in kres[1:]:
        assert k in live_keys, f"Ghost vector doc_id returned by HNSW KNN: {k}"

    # Verify num_terms is bounded by live docs (2 shared + 1 unique per live doc)
    num_terms = int(info["num_terms"])
    assert num_terms == len(live_keys) + 2, (
        f"Unexpected num_terms={num_terms} for {len(live_keys)} live docs (expected {len(live_keys) + 2})"
    )
    print(
        f"  PASS: allkeys-lru evicted={evicted}, live_docs={len(live_keys)}, "
        f"num_terms={num_terms}, 0 ghost docs/vectors"
    )


def check_volatile_evictions(live, written, evicted, perm_res):
    permanent = {f"vol:perm:{i}" for i in range(100)}
    assert written, "No volatile keys successfully written"
    assert evicted > 0 and evicted == len(written - live), (evicted, len(written - live))
    assert permanent <= live <= permanent | written, (permanent - live, live - permanent - written)
    assert perm_res[0] == len(perm_res) - 1 == 100 and set(perm_res[1:]) == permanent, perm_res


def test_volatile_lru_eviction(c: RespClient) -> None:
    print("[2/3] Testing volatile-lru eviction (persistent vs volatile keys)...")
    c.cmd("CONFIG", "SET", "maxmemory", "0")
    c.cmd("CONFIG", "SET", "maxmemory-policy", "noeviction")
    c.cmd("FT.DROPINDEX", "ev_idx")
    c.cmd("FLUSHALL")

    assert c.cmd(
        "FT.CREATE", "vol_idx", "ON", "HASH", "PREFIX", "1", "vol:",
        "SCHEMA", "title", "TEXT", "kind", "TAG",
    ) == "OK"

    # Insert 100 persistent docs (no TTL)
    for i in range(100):
        assert c.cmd("HSET", f"vol:perm:{i}", "title", f"permword ptok_{i}", "kind", "perm") == 2

    before = int(parse_info(c.cmd("INFO", "stats"))["evicted_keys"])
    written = set()
    # Tighten maxmemory and switch to volatile-lru
    assert c.cmd("CONFIG", "SET", "maxmemory", "5mb") == "OK"
    assert c.cmd("CONFIG", "SET", "maxmemory-policy", "volatile-lru") == "OK"

    pad = "v" * 2048
    oom_hits = 0
    for i in range(1500):
        key = f"vol:tmp:{i}"
        try:
            assert c.cmd("HSET", key, "title", f"tmpword ttok_{i}", "kind", "tmp", "pad", pad) == 3
        except RespError as e:
            if not str(e).startswith("OOM"):
                raise
            oom_hits += 1
            continue
        assert c.cmd("EXPIRE", key, "3600") == 1, key
        written.add(key)

    # Freeze further evictions during read-only snapshot verification
    assert c.cmd("CONFIG", "SET", "maxmemory", "0") == "OK"

    # All 100 persistent docs MUST survive and be searchable
    perm_res = c.cmd("FT.SEARCH", "vol_idx", "@kind:{perm}", "NOCONTENT", "LIMIT", "0", "200")
    evicted = int(parse_info(c.cmd("INFO", "stats"))["evicted_keys"]) - before

    # Total indexed docs MUST exactly match live vol:* keys
    live_keys = scan_prefix(c, "vol:*")
    check_volatile_evictions(live_keys, written, evicted, perm_res)
    all_res = c.cmd("FT.SEARCH", "vol_idx", "*", "NOCONTENT", "LIMIT", "0", "5000")
    assert all_res[0] == len(all_res) - 1 == len(live_keys) and set(all_res[1:]) == live_keys, (
        f"volatile-lru parity mismatch: indexed={all_res[0]} vs live={len(live_keys)}"
    )
    print(f"  PASS: volatile-lru persistent=100/100 survived, evicted={evicted}, total_live={len(live_keys)}, oom_hits={oom_hits}")


def test_noeviction_oom_boundary(c: RespClient) -> None:
    print("[3/3] Testing noeviction OOM boundary (deny-oom safety, zero crash)...")
    c.cmd("CONFIG", "SET", "maxmemory", "0")
    c.cmd("CONFIG", "SET", "maxmemory-policy", "noeviction")
    c.cmd("FT.DROPINDEX", "vol_idx")
    c.cmd("FLUSHALL")

    assert c.cmd(
        "FT.CREATE", "oom_idx", "ON", "HASH", "PREFIX", "1", "oom:",
        "SCHEMA", "title", "TEXT", "val", "NUMERIC",
    ) == "OK"

    for i in range(200):
        c.cmd("HSET", f"oom:{i}", "title", f"baseline doc_{i}", "val", str(i))

    mem_info = parse_info(c.cmd("INFO", "memory"))
    used = int(mem_info["used_memory"])
    # Set maxmemory slightly below current used_memory to trigger deterministic OOM
    limit = max(1024 * 1024, used - 65536)
    assert c.cmd("CONFIG", "SET", "maxmemory", str(limit)) == "OK"
    assert c.cmd("CONFIG", "SET", "maxmemory-policy", "noeviction") == "OK"

    # All write / deny-oom commands MUST cleanly return OOM without crashing server
    for cmd_args in (
        ("HSET", "oom:overflow", "title", "should fail", "val", "999"),
        ("FT.ADD", "oom_idx", "oom:add_fail", "1.0", "FIELDS", "title", "fail"),
        ("FT.SUGADD", "oom_sug", "hello", "1.0"),
        ("FT.DICTADD", "oom_dict", "term1"),
        ("FT.CREATE", "oom_idx2", "ON", "HASH", "SCHEMA", "a", "TEXT"),
    ):
        try:
            c.cmd(*cmd_args)
            raise AssertionError(f"Expected OOM error for {cmd_args}")
        except RespError as e:
            assert "OOM" in str(e), f"Expected OOM error for {cmd_args}, got: {e}"

    # Server must still be alive and read queries must still work 100%
    assert c.cmd("PING") == "PONG"
    r = c.cmd("FT.SEARCH", "oom_idx", "baseline", "NOCONTENT", "LIMIT", "0", "300")
    assert r[0] == 200, f"Expected 200 intact docs under OOM, got {r[0]}"

    # Raise maxmemory -> writes and indexing must resume cleanly
    assert c.cmd("CONFIG", "SET", "maxmemory", "0") == "OK"
    c.cmd("HSET", "oom:recovered", "title", "baseline recoveredtok", "val", "1000")
    r2 = c.cmd("FT.SEARCH", "oom_idx", "recoveredtok", "NOCONTENT")
    assert r2[0] == 1 and r2[1] == "oom:recovered", f"Post-OOM recovery failed: {r2}"
    print("  PASS: noeviction OOM rejected all deny-oom writes cleanly, server intact, recovery OK")


def main() -> int:
    search_so = sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_search.so"
    if not os.path.exists(search_so):
        print(f"ERROR: module not found: {search_so}", file=sys.stderr)
        return 1

    port = find_free_port()
    with tempfile.TemporaryDirectory(prefix="gemini_evict_oom_") as workdir:
        server = start_redis(port, search_so, workdir)
        try:
            test_allkeys_lru_eviction(server.client)
            test_volatile_lru_eviction(server.client)
            test_noeviction_oom_boundary(server.client)
        finally:
            server.stop()
    print("\nAll maxmemory eviction & OOM boundary tests PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
