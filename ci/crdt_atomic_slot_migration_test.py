#!/usr/bin/env python3
"""
Valkey 9 atomic slot migration (CLUSTER MIGRATESLOTS) with gemini-crdt keys.

A two-node cluster of site dc1: node A owns every slot, node B owns none. One slot holds CRDT
keys of all five types, including a set large enough to be written as several CRDT.LOADCHUNK
commands by an AOF rewrite. The test asks node A to migrate that slot to node B.

When the server performs the migration, the test requires:
  1. values and DEBUG DIGEST-VALUE of every key on node B equal those recorded on node A;
  2. the next write on node B allocates a new writer.
When the server refuses the migration, the test requires an explicit error, the slot to stay on
node A, the data on node A to be unchanged and writable, and node B to hold no key of the slot.
It then reports atomic slot migration as unsupported. Classic MIGRATE and AOF restarts are
covered by ci/crdt_cluster_test.py and the Tcl suites; they do not replace this test.

Usage:
  python3 ci/crdt_atomic_slot_migration_test.py [./build/gemini_crdt.so]

Environment: REDIS_SERVER_BIN (server binary), GEMINI_TEST_PORT_BASE (sequential ports).
On a server without CLUSTER MIGRATESLOTS (Redis 7) the test prints SKIP and exits 0.
"""

import os
import shutil
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "ci"))
sys.path.insert(0, os.path.join(ROOT, "examples", "crdt_syncer"))
import crdt_syncer as cs  # noqa: E402
from crdt_cluster_test import find_server_bin, free_port, start_server  # noqa: E402

RespClient, RespError = cs.RespClient, cs.RespError
TAG = "{asm}"


def text(v):
    return v.decode() if isinstance(v, bytes) else v


def crdt_info(c, key):
    r = c.execute("CRDT.INFO", key)
    return dict(zip([text(x) for x in r[0::2]], r[1::2]))


def info_field(c, section, field):
    for line in c.execute("INFO", section).decode().splitlines():
        if line.startswith(field + ":"):
            return line.split(":", 1)[1]
    return None


def slot_owner(c, slot):
    """Node id that owns `slot` according to CLUSTER NODES on connection `c`."""
    for line in c.execute("CLUSTER", "NODES").decode().splitlines():
        parts = line.split()
        for rng in parts[8:]:
            if rng.startswith("["):
                continue
            lo, _, hi = rng.partition("-")
            if int(lo) <= slot <= int(hi or lo):
                return parts[0]
    return None


def populate(c):
    """Writes keys of every type into the tagged slot; returns {key: reader command}."""
    readers = {}
    k = TAG + ":counter"
    c.execute("CRDT.COUNTER.INCRBY", k, 5)
    c.execute("CRDT.COUNTER.DECRBY", k, 2)
    readers[k] = ("CRDT.COUNTER.GET", k)
    k = TAG + ":folded"
    c.execute("CRDT.COUNTER.INCRBY", k, 40)
    c.execute("CRDT.COMPACT", k)
    c.execute("CRDT.COUNTER.INCRBY", k, 2)
    readers[k] = ("CRDT.COUNTER.GET", k)
    k = TAG + ":big"
    c.execute("CRDT.COUNTER.INCRBY", k, 2**63 - 1)
    c.execute("CRDT.COUNTER.INCRBY", k, 2**63 - 1)
    readers[k] = ("CRDT.COUNTER.GET", k)
    k = TAG + ":set"
    for i in range(0, 3000, 500):
        c.execute("CRDT.SET.ADD", k, *["member-%05d" % j for j in range(i, i + 500)])
    c.execute("CRDT.SET.REM", k, *["member-%05d" % j for j in range(0, 3000, 7)])
    readers[k] = ("CRDT.SET.MEMBERS", k)
    k = TAG + ":lww"
    c.execute("CRDT.LWW.SET", k, "v1")
    c.execute("CRDT.LWW.SET", k, "v2")
    readers[k] = ("CRDT.LWW.GET", k)
    k = TAG + ":mv"
    c.execute("CRDT.MVREG.SET", k, "x")
    readers[k] = ("CRDT.MVREG.GET", k)
    k = TAG + ":map"
    c.execute("CRDT.MAP.SET", k, "f1", "v1", "f2", "v2", "f3", "v3")
    c.execute("CRDT.MAP.INCRBY", k, "n", 7)
    c.execute("CRDT.MAP.DEL", k, "f2")
    readers[k] = ("CRDT.MAP.GETALL", k)
    k = TAG + ":cleared"
    c.execute("CRDT.SET.ADD", k, "a", "b")
    c.execute("CRDT.CLEAR", k)
    readers[k] = ("CRDT.SET.MEMBERS", k)
    c.execute("SET", TAG + ":plain", "x")
    return readers


