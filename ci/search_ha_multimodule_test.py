#!/usr/bin/env python3
"""
Phase 75 Stage 3: High-Availability (Master->Replica PSYNC, Live Replication, AOF Rewrite/Replay)
and Multi-Module (gemini_json.so + gemini_search.so) load-order independence & concurrent BGSAVE test.

Verifies:
  1. Master -> Replica full PSYNC + live replication with BOTH gemini_json.so & gemini_search.so:
     - ON HASH (TEXT/TAG/NUMERIC/HNSW VECTOR) + ON JSON (TEXT/TAG/NUMERIC/VECTOR).
     - Live HSET, JSON.SET, DEL, FT.DEL (underlying key deletion!), PEXPIRE, FT.ALTER.
     - 100% parity between Master and Replica across FT.INFO, FT.SEARCH, HNSW KNN, EXISTS.
  2. AOF rewrite (BGREWRITEAOF) + restart from AOF only (no dump.rdb):
     - Both ON HASH and ON JSON indices + FT.DEL deletions + updates survive AOF replay 100%.
  3. Multi-module load-order independence & concurrent ON JSON + BGSAVE stress:
     - Load order A: [gemini_json.so, gemini_search.so]
     - Load order B: [gemini_search.so, gemini_json.so]
     - Concurrent JSON.SET/DEL + HSET/DEL + repeated BGSAVE -> restart in reverse load order
       -> 100% parity between live DB keys and FT.SEARCH / FT.INFO.
"""

from contextlib import contextmanager
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time


class RespError(Exception):
    pass


class RespClient:
    def __init__(self, host: str, port: int, timeout: float = 15.0):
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


def start_redis(
    port: int,
    modules: list[str],
    workdir: str,
    extra_args: list[str] | None = None,
) -> subprocess.Popen:
    os.makedirs(workdir, exist_ok=True)
    cmd = [
        "redis-server",
        "--port", str(port),
        "--dir", workdir,
        "--save", "",
        "--loglevel", "warning",
    ]
    for m in modules:
        cmd.extend(["--loadmodule", os.path.abspath(m)])
    if extra_args:
        cmd.extend(extra_args)
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    deadline = time.time() + 15.0
    while time.time() < deadline:
        try:
            c = RespClient("127.0.0.1", port, timeout=1.0)
            if c.cmd("PING") == "PONG":
                c.close()
                return proc
        except Exception:
            time.sleep(0.05)
    proc.terminate()
    raise RuntimeError(f"redis-server on port {port} failed to start")


def stop_redis(proc: subprocess.Popen | None) -> None:
    if not proc:
        return
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


def wait_bgsave_done(c: RespClient, prev_lastsave: int, timeout: float = 15.0) -> int:
    deadline = time.time() + timeout
    while time.time() < deadline:
        info = parse_info(c.cmd("INFO", "persistence"))
        ls = int(c.cmd("LASTSAVE"))
        if info.get("rdb_bgsave_in_progress", "0") == "0" and ls >= prev_lastsave:
            return ls
        time.sleep(0.05)
    raise RuntimeError("BGSAVE did not finish in time")


def wait_aof_rewrite_done(c: RespClient, timeout: float = 15.0) -> None:
    deadline = time.time() + timeout
    while time.time() < deadline:
        info = parse_info(c.cmd("INFO", "persistence"))
        if info.get("aof_rewrite_in_progress", "0") == "0":
            return
        time.sleep(0.05)
    raise RuntimeError("BGREWRITEAOF did not finish in time")


