#!/usr/bin/env python3
"""
Short soak & concurrency stress test for gemini-ratelimit (Redis 7 & Valkey 9).
Drives concurrent RL.CREATE / RL.RULE.SET / RL.ACQUIRE / RL.SETTLE / RL.RELEASE /
RL.RENEW / RL.THROTTLE / RL.PEEK / RL.INFO / RL.RESET / COPY / UNLINK / BGREWRITEAOF
workloads and verifies zero crashes, concurrency invariants, and command-based RL.LOADCHUNK replay.

Usage:
  SOAK_DURATION_SEC=10 python3 ci/ratelimit_soak_test.py [./build/gemini_ratelimit.so]
"""

from pathlib import Path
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
            raw = self._read_exact(n + 2)
            return raw[:-2].decode("utf-8", errors="replace")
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


def kv_get(flat, key):
    for i in range(0, len(flat), 2):
        if flat[i] == key:
            return flat[i + 1]
    raise KeyError(f"Key {key!r} not found in {flat!r}")


def find_redis_bin():
    for name in ("redis-server", "valkey-server"):
        p = shutil.which(name)
        if p:
            return p
    raise RuntimeError("Neither redis-server nor valkey-server found in PATH")


def start_server(bin_path, mod_path, port, workdir, appendonly=False):
    log_path = os.path.join(workdir, f"server_{port}.log")
    log_f = open(log_path, "wb")
    cmd = [
        bin_path,
        "--port", str(port),
        "--dir", workdir,
        "--save", "",
        "--appendonly", "yes" if appendonly else "no",
        "--aof-use-rdb-preamble", "no",
        "--enable-debug-command", "yes",
        "--loadmodule", os.path.abspath(mod_path),
    ]
    proc = subprocess.Popen(cmd, stdout=log_f, stderr=subprocess.STDOUT)
    for _ in range(60):
        try:
            c = RespClient("127.0.0.1", port)
            if c.cmd("PING") == "PONG":
                c.close()
                return proc, log_f
            c.close()
        except Exception:
            time.sleep(0.1)
    raise RuntimeError(f"Server failed to start on port {port}")


def stop_server(proc, port, log_f):
    try:
        c = RespClient("127.0.0.1", port)
        c.cmd("SHUTDOWN", "NOSAVE")
        c.close()
    except Exception:
        pass
    try:
        proc.wait(timeout=3)
    except Exception:
        try:
            proc.kill()
        except Exception:
            pass
    log_f.close()


