#!/usr/bin/env python3
"""Opt-in large persistence regressions. Run inside a disposable CI container with redis-py.
Usage: python3 ci/persistence_limits_test.py [json|bitmap|timeseries|graph|ratelimit ...]
The largest cases need several GiB of RAM. All servers use temporary directories.
"""
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager

import redis


# 120 long rule names per lease put the GMRL payload past both historical
# replay limits (64 MiB and 4,096 chunks of 64 KiB).
RL_NAMES = [f"r{i:03d}".ljust(128, "x") for i in range(120)]
RL_LEASES = 16_384


@contextmanager
def server(directory, module, *extra):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    args = [os.getenv("VALKEY_SERVER_BIN") or os.getenv("REDIS_SERVER_BIN", "valkey-server"), "--bind", "127.0.0.1", "--port", str(port),
            "--dir", directory, "--save", "", "--repl-diskless-sync-delay", "0",
            "--enable-debug-command", "local", "--loadmodule", str(Path(f"build/gemini_{module}.so").resolve()),
            *extra]
    with open(Path(directory) / "server.log", "ab") as log:
        proc = subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT)
        client = redis.Redis(port=port, socket_timeout=240)
        try:
            deadline = time.monotonic() + 240
            while proc.poll() is None and time.monotonic() < deadline:
                try:
                    if client.info("server")["process_id"] != proc.pid:
                        raise RuntimeError("Unexpected server on the selected port")
                    break
                except (redis.ConnectionError, redis.BusyLoadingError):
                    time.sleep(0.1)
            else:
                raise RuntimeError("Test server startup failed")
            yield client, port
        except Exception:
            with open(log.name, "rb") as f:
                f.seek(max(0, os.path.getsize(log.name) - 1800))
                print(f.read().decode(errors="replace"))
            raise
        finally:
            client.close()
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()


def acquire_leases(c, key, names, ttl):
    costs = [a for name in names for a in (name, 1)]
    with c.pipeline(transaction=False) as pipe:
        for i in range(RL_LEASES):
            pipe.execute_command("RL.ACQUIRE", key, "LEASE", i, "TTL", ttl(i), "NOW", 0, "COST", *costs)
            if (i + 1) % 32 == 0 or i + 1 == RL_LEASES:
                replies = pipe.execute()
                assert all(field(reply, b"allowed") == 1 for reply in replies)


def populate(c, module):
    cmd = c.execute_command
    if module == "json":
        cmd("JSON.SET", "big", "$", b"[" + b"0," * 10_000_000 + b"1]")
    elif module == "bitmap":
        for first in range(1, 10_000_002, 2000):
            cmd("RB.ADD", "big", *(i << 32 for i in range(first, min(first + 2000, 10_000_002))))
        cmd("RB.IMPORT", "wire", cmd("RB.EXPORT", "big"))
        assert cmd("RB.CARD", "wire") == 10_000_001
        c.delete("wire")
    elif module == "timeseries":
        labels = [part for i in range(100_001) for part in (f"l{i}", "v")]
        cmd("TS.CREATE", "big", "LABELS", *labels)
        with c.pipeline(transaction=False) as pipe:
            for i in range(10_001):
                pipe.execute_command("TS.CREATE", f"d{i}")
                pipe.execute_command("TS.CREATERULE", "big", f"d{i}", "AGGREGATION", "sum", 1000)
            pipe.execute()
    elif module == "graph":
        with c.pipeline(transaction=False) as pipe:
            for i in range(70_000):
                pipe.execute_command("G.EDGE.ADD", "sparse", f"a{i}", f"b{i}", "R", "AUTOCREATE")
            pipe.execute()
        for i in range(0, 69999, 1000):
            cmd("G.EDGE.DEL", "sparse", *range(i, min(i + 1000, 69999)))
        c.restore("sparse_copy", 0, c.dump("sparse"))
        assert cmd("G.EDGE.GET", "sparse_copy", 69999)
        c.delete("sparse_copy")
        for i in range(257):
            cmd("G.NODE.SET", "big", f"n{i}", "PROPS", 1, "blob", b"x" * (1 << 20))
    elif module == "ratelimit":
        c.config_set("GeminiRateLimit.max-rules-per-key", len(RL_NAMES))
        c.config_set("GeminiRateLimit.max-leases-per-key", RL_LEASES)
        sample_ratelimit_latency(c)
        specs = [a for name in RL_NAMES for a in
                 ("RULE", name, "SLIDING_WINDOW", "LIMIT", RL_LEASES, "PERIOD", 60000)]
        cmd("RL.CREATE", "big", *specs)
        acquire_leases(c, "big", RL_NAMES, lambda _: 60000)
    else:
        raise ValueError(module)
    c.set("marker", "ok")


def field(reply, key):
    return reply[key] if isinstance(reply, dict) else reply[reply.index(key) + 1]


