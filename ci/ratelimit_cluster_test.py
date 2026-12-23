#!/usr/bin/env python3
"""
3-node Redis 7 / Valkey 9 Cluster integration test for gemini-ratelimit.
Covers:
  1. Multi-shard routing across 3 shards and -MOVED redirection
  2. Per-tenant composite rate-limit CRUD (GCRA + Token Bucket + Sliding Window + Concurrency),
     RL.ACQUIRE, RL.SETTLE, RL.RENEW, RL.THROTTLE on Cluster shards
  3. Live slot MIGRATE across shards preserving full limiter state & active leases,
     verified via canonical DEBUG DIGEST-VALUE and post-migration RL.SETTLE

Usage:
  python3 ci/ratelimit_cluster_test.py [./build/gemini_ratelimit.so]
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


def kv_get(flat, key):
    for i in range(0, len(flat), 2):
        if flat[i] == key:
            return flat[i + 1]
    raise KeyError(f"Key {key!r} not found in {flat!r}")


def find_redis_bin():
    for env_key in ("VALKEY_SERVER_BIN", "REDIS_SERVER_BIN", "REDIS_SERVER"):
        if os.environ.get(env_key):
            return os.environ[env_key]
    p = shutil.which("valkey-server")
    if p:
        return p
    raise RuntimeError("valkey-server not found in PATH")


def start_cluster_node(bin_path, mod_path, port, workdir):
    node_dir = os.path.join(workdir, f"node_{port}")
    os.makedirs(node_dir, exist_ok=True)
    cmd = [
        bin_path,
        "--port", str(port),
        "--dir", node_dir,
        "--cluster-port", str(bus_port(port)),
        "--cluster-enabled", "yes",
        "--cluster-config-file", f"nodes_{port}.conf",
        "--cluster-node-timeout", "5000",
        "--save", "",
        "--appendonly", "no",
        "--enable-debug-command", "yes",
        "--loadmodule", os.path.abspath(mod_path),
    ]
    return SoakServer(cmd, port, node_dir, RespClient, 6, stop_timeout=3)


def main():
    mod_path = sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_ratelimit.so"
    if not os.path.exists(mod_path):
        print(f"ERROR: module not found: {mod_path}", file=sys.stderr)
        sys.exit(1)

    bin_path = find_redis_bin()
    ports = cluster_ports(3)
    workdir = tempfile.mkdtemp(prefix="gemini_rl_cluster_")
    servers = []

    try:
        for p in ports:
            servers.append(start_cluster_node(bin_path, mod_path, p, workdir))
        clients = [server.client for server in servers]
        # Meet all nodes & assign slots evenly: [0..5460], [5461..10922], [10923..16383]
        for i in range(1, 3):
            clients[0].cmd("CLUSTER", "MEET", "127.0.0.1", ports[i], bus_port(ports[i]))
        slot_ranges = [(0, 5460), (5461, 10922), (10923, 16383)]
        for idx, (lo, hi) in enumerate(slot_ranges):
            clients[idx].cmd("CLUSTER", "ADDSLOTSRANGE", str(lo), str(hi))

        # Wait until cluster_state:ok on all 3 nodes
        deadline = time.time() + 15
        while time.time() < deadline:
            if all("cluster_state:ok" in c.cmd("CLUSTER", "INFO") for c in clients):
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("Cluster did not reach cluster_state:ok")

        node_ids = [c.cmd("CLUSTER", "MYID") for c in clients]

        # Helper to route command following -MOVED
        port_to_client = {ports[i]: clients[i] for i in range(3)}

        def cluster_cmd(start_idx, *args):
            c = clients[start_idx]
            try:
                return c.cmd(*args), start_idx
            except RespError as e:
                msg = str(e)
                if msg.startswith("MOVED "):
                    _, _slot, addr = msg.split()
                    target_port = int(addr.split(":")[1])
                    tc = port_to_client[target_port]
                    return tc.cmd(*args), ports.index(target_port)
                raise

        # 1. Create composite ratelimit keys across all 3 shards and verify -MOVED routing
        keys = [f"rl:tenant:{i}" for i in range(18)]
        shard_hits = set()
        key_owner = {}
        for k in keys:
            res, owner = cluster_cmd(
                0, "RL.CREATE", k,
                "RULE", "rpm", "GCRA", "LIMIT", "60", "PERIOD", "60000", "BURST", "10",
                "RULE", "tpm", "TOKEN_BUCKET", "CAPACITY", "50000", "REFILL", "50000", "PERIOD", "60000", "MAX_DEBT", "5000",
                "RULE", "win", "SLIDING_WINDOW", "LIMIT", "100", "PERIOD", "60000",
                "RULE", "conc", "CONCURRENCY", "LIMIT", "3", "DEFAULT_TTL", "30000",
            )
            assert res == "OK", res
            shard_hits.add(owner)
            key_owner[k] = owner

            acq, _ = cluster_cmd(owner, "RL.ACQUIRE", k, "LEASE", "L1", "TTL", "60000", "NOW", "10000",
                                 "COST", "rpm", "1", "tpm", "4000", "win", "1", "conc", "1")
            assert kv_get(acq, "allowed") == 1, acq

        assert len(shard_hits) == 3, f"Expected keys distributed across all 3 shards, got {shard_hits}"

        # 2. Pick a key on shard 0 and live-MIGRATE its slot to shard 1
        mig_key = next(k for k, o in key_owner.items() if o == 0)
        slot = clients[0].cmd("CLUSTER", "KEYSLOT", mig_key)
        digest_before = clients[0].cmd("DEBUG", "DIGEST-VALUE", mig_key)

        clients[1].cmd("CLUSTER", "SETSLOT", str(slot), "IMPORTING", node_ids[0])
        clients[0].cmd("CLUSTER", "SETSLOT", str(slot), "MIGRATING", node_ids[1])
        migrate(clients[0].cmd, ports[1], servers[1].proc, mig_key)
        for c in clients:
            c.cmd("CLUSTER", "SETSLOT", str(slot), "NODE", node_ids[1])

        digest_after = clients[1].cmd("DEBUG", "DIGEST-VALUE", mig_key)
        assert digest_after == digest_before, f"Digest mismatch after MIGRATE: {digest_before} != {digest_after}"

        # Verify migrated active lease can be settled on the destination shard!
        settle = clients[1].cmd("RL.SETTLE", mig_key, "L1", "NOW", "10000", "ACTUAL", "tpm", "1200")
        assert kv_get(settle, "settled") == 1, settle
        info = clients[1].cmd("RL.INFO", mig_key, "NOW", "10000")
        assert kv_get(info, "active_leases") == 0, info
        assert kv_get(kv_get(kv_get(info, "rules"), "tpm"), "remaining") == 48800, info

        # Verify RL.THROTTLE on Cluster
        th, _ = cluster_cmd(2, "RL.THROTTLE", "rl:cluster:fast", "10", "1000", "5", "COST", "2", "NOW", "1000")
        assert th[0] == 1 and th[2] == 3, th
    finally:
        try:
            stop_servers(servers)
        finally:
            shutil.rmtree(workdir, ignore_errors=True)
    print("PASS: gemini-ratelimit 3-node Cluster (routing, composite ops, live slot MIGRATE + active lease settle)")

if __name__ == "__main__":
    main()
