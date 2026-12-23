#!/usr/bin/env python3
"""
Combined Multi-Module Chaos Stress Test (Linux jemalloc + glibc):
  - 6-node Redis 7 Cluster (3 Masters + 3 Replicas)
  - All 3 modules loaded (gemini_bloom.so, gemini_json.so, gemini_search.so)
  - CLUSTER_AUTH_TOKEN enabled (HMAC-SHA256 + timestamp/nonce replay protection)
  - ASYNC_MIN_DOCS=1 (async SearchExecutor threads active during fork)
  - Concurrent RESP3 Cluster FT.SEARCH readers + live writers
  - Simultaneously injects:
      1. BGSAVE on all 3 masters
      2. Live MIGRATE (30 consecutive slots plus a populated slot)
      3. Master SIGKILL automatic replica failover
  - After parity checks, force a second promotion and inspect local FT.INFO.
  - Verifies 100% post-chaos parity across HASH index, JSON index, Bloom, and Cluster RESP3.
"""

from contextlib import contextmanager
import json
import os
from pathlib import Path
import re
import shutil
import signal
import sys
import tempfile
import threading
import time

from cluster_helpers import bus_port, cluster_ports, wait_for_seed

import redis
from cluster_servers import cluster_client, migrate_keys, node_client, node_clients, start_node, stop_node, stop_nodes
from redis.crc import key_slot
from persistence import RedisPersistence, bgsave, wait_persistence
from soak_server import startup_deadline


def expected_read_error(exc, shard_ids):
    # Readers stay on a surviving coordinator and can see its RPC failures.
    if type(exc) is redis.exceptions.ClusterDownError:
        return True
    if not isinstance(exc, redis.ResponseError):
        return False
    match = re.fullmatch(
        r"cluster shard (?:unavailable|RPC endpoint not ready) \(([0-9a-f]{8})\)", str(exc))
    if match is None:
        match = re.fullmatch(
            r"cluster shard (?:query|fetch|DFS stats) failed \(([0-9a-f]{8})\): "
            r"(?:CONNECT_FAILED|DISCONNECTED|TIMEOUT): .+", str(exc))
    return bool(match and match[1] in shard_ids)


def write_live_hash(client, i, failing_over, victim_slots, affected_ports, failed_slots):
    key = f"ch:{{w{i % 20}}}:{i}"
    # Snapshot the initial route before redis-py can refresh it on an error.
    target = client.get_node_from_key(key).port
    try:
        client.hset(key, mapping={"title": f"chaosdoc live{i}", "cat": "live", "v": str(i)})
    except redis.RedisError as exc:
        slot = key_slot(key.encode())
        expected = type(exc) in (redis.ConnectionError, redis.TimeoutError, redis.exceptions.ClusterDownError,
                                 redis.exceptions.TryAgainError, redis.exceptions.ReadOnlyError)
        if isinstance(exc, redis.exceptions.MovedError):
            expected = exc.slot_id == slot and exc.port in affected_ports
        if not (failing_over.is_set() and slot in victim_slots and target in affected_ports and expected):
            raise RuntimeError(f"HSET {key} slot={slot} target={target}: {exc}") from exc
        failed_slots.setdefault(slot, key)
        return False
    return True


def verify_write_recovery(client, survivors, acked_json, failed_slots):
    # Use the original cluster client. A new connection would hide stale routing.
    owners = slot_owners(survivors[0][1])
    nodes = dict(survivors)
    probes = []
    for port in nodes:
        probes.append(next((slot, key) for key, slot in acked_json.items()
                           if any(lo <= slot <= hi and owner == port for lo, hi, owner in owners)))
    # Keep the per-primary probes even when the writer saw no transient errors.
    # Test every affected slot with a fresh key carrying the actual writer's tag.
    probes.extend(failed_slots.items())
    for slot, seed in probes:
        port = next(owner for lo, hi, owner in owners if lo <= slot <= hi)
        key = f"ch:recovered:{seed}"
        assert key_slot(key.encode()) == slot, (key, slot)
        value = f"chaosdoc recovered {port}"
        context = f"slot={slot} owner={port} key={key}"
        try:
            assert client.hset(key, mapping={"title": value, "cat": "live", "v": "1"}) == 3, context
            assert client.hget(key, "title") == nodes[port].hget(key, "title") == value, context
        except redis.RedisError as exc:
            raise RuntimeError(f"Post-election HSET/HGET {context}: {exc}") from exc
        print(f"  Verified post-election HSET/HGET {context}")


