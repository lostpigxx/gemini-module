#!/usr/bin/env python3
"""
End-to-end verification and throughput benchmark for Rust `gemini-crdt-syncer`.

Covers:
  1. Standalone sync (Direct + HTTP/1.1 batch + zstd) across all 5 CRDT types & convergence
  2. redb checkpoint & restart resume (verifies zero full-delta fallback after restart)
  3. Prometheus /metrics, /healthz, and /readyz verification
  4. Rust <-> Python HTTP interoperability (/v1/merge-batch 404 fallback to /v1/merge)
  5. 3-node Valkey Cluster <-> Standalone sync + gc-floor tombstone collection
  6. Throughput benchmark: Rust gemini-crdt-syncer vs Python examples/crdt_syncer/crdt_syncer.py

Usage:
  python3 tools/crdt-syncer/tests/e2e_test.py \
      --syncer ./tools/crdt-syncer/target/release/gemini-crdt-syncer \
      --module ./build/gemini_crdt.so [--bench-keys 5000]
"""

import argparse
import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
PY_SYNCER = os.path.join(ROOT, "examples", "crdt_syncer", "crdt_syncer.py")
sys.path.insert(0, os.path.dirname(PY_SYNCER))
import crdt_syncer as cs  # noqa: E402

RespClient, RespError = cs.RespClient, cs.RespError


def free_port(cluster=False):
    for _ in range(200):
        port = random.randint(25000, 45000)
        try:
            with socket.socket() as s1, socket.socket() as s2:
                s1.bind(("127.0.0.1", port))
                if cluster:
                    s2.bind(("127.0.0.1", port + 10000))
                return port
        except OSError:
            continue
    raise RuntimeError("no free port")


def find_valkey_bin():
    for key in ("VALKEY_SERVER_BIN", "REDIS_SERVER_BIN"):
        if os.environ.get(key):
            return os.environ[key]
    p = shutil.which("valkey-server")
    if p:
        return p
    raise RuntimeError("valkey-server not found in PATH")


def parse_info(raw):
    text = raw.decode(errors="replace") if isinstance(raw, (bytes, bytearray)) else str(raw)
    out = {}
    for line in text.splitlines():
        if ":" in line and not line.startswith("#"):
            k, v = line.split(":", 1)
            out[k] = v.strip()
    return out


def crdt_info(client, key):
    r = client.execute("CRDT.INFO", key)
    return dict(zip([x if isinstance(x, str) else x.decode() for x in r[0::2]], r[1::2]))


class ValkeyNode:
    def __init__(self, bin_path, mod_path, workdir, name, extra=None, cluster=False):
        self.port = free_port(cluster=cluster)
        self.dir = os.path.join(workdir, name)
        os.makedirs(self.dir, exist_ok=True)
        self.log = open(os.path.join(self.dir, "valkey.log"), "ab")
        cmd = [
            bin_path,
            "--bind", "127.0.0.1",
            "--port", str(self.port),
            "--dir", self.dir,
            "--save", "",
            "--appendonly", "no",
            "--notify-keyspace-events", "Ed",
            "--loadmodule", os.path.abspath(mod_path),
        ] + (extra or [])
        self.proc = subprocess.Popen(cmd, stdout=self.log, stderr=subprocess.STDOUT)
        self._wait_ready()

    def _wait_ready(self):
        deadline = time.time() + 20
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"valkey-server exited early ({self.proc.returncode}) on port {self.port}")
            try:
                c = RespClient("127.0.0.1", self.port, timeout=3)
                if c.execute("PING") == "PONG":
                    c.close()
                    return
                c.close()
            except Exception:
                time.sleep(0.05)
        raise RuntimeError(f"valkey-server on port {self.port} timed out")

    def client(self):
        return RespClient("127.0.0.1", self.port, timeout=10)

    def url(self):
        return f"redis://127.0.0.1:{self.port}"

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self.log.close()


def http_get(url):
    with urllib.request.urlopen(url, timeout=5) as resp:
        return resp.status, resp.read().decode("utf-8", errors="replace")