def sample_ratelimit_latency(c):
    """Report command time without enforcing machine-specific thresholds."""
    n = RL_LEASES
    key = "slots"
    names = ("c", "d", "e", "default")
    specs = [a for name in names for a in ("RULE", name, "CONCURRENCY", "LIMIT", n)]
    c.execute_command("RL.CREATE", key, *specs)
    acquire_leases(c, key, names, lambda i: i + 1)

    def measure(cmd, *args):
        def elapsed():
            stats = c.info("commandstats")
            return sum(item["usec"] for name, item in stats.items() if name.lower() == "cmdstat_" + cmd.lower())

        start = elapsed()
        result = c.execute_command(cmd, key, *args)
        print(cmd, *args, elapsed() - start, "us", flush=True)
        return result

    measure("RL.PEEK", "NOW", 0, "COST", "c", 1)
    probe = measure("RL.PEEK", "NOW", n - 1, "COST", "c", n)
    assert field(probe, b"retry_after_ms") == 1
    measure("RL.RULE.SET", "e", "SLIDING_WINDOW", "LIMIT", n, "PERIOD", 60000, "NOW", 0)
    measure("RL.THROTTLE", 1, 1000, 1, "NOW", 0)
    measure("RL.RESET", "RULE", "c", "NOW", 0)
    assert field(c.execute_command("RL.INFO", key, "NOW", 0), b"active_leases") == n
    measure("RL.RULE.DEL", "d")
    assert field(c.execute_command("RL.INFO", key, "NOW", 0), b"active_leases") == 0
    c.delete(key)


def check(c, module, *, settled=0):
    cmd = c.execute_command
    assert c.get("marker") == b"ok"
    if module == "json":
        assert cmd("JSON.ARRLEN", "big", ".") == 10_000_001
        assert cmd("JSON.GET", "big", ".[-1]") == b"1"
    elif module == "bitmap":
        assert cmd("RB.CARD", "big") == 10_000_001
        assert cmd("RB.MAX", "big") == 10_000_001 << 32
    elif module == "timeseries":
        info = cmd("TS.INFO", "big")
        assert len(field(info, b"labels")) == 100_001
        assert len(field(info, b"rules")) == 10_001
    elif module == "graph":
        info = cmd("G.INFO", "big")
        assert field(info, b"node_count") == 257
        assert cmd("G.EDGE.GET", "sparse", 69999)
        assert not cmd("G.EDGE.GET", "sparse", 69998)
    elif module == "ratelimit":
        info = cmd("RL.INFO", "big", "NOW", 0)
        assert field(info, b"rule_count") == len(RL_NAMES)
        assert field(info, b"active_leases") == RL_LEASES - settled
        rules = field(info, b"rules")
        for i, name in enumerate(RL_NAMES):
            assert field(field(rules, name.encode()), b"remaining") == (settled if i == 0 else 0)


def exercise(module):
    print(module, "writing", flush=True)
    with tempfile.TemporaryDirectory() as directory:
        with server(directory, module) as (c, _):
            populate(c, module)
            check(c, module)
            c.restore("from_dump", 0, c.dump("big"))
            original, restored = c.execute_command("DEBUG", "DIGEST-VALUE", "big", "from_dump")
            assert original == restored
            c.delete("from_dump")
            c.save()
        print(module, "DUMP/RESTORE passed, restarting from RDB", flush=True)
        with server(directory, module) as (c, port):
            check(c, module)
            if module == "ratelimit":
                assert c.execute_command("DEBUG", "DIGEST-VALUE", "big") == [original]
            with tempfile.TemporaryDirectory() as replica_dir:
                with server(replica_dir, module, "--replicaof", "127.0.0.1", str(port)) as (replica, _):
                    c.set("sync", "done")
                    assert c.wait(1, 240000) == 1
                    check(replica, module)
                    if module == "ratelimit":
                        assert replica.execute_command("DEBUG", "DIGEST-VALUE", "big") == [original]
            print(module, "full sync passed, rewriting AOF", flush=True)
            c.config_set("aof-use-rdb-preamble", "no")
            c.config_set("appendonly", "yes")
            deadline = time.monotonic() + 240
            while True:
                status = c.info("persistence")
                if not status["aof_rewrite_in_progress"] and not status["aof_rewrite_scheduled"]:
                    break
                if time.monotonic() > deadline:
                    raise TimeoutError("AOF rewrite")
                time.sleep(0.2)
            assert status["aof_last_bgrewrite_status"] == "ok"
            if module == "graph":
                assert max(p.stat().st_size for p in Path(directory, "appendonlydir").glob("*.base.aof")) > 256 << 20
                c.execute_command("G.EDGE.SET", "sparse", 69999, "WEIGHT", 7)
            if module == "ratelimit":
                bases = list(Path(directory, "appendonlydir").glob("*.base.aof"))
                assert len(bases) == 1 and bases[0].stat().st_size > 256 << 20
                # Force the incremental AOF to depend on the restored base.
                result = c.execute_command("RL.SETTLE", "big", 0, "NOW", 0, "ACTUAL", RL_NAMES[0], 0)
                assert field(result, b"settled") == 1
                check(c, module, settled=1)
                updated = c.execute_command("DEBUG", "DIGEST-VALUE", "big")
        with server(directory, module, "--appendonly", "yes", "--aof-use-rdb-preamble", "no") as (c, _):
            check(c, module, settled=1 if module == "ratelimit" else 0)
            if module == "ratelimit":
                assert c.execute_command("DEBUG", "DIGEST-VALUE", "big") == updated
                result = c.execute_command("RL.SETTLE", "big", RL_LEASES - 1, "NOW", 0, "ACTUAL", RL_NAMES[0], 0)
                assert field(result, b"settled") == 1
                check(c, module, settled=2)
            if module == "graph":
                edge = c.execute_command("G.EDGE.GET", "sparse", 69999)
                assert float(field(edge, b"weight")) == 7
    print(module, "PASS", flush=True)


if __name__ == "__main__":
    for name in sys.argv[1:] or ("json", "timeseries", "graph", "ratelimit", "bitmap"):
        exercise(name)
