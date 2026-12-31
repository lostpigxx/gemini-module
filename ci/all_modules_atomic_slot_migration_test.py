#!/usr/bin/env python3
"""
End-to-end Valkey 9.1 Atomic Slot Migration (CLUSTER MIGRATESLOTS) test with all 9 modules loaded.

Topology:
  - Node A (primary, AOF enabled; Search enforces aof-use-rdb-preamble yes): initially owns slots 8192-16383
  - Node B (primary, AOF enabled): initially owns slots 0-8191
  - Node B2 (replica of Node B, AOF enabled): verifies imported slot data replicates AND survives AOF reload
  - All 3 nodes use --GeminiBitmap.aof-chunk-bytes 4096 and --GeminiTimeSeries.aof-chunk-bytes 4096

Verifies all 9 modules plus every Valkey 9.1 ASM & persistence edge case:
  1. In-flight snapshot + live streaming window (PREVENT-PAUSE 1) + A->B cutover query stress.
  2. Exact DEBUG DIGEST-VALUE parity & strict RESP AOF chunk assertions (CRDT/Bitmap/TS Header+MetaAppend+Data).
  3. Replica B2 sync & incremental AOF reload parity.
  4. Source A cleanup & target B exact Search / SKIPINITIALSCAN / TimeSeries / FT.SUG* state.
  5. Post-migration stateful ops on B (RL.SETTLE, Q.ACK, CRDT, TS compaction, FT.SUG* mutations).
  6. B AOF reload + B->A round-trip + DROPINDEX/recreate SKIPINITIALSCAN + 3rd migration A->B within 120s
     (verifies job-scoped snapshots never reuse stale members and FT.DROPINDEX DD preserves [old,new,stream]).
  7. >4 KiB (4,097 B & 8,192 B) SKIPINITIALSCAN keys + fault-injected sync failure retry & not-ready error.
  8. Deterministic FORCE_SLOT_MOVED ON_TIMEOUT FAIL vs RETURN policy for FT.SEARCH, FT.AGGREGATE, FT.HYBRID.
  9. FT.SUGADD persistence boundaries (16 MiB payload & INCR overflow) + BGREWRITEAOF + offline cold-start AOF reload.
 10. Cancelled migration (verified post-arrival on B) leaves source intact & target completely clean.

Usage:
  python3 ci/all_modules_atomic_slot_migration_test.py <build_dir>
"""

import glob
import os
import shutil
import struct
import sys
import tempfile
import threading
import time

import redis

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "ci"))
from cluster_helpers import bus_port, cluster_ports  # noqa: E402
from cluster_servers import node_client, start_node, stop_node  # noqa: E402
from persistence import RedisPersistence, rewrite_aof  # noqa: E402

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


def pick_tag_in_range(prefix: str, lo: int, hi: int, exclude: set[int] | None = None) -> tuple[str, int]:
    excluded = exclude or set()
    for i in range(10000):
        tag = f"{{{prefix}{i}}}"
        sl = key_slot(tag)
        if lo <= sl <= hi and sl not in excluded:
            return tag, sl
    raise RuntimeError(f"Could not find tag in [{lo}, {hi}]")


def server_bin() -> str:
    return os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or "valkey-server"


def build_node_cmd(
    port: int, node_dir: str, mod_paths: list[str], extra: list[str] | None = None, *, cluster: bool = True
) -> list[str]:
    cmd = [
        server_bin(),
        "--bind", "127.0.0.1",
        "--port", str(port),
        "--dir", node_dir,
        "--dbfilename", f"dump_{port}.rdb",
        "--save", "",
        "--enable-debug-command", "yes",
        "--repl-diskless-sync-delay", "0",
        "--GeminiCRDT.site-id", "dc1",
        "--GeminiBitmap.aof-chunk-bytes", "4096",
        "--GeminiTimeSeries.aof-chunk-bytes", "4096",
    ]
    if cluster:
        cmd.extend([
            "--cluster-enabled", "yes",
            "--cluster-config-file", f"nodes_{port}.conf",
            "--cluster-node-timeout", "5000",
            "--cluster-port", str(bus_port(port)),
        ])
    for mp in mod_paths:
        cmd.extend(["--loadmodule", mp])
    if extra:
        cmd.extend(extra)
    return cmd


def cluster_nodes(client: redis.Redis) -> list[list[str]]:
    nodes_raw = client.execute_command("CLUSTER", "NODES")
    if isinstance(nodes_raw, bytes):
        nodes_raw = nodes_raw.decode()
    return [line.split() for line in nodes_raw.splitlines()]


def owner_in_view(nodes: list[list[str]], slot: int) -> str | None:
    for parts in nodes:
        for rng in parts[8:]:
            if rng.startswith("["):
                continue
            lo, _, hi = rng.partition("-")
            if int(lo) <= slot <= int(hi or lo):
                return parts[0]
    return None


def slot_owner(client: redis.Redis, slot: int) -> str | None:
    return owner_in_view(cluster_nodes(client), slot)