def wait_http(url, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            return http_get(url)
        except Exception:
            time.sleep(0.05)
    raise RuntimeError(f"HTTP endpoint {url} not ready")


def test_checkpoint_resume_and_metrics(syncer_bin, valkey_bin, mod_path, workdir):
    print("\n--- Test 1: Checkpoint/Resume + HTTP/1.1 Batch + Prometheus /metrics ---")
    dc1 = ValkeyNode(valkey_bin, mod_path, workdir, "t1_dc1", ["--GeminiCRDT.site-id", "dc1"])
    dc2 = ValkeyNode(valkey_bin, mod_path, workdir, "t1_dc2", ["--GeminiCRDT.site-id", "dc2"])
    http_port = free_port()
    metrics_port = free_port()
    cp_path = os.path.join(workdir, "dc1.redb")

    rx_proc = None
    sync_proc = None
    try:
        # Start Rust HTTP/2 receiver on dc2
        rx_proc = subprocess.Popen([
            syncer_bin, "serve",
            "--redis", dc2.url(),
            "--listen", f"127.0.0.1:{http_port}",
        ])
        time.sleep(0.3)

        # Write 200 keys across all 5 CRDT types on dc1
        c1 = dc1.client()
        c2 = dc2.client()
        keys = [f"k:{i}" for i in range(200)]
        for i, k in enumerate(keys):
            kind = i % 5
            if kind == 0:
                c1.execute("CRDT.COUNTER.INCRBY", k, i + 1)
            elif kind == 1:
                c1.execute("CRDT.SET.ADD", k, "a", "b", f"m{i}")
                c1.execute("CRDT.SET.REM", k, "a")
            elif kind == 2:
                c1.execute("CRDT.LWW.SET", k, f"v{i}")
            elif kind == 3:
                c1.execute("CRDT.MVREG.SET", k, f"mv{i}")
            else:
                c1.execute("CRDT.MAP.SET", k, "f", f"v{i}")
                c1.execute("CRDT.MAP.INCRBY", k, "n", i)

        # Run 1: initial full sync with checkpoint + Prometheus metrics
        sync_proc = subprocess.Popen([
            syncer_bin, "run",
            "--site", "dc1",
            "--redis", dc1.url(),
            "--peer", f"dc2=http://127.0.0.1:{http_port}",
            "--checkpoint-path", cp_path,
            "--checkpoint-flush-ms", "100",
            "--metrics-listen", f"127.0.0.1:{metrics_port}",
            "--scan-interval", "0.2",
            "--refresh-interval", "300",
            "--events",
        ])

        status, body = wait_http(f"http://127.0.0.1:{metrics_port}/healthz")
        assert status == 200 and "ok" in body, (status, body)
        status, body = wait_http(f"http://127.0.0.1:{metrics_port}/readyz")
        assert status == 200 and "ready" in body, (status, body)

        # Wait for convergence on all 200 keys
        deadline = time.time() + 15
        while time.time() < deadline:
            if c2.execute("DBSIZE") == len(keys):
                break
            time.sleep(0.05)
        assert c2.execute("DBSIZE") == len(keys), f"expected {len(keys)} keys on dc2, got {c2.execute('DBSIZE')}"

        for k in keys:
            assert crdt_info(c1, k)["state_digest"] == crdt_info(c2, k)["state_digest"], f"digest mismatch on {k}"

        # Check Prometheus metrics output (poll briefly for the gauge update after HTTP response)
        mtext = ""
        deadline = time.time() + 5
        while time.time() < deadline:
            status, mtext = http_get(f"http://127.0.0.1:{metrics_port}/metrics")
            assert status == 200, status
            if "crdt_syncer_checkpoint_entries 200" in mtext:
                break
            time.sleep(0.05)
        assert "crdt_syncer_pushes_total" in mtext
        assert 'peer="dc2"' in mtext
        assert "crdt_syncer_checkpoint_entries 200" in mtext, mtext
        assert "crdt_syncer_peer_up" in mtext

        # Graceful stop (triggers final redb flush)
        sync_proc.terminate()
        assert sync_proc.wait(timeout=10) == 0
        sync_proc = None
        assert os.path.exists(cp_path) and os.path.getsize(cp_path) > 0, "checkpoint file missing"

        # Record full_deltas_served before restart (Valkey prefixes module INFO fields with GeminiCRDT_)
        info_before = parse_info(c1.execute("INFO", "GeminiCRDT"))
        full_before = int(info_before.get("GeminiCRDT_full_deltas_served", info_before.get("full_deltas_served", "0")))
        deltas_before = int(info_before.get("GeminiCRDT_deltas_served", info_before.get("deltas_served", "0")))

        # Mutate ONLY 5 keys while syncer is down
        for i in range(5):
            c1.execute("CRDT.COUNTER.INCRBY", f"k:{i * 5}", 100)

        # Run 2: restart syncer with the same checkpoint file (--once 1)
        rc = subprocess.run([
            syncer_bin, "run",
            "--site", "dc1",
            "--redis", dc1.url(),
            "--peer", f"dc2=http://127.0.0.1:{http_port}",
            "--checkpoint-path", cp_path,
            "--refresh-interval", "300",
            "--once", "1",
        ], check=True)
        assert rc.returncode == 0

        # Verify all 5 mutations converged and ZERO full deltas were served!
        for i in range(5):
            k = f"k:{i * 5}"
            assert crdt_info(c1, k)["state_digest"] == crdt_info(c2, k)["state_digest"], k
            assert c2.execute("CRDT.COUNTER.GET", k) == (i * 5 + 1) + 100

        info_after = parse_info(c1.execute("INFO", "GeminiCRDT"))
        full_after = int(info_after.get("GeminiCRDT_full_deltas_served", info_after.get("full_deltas_served", "0")))
        deltas_after = int(info_after.get("GeminiCRDT_deltas_served", info_after.get("deltas_served", "0")))
        print(f"  Before restart: deltas={deltas_before} full={full_before}; "
              f"After resume: deltas={deltas_after} full={full_after}")
        assert full_after == full_before, f"expected 0 new full deltas on resume, got {full_after - full_before}"
        assert deltas_after - deltas_before == 5, (
            f"expected exactly 5 incremental deltas on resume, got {deltas_after - deltas_before}"
        )
        c1.close()
        c2.close()
        print("PASS: Test 1 (checkpoint/resume, HTTP/1.1 batch + zstd, Prometheus /metrics)")
    finally:
        if sync_proc and sync_proc.poll() is None:
            sync_proc.terminate()
            sync_proc.wait(timeout=5)
        if rx_proc and rx_proc.poll() is None:
            rx_proc.terminate()
            rx_proc.wait(timeout=5)
        dc1.stop()
        dc2.stop()


def test_python_http_interop(syncer_bin, valkey_bin, mod_path, workdir):
    print("\n--- Test 2: Rust Syncer -> Python HttpReceiver (/v1/merge fallback) ---")
    dc1 = ValkeyNode(valkey_bin, mod_path, workdir, "t2_dc1", ["--GeminiCRDT.site-id", "dc1"])
    dc2 = ValkeyNode(valkey_bin, mod_path, workdir, "t2_dc2", ["--GeminiCRDT.site-id", "dc2"])
    http_port = free_port()
    py_rx = None
    try:
        py_rx = subprocess.Popen([
            sys.executable, PY_SYNCER, "serve",
            "--redis", dc2.url(),
            "--listen", f"127.0.0.1:{http_port}",
        ])
        time.sleep(0.4)

        c1, c2 = dc1.client(), dc2.client()
        for i in range(25):
            c1.execute("CRDT.SET.ADD", f"interop:{i}", "rust", f"v{i}")

        subprocess.run([
            syncer_bin, "run",
            "--site", "dc1",
            "--redis", dc1.url(),
            "--peer", f"dc2=http://127.0.0.1:{http_port}",
            "--once", "1",
        ], check=True)

        for i in range(25):
            k = f"interop:{i}"
            assert crdt_info(c1, k)["state_digest"] == crdt_info(c2, k)["state_digest"], k
        c1.close()
        c2.close()
        print("PASS: Test 2 (Rust -> Python HTTP /v1/merge auto-fallback)")
    finally:
        if py_rx and py_rx.poll() is None:
            py_rx.terminate()
            py_rx.wait(timeout=5)
        dc1.stop()
        dc2.stop()


def wait_for(predicate, timeout=12):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.05)
    raise AssertionError("cluster subscription or event delivery timed out")