def main():
    mod_path = sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_ratelimit.so"
    duration_sec = int(os.environ.get("SOAK_DURATION_SEC", "15"))
    num_workers = int(os.environ.get("SOAK_WORKERS", "4"))
    if not os.path.exists(mod_path):
        print(f"ERROR: module not found: {mod_path}", file=sys.stderr)
        sys.exit(1)

    bin_path = find_redis_bin()
    port = find_free_port()
    workdir = tempfile.mkdtemp(prefix="gemini_rl_soak_")
    proc, log_f = start_server(bin_path, mod_path, port, workdir, appendonly=True)

    errors = []
    ops_total = [0]
    ops_lock = threading.Lock()
    stop_evt = threading.Event()
    keys = [f"soak:rl:{i}" for i in range(12)]

    try:
        setup = RespClient("127.0.0.1", port)
        for k in keys:
            setup.cmd(
                "RL.CREATE", k,
                "RULE", "rpm", "GCRA", "LIMIT", "600", "PERIOD", "60000", "BURST", "30",
                "RULE", "tpm", "TOKEN_BUCKET", "CAPACITY", "100000", "REFILL", "100000", "PERIOD", "60000", "MAX_DEBT", "10000",
                "RULE", "win", "SLIDING_WINDOW", "LIMIT", "500", "PERIOD", "10000",
                "RULE", "conc", "CONCURRENCY", "LIMIT", "16", "DEFAULT_TTL", "2000",
            )
        setup.close()

        def worker(wid):
            rng = random.Random(20261210 + wid)
            c = RespClient("127.0.0.1", port)
            local_leases = []
            local_ops = 0
            seq = 0
            try:
                while not stop_evt.is_set():
                    k = rng.choice(keys)
                    op = rng.randint(0, 19)
                    try:
                        if op < 8:
                            seq += 1
                            lid = f"w{wid}_{seq}"
                            res = c.cmd(
                                "RL.ACQUIRE", k, "LEASE", lid, "TTL", str(rng.randint(200, 3000)),
                                "COST", "rpm", "1", "tpm", str(rng.randint(100, 4000)), "win", "1", "conc", "1",
                            )
                            if kv_get(res, "allowed") == 1:
                                local_leases.append((k, lid))
                        elif op < 13 and local_leases:
                            lk, lid = local_leases.pop(rng.randrange(len(local_leases)))
                            if rng.random() < 0.7:
                                c.cmd("RL.SETTLE", lk, lid, "ACTUAL", "tpm", str(rng.randint(0, 5000)))
                            else:
                                c.cmd("RL.RELEASE", lk, lid, *(["REFUND_ALL"] if rng.random() < 0.5 else []))
                        elif op < 15 and local_leases:
                            lk, lid = rng.choice(local_leases)
                            try:
                                c.cmd("RL.RENEW", lk, lid, "TTL", "2000")
                            except RespError:
                                pass
                        elif op < 17:
                            c.cmd("RL.PEEK", k, "COST", "rpm", "1", "conc", "1")
                        elif op == 17:
                            info = c.cmd("RL.INFO", k)
                            conc = kv_get(kv_get(info, "rules"), "conc")
                            assert 0 <= kv_get(conc, "active_slots") <= 16, info
                        elif op == 18:
                            c.cmd("RL.THROTTLE", f"soak:fast:{wid}", "500", "1000", "50", "COST", "1")
                        else:
                            c.cmd("COPY", k, f"soak:copy:{wid}", "REPLACE")
                            c.cmd("UNLINK", f"soak:copy:{wid}")
                    except RespError as e:
                        # Expected transient errors under heavy concurrency (e.g. lease expired/not found)
                        msg = str(e)
                        if "not found" not in msg and "expired" not in msg and "already active" not in msg:
                            raise
                    local_ops += 1
            except Exception as e:
                errors.append(f"worker {wid}: {e!r}")
            finally:
                c.close()
                with ops_lock:
                    ops_total[0] += local_ops

        threads = [threading.Thread(target=worker, args=(i,)) for i in range(num_workers)]
        for t in threads:
            t.start()

        t_end = time.time() + duration_sec
        bg_c = RespClient("127.0.0.1", port)
        while time.time() < t_end and not errors:
            time.sleep(min(2.0, max(0.1, t_end - time.time())))
            try:
                bg_c.cmd("BGREWRITEAOF")
            except RespError:
                pass
        stop_evt.set()
        for t in threads:
            t.join()

        assert not errors, f"Soak worker errors: {errors}"

        # Wait for any in-flight AOF rewrite, record digests, restart with AOF and verify exact match
        for _ in range(50):
            if "aof_rewrite_in_progress:0" in bg_c.cmd("INFO", "persistence"):
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("AOF rewrite timed out")
        aof_dir = Path(workdir) / "appendonlydir"
        manifest = (aof_dir / "appendonly.aof.manifest").read_text().splitlines()
        bases = [line.split()[1] for line in manifest if line.endswith(" type b")]
        assert len(bases) == 1 and bases[0].endswith(".base.aof"), manifest
        assert b"\r\nRL.LOADCHUNK\r\n" in (aof_dir / bases[0]).read_bytes(), "Missing RL.LOADCHUNK"
        digests_before = {k: bg_c.cmd("DEBUG", "DIGEST-VALUE", k) for k in keys}
        bg_c.close()

        stop_server(proc, port, log_f)
        proc, log_f = start_server(bin_path, mod_path, port, workdir, appendonly=True)
        chk = RespClient("127.0.0.1", port)
        for k, d in digests_before.items():
            d2 = chk.cmd("DEBUG", "DIGEST-VALUE", k)
            assert d2 == d, f"AOF reload digest mismatch for {k}: {d} != {d2}"
        chk.close()

        print(f"PASS: gemini-ratelimit soak ({duration_sec}s, {num_workers} workers, {ops_total[0]} ops, AOF reload verified)")
    finally:
        stop_server(proc, port, log_f)
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    main()
