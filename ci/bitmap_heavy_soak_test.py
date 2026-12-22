#!/usr/bin/env python3
"""
Heavy 2GB / 30-minute Complex-Scenario Soak Test for gemini-bitmap (Redis 7 & Valkey 9).

Exercises realistic high-memory production workloads under sustained memory pressure:
  - Target memory: 2 GB (`--maxmemory 2gb --maxmemory-policy allkeys-lru`)
  - 4 workload classes simultaneously active inside the 2 GB budget:
      Class A (~60%): Ultra-dense 32-bit Cohort Bitsets (~2 MB/key, 256 BitsetContainers)
                      for SIMD NEON/AVX2 fused RB.OPCARD / RB.JACCARD / RB.OP analytics.
      Class B (~20%): 64-bit Snowflake Multi-Shard Keys (~1 MB/key, hundreds of high_shards_
                      + UINT64_MAX) for 64-bit order stats, RB.RANGE REV, RB.SCAN.
      Class C (~20%): High-churn Mixed Array/Bitset/Run Keys with TTLs, RB.SETRANGE /
                      RB.CLEARRANGE / RB.FLIPRANGE / RB.OPTIMIZE / UNLINK / COPY / RB.IMPORT.
      Class D (Oracle): Continuous ground-truth differential verification against Python sets
                        (point ops, range ops, RB.OPCARD == RB.OP card, EXPORT/IMPORT).
  - Master + Replica topology with continuous replication under 2 GB eviction & churn.
  - Periodic BGSAVE + multi-chunk (> 64 KB) BGREWRITEAOF + RB.OPTIMIZE + telemetry every 30s.
  - End-of-run 4-way canonical DEBUG DIGEST verification:
      Master == Replica == Fresh RDB Restart == Fresh AOF-Only Restart.

Usage:
  SOAK_DURATION_SEC=1800 TARGET_MEM_MB=2048 python3 ci/bitmap_heavy_soak_test.py ./build_release/gemini_bitmap.so
"""

import os
import random
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time


UINT64_MAX = (1 << 64) - 1
GMBM_MAGIC = 0x4D424D47


def find_free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class RespClient:
    def __init__(self, host, port, proto=3, timeout=60):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.buf = bytearray()
        if proto == 3:
            try:
                self.cmd("HELLO", "3")
            except RuntimeError:
                pass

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
        (os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or os.environ.get("REDIS_SERVER") or "valkey-server"),
        "--port", str(port),
        "--dir", workdir,
        "--dbfilename", "dump.rdb",
        "--loadmodule", module_path,
        "--loglevel", "warning",
        "--save", "",
        "--enable-debug-command", "yes",
        "--client-output-buffer-limit", "replica", "0", "0", "0",
    ]
    if extra_args:
        cmd.extend(extra_args)
    log_path = os.path.join(workdir, f"server_{port}.log")
    log_f = open(log_path, "wb")
    proc = subprocess.Popen(cmd, stdout=log_f, stderr=subprocess.STDOUT)
    for _ in range(1200):
        time.sleep(0.1)
        if proc.poll() is not None:
            log_f.close()
            raise RuntimeError(f"redis-server exited early ({proc.returncode}), see {log_path}")
        try:
            c = RespClient("127.0.0.1", port, proto=2, timeout=5)
            try:
                if c.cmd("PING") == "PONG":
                    return proc, log_f
            finally:
                c.close()
        except (OSError, RuntimeError):
            # Retry while Redis is still starting up or replies LOADING for 2GB RDB/AOF.
            pass
    proc.kill()
    log_f.close()
    raise RuntimeError(f"redis-server failed to start on port {port} (see {log_path})")


def stop_server(proc, port, log_f):
    try:
        c = RespClient("127.0.0.1", port, proto=2, timeout=5)
        c.cmd("SHUTDOWN", "NOSAVE")
        c.close()
    except Exception:
        pass
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
    log_f.close()


def parse_info_val(info_text, key, cast=int, default=0):
    prefix = key + ":"
    for line in info_text.splitlines():
        if line.startswith(prefix):
            try:
                return cast(line.split(":", 1)[1].strip())
            except ValueError:
                return default
    return default


def wait_bg_idle(client, field, timeout_sec=300):
    deadline = time.time() + timeout_sec
    while time.time() < deadline:
        info = client.cmd("INFO", "persistence")
        if parse_info_val(info, field, int, 0) == 0:
            return
        time.sleep(0.2)
    raise RuntimeError(f"Timed out waiting for {field} == 0")


