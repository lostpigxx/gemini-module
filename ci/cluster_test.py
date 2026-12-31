#!/usr/bin/env python3
"""
3-node Redis 7 Cluster integration test for gemini-bloom (BF/CF/CMS/TopK/T-Digest)
and gemini-json (JSON.*).

Verifies:
  1. Multi-shard routing via redis-py RedisCluster and MOVED redirection.
  2. Redis 7 dynamic KeySpecs: same-slot multi-key commands succeed; cross-slot
     CMS.MERGE, TDIGEST.MERGE, JSON.MGET, and JSON.MSET fail with CROSSSLOT.
  3. Live slot migration (CLUSTER SETSLOT IMPORTING/MIGRATING + MIGRATE) across
     shards for all 6 module data types (BF, CF, CMS, Top-K, T-Digest, JSON),
     verifying 100% data integrity after RDB transfer.

Usage:
  python3 ci/cluster_test.py [bloom.so] [json.so]
"""

from __future__ import annotations

import math
import os
import random
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

from cluster_helpers import bus_port, cluster_ports, paused_node, wait_for_seed

import redis
from redis.cluster import RedisCluster
from cluster_servers import cluster_client, migrate_keys, node_client, node_clients, start_node, stop_node, stop_nodes
from redis.exceptions import ClusterCrossSlotError, MovedError, ResponseError


def parse_kv_list(arr: list) -> dict:
    return {arr[i]: arr[i + 1] for i in range(0, len(arr), 2)}


def start_cluster_node(
    port: int,
    modules: list[str],
    node_dir: str,
    node_timeout_ms: int = 5000,
    module_args: dict[str, list[str]] | None = None,
) -> subprocess.Popen:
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
        "--cluster-node-timeout", str(node_timeout_ms),
        "--loglevel", "warning",
    ]
    for m in modules:
        cmd.extend(["--loadmodule", os.path.abspath(m)])
        if module_args and m in module_args:
            cmd.extend(module_args[m])
    return start_node(cmd, port, node_dir)


def setup_3node_cluster(ports: list[int]) -> list[redis.Redis]:
    clients = node_clients(ports, decode_responses=True, protocol=2)
    # Divide 16384 slots across 3 masters
    ranges = [(0, 5460), (5461, 10922), (10923, 16383)]
    for c, (lo, hi) in zip(clients, ranges):
        c.execute_command("CLUSTER", "ADDSLOTS", *range(lo, hi + 1))

    # Meet all nodes
    for p in ports[1:]:
        clients[0].execute_command("CLUSTER", "MEET", "127.0.0.1", p, bus_port(p))

    # Wait for cluster_state:ok on all nodes
    deadline = time.time() + 15.0
    while time.time() < deadline:
        ok = True
        for c in clients:
            info = c.execute_command("CLUSTER", "INFO")
            if "cluster_state:ok" not in info or "cluster_known_nodes:3" not in info:
                ok = False
                break
        if ok:
            return clients
        time.sleep(0.1)
    raise RuntimeError("Cluster did not reach cluster_state:ok in time")


def find_tag_in_slot_range(c: redis.Redis, lo: int, hi: int) -> tuple[str, int]:
    for i in range(10000):
        tag = f"tag{i}"
        slot = int(c.execute_command("CLUSTER", "KEYSLOT", f"{{{tag}}}"))
        if lo <= slot <= hi:
            return tag, slot
    raise RuntimeError(f"Could not find hash tag in [{lo}, {hi}]")


def expect_crossslot(fn, label: str) -> None:
    try:
        fn()
    except ClusterCrossSlotError:
        return
    except ResponseError as e:
        if "CROSSSLOT" in str(e):
            return
        raise AssertionError(f"{label}: expected CROSSSLOT error, got: {e}") from e
    raise AssertionError(f"{label}: expected CROSSSLOT error, but command succeeded")


def test_routing_and_keyspecs(rc: RedisCluster, nodes: list[redis.Redis]) -> None:
    # Find one hash tag on each of the 3 shards
    t0, s0 = find_tag_in_slot_range(nodes[0], 0, 5460)
    t1, s1 = find_tag_in_slot_range(nodes[0], 5461, 10922)
    t2, s2 = find_tag_in_slot_range(nodes[0], 10923, 16383)
    print(f"  Hash tags: {{{t0}}}->slot {s0} (node0), {{{t1}}}->slot {s1} (node1), {{{t2}}}->slot {s2} (node2)")

    # 1. Single-key ops routed across all 3 shards via RedisCluster
    for tag in (t0, t1, t2):
        assert rc.execute_command("BF.ADD", f"{{{tag}}}:bf", "hello") == 1
        assert rc.execute_command("BF.EXISTS", f"{{{tag}}}:bf", "hello") == 1
        assert rc.execute_command("CF.ADD", f"{{{tag}}}:cf", "world") == 1
        assert rc.execute_command("CF.EXISTS", f"{{{tag}}}:cf", "world") == 1
        assert rc.execute_command("JSON.SET", f"{{{tag}}}:js", "$", '{"k":42}') == "OK"
        assert rc.execute_command("JSON.GET", f"{{{tag}}}:js", "$.k") == "[42]"

    # Verify direct MOVED error when hitting wrong shard
    try:
        nodes[1].execute_command("BF.EXISTS", f"{{{t0}}}:bf", "hello")
        raise AssertionError("Expected MovedError when querying node0 key on node1")
    except MovedError as e:
        assert int(e.slot_id) == s0, f"Expected slot {s0}, got {e.slot_id}"
    print("  PASS: Multi-shard routing & MOVED redirection")

    # 2. Same-slot multi-key commands (must succeed)
    # CMS.MERGE same-slot
    rc.execute_command("CMS.INITBYDIM", f"{{{t0}}}:cms1", 100, 5)
    rc.execute_command("CMS.INITBYDIM", f"{{{t0}}}:cms2", 100, 5)
    rc.execute_command("CMS.INITBYDIM", f"{{{t0}}}:cms_dst", 100, 5)
    rc.execute_command("CMS.INCRBY", f"{{{t0}}}:cms1", "a", 3)
    rc.execute_command("CMS.INCRBY", f"{{{t0}}}:cms2", "a", 4)
    assert rc.execute_command(
        "CMS.MERGE", f"{{{t0}}}:cms_dst", 2, f"{{{t0}}}:cms1", f"{{{t0}}}:cms2", "WEIGHTS", 1, 2
    ) == "OK"
    assert rc.execute_command("CMS.QUERY", f"{{{t0}}}:cms_dst", "a") == [11]

    # TDIGEST.MERGE same-slot
    rc.execute_command("TDIGEST.CREATE", f"{{{t1}}}:td1", "COMPRESSION", 100)
    rc.execute_command("TDIGEST.CREATE", f"{{{t1}}}:td2", "COMPRESSION", 100)
    rc.execute_command("TDIGEST.ADD", f"{{{t1}}}:td1", 10, 20, 30)
    rc.execute_command("TDIGEST.ADD", f"{{{t1}}}:td2", 40, 50, 60)
    assert rc.execute_command(
        "TDIGEST.MERGE", f"{{{t1}}}:td_dst", 2, f"{{{t1}}}:td1", f"{{{t1}}}:td2"
    ) == "OK"
    assert float(rc.execute_command("TDIGEST.MIN", f"{{{t1}}}:td_dst")) == 10.0
    assert float(rc.execute_command("TDIGEST.MAX", f"{{{t1}}}:td_dst")) == 60.0

    # JSON.MSET & JSON.MGET same-slot
    assert rc.execute_command(
        "JSON.MSET", f"{{{t2}}}:j1", "$", '{"v":1}', f"{{{t2}}}:j2", "$", '{"v":2}'
    ) == "OK"
    assert rc.execute_command("JSON.MGET", f"{{{t2}}}:j1", f"{{{t2}}}:j2", "$.v") == ["[1]", "[2]"]
    print("  PASS: Same-slot multi-key commands (CMS.MERGE, TDIGEST.MERGE, JSON.MSET/MGET)")

    # 3. Cross-slot multi-key commands (Redis 7 dynamic KeySpecs must enforce CROSSSLOT!)
    expect_crossslot(
        lambda: nodes[0].execute_command(
            "CMS.MERGE", f"{{{t0}}}:cms_dst", 2, f"{{{t0}}}:cms1", f"{{{t1}}}:cms_other"
        ),
        "CMS.MERGE cross-slot",
    )
    expect_crossslot(
        lambda: nodes[1].execute_command(
            "TDIGEST.MERGE", f"{{{t1}}}:td_dst", 2, f"{{{t1}}}:td1", f"{{{t2}}}:td_other"
        ),
        "TDIGEST.MERGE cross-slot",
    )
    expect_crossslot(
        lambda: nodes[0].execute_command("JSON.MGET", f"{{{t0}}}:js", f"{{{t1}}}:js", "$.k"),
        "JSON.MGET cross-slot",
    )
    expect_crossslot(
        lambda: nodes[0].execute_command(
            "JSON.MSET", f"{{{t0}}}:js", "$", '{"k":1}', f"{{{t1}}}:js", "$", '{"k":2}'
        ),
        "JSON.MSET cross-slot",
    )
    print("  PASS: Cross-slot rejection via Redis 7 KeySpecs (CROSSSLOT)")


def test_live_slot_migration(rc: RedisCluster, nodes: list[redis.Redis], ports: list[int]) -> None:
    # Pick a dedicated hash tag on node0 (slots 0..5460) and populate all 6 module types
    mtag, mslot = find_tag_in_slot_range(nodes[0], 100, 5000)
    k_bf = f"{{{mtag}}}:bf"
    k_cf = f"{{{mtag}}}:cf"
    k_cms = f"{{{mtag}}}:cms"
    k_topk = f"{{{mtag}}}:topk"
    k_td = f"{{{mtag}}}:td"
    k_json = f"{{{mtag}}}:json"
    all_keys = [k_bf, k_cf, k_cms, k_topk, k_td, k_json]

    # Populate all 6 data structures on node0
    nodes[0].execute_command("BF.RESERVE", k_bf, "0.01", 1000)
    nodes[0].execute_command("BF.MADD", k_bf, "alpha", "beta", "gamma")

    nodes[0].execute_command("CF.RESERVE", k_cf, 1000)
    nodes[0].execute_command("CF.ADD", k_cf, "c1")
    nodes[0].execute_command("CF.ADD", k_cf, "c2")

    nodes[0].execute_command("CMS.INITBYDIM", k_cms, 200, 5)
    nodes[0].execute_command("CMS.INCRBY", k_cms, "hot", 42, "cold", 7)

    nodes[0].execute_command("TOPK.RESERVE", k_topk, 3, 50, 4, "0.9")
    nodes[0].execute_command("TOPK.INCRBY", k_topk, "king", 100, "queen", 50, "rook", 25)

    nodes[0].execute_command("TDIGEST.CREATE", k_td, "COMPRESSION", 100)
    nodes[0].execute_command("TDIGEST.ADD", k_td, *[float(x) for x in range(1, 101)])

    nodes[0].execute_command(
        "JSON.SET", k_json, "$", '{"user":"alice","scores":[10,20,30],"nested":{"ok":true}}'
    )

    node0_id = nodes[0].execute_command("CLUSTER", "MYID")
    node1_id = nodes[1].execute_command("CLUSTER", "MYID")

    # Standard Redis Cluster live slot migration: node0 -> node1
    assert nodes[1].execute_command("CLUSTER", "SETSLOT", mslot, "IMPORTING", node0_id) == "OK"
    assert nodes[0].execute_command("CLUSTER", "SETSLOT", mslot, "MIGRATING", node1_id) == "OK"

    res = migrate_keys(nodes[0], ports[1], all_keys)
    assert res == "OK", f"MIGRATE failed: {res}"

    for n in nodes:
        assert n.execute_command("CLUSTER", "SETSLOT", mslot, "NODE", node1_id) == "OK"

    # Verify node0 redirects with MOVED to node1
    try:
        nodes[0].execute_command("BF.EXISTS", k_bf, "alpha")
        raise AssertionError("Expected MovedError on node0 after migration")
    except MovedError as e:
        assert int(e.slot_id) == mslot and int(e.port) == ports[1], f"Unexpected MovedError: {e}"

    # Verify all 6 keys on node1 directly (100% RDB fidelity after MIGRATE)
    assert nodes[1].execute_command("BF.MEXISTS", k_bf, "alpha", "beta", "gamma", "missing") == [1, 1, 1, 0]
    assert nodes[1].execute_command("CF.MEXISTS", k_cf, "c1", "c2", "c3") == [1, 1, 0]
    assert nodes[1].execute_command("CMS.QUERY", k_cms, "hot", "cold", "none") == [42, 7, 0]
    assert nodes[1].execute_command("TOPK.QUERY", k_topk, "king", "queen", "none") == [1, 1, 0]
    assert float(nodes[1].execute_command("TDIGEST.MIN", k_td)) == 1.0
    assert float(nodes[1].execute_command("TDIGEST.MAX", k_td)) == 100.0
    q50 = float(nodes[1].execute_command("TDIGEST.QUANTILE", k_td, "0.5")[0])
    assert 45.0 <= q50 <= 56.0, f"Unexpected migrated T-Digest median: {q50}"
    assert nodes[1].execute_command("JSON.GET", k_json, "$.user") == '["alice"]'
    assert nodes[1].execute_command("JSON.GET", k_json, "$.scores[1]") == "[20]"

    # Verify RedisCluster client transparently follows MOVED to node1
    assert rc.execute_command("BF.EXISTS", k_bf, "alpha") == 1
    assert rc.execute_command("JSON.GET", k_json, "$.nested.ok") == "[true]"
    print(f"  PASS: Live slot {mslot} migration (node0 -> node1) for all 6 module types (BF/CF/CMS/TopK/T-Digest/JSON)")


def kv_list_to_dict(raw) -> dict:
    if isinstance(raw, dict):
        return raw
    return {raw[i]: raw[i + 1] for i in range(0, len(raw), 2)}


def test_search_cluster_phase66(nodes: list[redis.Redis], ports: list[int]) -> None:
    """Verify gemini-search Phase 66: topology discovery, Cluster Bus hello, and binary RPC PING/PONG."""
    t0 = time.time()
    deadline = t0 + 3.0
    discovered_all = False
    last_infos = []

    while time.time() < deadline:
        last_infos = [kv_list_to_dict(n.execute_command("FT._DEBUG", "CLUSTER")) for n in nodes]
        ok = True
        for info in last_infos:
            if (
                info.get("mode") != "cluster"
                or info.get("rpc_server_running") != 1
                or info.get("scatter_enabled") != 1
                or info.get("master_count") != 3
                or info.get("cluster_size") != 3
            ):
                ok = False
                break
            node_entries = [kv_list_to_dict(x) for x in info.get("nodes", [])]
            if len(node_entries) != 3 or any(
                ne.get("discovered") != 1 or int(ne.get("rpc_port", 0)) <= 0 for ne in node_entries
            ):
                ok = False
                break
        if ok:
            discovered_all = True
            break
        time.sleep(0.05)

    elapsed_ms = (time.time() - t0) * 1000.0
    assert discovered_all, f"Search cluster RPC discovery timed out; last state: {last_infos}"

    # Verify each node's discovered rpc_port table matches actual bound ports on all peers
    my_rpc_by_id = {info["my_node_id"]: int(info["my_rpc_port"]) for info in last_infos}
    assert len(my_rpc_by_id) == 3
    for idx, info in enumerate(last_infos):
        assert int(info["my_rpc_port"]) > 0
        assert int(info["my_redis_port"]) == ports[idx]
        for raw_ne in info["nodes"]:
            ne = kv_list_to_dict(raw_ne)
            assert ne["role"] == "master"
            assert int(ne["healthy"]) == 1
            assert int(ne["discovered"]) == 1
            assert int(ne["rpc_port"]) == my_rpc_by_id[ne["node_id"]]

    print(
        f"  PASS: gemini-search Phase 66 Cluster Bus topology & RPC port discovery "
        f"({elapsed_ms:.1f}ms, ports={list(my_rpc_by_id.values())})"
    )

    # Verify full-mesh binary RPC PING/PONG from every node to all remote peers
    for idx, n in enumerate(nodes):
        assert n.execute_command("FT._DEBUG") == "GeminiSearch OK"
        pong_raw = n.execute_command("FT._DEBUG", "CLUSTER", "PING", "2000")
        assert len(pong_raw) == 2, f"Expected 2 remote peer pongs from node{idx}, got {pong_raw}"
        for entry_raw in pong_raw:
            entry = kv_list_to_dict(entry_raw)
            assert entry["status"] == "OK", f"Node{idx} RPC ping failed: {entry}"
            assert int(entry["rpc_port"]) == my_rpc_by_id[entry["node_id"]]
            assert entry["error"] == ""

    # Verify server/client RPC counters incremented
    after_info = kv_list_to_dict(nodes[0].execute_command("FT._DEBUG", "CLUSTER"))
    assert int(after_info["rpc_server_requests_handled"]) >= 2
    assert int(after_info["rpc_client_requests_succeeded"]) >= 2
    print("  PASS: gemini-search Phase 66 full-mesh binary RPC PING/PONG (6/6 peer links OK)")

    # Verify FT.CONFIG CLUSTER_* dynamic toggle & validation
    assert nodes[0].execute_command("FT.CONFIG", "SET", "CLUSTER_ENABLED", "0") == "OK"
    disabled_info = kv_list_to_dict(nodes[0].execute_command("FT._DEBUG", "CLUSTER"))
    assert int(disabled_info["cluster_enabled"]) == 0
    assert int(disabled_info["scatter_enabled"]) == 0

    assert nodes[0].execute_command("FT.CONFIG", "SET", "CLUSTER_ENABLED", "1") == "OK"
    enabled_info = kv_list_to_dict(nodes[0].execute_command("FT._DEBUG", "CLUSTER"))
    assert int(enabled_info["cluster_enabled"]) == 1
    assert int(enabled_info["scatter_enabled"]) == 1

    for bad_cmd in (
        ("FT.CONFIG", "SET", "CLUSTER_ENABLED", "invalid"),
        ("FT.CONFIG", "SET", "CLUSTER_QUERY_TIMEOUT_MS", "0"),
        ("FT.CONFIG", "SET", "CLUSTER_RPC_PORT_OFFSET", "60000"),
        ("FT.CONFIG", "SET", "CLUSTER_MAX_SCATTER_LIMIT", "-1"),
    ):
        try:
            nodes[0].execute_command(*bad_cmd)
            raise AssertionError(f"Expected ResponseError for {bad_cmd}")
        except ResponseError:
            pass
    print("  PASS: gemini-search Phase 66 FT.CONFIG CLUSTER_* parameters & dynamic toggle")