def slot_owners(client):
    return sorted((start, end, owner[1]) for start, end, owner, *_ in client.cluster("SLOTS"))


def check_seed_hashes(masters, expected):
    # Continuous writers use cat=live. Only the initial 300 hashes have a
    # replication fence and can be required to survive an abrupt promotion.
    owners = slot_owners(masters[0][1])
    routed = {(key, owner) for key, slot in expected.items()
              for lo, hi, owner in owners if lo <= slot <= hi}
    actual = {(key, port) for port, c in masters for key in c.keys("ch:{t*")}
    assert len(routed) == len(expected) and actual == routed, (routed - actual, actual - routed)
    result = masters[0][1].execute_command(
        "FT.SEARCH", "ch_hash", "@cat:{g0|g1|g2|g3|g4}", "NOCONTENT", "LIMIT", 0, len(expected))
    ids = [doc["id"] for doc in result["results"]]
    assert result["total_results"] == len(ids) == len(expected) and set(ids) == expected.keys(), (
        result["total_results"], expected.keys() - set(ids), set(ids) - expected.keys())


def check_json_keys(masters, acked, original_slots):
    # Compare local inventories with both the acknowledged keys and cluster routing.
    deadline = time.monotonic() + 5
    first = True
    while True:
        views = {port: slot_owners(c) for port, c in masters}
        current = next(iter(views.values()))
        states = {port: c.cluster("INFO").get("cluster_state") for port, c in masters}
        actual = {(key, port) for port, c in masters for key in c.keys("cj:*")}
        expected = {(key, port) for key, slot in acked.items()
                    for start, end, port in current if start <= slot <= end}
        if (all(view == current for view in views.values()) and set(states.values()) == {"ok"}
                and len(expected) == len(acked) and actual == expected):
            print(f"  Post-failover slots: {current}, verified {len(actual)} acknowledged JSON keys")
            return len(actual)
        expired = time.monotonic() >= deadline
        if first or expired:
            missing = acked.keys() - {key for key, _ in actual}
            print(f"  JSON check: original slots={original_slots}, current views={views}, states={states}, "
                  f"acked key -> slot={acked}, missing={sorted(missing)}, "
                  f"absent on owner={sorted(expected - actual)}, unexpected={sorted(actual - expected)}")
            for port, c in masters:
                print(f"  Node {port}: {c.info('replication')}")
            first = False
        if expired:
            raise AssertionError(f"Expected 300 JSON docs on their slot owners, got {len(actual)}")
        time.sleep(0.2)


def fields(reply):
    return reply if isinstance(reply, dict) else dict(zip(reply[::2], reply[1::2]))


@contextmanager
def index_deadline(phase, timeout=2.0):
    # Only the main thread observes recovery. Bound the whole operation, including
    # redis-py reads/retries. A socket timeout alone resets on each partial read.
    started = time.monotonic()
    deadline = started + timeout

    def expired(*_):
        elapsed = time.monotonic() - started
        raise AssertionError(f"{phase}: JSON indexing exceeded {timeout}s after {elapsed:.3f}s")

    if signal.getitimer(signal.ITIMER_REAL)[0]:
        raise RuntimeError("Unexpected active alarm during JSON recovery")
    previous = signal.signal(signal.SIGALRM, expired)
    try:
        signal.setitimer(signal.ITIMER_REAL, timeout)
        yield deadline
        # A delayed signal or a client returning just after the deadline cannot pass.
        if time.monotonic() >= deadline:
            expired()
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0)
        signal.signal(signal.SIGALRM, previous)


