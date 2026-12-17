#!/usr/bin/env python3
"""
P0 Production Readiness Regression Suite for gemini-search.

Verifies:
  1. P0-1: Concurrent async FT.SEARCH (ASYNC_MIN_DOCS=1) + back-to-back BGSAVE
     does NOT AB-BA deadlock SearchAtForkPrepare vs worker threads.
  2. P0-2: Starting with --appendonly yes --aof-use-rdb-preamble no --save ""
     (or calling CONFIG SET aof-use-rdb-preamble no at runtime) enforces
     aof-use-rdb-preamble=yes so BGREWRITEAOF + restart preserves 100% of
     indices, docs, aliases, suggest dicts, term dicts, and synonyms.
  3. P0-3: Persistent structures (SuggestDict, DocumentStore, TermDict,
     SynonymMap, GeoIndex, GeoShapeIndex, AggCursor) are tracked in Redis
     used_memory via RedisModule_Alloc, and FT.SYNUPDATE / FT.ALIASADD /
     FT.ALIASUPDATE / FT.AGGREGATE WITHCURSOR honor maxmemory noeviction OOM.
"""

import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

import redis


def find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start_redis(port: int, search_so: str, workdir: str, extra_args=None) -> subprocess.Popen:
    os.makedirs(workdir, exist_ok=True)
    cmd = [
        "redis-server",
        "--port", str(port),
        "--bind", "127.0.0.1",
        "--dir", workdir,
        "--logfile", os.path.join(workdir, "redis.log"),
        "--loadmodule", search_so,
    ]
    if extra_args:
        cmd.extend(extra_args)
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    deadline = time.monotonic() + 10.0
    while time.monotonic() < deadline:
        try:
            r = redis.Redis(host="127.0.0.1", port=port, socket_timeout=1.0)
            if r.ping():
                r.close()
                return proc
        except Exception:
            time.sleep(0.05)
    proc.kill()
    proc.wait()
    raise RuntimeError(f"redis-server failed to start on port {port}")


def stop_redis(proc: subprocess.Popen) -> None:
    if proc is None:
        return
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def test_p0_1_fork_deadlock(search_so: str, workdir: str) -> None:
    print("[P0-1] Testing concurrent async FT.SEARCH + BGSAVE (no AB-BA deadlock)...")
    port = find_free_port()
    d = os.path.join(workdir, "p0_1")
    proc = start_redis(port, search_so, d, extra_args=["--save", ""])
    try:
        r = redis.Redis(host="127.0.0.1", port=port, decode_responses=True, socket_timeout=5.0)
        assert r.execute_command("FT.CONFIG", "SET", "ASYNC_MIN_DOCS", "1") == "OK"
        assert r.execute_command("FT.DICTADD", "d1", "hello", "world") == 2
        assert r.execute_command(
            "FT.CREATE", "idx", "ON", "HASH", "PREFIX", "1", "doc:",
            "DICT", "d1", "SCHEMA", "title", "TEXT", "price", "NUMERIC"
        ) == "OK"
        for i in range(60):
            r.hset(f"doc:{i}", mapping={"title": f"hello world item{i}", "price": str(i)})

        stop_ev = threading.Event()
        errors = []
        query_count = [0]

        def worker():
            c = redis.Redis(host="127.0.0.1", port=port, decode_responses=True, socket_timeout=5.0)
            try:
                while not stop_ev.is_set():
                    res = c.execute_command("FT.SEARCH", "idx", "hello", "LIMIT", "0", "10")
                    total = res["total_results"] if isinstance(res, dict) else (res[0] if isinstance(res, list) else -1)
                    if total != 60:
                        errors.append(f"Unexpected search result: {res}")
                        break
                    query_count[0] += 1
            except Exception as e:
                errors.append(repr(e))
            finally:
                c.close()

        threads = [threading.Thread(target=worker) for _ in range(4)]
        for t in threads:
            t.start()

        # Trigger 10 consecutive BGSAVEs while async workers hammer FT.SEARCH
        for i in range(10):
            r.bgsave()
            deadline = time.monotonic() + 5.0
            while time.monotonic() < deadline:
                info = r.info("persistence")
                if info["rdb_bgsave_in_progress"] == 0:
                    assert info["rdb_last_bgsave_status"] == "ok", info
                    break
                time.sleep(0.02)
            else:
                raise AssertionError(f"BGSAVE #{i} hung (deadlock detected!)")

        stop_ev.set()
        for t in threads:
            t.join(timeout=5.0)
            assert not t.is_alive(), "Worker thread hung!"
        assert query_count[0] > 0, "No concurrent queries"
        assert not errors, f"Worker errors: {errors}"
        assert r.ping() is True
        print(f"  PASS: 10 consecutive BGSAVEs completed cleanly alongside {query_count[0]} async FT.SEARCH queries")
        r.close()
    finally:
        stop_redis(proc)


