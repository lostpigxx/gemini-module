#!/usr/bin/env python3
"""Failure isolation and route-change tests for a full build. Use disposable brokers."""

import argparse
import contextlib
import random
import socket
import struct
import subprocess
import time
import uuid

from e2e_test import ValkeyNode, find_valkey_bin, free_port, http_get
from regression_test import eventually, once, sender, service, sites, wait_nats_subscription


def inspect(args, path):
    return subprocess.check_output(
        [args.syncer, "checkpoint", "inspect", "--path", str(path)], text=True, timeout=10
    )


def independent_scans(args):
    with sites(args) as ((a, src), (b, dst), _), socket.socket() as stalled:
        # Hold the first handshake open long enough to saturate its bounded
        # queue, independently of connection-refused/backoff timing.
        stalled.bind(("127.0.0.1", 0))
        stalled.listen()
        stuck = f"nats://127.0.0.1:{stalled.getsockname()[1]}/stalled"
        for i in range(200):
            src("CRDT.COUNTER.INCRBY", f"key:{i}", 1)
        flags = ["--concurrency", "1", "--batch-size", "8", "--queue-capacity", "64"]
        for first, second, count in [(stuck, b, 500), (b, stuck, 20)]:
            dst("FLUSHDB")
            once(args, a, first, "--peer", "c=" + second, *flags, "--scan-count", str(count),
                 "--once-timeout-secs", "3", failure="timed out")
            assert dst("DBSIZE") == 200

        dst("FLUSHDB")
        # Refuse new connections. The healthy target must also make progress
        # on a *later* sweep with events disabled.
        stalled.close()
        with service(sender(args, a, stuck, "--peer", "c=" + b, *flags,
                            "--scan-count", "20", "--scan-interval", "0.1")):
            eventually(lambda: dst("DBSIZE") == 200)
            src("CRDT.COUNTER.INCRBY", "next", 5)
            eventually(lambda: dst("CRDT.COUNTER.GET", "next") == 5)
    print("PASS: blocked peer cannot stall another peer's pages or later scans")


def destination_change(args, backend):
    with sites(args) as ((a, src), (b, dst), root), contextlib.ExitStack() as stack:
        if backend == "direct":
            other = stack.enter_context(sites(args))
            old, new = other[1][0], b
        else:
            broker = getattr(args, backend)
            prefix = f"{backend}://{broker}/switch.{uuid.uuid4().hex}"
            old, new = prefix + ".old", prefix + ".new"
        cp = ["--checkpoint-path", str(root / "sender.redb"), "--refresh-interval", "600"]
        for i in range(3):
            src("CRDT.COUNTER.INCRBY", f"retained:{i}", i + 1)
        once(args, a, old, *cp)
        if backend != "direct":
            stack.enter_context(service([args.syncer, "serve", "--redis", b, "--mq-listen", new]))
            if backend == "nats":
                wait_nats_subscription(args, new, dst)
        src("CRDT.COUNTER.INCRBY", "new", 4)
        once(args, a, new, *cp)
        eventually(lambda: dst("CRDT.COUNTER.GET", "new") == 4, 15)
        eventually(lambda: all(dst("CRDT.COUNTER.GET", f"retained:{i}") == i + 1
                               for i in range(3)), 15)
    print(f"PASS: {backend} replacement under the same peer name gets all four keys")


def cold_nats_limit(args):
    # Delay the server's INFO deliberately. A client using the initial 1 MiB
    # placeholder will queue an oversized PUB before it learns the real limit.
    with sites(args) as ((a, src), _, root), socket.socket() as server:
        server.bind(("127.0.0.1", 0))
        server.listen()
        server.settimeout(8)
        url = f"nats://127.0.0.1:{server.getsockname()[1]}/limit"
        rng = random.Random(129)
        for i in range(4):
            src("CRDT.MAP.SET", f"doc{i}", "field", rng.randbytes(24000))
        for oversized in (False, True):
            if oversized:
                src("CRDT.MAP.SET", "too-big", "field", rng.randbytes(70000))
            cp = root / f"limit-{oversized}.redb"
            cmd = sender(args, a, url, "--once", "1", "--once-timeout-secs", "8",
                         "--compress", "false", "--checkpoint-path", str(cp))
            counts = []
            with subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                  text=True) as proc:
                try:
                    conn, _ = server.accept()
                    with conn, conn.makefile("rb") as stream:
                        conn.settimeout(8)
                        time.sleep(0.15)
                        conn.sendall(b'INFO {"server_id":"limit","max_payload":65536}\r\n')
                        while line := stream.readline():
                            if line.startswith(b"PING"):
                                conn.sendall(b"PONG\r\n")
                            elif line.startswith(b"PUB "):
                                size = int(line.split()[-1])
                                assert size <= 65536, size
                                payload = stream.read(size)
                                assert stream.read(2) == b"\r\n"
                                assert payload[:6] == b"GMQE\x01\x00"
                                origin_len, = struct.unpack_from("<H", payload, 6)
                                count, = struct.unpack_from("<I", payload, 16 + origin_len)
                                counts.append(count)
                    out, err = proc.communicate(timeout=10)
                finally:
                    if proc.poll() is None:
                        proc.kill()
            assert sum(counts) == 4 and len(counts) >= 2, counts
            assert (proc.returncode != 0) == oversized, out + err
            if oversized:
                assert "1 failed keys" in out + err, out + err
            report = inspect(args, cp)
            assert "total_entries:   4" in report and "too-big" not in report, report
    print("PASS: delayed NATS INFO, frame splitting and oversized-key failure")