def wait_cluster_ready(clients: list[redis.Redis], expected_nodes: int, timeout: float = 20.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        ok = True
        for c in clients:
            info = c.execute_command("CLUSTER", "INFO")
            if isinstance(info, bytes):
                info = info.decode()
            nodes = cluster_nodes(c)
            if "cluster_state:ok" not in info or len(nodes) != expected_nodes:
                ok = False
                break
        if ok:
            return
        time.sleep(0.1)
    raise AssertionError("Cluster did not reach cluster_state:ok")


def replica_synced(primary: redis.Redis, replica: redis.Redis) -> bool:
    pinfo = primary.info("replication")
    rinfo = replica.info("replication")
    return (
        rinfo.get("master_link_status") == "up"
        and rinfo.get("master_replid") == pinfo.get("master_replid")
        and rinfo.get("slave_repl_offset", -1) >= pinfo.get("master_repl_offset", 0)
    )


def wait_replica_synced(primary: redis.Redis, replica: redis.Redis, timeout: float = 15.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if replica_synced(primary, replica):
            return
        time.sleep(0.05)
    raise AssertionError("Replica did not catch up with primary")


def wait_search_docs(
    client: redis.Redis, index: str, query: str, expected: int, timeout: float = 10.0, allow_pending: bool = False
) -> int:
    deadline = time.monotonic() + timeout
    last = -1
    last_err = ""
    while time.monotonic() < deadline:
        try:
            res = client.execute_command("FT.SEARCH", index, query, "LIMIT", "0", "0")
        except redis.ResponseError as exc:
            if allow_pending and "membership sync pending" in str(exc):
                last_err = str(exc)
                time.sleep(0.05)
                continue
            raise
        last = int(res[0])
        if last == expected:
            return last
        time.sleep(0.05)
    diag = ""
    try:
        role = client.execute_command("ROLE")
        dbg = debug_cluster_dict(client)
        diag = f" (last_err={last_err!r}, role={role[0] if role else None}, schema_epoch={dbg.get('schema_epoch')})"
    except Exception:
        pass
    raise AssertionError(f"FT.SEARCH {index} {query!r}: expected {expected}, got {last}{diag}")


def aggregate_count(client: redis.Redis, index: str, query: str) -> int:
    res = client.execute_command("FT.AGGREGATE", index, query, "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt")
    if not res or int(res[0]) == 0:
        return 0
    row = res[1]
    kv = dict(zip(row[0::2], row[1::2]))
    raw = kv.get(b"cnt", kv.get("cnt", 0))
    return int(raw.decode() if isinstance(raw, bytes) else raw)


def parse_resp_aof(node_dir: str) -> list[list[bytes]]:
    """Strictly parse all RESP array commands from incremental AOF files under node_dir."""
    cmds: list[list[bytes]] = []
    paths = sorted(glob.glob(os.path.join(node_dir, "appendonlydir", "*.incr.aof")))
    for path in paths:
        data = open(path, "rb").read()
        pos = 0
        n = len(data)
        while pos < n:
            if data[pos : pos + 1] == b"*":
                nl = data.index(b"\r\n", pos)
                argc = int(data[pos + 1 : nl])
                pos = nl + 2
                argv: list[bytes] = []
                for _ in range(argc):
                    assert data[pos : pos + 1] == b"$", f"Expected bulk string at {pos} in {path}"
                    nl2 = data.index(b"\r\n", pos)
                    blen = int(data[pos + 1 : nl2])
                    pos = nl2 + 2
                    arg = data[pos : pos + blen]
                    assert len(arg) == blen, f"Truncated bulk arg in {path}"
                    pos += blen
                    assert data[pos : pos + 2] == b"\r\n", f"Missing CRLF after bulk arg in {path}"
                    pos += 2
                    argv.append(arg)
                cmds.append(argv)
            elif data[pos : pos + 1] in (b"\r", b"\n"):
                pos += 1
            else:
                # Skip inline line if any (e.g., timestamp comments)
                nl = data.find(b"\r\n", pos)
                if nl == -1:
                    break
                pos = nl + 2
    return cmds


class CutoverQueries:
    """Require traffic from both endpoints in each phase of a held migration."""

    def __init__(self, ports, expected_total):
        self.expected_total = expected_total
        self.counts = {(port, mode): 0 for port in ports
                       for mode in ("search_hash", "search_json", "agg_hash", "agg_json")}
        self.stop = threading.Event()
        self.lock = threading.Lock()
        self.errors = []
        self.threads = []

    def worker(self, port, mode):
        index, query = ("idx_asm_hash", "@tag:{asm}") if mode.endswith("hash") else ("idx_asm_json", "@cat:{asm}")
        try:
            with node_client(host="127.0.0.1", port=port, protocol=2, socket_timeout=5) as cli:
                while not self.stop.is_set():
                    if mode.startswith("search"):
                        val = int(cli.execute_command("FT.SEARCH", index, query, "LIMIT", "0", "0")[0])
                    else:
                        val = aggregate_count(cli, index, query)
                    assert val == self.expected_total, f"got {val}, expected {self.expected_total}"
                    with self.lock:
                        self.counts[port, mode] += 1
                    self.stop.wait(0.002)
        except BaseException as exc:
            with self.lock:
                self.errors.append((port, mode, repr(exc)))
            self.stop.set()

    def start(self):
        for key in self.counts:
            thread = threading.Thread(target=self.worker, args=key, name=str(key), daemon=True)
            thread.start()
            self.threads.append(thread)

    def require_traffic(self, phase, timeout=5):
        # A request in flight at the boundary can supply the first reply only.
        with self.lock:
            before = self.counts.copy()
        deadline = time.monotonic() + timeout
        while True:
            with self.lock:
                assert not self.errors, f"{phase} query failures: {self.errors}"
                missing = [key for key, count in self.counts.items() if count < before[key] + 2]
            if not missing:
                return
            if self.stop.is_set() or time.monotonic() >= deadline:
                raise AssertionError(f"{phase} missing query traffic: {missing}")
            time.sleep(0.005)

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, tb):
        self.stop.set()
        deadline = time.monotonic() + 10
        for thread in self.threads:
            thread.join(timeout=max(0, deadline - time.monotonic()))
            assert not thread.is_alive(), f"Stuck query worker {thread.name}"
        if exc_type is None:
            assert not self.errors, f"Cutover query failures: {self.errors}"
            assert sum(self.counts.values()) >= 50, f"Too few cutover queries: {self.counts}"


def wait_for_snapshot(dst, slot, expected_keys):
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        if dst.execute_command("CLUSTER", "COUNTKEYSINSLOT", slot) == expected_keys:
            return
        time.sleep(0.05)
    raise AssertionError(f"Snapshot for slot {slot} did not arrive while source pause was prevented")


def wait_migration_complete(src: redis.Redis, dst: redis.Redis, slot: int, dst_id: str, expected_keys: int, timeout: float = 60.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if (
            slot_owner(dst, slot) == dst_id
            and slot_owner(src, slot) == dst_id
            and dst.execute_command("CLUSTER", "COUNTKEYSINSLOT", slot) == expected_keys
        ):
            return
        time.sleep(0.05)
    raise AssertionError(
        f"Migration of slot {slot} did not complete: "
        f"SRC={src.execute_command('CLUSTER', 'GETSLOTMIGRATIONS')} "
        f"DST={dst.execute_command('CLUSTER', 'GETSLOTMIGRATIONS')}"
    )


def populate_all_modules(ca: redis.Redis, cb: redis.Redis, b_tag: str) -> tuple[list[str], dict]:
    keys: list[str] = []
    meta: dict = {}

    # 1. gemini-bloom: BF, CF, CMS, TopK, T-Digest
    k_bf = f"{TAG}:bf"
    ca.execute_command("BF.RESERVE", k_bf, "0.001", "5000")
    ca.execute_command("BF.MADD", k_bf, *[f"bf-item-{i}" for i in range(600)])
    keys.append(k_bf)

    k_cf = f"{TAG}:cf"
    ca.execute_command("CF.RESERVE", k_cf, "2048")
    for i in range(200):
        ca.execute_command("CF.ADD", k_cf, f"cf-item-{i}")
    keys.append(k_cf)

    k_cms = f"{TAG}:cms"
    ca.execute_command("CMS.INITBYDIM", k_cms, "200", "5")
    ca.execute_command("CMS.INCRBY", k_cms, "alpha", "7", "beta", "13")
    keys.append(k_cms)

    k_topk = f"{TAG}:topk"
    ca.execute_command("TOPK.RESERVE", k_topk, "5", "50", "4", "0.9")
    ca.execute_command("TOPK.ADD", k_topk, "a", "a", "a", "b", "b", "c")
    keys.append(k_topk)

    k_td = f"{TAG}:td"
    ca.execute_command("TDIGEST.CREATE", k_td, "COMPRESSION", "100")
    ca.execute_command("TDIGEST.ADD", k_td, *[str(i * 1.5) for i in range(1, 200)])
    keys.append(k_td)

    # 2. gemini-json + 3. gemini-search (ON HASH and ON JSON across BOTH A and B slots!)
    ca.execute_command(
        "FT.CREATE", "idx_asm_hash", "ON", "HASH", "PREFIX", "2", f"{TAG}:hdoc:", f"{b_tag}:hdoc:",
        "SCHEMA", "title", "TEXT", "tag", "TAG", "score", "NUMERIC",
        "vec", "VECTOR", "FLAT", "6", "TYPE", "FLOAT32", "DIM", "4", "DISTANCE_METRIC", "COSINE",
    )
    ca.execute_command(
        "FT.CREATE", "idx_asm_json", "ON", "JSON", "PREFIX", "2", f"{TAG}:jdoc:", f"{b_tag}:jdoc:",
        "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG", "$.score", "AS", "score", "NUMERIC",
    )
    vec = struct.pack("<4f", 1.0, 0.5, 0.25, 0.0)
    meta["vec"] = vec
    for i in range(40):
        kh = f"{TAG}:hdoc:{i}"
        ca.hset(kh, mapping={"title": f"valkey atomic slot doc {i}", "tag": "asm", "score": str(100 + i), "vec": vec})
        keys.append(kh)
        kj = f"{TAG}:jdoc:{i}"
        ca.execute_command(
            "JSON.SET", kj, "$",
            f'{{"title":"valkey json slot doc {i}","cat":"asm","score":{200 + i},"items":[1,2,3]}}',
        )
        keys.append(kj)
    # 5 static docs on Node B's own slot so scatter-gather ALWAYS merges both A and B!
    for i in range(5):
        cb.hset(f"{b_tag}:hdoc:{i}", mapping={"title": f"node b doc {i}", "tag": "asm", "score": str(500 + i), "vec": vec})
        cb.execute_command(
            "JSON.SET", f"{b_tag}:jdoc:{i}", "$",
            f'{{"title":"node b json {i}","cat":"asm","score":{600 + i},"items":[9]}}',
        )

    # 3b. SKIPINITIALSCAN indexes (HASH and JSON) with pre-existing :old and post-create :new
    k_skiph_old = f"{TAG}:skiph:old"
    k_skiph_new = f"{TAG}:skiph:new"
    k_skipj_old = f"{TAG}:skipj:old"
    k_skipj_new = f"{TAG}:skipj:new"
    ca.hset(k_skiph_old, mapping={"title": "preexisting hash", "tag": "skip"})
    ca.execute_command("JSON.SET", k_skipj_old, "$", '{"title":"preexisting json","cat":"skip"}')
    ca.execute_command(
        "FT.CREATE", "idx_skip_hash", "ON", "HASH", "PREFIX", "1", f"{TAG}:skiph:", "SKIPINITIALSCAN",
        "SCHEMA", "title", "TEXT", "tag", "TAG",
    )
    ca.execute_command(
        "FT.CREATE", "idx_skip_json", "ON", "JSON", "PREFIX", "1", f"{TAG}:skipj:", "SKIPINITIALSCAN",
        "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
    )
    ca.hset(k_skiph_new, mapping={"title": "indexed hash", "tag": "skip"})
    ca.execute_command("JSON.SET", k_skipj_new, "$", '{"title":"indexed json","cat":"skip"}')
    keys.extend([k_skiph_old, k_skiph_new, k_skipj_old, k_skipj_new])
    meta.update({
        "skiph_old": k_skiph_old,
        "skiph_new": k_skiph_new,
        "skipj_old": k_skipj_old,
        "skipj_new": k_skipj_new,
    })

    # 3c. FT.SUG* autocomplete dictionary stored as real GmSugDict key in slot(TAG)
    k_sug = f"{TAG}:sug"
    ca.execute_command("FT.SUGADD", k_sug, "hello", "5", "PAYLOAD", "p_hello")
    ca.execute_command("FT.SUGADD", k_sug, "help", "3", "PAYLOAD", "p_help")
    meta["sug_key"] = k_sug
    keys.append(k_sug)

    # 4. gemini-bitmap (multi-chunk RB.LOADCHUNK with aof-chunk-bytes=4096)
    k_bm = f"{TAG}:bm"
    for hi in range(20):
        base = (hi << 32) | (hi * 100000)
        vals = [str(base + j * 3) for j in range(1500)]
        ca.execute_command("RB.ADD", k_bm, *vals)
    meta["bm_key"] = k_bm
    keys.append(k_bm)

    # 5. gemini-timeseries (source with >4 KiB labels to force Header + MetaAppend + Data chunks!)
    k_ts_src = f"{TAG}:ts:src"
    k_ts_dst = f"{TAG}:ts:dst"
    extra_labels: list[str] = []
    for li in range(120):
        extra_labels.extend([f"lbl_{li:03d}", f"val_{li:03d}_" + ("x" * 24)])
    ca.execute_command(
        "TS.CREATE", k_ts_src, "LABELS", "metric", "cpu", "host", "node1", "suite", "asm9", *extra_labels
    )
    ca.execute_command("TS.CREATE", k_ts_dst, "LABELS", "metric", "cpu_avg", "host", "node1", "suite", "asm9")
    ca.execute_command("TS.CREATERULE", k_ts_src, k_ts_dst, "AGGREGATION", "avg", "60000")
    for i in range(500):
        ca.execute_command("TS.ADD", k_ts_src, str(100000 + i * 1000), str(20.0 + (i % 17) * 0.5))
    meta["ts_src"] = k_ts_src
    meta["ts_dst"] = k_ts_dst
    keys.extend([k_ts_src, k_ts_dst])

    # 6. gemini-graph (multi-chunk G.LOADCHUNK > 64 KiB)
    k_g = f"{TAG}:graph"
    big_note = "g" * 600
    for i in range(180):
        ca.execute_command("G.NODE.SET", k_g, f"n{i}", "LABELS", "1", "Person", "STRING_PROPS", "1", "note", big_note)
        if i > 0:
            ca.execute_command("G.EDGE.ADD", k_g, f"n{i - 1}", f"n{i}", "KNOWS", "VALID_FROM", str(1000 + i))
    keys.append(k_g)

    # 7. gemini-ratelimit (composite rules + multi-chunk >64 KiB active leases)
    k_rl = f"{TAG}:rl"
    ca.execute_command(
        "RL.CREATE", k_rl,
        "RULE", "rpm", "GCRA", "LIMIT", "100000", "PERIOD", "60000", "BURST", "10000",
        "RULE", "tpm", "TOKEN_BUCKET", "CAPACITY", "10000000", "REFILL", "10000000", "PERIOD", "60000", "MAX_DEBT", "100000",
        "RULE", "conc", "CONCURRENCY", "LIMIT", "2000", "DEFAULT_TTL", "60000",
    )
    acq = ca.execute_command(
        "RL.ACQUIRE", k_rl, "LEASE", "lease-asm-1", "TTL", "60000",
        "COST", "rpm", "1", "tpm", "500", "conc", "1",
    )
    acq_map = dict(zip(acq[0::2], acq[1::2]))
    assert acq_map.get(b"allowed") == 1, f"RL.ACQUIRE failed: {acq}"
    pipe = ca.pipeline(transaction=False)
    for i in range(1000):
        lid = f"lease-bulk-{i:04d}-" + ("L" * 64)
        pipe.execute_command("RL.ACQUIRE", k_rl, "LEASE", lid, "TTL", "60000", "COST", "conc", "1")
    for res in pipe.execute():
        rmap = dict(zip(res[0::2], res[1::2]))
        assert rmap.get(b"allowed") == 1
    meta["rl_key"] = k_rl
    keys.append(k_rl)

    # 8. gemini-queue (multi-chunk payload + ready + delayed + active lease + DAG)
    k_q = f"{TAG}:queue"
    payload = "p" * 1024
    for i in range(90):
        ca.execute_command("Q.ENQUEUE", k_q, f"{payload}-{i}", "ID", f"bulk-{i}", "PRIORITY", str(i % 5))
    ca.execute_command("Q.ENQUEUE", k_q, "delayed-job", "ID", "job-delayed", "DELAY", "60000")
    ca.execute_command("Q.ENQUEUE", k_q, "parent-job", "ID", "job-parent", "PRIORITY", "100")
    ca.execute_command("Q.ENQUEUE", k_q, "child-job", "ID", "job-child", "DEPENDS_ON", "1", "job-parent")
    deq = ca.execute_command("Q.DEQUEUE", k_q, "COUNT", "1", "LEASE_TTL", "60000")
    assert deq and len(deq) == 1, f"Q.DEQUEUE failed: {deq}"
    job_entry = deq[0]
    if isinstance(job_entry, dict):
        d = {(k.decode() if isinstance(k, bytes) else k): (v.decode() if isinstance(v, bytes) else v) for k, v in job_entry.items()}
    else:
        d = {(job_entry[i].decode() if isinstance(job_entry[i], bytes) else job_entry[i]): (job_entry[i + 1].decode() if isinstance(job_entry[i + 1], bytes) else job_entry[i + 1]) for i in range(0, len(job_entry), 2)}
    meta["q_job_id"] = str(d["id"])
    meta["q_lease_id"] = str(d["lease_id"])
    meta["q_key"] = k_q
    keys.append(k_q)

    # 9. gemini-crdt (counter + multi-chunk OR-Set > 64 KiB)
    k_crdt_c = f"{TAG}:crdt:cnt"
    ca.execute_command("CRDT.COUNTER.INCRBY", k_crdt_c, "42")
    k_crdt_s = f"{TAG}:crdt:set"
    for start in range(0, 3000, 500):
        ca.execute_command("CRDT.SET.ADD", k_crdt_s, *[f"member-{j:05d}" for j in range(start, start + 500)])
    meta["crdt_set"] = k_crdt_s
    keys.extend([k_crdt_c, k_crdt_s])

    return keys, meta


def record_digests(c: redis.Redis, keys: list[str]) -> dict[str, bytes]:
    out = {}
    for k in keys:
        d = c.execute_command("DEBUG", "DIGEST-VALUE", k)
        out[k] = d[0] if isinstance(d, list) else d
    return out


def decode_sug_list(res) -> list[str]:
    return [x.decode() if isinstance(x, bytes) else str(x) for x in res]


def debug_cluster_dict(client: redis.Redis) -> dict:
    raw = client.execute_command("FT._DEBUG", "CLUSTER")
    out = {}
    for i in range(0, len(raw), 2):
        k = raw[i].decode() if isinstance(raw[i], bytes) else str(raw[i])
        out[k] = raw[i + 1]
    return out


def takeover_view(client: redis.Redis, slot: int, old_id: str) -> tuple:
    nodes = cluster_nodes(client)
    upstream = next((row[3] for row in nodes if row[0] == old_id and "slave" in row[2].split(",")), None)
    roles = {}
    for raw in debug_cluster_dict(client)["nodes"]:
        node = dict(zip(raw[::2], raw[1::2]))
        roles[node[b"node_id"].decode()] = node[b"role"].decode()
    return owner_in_view(nodes, slot), upstream, roles


def wait_ddl_takeover(clients: dict[str, redis.Redis], slot: int, old_id: str, new_id: str, deadline: float) -> None:
    # Queries skip slotless primaries, but DDL prepares on every primary in the coordinator's topology.
    roles = {node_id: "replica" if node_id == old_id else "master" for node_id in clients}
    while True:
        views = {node_id: takeover_view(c, slot, old_id) for node_id, c in clients.items()}
        synced = replica_synced(clients[new_id], clients[old_id])
        if synced and all(view == (new_id, new_id, roles) for view in views.values()):
            return
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise AssertionError(f"DDL takeover incomplete: synced={synced}, (owner, upstream, Search roles)={views}")
        time.sleep(min(0.05, remaining))


def verify_replica_aof(port, directory, mod_paths, aof_flags, keys, expected):
    # Only copy the AOF. No nodes.conf, replication link or standalone RDB may supply missing data.
    with tempfile.TemporaryDirectory(prefix="gemini_b2_replay_") as replay:
        shutil.copytree(os.path.join(directory, "appendonlydir"), os.path.join(replay, "appendonlydir"))
        assert parse_resp_aof(replay), "B2 incremental AOF is empty"
        cmd = build_node_cmd(port, replay, mod_paths, aof_flags, cluster=False)
        proc = start_node(cmd, port, replay)
        try:
            with node_client(host="127.0.0.1", port=port, protocol=2) as client:
                actual = record_digests(client, keys)
                for key in keys:
                    assert actual[key] == expected[key], f"B2 offline AOF digest mismatch for {key}"
        finally:
            stop_node(proc)


def verify_rewrite(port, directory):
    # Keep raw persistence replies on a dedicated decoded connection.
    with node_client(host="127.0.0.1", port=port, protocol=2, decode_responses=True, socket_timeout=30) as admin:
        rewrite_aof(RedisPersistence(admin), 30, rdb_dir=directory)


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
        aof_flags = ["--appendonly", "yes", "--aof-use-rdb-preamble", "no"]
        cmd_a = build_node_cmd(pa, dir_a, mod_paths, aof_flags)
        cmd_b = build_node_cmd(pb, dir_b, mod_paths, aof_flags)
        cmd_b2 = build_node_cmd(pb2, dir_b2, mod_paths, aof_flags)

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

        ver = ca.info("server").get("valkey_version", "")
        print(f"Server: Valkey {ver}, loaded {len(mod_paths)} modules on 3 nodes (A={pa}, B={pb}, B2={pb2})")
        assert ver.startswith("9."), f"Expected Valkey 9.x, got {ver}"

        # Form true multi-master cluster: A owns 8192-16383 (contains {asm9}=13362), B owns 0-8191, B2 replicates B
        slot = key_slot(TAG)
        assert 8192 <= slot <= 16383, f"Expected {TAG} slot in [8192,16383], got {slot}"
        b_tag, b_slot = pick_tag_in_range("bown", 0, 8191)
        abort_tag, abort_slot = pick_tag_in_range("abort", 8192, 16383, exclude={slot})

        ca.execute_command("CLUSTER", "MEET", "127.0.0.1", str(pb), str(bus_port(pb)))
        ca.execute_command("CLUSTER", "MEET", "127.0.0.1", str(pb2), str(bus_port(pb2)))
        ca.execute_command("CLUSTER", "ADDSLOTSRANGE", "8192", "16383")
        cb.execute_command("CLUSTER", "ADDSLOTSRANGE", "0", "8191")
        wait_cluster_ready([ca, cb, cb2], expected_nodes=3)

        a_id = ca.execute_command("CLUSTER", "MYID").decode()
        b_id = cb.execute_command("CLUSTER", "MYID").decode()
        cb2.execute_command("CLUSTER", "REPLICATE", b_id)
        wait_replica_synced(cb, cb2)

        # Populate all 9 modules in slot(TAG) + 5 static docs in b_slot on B
        keys, meta = populate_all_modules(ca, cb, b_tag)
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            idxs = {x.decode() if isinstance(x, bytes) else x for x in cb.execute_command("FT._LIST")}
            if {"idx_asm_hash", "idx_asm_json", "idx_skip_hash", "idx_skip_json"}.issubset(idxs):
                break
            time.sleep(0.1)
        else:
            raise AssertionError("Search index DDL did not replicate to node B")

        assert wait_search_docs(ca, "idx_asm_hash", "@tag:{asm}", 45) == 45
        assert wait_search_docs(ca, "idx_asm_json", "@cat:{asm}", 45) == 45
        assert aggregate_count(ca, "idx_asm_hash", "@tag:{asm}") == 45
        assert aggregate_count(ca, "idx_asm_json", "@cat:{asm}") == 45
        assert wait_search_docs(ca, "idx_skip_hash", "@tag:{skip}", 1) == 1
        assert wait_search_docs(ca, "idx_skip_json", "@cat:{skip}", 1) == 1
        assert ca.execute_command("FT.SUGLEN", meta["sug_key"]) == 2
        assert cb.execute_command("FT.SUGLEN", meta["sug_key"]) == 2
        ts_before = ca.execute_command("TS.MRANGE", "-", "+", "FILTER", "suite=asm9")
        assert len(ts_before) == 2, f"Expected 2 TS series before migration, got {len(ts_before)}"
        print(f"Populated {len(keys)} keys in slot {slot} on A (+10 docs in slot {b_slot} on B)")

        # Stage 1: Hold PREVENT-PAUSE 1 on A, verify snapshot arrival, zero Search double-counting,
        #          TimeSeries hidden on target B, live streaming writes, then hammer concurrent
        #          FT.SEARCH / FT.AGGREGATE across PREVENT-PAUSE 0 cutover!
        ca.execute_command("DEBUG", "SLOTMIGRATION", "PREVENT-PAUSE", "1")
        with CutoverQueries([pa, pb], 46) as forward:
            reply = ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b_id)
            assert reply in (b"OK", "OK"), f"Unexpected MIGRATESLOTS reply: {reply}"

            wait_for_snapshot(cb, slot, len(keys))

            # While B holds all importing keys BEFORE ownership cutover:
            # 1a. Zero Search/Aggregate double-counting on A and B
            for node_name, cli in (("A", ca), ("B", cb)):
                assert int(cli.execute_command("FT.SEARCH", "idx_asm_hash", "@tag:{asm}", "LIMIT", "0", "0")[0]) == 45, f"{node_name} hash search"
                assert int(cli.execute_command("FT.SEARCH", "idx_asm_json", "@cat:{asm}", "LIMIT", "0", "0")[0]) == 45, f"{node_name} json search"
                assert aggregate_count(cli, "idx_asm_hash", "@tag:{asm}") == 45, f"{node_name} hash agg"
                assert aggregate_count(cli, "idx_asm_json", "@cat:{asm}") == 45, f"{node_name} json agg"
                assert int(cli.execute_command("FT.SEARCH", "idx_skip_hash", "@tag:{skip}", "LIMIT", "0", "0")[0]) == 1
                assert int(cli.execute_command("FT.SEARCH", "idx_skip_json", "@cat:{skip}", "LIMIT", "0", "0")[0]) == 1

            # 1b. TimeSeries MUST NOT expose importing-slot series on target B before cutover!
            assert cb.execute_command("TS.QUERYINDEX", "suite=asm9") == [], "TS.QUERYINDEX leaked importing series on B"
            assert cb.execute_command("TS.MGET", "FILTER", "suite=asm9") == [], "TS.MGET leaked importing series on B"
            assert cb.execute_command("TS.MRANGE", "-", "+", "FILTER", "suite=asm9") == [], "TS.MRANGE leaked importing series on B"

            # 1c. Live streaming writes on A while streaming to B
            kh_live = f"{TAG}:hdoc:40"
            kj_live = f"{TAG}:jdoc:40"
            k_skiph_stream = f"{TAG}:skiph:stream"
            k_skipj_stream = f"{TAG}:skipj:stream"
            k_ts_live = f"{TAG}:ts:live"
            ca.hset(kh_live, mapping={"title": "valkey live stream hash", "tag": "asm", "score": "199", "vec": meta["vec"]})
            ca.execute_command("JSON.SET", kj_live, "$", '{"title":"valkey live stream json","cat":"asm","score":299,"items":[4]}')
            ca.hset(k_skiph_stream, mapping={"title": "streamed skip hash", "tag": "skip"})
            ca.execute_command("JSON.SET", k_skipj_stream, "$", '{"title":"streamed skip json","cat":"skip"}')
            ca.execute_command("FT.SUGADD", meta["sug_key"], "hero", "7", "PAYLOAD", "p_hero")
            ca.execute_command("TS.CREATE", k_ts_live, "LABELS", "suite", "asm9", "metric", "live")
            ca.execute_command("TS.ADD", k_ts_live, "1000", "42.0")
            ca.execute_command("TS.ALTER", k_ts_live, "LABELS", "suite", "asm9", "metric", "live_alt")
            # Rapidly update Queue 50 times during streaming to exercise deduplicated deferred tracking
            for qi in range(50):
                ca.execute_command("Q.ENQUEUE", meta["q_key"], f"stream-job-{qi}", "ID", f"stream-q-{qi}")

            keys.extend([kh_live, kj_live, k_skiph_stream, k_skipj_stream, k_ts_live])
            meta["skiph_stream"] = k_skiph_stream
            meta["skipj_stream"] = k_skipj_stream

            deadline = time.monotonic() + 15.0
            while time.monotonic() < deadline:
                if cb.execute_command("CLUSTER", "COUNTKEYSINSLOT", slot) == len(keys):
                    break
                time.sleep(0.05)
            else:
                raise AssertionError("Live streamed keys did not arrive on B during streaming phase")

            # Verify live writes visible on A, still zero double-counting, and TS STILL hidden on B!
            for node_name, cli in (("A", ca), ("B", cb)):
                assert int(cli.execute_command("FT.SEARCH", "idx_asm_hash", "@tag:{asm}", "LIMIT", "0", "0")[0]) == 46
                assert int(cli.execute_command("FT.SEARCH", "idx_asm_json", "@cat:{asm}", "LIMIT", "0", "0")[0]) == 46
                assert int(cli.execute_command("FT.SEARCH", "idx_skip_hash", "@tag:{skip}", "LIMIT", "0", "0")[0]) == 2
                assert int(cli.execute_command("FT.SEARCH", "idx_skip_json", "@cat:{skip}", "LIMIT", "0", "0")[0]) == 2
            assert len(ca.execute_command("TS.QUERYINDEX", "suite=asm9")) == 3
            assert cb.execute_command("TS.QUERYINDEX", "suite=asm9") == [], "TS.QUERYINDEX leaked live streamed series on B"
            assert cb.execute_command("TS.MGET", "FILTER", "suite=asm9") == [], "TS.MGET leaked live streamed series on B"
            assert cb.execute_command("TS.MRANGE", "-", "+", "FILTER", "suite=asm9") == [], "TS.MRANGE leaked live streamed series on B"

            digests_before = record_digests(ca, keys)

            # Start concurrent Search & Aggregate stress across A and B BEFORE releasing PREVENT-PAUSE!
            forward.start()
            forward.require_traffic("A->B streaming")
            ca.execute_command("DEBUG", "SLOTMIGRATION", "PREVENT-PAUSE", "0")
            wait_migration_complete(ca, cb, slot, b_id, len(keys))
            forward.require_traffic("A->B after cutover")
            time.sleep(0.3)
        print(
            f"PASS [1/13]: Streaming visibility + A->B cutover stress ({sum(forward.counts.values())} concurrent "
            f"Search/Aggregate queries, 0 over/under-counts, 0 errors; TS hidden before cutover)"
        )

        # Stage 2: Verify exact digests on B AND strict RESP AOF chunk assertions (CRDT, Bitmap, TimeSeries)
        digests_b = record_digests(cb, keys)
        for k in keys:
            assert digests_b[k] == digests_before[k], f"Digest mismatch on B for {k}: {digests_b[k]} != {digests_before[k]}"

        aof_cmds = parse_resp_aof(dir_b)
        crdt_chunks = [
            (int(cmd[2]), int(cmd[3]))
            for cmd in aof_cmds
            if len(cmd) >= 5 and cmd[0].upper() == b"CRDT.LOADCHUNK" and cmd[1].decode() == meta["crdt_set"]
        ]
        assert crdt_chunks, "No CRDT.LOADCHUNK found in target B AOF"
        crdt_total = crdt_chunks[0][1]
        assert crdt_total >= 2, f"Expected multi-chunk CRDT.LOADCHUNK (>=2), got total={crdt_total}"
        assert all(tot == crdt_total for _, tot in crdt_chunks), f"Inconsistent CRDT totals: {crdt_chunks}"
        assert [idx for idx, _ in crdt_chunks] == list(range(crdt_total)), (
            f"CRDT.LOADCHUNK index sequence mismatch (dup/missing?): {crdt_chunks}"
        )

        rb_chunks = [
            cmd for cmd in aof_cmds
            if len(cmd) >= 3 and cmd[0].upper() == b"RB.LOADCHUNK" and cmd[1].decode() == meta["bm_key"]
        ]
        assert len(rb_chunks) >= 2, f"Expected >=2 RB.LOADCHUNK chunks in target B AOF, got {len(rb_chunks)}"

        ts_kinds = []
        for cmd in aof_cmds:
            if len(cmd) >= 3 and cmd[0].upper() == b"TS.LOADCHUNK" and cmd[1].decode() == meta["ts_src"]:
                payload_b = cmd[2]
                assert len(payload_b) >= 6 and payload_b[:4] == b"GMTS", f"Invalid TS.LOADCHUNK magic: {payload_b[:8]!r}"
                ts_kinds.append(payload_b[5])
        assert {0, 1, 2}.issubset(set(ts_kinds)), (
            f"Expected TS.LOADCHUNK kinds Header(0), Data(1), AND MetaAppend(2) in target AOF, got {ts_kinds}"
        )
        print(
            f"PASS [2/13]: All {len(keys)} keys migrated to B with exact digests "
            f"(CRDT={crdt_total} exact chunks, RB={len(rb_chunks)} chunks, TS kinds={sorted(set(ts_kinds))})"
        )

        # Stage 3: Verify replication, isolated AOF recovery, then catch-up after rejoining.
        wait_replica_synced(cb, cb2)
        cb2.execute_command("READONLY")
        digests_b2 = record_digests(cb2, keys)
        for k in keys:
            assert digests_b2[k] == digests_before[k], f"Digest mismatch on replica B2 for {k}"

        cb2.close()
        clients.remove(cb2)
        stop_node(proc_b2)
        procs.remove(proc_b2)

        verify_replica_aof(pb2, dir_b2, mod_paths, aof_flags, keys, digests_before)
        proc_b2 = start_node(cmd_b2, pb2, dir_b2)
        procs.append(proc_b2)
        cb2 = node_client(host="127.0.0.1", port=pb2, protocol=2)
        clients.append(cb2)
        wait_cluster_ready([ca, cb, cb2], expected_nodes=3)
        wait_replica_synced(cb, cb2)
        cb2.execute_command("READONLY")
        digests_b2_rejoined = record_digests(cb2, keys)
        for k in keys:
            assert digests_b2_rejoined[k] == digests_before[k], f"Replica B2 rejoin mismatch for {k}"
        print("PASS [3/13]: B2 replicated, recovered from offline AOF and rejoined")

        # Stage 4: Source A cleaned up slot keys & secondary indexes; B has exact Search/SKIPINITIALSCAN/TS/SUG
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if ca.execute_command("CLUSTER", "COUNTKEYSINSLOT", slot) == 0:
                break
            time.sleep(0.05)
        assert ca.execute_command("CLUSTER", "COUNTKEYSINSLOT", slot) == 0
        for cli in (ca, cb):
            assert wait_search_docs(cli, "idx_asm_hash", "@tag:{asm}", 46) == 46
            assert wait_search_docs(cli, "idx_asm_json", "@cat:{asm}", 46) == 46
            assert aggregate_count(cli, "idx_asm_hash", "@tag:{asm}") == 46
            assert aggregate_count(cli, "idx_asm_json", "@cat:{asm}") == 46
            # SKIPINITIALSCAN: ONLY :new and :stream must match (NEVER :old!)
            assert wait_search_docs(cli, "idx_skip_hash", "@tag:{skip}", 2) == 2
            assert wait_search_docs(cli, "idx_skip_json", "@cat:{skip}", 2) == 2
            assert cli.execute_command("FT.SUGLEN", meta["sug_key"]) == 3
            sugs = decode_sug_list(cli.execute_command("FT.SUGGET", meta["sug_key"], "he", "WITHPAYLOADS"))
            assert sugs == ["hero", "p_hero", "hello", "p_hello", "help", "p_help"], f"Unexpected FT.SUGGET: {sugs}"
        assert len(ca.execute_command("TS.QUERYINDEX", "suite=asm9")) == 0
        assert len(ca.execute_command("TS.MRANGE", "-", "+", "FILTER", "suite=asm9")) == 0
        assert len(cb.execute_command("TS.QUERYINDEX", "suite=asm9")) == 3
        assert len(cb.execute_command("TS.MGET", "FILTER", "suite=asm9")) == 3
        assert len(cb.execute_command("TS.MRANGE", "-", "+", "FILTER", "suite=asm9")) == 3
        print("PASS [4/13]: Source A cleaned up; B has exact Search (46/46), SKIPINITIALSCAN (2/2), TS (3/3), FT.SUG* (3/3)")

        # Stage 5: Post-migration stateful operations on B (RL.SETTLE, Q.ACK, CRDT write, TS compaction, FT.SUG* mutations)
        settle = cb.execute_command("RL.SETTLE", meta["rl_key"], "lease-asm-1", "ACTUAL", "tpm", "300")
        settle_map = dict(zip(settle[0::2], settle[1::2])) if isinstance(settle, list) else settle
        assert settle_map.get(b"settled", settle_map.get("settled")) == 1, f"RL.SETTLE failed: {settle}"
        ack = cb.execute_command("Q.ACK", meta["q_key"], meta["q_job_id"], "LEASE", meta["q_lease_id"])
        ack_map = dict(zip(ack[0::2], ack[1::2])) if isinstance(ack, list) else ack
        assert ack_map.get(b"ok", ack_map.get("ok")) == 1 and ack_map.get(b"unblocked_ready", ack_map.get("unblocked_ready")) == 1, f"Q.ACK failed: {ack}"
        assert cb.execute_command("CRDT.SET.ADD", meta["crdt_set"], "post-asm-member") == 1
        pre_dst_pts = cb.execute_command("TS.RANGE", meta["ts_dst"], "-", "+")
        cb.execute_command("TS.ADD", meta["ts_src"], "700000", "99.0")
        cb.execute_command("TS.ADD", meta["ts_src"], "760000", "101.0")
        post_dst_pts = cb.execute_command("TS.RANGE", meta["ts_dst"], "-", "+")
        assert len(post_dst_pts) > len(pre_dst_pts), f"TS compaction rule failed: {len(pre_dst_pts)} -> {len(post_dst_pts)}"
        # Mutate FT.SUG* on B before B->A round-trip
        assert cb.execute_command("FT.SUGDEL", meta["sug_key"], "help") == 1
        assert cb.execute_command("FT.SUGADD", meta["sug_key"], "helium", "9", "PAYLOAD", "p_helium") == 3
        print("PASS [5/13]: Post-migration RL.SETTLE, Q.ACK, CRDT, TS compaction & FT.SUG* mutations succeeded on B")

        # Stage 6: Target B incremental AOF reload + B->A round-trip + DROPINDEX/recreate SKIPINITIALSCAN
        #          + 3rd migration A->B within 120s (verifies job-scoped snapshots never reuse stale members!)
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
        assert wait_search_docs(cb, "idx_asm_hash", "@tag:{asm}", 46) == 46
        assert wait_search_docs(cb, "idx_asm_json", "@cat:{asm}", 46) == 46
        assert wait_search_docs(cb, "idx_skip_hash", "@tag:{skip}", 2) == 2
        assert wait_search_docs(cb, "idx_skip_json", "@cat:{skip}", 2) == 2

        # Round-trip migrate slot B -> A with concurrent Search/Aggregate stress!
        with CutoverQueries([pa, pb], 46) as reverse:
            reverse.start()
            reverse.require_traffic("B->A before migration")
            cb.execute_command("DEBUG", "SLOTMIGRATION", "PREVENT-PAUSE", "1")
            reply_rt = cb.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", a_id)
            assert reply_rt in (b"OK", "OK"), f"Unexpected B->A MIGRATESLOTS reply: {reply_rt}"
            wait_for_snapshot(ca, slot, len(keys))
            reverse.require_traffic("B->A streaming")
            cb.execute_command("DEBUG", "SLOTMIGRATION", "PREVENT-PAUSE", "0")
            wait_migration_complete(cb, ca, slot, a_id, len(keys))
            reverse.require_traffic("B->A after cutover")
            time.sleep(0.3)

        # Verify FT.SUG* reflects B's mutations (NOT stale A pre-migration dict!)
        for cli in (ca, cb):
            assert cli.execute_command("FT.SUGLEN", meta["sug_key"]) == 3
            sugs_rt = decode_sug_list(cli.execute_command("FT.SUGGET", meta["sug_key"], "he", "WITHPAYLOADS"))
            assert sugs_rt == ["helium", "p_helium", "hero", "p_hero", "hello", "p_hello"], (
                f"Stale FT.SUGGET after B->A round-trip: {sugs_rt}"
            )
        assert wait_search_docs(ca, "idx_skip_hash", "@tag:{skip}", 2) == 2
        assert wait_search_docs(ca, "idx_skip_json", "@cat:{skip}", 2) == 2

        # Round 2 P0 regression: drop WITHOUT DD, recreate same names/prefixes with SKIPINITIALSCAN,
        # write :four, and perform a 3rd migration (A -> B) within 120s!
        ca.execute_command("FT.DROPINDEX", "idx_skip_hash")
        ca.execute_command("FT.DROPINDEX", "idx_skip_json")
        ca.execute_command(
            "FT.CREATE", "idx_skip_hash", "ON", "HASH", "PREFIX", "1", f"{TAG}:skiph:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_skip_json", "ON", "JSON", "PREFIX", "1", f"{TAG}:skipj:", "SKIPINITIALSCAN",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
        )
        k_skiph_four = f"{TAG}:skiph:four"
        k_skipj_four = f"{TAG}:skipj:four"
        ca.hset(k_skiph_four, mapping={"title": "fourth hash", "tag": "skip"})
        ca.execute_command("JSON.SET", k_skipj_four, "$", '{"title":"fourth json","cat":"skip"}')
        keys.extend([k_skiph_four, k_skipj_four])
        assert wait_search_docs(ca, "idx_skip_hash", "@tag:{skip}", 1) == 1
        assert wait_search_docs(ca, "idx_skip_json", "@cat:{skip}", 1) == 1

        # 3rd migration (A -> B within 120s of 1st A -> B!)
        reply_3rd = ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b_id)
        assert reply_3rd in (b"OK", "OK"), f"Unexpected 3rd A->B MIGRATESLOTS reply: {reply_3rd}"
        wait_migration_complete(ca, cb, slot, b_id, len(keys))
        assert wait_search_docs(cb, "idx_skip_hash", "@tag:{skip}", 1) == 1
        assert wait_search_docs(cb, "idx_skip_json", "@cat:{skip}", 1) == 1
        res_h4 = cb.execute_command("FT.SEARCH", "idx_skip_hash", "@tag:{skip}", "NOCONTENT")
        res_j4 = cb.execute_command("FT.SEARCH", "idx_skip_json", "@cat:{skip}", "NOCONTENT")
        assert res_h4[1].decode() == k_skiph_four, f"Stale HASH member reused on 3rd migration: {res_h4}"
        assert res_j4[1].decode() == k_skipj_four, f"Stale JSON member reused on 3rd migration: {res_j4}"

        cb.execute_command("FT.DROPINDEX", "idx_skip_hash", "DD")
        cb.execute_command("FT.DROPINDEX", "idx_skip_json", "DD")
        h_exists = [cb.exists(k) for k in (meta["skiph_old"], meta["skiph_new"], meta["skiph_stream"], k_skiph_four)]
        j_exists = [cb.exists(k) for k in (meta["skipj_old"], meta["skipj_new"], meta["skipj_stream"], k_skipj_four)]
        assert h_exists == [1, 1, 1, 0], f"3rd-migration HASH DD wrong EXISTS: {h_exists}"
        assert j_exists == [1, 1, 1, 0], f"3rd-migration JSON DD wrong EXISTS: {j_exists}"
        keys.remove(k_skiph_four)
        keys.remove(k_skipj_four)
        print(
            f"PASS [6/13]: B AOF reload + B->A round-trip ({sum(reverse.counts.values())} queries, 0 mismatches), "
            f"FT.SUG* non-stale & 3rd-migration A->B SKIPINITIALSCAN DD preserved [1,1,1,0]"
        )

        # Stage 7: >4 KiB (4,097 B & 8,192 B) SKIPINITIALSCAN keys + fault-injected sync failure retry & not-ready error
        cb.execute_command(
            "FT.CREATE", "idx_skip_long", "ON", "HASH", "PREFIX", "1", f"{TAG}:skipl:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
            "vec", "VECTOR", "FLAT", "6", "TYPE", "FLOAT32", "DIM", "4", "DISTANCE_METRIC", "COSINE",
        )
        k_long_short = f"{TAG}:skipl:short"
        k_long_4097 = f"{TAG}:skipl:" + ("x" * (4097 - len(f"{TAG}:skipl:")))
        k_long_8192 = f"{TAG}:skipl:" + ("y" * (8192 - len(f"{TAG}:skipl:")))
        assert len(k_long_4097) == 4097 and len(k_long_8192) == 8192
        cb.hset(k_long_short, mapping={"title": "short doc", "tag": "onlyshort", "vec": meta["vec"]})
        cb.hset(k_long_4097, mapping={"title": "4097 byte key", "tag": "longk"})
        cb.hset(k_long_8192, mapping={"title": "8192 byte key", "tag": "longk"})
        keys.extend([k_long_short, k_long_4097, k_long_8192])
        # Verify >4 KiB doc IDs & full contents return cleanly from BOTH owning B AND non-owning A!
        for cli in (cb, ca):
            assert wait_search_docs(cli, "idx_skip_long", "*", 3) == 3
            assert wait_search_docs(cli, "idx_skip_long", "@tag:{onlyshort}", 1) == 1
            noc = cli.execute_command("FT.SEARCH", "idx_skip_long", "*", "NOCONTENT", "LIMIT", "0", "10")
            assert int(noc[0]) == 3 and set(x.decode() for x in noc[1:]) == {k_long_short, k_long_4097, k_long_8192}
            full = cli.execute_command("FT.SEARCH", "idx_skip_long", "@tag:{longk}", "LIMIT", "0", "10")
            assert int(full[0]) == 2
            got_ids = {full[1].decode(), full[3].decode()}
            assert got_ids == {k_long_4097, k_long_8192}, f"Wrong >4 KiB doc IDs: {got_ids}"

        # Migrate B -> A with >4 KiB keys and verify cross-node Phase1/Phase2 from BOTH A and non-owning B!
        assert cb.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", a_id) in (b"OK", "OK")
        wait_migration_complete(cb, ca, slot, a_id, len(keys))
        for cli in (ca, cb):
            assert wait_search_docs(cli, "idx_skip_long", "*", 3) == 3
            assert wait_search_docs(cli, "idx_skip_long", "@tag:{onlyshort}", 1) == 1
            noc = cli.execute_command("FT.SEARCH", "idx_skip_long", "*", "NOCONTENT", "LIMIT", "0", "10")
            assert int(noc[0]) == 3 and set(x.decode() for x in noc[1:]) == {k_long_short, k_long_4097, k_long_8192}
            full = cli.execute_command("FT.SEARCH", "idx_skip_long", "@tag:{longk}", "LIMIT", "0", "10")
            assert int(full[0]) == 2 and {full[1].decode(), full[3].decode()} == {k_long_4097, k_long_8192}

        hybrid = (
            "FT.HYBRID", "idx_skip_long", "SEARCH", "@tag:{onlyshort}", "VSIM", "@vec", "$v", "KNN", "1",
            "PARAMS", "2", "v", meta["vec"], "NOCONTENT",
        )
        # Fault-inject sync failure on source A, migrate A -> B:
        # B must NOT silently return 0 for idx_skip_long — must report not-ready error, AND
        # FT.DROPINDEX ... DD must be rejected on BOTH A and B during pending sync!
        ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "1")
        try:
            assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b_id) in (b"OK", "OK")
            wait_migration_complete(ca, cb, slot, b_id, len(keys))
            # Normal index still serves cleanly while SKIPINITIALSCAN sync is pending
            assert wait_search_docs(cb, "idx_asm_hash", "@tag:{asm}", 46) == 46
            # Query the pending shard both locally (B) and via RPC (A). No path may return partial results.
            for label, cli in (("B", cb), ("A", ca)):
                for command in (
                    ("FT.SEARCH", "idx_skip_long", "*", "LIMIT", "0", "0"),
                    ("FT.AGGREGATE", "idx_skip_long", "*", "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt"),
                    hybrid,
                    # Profile RPCs have no assigned ranges. They must still check pending membership.
                    ("FT.PROFILE", "idx_skip_long", "SEARCH", "QUERY", "*"),
                    ("FT.PROFILE", "idx_skip_long", "AGGREGATE", "QUERY", "*"),
                ):
                    try:
                        result = cli.execute_command(*command)
                        raise AssertionError(f"{command[0]} on {label} returned {result!r} during pending sync")
                    except redis.ResponseError as exc:
                        assert "membership sync pending" in str(exc), f"{command[0]} on {label}: {exc}"
            # FT.DROPINDEX ... DD MUST be rejected in 2PC PREPARE from BOTH A and B while pending!
            for label_dd, cli_dd in (("A", ca), ("B", cb)):
                try:
                    cli_dd.execute_command("FT.DROPINDEX", "idx_skip_long", "DD")
                    raise AssertionError(f"FT.DROPINDEX DD on {label_dd} succeeded while skip sync pending!")
                except redis.ResponseError as exc:
                    assert "membership sync is pending" in str(exc), f"Unexpected DD error on {label_dd}: {exc}"
            assert cb.exists(k_long_short) == 1 and cb.exists(k_long_4097) == 1 and cb.exists(k_long_8192) == 1
        finally:
            ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "0")

        # Once fault clears, background 100ms retry timer recovers exact 3 members (including 4,097 B & 8,192 B!)
        assert wait_search_docs(cb, "idx_skip_long", "*", 3, timeout=10.0, allow_pending=True) == 3
        assert wait_search_docs(cb, "idx_skip_long", "@tag:{onlyshort}", 1, timeout=5.0) == 1
        for cli in (cb, ca):
            assert cli.execute_command("FT.SEARCH", "idx_skip_long", "*", "LIMIT", "0", "0") == [3]
            assert cli.execute_command(*hybrid) == [1, k_long_short.encode()]
            assert aggregate_count(cli, "idx_skip_long", "*") == 3
        # Migrate back B -> A so A owns slot for Stages 8 & 9
        assert cb.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", a_id) in (b"OK", "OK")
        wait_migration_complete(cb, ca, slot, a_id, len(keys))
        assert wait_search_docs(ca, "idx_skip_long", "*", 3) == 3
        print("PASS [7/13]: >4 KiB cross-node Phase1/Phase2 + failed-sync not-ready & DD guard + auto-retry")

        # Stage 8: Deterministic ON_TIMEOUT FAIL vs RETURN under persistent slot_moved (SEARCH, AGGREGATE, HYBRID)
        for cli in (ca, cb):
            cli.execute_command("FT.CONFIG", "SET", "ON_TIMEOUT", "FAIL")
        cb.execute_command("FT._DEBUG", "CLUSTER", "FORCE_SLOT_MOVED", "1")
        try:
            # Under ON_TIMEOUT FAIL, retry/budget exhaustion MUST return an explicit error (NEVER partial/zero count!)
            qvec = meta["vec"]
            for label, fn in (
                ("FT.SEARCH", lambda: ca.execute_command("FT.SEARCH", "idx_asm_hash", "@tag:{asm}", "TIMEOUT", "50", "LIMIT", "0", "0")),
                ("FT.AGGREGATE", lambda: ca.execute_command("FT.AGGREGATE", "idx_asm_hash", "@tag:{asm}", "TIMEOUT", "50", "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt")),
                ("FT.HYBRID", lambda: ca.execute_command(
                    "FT.HYBRID", "idx_asm_hash", "SEARCH", "@tag:{asm}", "VSIM", "@vec", "$v", "KNN", "5",
                    "PARAMS", "2", "v", qvec,
                )),
            ):
                try:
                    bad = fn()
                    raise AssertionError(f"{label} under ON_TIMEOUT FAIL + FORCE_SLOT_MOVED returned partial result: {bad!r}")
                except redis.ResponseError as exc:
                    assert "timed out during slot migration" in str(exc), f"Unexpected {label} error: {exc}"

            # Under ON_TIMEOUT RETURN, partial results are allowed and cluster_partial_results_total increments
            ca.execute_command("FT.CONFIG", "SET", "ON_TIMEOUT", "RETURN")
            before_partial = int(debug_cluster_dict(ca)["cluster_partial_results_total"])
            s_part = int(ca.execute_command("FT.SEARCH", "idx_asm_hash", "@tag:{asm}", "TIMEOUT", "50", "LIMIT", "0", "0")[0])
            a_part = aggregate_count(ca, "idx_asm_hash", "@tag:{asm}")
            a_part_short_raw = ca.execute_command(
                "FT.AGGREGATE", "idx_asm_hash", "@tag:{asm}", "TIMEOUT", "50",
                "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt",
                "APPLY", "@cnt + 10", "AS", "sum",
            )
            assert isinstance(a_part_short_raw, list) and len(a_part_short_raw) == 2, (
                f"Expected partial short-timeout aggregate row, got {a_part_short_raw!r}"
            )
            a_part_short_kv = {
                (k.decode() if isinstance(k, bytes) else k): (v.decode() if isinstance(v, bytes) else v)
                for k, v in zip(a_part_short_raw[1][0::2], a_part_short_raw[1][1::2])
            }
            assert int(a_part_short_kv.get("cnt", -1)) == 41 and int(a_part_short_kv.get("sum", -1)) == 51, (
                f"Expected cnt=41, sum=51 under ON_TIMEOUT RETURN + TIMEOUT 50, got {a_part_short_kv!r}"
            )
            h_part = ca.execute_command(
                "FT.HYBRID", "idx_asm_hash", "SEARCH", "@tag:{asm}", "VSIM", "@vec", "$v", "KNN", "5",
                "PARAMS", "2", "v", qvec,
            )
            after_partial = int(debug_cluster_dict(ca)["cluster_partial_results_total"])
            assert s_part == 41, f"Expected partial search count 41 from A alone, got {s_part}"
            assert a_part == 41, f"Expected partial aggregate count 41 from A alone, got {a_part}"
            assert h_part is not None, "Expected partial FT.HYBRID result under ON_TIMEOUT RETURN"
            assert after_partial >= before_partial + 4, f"cluster_partial_results_total did not increment: {before_partial} -> {after_partial}"
        finally:
            cb.execute_command("FT._DEBUG", "CLUSTER", "FORCE_SLOT_MOVED", "0")
            ca.execute_command("FT.CONFIG", "SET", "ON_TIMEOUT", "FAIL")
        assert wait_search_docs(ca, "idx_asm_hash", "@tag:{asm}", 46) == 46
        print("PASS [8/13]: ON_TIMEOUT FAIL rejects exhausted slot_moved (SEARCH/AGGREGATE/HYBRID); RETURN records partial")

        # Stage 9: FT.SUGADD persistence boundaries (16 MiB payload & INCR overflow) + BGREWRITEAOF +
        #          offline cold-start AOF reload (zero peers online; Search keeps aof-use-rdb-preamble=yes)
        k_sug_edge = f"{TAG}:sug:edge"
        payload_16m = "P" * (16 * 1024 * 1024)
        payload_over = payload_16m + "X"
        # Accepted 16 MiB payload
        assert ca.execute_command("FT.SUGADD", k_sug_edge, "bigok", "10", "PAYLOAD", payload_16m) == 1
        # Rejected 16 MiB + 1 payload (must NOT mutate existing entry or insert bad entry!)
        try:
            ca.execute_command("FT.SUGADD", k_sug_edge, "bigbad", "10", "PAYLOAD", payload_over)
            raise AssertionError("Expected error for 16 MiB + 1 FT.SUGADD payload")
        except redis.ResponseError:
            pass
        assert ca.execute_command("FT.SUGLEN", k_sug_edge) == 1

        # Accepted 1e307 + 1e307 INCR; rejected 1e308 + 1e308 INCR overflow (original 1e308 preserved!)
        assert ca.execute_command("FT.SUGADD", k_sug_edge, "oknum", "1e307") == 2
        assert ca.execute_command("FT.SUGADD", k_sug_edge, "oknum", "1e307", "INCR") == 2
        assert ca.execute_command("FT.SUGADD", k_sug_edge, "ovfnum", "1e308") == 3
        try:
            ca.execute_command("FT.SUGADD", k_sug_edge, "ovfnum", "1e308", "INCR")
            raise AssertionError("Expected score overflow error for 1e308 + 1e308 INCR")
        except redis.ResponseError:
            pass
        ovf_res = decode_sug_list(ca.execute_command("FT.SUGGET", k_sug_edge, "ovf", "WITHSCORES"))
        assert ovf_res[0] == "ovfnum" and abs(float(ovf_res[1]) - 1e308) / 1e308 < 1e-6, f"Corrupted score after rejected INCR: {ovf_res}"

        # Verify BGREWRITEAOF (RDB-preamble base file + incremental AOF) succeeds and survives cold restart with zero peers online!
        verify_rewrite(pa, dir_a)
        for cli in (ca, cb, cb2):
            cli.close()
        clients.clear()
        for pr in list(procs):
            stop_node(pr)
        procs.clear()

        log_a_path = os.path.join(dir_a, "server.log")
        log_b_path = os.path.join(dir_b, "server.log")
        log_a_off = os.path.getsize(log_a_path) if os.path.exists(log_a_path) else 0
        log_b_off = os.path.getsize(log_b_path) if os.path.exists(log_b_path) else 0

        # Cold-start A alone (zero peers online!): loads RDB-preamble base from BGREWRITEAOF + incremental AOF
        proc_a = start_node(cmd_a, pa, dir_a)
        procs.append(proc_a)
        ca = node_client(host="127.0.0.1", port=pa, protocol=2)
        clients.append(ca)
        idxs_a_cold = {x.decode() if isinstance(x, bytes) else x for x in ca.execute_command("FT._LIST")}
        assert {"idx_asm_hash", "idx_asm_json", "idx_skip_long"}.issubset(idxs_a_cold), (
            f"Node A lost Search indexes during cold AOF/RDB-preamble load: {idxs_a_cold}"
        )
        # Verify 16 MiB payload & finite scores survived BGREWRITEAOF + restart!
        assert ca.execute_command("FT.SUGLEN", k_sug_edge) == 3
        big_got = ca.execute_command("FT.SUGGET", k_sug_edge, "bigok", "WITHPAYLOADS")
        assert len(big_got) == 2 and len(big_got[1]) == 16 * 1024 * 1024
        ovf_got = decode_sug_list(ca.execute_command("FT.SUGGET", k_sug_edge, "ovf", "WITHSCORES"))
        assert ovf_got[0] == "ovfnum" and abs(float(ovf_got[1]) - 1e308) / 1e308 < 1e-6

        proc_b = start_node(cmd_b, pb, dir_b)
        procs.append(proc_b)
        proc_b2 = start_node(cmd_b2, pb2, dir_b2)
        procs.append(proc_b2)
        cb = node_client(host="127.0.0.1", port=pb, protocol=2)
        cb2 = node_client(host="127.0.0.1", port=pb2, protocol=2)
        clients.extend([cb, cb2])
        wait_cluster_ready([ca, cb, cb2], expected_nodes=3)

        idxs_b_cold = {x.decode() if isinstance(x, bytes) else x for x in cb.execute_command("FT._LIST")}
        assert {"idx_asm_hash", "idx_asm_json", "idx_skip_long"}.issubset(idxs_b_cold), (
            f"Node B lost Search indexes during cold AOF load: {idxs_b_cold}"
        )
        for label, lp, off in (("A", log_a_path, log_a_off), ("B", log_b_path, log_b_off)):
            new_log = open(lp, "r", errors="replace").read()[off:]
            assert "ERR cluster shard RPC endpoint not ready" not in new_log, (
                f"Node {label} hit cluster RPC error during AOF cold-start:\n{new_log}"
            )
            assert "Bad file format reading the append only file" not in new_log, (
                f"Node {label} failed AOF cold-start:\n{new_log}"
            )
        assert wait_search_docs(ca, "idx_asm_hash", "@tag:{asm}", 46) == 46
        assert wait_search_docs(cb, "idx_asm_json", "@cat:{asm}", 46) == 46
        assert wait_search_docs(ca, "idx_skip_long", "*", 3) == 3
        assert ca.execute_command("FT.SUGLEN", meta["sug_key"]) == 3
        print("PASS [9/13]: FT.SUGADD boundaries (16MiB/INCR overflow) + BGREWRITEAOF + offline cold-start AOF reload")

        # Stage 10: Cancelled migration (verified post-arrival on B) leaves source intact & target clean
        ca.execute_command(
            "FT.CREATE", "idx_abort_hash", "ON", "HASH", "PREFIX", "1", f"{abort_tag}:hdoc:",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_abort_json", "ON", "JSON", "PREFIX", "1", f"{abort_tag}:jdoc:",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
        )
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            idxs = {x.decode() if isinstance(x, bytes) else x for x in cb.execute_command("FT._LIST")}
            if {"idx_abort_hash", "idx_abort_json"}.issubset(idxs):
                break
            time.sleep(0.1)

        abort_keys: list[str] = []
        ak_g = f"{abort_tag}:graph"
        for i in range(160):
            ca.execute_command("G.NODE.SET", ak_g, f"an{i}", "LABELS", "1", "Node", "STRING_PROPS", "1", "blob", "x" * 600)
        abort_keys.append(ak_g)
        ak_rl = f"{abort_tag}:rl"
        ca.execute_command("RL.CREATE", ak_rl, "RULE", "rpm", "GCRA", "LIMIT", "50", "PERIOD", "60000", "BURST", "5")
        abort_keys.append(ak_rl)
        ak_q = f"{abort_tag}:q"
        for i in range(80):
            ca.execute_command("Q.ENQUEUE", ak_q, "z" * 1024, "ID", f"aj-{i}")
        abort_keys.append(ak_q)
        ak_crdt = f"{abort_tag}:crdt"
        for start in range(0, 2000, 500):
            ca.execute_command("CRDT.SET.ADD", ak_crdt, *[f"am-{j:04d}" for j in range(start, start + 500)])
        abort_keys.append(ak_crdt)
        ak_ts = f"{abort_tag}:ts"
        ca.execute_command("TS.CREATE", ak_ts, "LABELS", "suite", "abort9")
        ca.execute_command("TS.ADD", ak_ts, "1000", "1.5")
        abort_keys.append(ak_ts)
        ak_sug = f"{abort_tag}:sug"
        ca.execute_command("FT.SUGADD", ak_sug, "cancelword", "5")
        abort_keys.append(ak_sug)
        for i in range(5):
            kh = f"{abort_tag}:hdoc:{i}"
            kj = f"{abort_tag}:jdoc:{i}"
            ca.hset(kh, mapping={"title": f"abort hash {i}", "tag": "ab"})
            ca.execute_command("JSON.SET", kj, "$", f'{{"title":"abort json {i}","cat":"ab"}}')
            abort_keys.extend([kh, kj])

        abort_digests_before = record_digests(ca, abort_keys)
        assert wait_search_docs(ca, "idx_abort_hash", "@tag:{ab}", 5) == 5
        assert wait_search_docs(ca, "idx_abort_json", "@cat:{ab}", 5) == 5

        ca.execute_command("DEBUG", "SLOTMIGRATION", "PREVENT-PAUSE", "1")
        try:
            ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(abort_slot), str(abort_slot), "NODE", b_id)
            deadline = time.monotonic() + 20.0
            while time.monotonic() < deadline:
                if cb.execute_command("CLUSTER", "COUNTKEYSINSLOT", abort_slot) == len(abort_keys):
                    break
                time.sleep(0.05)
            else:
                raise AssertionError("Abort-slot keys never reached B before cancel")

            # While abort_slot keys sit on B: zero Search double-counting AND TimeSeries hidden on B!
            assert int(cb.execute_command("FT.SEARCH", "idx_abort_hash", "@tag:{ab}", "LIMIT", "0", "0")[0]) == 5
            assert int(cb.execute_command("FT.SEARCH", "idx_abort_json", "@cat:{ab}", "LIMIT", "0", "0")[0]) == 5
            assert cb.execute_command("TS.QUERYINDEX", "suite=abort9") == []

            ca.execute_command("CLUSTER", "CANCELSLOTMIGRATIONS")
        finally:
            ca.execute_command("DEBUG", "SLOTMIGRATION", "PREVENT-PAUSE", "0")

        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            if cb.execute_command("CLUSTER", "COUNTKEYSINSLOT", abort_slot) == 0:
                break
            time.sleep(0.1)
        assert slot_owner(ca, abort_slot) == a_id
        assert slot_owner(cb, abort_slot) == a_id
        assert cb.execute_command("CLUSTER", "COUNTKEYSINSLOT", abort_slot) == 0
        assert cb.execute_command("TS.QUERYINDEX", "suite=abort9") == []
        assert record_digests(ca, abort_keys) == abort_digests_before
        assert wait_search_docs(cb, "idx_abort_hash", "@tag:{ab}", 5) == 5
        assert wait_search_docs(cb, "idx_abort_json", "@cat:{ab}", 5) == 5
        assert cb.execute_command("FT.SUGLEN", ak_sug) == 1
        print("PASS [10/13]: Cancelled migration left source intact & target completely clean (Search, TS, SUG, all modules)")

        # Stage 11: Durable pending SKIPINITIALSCAN sync across:
        #   (a) direct round-trip B->A while pending,
        #   (b) target B restart from AOF while pending,
        #   (c) source A restart while B is pending,
        #   (d) replica B2 CLUSTER FAILOVER TAKEOVER while B is pending, plus final DD check [1, 0]!
        k_ph_old, k_ph_one = f"{TAG}:pendh:old", f"{TAG}:pendh:one"
        k_pj_old, k_pj_one = f"{TAG}:pendj:old", f"{TAG}:pendj:one"
        ca.hset(k_ph_old, mapping={"title": "pend old h", "tag": "ptag"})
        ca.execute_command("JSON.SET", k_pj_old, "$", '{"title":"pend old j","cat":"ptag"}')
        ca.execute_command(
            "FT.CREATE", "idx_pend_hash", "ON", "HASH", "PREFIX", "1", f"{TAG}:pendh:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_pend_json", "ON", "JSON", "PREFIX", "1", f"{TAG}:pendj:", "SKIPINITIALSCAN",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
        )
        ca.hset(k_ph_one, mapping={"title": "pend one h", "tag": "ptag"})
        ca.execute_command("JSON.SET", k_pj_one, "$", '{"title":"pend one j","cat":"ptag"}')
        cur_slot_keys = int(ca.execute_command("CLUSTER", "COUNTKEYSINSLOT", slot))
        assert wait_search_docs(ca, "idx_pend_hash", "@tag:{ptag}", 1) == 1
        assert wait_search_docs(ca, "idx_pend_json", "@cat:{ptag}", 1) == 1

        def assert_pending_err(cli: redis.Redis) -> None:
            for idx_n, q_s in (("idx_pend_hash", "@tag:{ptag}"), ("idx_pend_json", "@cat:{ptag}")):
                try:
                    bad_r = cli.execute_command("FT.SEARCH", idx_n, q_s, "LIMIT", "0", "0")
                    raise AssertionError(f"Expected pending error for {idx_n}, got {bad_r!r}")
                except redis.ResponseError as exc:
                    assert "membership sync pending" in str(exc), f"Unexpected error: {exc}"

        # 11a. Direct round-trip B->A while FAIL_SKIP_SYNC=1 stays on A
        ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "1")
        try:
            assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b_id) in (b"OK", "OK")
            wait_migration_complete(ca, cb, slot, b_id, cur_slot_keys)
            assert_pending_err(cb)
            # Re-export B -> A while B is still pending!
            assert cb.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", a_id) in (b"OK", "OK")
            wait_migration_complete(cb, ca, slot, a_id, cur_slot_keys)
            assert_pending_err(ca)
        finally:
            ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "0")
        assert wait_search_docs(ca, "idx_pend_hash", "@tag:{ptag}", 1, timeout=10.0, allow_pending=True) == 1
        assert wait_search_docs(ca, "idx_pend_json", "@cat:{ptag}", 1, timeout=10.0, allow_pending=True) == 1

        # 11b. Target B restarts from AOF while pending
        ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "1")
        try:
            assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b_id) in (b"OK", "OK")
            wait_migration_complete(ca, cb, slot, b_id, cur_slot_keys)
            assert_pending_err(cb)
            cb.close()
            clients.remove(cb)
            stop_node(proc_b)
            procs.remove(proc_b)
        finally:
            ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "0")
        proc_b = start_node(cmd_b, pb, dir_b)
        procs.append(proc_b)
        cb = node_client(host="127.0.0.1", port=pb, protocol=2)
        clients.append(cb)
        wait_cluster_ready([ca, cb, cb2], expected_nodes=3)
        assert wait_search_docs(cb, "idx_pend_hash", "@tag:{ptag}", 1, timeout=15.0, allow_pending=True) == 1
        assert wait_search_docs(cb, "idx_pend_json", "@cat:{ptag}", 1, timeout=15.0, allow_pending=True) == 1

        # 11c. Source A restarts while Target B is pending (A reloads FT._SKIPSNAP from AOF!)
        assert cb.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", a_id) in (b"OK", "OK")
        wait_migration_complete(cb, ca, slot, a_id, cur_slot_keys)
        assert wait_search_docs(ca, "idx_pend_hash", "@tag:{ptag}", 1) == 1
        assert wait_search_docs(ca, "idx_pend_json", "@cat:{ptag}", 1) == 1
        ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "1")
        assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b_id) in (b"OK", "OK")
        wait_migration_complete(ca, cb, slot, b_id, cur_slot_keys)
        assert_pending_err(cb)
        # Restart Source A (resets FAIL_SKIP_SYNC to 0 and reloads persisted export snapshot from AOF)
        ca.close()
        clients.remove(ca)
        stop_node(proc_a)
        procs.remove(proc_a)
        proc_a = start_node(cmd_a, pa, dir_a)
        procs.append(proc_a)
        ca = node_client(host="127.0.0.1", port=pa, protocol=2)
        clients.append(ca)
        wait_cluster_ready([ca, cb, cb2], expected_nodes=3)
        assert wait_search_docs(cb, "idx_pend_hash", "@tag:{ptag}", 1, timeout=15.0, allow_pending=True) == 1
        assert wait_search_docs(cb, "idx_pend_json", "@cat:{ptag}", 1, timeout=15.0, allow_pending=True) == 1

        # 11d. Replica B2 CLUSTER FAILOVER TAKEOVER while Target B is pending, then verify DD [1, 0]!
        assert cb.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", a_id) in (b"OK", "OK")
        wait_migration_complete(cb, ca, slot, a_id, cur_slot_keys)
        assert wait_search_docs(ca, "idx_pend_hash", "@tag:{ptag}", 1) == 1
        assert wait_search_docs(ca, "idx_pend_json", "@cat:{ptag}", 1) == 1
        ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "1")
        try:
            assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b_id) in (b"OK", "OK")
            wait_migration_complete(ca, cb, slot, b_id, cur_slot_keys)
            wait_replica_synced(cb, cb2)
            assert_pending_err(cb)
            b2_id = cb2.execute_command("CLUSTER", "MYID").decode()
            cb2.execute_command("CLUSTER", "FAILOVER", "TAKEOVER")
            deadline = time.monotonic() + 20.0
            while time.monotonic() < deadline:
                if slot_owner(cb2, slot) == b2_id and slot_owner(ca, slot) == b2_id:
                    break
                time.sleep(0.1)
            else:
                raise AssertionError("Replica B2 failed to take over slot ownership")
            wait_cluster_ready([ca, cb, cb2], expected_nodes=3)
            # Even after B2 takeover, while A fault is still ON, B2 MUST stay pending (NEVER return 0!)
            assert_pending_err(cb2)
        finally:
            ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "0")
        assert wait_search_docs(cb2, "idx_pend_hash", "@tag:{ptag}", 1, timeout=15.0, allow_pending=True) == 1
        assert wait_search_docs(cb2, "idx_pend_json", "@cat:{ptag}", 1, timeout=15.0, allow_pending=True) == 1
        wait_ddl_takeover({a_id: ca, b_id: cb, b2_id: cb2}, slot, b_id, b2_id, deadline)
        cb2.execute_command("FT.DROPINDEX", "idx_pend_hash", "DD")
        cb2.execute_command("FT.DROPINDEX", "idx_pend_json", "DD")
        assert [cb2.exists(k_ph_old), cb2.exists(k_ph_one)] == [1, 0], "Pending recovery HASH DD mismatch"
        assert [cb2.exists(k_pj_old), cb2.exists(k_pj_one)] == [1, 0], "Pending recovery JSON DD mismatch"
        print("PASS [11/13]: Durable pending skip sync survived B->A re-export, B restart, A restart & B2 TAKEOVER + DD [1,0]")

        # Helper to wait for multi-slot range ASM completion
        def wait_range_migration(src_cli: redis.Redis, dst_cli: redis.Redis, lo: int, hi: int, target_id: str) -> None:
            deadline = time.monotonic() + 25.0
            while time.monotonic() < deadline:
                if all(slot_owner(src_cli, s) == target_id and slot_owner(dst_cli, s) == target_id for s in range(lo, hi + 1)):
                    if all(int(src_cli.execute_command("CLUSTER", "COUNTKEYSINSLOT", s)) == 0 for s in range(lo, hi + 1)):
                        return
                time.sleep(0.05)
            raise AssertionError(f"Range migration [{lo}, {hi}] -> {target_id} timed out")

        def search_ids(cli: redis.Redis, idx: str, query: str) -> set[str]:
            res = cli.execute_command("FT.SEARCH", idx, query, "NOCONTENT", "LIMIT", "0", "100")
            return {x.decode() if isinstance(x, bytes) else x for x in res[1:]}

        def assert_idx_pending(cli: redis.Redis, idx: str, query: str) -> None:
            try:
                bad_r = cli.execute_command("FT.SEARCH", idx, query, "LIMIT", "0", "0")
                raise AssertionError(f"Expected pending error for {idx}, got {bad_r!r}")
            except redis.ResponseError as exc:
                assert "membership sync pending" in str(exc), f"Unexpected pending error for {idx}: {exc}"

        def assert_dd_rejected(cli: redis.Redis, idx: str) -> None:
            try:
                cli.execute_command("FT.DROPINDEX", idx, "DD")
                raise AssertionError(f"FT.DROPINDEX {idx} DD succeeded while pending!")
            except redis.ResponseError as exc:
                assert "membership sync is pending" in str(exc), f"Unexpected DD error for {idx}: {exc}"

        # Stage 12 (Round 4 P0): Drop WITHOUT DD + recreate same-name/prefix SKIPINITIALSCAN while pending,
        # write :four, then verify BOTH:
        #   (12a) B2->A re-export while fault active, then clear fault -> ONLY :four matches, DD => [1, 1, 0]
        #   (12b) BGREWRITEAOF on B2 + stop B2 + clear fault on A + restart B2 (both dropped+recreated AND kept pending index!)
        assert cb2.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", a_id) in (b"OK", "OK")
        wait_range_migration(cb2, ca, slot, slot, a_id)

        # 12a: Re-export while pending after drop-without-DD + recreate (HASH & JSON)
        k_p0a_h_old, k_p0a_h_one, k_p0a_h_four = f"{TAG}:r4p0ah:old", f"{TAG}:r4p0ah:one", f"{TAG}:r4p0ah:four"
        k_p0a_j_old, k_p0a_j_one, k_p0a_j_four = f"{TAG}:r4p0aj:old", f"{TAG}:r4p0aj:one", f"{TAG}:r4p0aj:four"
        ca.hset(k_p0a_h_old, mapping={"title": "r4 old h", "tag": "r4p0a"})
        ca.execute_command("JSON.SET", k_p0a_j_old, "$", '{"title":"r4 old j","cat":"r4p0a"}')
        ca.execute_command(
            "FT.CREATE", "idx_r4p0a_h", "ON", "HASH", "PREFIX", "1", f"{TAG}:r4p0ah:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_r4p0a_j", "ON", "JSON", "PREFIX", "1", f"{TAG}:r4p0aj:", "SKIPINITIALSCAN",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
        )
        ca.hset(k_p0a_h_one, mapping={"title": "r4 one h", "tag": "r4p0a"})
        ca.execute_command("JSON.SET", k_p0a_j_one, "$", '{"title":"r4 one j","cat":"r4p0a"}')
        assert wait_search_docs(ca, "idx_r4p0a_h", "@tag:{r4p0a}", 1) == 1
        assert wait_search_docs(ca, "idx_r4p0a_j", "@cat:{r4p0a}", 1) == 1
        assert search_ids(ca, "idx_r4p0a_h", "@tag:{r4p0a}") == {k_p0a_h_one}
        assert search_ids(ca, "idx_r4p0a_j", "@cat:{r4p0a}") == {k_p0a_j_one}

        ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "1")
        try:
            assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b2_id) in (b"OK", "OK")
            wait_range_migration(ca, cb2, slot, slot, b2_id)
            assert_idx_pending(cb2, "idx_r4p0a_h", "@tag:{r4p0a}")
            assert_idx_pending(cb2, "idx_r4p0a_j", "@cat:{r4p0a}")
            # Drop WITHOUT DD on B2, recreate with exact same names/prefixes/SKIPINITIALSCAN, write :four
            cb2.execute_command("FT.DROPINDEX", "idx_r4p0a_h")
            cb2.execute_command("FT.DROPINDEX", "idx_r4p0a_j")
            cb2.execute_command(
                "FT.CREATE", "idx_r4p0a_h", "ON", "HASH", "PREFIX", "1", f"{TAG}:r4p0ah:", "SKIPINITIALSCAN",
                "SCHEMA", "title", "TEXT", "tag", "TAG",
            )
            cb2.execute_command(
                "FT.CREATE", "idx_r4p0a_j", "ON", "JSON", "PREFIX", "1", f"{TAG}:r4p0aj:", "SKIPINITIALSCAN",
                "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
            )
            cb2.hset(k_p0a_h_four, mapping={"title": "r4 four h", "tag": "r4p0a"})
            cb2.execute_command("JSON.SET", k_p0a_j_four, "$", '{"title":"r4 four j","cat":"r4p0a"}')
            # Re-export B2 -> A while fault still active on A
            assert cb2.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", a_id) in (b"OK", "OK")
            wait_range_migration(cb2, ca, slot, slot, a_id)
        finally:
            ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "0")

        for cli in (ca, cb2):
            assert wait_search_docs(cli, "idx_r4p0a_h", "@tag:{r4p0a}", 1, timeout=10.0, allow_pending=True) == 1
            assert wait_search_docs(cli, "idx_r4p0a_j", "@cat:{r4p0a}", 1, timeout=10.0, allow_pending=True) == 1
            assert search_ids(cli, "idx_r4p0a_h", "@tag:{r4p0a}") == {k_p0a_h_four}
            assert search_ids(cli, "idx_r4p0a_j", "@cat:{r4p0a}") == {k_p0a_j_four}
        ca.execute_command("FT.DROPINDEX", "idx_r4p0a_h", "DD")
        ca.execute_command("FT.DROPINDEX", "idx_r4p0a_j", "DD")
        assert [ca.exists(k) for k in (k_p0a_h_old, k_p0a_h_one, k_p0a_h_four)] == [1, 1, 0], "12a HASH DD mismatch"
        assert [ca.exists(k) for k in (k_p0a_j_old, k_p0a_j_one, k_p0a_j_four)] == [1, 1, 0], "12a JSON DD mismatch"

        # 12b: BGREWRITEAOF + restart on B2 after drop-without-DD + recreate while pending
        #      (ALSO keep a 3rd pending index idx_r4p0b_keep alive so BGREWRITEAOF persists an active pending job!)
        k_p0b_h_old, k_p0b_h_one, k_p0b_h_four = f"{TAG}:r4p0bh:old", f"{TAG}:r4p0bh:one", f"{TAG}:r4p0bh:four"
        k_p0b_j_old, k_p0b_j_one, k_p0b_j_four = f"{TAG}:r4p0bj:old", f"{TAG}:r4p0bj:one", f"{TAG}:r4p0bj:four"
        k_p0b_k_old, k_p0b_k_one = f"{TAG}:r4p0bk:old", f"{TAG}:r4p0bk:one"
        ca.hset(k_p0b_h_old, mapping={"title": "r4b old h", "tag": "r4p0b"})
        ca.execute_command("JSON.SET", k_p0b_j_old, "$", '{"title":"r4b old j","cat":"r4p0b"}')
        ca.hset(k_p0b_k_old, mapping={"title": "r4b old k", "tag": "r4p0bk"})
        ca.execute_command(
            "FT.CREATE", "idx_r4p0b_h", "ON", "HASH", "PREFIX", "1", f"{TAG}:r4p0bh:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_r4p0b_j", "ON", "JSON", "PREFIX", "1", f"{TAG}:r4p0bj:", "SKIPINITIALSCAN",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_r4p0b_keep", "ON", "HASH", "PREFIX", "1", f"{TAG}:r4p0bk:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.hset(k_p0b_h_one, mapping={"title": "r4b one h", "tag": "r4p0b"})
        ca.execute_command("JSON.SET", k_p0b_j_one, "$", '{"title":"r4b one j","cat":"r4p0b"}')
        ca.hset(k_p0b_k_one, mapping={"title": "r4b one k", "tag": "r4p0bk"})
        assert wait_search_docs(ca, "idx_r4p0b_h", "@tag:{r4p0b}", 1) == 1
        assert wait_search_docs(ca, "idx_r4p0b_j", "@cat:{r4p0b}", 1) == 1
        assert wait_search_docs(ca, "idx_r4p0b_keep", "@tag:{r4p0bk}", 1) == 1

        ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "1")
        try:
            assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b2_id) in (b"OK", "OK")
            wait_range_migration(ca, cb2, slot, slot, b2_id)
            assert_idx_pending(cb2, "idx_r4p0b_h", "@tag:{r4p0b}")
            assert_idx_pending(cb2, "idx_r4p0b_j", "@cat:{r4p0b}")
            assert_idx_pending(cb2, "idx_r4p0b_keep", "@tag:{r4p0bk}")
            # Drop & recreate HASH + JSON while leaving idx_r4p0b_keep pending
            cb2.execute_command("FT.DROPINDEX", "idx_r4p0b_h")
            cb2.execute_command("FT.DROPINDEX", "idx_r4p0b_j")
            cb2.execute_command(
                "FT.CREATE", "idx_r4p0b_h", "ON", "HASH", "PREFIX", "1", f"{TAG}:r4p0bh:", "SKIPINITIALSCAN",
                "SCHEMA", "title", "TEXT", "tag", "TAG",
            )
            cb2.execute_command(
                "FT.CREATE", "idx_r4p0b_j", "ON", "JSON", "PREFIX", "1", f"{TAG}:r4p0bj:", "SKIPINITIALSCAN",
                "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
            )
            cb2.hset(k_p0b_h_four, mapping={"title": "r4b four h", "tag": "r4p0b"})
            cb2.execute_command("JSON.SET", k_p0b_j_four, "$", '{"title":"r4b four j","cat":"r4p0b"}')
            verify_rewrite(pb2, dir_b2)
            cb2.close()
            clients.remove(cb2)
            stop_node(proc_b2)
            procs.remove(proc_b2)
        finally:
            ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "0")

        proc_b2 = start_node(cmd_b2, pb2, dir_b2)
        procs.append(proc_b2)
        cb2 = node_client(host="127.0.0.1", port=pb2, protocol=2)
        clients.append(cb2)
        wait_cluster_ready([ca, cb, cb2], expected_nodes=3)
        for cli in (ca, cb2):
            assert wait_search_docs(cli, "idx_r4p0b_h", "@tag:{r4p0b}", 1, timeout=15.0, allow_pending=True) == 1
            assert wait_search_docs(cli, "idx_r4p0b_j", "@cat:{r4p0b}", 1, timeout=15.0, allow_pending=True) == 1
            assert wait_search_docs(cli, "idx_r4p0b_keep", "@tag:{r4p0bk}", 1, timeout=15.0, allow_pending=True) == 1
            assert search_ids(cli, "idx_r4p0b_h", "@tag:{r4p0b}") == {k_p0b_h_four}
            assert search_ids(cli, "idx_r4p0b_j", "@cat:{r4p0b}") == {k_p0b_j_four}
            assert search_ids(cli, "idx_r4p0b_keep", "@tag:{r4p0bk}") == {k_p0b_k_one}
        cb2.execute_command("FT.DROPINDEX", "idx_r4p0b_h", "DD")
        cb2.execute_command("FT.DROPINDEX", "idx_r4p0b_j", "DD")
        cb2.execute_command("FT.DROPINDEX", "idx_r4p0b_keep", "DD")
        assert [cb2.exists(k) for k in (k_p0b_h_old, k_p0b_h_one, k_p0b_h_four)] == [1, 1, 0], "12b HASH DD mismatch"
        assert [cb2.exists(k) for k in (k_p0b_j_old, k_p0b_j_one, k_p0b_j_four)] == [1, 1, 0], "12b JSON DD mismatch"
        assert [cb2.exists(k) for k in (k_p0b_k_old, k_p0b_k_one)] == [1, 0], "12b keep-index DD mismatch"

        # 12c (Round 5 P0): BOTH primaries cold-start from incremental AOF (NO BGREWRITEAOF!),
        # preserving schema_epoch so recreated HASH/JSON indexes NEVER reuse old instance_id
        # while a kept anchor index maintains the upstream pending job across B2 -> A re-export!
        assert cb2.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", a_id) in (b"OK", "OK")
        wait_range_migration(cb2, ca, slot, slot, a_id)

        def read_aof_idx_ids(node_dir: str, idx_name: str) -> list[int]:
            aof_dir = os.path.join(node_dir, "appendonlydir")
            ids: list[int] = []
            if not os.path.isdir(aof_dir):
                return ids
            needle = f"FT._IDXID\r\n${len(idx_name)}\r\n{idx_name}\r\n".encode()
            for fname in sorted(os.listdir(aof_dir)):
                if not fname.endswith(".incr.aof"):
                    continue
                raw = open(os.path.join(aof_dir, fname), "rb").read()
                pos = 0
                while True:
                    idx_pos = raw.find(needle, pos)
                    if idx_pos < 0:
                        break
                    after = idx_pos + len(needle)
                    if after < len(raw) and raw[after : after + 1] == b"$":
                        nl1 = raw.find(b"\r\n", after)
                        nl2 = raw.find(b"\r\n", nl1 + 2) if nl1 >= 0 else -1
                        if nl1 >= 0 and nl2 >= 0:
                            ids.append(int(raw[nl1 + 2 : nl2].decode()))
                    pos = after
            return ids

        k_p0c_anc_old, k_p0c_anc_one = f"{TAG}:r5anc:old", f"{TAG}:r5anc:one"
        k_p0c_h_old, k_p0c_h_one, k_p0c_h_four = f"{TAG}:r5h:old", f"{TAG}:r5h:one", f"{TAG}:r5h:four"
        k_p0c_j_old, k_p0c_j_one, k_p0c_j_four = f"{TAG}:r5j:old", f"{TAG}:r5j:one", f"{TAG}:r5j:four"
        ca.hset(k_p0c_anc_old, mapping={"title": "r5 anc old", "tag": "r5anc"})
        ca.hset(k_p0c_h_old, mapping={"title": "r5 h old", "tag": "r5c"})
        ca.execute_command("JSON.SET", k_p0c_j_old, "$", '{"title":"r5 j old","cat":"r5c"}')
        ca.execute_command(
            "FT.CREATE", "idx_r5_anchor", "ON", "HASH", "PREFIX", "1", f"{TAG}:r5anc:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_r5_h", "ON", "HASH", "PREFIX", "1", f"{TAG}:r5h:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_r5_j", "ON", "JSON", "PREFIX", "1", f"{TAG}:r5j:", "SKIPINITIALSCAN",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
        )
        ca.hset(k_p0c_anc_one, mapping={"title": "r5 anc one", "tag": "r5anc"})
        ca.hset(k_p0c_h_one, mapping={"title": "r5 h one", "tag": "r5c"})
        ca.execute_command("JSON.SET", k_p0c_j_one, "$", '{"title":"r5 j one","cat":"r5c"}')
        assert search_ids(ca, "idx_r5_anchor", "@tag:{r5anc}") == {k_p0c_anc_one}
        assert search_ids(ca, "idx_r5_h", "@tag:{r5c}") == {k_p0c_h_one}
        assert search_ids(ca, "idx_r5_j", "@cat:{r5c}") == {k_p0c_j_one}
        epoch_before_a = int(debug_cluster_dict(ca)["schema_epoch"])
        epoch_before_b2 = int(debug_cluster_dict(cb2)["schema_epoch"])
        assert epoch_before_a > 0 and epoch_before_a == epoch_before_b2, (
            f"Unexpected pre-restart epochs: A={epoch_before_a}, B2={epoch_before_b2}"
        )

        # Full-cluster cold restart from incremental AOF WITHOUT BGREWRITEAOF!
        for cli in (ca, cb, cb2):
            cli.close()
        clients.clear()
        for pr in list(procs):
            stop_node(pr)
        procs.clear()

        proc_a = start_node(cmd_a, pa, dir_a)
        proc_b = start_node(cmd_b, pb, dir_b)
        proc_b2 = start_node(cmd_b2, pb2, dir_b2)
        procs.extend([proc_a, proc_b, proc_b2])
        ca = node_client(host="127.0.0.1", port=pa, protocol=2)
        cb = node_client(host="127.0.0.1", port=pb, protocol=2)
        cb2 = node_client(host="127.0.0.1", port=pb2, protocol=2)
        clients.extend([ca, cb, cb2])
        wait_cluster_ready([ca, cb, cb2], expected_nodes=3)

        # BOTH primaries MUST preserve non-zero schema_epoch across incremental AOF cold-start!
        epoch_after_a = int(debug_cluster_dict(ca)["schema_epoch"])
        epoch_after_b2 = int(debug_cluster_dict(cb2)["schema_epoch"])
        assert epoch_after_a >= epoch_before_a and epoch_after_b2 >= epoch_before_b2, (
            f"Incremental AOF cold-start lost schema_epoch: before=({epoch_before_a},{epoch_before_b2}), "
            f"after=({epoch_after_a},{epoch_after_b2})"
        )

        ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "1")
        try:
            assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b2_id) in (b"OK", "OK")
            wait_range_migration(ca, cb2, slot, slot, b2_id)
            assert_idx_pending(cb2, "idx_r5_anchor", "@tag:{r5anc}")
            assert_idx_pending(cb2, "idx_r5_h", "@tag:{r5c}")
            assert_idx_pending(cb2, "idx_r5_j", "@cat:{r5c}")
            # Keep idx_r5_anchor pending; drop WITHOUT DD & recreate idx_r5_h and idx_r5_j, write :four
            cb2.execute_command("FT.DROPINDEX", "idx_r5_h")
            cb2.execute_command("FT.DROPINDEX", "idx_r5_j")
            cb2.execute_command(
                "FT.CREATE", "idx_r5_h", "ON", "HASH", "PREFIX", "1", f"{TAG}:r5h:", "SKIPINITIALSCAN",
                "SCHEMA", "title", "TEXT", "tag", "TAG",
            )
            cb2.execute_command(
                "FT.CREATE", "idx_r5_j", "ON", "JSON", "PREFIX", "1", f"{TAG}:r5j:", "SKIPINITIALSCAN",
                "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
            )
            cb2.hset(k_p0c_h_four, mapping={"title": "r5 h four", "tag": "r5c"})
            cb2.execute_command("JSON.SET", k_p0c_j_four, "$", '{"title":"r5 j four","cat":"r5c"}')
            # Verify recreated instance_ids in incremental AOF are strictly greater than old IDs on BOTH primaries!
            for label_d, cli_d, ndir in (("A", ca, dir_a), ("B2", cb2, dir_b2)):
                dl = time.monotonic() + 5.0
                h_ids, j_ids = [], []
                while time.monotonic() < dl:
                    cli_d.ping()
                    h_ids = read_aof_idx_ids(ndir, "idx_r5_h")
                    j_ids = read_aof_idx_ids(ndir, "idx_r5_j")
                    if len(h_ids) >= 2 and len(j_ids) >= 2:
                        break
                    time.sleep(0.05)
                assert len(h_ids) == 2 and h_ids[1] > h_ids[0], f"{label_d} reused idx_r5_h instance_id: {h_ids}"
                assert len(j_ids) == 2 and j_ids[1] > j_ids[0], f"{label_d} reused idx_r5_j instance_id: {j_ids}"
            # Re-export B2 -> A while FAIL_SKIP_SYNC=1 stays on A
            assert cb2.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", a_id) in (b"OK", "OK")
            wait_range_migration(cb2, ca, slot, slot, a_id)
            assert_idx_pending(ca, "idx_r5_anchor", "@tag:{r5anc}")
        finally:
            ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "0")

        for cli in (ca, cb2):
            assert wait_search_docs(cli, "idx_r5_anchor", "@tag:{r5anc}", 1, timeout=15.0, allow_pending=True) == 1
            assert wait_search_docs(cli, "idx_r5_h", "@tag:{r5c}", 1, timeout=15.0, allow_pending=True) == 1
            assert wait_search_docs(cli, "idx_r5_j", "@cat:{r5c}", 1, timeout=15.0, allow_pending=True) == 1
            assert search_ids(cli, "idx_r5_anchor", "@tag:{r5anc}") == {k_p0c_anc_one}
            assert search_ids(cli, "idx_r5_h", "@tag:{r5c}") == {k_p0c_h_four}
            assert search_ids(cli, "idx_r5_j", "@cat:{r5c}") == {k_p0c_j_four}
        ca.execute_command("FT.DROPINDEX", "idx_r5_h", "DD")
        ca.execute_command("FT.DROPINDEX", "idx_r5_j", "DD")
        ca.execute_command("FT.DROPINDEX", "idx_r5_anchor", "DD")
        assert [ca.exists(k) for k in (k_p0c_h_old, k_p0c_h_one, k_p0c_h_four)] == [1, 1, 0], "12c HASH DD mismatch"
        assert [ca.exists(k) for k in (k_p0c_j_old, k_p0c_j_one, k_p0c_j_four)] == [1, 1, 0], "12c JSON DD mismatch"
        assert [ca.exists(k) for k in (k_p0c_anc_old, k_p0c_anc_one)] == [1, 0], "12c anchor DD mismatch"

        # 12d (Round 5 P0 variant): Cold-start ALL primaries from incremental AOF AFTER entering pending,
        # re-arm FAIL_SKIP_SYNC=1 on A before B2 boots, then drop+recreate while keeping anchor pending!
        k_p0d_anc_old, k_p0d_anc_one = f"{TAG}:r5danc:old", f"{TAG}:r5danc:one"
        k_p0d_h_old, k_p0d_h_one, k_p0d_h_four = f"{TAG}:r5dh:old", f"{TAG}:r5dh:one", f"{TAG}:r5dh:four"
        k_p0d_j_old, k_p0d_j_one, k_p0d_j_four = f"{TAG}:r5dj:old", f"{TAG}:r5dj:one", f"{TAG}:r5dj:four"
        ca.hset(k_p0d_anc_old, mapping={"title": "r5d anc old", "tag": "r5danc"})
        ca.hset(k_p0d_h_old, mapping={"title": "r5d h old", "tag": "r5d"})
        ca.execute_command("JSON.SET", k_p0d_j_old, "$", '{"title":"r5d j old","cat":"r5d"}')
        ca.execute_command(
            "FT.CREATE", "idx_r5d_anchor", "ON", "HASH", "PREFIX", "1", f"{TAG}:r5danc:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_r5d_h", "ON", "HASH", "PREFIX", "1", f"{TAG}:r5dh:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_r5d_j", "ON", "JSON", "PREFIX", "1", f"{TAG}:r5dj:", "SKIPINITIALSCAN",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
        )
        ca.hset(k_p0d_anc_one, mapping={"title": "r5d anc one", "tag": "r5danc"})
        ca.hset(k_p0d_h_one, mapping={"title": "r5d h one", "tag": "r5d"})
        ca.execute_command("JSON.SET", k_p0d_j_one, "$", '{"title":"r5d j one","cat":"r5d"}')
        epoch_d_before = int(debug_cluster_dict(ca)["schema_epoch"])

        ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "1")
        assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b2_id) in (b"OK", "OK")
        wait_range_migration(ca, cb2, slot, slot, b2_id)
        assert_idx_pending(cb2, "idx_r5d_anchor", "@tag:{r5danc}")
        assert_idx_pending(cb2, "idx_r5d_h", "@tag:{r5d}")
        assert_idx_pending(cb2, "idx_r5d_j", "@cat:{r5d}")

        # Stop all nodes while pending (NO BGREWRITEAOF!); boot A first & re-arm FAIL_SKIP_SYNC=1, then boot B/B2!
        for cli in (ca, cb, cb2):
            cli.close()
        clients.clear()
        for pr in list(procs):
            stop_node(pr)
        procs.clear()

        proc_a = start_node(cmd_a, pa, dir_a)
        procs.append(proc_a)
        ca = node_client(host="127.0.0.1", port=pa, protocol=2)
        clients.append(ca)
        ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "1")
        try:
            proc_b = start_node(cmd_b, pb, dir_b)
            proc_b2 = start_node(cmd_b2, pb2, dir_b2)
            procs.extend([proc_b, proc_b2])
            cb = node_client(host="127.0.0.1", port=pb, protocol=2)
            cb2 = node_client(host="127.0.0.1", port=pb2, protocol=2)
            clients.extend([cb, cb2])
            wait_cluster_ready([ca, cb, cb2], expected_nodes=3)
            assert int(debug_cluster_dict(ca)["schema_epoch"]) >= epoch_d_before
            assert int(debug_cluster_dict(cb2)["schema_epoch"]) >= epoch_d_before
            assert_idx_pending(cb2, "idx_r5d_anchor", "@tag:{r5danc}")
            assert_idx_pending(cb2, "idx_r5d_h", "@tag:{r5d}")
            assert_idx_pending(cb2, "idx_r5d_j", "@cat:{r5d}")
            cb2.execute_command("FT.DROPINDEX", "idx_r5d_h")
            cb2.execute_command("FT.DROPINDEX", "idx_r5d_j")
            cb2.execute_command(
                "FT.CREATE", "idx_r5d_h", "ON", "HASH", "PREFIX", "1", f"{TAG}:r5dh:", "SKIPINITIALSCAN",
                "SCHEMA", "title", "TEXT", "tag", "TAG",
            )
            cb2.execute_command(
                "FT.CREATE", "idx_r5d_j", "ON", "JSON", "PREFIX", "1", f"{TAG}:r5dj:", "SKIPINITIALSCAN",
                "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
            )
            cb2.hset(k_p0d_h_four, mapping={"title": "r5d h four", "tag": "r5d"})
            cb2.execute_command("JSON.SET", k_p0d_j_four, "$", '{"title":"r5d j four","cat":"r5d"}')
            for label_d, cli_d, ndir in (("A", ca, dir_a), ("B2", cb2, dir_b2)):
                dl = time.monotonic() + 5.0
                h_ids, j_ids = [], []
                while time.monotonic() < dl:
                    cli_d.ping()
                    h_ids = read_aof_idx_ids(ndir, "idx_r5d_h")
                    j_ids = read_aof_idx_ids(ndir, "idx_r5d_j")
                    if len(h_ids) >= 2 and len(j_ids) >= 2:
                        break
                    time.sleep(0.05)
                assert len(h_ids) == 2 and h_ids[1] > h_ids[0], f"{label_d} reused idx_r5d_h ID: {h_ids}"
                assert len(j_ids) == 2 and j_ids[1] > j_ids[0], f"{label_d} reused idx_r5d_j ID: {j_ids}"
            assert cb2.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", a_id) in (b"OK", "OK")
            wait_range_migration(cb2, ca, slot, slot, a_id)
            assert_idx_pending(ca, "idx_r5d_anchor", "@tag:{r5danc}")
        finally:
            ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "0")

        for cli in (ca, cb2):
            assert wait_search_docs(cli, "idx_r5d_anchor", "@tag:{r5danc}", 1, timeout=15.0, allow_pending=True) == 1
            assert wait_search_docs(cli, "idx_r5d_h", "@tag:{r5d}", 1, timeout=15.0, allow_pending=True) == 1
            assert wait_search_docs(cli, "idx_r5d_j", "@cat:{r5d}", 1, timeout=15.0, allow_pending=True) == 1
            assert search_ids(cli, "idx_r5d_anchor", "@tag:{r5danc}") == {k_p0d_anc_one}
            assert search_ids(cli, "idx_r5d_h", "@tag:{r5d}") == {k_p0d_h_four}
            assert search_ids(cli, "idx_r5d_j", "@cat:{r5d}") == {k_p0d_j_four}
        ca.execute_command("FT.DROPINDEX", "idx_r5d_h", "DD")
        ca.execute_command("FT.DROPINDEX", "idx_r5d_j", "DD")
        ca.execute_command("FT.DROPINDEX", "idx_r5d_anchor", "DD")
        assert [ca.exists(k) for k in (k_p0d_h_old, k_p0d_h_one, k_p0d_h_four)] == [1, 1, 0], "12d HASH DD mismatch"
        assert [ca.exists(k) for k in (k_p0d_j_old, k_p0d_j_one, k_p0d_j_four)] == [1, 1, 0], "12d JSON DD mismatch"
        assert [ca.exists(k) for k in (k_p0d_anc_old, k_p0d_anc_one)] == [1, 0], "12d anchor DD mismatch"
        print("PASS [12/13]: Drop+recreate while pending (re-export, BGREWRITEAOF+restart & dual-primary incr-AOF cold-start before/after pending) isolated old members; DD [1,1,0]")

        # Stage 13 (Round 4 P1): Partial-overlap split & multi-job merge across adjacent slots 13362 & 13363!
        adj_slot = slot + 1
        adj_tag = "{t21948}"
        assert key_slot(adj_tag) == adj_slot, f"Expected {adj_tag} to hash to {adj_slot}, got {key_slot(adj_tag)}"
        assert slot_owner(ca, slot) == a_id and slot_owner(ca, adj_slot) == a_id

        # 13a: Migrate [13362, 13363] together A->B2 while pending, then re-export ONLY 13362 B2->A!
        s1_h_old, s1_h_one = f"{TAG}:r4s1h:old", f"{TAG}:r4s1h:one"
        s2_h_old, s2_h_one = f"{adj_tag}:r4s1h:old", f"{adj_tag}:r4s1h:one"
        s1_j_old, s1_j_one = f"{TAG}:r4s1j:old", f"{TAG}:r4s1j:one"
        s2_j_old, s2_j_one = f"{adj_tag}:r4s1j:old", f"{adj_tag}:r4s1j:one"
        ca.hset(s1_h_old, mapping={"title": "s1 old h", "tag": "r4s1"})
        ca.hset(s2_h_old, mapping={"title": "s2 old h", "tag": "r4s1"})
        ca.execute_command("JSON.SET", s1_j_old, "$", '{"title":"s1 old j","cat":"r4s1"}')
        ca.execute_command("JSON.SET", s2_j_old, "$", '{"title":"s2 old j","cat":"r4s1"}')
        ca.execute_command(
            "FT.CREATE", "idx_r4s1_h", "ON", "HASH", "PREFIX", "2", f"{TAG}:r4s1h:", f"{adj_tag}:r4s1h:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_r4s1_j", "ON", "JSON", "PREFIX", "2", f"{TAG}:r4s1j:", f"{adj_tag}:r4s1j:", "SKIPINITIALSCAN",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
        )
        ca.hset(s1_h_one, mapping={"title": "s1 one h", "tag": "r4s1"})
        ca.hset(s2_h_one, mapping={"title": "s2 one h", "tag": "r4s1"})
        ca.execute_command("JSON.SET", s1_j_one, "$", '{"title":"s1 one j","cat":"r4s1"}')
        ca.execute_command("JSON.SET", s2_j_one, "$", '{"title":"s2 one j","cat":"r4s1"}')
        assert search_ids(ca, "idx_r4s1_h", "@tag:{r4s1}") == {s1_h_one, s2_h_one}
        assert search_ids(ca, "idx_r4s1_j", "@cat:{r4s1}") == {s1_j_one, s2_j_one}

        ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "1")
        try:
            assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(adj_slot), "NODE", b2_id) in (b"OK", "OK")
            wait_range_migration(ca, cb2, slot, adj_slot, b2_id)
            assert_idx_pending(cb2, "idx_r4s1_h", "@tag:{r4s1}")
            assert_idx_pending(cb2, "idx_r4s1_j", "@cat:{r4s1}")
            # Re-export ONLY slot 13362 back B2 -> A (leaving 13363 pending on B2!)
            assert cb2.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", a_id) in (b"OK", "OK")
            wait_range_migration(cb2, ca, slot, slot, a_id)
            # BOTH A (13362) and B2 (13363) must remain pending and reject DD!
            assert_idx_pending(ca, "idx_r4s1_h", "@tag:{r4s1}")
            assert_idx_pending(cb2, "idx_r4s1_j", "@cat:{r4s1}")
            assert_dd_rejected(cb2, "idx_r4s1_h")
            assert_dd_rejected(ca, "idx_r4s1_j")
        finally:
            ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "0")

        for cli in (ca, cb2):
            assert wait_search_docs(cli, "idx_r4s1_h", "@tag:{r4s1}", 2, timeout=15.0, allow_pending=True) == 2
            assert wait_search_docs(cli, "idx_r4s1_j", "@cat:{r4s1}", 2, timeout=15.0, allow_pending=True) == 2
            assert search_ids(cli, "idx_r4s1_h", "@tag:{r4s1}") == {s1_h_one, s2_h_one}
            assert search_ids(cli, "idx_r4s1_j", "@cat:{r4s1}") == {s1_j_one, s2_j_one}
        cb2.execute_command("FT.DROPINDEX", "idx_r4s1_h", "DD")
        ca.execute_command("FT.DROPINDEX", "idx_r4s1_j", "DD")
        assert [ca.exists(s1_h_old), ca.exists(s1_h_one)] == [1, 0], "13a slot1 HASH DD mismatch"
        assert [cb2.exists(s2_h_old), cb2.exists(s2_h_one)] == [1, 0], "13a slot2 HASH DD mismatch"
        assert [ca.exists(s1_j_old), ca.exists(s1_j_one)] == [1, 0], "13a slot1 JSON DD mismatch"
        assert [cb2.exists(s2_j_old), cb2.exists(s2_j_one)] == [1, 0], "13a slot2 JSON DD mismatch"

        # 13b: Migrate 13362 A->B2 and 13363 A->B2 SEPARATELY while pending, then re-export [13362, 13363] TOGETHER B2->A!
        assert cb2.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(adj_slot), str(adj_slot), "NODE", a_id) in (b"OK", "OK")
        wait_range_migration(cb2, ca, adj_slot, adj_slot, a_id)

        m1_h_old, m1_h_one = f"{TAG}:r4s2h:old", f"{TAG}:r4s2h:one"
        m2_h_old, m2_h_one = f"{adj_tag}:r4s2h:old", f"{adj_tag}:r4s2h:one"
        m1_j_old, m1_j_one = f"{TAG}:r4s2j:old", f"{TAG}:r4s2j:one"
        m2_j_old, m2_j_one = f"{adj_tag}:r4s2j:old", f"{adj_tag}:r4s2j:one"
        ca.hset(m1_h_old, mapping={"title": "m1 old h", "tag": "r4s2"})
        ca.hset(m2_h_old, mapping={"title": "m2 old h", "tag": "r4s2"})
        ca.execute_command("JSON.SET", m1_j_old, "$", '{"title":"m1 old j","cat":"r4s2"}')
        ca.execute_command("JSON.SET", m2_j_old, "$", '{"title":"m2 old j","cat":"r4s2"}')
        ca.execute_command(
            "FT.CREATE", "idx_r4s2_h", "ON", "HASH", "PREFIX", "2", f"{TAG}:r4s2h:", f"{adj_tag}:r4s2h:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_r4s2_j", "ON", "JSON", "PREFIX", "2", f"{TAG}:r4s2j:", f"{adj_tag}:r4s2j:", "SKIPINITIALSCAN",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
        )
        ca.hset(m1_h_one, mapping={"title": "m1 one h", "tag": "r4s2"})
        ca.hset(m2_h_one, mapping={"title": "m2 one h", "tag": "r4s2"})
        ca.execute_command("JSON.SET", m1_j_one, "$", '{"title":"m1 one j","cat":"r4s2"}')
        ca.execute_command("JSON.SET", m2_j_one, "$", '{"title":"m2 one j","cat":"r4s2"}')
        assert search_ids(ca, "idx_r4s2_h", "@tag:{r4s2}") == {m1_h_one, m2_h_one}
        assert search_ids(ca, "idx_r4s2_j", "@cat:{r4s2}") == {m1_j_one, m2_j_one}

        ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "1")
        try:
            assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b2_id) in (b"OK", "OK")
            wait_range_migration(ca, cb2, slot, slot, b2_id)
            assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(adj_slot), str(adj_slot), "NODE", b2_id) in (b"OK", "OK")
            wait_range_migration(ca, cb2, adj_slot, adj_slot, b2_id)
            assert_idx_pending(cb2, "idx_r4s2_h", "@tag:{r4s2}")
            assert_idx_pending(cb2, "idx_r4s2_j", "@cat:{r4s2}")
            # Re-export BOTH slots together B2 -> A (merging two pending upstream jobs!)
            assert cb2.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(adj_slot), "NODE", a_id) in (b"OK", "OK")
            wait_range_migration(cb2, ca, slot, adj_slot, a_id)
            assert_idx_pending(ca, "idx_r4s2_h", "@tag:{r4s2}")
            assert_idx_pending(ca, "idx_r4s2_j", "@cat:{r4s2}")
            assert_dd_rejected(cb2, "idx_r4s2_h")
            assert_dd_rejected(ca, "idx_r4s2_j")
        finally:
            ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "0")

        for cli in (ca, cb2):
            assert wait_search_docs(cli, "idx_r4s2_h", "@tag:{r4s2}", 2, timeout=15.0, allow_pending=True) == 2
            assert wait_search_docs(cli, "idx_r4s2_j", "@cat:{r4s2}", 2, timeout=15.0, allow_pending=True) == 2
            assert search_ids(cli, "idx_r4s2_h", "@tag:{r4s2}") == {m1_h_one, m2_h_one}
            assert search_ids(cli, "idx_r4s2_j", "@cat:{r4s2}") == {m1_j_one, m2_j_one}
        cb2.execute_command("FT.DROPINDEX", "idx_r4s2_h", "DD")
        ca.execute_command("FT.DROPINDEX", "idx_r4s2_j", "DD")
        assert [ca.exists(m1_h_old), ca.exists(m1_h_one)] == [1, 0], "13b slot1 HASH DD mismatch"
        assert [ca.exists(m2_h_old), ca.exists(m2_h_one)] == [1, 0], "13b slot2 HASH DD mismatch"
        assert [ca.exists(m1_j_old), ca.exists(m1_j_one)] == [1, 0], "13b slot1 JSON DD mismatch"
        assert [ca.exists(m2_j_old), ca.exists(m2_j_one)] == [1, 0], "13b slot2 JSON DD mismatch"

        # 13c (Round 6 P0 — NO fault injection!): Whole-range import [13362,13363] A->B2,
        # partial export [13363] B2->A, then incremental AOF restart of B2 (NO BGREWRITEAOF!).
        # Verify BOTH empty-index case AND non-empty + post-import live write case!
        # 13c-1: Empty indexes
        p6_h1_old, p6_h2_old = f"multi6e:{TAG}:old", f"multi6e:{adj_tag}:old"
        p6_j1_old, p6_j2_old = f"json6e:{TAG}:old", f"json6e:{adj_tag}:old"
        ca.hset(p6_h1_old, mapping={"title": "p6e old h1", "tag": "r6e"})
        ca.hset(p6_h2_old, mapping={"title": "p6e old h2", "tag": "r6e"})
        ca.execute_command("JSON.SET", p6_j1_old, "$", '{"title":"p6e old j1","cat":"r6e"}')
        ca.execute_command("JSON.SET", p6_j2_old, "$", '{"title":"p6e old j2","cat":"r6e"}')
        ca.execute_command(
            "FT.CREATE", "idx_r6e_h", "ON", "HASH", "PREFIX", "1", "multi6e:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_r6e_j", "ON", "JSON", "PREFIX", "1", "json6e:", "SKIPINITIALSCAN",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
        )
        assert search_ids(ca, "idx_r6e_h", "@tag:{r6e}") == set()
        assert search_ids(ca, "idx_r6e_j", "@cat:{r6e}") == set()

        assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(adj_slot), "NODE", b2_id) in (b"OK", "OK")
        wait_range_migration(ca, cb2, slot, adj_slot, b2_id)
        assert cb2.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(adj_slot), str(adj_slot), "NODE", a_id) in (b"OK", "OK")
        wait_range_migration(cb2, ca, adj_slot, adj_slot, a_id)
        assert search_ids(cb2, "idx_r6e_h", "@tag:{r6e}") == set()
        assert search_ids(cb2, "idx_r6e_j", "@cat:{r6e}") == set()

        # Restart B2 from incremental AOF (NO BGREWRITEAOF!)
        cb2.close()
        clients.remove(cb2)
        stop_node(proc_b2)
        procs.remove(proc_b2)
        proc_b2 = start_node(cmd_b2, pb2, dir_b2)
        procs.append(proc_b2)
        cb2 = node_client(host="127.0.0.1", port=pb2, protocol=2)
        clients.append(cb2)
        wait_cluster_ready([ca, cb, cb2], expected_nodes=3)
        for cli in (ca, cb2):
            assert wait_search_docs(cli, "idx_r6e_h", "@tag:{r6e}", 0, timeout=10.0) == 0
            assert wait_search_docs(cli, "idx_r6e_j", "@cat:{r6e}", 0, timeout=10.0) == 0
            assert search_ids(cli, "idx_r6e_h", "@tag:{r6e}") == set()
            assert search_ids(cli, "idx_r6e_j", "@cat:{r6e}") == set()
        cb2.execute_command("FT.DROPINDEX", "idx_r6e_h", "DD")
        ca.execute_command("FT.DROPINDEX", "idx_r6e_j", "DD")
        assert [cb2.exists(p6_h1_old), ca.exists(p6_h2_old)] == [1, 1], "13c-1 empty HASH DD deleted old keys!"
        assert [cb2.exists(p6_j1_old), ca.exists(p6_j2_old)] == [1, 1], "13c-1 empty JSON DD deleted old keys!"

        # 13c-2: Non-empty indexes + post-import live write on B2 before partial export & incr-AOF restart
        assert cb2.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", a_id) in (b"OK", "OK")
        wait_range_migration(cb2, ca, slot, slot, a_id)
        p6n_h1_old, p6n_h1_one, p6n_h1_post = f"multi6n:{TAG}:old", f"multi6n:{TAG}:one", f"multi6n:{TAG}:post"
        p6n_h2_old, p6n_h2_one = f"multi6n:{adj_tag}:old", f"multi6n:{adj_tag}:one"
        p6n_j1_old, p6n_j1_one, p6n_j1_post = f"json6n:{TAG}:old", f"json6n:{TAG}:one", f"json6n:{TAG}:post"
        p6n_j2_old, p6n_j2_one = f"json6n:{adj_tag}:old", f"json6n:{adj_tag}:one"
        ca.hset(p6n_h1_old, mapping={"title": "p6n old h1", "tag": "r6n"})
        ca.hset(p6n_h2_old, mapping={"title": "p6n old h2", "tag": "r6n"})
        ca.execute_command("JSON.SET", p6n_j1_old, "$", '{"title":"p6n old j1","cat":"r6n"}')
        ca.execute_command("JSON.SET", p6n_j2_old, "$", '{"title":"p6n old j2","cat":"r6n"}')
        ca.execute_command(
            "FT.CREATE", "idx_r6n_h", "ON", "HASH", "PREFIX", "1", "multi6n:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_r6n_j", "ON", "JSON", "PREFIX", "1", "json6n:", "SKIPINITIALSCAN",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
        )
        ca.hset(p6n_h1_one, mapping={"title": "p6n one h1", "tag": "r6n"})
        ca.hset(p6n_h2_one, mapping={"title": "p6n one h2", "tag": "r6n"})
        ca.execute_command("JSON.SET", p6n_j1_one, "$", '{"title":"p6n one j1","cat":"r6n"}')
        ca.execute_command("JSON.SET", p6n_j2_one, "$", '{"title":"p6n one j2","cat":"r6n"}')
        assert search_ids(ca, "idx_r6n_h", "@tag:{r6n}") == {p6n_h1_one, p6n_h2_one}
        assert search_ids(ca, "idx_r6n_j", "@cat:{r6n}") == {p6n_j1_one, p6n_j2_one}

        assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(adj_slot), "NODE", b2_id) in (b"OK", "OK")
        wait_range_migration(ca, cb2, slot, adj_slot, b2_id)
        cb2.hset(p6n_h1_post, mapping={"title": "p6n post h1", "tag": "r6n"})
        cb2.execute_command("JSON.SET", p6n_j1_post, "$", '{"title":"p6n post j1","cat":"r6n"}')
        assert cb2.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(adj_slot), str(adj_slot), "NODE", a_id) in (b"OK", "OK")
        wait_range_migration(cb2, ca, adj_slot, adj_slot, a_id)

        cb2.close()
        clients.remove(cb2)
        stop_node(proc_b2)
        procs.remove(proc_b2)
        proc_b2 = start_node(cmd_b2, pb2, dir_b2)
        procs.append(proc_b2)
        cb2 = node_client(host="127.0.0.1", port=pb2, protocol=2)
        clients.append(cb2)
        wait_cluster_ready([ca, cb, cb2], expected_nodes=3)
        for cli in (ca, cb2):
            assert wait_search_docs(cli, "idx_r6n_h", "@tag:{r6n}", 3, timeout=10.0) == 3
            assert wait_search_docs(cli, "idx_r6n_j", "@cat:{r6n}", 3, timeout=10.0) == 3
            assert search_ids(cli, "idx_r6n_h", "@tag:{r6n}") == {p6n_h1_one, p6n_h1_post, p6n_h2_one}
            assert search_ids(cli, "idx_r6n_j", "@cat:{r6n}") == {p6n_j1_one, p6n_j1_post, p6n_j2_one}
        cb2.execute_command("FT.DROPINDEX", "idx_r6n_h", "DD")
        ca.execute_command("FT.DROPINDEX", "idx_r6n_j", "DD")
        assert [cb2.exists(p6n_h1_old), cb2.exists(p6n_h1_one), cb2.exists(p6n_h1_post)] == [1, 0, 0], "13c-2 B2 HASH DD mismatch"
        assert [ca.exists(p6n_h2_old), ca.exists(p6n_h2_one)] == [1, 0], "13c-2 A HASH DD mismatch"
        assert [cb2.exists(p6n_j1_old), cb2.exists(p6n_j1_one), cb2.exists(p6n_j1_post)] == [1, 0, 0], "13c-2 B2 JSON DD mismatch"
        assert [ca.exists(p6n_j2_old), ca.exists(p6n_j2_one)] == [1, 0], "13c-2 A JSON DD mismatch"

        # 13d (Round 6 P1): Synced slot (13362) + pending slot (13363) merged B2->A, then
        # pending slot (13363) split back A->B2 -> remaining synced slot (13362) on A MUST
        # immediately finalize (not stay pending with 0 upstreams!), and survive incr-AOF restart!
        assert cb2.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", a_id) in (b"OK", "OK")
        wait_range_migration(cb2, ca, slot, slot, a_id)
        p6d_h1_old, p6d_h1_one = f"multi6d:{TAG}:old", f"multi6d:{TAG}:one"
        p6d_h2_old, p6d_h2_one = f"multi6d:{adj_tag}:old", f"multi6d:{adj_tag}:one"
        p6d_j1_old, p6d_j1_one = f"json6d:{TAG}:old", f"json6d:{TAG}:one"
        p6d_j2_old, p6d_j2_one = f"json6d:{adj_tag}:old", f"json6d:{adj_tag}:one"
        ca.hset(p6d_h1_old, mapping={"title": "p6d old h1", "tag": "r6d"})
        ca.hset(p6d_h2_old, mapping={"title": "p6d old h2", "tag": "r6d"})
        ca.execute_command("JSON.SET", p6d_j1_old, "$", '{"title":"p6d old j1","cat":"r6d"}')
        ca.execute_command("JSON.SET", p6d_j2_old, "$", '{"title":"p6d old j2","cat":"r6d"}')
        ca.execute_command(
            "FT.CREATE", "idx_r6d_h", "ON", "HASH", "PREFIX", "1", "multi6d:", "SKIPINITIALSCAN",
            "SCHEMA", "title", "TEXT", "tag", "TAG",
        )
        ca.execute_command(
            "FT.CREATE", "idx_r6d_j", "ON", "JSON", "PREFIX", "1", "json6d:", "SKIPINITIALSCAN",
            "SCHEMA", "$.title", "AS", "title", "TEXT", "$.cat", "AS", "cat", "TAG",
        )
        ca.hset(p6d_h1_one, mapping={"title": "p6d one h1", "tag": "r6d"})
        ca.hset(p6d_h2_one, mapping={"title": "p6d one h2", "tag": "r6d"})
        ca.execute_command("JSON.SET", p6d_j1_one, "$", '{"title":"p6d one j1","cat":"r6d"}')
        ca.execute_command("JSON.SET", p6d_j2_one, "$", '{"title":"p6d one j2","cat":"r6d"}')
        assert search_ids(ca, "idx_r6d_h", "@tag:{r6d}") == {p6d_h1_one, p6d_h2_one}
        assert search_ids(ca, "idx_r6d_j", "@cat:{r6d}") == {p6d_j1_one, p6d_j2_one}

        # Step 1: Migrate 13362 cleanly A -> B2
        assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(slot), "NODE", b2_id) in (b"OK", "OK")
        wait_range_migration(ca, cb2, slot, slot, b2_id)
        assert wait_search_docs(cb2, "idx_r6d_h", "@tag:{r6d}", 2) == 2
        assert wait_search_docs(cb2, "idx_r6d_j", "@cat:{r6d}", 2) == 2

        # Step 2: Enable FAIL_SKIP_SYNC=1 on A, migrate 13363 A -> B2 (pending), merge [13362,13363] B2 -> A,
        #         then split ONLY 13363 back A -> B2!
        ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "1")
        try:
            assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(adj_slot), str(adj_slot), "NODE", b2_id) in (b"OK", "OK")
            wait_range_migration(ca, cb2, adj_slot, adj_slot, b2_id)
            assert_idx_pending(cb2, "idx_r6d_h", "@tag:{r6d}")
            assert_idx_pending(cb2, "idx_r6d_j", "@cat:{r6d}")
            assert cb2.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(slot), str(adj_slot), "NODE", a_id) in (b"OK", "OK")
            wait_range_migration(cb2, ca, slot, adj_slot, a_id)
            assert_idx_pending(ca, "idx_r6d_h", "@tag:{r6d}")
            assert ca.execute_command("CLUSTER", "MIGRATESLOTS", "SLOTSRANGE", str(adj_slot), str(adj_slot), "NODE", b2_id) in (b"OK", "OK")
            wait_range_migration(ca, cb2, adj_slot, adj_slot, b2_id)
        finally:
            ca.execute_command("FT._DEBUG", "CLUSTER", "FAIL_SKIP_SYNC", "0")

        for cli in (ca, cb2):
            assert wait_search_docs(cli, "idx_r6d_h", "@tag:{r6d}", 2, timeout=15.0, allow_pending=True) == 2
            assert wait_search_docs(cli, "idx_r6d_j", "@cat:{r6d}", 2, timeout=15.0, allow_pending=True) == 2
            assert search_ids(cli, "idx_r6d_h", "@tag:{r6d}") == {p6d_h1_one, p6d_h2_one}
            assert search_ids(cli, "idx_r6d_j", "@cat:{r6d}") == {p6d_j1_one, p6d_j2_one}

        # Also restart A from incremental AOF (NO BGREWRITEAOF!) to verify combined P0+P1 persistence!
        ca.close()
        clients.remove(ca)
        stop_node(proc_a)
        procs.remove(proc_a)
        proc_a = start_node(cmd_a, pa, dir_a)
        procs.append(proc_a)
        ca = node_client(host="127.0.0.1", port=pa, protocol=2)
        clients.append(ca)
        wait_cluster_ready([ca, cb, cb2], expected_nodes=3)
        for cli in (ca, cb2):
            assert wait_search_docs(cli, "idx_r6d_h", "@tag:{r6d}", 2, timeout=10.0) == 2
            assert wait_search_docs(cli, "idx_r6d_j", "@cat:{r6d}", 2, timeout=10.0) == 2
            assert search_ids(cli, "idx_r6d_h", "@tag:{r6d}") == {p6d_h1_one, p6d_h2_one}
            assert search_ids(cli, "idx_r6d_j", "@cat:{r6d}") == {p6d_j1_one, p6d_j2_one}
        cb2.execute_command("FT.DROPINDEX", "idx_r6d_h", "DD")
        ca.execute_command("FT.DROPINDEX", "idx_r6d_j", "DD")
        assert [ca.exists(p6d_h1_old), ca.exists(p6d_h1_one)] == [1, 0], "13d A HASH DD mismatch"
        assert [cb2.exists(p6d_h2_old), cb2.exists(p6d_h2_one)] == [1, 0], "13d B2 HASH DD mismatch"
        assert [ca.exists(p6d_j1_old), ca.exists(p6d_j1_one)] == [1, 0], "13d A JSON DD mismatch"
        assert [cb2.exists(p6d_j2_old), cb2.exists(p6d_j2_one)] == [1, 0], "13d B2 JSON DD mismatch"
        print("PASS [13/13]: Partial-split, multi-job merge, fault-free split+incr-AOF restart (empty & non-empty+post) & synced+pending merge-split all passed + DD [1,0]")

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