def check_one_shard_reconnect(syncer_bin, shards, clients, target):
    """Only one subscriber disconnects. Verify delivery before the next SCAN."""
    def subscribed():
        return all(c.execute("PUBSUB", "NUMPAT") == 1 for c in clients)

    ranges = [(0, 5460), (5461, 10922), (10923, 16383)]
    # Stop the lowest-port shard so BTreeSet iteration visits the offline primary first.
    down_idx = min(range(3), key=lambda i: shards[i].port)
    healthy = [i for i in range(3) if i != down_idx]
    seed_idx = healthy[0]

    proc = subprocess.Popen([
        syncer_bin, "run", "--site", "dc1", "--redis", shards[seed_idx].url(), "--cluster",
        "--peer", f"dc2={target.url()}", "--events", "--scan-interval", "120",
    ])
    dst = target.client()
    try:
        wait_for(subscribed)
        shard = shards[down_idx]
        args = shard.proc.args
        clients[down_idx].close()
        shard.stop()
        # Keep the primary offline across a retry. The other subscriptions
        # must deliver new writes before either recovery or the next SCAN.
        time.sleep(1.2)
        for index in healthy:
            low, high = ranges[index]
            client = clients[index]
            assert client.execute("PUBSUB", "NUMPAT") == 1
            keys = []
            for i in range(200):
                key = f"healthy:{index}:{i}"
                if low <= client.execute("CLUSTER", "KEYSLOT", key) <= high:
                    client.execute("CRDT.COUNTER.INCRBY", key, 1)
                    keys.append(key)
                    if len(keys) == 6:
                        break
            assert len(keys) == 6
            wait_for(lambda: all(dst.execute("EXISTS", key) for key in keys))

        # Verify scan-only mode (--events disabled) continues past the offline
        # first primary and still syncs keys from all remaining healthy shards.
        proc.terminate()
        proc.wait(timeout=15)
        assert proc.returncode == 0
        dst.execute("FLUSHDB")
        scan_keys = []
        for index in healthy:
            low, high = ranges[index]
            client = clients[index]
            found = []
            for i in range(200):
                key = f"scan_healthy:{index}:{i}"
                if low <= client.execute("CLUSTER", "KEYSLOT", key) <= high:
                    client.execute("CRDT.COUNTER.INCRBY", key, 2)
                    found.append(key)
                    if len(found) == 4:
                        break
            assert len(found) == 4
            scan_keys.extend(found)
        scan_proc = subprocess.Popen([
            syncer_bin, "run", "--site", "dc1", "--redis", shards[seed_idx].url(), "--cluster",
            "--peer", f"dc2={target.url()}", "--scan-interval", "0.2",
        ])
        try:
            wait_for(lambda: all(dst.execute("CRDT.COUNTER.GET", k) == 2 for k in scan_keys))
        finally:
            scan_proc.terminate()
            scan_proc.wait(timeout=15)
        assert scan_proc.returncode == 0

        # Restart the offline shard and verify single-shard event resubscription.
        proc = subprocess.Popen([
            syncer_bin, "run", "--site", "dc1", "--redis", shards[seed_idx].url(), "--cluster",
            "--peer", f"dc2={target.url()}", "--events", "--scan-interval", "120",
        ])
        wait_for(lambda: all(clients[i].execute("PUBSUB", "NUMPAT") == 1 for i in healthy))
        shard.log = open(os.path.join(shard.dir, "valkey.log"), "ab")
        shard.proc = subprocess.Popen(args, stdout=shard.log, stderr=subprocess.STDOUT)
        shard._wait_ready()
        clients[down_idx] = shard.client()
        wait_for(lambda: all(b"cluster_state:ok" in c.execute("CLUSTER", "INFO") for c in clients))
        wait_for(subscribed)
        lo, hi = ranges[down_idx]
        key = next(f"event:{i}" for i in range(100)
                   if lo <= clients[down_idx].execute("CLUSTER", "KEYSLOT", f"event:{i}") <= hi)
        clients[down_idx].execute("CRDT.COUNTER.INCRBY", key, 1)
        wait_for(lambda: dst.execute("EXISTS", key))
    finally:
        dst.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=15)
    assert proc.returncode == 0
    print("PASS: healthy-shard event + scan delivery during outage and single-shard resubscription")


