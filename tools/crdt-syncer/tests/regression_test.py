#!/usr/bin/env python3
"""Syncer failure-path tests. Run with a full build and optional local brokers."""
import argparse
import contextlib
import http.server
import pathlib
import random
import signal
import struct
import subprocess
import tempfile
import threading
import time
import uuid

from e2e_test import ValkeyNode, find_valkey_bin, free_port, http_get, wait_http


def eventually(predicate, timeout=8):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if predicate():
            return
        time.sleep(0.04)
    raise AssertionError(f"condition not met within {timeout}s: {predicate}")


@contextlib.contextmanager
def service(cmd):
    proc = subprocess.Popen(cmd)
    try:
        yield proc
    finally:
        if proc.poll() is None:
            proc.terminate()
        try:
            proc.wait(timeout=12)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise
        assert proc.returncode == 0, cmd


@contextlib.contextmanager
def sites(args):
    with contextlib.ExitStack() as stack:
        root = stack.enter_context(tempfile.TemporaryDirectory())
        nodes = []
        for site in ("a", "b"):
            node = ValkeyNode(find_valkey_bin(), args.module, root, site,
                              ["--GeminiCRDT.site-id", site])
            stack.callback(node.stop)
            client = node.client()
            stack.callback(client.close)
            nodes.append((node.url(), client.execute))
        yield nodes[0], nodes[1], pathlib.Path(root)


def sender(args, local, peer, *extra):
    return [args.syncer, "run", "--site", "a", "--redis", local, "--peer", "b=" + peer, *extra]


def once(args, local, peer, *extra, failure=None, passes=1):
    cmd = sender(args, local, peer, "--once", str(passes), *extra)
    res = subprocess.run(cmd, timeout=30, capture_output=True, text=True)
    logs = res.stdout + res.stderr
    if failure is None:
        assert res.returncode == 0, logs
    else:
        assert res.returncode != 0 and failure in logs, logs


def scan_and_exit_codes(args):
    with sites(args) as ((a, src), (b, dst), _):
        for i in range(200):
            src("CRDT.COUNTER.INCRBY", f"k:{i}", i + 1)
        once(args, a, b, "--queue-capacity", "64", "--scan-count", "500",
             "--concurrency", "1", "--batch-size", "8")
        assert dst("DBSIZE") == 200
        dst("FLUSHDB")
        with service(sender(args, a, b, "--queue-capacity", "64", "--scan-count", "500",
                            "--scan-interval", "120", "--concurrency", "1")):
            eventually(lambda: dst("DBSIZE") == 200)
        once(args, a, f"redis://127.0.0.1:{free_port()}", failure="failed keys")
        once(args, a, b, "--max-keys-per-sec", "1", "--once-timeout-secs", "1",
             "--queue-capacity", "64", "--concurrency", "1", failure="timed out")
    print("PASS: SCAN backpressure, failed push and finite-run timeout")


def reload(args):
    with sites(args) as ((a, src), (b, dst), root):
        path = root / "syncer.toml"
        port = free_port()
        url = f"http://127.0.0.1:{port}"
        flags = ["--config", str(path), "--metrics-listen", f"127.0.0.1:{port}"]
        initial = "scan_interval = 0.1\n"

        def reload_as(proc, content, expected):
            path.write_text(content)
            proc.send_signal(signal.SIGHUP)
            line = 'crdt_syncer_config_reloads_total{result="' + expected + '"} 1'
            eventually(lambda: line in http_get(url + "/metrics")[1])

        path.write_text(initial)
        src("CRDT.COUNTER.INCRBY", "before", 1)
        with service(sender(args, a, b, *flags)) as proc:
            wait_http(url + "/readyz")
            eventually(lambda: dst("EXISTS", "before"))
            reload_as(proc, initial, "ok")
            src("CRDT.COUNTER.INCRBY", "after", 1)
            eventually(lambda: dst("EXISTS", "after"))

        path.write_text(initial + f'peers = ["b={b}"]\n')
        with service([args.syncer, "run", "--site", "a", "--redis", a, *flags]) as proc:
            wait_http(url + "/readyz")
            reload_as(proc, initial + f'peers = ["b={b}", "bad=kafka://"]\nmax_keys_per_sec = 1\n',
                      "error")
            for i in range(12):
                src("CRDT.COUNTER.INCRBY", f"new:{i}", 1)
            eventually(lambda: dst("DBSIZE") == 14, 3)
            reload_as(proc, initial, "ok")
            src("CRDT.COUNTER.INCRBY", "kept", 1)
            eventually(lambda: dst("EXISTS", "kept"))
    print("PASS: CLI peer retained, failed reload leaves original rate intact")


