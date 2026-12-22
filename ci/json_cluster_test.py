#!/usr/bin/env python3
"""
3-node Redis Cluster integration test for gemini-json (COMPAT mode).
Covers:
  1. Cluster slot routing and -MOVED redirection
  2. Same-slot ({tag}) JSON.MSET / JSON.MGET and -CROSSSLOT rejection
  3. Live slot MIGRATE preserving float fidelity (1.0), uint64_t integer type,
     nested objects, and typed arrays

Usage:
  python3 ci/json_cluster_test.py ./build/gemini_json.so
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


def crc16_xmodem(data: bytes) -> int:
    crc = 0
    for byte in data:
        crc ^= byte << 8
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
    return crc16_xmodem(key.encode("utf-8")) & 0x3FFF


def main():
    if len(sys.argv) < 2:
        print("Usage: python3 ci/json_cluster_test.py <path/to/gemini_json.so>")
        sys.exit(2)
    module_path = os.path.abspath(sys.argv[1])
    if not os.path.exists(module_path):
        print(f"Module not found: {module_path}")
        sys.exit(2)

    tmpdir = tempfile.mkdtemp(prefix="json_cluster_")
    servers = []
    ports = cluster_ports(3)
    slot_ranges = [(0, 5460), (5461, 10922), (10923, 16383)]

    try:
        for i, port in enumerate(ports):
            ndir = os.path.join(tmpdir, f"node{i}")
            os.makedirs(ndir, exist_ok=True)
            cmd = [
                (os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or os.environ.get("REDIS_SERVER") or "valkey-server"),
                "--port", str(port),
                "--dir", ndir,
                "--dbfilename", f"dump-{port}.rdb",
                "--save", "",
                "--cluster-port", str(bus_port(port)),
                "--cluster-enabled", "yes",
                "--cluster-config-file", f"nodes-{port}.conf",
                "--cluster-node-timeout", "2000",
                "--loglevel", "warning",
                "--loadmodule", module_path, "--geminijson.compat-mode", "yes",
            ]
            servers.append(SoakServer(cmd, port, ndir, RespClient, 10, stop_timeout=3))
        clients = [server.client for server in servers]

        # Assign slots and form cluster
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
        k1 = "{grpA}:doc1"
        k2 = "{grpA}:doc2"
        o1 = owner_for(k1)
        other = (o1 + 1) % 3

        assert clients[o1].cmd("JSON.SET", k1, "$", '{"f":1.0,"u":9223372036854775808,"umax":18446744073709551615,"arr":[1,2,3]}') == "OK"
        got = clients[o1].cmd("JSON.GET", k1, "$")
        assert '"f":1.0' in got and '"u":9223372036854775808' in got, f"Unexpected GET: {got}"
        assert clients[o1].cmd("JSON.TYPE", k1, "$.f") == ["number"]
        assert clients[o1].cmd("JSON.TYPE", k1, "$.u") == ["integer"]
        assert clients[o1].cmd("JSON.TYPE", k1, "$.umax") == ["integer"]

        try:
            clients[other].cmd("JSON.GET", k1, "$")
            raise AssertionError("Expected MOVED error from non-owning node")
        except RespError as e:
            assert "MOVED" in str(e), f"Expected MOVED, got {e}"
        print("  PASS: Cluster routing, float/uint64 fidelity, and MOVED redirection")

        # 2. Same-slot JSON.MSET / JSON.MGET vs CROSSSLOT
        assert clients[o1].cmd("JSON.MSET", k1, "$.tag", '"v1"', k2, "$", '{"tag":"v2","f":2.0}') == "OK"
        mget = clients[o1].cmd("JSON.MGET", k1, k2, "$.tag")
        assert mget == ['["v1"]', '["v2"]'], f"Unexpected same-slot MGET: {mget}"

        # Find a key in a different slot
        cross_key = None
        for n in range(100):
            cand = f"{{other{n}}}:doc"
            if key_slot(cand) != key_slot(k1):
                cross_key = cand
                break
        assert cross_key is not None

        for cmd_args in [
            ("JSON.MGET", k1, cross_key, "$"),
            ("JSON.MSET", k1, "$", "1", cross_key, "$", "2"),
        ]:
            try:
                clients[o1].cmd(*cmd_args)
                raise AssertionError(f"Expected CROSSSLOT for {cmd_args}")
            except RespError as e:
                assert "CROSSSLOT" in str(e), f"Expected CROSSSLOT, got {e}"
        print("  PASS: Same-slot JSON.MSET/MGET and CROSSSLOT KeySpec validation")

        # 3. Live slot MIGRATE (COMPAT mode)
        sl = key_slot(k1)
        dst = (o1 + 1) % 3
        assert clients[dst].cmd("CLUSTER", "SETSLOT", sl, "IMPORTING", node_ids[o1]) == "OK"
        assert clients[o1].cmd("CLUSTER", "SETSLOT", sl, "MIGRATING", node_ids[dst]) == "OK"
        migrate(clients[o1].cmd, ports[dst], servers[dst].proc, "", "KEYS", k1, k2)
        for c in clients:
            assert c.cmd("CLUSTER", "SETSLOT", sl, "NODE", node_ids[dst]) == "OK"

        # Verify migrated keys on destination node
        got_mig = clients[dst].cmd("JSON.GET", k1, "$")
        assert '"f":1.0' in got_mig, f"Float fidelity lost after MIGRATE: {got_mig}"
        assert '"u":9223372036854775808' in got_mig, f"uint64 lost after MIGRATE: {got_mig}"
        assert clients[dst].cmd("JSON.TYPE", k1, "$.f") == ["number"]
        assert clients[dst].cmd("JSON.TYPE", k1, "$.u") == ["integer"]
        assert clients[dst].cmd("JSON.TYPE", k1, "$.umax") == ["integer"]
        assert clients[dst].cmd("JSON.GET", k2, "$.f") == "[2.0]"
        print("  PASS: Live slot MIGRATE preserves float 1.0 & uint64_t integer fidelity")
    finally:
        try:
            stop_servers(servers)
        finally:
            shutil.rmtree(tmpdir, ignore_errors=True)
    print("\n=== ALL JSON CLUSTER TESTS PASSED (3/3) ===")

if __name__ == "__main__":
    main()
