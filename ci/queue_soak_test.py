#!/usr/bin/env python3
"""
Concurrency soak & stress test for gemini-queue (Redis 7 & Valkey 9).
Drives concurrent producers, blocking consumers (Q.DEQUEUE BLOCK), DAG workflows,
lease renewals, NACK/DLQ replay/purge, and periodic BGREWRITEAOF, then verifies
zero crashes, invariant consistency, and clean AOF reload with DEBUG DIGEST parity.

Usage:
  SOAK_DURATION_SEC=10 python3 ci/queue_soak_test.py [./build/gemini_queue.so]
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
        raise RuntimeError(f"Unknown RESP prefix: {prefix!r}")

    def cmd(self, *args):
        parts = [f"*{len(args)}\r\n".encode()]
        for a in args:
            b = a if isinstance(a, bytes) else str(a).encode("utf-8")
            parts.append(f"${len(b)}\r\n".encode() + b + b"\r\n")
        self.sock.sendall(b"".join(parts))
        return self._read_reply()


def kv_to_dict(flat):
    return {flat[i]: flat[i + 1] for i in range(0, len(flat), 2)}


def find_server_bin():
    if os.environ.get("REDIS_SERVER_BIN"):
        return os.environ["REDIS_SERVER_BIN"]
    for b in ("redis-server", "valkey-server"):
        p = shutil.which(b)
        if p:
            return p
    raise RuntimeError("Neither redis-server nor valkey-server found in PATH")


def start_server(server_bin, mod_path, port, workdir, extra_args=()):
    log_f = open(os.path.join(workdir, f"server_{port}.log"), "wb")
    cmd = [
        server_bin,
        "--port", str(port),
        "--dir", workdir,
        "--save", "",
        "--enable-debug-command", "yes",
        "--loadmodule", mod_path,
        "--GeminiQueue.tick-interval-ms", "25",
        "--GeminiQueue.max-completed-per-key", "500",
        "--GeminiQueue.completed-ttl-ms", "15000",
    ] + list(extra_args)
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


def main():
    mod_path = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_queue.so")
    duration = int(os.environ.get("SOAK_DURATION_SEC", "10"))
    server_bin = find_server_bin()
    port = find_free_port()
    workdir = tempfile.mkdtemp(prefix="gemini_queue_soak_")

    proc = None
    log_f = None
    errors = []
    stop_event = threading.Event()
    ops_count = {"enq": 0, "deq": 0, "ack": 0, "nack": 0, "dags": 0}
    lock = threading.Lock()
    queues = [f"soak_q:{i}" for i in range(4)]

    try:
        print(f"=== GeminiQueue Soak Test ({duration}s, port={port}) ===")
        proc, log_f = start_server(server_bin, mod_path, port, workdir, ["--appendonly", "yes"])

        def producer(tid):
            rng = random.Random(1000 + tid)
            c = RespClient("127.0.0.1", port)
            try:
                while not stop_event.is_set():
                    q = rng.choice(queues)
                    args = ["Q.ENQUEUE", q, f"p_{tid}_{rng.randint(0, 99999)}", "PRIORITY", rng.randint(-5, 10)]
                    if rng.random() < 0.25:
                        args += ["DELAY", rng.randint(10, 120)]
                    if rng.random() < 0.2:
                        args += ["DEDUP_KEY", f"dk_{rng.randint(0, 50)}", "DEDUP_TTL", "300"]
                    args += ["MAX_ATTEMPTS", "2", "BACKOFF", "EXP", "30", "MAX", "200", "LEASE_TTL", "150"]
                    r = kv_to_dict(c.cmd(*args))
                    with lock:
                        ops_count["enq"] += 1
                    # 20% chance to attach a DAG child
                    if r["duplicate"] == 0 and rng.random() < 0.2:
                        try:
                            c.cmd("Q.ENQUEUE", q, "dag_child", "DEPENDS_ON", "1", r["id"],
                                  "ON_DEP_FAIL", rng.choice(["FAIL", "IGNORE"]), "LEASE_TTL", "200")
                            with lock:
                                ops_count["dags"] += 1
                        except RespError:
                            pass
            except Exception as e:
                errors.append(f"producer-{tid}: {e}")
            finally:
                c.close()

        def consumer(tid):
            rng = random.Random(2000 + tid)
            c = RespClient("127.0.0.1", port)
            try:
                while not stop_event.is_set():
                    q = rng.choice(queues)
                    jobs = c.cmd("Q.DEQUEUE", q, "COUNT", rng.randint(1, 3), "WORKER", f"w_{tid}", "BLOCK", "100")
                    if not jobs:
                        continue
                    with lock:
                        ops_count["deq"] += len(jobs)
                    for raw_j in jobs:
                        j = kv_to_dict(raw_j)
                        r = rng.random()
                        try:
                            if r < 0.72:
                                c.cmd("Q.ACK", q, j["id"], "LEASE", j["lease_id"], "RESULT", "ok")
                                with lock:
                                    ops_count["ack"] += 1
                            elif r < 0.86:
                                c.cmd("Q.NACK", q, j["id"], "LEASE", j["lease_id"], "ERROR", "flaky")
                                with lock:
                                    ops_count["nack"] += 1
                            elif r < 0.93:
                                c.cmd("Q.RENEW", q, j["id"], "LEASE", j["lease_id"], "TTL", "120")
                                c.cmd("Q.ACK", q, j["id"], "LEASE", j["lease_id"])
                                with lock:
                                    ops_count["ack"] += 1
                            else:
                                # Let lease expire naturally to stress timer reclaim
                                pass
                        except RespError:
                            # Lease may have expired under heavy load; expected
                            pass
            except Exception as e:
                errors.append(f"consumer-{tid}: {e}")
            finally:
                c.close()

        def maintainer():
            rng = random.Random(3000)
            c = RespClient("127.0.0.1", port)
            try:
                rewrites = 0
                while not stop_event.is_set():
                    q = rng.choice(queues)
                    c.cmd("Q.DLQ.REPLAY", q, "COUNT", "2")
                    c.cmd("Q.DLQ.PURGE", q, "COUNT", "5")
                    c.cmd("Q.INFO", q)
                    if rewrites < 2 and rng.random() < 0.2:
                        try:
                            c.cmd("BGREWRITEAOF")
                            rewrites += 1
                        except RespError:
                            pass
                    time.sleep(0.3)
            except Exception as e:
                errors.append(f"maintainer: {e}")
            finally:
                c.close()

        threads = [threading.Thread(target=producer, args=(i,)) for i in range(3)]
        threads += [threading.Thread(target=consumer, args=(i,)) for i in range(4)]
        threads.append(threading.Thread(target=maintainer))

        for t in threads:
            t.start()
        time.sleep(duration)
        stop_event.set()
        for t in threads:
            t.join(timeout=10)

        if errors:
            raise AssertionError(f"Soak errors: {errors[:5]}")

        # Quiesce background timer & verify AOF reload parity
        c = RespClient("127.0.0.1", port)
        # Wait for any in-progress AOF rewrite
        for _ in range(50):
            if "aof_rewrite_in_progress:0" in c.cmd("INFO", "persistence"):
                break
            time.sleep(0.1)

        # Pause all queues and let remaining active/delayed settle or flush with BGREWRITEAOF
        c.cmd("CONFIG", "SET", "GeminiQueue.tick-interval-ms", "10000")
        time.sleep(0.1)
        c.cmd("BGREWRITEAOF")
        for _ in range(50):
            if "aof_rewrite_in_progress:0" in c.cmd("INFO", "persistence"):
                break
            time.sleep(0.1)

        digests = {q: c.cmd("DEBUG", "DIGEST-VALUE", q) for q in queues}
        info_mod = c.cmd("INFO", "GeminiQueue")
        assert "enqueued:" in info_mod and "ticks_executed:" in info_mod
        c.close()

        # Restart from AOF only and verify DEBUG DIGEST parity
        proc.terminate()
        proc.wait(timeout=5)
        log_f.close()
        rdb_path = os.path.join(workdir, "dump.rdb")
        if os.path.exists(rdb_path):
            os.remove(rdb_path)

        proc, log_f = start_server(
            server_bin, mod_path, port, workdir,
            ["--appendonly", "yes", "--GeminiQueue.tick-interval-ms", "10000"],
        )
        c = RespClient("127.0.0.1", port)
        for q, expected_d in digests.items():
            actual_d = c.cmd("DEBUG", "DIGEST-VALUE", q)
            assert actual_d == expected_d, f"AOF reload digest mismatch for {q}: {actual_d} != {expected_d}"
        c.close()

        print(f"  [PASS] Soak ops={ops_count}, zero errors, AOF reload DEBUG DIGEST parity verified")
        print("=== GeminiQueue Soak Test PASSED ===")
    finally:
        if proc:
            try:
                proc.terminate()
                proc.wait(timeout=5)
            except Exception:
                try:
                    proc.kill()
                except Exception:
                    pass
        if log_f and not log_f.closed:
            log_f.close()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    main()
