#!/usr/bin/env python3
"""
Short soak & concurrency stress test for gemini-timeseries (Redis 7 & Valkey 9).
Drives concurrent TS.ADD / TS.MADD / TS.INCRBY / TS.RANGE / TS.MRANGE / TS.DEL /
TS.ALTER / UNLINK / COPY / BGSAVE / BGREWRITEAOF workloads across both per-worker
and shared keys with a unified simulated clock, records per-command outcomes and
memory trend, verifies exact LabelIndex & sample consistency, and verifies full
AOF rewrite (TS.LOADCHUNK) recovery across server restart.

Usage:
  SOAK_DURATION_SEC=10 python3 ci/timeseries_soak_test.py [./build/gemini_timeseries.so]
"""

import collections
import os
import random
import shutil
import socket
import sys
import tempfile
import threading
import time

from persistence import bgsave, rewrite_aof, wait_persistence
from soak_resp import read_bulk, resp_length, split_header
from soak_server import SoakServer


def find_free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class RespError(Exception):
    pass


class RespClient:
    def __init__(self, host, port):
        self.sock = socket.create_connection((host, port), timeout=15)
        self.buf = bytearray()

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def _read_line(self):
        while True:
            idx = self.buf.find(b"\r\n")
            if idx != -1:
                line = bytes(self.buf[:idx])
                del self.buf[: idx + 2]
                return line
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("EOF from Redis")
            self.buf.extend(chunk)

    def _read_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("EOF from Redis")
            self.buf.extend(chunk)
        data = bytes(self.buf[:n])
        del self.buf[:n]
        return data

    def _read_reply(self, in_array=False):
        line = self._read_line()
        prefix, payload = split_header(line)
        if prefix == b"+":
            return payload.decode("utf-8", errors="replace")
        if prefix == b"-":
            err = RespError(payload.decode("utf-8", errors="replace"))
            if in_array:
                return err
            raise err
        if prefix == b":":
            return int(payload)
        if prefix in (b"$", b"="):
            return read_bulk(prefix, payload, self._read_exact)
        if prefix == b"*":
            n = resp_length(prefix, payload)
            if n < 0:
                return None
            return [self._read_reply(in_array=True) for _ in range(n)]
        raise RuntimeError(f"Unsupported RESP prefix: {prefix!r}")

    def cmd(self, *args):
        out = bytearray(f"*{len(args)}\r\n".encode())
        for a in args:
            b = a if isinstance(a, bytes) else str(a).encode("utf-8")
            out.extend(f"${len(b)}\r\n".encode())
            out.extend(b)
            out.extend(b"\r\n")
        self.sock.sendall(out)
        return self._read_reply()


def parse_info_kv(text):
    res = {}
    for line in text.splitlines():
        if not line or line.startswith("#") or ":" not in line:
            continue
        k, v = line.split(":", 1)
        res[k.strip().lower()] = v.strip()
    return res


def ts_info_dict(raw):
    return {raw[i]: raw[i + 1] for i in range(0, len(raw), 2)}


def snapshot_db_state(client):
    keys = sorted(client.cmd("KEYS", "*"))
    snapshot = {}
    by_label = collections.defaultdict(set)
    for k in keys:
        info = ts_info_dict(client.cmd("TS.INFO", k))
        labels = sorted((pair[0], pair[1]) for pair in info["labels"])
        samples = [(s[0], float(s[1])) for s in client.cmd("TS.RANGE", k, "-", "+")]
        assert info["totalSamples"] == len(samples), f"Visible sample count mismatch on {k}"
        snapshot[k] = (labels, samples, info["chunkCount"])
        for lk, lv in labels:
            by_label[(lk, lv)].add(k)
    return snapshot, by_label


def verify_label_index(client, by_label, context):
    # Include labels which lost their last posting during ALTER or UNLINK.
    expected_labels = {("worker", value) for value in ("shared", "0", "1", "2", "3")}
    expected_labels.update(("grp", f"g{i}") for i in range(4))
    for lk, lv in sorted(expected_labels.union(by_label)):
        expected_keys = by_label.get((lk, lv), set())
        actual = sorted(client.cmd("TS.QUERYINDEX", f"{lk}={lv}"))
        exp = sorted(expected_keys)
        assert actual == exp, f"[{context}] LabelIndex mismatch for {lk}={lv}: expected {exp}, got {actual}"