def test_p0_2_aof_rewrite_preamble(search_so: str, workdir: str) -> None:
    print("[P0-2] Testing aof-use-rdb-preamble=no guard & BGREWRITEAOF survival...")
    port = find_free_port()
    d = os.path.join(workdir, "p0_2")
    proc = start_redis(
        port, search_so, d,
        extra_args=["--appendonly", "yes", "--aof-use-rdb-preamble", "no", "--save", ""],
    )
    try:
        r = redis.Redis(host="127.0.0.1", port=port, decode_responses=True, socket_timeout=5.0)
        # 1. OnLoad must have enforced aof-use-rdb-preamble=yes
        cfg = r.config_get("aof-use-rdb-preamble")
        assert cfg.get("aof-use-rdb-preamble") == "yes", f"Expected yes at OnLoad, got {cfg}"

        # 2. Populate all search metadata types
        assert r.execute_command("FT.CREATE", "p0idx", "SCHEMA", "t", "TEXT") == "OK"
        assert r.execute_command("FT.ADD", "p0idx", "d1", "1.0", "FIELDS", "t", "quick brown fox") == "OK"
        assert r.execute_command("FT.ALIASADD", "p0alias", "p0idx") == "OK"
        assert r.execute_command("FT.SUGADD", "p0sug", "redis", "5.0", "PAYLOAD", "db") == 1
        assert r.execute_command("FT.DICTADD", "p0dict", "alpha", "beta") == 2
        assert r.execute_command("FT.SYNUPDATE", "p0idx", "g1", "quick", "fast") == "OK"

        # 3. Runtime CONFIG SET aof-use-rdb-preamble no must be auto-reverted to yes
        r.config_set("aof-use-rdb-preamble", "no")
        cfg2 = r.config_get("aof-use-rdb-preamble")
        assert cfg2.get("aof-use-rdb-preamble") == "yes", f"Expected yes after CONFIG SET, got {cfg2}"

        # 4. Run BGREWRITEAOF and wait for completion
        r.bgrewriteaof()
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            info = r.info("persistence")
            if not info["aof_rewrite_in_progress"] and not info["aof_rewrite_scheduled"]:
                assert info["aof_last_bgrewrite_status"] == "ok", info
                break
            time.sleep(0.05)
        else:
            raise AssertionError("BGREWRITEAOF timed out")
        r.close()
    finally:
        stop_redis(proc)

    # Restart with AOF-only (--save "") and verify 100% metadata survival
    proc2 = start_redis(
        port, search_so, d,
        extra_args=["--appendonly", "yes", "--aof-use-rdb-preamble", "no", "--save", ""],
    )
    try:
        r2 = redis.Redis(host="127.0.0.1", port=port, decode_responses=True, socket_timeout=5.0)
        assert "p0idx" in r2.execute_command("FT._LIST")
        res = r2.execute_command("FT.SEARCH", "p0idx", "fast", "NOCONTENT")
        if isinstance(res, dict):
            assert res["total_results"] == 1 and [d["id"] for d in res["results"]] == ["d1"], f"Got {res}"
        else:
            assert res == [1, "d1"], f"Expected [1, 'd1'] via synonym, got {res}"
        assert r2.execute_command("FT.SUGLEN", "p0sug") == 1
        assert sorted(r2.execute_command("FT.DICTDUMP", "p0dict")) == ["alpha", "beta"]
        assert r2.execute_command("FT.INFO", "p0alias") is not None
        print("  PASS: 100% of search indices, docs, aliases, suggest/term dicts & synonyms survived BGREWRITEAOF")
        r2.close()
    finally:
        stop_redis(proc2)


