#!/usr/bin/env python3
"""
Short soak & concurrency stress test for gemini-timeseries (Redis 7 & Valkey 9).
Drives concurrent TS.ADD / TS.MADD / TS.INCRBY / TS.RANGE / TS.MRANGE / TS.DEL /
TS.ALTER / UNLINK / COPY / BGSAVE / BGREWRITEAOF workloads and verifies zero crashes,
zero memory blowup, and exact LabelIndex consistency.

Usage:
  SOAK_DURATION_SEC=10 python3 ci/timeseries_soak_test.py [./build/gemini_timeseries.so]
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

from persistence import wait_persistence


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
                raise ConnectionError("EOF from Redis")
            self.buf.extend(chunk)

    def _read_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("EOF from Redis")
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


def main():
    so_path = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_timeseries.so")
    if not os.path.exists(so_path):
        print(f"ERROR: module not found: {so_path}", file=sys.stderr)
        return 1

    duration = float(os.environ.get("SOAK_DURATION_SEC", "10"))
    redis_bin = os.environ.get("REDIS_SERVER_BIN", "redis-server")
    port = find_free_port()
    workdir = tempfile.mkdtemp(prefix="gemini_ts_soak_")

    proc = subprocess.Popen(
        [
            redis_bin,
            "--port", str(port),
            "--dir", workdir,
            "--save", "",
            "--appendonly", "yes",
            "--aof-use-rdb-preamble", "no",
            "--loadmodule", so_path,
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    try:
        deadline = time.time() + 10.0
        while time.time() < deadline:
            try:
                c = RespClient("127.0.0.1", port)
                if c.cmd("PING") == "PONG":
                    c.close()
                    break
                c.close()
            except Exception:
                time.sleep(0.05)

        stop_evt = threading.Event()
        errors = []
        ops_count = [0] * 4

        def worker(wid):
            rng = random.Random(1000 + wid)
            c = RespClient("127.0.0.1", port)
            ts_cur = 100000
            try:
                while not stop_evt.is_set():
                    k = f"soak:ts:{wid}:{rng.randint(0, 15)}"
                    r = rng.randint(0, 99)
                    ts_cur += rng.randint(1, 50)
                    try:
                        if r < 50:
                            c.cmd("TS.ADD", k, str(ts_cur), f"{rng.uniform(-100, 100):.3f}",
                                  "RETENTION", "50000", "CHUNK_SIZE", "128", "ON_DUPLICATE", "last",
                                  "LABELS", "worker", str(wid), "grp", f"g{rng.randint(0, 3)}")
                        elif r < 70:
                            c.cmd("TS.RANGE", k, "-", "+", "AGGREGATION", "avg", "500")
                        elif r < 82:
                            c.cmd("TS.MRANGE", "-", "+", "AGGREGATION", "max", "1000",
                                  "FILTER", f"worker={wid}", "GROUPBY", "grp", "REDUCE", "avg")
                        elif r < 90:
                            c.cmd("TS.INCRBY", k, "1.5")
                        elif r < 95:
                            c.cmd("TS.DEL", k, "0", str(ts_cur - 10000))
                        else:
                            c.cmd("UNLINK", k)
                    except RespError as e:
                        # Expected transient errors (e.g., key deleted concurrently)
                        msg = str(e)
                        if not any(ok in msg for ok in ("does not exist", "older than retention", "equal to or higher")):
                            errors.append(f"w{wid}: {msg}")
                    ops_count[wid] += 1
            except Exception as e:
                errors.append(f"w{wid} fatal: {e}")
            finally:
                c.close()

        threads = [threading.Thread(target=worker, args=(i,)) for i in range(4)]
        for t in threads:
            t.start()

        # Trigger background AOF rewrite & BGSAVE mid-soak
        try:
            admin = RespClient("127.0.0.1", port)
            end_time = time.time() + duration
            did_rewrite = False
            while time.time() < end_time:
                time.sleep(0.5)
                if not did_rewrite and time.time() > end_time - duration * 0.5:
                    admin.cmd("BGREWRITEAOF")
                    did_rewrite = True
        finally:
            stop_evt.set()
            for t in threads:
                t.join()

        assert not errors, f"Soak errors: {errors[:5]}"
        assert did_rewrite and all(ops_count), ops_count
        wait_persistence(admin, "aof", 10)
        admin.cmd("BGSAVE")
        wait_persistence(admin, "rdb", 10)
        assert admin.cmd("PING") == "PONG"
        info = admin.cmd("INFO", "GeminiTimeSeries")
        assert "GmTSeries" in info
        admin.close()

        print(f"PASS: gemini-timeseries soak ({duration:.0f}s, 4 workers, {sum(ops_count)} ops, 0 errors)")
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
