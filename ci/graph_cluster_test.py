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
import shutil
import sys
import tempfile
import time

from cluster_helpers import bus_port, cluster_ports
from cluster_migration import migrate
from soak_resp import RespClient, RespError
from soak_server import SoakServer, stop_servers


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


def main():
    mod_path = os.path.abspath(sys.argv[1] if len(sys.argv) >= 2 else "./build/gemini_graph.so")
    server_bin = (
        os.environ.get("VALKEY_SERVER_BIN")
        or os.environ.get("REDIS_SERVER_BIN")
        or os.environ.get("REDIS_SERVER")
        or shutil.which("valkey-server")
    )
    if not server_bin:
        print("FAIL: valkey-server not found in PATH")
        sys.exit(1)

    ports = cluster_ports(3)
    tmpdir = tempfile.mkdtemp(prefix="gemini_graph_cluster_")
    servers = []

    try:
        for idx, port in enumerate(ports):
            ndir = os.path.join(tmpdir, f"node{idx}")
            os.makedirs(ndir, exist_ok=True)
            cmd = [
                server_bin,
                "--port", str(port),
                "--dir", ndir,
                "--cluster-port", str(bus_port(port)),
                "--cluster-enabled", "yes",
                "--cluster-config-file", f"nodes-{port}.conf",
                "--cluster-node-timeout", "3000",
                "--save", "",
                "--appendonly", "no",
                "--enable-debug-command", "local",
                "--loadmodule", mod_path,
                "--loglevel", "warning",
            ]
            servers.append(SoakServer(cmd, port, ndir, RespClient, 10, stop_timeout=3))
        clients = [server.client for server in servers]

        slot_ranges = [(0, 5460), (5461, 10922), (10923, 16383)]
        for i, (lo, hi) in enumerate(slot_ranges):
            clients[i].cmd("CLUSTER", "ADDSLOTSRANGE", lo, hi)
        for i in range(1, 3):
            clients[0].cmd("CLUSTER", "MEET", "127.0.0.1", ports[i], bus_port(ports[i]))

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
        mig_res = migrate(clients[0].cmd, ports[1], servers[1].proc, "", "KEYS", k0)
        assert mig_res == "OK", f"MIGRATE failed: {mig_res}"
        for c in clients:
            c.cmd("CLUSTER", "SETSLOT", slot0, "NODE", node_ids[1])

        # 4. Verify post-migration digest & queries on shard 1 + MOVED on shard 0
        post_digest = clients[1].cmd("DEBUG", "DIGEST-VALUE", k0)
        assert post_digest == pre_digest, f"Digest mismatch after MIGRATE: {pre_digest} != {post_digest}"

        post_sub = kv_to_dict(clients[1].cmd("G.SUBGRAPH", k0, "SEEDS", 1, "alice", "DEPTH", 2, "DIR", "OUT"))
        assert len(post_sub["nodes"]) == 4
        post_sub_compact = kv_to_dict(
            clients[1].cmd("G.SUBGRAPH", k0, "SEEDS", 1, "alice", "DEPTH", 2, "DIR", "OUT", "COMPACT")
        )
        assert len(post_sub_compact["nodes"]) == 4
        assert post_sub_compact["edges"][0] == ["alice", "proj_b", "WORKS_ON"]
        hist_nbrs = clients[1].cmd("G.NEIGHBORS", k0, "alice", "DIR", "OUT", "AT", 1500)
        assert len(hist_nbrs) == 1 and kv_to_dict(hist_nbrs[0])["node"] == "proj_a"
        sp = kv_to_dict(clients[1].cmd("G.SHORTESTPATH", k0, "proj_b", "db_pg", "WEIGHTED"))
        assert sp["found"] == 1 and sp["length"] == 2 and sp["total_weight"] == "3"
        ppr = clients[1].cmd("G.PPR", k0, "SEEDS", 1, "alice", "1.0", "WEIGHTED_SEEDS", "ITER", 20, "TOPK", 5, "EXCLUDE_SEEDS")
        assert len(ppr) == 3 and kv_to_dict(ppr[0])["node"] == "proj_b" and float(kv_to_dict(ppr[0])["score"]) > 0.0

        moved_after = False
        try:
            clients[0].cmd("G.INFO", k0)
        except RespError as e:
            assert "MOVED" in str(e) and str(ports[1]) in str(e), f"Expected MOVED to {ports[1]}, got: {e}"
            moved_after = True
        assert moved_after, "Expected -MOVED from old shard 0 after MIGRATE"
    finally:
        try:
            stop_servers(servers)
        finally:
            shutil.rmtree(tmpdir, ignore_errors=True)
    print(f"=== gemini-graph 3-Node Cluster & MIGRATE Test PASSED ({os.path.basename(server_bin)}) ===")

if __name__ == "__main__":
    main()