def http_sizes(args):
    with sites(args) as ((a, src), (b, dst), _):
        port, health = free_port(), free_port()
        rng = random.Random(129)
        for i in range(96):
            src("CRDT.MAP.SET", f"doc{i}", "data", rng.randbytes(24576))
        with service([args.syncer, "serve", "--redis", b, "--listen", f"127.0.0.1:{port}",
                      "--metrics-listen", f"127.0.0.1:{health}"]):
            wait_http(f"http://127.0.0.1:{health}/readyz")
            once(args, a, f"http://127.0.0.1:{port}")
            assert dst("DBSIZE") == 96
            src("CRDT.MAP.SET", "large", "data", rng.randbytes(3 * 1024 * 1024))
            once(args, a, f"http://127.0.0.1:{port}")
            assert dst("CRDT.CONTEXT", "large") == src("CRDT.CONTEXT", "large")

    with sites(args) as ((a, src), _, root):
        for key in ("good", "bad"):
            src("CRDT.COUNTER.INCRBY", key, 1)
        ctx = src("CRDT.CONTEXT", "good")
        seen = []
        retry = False

        class LimitedReceiver(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                body = self.rfile.read(int(self.headers["Content-Length"]))
                count, size = struct.unpack_from("<II", body)
                key = body[8:8+size]
                seen.append((count, key))
                if retry and len(seen) == 1:
                    self.send_error(503)
                elif count > 1 or key == b"bad":
                    self.send_error(413)
                else:
                    self.send_response(200)
                    self.end_headers()
                    self.wfile.write(struct.pack("<IBI", 1, 0, len(ctx)) + ctx)

        with http.server.ThreadingHTTPServer(("127.0.0.1", 0), LimitedReceiver) as server:
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                cp = str(root / "limited.redb")
                once(args, a, f"http://127.0.0.1:{server.server_port}", "--compress", "false",
                     "--checkpoint-path", cp, failure="1 failed keys")
                assert seen[0][0] == 2 and sorted(seen[1:]) == [(1, b"bad"), (1, b"good")], seen
                result = subprocess.check_output([args.syncer, "checkpoint", "inspect", "--path", cp],
                                                 text=True)
                assert "[b] good " in result and "[b] bad " not in result, result
                src("DEL", "bad")
                seen.clear()
                retry = True
                once(args, a, f"http://127.0.0.1:{server.server_port}", "--compress", "false",
                     passes=2)
                assert seen == [(1, b"good"), (1, b"good")], seen
            finally:
                server.shutdown()
                thread.join()
    print("PASS: large HTTP frames, 413 bisection and per-key failures")


def wait_nats_subscription(args, url, dst):
    # Core has no replay. Use a separate source to avoid seeding the keys under test.
    with sites(args) as ((probe, write), _, _):
        write("CRDT.COUNTER.INCRBY", "probe", 1)

        def subscribed():
            once(args, probe, url)
            return dst("EXISTS", "probe")

        eventually(subscribed)


def broadcast_after_direct(args):
    with sites(args) as ((a, src), (b, dst), root):
        cp = ["--checkpoint-path", str(root / "reuse.redb")]
        src("CRDT.COUNTER.INCRBY", "counter", 3)
        once(args, a, b, *cp)
        assert dst("CRDT.COUNTER.GET", "counter") == 3
        dst("DEL", "counter")
        src("CRDT.COUNTER.INCRBY", "counter", 4)
        url = f"nats://{args.nats}/switch.{uuid.uuid4().hex}"
        with service([args.syncer, "serve", "--redis", b, "--mq-listen", url]):
            wait_nats_subscription(args, url, dst)
            once(args, a, url, *cp)
            eventually(lambda: dst("CRDT.COUNTER.GET", "counter") == 7)
    print("PASS: direct checkpoint cannot supply a base for broadcast")


def kafka_quarantine(args):
    with sites(args) as ((a, src), (b, dst), root):
        topic = f"regression.{uuid.uuid4().hex}"
        url = f"kafka://{args.kafka}/{topic}"
        cp = str(root / "offset.redb")
        dst("SET", "conflict", "keep")
        src("CRDT.COUNTER.INCRBY", "conflict", 7)
        once(args, a, url)
        src("DEL", "conflict")
        src("CRDT.COUNTER.INCRBY", "later", 5)
        once(args, a, url)
        receiver = [args.syncer, "serve", "--redis", b, "--checkpoint-path", cp, "--mq-listen"]
        with service(receiver + [url]):
            eventually(lambda: dst("CRDT.COUNTER.GET", "later") == 5, 15)
            assert dst("GET", "conflict") == b"keep"
        def positions():
            return subprocess.check_output([args.syncer, "checkpoint", "inspect", "--path", cp],
                                           text=True)

        assert f"seeds:{args.kafka}:{topic}:0 = 2" in positions()
        # Replaying .dlq before resolving the conflict must hold offset (no .dlq.dlq recursion).
        metrics = f"127.0.0.1:{free_port()}"
        with service(receiver + [url + ".dlq", "--metrics-listen", metrics]):
            def saw_quarantine_err():
                try:
                    _, body = http_get(f"http://{metrics}/metrics")
                except Exception:
                    return False
                return ('backend="kafka"' in body and 'outcome="quarantine_error"' in body
                        and 'outcome="quarantined"' not in body)
            eventually(saw_quarantine_err, 15)
        assert f"seeds:{args.kafka}:{topic}.dlq:0 = 1" not in positions()
        dst("DEL", "conflict")
        with service(receiver + [url + ".dlq"]):
            eventually(lambda: dst("CRDT.COUNTER.GET", "conflict") == 7, 15)
        # A new source ID must not reuse the first subscription's persisted offset.
        dst("DEL", "later")
        with service(receiver + [url + "?source=second"]):
            eventually(lambda: dst("CRDT.COUNTER.GET", "later") == 5, 15)
        assert f"id:second:{topic}:0 = 2" in positions()
    print("PASS: Kafka quarantine, replay and independent subscription positions")


def readyz_survives_stale_pool(args):
    with sites(args) as ((a, src), _, _):
        listen_port, health_port = free_port(), free_port()
        url = f"http://127.0.0.1:{health_port}/readyz"
        with service([args.syncer, "serve", "--redis", a,
                      "--listen", f"127.0.0.1:{listen_port}",
                      "--metrics-listen", f"127.0.0.1:{health_port}"]):
            wait_http(url)
            # Server closes all other normal client sockets (stale idle pool entries).
            killed = src("CLIENT", "KILL", "TYPE", "normal", "SKIPME", "yes")
            assert killed >= 1, killed
            # Immediate /readyz must recover transparently on a fresh socket (HTTP 200, not 503).
            status, body = http_get(url)
            assert status == 200 and body.strip() == "ready", (status, body)
    print("PASS: /readyz transparently recovers from stale pooled Valkey sockets")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--syncer", required=True)
    parser.add_argument("--module", required=True)
    parser.add_argument("--nats", help="NATS host:port")
    parser.add_argument("--kafka", help="Kafka host:port")
    options = parser.parse_args()
    scan_and_exit_codes(options)
    readyz_survives_stale_pool(options)
    reload(options)
    http_sizes(options)
    if options.nats:
        broadcast_after_direct(options)
    if options.kafka:
        kafka_quarantine(options)
