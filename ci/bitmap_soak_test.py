#!/usr/bin/env python3
"""
Concurrent soak, large-data, replication & persistence stress test for gemini-bitmap
on Redis 7 and Valkey 9 (supports RESP3 and RESP2).

Exercises sustained multi-threaded churn across the full RB.* command surface:
  - Point/batch writes: RB.ADD / RB.REM / RB.SET / RB.FLIP (32-bit + 64-bit + UINT64_MAX)
  - Range writes: RB.SETRANGE / RB.CLEARRANGE / RB.FLIPRANGE
  - Queries & order stats: RB.GET / RB.MGET / RB.CARD / RB.MIN / RB.MAX /
    RB.RANK / RB.SELECT / RB.NEXT / RB.PREV / RB.RANGE / RB.SCAN
  - Set analytics & materialized ops: RB.OPCARD / RB.INTERSECTS / RB.SUBSET /
    RB.JACCARD / RB.OP (AND|OR|XOR|DIFF|ANDOR|NOT)
  - Admin & wire interop: RB.OPTIMIZE / RB.STAT / RB.EXPORT / RB.IMPORT / COPY
  - Large multi-bitset (> 96 KB) keys exercising multi-chunk (> 64 KB) AOF rewrite
  - Master-Replica replication consistency (canonical DEBUG DIGEST match)
  - Final RDB restart & AOF-only restart recovery verification

Usage:
  SOAK_DURATION_SEC=30 python3 ci/bitmap_soak_test.py ./build/gemini_bitmap.so
  RESP_PROTOCOL=2 SOAK_DURATION_SEC=30 python3 ci/bitmap_soak_test.py ./build/gemini_bitmap.so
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


UINT64_MAX = (1 << 64) - 1


def find_free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class RespClient:
    def __init__(self, host, port, proto=3):
        self.sock = socket.create_connection((host, port), timeout=15)
        self.buf = bytearray()
        if proto == 3:
            try:
                hello = self.cmd("HELLO", "3")
                if hello["proto"] != 3:
                    raise RuntimeError(f"Expected RESP3, got {hello!r}")
            except Exception:
                self.close()
                raise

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

    def _read_reply(self, raw_bytes=False):
        line = self._read_line()
        prefix = line[:1]
        payload = line[1:]
        if prefix == b"+":
            return payload.decode("utf-8", errors="replace")
        if prefix == b"-":
            raise RuntimeError(f"Redis error: {payload.decode('utf-8', errors='replace')}")
        if prefix == b":":
            return int(payload)
        if prefix in (b"$", b"="):
            n = int(payload)
            if n < 0:
                return None
            data = self._read_exact(n)
            self._read_exact(2)
            if raw_bytes:
                return data
            s = data.decode("utf-8", errors="replace")
            if prefix == b"=" and len(s) >= 4 and s[3] == ":":
                return s[4:]
            return s
        if prefix == b"_":
            return None
        if prefix == b"#":
            return payload == b"t"
        if prefix == b",":
            return float(payload)
        if prefix in (b"*", b"~"):
            n = int(payload)
            if n < 0:
                return None
            return [self._read_reply(raw_bytes=raw_bytes) for _ in range(n)]
        if prefix == b"%":
            n = int(payload)
            out = {}
            for _ in range(n):
                k = self._read_reply()
                v = self._read_reply()
                out[k] = v
            return out
        raise RuntimeError(f"Unsupported RESP prefix: {prefix!r} ({line!r})")

    def cmd(self, *args, raw_bytes=False):
        out = bytearray(f"*{len(args)}\r\n".encode())
        for a in args:
            if isinstance(a, bytes):
                b = a
            elif isinstance(a, str):
                b = a.encode("utf-8")
            else:
                b = str(a).encode("utf-8")
            out.extend(f"${len(b)}\r\n".encode())
            out.extend(b)
            out.extend(b"\r\n")
        self.sock.sendall(out)
        return self._read_reply(raw_bytes=raw_bytes)


def start_server(port, workdir, module_path, extra_args=None):
    cmd = [
        "redis-server",
        "--port", str(port),
        "--dir", workdir,
        "--dbfilename", "dump.rdb",
        "--loadmodule", module_path,
        "--loglevel", "warning",
        "--save", "",
        "--enable-debug-command", "yes",
    ]
    if extra_args:
        cmd.extend(extra_args)
    log_path = os.path.join(workdir, f"server_{port}.log")
    log_f = open(log_path, "wb")
    proc = subprocess.Popen(cmd, stdout=log_f, stderr=subprocess.STDOUT)
    for _ in range(200):
        time.sleep(0.05)
        c = None
        try:
            c = RespClient("127.0.0.1", port, proto=2)
            if c.cmd("PING") == "PONG":
                c.close()
                return proc, log_f
            c.close()
        except OSError:
            if c is not None:
                c.close()
        except RuntimeError as exc:
            if c is not None:
                c.close()
            if "LOADING" not in str(exc):
                raise
    proc.kill()
    log_f.close()
    raise RuntimeError(f"redis-server failed to start on port {port} (see {log_path})")


def stop_server(proc, port, log_f):
    try:
        c = RespClient("127.0.0.1", port, proto=2)
        c.cmd("SHUTDOWN", "NOSAVE")
        c.close()
    except Exception:
        pass
    try:
        proc.wait(timeout=3)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
    log_f.close()


def parse_info_int(info_text, key):
    prefix = key + ":"
    for line in info_text.splitlines():
        if line.startswith(prefix):
            return int(line.split(":", 1)[1].strip())
    return 0


def pick_offset(rng):
    mode = rng.randrange(6)
    if mode < 2:
        return rng.randrange(0, 131072)
    if mode == 2:
        return rng.randrange(0, 8) * 65536 + rng.randrange(0, 500)
    if mode == 3:
        return (1 << 32) + rng.randrange(0, 70000)
    if mode == 4:
        return (rng.randrange(1, 50) << 32) + rng.randrange(0, 2000)
    return UINT64_MAX - rng.randrange(0, 32)


def run_worker(tid, port, proto, workload, errors, stop_event):
    cli = None
    try:
        cli = RespClient("127.0.0.1", port, proto=proto)
        workload(tid, cli)
    except Exception as exc:
        errors.append(f"worker-{tid}: {exc!r}")
        stop_event.set()
    finally:
        if cli is not None:
            cli.close()


def check_workers(errors, op_counts):
    if errors:
        raise RuntimeError("Soak errors:\n" + "\n".join(errors))
    if not op_counts or not all(op_counts):
        raise RuntimeError(f"Missing Bitmap worker activity: {op_counts}")


def start_maintenance(admin, command, *, final_snapshot=False):
    # A size-triggered rewrite can start between the last idle INFO and
    # BGREWRITEAOF (especially while SAVE and digest checks are running).
    # Reserve only the handoff to the explicit child, not the workload.
    setting = "auto-aof-rewrite-percentage"
    config = admin.cmd("CONFIG", "GET", setting)
    previous = config[setting] if isinstance(config, dict) else config[1]
    admin.cmd("CONFIG", "SET", setting, 0)
    wait_persistence(admin, "rdb", 15)
    wait_persistence(admin, "aof", 15)
    if final_snapshot:
        admin.cmd("SAVE")
    admin.cmd(command)
    # On failure the test tears down the instance, including a timed-out socket.
    admin.cmd("CONFIG", "SET", setting, previous)


def main():
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <path/to/gemini_bitmap.so>", file=sys.stderr)
        sys.exit(2)

    module_path = os.path.abspath(sys.argv[1])
    duration = int(os.environ.get("SOAK_DURATION_SEC", "20"))
    proto = int(os.environ.get("RESP_PROTOCOL", "3"))
    num_workers = int(os.environ.get("SOAK_WORKERS", "4"))

    tmpdir = tempfile.mkdtemp(prefix="gemini_bitmap_soak_")
    master_dir = os.path.join(tmpdir, "master")
    replica_dir = os.path.join(tmpdir, "replica")
    os.makedirs(master_dir, exist_ok=True)
    os.makedirs(replica_dir, exist_ok=True)

    master_port = find_free_port()
    replica_port = find_free_port()
    master_proc = replica_proc = None
    master_log = replica_log = None

    try:
        master_proc, master_log = start_server(
            master_port, master_dir, module_path,
            extra_args=["--repl-diskless-sync-delay", "0"],
        )
        replica_proc, replica_log = start_server(
            replica_port,
            replica_dir,
            module_path,
            extra_args=["--replicaof", "127.0.0.1", str(master_port)],
        )

        admin = RespClient("127.0.0.1", master_port, proto=proto)
        rep = RespClient("127.0.0.1", replica_port, proto=proto)

        # Wait for initial replication link
        synced = False
        for _ in range(300):
            info = rep.cmd("INFO", "replication")
            if "master_link_status:up" in info:
                synced = True
                break
            time.sleep(0.05)
        assert synced, "Replica link did not come up within 15s"

        # Seed a large multi-bitset key (> 96 KB) to exercise multi-chunk (> 64 KB) AOF rewrite
        for c_idx in range(12):
            base = c_idx * 65536
            for b in range(0, 4100, 1025):
                vals = [base + j * 2 for j in range(b, min(b + 1025, 4100))]
                admin.cmd("RB.ADD", "soak:large_bitset", *vals)
        assert admin.cmd("RB.CARD", "soak:large_bitset") == 49200

        # Seed initial working keys
        key_pool = [f"soak:bm:{i}" for i in range(32)]
        for i, k in enumerate(key_pool):
            admin.cmd("RB.SETRANGE", k, i * 100, i * 100 + 2000)
            admin.cmd("RB.ADD", k, (i + 1) << 32, UINT64_MAX - i)

        mem_start = parse_info_int(admin.cmd("INFO", "memory"), "used_memory")

        stop_event = threading.Event()
        errors = []
        op_counts = [0] * num_workers

        def workload(tid, cli):
            rng = random.Random(0xB17A0000 + tid)
            while not stop_event.is_set():
                k1 = key_pool[rng.randrange(len(key_pool))]
                k2 = key_pool[rng.randrange(len(key_pool))]
                k3 = key_pool[rng.randrange(len(key_pool))]
                op = rng.randrange(16)

                if op < 3:
                    offs = [pick_offset(rng) for _ in range(rng.randint(1, 8))]
                    cli.cmd("RB.ADD", k1, *offs)
                elif op == 3:
                    offs = [pick_offset(rng) for _ in range(rng.randint(1, 6))]
                    cli.cmd("RB.REM", k1, *offs)
                elif op == 4:
                    cli.cmd("RB.SET", k1, pick_offset(rng), rng.randrange(2),
                            pick_offset(rng), rng.randrange(2))
                elif op == 5:
                    cli.cmd("RB.FLIP", k1, pick_offset(rng), pick_offset(rng))
                elif op == 6:
                    s = pick_offset(rng)
                    e = min(UINT64_MAX, s + rng.randrange(1, 2000))
                    cli.cmd("RB.SETRANGE", k1, s, e)
                elif op == 7:
                    s = pick_offset(rng)
                    e = min(UINT64_MAX, s + rng.randrange(1, 2000))
                    cli.cmd("RB.CLEARRANGE", k1, s, e)
                elif op == 8:
                    s = pick_offset(rng)
                    e = min(UINT64_MAX, s + rng.randrange(1, 1000))
                    cli.cmd("RB.FLIPRANGE", k1, s, e)
                elif op == 9:
                    cli.cmd("RB.GET", k1, pick_offset(rng))
                    cli.cmd("RB.MGET", k1, pick_offset(rng), pick_offset(rng))
                    cli.cmd("RB.CARD", k1)
                    cli.cmd("RB.MIN", k1)
                    cli.cmd("RB.MAX", k1)
                elif op == 10:
                    cli.cmd("RB.RANK", k1, pick_offset(rng))
                    cli.cmd("RB.SELECT", k1, rng.randrange(0, 500))
                    cli.cmd("RB.NEXT", k1, pick_offset(rng))
                    cli.cmd("RB.PREV", k1, pick_offset(rng))
                elif op == 11:
                    cli.cmd("RB.RANGE", k1, 0, UINT64_MAX, "LIMIT", rng.randrange(0, 50), 20)
                    cli.cmd("RB.RANGE", k1, 0, UINT64_MAX, "LIMIT", 0, 20, "REV")
                    cli.cmd("RB.SCAN", k1, 0, "COUNT", 25)
                elif op == 12:
                    op_name = rng.choice(["AND", "OR", "XOR", "DIFF", "ANDOR"])
                    cli.cmd("RB.OPCARD", op_name, k1, k2, k3)
                    cli.cmd("RB.INTERSECTS", k1, k2)
                    cli.cmd("RB.SUBSET", k1, k2)
                    cli.cmd("RB.JACCARD", k1, k2)
                elif op == 13:
                    dst = f"soak:dst:{tid}"
                    op_name = rng.choice(["AND", "OR", "XOR", "DIFF", "ANDOR"])
                    cli.cmd("RB.OP", op_name, dst, k1, k2)
                    cli.cmd("RB.OP", "NOT", dst, k1, "MIN", 0, "MAX", 5000)
                elif op == 14:
                    cli.cmd("RB.OPTIMIZE", k1)
                    cli.cmd("RB.STAT", k1)
                    cli.cmd("COPY", k1, f"soak:copy:{tid}", "REPLACE")
                else:
                    raw = cli.cmd("RB.EXPORT", k1, raw_bytes=True)
                    if raw is not None:
                        cli.cmd("RB.IMPORT", f"soak:imp:{tid}", raw)

                op_counts[tid] += 1

        threads = [
            threading.Thread(target=run_worker, args=(i, master_port, proto, workload, errors, stop_event), daemon=True)
            for i in range(num_workers)
        ]
        for t in threads:
            t.start()

        # Periodic background BGSAVE & multi-chunk BGREWRITEAOF during soak
        admin.cmd("CONFIG", "SET", "aof-use-rdb-preamble", "no")
        admin.cmd("CONFIG", "SET", "appendonly", "yes")
        t0 = time.time()
        bg_cycles = 0
        while time.time() - t0 < duration and not stop_event.is_set():
            time.sleep(max(1.0, min(4.0, duration / 4.0)))
            if stop_event.is_set():
                break
            try:
                start_maintenance(admin, "BGSAVE" if bg_cycles % 2 == 0 else "BGREWRITEAOF")
                bg_cycles += 1
            except Exception as exc:
                errors.append(f"bg-maint: {exc}")
                stop_event.set()
                break

        stop_event.set()
        for t in threads:
            t.join(timeout=10)
            assert not t.is_alive(), f"Stuck worker: {t.name}"

        check_workers(errors, op_counts)

        # Wait for replica sync and compare canonical DEBUG DIGEST (even after local RB.OPTIMIZE!)
        wait_persistence(admin, "rdb", 15)
        wait_persistence(admin, "aof", 15)
        for k in key_pool[:8]:
            admin.cmd("RB.OPTIMIZE", k)
        # The workload used other connections and OPTIMIZE may not replicate.
        # Force an ordered barrier and remove it before comparing DB digests.
        assert admin.cmd("SET", "soak:fence", "1") == "OK"
        assert admin.cmd("DEL", "soak:fence") == 1
        assert admin.cmd("WAIT", "1", "5000") == 1, rep.cmd("INFO", "replication")

        master_digest = admin.cmd("DEBUG", "DIGEST")
        replica_digest = rep.cmd("DEBUG", "DIGEST")
        if master_digest != replica_digest:
            raise RuntimeError(f"Master/Replica digest mismatch: {master_digest} != {replica_digest}")

        mem_end = parse_info_int(admin.cmd("INFO", "memory"), "used_memory")

        # Final RDB save & AOF rewrite for restart verification
        start_maintenance(admin, "BGREWRITEAOF", final_snapshot=True)
        wait_persistence(admin, "aof", 15)

        admin.close()
        rep.close()
        stop_server(replica_proc, replica_port, replica_log)
        replica_proc = None
        stop_server(master_proc, master_port, master_log)
        master_proc = None

        # 1) Verify RDB restart recovery
        rdb_port = find_free_port()
        rdb_proc, rdb_log = start_server(rdb_port, master_dir, module_path, extra_args=["--appendonly", "no"])
        try:
            c = RespClient("127.0.0.1", rdb_port, proto=proto)
            rdb_digest = c.cmd("DEBUG", "DIGEST")
            assert c.cmd("RB.CARD", "soak:large_bitset") == 49200
            c.close()
            if rdb_digest != master_digest:
                raise RuntimeError(f"RDB restart digest mismatch: {rdb_digest} != {master_digest}")
        finally:
            stop_server(rdb_proc, rdb_port, rdb_log)

        # 2) Verify AOF-only multi-chunk restart recovery
        rdb_file = os.path.join(master_dir, "dump.rdb")
        if os.path.exists(rdb_file):
            os.remove(rdb_file)
        aof_port = find_free_port()
        aof_proc, aof_log = start_server(aof_port, master_dir, module_path, extra_args=["--appendonly", "yes"])
        try:
            c = RespClient("127.0.0.1", aof_port, proto=proto)
            aof_digest = c.cmd("DEBUG", "DIGEST")
            assert c.cmd("RB.CARD", "soak:large_bitset") == 49200
            c.close()
            if aof_digest != master_digest:
                raise RuntimeError(f"AOF restart digest mismatch: {aof_digest} != {master_digest}")
        finally:
            stop_server(aof_proc, aof_port, aof_log)

        total_ops = sum(op_counts)
        print(
            f"=== gemini-bitmap SOAK PASS (RESP{proto}, {duration}s, {num_workers} workers): "
            f"{total_ops} ops, {bg_cycles} bg cycles, mem {mem_start//1024}KB -> {mem_end//1024}KB, "
            f"master==replica==RDB==AOF digest {master_digest[:12]}... ==="
        )
    finally:
        if replica_proc is not None:
            stop_server(replica_proc, replica_port, replica_log)
        if master_proc is not None:
            stop_server(master_proc, master_port, master_log)
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    main()
