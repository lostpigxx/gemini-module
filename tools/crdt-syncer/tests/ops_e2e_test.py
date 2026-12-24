#!/usr/bin/env python3
"""
Phase 3 operational E2E verification for Rust `gemini-crdt-syncer`:
  1. SIGHUP dynamic hot-reload (add peer, invalid TOML rollback safety, remove peer)
  2. Per-peer token-bucket rate limiting (keys/sec & bytes/sec) + Prometheus throttle metrics
  3. Offline `checkpoint inspect | prune | compact` CLI subcommands
  4. Optional OpenTelemetry OTLP/HTTP trace span export (`--features otel`)

Usage:
  python3 tools/crdt-syncer/tests/ops_e2e_test.py \
      --syncer ./tools/crdt-syncer/target/release/gemini-crdt-syncer \
      --module ./build/gemini_crdt.so [--test-otel]
"""

import argparse
import http.server
import os
import random
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(ROOT, "examples", "crdt_syncer"))
import crdt_syncer as cs  # noqa: E402

RespClient = cs.RespClient


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def find_valkey_bin():
    for k in ("VALKEY_SERVER_BIN", "REDIS_SERVER_BIN"):
        if os.environ.get(k):
            return os.environ[k]
    p = shutil.which("valkey-server")
    if p:
        return p
    raise RuntimeError("valkey-server not found in PATH")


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


class ValkeyNode:
    def __init__(self, bin_path, mod_path, workdir, name, site_id):
        self.port = free_port()
        self.dir = os.path.join(workdir, name)
        os.makedirs(self.dir, exist_ok=True)
        self.log = open(os.path.join(self.dir, "valkey.log"), "ab")
        cmd = [
            bin_path, "--bind", "127.0.0.1", "--port", str(self.port), "--dir", self.dir,
            "--save", "", "--appendonly", "no", "--notify-keyspace-events", "Ed",
            "--loadmodule", os.path.abspath(mod_path),
            "--GeminiCRDT.site-id", site_id,
        ]
        self.proc = subprocess.Popen(cmd, stdout=self.log, stderr=subprocess.STDOUT)
        deadline = time.time() + 15
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"valkey-server {name} exited early")
            try:
                c = self.client()
                if c.execute("PING") == "PONG":
                    c.close()
                    return
                c.close()
            except Exception:
                time.sleep(0.05)
        raise RuntimeError(f"valkey-server {name} timed out")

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