def check_json_index(masters, acked, phase):
    coordinator = masters[0][1]
    expected = {c.cluster("MYID"): (port, len(c.keys("cj:*"))) for port, c in masters}
    assert len(expected) == 3 and sum(n for _, n in expected.values()) == len(acked), expected
    with index_deadline(phase) as deadline:
        started = time.monotonic()
        previous = None
        while True:
            info = fields(coordinator.execute_command("FT.INFO", "ch_json"))
            assert time.monotonic() < deadline, (phase, "late FT.INFO", info)
            shards = [fields(row) for row in info["cluster_shards"]]
            by_id = {row["node_id"]: row for row in shards}
            assert len(shards) == 3 and by_id.keys() == expected.keys(), (expected, shards)
            counts = {port: (n, by_id[node]["num_docs"], by_id[node]["indexing"])
                      for node, (port, n) in expected.items()}
            elapsed = time.monotonic() - started
            busy = any(row["indexing"] for row in shards)
            assert busy == bool(info["indexing"]), info
            assert sum(row["num_docs"] for row in shards) == info["num_docs"], info
            if not busy or counts != previous:
                hits = coordinator.execute_command("FT.SEARCH", "ch_json", "*", "LIMIT", 0, 0)
                print(f"  {phase} +{elapsed:.3f}s JSON (keys, docs, indexing)={counts} "
                      f"FT.INFO={info['num_docs']} FT.SEARCH={hits['total_results']}", flush=True)
                previous = counts
            # Only a reported, in-flight recovery may defer the assertion. Never poll for 300.
            if not busy:
                assert all(n == docs for n, docs, _ in counts.values()), counts
                assert float(info["percent_indexed"]) == 1.0, info
                assert hits["total_results"] == len(acked), hits
                break
            assert float(info["percent_indexed"]) < 1.0, info
            time.sleep(0.02)

    # A duplicate and a missing document can cancel each other out in total_results.
    result = coordinator.execute_command("FT.SEARCH", "ch_json", "chaosjson", "NOCONTENT", "LIMIT", 0, len(acked))
    ids = [doc["id"] for doc in result["results"]]
    assert result["total_results"] == len(ids) == len(acked) and set(ids) == acked.keys(), (
        result["total_results"], len(ids), acked.keys() - set(ids), set(ids) - acked.keys()
    )


def check_promotion_progress(master, replicas):
    # Read the first local FT.INFO in the same pipeline as promotion, before
    # the recovery timer normally fires. Keep the original SIGKILL case independent.
    _, port, primary = master
    replica = next(node for node in replicas if node[2].info("replication").get("master_port") == port)
    expected = set(primary.keys("cj:*"))
    wait_for_seed([master], [replica])
    client = replica[2]
    with index_deadline("TAKEOVER") as deadline:
        with client.pipeline(transaction=False) as pipe:
            pipe.execute_command("CLUSTER", "FAILOVER", "TAKEOVER")
            pipe.execute_command("FT.CONFIG", "SET", "CLUSTER_ENABLED", "0")
            pipe.execute_command("FT.INFO", "ch_json")
            _, _, response = pipe.execute()
        info = fields(response)
        print(f"  TAKEOVER local JSON docs={info['num_docs']}/{len(expected)} indexing={info['indexing']}")
        while True:
            assert time.monotonic() < deadline, ("TAKEOVER late FT.INFO", info)
            if not info["indexing"]:
                break
            assert float(info["percent_indexed"]) < 1.0, info
            time.sleep(0.01)
            info = fields(client.execute_command("FT.INFO", "ch_json"))
    assert info["num_docs"] == len(expected) and float(info["percent_indexed"]) == 1.0, info
    assert set(client.keys("cj:*")) == expected
    result = client.execute_command("FT.SEARCH", "ch_json", "*", "NOCONTENT", "LIMIT", 0, len(expected))
    assert result["total_results"] == len(expected) and {doc["id"] for doc in result["results"]} == expected


def create_cluster(nodes, ports):
    # Never hand off the verified endpoints to redis-cli, which would open
    # unverified connections. Capture every node ID before the first write.
    with startup_deadline(ports[0], 30) as deadline:
        ids = [node.cluster("MYID") for node in nodes]
        assert len(set(ids)) == len(nodes) == len(ports) == 6, ids
        for index, (lo, hi) in enumerate(((0, 5460), (5461, 10922), (10923, 16383))):
            nodes[index].cluster("ADDSLOTS", *range(lo, hi + 1))
        for port in ports[1:]:
            nodes[0].cluster("MEET", "127.0.0.1", port, bus_port(port))

        while time.monotonic() < deadline:
            views = [{row.split()[0] for row in node.execute_command("CLUSTER", "NODES").splitlines()}
                     for node in nodes]
            if all(view == set(ids) for view in views):
                break
            time.sleep(0.1)
        else:
            raise RuntimeError(f"Expected cluster members {ids}, got {views}")
        for node, master_id in zip(nodes[3:], ids[:3]):
            node.cluster("REPLICATE", master_id)


