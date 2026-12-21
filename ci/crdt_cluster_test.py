#!/usr/bin/env python3
"""
3-node Redis 7 / Valkey 9 Cluster integration test for gemini-crdt.

Site dc1 is a 3-shard cluster, site dc2 a standalone server. Covers:
  1. CRDT keys of all five types distributed over the 3 shards; -MOVED routing
  2. Live slot MIGRATE across shards keeps DEBUG DIGEST-VALUE; writes continue on the target
     shard with a new writer and the key binding intact
  3. Cross-site synchronization with the example syncer (cluster routing on dc1)
  4. DEL of a key on one shard, slot migration, re-creation by synchronization, convergence

Valkey 9 atomic slot migration (CLUSTER MIGRATESLOTS) is covered by
ci/crdt_atomic_slot_migration_test.py.

Usage:
  python3 ci/crdt_cluster_test.py [./build/gemini_crdt.so]

Environment: REDIS_SERVER_BIN (server binary), GEMINI_TEST_PORT_BASE (sequential ports).
"""

import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "examples", "crdt_syncer"))
import crdt_syncer as cs  # noqa: E402

RespClient, RespError = cs.RespClient, cs.RespError

_next_port = [0]


def free_port(cluster=False):
    base = os.environ.get("GEMINI_TEST_PORT_BASE")
    if base:
        p = int(base) + _next_port[0]
        _next_port[0] += 1
        return p
    for _ in range(200):
        port = random.randint(22000, 42000)
        try:
            with socket.socket() as s1, socket.socket() as s2:
                s1.bind(("127.0.0.1", port))
                if cluster:
                    s2.bind(("127.0.0.1", port + 10000))
                return port
        except OSError:
            continue
    raise RuntimeError("no free port")


def find_server_bin():
    if os.environ.get("REDIS_SERVER_BIN"):
        return os.environ["REDIS_SERVER_BIN"]
    for name in ("redis-server", "valkey-server"):
        p = shutil.which(name)
        if p:
            return p
    raise RuntimeError("Neither redis-server nor valkey-server found in PATH")


def parse_info_fields(raw):
    text = raw.decode(errors="replace") if isinstance(raw, (bytes, bytearray)) else str(raw)
    out = {}
    for line in text.splitlines():
        if ":" in line and not line.startswith("#"):
            k, v = line.split(":", 1)
            out[k] = v.strip()
    return out


def start_server(bin_path, mod_path, port, workdir, extra):
    node_dir = os.path.join(workdir, "node_%d" % port)
    os.makedirs(node_dir, exist_ok=True)
    log_f = open(os.path.join(node_dir, "server.log"), "ab")
    cmd = [bin_path, "--bind", "127.0.0.1", "--port", str(port), "--dir", node_dir, "--save", "", "--appendonly", "no",
           "--enable-debug-command", "yes", "--loadmodule", os.path.abspath(mod_path)] + extra
    proc = subprocess.Popen(cmd, stdout=log_f, stderr=subprocess.STDOUT)
    try:
        for _ in range(200):
            if proc.poll() is not None:
                raise RuntimeError("server pid %d exited (%s) before binding port %d" % (proc.pid, proc.returncode, port))
            c = None
            try:
                c = RespClient("127.0.0.1", port, timeout=5)
                fields = parse_info_fields(c.execute("INFO", "server", "persistence"))
                actual = fields.get("process_id")
                if actual and actual != str(proc.pid):
                    raise RuntimeError("Port %d belongs to pid %s, expected %d" % (port, actual, proc.pid))
                if actual == str(proc.pid) and fields.get("loading") == "0" and c.execute("PING") == "PONG":
                    c.close()
                    return proc, log_f
            except RuntimeError:
                raise
            except Exception:
                pass
            finally:
                if c is not None:
                    c.close()
            time.sleep(0.05)
        raise RuntimeError("server pid %d on port %d failed to start" % (proc.pid, port))
    except Exception:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        log_f.close()
        raise


def info(c, key):
    r = c.execute("CRDT.INFO", key)
    return dict(zip([x if isinstance(x, str) else x.decode() for x in r[0::2]], r[1::2]))