def test_search_cluster_phase67(
    rc: RedisCluster,
    nodes: list[redis.Redis],
    procs: list[subprocess.Popen],
    ports: list[int],
    modules: list[str],
    workdir: str,
) -> None:
    """Verify gemini-search Phase 67: DDL prepare/commit and abort, aux_save2 restart recovery, and 4th-node sync."""
    # 1. Pre-populate Hash and JSON docs across all 3 shards BEFORE FT.CREATE
    t0, _ = find_tag_in_slot_range(nodes[0], 0, 5460)
    t1, _ = find_tag_in_slot_range(nodes[0], 5461, 10922)
    t2, _ = find_tag_in_slot_range(nodes[0], 10923, 16383)

    v0 = struct.pack("<4f", 1.0, 0.0, 0.0, 0.0)
    v1 = struct.pack("<4f", 0.0, 1.0, 0.0, 0.0)
    v2 = struct.pack("<4f", 0.0, 0.0, 1.0, 0.0)

    nodes_raw = node_clients(ports, decode_responses=False, protocol=2)
    try:
        nodes_raw[0].hset(f"p67h:{{{t0}}}:1", mapping={"title": "redis cluster", "price": "10", "cat": "db", "vec": v0})
        nodes_raw[1].hset(f"p67h:{{{t1}}}:2", mapping={"title": "vector hnsw", "price": "20", "cat": "ai", "vec": v1})
        nodes_raw[2].hset(f"p67h:{{{t2}}}:3", mapping={"title": "search engine", "price": "30", "cat": "db", "vec": v2})
    finally:
        for nr in nodes_raw:
            nr.close()

    rc.execute_command("JSON.SET", f"p67j:{{{t0}}}:1", "$", '{"name":"alpha","score":11}')
    rc.execute_command("JSON.SET", f"p67j:{{{t1}}}:2", "$", '{"name":"beta","score":22}')
    rc.execute_command("JSON.SET", f"p67j:{{{t2}}}:3", "$", '{"name":"gamma","score":33}')

    # Malformed fields on remote shards must be visible from every coordinator.
    assert nodes[0].execute_command(
        "FT.CREATE", "bad_json", "ON", "JSON", "PREFIX", "1", "badj:",
        "SCHEMA", "$.name", "AS", "name", "TEXT",
        "$.v", "AS", "v", "VECTOR", "FLAT", "6", "TYPE", "FLOAT32", "DIM", "4", "DISTANCE_METRIC", "L2",
        "$.g", "AS", "g", "GEO", "$.s", "AS", "s", "GEOSHAPE", "FLAT",
    ) == "OK"
    for tag, doc in [(t0, '{"name":"missing","v":null}'),
                     (t1, '{"name":"short","v":[1,2],"g":{},"s":[]}'),
                     (t2, '{"name":"invalid","v":["a","b","c","d"],"g":"bad"}')]:
        rc.execute_command("JSON.SET", f"badj:{{{tag}}}", "$", doc)
    for node in nodes:
        info = kv_list_to_dict(node.execute_command("FT.INFO", "bad_json"))
        counts = kv_list_to_dict(info["field_indexing_failures"])
        assert counts == {"VECTOR": 2, "GEO": 2, "GEOSHAPE": 1, "JSON": 0}, counts
        assert int(info["hash_indexing_failures"]) == 5, info
    nodes[0].execute_command("FT.DROPINDEX", "bad_json")
    for tag in [t0, t1, t2]:
        rc.delete(f"badj:{{{tag}}}")

    # 2. FT.CREATE from node0 -> immediately visible & auto-indexed on ALL 3 nodes, NO bare DB key!
    assert nodes[0].execute_command(
        "FT.CREATE", "p67_hash", "ON", "HASH", "PREFIX", "1", "p67h:",
        "SCHEMA", "title", "TEXT", "price", "NUMERIC", "cat", "TAG",
        "vec", "VECTOR", "HNSW", "6", "TYPE", "FLOAT32", "DIM", "4", "DISTANCE_METRIC", "L2",
    ) == "OK"

    assert nodes[1].execute_command(
        "FT.CREATE", "p67_json", "ON", "JSON", "PREFIX", "1", "p67j:",
        "SCHEMA", "$.name", "AS", "name", "TEXT", "$.score", "AS", "score", "NUMERIC",
    ) == "OK"

    for idx, n in enumerate(nodes):
        listed = sorted(n.execute_command("FT._LIST"))
        assert listed == ["p67_hash", "p67_json"], f"Node{idx} FT._LIST mismatch: {listed}"
        # Obstacle 1 check: no bare GmSearch- DB keys on any shard (KEYS inspects local DB regardless of slot)
        assert n.execute_command("KEYS", "p67_hash") == []
        assert n.execute_command("KEYS", "p67_json") == []
        hinfo = kv_list_to_dict(n.execute_command("FT.INFO", "p67_hash"))
        jinfo = kv_list_to_dict(n.execute_command("FT.INFO", "p67_json"))
        # Phase 69: FT.INFO aggregates globally (3 total docs, 1 per shard in cluster_shards)
        assert int(hinfo["num_docs"]) == 3, f"Node{idx} expected 3 global hash docs, got {hinfo}"
        assert int(jinfo["num_docs"]) == 3, f"Node{idx} expected 3 global json docs, got {jinfo}"
        h_shards = [kv_list_to_dict(s) for s in hinfo["cluster_shards"]]
        j_shards = [kv_list_to_dict(s) for s in jinfo["cluster_shards"]]
        assert len(h_shards) == 3 and all(int(s["num_docs"]) == 1 for s in h_shards), f"Bad h_shards: {h_shards}"
        assert len(j_shards) == 3 and all(int(s["num_docs"]) == 1 for s in j_shards), f"Bad j_shards: {j_shards}"
    assert rc.execute_command("EXISTS", "p67_hash") == 0
    assert rc.execute_command("EXISTS", "p67_json") == 0

    # 3. Broadcast FT.ALTER, FT.ALIAS*, FT.SYNUPDATE, FT.DICTADD across all 3 nodes
    assert nodes[2].execute_command("FT.ALTER", "p67_hash", "SCHEMA", "ADD", "brand", "TAG") == "OK"
    assert nodes[0].execute_command("FT.ALIASADD", "p67_alias", "p67_hash") == "OK"
    assert nodes[1].execute_command("FT.SYNUPDATE", "p67_hash", "g1", "fast", "quick") == "OK"
    assert nodes[2].execute_command("FT.DICTADD", "p67_dict", "redis", "gemini") == 2

    for idx, n in enumerate(nodes):
        syn = n.execute_command("FT.SYNDUMP", "p67_alias")
        syn_map = kv_list_to_dict(syn)
        assert syn_map.get("fast") == ["g1"] and syn_map.get("quick") == ["g1"], (
            f"Node{idx} syndump mismatch: {syn}"
        )
        dd = sorted(n.execute_command("FT.DICTDUMP", "p67_dict"))
        assert dd == ["gemini", "redis"], f"Node{idx} dictdump mismatch: {dd}"

    # 4. FT.ADD / FT.DEL rejected in multi-shard cluster mode
    for bad in (
        ("FT.ADD", "p67_hash", "doc:bad", "FIELDS", "title", "x"),
        ("FT.DEL", "p67_hash", f"doc:{{{t0}}}:bad"),
    ):
        try:
            nodes[0].execute_command(*bad)
            raise AssertionError(f"Expected ResponseError for {bad} in cluster mode")
        except ResponseError as e:
            assert "not supported in cluster mode" in str(e), f"Unexpected error: {e}"
    print("  PASS: gemini-search Phase 67 DDL broadcast (CREATE/ALTER/ALIAS/SYN/DICT) & no-bare-key isolation")

    # A queued prepare that arrives after timeout must never execute a write.
    def epoch(node):
        return int(kv_list_to_dict(node.execute_command("FT._DEBUG", "CLUSTER"))["schema_epoch"])

    before = [epoch(n) for n in nodes]
    nodes[0].execute_command("FT.CONFIG", "SET", "CLUSTER_QUERY_TIMEOUT_MS", "100")
    try:
        with paused_node(procs[2]):
            try:
                nodes[0].execute_command("FT.DICTADD", "p67_dict", "late")
                raise AssertionError("expected prepare timeout")
            except ResponseError as e:
                assert "cluster DDL failed" in str(e), e
    finally:
        nodes[0].execute_command("FT.CONFIG", "SET", "CLUSTER_QUERY_TIMEOUT_MS", "5000")
    time.sleep(0.25)
    for n in nodes:
        assert "late" not in n.execute_command("FT.DICTDUMP", "p67_dict")
    assert [epoch(n) for n in nodes] == before
    print("  PASS: late DDL prepare cannot change the schema or advance its epoch")

    # A slow but successful prepare must leave a full RPC budget for commit.
    nodes[0].execute_command("FT.CONFIG", "SET", "CLUSTER_QUERY_TIMEOUT_MS", "1000")
    try:
        with paused_node(procs[2], resume_after=0.75):
            assert nodes[0].execute_command("FT.DICTADD", "p67_delayed", "committed") == 1
    finally:
        nodes[0].execute_command("FT.CONFIG", "SET", "CLUSTER_QUERY_TIMEOUT_MS", "5000")
    assert all(n.execute_command("FT.DICTDUMP", "p67_delayed") == ["committed"] for n in nodes)
    assert len({epoch(n) for n in nodes}) == 1

    # Scatter inherits the cluster timeout even when local TIMEOUT is tiny.
    nodes[0].execute_command("FT.CONFIG", "SET", "TIMEOUT", "1")
    try:
        for options in [(), ("TIMEOUT", "0")]:
            with paused_node(procs[2], resume_after=0.65):
                result = nodes[0].execute_command("FT.SEARCH", "p67_hash", "*", "NOCONTENT", *options)
                assert result[0] >= 3, result
    finally:
        nodes[0].execute_command("FT.CONFIG", "SET", "TIMEOUT", "500")

    # Equal epochs can hide divergent snapshots. Reconcile from the lowest primary ID.
    for n in nodes:
        n.execute_command("FT.CONFIG", "SET", "CLUSTER_ENABLED", "0")
    names = [n.execute_command("CLUSTER", "MYID") for n in nodes]
    for n, name in zip(nodes, names):
        assert n.execute_command("FT.DICTADD", "p67_diverged", name) == 1
    assert len({epoch(n) for n in nodes}) == 1
    for n in nodes:
        n.execute_command("FT.CONFIG", "SET", "CLUSTER_ENABLED", "1")
    deadline = time.monotonic() + 12
    while time.monotonic() < deadline:
        if all(n.execute_command("FT.DICTDUMP", "p67_diverged") == [min(names)] for n in nodes):
            break
        time.sleep(0.1)
    else:
        raise AssertionError("equal-epoch schema digest mismatch was not repaired")
    print("  PASS: equal-epoch schema sync converged")

    # 5. A pre-existing conflict prevents all DDL mutations in the prepare phase.
    assert nodes[2].execute_command("FT.CONFIG", "SET", "CLUSTER_ENABLED", "0") == "OK"
    assert nodes[2].execute_command(
        "FT.CREATE", "p67_conflict", "ON", "HASH", "PREFIX", "1", "cf:", "SCHEMA", "a", "TEXT"
    ) == "OK"
    assert nodes[2].execute_command("FT.CONFIG", "SET", "CLUSTER_ENABLED", "1") == "OK"

    try:
        nodes[0].execute_command(
            "FT.CREATE", "p67_conflict", "ON", "HASH", "PREFIX", "1", "cf:", "SCHEMA", "a", "TEXT"
        )
        raise AssertionError("Expected conflict DDL error from node2")
    except ResponseError as e:
        assert "index already exists" in str(e) or "cluster DDL failed" in str(e)

    for command in (
        ("FT.ALTER", "p67_hash", "SCHEMA", "ADD", "aborted", "TAG"),
        ("FT.ALIASDEL", "p67_alias"),
        ("FT.ALIASUPDATE", "p67_alias", "p67_json"),
        ("FT.SYNUPDATE", "p67_hash", "rejected", "bad"),
        ("FT.DICTADD", "p67_dict", "bad"),
        ("FT.DICTDEL", "p67_dict", "redis"),
        ("FT.DROPINDEX", "p67_hash"),
    ):
        try:
            nodes[0].execute_command(*command)
            raise AssertionError(f"unexpected commit: {command}")
        except ResponseError as e:
            assert "cluster DDL failed" in str(e), e
    for n in nodes:
        assert "p67_hash" in n.execute_command("FT._LIST")
        assert sorted(n.execute_command("FT.DICTDUMP", "p67_dict")) == ["gemini", "redis"]
        assert kv_list_to_dict(n.execute_command("FT.SYNDUMP", "p67_alias")).get("fast") == ["g1"]
    # Node0 and Node1 must not have created p67_conflict.
    assert "p67_conflict" not in nodes[0].execute_command("FT._LIST")
    assert "p67_conflict" not in nodes[1].execute_command("FT._LIST")

    # Clean up simulated local conflict on node2
    assert nodes[2].execute_command("FT.CONFIG", "SET", "CLUSTER_ENABLED", "0") == "OK"
    assert nodes[2].execute_command("FT.DROPINDEX", "p67_conflict") == "OK"
    assert nodes[2].execute_command("FT.CONFIG", "SET", "CLUSTER_ENABLED", "1") == "OK"
    print("  PASS: gemini-search Phase 67 two-phase DDL abort on shard conflict")

    # A finite FLOAT32 vector can produce an infinite inner product. The remote
    # coordinator must return the same distance as the node owning the key.
    nodes[0].execute_command("FT.CREATE", "p67_ip", "ON", "HASH", "PREFIX", 1, "p67ip:",
                             "SCHEMA", "v", "VECTOR", "FLAT", 6, "TYPE", "FLOAT32",
                             "DIM", 2, "DISTANCE_METRIC", "IP")
    ip_key = f"p67ip:{{{t1}}}:1"
    ip_vec = struct.pack("<ff", 1e20, 0.0)
    nodes[1].hset(ip_key, "v", ip_vec)
    for coordinator in (nodes[1], nodes[0]):
        result = coordinator.execute_command(
            "FT.SEARCH", "p67_ip", "@v:[VECTOR_RANGE 1 $v]=>{$YIELD_DISTANCE_AS: d}",
            "PARAMS", 2, "v", ip_vec, "RETURN", 1, "d", "DIALECT", 2)
        assert result[:2] == [1, ip_key] and float(result[2][1]) == float("-inf"), result
    nodes[0].execute_command("FT.DROPINDEX", "p67_ip", "DD")
    print("  PASS: local and remote VECTOR_RANGE preserve infinite IP distance")

    # 6. Node1 SAVE + restart -> verify AUX v7 restores Schema, HNSW & local docs
    # Use the node being restarted. Rebuilding from all keys would
    # silently make :old eligible for DROPINDEX DD.
    skip_prefix = f"skip:{{{t1}}}:"
    for source in ("HASH", "JSON"):
        prefix = skip_prefix + source
        def write_key(suffix):
            if source == "HASH":
                nodes[1].hset(prefix + suffix, "t", "apple")
            else:
                nodes[1].execute_command("JSON.SET", prefix + suffix, "$", '{"t":"apple"}')
        write_key(":old")
        schema = ["t", "TEXT"] if source == "HASH" else ["$.t", "AS", "t", "TEXT"]
        nodes[0].execute_command("FT.CREATE", "skip_" + source, "ON", source, "PREFIX", 1, prefix,
                                 "SKIPINITIALSCAN", "STOPWORDS", 1, "apple", "SCHEMA", *schema)
        write_key(":new")
    assert nodes[1].save() is True
    nodes[1].close()
    stop_node(procs[1])

    procs[1] = start_cluster_node(ports[1], modules, os.path.join(workdir, "node1"))
    nodes[1] = node_client(protocol=2, host="127.0.0.1", port=ports[1], decode_responses=True)

    # Wait briefly for node1 to rejoin cluster_state:ok and rediscover peers
    deadline = time.time() + 10.0
    while time.time() < deadline:
        info = nodes[1].execute_command("CLUSTER", "INFO")
        dbg = kv_list_to_dict(nodes[1].execute_command("FT._DEBUG", "CLUSTER"))
        if "cluster_state:ok" in info and int(dbg.get("master_count", 0)) == 3:
            nes = [kv_list_to_dict(x) for x in dbg.get("nodes", [])]
            if len(nes) == 3 and all(int(ne.get("discovered", 0)) == 1 for ne in nes):
                break
        time.sleep(0.05)

    for source in ("HASH", "JSON"):
        idx = "skip_" + source
        prefix = skip_prefix + source
        deadline = time.monotonic() + 5
        while True:
            hits = nodes[1].execute_command("FT.SEARCH", idx, "*", "NOCONTENT")
            if hits[0] or time.monotonic() > deadline:
                break
            time.sleep(0.05)
        assert hits == [1, prefix + ":new"], hits
        assert nodes[0].execute_command("FT.AGGREGATE", idx, "apple", "VERBATIM")[0] == 1
        nodes[1].execute_command("FT.DROPINDEX", idx, "DD")
        assert nodes[1].exists(prefix + ":old") and not nodes[1].exists(prefix + ":new")
        nodes[1].delete(prefix + ":old")
    print("  PASS: cluster SKIPINITIALSCAN membership and DD after restart")

    assert sorted(nodes[1].execute_command("FT._LIST")) == ["p67_hash", "p67_json"]
    n1_id = nodes[1].execute_command("CLUSTER", "MYID")
    n1_hinfo = kv_list_to_dict(nodes[1].execute_command("FT.INFO", "p67_hash"))
    n1_hshards = {kv_list_to_dict(s)["node_id"]: int(kv_list_to_dict(s)["num_docs"]) for s in n1_hinfo["cluster_shards"]}
    assert int(n1_hinfo["num_docs"]) == 3 and n1_hshards.get(n1_id) == 1, f"Restarted node1 lost hash doc: {n1_hinfo}"
    # ON JSON recovery triggers right after cluster_state:ok (<= 50ms timer)
    n1_jinfo = {}
    n1_jshards = {}
    j_deadline = time.time() + 2.0
    while time.time() < j_deadline:
        n1_jinfo = kv_list_to_dict(nodes[1].execute_command("FT.INFO", "p67_json"))
        n1_jshards = {kv_list_to_dict(s)["node_id"]: int(kv_list_to_dict(s)["num_docs"]) for s in n1_jinfo["cluster_shards"]}
        if not n1_jinfo["indexing"]:
            break
        time.sleep(0.05)
    assert not n1_jinfo["indexing"], n1_jinfo
    assert int(n1_jinfo["num_docs"]) == 3 and n1_jshards.get(n1_id) == 1, f"Restarted node1 lost json doc: {n1_jinfo}"
    assert sorted(nodes[1].execute_command("FT.DICTDUMP", "p67_dict")) == ["gemini", "redis"]
    assert "fast" in nodes[1].execute_command("FT.SYNDUMP", "p67_alias")
    # Verify HNSW KNN still works on restarted node1 (deserialized directly from aux_save2)
    n1_raw = node_client(protocol=2, host="127.0.0.1", port=ports[1], decode_responses=False)
    try:
        knn = n1_raw.execute_command(
            "FT.SEARCH", "p67_hash", "*=>[KNN 1 @vec $qv]", "PARAMS", "2", "qv", v1, "NOCONTENT", "DIALECT", "2"
        )
        args = ["*=>[KNN 1 @vec $qv]", "PARAMS", 2, "qv", v1, "NOCONTENT"]
        profile = n1_raw.execute_command("FT.PROFILE", "p67_hash", "SEARCH", "QUERY", *args)
        assert profile[0] == knn[1:], profile
        page = n1_raw.execute_command("FT.PROFILE", "p67_hash", "SEARCH", "QUERY", *args, "LIMIT", 1, 1)
        assert page[0] == [], page
        scored = n1_raw.execute_command(
            "FT.SEARCH", "p67_hash", "@vec:[VECTOR_RANGE 5 $qv]=>{$YIELD_DISTANCE_AS: dist}",
            "PARAMS", 2, "qv", v1, "WITHSCORES", "RETURN", 3, "dist", "AS", "distance")
        assert scored[0] == 3, scored
        for i in range(1, len(scored), 3):
            assert len(scored[i + 2]) == 2 and scored[i + 2][0] == b"distance", scored
            assert float(scored[i + 2][1]) == (0 if scored[i] == knn[1] else 2), scored
        assert knn[0] == 1 and knn[1] == f"p67h:{{{t1}}}:2".encode(), f"Unexpected KNN after restart: {knn}"
    finally:
        n1_raw.close()
    print("  PASS: gemini-search Phase 67 node1 SAVE + restart AUX v7 + HNSW recovery")

    # 7. Dynamic 4th node join -> automatic kRpcSchemaSyncReq/Resp self-healing
    port4 = cluster_ports(1)[0]
    proc4 = start_cluster_node(port4, modules, os.path.join(workdir, "node3"))
    node4 = node_client(protocol=2, host="127.0.0.1", port=port4, decode_responses=True)
    node4_id = node4.execute_command("CLUSTER", "MYID")
    try:
        node4.execute_command("CLUSTER", "MEET", "127.0.0.1", ports[0], bus_port(ports[0]))
        deadline = time.time() + 10.0
        synced = False
        while time.time() < deadline:
            try:
                listed4 = sorted(node4.execute_command("FT._LIST"))
                if listed4 == ["p67_hash", "p67_json"]:
                    dd4 = sorted(node4.execute_command("FT.DICTDUMP", "p67_dict"))
                    syn4 = node4.execute_command("FT.SYNDUMP", "p67_alias")
                    if dd4 == ["gemini", "redis"] and "fast" in syn4:
                        synced = True
                        break
            except Exception:
                pass
            time.sleep(0.1)
        assert synced, f"4th node failed to auto-sync schema; FT._LIST={node4.execute_command('FT._LIST')}"
        print("  PASS: gemini-search Phase 67 dynamic 4th-node join automatic SchemaSync self-healing")

        # A restricted coordinator user cannot authorize deletes on remote shards.
        nodes[0].execute_command("ACL", "SETUSER", "localdrop", "reset", "on", "nopass",
                                 "+ft.dropindex", f"~p67h:{{{t0}}}:*")
        try:
            with node_client(protocol=2, host="127.0.0.1", port=ports[0],
                             username="localdrop", password="unused") as restricted:
                try:
                    restricted.execute_command("FT.DROPINDEX", "p67_hash", "DD")
                    raise AssertionError("Restricted cluster DD was accepted")
                except redis.exceptions.NoPermissionError as err:
                    assert "write access to all keys" in str(err), str(err)
            for n in nodes + [node4]:
                assert "p67_hash" in n.execute_command("FT._LIST")
        finally:
            nodes[0].execute_command("ACL", "DELUSER", "localdrop")

        # The fourth primary owns no slots and receives no scatter traffic.
        for index in ("tmp_live", "tmp_idle"):
            nodes[0].execute_command("FT.CREATE", index, "ON", "HASH", "PREFIX", "1", "tmp:",
                                     "TEMPORARY", "2", "SCHEMA", "title", "TEXT")
        participants = nodes + [node4]
        until = time.monotonic() + 6
        while time.monotonic() < until:
            nodes[1].execute_command("FT.SEARCH", "tmp_live", "*", "NOCONTENT")
            time.sleep(0.25)
        for n in participants:
            names = n.execute_command("FT._LIST")
            assert "tmp_live" in names and "tmp_idle" not in names, names
        nodes[0].execute_command("FT.DROPINDEX", "tmp_live")

        # 8. Broadcast FT.DROPINDEX DD across all masters (including 4th node)
        assert nodes[0].execute_command("FT.DROPINDEX", "p67_hash", "DD") == "OK"
        assert nodes[0].execute_command("FT.DROPINDEX", "p67_json") == "OK"
        for idx, n in enumerate(nodes + [node4]):
            assert n.execute_command("FT._LIST") == [], f"Node{idx} still has indices after DROPINDEX"
        assert nodes[0].execute_command("EXISTS", f"p67h:{{{t0}}}:1") == 0
        assert nodes[1].execute_command("EXISTS", f"p67h:{{{t1}}}:2") == 0
        assert nodes[2].execute_command("EXISTS", f"p67h:{{{t2}}}:3") == 0
        print("  PASS: gemini-search Phase 67 FT.DROPINDEX DD broadcast across all shards")
    finally:
        node4.close()
        stop_node(proc4)
        for n in nodes:
            try:
                n.execute_command("CLUSTER", "FORGET", node4_id)
            except Exception:
                pass