def test_sighup_hot_reload_and_checkpoint_cli(syncer_bin, valkey_bin, mod_path, workdir):
    print("\n--- Ops Test 1: SIGHUP Hot-Reload (Add/Invalid/Remove Peer) + Checkpoint CLI ---")
    dc1 = ValkeyNode(valkey_bin, mod_path, workdir, "hr_dc1", "dc1")
    dc2 = ValkeyNode(valkey_bin, mod_path, workdir, "hr_dc2", "dc2")
    dc3 = ValkeyNode(valkey_bin, mod_path, workdir, "hr_dc3", "dc3")
    metrics_port = free_port()
    cp_path = os.path.join(workdir, "hr.redb")
    cfg_path = os.path.join(workdir, "syncer.toml")

    def write_cfg(peers, max_keys=0):
        peers_toml = ", ".join(f'"{p}"' for p in peers)
        with open(cfg_path, "w") as f:
            f.write(
                f'site = "dc1"\n'
                f'redis = "{dc1.url()}"\n'
                f'peers = [{peers_toml}]\n'
                f'metrics_listen = "127.0.0.1:{metrics_port}"\n'
                f'checkpoint_path = "{cp_path}"\n'
                f'checkpoint_flush_ms = 100\n'
                f'events = true\n'
                f'scan_interval = 30.0\n'
                f'refresh_interval = 300.0\n'
                f'max_keys_per_sec = {max_keys}\n'
            )

    proc = None
    try:
        c1, c2, c3 = dc1.client(), dc2.client(), dc3.client()
        for i in range(40):
            c1.execute("CRDT.COUNTER.INCRBY", f"hr:{i}", i + 1)

        # Start with only dc2 configured
        write_cfg([f"dc2={dc2.url()}"])
        proc = subprocess.Popen([syncer_bin, "--config", cfg_path, "run"])
        wait_http(f"http://127.0.0.1:{metrics_port}/readyz")

        deadline = time.time() + 10
        while time.time() < deadline and c2.execute("DBSIZE") < 40:
            time.sleep(0.05)
        assert c2.execute("DBSIZE") == 40
        assert c3.execute("DBSIZE") == 0

        # 1. Hot-add dc3 via SIGHUP (even though scan_interval is 30s, reload triggers immediate scan!)
        write_cfg([f"dc2={dc2.url()}", f"dc3={dc3.url()}"])
        proc.send_signal(signal.SIGHUP)

        deadline = time.time() + 10
        while time.time() < deadline and c3.execute("DBSIZE") < 40:
            time.sleep(0.05)
        assert c3.execute("DBSIZE") == 40, f"dc3 did not catch up after SIGHUP: {c3.execute('DBSIZE')}"
        assert c3.execute("CRDT.COUNTER.GET", "hr:39") == 40

        _, mtext = http_get(f"http://127.0.0.1:{metrics_port}/metrics")
        assert 'crdt_syncer_config_reloads_total{result="ok"} 1' in mtext, mtext

        # 2. Invalid TOML on SIGHUP: must NOT crash or disrupt existing peers
        with open(cfg_path, "w") as f:
            f.write("this is not valid toml = = = [\n")
        proc.send_signal(signal.SIGHUP)
        time.sleep(0.3)
        assert proc.poll() is None, "syncer crashed on invalid SIGHUP config"
        _, mtext = http_get(f"http://127.0.0.1:{metrics_port}/metrics")
        assert 'crdt_syncer_config_reloads_total{result="error"} 1' in mtext, mtext

        # 3. Hot-remove dc2 via SIGHUP: new key must go to dc3 only
        write_cfg([f"dc3={dc3.url()}"])
        proc.send_signal(signal.SIGHUP)
        time.sleep(0.3)
        c1.execute("CRDT.COUNTER.INCRBY", "hr:after_remove", 777)

        deadline = time.time() + 5
        while time.time() < deadline and c3.execute("CRDT.COUNTER.GET", "hr:after_remove") != 777:
            time.sleep(0.05)
        assert c3.execute("CRDT.COUNTER.GET", "hr:after_remove") == 777
        assert c2.execute("EXISTS", "hr:after_remove") == 0, "removed peer dc2 should not receive new keys"

        _, mtext = http_get(f"http://127.0.0.1:{metrics_port}/metrics")
        assert 'crdt_syncer_config_reloads_total{result="ok"} 2' in mtext, mtext
        assert 'crdt_syncer_peer_up{peer="dc2"} 0' in mtext, mtext

        # Graceful stop so redb checkpoint is flushed & unlocked
        proc.terminate()
        assert proc.wait(timeout=10) == 0
        proc = None

        # 4. Verify offline `checkpoint inspect | prune | compact` CLI
        ins = subprocess.run([syncer_bin, "checkpoint", "inspect", "--path", cp_path, "--limit", "5"],
                             capture_output=True, text=True, check=True)
        print("  checkpoint inspect:\n    " + "\n    ".join(ins.stdout.strip().splitlines()[:8]))
        assert "total_entries:   81" in ins.stdout, ins.stdout
        assert "dc2: 40" in ins.stdout and "dc3: 41" in ins.stdout, ins.stdout

        dry = subprocess.run([syncer_bin, "checkpoint", "prune", "--path", cp_path, "--peer", "dc2", "--dry-run"],
                             capture_output=True, text=True, check=True)
        assert "would prune 40 of 81" in dry.stdout, dry.stdout

        pr = subprocess.run([syncer_bin, "checkpoint", "prune", "--path", cp_path, "--peer", "dc2"],
                            capture_output=True, text=True, check=True)
        assert "pruned 40 of 81" in pr.stdout, pr.stdout

        ins2 = subprocess.run([syncer_bin, "checkpoint", "inspect", "--path", cp_path, "--limit", "0"],
                              capture_output=True, text=True, check=True)
        assert "total_entries:   41" in ins2.stdout, ins2.stdout

        cmp = subprocess.run([syncer_bin, "checkpoint", "compact", "--path", cp_path],
                             capture_output=True, text=True, check=True)
        print("  " + cmp.stdout.strip())
        assert "compacted " in cmp.stdout

        c1.close()
        c2.close()
        c3.close()
        print("PASS: Ops Test 1 (SIGHUP hot-reload + checkpoint inspect/prune/compact)")
    finally:
        if proc and proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5)
        dc1.stop()
        dc2.stop()
        dc3.stop()