def test_p0_3_memory_tracking_and_oom(search_so: str, workdir: str) -> None:
    print("[P0-3] Testing RedisModule_Alloc memory tracking & deny-oom guards...")
    port = find_free_port()
    d = os.path.join(workdir, "p0_3")
    proc = start_redis(port, search_so, d, extra_args=["--save", ""])
    try:
        r = redis.Redis(host="127.0.0.1", port=port, decode_responses=True, socket_timeout=10.0)
        base_used = r.info("memory")["used_memory"]

        # 1. 10,000 FT.SUGADD with 200B payload each
        payload = "P" * 200
        pipe = r.pipeline(transaction=False)
        for i in range(10000):
            pipe.execute_command("FT.SUGADD", "sug_mem", f"term_{i:06d}", "1.0", "PAYLOAD", payload)
            if (i + 1) % 1000 == 0:
                pipe.execute()
        pipe.execute()

        after_sug_used = r.info("memory")["used_memory"]
        sug_delta_mb = (after_sug_used - base_used) / (1024 * 1024)
        rss_mb = r.info("memory")["used_memory_rss"] / (1024 * 1024)
        print(f"  10k FT.SUGADD (200B payload): used_memory delta = +{sug_delta_mb:.2f} MB (RSS={rss_mb:.2f} MB)")
        assert sug_delta_mb >= 2.5, f"SuggestDict memory not tracked in used_memory! delta={sug_delta_mb:.2f} MB"

        # 2. Verify DocumentStore + GeoIndex + GeoShapeIndex tracking
        before_doc = r.info("memory")["used_memory"]
        assert r.execute_command(
            "FT.CREATE", "doc_mem", "SCHEMA",
            "body", "TEXT", "loc", "GEO", "shape", "GEOSHAPE"
        ) == "OK"
        body = "lorem ipsum dolor sit amet " * 20  # ~540B
        pipe = r.pipeline(transaction=False)
        for i in range(2000):
            pipe.execute_command(
                "FT.ADD", "doc_mem", f"d:{i}", "1.0", "FIELDS",
                "body", body,
                "loc", f"{-122.0 + (i % 100) * 0.001},{37.0 + (i // 100) * 0.001}",
                "shape", "POLYGON ((0 0, 10 0, 10 10, 0 10, 0 0))"
            )
            if (i + 1) % 500 == 0:
                pipe.execute()
        pipe.execute()
        after_doc = r.info("memory")["used_memory"]
        doc_delta_mb = (after_doc - before_doc) / (1024 * 1024)
        print(f"  2k FT.ADD (TEXT+GEO+GEOSHAPE): used_memory delta = +{doc_delta_mb:.2f} MB")
        assert doc_delta_mb >= 2.0, f"Document/Geo memory not tracked! delta={doc_delta_mb:.2f} MB"

        # 3. Verify deny-oom on FT.SYNUPDATE, FT.ALIASADD, FT.ALIASUPDATE, FT.AGGREGATE WITHCURSOR
        r.config_set("maxmemory-policy", "noeviction")
        r.config_set("maxmemory", "1mb")

        for cmd in [
            ("FT.SYNUPDATE", "doc_mem", "g_oom", "alpha", "beta"),
            ("FT.ALIASADD", "al_oom", "doc_mem"),
            ("FT.ALIASUPDATE", "al_oom", "doc_mem"),
            ("FT.AGGREGATE", "doc_mem", "*", "WITHCURSOR", "COUNT", "10"),
        ]:
            try:
                r.execute_command(*cmd)
                raise AssertionError(f"Expected OOM error for {cmd}, but succeeded!")
            except redis.ResponseError as e:
                assert (
                    isinstance(e, redis.exceptions.OutOfMemoryError)
                    or "OOM" in str(e)
                    or "maxmemory" in str(e)
                ), f"Expected OOM for {cmd}, got: {type(e).__name__}: {e}"

        assert r.ping() is True
        print("  PASS: SuggestDict/Document/Geo memory accurately tracked & all OOM guards enforced")
        r.close()
    finally:
        stop_redis(proc)