def start_standalone_node(port: int, modules: list[str], node_dir: str) -> subprocess.Popen:
    os.makedirs(node_dir, exist_ok=True)
    cmd = [
        (os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or os.environ.get("REDIS_SERVER") or "valkey-server"),
        "--port", str(port),
        "--bind", "127.0.0.1",
        "--dir", node_dir,
        "--dbfilename", f"dump-{port}.rdb",
        "--save", "",
        "--loglevel", "warning",
    ]
    for m in modules:
        cmd.extend(["--loadmodule", os.path.abspath(m)])
    return start_node(cmd, port, node_dir)


def make_unit_vec(dim: int, seed: int) -> bytes:
    rng = random.Random(seed)
    vals = [rng.gauss(0.0, 1.0) for _ in range(dim)]
    norm = math.sqrt(sum(x * x for x in vals)) or 1.0
    vals = [x / norm for x in vals]
    return struct.pack(f"<{dim}f", *vals)


def check_cluster_search_replies(resp2, resp3, vector: bytes) -> None:
    # Assert the wire contract independently of the standalone encoder.
    def expect(args, flat, rows):
        command = ("FT.SEARCH", "p68_hash", *args)
        got = resp2.execute_command(*command)
        assert got == flat, (args[0], got)
        got = resp3.execute_command(*command)
        assert got == {b"total_results": flat[0], b"results": rows, b"warning": []}, (args[0], got)
        return got[b"results"]

    flags = ("SORTBY", "sku", "ASC", "WITHSORTKEYS", "WITHPAYLOADS")
    score = ("WITHSCORES", "SCORER", "DOCSCORE", "EXPLAINSCORE")
    first, sku = b"p68h:0001", b"sku_boo_0001"
    expect(("*", *flags, *score, "LIMIT", 0, 0), [2000], [])
    expect(("@price:[-5 -1]", *flags), [0], [])
    expect(("*", *flags, "NOCONTENT", "LIMIT", 0, 1), [2000, first, sku, None],
           [{b"id": first, b"sortkey": sku, b"payload": None}])
    hits = expect(("*", *flags, *score, "RETURN", 3, "sku", "AS", "code", "LIMIT", 0, 1),
                  [2000, first, [b"1.000000", [b"DOCSCORE(score=1.000000)"]], None, [b"code", sku]],
                  [{b"id": first, b"score": 1.0, b"payload": None, b"extra_attributes": {b"code": sku}}])
    assert isinstance(hits[0][b"score"], float), hits

    # KNN suppresses both row-level scores and sort keys. Its distance is a projected field.
    knn = ("*=>[KNN 1 @v_flat $v AS d]", "PARAMS", 2, "v", vector, *flags)
    doc = b"p68h:0042"
    expect((*knn, "NOCONTENT"), [1, doc, None], [{b"id": doc, b"payload": None}])
    fields = [b"d", b"0.000000", b"__score_explanation", b"DOCSCORE(score=0.000000)"]
    expect((*knn, *score, "RETURN", 1, "d"), [1, doc, None, fields],
           [{b"id": doc, b"payload": None, b"extra_attributes": dict(zip(fields[::2], fields[1::2]))}])

    for client in (resp2, resp3):
        # PROFILE reports IDs and per-shard statistics, even when search asks for row metadata.
        ids, stats = client.execute_command("FT.PROFILE", "p68_hash", "SEARCH", "QUERY", "*", *flags, "LIMIT", 0, 1)
        info = kv_list_to_dict(stats)
        assert ids == [first] and info[b"total_docs"] == 2000 and len(info[b"shards"]) == 3, (ids, info)
        try:
            client.execute_command("FT.SEARCH", "p68_hash", "@title:[1 2]", "LIMIT", 0, 0)
        except ResponseError as exc:
            assert "cluster shard query failed" in str(exc) and "field is not a NUMERIC field" in str(exc), exc
        else:
            raise AssertionError("A failed shard query returned a count")