def test_cluster_and_gc_floor(syncer_bin, valkey_bin, mod_path, workdir):
    print("\n--- Test 3: 3-Shard Cluster <-> Standalone + gc-floor ---")
    shards = [
        ValkeyNode(
            valkey_bin, mod_path, workdir, f"t3_c{i}",
            [
                "--cluster-enabled", "yes",
                "--cluster-config-file", f"nodes_{i}.conf",
                "--cluster-node-timeout", "30000",
                "--GeminiCRDT.site-id", "dc1",
            ],
            cluster=True,
        )
        for i in range(3)
    ]
    dc2 = ValkeyNode(valkey_bin, mod_path, workdir, "t3_dc2", ["--GeminiCRDT.site-id", "dc2"])
    dc3 = ValkeyNode(valkey_bin, mod_path, workdir, "t3_dc3", ["--GeminiCRDT.site-id", "dc3"])
    try:
        clients = [s.client() for s in shards]
        ranges = [(0, 5460), (5461, 10922), (10923, 16383)]
        for idx, (lo, hi) in enumerate(ranges):
            clients[idx].execute("CLUSTER", "ADDSLOTSRANGE", lo, hi)
        for idx in (1, 2):
            clients[0].execute("CLUSTER", "MEET", "127.0.0.1", shards[idx].port)

        deadline = time.time() + 15
        while time.time() < deadline:
            if all("cluster_state:ok" in c.execute("CLUSTER", "INFO").decode() for c in clients):
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("cluster did not reach ok state")

        check_one_shard_reconnect(syncer_bin, shards, clients, dc2)
        dc1_conn = cs.Connection(shards[0].url(), cluster=True)
        c2 = dc2.client()
        c3 = dc3.client()

        keys = [f"ck:{i}" for i in range(30)]
        for i, k in enumerate(keys):
            dc1_conn.execute(k, "CRDT.SET.ADD", k, "x", "y", f"v{i}")

        # Sync dc1 (cluster) -> dc2 and dc3
        subprocess.run([
            syncer_bin, "run",
            "--site", "dc1",
            "--redis", shards[0].url(),
            "--cluster",
            "--peer", f"dc2={dc2.url()}",
            "--peer", f"dc3={dc3.url()}",
            "--once", "1",
        ], check=True)

        # Sync dc3 -> dc1 so dc1 knows dc3 as a peer
        subprocess.run([
            syncer_bin, "run",
            "--site", "dc3",
            "--redis", dc3.url(),
            "--peer", f"dc1={shards[0].url()}",
            "--peer-cluster",
            "--once", "1",
        ], check=True)

        # Delete element "x" on dc1 while dc3 is "decommissioned" (stopped)
        dc3.stop()
        for k in keys:
            dc1_conn.execute(k, "CRDT.SET.REM", k, "x")

        # Sync dc1 -> dc2 (tombstones remain because dc3 never saw the REM)
        subprocess.run([
            syncer_bin, "run",
            "--site", "dc1",
            "--redis", shards[0].url(),
            "--cluster",
            "--peer", f"dc2={dc2.url()}",
            "--once", "1",
        ], check=True)

        for k in keys:
            assert crdt_info(c2, k)["tombstones"] >= 1, f"expected waiting tombstone on {k}"

        # Verify multi-site gc-floor intersection across two remaining standalone sites + cluster gc-floor
        dc2_extra = ValkeyNode(valkey_bin, mod_path, workdir, "t3_dc2b", ["--GeminiCRDT.site-id", "dc4"])
        try:
            subprocess.run([
                syncer_bin, "run",
                "--site", "dc2",
                "--redis", dc2.url(),
                "--peer", f"dc4={dc2_extra.url()}",
                "--once", "1",
            ], check=True)
            res_multi = subprocess.run([
                syncer_bin, "gc-floor",
                "--redis", dc2.url(),
                "--redis", dc2_extra.url(),
                "--all",
            ], capture_output=True, text=True, check=True)
            print(f"  multi-site gc-floor output: {res_multi.stdout.strip()}")
            assert "collected" in res_multi.stdout
            for k in keys:
                assert crdt_info(c2, k)["tombstones"] == 0, f"dc2 tombstone not collected on {k}"
        finally:
            dc2_extra.stop()

        res = subprocess.run([
            syncer_bin, "gc-floor",
            "--redis", shards[0].url(),
            "--cluster",
            "--all",
        ], capture_output=True, text=True, check=True)
        print(f"  cluster gc-floor output: {res.stdout.strip()}")
        assert "collected" in res.stdout

        for k in keys:
            inf1 = dict(zip(
                [x if isinstance(x, str) else x.decode() for x in dc1_conn.execute(k, "CRDT.INFO", k)[0::2]],
                dc1_conn.execute(k, "CRDT.INFO", k)[1::2],
            ))
            assert inf1["tombstones"] == 0, f"expected 0 tombstones after gc-floor on {k}, got {inf1['tombstones']}"

        # Verify gc-floor exits non-zero when a target key fails CRDT.CONTEXT (e.g. WRONGTYPE)
        c2.execute("SET", "plain_non_crdt", "hello")
        bad_gc = subprocess.run([
            syncer_bin, "gc-floor",
            "--redis", dc2.url(),
            "--key", "plain_non_crdt",
        ], capture_output=True, text=True)
        assert bad_gc.returncode != 0, f"expected non-zero exit on gc-floor WRONGTYPE: {bad_gc.stdout} {bad_gc.stderr}"
        c2.execute("DEL", "plain_non_crdt")

        # Verify DirectTransport (--peer-cluster) retains its learned slot map even when the
        # configured seed shard goes down and a batch hits that dead shard.
        c2.execute("FLUSHDB")
        for i in range(3):
            clients[i].execute("FLUSHDB")
        ranges = [(0, 5460), (5461, 10922), (10923, 16383)]
        def pick_key(prefix, shard_idx):
            lo, hi = ranges[shard_idx]
            return next(f"{prefix}:{n}" for n in range(500)
                        if lo <= clients[shard_idx].execute("CLUSTER", "KEYSLOT", f"{prefix}:{n}") <= hi)
        warmup_key = pick_key("peer_warm", 1)
        dead_seed_key = pick_key("peer_dead", 0)
        healthy_s1_key = pick_key("peer_ok1", 1)
        healthy_s2_key = pick_key("peer_ok2", 2)
        c2.execute("CRDT.COUNTER.INCRBY", warmup_key, 1)
        peer_proc = subprocess.Popen([
            syncer_bin, "run", "--site", "dc2", "--redis", dc2.url(),
            "--peer", f"dc1={shards[0].url()}", "--peer-cluster",
            "--scan-interval", "0.2",
        ])
        try:
            wait_for(lambda: clients[1].execute("CRDT.COUNTER.GET", warmup_key) == 1)
            # Take down the configured seed shard (shards[0]).
            clients[0].close()
            shards[0].stop()
            # Write a key for the dead seed (triggers fatal error in DirectTransport) alongside
            # a key for shard 1; then write a second wave for shard 2 to prove DirectTransport
            # retained its learned slot map across subsequent batches after the fatal batch.
            c2.execute("CRDT.COUNTER.INCRBY", dead_seed_key, 9)
            c2.execute("CRDT.COUNTER.INCRBY", healthy_s1_key, 4)
            wait_for(lambda: clients[1].execute("CRDT.COUNTER.GET", healthy_s1_key) == 4, timeout=15)
            c2.execute("CRDT.COUNTER.INCRBY", healthy_s2_key, 7)
            wait_for(lambda: clients[2].execute("CRDT.COUNTER.GET", healthy_s2_key) == 7, timeout=15)
        finally:
            peer_proc.terminate()
            peer_proc.wait(timeout=15)
        assert peer_proc.returncode == 0

        dc1_conn.close()
        for c in clients[1:]:
            c.close()
        c2.close()
        print("PASS: Test 3 (3-shard Cluster <-> Standalone + gc-floor + peer-cluster seed outage)")
    finally:
        for s in shards:
            s.stop()
        dc2.stop()
        dc3.stop()


