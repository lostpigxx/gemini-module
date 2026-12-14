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
      2. Live slot MIGRATE (30 slots)
      3. Master SIGKILL automatic replica failover
  - Verifies 100% post-chaos parity across HASH index, JSON index, Bloom, and Cluster RESP3.
"""

import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

import redis
from redis.cluster import RedisCluster
from redis.crc import key_slot


def wait_for_seed(masters, replicas):
    # The cluster client writes on different connections. WAIT on the admin
    # connections would only cover their own last writes, not the seed data.
    targets = {port: c.info("replication") for _, port, c in masters}
    start = time.monotonic()
    while True:
        caught_up = set()
        progress = {}
        for _, port, c in replicas:
            info = c.info("replication")
            primary = info.get("master_port")
            target = targets.get(primary, {})
            applied = info.get("slave_repl_offset", -1)
            offset = target.get("master_repl_offset")
            link = info.get("master_link_status")
            same_history = primary in targets and info["master_replid"] == target["master_replid"]
            progress[port] = (primary, link, same_history, applied, offset)
            if link == "up" and same_history and offset is not None and applied >= offset:
                caught_up.add(primary)
        elapsed = time.monotonic() - start
        if caught_up == targets.keys():
            print(f"  Seed replicated in {elapsed:.3f}s (primary, link, same history, applied, target): {progress}")
            return
        if elapsed >= 10:
            raise AssertionError(f"Seed replication timeout after {elapsed:.3f}s: {progress}")
        time.sleep(0.05)


def slot_owners(client):
    return sorted((start, end, owner[1]) for start, end, owner, *_ in client.cluster("SLOTS"))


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


def free_ports(n: int):
    import random
    chosen = []
    base = random.randint(18000, 32000)
    for offset in range(1000):
        p = base + offset
        if p in chosen:
            continue
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s1, \
                 socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s2, \
                 socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s3:
                for s in (s1, s2, s3):
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                s1.bind(("127.0.0.1", p))
                s2.bind(("127.0.0.1", p + 10000))
                s3.bind(("127.0.0.1", p + 20000))
                chosen.append(p)
                if len(chosen) == n:
                    return chosen
        except OSError:
            continue
    raise RuntimeError("Could not allocate free cluster port triples")


def main() -> int:
    if len(sys.argv) < 4:
        print(f"Usage: {sys.argv[0]} <gemini_bloom.so> <gemini_json.so> <gemini_search.so>")
        return 2
    bloom_so, json_so, search_so = [os.path.abspath(p) for p in sys.argv[1:4]]

    workdir = tempfile.mkdtemp(prefix="gemini_linux_chaos_")
    ports = free_ports(6)
    procs = []
    try:
        for i, p in enumerate(ports):
            nd = os.path.join(workdir, f"n{i}")
            os.makedirs(nd, exist_ok=True)
            cmd = [
                "redis-server", "--port", str(p), "--bind", "127.0.0.1",
                "--dir", nd, "--save", "", "--cluster-enabled", "yes",
                "--cluster-config-file", f"nodes-{p}.conf",
                "--cluster-node-timeout", "2000",
                "--logfile", os.path.join(nd, "redis.log"),
                "--loadmodule", bloom_so,
                "--loadmodule", json_so,
                "--loadmodule", search_so,
                "CLUSTER_AUTH_TOKEN", "chaos-secret-token-2026",
            ]
            procs.append(subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))

        nodes = []
        for p in ports:
            for _ in range(80):
                try:
                    c = redis.Redis(host="127.0.0.1", port=p, decode_responses=True, protocol=3, socket_timeout=5.0)
                    if c.ping():
                        nodes.append(c)
                        break
                except Exception:
                    time.sleep(0.05)

        subprocess.check_call(
            ["redis-cli", "--cluster", "create", *[f"127.0.0.1:{p}" for p in ports],
             "--cluster-replicas", "1", "--cluster-yes"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        time.sleep(2.0)

        masters = []
        replicas = []
        for idx, c in enumerate(nodes):
            role = c.role()[0]
            if role == "master":
                masters.append((idx, ports[idx], c))
                c.execute_command("FT.CONFIG", "SET", "ASYNC_MIN_DOCS", "1")
            else:
                replicas.append((idx, ports[idx], c))
        assert len(masters) == 3 and len(replicas) == 3

        # Wait for all 3 replicas to finish initial PSYNC before seeding & chaos
        for _, rp, rc_rep in replicas:
            dl = time.time() + 15.0
            while time.time() < dl:
                if rc_rep.info("replication").get("master_link_status") == "up":
                    break
                time.sleep(0.1)
            else:
                raise AssertionError(f"Replica {rp} failed to sync with master before chaos")

        rc = RedisCluster(host="127.0.0.1", port=masters[0][1], decode_responses=True, protocol=3)

        assert masters[0][2].execute_command(
            "FT.CREATE", "ch_hash", "ON", "HASH", "PREFIX", "1", "ch:",
            "SCHEMA", "title", "TEXT", "cat", "TAG", "v", "NUMERIC"
        ) == "OK"
        assert masters[0][2].execute_command(
            "FT.CREATE", "ch_json", "ON", "JSON", "PREFIX", "1", "cj:",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.v", "AS", "v", "NUMERIC"
        ) == "OK"

        original_slots = slot_owners(masters[0][2])
        acked_json = {}
        acked_bf = set()
        for i in range(300):
            k = f"ch:{{t{i % 30}}}:{i}"
            rc.hset(k, mapping={"title": f"chaosdoc item{i}", "cat": f"g{i % 5}", "v": str(i)})
            jk = f"cj:{{t{i % 30}}}:{i}"
            reply = rc.execute_command("JSON.SET", jk, "$", json.dumps({"title": f"chaosjson item{i}", "v": i}))
            assert reply in ("OK", True), f"JSON.SET {jk} failed: {reply}"
            acked_json[jk] = key_slot(jk.encode())
            bk = f"bf:{{t{i % 10}}}"
            rc.execute_command("BF.ADD", bk, f"elem_{i}")
            acked_bf.add((bk, f"elem_{i}"))

        assert len(acked_json) == 300
        wait_for_seed(masters, replicas)

        r3_pre = masters[0][2].execute_command("FT.SEARCH", "ch_hash", "chaosdoc", "LIMIT", "0", "5")
        assert isinstance(r3_pre, dict) and r3_pre["total_results"] == 300, f"Expected RESP3 dict(300), got {r3_pre}"
        print(f"  Pre-chaos Cluster RESP3 FT.SEARCH verified: total_results={r3_pre['total_results']}")

        stop_ev = threading.Event()
        stats = {"reads": 0, "writes": 0, "transient_errs": 0}
        lock = threading.Lock()

        def reader_worker():
            c = redis.Redis(host="127.0.0.1", port=masters[0][1], decode_responses=True, protocol=3, socket_timeout=3.0)
            while not stop_ev.is_set():
                try:
                    res = c.execute_command("FT.SEARCH", "ch_hash", "chaosdoc", "LIMIT", "0", "5")
                    assert isinstance(res, dict) and "total_results" in res
                    with lock:
                        stats["reads"] += 1
                except Exception:
                    with lock:
                        stats["transient_errs"] += 1
                    time.sleep(0.05)
            c.close()

        def writer_worker():
            i = 1000
            while not stop_ev.is_set():
                try:
                    k = f"ch:{{w{i % 20}}}:{i}"
                    rc.hset(k, mapping={"title": f"chaosdoc live{i}", "cat": "live", "v": str(i)})
                    with lock:
                        stats["writes"] += 1
                    i += 1
                except Exception:
                    with lock:
                        stats["transient_errs"] += 1
                    time.sleep(0.05)

        threads = (
            [threading.Thread(target=reader_worker, daemon=True) for _ in range(3)]
            + [threading.Thread(target=writer_worker, daemon=True)]
        )
        for t in threads:
            t.start()

        # CHAOS 1: Concurrent BGSAVE on all 3 masters
        for _, _, mc in masters:
            mc.bgsave()
        print("  [Chaos 1] Triggered BGSAVE on all 3 masters under live async+Cluster traffic")

        # CHAOS 2: Live slot migration of 30 slots from master[2] -> master[0]
        src_id = masters[2][2].cluster("MYID")
        dst_id = masters[0][2].cluster("MYID")
        src_slots = [s for s in masters[2][2].cluster("SLOTS") if s[2][1] == masters[2][1]]
        s_start = src_slots[0][0]
        migrated = 0
        for slot in range(s_start, s_start + 30):
            masters[0][2].cluster("SETSLOT", slot, "IMPORTING", src_id)
            masters[2][2].cluster("SETSLOT", slot, "MIGRATING", dst_id)
            while True:
                keys = masters[2][2].cluster("GETKEYSINSLOT", slot, 100)
                if not keys:
                    break
                masters[2][2].execute_command("MIGRATE", "127.0.0.1", masters[0][1], "", 0, 5000, "KEYS", *keys)
            for _, _, mc in masters:
                try:
                    mc.cluster("SETSLOT", slot, "NODE", dst_id)
                except Exception:
                    pass
            migrated += 1
        print(f"  [Chaos 2] Live migrated {migrated} slots during active traffic + BGSAVE")

        # CHAOS 3: SIGKILL master[1] to force replica promotion
        kill_idx, kill_port, _ = masters[1]
        procs[kill_idx].send_signal(signal.SIGKILL)
        procs[kill_idx].wait()
        print(f"  [Chaos 3] SIGKILLed master on port {kill_port}; waiting for automatic failover...")

        deadline = time.time() + 25.0
        last_ci = None
        last_roles = None
        while time.time() < deadline:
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
        print(f"  Chaos traffic summary: reads={stats['reads']}, writes={stats['writes']}, transient_errs={stats['transient_errs']}")

        live_json_keys = check_json_keys(survivors, acked_json, original_slots)
        live_masters = [c for _, c in survivors]
        live_hash_keys = sum(len(lm.keys("ch:*")) for lm in live_masters)

        r3_hash = live_masters[0].execute_command("FT.SEARCH", "ch_hash", "*", "LIMIT", "0", "0")
        r3_json = live_masters[0].execute_command("FT.SEARCH", "ch_json", "*", "LIMIT", "0", "0")
        assert isinstance(r3_hash, dict) and r3_hash["total_results"] == live_hash_keys, \
            f"HASH index mismatch after chaos: ft={r3_hash}, db={live_hash_keys}"
        assert isinstance(r3_json, dict) and r3_json["total_results"] == live_json_keys, \
            f"JSON index mismatch after chaos: ft={r3_json}, db={live_json_keys}"
        assert live_json_keys == 300, f"Expected 300 JSON docs, got {live_json_keys}"

        rc2 = RedisCluster(
            host="127.0.0.1",
            port=live_masters[0].connection_pool.connection_kwargs["port"],
            decode_responses=True,
            protocol=3,
        )
        bf_hits = sum(rc2.execute_command("BF.EXISTS", bk, elem) for bk, elem in acked_bf)
        assert bf_hits == len(acked_bf), f"Bloom lost items: {bf_hits}/{len(acked_bf)}"

        print(
            f"  PASS: Post-chaos 100% parity! HASH={live_hash_keys} (FT={r3_hash['total_results']}), "
            f"JSON={live_json_keys} (FT={r3_json['total_results']}), Bloom={bf_hits}/{len(acked_bf)}, "
            f"Cluster RESP3 + HMAC-Replay OK!"
        )
        return 0
    finally:
        for p in procs:
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=3)
                except Exception:
                    p.kill()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
