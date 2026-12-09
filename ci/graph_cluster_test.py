#!/usr/bin/env python3
"""
3-node Redis 7 / Valkey 9 Cluster integration test for gemini-graph.
Covers:
  1. Multi-shard routing across 3 shards and -MOVED redirection
  2. Per-tenant property graph CRUD, Bi-temporal SUPERSEDE/AT slicing,
     G.SUBGRAPH, G.SHORTESTPATH WEIGHTED, and G.PPR on Cluster shards
  3. Live slot MIGRATE across shards preserving full graph state,
     verified via canonical DEBUG DIGEST-VALUE and post-migration queries

Usage:
  python3 ci/graph_cluster_test.py [./build/gemini_graph.so]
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
        raise RuntimeError(f"Unexpected RESP prefix: {line!r}")

    def cmd(self, *args):
        out = bytearray(f"*{len(args)}\r\n".encode("ascii"))
        for a in args:
            b = a if isinstance(a, bytes) else str(a).encode("utf-8")
            out.extend(f"${len(b)}\r\n".encode("ascii"))
            out.extend(b)
            out.extend(b"\r\n")
        self.sock.sendall(out)
        return self._read_reply()


def kv_to_dict(flat):
    return {flat[i]: flat[i + 1] for i in range(0, len(flat), 2)}


def crc16(data: bytes) -> int:
    crc = 0
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def key_slot(key: str) -> int:
    s = key.find("{")
    if s != -1:
        e = key.find("}", s + 1)
        if e != -1 and e > s + 1:
            key = key[s + 1 : e]
    return crc16(key.encode("utf-8")) % 16384


def find_key_for_slot_range(prefix: str, lo: int, hi: int) -> tuple[str, int]:
    for i in range(100000):
        k = f"{prefix}:{{{i}}}"
        sl = key_slot(k)
        if lo <= sl <= hi:
            return k, sl
    raise RuntimeError(f"Could not find key in slot range [{lo}, {hi}]")


def wait_ping(port, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            c = RespClient("127.0.0.1", port)
            if c.cmd("PING") == "PONG":
                c.close()
                return True
            c.close()
        except OSError:
            pass
        time.sleep(0.05)
    return False


def main():
    mod_path = os.path.abspath(sys.argv[1] if len(sys.argv) >= 2 else "./build/gemini_graph.so")
    server_bin = os.environ.get("REDIS_SERVER") or shutil.which("redis-server") or shutil.which("valkey-server")
    if not server_bin:
        print("FAIL: neither redis-server nor valkey-server found in PATH")
        sys.exit(1)

    ports = find_free_cluster_ports(3)
    tmpdir = tempfile.mkdtemp(prefix="gemini_graph_cluster_")
    procs = []
    clients = []

    try:
        for idx, port in enumerate(ports):
            ndir = os.path.join(tmpdir, f"node{idx}")
            os.makedirs(ndir, exist_ok=True)
            logf = open(os.path.join(ndir, "server.log"), "wb")
            p = subprocess.Popen(
                [
                    server_bin,
                    "--port", str(port),
                    "--dir", ndir,
                    "--cluster-enabled", "yes",
                    "--cluster-config-file", f"nodes-{port}.conf",
                    "--cluster-node-timeout", "3000",
                    "--save", "",
                    "--appendonly", "no",
                    "--enable-debug-command", "local",
                    "--loadmodule", mod_path,
                    "--loglevel", "warning",
                ],
                stdout=logf,
                stderr=logf,
            )
            procs.append((p, logf))

        for port in ports:
            assert wait_ping(port), f"Node {port} failed to start"

        clients = [RespClient("127.0.0.1", p) for p in ports]
        slot_ranges = [(0, 5460), (5461, 10922), (10923, 16383)]
        for i, (lo, hi) in enumerate(slot_ranges):
            clients[i].cmd("CLUSTER", "ADDSLOTSRANGE", lo, hi)
        for i in range(1, 3):
            clients[0].cmd("CLUSTER", "MEET", "127.0.0.1", ports[i])

        # Wait for cluster_state:ok on all 3 nodes
        deadline = time.time() + 15.0
        while time.time() < deadline:
            if all("cluster_state:ok" in c.cmd("CLUSTER", "INFO") for c in clients):
                break
            time.sleep(0.1)
        else:
            raise AssertionError("Cluster did not reach cluster_state:ok")

        node_ids = [c.cmd("CLUSTER", "MYID") for c in clients]

        # 1. Verify multi-shard routing & -MOVED redirection
        k0, slot0 = find_key_for_slot_range("agent", 0, 5460)
        k1, _ = find_key_for_slot_range("agent", 5461, 10922)
        k2, _ = find_key_for_slot_range("agent", 10923, 16383)

        assert clients[0].cmd("G.NODE.SET", k0, "alice", "LABELS", 2, "Person", "Lead", "PROPS", 2, "name", "Alice", "bio", "Long agent biography exceeding SSO") == 1
        assert clients[1].cmd("G.NODE.SET", k1, "bob", "LABELS", 1, "Person") == 1
        assert clients[2].cmd("G.NODE.SET", k2, "carol", "LABELS", 1, "Person") == 1

        moved_seen = False
        try:
            clients[1].cmd("G.NODE.GET", k0, "alice")
        except RespError as e:
            assert "MOVED" in str(e), f"Expected MOVED error, got: {e}"
            moved_seen = True
        assert moved_seen, "Expected -MOVED when querying k0 on shard 1"

        # 2. Populate Bi-temporal graph on shard 0
        e0 = clients[0].cmd("G.EDGE.ADD", k0, "alice", "proj_a", "WORKS_ON", "VALID_FROM", 1000, "WEIGHT", "1.0", "AUTOCREATE")
        e1 = clients[0].cmd("G.EDGE.SUPERSEDE", k0, e0, "alice", "proj_b", "WORKS_ON", "AT", 2000, "WEIGHT", "1.0", "AUTOCREATE")
        clients[0].cmd("G.EDGE.ADD", k0, "proj_b", "svc_auth", "DEPENDS_ON", "WEIGHT", "1.0", "AUTOCREATE")
        clients[0].cmd("G.EDGE.ADD", k0, "svc_auth", "db_pg", "DEPENDS_ON", "WEIGHT", "2.0", "AUTOCREATE")
        clients[0].cmd("G.EDGE.ADD", k0, "proj_b", "db_pg", "DEPENDS_ON", "WEIGHT", "10.0", "AUTOCREATE")

        pre_digest = clients[0].cmd("DEBUG", "DIGEST-VALUE", k0)
        pre_sub = kv_to_dict(clients[0].cmd("G.SUBGRAPH", k0, "SEEDS", 1, "alice", "DEPTH", 2, "DIR", "OUT"))
        assert len(pre_sub["nodes"]) == 4

        # 3. Live slot MIGRATE from shard 0 -> shard 1
        clients[1].cmd("CLUSTER", "SETSLOT", slot0, "IMPORTING", node_ids[0])
        clients[0].cmd("CLUSTER", "SETSLOT", slot0, "MIGRATING", node_ids[1])
        mig_res = clients[0].cmd("MIGRATE", "127.0.0.1", ports[1], "", 0, 5000, "KEYS", k0)
        assert mig_res == "OK", f"MIGRATE failed: {mig_res}"
        for c in clients:
            c.cmd("CLUSTER", "SETSLOT", slot0, "NODE", node_ids[1])

        # 4. Verify post-migration digest & queries on shard 1 + MOVED on shard 0
        post_digest = clients[1].cmd("DEBUG", "DIGEST-VALUE", k0)
        assert post_digest == pre_digest, f"Digest mismatch after MIGRATE: {pre_digest} != {post_digest}"

        post_sub = kv_to_dict(clients[1].cmd("G.SUBGRAPH", k0, "SEEDS", 1, "alice", "DEPTH", 2, "DIR", "OUT"))
        assert len(post_sub["nodes"]) == 4
        hist_nbrs = clients[1].cmd("G.NEIGHBORS", k0, "alice", "DIR", "OUT", "AT", 1500)
        assert len(hist_nbrs) == 1 and kv_to_dict(hist_nbrs[0])["node"] == "proj_a"
        sp = kv_to_dict(clients[1].cmd("G.SHORTESTPATH", k0, "proj_b", "db_pg", "WEIGHTED"))
        assert sp["found"] == 1 and sp["length"] == 2 and sp["total_weight"] == "3"
        ppr = clients[1].cmd("G.PPR", k0, "SEEDS", 1, "alice", "1.0", "WEIGHTED_SEEDS", "ITER", 20, "TOPK", 5, "EXCLUDE_SEEDS")
        assert len(ppr) == 3 and ppr[0][0] == "proj_b"

        moved_after = False
        try:
            clients[0].cmd("G.INFO", k0)
        except RespError as e:
            assert "MOVED" in str(e) and str(ports[1]) in str(e), f"Expected MOVED to {ports[1]}, got: {e}"
            moved_after = True
        assert moved_after, "Expected -MOVED from old shard 0 after MIGRATE"

        print(f"=== gemini-graph 3-Node Cluster & MIGRATE Test PASSED ({os.path.basename(server_bin)}) ===")
    finally:
        for c in clients:
            c.close()
        for p, logf in procs:
            try:
                p.terminate()
                p.wait(timeout=3)
            except Exception:
                try:
                    p.kill()
                except Exception:
                    pass
            logf.close()
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    main()
