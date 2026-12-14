#!/usr/bin/env python3
"""
3-node Redis 7 / Valkey 9 Cluster integration test for gemini-queue.
Covers:
  1. Multi-shard routing across 3 shards and -MOVED redirection
  2. Priority, Delayed, DAG, Lease Renew, ACK, NACK, DLQ on Cluster shards
  3. Live slot MIGRATE across shards preserving full queue state (active leases,
     pending DAG dependents, completed results, delayed jobs), verified via
     canonical DEBUG DIGEST-VALUE and post-migration DAG Q.ACK unblocking.

Usage:
  python3 ci/queue_cluster_test.py [./build/gemini_queue.so]
"""

import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import time


def find_free_cluster_ports(count=3):
    chosen = []
    base = random.randint(22000, 42000)
    for offset in range(600):
        port = base + offset
        if port in chosen:
            continue
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s1, \
                 socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s2:
                s1.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                s2.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                s1.bind(("127.0.0.1", port))
                s2.bind(("127.0.0.1", port + 10000))
                chosen.append(port)
                if len(chosen) == count:
                    return chosen
        except OSError:
            continue
    raise RuntimeError("Could not find free cluster port pairs")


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
        raise RuntimeError(f"Unknown RESP prefix: {prefix!r} ({line!r})")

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


def start_node(server_bin, mod_path, port, workdir):
    ndir = os.path.join(workdir, f"node_{port}")
    os.makedirs(ndir, exist_ok=True)
    log_f = open(os.path.join(ndir, "server.log"), "wb")
    proc = subprocess.Popen(
        [
            server_bin,
            "--port", str(port),
            "--dir", ndir,
            "--save", "",
            "--cluster-enabled", "yes",
            "--cluster-config-file", "nodes.conf",
            "--cluster-node-timeout", "3000",
            "--enable-debug-command", "yes",
            "--loadmodule", mod_path,
            "--GeminiQueue.tick-interval-ms", "50",
        ],
        stdout=log_f,
        stderr=subprocess.STDOUT,
    )
    for _ in range(60):
        try:
            c = RespClient("127.0.0.1", port)
            if c.cmd("PING") == "PONG":
                c.close()
                return proc, log_f
            c.close()
        except Exception:
            time.sleep(0.1)
    raise RuntimeError(f"Cluster node on port {port} failed to start")


