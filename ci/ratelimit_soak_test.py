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
import sys
import tempfile
import threading
import time

from persistence import rewrite_aof, wait_persistence
from soak_server import SoakServer
from soak_resp import read_bulk, renew_lease, resp_length, split_header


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
        prefix, payload = split_header(line)
        if prefix == b"+":
            return payload.decode("utf-8", errors="replace")
        if prefix == b"-":
            raise RespError(payload.decode("utf-8", errors="replace"))
        if prefix == b":":
            return int(payload)
        if prefix in (b"$", b"="):
            return read_bulk(prefix, payload, self._read_exact)
        if prefix == b"*":
            n = resp_length(prefix, payload)
            if n < 0:
                return None
            return [self._read_reply() for _ in range(n)]
        if prefix == b"%":
            n = resp_length(prefix, payload)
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


def check_settlement(command, reply, expires_at):
    if not isinstance(reply, list) or len(reply) != 6:
        raise AssertionError(f"Invalid {command} reply: {reply!r}")
    settled, status = kv_get(reply, "settled"), kv_get(reply, "status")
    if settled == 1 and status == "settled":
        return True
    if settled == 0 and status in ("expired", "not_found") and time.time_ns() // 1_000_000 >= expires_at:
        return False
    raise AssertionError(f"Unexpected {command} result: {reply!r}, expires={expires_at}")


def find_redis_bin():
    for env_key in ("VALKEY_SERVER_BIN", "REDIS_SERVER_BIN", "REDIS_SERVER"):
        if os.environ.get(env_key):
            return os.environ[env_key]
    p = shutil.which("valkey-server")
    if p:
        return p
    raise RuntimeError("valkey-server not found in PATH")


def start_server(bin_path, mod_path, port, workdir, appendonly=False):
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
    return SoakServer(cmd, port, workdir, RespClient, 6, shutdown=True, stop_timeout=3)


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
    server = None

    errors = []
    ops_total = [0]
    successes = [{op: 0 for op in ("RL.RENEW", "RL.SETTLE", "RL.RELEASE")} for _ in range(num_workers)]
    ops_lock = threading.Lock()
    stop_evt = threading.Event()
    keys = [f"soak:rl:{i}" for i in range(12)]

    try:
        server = start_server(bin_path, mod_path, port, workdir, appendonly=True)
        setup = server.client
        for k in keys:
            setup.cmd(
                "RL.CREATE", k,
                "RULE", "rpm", "GCRA", "LIMIT", "600", "PERIOD", "60000", "BURST", "30",
                "RULE", "tpm", "TOKEN_BUCKET", "CAPACITY", "100000", "REFILL", "100000", "PERIOD", "60000", "MAX_DEBT", "10000",
                "RULE", "win", "SLIDING_WINDOW", "LIMIT", "500", "PERIOD", "10000",
                "RULE", "conc", "CONCURRENCY", "LIMIT", "16", "DEFAULT_TTL", "2000",
            )

        def worker(wid):
            rng = random.Random(20261210 + wid)
            c = None
            local_leases = []
            local_ops = 0
            seq = 0
            try:
                c = server.connect()
                while not stop_evt.is_set():
                    k = rng.choice(keys)
                    op = rng.randint(0, 19)
                    renewing_until = None
                    try:
                        if op < 8:
                            seq += 1
                            lid = f"w{wid}_{seq}"
                            ttl = rng.randint(200, 3000)
                            issued = time.time_ns() // 1000000
                            res = c.cmd(
                                "RL.ACQUIRE", k, "LEASE", lid, "TTL", str(ttl),
                                "COST", "rpm", "1", "tpm", str(rng.randint(100, 4000)), "win", "1", "conc", "1",
                            )
                            if kv_get(res, "allowed") == 1:
                                assert kv_get(res, "lease_id") == lid, res
                                local_leases.append((k, lid, issued + ttl))
                        elif op < 13 and local_leases:
                            lk, lid, expires_at = local_leases.pop(rng.randrange(len(local_leases)))
                            if rng.random() < 0.7:
                                op_name = "RL.SETTLE"
                                reply = c.cmd(op_name, lk, lid, "ACTUAL", "tpm", str(rng.randint(0, 5000)))
                            else:
                                op_name = "RL.RELEASE"
                                reply = c.cmd(op_name, lk, lid, *(["REFUND_ALL"] if rng.random() < 0.5 else []))
                            if not check_settlement(op_name, reply, expires_at):
                                continue
                            successes[wid][op_name] += 1
                        elif op < 15 and local_leases:
                            idx = rng.randrange(len(local_leases))
                            lk, lid, renewing_until = local_leases[idx]
                            expires = renew_lease(c, "RL.RENEW", lk, lid, ttl_ms=2000)
                            local_leases[idx] = (lk, lid, expires)
                            successes[wid]["RL.RENEW"] += 1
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
                        # An allowed lease cannot disappear before even the earliest possible expiry.
                        if (renewing_until is None or time.time_ns() // 1_000_000 < renewing_until or
                                str(e) not in ("ERR lease id not found", "ERR lease already expired")):
                            raise
                        continue
                    local_ops += 1
            except Exception as e:
                errors.append(f"worker {wid}: {e!r}")
            finally:
                if c is not None:
                    c.close()
                with ops_lock:
                    ops_total[0] += local_ops

        threads = [threading.Thread(target=worker, args=(i,)) for i in range(num_workers)]
        for t in threads:
            t.start()

        try:
            t_end = time.time() + duration_sec
            bg_c = server.client
            while time.time() < t_end and not errors:
                time.sleep(min(2.0, max(0.1, t_end - time.time())))
                rewrite_aof(bg_c, 5)
        finally:
            stop_evt.set()
            for t in threads:
                t.join()

        assert not errors, f"Soak worker errors: {errors}"

        # Wait for any in-flight AOF rewrite, record digests, restart with AOF and verify exact match
        assert ops_total[0] > 0
        for command in ("RL.RENEW", "RL.SETTLE", "RL.RELEASE"):
            assert any(count[command] for count in successes), f"No successful {command}: {successes}"
        wait_persistence(bg_c, "aof", 5)
        aof_dir = Path(workdir) / "appendonlydir"
        manifest = (aof_dir / "appendonly.aof.manifest").read_text().splitlines()
        bases = [line.split()[1] for line in manifest if line.endswith(" type b")]
        assert len(bases) == 1 and bases[0].endswith(".base.aof"), manifest
        assert b"\r\nRL.LOADCHUNK\r\n" in (aof_dir / bases[0]).read_bytes(), "Missing RL.LOADCHUNK"
        digests_before = {k: bg_c.cmd("DEBUG", "DIGEST-VALUE", k) for k in keys}

        server.stop()
        server = start_server(bin_path, mod_path, port, workdir, appendonly=True)
        chk = server.client
        for k, d in digests_before.items():
            d2 = chk.cmd("DEBUG", "DIGEST-VALUE", k)
            assert d2 == d, f"AOF reload digest mismatch for {k}: {d} != {d2}"
        server.stop()

        print(f"PASS: gemini-ratelimit soak ({duration_sec}s, {num_workers} workers, {ops_total[0]} ops, AOF reload verified)")
    finally:
        if server is not None and server.client is not None:
            server.abort()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    main()