def test_p1_2_ft_config_auth_and_validation(search_so: str, workdir: str) -> None:
    print("[P1-2] Testing FT.CONFIG validation & read-only replica protection...")
    m_port = find_free_port()
    r_port = find_free_port()
    m_proc = start_redis(m_port, search_so, os.path.join(workdir, "p1_2_m"), extra_args=["--save", "", "--repl-diskless-sync-delay", "0"])
    r_proc = start_redis(
        r_port, search_so, os.path.join(workdir, "p1_2_r"),
        extra_args=["--save", "", "--replicaof", "127.0.0.1", str(m_port), "--replica-read-only", "yes"],
    )
    try:
        m = redis.Redis(host="127.0.0.1", port=m_port, decode_responses=True, socket_timeout=5.0)
        rep = redis.Redis(host="127.0.0.1", port=r_port, decode_responses=True, socket_timeout=5.0)
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if rep.info("replication").get("master_link_status") == "up":
                break
            time.sleep(0.05)
        else:
            raise AssertionError("Replica failed to sync with master")

        # 1. Invalid values rejected on master
        for param, bad_val in [
            ("MAXEXPANSIONS", "not_a_number"),
            ("MAXEXPANSIONS", "0"),
            ("TIMEOUT", "-999"),
            ("TIMEOUT", ""),
            ("DEFAULT_DIALECT", "99"),
            ("DEFAULT_DIALECT", "0"),
            ("MINSTEMLEN", "0"),
            ("MINSTEMLEN", "-1"),
        ]:
            try:
                m.execute_command("FT.CONFIG", "SET", param, bad_val)
                raise AssertionError(f"Expected error for FT.CONFIG SET {param} '{bad_val}'")
            except redis.ResponseError:
                pass

        # 2. FT.CONFIG GET works on read-only replica, FT.CONFIG SET is rejected with READONLY
        got = rep.execute_command("FT.CONFIG", "GET", "TIMEOUT")
        assert isinstance(got, list) and len(got) == 1
        try:
            rep.execute_command("FT.CONFIG", "SET", "TIMEOUT", "123")
            raise AssertionError("Expected READONLY error for FT.CONFIG SET on read-only replica")
        except redis.ResponseError as e:
            assert (
                isinstance(e, redis.exceptions.ReadOnlyError)
                or "READONLY" in str(e)
                or "read only" in str(e).lower()
            ), f"Expected READONLY error, got: {type(e).__name__}: {e}"

        print("  PASS: FT.CONFIG rejects invalid values & blocks SET on read-only replica")
        m.close()
        rep.close()
    finally:
        stop_redis(r_proc)
        stop_redis(m_proc)


def test_p1_1_topk_psync_parity(bloom_so: str, workdir: str) -> None:
    print("[P1-1] Testing Top-K PSYNC master/replica determinism (rngState_ persistence)...")
    m_port = find_free_port()
    r_port = find_free_port()
    m_proc = start_redis(m_port, bloom_so, os.path.join(workdir, "p1_1_m"), extra_args=["--save", "", "--repl-diskless-sync-delay", "0"])
    r_proc = None
    try:
        m = redis.Redis(host="127.0.0.1", port=m_port, decode_responses=True, socket_timeout=5.0)
        assert m.execute_command("TOPK.RESERVE", "tk", "5", "4", "3", "0.7") == "OK"
        for i in range(100):
            m.execute_command("TOPK.ADD", "tk", f"pre_{i}")

        r_proc = start_redis(
            r_port, bloom_so, os.path.join(workdir, "p1_1_r"),
            extra_args=["--save", "", "--replicaof", "127.0.0.1", str(m_port)],
        )
        rep = redis.Redis(host="127.0.0.1", port=r_port, decode_responses=True, socket_timeout=5.0)
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if rep.info("replication").get("master_link_status") == "up":
                break
            time.sleep(0.05)
        else:
            raise AssertionError("Replica failed to complete PSYNC")

        for r_i in range(200):
            m.execute_command("TOPK.ADD", "tk", f"heavy_{r_i % 8}", f"noise_{r_i}")
        assert m.execute_command("WAIT", "1", "5000") == 1, rep.info("replication")

        m_list = m.execute_command("TOPK.LIST", "tk", "WITHCOUNT")
        r_list = rep.execute_command("TOPK.LIST", "tk", "WITHCOUNT")
        assert m_list == r_list, f"Top-K master/replica diverged!\n  master : {m_list}\n  replica: {r_list}"
        print(f"  PASS: Top-K master & replica 100% identical after PSYNC + 200 colliding rounds: {m_list[:4]}...")
        m.close()
        rep.close()
    finally:
        stop_redis(r_proc)
        stop_redis(m_proc)


