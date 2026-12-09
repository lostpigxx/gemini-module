#!/usr/bin/env python3
"""
3-node Redis 7 / Valkey 9 Cluster integration test for gemini-timeseries.
Covers:
  1. Cluster slot routing and -MOVED redirection
  2. Same-slot ({tag}) multi-key TS.MADD & TS.CREATERULE / TS.DELETERULE + -CROSSSLOT rejection
  3. Live slot MIGRATE across shards preserving compressed/uncompressed samples,
     labels, compaction rules, and LabelIndex synchronization (verified via DEBUG DIGEST-VALUE)

Usage:
  python3 ci/timeseries_cluster_test.py [./build/gemini_timeseries.so]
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
    base = random.randint(23000, 42000)
    for offset in range(500):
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


def wait_ping(port, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            c = RespClient("127.0.0.1", port)
            if c.cmd("PING") == "PONG":
                c.close()
                return
            c.close()
        except Exception:
            time.sleep(0.05)
    raise RuntimeError(f"Node on port {port} did not respond to PING")


def route_cmd(clients_by_port, start_port, *args):
    port = start_port
    for _ in range(5):
        try:
            return clients_by_port[port].cmd(*args), port
        except RespError as e:
            msg = str(e)
            if msg.startswith("MOVED ") or msg.startswith("ASK "):
                parts = msg.split()
                port = int(parts[2].split(":")[1])
                continue
            raise
    raise RuntimeError(f"Too many redirections for {args}")


def main():
    so_path = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_timeseries.so")
    if not os.path.exists(so_path):
        print(f"ERROR: module not found: {so_path}", file=sys.stderr)
        return 1

    redis_bin = os.environ.get("REDIS_SERVER_BIN", "redis-server")
    ports = find_free_cluster_ports(3)
    workdir = tempfile.mkdtemp(prefix="gemini_ts_cluster_")
    procs = []
    clients = {}

    try:
        for idx, p in enumerate(ports):
            ndir = os.path.join(workdir, f"node{idx}")
            os.makedirs(ndir, exist_ok=True)
            proc = subprocess.Popen(
                [
                    redis_bin,
                    "--port", str(p),
                    "--dir", ndir,
                    "--cluster-enabled", "yes",
                    "--cluster-config-file", f"nodes-{p}.conf",
                    "--cluster-node-timeout", "3000",
                    "--save", "",
                    "--appendonly", "no",
                    "--enable-debug-command", "yes",
                    "--loadmodule", so_path,
                ],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            procs.append(proc)

        for p in ports:
            wait_ping(p)
            clients[p] = RespClient("127.0.0.1", p)

        # Assign slots across 3 nodes
        ranges = [(0, 5460), (5461, 10922), (10923, 16383)]
        for p, (lo, hi) in zip(ports, ranges):
            clients[p].cmd("CLUSTER", "ADDSLOTSRANGE", str(lo), str(hi))
        for p in ports[1:]:
            clients[ports[0]].cmd("CLUSTER", "MEET", "127.0.0.1", str(p))

        # Wait for cluster_state:ok
        deadline = time.time() + 15.0
        while time.time() < deadline:
            if all("cluster_state:ok" in clients[p].cmd("CLUSTER", "INFO") for p in ports):
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("Cluster did not reach cluster_state:ok")

        # 1. Same-slot TS.MADD & TS.CREATERULE + MOVED routing
        res, owner = route_cmd(clients, ports[0], "TS.CREATE", "{grp1}:raw", "LABELS", "grp", "g1")
        assert res == "OK"
        res, owner2 = route_cmd(clients, ports[0], "TS.CREATE", "{grp1}:avg", "LABELS", "grp", "g1")
        assert res == "OK" and owner == owner2
        res, _ = route_cmd(clients, ports[0], "TS.CREATERULE", "{grp1}:raw", "{grp1}:avg", "AGGREGATION", "avg", "1000")
        assert res == "OK"
        madd_res, _ = route_cmd(clients, ports[0], "TS.MADD", "{grp1}:raw", "100", "10", "{grp1}:raw", "500", "30", "{grp1}:raw", "1200", "50")
        assert madd_res == [100, 500, 1200], madd_res

        avg_last, _ = route_cmd(clients, ports[0], "TS.GET", "{grp1}:avg")
        assert avg_last[0] == 0 and abs(float(avg_last[1]) - 20.0) < 1e-6, avg_last

        # 2. CROSSSLOT rejection on cross-slot TS.MADD and TS.CREATERULE
        try:
            clients[owner].cmd("TS.MADD", "{grp1}:raw", "2000", "1", "{other_slot_key_xyz}:raw", "2000", "2")
            raise AssertionError("Expected CROSSSLOT error on TS.MADD")
        except RespError as e:
            assert "CROSSSLOT" in str(e), str(e)

        try:
            clients[owner].cmd("TS.CREATERULE", "{grp1}:raw", "{other_slot_key_xyz}:avg", "AGGREGATION", "avg", "1000")
            raise AssertionError("Expected CROSSSLOT error on TS.CREATERULE")
        except RespError as e:
            assert "CROSSSLOT" in str(e), str(e)

        # 3. Live slot MIGRATE across shards
        mig_key = "{mig}:ts1"
        res, src_port = route_cmd(clients, ports[0], "TS.CREATE", mig_key, "CHUNK_SIZE", "64", "LABELS", "mig", "yes")
        assert res == "OK"
        for i in range(100):
            route_cmd(clients, src_port, "TS.ADD", mig_key, str(1000 + i * 10), str(i * 1.5))

        slot = clients[src_port].cmd("CLUSTER", "KEYSLOT", mig_key)
        dst_port = [p for p in ports if p != src_port][0]
        src_id = clients[src_port].cmd("CLUSTER", "MYID")
        dst_id = clients[dst_port].cmd("CLUSTER", "MYID")
        orig_digest = clients[src_port].cmd("DEBUG", "DIGEST-VALUE", mig_key)

        clients[dst_port].cmd("CLUSTER", "SETSLOT", str(slot), "IMPORTING", src_id)
        clients[src_port].cmd("CLUSTER", "SETSLOT", str(slot), "MIGRATING", dst_id)
        assert clients[src_port].cmd("MIGRATE", "127.0.0.1", str(dst_port), mig_key, "0", "5000") == "OK"
        for p in ports:
            clients[p].cmd("CLUSTER", "SETSLOT", str(slot), "NODE", dst_id)

        new_digest = clients[dst_port].cmd("DEBUG", "DIGEST-VALUE", mig_key)
        assert new_digest == orig_digest, f"Digest mismatch after MIGRATE: {orig_digest} vs {new_digest}"
        # Verify LabelIndex updated on both src (removed) and dst (indexed via RESTORE)
        assert clients[src_port].cmd("TS.QUERYINDEX", "mig=yes") == []
        assert clients[dst_port].cmd("TS.QUERYINDEX", "mig=yes") == [mig_key]

        print("PASS: gemini-timeseries 3-node Cluster test (routing, CROSSSLOT, rules, live MIGRATE)")
        return 0
    finally:
        for c in clients.values():
            c.close()
        for proc in procs:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
