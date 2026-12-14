#!/usr/bin/env python3
"""
Short soak & concurrency stress test for gemini-graph (Redis 7 & Valkey 9).
Drives concurrent G.NODE.SET / G.NODE.DEL / G.EDGE.ADD / G.EDGE.SET /
G.EDGE.EXPIRE / G.EDGE.SUPERSEDE / G.EDGE.DEL / G.NEIGHBORS / G.SUBGRAPH /
G.SHORTESTPATH / G.PPR / COPY / UNLINK / BGREWRITEAOF workloads and verifies
zero crashes, invariant consistency, and clean AOF reload.

Usage:
  SOAK_DURATION_SEC=10 python3 ci/graph_soak_test.py [./build/gemini_graph.so]
"""

import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time


def find_free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class RespError(Exception):
    pass


class RespClient:
    def __init__(self, host, port):
        self.sock = socket.create_connection((host, port), timeout=10)
        self.buf = bytearray()

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def _read_line(self):
        while True:
            idx = self.buf.find(b"\r\n")
            if idx != -1:
                line = bytes(self.buf[:idx])
                del self.buf[: idx + 2]
                return line
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("EOF from Redis/Valkey")
            self.buf.extend(chunk)

    def _read_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("EOF from Redis/Valkey")
            self.buf.extend(chunk)
        data = bytes(self.buf[:n])
        del self.buf[:n]
        return data

    def _read_reply(self):
        line = self._read_line()
        prefix = line[:1]
        payload = line[1:]
        if prefix == b"+":
            return payload.decode("utf-8", errors="replace")
        if prefix == b"-":
            raise RespError(payload.decode("utf-8", errors="replace"))
        if prefix == b":":
            return int(payload)
        if prefix == b"$":
            n = int(payload)
            if n < 0:
                return None
            data = self._read_exact(n)
            self._read_exact(2)
            return data.decode("utf-8", errors="replace")
        if prefix == b"*":
            n = int(payload)
            if n < 0:
                return None
            return [self._read_reply() for _ in range(n)]
        if prefix == b"%":
            n = int(payload)
            return [self._read_reply() for _ in range(n * 2)]
        if prefix == b"_":
            return None
        raise RuntimeError(f"Unsupported RESP prefix: {prefix!r}")

    def cmd(self, *args):
        out = bytearray(f"*{len(args)}\r\n".encode())
        for a in args:
            b = a if isinstance(a, bytes) else str(a).encode("utf-8")
            out.extend(f"${len(b)}\r\n".encode())
            out.extend(b)
            out.extend(b"\r\n")
        self.sock.sendall(out)
        return self._read_reply()


def kv_to_dict(flat):
    return {flat[i]: flat[i + 1] for i in range(0, len(flat), 2)}