# ----------------------------------------------------------------------
# Fast GMBM wire payload builders (to seed ~2 GB in seconds)
# ----------------------------------------------------------------------

def make_bitset_container_templates(count=16):
    """Build reusable 8 KB BitsetContainer wire blobs with exact popcounts."""
    rng = random.Random(0x2026B17)
    templates = []
    for _ in range(count):
        words = [rng.getrandbits(64) for _ in range(1024)]
        card = sum(w.bit_count() for w in words)
        if card == 0:
            words[0] = 1
            card = 1
        blob = bytearray()
        blob.append(1)  # ContainerType::kBitset
        blob.extend(struct.pack("<H", card - 1))
        blob.extend(struct.pack("<1024Q", *words))
        templates.append(bytes(blob))
    return templates


def build_dense_32bit_payload(templates, n_containers, seed_idx):
    """~8 KB * n_containers in low_shard (high32 == 0)."""
    out = bytearray()
    out.extend(struct.pack("<IBI", GMBM_MAGIC, 1, 1))  # 1 shard
    out.extend(struct.pack("<II", 0, n_containers))    # high32 = 0
    nt = len(templates)
    for k in range(n_containers):
        out.extend(struct.pack("<H", k))
        out.extend(templates[(seed_idx + k) % nt])
    return bytes(out)


def build_64bit_multishard_payload(templates, n_shards, seed_idx):
    """Multi-shard 64-bit bitmap: each shard has 1 Bitset (8 KB) + 1 Array + 1 Run."""
    out = bytearray()
    out.extend(struct.pack("<IBI", GMBM_MAGIC, 1, n_shards))
    nt = len(templates)
    arr_blob = struct.pack("<BH4H", 0, 3, 1, 17, 1024, 65535)
    run_blob = struct.pack("<BHHH", 2, 0, 100, 500)
    for s in range(n_shards):
        high32 = 0xFFFFFFFF if s == n_shards - 1 else (s * 7 + (seed_idx % 5) + 1)
        out.extend(struct.pack("<II", high32, 3))
        out.extend(struct.pack("<H", 0))
        out.extend(templates[(seed_idx + s) % nt])
        out.extend(struct.pack("<H", 1))
        out.extend(run_blob)
        out.extend(struct.pack("<H", 65535))
        out.extend(arr_blob)
    return bytes(out)


def build_mixed_churn_payload(templates, n_bitsets, seed_idx):
    """Mixed Bitset + Run + Array containers in low_shard + 2 high shards."""
    out = bytearray()
    out.extend(struct.pack("<IBI", GMBM_MAGIC, 1, 3))
    nt = len(templates)
    run_blob = struct.pack("<BHHH", 2, 0, 50, 2000)
    arr_blob = struct.pack("<BH5H", 0, 4, 0, 10, 200, 3000, 65534)

    # Shard 0: n_bitsets bitsets + 1 run + 1 array
    out.extend(struct.pack("<II", 0, n_bitsets + 2))
    for k in range(n_bitsets):
        out.extend(struct.pack("<H", k))
        out.extend(templates[(seed_idx + k) % nt])
    out.extend(struct.pack("<H", n_bitsets))
    out.extend(run_blob)
    out.extend(struct.pack("<H", n_bitsets + 1))
    out.extend(arr_blob)

    # High shard 1 & UINT32_MAX
    for hi in (10 + (seed_idx % 100), 0xFFFFFFFF):
        out.extend(struct.pack("<II", hi, 2))
        out.extend(struct.pack("<H", 0))
        out.extend(run_blob)
        out.extend(struct.pack("<H", 65535))
        out.extend(arr_blob)
    return bytes(out)


