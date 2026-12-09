#!/usr/bin/env python3
"""
3-node Redis 7 / Valkey 9 Cluster integration test for gemini-bitmap.
Covers:
  1. Cluster slot routing and -MOVED redirection
  2. Same-slot ({tag}) multi-key RB.OP / RB.OPCARD / RB.INTERSECTS / RB.SUBSET /
     RB.JACCARD, RB.OP NOT with MIN/MAX options (getkeys-api), and -CROSSSLOT rejection
  3. Live slot MIGRATE across shards preserving Array, Bitset, Run, 64-bit high shards,
     and UINT64_MAX fidelity (verified via canonical DEBUG DIGEST-VALUE)

Usage:
  python3 ci/bitmap_cluster_test.py ./build/gemini_bitmap.so
"""

import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import time


UINT64_MAX = "18446744073709551615"


def find_free_cluster_ports(count=3):
    # Redis Cluster uses port + 10000 for the cluster bus.
    chosen = []
    base = random.randint(22000, 42000)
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


def crc16_xmodem(data: bytes) -> int:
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
    return crc16_xmodem(key.encode("utf-8")) % 16384


def main():
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <path/to/gemini_bitmap.so>", file=sys.stderr)
        sys.exit(2)

    module_path = os.path.abspath(sys.argv[1])
    tmpdir = tempfile.mkdtemp(prefix="gemini_bitmap_cluster_")
    ports = find_free_cluster_ports(3)
    slot_ranges = [(0, 5460), (5461, 10922), (10923, 16383)]
    procs = []
    clients = []

    try:
        for i, port in enumerate(ports):
            node_dir = os.path.join(tmpdir, f"node{i}")
            os.makedirs(node_dir, exist_ok=True)
            p = subprocess.Popen(
                [
                    "redis-server",
                    "--port", str(port),
                    "--bind", "127.0.0.1",
                    "--dir", node_dir,
                    "--dbfilename", f"dump-{port}.rdb",
                    "--save", "",
                    "--cluster-enabled", "yes",
                    "--cluster-config-file", f"nodes-{port}.conf",
                    "--cluster-node-timeout", "5000",
                    "--loglevel", "warning",
                    "--enable-debug-command", "yes",
                    "--loadmodule", module_path,
                ],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
            )
            procs.append(p)

        for port in ports:
            deadline = time.time() + 10.0
            cli = None
            while time.time() < deadline:
                try:
                    cli = RespClient("127.0.0.1", port)
                    if cli.cmd("PING") == "PONG":
                        break
                except Exception:
                    time.sleep(0.1)
            if cli is None:
                raise RuntimeError(f"Redis node on port {port} failed to start")
            clients.append(cli)

        node_ids = [c.cmd("CLUSTER", "MYID") for c in clients]
        for i, (lo, hi) in enumerate(slot_ranges):
            clients[i].cmd("CLUSTER", "ADDSLOTSRANGE", lo, hi)
        for i in range(1, 3):
            clients[0].cmd("CLUSTER", "MEET", "127.0.0.1", ports[i])

        deadline = time.time() + 15.0
        while time.time() < deadline:
            if all("cluster_state:ok" in c.cmd("CLUSTER", "INFO") for c in clients):
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("Cluster did not reach cluster_state:ok")

        def owner_for(key: str) -> int:
            sl = key_slot(key)
            for idx, (lo, hi) in enumerate(slot_ranges):
                if lo <= sl <= hi:
                    return idx
            raise AssertionError(f"No owner for slot {sl}")

        # 1. Routing & MOVED redirection
        k1 = "{bmA}:k1"
        k2 = "{bmA}:k2"
        kdst = "{bmA}:dst"
        knot = "{bmA}:not"
        o1 = owner_for(k1)
        other = (o1 + 1) % 3

        # Build rich bitmap in k1: Array + Bitset + Run + 64-bit + UINT64_MAX
        assert clients[o1].cmd("RB.ADD", k1, 1, 5, 10) == 3
        # Dense Bitset container in [65536..75535]
        for b in range(0, 4200, 1050):
            vals = [65536 + j * 2 for j in range(b, min(b + 1050, 4200))]
            clients[o1].cmd("RB.ADD", k1, *vals)
        # Run container
        assert clients[o1].cmd("RB.SETRANGE", k1, 200000, 210000) == 10001
        # 64-bit shards + UINT64_MAX
        assert clients[o1].cmd("RB.ADD", k1, str(1 << 40), UINT64_MAX) == 2

        assert clients[o1].cmd("RB.SETRANGE", k2, 205000, 215000) == 10001
        assert clients[o1].cmd("RB.ADD", k2, 5, UINT64_MAX) == 2

        for cmd_args in [("RB.GET", k1, 5), ("RB.CARD", k1), ("RB.ADD", k1, 99)]:
            try:
                clients[other].cmd(*cmd_args)
                raise AssertionError(f"Expected MOVED for {cmd_args}")
            except RespError as e:
                assert "MOVED" in str(e), f"Expected MOVED, got {e}"
        print("  PASS: Cluster routing and MOVED redirection")

        # 2. Same-slot multi-key ops & getkeys-api for RB.OP NOT vs CROSSSLOT
        assert clients[o1].cmd("RB.OPCARD", "AND", k1, k2) == 5003
        assert clients[o1].cmd("RB.OP", "AND", kdst, k1, k2) == 5003
        assert clients[o1].cmd("RB.INTERSECTS", k1, k2) == 1
        assert clients[o1].cmd("RB.SUBSET", kdst, k1) == 1
        assert float(clients[o1].cmd("RB.JACCARD", k1, k2)) > 0.0

        # Critical: RB.OP NOT with MIN/MAX options must NOT treat MIN/0/MAX/20 as keys
        assert clients[o1].cmd("RB.OP", "NOT", knot, k1, "MIN", 0, "MAX", 20) == 18
        assert clients[o1].cmd("RB.CARD", knot) == 18

        # Cross-slot rejection
        cross_key = None
        for n in range(100):
            cand = f"{{other{n}}}:bm"
            if key_slot(cand) != key_slot(k1):
                cross_key = cand
                break
        assert cross_key is not None

        for cmd_args in [
            ("RB.OPCARD", "AND", k1, cross_key),
            ("RB.OP", "OR", kdst, k1, cross_key),
            ("RB.OP", "NOT", cross_key, k1, "MIN", 0, "MAX", 10),
            ("RB.INTERSECTS", k1, cross_key),
            ("RB.SUBSET", k1, cross_key),
            ("RB.JACCARD", k1, cross_key),
        ]:
            try:
                clients[o1].cmd(*cmd_args)
                raise AssertionError(f"Expected CROSSSLOT for {cmd_args}")
            except RespError as e:
                assert "CROSSSLOT" in str(e), f"Expected CROSSSLOT, got {e}"
        print("  PASS: Same-slot RB.OP/OPCARD/NOT (getkeys-api) and CROSSSLOT validation")

        # 3. Live slot MIGRATE across shards
        digest_k1 = clients[o1].cmd("DEBUG", "DIGEST-VALUE", k1)
        digest_k2 = clients[o1].cmd("DEBUG", "DIGEST-VALUE", k2)
        card_k1 = clients[o1].cmd("RB.CARD", k1)

        sl = key_slot(k1)
        dst = (o1 + 1) % 3
        assert clients[dst].cmd("CLUSTER", "SETSLOT", sl, "IMPORTING", node_ids[o1]) == "OK"
        assert clients[o1].cmd("CLUSTER", "SETSLOT", sl, "MIGRATING", node_ids[dst]) == "OK"
        assert clients[o1].cmd("MIGRATE", "127.0.0.1", ports[dst], "", 0, 5000, "KEYS", k1, k2, kdst, knot) == "OK"
        for c in clients:
            assert c.cmd("CLUSTER", "SETSLOT", sl, "NODE", node_ids[dst]) == "OK"

        assert clients[dst].cmd("RB.CARD", k1) == card_k1
        assert clients[dst].cmd("RB.MAX", k1) == UINT64_MAX
        assert clients[dst].cmd("DEBUG", "DIGEST-VALUE", k1) == digest_k1
        assert clients[dst].cmd("DEBUG", "DIGEST-VALUE", k2) == digest_k2
        assert clients[dst].cmd("RB.OPCARD", "AND", k1, k2) == 5003
        print("  PASS: Live slot MIGRATE preserves all container types & 64-bit digest")

        print("\n=== ALL BITMAP CLUSTER TESTS PASSED (3/3) ===")
    finally:
        for c in clients:
            c.close()
        for p in procs:
            p.terminate()
            try:
                p.wait(timeout=3)
            except subprocess.TimeoutExpired:
                p.kill()
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    main()