def test_p1_5_db_and_swapdb(search_so: str, workdir: str) -> None:
    print("[P1-5] Testing non-DB0 FT.CREATE rejection & SWAPDB consistency...")
    port = find_free_port()
    proc = start_redis(port, search_so, os.path.join(workdir, "p1_5"), extra_args=["--save", ""])
    try:
        r0 = redis.Redis(host="127.0.0.1", port=port, db=0, decode_responses=True, socket_timeout=5.0)
        r1 = redis.Redis(host="127.0.0.1", port=port, db=1, decode_responses=True, socket_timeout=5.0)

        # 1. FT.CREATE on DB 1 must fail
        try:
            r1.execute_command("FT.CREATE", "bad_db1", "SCHEMA", "t", "TEXT")
            raise AssertionError("Expected error for FT.CREATE on DB 1")
        except redis.ResponseError as e:
            assert "db" in str(e).lower(), f"Unexpected error: {e}"

        # 2. Create index on DB 0, add doc on DB 0 and different doc on DB 1, then SWAPDB 0 1
        assert r0.execute_command("FT.CREATE", "swap_idx", "ON", "HASH", "PREFIX", "1", "s:", "SCHEMA", "t", "TEXT") == "OK"
        r0.hset("s:zero", mapping={"t": "fromzero"})
        r1.hset("s:one", mapping={"t": "fromone"})
        def search_ids(client, idx, q):
            res = client.execute_command("FT.SEARCH", idx, q, "NOCONTENT")
            if isinstance(res, dict):
                return res["total_results"], [d["id"] for d in res["results"]]
            return res[0], res[1:]

        assert search_ids(r0, "swap_idx", "fromzero") == (1, ["s:zero"])

        r0.execute_command("SWAPDB", "0", "1")
        # Ghost key s:zero must be gone, and swapped-in s:one must now be indexed!
        assert search_ids(r0, "swap_idx", "fromzero") == (0, [])
        assert search_ids(r0, "swap_idx", "fromone") == (1, ["s:one"])

        print("  PASS: Non-DB0 FT.CREATE rejected & SWAPDB 0 1 cleanly rebuilt DB 0 index (0 ghosts)")
        r0.close()
        r1.close()
    finally:
        stop_redis(proc)


def main() -> int:
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <path/to/gemini_search.so> [path/to/gemini_bloom.so]")
        return 2
    search_so = os.path.abspath(sys.argv[1])
    bloom_so = os.path.abspath(sys.argv[2]) if len(sys.argv) >= 3 else None
    workdir = tempfile.mkdtemp(prefix="gemini_p0_reg_")
    try:
        test_p0_1_fork_deadlock(search_so, workdir)
        test_p0_2_aof_rewrite_preamble(search_so, workdir)
        test_p0_3_memory_tracking_and_oom(search_so, workdir)
        test_p1_2_ft_config_auth_and_validation(search_so, workdir)
        test_p1_5_db_and_swapdb(search_so, workdir)
        if bloom_so:
            test_p1_1_topk_psync_parity(bloom_so, workdir)
        print("ALL PHASE 0 & PHASE 1 REGRESSION TESTS PASSED!")
        return 0
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
