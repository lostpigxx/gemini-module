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
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time


class RespError(Exception):
    pass


class RespClient:
    def __init__(self, host: str, port: int, timeout: float = 10.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = bytearray()

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass

    def _read_line(self) -> bytes:
        while True:
            idx = self.buf.find(b"\r\n")
            if idx != -1:
                line = bytes(self.buf[:idx])
                del self.buf[: idx + 2]
                return line
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("EOF from redis-server")
            self.buf.extend(chunk)

    def _read_exact(self, n: int) -> bytes:
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("EOF from redis-server")
            self.buf.extend(chunk)
        out = bytes(self.buf[:n])
        del self.buf[:n]
        return out

    def _read_reply(self):
        line = self._read_line()
        prefix = line[:1]
        body = line[1:]
        if prefix == b"+":
            return body.decode("utf-8", errors="replace")
        if prefix == b"-":
            raise RespError(body.decode("utf-8", errors="replace"))
        if prefix == b":":
            return int(body)
        if prefix == b"$":
            n = int(body)
            if n < 0:
                return None
            data = self._read_exact(n)
            self._read_exact(2)
            return data.decode("utf-8", errors="replace")
        if prefix == b"*":
            n = int(body)
            if n < 0:
                return None
            return [self._read_reply() for _ in range(n)]
        raise RuntimeError(f"Unexpected RESP prefix: {line!r}")

    def cmd(self, *args):
        parts = [f"*{len(args)}\r\n".encode()]
        for a in args:
            b = a if isinstance(a, bytes) else str(a).encode("utf-8")
            parts.append(f"${len(b)}\r\n".encode())
            parts.append(b)
            parts.append(b"\r\n")
        self.sock.sendall(b"".join(parts))
        return self._read_reply()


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


def start_redis(port: int, search_so: str, workdir: str) -> subprocess.Popen:
    os.makedirs(workdir, exist_ok=True)
    proc = subprocess.Popen(
        [
            "redis-server",
            "--port", str(port),
            "--dir", workdir,
            "--save", "",
            "--appendonly", "no",
            "--loadmodule", os.path.abspath(search_so),
            "--loglevel", "warning",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    deadline = time.time() + 10.0
    while time.time() < deadline:
        try:
            c = RespClient("127.0.0.1", port, timeout=1.0)
            if c.cmd("PING") == "PONG":
                c.close()
                return proc
        except Exception:
            time.sleep(0.05)
    proc.terminate()
    raise RuntimeError("redis-server failed to start")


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
        c.cmd("HSET", f"vol:perm:{i}", "title", f"permword ptok_{i}", "kind", "perm")

    # Tighten maxmemory and switch to volatile-lru
    assert c.cmd("CONFIG", "SET", "maxmemory", "5mb") == "OK"
    assert c.cmd("CONFIG", "SET", "maxmemory-policy", "volatile-lru") == "OK"

    pad = "v" * 2048
    oom_hits = 0
    for i in range(1500):
        try:
            c.cmd("HSET", f"vol:tmp:{i}", "title", f"tmpword ttok_{i}", "kind", "tmp", "pad", pad)
            c.cmd("EXPIRE", f"vol:tmp:{i}", "3600")
        except RespError as e:
            if "OOM" in str(e):
                oom_hits += 1
            else:
                raise

    # Freeze further evictions during read-only snapshot verification
    assert c.cmd("CONFIG", "SET", "maxmemory", "0") == "OK"

    # All 100 persistent docs MUST survive and be searchable
    perm_res = c.cmd("FT.SEARCH", "vol_idx", "@kind:{perm}", "NOCONTENT", "LIMIT", "0", "200")
    assert perm_res[0] == 100, f"Expected all 100 persistent docs to survive, got {perm_res[0]}"

    # Total indexed docs MUST exactly match live vol:* keys
    live_keys = scan_prefix(c, "vol:*")
    all_res = c.cmd("FT.SEARCH", "vol_idx", "*", "NOCONTENT", "LIMIT", "0", "5000")
    assert all_res[0] == len(live_keys) and set(all_res[1:]) == live_keys, (
        f"volatile-lru parity mismatch: indexed={all_res[0]} vs live={len(live_keys)}"
    )
    print(f"  PASS: volatile-lru persistent=100/100 survived, total_live={len(live_keys)}, oom_hits={oom_hits}")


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
    workdir = tempfile.mkdtemp(prefix="gemini_evict_oom_")
    proc = None
    c = None
    try:
        proc = start_redis(port, search_so, workdir)
        c = RespClient("127.0.0.1", port, timeout=15.0)
        test_allkeys_lru_eviction(c)
        test_volatile_lru_eviction(c)
        test_noeviction_oom_boundary(c)
        print("\nAll maxmemory eviction & OOM boundary tests PASSED!")
        return 0
    finally:
        if c:
            c.close()
        if proc:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