def main() -> int:
    if len(sys.argv) < 4:
        print(f"Usage: {sys.argv[0]} <gemini_bloom.so> <gemini_json.so> <gemini_search.so>")
        return 2
    bloom_so, json_so, search_so = [os.path.abspath(p) for p in sys.argv[1:4]]

    ports = cluster_ports(6)
    workdir = tempfile.mkdtemp(prefix="gemini_linux_chaos_")
    procs = []
    nodes = []
    stop_ev = threading.Event()
    threads = []
    rc = rc2 = None
    try:
        for i, p in enumerate(ports):
            nd = os.path.join(workdir, f"n{i}")
            os.makedirs(nd, exist_ok=True)
            cmd = [
                (os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or os.environ.get("REDIS_SERVER") or "valkey-server"), "--port", str(p), "--bind", "127.0.0.1",
                "--cluster-port", str(bus_port(p)),
                "--dir", nd, "--save", "", "--cluster-enabled", "yes",
                "--cluster-config-file", f"nodes-{p}.conf",
                "--cluster-node-timeout", "2000",
                "--logfile", os.path.join(nd, "redis.log"),
                "--loadmodule", bloom_so,
                "--loadmodule", json_so,
                "--loadmodule", search_so,
                "CLUSTER_AUTH_TOKEN", "chaos-secret-token-2026",
            ]
            procs.append(start_node(cmd, p, nd, timeout=4))

        nodes = node_clients(ports, decode_responses=True, protocol=3, socket_timeout=5.0)
        create_cluster(nodes, ports)
        deadline = time.monotonic() + 15
        while True:
            masters, replicas = [], []
            for idx, c in enumerate(nodes):
                group = masters if c.role()[0] == "master" else replicas
                group.append((idx, ports[idx], c))
            if (len(masters) == 3 and all(c.cluster("INFO")["cluster_state"] == "ok" for c in nodes)
                    and all(c.info("replication")["master_link_status"] == "up" for _, _, c in replicas)):
                break
            if time.monotonic() >= deadline:
                raise AssertionError(f"Cluster not ready: {[c.info('replication') for c in nodes]}")
            time.sleep(0.1)
        for _, _, c in masters:
            c.execute_command("FT.CONFIG", "SET", "ASYNC_MIN_DOCS", "1")

        rc = cluster_client(host="127.0.0.1", port=masters[0][1], decode_responses=True, protocol=3)

        assert masters[0][2].execute_command(
            "FT.CREATE", "ch_hash", "ON", "HASH", "PREFIX", "1", "ch:",
            "SCHEMA", "title", "TEXT", "cat", "TAG", "v", "NUMERIC"
        ) == "OK"
        assert masters[0][2].execute_command(
            "FT.CREATE", "ch_json", "ON", "JSON", "PREFIX", "1", "cj:",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.v", "AS", "v", "NUMERIC"
        ) == "OK"

        original_slots = slot_owners(masters[0][2])
        acked_hash = {}
        acked_json = {}
        acked_bf = set()
        for i in range(300):
            k = f"ch:{{t{i % 30}}}:{i}"
            assert rc.hset(k, mapping={"title": f"chaosdoc item{i}", "cat": f"g{i % 5}", "v": str(i)}) == 3, k
            acked_hash[k] = key_slot(k.encode())
            jk = f"cj:{{t{i % 30}}}:{i}"
            reply = rc.execute_command("JSON.SET", jk, "$", json.dumps({"title": f"chaosjson item{i}", "v": i}))
            assert reply in ("OK", True), f"JSON.SET {jk} failed: {reply}"
            acked_json[jk] = key_slot(jk.encode())
            bk = f"bf:{{t{i % 10}}}"
            rc.execute_command("BF.ADD", bk, f"elem_{i}")
            acked_bf.add((bk, f"elem_{i}"))

        assert len(acked_hash) == len(acked_json) == 300
        wait_for_seed(masters, replicas)

        r3_pre = masters[0][2].execute_command("FT.SEARCH", "ch_hash", "chaosdoc", "LIMIT", "0", "5")
        assert isinstance(r3_pre, dict) and r3_pre["total_results"] == 300, f"Expected RESP3 dict(300), got {r3_pre}"
        print(f"  Pre-chaos Cluster RESP3 FT.SEARCH verified: total_results={r3_pre['total_results']}")

        check_json_index([(port, c) for _, port, c in masters], acked_json, "seed")
        kill_idx, kill_port, victim = masters[1]
        _, promoted_port, promoted = next(node for node in replicas
                                          if node[2].info("replication")["master_port"] == kill_port)
        shard_ids = {c.cluster("MYID")[:8] for c in (victim, promoted)}
        victim_slots = {slot for lo, hi, port in original_slots if port == kill_port for slot in range(lo, hi + 1)}
        affected_ports = {kill_port, promoted_port}
        failing_over = threading.Event()
        worker_errors = []
        failed_slots = {}  # Written by the single writer, consumed only after join.
        stats = {"reads": 0, "writes": 0, "transient_errs": 0}
        lock = threading.Lock()

        def run_traffic(c, writer):
            i = 1000
            while not stop_ev.is_set():
                if writer:
                    success = write_live_hash(c, i, failing_over, victim_slots, affected_ports, failed_slots)
                    i += int(success)
                else:
                    try:
                        res = c.execute_command("FT.SEARCH", "ch_hash", "chaosdoc", "LIMIT", "0", "5")
                        assert isinstance(res, dict) and "total_results" in res
                        success = True
                    except redis.RedisError as exc:
                        if not failing_over.is_set() or not expected_read_error(exc, shard_ids):
                            raise
                        success = False
                with lock:
                    if success:
                        stats["writes" if writer else "reads"] += 1
                    else:
                        stats["transient_errs"] += 1
                if not success:
                    time.sleep(0.05)

        def worker(writer):
            try:
                if writer:
                    run_traffic(rc, True)
                else:
                    with node_client(host="127.0.0.1", port=masters[0][1], decode_responses=True,
                                     protocol=3, socket_timeout=3.0) as reader:
                        run_traffic(reader, False)
            except Exception as exc:
                worker_errors.append(exc)
                stop_ev.set()

        threads = [threading.Thread(target=worker, args=(writer,), daemon=True)
                   for writer in (False, False, False, True)]
        for t in threads:
            t.start()

        # CHAOS 1: Concurrent BGSAVE on all 3 masters
        saves = {}
        for idx, _, mc in masters:
            admin = RedisPersistence(mc)
            saves[idx] = (admin, bgsave(admin, 5, defer=True))
        print("  [Chaos 1] Triggered BGSAVE on all 3 masters under live async+Cluster traffic")

        # CHAOS 2: Live slot migration of 30 slots from master[2] -> master[0]
        src_id = masters[2][2].cluster("MYID")
        dst_id = masters[0][2].cluster("MYID")
        src_slots = [s for s in masters[2][2].cluster("SLOTS") if s[2][1] == masters[2][1]]
        s_start = src_slots[0][0]
        migrated = 0
        slots = set(range(s_start, s_start + 30))
        # The original 30 slots may all be empty. Exercise RESTORE and source deletion too.
        slots.add(next(slot for slot in acked_json.values() if s_start <= slot <= src_slots[0][1]))
        moved_json = set()
        for slot in sorted(slots):
            masters[0][2].cluster("SETSLOT", slot, "IMPORTING", src_id)
            masters[2][2].cluster("SETSLOT", slot, "MIGRATING", dst_id)
            while True:
                keys = masters[2][2].cluster("GETKEYSINSLOT", slot, 100)
                if not keys:
                    break
                moved_json.update(acked_json.keys() & set(keys))
                migrate_keys(masters[2][2], masters[0][1], keys)
            for _, _, mc in masters:
                mc.cluster("SETSLOT", slot, "NODE", dst_id)
            migrated += 1
        assert migrated >= 30 and moved_json, (slots, moved_json)
        check_json_index([(port, c) for _, port, c in masters], acked_json, "migration")
        print(f"  [Chaos 2] Live migrated {migrated} slots during active traffic + BGSAVE")

        # CHAOS 3: SIGKILL master[1] to force replica promotion
        failing_over.set()
        stop_node(procs[kill_idx], crash=True)
        print(f"  [Chaos 3] SIGKILLed master on port {kill_port}; waiting for automatic failover...")

        deadline = time.monotonic() + 25.0
        last_ci = None
        last_roles = None
        while time.monotonic() < deadline:
            try:
                last_ci = masters[0][2].cluster("INFO")
                last_roles = [
                    (idx, c.role()[0])
                    for idx, c in enumerate(nodes)
                    if idx != kill_idx
                ]
                if last_ci.get("cluster_state") == "ok":
                    survivors = [(ports[idx], nodes[idx]) for idx, role in last_roles if role == "master"]
                    if len(survivors) == 3:
                        break
            except Exception as e:
                last_ci = repr(e)
            time.sleep(0.25)
        else:
            stop_ev.set()
            raise AssertionError(
                f"Cluster failed to recover after SIGKILL failover! ci={last_ci}, roles={last_roles}"
            )

        stop_ev.set()
        for t in threads:
            t.join(timeout=5.0)
        print(f"  Chaos traffic summary: {stats}")

        if worker_errors:
            raise RuntimeError(f"Unexpected Chaos worker error: {worker_errors[0]}") from worker_errors[0]
        assert not any(t.is_alive() for t in threads), "Stuck Chaos worker"
        assert stats["reads"] > 0 and stats["writes"] > 0, stats
        live_json_keys = check_json_keys(survivors, acked_json, original_slots)
        assert moved_json <= set(masters[0][2].keys("cj:*")), moved_json
        check_json_index(survivors, acked_json, "failover")
        check_seed_hashes(survivors, acked_hash)
        # The intentionally killed primary may not have reaped its child.
        # Check the original surviving processes, never the promoted replica.
        for idx, (admin, target) in saves.items():
            if idx != kill_idx:
                wait_persistence(admin, "rdb", 5, expected_saves=target)
        live_masters = [c for _, c in survivors]
        live_hash_keys = sum(len(lm.keys("ch:*")) for lm in live_masters)

        r3_hash = live_masters[0].execute_command("FT.SEARCH", "ch_hash", "*", "LIMIT", "0", "0")
        r3_json = live_masters[0].execute_command("FT.SEARCH", "ch_json", "*", "LIMIT", "0", "0")
        assert isinstance(r3_hash, dict) and r3_hash["total_results"] == live_hash_keys, \
            f"HASH index mismatch after chaos: ft={r3_hash}, db={live_hash_keys}"
        assert isinstance(r3_json, dict) and r3_json["total_results"] == live_json_keys, \
            f"JSON index mismatch after chaos: ft={r3_json}, db={live_json_keys}"
        assert live_json_keys == 300, f"Expected 300 JSON docs, got {live_json_keys}"

        # Do not delay the original post-failover parity checks with new writes.
        verify_write_recovery(rc, survivors, acked_json, failed_slots)
        rc2 = cluster_client(
            host="127.0.0.1",
            port=live_masters[0].connection_pool.connection_kwargs["port"],
            decode_responses=True,
            protocol=3,
        )
        bf_hits = sum(rc2.execute_command("BF.EXISTS", bk, elem) for bk, elem in acked_bf)
        assert bf_hits == len(acked_bf), f"Bloom lost items: {bf_hits}/{len(acked_bf)}"

        check_promotion_progress(masters[0], replicas)
    finally:
        stop_ev.set()
        if sys.exc_info()[0] is not None:
            for log in sorted(Path(workdir).glob("*/redis.log")):
                print(log, log.read_text(errors="replace")[-3500:], file=sys.stderr)
        try:
            stop_nodes(procs, timeout=3)
        finally:
            for thread in threads:
                thread.join(timeout=5)
            for client in [*nodes, rc, rc2]:
                if client is not None:
                    client.close()
            shutil.rmtree(workdir, ignore_errors=True)
    print(
        f"  PASS: Post-chaos 100% parity! HASH={live_hash_keys} (FT={r3_hash['total_results']}), "
        f"JSON={live_json_keys} (FT={r3_json['total_results']}), Bloom={bf_hits}/{len(acked_bf)}, "
        f"Cluster RESP3 + HMAC-Replay OK!"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
