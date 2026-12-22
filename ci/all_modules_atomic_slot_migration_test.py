#!/usr/bin/env python3
"""
End-to-end Valkey 9.1 Atomic Slot Migration (CLUSTER MIGRATESLOTS) test with all 9 modules loaded.

Topology:
  - Node A (primary): initially owns all 16384 slots
  - Node B (primary, appendonly yes, aof-use-rdb-preamble no): initially owns 0 slots
  - Node B2 (replica of Node B): verifies imported slot data replicates to target replicas

Verifies:
  1. All 9 modules simultaneously loaded on every node allow CLUSTER MIGRATESLOTS.
  2. Rich data across all 9 modules (including multi-chunk LOADCHUNK payloads for Bloom,
     Bitmap, Graph, RateLimit, Queue, TimeSeries, and CRDT, plus Search ON HASH & ON JSON)
     migrates atomically from A -> B with exact DEBUG DIGEST-VALUE parity.
  3. Node B2 (replica of B) receives identical data & DEBUG DIGEST-VALUE.
  4. Source node A cleans up exported slot keys and Search/TimeSeries secondary indexes.
  5. Post-migration operations (RL.SETTLE, Q.ACK, TS.MRANGE, FT.SEARCH, CRDT write) succeed on B.
  6. Target node B survives full AOF reload (no RDB preamble) with identical digests.
  7. Cancelling an in-flight migration leaves source unchanged and target clean.

Usage:
  python3 ci/all_modules_atomic_slot_migration_test.py <build_dir>
"""

import os
import shutil
import struct
import sys
import tempfile
import time

import redis

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "ci"))
from cluster_helpers import bus_port, cluster_ports  # noqa: E402
from cluster_servers import node_client, start_node, stop_node  # noqa: E402

MODULES = [
    "gemini_bloom.so",
    "gemini_json.so",
    "gemini_search.so",
    "gemini_bitmap.so",
    "gemini_timeseries.so",
    "gemini_graph.so",
    "gemini_ratelimit.so",
    "gemini_queue.so",
    "gemini_crdt.so",
]

TAG = "{asm9}"


def key_slot(key: str) -> int:
    s = key.find("{")
    if s != -1:
        e = key.find("}", s + 1)
        if e != -1 and e > s + 1:
            key = key[s + 1 : e]
    crc = 0
    for b in key.encode():
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if (crc & 0x8000) else (crc << 1) & 0xFFFF
    return crc & 0x3FFF


def server_bin() -> str:
    return os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or "valkey-server"


def build_node_cmd(port: int, node_dir: str, mod_paths: list[str], extra: list[str] | None = None) -> list[str]:
    cmd = [
        server_bin(),
        "--bind", "127.0.0.1",
        "--port", str(port),
        "--dir", node_dir,
        "--dbfilename", f"dump_{port}.rdb",
        "--save", "",
        "--cluster-enabled", "yes",
        "--cluster-config-file", f"nodes_{port}.conf",
        "--cluster-node-timeout", "5000",
        "--cluster-port", str(bus_port(port)),
        "--enable-debug-command", "yes",
        "--repl-diskless-sync-delay", "0",
        "--GeminiCRDT.site-id", "dc1",
    ]
    for mp in mod_paths:
        cmd.extend(["--loadmodule", mp])
    if extra:
        cmd.extend(extra)
    return cmd


def slot_owner(client: redis.Redis, slot: int) -> str | None:
    nodes_raw = client.execute_command("CLUSTER", "NODES")
    if isinstance(nodes_raw, bytes):
        nodes_raw = nodes_raw.decode()
    for line in nodes_raw.splitlines():
        parts = line.split()
        for rng in parts[8:]:
            if rng.startswith("["):
                continue
            lo, _, hi = rng.partition("-")
            if int(lo) <= slot <= int(hi or lo):
                return parts[0]
    return None


