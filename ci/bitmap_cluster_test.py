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
import shutil
import sys
import tempfile
import time

from cluster_helpers import bus_port, cluster_ports
from cluster_migration import migrate
from soak_resp import RespClient, RespError
from soak_server import SoakServer, stop_servers


UINT64_MAX = "18446744073709551615"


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
    ports = cluster_ports(3)
    slot_ranges = [(0, 5460), (5461, 10922), (10923, 16383)]
    servers = []

    try:
        for i, port in enumerate(ports):
            node_dir = os.path.join(tmpdir, f"node{i}")
            os.makedirs(node_dir, exist_ok=True)
            cmd = [
                (os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or os.environ.get("REDIS_SERVER") or "valkey-server"),
                "--port", str(port),
                "--bind", "127.0.0.1",
                "--dir", node_dir,
                "--dbfilename", f"dump-{port}.rdb",
                "--save", "",
                "--cluster-port", str(bus_port(port)),
                "--cluster-enabled", "yes",
                "--cluster-config-file", f"nodes-{port}.conf",
                "--cluster-node-timeout", "5000",
                "--loglevel", "warning",
                "--enable-debug-command", "yes",
                "--loadmodule", module_path,
            ]
            servers.append(SoakServer(cmd, port, node_dir, RespClient, 10, stop_timeout=3))
        clients = [server.client for server in servers]

        node_ids = [c.cmd("CLUSTER", "MYID") for c in clients]
        for i, (lo, hi) in enumerate(slot_ranges):
            clients[i].cmd("CLUSTER", "ADDSLOTSRANGE", lo, hi)
        for i in range(1, 3):
            clients[0].cmd("CLUSTER", "MEET", "127.0.0.1", ports[i], bus_port(ports[i]))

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
        migrate(clients[o1].cmd, ports[dst], servers[dst].proc, "", "KEYS", k1, k2, kdst, knot)
        for c in clients:
            assert c.cmd("CLUSTER", "SETSLOT", sl, "NODE", node_ids[dst]) == "OK"

        assert clients[dst].cmd("RB.CARD", k1) == card_k1
        assert clients[dst].cmd("RB.MAX", k1) == UINT64_MAX
        assert clients[dst].cmd("DEBUG", "DIGEST-VALUE", k1) == digest_k1
        assert clients[dst].cmd("DEBUG", "DIGEST-VALUE", k2) == digest_k2
        assert clients[dst].cmd("RB.OPCARD", "AND", k1, k2) == 5003
        print("  PASS: Live slot MIGRATE preserves all container types & 64-bit digest")
    finally:
        try:
            stop_servers(servers)
        finally:
            shutil.rmtree(tmpdir, ignore_errors=True)
    print("\n=== ALL BITMAP CLUSTER TESTS PASSED (3/3) ===")

if __name__ == "__main__":
    main()