def test_rate_limiting(syncer_bin, valkey_bin, mod_path, workdir):
    print("\n--- Ops Test 2: Per-Peer Token-Bucket Rate Limiting ---")
    dc1 = ValkeyNode(valkey_bin, mod_path, workdir, "rl_dc1", "dc1")
    dc2 = ValkeyNode(valkey_bin, mod_path, workdir, "rl_dc2", "dc2")
    metrics_port = free_port()
    proc = None
    try:
        c1, c2 = dc1.client(), dc2.client()
        nkeys = 160
        for i in range(nkeys):
            c1.execute("CRDT.COUNTER.INCRBY", f"rl:{i}", 1)

        # Cap at 80 keys/sec: initial burst 80 is free, remaining 80 keys must wait ~1.0s!
        t0 = time.perf_counter()
        proc = subprocess.Popen([
            syncer_bin, "run",
            "--site", "dc1",
            "--redis", dc1.url(),
            "--peer", f"dc2={dc2.url()}",
            "--metrics-listen", f"127.0.0.1:{metrics_port}",
            "--batch-size", "20",
            "--concurrency", "1",
            "--max-keys-per-sec", "80",
            "--scan-interval", "0.5",
        ])
        wait_http(f"http://127.0.0.1:{metrics_port}/readyz")

        deadline = time.time() + 15
        while time.time() < deadline and c2.execute("DBSIZE") < nkeys:
            time.sleep(0.05)
        elapsed = time.perf_counter() - t0
        assert c2.execute("DBSIZE") == nkeys

        _, mtext = http_get(f"http://127.0.0.1:{metrics_port}/metrics")
        print(f"  synced {nkeys} keys at max 80 keys/s in {elapsed:.2f}s")
        assert elapsed >= 0.70, f"expected throttling >= 0.70s, got {elapsed:.2f}s"
        assert 'crdt_syncer_rate_limited_total{peer="dc2",kind="keys"}' in mtext, mtext

        proc.terminate()
        assert proc.wait(timeout=10) == 0
        proc = None
        c1.close()
        c2.close()
        print("PASS: Ops Test 2 (per-peer token-bucket rate limiting + Prometheus metrics)")
    finally:
        if proc and proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5)
        dc1.stop()
        dc2.stop()


def test_otlp_trace_export(syncer_bin, valkey_bin, mod_path, workdir):
    print("\n--- Ops Test 3: OpenTelemetry OTLP/HTTP Trace Export ---")
    dc1 = ValkeyNode(valkey_bin, mod_path, workdir, "ot_dc1", "dc1")
    dc2 = ValkeyNode(valkey_bin, mod_path, workdir, "ot_dc2", "dc2")

    received = []

    class OtlpHandler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(n)
            received.append((self.path, len(body)))
            self.send_response(200)
            self.send_header("Content-Type", "application/x-protobuf")
            self.send_header("Content-Length", "0")
            self.end_headers()

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), OtlpHandler)
    otlp_port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    try:
        c1, c2 = dc1.client(), dc2.client()
        for i in range(20):
            c1.execute("CRDT.COUNTER.INCRBY", f"ot:{i}", 1)

        subprocess.run([
            syncer_bin,
            "--otlp-endpoint", f"http://127.0.0.1:{otlp_port}/v1/traces",
            "run",
            "--site", "dc1",
            "--redis", dc1.url(),
            "--peer", f"dc2={dc2.url()}",
            "--once", "1",
        ], check=True, env={**os.environ, "RUST_LOG": "gemini_crdt_syncer=info,warn"})

        assert c2.execute("DBSIZE") == 20
        assert len(received) >= 1 and sum(sz for _, sz in received) > 0, f"no OTLP spans received: {received}"
        print(f"  received {len(received)} OTLP/HTTP trace batch(es), total {sum(sz for _, sz in received)} bytes")
        c1.close()
        c2.close()
        print("PASS: Ops Test 3 (OpenTelemetry OTLP/HTTP trace export)")
    finally:
        srv.shutdown()
        srv.server_close()
        dc1.stop()
        dc2.stop()


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--syncer", required=True)
    p.add_argument("--module", required=True)
    p.add_argument("--test-otel", action="store_true")
    args = p.parse_args()

    valkey_bin = find_valkey_bin()
    with tempfile.TemporaryDirectory(prefix="crdt_ops_e2e_") as workdir:
        test_sighup_hot_reload_and_checkpoint_cli(args.syncer, valkey_bin, args.module, workdir)
        test_rate_limiting(args.syncer, valkey_bin, args.module, workdir)
        if args.test_otel:
            test_otlp_trace_export(args.syncer, valkey_bin, args.module, workdir)

    print("\nALL PHASE 3 OPS TESTS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