def main():
    mod_path = sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_crdt.so"
    if not os.path.exists(mod_path):
        print("ERROR: module not found: %s" % mod_path, file=sys.stderr)
        sys.exit(1)
    bin_path = find_server_bin()
    workdir = tempfile.mkdtemp(prefix="gemini_crdt_cluster_")
    procs, logs, clients = [], [], []
    try:
        ports = [free_port(cluster=True) for _ in range(3)]
        for p in ports:
            proc, lf = start_server(bin_path, mod_path, p, workdir,
                                    ["--cluster-enabled", "yes", "--cluster-config-file", "nodes_%d.conf" % p,
                                     "--cluster-node-timeout", "5000", "--GeminiCRDT.site-id", "dc1"])
            procs.append(proc)
            logs.append(lf)
        p2 = free_port()
        proc, lf = start_server(bin_path, mod_path, p2, workdir, ["--GeminiCRDT.site-id", "dc2"])
        procs.append(proc)
        logs.append(lf)

        clients = [RespClient("127.0.0.1", p) for p in ports]
        for i in range(1, 3):
            clients[0].execute("CLUSTER", "MEET", "127.0.0.1", str(ports[i]))
        for idx, (lo, hi) in enumerate([(0, 5460), (5461, 10922), (10923, 16383)]):
            clients[idx].execute("CLUSTER", "ADDSLOTSRANGE", str(lo), str(hi))
        deadline = time.time() + 20
        while time.time() < deadline:
            if all("cluster_state:ok" in c.execute("CLUSTER", "INFO").decode() for c in clients):
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("cluster did not reach cluster_state:ok")
        time.sleep(0.5)
        node_ids = [c.execute("CLUSTER", "MYID").decode() for c in clients]
        by_port = {ports[i]: i for i in range(3)}

        dc1 = cs.Connection("redis://127.0.0.1:%d" % ports[0], cluster=True)
        dc2 = cs.Connection("redis://127.0.0.1:%d" % p2)

        def owner(key):
            return by_port[dc1.slots[cs.key_slot(key)][1]]

        # 1. Keys of all types on all shards; MOVED from a wrong shard.
        keys = []
        for i in range(30):
            k = "crdt:%d" % i
            kind = i % 5
            if kind == 0:
                dc1.execute(k, "CRDT.COUNTER.INCRBY", k, i + 1)
            elif kind == 1:
                dc1.execute(k, "CRDT.SET.ADD", k, "a", "b", "m%d" % i)
                dc1.execute(k, "CRDT.SET.REM", k, "a")
            elif kind == 2:
                dc1.execute(k, "CRDT.LWW.SET", k, "v%d" % i)
            elif kind == 3:
                dc1.execute(k, "CRDT.MVREG.SET", k, "v%d" % i)
            else:
                dc1.execute(k, "CRDT.MAP.SET", k, "f", "v%d" % i)
                dc1.execute(k, "CRDT.MAP.INCRBY", k, "n", i)
            keys.append(k)
        shards = {owner(k) for k in keys}
        assert shards == {0, 1, 2}, shards
        k0 = keys[0]
        wrong = clients[(owner(k0) + 1) % 3]
        try:
            wrong.execute("CRDT.COUNTER.GET", k0)
            raise AssertionError("expected MOVED")
        except RespError as e:
            assert e.code == "MOVED", e.message
        print("PASS: keys of all types on 3 shards, MOVED routing")

        # 2. Live MIGRATE of the slot of a set key.
        mk = keys[1]
        src = owner(mk)
        dst = (src + 1) % 3
        slot = cs.key_slot(mk)
        slot_keys = [k for k in keys if cs.key_slot(k) == slot]
        before = {k: clients[src].execute("DEBUG", "DIGEST-VALUE", k) for k in slot_keys}
        writers_before = info(clients[src], mk)["writers"]
        clients[dst].execute("CLUSTER", "SETSLOT", slot, "IMPORTING", node_ids[src])
        clients[src].execute("CLUSTER", "SETSLOT", slot, "MIGRATING", node_ids[dst])
        clients[src].execute("MIGRATE", "127.0.0.1", ports[dst], "", 0, 5000, "KEYS", *slot_keys)
        for c in clients:
            c.execute("CLUSTER", "SETSLOT", slot, "NODE", node_ids[dst])
        dc1.refresh_slots()
        for k in slot_keys:
            assert clients[dst].execute("DEBUG", "DIGEST-VALUE", k) == before[k], k
        assert dc1.execute(mk, "CRDT.SET.ADD", mk, "after-migrate") == 1
        inf = info(clients[dst], mk)
        assert inf["binding"] == "ok", inf
        assert inf["writers"] == writers_before + 1, inf
        print("PASS: live MIGRATE keeps the state; writes continue on the target shard")

        # 3. Cross-site synchronization with the example syncer.
        local = cs.Syncer(dc1, [cs.PeerLink("dc2", cs.DirectTransport("redis://127.0.0.1:%d" % p2))],
                          refresh_interval=0)
        remote = cs.Syncer(dc2, [cs.PeerLink("dc1", cs.DirectTransport("redis://127.0.0.1:%d" % ports[0],
                                                                          cluster=True))], refresh_interval=0)
        scanner = cs.ChangeScanner(None)
        dc2.execute(keys[1], "CRDT.SET.ADD", keys[1], "from-dc2")
        dc2.execute("x:dc2", "CRDT.COUNTER.INCRBY", "x:dc2", 7)
        for _ in range(2):
            for k in list(scanner.scan(dc1)):
                local.push_key(k)
            for k in list(scanner.scan(dc2)):
                remote.push_key(k)
        for k in keys + ["x:dc2"]:
            assert dc1.execute(k, "CRDT.INFO", k)[-1] == dc2.execute(k, "CRDT.INFO", k)[-1], k
        assert dc1.execute(keys[1], "CRDT.SET.MEMBERS", keys[1]) == [b"after-migrate", b"b", b"from-dc2", b"m1"]
        assert dc1.execute("x:dc2", "CRDT.COUNTER.GET", "x:dc2") == 7
        print("PASS: syncer converges a cluster site and a standalone site")

        # 4. DEL on one shard, migrate the slot, re-create by synchronization.
        dk = keys[6]
        src = owner(dk)
        dst = (src + 2) % 3
        slot = cs.key_slot(dk)
        dc1.execute(dk, "DEL", dk)
        slot_keys = [k for k in keys + ["x:dc2"] if cs.key_slot(k) == slot and k != dk]
        clients[dst].execute("CLUSTER", "SETSLOT", slot, "IMPORTING", node_ids[src])
        clients[src].execute("CLUSTER", "SETSLOT", slot, "MIGRATING", node_ids[dst])
        if slot_keys:
            clients[src].execute("MIGRATE", "127.0.0.1", ports[dst], "", 0, 5000, "KEYS", *slot_keys)
        for c in clients:
            c.execute("CLUSTER", "SETSLOT", slot, "NODE", node_ids[dst])
        dc1.refresh_slots()
        assert dc1.execute(dk, "EXISTS", dk) == 0
        for k in list(scanner.scan(dc2)):
            remote.push_key(k)
        assert owner(dk) == dst
        assert dc1.execute(dk, "CRDT.SET.MEMBERS", dk) == [b"b", b"m6"]
        dc1.execute(dk, "CRDT.SET.ADD", dk, "rebuilt")
        for k in list(scanner.scan(dc1)):
            local.push_key(k)
        assert dc2.execute(dk, "CRDT.SET.MEMBERS", dk) == [b"b", b"m6", b"rebuilt"]
        assert dc1.execute(dk, "CRDT.INFO", dk)[-1] == dc2.execute(dk, "CRDT.INFO", dk)[-1]
        print("PASS: deleted key re-created on another shard by synchronization")

        errors = 0
        for c in clients + [dc2.main]:
            errors += int(c.execute("INFO", "GeminiCRDT").decode().split("GeminiCRDT_dot_conflicts:")[1].split()[0])
        assert errors == 0, errors
        print("PASS: gemini-crdt 3-node cluster")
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