def bench_python_vs_rust(syncer_bin, valkey_bin, mod_path, workdir, nkeys):
    print(f"\n--- Benchmark: Syncing {nkeys} CRDT keys (Python vs Rust) ---")
    results = {}
    for label, mode in [("Python (Direct)", "py_direct"), ("Rust (Direct Pipeline)", "rs_direct"),
                        ("Python (HTTP/1.1)", "py_http"), ("Rust (HTTP/1.1 Batch+zstd)", "rs_http")]:
        dc1 = ValkeyNode(valkey_bin, mod_path, workdir, f"b_{mode}_1", ["--GeminiCRDT.site-id", "dc1"])
        dc2 = ValkeyNode(valkey_bin, mod_path, workdir, f"b_{mode}_2", ["--GeminiCRDT.site-id", "dc2"])
        rx_proc = None
        try:
            c1 = dc1.client()
            # Seed nkeys using pipelined RESP sends for fast setup
            chunk = 500
            for start in range(0, nkeys, chunk):
                end = min(start + chunk, nkeys)
                for i in range(start, end):
                    c1.send("CRDT.MAP.SET", f"bk:{i}", "user", f"u{i}", "payload", "x" * 128)
                for _ in range(start, end):
                    c1.read_reply()
            c1.close()

            if mode.endswith("http"):
                http_port = free_port()
                rx_cmd = (
                    [sys.executable, PY_SYNCER, "serve", "--redis", dc2.url(), "--listen", f"127.0.0.1:{http_port}"]
                    if mode.startswith("py")
                    else [syncer_bin, "serve", "--redis", dc2.url(), "--listen", f"127.0.0.1:{http_port}"]
                )
                rx_proc = subprocess.Popen(rx_cmd)
                time.sleep(0.35)
                peer_spec = f"dc2=http://127.0.0.1:{http_port}"
            else:
                peer_spec = f"dc2={dc2.url()}"

            cmd = (
                [sys.executable, PY_SYNCER, "--log-level", "WARNING", "run", "--site", "dc1",
                 "--redis", dc1.url(), "--peer", peer_spec, "--once", "1"]
                if mode.startswith("py")
                else [syncer_bin, "--log-level", "WARNING", "run", "--site", "dc1",
                      "--redis", dc1.url(), "--peer", peer_spec, "--once", "1",
                      "--batch-size", "128", "--concurrency", "16"]
            )

            t0 = time.perf_counter()
            subprocess.run(cmd, check=True)
            elapsed = time.perf_counter() - t0

            c2 = dc2.client()
            assert c2.execute("DBSIZE") == nkeys, f"{label}: expected {nkeys} keys on dc2"
            c2.close()

            rate = nkeys / elapsed
            results[label] = (elapsed, rate)
            print(f"  {label:<28} {elapsed:6.3f} s  ({rate:9.1f} keys/s)")
        finally:
            if rx_proc and rx_proc.poll() is None:
                rx_proc.terminate()
                rx_proc.wait(timeout=5)
            dc1.stop()
            dc2.stop()
    return results


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--syncer", required=True, help="Path to compiled gemini-crdt-syncer binary")
    p.add_argument("--module", required=True, help="Path to gemini_crdt.so")
    p.add_argument("--bench-keys", type=int, default=3000, help="Number of keys for Python vs Rust benchmark")
    args = p.parse_args()

    valkey_bin = find_valkey_bin()
    with tempfile.TemporaryDirectory(prefix="crdt_syncer_e2e_") as workdir:
        test_checkpoint_resume_and_metrics(args.syncer, valkey_bin, args.module, workdir)
        test_python_http_interop(args.syncer, valkey_bin, args.module, workdir)
        test_cluster_and_gc_floor(args.syncer, valkey_bin, args.module, workdir)
        if args.bench_keys > 0:
            bench_python_vs_rust(args.syncer, valkey_bin, args.module, workdir, args.bench_keys)

    print("\nALL E2E TESTS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
