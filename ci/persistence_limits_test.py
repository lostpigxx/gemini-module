#!/usr/bin/env python3
"""Opt-in large persistence regressions. Run inside a disposable CI container with redis-py.
Usage: python3 ci/persistence_limits_test.py [json|bitmap|timeseries|graph ...]
The bitmap case needs several GiB of RAM. All servers use temporary directories.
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


@contextmanager
def server(directory, module, *extra):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    args = [os.getenv("REDIS_SERVER_BIN", "redis-server"), "--bind", "127.0.0.1", "--port", str(port),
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
    else:
        raise ValueError(module)
    c.set("marker", "ok")


def field(reply, key):
    return reply[key] if isinstance(reply, dict) else reply[reply.index(key) + 1]


def check(c, module):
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
            with tempfile.TemporaryDirectory() as replica_dir:
                with server(replica_dir, module, "--replicaof", "127.0.0.1", str(port)) as (replica, _):
                    c.set("sync", "done")
                    assert c.wait(1, 240000) == 1
                    check(replica, module)
            print(module, "full sync passed, rewriting AOF", flush=True)
            c.config_set("aof-use-rdb-preamble", "no")
            c.config_set("appendonly", "yes")
            deadline = time.monotonic() + 240
            while c.info("persistence")["aof_rewrite_in_progress"]:
                if time.monotonic() > deadline:
                    raise TimeoutError("AOF rewrite")
                time.sleep(0.2)
            assert c.info("persistence")["aof_last_bgrewrite_status"] == "ok"
            if module == "graph":
                assert max(p.stat().st_size for p in Path(directory, "appendonlydir").glob("*.base.aof")) > 256 << 20
                c.execute_command("G.EDGE.SET", "sparse", 69999, "WEIGHT", 7)
        with server(directory, module, "--appendonly", "yes", "--aof-use-rdb-preamble", "no") as (c, _):
            check(c, module)
            if module == "graph":
                edge = c.execute_command("G.EDGE.GET", "sparse", 69999)
                assert float(field(edge, b"weight")) == 7
    print(module, "PASS", flush=True)


if __name__ == "__main__":
    for name in sys.argv[1:] or ("json", "timeseries", "graph", "bitmap"):
        exercise(name)