def test_search_cluster_phase68_golden_parity(
    rc: RedisCluster,
    nodes: list[redis.Redis],
    ports: list[int],
    modules: list[str],
    workdir: str,
) -> None:
    """Phase 68 golden parity: 3,000 identical Hash+JSON+128d/768d vector docs on Standalone vs 3-node Cluster."""
    sa_port = cluster_ports(1)[0]
    sa_proc = start_standalone_node(sa_port, modules, os.path.join(workdir, "standalone_p68"))
    sa = node_client(protocol=2, host="127.0.0.1", port=sa_port, decode_responses=True)
    sa_raw = node_client(protocol=2, host="127.0.0.1", port=sa_port, decode_responses=False)
    rc_raw = cluster_client(protocol=2, host="127.0.0.1", port=ports[0], decode_responses=False)
    nodes_raw = node_clients(ports, decode_responses=False, protocol=2)
    try:
        # 1. Create identical schemas on Standalone and 3-node Cluster
        hash_schema = [
            "FT.CREATE", "p68_hash", "ON", "HASH", "PREFIX", "1", "p68h:",
            "SCHEMA",
            "title", "TEXT", "WEIGHT", "2.0",
            "body", "TEXT",
            "cat", "TAG",
            "price", "NUMERIC", "SORTABLE",
            "sku", "TEXT", "SORTABLE",
            "loc", "GEO",
            "v_flat", "VECTOR", "FLAT", "6", "TYPE", "FLOAT32", "DIM", "128", "DISTANCE_METRIC", "L2",
            "v_hnsw", "VECTOR", "HNSW", "10", "TYPE", "FLOAT32", "DIM", "128", "DISTANCE_METRIC", "COSINE",
            "M", "16", "EF_CONSTRUCTION", "128",
            "v_sq8", "VECTOR", "HNSW", "12", "TYPE", "FLOAT32", "DIM", "128", "DISTANCE_METRIC", "L2",
            "QUANTIZATION", "SQ8", "M", "16", "EF_CONSTRUCTION", "128",
            "v_bq", "VECTOR", "HNSW", "16", "TYPE", "FLOAT32", "DIM", "128", "DISTANCE_METRIC", "COSINE",
            "QUANTIZATION", "BQ", "RERANK", "FP16", "OVERSAMPLE", "8", "M", "16", "EF_CONSTRUCTION", "128",
        ]
        json_schema = [
            "FT.CREATE", "p68_json", "ON", "JSON", "PREFIX", "1", "p68j:",
            "SCHEMA",
            "$.title", "AS", "title", "TEXT",
            "$.cat", "AS", "cat", "TAG",
            "$.price", "AS", "price", "NUMERIC", "SORTABLE",
            "$.rating", "AS", "rating", "NUMERIC", "SORTABLE",
        ]
        vec768_schema = [
            "FT.CREATE", "p68_v768", "ON", "HASH", "PREFIX", "1", "p68v:",
            "SCHEMA",
            "cat", "TAG",
            "emb", "VECTOR", "HNSW", "10", "TYPE", "FLOAT32", "DIM", "768", "DISTANCE_METRIC", "COSINE",
            "M", "16", "EF_CONSTRUCTION", "100",
        ]

        for schema_cmd in (hash_schema, json_schema, vec768_schema):
            assert sa.execute_command(*schema_cmd) == "OK"
            assert nodes[0].execute_command(*schema_cmd) == "OK"

        # 2. Populate 3,000 identical docs (2,000 Hash + 1,000 JSON) + 64 x 768d docs
        cats = ["electronics", "books", "garden", "sports", "toys"]
        adjs = ["fast", "compact", "durable", "smart", "classic", "modern", "portable", "quiet"]
        nouns = ["router", "engine", "sensor", "widget", "camera", "speaker", "battery", "display"]

        # Store a few known vectors for KNN / VECTOR_RANGE queries
        saved_v128: dict[int, bytes] = {}
        saved_v768: dict[int, bytes] = {}

        sa_pipe = sa_raw.pipeline(transaction=False)
        for i in range(2000):
            key = f"p68h:{i:04d}"
            cat = cats[i % len(cats)]
            adj = adjs[i % len(adjs)]
            noun = nouns[(i // len(adjs)) % len(nouns)]
            title = f"{adj} {noun} model{i % 25}"
            body = (
                f"high performance {adj} {noun} built for distributed redis search cluster "
                f"batch{i % 10} reliable low latency indexing"
            )
            price = str((i * 37) % 1000 + (i % 7) * 0.25)
            sku = f"sku_{cat[:3]}_{i:04d}"
            lon = -122.5 + (i % 50) * 0.01
            lat = 37.5 + ((i // 50) % 40) * 0.01
            v = make_unit_vec(128, 10000 + i)
            if i in (0, 42, 777):
                saved_v128[i] = v
            mapping = {
                b"title": title.encode(),
                b"body": body.encode(),
                b"cat": cat.encode(),
                b"price": price.encode(),
                b"sku": sku.encode(),
                b"loc": f"{lon:.4f},{lat:.4f}".encode(),
                b"v_flat": v,
                b"v_hnsw": v,
                b"v_sq8": v,
                b"v_bq": v,
            }
            sa_pipe.hset(key, mapping=mapping)
            rc_raw.hset(key, mapping=mapping)
            if (i + 1) % 250 == 0:
                sa_pipe.execute()
                sa_pipe = sa_raw.pipeline(transaction=False)
        sa_pipe.execute()

        # Check the wire type, including the async VECTOR_RANGE result path.
        sa3 = node_client(protocol=3, host="127.0.0.1", port=sa_port, decode_responses=False)
        threshold = sa.execute_command("FT.CONFIG", "GET", "ASYNC_MIN_DOCS")[0][1]
        try:
            for minimum in (9999, 1):
                sa.execute_command("FT.CONFIG", "SET", "ASYNC_MIN_DOCS", minimum)
                reply = sa3.execute_command(
                    "FT.SEARCH", "p68_hash", "@v_flat:[VECTOR_RANGE 0.01 $v]=>{$YIELD_DISTANCE_AS: d}",
                    "PARAMS", 2, "v", saved_v128[0], "WITHSCORES", "RETURN", 3, "d", "AS", "distance")
                hit = reply[b"results"][0]
                assert isinstance(hit[b"score"], float), hit
                assert float(hit[b"extra_attributes"][b"distance"]) == 0, hit
        finally:
            sa.execute_command("FT.CONFIG", "SET", "ASYNC_MIN_DOCS", threshold)
            sa3.close()

        sa_jpipe = sa.pipeline(transaction=False)
        for i in range(1000):
            key = f"p68j:{i:04d}"
            cat = cats[i % len(cats)]
            adj = adjs[i % len(adjs)]
            noun = nouns[i % len(nouns)]
            doc_json = (
                f'{{"title":"{adj} {noun} json{i % 20}","cat":"{cat}",'
                f'"price":{(i * 19) % 500},"rating":{(i % 50) / 10.0}}}'
            )
            sa_jpipe.execute_command("JSON.SET", key, "$", doc_json)
            rc.execute_command("JSON.SET", key, "$", doc_json)
            if (i + 1) % 250 == 0:
                sa_jpipe.execute()
                sa_jpipe = sa.pipeline(transaction=False)
        sa_jpipe.execute()

        for i in range(64):
            key = f"p68v:{i:03d}"
            v768 = make_unit_vec(768, 90000 + i)
            if i == 17:
                saved_v768[i] = v768
            mapping = {b"cat": cats[i % 2].encode(), b"emb": v768}
            sa_raw.hset(key, mapping=mapping)
            rc_raw.hset(key, mapping=mapping)

        # Verify all 3,000 docs landed across all 3 cluster shards (Phase 69 FT.INFO reports global + per-shard)
        h_info = kv_list_to_dict(nodes[0].execute_command("FT.INFO", "p68_hash"))
        j_info = kv_list_to_dict(nodes[1].execute_command("FT.INFO", "p68_json"))
        assert int(h_info["num_docs"]) == 2000, h_info
        assert int(j_info["num_docs"]) == 1000, j_info
        shard_hash_counts = [int(kv_list_to_dict(s)["num_docs"]) for s in h_info["cluster_shards"]]
        shard_json_counts = [int(kv_list_to_dict(s)["num_docs"]) for s in j_info["cluster_shards"]]
        assert sum(shard_hash_counts) == 2000 and all(c > 400 for c in shard_hash_counts), shard_hash_counts
        assert sum(shard_json_counts) == 1000 and all(c > 200 for c in shard_json_counts), shard_json_counts

        # Helper to compare standalone vs cluster exact RESP replies
        def assert_exact_parity(label: str, cmd_args: list, client_idx: int = 0, use_rc: bool = False):
            exp = sa_raw.execute_command(*cmd_args)
            if use_rc:
                got = rc_raw.execute_command(*cmd_args)
            else:
                got = nodes_raw[client_idx % 3].execute_command(*cmd_args)
            assert got == exp, f"Parity mismatch on '{label}':\n  expected={exp[:12]}\n  got     ={got[:12]}"

        # 3. Execute 32+ golden parity queries!
        q_idx = 0
        # (1-4) Pure counts (LIMIT 0 0) across Hash, JSON, filtered, and GEOFILTER
        assert_exact_parity("hash_count_all", ["FT.SEARCH", "p68_hash", "*", "LIMIT", "0", "0"], 0)
        assert_exact_parity("hash_count_tag", ["FT.SEARCH", "p68_hash", "@cat:{electronics|books}", "LIMIT", "0", "0"], 1)
        assert_exact_parity("json_count_all", ["FT.SEARCH", "p68_json", "*", "LIMIT", "0", "0"], 2)
        assert_exact_parity("hash_count_geofilter", ["FT.SEARCH", "p68_hash", "*", "GEOFILTER", "loc", "-122.4", "37.6", "15", "km", "LIMIT", "0", "0"], 0, use_rc=True)
        q_idx += 4

        # (5-12) SORTBY numeric ASC/DESC & string ASC/DESC with pagination, RETURN AS, WITHSORTKEYS, NOCONTENT
        assert_exact_parity("sort_price_asc_p1", ["FT.SEARCH", "p68_hash", "*", "SORTBY", "price", "ASC", "RETURN", "4", "title", "price", "AS", "cost", "LIMIT", "0", "15"], 0)
        assert_exact_parity("sort_price_desc_p2", ["FT.SEARCH", "p68_hash", "*", "SORTBY", "price", "DESC", "RETURN", "2", "title", "price", "LIMIT", "25", "15"], 1)
        assert_exact_parity("sort_price_deep", ["FT.SEARCH", "p68_hash", "*", "SORTBY", "price", "ASC", "NOCONTENT", "LIMIT", "1985", "20"], 2)
        assert_exact_parity("sort_price_oob", ["FT.SEARCH", "p68_hash", "*", "SORTBY", "price", "ASC", "NOCONTENT", "LIMIT", "2500", "10"], 0)
        assert_exact_parity("sort_sku_asc_withsortkeys", ["FT.SEARCH", "p68_hash", "@cat:{sports}", "SORTBY", "sku", "ASC", "WITHSORTKEYS", "RETURN", "1", "sku", "LIMIT", "10", "12"], 1)
        assert_exact_parity("sort_sku_desc_nocontent", ["FT.SEARCH", "p68_hash", "@cat:{garden}", "SORTBY", "sku", "DESC", "WITHSORTKEYS", "NOCONTENT", "LIMIT", "5", "10"], 2)
        assert_exact_parity("sort_filter_excl", ["FT.SEARCH", "p68_hash", "@cat:{electronics}", "FILTER", "price", "(100", "500", "SORTBY", "price", "ASC", "RETURN", "2", "cat", "price", "LIMIT", "0", "20"], 0, use_rc=True)
        assert_exact_parity("sort_geofilter_combo", ["FT.SEARCH", "p68_hash", "@cat:{books|toys}", "GEOFILTER", "loc", "-122.35", "37.65", "20", "km", "SORTBY", "price", "DESC", "RETURN", "2", "sku", "price", "LIMIT", "0", "15"], 1)
        q_idx += 8

        # (13-20) Full-text, phrase, boolean AND/OR/NOT, INFIELDS, INKEYS, HIGHLIGHT, SUMMARIZE, DOCSCORE+EXPLAINSCORE
        assert_exact_parity("text_sortby_hl", ["FT.SEARCH", "p68_hash", "fast router", "SORTBY", "sku", "ASC", "RETURN", "2", "title", "body", "HIGHLIGHT", "FIELDS", "1", "title", "TAGS", "<em>", "</em>", "LIMIT", "0", "10"], 2)
        assert_exact_parity("text_summarize_hl", ["FT.SEARCH", "p68_hash", "distributed cluster", "SORTBY", "sku", "ASC", "RETURN", "1", "body", "SUMMARIZE", "FIELDS", "1", "body", "FRAGS", "1", "LEN", "6", "SEPARATOR", "...", "HIGHLIGHT", "FIELDS", "1", "body", "LIMIT", "0", "8"], 0)
        assert_exact_parity("phrase_search", ["FT.SEARCH", "p68_hash", '"low latency indexing"', "SORTBY", "sku", "ASC", "NOCONTENT", "LIMIT", "0", "20"], 1)
        assert_exact_parity("bool_and_not", ["FT.SEARCH", "p68_hash", "@cat:{electronics} -@title:compact @price:[50 400]", "SORTBY", "price", "ASC", "RETURN", "2", "title", "price", "LIMIT", "0", "15"], 2)
        # All bodies contain "distributed redis search". Omitted SLOP and
        # SLOP 1 accept that gap, whereas SLOP 0 must reject it on every shard.
        for i, options in enumerate([[], ["SLOP", "0"], ["SLOP", "1"]]):
            args = ["FT.SEARCH", "p68_hash", "distributed search", *options, "LIMIT", "0", "0"]
            assert sa_raw.execute_command(*args)[0] == (0 if i == 1 else 2000)
            assert_exact_parity(f"slop_{i}", args, i)
        assert_exact_parity("infields_title", ["FT.SEARCH", "p68_hash", "smart", "INFIELDS", "1", "title", "SORTBY", "sku", "ASC", "NOCONTENT", "LIMIT", "0", "15"], 0)
        assert_exact_parity("inkeys_subset", ["FT.SEARCH", "p68_hash", "*", "INKEYS", "5", "p68h:0001", "p68h:0500", "p68h:1000", "p68h:1500", "p68h:1999", "SORTBY", "sku", "ASC", "RETURN", "1", "title"], 1)
        assert_exact_parity("docscore_withscores_explain", ["FT.SEARCH", "p68_hash", "fast engine", "WITHSCORES", "EXPLAINSCORE", "SCORER", "DOCSCORE", "RETURN", "1", "title", "LIMIT", "0", "10"], 2)
        assert_exact_parity("withscores_sortby_override", ["FT.SEARCH", "p68_hash", "smart camera", "WITHSCORES", "SCORER", "DOCSCORE", "SORTBY", "price", "ASC", "RETURN", "2", "title", "price", "LIMIT", "0", "10"], 0)
        q_idx += 8

        # (21-24) ON JSON queries (SORTBY, RETURN, HIGHLIGHT, FILTER, LIMIT)
        assert_exact_parity("json_sort_price_asc", ["FT.SEARCH", "p68_json", "@cat:{electronics}", "SORTBY", "price", "ASC", "RETURN", "3", "title", "price", "rating", "LIMIT", "0", "15"], 1)
        assert_exact_parity("json_sort_rating_desc", ["FT.SEARCH", "p68_json", "compact", "SORTBY", "rating", "DESC", "HIGHLIGHT", "FIELDS", "1", "title", "RETURN", "2", "title", "rating", "LIMIT", "5", "10"], 2)
        assert_exact_parity("json_filter_count", ["FT.SEARCH", "p68_json", "@cat:{books|sports}", "FILTER", "price", "100", "300", "LIMIT", "0", "0"], 0, use_rc=True)
        assert_exact_parity("json_return_alias", ["FT.SEARCH", "p68_json", "*", "SORTBY", "price", "DESC", "RETURN", "4", "title", "AS", "heading", "price", "LIMIT", "10", "10"], 1)
        q_idx += 4

        assert_exact_parity("scored_numeric_intersection", [
            "FT.SEARCH", "p68_hash", "*", "WITHSCORES", "NOCONTENT",
            "FILTER", "price", "(100", "500", "FILTER", "price", "200", "(400",
            "SORTBY", "sku", "ASC", "LIMIT", "0", "20",
        ], 2)
        q_idx += 1

        for scored in (False, True):
            assert_exact_parity(f"key_price_geo_intersection_{scored}", [
                "FT.SEARCH", "p68_hash", "*", "NOCONTENT", *(["WITHSCORES"] if scored else []),
                "INKEYS", "5", "p68h:0000", "p68h:0001", "p68h:0002", "p68h:0003", "p68h:1999",
                "FILTER", "price", "(0", "999", "GEOFILTER", "loc", "-122.5", "37.5", "2", "km",
                "SORTBY", "sku", "ASC",
            ], 1)
            q_idx += 1

        # (25-32) Vector KNN (FLAT, HNSW FP32, SQ8, BQ+Rerank, 768d HNSW, Filtered HNSW, KNN LIMIT 0 0, VECTOR_RANGE)
        qv42 = saved_v128[42]
        qv777 = saved_v128[777]
        qv768 = saved_v768[17]
        with node_client(protocol=3, host="127.0.0.1", port=ports[2]) as peer3:
            check_cluster_search_replies(nodes_raw[2], peer3, qv42)

        for label, options in [
            ("numeric", ["FILTER", "price", "(100", "500"]),
            ("geo", ["GEOFILTER", "loc", "-122.4", "37.6", "15", "km"]),
        ]:
            assert_exact_parity("knn_option_" + label, [
                "FT.SEARCH", "p68_hash", "*=>[KNN 10 @v_flat $qv]", "PARAMS", "2", "qv", qv42,
                *options, "NOCONTENT", "DIALECT", "2",
            ], 0)
        assert_exact_parity("knn_flat_128d", ["FT.SEARCH", "p68_hash", "*=>[KNN 10 @v_flat $qv AS dist]", "PARAMS", "2", "qv", qv42, "RETURN", "2", "title", "price", "DIALECT", "2"], 0)
        assert_exact_parity("knn_flat_limit_slice", ["FT.SEARCH", "p68_hash", "*=>[KNN 15 @v_flat $qv]", "PARAMS", "2", "qv", qv777, "NOCONTENT", "LIMIT", "3", "7", "DIALECT", "2"], 1)
        assert_exact_parity("knn_flat_limit_0_0", ["FT.SEARCH", "p68_hash", "*=>[KNN 12 @v_flat $qv]", "PARAMS", "2", "qv", qv42, "LIMIT", "0", "0", "DIALECT", "2"], 2)
        assert_exact_parity("knn_hnsw_fp32_128d", ["FT.SEARCH", "p68_hash", "*=>[KNN 5 @v_hnsw $qv EF_RUNTIME 128]", "PARAMS", "2", "qv", qv42, "RETURN", "1", "sku", "DIALECT", "2"], 0, use_rc=True)
        assert_exact_parity("knn_filtered_hnsw_phase65", ["FT.SEARCH", "p68_hash", "(@cat:{electronics|books|garden})=>[KNN 8 @v_hnsw $qv EF_RUNTIME 128]", "PARAMS", "2", "qv", qv42, "RETURN", "2", "cat", "sku", "DIALECT", "2"], 1)
        assert_exact_parity("knn_hnsw_768d", ["FT.SEARCH", "p68_v768", "*=>[KNN 5 @emb $qv EF_RUNTIME 64]", "PARAMS", "2", "qv", qv768, "RETURN", "1", "cat", "DIALECT", "2"], 2)

        # SQ8 and BQ+Rerank HNSW KNN: verify exact #1 match (distance ~0 to self) & valid top-5 across shards
        for vfield, extra in (("v_sq8", "EF_RUNTIME 128"), ("v_bq", "EF_RUNTIME 128 OVERSAMPLE 8")):
            res_c = nodes_raw[0].execute_command(
                "FT.SEARCH", "p68_hash", f"*=>[KNN 5 @{vfield} $qv {extra}]",
                "PARAMS", "2", "qv", qv42, "NOCONTENT", "DIALECT", "2",
            )
            assert res_c[0] == 5 and res_c[1] == b"p68h:0042", f"Unexpected {vfield} KNN: {res_c}"

        # VECTOR_RANGE with $YIELD_DISTANCE_AS
        assert_exact_parity(
            "vector_range_yield",
            ["FT.SEARCH", "p68_hash", "@v_flat:[VECTOR_RANGE 0.05 $qv]=>{$YIELD_DISTANCE_AS: vdist}",
             "PARAMS", "2", "qv", qv42, "SORTBY", "sku", "ASC", "RETURN", "1", "sku", "DIALECT", "2"],
            0,
        )
        q_idx += 9

        # Both first-phase planners must accept the boundary and reject an oversized prefix.
        limit_key = "CLUSTER_MAX_SCATTER_LIMIT"
        saved_limit = nodes[0].execute_command("FT.CONFIG", "GET", limit_key)[0][1]
        assert nodes[0].execute_command("FT.CONFIG", "SET", limit_key, "50") == "OK"
        try:
            for prefix in (("FT.SEARCH", "p68_hash"), ("FT.PROFILE", "p68_hash", "SEARCH", "QUERY")):
                page = nodes[0].execute_command(*prefix, "*", "NOCONTENT", "LIMIT", 40, 10)
                ids = page[1:] if prefix[0] == "FT.SEARCH" else page[0]
                assert len(ids) == 10, (prefix, ids)
                try:
                    nodes[0].execute_command(*prefix, "*", "LIMIT", 40, 11)
                except ResponseError as exc:
                    assert limit_key in str(exc), (prefix, exc)
                else:
                    raise AssertionError(f"{prefix} accepted a 51-hit prefix under a limit of 50")
        finally:
            nodes[0].execute_command("FT.CONFIG", "SET", limit_key, saved_limit)

        # WAND returns the full count independently of each shard's candidate cap.
        for size in (0, 1, 5):
            hits = nodes[0].execute_command("FT.SEARCH", "p68_hash", "@body:distributed",
                                            "WITHSCORES", "VERBATIM", "NOCONTENT", "LIMIT", 0, size)
            assert hits[0] == 2000 and len(hits) == 1 + size * 2, hits
        assert nodes[0].execute_command("FT.CONFIG", "SET", "MAXSEARCHRESULTS", 2) == "OK"
        try:
            assert_exact_parity("deep_page_under_result_cap", [
                "FT.SEARCH", "p68_hash", "*", "SORTBY", "sku", "NOCONTENT", "LIMIT", 10, 2])
        finally:
            nodes[0].execute_command("FT.CONFIG", "SET", "MAXSEARCHRESULTS", 1000000)
        assert nodes_raw[0].execute_command(
            "FT.SEARCH", "p68_hash", "*=>[KNN 1 @v_flat $q]", "PARAMS", 2, "q", qv42,
            "INKEYS", 1, "p68h:0777", "NOCONTENT") == [1, b"p68h:0777"]

        # Cleanup Phase 68 indices and their test documents so later slot-migration tests see clean slots
        for idx_name in ("p68_hash", "p68_json", "p68_v768"):
            assert nodes[0].execute_command("FT.DROPINDEX", idx_name, "DD") == "OK"

        print(
            f"  PASS: gemini-search Phase 68 golden parity ({q_idx} queries, 3,000 Hash+JSON + 128d/768d "
            f"FLAT/HNSW/SQ8/BQ/Filtered-HNSW/VECTOR_RANGE, 100% match vs standalone)"
        )
    finally:
        for nr in nodes_raw:
            nr.close()
        rc_raw.close()
        sa_raw.close()
        sa.close()
        stop_node(sa_proc)


def test_search_cluster_phase69(
    rc: RedisCluster,
    nodes: list[redis.Redis],
    ports: list[int],
    modules: list[str],
    workdir: str,
) -> None:
    """Phase 69: FT.HYBRID global RRF/LINEAR parity, 2-Phase BM25 DFS under 90% skew,
    FT.INFO (+ background indexing progress), FT.TAGVALS, FT.SPELLCHECK, FT.SUG*, FT.PROFILE."""
    print("[7/7] Testing gemini-search Phase 69 (FT.HYBRID, BM25 DFS, INFO/TAGVALS/SPELLCHECK/SUG/PROFILE)...")

    sa_port = cluster_ports(1)[0]
    sa_dir = os.path.join(workdir, "standalone_p69")
    sa_proc = start_standalone_node(sa_port, modules, sa_dir)
    sa = node_client(protocol=2, host="127.0.0.1", port=sa_port, decode_responses=True)
    sa_raw = node_client(protocol=2, host="127.0.0.1", port=sa_port, decode_responses=False)
    rc_raw = cluster_client(protocol=2, host="127.0.0.1", port=ports[0], decode_responses=False)
    nodes_raw = node_clients(ports, decode_responses=False, protocol=2)

    def parse_kv_list(flat):
        return {flat[i]: flat[i + 1] for i in range(0, len(flat), 2)}

    def parse_hybrid_rows(raw_resp, with_scores=True):
        """Returns (count, [(doc_id_str, score_float_or_None, fields_dict)])"""
        assert isinstance(raw_resp, list) and len(raw_resp) >= 1
        cnt = raw_resp[0]
        if len(raw_resp) == 1:
            return cnt, []
        rows = []
        i = 1
        while i < len(raw_resp):
            doc_id = raw_resp[i].decode() if isinstance(raw_resp[i], bytes) else str(raw_resp[i])
            i += 1
            fdict = {}
            score = None
            if i < len(raw_resp) and isinstance(raw_resp[i], list):
                flist = raw_resp[i]
                i += 1
                for j in range(0, len(flist), 2):
                    k = flist[j].decode() if isinstance(flist[j], bytes) else str(flist[j])
                    v = flist[j + 1]
                    if k == "__hybrid_score" and with_scores:
                        score = float(v.decode() if isinstance(v, bytes) else v)
                    else:
                        fdict[k] = v
            rows.append((doc_id, score, fdict))
        return cnt, rows

    try:
        # Discover one deterministic hash tag per master shard via CLUSTER SLOTS
        slots_info = nodes[0].execute_command("CLUSTER", "SLOTS")
        slot_to_node = {}
        for r in slots_info:
            lo, hi, owner_port = r[0], r[1], r[2][1]
            s_idx = ports.index(owner_port)
            slot_to_node[(lo, hi)] = s_idx
        shard_tags = {}
        for cand_i in range(5000):
            tag = f"t{cand_i}"
            slot = nodes[0].execute_command("CLUSTER", "KEYSLOT", f"{{{tag}}}")
            for (lo, hi), s_idx in slot_to_node.items():
                if lo <= slot <= hi and s_idx not in shard_tags:
                    shard_tags[s_idx] = tag
            if len(shard_tags) == 3:
                break
        assert len(shard_tags) == 3, f"Failed to find tags for all 3 shards: {shard_tags}"

        # ── 1. FT.HYBRID global RRF & LINEAR golden parity vs standalone ──
        create_hyb = [
            "FT.CREATE", "p69_hyb", "ON", "HASH", "PREFIX", "1", "p69h:",
            "SCHEMA",
            "title", "TEXT",
            "body", "TEXT",
            "cat", "TAG",
            "price", "NUMERIC",
            "emb", "VECTOR", "FLAT", "6", "TYPE", "FLOAT32", "DIM", "16", "DISTANCE_METRIC", "COSINE",
        ]
        assert sa.execute_command(*create_hyb) == "OK"
        assert nodes[0].execute_command(*create_hyb) == "OK"

        rng = random.Random(696969)
        vocab = [
            "redis", "cluster", "vector", "hybrid", "fusion", "search",
            "distributed", "memory", "engine", "ranking", "neural", "index",
        ]
        cats = ["tech", "science", "finance", "health", "gaming", "cloud"]
        vecs = {}
        for i in range(600):
            k = f"p69h:{i:04d}"
            w1 = vocab[i % len(vocab)]
            w2 = vocab[(i * 7 + 3) % len(vocab)]
            w3 = vocab[(i * 11 + 5) % len(vocab)]
            cat = cats[i % len(cats)]
            v = [rng.gauss(0.0, 1.0) for _ in range(16)]
            norm = math.sqrt(sum(x * x for x in v)) or 1.0
            v = [x / norm for x in v]
            vblob = struct.pack("<16f", *v)
            vecs[i] = vblob
            mapping = {
                b"title": f"{w1} {w2} item {i}".encode(),
                b"body": f"{w1} {w2} {w3} benchmark document number {i}".encode(),
                b"cat": f"{cat},tier{i % 3}".encode(),
                b"price": str(10 + (i % 500)).encode(),
                b"emb": vblob,
            }
            sa_raw.hset(k, mapping=mapping)
            rc_raw.hset(k, mapping=mapping)

        # Enable CLUSTER_BM25_DFS on cluster for exact BM25 score parity inside FT.HYBRID
        for n in nodes:
            assert n.execute_command("FT.CONFIG", "SET", "CLUSTER_BM25_DFS", "1") == "OK"

        qv = vecs[17]
        hybrid_queries = [
            (
                "hybrid_rrf_default",
                ["FT.HYBRID", "p69_hyb", "SEARCH", "redis cluster", "VSIM", "@emb", "$qv", "KNN", "30",
                 "COMBINE", "RRF", "PARAMS", "2", "qv", qv, "WITHSCORES", "EXPLAINSCORE",
                 "RETURN", "3", "title", "AS", "t", "LIMIT", "0", "15", "DIALECT", "2"],
                0,
            ),
            (
                "hybrid_rrf_weighted_slice",
                ["FT.HYBRID", "p69_hyb", "SEARCH", "vector search", "TEXT_LIMIT", "80",
                 "VSIM", "@emb", "$qv", "KNN", "40", "FILTER", "@cat:{tech|cloud}",
                 "COMBINE", "RRF", "CONSTANT", "30", "TEXT_WEIGHT", "1.5", "VECTOR_WEIGHT", "0.8",
                 "PARAMS", "2", "qv", qv, "WITHSCORES", "LIMIT", "5", "12", "DIALECT", "2"],
                1,
            ),
            (
                "hybrid_linear_alpha",
                ["FT.HYBRID", "p69_hyb", "SEARCH", "distributed ranking", "VSIM", "@emb", "$qv", "KNN", "35",
                 "COMBINE", "LINEAR", "ALPHA", "0.4", "PARAMS", "2", "qv", qv,
                 "WITHSCORES", "EXPLAINSCORE", "RETURN", "2", "title", "price", "LIMIT", "0", "15", "DIALECT", "2"],
                2,
            ),
            (
                "hybrid_limit_0_0",
                ["FT.HYBRID", "p69_hyb", "SEARCH", "redis", "VSIM", "@emb", "$qv", "KNN", "25",
                 "COMBINE", "RRF", "PARAMS", "2", "qv", qv, "LIMIT", "0", "0", "DIALECT", "2"],
                0,
            ),
            (
                "hybrid_nocontent",
                ["FT.HYBRID", "p69_hyb", "SEARCH", "hybrid fusion", "VSIM", "@emb", "$qv", "KNN", "20",
                 "COMBINE", "RRF", "PARAMS", "2", "qv", qv, "NOCONTENT", "LIMIT", "0", "10", "DIALECT", "2"],
                1,
            ),
        ]

        # The same non-zero sub-micro scores must survive both wire formats.
        tiny = ["FT.HYBRID", "p69_hyb", "SEARCH", "redis", "VSIM", "@emb", "$qv", "KNN", "12",
                "COMBINE", "RRF", "CONSTANT", "10000000", "PARAMS", "2", "qv", qv,
                "WITHSCORES", "NOCONTENT", "LIMIT", "0", "5", "DIALECT", "2"]

        def check_hybrid_precision(resp2, resp3):
            flat = resp2.execute_command(*tiny)
            rows = resp3.execute_command(*tiny)[b"results"]
            assert len(rows) == 5 and len(flat) == 1 + 2 * len(rows)
            for pos, row in enumerate(rows):
                assert flat[2 * pos + 1] == row[b"id"], (flat, rows)
                score = row[b"score"]
                assert isinstance(score, float) and 0 < score < 1e-6
                assert float(flat[2 * pos + 2]) == score, (flat, rows)

            count_only = tiny.copy()
            count_only[count_only.index("LIMIT") + 2] = "0"
            assert resp2.execute_command(*count_only) == [flat[0]]
            counted = resp3.execute_command(*count_only)
            assert counted[b"total_results"] == flat[0] and counted[b"results"] == []

            with_fields = [arg for arg in tiny if arg != "NOCONTENT"]
            pairs = resp2.execute_command(*with_fields)
            hits = resp3.execute_command(*with_fields)[b"results"]
            assert len(hits) == len(rows) and len(pairs) == len(flat)
            for pos, hit in enumerate(hits):
                assert hit[b"id"] == pairs[2 * pos + 1] == rows[pos][b"id"]
                fields = pairs[2 * pos + 2]
                attrs = dict(zip(fields[::2], fields[1::2]))
                assert float(attrs[b"__hybrid_score"]) == hit[b"score"] == rows[pos][b"score"]
                assert float(hit[b"extra_attributes"][b"__hybrid_score"]) == hit[b"score"]

        threshold = sa.execute_command("FT.CONFIG", "GET", "ASYNC_MIN_DOCS")[0][1]
        with node_client(protocol=3, host="127.0.0.1", port=sa_port, decode_responses=False) as sa3:
            try:
                for minimum in (0, 1):
                    sa.execute_command("FT.CONFIG", "SET", "ASYNC_MIN_DOCS", minimum)
                    check_hybrid_precision(sa_raw, sa3)
            finally:
                sa.execute_command("FT.CONFIG", "SET", "ASYNC_MIN_DOCS", threshold)
        with node_client(protocol=3, host="127.0.0.1", port=ports[0], decode_responses=False) as peer3:
            check_hybrid_precision(nodes_raw[0], peer3)

        for label, cmd, nidx in hybrid_queries:
            exp_raw = sa_raw.execute_command(*cmd)
            got_raw = nodes_raw[nidx].execute_command(*cmd)
            exp_cnt, exp_rows = parse_hybrid_rows(exp_raw, with_scores=("WITHSCORES" in cmd))
            got_cnt, got_rows = parse_hybrid_rows(got_raw, with_scores=("WITHSCORES" in cmd))
            assert got_cnt == exp_cnt, f"[{label}] count mismatch: got={got_cnt} exp={exp_cnt}"
            assert len(got_rows) == len(exp_rows), f"[{label}] row len mismatch"
            for idx_r, (gr, er) in enumerate(zip(got_rows, exp_rows)):
                assert gr[0] == er[0], f"[{label}] row {idx_r} doc_id mismatch: got={gr[0]} exp={er[0]}"
                if er[1] is not None:
                    assert gr[1] is not None and abs(gr[1] - er[1]) <= 1e-6, (
                        f"[{label}] row {idx_r} score diff > 1e-6: got={gr[1]} exp={er[1]}"
                    )
                for fk, fv in er[2].items():
                    if fk == "__score_explanation":
                        assert fk in gr[2], f"[{label}] missing __score_explanation"
                    else:
                        assert gr[2].get(fk) == fv, (
                            f"[{label}] row {idx_r} field {fk} mismatch: got={gr[2].get(fk)} exp={fv}"
                        )

        # ── 2. Skewed 90% single-shard hot-term BM25 DFS exact parity ──
        create_skew = [
            "FT.CREATE", "p69_skew", "ON", "HASH", "PREFIX", "1", "p69s:",
            "SCHEMA", "body", "TEXT",
        ]
        assert sa.execute_command(*create_skew) == "OK"
        assert nodes[1].execute_command(*create_skew) == "OK"

        # 90% of hotterm docs forced onto shard 0 via shard_tags[0]
        for i in range(90):
            k = f"p69s:{{{shard_tags[0]}}}:s0_{i:03d}"
            body = "hotterm common alpha beta gamma delta"
            if i % 6 == 0:
                body += " hotterm rareterm"
            if i == 0:
                body += " shardzero"
            sa.hset(k, mapping={"body": body})
            rc.hset(k, mapping={"body": body})

        # 5 hotterm docs + 95 short filler docs on shard 1
        for i in range(100):
            k = f"p69s:{{{shard_tags[1]}}}:s1_{i:03d}"
            body = "hotterm rareterm short" if i < 5 else "background filler words here"
            if i == 0:
                body += " shardone"
            sa.hset(k, mapping={"body": body})
            rc.hset(k, mapping={"body": body})

        # 5 hotterm docs + 95 long filler docs on shard 2
        for i in range(100):
            k = f"p69s:{{{shard_tags[2]}}}:s2_{i:03d}"
            body = (
                "hotterm common"
                if i < 5
                else "very long background document containing many unrelated filler tokens alpha beta"
            )
            if i == 0:
                body += " shardtwo"
            sa.hset(k, mapping={"body": body})
            rc.hset(k, mapping={"body": body})

        # Verify CLUSTER_BM25_DFS 1 yields exact standalone BM25 scores & ranking under 90% skew
        skew_cmd = ["FT.SEARCH", "p69_skew", "hotterm | rareterm", "WITHSCORES", "LIMIT", "0", "30", "DIALECT", "2"]
        exp_skew = sa.execute_command(*skew_cmd)
        got_skew = nodes[2].execute_command(*skew_cmd)
        assert got_skew[0] == exp_skew[0] == 100, f"Skew count mismatch: {got_skew[0]} vs {exp_skew[0]}"
        assert len(got_skew) == len(exp_skew) == 1 + 30 * 3
        for ri in range(30):
            exp_id = exp_skew[1 + ri * 3]
            got_id = got_skew[1 + ri * 3]
            exp_score = float(exp_skew[2 + ri * 3])
            got_score = float(got_skew[2 + ri * 3])
            assert got_id == exp_id, f"[BM25 DFS skew] rank {ri} doc_id mismatch: got={got_id} exp={exp_id}"
            assert abs(got_score - exp_score) <= 1e-6, (
                f"[BM25 DFS skew] rank {ri} score mismatch: {got_score} vs {exp_score}"
            )

        # Reset CLUSTER_BM25_DFS back to default 0
        for n in nodes:
            assert n.execute_command("FT.CONFIG", "SET", "CLUSTER_BM25_DFS", "0") == "OK"

        # ── 3. FT.INFO cluster aggregation + background indexing progress ──
        for nidx in range(3):
            info = parse_kv_list(nodes[nidx].execute_command("FT.INFO", "p69_hyb"))
            assert info["num_docs"] == 600, f"Node {nidx} FT.INFO num_docs={info['num_docs']}, expected 600"
            assert info["indexing"] == 0
            assert info["percent_indexed"] == "1.00"
            assert info["num_terms"] > 0
            assert float(info["inverted_sz_mb"]) > 0.0
            assert float(info["vector_index_sz_mb"]) > 0.0
            shards_info = info["cluster_shards"]
            assert len(shards_info) == 3
            assert sum(parse_kv_list(s)["num_docs"] for s in shards_info) == 600

        # Background indexing progress across 3 shards
        for i in range(180):
            rc.hset(f"p69bg:{i:04d}", mapping={"title": f"background doc {i}"})
        try:
            for n in nodes:
                assert n.execute_command("FT.CONFIG", "SET", "BG_INDEX_MIN_KEYS", "1") == "OK"
                assert n.execute_command("FT.CONFIG", "SET", "BG_INDEX_BATCH_KEYS", "2") == "OK"
                assert n.execute_command("FT.CONFIG", "SET", "BG_INDEX_TICK_MS", "15") == "OK"
            assert nodes[0].execute_command(
                "FT.CREATE", "p69_bg", "ON", "HASH", "PREFIX", "1", "p69bg:", "SCHEMA", "title", "TEXT"
            ) == "OK"
            saw_indexing = False
            deadline = time.time() + 15.0
            final_info = None
            while time.time() < deadline:
                binfo = parse_kv_list(nodes[1].execute_command("FT.INFO", "p69_bg"))
                if binfo["indexing"] == 1:
                    saw_indexing = True
                    pct = float(binfo["percent_indexed"])
                    assert 0.0 <= pct < 1.0, f"Unexpected mid-indexing percent_indexed={pct}"
                else:
                    final_info = binfo
                    break
                time.sleep(0.02)
            assert saw_indexing, "Expected to observe indexing=1 during multi-shard background indexing"
            assert final_info is not None and final_info["num_docs"] == 180, f"Final bg info: {final_info}"
            assert final_info["percent_indexed"] == "1.00"
        finally:
            for n in nodes:
                n.execute_command("FT.CONFIG", "SET", "BG_INDEX_MIN_KEYS", "1000")
                n.execute_command("FT.CONFIG", "SET", "BG_INDEX_BATCH_KEYS", "128")
                n.execute_command("FT.CONFIG", "SET", "BG_INDEX_TICK_MS", "1")

        # ── 4. FT.TAGVALS global union & dedup ──
        exp_tags = sorted(sa.execute_command("FT.TAGVALS", "p69_hyb", "cat"))
        for nidx in range(3):
            got_tags = nodes[nidx].execute_command("FT.TAGVALS", "p69_hyb", "cat")
            assert got_tags == exp_tags, f"Node {nidx} TAGVALS mismatch: got={got_tags} exp={exp_tags}"

        # ── 5. FT.SPELLCHECK global known-term union & suggestion aggregation ──
        # "shardzero", "shardone", "shardtwo" live on 3 different shards; "shardzro" is misspelled
        sc_res = nodes[2].execute_command(
            "FT.SPELLCHECK", "p69_skew", "shardzero shardone shardtwo shardzro", "DISTANCE", "1"
        )
        flagged_terms = [entry[1] for entry in sc_res]
        assert "shardzero" not in flagged_terms, f"Remote known term flagged: {sc_res}"
        assert "shardone" not in flagged_terms, f"Remote known term flagged: {sc_res}"
        assert "shardtwo" not in flagged_terms, f"Remote known term flagged: {sc_res}"
        assert flagged_terms == ["shardzro"], f"Unexpected spellcheck result: {sc_res}"
        assert len(sc_res[0]) > 2, f"Expected suggestions for misspelled term: {sc_res}"

        # ── 6. FT.SUG* transparent slot-based routing across all 3 nodes ──
        for s_idx in range(3):
            dname = f"p69_ac:{{{shard_tags[s_idx]}}}"
            # Add via node 0, check len via node 1, get via node 2, del via node 1, check len via node 0
            assert nodes[0].execute_command("FT.SUGADD", dname, "redis cluster", "10.0", "PAYLOAD", "rc") == 1
            assert nodes[2].execute_command("FT.SUGADD", dname, "redis search", "8.0", "PAYLOAD", "rs") == 2
            assert nodes[1].execute_command("FT.SUGLEN", dname) == 2
            got_sug = nodes[2].execute_command("FT.SUGGET", dname, "red", "WITHSCORES", "WITHPAYLOADS", "MAX", "5")
            assert got_sug[0] == "redis cluster" and got_sug[2] == "rc", f"Unexpected SUGGET: {got_sug}"
            assert got_sug[3] == "redis search" and got_sug[5] == "rs", f"Unexpected SUGGET: {got_sug}"
            assert nodes[1].execute_command("FT.SUGDEL", dname, "redis search") == 1
            assert nodes[0].execute_command("FT.SUGLEN", dname) == 1
            assert nodes[2].execute_command("FT.SUGDEL", dname, "redis cluster") == 1
            assert nodes[0].execute_command("FT.SUGLEN", dname) == 0

        # ── 7. FT.PROFILE <idx> SEARCH cluster breakdown ──
        prof_res = nodes[1].execute_command(
            "FT.PROFILE", "p69_hyb", "SEARCH", "QUERY", "@cat:{tech}", "LIMIT", "0", "10"
        )
        assert isinstance(prof_res, list) and len(prof_res) == 2
        prof_ids, prof_kv_raw = prof_res[0], prof_res[1]
        assert len(prof_ids) == 10
        pkv = parse_kv_list(prof_kv_raw)
        for req_key in ("parse_time_us", "scatter_time_us", "merge_time_us", "total_time_us", "total_docs", "result_count", "shards"):
            assert req_key in pkv, f"Missing profile key {req_key}: {pkv}"
        assert pkv["result_count"] == 10
        assert pkv["total_docs"] == 100  # 600 / 6 categories
        assert len(pkv["shards"]) == 3
        assert sum(parse_kv_list(s)["hits"] for s in pkv["shards"]) == pkv["total_docs"]

        # Cleanup Phase 69 indices
        for idx_name in ("p69_hyb", "p69_skew", "p69_bg"):
            assert nodes[0].execute_command("FT.DROPINDEX", idx_name) == "OK"

        print(
            "  PASS: gemini-search Phase 69 (FT.HYBRID RRF/LINEAR parity, 90%-skew BM25 DFS parity, "
            "FT.INFO + bg indexing, FT.TAGVALS, FT.SPELLCHECK, FT.SUG*, FT.PROFILE)"
        )
    finally:
        for nr in nodes_raw:
            nr.close()
        rc_raw.close()
        sa_raw.close()
        sa.close()
        stop_node(sa_proc)


def test_search_cluster_phase70(
    rc: RedisCluster,
    nodes: list[redis.Redis],
    ports: list[int],
    modules: list[str],
    workdir: str,
) -> None:
    """Phase 70: FT.AGGREGATE Two-Phase Map-Reduce (all 12 reducers + pre/post APPLY/FILTER/SORTBY/LIMIT
    + 2-level GROUPBY + KNN aggregate), cross-node FT.CURSOR READ/DEL & MAXIDLE, CLUSTER_AGG_MAX_GROUPS."""
    print("[8/8] Testing gemini-search Phase 70 (FT.AGGREGATE 12-reducer Map-Reduce & Cluster FT.CURSOR)...")

    sa_port = cluster_ports(1)[0]
    sa_dir = os.path.join(workdir, "standalone_p70")
    sa_proc = start_standalone_node(sa_port, modules, sa_dir)
    sa = node_client(protocol=2, host="127.0.0.1", port=sa_port, decode_responses=True)
    sa_raw = node_client(protocol=2, host="127.0.0.1", port=sa_port, decode_responses=False)
    rc_raw = cluster_client(protocol=2, host="127.0.0.1", port=ports[0], decode_responses=False)
    nodes_raw = node_clients(ports, decode_responses=False, protocol=2)

    def rows_to_dicts(raw_rows):
        if raw_rows and isinstance(raw_rows[0], int):
            raw_rows = raw_rows[1:]
        out = []
        for row in raw_rows:
            d = {}
            for i in range(0, len(row), 2):
                k = row[i].decode() if isinstance(row[i], bytes) else str(row[i])
                val = row[i + 1]
                if k == "emb":
                    d[k] = val
                elif isinstance(val, list):
                    d[k] = [x.decode() if isinstance(x, bytes) else str(x) for x in val]
                else:
                    v = val.decode() if isinstance(val, bytes) else str(val)
                    d[k] = v
            out.append(d)
        return out

    try:
        create_cmd = [
            "FT.CREATE", "p70_agg", "ON", "HASH", "PREFIX", "1", "p70:",
            "SCHEMA",
            "cat", "TAG",
            "region", "TAG",
            "user", "TAG",
            "sku", "TAG",
            "price", "NUMERIC", "SORTABLE",
            "qty", "NUMERIC",
            "rank", "NUMERIC",
            "emb", "VECTOR", "FLAT", "6", "TYPE", "FLOAT32", "DIM", "8", "DISTANCE_METRIC", "L2",
        ]
        assert sa.execute_command(*create_cmd) == "OK"
        assert nodes[0].execute_command(*create_cmd) == "OK"

        rng = random.Random(707070)
        cats = ["electronics", "books", "home", "sports", "toys", "cloud"]
        regions = ["us", "eu", "apac"]
        vecs = {}
        for i in range(1200):
            k = f"p70:{i:04d}"
            v = [rng.uniform(-1.0, 1.0) for _ in range(8)]
            vblob = struct.pack("<8f", *v)
            vecs[i] = vblob
            mapping = {
                b"cat": cats[i % len(cats)].encode(),
                b"region": regions[(i // len(cats)) % len(regions)].encode(),
                b"user": f"u_{i % 80}".encode(),
                b"sku": f"sku_{i:04d}".encode(),
                b"price": str(round(10.0 + (i * 13.7) % 500.0, 2)).encode(),
                b"qty": str(1 + (i % 9)).encode(),
                b"rank": str((i * 41) % 5000).encode(),
                b"emb": vblob,
            }
            sa_raw.hset(k, mapping=mapping)
            rc_raw.hset(k, mapping=mapping)

        # ── 1. All 12 REDUCE functions + Pre-APPLY/Pre-FILTER + Post-APPLY/Post-FILTER/SORTBY/LIMIT ──
        full_agg_cmd = [
            "FT.AGGREGATE", "p70_agg", "*",
            "APPLY", "@price * @qty", "AS", "rev",
            "FILTER", "@qty >= 2",
            "GROUPBY", "1", "@cat",
            "REDUCE", "COUNT", "0", "AS", "cnt",
            "REDUCE", "SUM", "1", "@rev", "AS", "sum_rev",
            "REDUCE", "AVG", "1", "@price", "AS", "avg_p",
            "REDUCE", "MIN", "1", "@price", "AS", "min_p",
            "REDUCE", "MAX", "1", "@price", "AS", "max_p",
            "REDUCE", "STDDEV", "1", "@price", "AS", "std_p",
            "REDUCE", "COUNT_DISTINCT", "1", "@user", "AS", "cd_u",
            "REDUCE", "COUNT_DISTINCTISH", "1", "@user", "AS", "cdi_u",
            "REDUCE", "TOLIST", "1", "@sku", "AS", "skus",
            "REDUCE", "FIRST_VALUE", "4", "@sku", "BY", "@rank", "DESC", "AS", "top_sku",
            "REDUCE", "QUANTILE", "2", "@price", "0.90", "AS", "p90",
            "REDUCE", "RANDOM_SAMPLE", "2", "@sku", "5", "AS", "samp",
            "APPLY", "@sum_rev / @cnt", "AS", "rev_per_doc",
            "FILTER", "@cnt > 50",
            "SORTBY", "2", "@cat", "ASC",
        ]
        exp_full = rows_to_dicts(sa.execute_command(*full_agg_cmd))
        got_full = rows_to_dicts(nodes[1].execute_command(*full_agg_cmd))
        assert len(got_full) == len(exp_full) == 6, f"Row count mismatch: {len(got_full)} vs {len(exp_full)}"
        for g, e in zip(got_full, exp_full):
            assert g["cat"] == e["cat"]
            assert g["cnt"] == e["cnt"]
            assert abs(float(g["sum_rev"]) - float(e["sum_rev"])) <= 1e-3
            assert abs(float(g["avg_p"]) - float(e["avg_p"])) <= 1e-4
            assert abs(float(g["min_p"]) - float(e["min_p"])) <= 1e-5
            assert abs(float(g["max_p"]) - float(e["max_p"])) <= 1e-5
            assert abs(float(g["std_p"]) - float(e["std_p"])) <= 1e-3
            assert g["cd_u"] == e["cd_u"]
            assert abs(float(g["cdi_u"]) - float(e["cd_u"])) <= max(4.0, float(e["cd_u"]) * 0.05)
            assert sorted(g["skus"]) == sorted(e["skus"])
            assert g["top_sku"] == e["top_sku"]
            assert abs(float(g["p90"]) - float(e["p90"])) <= 1e-5
            assert abs(float(g["rev_per_doc"]) - float(e["rev_per_doc"])) <= 1e-3
            samp_items = g["samp"]
            sku_pool = set(e["skus"])
            assert len(samp_items) == 5 and all(s in sku_pool for s in samp_items)

        # ── 2. Pure projection / APPLY / FILTER / SORTBY / LIMIT without GROUPBY ──
        raw_cmd = [
            "FT.AGGREGATE", "p70_agg", "@cat:{electronics|books}",
            "LOAD", "3", "@sku", "@price", "@qty",
            "APPLY", "@price * @qty", "AS", "total",
            "FILTER", "@total > 1000",
            "SORTBY", "4", "@total", "DESC", "@sku", "ASC",
            "LIMIT", "5", "15",
        ]
        exp_raw = rows_to_dicts(sa_raw.execute_command(*raw_cmd))
        got_raw = rows_to_dicts(nodes_raw[2].execute_command(*raw_cmd))
        assert len(got_raw) == len(exp_raw) == 15
        for g, e in zip(got_raw, exp_raw):
            assert g["sku"] == e["sku"] and abs(float(g["total"]) - float(e["total"])) <= 1e-4

        # ── 3. Multi-level chained GROUPBY (GROUPBY cat,region -> GROUPBY cat) ──
        chained_cmd = [
            "FT.AGGREGATE", "p70_agg", "*",
            "GROUPBY", "2", "@cat", "@region",
            "REDUCE", "SUM", "1", "@price", "AS", "reg_sum",
            "GROUPBY", "1", "@cat",
            "REDUCE", "MAX", "1", "@reg_sum", "AS", "best_reg_sum",
            "SORTBY", "2", "@cat", "ASC",
        ]
        exp_ch = rows_to_dicts(sa.execute_command(*chained_cmd))
        got_ch = rows_to_dicts(nodes[0].execute_command(*chained_cmd))
        assert len(got_ch) == len(exp_ch) == 6
        for g, e in zip(got_ch, exp_ch):
            assert g["cat"] == e["cat"]
            assert abs(float(g["best_reg_sum"]) - float(e["best_reg_sum"])) <= 1e-3

        # ── 4. KNN inside FT.AGGREGATE with GROUPBY ──
        knn_agg_cmd = [
            "FT.AGGREGATE", "p70_agg", "*=>[KNN 25 @emb $qv AS dist]",
            "PARAMS", "2", "qv", vecs[42],
            "GROUPBY", "1", "@cat",
            "REDUCE", "COUNT", "0", "AS", "cnt",
            "REDUCE", "AVG", "1", "@dist", "AS", "avg_d",
            "SORTBY", "4", "@cnt", "DESC", "@cat", "ASC",
            "DIALECT", "2",
        ]
        exp_knn = rows_to_dicts(sa_raw.execute_command(*knn_agg_cmd))
        got_knn = rows_to_dicts(nodes_raw[1].execute_command(*knn_agg_cmd))
        assert len(got_knn) == len(exp_knn)
        for g, e in zip(got_knn, exp_knn):
            assert g["cat"] == e["cat"] and g["cnt"] == e["cnt"]
            assert abs(float(g["avg_d"]) - float(e["avg_d"])) <= 1e-5

        # ── 5. Cluster FT.CURSOR cross-node READ / DEL & MAXIDLE expiry ──
        cur_cmd = [
            "FT.AGGREGATE", "p70_agg", "*",
            "GROUPBY", "1", "@cat",
            "REDUCE", "COUNT", "0", "AS", "cnt",
            "REDUCE", "TOLIST", "1", "@sku", "AS", "skus",
            "SORTBY", "2", "@cat", "ASC",
            "WITHCURSOR", "COUNT", "2", "MAXIDLE", "5000",
        ]
        # Open cursor on node 0
        first_batch, cid = nodes[0].execute_command(*cur_cmd)
        assert cid > 0 and first_batch[0] == 2 and len(first_batch) == 3
        collected = rows_to_dicts(first_batch)
        # Read batch 2 from node 1 (transparent cross-node RPC forward to node 0)
        b2, cid2 = nodes[1].execute_command("FT.CURSOR", "READ", "p70_agg", str(cid), "COUNT", "2")
        assert cid2 == cid and b2[0] == 2 and len(b2) == 3
        collected.extend(rows_to_dicts(b2))
        # Read batch 3 from node 2 -> exhausts cursor -> returns next_cid == 0
        b3, cid3 = nodes[2].execute_command("FT.CURSOR", "READ", "p70_agg", str(cid), "COUNT", "5")
        assert cid3 == 0 and b3[0] == 2 and len(b3) == 3
        collected.extend(rows_to_dicts(b3))
        assert [r["cat"] for r in collected] == sorted(cats)
        assert all(int(r["cnt"]) == 200 for r in collected)
        assert all(isinstance(r["skus"], list) and r["skus"] for r in collected)

        # Cross-node FT.CURSOR DEL
        _, del_cid = nodes[0].execute_command(*cur_cmd)
        assert del_cid > 0
        assert nodes[2].execute_command("FT.CURSOR", "DEL", "p70_agg", str(del_cid)) == "OK"
        try:
            nodes[1].execute_command("FT.CURSOR", "READ", "p70_agg", str(del_cid))
            raise AssertionError("Expected cursor not found after cross-node DEL")
        except ResponseError as e:
            assert "cursor not found" in str(e)

        # Cross-node MAXIDLE expiry
        exp_cmd = cur_cmd[:-1] + ["150"]  # MAXIDLE 150ms
        _, exp_cid = nodes[0].execute_command(*exp_cmd)
        assert exp_cid > 0
        time.sleep(0.25)
        try:
            nodes[1].execute_command("FT.CURSOR", "READ", "p70_agg", str(exp_cid))
            raise AssertionError("Expected cursor not found after MAXIDLE expiry")
        except ResponseError as e:
            assert "cursor not found" in str(e)

        # ── 6. CLUSTER_AGG_MAX_GROUPS protection ──
        try:
            for n in nodes:
                assert n.execute_command("FT.CONFIG", "SET", "CLUSTER_AGG_MAX_GROUPS", "10") == "OK"
            try:
                nodes[0].execute_command(
                    "FT.AGGREGATE", "p70_agg", "*", "GROUPBY", "1", "@sku", "REDUCE", "COUNT", "0", "AS", "c"
                )
                raise AssertionError("Expected CLUSTER_AGG_MAX_GROUPS error")
            except ResponseError as e:
                assert "CLUSTER_AGG_MAX_GROUPS" in str(e), f"Unexpected error: {e}"
        finally:
            for n in nodes:
                n.execute_command("FT.CONFIG", "SET", "CLUSTER_AGG_MAX_GROUPS", "100000")

        assert nodes[0].execute_command("FT.DROPINDEX", "p70_agg") == "OK"

        # ── 7. Phase 106: Streaming shard Map, projection pushdown & cluster FT.PROFILE AGGREGATE ──
        stream_create = [
            "FT.CREATE", "p106_agg", "ON", "HASH", "PREFIX", "1", "p106:",
            "SCHEMA",
            "cat", "TAG", "SORTABLE",
            "tag", "TAG", "SORTABLE",
            "price", "NUMERIC", "SORTABLE",
            "qty", "NUMERIC", "SORTABLE",
            "blob", "TEXT",
            "emb", "VECTOR", "FLAT", "6", "TYPE", "FLOAT32", "DIM", "4", "DISTANCE_METRIC", "L2",
        ]
        assert sa.execute_command(*stream_create) == "OK"
        assert nodes[0].execute_command(*stream_create) == "OK"
        stream_vecs = {}
        for i in range(180):
            k = f"p106:{i:04d}"
            vb = struct.pack("<4f", float(i % 7), float((i * 3) % 11), float((i * 5) % 13), 1.0)
            stream_vecs[i] = vb
            mapping = {
                b"cat": cats[i % len(cats)].encode(),
                b"price": str(10 + (i * 7) % 300).encode(),
                b"qty": str(1 + (i % 5)).encode(),
                b"blob": (f"large_unused_payload_{i}_" * 32).encode(),
                b"emb": vb,
            }
            if i % 5 == 0:
                mapping[b"tag"] = b""  # explicit empty string value
            elif i % 5 != 1:
                mapping[b"tag"] = f"t_{i % 12}".encode()
            # i % 5 == 1 intentionally omits 'tag' to verify missing vs empty parity
            sa_raw.hset(k, mapping=mapping)
            rc_raw.hset(k, mapping=mapping)

        # Edge-case docs: missing group key, negative qty, and non-scalar/multi-valued NUMERIC SORTABLE fields
        edge_docs = [
            ("p106:edge_missing_cat", {b"price": b"120", b"qty": b"-7", b"tag": b"t_edge", b"emb": stream_vecs[0]}),
            ("p106:edge_missing_qty", {b"cat": b"cloud", b"price": b"130", b"emb": stream_vecs[1]}),
            ("p106:edge_multi_num", {b"cat": b"books", b"price": b"140", b"qty": b"10,20", b"emb": stream_vecs[2]}),
            ("p106:edge_partial_num", {b"cat": b"home", b"price": b"150", b"qty": b"abc,15", b"emb": stream_vecs[3]}),
        ]
        for ek, emap in edge_docs:
            sa_raw.hset(ek, mapping=emap)
            rc_raw.hset(ek, mapping=emap)

        # 7a. Numeric range + sortable dict streaming partial GROUPBY on shards (including non-scalar fallback)
        range_stream_cmd = [
            "FT.AGGREGATE", "p106_agg", "@price:[50 200]",
            "GROUPBY", "1", "@cat",
            "REDUCE", "COUNT", "0", "AS", "cnt",
            "REDUCE", "SUM", "1", "@price", "AS", "sum_p",
            "REDUCE", "AVG", "1", "@qty", "AS", "avg_q",
            "REDUCE", "MIN", "1", "@qty", "AS", "min_q",
            "REDUCE", "MAX", "1", "@qty", "AS", "max_q",
            "SORTBY", "2", "@cat", "ASC",
        ]
        exp_rs = rows_to_dicts(sa_raw.execute_command(*range_stream_cmd))
        got_rs = rows_to_dicts(nodes_raw[1].execute_command(*range_stream_cmd))
        assert len(got_rs) == len(exp_rs) and len(got_rs) > 0
        for g, e in zip(got_rs, exp_rs):
            assert g["cat"] == e["cat"] and g["cnt"] == e["cnt"]
            for fld in ("sum_p", "avg_q", "min_q", "max_q"):
                assert abs(float(g[fld]) - float(e[fld])) <= 1e-5

        # Compare streaming vs non-streaming (adding STDDEV forces BuildPartialGroups) on multi-valued numeric field
        nonstream_check_cmd = range_stream_cmd[:-4] + [
            "REDUCE", "STDDEV", "1", "@qty", "AS", "std_q",
            "SORTBY", "2", "@cat", "ASC",
        ]
        got_ns = rows_to_dicts(nodes_raw[1].execute_command(*nonstream_check_cmd))
        assert len(got_ns) == len(got_rs)
        for gs, gn in zip(got_rs, got_ns):
            assert gs["cat"] == gn["cat"] and gs["cnt"] == gn["cnt"]
            for fld in ("sum_p", "avg_q", "min_q", "max_q"):
                assert abs(float(gs[fld]) - float(gn[fld])) <= 1e-5

        # 7b. General streaming partial GROUPBY with COUNT_DISTINCT (empty string vs missing field)
        gen_stream_cmd = [
            "FT.AGGREGATE", "p106_agg", "*",
            "GROUPBY", "1", "@cat",
            "REDUCE", "COUNT", "0", "AS", "cnt",
            "REDUCE", "COUNT_DISTINCT", "1", "@tag", "AS", "cd_tag",
            "REDUCE", "SUM", "1", "@qty", "AS", "sum_q",
            "SORTBY", "2", "@cat", "ASC",
        ]
        exp_gs = rows_to_dicts(sa_raw.execute_command(*gen_stream_cmd))
        got_gs = rows_to_dicts(nodes_raw[2].execute_command(*gen_stream_cmd))
        assert len(got_gs) == len(exp_gs) == len(cats) + 1
        for g, e in zip(got_gs, exp_gs):
            assert g["cat"] == e["cat"] and g["cnt"] == e["cnt"]
            assert g["cd_tag"] == e["cd_tag"] and g["sum_q"] == e["sum_q"]

        # 7b-2. Empty GROUPBY 0, global GROUPBY 0 with reducers, and empty reducer alias parity
        empty_gb_sa = sa_raw.execute_command("FT.AGGREGATE", "p106_agg", "@cat:{cloud}", "GROUPBY", "0")
        empty_gb_cl = nodes_raw[0].execute_command("FT.AGGREGATE", "p106_agg", "@cat:{cloud}", "GROUPBY", "0")
        assert empty_gb_sa[0] == empty_gb_cl[0] and empty_gb_sa[0] > 1

        global_gb_cmd = [
            "FT.AGGREGATE", "p106_agg", "*",
            "GROUPBY", "0",
            "REDUCE", "COUNT", "0", "AS", "cnt",
            "REDUCE", "SUM", "1", "@qty", "AS", "",
        ]
        exp_gg = rows_to_dicts(sa_raw.execute_command(*global_gb_cmd))
        got_gg = rows_to_dicts(nodes_raw[0].execute_command(*global_gb_cmd))
        assert exp_gg == got_gg and "" in got_gg[0]

        # 7c. Streaming GROUPBY still enforces CLUSTER_AGG_MAX_GROUPS
        try:
            for n in nodes:
                assert n.execute_command("FT.CONFIG", "SET", "CLUSTER_AGG_MAX_GROUPS", "2") == "OK"
            for q in ("@price:[50 200]", "*"):
                try:
                    nodes[0].execute_command(
                        "FT.AGGREGATE", "p106_agg", q,
                        "GROUPBY", "1", "@cat", "REDUCE", "COUNT", "0", "AS", "cnt"
                    )
                    raise AssertionError(f"Expected CLUSTER_AGG_MAX_GROUPS on streaming query {q}")
                except ResponseError as e:
                    assert "CLUSTER_AGG_MAX_GROUPS" in str(e), f"Unexpected error: {e}"
        finally:
            for n in nodes:
                n.execute_command("FT.CONFIG", "SET", "CLUSTER_AGG_MAX_GROUPS", "100000")

        # 7d. Projection pushdown on pre-APPLY/FILTER + GROUPBY, SORTBY MAX + GROUPBY, and KNN + GROUPBY
        proj_cmds = [
            [
                "FT.AGGREGATE", "p106_agg", "*",
                "APPLY", "@price * @qty", "AS", "rev",
                "FILTER", "@rev >= 100 && exists(@tag)",
                "GROUPBY", "1", "@cat",
                "REDUCE", "SUM", "1", "@rev", "AS", "srev",
                "SORTBY", "2", "@cat", "ASC",
            ],
            [
                "FT.AGGREGATE", "p106_agg", "*",
                "APPLY", "@price * 2", "AS", "price",
                "SORTBY", "2", "@price", "DESC", "MAX", "30",
                "GROUPBY", "1", "@cat",
                "REDUCE", "COUNT", "0", "AS", "cnt",
                "REDUCE", "MAX", "1", "@price", "AS", "max_p",
                "SORTBY", "2", "@cat", "ASC",
            ],
            [
                "FT.AGGREGATE", "p106_agg", "*=>[KNN 20 @emb $qv AS dist]",
                "PARAMS", "2", "qv", stream_vecs[5],
                "FILTER", "exists(@tag)",
                "GROUPBY", "1", "@cat",
                "REDUCE", "COUNT", "0", "AS", "cnt",
                "REDUCE", "AVG", "1", "@dist", "AS", "avg_d",
                "SORTBY", "4", "@cnt", "DESC", "@cat", "ASC",
                "DIALECT", "2",
            ],
        ]
        for pcmd in proj_cmds:
            exp_p = rows_to_dicts(sa_raw.execute_command(*pcmd))
            got_p = rows_to_dicts(nodes_raw[0].execute_command(*pcmd))
            assert len(got_p) == len(exp_p) and len(got_p) > 0
            for g, e in zip(got_p, exp_p):
                assert g["cat"] == e["cat"]
                for k_field, e_val in e.items():
                    if k_field == "cat":
                        continue
                    assert abs(float(g[k_field]) - float(e_val)) <= 1e-4

        # 7e. Cluster FT.PROFILE AGGREGATE parity and 3-shard breakdown
        prof_reply = nodes_raw[1].execute_command(
            "FT.PROFILE", "p106_agg", "AGGREGATE", "QUERY", "@price:[50 200]",
            "GROUPBY", "1", "@cat",
            "REDUCE", "COUNT", "0", "AS", "cnt",
            "REDUCE", "SUM", "1", "@price", "AS", "sum_p",
            "SORTBY", "2", "@cat", "ASC",
        )
        assert isinstance(prof_reply, list) and len(prof_reply) == 2
        prof_rows = rows_to_dicts([len(prof_reply[0])] + prof_reply[0])
        assert len(prof_rows) == len(exp_rs)
        for g, e in zip(prof_rows, exp_rs):
            assert g["cat"] == e["cat"] and g["cnt"] == e["cnt"]
            assert abs(float(g["sum_p"]) - float(e["sum_p"])) <= 1e-5
        prof_meta = {}
        for idx_m in range(0, len(prof_reply[1]), 2):
            mk = prof_reply[1][idx_m].decode() if isinstance(prof_reply[1][idx_m], bytes) else str(prof_reply[1][idx_m])
            prof_meta[mk] = prof_reply[1][idx_m + 1]
        assert len(prof_meta["shards"]) == 3

        # 7f. Empty-named Hash field ("") projection pushdown parity (GROUPBY 1 @, SUM 1 @, raw LIMIT + GROUPBY)
        blank_create = [
            "FT.CREATE", "p106_blank", "ON", "HASH", "PREFIX", "1", "p106b:",
            "SCHEMA", "", "TAG", "SORTABLE", "n", "NUMERIC",
        ]
        assert sa_raw.execute_command(*blank_create) == b"OK"
        assert nodes_raw[0].execute_command(*blank_create) == b"OK"
        for idx_b, val_b in enumerate((b"11", b"12", b"13")):
            bk = f"p106b:{{b{idx_b}}}".encode()
            bmap = {b"": val_b, b"n": str(idx_b).encode()}
            sa_raw.hset(bk, mapping=bmap)
            rc_raw.hset(bk, mapping=bmap)

        blank_gb_cmd = [
            "FT.AGGREGATE", "p106_blank", "*",
            "FILTER", "@n >= 0",
            "GROUPBY", "1", "@",
            "REDUCE", "COUNT", "0", "AS", "c",
            "SORTBY", "2", "@", "ASC",
        ]
        assert rows_to_dicts(nodes_raw[1].execute_command(*blank_gb_cmd)) == rows_to_dicts(
            sa_raw.execute_command(*blank_gb_cmd)
        )
        assert len(rows_to_dicts(nodes_raw[1].execute_command(*blank_gb_cmd))) == 3

        for blank_sum_cmd in (
            ["FT.AGGREGATE", "p106_blank", "*", "GROUPBY", "0", "REDUCE", "SUM", "1", "@", "AS", "s"],
            ["FT.AGGREGATE", "p106_blank", "*", "LIMIT", "0", "3", "GROUPBY", "0", "REDUCE", "SUM", "1", "@", "AS", "s"],
        ):
            exp_bs = rows_to_dicts(sa_raw.execute_command(*blank_sum_cmd))
            got_bs = rows_to_dicts(nodes_raw[2].execute_command(*blank_sum_cmd))
            assert got_bs == exp_bs and got_bs == [{"s": "36"}], (got_bs, exp_bs)

        # 7g. Short TIMEOUT (5ms) on FT.PROFILE AGGREGATE must not be clamped up to 200ms
        paused_pid = int(nodes[1].info("server")["process_id"])
        unpause_ev = threading.Event()

        def resume_paused_shard() -> None:
            time.sleep(0.09)
            os.kill(paused_pid, signal.SIGCONT)
            unpause_ev.set()

        os.kill(paused_pid, signal.SIGSTOP)
        resume_thread = threading.Thread(target=resume_paused_shard, daemon=True)
        resume_thread.start()
        t_short0 = time.monotonic()
        short_timed_out = False
        try:
            nodes_raw[0].execute_command(
                "FT.PROFILE", "p106_blank", "AGGREGATE", "QUERY", "*",
                "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt",
                "TIMEOUT", "5",
            )
        except ResponseError as exc:
            short_timed_out = "timeout" in str(exc).lower() or "timed out" in str(exc).lower()
        finally:
            t_short_ms = (time.monotonic() - t_short0) * 1000.0
            resume_thread.join(timeout=2.0)
            if not unpause_ev.is_set():
                os.kill(paused_pid, signal.SIGCONT)
        assert short_timed_out, "Expected FT.PROFILE AGGREGATE TIMEOUT 5 to fail while remote shard is paused"
        assert t_short_ms < 70.0, f"Short TIMEOUT 5 took too long ({t_short_ms:.1f}ms)"

        # 7g-2. ON_TIMEOUT RETURN must execute full post-Reduce FILTER/APPLY rather than returning raw pre-stage rows
        try:
            assert nodes[0].execute_command("FT.CONFIG", "SET", "ON_TIMEOUT", "RETURN") == "OK"
            for check_kind in ("agg_filter", "prof_filter", "agg_apply"):
                unpause_ev.clear()
                os.kill(paused_pid, signal.SIGSTOP)
                rt = threading.Thread(target=resume_paused_shard, daemon=True)
                rt.start()
                try:
                    if check_kind == "agg_filter":
                        r_part = rows_to_dicts(nodes_raw[0].execute_command(
                            "FT.AGGREGATE", "p106_blank", "*",
                            "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt",
                            "FILTER", "@cnt > 100", "TIMEOUT", "20",
                        ))
                        assert r_part == [], f"ON_TIMEOUT RETURN leaked unfiltered row: {r_part}"
                    elif check_kind == "prof_filter":
                        p_part = nodes_raw[0].execute_command(
                            "FT.PROFILE", "p106_blank", "AGGREGATE", "QUERY", "*",
                            "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt",
                            "FILTER", "@cnt > 100", "TIMEOUT", "20",
                        )
                        assert p_part[0] == [], f"ON_TIMEOUT RETURN PROFILE leaked unfiltered row: {p_part[0]}"
                    else:
                        a_part = rows_to_dicts(nodes_raw[0].execute_command(
                            "FT.AGGREGATE", "p106_blank", "*",
                            "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt",
                            "APPLY", "@cnt + 10", "AS", "sum", "TIMEOUT", "20",
                        ))
                        assert len(a_part) == 1 and "sum" in a_part[0], f"Missing APPLY alias under ON_TIMEOUT RETURN: {a_part}"
                        assert int(a_part[0]["sum"]) == int(a_part[0]["cnt"]) + 10, a_part
                finally:
                    rt.join(timeout=2.0)
                    if not unpause_ev.is_set():
                        os.kill(paused_pid, signal.SIGCONT)
        finally:
            nodes[0].execute_command("FT.CONFIG", "SET", "ON_TIMEOUT", "FAIL")

        # 7g-3. FORCE_SLOT_MOVED retry budget exhaustion must preserve 'timed out during slot migration'
        try:
            assert nodes[0].execute_command("FT._DEBUG", "CLUSTER", "FORCE_SLOT_MOVED", "1") == "OK"
            for mig_cmd in (
                ["FT.AGGREGATE", "p106_blank", "*", "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt", "TIMEOUT", "50"],
                ["FT.PROFILE", "p106_blank", "AGGREGATE", "QUERY", "*", "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt", "TIMEOUT", "50"],
            ):
                try:
                    nodes_raw[0].execute_command(*mig_cmd)
                    raise AssertionError(f"Expected slot migration timeout for {mig_cmd}")
                except ResponseError as exc:
                    assert "timed out during slot migration" in str(exc).lower(), f"Lost migration error reason: {exc}"
        finally:
            nodes[0].execute_command("FT._DEBUG", "CLUSTER", "FORCE_SLOT_MOVED", "0")

        # 7h. Legacy MIGRATE windows (both restored-before-delete AND deleted-before-SETSLOT-NODE)
        #     must neither double-count nor drop counts on FT.AGGREGATE, FT.PROFILE, and range streaming GROUPBY
        mig_create = [
            "FT.CREATE", "p106_migwin", "ON", "HASH", "PREFIX", "1", "p106m:",
            "SCHEMA", "tag", "TAG", "SORTABLE", "price", "NUMERIC", "SORTABLE",
        ]
        assert nodes[0].execute_command(*mig_create) == "OK"
        # Pick 3 keys landing on node 0, node 1, node 2 respectively
        node_keys: dict[int, tuple[str, int]] = {}
        for probe in range(5000):
            cand = f"p106m:k{probe}"
            cslot = int(nodes[0].execute_command("CLUSTER", "KEYSLOT", cand))
            owner_idx = 0 if cslot <= 5460 else (1 if cslot <= 10922 else 2)
            if owner_idx not in node_keys:
                node_keys[owner_idx] = (cand, cslot)
            if len(node_keys) == 3:
                break
        assert len(node_keys) == 3
        for owner_idx, (mk, _) in node_keys.items():
            nodes[owner_idx].hset(mk, mapping={"tag": "live", "price": "10"})

        def check_migwin_count(stage_label: str) -> None:
            for qidx in (0, 1, 2):
                agg_r = rows_to_dicts(nodes_raw[qidx].execute_command(
                    "FT.AGGREGATE", "p106_migwin", "*", "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt"
                ))
                assert agg_r == [{"cnt": "3"}], f"{stage_label} node{qidx} FT.AGGREGATE got {agg_r}"
                prof_r = nodes_raw[qidx].execute_command(
                    "FT.PROFILE", "p106_migwin", "AGGREGATE", "QUERY", "*",
                    "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt",
                )
                prof_d = rows_to_dicts([len(prof_r[0])] + prof_r[0])
                assert prof_d == [{"cnt": "3"}], f"{stage_label} node{qidx} FT.PROFILE got {prof_d}"
                rng_r = rows_to_dicts(nodes_raw[qidx].execute_command(
                    "FT.AGGREGATE", "p106_migwin", "@price:[0 100]",
                    "GROUPBY", "1", "@tag",
                    "REDUCE", "COUNT", "0", "AS", "cnt",
                    "REDUCE", "SUM", "1", "@price", "AS", "s",
                ))
                assert rng_r == [{"tag": "live", "cnt": "3", "s": "30"}], (
                    f"{stage_label} node{qidx} range streaming got {rng_r}"
                )

        check_migwin_count("before_migrate")

        # 7g-4. ON_TIMEOUT RETURN exhausting time budget during slot-cutover retry backoff
        #       must preserve the last completed round's successful shards and run post-Reduce APPLY.
        try:
            assert nodes[1].execute_command("FT._DEBUG", "CLUSTER", "FORCE_SLOT_MOVED", "1") == "OK"
            assert nodes[0].execute_command("FT.CONFIG", "SET", "ON_TIMEOUT", "RETURN") == "OK"
            for _ in range(10):
                agg_ret = rows_to_dicts(nodes_raw[0].execute_command(
                    "FT.AGGREGATE", "p106_migwin", "*",
                    "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt",
                    "APPLY", "@cnt + 10", "AS", "sum", "TIMEOUT", "50",
                ))
                assert agg_ret == [{"cnt": "2", "sum": "12"}], f"ON_TIMEOUT RETURN slot-retry AGGREGATE lost partial rows: {agg_ret}"
                prof_ret = nodes_raw[0].execute_command(
                    "FT.PROFILE", "p106_migwin", "AGGREGATE", "QUERY", "*",
                    "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt",
                    "APPLY", "@cnt + 10", "AS", "sum", "TIMEOUT", "50",
                )
                prof_ret_d = rows_to_dicts([len(prof_ret[0])] + prof_ret[0])
                assert prof_ret_d == [{"cnt": "2", "sum": "12"}], f"ON_TIMEOUT RETURN slot-retry PROFILE lost partial rows: {prof_ret_d}"
        finally:
            nodes[1].execute_command("FT._DEBUG", "CLUSTER", "FORCE_SLOT_MOVED", "0")
            nodes[0].execute_command("FT.CONFIG", "SET", "ON_TIMEOUT", "FAIL")

        mig_key, mig_slot = node_keys[0]
        src_nid = nodes[0].execute_command("CLUSTER", "MYID")
        dst_nid = nodes[1].execute_command("CLUSTER", "MYID")
        nodes[1].execute_command("CLUSTER", "SETSLOT", mig_slot, "IMPORTING", src_nid)
        nodes[0].execute_command("CLUSTER", "SETSLOT", mig_slot, "MIGRATING", dst_nid)
        # Window 1: Destination has RESTOREd mig_key while source still holds it (MIGRATE COPY simulates pre-DEL)
        nodes[0].execute_command("MIGRATE", "127.0.0.1", ports[1], "", 0, 5000, "COPY", "REPLACE", "KEYS", mig_key)
        check_migwin_count("after_restore_before_source_del")
        # Combined P1 regression (ordinary key): dual-visible MIGRATE COPY + 3rd shard FORCE_SLOT_MOVED + ON_TIMEOUT RETURN
        try:
            assert nodes[2].execute_command("FT._DEBUG", "CLUSTER", "FORCE_SLOT_MOVED", "1") == "OK"
            assert nodes[2].execute_command("FT.CONFIG", "SET", "ON_TIMEOUT", "RETURN") == "OK"
            for _ in range(5):
                combo_agg = rows_to_dicts(nodes_raw[2].execute_command(
                    "FT.AGGREGATE", "p106_migwin", "*",
                    "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt",
                    "REDUCE", "SUM", "1", "@price", "AS", "s",
                    "APPLY", "@cnt + 10", "AS", "sum", "TIMEOUT", "50",
                ))
                assert combo_agg == [{"cnt": "2", "s": "20", "sum": "12"}], (
                    f"Dual-visible + FORCE_SLOT_MOVED AGGREGATE overcounted: {combo_agg}"
                )
                combo_prof = nodes_raw[2].execute_command(
                    "FT.PROFILE", "p106_migwin", "AGGREGATE", "QUERY", "*",
                    "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt",
                    "REDUCE", "SUM", "1", "@price", "AS", "s",
                    "APPLY", "@cnt + 10", "AS", "sum", "TIMEOUT", "50",
                )
                combo_prof_d = rows_to_dicts([len(combo_prof[0])] + combo_prof[0])
                assert combo_prof_d == [{"cnt": "2", "s": "20", "sum": "12"}], (
                    f"Dual-visible + FORCE_SLOT_MOVED PROFILE overcounted: {combo_prof_d}"
                )
        finally:
            nodes[2].execute_command("FT._DEBUG", "CLUSTER", "FORCE_SLOT_MOVED", "0")
            nodes[2].execute_command("FT.CONFIG", "SET", "ON_TIMEOUT", "FAIL")
        # Window 2: Source has deleted mig_key, destination holds it, SETSLOT NODE not yet applied
        nodes[0].delete(mig_key)
        check_migwin_count("after_source_del_before_setslot_node")
        # Window 3: Mid-cutover & post-SETSLOT NODE
        nodes[1].execute_command("CLUSTER", "SETSLOT", mig_slot, "NODE", dst_nid)
        for n in (nodes[0], nodes[2]):
            n.execute_command("CLUSTER", "SETSLOT", mig_slot, "NODE", dst_nid)
        check_migwin_count("after_setslot_node")
        # Move slot back to node 0 to keep cluster topology balanced for subsequent stages
        nodes[0].execute_command("CLUSTER", "SETSLOT", mig_slot, "IMPORTING", dst_nid)
        nodes[1].execute_command("CLUSTER", "SETSLOT", mig_slot, "MIGRATING", src_nid)
        migrate_keys(nodes[1], ports[0], [mig_key])
        for n in nodes:
            n.execute_command("CLUSTER", "SETSLOT", mig_slot, "NODE", src_nid)

        # 7h-2. Empty-string key "" (slot 0) under legacy MIGRATE dual-visibility window must also dedup
        #       in both mode-1 migrating_raw_rows and mode-0 pre-LIMIT raw_rows paths, including when a 3rd
        #       shard simultaneously reports FORCE_SLOT_MOVED under ON_TIMEOUT RETURN.
        for leftover in nodes[0].execute_command("CLUSTER", "GETKEYSINSLOT", 0, 100):
            nodes[0].delete(leftover)
        assert nodes[0].execute_command(
            "FT.CREATE", "p106_emptykey", "ON", "HASH", "PREFIX", "1", "",
            "SCHEMA", "tag", "TAG", "SORTABLE", "n", "NUMERIC", "SORTABLE",
        ) == "OK"
        ek1 = node_keys[1][0] + ":ek"
        ek2 = node_keys[2][0] + ":ek"
        ek_n1 = int(nodes[0].execute_command("CLUSTER", "KEYSLOT", ek1))
        ek_n2 = int(nodes[0].execute_command("CLUSTER", "KEYSLOT", ek2))
        nodes[0 if ek_n1 <= 5460 else (1 if ek_n1 <= 10922 else 2)].hset(ek1, mapping={"tag": "p106ek", "n": "2"})
        nodes[0 if ek_n2 <= 5460 else (1 if ek_n2 <= 10922 else 2)].hset(ek2, mapping={"tag": "p106ek", "n": "3"})
        nodes[0].hset("", mapping={"tag": "p106ek", "n": "1"})

        def check_emptykey_mig(stage_label: str) -> None:
            for qidx in (0, 1, 2):
                agg_e = rows_to_dicts(nodes_raw[qidx].execute_command(
                    "FT.AGGREGATE", "p106_emptykey", "@tag:{p106ek}",
                    "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt", "REDUCE", "SUM", "1", "@n", "AS", "s",
                ))
                assert agg_e == [{"cnt": "3", "s": "6"}], f"emptykey {stage_label} node{qidx} AGGREGATE got {agg_e}"
                prof_e = nodes_raw[qidx].execute_command(
                    "FT.PROFILE", "p106_emptykey", "AGGREGATE", "QUERY", "@tag:{p106ek}",
                    "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt", "REDUCE", "SUM", "1", "@n", "AS", "s",
                )
                prof_ed = rows_to_dicts([len(prof_e[0])] + prof_e[0])
                assert prof_ed == [{"cnt": "3", "s": "6"}], f"emptykey {stage_label} node{qidx} PROFILE got {prof_ed}"
                raw_e = rows_to_dicts(nodes_raw[qidx].execute_command(
                    "FT.AGGREGATE", "p106_emptykey", "@tag:{p106ek}",
                    "LIMIT", "0", "10",
                    "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt", "REDUCE", "SUM", "1", "@n", "AS", "s",
                ))
                assert raw_e == [{"cnt": "3", "s": "6"}], f"emptykey {stage_label} node{qidx} raw-rows got {raw_e}"

        def slot0_owner_id(node: redis.Redis) -> str:
            for lo, hi, primary, *_ in node.execute_command("CLUSTER", "SLOTS"):
                if lo <= 0 <= hi:
                    return primary[2].decode() if isinstance(primary[2], bytes) else str(primary[2])
            return ""

        try:
            check_emptykey_mig("before_migrate")
            nodes[1].execute_command("CLUSTER", "SETSLOT", 0, "IMPORTING", src_nid)
            nodes[0].execute_command("CLUSTER", "SETSLOT", 0, "MIGRATING", dst_nid)
            nodes[0].execute_command("MIGRATE", "127.0.0.1", ports[1], "", 0, 5000, "COPY", "REPLACE", "KEYS", "")
            check_emptykey_mig("after_restore_before_source_del")
            # Combined P1 regression (empty key "" in slot 0): dual-visible + 3rd shard FORCE_SLOT_MOVED + ON_TIMEOUT RETURN
            try:
                assert nodes[2].execute_command("FT._DEBUG", "CLUSTER", "FORCE_SLOT_MOVED", "1") == "OK"
                assert nodes[2].execute_command("FT.CONFIG", "SET", "ON_TIMEOUT", "RETURN") == "OK"
                for _ in range(5):
                    ek_agg = rows_to_dicts(nodes_raw[2].execute_command(
                        "FT.AGGREGATE", "p106_emptykey", "@tag:{p106ek} @n:[1 1]",
                        "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt",
                        "REDUCE", "SUM", "1", "@n", "AS", "s",
                        "APPLY", "@cnt + 10", "AS", "sum", "TIMEOUT", "50",
                    ))
                    assert ek_agg == [{"cnt": "1", "s": "1", "sum": "11"}], (
                        f"Empty-key dual-visible + FORCE_SLOT_MOVED AGGREGATE overcounted: {ek_agg}"
                    )
                    ek_prof = nodes_raw[2].execute_command(
                        "FT.PROFILE", "p106_emptykey", "AGGREGATE", "QUERY", "@tag:{p106ek} @n:[1 1]",
                        "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt",
                        "REDUCE", "SUM", "1", "@n", "AS", "s",
                        "APPLY", "@cnt + 10", "AS", "sum", "TIMEOUT", "50",
                    )
                    ek_prof_d = rows_to_dicts([len(ek_prof[0])] + ek_prof[0])
                    assert ek_prof_d == [{"cnt": "1", "s": "1", "sum": "11"}], (
                        f"Empty-key dual-visible + FORCE_SLOT_MOVED PROFILE overcounted: {ek_prof_d}"
                    )
            finally:
                nodes[2].execute_command("FT._DEBUG", "CLUSTER", "FORCE_SLOT_MOVED", "0")
                nodes[2].execute_command("FT.CONFIG", "SET", "ON_TIMEOUT", "FAIL")
            nodes[0].delete("")
            check_emptykey_mig("after_source_del_before_setslot_node")
            for n in (nodes[1], nodes[0], nodes[2]):
                n.execute_command("CLUSTER", "SETSLOT", 0, "NODE", dst_nid)
            check_emptykey_mig("after_setslot_node")
        finally:
            if slot0_owner_id(nodes[1]) == dst_nid:
                nodes[0].execute_command("CLUSTER", "SETSLOT", 0, "IMPORTING", dst_nid)
                nodes[1].execute_command("CLUSTER", "SETSLOT", 0, "MIGRATING", src_nid)
                if nodes[1].exists(""):
                    nodes[1].execute_command("MIGRATE", "127.0.0.1", ports[0], "", 0, 5000, "REPLACE", "KEYS", "")
                for n in nodes:
                    n.execute_command("CLUSTER", "SETSLOT", 0, "NODE", src_nid)
            else:
                nodes[0].execute_command("CLUSTER", "SETSLOT", 0, "STABLE")
                nodes[1].execute_command("CLUSTER", "SETSLOT", 0, "STABLE")
                nodes[1].delete("")
            nodes[0].delete("")
            nodes[0 if ek_n1 <= 5460 else (1 if ek_n1 <= 10922 else 2)].delete(ek1)
            nodes[0 if ek_n2 <= 5460 else (1 if ek_n2 <= 10922 else 2)].delete(ek2)
            assert nodes[0].execute_command("FT.DROPINDEX", "p106_emptykey") == "OK"

        assert nodes[0].execute_command("FT.DROPINDEX", "p106_migwin") == "OK"
        assert nodes[0].execute_command("FT.DROPINDEX", "p106_blank") == "OK"
        assert sa.execute_command("FT.DROPINDEX", "p106_blank") == "OK"
        assert nodes[0].execute_command("FT.DROPINDEX", "p106_agg") == "OK"
        assert sa.execute_command("FT.DROPINDEX", "p106_agg") == "OK"
        print(
            "  PASS: gemini-search Phase 70 + 106 (FT.AGGREGATE all 12 reducers + streaming shard Map + "
            "projection pushdown + FT.PROFILE AGGREGATE + cross-node FT.CURSOR + CLUSTER_AGG_MAX_GROUPS)"
        )
    finally:
        for nr in nodes_raw:
            nr.close()
        rc_raw.close()
        sa_raw.close()
        sa.close()
        stop_node(sa_proc)


def test_search_cluster_phase71(
    rc: RedisCluster,
    nodes: list[redis.Redis],
    ports: list[int],
    modules: list[str],
    search_so: str,
    workdir: str,
) -> None:
    """Phase 71: Concurrent 500-slot live MIGRATE zero-duplicate consistency,
    6-node (3M+3R) SIGKILL Master-Replica failover, ON_TIMEOUT FAIL vs RETURN + partial metric,
    and CLUSTER_AUTH_TOKEN RPC authentication rejection."""
    print("[9/9] Testing gemini-search Phase 71 (Live 500-slot MIGRATE, 6-node Failover & RPC Auth)...")

    # ── Part A: Concurrent 500-slot live MIGRATE with continuous FT.SEARCH & FT.HYBRID ──
    rc_raw = cluster_client(protocol=2, host="127.0.0.1", port=ports[0], decode_responses=False)
    nodes_raw = node_clients(ports, decode_responses=False, protocol=2)
    try:
        assert nodes[0].execute_command(
            "FT.CREATE", "p71_mig", "ON", "HASH", "PREFIX", "1", "p71m:",
            "SCHEMA",
            "cat", "TAG",
            "price", "NUMERIC", "SORTABLE",
            "body", "TEXT",
            "emb", "VECTOR", "FLAT", "6", "TYPE", "FLOAT32", "DIM", "8", "DISTANCE_METRIC", "L2",
        ) == "OK"

        rng = random.Random(717171)
        qvec = struct.pack("<8f", *[0.25] * 8)
        for i in range(600):
            v = [rng.uniform(-1.0, 1.0) for _ in range(8)]
            rc_raw.hset(f"p71m:{i:04d}", mapping={
                b"cat": f"c{i % 5}".encode(),
                b"price": str(10 + i).encode(),
                b"body": f"alpha item{i} cluster search".encode(),
                b"emb": struct.pack("<8f", *v),
            })

        assert nodes[2].execute_command("FT.SEARCH", "p71_mig", "*", "LIMIT", "0", "0") == [600]
        info_pre = parse_kv_list(nodes[0].execute_command("FT.INFO", "p71_mig"))
        assert int(info_pre["num_docs"]) == 600

        stop_ev = threading.Event()
        query_errors: list[str] = []
        query_count = [0]

        def query_worker() -> None:
            q_node = node_client(protocol=2, host="127.0.0.1", port=ports[2], decode_responses=True)
            q_node_raw = node_client(protocol=2, host="127.0.0.1", port=ports[2], decode_responses=False)
            try:
                while not stop_ev.is_set():
                    res = q_node.execute_command(
                        "FT.SEARCH", "p71_mig", "*", "SORTBY", "price", "ASC",
                        "NOCONTENT", "LIMIT", "0", "50"
                    )
                    ids = res[1:]
                    if len(ids) != len(set(ids)):
                        query_errors.append(f"Duplicate doc_ids in FT.SEARCH during MIGRATE: {ids}")
                        return
                    hres = q_node_raw.execute_command(
                        "FT.HYBRID", "p71_mig", "SEARCH", "alpha",
                        "VSIM", "@emb", "$qv", "KNN", "20",
                        "COMBINE", "RRF", "PARAMS", "2", "qv", qvec,
                        "NOCONTENT", "LIMIT", "0", "20", "DIALECT", "2",
                    )
                    hids = hres[1:]
                    if len(hids) != len(set(hids)):
                        query_errors.append(f"Duplicate doc_ids in FT.HYBRID during MIGRATE: {hids}")
                        return
                    pres = q_node.execute_command(
                        "FT.PROFILE", "p71_mig", "AGGREGATE", "QUERY", "*",
                        "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt",
                    )
                    if not (isinstance(pres, list) and len(pres) == 2 and pres[0]):
                        query_errors.append(f"Malformed FT.PROFILE AGGREGATE reply during MIGRATE: {pres}")
                        return
                    cnt_row = dict(zip(pres[0][0][0::2], pres[0][0][1::2]))
                    if int(cnt_row.get("cnt", -1)) != 600:
                        query_errors.append(f"Unexpected FT.PROFILE AGGREGATE count during MIGRATE: {cnt_row}")
                        return
                    query_count[0] += 1
            except Exception as exc:
                query_errors.append(f"Concurrent query exception during MIGRATE: {exc}")
            finally:
                q_node.close()
                q_node_raw.close()

        worker = threading.Thread(target=query_worker, daemon=True)
        worker.start()

        src_id = nodes[0].execute_command("CLUSTER", "MYID")
        dst_id = nodes[1].execute_command("CLUSTER", "MYID")
        migrated_keys = 0
        for slot in range(0, 500):
            nodes[1].execute_command("CLUSTER", "SETSLOT", slot, "IMPORTING", src_id)
            nodes[0].execute_command("CLUSTER", "SETSLOT", slot, "MIGRATING", dst_id)
            while True:
                keys = nodes[0].execute_command("CLUSTER", "GETKEYSINSLOT", slot, 100)
                if not keys:
                    break
                migrate_keys(nodes[0], ports[1], keys)
                migrated_keys += len(keys)
            for n in nodes:
                n.execute_command("CLUSTER", "SETSLOT", slot, "NODE", dst_id)

        stop_ev.set()
        worker.join(timeout=10)
        assert not query_errors, f"Part A MIGRATE errors: {query_errors}"
        assert query_count[0] >= 5, f"Expected concurrent queries during MIGRATE, got {query_count[0]}"
        assert migrated_keys > 0, "Expected at least one key migrated in slots 0..499"

        for idx, n in enumerate(nodes):
            cnt = n.execute_command("FT.SEARCH", "p71_mig", "*", "LIMIT", "0", "0")
            assert cnt == [600], f"Post-MIGRATE count mismatch on node {idx}: {cnt}"
        info_post = parse_kv_list(nodes[0].execute_command("FT.INFO", "p71_mig"))
        assert int(info_post["num_docs"]) == 600, f"Post-MIGRATE FT.INFO mismatch: {info_post}"
        assert nodes[0].execute_command("FT.DROPINDEX", "p71_mig") == "OK"
    finally:
        for nr in nodes_raw:
            nr.close()
        rc_raw.close()

    # ── Part B: 6-Node (3M + 3R) Failover + ON_TIMEOUT FAIL/RETURN + CLUSTER_AUTH_TOKEN ──
    ha_ports = cluster_ports(6)
    ha_dir = os.path.join(workdir, "ha_6node")
    ha_procs: list[subprocess.Popen] = []
    ha_nodes: list[redis.Redis] = []
    ha_rc = None
    try:
        mod_args = {search_so: ["CLUSTER_AUTH_TOKEN", "p71secret"]}
        for i, p in enumerate(ha_ports):
            ha_procs.append(
                start_cluster_node(
                    p, modules, os.path.join(ha_dir, f"n{i}"),
                    node_timeout_ms=2000, module_args=mod_args,
                )
            )
        ha_nodes = node_clients(ha_ports, decode_responses=True, protocol=2)

        # Assign slots to 3 masters (0, 1, 2)
        ranges = [(0, 5460), (5461, 10922), (10923, 16383)]
        for c, (lo, hi) in zip(ha_nodes[:3], ranges):
            c.execute_command("CLUSTER", "ADDSLOTS", *range(lo, hi + 1))

        # Meet all 6 nodes
        for p in ha_ports[1:]:
            ha_nodes[0].execute_command("CLUSTER", "MEET", "127.0.0.1", p, bus_port(p))

        deadline = time.time() + 15.0
        while time.time() < deadline:
            if all("cluster_known_nodes:6" in c.execute_command("CLUSTER", "INFO") for c in ha_nodes):
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("6-node cluster did not discover all 6 nodes")

        # Attach replicas (3->0, 4->1, 5->2)
        master_ids = [ha_nodes[i].execute_command("CLUSTER", "MYID") for i in range(3)]
        for i in range(3):
            ha_nodes[3 + i].execute_command("CLUSTER", "REPLICATE", master_ids[i])

        # Wait for cluster_state:ok, all 3 replicas linked, and all RPC ports discovered
        deadline = time.time() + 20.0
        while time.time() < deadline:
            ok_state = all("cluster_state:ok" in c.execute_command("CLUSTER", "INFO") for c in ha_nodes[:3])
            repl_up = all(
                ha_nodes[3 + i].info("replication").get("master_link_status") == "up"
                for i in range(3)
            )
            dbg0 = parse_kv_list(ha_nodes[0].execute_command("FT._DEBUG", "CLUSTER"))
            peers_ready = (
                len(dbg0.get("nodes", [])) == 6
                and all(parse_kv_list(n)["discovered"] == 1 for n in dbg0["nodes"])
            )
            if ok_state and repl_up and peers_ready:
                break
            time.sleep(0.2)
        else:
            raise RuntimeError("6-node cluster did not converge in time")

        # 1. Verify CLUSTER_AUTH_TOKEN active, authenticated PING passes, unauth raw TCP rejected
        dbg0 = parse_kv_list(ha_nodes[0].execute_command("FT._DEBUG", "CLUSTER"))
        assert dbg0["rpc_auth_enabled"] == 1, f"Expected rpc_auth_enabled=1: {dbg0}"
        ping_res = ha_nodes[0].execute_command("FT._DEBUG", "CLUSTER", "PING")
        assert len(ping_res) == 5
        assert all(parse_kv_list(p)["status"] == "OK" for p in ping_res), f"Auth PING failed: {ping_res}"

        # Send a raw unauthenticated kRpcPing frame to Master 0's RPC port -> must be rejected!
        rpc_port0 = int(dbg0["my_rpc_port"])
        # Header layout (30B): magic(4) ver(2) op(2) flags(2) req_id(8) payload_len(4) hcrc(4) pcrc(4)
        hdr22 = b"GMSC" + struct.pack("<HHHQI", 2, 1, 0, 999, 0)
        hcrc = zlib.crc32(hdr22) & 0xFFFFFFFF
        raw_frame = hdr22 + struct.pack("<II", hcrc, 0)
        raw_sock = socket.create_connection(("127.0.0.1", rpc_port0), timeout=3.0)
        try:
            raw_sock.sendall(raw_frame)
            resp_bytes = raw_sock.recv(256)
            assert len(resp_bytes) >= 0  # Either error frame followed by close or immediate EOF
        finally:
            raw_sock.close()
        time.sleep(0.05)
        dbg0_after_auth = parse_kv_list(ha_nodes[0].execute_command("FT._DEBUG", "CLUSTER"))
        assert int(dbg0_after_auth["rpc_server_auth_rejected"]) >= 1, (
            f"Expected rpc_server_auth_rejected >= 1, got: {dbg0_after_auth}"
        )

        # 2. Create index & insert 300 docs across all 3 masters, then WAIT for replica sync
        assert ha_nodes[0].execute_command(
            "FT.CREATE", "p71_ha", "ON", "HASH", "PREFIX", "1", "p71ha:",
            "SCHEMA", "cat", "TAG", "price", "NUMERIC", "SORTABLE",
        ) == "OK"

        ha_rc = cluster_client(protocol=2, host="127.0.0.1", port=ha_ports[0], decode_responses=True)
        for i in range(300):
            ha_rc.hset(f"p71ha:{i:03d}", mapping={"cat": f"g{i % 6}", "price": str(100 + i)})
        # WAIT on these admin connections alone does not cover ha_rc's writes.
        for m in ha_nodes[:3]:
            assert m.execute_command("WAIT", 1, 3000) >= 1
        group = [(i, port, ha_nodes[i]) for i, port in enumerate(ha_ports)]
        wait_for_seed(group[:3], group[3:])

        assert ha_nodes[0].execute_command("FT.SEARCH", "p71_ha", "*", "LIMIT", "0", "0") == [300]
        assert int(parse_kv_list(ha_nodes[0].execute_command("FT.INFO", "p71_ha"))["num_docs"]) == 300

        # 3. SIGKILL Master 1!
        stop_node(ha_procs[1], crash=True)

        # 4. ON_TIMEOUT FAIL (default) MUST raise an error (never silent partial result)
        try:
            ha_nodes[0].execute_command("FT.SEARCH", "p71_ha", "*", "LIMIT", "0", "0")
            raise AssertionError("Expected FT.SEARCH to fail under ON_TIMEOUT FAIL when Master 1 is killed")
        except ResponseError:
            pass

        # 5. Switch Master 0 to ON_TIMEOUT RETURN -> returns partial results + increments metric
        assert ha_nodes[0].execute_command("FT.CONFIG", "SET", "ON_TIMEOUT", "RETURN") == "OK"
        partial_res = ha_nodes[0].execute_command("FT.SEARCH", "p71_ha", "*", "LIMIT", "0", "0")
        assert 100 <= partial_res[0] < 300, f"Expected partial count in [100, 300), got {partial_res}"
        dbg_partial = parse_kv_list(ha_nodes[0].execute_command("FT._DEBUG", "CLUSTER"))
        assert int(dbg_partial["cluster_partial_results_total"]) >= 1, (
            f"Expected cluster_partial_results_total >= 1: {dbg_partial}"
        )

        # 6. Wait for Replica 1 (node 4) to automatically promote to new Master
        killed_master_id = master_ids[1]
        promoted_replica_id = ha_nodes[4].execute_command("CLUSTER", "MYID")
        deadline = time.time() + 20.0
        while time.time() < deadline:
            dbg_now = parse_kv_list(ha_nodes[0].execute_command("FT._DEBUG", "CLUSTER"))
            active_masters = [
                parse_kv_list(n) for n in dbg_now.get("nodes", [])
                if parse_kv_list(n)["role"] == "master"
                and parse_kv_list(n)["healthy"] == 1
                and parse_kv_list(n)["owns_slots"] == 1
                and parse_kv_list(n)["discovered"] == 1
            ]
            active_ids = {m["node_id"] for m in active_masters}
            if (
                len(active_masters) == 3
                and promoted_replica_id in active_ids
                and killed_master_id not in active_ids
            ):
                break
            time.sleep(0.2)
        else:
            raise RuntimeError("Replica 1 did not promote to healthy slot-owning Master in time")

        # 7. Switch back to ON_TIMEOUT FAIL -> 100% full recovery (300/300 docs!)
        assert ha_nodes[0].execute_command("FT.CONFIG", "SET", "ON_TIMEOUT", "FAIL") == "OK"
        recovered = ha_nodes[0].execute_command("FT.SEARCH", "p71_ha", "*", "LIMIT", "0", "0")
        assert recovered == [300], f"Expected full 300-doc recovery after failover, got {recovered}"
        info_rec = parse_kv_list(ha_nodes[0].execute_command("FT.INFO", "p71_ha"))
        assert int(info_rec["num_docs"]) == 300, f"Post-failover FT.INFO mismatch: {info_rec}"
        top10 = ha_nodes[0].execute_command("FT.SEARCH", "p71_ha", "*", "SORTBY", "price", "ASC", "LIMIT", "0", "10")
        assert top10[0] == 300 and len(top10) == 1 + 10 * 2 and top10[1] == "p71ha:000", (
            f"Unexpected post-failover SORTBY top10: {top10[:5]}"
        )

        print(
            f"  PASS: gemini-search Phase 71 (500-slot live MIGRATE zero-dup across {query_count[0]} queries, "
            "6-node 3M+3R SIGKILL failover 100% recovery, ON_TIMEOUT FAIL/RETURN, CLUSTER_AUTH_TOKEN)"
        )
    finally:
        if ha_rc:
            ha_rc.close()
        for c in ha_nodes:
            c.close()
        stop_nodes(ha_procs)


def test_search_cluster_pq(rc: redis.RedisCluster, nodes: list[redis.Redis]) -> None:
    """Verify PQ (PQ4/PQ8 + PQ_ROTATE) DDL 2PC, per-shard async training, and scatter-gather KNN."""
    print("\n--- Search Cluster PQ (Phase 90): DDL 2PC, Async Training & Scatter-Gather KNN ---")
    import struct

    dim = 64
    idx = "c_pq_idx"
    nodes[0].execute_command(
        "FT.CREATE", idx, "ON", "HASH", "PREFIX", "1", "cpq:",
        "SCHEMA",
        "tag", "TAG",
        "vec", "VECTOR", "HNSW", "24",
        "TYPE", "FLOAT32", "DIM", str(dim), "DISTANCE_METRIC", "COSINE",
        "M", "12", "EF_CONSTRUCTION", "64",
        "QUANTIZATION", "PQ", "PQ_M", "8", "PQ_NBITS", "4",
        "PQ_TRAIN_SIZE", "32", "PQ_ROTATE", "ON",
        "RERANK", "FP16", "OVERSAMPLE", "4",
    )

    def _pq_field_map(node: redis.Redis) -> dict:
        raw = node.execute_command("FT.INFO", idx)
        info_map = {raw[i]: raw[i + 1] for i in range(0, len(raw), 2)}
        for f in info_map["fields"]:
            if f[0] == "vec":
                return {f[j]: f[j + 1] for j in range(2, len(f), 2)}
        raise AssertionError(f"vec field missing in FT.INFO: {info_map}")

    # All 3 nodes must receive PQ schema via 2PC DDL
    for n_idx, node in enumerate(nodes):
        fmap = _pq_field_map(node)
        assert fmap.get("quantization") == "PQ" and fmap.get("pq_nbits") == 4 and fmap.get("pq_m") == 8, (
            f"Node {n_idx} missing PQ schema in FT.INFO: {fmap}"
        )

    # Insert 180 distinct deterministic vectors across all 3 shards (~60/shard >= PQ_TRAIN_SIZE=32)
    import random
    rng = random.Random(8401)
    target_blob = b""
    for i in range(180):
        vals = [rng.gauss(0.0, 1.0) for _ in range(dim)]
        blob = struct.pack(f"<{dim}f", *vals)
        if i == 77:
            target_blob = blob
        rc.hset(f"cpq:{i}", mapping={"tag": "odd" if i % 2 else "even", "vec": blob})

    # Wait for all 3 shards to finish async PQ training
    deadline = time.time() + 10.0
    trained_shards = 0
    while time.time() < deadline:
        trained_shards = sum(1 for node in nodes if _pq_field_map(node).get("pq_state") == "trained")
        if trained_shards == len(nodes):
            break
        time.sleep(0.05)
    assert trained_shards == len(nodes), f"Expected all {len(nodes)} shards trained, got {trained_shards}"

    # Scatter-gather KNN from each coordinator node must find cpq:77 as top-1
    for n_idx, node in enumerate(nodes):
        res = node.execute_command(
            "FT.SEARCH", idx, "*=>[KNN 5 @vec $q EF_RUNTIME 48]",
            "PARAMS", "2", "q", target_blob, "NOCONTENT",
        )
        assert res[0] == 5 and res[1] == "cpq:77", (
            f"Node {n_idx} scatter-gather PQ KNN failed: {res}"
        )

    nodes[0].execute_command("FT.DROPINDEX", idx, "DD")
    print("  [PASS] Search Cluster PQ (3-shard 2PC DDL, per-shard async PQ4+FP16 training, scatter-gather KNN)")


def main() -> int:
    bloom_so = sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_bloom.so"
    json_so = sys.argv[2] if len(sys.argv) > 2 else "./build/gemini_json.so"
    search_so = sys.argv[3] if len(sys.argv) > 3 else "./build/gemini_search.so"

    modules = [bloom_so, json_so]
    if os.path.exists(search_so):
        modules.append(search_so)

    for p in (bloom_so, json_so):
        if not os.path.exists(p):
            print(f"ERROR: module not found: {p}", file=sys.stderr)
            return 1

    ports = cluster_ports(3)
    workdir = tempfile.mkdtemp(prefix="gemini_cluster_test_")
    procs: list[subprocess.Popen] = []
    nodes: list[redis.Redis] = []
    rc = None
    try:
        print(f"Starting 3-node Redis 7 Cluster on ports {ports} (modules={len(modules)})...")
        for idx, p in enumerate(ports):
            procs.append(start_cluster_node(p, modules, os.path.join(workdir, f"node{idx}")))
        nodes = setup_3node_cluster(ports)
        rc = cluster_client(protocol=2, host="127.0.0.1", port=ports[0], decode_responses=True)

        test_routing_and_keyspecs(rc, nodes)
        test_live_slot_migration(rc, nodes, ports)
        if os.path.exists(search_so):
            test_search_cluster_phase66(nodes, ports)
            test_search_cluster_phase67(rc, nodes, procs, ports, modules, workdir)
            test_search_cluster_phase68_golden_parity(rc, nodes, ports, modules, workdir)
            test_search_cluster_phase69(rc, nodes, ports, modules, workdir)
            test_search_cluster_phase70(rc, nodes, ports, modules, workdir)
            test_search_cluster_phase71(rc, nodes, ports, modules, search_so, workdir)
            test_search_cluster_pq(rc, nodes)
    finally:
        try:
            stop_nodes()
        finally:
            if rc:
                rc.close()
            for c in nodes:
                c.close()
            shutil.rmtree(workdir, ignore_errors=True)
    print("\nAll Redis 7 Cluster integration tests PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