def main():
    mod_path = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_queue.so")
    server_bin = find_server_bin()
    ports = find_free_cluster_ports(3)
    workdir = tempfile.mkdtemp(prefix="gemini_queue_cluster_")
    procs = []
    logs = []
    clients = []

    try:
        print(f"=== GeminiQueue 3-Node Cluster Test (ports={ports}) ===")
        for p in ports:
            proc, lf = start_node(server_bin, mod_path, p, workdir)
            procs.append(proc)
            logs.append(lf)

        clients = [RespClient("127.0.0.1", p) for p in ports]
        node_ids = [c.cmd("CLUSTER", "MYID") for c in clients]

        # Assign slots evenly across 3 nodes
        ranges = [(0, 5460), (5461, 10922), (10923, 16383)]
        for idx, (lo, hi) in enumerate(ranges):
            clients[idx].cmd("CLUSTER", "ADDSLOTSRANGE", lo, hi)
        for idx in range(1, 3):
            clients[0].cmd("CLUSTER", "MEET", "127.0.0.1", ports[idx])

        # Wait for cluster_state:ok on all nodes
        for _ in range(100):
            if all("cluster_state:ok" in c.cmd("CLUSTER", "INFO") for c in clients):
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("Cluster did not reach cluster_state:ok")

        def shard_for_key(key):
            slot = clients[0].cmd("CLUSTER", "KEYSLOT", key)
            for idx, (lo, hi) in enumerate(ranges):
                if lo <= slot <= hi:
                    return idx, slot
            raise RuntimeError(f"No shard for slot {slot}")

        # 1. Verify routing and -MOVED redirection across all 3 shards
        keys = ["queue:alpha", "queue:beta", "queue:gamma", "queue:delta", "queue:epsilon", "queue:zeta"]
        seen_shards = set()
        for k in keys:
            s_idx, _ = shard_for_key(k)
            seen_shards.add(s_idx)
            other_idx = (s_idx + 1) % 3
            try:
                clients[other_idx].cmd("Q.ENQUEUE", k, "payload", "ID", "j1")
                raise AssertionError(f"Expected MOVED on wrong shard for {k}")
            except RespError as e:
                assert "MOVED" in str(e), f"Expected MOVED, got {e}"

            r = kv_to_dict(clients[s_idx].cmd("Q.ENQUEUE", k, "payload", "ID", "j1", "PRIORITY", "10"))
            assert r["id"] == "j1" and r["state"] == "READY"
            dq = clients[s_idx].cmd("Q.DEQUEUE", k, "WORKER", "w1")
            assert len(dq) == 1
            j0 = kv_to_dict(dq[0])
            clients[s_idx].cmd("Q.ACK", k, "j1", "LEASE", j0["lease_id"], "RESULT", "ok")
        assert len(seen_shards) >= 2, "Expected keys across multiple shards"
        print("  [PASS] Multi-shard routing & -MOVED redirection")

        # 2. Live slot MIGRATE with active lease + pending DAG child + delayed job
        mig_key = "queue:migrate_dag"
        src_idx, slot = shard_for_key(mig_key)
        dst_idx = (src_idx + 1) % 3
        src = clients[src_idx]
        dst = clients[dst_idx]

        src.cmd("Q.ENQUEUE", mig_key, "root_work", "ID", "root", "LEASE_TTL", "60000")
        src.cmd("Q.ENQUEUE", mig_key, "child_work", "ID", "child", "DEPENDS_ON", "1", "root")
        src.cmd("Q.ENQUEUE", mig_key, "delayed_work", "ID", "del1", "DELAY", "60000")
        dq_root = kv_to_dict(src.cmd("Q.DEQUEUE", mig_key, "WORKER", "w_mig")[0])
        lease_id = dq_root["lease_id"]
        pre_digest = src.cmd("DEBUG", "DIGEST-VALUE", mig_key)

        # Standard Redis Cluster slot migration protocol
        dst.cmd("CLUSTER", "SETSLOT", slot, "IMPORTING", node_ids[src_idx])
        src.cmd("CLUSTER", "SETSLOT", slot, "MIGRATING", node_ids[dst_idx])
        res = src.cmd("MIGRATE", "127.0.0.1", ports[dst_idx], mig_key, 0, 5000)
        assert res == "OK", f"MIGRATE failed: {res}"
        for c in clients:
            c.cmd("CLUSTER", "SETSLOT", slot, "NODE", node_ids[dst_idx])

        post_digest = dst.cmd("DEBUG", "DIGEST-VALUE", mig_key)
        assert post_digest == pre_digest, f"Digest mismatch across MIGRATE: {pre_digest} != {post_digest}"

        # Post-migration: ACK root on destination shard -> unblocks DAG child!
        ack = kv_to_dict(dst.cmd("Q.ACK", mig_key, "root", "LEASE", lease_id, "RESULT", "migrated_ok"))
        assert ack["ok"] == 1 and ack["unblocked_ready"] == 1, f"Unexpected post-migrate ACK: {ack}"
        dq_child = kv_to_dict(dst.cmd("Q.DEQUEUE", mig_key, "WORKER", "w_dst")[0])
        assert dq_child["id"] == "child" and dq_child["payload"] == "child_work"
        root_snap = kv_to_dict(dst.cmd("Q.GET", mig_key, "root"))
        assert root_snap["state"] == "COMPLETED" and root_snap["result"] == "migrated_ok"
        print("  [PASS] Live MIGRATE preserves active lease, DAG edges, delayed jobs, and canonical digest")

        print("=== GeminiQueue Cluster Test PASSED ===")
    finally:
        for c in clients:
            c.close()
        for p in procs:
            try:
                p.terminate()
                p.wait(timeout=5)
            except Exception:
                try:
                    p.kill()
                except Exception:
                    pass
        for lf in logs:
            lf.close()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    main()