def test_psync_and_live_replication(json_so: str, search_so: str, workdir: str) -> None:
    print("[1/3] Testing Master->Replica PSYNC + live replication (HASH + JSON + FT.DEL + PEXPIRE)...")
    m_port = find_free_port()
    r_port = find_free_port()
    m_proc = r_proc = None
    mc = rc = None
    try:
        mods = [json_so, search_so]
        m_proc = start_redis(m_port, mods, os.path.join(workdir, "repl_master"))
        mc = RespClient("127.0.0.1", m_port)

        # Create ON HASH + ON JSON indices on Master BEFORE Replica joins (tests full PSYNC)
        assert mc.cmd(
            "FT.CREATE", "h_idx", "ON", "HASH", "PREFIX", "1", "h:",
            "SCHEMA",
            "title", "TEXT",
            "cat", "TAG",
            "price", "NUMERIC", "SORTABLE",
            "emb", "VECTOR", "HNSW", "6", "TYPE", "FLOAT32", "DIM", "4", "DISTANCE_METRIC", "L2",
        ) == "OK"
        assert mc.cmd(
            "FT.CREATE", "j_idx", "ON", "JSON", "PREFIX", "1", "j:",
            "SCHEMA",
            "$.title", "AS", "title", "TEXT",
            "$.cat", "AS", "cat", "TAG",
            "$.price", "AS", "price", "NUMERIC", "SORTABLE",
            "$.vec", "AS", "vec", "VECTOR", "FLAT", "6", "TYPE", "FLOAT32", "DIM", "4", "DISTANCE_METRIC", "L2",
        ) == "OK"

        for i in range(100):
            v = struct.pack("<4f", float(i % 10), float(i // 10), 1.0, 0.0)
            mc.cmd(
                "HSET", f"h:{i}",
                "title", f"initial hashdoc htok{i}",
                "cat", f"c{i % 5}",
                "price", str(10 + i),
                "emb", v,
            )
            jdoc = json.dumps({
                "title": f"initial jsondoc jtok{i}",
                "cat": f"jc{i % 5}",
                "price": 100 + i,
                "vec": [float(i % 10), float(i // 10), 1.0, 0.0],
            })
            mc.cmd("JSON.SET", f"j:{i}", "$", jdoc)

        # Start Replica with REPLICAOF -> triggers full PSYNC (RDB + aux_save2)
        mc.cmd("CONFIG", "SET", "repl-diskless-sync-delay", "0")
        r_proc = start_redis(
            r_port, mods, os.path.join(workdir, "repl_replica"),
            extra_args=["--replicaof", "127.0.0.1", str(m_port)],
        )
        rc = RespClient("127.0.0.1", r_port)

        deadline = time.time() + 15.0
        while time.time() < deadline:
            rinfo = parse_info(rc.cmd("INFO", "replication"))
            if rinfo.get("master_link_status") == "up":
                break
            time.sleep(0.05)
        else:
            raise RuntimeError("Replica link did not come up")

        assert mc.cmd("WAIT", "1", "5000") >= 1

        # Verify FT._LIST on Replica immediately after PSYNC completes
        r_list = rc.cmd("FT._LIST")
        assert r_list == ["h_idx", "j_idx"], f"Replica FT._LIST mismatch right after PSYNC: {r_list}"

        # Verify full PSYNC parity for both ON HASH and ON JSON + HNSW KNN
        assert int(kv_to_dict(rc.cmd("FT.INFO", "h_idx"))["num_docs"]) == 100
        assert int(kv_to_dict(rc.cmd("FT.INFO", "j_idx"))["num_docs"]) == 100
        qvec = struct.pack("<4f", 3.0, 4.0, 1.0, 0.0)
        m_knn = mc.cmd("FT.SEARCH", "h_idx", "*=>[KNN 5 @emb $qv]", "PARAMS", "2", "qv", qvec, "NOCONTENT", "DIALECT", "2")
        r_knn = rc.cmd("FT.SEARCH", "h_idx", "*=>[KNN 5 @emb $qv]", "PARAMS", "2", "qv", qvec, "NOCONTENT", "DIALECT", "2")
        assert m_knn[0] == r_knn[0] == 5 and m_knn[1] == r_knn[1] == "h:43" and set(m_knn[1:]) == set(r_knn[1:]), (
            f"Post-PSYNC HNSW KNN mismatch: master={m_knn} replica={r_knn}"
        )

        m_jknn = mc.cmd("FT.SEARCH", "j_idx", "*=>[KNN 5 @vec $qv]", "PARAMS", "2", "qv", qvec, "NOCONTENT", "DIALECT", "2")
        r_jknn = rc.cmd("FT.SEARCH", "j_idx", "*=>[KNN 5 @vec $qv]", "PARAMS", "2", "qv", qvec, "NOCONTENT", "DIALECT", "2")
        assert m_jknn[0] == r_jknn[0] == 5 and m_jknn[1] == r_jknn[1] == "j:43" and set(m_jknn[1:]) == set(r_jknn[1:]), (
            f"Post-PSYNC JSON KNN mismatch: master={m_jknn} replica={r_jknn}"
        )

        # Live replication mutations:
        # 1. Live HSET & JSON.SET additions & updates
        for i in range(100, 130):
            v = struct.pack("<4f", float(i % 10), float(i // 10), 2.0, 0.0)
            mc.cmd("HSET", f"h:{i}", "title", f"live hashdoc htok{i}", "cat", "live", "price", str(10 + i), "emb", v)
            mc.cmd("JSON.SET", f"j:{i}", "$", json.dumps({
                "title": f"live jsondoc jtok{i}", "cat": "live", "price": 100 + i,
                "vec": [float(i % 10), float(i // 10), 2.0, 0.0],
            }))

        # 2. FT.DEL on Master MUST delete BOTH index entry AND underlying Redis key on Master & Replica!
        assert mc.cmd("FT.DEL", "h_idx", "h:0") == 1
        assert mc.cmd("FT.DEL", "h_idx", "h:1") == 1
        assert mc.cmd("FT.DEL", "j_idx", "j:0") == 1
        assert mc.cmd("DEL", "h:2") == 1
        assert mc.cmd("JSON.DEL", "j:1", "$") == 1

        # 3. Short PEXPIRE on Master
        mc.cmd("PEXPIRE", "h:3", "150")
        mc.cmd("PEXPIRE", "j:2", "150")
        time.sleep(0.35)
        # Touch on master to guarantee active/lazy expiry propagated
        assert mc.cmd("EXISTS", "h:3") == 0
        assert mc.cmd("EXISTS", "j:2") == 0

        assert mc.cmd("WAIT", "1", "5000") >= 1
        time.sleep(0.1)

        # Verify FT.DEL deleted underlying keys on BOTH Master and Replica
        for k in ("h:0", "h:1", "h:2", "h:3", "j:0", "j:1", "j:2"):
            assert mc.cmd("EXISTS", k) == 0, f"Master still has deleted/expired key {k}"
            assert rc.cmd("EXISTS", k) == 0, f"Replica still has deleted/expired key {k}"

        # Verify exact doc counts & search results parity on Master vs Replica
        # h_idx: 130 - 4 = 126; j_idx: 130 - 3 = 127
        assert mc.cmd("FT.SEARCH", "h_idx", "*", "LIMIT", "0", "0") == [126]
        assert rc.cmd("FT.SEARCH", "h_idx", "*", "LIMIT", "0", "0") == [126]
        assert mc.cmd("FT.SEARCH", "j_idx", "*", "LIMIT", "0", "0") == [127]
        assert rc.cmd("FT.SEARCH", "j_idx", "*", "LIMIT", "0", "0") == [127]

        assert rc.cmd("FT.SEARCH", "h_idx", "htok0", "NOCONTENT")[0] == 0
        assert rc.cmd("FT.SEARCH", "j_idx", "jtok0", "NOCONTENT")[0] == 0
        assert rc.cmd("FT.SEARCH", "h_idx", "@cat:{live}", "LIMIT", "0", "0") == [30]
        assert rc.cmd("FT.SEARCH", "j_idx", "@cat:{live}", "LIMIT", "0", "0") == [30]

        print("  PASS: Master->Replica full PSYNC + live HASH/JSON/FT.DEL/PEXPIRE replication 100% parity")
    finally:
        if mc:
            mc.close()
        if rc:
            rc.close()
        stop_redis(r_proc)
        stop_redis(m_proc)


def test_aof_rewrite_and_replay(json_so: str, search_so: str, workdir: str) -> None:
    print("[2/3] Testing AOF rewrite (BGREWRITEAOF, RDB preamble + incremental AOF) & pure RESP AOF replay...")
    mods = [json_so, search_so]

    # Case A: Default Redis 7 AOF (aof-use-rdb-preamble yes) + BGREWRITEAOF + post-rewrite incremental writes
    port = find_free_port()
    aof_dir = os.path.join(workdir, "aof_rewrite")
    proc = None
    c = None
    try:
        proc = start_redis(
            port, mods, aof_dir,
            extra_args=["--appendonly", "yes", "--aof-use-rdb-preamble", "yes"],
        )
        c = RespClient("127.0.0.1", port)

        assert c.cmd(
            "FT.CREATE", "aof_h", "ON", "HASH", "PREFIX", "1", "ah:",
            "SCHEMA", "title", "TEXT", "price", "NUMERIC", "SORTABLE",
        ) == "OK"
        assert c.cmd(
            "FT.CREATE", "aof_j", "ON", "JSON", "PREFIX", "1", "aj:",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
        ) == "OK"

        for i in range(60):
            c.cmd("HSET", f"ah:{i}", "title", f"aofhash ahtok{i}", "price", str(i * 10))
            c.cmd("JSON.SET", f"aj:{i}", "$", json.dumps({"title": f"aofjson ajtok{i}", "cat": f"t{i % 4}"}))

        # Trigger BGREWRITEAOF (writes RDB preamble including aux_save2)
        c.cmd("BGREWRITEAOF")
        wait_aof_rewrite_done(c)

        # Post-rewrite incremental AOF mutations: FT.DEL (deletes underlying key) + updates + new docs
        for i in range(10):
            assert c.cmd("FT.DEL", "aof_h", f"ah:{i}") == 1
        for i in range(5):
            assert c.cmd("FT.DEL", "aof_j", f"aj:{i}") == 1
        c.cmd("HSET", "ah:50", "title", "aofhash updatedhash", "price", "9999")
        c.cmd("JSON.SET", "aj:50", "$.title", '"aofjson updatedjson"')
        c.cmd("HSET", "ah:60", "title", "aofhash postrewritehash", "price", "600")
        c.cmd("JSON.SET", "aj:60", "$", json.dumps({"title": "aofjson postrewritejson", "cat": "t0"}))

        c.close()
        c = None
        stop_redis(proc)
        proc = None

        # Ensure no dump.rdb exists (restart purely from AOF files)
        rdb_path = os.path.join(aof_dir, "dump.rdb")
        if os.path.exists(rdb_path):
            os.remove(rdb_path)

        proc = start_redis(
            port, mods, aof_dir,
            extra_args=["--appendonly", "yes", "--aof-use-rdb-preamble", "yes"],
        )
        c = RespClient("127.0.0.1", port)

        assert c.cmd("FT.SEARCH", "aof_h", "*", "LIMIT", "0", "0") == [51]
        assert c.cmd("FT.SEARCH", "aof_j", "*", "LIMIT", "0", "0") == [56]
        assert c.cmd("EXISTS", "ah:0") == 0
        assert c.cmd("EXISTS", "aj:0") == 0
        assert c.cmd("FT.SEARCH", "aof_h", "updatedhash", "NOCONTENT") == [1, "ah:50"]
        assert c.cmd("FT.SEARCH", "aof_j", "updatedjson", "NOCONTENT") == [1, "aj:50"]
        assert c.cmd("FT.SEARCH", "aof_h", "postrewritehash", "NOCONTENT") == [1, "ah:60"]
        assert c.cmd("FT.SEARCH", "aof_j", "postrewritejson", "NOCONTENT") == [1, "aj:60"]
    finally:
        if c:
            c.close()
        stop_redis(proc)

    # Case B: Pure RESP AOF replay (aof-use-rdb-preamble no, no rewrite)
    port2 = find_free_port()
    aof_dir2 = os.path.join(workdir, "aof_resp_only")
    proc2 = None
    c2 = None
    try:
        proc2 = start_redis(
            port2, mods, aof_dir2,
            extra_args=["--appendonly", "yes", "--aof-use-rdb-preamble", "no"],
        )
        c2 = RespClient("127.0.0.1", port2)
        assert c2.cmd("FT.CREATE", "raof_h", "ON", "HASH", "PREFIX", "1", "rh:", "SCHEMA", "t", "TEXT") == "OK"
        assert c2.cmd("FT.CREATE", "raof_j", "ON", "JSON", "PREFIX", "1", "rj:", "SCHEMA", "$.t", "AS", "t", "TEXT") == "OK"
        for i in range(20):
            c2.cmd("HSET", f"rh:{i}", "t", f"respdoc rhtok{i}")
            c2.cmd("JSON.SET", f"rj:{i}", "$", json.dumps({"t": f"respjson rjtok{i}"}))
        assert c2.cmd("FT.DEL", "raof_h", "rh:0") == 1
        assert c2.cmd("FT.DEL", "raof_j", "rj:0") == 1
        c2.close()
        c2 = None
        stop_redis(proc2)
        proc2 = None

        proc2 = start_redis(
            port2, mods, aof_dir2,
            extra_args=["--appendonly", "yes", "--aof-use-rdb-preamble", "no"],
        )
        c2 = RespClient("127.0.0.1", port2)
        assert c2.cmd("FT.SEARCH", "raof_h", "*", "LIMIT", "0", "0") == [19]
        assert c2.cmd("FT.SEARCH", "raof_j", "*", "LIMIT", "0", "0") == [19]
        assert c2.cmd("EXISTS", "rh:0") == 0
        assert c2.cmd("EXISTS", "rj:0") == 0
        print("  PASS: BGREWRITEAOF + incremental AOF (HASH=51, JSON=56) & pure RESP AOF replay (19/19) 100% OK")
    finally:
        if c2:
            c2.close()
        stop_redis(proc2)


def test_multimodule_load_order_and_concurrent_bgsave(json_so: str, search_so: str, workdir: str) -> None:
    print("[3/3] Testing multi-module load-order independence & concurrent ON JSON + BGSAVE...")
    orders = [
        ("json_first", [json_so, search_so], [search_so, json_so]),
        ("search_first", [search_so, json_so], [json_so, search_so]),
    ]
    for label, start_mods, restart_mods in orders:
        port = find_free_port()
        d = os.path.join(workdir, f"mm_{label}")
        proc = None
        c = None
        try:
            proc = start_redis(port, start_mods, d)
            c = RespClient("127.0.0.1", port)

            assert c.cmd(
                "FT.CREATE", "mm_j", "ON", "JSON", "PREFIX", "1", "mmj:",
                "SCHEMA",
                "$.title", "AS", "title", "TEXT",
                "$.cat", "AS", "cat", "TAG",
                "$.score", "AS", "score", "NUMERIC", "SORTABLE",
            ) == "OK"
            assert c.cmd(
                "FT.CREATE", "mm_h", "ON", "HASH", "PREFIX", "1", "mmh:",
                "SCHEMA", "title", "TEXT", "cat", "TAG",
            ) == "OK"

            stop_ev = threading.Event()
            errors: list[str] = []

            def writer_worker(wid: int) -> None:
                wc = RespClient("127.0.0.1", port, timeout=15.0)
                try:
                    n = 0
                    while not stop_ev.is_set() and n < 250:
                        k_idx = (wid * 250) + n
                        if n % 7 == 0 and n > 0:
                            wc.cmd("JSON.DEL", f"mmj:{k_idx - 1}", "$")
                            wc.cmd("DEL", f"mmh:{k_idx - 1}")
                        else:
                            wc.cmd(
                                "JSON.SET", f"mmj:{k_idx}", "$",
                                json.dumps({
                                    "title": f"concurrent json doc{k_idx}",
                                    "cat": f"c{k_idx % 8}",
                                    "score": k_idx,
                                }),
                            )
                            wc.cmd(
                                "HSET", f"mmh:{k_idx}",
                                "title", f"concurrent hash doc{k_idx}",
                                "cat", f"c{k_idx % 8}",
                            )
                        n += 1
                except Exception as exc:
                    errors.append(f"writer {wid}: {exc}")
                finally:
                    wc.close()

            threads = [threading.Thread(target=writer_worker, args=(w,)) for w in range(3)]
            for t in threads:
                t.start()

            # Trigger 3 BGSAVEs while writers are actively mutating ON JSON + ON HASH keys
            for _ in range(3):
                prev_ls = int(c.cmd("LASTSAVE"))
                try:
                    c.cmd("BGSAVE")
                except RespError as e:
                    if "already in progress" not in str(e):
                        raise
                wait_bgsave_done(c, prev_ls)
                time.sleep(0.05)

            for t in threads:
                t.join(timeout=20.0)
            stop_ev.set()
            assert not errors, f"[{label}] concurrent writer errors: {errors}"

            # Final BGSAVE to snapshot final state cleanly
            prev_ls = int(c.cmd("LASTSAVE"))
            c.cmd("BGSAVE")
            wait_bgsave_done(c, prev_ls)

            pre_j_keys = scan_prefix(c, "mmj:*")
            pre_h_keys = scan_prefix(c, "mmh:*")
            assert len(pre_j_keys) > 400 and len(pre_h_keys) > 400
            assert c.cmd("FT.SEARCH", "mm_j", "*", "LIMIT", "0", "0") == [len(pre_j_keys)]
            assert c.cmd("FT.SEARCH", "mm_h", "*", "LIMIT", "0", "0") == [len(pre_h_keys)]

            c.close()
            c = None
            stop_redis(proc)
            proc = None

            # Restart from mixed RDB in the REVERSE module load order!
            proc = start_redis(port, restart_mods, d)
            c = RespClient("127.0.0.1", port)

            post_j_keys = scan_prefix(c, "mmj:*")
            post_h_keys = scan_prefix(c, "mmh:*")
            assert post_j_keys == pre_j_keys, f"[{label}] JSON key count mismatch after RDB restart"
            assert post_h_keys == pre_h_keys, f"[{label}] HASH key count mismatch after RDB restart"

            j_res = c.cmd("FT.SEARCH", "mm_j", "*", "NOCONTENT", "LIMIT", "0", "2000")
            h_res = c.cmd("FT.SEARCH", "mm_h", "*", "NOCONTENT", "LIMIT", "0", "2000")
            assert j_res[0] == len(post_j_keys) and set(j_res[1:]) == post_j_keys, (
                f"[{label}] ON JSON index mismatch after reverse-order RDB restart"
            )
            assert h_res[0] == len(post_h_keys) and set(h_res[1:]) == post_h_keys, (
                f"[{label}] ON HASH index mismatch after reverse-order RDB restart"
            )
            print(
                f"  PASS: [{label} -> reverse restart] JSON={len(post_j_keys)}, "
                f"HASH={len(post_h_keys)} docs 100% consistent across concurrent BGSAVE + RDB restart"
            )
        finally:
            if c:
                c.close()
            stop_redis(proc)


@contextmanager
def isolated_search(modules, directory, *options):
    port = find_free_port()
    proc = start_redis(port, modules, directory, list(options))
    try:
        client = RespClient("127.0.0.1", port)
        try:
            yield client.cmd
        finally:
            client.close()
    finally:
        stop_redis(proc)


def read_aof_commands(path: Path):
    """Read RESP commands without splitting fields or payloads on embedded bytes."""
    with path.open("rb") as f:
        while line := f.readline():
            if line.startswith(b"#"):
                continue
            assert line.startswith(b"*"), line
            args = []
            for _ in range(int(line[1:])):
                length = f.readline()
                assert length.startswith(b"$"), length
                args.append(f.read(int(length[1:])))
                assert f.read(2) == b"\r\n"
            yield args


def test_partial_replay(search_so: str, workdir: str) -> None:
    directory = os.path.join(workdir, "partial")
    os.makedirs(directory)
    opts = ([search_so], directory, "--appendonly", "yes")
    with isolated_search(*opts) as cmd:
        cmd("FT.CREATE", "p", "SCHEMA", "t", "TEXT")
        cmd("FT.ALTER", "p", "SCHEMA", "ADD", "n", "NUMERIC")
        cmd("FT.ADD", "p", "fresh", "PAYLOAD", "a\x00b", "FIELDS", "t", "orange")
        cmd("FT.ADD", "p", "fresh", "REPLACE", "PARTIAL", "FIELDS", "n", 3)
    # Replaying PARTIAL against the original document would also appear to work.
    # Check the actual command that a replica or an AOF reader receives.
    (incr,) = (Path(directory) / "appendonlydir").glob("*.incr.aof")
    adds = [args for args in read_aof_commands(incr) if args[0].upper() == b"FT.ADD"]
    assert len(adds) == 2, adds
    replace = adds[-1]
    assert replace[1:7] == [b"p", b"fresh", b"REPLACE", b"PAYLOAD", b"a\x00b", b"FIELDS"], replace
    assert len(replace) == 11 and kv_to_dict(replace[7:]) == {b"t": b"orange", b"n": b"3"}, replace
    with isolated_search(*opts) as cmd:
        result = cmd("FT.SEARCH", "p", "@n:[3 3] orange", "WITHPAYLOADS")
        assert result[:3] == [1, "fresh", "a\x00b"], result
        assert kv_to_dict(result[3]) == {"t": "orange", "n": "3"}
    print("  PASS: ALTER and PARTIAL replay preserves fields and binary payloads")


def test_drop_dd_replay(search_so: str, workdir: str) -> None:
    # Redis does not run initial-scan timers between AOF commands. A replica
    # replaying DD from its own partially built index would retain these keys.
    opts = ([search_so], os.path.join(workdir, "drop_dd"), "--appendonly", "yes")
    with isolated_search(*opts) as cmd:
        for i in range(1100):
            cmd("HSET", f"dd:{i}", "n", i)
        cmd("FT.CREATE", "dd", "ON", "HASH", "PREFIX", 1, "dd:",
            "FILTER", "@n >= 100", "SCHEMA", "n", "NUMERIC")
        deadline = time.monotonic() + 10
        while kv_to_dict(cmd("FT.INFO", "dd"))["indexing"]:
            assert time.monotonic() < deadline, "initial scan did not finish"
            time.sleep(0.01)
        assert cmd("FT.SEARCH", "dd", "*", "LIMIT", 0, 0) == [1000]
        assert cmd("FT.DROPINDEX", "dd", "DD") == "OK"
        assert cmd("DBSIZE") == 100
    with isolated_search(*opts) as cmd:
        assert cmd("DBSIZE") == 100
        assert cmd("EXISTS", "dd:99") == 1 and cmd("EXISTS", "dd:100") == 0
        assert cmd("FT._LIST") == []
    print("  PASS: AOF replay preserves exact filtered DD deletions")


def test_aof_json_index_lifetime(json_so: str, search_so: str, workdir: str) -> None:
    opts = ([json_so, search_so], os.path.join(workdir, "json_lifetime"), "--appendonly", "yes")
    schema = ["ON", "JSON", "PREFIX", 1, "j:", "SKIPINITIALSCAN", "SCHEMA", "$.t", "AS", "t", "TEXT"]
    with isolated_search(*opts) as cmd:
        cmd("FT.CREATE", "first", *schema)
        cmd("FT.CREATE", "second", *schema)
        cmd("JSON.SET", "j:old", "$", '{"t":"alpha"}')
        cmd("FT.CREATE", "scanned", "ON", "JSON", "PREFIX", 1, "j:", "SCHEMA", "$.t", "AS", "t", "TEXT")
        cmd("FT.DROPINDEX", "second")
        cmd("FT.CREATE", "second", *schema)
        cmd("JSON.SET", "j:new", "$", '{"t":"beta"}')
    with isolated_search(*opts) as cmd:
        assert cmd("FT.SEARCH", "first", "*", "LIMIT", 0, 0) == [2]
        assert cmd("FT.SEARCH", "scanned", "alpha", "NOCONTENT") == [1, "j:old"]
        assert cmd("FT.SEARCH", "second", "*", "NOCONTENT") == [1, "j:new"]
    print("  PASS: deferred JSON writes respect index lifetime during replay")


def test_snapshot_membership(json_so: str, search_so: str, workdir: str) -> None:
    opts = ([json_so, search_so], os.path.join(workdir, "partial_snapshot"))
    vec = struct.pack("ff", 1, 0)
    with isolated_search(*opts) as cmd:
        cmd("FT.DICTADD", "words", "向量数据库")
        cmd("FT.CREATE", "cn", "LANGUAGE", "chinese", "DICT", "words", "SCHEMA", "body", "TEXT")
        cmd("FT.ADD", "cn", "c", "FIELDS", "body", "高性能向量数据库")
        cmd("HSET", "flat:old", "v", vec)
        cmd("FT.CREATE", "flat", "ON", "HASH", "PREFIX", 1, "flat:", "SKIPINITIALSCAN", "SCHEMA",
            "v", "VECTOR", "FLAT", "TYPE", "FLOAT32", "DIM", 2, "DISTANCE_METRIC", "L2", "INDEXMISSING",
            "label", "TAG")
        cmd("HSET", "flat:new", "v", vec, "label", "test")
        cmd("FT.CREATE", "strings", "ON", "JSON", "PREFIX", 1, "json:", "SCHEMA",
            "$.a", "AS", "a", "TAG", "INDEXEMPTY", "INDEXMISSING", "$.b", "AS", "b", "TEXT")
        for i, raw in enumerate(['{"a":"","b":"x"}', '{"b":"x"}', '{"a":null,"b":"x"}',
                                 '{"a":["",""],"b":"x"}']):
            cmd("JSON.SET", f"json:{i}", "$", raw)
        cmd("FT.CONFIG", "SET", "BG_INDEX_MIN_KEYS", 1)
        cmd("FT.CONFIG", "SET", "BG_INDEX_TICK_MS", 10000)
        for i in range(20):
            cmd("HSET", f"bg:{i}", "x", "apple")
        cmd("FT.CREATE", "bg", "ON", "HASH", "PREFIX", 1, "bg:", "SCHEMA", "x", "TEXT")
        assert kv_to_dict(cmd("FT.INFO", "bg"))["indexing"] == 1
        cmd("SAVE")
    with isolated_search(*opts) as cmd:
        assert cmd("FT.SEARCH", "cn", "向量数据库", "NOCONTENT") == [1, "c"]
        assert cmd("FT.SEARCH", "bg", "apple", "LIMIT", 0, 0) == [20]
        assert kv_to_dict(cmd("FT.INFO", "bg"))["indexing"] == 0
        assert cmd("FT.SEARCH", "strings", "isempty(@a)", "NOCONTENT") == [2, "json:0", "json:3"]
        assert cmd("FT.SEARCH", "strings", "ismissing(@a)", "NOCONTENT") == [2, "json:1", "json:2"]
        assert cmd("FT.SEARCH", "flat", "*=>[KNN 2 @v $q]", "PARAMS", 2, "q", vec, "NOCONTENT") == [1, "flat:new"]
        assert cmd("FT.SEARCH", "flat", "ismissing(@v)", "NOCONTENT") == [0]
        cmd("HDEL", "flat:new", "v")
        assert cmd("FT.SEARCH", "flat", "ismissing(@v)", "NOCONTENT") == [1, "flat:new"]
    print("  PASS: partial RDB scan, dictionary, JSON and skipped FLAT membership")


def test_deferred_json_snapshot(json_so: str, search_so: str, workdir: str) -> None:
    opts = ([json_so, search_so], os.path.join(workdir, "pending_json"))
    schema = ["SCHEMA", "$.v", "AS", "v", "VECTOR", "FLAT",
              "TYPE", "FLOAT32", "DIM", 2, "DISTANCE_METRIC", "L2"]
    with isolated_search(*opts) as cmd:
        cmd("JSON.SET", "j:old", "$", '{"v":[3,4]}')
        cmd("FT.CREATE", "full", "ON", "JSON", "PREFIX", 1, "j:", *schema)
        cmd("FT.CREATE", "skip", "ON", "JSON", "PREFIX", 1, "j:", "SKIPINITIALSCAN", *schema)
        cmd("CONFIG", "SET", "GeminiJSON.max-reply-bytes", 1)
        cmd("JSON.SET", "j:new", "$", '{"v":[1,2]}')
        assert kv_to_dict(cmd("FT.INFO", "full"))["indexing"] == 0
        assert cmd("FT.SEARCH", "full", "*", "NOCONTENT") == [1, "j:old"]
        assert cmd("FT.SEARCH", "skip", "*", "NOCONTENT") == [0]
        cmd("SAVE")
    # The first recovery can still fail to extract the field. Save that state again.
    with isolated_search(*opts, "--GeminiJSON.max-reply-bytes", "1") as cmd:
        assert cmd("FT.SEARCH", "skip", "*", "NOCONTENT") == [0]
        cmd("SAVE")
    with isolated_search(*opts) as cmd:
        result = cmd("FT.SEARCH", "full", "*", "NOCONTENT")
        assert result[0] == 2 and set(result[1:]) == {"j:new", "j:old"}, result
        assert cmd("FT.SEARCH", "skip", "*", "NOCONTENT") == [1, "j:new"]
        for name in ("full", "skip"):
            nearest = cmd("FT.SEARCH", name, "*=>[KNN 1 @v $q]", "PARAMS", 2,
                          "q", struct.pack("<ff", 1, 2), "NOCONTENT")
            assert nearest == [1, "j:new"], nearest
    print("  PASS: deferred JSON writes survive repeated SAVE and preserve SKIPINITIALSCAN")


def main() -> int:
    json_so = sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_json.so"
    search_so = sys.argv[2] if len(sys.argv) > 2 else "./build/gemini_search.so"
    for p in (json_so, search_so):
        if not os.path.exists(p):
            print(f"ERROR: module not found: {p}", file=sys.stderr)
            return 1

    workdir = tempfile.mkdtemp(prefix="gemini_ha_mm_")
    try:
        test_partial_replay(search_so, workdir)
        test_drop_dd_replay(search_so, workdir)
        test_aof_json_index_lifetime(json_so, search_so, workdir)
        test_snapshot_membership(json_so, search_so, workdir)
        test_deferred_json_snapshot(json_so, search_so, workdir)
        test_psync_and_live_replication(json_so, search_so, workdir)
        test_aof_rewrite_and_replay(json_so, search_so, workdir)
        test_multimodule_load_order_and_concurrent_bgsave(json_so, search_so, workdir)
        print("\nAll Stage 3 HA (PSYNC/AOF) & Multi-Module tests PASSED!")
        return 0
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