def grow_topic(broker, topic):
    """CreatePartitions v0 on the single CI broker, automatic replica placement."""
    def string(data):
        return struct.pack(">h", len(data)) + data

    host, port = broker.rsplit(":", 1)
    req = struct.pack(">hhi", 37, 0, 129) + string(b"syncer-regression")
    req += struct.pack(">i", 1) + string(topic.encode()) + struct.pack(">iii?", 2, -1, 5000, False)
    with socket.create_connection((host, int(port)), timeout=10) as conn:
        conn.sendall(struct.pack(">i", len(req)) + req)
        with conn.makefile("rb") as stream:
            size, = struct.unpack(">i", stream.read(4))
            reply = stream.read(size)
    correlation, _, count, length = struct.unpack_from(">iiih", reply)
    assert correlation == 129 and count == 1 and reply[14:14+length] == topic.encode()
    error, = struct.unpack_from(">h", reply, 14 + length)
    assert error == 0, reply


def live_partition_growth(args):
    with sites(args) as ((a, src), (b, dst), root):
        topic = "growth." + uuid.uuid4().hex
        url = f"kafka://{args.kafka}/{topic}"
        cp = root / "consumer.redb"
        metrics = f"127.0.0.1:{free_port()}"

        def new_reader_started():
            _, body = http_get(f"http://{metrics}/metrics")
            return any(line.startswith("crdt_syncer_mq_consumer_offset{")
                       and f'topic="{topic}"' in line and 'partition="1"' in line
                       for line in body.splitlines())

        src("CRDT.COUNTER.INCRBY", "initial", 1)
        once(args, a, url)
        with service([args.syncer, "serve", "--redis", b, "--mq-listen", url,
                      "--checkpoint-path", str(cp), "--metrics-listen", metrics]):
            eventually(lambda: dst("EXISTS", "initial"), 15)
            grow_topic(args.kafka, topic)
            # Wait for metadata propagation and prove discovery while idle.
            eventually(new_reader_started, 15)
            src("DEL", "initial")
            for i in range(12):
                src("CRDT.COUNTER.INCRBY", f"growth:{i}", 1)
            # Use a new producer and one record per key so it uses both partitions.
            once(args, a, url, "--batch-size", "1", "--concurrency", "1")
            eventually(lambda: dst("DBSIZE") == 13, 15)
        report = inspect(args, cp)
        positions = [int(line.split(" = ")[1]) for line in report.splitlines()
                     if f":{topic}:" in line]
        assert len(positions) == 2 and min(positions) > 0 and sum(positions) == 13, report
    print("PASS: live Kafka partition expansion, both offsets persisted without restart")


def writer_limit(args):
    with sites(args) as ((a, src), (b, dst), root), contextlib.ExitStack() as stack:
        # Seed the destination with its local writer and 1,023 synthetic sites.
        # Preserve the encoded length of the site ID in each valid GMCD delta.
        node = ValkeyNode(find_valkey_bin(), args.module, str(root), "seed",
                          ["--GeminiCRDT.site-id", "siteseed"])
        stack.callback(node.stop)
        client = node.client()
        stack.callback(client.close)
        client.execute("CRDT.COUNTER.INCRBY", "full", 1)
        delta = client.execute("CRDT.DELTA", "full")
        assert delta.count(b"siteseed") == 1
        dst("CRDT.COUNTER.INCRBY", "full", 1)
        for i in range(1023):
            dst("CRDT.MERGE", "full", delta.replace(b"siteseed", f"site{i:04d}".encode()))
        assert dst("CRDT.COUNTER.GET", "full") == 1024

        url = f"kafka://{args.kafka}/capacity.{uuid.uuid4().hex}"
        src("CRDT.COUNTER.INCRBY", "full", 3)
        once(args, a, url)
        src("DEL", "full")
        src("CRDT.COUNTER.INCRBY", "later", 5)
        once(args, a, url)
        receiver = [args.syncer, "serve", "--redis", b, "--mq-listen"]
        with service(receiver + [url]):
            eventually(lambda: dst("CRDT.COUNTER.GET", "later") == 5, 15)
            assert dst("CRDT.COUNTER.GET", "full") == 1024
        dst("DEL", "full")
        with service(receiver + [url + ".dlq"]):
            eventually(lambda: dst("CRDT.COUNTER.GET", "full") == 3, 15)
    print("PASS: Kafka writer limit isolated, later key applied and original replayable")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--syncer", required=True)
    parser.add_argument("--module", required=True)
    parser.add_argument("--nats", required=True, help="disposable NATS host:port")
    parser.add_argument("--kafka", required=True, help="disposable single Kafka broker host:port")
    options = parser.parse_args()
    independent_scans(options)
    destination_change(options, "direct")
    cold_nats_limit(options)
    destination_change(options, "nats")
    destination_change(options, "kafka")
    live_partition_growth(options)
    writer_limit(options)