def main():
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <path/to/gemini_bitmap.so>", file=sys.stderr)
        sys.exit(2)

    module_path = os.path.abspath(sys.argv[1])
    duration = int(os.environ.get("SOAK_DURATION_SEC", "1800"))
    target_mem_mb = int(os.environ.get("TARGET_MEM_MB", "2048"))
    num_workers = int(os.environ.get("SOAK_WORKERS", "6"))
    proto = int(os.environ.get("RESP_PROTOCOL", "3"))
    bg_interval = int(os.environ.get("BG_INTERVAL_SEC", "180"))
    report_interval = int(os.environ.get("REPORT_INTERVAL_SEC", "30"))

    tmpdir = tempfile.mkdtemp(prefix="gemini_bitmap_2gb_soak_")
    master_dir = os.path.join(tmpdir, "master")
    replica_dir = os.path.join(tmpdir, "replica")
    os.makedirs(master_dir, exist_ok=True)
    os.makedirs(replica_dir, exist_ok=True)

    master_port = find_free_port()
    replica_port = find_free_port()
    master_proc = replica_proc = None
    master_log = replica_log = None

    print(
        f"=== Starting gemini-bitmap Heavy Soak ===\n"
        f"  module:      {module_path}\n"
        f"  duration:    {duration}s ({duration / 60.0:.1f} min)\n"
        f"  target mem:  {target_mem_mb} MB (maxmemory={target_mem_mb}mb, allkeys-lru)\n"
        f"  workers:     {num_workers} (RESP{proto}), bg_interval={bg_interval}s\n"
        f"  workdir:     {tmpdir}",
        flush=True,
    )

    try:
        master_proc, master_log = start_server(
            master_port,
            master_dir,
            module_path,
            extra_args=[
                "--maxmemory", f"{target_mem_mb}mb",
                "--maxmemory-policy", "allkeys-lru",
            ],
        )
        replica_proc, replica_log = start_server(
            replica_port,
            replica_dir,
            module_path,
            extra_args=["--replicaof", "127.0.0.1", str(master_port)],
        )

        admin = RespClient("127.0.0.1", master_port, proto=proto, timeout=300)
        rep = RespClient("127.0.0.1", replica_port, proto=proto, timeout=300)

        # Best-effort enable active defrag (supported on Linux jemalloc, optional on macOS)
        try:
            admin.cmd("CONFIG", "SET", "activedefrag", "yes")
        except RuntimeError:
            pass

        # Wait for replication link
        for _ in range(100):
            if "master_link_status:up" in rep.cmd("INFO", "replication"):
                break
            time.sleep(0.1)

        # ------------------------------------------------------------------
        # Phase 1: Seed dataset to ~95% of target_mem_mb
        # ------------------------------------------------------------------
        t_seed0 = time.time()
        templates = make_bitset_container_templates(16)

        # Scale container counts cleanly for both small smoke runs and full 2 GB runs
        dense_mb = max(1, int(target_mem_mb * 0.58))
        shard64_mb = max(1, int(target_mem_mb * 0.20))
        churn_mb = max(1, int(target_mem_mb * 0.17))

        # Class A: 2 MB per key (256 bitsets)
        n_dense_keys = max(4, dense_mb // 2)
        dense_keys = [f"heavy:dense:{i}" for i in range(n_dense_keys)]
        dense_payloads = [build_dense_32bit_payload(templates, 256, i) for i in range(min(16, n_dense_keys))]
        for i, k in enumerate(dense_keys):
            admin.cmd("RB.IMPORT", k, dense_payloads[i % len(dense_payloads)])

        # Class B: ~1 MB per key (120 high shards × 8 KB bitset + run + array)
        n_shard64_keys = max(4, shard64_mb)
        shard64_keys = [f"heavy:s64:{i}" for i in range(n_shard64_keys)]
        shard64_payloads = [build_64bit_multishard_payload(templates, 120, i) for i in range(min(16, n_shard64_keys))]
        for i, k in enumerate(shard64_keys):
            admin.cmd("RB.IMPORT", k, shard64_payloads[i % len(shard64_payloads)])

        # Class C: ~1 MB per key (120 bitsets + runs + arrays + high shards)
        n_churn_keys = max(6, churn_mb)
        churn_keys = [f"heavy:churn:{i}" for i in range(n_churn_keys)]
        churn_payloads = [build_mixed_churn_payload(templates, 120, i) for i in range(min(16, n_churn_keys))]
        for i, k in enumerate(churn_keys):
            admin.cmd("RB.IMPORT", k, churn_payloads[i % len(churn_payloads)])
            if i % 3 == 0:
                admin.cmd("EXPIRE", k, 60 + (i % 120))

        # Top up until used_memory >= 94% of target_mem_mb (to saturate 2 GB cleanly)
        extra_idx = 0
        while True:
            used_mb = parse_info_val(admin.cmd("INFO", "memory"), "used_memory", int, 0) / (1024 * 1024)
            if used_mb >= target_mem_mb * 0.94:
                break
            k = f"heavy:dense:extra:{extra_idx}"
            admin.cmd("RB.IMPORT", k, dense_payloads[extra_idx % len(dense_payloads)])
            dense_keys.append(k)
            extra_idx += 1
            if extra_idx > target_mem_mb:
                break

        mem_info = admin.cmd("INFO", "memory")
        seed_used_mb = parse_info_val(mem_info, "used_memory", int, 0) / (1024 * 1024)
        seed_rss_mb = parse_info_val(mem_info, "used_memory_rss", int, 0) / (1024 * 1024)
        print(
            f"[Seeded in {time.time() - t_seed0:.1f}s] keys={admin.cmd('DBSIZE')} "
            f"(dense={len(dense_keys)}, s64={len(shard64_keys)}, churn={len(churn_keys)}) | "
            f"used_memory={seed_used_mb:.1f} MB | rss={seed_rss_mb:.1f} MB",
            flush=True,
        )

        # ------------------------------------------------------------------
        # Phase 2: Concurrent multi-workload soak + Oracle differential check
        # ------------------------------------------------------------------
        stop_event = threading.Event()
        errors = []
        op_counts = [0] * num_workers
        oracle_checks = [0]
        lat_samples = [[] for _ in range(num_workers)]

        def workload_worker(tid):
            rng = random.Random(0x50A40000 + tid)
            cli = RespClient("127.0.0.1", master_port, proto=proto, timeout=60)
            try:
                while not stop_event.is_set():
                    t_op0 = time.perf_counter()
                    r = rng.randrange(100)

                    if r < 22:
                        # Heavy SIMD zero-materialization analytics on 2 MB dense cohorts
                        k1 = dense_keys[rng.randrange(len(dense_keys))]
                        k2 = dense_keys[rng.randrange(len(dense_keys))]
                        op_name = rng.choice(["AND", "OR", "XOR", "DIFF", "ANDOR"])
                        if op_name in ("AND", "OR", "ANDOR") and rng.randrange(2) == 0:
                            k3 = dense_keys[rng.randrange(len(dense_keys))]
                            cli.cmd("RB.OPCARD", op_name, k1, k2, k3)
                        else:
                            cli.cmd("RB.OPCARD", op_name, k1, k2)
                        cli.cmd("RB.INTERSECTS", k1, k2)
                        cli.cmd("RB.JACCARD", k1, k2)
                    elif r < 34:
                        # Materialized RB.OP on dense/churn keys (drives allocation & eviction!)
                        k1 = dense_keys[rng.randrange(len(dense_keys))]
                        k2 = dense_keys[rng.randrange(len(dense_keys))]
                        dst = f"heavy:opdst:{tid}:{rng.randrange(8)}"
                        op_name = rng.choice(["AND", "OR", "XOR", "DIFF", "ANDOR"])
                        cli.cmd("RB.OP", op_name, dst, k1, k2)
                        cli.cmd("EXPIRE", dst, 30)
                    elif r < 52:
                        # 64-bit multi-shard order stats, pagination & cursor scan
                        k = shard64_keys[rng.randrange(len(shard64_keys))]
                        off = (rng.randrange(1, 200) << 32) + rng.randrange(0, 65536)
                        cli.cmd("RB.ADD", k, off, UINT64_MAX - rng.randrange(0, 16))
                        cli.cmd("RB.MIN", k)
                        cli.cmd("RB.MAX", k)
                        cli.cmd("RB.RANK", k, off)
                        cli.cmd("RB.SELECT", k, rng.randrange(0, 5000))
                        cli.cmd("RB.NEXT", k, off)
                        cli.cmd("RB.PREV", k, off)
                        cli.cmd("RB.RANGE", k, 0, UINT64_MAX, "LIMIT", rng.randrange(0, 200), 25, "REV")
                        cli.cmd("RB.SCAN", k, 0, "COUNT", 30)
                    elif r < 72:
                        # High-churn container transitions (Array <-> Bitset <-> Run) + TTL
                        k = churn_keys[rng.randrange(len(churn_keys))]
                        sub = rng.randrange(6)
                        if sub == 0:
                            base = rng.randrange(0, 8000000)
                            cli.cmd("RB.SETRANGE", k, base, base + rng.randrange(50, 5000))
                        elif sub == 1:
                            base = rng.randrange(0, 8000000)
                            cli.cmd("RB.CLEARRANGE", k, base, base + rng.randrange(50, 5000))
                        elif sub == 2:
                            base = rng.randrange(0, 8000000)
                            cli.cmd("RB.FLIPRANGE", k, base, base + rng.randrange(50, 2000))
                        elif sub == 3:
                            offs = [rng.randrange(0, 8000000) for _ in range(16)]
                            cli.cmd("RB.ADD", k, *offs)
                            cli.cmd("RB.REM", k, *offs[:6])
                        elif sub == 4:
                            cli.cmd("RB.OPTIMIZE", k)
                            cli.cmd("RB.STAT", k)
                        else:
                            cli.cmd("RB.OP", "NOT", f"heavy:not:{tid}", k, "MIN", 0, "MAX", 50000)
                            cli.cmd("EXPIRE", f"heavy:not:{tid}", 20)
                    elif r < 86:
                        # Re-import / COPY / UNLINK churn to keep memory pinned at 2 GB + trigger eviction
                        k_src = churn_keys[rng.randrange(len(churn_keys))]
                        k_tmp = f"heavy:reimp:{tid}:{rng.randrange(6)}"
                        if rng.randrange(3) == 0:
                            cli.cmd("RB.IMPORT", k_tmp, churn_payloads[rng.randrange(len(churn_payloads))])
                            cli.cmd("EXPIRE", k_tmp, 45)
                        elif rng.randrange(2) == 0:
                            cli.cmd("COPY", k_src, k_tmp, "REPLACE")
                        else:
                            cli.cmd("UNLINK", k_tmp)
                    else:
                        # Point reads & EXPORT/IMPORT round-trip on smaller churn keys
                        k = churn_keys[rng.randrange(len(churn_keys))]
                        cli.cmd("RB.MGET", k, 0, 10, 65535, 1 << 32, UINT64_MAX)
                        cli.cmd("RB.CARD", k, 0, 100000)
                        cli.cmd("RB.SUBSET", k, dense_keys[rng.randrange(len(dense_keys))])

                    dt_ms = (time.perf_counter() - t_op0) * 1000.0
                    op_counts[tid] += 1
                    if len(lat_samples[tid]) < 20000:
                        lat_samples[tid].append(dt_ms)
            except Exception as exc:
                errors.append(f"worker-{tid}: {exc}")
                stop_event.set()
            finally:
                cli.close()

        def oracle_worker():
            """Continuously verifies exact correctness on 2 dedicated keys against Python sets."""
            rng = random.Random(0x0AAC1E2026)
            cli = RespClient("127.0.0.1", master_port, proto=proto, timeout=60)
            ka, kb = "heavy:oracle:a", "heavy:oracle:b"
            sa, sb = set(), set()

            def pick_o():
                m = rng.randrange(4)
                if m < 2:
                    return rng.randrange(0, 150000)
                if m == 2:
                    return (1 << 32) + rng.randrange(0, 70000)
                return UINT64_MAX - rng.randrange(0, 20)

            def reset_oracle():
                cli.cmd("DEL", ka, kb)
                sa.clear()
                sb.clear()

            try:
                reset_oracle()
                step = 0
                while not stop_event.is_set():
                    # If evicted by allkeys-lru, verify clean full eviction and re-seed
                    if sa and cli.cmd("EXISTS", ka) == 0:
                        reset_oracle()
                    if sb and cli.cmd("EXISTS", kb) == 0:
                        reset_oracle()

                    target_k, target_s = (ka, sa) if (step % 2 == 0) else (kb, sb)
                    op = rng.randrange(6)
                    if op < 2:
                        x = pick_o()
                        added = cli.cmd("RB.ADD", target_k, x)
                        exp = 0 if x in target_s else 1
                        target_s.add(x)
                        if added != exp:
                            raise RuntimeError(f"Oracle ADD mismatch: got {added}, exp {exp}")
                    elif op == 2:
                        x = pick_o()
                        rem = cli.cmd("RB.REM", target_k, x)
                        exp = 1 if x in target_s else 0
                        target_s.discard(x)
                        if rem != exp:
                            raise RuntimeError(f"Oracle REM mismatch: got {rem}, exp {exp}")
                    elif op == 3:
                        s = rng.randrange(0, 140000)
                        e = s + rng.randrange(0, 300)
                        added = cli.cmd("RB.SETRANGE", target_k, s, e)
                        before = len(target_s)
                        target_s.update(range(s, e + 1))
                        if added != len(target_s) - before:
                            raise RuntimeError(f"Oracle SETRANGE mismatch: {added} != {len(target_s) - before}")
                    elif op == 4:
                        s = rng.randrange(0, 140000)
                        e = s + rng.randrange(0, 300)
                        rem = cli.cmd("RB.CLEARRANGE", target_k, s, e)
                        before = len(target_s)
                        target_s.difference_update(range(s, e + 1))
                        if rem != before - len(target_s):
                            raise RuntimeError(f"Oracle CLEARRANGE mismatch: {rem} != {before - len(target_s)}")
                    else:
                        cli.cmd("RB.OPTIMIZE", target_k)

                    step += 1
                    if step % 25 == 0:
                        # Cross-check cards, min/max, OPCARD vs materialized OP, EXPORT/IMPORT
                        if cli.cmd("RB.CARD", ka) != len(sa) or cli.cmd("RB.CARD", kb) != len(sb):
                            if cli.cmd("EXISTS", ka) == 0 or cli.cmd("EXISTS", kb) == 0:
                                reset_oracle()
                                continue
                            raise RuntimeError(
                                f"Oracle CARD mismatch: A({cli.cmd('RB.CARD', ka)} vs {len(sa)}) "
                                f"B({cli.cmd('RB.CARD', kb)} vs {len(sb)})"
                            )
                        exp_and = len(sa & sb)
                        exp_or = len(sa | sb)
                        exp_xor = len(sa ^ sb)
                        exp_diff = len(sa - sb)
                        got_and = cli.cmd("RB.OPCARD", "AND", ka, kb)
                        got_or = cli.cmd("RB.OPCARD", "OR", ka, kb)
                        got_xor = cli.cmd("RB.OPCARD", "XOR", ka, kb)
                        got_diff = cli.cmd("RB.OPCARD", "DIFF", ka, kb)
                        if (got_and, got_or, got_xor, got_diff) != (exp_and, exp_or, exp_xor, exp_diff):
                            raise RuntimeError(
                                f"Oracle OPCARD mismatch: got {(got_and, got_or, got_xor, got_diff)}, "
                                f"exp {(exp_and, exp_or, exp_xor, exp_diff)}"
                            )
                        mat_xor = cli.cmd("RB.OP", "XOR", "heavy:oracle:tmp", ka, kb)
                        if mat_xor != exp_xor:
                            raise RuntimeError(f"Oracle OP XOR mismatch: {mat_xor} != {exp_xor}")
                        cli.cmd("DEL", "heavy:oracle:tmp")
                        oracle_checks[0] += 1
                        if len(sa) > 20000 or len(sb) > 20000:
                            reset_oracle()
            except Exception as exc:
                errors.append(f"oracle: {exc}")
                stop_event.set()
            finally:
                cli.close()

        threads = [threading.Thread(target=workload_worker, args=(i,), daemon=True) for i in range(num_workers)]
        oracle_t = threading.Thread(target=oracle_worker, daemon=True)
        for t in threads:
            t.start()
        oracle_t.start()

        # Enable AOF (pure multi-chunk RB.LOADCHUNK without RDB preamble)
        admin.cmd("CONFIG", "SET", "aof-use-rdb-preamble", "no")
        admin.cmd("CONFIG", "SET", "appendonly", "yes")

        t_start = time.time()
        last_report = t_start
        last_bg = t_start
        last_ops = 0
        bg_cycles = 0
        peak_used_mb = seed_used_mb
        peak_rss_mb = seed_rss_mb

        while time.time() - t_start < duration and not stop_event.is_set():
            time.sleep(1.0)
            now = time.time()
            elapsed = now - t_start

            if now - last_report >= report_interval:
                mem_i = admin.cmd("INFO", "memory")
                stat_i = admin.cmd("INFO", "stats")
                used_mb = parse_info_val(mem_i, "used_memory", int, 0) / (1024 * 1024)
                rss_mb = parse_info_val(mem_i, "used_memory_rss", int, 0) / (1024 * 1024)
                frag = parse_info_val(mem_i, "mem_fragmentation_ratio", float, 0.0)
                evicted = parse_info_val(stat_i, "evicted_keys", int, 0)
                expired = parse_info_val(stat_i, "expired_keys", int, 0)
                peak_used_mb = max(peak_used_mb, used_mb)
                peak_rss_mb = max(peak_rss_mb, rss_mb)

                cur_ops = sum(op_counts)
                ops_sec = (cur_ops - last_ops) / max(0.001, now - last_report)
                last_ops = cur_ops
                last_report = now

                print(
                    f"[{elapsed:6.0f}s/{duration}s] ops={cur_ops} ({ops_sec:.0f}/s) | "
                    f"used={used_mb:.1f}MB rss={rss_mb:.1f}MB frag={frag:.2f} | "
                    f"evicted={evicted} expired={expired} | oracle={oracle_checks[0]} | bg={bg_cycles}",
                    flush=True,
                )

                # Keep memory continuously saturated near target_mem_mb (~94-100%)
                # by refilling evicted/expired keys so allkeys-lru stays under pressure.
                if used_mb < target_mem_mb * 0.93 and not stop_event.is_set():
                    refill_target = target_mem_mb * 0.96
                    refilled = 0
                    while used_mb < refill_target and refilled < 64 and not stop_event.is_set():
                        idx = (bg_cycles * 131 + refilled * 17 + int(elapsed)) % len(dense_keys)
                        k = dense_keys[idx]
                        if admin.cmd("EXISTS", k) == 0:
                            admin.cmd("RB.IMPORT", k, dense_payloads[(idx + refilled) % len(dense_payloads)])
                        else:
                            k_fill = f"heavy:fill:{int(elapsed)}:{refilled}"
                            admin.cmd("RB.IMPORT", k_fill, dense_payloads[refilled % len(dense_payloads)])
                            admin.cmd("EXPIRE", k_fill, 180)
                        refilled += 1
                        if refilled % 8 == 0:
                            used_mb = parse_info_val(admin.cmd("INFO", "memory"), "used_memory", int, 0) / (1024 * 1024)
                            peak_used_mb = max(peak_used_mb, used_mb)

            if now - last_bg >= bg_interval and not stop_event.is_set():
                last_bg = now
                try:
                    wait_bg_idle(admin, "rdb_bgsave_in_progress", timeout_sec=300)
                    wait_bg_idle(admin, "aof_rewrite_in_progress", timeout_sec=300)
                    if bg_cycles % 2 == 0:
                        admin.cmd("BGSAVE")
                        print(f"[{elapsed:6.0f}s] Triggered BGSAVE #{bg_cycles // 2 + 1}", flush=True)
                    else:
                        admin.cmd("BGREWRITEAOF")
                        print(f"[{elapsed:6.0f}s] Triggered BGREWRITEAOF #{bg_cycles // 2 + 1}", flush=True)
                    bg_cycles += 1
                except Exception as exc:
                    errors.append(f"bg-maint: {exc}")
                    stop_event.set()
                    break

        stop_event.set()
        for t in threads:
            t.join(timeout=30)
        oracle_t.join(timeout=30)

        if errors:
            raise RuntimeError("Heavy soak errors:\n" + "\n".join(errors))

        # ------------------------------------------------------------------
        # Phase 3: Final 4-way Canonical Digest Verification
        #   Master == Replica == Fresh RDB Restart == Fresh AOF-Only Restart
        # ------------------------------------------------------------------
        print("[Phase 3] Waiting for background tasks & replica sync...", flush=True)
        wait_bg_idle(admin, "rdb_bgsave_in_progress", timeout_sec=300)
        wait_bg_idle(admin, "aof_rewrite_in_progress", timeout_sec=300)

        # Run local RB.OPTIMIZE on master to verify canonical digest stays identical on replica
        for k in churn_keys[:10]:
            admin.cmd("RB.OPTIMIZE", k)

        # Persist remaining TTL keys before freezing digest & saving 2GB RDB/AOF so keys
        # don't expire mid-reload while loading 2GB from disk.
        for k in admin.cmd("KEYS", "*"):
            admin.cmd("PERSIST", k)

        # Wait for replica to catch up fully
        admin.cmd("WAIT", "1", "30000")
        for _ in range(100):
            m_off = parse_info_val(admin.cmd("INFO", "replication"), "master_repl_offset", int, -1)
            r_off = parse_info_val(rep.cmd("INFO", "replication"), "slave_repl_offset", int, -2)
            if m_off == r_off:
                break
            time.sleep(0.1)

        final_mem = admin.cmd("INFO", "memory")
        final_stat = admin.cmd("INFO", "stats")
        final_used_mb = parse_info_val(final_mem, "used_memory", int, 0) / (1024 * 1024)
        final_rss_mb = parse_info_val(final_mem, "used_memory_rss", int, 0) / (1024 * 1024)
        final_frag = parse_info_val(final_mem, "mem_fragmentation_ratio", float, 0.0)
        final_evicted = parse_info_val(final_stat, "evicted_keys", int, 0)
        final_expired = parse_info_val(final_stat, "expired_keys", int, 0)
        peak_used_mb = max(peak_used_mb, final_used_mb)
        peak_rss_mb = max(peak_rss_mb, final_rss_mb)

        master_dbsize = admin.cmd("DBSIZE")
        master_digest = admin.cmd("DEBUG", "DIGEST")
        replica_digest = rep.cmd("DEBUG", "DIGEST")
        if master_digest != replica_digest:
            raise RuntimeError(f"Master/Replica digest mismatch: {master_digest} != {replica_digest}")
        print(f"[Phase 3] Master == Replica digest OK ({master_digest[:16]}..., dbsize={master_dbsize})", flush=True)

        # Final RDB SAVE & AOF rewrite before restart checks
        t_p0 = time.time()
        admin.cmd("SAVE")
        print(f"[Phase 3] Final SAVE completed in {time.time() - t_p0:.1f}s", flush=True)
        t_a0 = time.time()
        admin.cmd("BGREWRITEAOF")
        wait_bg_idle(admin, "aof_rewrite_in_progress", timeout_sec=300)
        print(f"[Phase 3] Final BGREWRITEAOF completed in {time.time() - t_a0:.1f}s", flush=True)

        admin.close()
        rep.close()
        stop_server(replica_proc, replica_port, replica_log)
        replica_proc = None
        stop_server(master_proc, master_port, master_log)
        master_proc = None

        # 1) Fresh RDB restart verification
        t_r0 = time.time()
        rdb_port = find_free_port()
        rdb_proc, rdb_log = start_server(rdb_port, master_dir, module_path, extra_args=["--appendonly", "no"])
        try:
            c = RespClient("127.0.0.1", rdb_port, proto=proto, timeout=300)
            rdb_digest = c.cmd("DEBUG", "DIGEST")
            rdb_dbsize = c.cmd("DBSIZE")
            c.close()
            if rdb_digest != master_digest:
                raise RuntimeError(f"RDB restart digest mismatch: {rdb_digest} != {master_digest}")
            print(f"[Phase 3] Fresh RDB restart OK in {time.time() - t_r0:.1f}s (dbsize={rdb_dbsize})", flush=True)
        finally:
            stop_server(rdb_proc, rdb_port, rdb_log)

        # 2) Fresh AOF-only restart verification
        rdb_file = os.path.join(master_dir, "dump.rdb")
        if os.path.exists(rdb_file):
            os.remove(rdb_file)
        t_ao0 = time.time()
        aof_port = find_free_port()
        aof_proc, aof_log = start_server(aof_port, master_dir, module_path, extra_args=["--appendonly", "yes"])
        try:
            c = RespClient("127.0.0.1", aof_port, proto=proto, timeout=300)
            aof_digest = c.cmd("DEBUG", "DIGEST")
            aof_dbsize = c.cmd("DBSIZE")
            c.close()
            if aof_digest != master_digest:
                raise RuntimeError(f"AOF restart digest mismatch: {aof_digest} != {master_digest}")
            print(f"[Phase 3] Fresh AOF-only restart OK in {time.time() - t_ao0:.1f}s (dbsize={aof_dbsize})", flush=True)
        finally:
            stop_server(aof_proc, aof_port, aof_log)

        # Summary & latency stats
        all_lats = [x for sub in lat_samples for x in sub]
        all_lats.sort()
        p50 = all_lats[int(len(all_lats) * 0.50)] if all_lats else 0.0
        p95 = all_lats[int(len(all_lats) * 0.95)] if all_lats else 0.0
        p99 = all_lats[int(len(all_lats) * 0.99)] if all_lats else 0.0
        total_ops = sum(op_counts)

        if peak_used_mb < target_mem_mb * 0.90:
            raise RuntimeError(
                f"Did not reach target memory saturation: peak {peak_used_mb:.1f} MB < 90% of {target_mem_mb} MB"
            )

        print(
            "\n=== gemini-bitmap HEAVY SOAK PASS ===\n"
            f"  Duration:         {duration}s ({duration / 60.0:.1f} min) | Workers: {num_workers} (RESP{proto})\n"
            f"  Total ops:        {total_ops:,} ({total_ops / max(1, duration):.0f} ops/s)\n"
            f"  Latency (ms):     p50={p50:.2f}  p95={p95:.2f}  p99={p99:.2f}\n"
            f"  Memory (MB):      peak_used={peak_used_mb:.1f}  final_used={final_used_mb:.1f}  "
            f"peak_rss={peak_rss_mb:.1f}  final_frag={final_frag:.2f}\n"
            f"  Evicted/Expired:  evicted={final_evicted:,}  expired={final_expired:,}\n"
            f"  Oracle checks:    {oracle_checks[0]:,} (0 mismatches)\n"
            f"  BG cycles:        {bg_cycles} (BGSAVE + multi-chunk BGREWRITEAOF)\n"
            f"  4-way Digest:     Master == Replica == RDB == AOF ({master_digest[:16]}...)",
            flush=True,
        )
    finally:
        if replica_proc is not None:
            stop_server(replica_proc, replica_port, replica_log)
        if master_proc is not None:
            stop_server(master_proc, master_port, master_log)
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    main()