def wait_cluster_ready(clients: list[redis.Redis], expected_nodes: int, timeout: float = 20.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        ok = True
        for c in clients:
            info = c.execute_command("CLUSTER", "INFO")
            if isinstance(info, bytes):
                info = info.decode()
            nodes = c.execute_command("CLUSTER", "NODES")
            if isinstance(nodes, bytes):
                nodes = nodes.decode()
            if "cluster_state:ok" not in info or len(nodes.splitlines()) != expected_nodes:
                ok = False
                break
        if ok:
            return
        time.sleep(0.1)
    raise AssertionError("Cluster did not reach cluster_state:ok")


def wait_replica_synced(primary: redis.Redis, replica: redis.Redis, timeout: float = 15.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        pinfo = primary.info("replication")
        rinfo = replica.info("replication")
        if (
            rinfo.get("master_link_status") == "up"
            and rinfo.get("master_replid") == pinfo.get("master_replid")
            and rinfo.get("slave_repl_offset", -1) >= pinfo.get("master_repl_offset", 0)
        ):
            return
        time.sleep(0.05)
    raise AssertionError("Replica did not catch up with primary")


def wait_search_docs(client: redis.Redis, index: str, query: str, expected: int, timeout: float = 10.0) -> int:
    deadline = time.monotonic() + timeout
    last = -1
    while time.monotonic() < deadline:
        res = client.execute_command("FT.SEARCH", index, query, "NOCONTENT")
        last = int(res[0])
        if last == expected:
            return last
        time.sleep(0.05)
    raise AssertionError(f"FT.SEARCH {index} {query!r}: expected {expected}, got {last}")


def populate_all_modules(c: redis.Redis) -> tuple[list[str], dict]:
    keys: list[str] = []
    meta: dict = {}

    # 1. gemini-bloom: BF, CF, CMS, TopK, T-Digest
    k_bf = f"{TAG}:bf"
    c.execute_command("BF.RESERVE", k_bf, "0.001", "5000")
    c.execute_command("BF.MADD", k_bf, *[f"bf-item-{i}" for i in range(600)])
    keys.append(k_bf)

    k_cf = f"{TAG}:cf"
    c.execute_command("CF.RESERVE", k_cf, "2048")
    for i in range(200):
        c.execute_command("CF.ADD", k_cf, f"cf-item-{i}")
    keys.append(k_cf)

    k_cms = f"{TAG}:cms"
    c.execute_command("CMS.INITBYDIM", k_cms, "200", "5")
    c.execute_command("CMS.INCRBY", k_cms, "alpha", "7", "beta", "13")
    keys.append(k_cms)

    k_topk = f"{TAG}:topk"
    c.execute_command("TOPK.RESERVE", k_topk, "5", "50", "4", "0.9")
    c.execute_command("TOPK.ADD", k_topk, "a", "a", "a", "b", "b", "c")
    keys.append(k_topk)

    k_td = f"{TAG}:td"
    c.execute_command("TDIGEST.CREATE", k_td, "COMPRESSION", "100")
    c.execute_command("TDIGEST.ADD", k_td, *[str(i * 1.5) for i in range(1, 200)])
    keys.append(k_td)

    # 2. gemini-json + 3. gemini-search (ON HASH and ON JSON)
    c.execute_command(
        "FT.CREATE", "idx_asm_hash", "ON", "HASH", "PREFIX", "1", f"{TAG}:hdoc:",
        "SCHEMA", "title", "TEXT", "tag", "TAG", "score", "NUMERIC",
        "vec", "VECTOR", "FLAT", "6", "TYPE", "FLOAT32", "DIM", "4", "DISTANCE_METRIC", "COSINE",
    )
    c.execute_command(
        "FT.CREATE", "idx_asm_json", "ON", "JSON", "PREFIX", "1", f"{TAG}:jdoc:",
        "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG", "$.score", "AS", "score", "NUMERIC",
    )
    vec = struct.pack("<4f", 1.0, 0.5, 0.25, 0.0)
    for i in range(15):
        kh = f"{TAG}:hdoc:{i}"
        c.hset(kh, mapping={"title": f"valkey atomic slot doc {i}", "tag": "asm", "score": str(100 + i), "vec": vec})
        keys.append(kh)
        kj = f"{TAG}:jdoc:{i}"
        c.execute_command(
            "JSON.SET", kj, "$",
            f'{{"title":"valkey json slot doc {i}","cat":"asm","score":{200 + i},"items":[1,2,3]}}',
        )
        keys.append(kj)

    # 4. gemini-bitmap (multi-chunk RB.LOADCHUNK across 64-bit containers)
    k_bm = f"{TAG}:bm"
    for hi in range(20):
        base = (hi << 32) | (hi * 100000)
        vals = [str(base + j * 3) for j in range(1500)]
        c.execute_command("RB.ADD", k_bm, *vals)
    keys.append(k_bm)

    # 5. gemini-timeseries (source + compaction destination + label inverted index)
    k_ts_src = f"{TAG}:ts:src"
    k_ts_dst = f"{TAG}:ts:dst"
    c.execute_command("TS.CREATE", k_ts_src, "LABELS", "metric", "cpu", "host", "node1", "suite", "asm9")
    c.execute_command("TS.CREATE", k_ts_dst, "LABELS", "metric", "cpu_avg", "host", "node1", "suite", "asm9")
    c.execute_command("TS.CREATERULE", k_ts_src, k_ts_dst, "AGGREGATION", "avg", "60000")
    for i in range(500):
        c.execute_command("TS.ADD", k_ts_src, str(100000 + i * 1000), str(20.0 + (i % 17) * 0.5))
    keys.extend([k_ts_src, k_ts_dst])

    # 6. gemini-graph (multi-chunk G.LOADCHUNK > 64 KiB)
    k_g = f"{TAG}:graph"
    big_note = "g" * 600
    for i in range(180):
        c.execute_command("G.NODE.SET", k_g, f"n{i}", "LABELS", "1", "Person", "STRING_PROPS", "1", "note", big_note)
        if i > 0:
            c.execute_command("G.EDGE.ADD", k_g, f"n{i - 1}", f"n{i}", "KNOWS", "VALID_FROM", str(1000 + i))
    keys.append(k_g)

    # 7. gemini-ratelimit (composite rules + active concurrency lease)
    k_rl = f"{TAG}:rl"
    c.execute_command(
        "RL.CREATE", k_rl,
        "RULE", "rpm", "GCRA", "LIMIT", "100", "PERIOD", "60000", "BURST", "10",
        "RULE", "tpm", "TOKEN_BUCKET", "CAPACITY", "10000", "REFILL", "10000", "PERIOD", "60000", "MAX_DEBT", "1000",
        "RULE", "conc", "CONCURRENCY", "LIMIT", "10", "DEFAULT_TTL", "60000",
    )
    acq = c.execute_command(
        "RL.ACQUIRE", k_rl, "LEASE", "lease-asm-1", "TTL", "60000",
        "COST", "rpm", "1", "tpm", "500", "conc", "1",
    )
    acq_map = dict(zip(acq[0::2], acq[1::2]))
    assert acq_map.get(b"allowed") == 1, f"RL.ACQUIRE failed: {acq}"
    meta["rl_key"] = k_rl
    keys.append(k_rl)

    # 8. gemini-queue (multi-chunk payload + ready + delayed + active lease + DAG)
    k_q = f"{TAG}:queue"
    payload = "p" * 1024
    for i in range(90):
        c.execute_command("Q.ENQUEUE", k_q, f"{payload}-{i}", "ID", f"bulk-{i}", "PRIORITY", str(i % 5))
    c.execute_command("Q.ENQUEUE", k_q, "delayed-job", "ID", "job-delayed", "DELAY", "60000")
    c.execute_command("Q.ENQUEUE", k_q, "parent-job", "ID", "job-parent", "PRIORITY", "100")
    c.execute_command("Q.ENQUEUE", k_q, "child-job", "ID", "job-child", "DEPENDS_ON", "1", "job-parent")
    deq = c.execute_command("Q.DEQUEUE", k_q, "COUNT", "1", "LEASE_TTL", "60000")
    assert deq and len(deq) == 1, f"Q.DEQUEUE failed: {deq}"
    job_entry = deq[0]
    if isinstance(job_entry, dict):
        d = { (k.decode() if isinstance(k, bytes) else k): (v.decode() if isinstance(v, bytes) else v) for k, v in job_entry.items() }
    else:
        d = { (job_entry[i].decode() if isinstance(job_entry[i], bytes) else job_entry[i]): (job_entry[i+1].decode() if isinstance(job_entry[i+1], bytes) else job_entry[i+1]) for i in range(0, len(job_entry), 2) }
    meta["q_job_id"] = str(d["id"])
    meta["q_lease_id"] = str(d["lease_id"])
    meta["q_key"] = k_q
    keys.append(k_q)

    # 9. gemini-crdt (counter + multi-chunk OR-Set > 64 KiB)
    k_crdt_c = f"{TAG}:crdt:cnt"
    c.execute_command("CRDT.COUNTER.INCRBY", k_crdt_c, "42")
    k_crdt_s = f"{TAG}:crdt:set"
    for start in range(0, 3000, 500):
        c.execute_command("CRDT.SET.ADD", k_crdt_s, *[f"member-{j:05d}" for j in range(start, start + 500)])
    meta["crdt_set"] = k_crdt_s
    keys.extend([k_crdt_c, k_crdt_s])

    return keys, meta


def record_digests(c: redis.Redis, keys: list[str]) -> dict[str, bytes]:
    out = {}
    for k in keys:
        d = c.execute_command("DEBUG", "DIGEST-VALUE", k)
        out[k] = d[0] if isinstance(d, list) else d
    return out


def main() -> None:
    build_dir = sys.argv[1] if len(sys.argv) > 1 else "./build"
    mod_paths = [os.path.abspath(os.path.join(build_dir, m)) for m in MODULES]
    for mp in mod_paths:
        if not os.path.exists(mp):
            raise FileNotFoundError(f"Missing module: {mp}")

    workdir = tempfile.mkdtemp(prefix="gemini_all9_asm_")
    ports = cluster_ports(3)
    pa, pb, pb2 = ports
    dir_a = os.path.join(workdir, "node_a")
    dir_b = os.path.join(workdir, "node_b")
    dir_b2 = os.path.join(workdir, "node_b2")
    for d in (dir_a, dir_b, dir_b2):
        os.makedirs(d, exist_ok=True)

    procs = []
    clients = []
    try:
        cmd_a = build_node_cmd(pa, dir_a, mod_paths)
        cmd_b = build_node_cmd(pb, dir_b, mod_paths, ["--appendonly", "yes", "--aof-use-rdb-preamble", "no"])
        cmd_b2 = build_node_cmd(pb2, dir_b2, mod_paths)

        proc_a = start_node(cmd_a, pa, dir_a)
        procs.append(proc_a)
        proc_b = start_node(cmd_b, pb, dir_b)
        procs.append(proc_b)
        proc_b2 = start_node(cmd_b2, pb2, dir_b2)
        procs.append(proc_b2)

        ca = node_client(host="127.0.0.1", port=pa, protocol=2)
        cb = node_client(host="127.0.0.1", port=pb, protocol=2)
        cb2 = node_client(host="127.0.0.1", port=pb2, protocol=2)
        clients.extend([ca, cb, cb2])

        # Verify all 9 modules loaded on Valkey 9.1+
        ver = ca.info("server").get("valkey_version", "")
        print(f"Server: Valkey {ver}, loaded {len(mod_paths)} modules on 3 nodes (A={pa}, B={pb}, B2={pb2})")
        assert ver.startswith("9."), f"Expected Valkey 9.x, got {ver}"

        # Form cluster: A owns 0-16383, B owns none, B2 replicates B
        ca.execute_command("CLUSTER", "MEET", "127.0.0.1", str(pb), str(bus_port(pb)))
        ca.execute_command("CLUSTER", "MEET", "127.0.0.1", str(pb2), str(bus_port(pb2)))
        ca.execute_command("CLUSTER", "ADDSLOTSRANGE", "0", "16383")
        wait_cluster_ready([ca, cb, cb2], expected_nodes=3)

        a_id = ca.execute_command("CLUSTER", "MYID").decode()
        b_id = cb.execute_command("CLUSTER", "MYID").decode()
        cb2.execute_command("CLUSTER", "REPLICATE", b_id)
        wait_replica_synced(cb, cb2)

        # Populate all 9 modules in slot(TAG)
        slot = key_slot(TAG)
        keys, meta = populate_all_modules(ca)
        # Wait for DDL broadcast to reach B and B2
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            idxs = {x.decode() if isinstance(x, bytes) else x for x in cb.execute_command("FT._LIST")}
            if {"idx_asm_hash", "idx_asm_json"}.issubset(idxs):
                break
            time.sleep(0.1)
        else:
            raise AssertionError("Search index DDL did not replicate to node B")

        assert wait_search_docs(ca, "idx_asm_hash", "@tag:{asm}", 15) == 15
        assert wait_search_docs(ca, "idx_asm_json", "@cat:{asm}", 15) == 15
        ts_before = ca.execute_command("TS.MRANGE", "-", "+", "FILTER", "suite=asm9")
        assert len(ts_before) == 2, f"Expected 2 TS series before migration, got {len(ts_before)}"

        digests_before = record_digests(ca, keys)
        print(f"Populated {len(keys)} keys across all 9 modules in slot {slot}")

        # Execute Valkey 9 Atomic Slot Migration A -> B
        reply = ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b_id)
        assert reply in (b"OK", "OK"), f"Unexpected MIGRATESLOTS reply: {reply}"

        deadline = time.monotonic() + 60.0
        while time.monotonic() < deadline:
            if (
                slot_owner(cb, slot) == b_id
                and slot_owner(ca, slot) == b_id
                and cb.execute_command("CLUSTER", "COUNTKEYSINSLOT", slot) == len(keys)
            ):
                break
            time.sleep(0.1)
        else:
            raise AssertionError(
                f"Migration did not complete: A={ca.execute_command('CLUSTER', 'GETSLOTMIGRATIONS')} "
                f"B={cb.execute_command('CLUSTER', 'GETSLOTMIGRATIONS')}"
            )

        # 1. Verify exact digests on B
        digests_b = record_digests(cb, keys)
        for k in keys:
            assert digests_b[k] == digests_before[k], f"Digest mismatch on B for {k}: {digests_b[k]} != {digests_before[k]}"
        print("PASS [1/6]: All 9-module keys migrated to B with exact DEBUG DIGEST-VALUE parity")

        # 2. Verify replica B2 received identical digests
        wait_replica_synced(cb, cb2)
        cb2.execute_command("READONLY")
        digests_b2 = record_digests(cb2, keys)
        for k in keys:
            assert digests_b2[k] == digests_before[k], f"Digest mismatch on replica B2 for {k}"
        print("PASS [2/6]: Target replica B2 synced with exact DEBUG DIGEST-VALUE parity")

        # 3. Verify source A cleaned up slot keys and secondary indexes (Search & TimeSeries)
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if ca.execute_command("CLUSTER", "COUNTKEYSINSLOT", slot) == 0:
                break
            time.sleep(0.05)
        assert ca.execute_command("CLUSTER", "COUNTKEYSINSLOT", slot) == 0
        # Local index on B should have all 15 hash & 15 json docs; cluster query from A or B sees exact 15
        assert wait_search_docs(cb, "idx_asm_hash", "@tag:{asm}", 15) == 15
        assert wait_search_docs(cb, "idx_asm_json", "@cat:{asm}", 15) == 15
        assert wait_search_docs(ca, "idx_asm_hash", "@tag:{asm}", 15) == 15
        assert wait_search_docs(ca, "idx_asm_json", "@cat:{asm}", 15) == 15
        ts_a = ca.execute_command("TS.MRANGE", "-", "+", "FILTER", "suite=asm9")
        ts_b = cb.execute_command("TS.MRANGE", "-", "+", "FILTER", "suite=asm9")
        assert len(ts_a) == 0, f"Source A still has TS label index entries after export: {len(ts_a)}"
        assert len(ts_b) == 2, f"Target B missing TS label index entries after import: {len(ts_b)}"
        print("PASS [3/6]: Source A cleaned up keys & Search/TimeSeries secondary indexes; B indexes complete")

        # 4. Verify post-migration stateful operations on B (RL.SETTLE, Q.ACK, CRDT writer, TS compaction)
        settle = cb.execute_command("RL.SETTLE", meta["rl_key"], "lease-asm-1", "ACTUAL", "tpm", "300")
        settle_map = dict(zip(settle[0::2], settle[1::2])) if isinstance(settle, list) else settle
        assert settle_map.get(b"settled", settle_map.get("settled")) == 1, f"RL.SETTLE after migration failed: {settle}"
        ack = cb.execute_command("Q.ACK", meta["q_key"], meta["q_job_id"], "LEASE", meta["q_lease_id"])
        ack_map = dict(zip(ack[0::2], ack[1::2])) if isinstance(ack, list) else ack
        assert ack_map.get(b"ok", ack_map.get("ok")) == 1 and ack_map.get(b"unblocked_ready", ack_map.get("unblocked_ready")) == 1, f"Q.ACK after migration failed: {ack}"
        assert cb.execute_command("CRDT.SET.ADD", meta["crdt_set"], "post-asm-member") == 1
        cb.execute_command("TS.ADD", f"{TAG}:ts:src", "700000", "99.0")
        dst_pts = cb.execute_command("TS.RANGE", f"{TAG}:ts:dst", "-", "+")
        assert len(dst_pts) > 0, "TS compaction rule did not survive migration"
        print("PASS [4/6]: Post-migration RL.SETTLE, Q.ACK, CRDT write & TS compaction all succeeded on B")

        # 5. Verify AOF persistence on target B (restart B from pure command AOF)
        digests_pre_restart = record_digests(cb, keys)
        cb.close()
        clients.remove(cb)
        stop_node(proc_b)
        procs.remove(proc_b)

        proc_b = start_node(cmd_b, pb, dir_b)
        procs.append(proc_b)
        cb = node_client(host="127.0.0.1", port=pb, protocol=2)
        clients.append(cb)
        wait_cluster_ready([ca, cb, cb2], expected_nodes=3)

        digests_post_aof = record_digests(cb, keys)
        for k in keys:
            assert digests_post_aof[k] == digests_pre_restart[k], f"AOF reload mismatch on B for {k}"
        assert wait_search_docs(cb, "idx_asm_hash", "@tag:{asm}", 15) == 15
        assert wait_search_docs(cb, "idx_asm_json", "@cat:{asm}", 15) == 15
        print("PASS [5/6]: Target node B survived pure-command AOF reload with identical digests & search indexes")

        # 6. Verify aborted/cancelled migration leaves source unchanged and target clean
        abort_tag = "{abort9}"
        abort_slot = key_slot(abort_tag)
        assert abort_slot != slot
        # Populate multi-chunk Graph, Queue, RateLimit, CRDT & Search keys in abort_slot
        ak_g = f"{abort_tag}:graph"
        for i in range(160):
            cb_big = "x" * 600
            ca.execute_command("G.NODE.SET", ak_g, f"an{i}", "LABELS", "1", "Node", "STRING_PROPS", "1", "blob", cb_big)
        ak_rl = f"{abort_tag}:rl"
        ca.execute_command("RL.CREATE", ak_rl, "RULE", "rpm", "GCRA", "LIMIT", "50", "PERIOD", "60000", "BURST", "5")
        ak_q = f"{abort_tag}:q"
        for i in range(80):
            ca.execute_command("Q.ENQUEUE", ak_q, "z" * 1024, "ID", f"aj-{i}")
        ak_crdt = f"{abort_tag}:crdt"
        for start in range(0, 2000, 500):
            ca.execute_command("CRDT.SET.ADD", ak_crdt, *[f"am-{j:04d}" for j in range(start, start + 500)])
        abort_keys = [ak_g, ak_rl, ak_q, ak_crdt]
        abort_digests_before = record_digests(ca, abort_keys)

        # Pause failover on B so we can deterministically cancel the migration in-flight
        cb.execute_command("DEBUG", "SLOTMIGRATION", "PREVENT-FAILOVER", "1")
        ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(abort_slot), str(abort_slot), "NODE", b_id)
        # Wait briefly for snapshot/streaming to reach B, then cancel on A
        time.sleep(0.5)
        ca.execute_command("CLUSTER", "CANCELSLOTMIGRATIONS")
        cb.execute_command("DEBUG", "SLOTMIGRATION", "PREVENT-FAILOVER", "0")

        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            if cb.execute_command("CLUSTER", "COUNTKEYSINSLOT", abort_slot) == 0:
                break
            time.sleep(0.1)
        assert slot_owner(ca, abort_slot) == a_id
        assert slot_owner(cb, abort_slot) == a_id
        assert cb.execute_command("CLUSTER", "COUNTKEYSINSLOT", abort_slot) == 0
        assert record_digests(ca, abort_keys) == abort_digests_before
        print("PASS [6/6]: Cancelled migration left source intact and target clean with 0 residual keys")

        print("\nALL 9-MODULE VALKEY 9.1 ATOMIC SLOT MIGRATION TESTS PASSED!")
    finally:
        for c in clients:
            try:
                c.close()
            except Exception:
                pass
        for p in procs:
            try:
                stop_node(p, crash=True)
            except Exception:
                try:
                    p.kill()
                    p.wait(timeout=3)
                except Exception:
                    pass
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    main()