def wait_ping(port, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            c = RespClient("127.0.0.1", port)
            if c.cmd("PING") == "PONG":
                c.close()
                return True
            c.close()
        except Exception:
            time.sleep(0.05)
    return False


def main():
    so_path = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_graph.so")
    if not os.path.exists(so_path):
        print(f"ERROR: module not found: {so_path}", file=sys.stderr)
        return 1

    duration = float(os.environ.get("SOAK_DURATION_SEC", "10"))
    server_bin = (
        os.environ.get("REDIS_SERVER_BIN")
        or os.environ.get("REDIS_SERVER")
        or shutil.which("redis-server")
        or shutil.which("valkey-server")
    )
    if not server_bin:
        print("ERROR: neither redis-server nor valkey-server found in PATH", file=sys.stderr)
        return 1

    port = find_free_port()
    workdir = tempfile.mkdtemp(prefix="gemini_graph_soak_")

    proc = subprocess.Popen(
        [
            server_bin,
            "--port", str(port),
            "--dir", workdir,
            "--save", "",
            "--appendonly", "yes",
            "--aof-use-rdb-preamble", "no",
            "--enable-debug-command", "local",
            "--loadmodule", so_path,
            "--loglevel", "warning",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    try:
        assert wait_ping(port), "Server failed to start"

        stop_evt = threading.Event()
        errors = []
        ops_count = [0] * 4
        labels = ("Person", "Project", "Service", "Doc")
        etypes = ("WORKS_ON", "DEPENDS_ON", "MENTIONS", "USES")

        def worker(wid):
            rng = random.Random(2000 + wid)
            c = RespClient("127.0.0.1", port)
            ts_cur = 10000
            # Each worker owns its graphs. Only open edges can be superseded.
            # Track endpoints to invalidate cascaded deletes before IDs are reused.
            open_edges = {}
            try:
                while not stop_evt.is_set():
                    k = f"soak:g:{wid}:{rng.randint(0, 7)}"
                    edges = open_edges.setdefault(k, {})
                    u = f"n{rng.randint(0, 39)}"
                    v = f"n{rng.randint(0, 39)}"
                    r = rng.randint(0, 99)
                    ts_cur += rng.randint(1, 25)
                    try:
                        if r < 22:
                            c.cmd(
                                "G.NODE.SET", k, u,
                                "LABELS", "1", rng.choice(labels),
                                "PROPS", "2", "score", str(rng.randint(1, 100)),
                                "bio", f"payload_for_soak_node_{u}_{ts_cur}",
                            )
                        elif r < 46:
                            eid = c.cmd(
                                "G.EDGE.ADD", k, u, v, rng.choice(etypes),
                                "WEIGHT", f"{rng.uniform(0.5, 5.0):.2f}",
                                "VALID_FROM", str(ts_cur),
                                "AUTOCREATE",
                            )
                            edges[eid] = (u, v)
                            if len(edges) > 64:
                                del edges[next(iter(edges))]
                        elif r < 58 and edges:
                            old_eid = rng.choice(tuple(edges))
                            new_eid = c.cmd(
                                "G.EDGE.SUPERSEDE", k, str(old_eid), u, v, rng.choice(etypes),
                                "AT", str(ts_cur), "WEIGHT", "1.5", "AUTOCREATE",
                            )
                            del edges[old_eid]
                            edges[new_eid] = (u, v)
                        elif r < 65 and edges:
                            eid = rng.choice(tuple(edges))
                            c.cmd("G.EDGE.SET", k, str(eid), "WEIGHT", f"{rng.uniform(0.5, 10.0):.2f}")
                        elif r < 72 and edges:
                            eid = rng.choice(tuple(edges))
                            c.cmd("G.EDGE.EXPIRE", k, str(eid), "AT", str(ts_cur))
                            del edges[eid]
                        elif r < 78 and edges:
                            eid = rng.choice(tuple(edges))
                            c.cmd("G.EDGE.DEL", k, str(eid))
                            del edges[eid]
                        elif r < 84:
                            c.cmd("G.NEIGHBORS", k, u, "DIR", "BOTH", "LIMIT", "20")
                        elif r < 89:
                            c.cmd("G.SUBGRAPH", k, "SEEDS", "1", u, "DEPTH", "2", "DIR", "BOTH", "MAX_NODES", "30")
                        elif r < 93:
                            c.cmd("G.SHORTESTPATH", k, u, v, "WEIGHTED", "MAX_DEPTH", "6")
                        elif r < 97:
                            c.cmd("G.PPR", k, "SEEDS", "1", u, "1.0", "WEIGHTED_SEEDS", "ITER", "10", "TOPK", "5")
                        elif r < 99:
                            c.cmd("G.NODE.DEL", k, u)
                            for eid, endpoints in list(edges.items()):
                                if u in endpoints:
                                    del edges[eid]
                        else:
                            c.cmd("COPY", k, f"{k}:copy", "REPLACE")
                            c.cmd("UNLINK", f"{k}:copy")
                    except RespError as e:
                        msg = str(e)
                        if not any(ok in msg for ok in (
                            "not found",
                            "invalid temporal window",
                            "does not exist",
                            "no such key",
                        )):
                            errors.append(f"w{wid}: {msg}")
                    ops_count[wid] += 1
            except Exception as e:
                errors.append(f"w{wid} fatal: {e}")
            finally:
                c.close()

        threads = [threading.Thread(target=worker, args=(i,)) for i in range(4)]
        for t in threads:
            t.start()

        admin = RespClient("127.0.0.1", port)
        end_time = time.time() + duration
        did_rewrite = False
        while time.time() < end_time:
            time.sleep(0.5)
            if not did_rewrite and time.time() > end_time - duration * 0.5:
                try:
                    admin.cmd("BGREWRITEAOF")
                    did_rewrite = True
                except RespError:
                    pass

        stop_evt.set()
        for t in threads:
            t.join()

        assert not errors, f"Soak errors: {errors[:5]}"
        assert admin.cmd("PING") == "PONG"
        info = admin.cmd("INFO", "GeminiGraph")
        assert "GmGraph--" in info, f"Missing GmGraph-- in INFO GeminiGraph: {info}"

        # Wait for any in-progress AOF rewrite to settle before capturing digests.
        deadline = time.time() + 10.0
        while time.time() < deadline:
            pinfo = admin.cmd("INFO", "persistence")
            if "aof_rewrite_in_progress:0" in pinfo:
                break
            time.sleep(0.1)

        pre_digests = {}
        keys = admin.cmd("KEYS", "soak:g:*")
        for k in keys:
            st = kv_to_dict(admin.cmd("G.INFO", k))
            assert st["edge_count"] == st["active_edge_count"] + st["expired_edge_count"], (
                f"Invariant violated on {k}: {st}"
            )
            pre_digests[k] = admin.cmd("DEBUG", "DIGEST-VALUE", k)
        admin.close()

        # Restart from AOF and verify every graph key reloads with identical canonical digest.
        proc.terminate()
        proc.wait(timeout=5)
        proc = subprocess.Popen(
            [
                server_bin,
                "--port", str(port),
                "--dir", workdir,
                "--save", "",
                "--appendonly", "yes",
                "--aof-use-rdb-preamble", "no",
                "--enable-debug-command", "local",
                "--loadmodule", so_path,
                "--loglevel", "warning",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        assert wait_ping(port), "Server failed to restart from AOF after soak"

        verify = RespClient("127.0.0.1", port)
        for k, expected in pre_digests.items():
            actual = verify.cmd("DEBUG", "DIGEST-VALUE", k)
            assert actual == expected, f"AOF reload digest mismatch on {k}: {actual} != {expected}"
        verify.close()

        print(
            f"PASS: gemini-graph soak ({duration:.0f}s, 4 workers, {sum(ops_count)} ops, "
            f"{len(pre_digests)} keys verified across AOF restart, 0 errors)"
        )
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