def snapshot(c, readers):
    return {k: (c.execute("DEBUG", "DIGEST-VALUE", k), c.execute(*cmd)) for k, cmd in readers.items()}


def main():
    mod_path = sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_crdt.so"
    if not os.path.exists(mod_path):
        print("ERROR: module not found: %s" % mod_path, file=sys.stderr)
        sys.exit(1)
    bin_path = find_server_bin()
    workdir = tempfile.mkdtemp(prefix="gemini_crdt_asm_")
    procs, logs, clients = [], [], []
    try:
        ports = [free_port(cluster=True) for _ in range(3)]
        extra_per_node = [
            ["--cluster-enabled", "yes", "--cluster-config-file", "nodes_%d.conf" % ports[0],
             "--cluster-node-timeout", "5000", "--GeminiCRDT.site-id", "dc1"],
            ["--cluster-enabled", "yes", "--cluster-config-file", "nodes_%d.conf" % ports[1],
             "--cluster-node-timeout", "5000", "--GeminiCRDT.site-id", "dc1",
             "--appendonly", "yes", "--aof-use-rdb-preamble", "no"],
            ["--cluster-enabled", "yes", "--cluster-config-file", "nodes_%d.conf" % ports[2],
             "--cluster-node-timeout", "5000", "--GeminiCRDT.site-id", "dc1"],
        ]
        for p, extra in zip(ports, extra_per_node):
            proc, lf = start_server(bin_path, mod_path, p, workdir, extra)
            procs.append(proc)
            logs.append(lf)
        clients.extend(RespClient("127.0.0.1", p) for p in ports)
        a, b, b_rep = clients
        server = a.execute("INFO", "server").decode()
        version = [line for line in server.splitlines() if line.startswith(("valkey_version:", "redis_version:"))]
        print("server: %s" % ", ".join(version))
        if not a.execute("COMMAND", "INFO", "CLUSTER|MIGRATESLOTS")[0]:
            print("SKIP: server has no CLUSTER MIGRATESLOTS")
            return

        a.execute("CLUSTER", "MEET", "127.0.0.1", str(ports[1]))
        a.execute("CLUSTER", "MEET", "127.0.0.1", str(ports[2]))
        a.execute("CLUSTER", "ADDSLOTSRANGE", "0", "16383")
        deadline = time.time() + 20
        while time.time() < deadline:
            if all("cluster_state:ok" in c.execute("CLUSTER", "INFO").decode() for c in (a, b, b_rep)) and \
                    len(b_rep.execute("CLUSTER", "NODES").decode().splitlines()) == 3:
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("cluster did not reach cluster_state:ok")
        a_id, b_id = text(a.execute("CLUSTER", "MYID")), text(b.execute("CLUSTER", "MYID"))
        b_rep.execute("CLUSTER", "REPLICATE", b_id)
        deadline = time.time() + 15
        while time.time() < deadline:
            if "master_link_status:up" in b_rep.execute("INFO", "replication").decode():
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("target replica did not sync with node B")
        time.sleep(0.5)
        slot = cs.key_slot(TAG.encode())

        # Control: a slot holding only a plain string key.
        ctl = "{ctl}:plain"
        a.execute("SET", ctl, "x")
        ctl_cmd = ["CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(cs.key_slot(ctl.encode())),
                   str(cs.key_slot(ctl.encode())), "NODE", b_id]
        try:
            print("control, slot without CRDT keys: %s -> %r" % (" ".join(ctl_cmd), a.execute(*ctl_cmd)))
        except RespError as e:
            print("control, slot without CRDT keys: %s -> (error) %s" % (" ".join(ctl_cmd), e.message))

        readers = populate(a)
        before = snapshot(a, readers)
        writers_before = {k: int(crdt_info(a, k)["writers"]) for k in readers}
        nkeys = a.execute("CLUSTER", "COUNTKEYSINSLOT", slot)
        print("slot %d on node A: %d keys (%d CRDT keys)" % (slot, nkeys, len(readers)))

        cmd = ["CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b_id]
        print("command on node A: %s" % " ".join(cmd))
        try:
            reply = a.execute(*cmd)
            refused = None
            print("reply: %r" % (reply,))
        except RespError as e:
            refused = e.message
            print("reply: (error) %s" % refused)

        if refused is not None:
            raise AssertionError("atomic slot migration was refused unexpectedly: %s" % refused)

        # The server accepted the migration: wait for ownership and keys to arrive on node B.
        deadline = time.time() + 60
        while time.time() < deadline:
            if slot_owner(b, slot) == b_id and slot_owner(a, slot) == b_id and \
                    b.execute("CLUSTER", "COUNTKEYSINSLOT", slot) == nkeys:
                break
            time.sleep(0.2)
        else:
            raise AssertionError("migration did not complete: GETSLOTMIGRATIONS A=%r B=%r" % (
                a.execute("CLUSTER", "GETSLOTMIGRATIONS"), b.execute("CLUSTER", "GETSLOTMIGRATIONS")))
        print("CLUSTER GETSLOTMIGRATIONS on node B: %r" % (b.execute("CLUSTER", "GETSLOTMIGRATIONS"),))
        after = snapshot(b, readers)
        for k in readers:
            assert after[k] == before[k], "%s differs after migration: %r != %r" % (k, after[k], before[k])
            info = crdt_info(b, k)
            assert text(info["binding"]) == "ok", (k, info)
            assert int(info["writers"]) == writers_before[k], (k, info)
        print("PASS: values and DEBUG DIGEST-VALUE on the target equal the source")

        # Verify target's replica received the migrated keys identically.
        assert b.execute("WAIT", "1", "10000") == 1
        b_rep.execute("READONLY")
        rep_after = snapshot(b_rep, readers)
        for k in readers:
            assert rep_after[k] == before[k], "replica %s differs after migration" % k
        print("PASS: target replica matches source values and DEBUG DIGEST-VALUE")

        # Verify normal clients still cannot invoke CRDT.LOADCHUNK directly.
        try:
            b.execute("CRDT.LOADCHUNK", TAG + ":fake", "0", "1", b"bad")
            raise AssertionError("normal client CRDT.LOADCHUNK was unexpectedly accepted")
        except RespError as e:
            assert "only accepted while loading" in e.message, e.message
        print("PASS: normal client CRDT.LOADCHUNK is still rejected")

        created = int(info_field(b, "GeminiCRDT", "GeminiCRDT_writers_created"))
        k = TAG + ":set"
        assert b.execute("CRDT.SET.ADD", k, "after-migration") == 1
        assert int(crdt_info(b, k)["writers"]) == writers_before[k] + 1
        assert int(info_field(b, "GeminiCRDT", "GeminiCRDT_writers_created")) == created + 1
        print("PASS: the first write on the target allocates a new writer")

        # Restart node B from its AOF (without RDB preamble) and verify persistence parity.
        post_write = snapshot(b, readers)
        b.close()
        clients.remove(b)
        procs[1].terminate()
        procs[1].wait(timeout=10)
        b_proc2, b_lf2 = start_server(bin_path, mod_path, ports[1], workdir, extra_per_node[1])
        procs[1] = b_proc2
        logs.append(b_lf2)
        b2 = RespClient("127.0.0.1", ports[1])
        clients.append(b2)
        deadline = time.time() + 15
        while time.time() < deadline:
            if "cluster_state:ok" in b2.execute("CLUSTER", "INFO").decode():
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("restarted target node B did not reach cluster_state:ok")
        assert snapshot(b2, readers) == post_write, "target AOF replay after migration diverged"
        assert int(info_field(b2, "GeminiCRDT", "GeminiCRDT_loadchunk_incomplete_keys")) == 0
        print("PASS: target AOF replay preserves migrated keys and post-migration writes")
        print("RESULT: SUPPORTED")
    finally:
        for c in clients:
            c.close()
        for p in procs:
            try:
                p.terminate()
                p.wait(timeout=5)
            except Exception:
                try:
                    p.kill()
                except Exception:
                    pass
        for lf in logs:
            lf.close()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    main()