def main():
    so_path = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_timeseries.so")
    if not os.path.exists(so_path):
        print(f"ERROR: module not found: {so_path}", file=sys.stderr)
        return 1

    duration = float(os.environ.get("SOAK_DURATION_SEC", "10"))
    redis_bin = os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN", "valkey-server")
    port = find_free_port()
    workdir = tempfile.mkdtemp(prefix="gemini_ts_soak_")

    command = [
        redis_bin,
        "--port", str(port),
        "--dir", workdir,
        "--save", "",
        "--appendonly", "yes",
        "--aof-use-rdb-preamble", "no",
        "--loadmodule", so_path,
    ]
    server = None
    restarted = None

    try:
        server = SoakServer(command, port, workdir, RespClient, 10)

        # Shared monotonic simulated clock so all commands (including TS.INCRBY) use one timeline.
        clock_lock = threading.Lock()
        sim_clock = [100000]

        def next_ts(step_max=20):
            with clock_lock:
                sim_clock[0] += random.randint(1, step_max)
                return sim_clock[0]

        stop_evt = threading.Event()
        stats_lock = threading.Lock()
        ok_counts = collections.Counter()
        expected_rej_counts = collections.Counter()
        errors = []

        def record_ok(op):
            with stats_lock:
                ok_counts[op] += 1

        def record_rej(op):
            with stats_lock:
                expected_rej_counts[op] += 1

        def worker(wid):
            rng = random.Random(1000 + wid)
            c = None
            try:
                c = server.connect()
                while not stop_evt.is_set():
                    # Mix per-worker keys (70%) and shared keys contended by all workers (30%)
                    if rng.random() < 0.30:
                        k = f"soak:shared:{rng.randint(0, 7)}"
                        owner_lbl = "shared"
                    else:
                        k = f"soak:ts:{wid}:{rng.randint(0, 11)}"
                        owner_lbl = str(wid)
                    r = rng.randint(0, 99)
                    ts_now = next_ts()
                    op = ""
                    try:
                        if r < 32:
                            op = "TS.ADD"
                            c.cmd("TS.ADD", k, str(ts_now), f"{rng.uniform(-100, 100):.3f}",
                                  "RETENTION", "50000", "CHUNK_SIZE", "128", "ON_DUPLICATE", "last",
                                  "LABELS", "worker", owner_lbl, "grp", f"g{rng.randint(0, 3)}")
                            record_ok(op)
                        elif r < 46:
                            op = "TS.MADD"
                            k2 = f"soak:ts:{wid}:{rng.randint(0, 11)}"
                            ts2 = next_ts()
                            res = c.cmd("TS.MADD", k, str(ts_now), f"{rng.uniform(-50, 50):.3f}",
                                        k2, str(ts2), f"{rng.uniform(-50, 50):.3f}")
                            for elem in res:
                                if isinstance(elem, RespError):
                                    msg = str(elem)
                                    if any(ok in msg for ok in (
                                        "does not exist", "older than retention", "equal to or higher", "BLOCK"
                                    )):
                                        record_rej(op)
                                    else:
                                        with stats_lock:
                                            errors.append(f"w{wid} {op}: {msg}")
                                else:
                                    record_ok(op)
                        elif r < 58:
                            op = "TS.INCRBY"
                            c.cmd("TS.INCRBY", k, "1.5", "TIMESTAMP", str(ts_now),
                                  "RETENTION", "50000", "CHUNK_SIZE", "128",
                                  "LABELS", "worker", owner_lbl, "grp", f"g{rng.randint(0, 3)}")
                            record_ok(op)
                        elif r < 70:
                            op = "TS.RANGE"
                            c.cmd("TS.RANGE", k, "-", "+", "AGGREGATION", "avg", "500")
                            record_ok(op)
                        elif r < 80:
                            op = "TS.MRANGE"
                            c.cmd("TS.MRANGE", "-", "+", "AGGREGATION", "max", "1000",
                                  "FILTER", f"worker={owner_lbl}", "GROUPBY", "grp", "REDUCE", "avg")
                            record_ok(op)
                        elif r < 86:
                            op = "TS.ALTER"
                            c.cmd("TS.ALTER", k, "RETENTION", "50000",
                                  "LABELS", "worker", owner_lbl, "grp", f"g{rng.randint(0, 3)}")
                            record_ok(op)
                        elif r < 91:
                            op = "TS.DEL"
                            del_hi = max(0, ts_now - 10000)
                            c.cmd("TS.DEL", k, "0", str(del_hi))
                            record_ok(op)
                        elif r < 96:
                            op = "COPY"
                            dst = f"soak:copy:{wid}:{rng.randint(0, 3)}"
                            if c.cmd("COPY", k, dst, "REPLACE"):
                                record_ok(op)
                            else:
                                record_rej(op)
                        else:
                            op = "UNLINK"
                            if c.cmd("UNLINK", k):
                                record_ok(op)
                            else:
                                record_rej(op)
                    except RespError as e:
                        msg = str(e)
                        if any(ok in msg for ok in (
                            "does not exist", "older than retention", "equal to or higher", "BLOCK"
                        )):
                            record_rej(op)
                        else:
                            with stats_lock:
                                errors.append(f"w{wid} {op}: {msg}")
            except Exception as e:
                with stats_lock:
                    errors.append(f"w{wid} fatal: {e}")
            finally:
                if c is not None:
                    c.close()

        threads = [threading.Thread(target=worker, args=(i,)) for i in range(4)]
        for t in threads:
            t.start()

        mem_samples = []
        did_bgsave = False
        did_rewrite = False
        try:
            admin = server.client
            end_time = time.time() + duration
            while time.time() < end_time:
                time.sleep(0.4)
                minfo = parse_info_kv(admin.cmd("INFO", "memory"))
                if "used_memory" in minfo:
                    mem_samples.append(int(minfo["used_memory"]))
                elapsed = duration - (end_time - time.time())
                if not did_bgsave and elapsed >= duration * 0.25:
                    bgsave(admin, 15)
                    record_ok("BGSAVE")
                    did_bgsave = True
                if not did_rewrite and elapsed >= duration * 0.60:
                    rewrite_aof(admin, 15)
                    record_ok("BGREWRITEAOF")
                    did_rewrite = True
        finally:
            stop_evt.set()
            for t in threads:
                t.join()

        assert not errors, f"Soak errors: {errors[:5]}"
        wait_persistence(admin, "aof", 15)
        wait_persistence(admin, "rdb", 15)
        assert admin.cmd("PING") == "PONG"

        # Ensure every declared command executed successfully
        for required_op in ("TS.ADD", "TS.MADD", "TS.INCRBY", "TS.RANGE", "TS.MRANGE",
                            "TS.DEL", "TS.ALTER", "COPY", "UNLINK", "BGSAVE", "BGREWRITEAOF"):
            assert ok_counts[required_op] > 0, f"Operation {required_op} had 0 successes: {dict(ok_counts)}"

        # Verify bounded memory trend (steady-state peak should not blow up unboundedly)
        assert len(mem_samples) >= 2, mem_samples
        max_mem = max(mem_samples)
        assert max_mem < 256 * 1024 * 1024, f"Unexpected memory blowup: {max_mem} bytes"

        ts_info = parse_info_kv(admin.cmd("INFO", "GeminiTimeSeries"))
        assert ts_info.get("geminitimeseries_type") == "GmTSeries" or "GmTSeries" in str(ts_info), ts_info
        assert int(ts_info.get("geminitimeseries_rdb_saves", "0")) >= 1, ts_info
        assert int(ts_info.get("geminitimeseries_aof_rewrites", "0")) >= 1, ts_info

        # Verify exact LabelIndex consistency before restart
        pre_snapshot, pre_labels = snapshot_db_state(admin)
        verify_label_index(admin, pre_labels, "pre-restart")

        # Trigger a final clean BGREWRITEAOF after writes stop, then restart and verify AOF replay!
        rewrite_aof(admin, 15)
        server.stop()

        restart_port = find_free_port()
        restart_cmd = [
            redis_bin,
            "--port", str(restart_port),
            "--dir", workdir,
            "--save", "",
            "--appendonly", "yes",
            "--aof-use-rdb-preamble", "no",
            "--loadmodule", so_path,
        ]
        restarted = SoakServer(restart_cmd, restart_port, workdir, RespClient, 15)
        post = restarted.client
        post_snapshot, post_labels = snapshot_db_state(post)
        verify_label_index(post, post_labels, "post-restart")

        assert set(post_snapshot.keys()) == set(pre_snapshot.keys()), (
            f"Key mismatch after AOF restart: pre={len(pre_snapshot)} post={len(post_snapshot)}"
        )
        for k, (pre_lbls, pre_samples, pre_chunks) in pre_snapshot.items():
            post_lbls, post_samples, post_chunks = post_snapshot[k]
            assert pre_chunks == post_chunks, f"Physical chunk count mismatch on {k}"
            assert post_lbls == pre_lbls, f"Label mismatch on {k}: {pre_lbls} vs {post_lbls}"
            assert len(post_samples) == len(pre_samples), f"Sample count mismatch on {k}"
            for (t1, v1), (t2, v2) in zip(pre_samples, post_samples):
                assert t1 == t2 and abs(v1 - v2) <= 1e-9, f"Sample mismatch on {k}: {(t1, v1)} vs {(t2, v2)}"
        restarted.stop()

        print(
            f"PASS: gemini-timeseries soak ({duration:.0f}s, 4 workers, "
            f"ok={sum(ok_counts.values())}, expected_rej={sum(expected_rej_counts.values())}, "
            f"keys={len(pre_snapshot)}, peak_mem={max_mem // 1024}KiB, 0 unexpected errors)"
        )
        return 0
    finally:
        if restarted is not None and restarted.client is not None:
            restarted.abort()
        if server is not None and server.client is not None:
            server.abort()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
