"""Concurrent worker pool (write workers + replica read workers) with pause/resume."""

from __future__ import annotations

import collections
import json
import random
import threading
import time
from contextlib import contextmanager
from typing import Dict, List, Optional, Tuple

import redis

from ..cluster_topology import ClusterTopology
from ..config import SoakConfig
from ..outage_guard import direct
from ..shadow.model import OpJournal, ShadowModel, make_vec_bytes
from ..topology import BaseTopology, MasterReplicaTopology
from .bitmap_wl import step_bitmap, step_bitmap_read
from .bloom_wl import step_bloom
from .cms_redirect import VerifiedCMSPrecheck, verify_precheck
from .graph_wl import step_graph, step_graph_read
from .json_redirect import VerifiedJSONRedirect, verify_redirect
from .json_wl import step_json
from .noise_wl import step_noise
from .search_wl import CATS, WORDS, step_cluster_search_read, step_search_read, step_search_write
from .state_wl import CRDT_TYPES, FAMILIES, read_control, step_state
from .timeseries_wl import step_timeseries, step_timeseries_read


# Errors that are expected during specific chaos phases (OOM, LOADING, failover/restart, slot migrate)
BENIGN_ERROR_SUBSTRINGS = (
    "LOADING Redis is loading",
    "READONLY You can't write against a read only replica",
    "non scaling filter is full",
    "filter expansion failed",
    "cursor not found",
    "Cursor not found",
    "ERR not found",
    "item not found",
    "key does not exist",
    "Key does not exist",
    "no such key",
    "BUSY",
    "MOVED",
    "ASK",
    "TRYAGAIN",
    "CROSSSLOT",
    "Timestamp is older than retention",
    "Timestamp must be equal to or higher than",
    "compaction rule already exists",
    "edge not found",
    "node not found",
    "already expired",
    "invalid temporal window",
)

TRANSIENT_CHAOS_SUBSTRINGS = (
    "CLUSTERDOWN",
    "Cluster down",
    "ClusterDown",
    "cluster is down",
    "Connection closed",
    "Connection refused",
    "Connection reset",
    "DISCONNECTED:",  # shard RPC disconnected during an injected outage
    "Broken pipe",
    "RPC failed",
    "RPC timeout",
    "peer unavailable",
    "shard unavailable",
    "Shard unavailable",
    "unavailable",
    "timed out",
    "Timeout",
)


class LatencyTracker:
    """Lightweight reservoir-based latency tracker per command family."""

    def __init__(self, max_samples: int = 4096):
        self._lock = threading.Lock()
        self._max = max_samples
        self._samples: Dict[str, List[float]] = collections.defaultdict(list)
        self._counts: Dict[str, int] = collections.Counter()
        self._errors: Dict[str, int] = collections.Counter()

    def record(self, family: str, elapsed_ms: float) -> None:
        with self._lock:
            self._counts[family] += 1
            buf = self._samples[family]
            if len(buf) < self._max:
                buf.append(elapsed_ms)
            else:
                idx = self._counts[family] % self._max
                buf[idx] = elapsed_ms

    def record_error(self, label: str) -> None:
        with self._lock:
            self._errors[label] += 1

    def total_ops(self) -> int:
        with self._lock:
            return sum(self._counts.values())

    def cycle_counts(self):
        with self._lock:
            return {
                "queue": self._counts["queue.cycle"],
                "ratelimit": self._counts["ratelimit.cycle"],
                "crdt": sum(self._counts[f"crdt.{kind}.cycle"] for kind in CRDT_TYPES),
            }

    def require_progress(self, before):
        counts = self.cycle_counts()
        missing = [name for name in FAMILIES if counts[name] <= before.get(name, 0)]
        if missing:
            raise AssertionError(f"No completed workload cycles for {missing}: {counts}")
        if not before:
            with self._lock:
                missing_types = [kind for kind in CRDT_TYPES if not self._counts[f"crdt.{kind}.cycle"]]
            if missing_types:
                raise AssertionError(f"No completed CRDT cycles for {missing_types}")
        return counts

    def summary(self) -> Dict[str, Dict[str, float]]:
        out: Dict[str, Dict[str, float]] = {}
        with self._lock:
            for fam, buf in sorted(self._samples.items()):
                if not buf:
                    continue
                s = sorted(buf)
                n = len(s)
                out[fam] = {
                    "count": float(self._counts[fam]),
                    "p50_ms": s[int(n * 0.50)],
                    "p99_ms": s[min(n - 1, int(n * 0.99))],
                    "max_ms": s[-1],
                }
        return out

    def error_counts(self) -> Dict[str, int]:
        with self._lock:
            return dict(self._errors)


class _PrimaryReader:
    """A worker's direct read route. Never reconnect a command across a role change."""

    def __init__(self, pool, node, worker):
        self.pool = pool
        self.node = node
        self.process = node.proc
        self.worker = worker
        self.client = None

    def execute_command(self, command, *args):
        start = time.monotonic_ns()
        try:
            # Keep other shards and the independent RedisCluster write path live
            # while this node is down. Check the route after opening the socket.
            if self.client is None:
                self.client = direct(self.node.port, timeout=5.0)
            if self.process is not self.node.proc or self.node not in self.pool.topo.primary_nodes():
                raise redis.ConnectionError("cluster read coordinator changed before dispatch")
            return self.client.execute_command(command, *args)
        except redis.RedisError as exc:
            end = time.monotonic_ns()
            ports = [n.port for n in self.pool.topo.primary_nodes()]
            self.pool.journal.record(
                self.worker, command, f"port={self.node.port}",
                f"start_ns={start} end_ns={end} primaries={ports} "
                f"disruption={self.pool.allow_transient_disconnect} error={exc!r}",
            )
            raise

    def close(self):
        if self.client is not None:
            self.client.close()


class WorkerPool:
    """Runs concurrent master write/read workers and replica read-only workers."""

    def __init__(
        self,
        cfg: SoakConfig,
        topo: BaseTopology,
        shadow: ShadowModel,
        journal: OpJournal,
        latencies: LatencyTracker,
    ):
        self.cfg = cfg
        self.topo = topo
        self.shadow = shadow
        self.journal = journal
        self.latencies = latencies
        self._families = tuple(cfg.workload_weights)
        self._weights = tuple(cfg.workload_weights.values())

        self._stop_evt = threading.Event()
        self._run_evt = threading.Event()
        self._run_evt.set()
        self._pause_ack_lock = threading.Lock()
        self._in_flight = 0
        self._all_idle = threading.Condition(self._pause_ack_lock)

        self._threads: List[threading.Thread] = []
        self._fatal_lock = threading.Lock()
        self.fatal_error: Optional[Tuple[str, BaseException]] = None
        self.allow_transient_disconnect: bool = False
        self.outage_trace = None
        self.expect_memory_pressure = False
        self._replica_role_epoch = 0

    @contextmanager
    def replica_demotion(self):
        """Mark only the P5 REPLICAOF command that interrupts blocked reads."""
        # The chaos thread is the only writer. An odd epoch means a change
        # is in progress. A reply can arrive after REPLICAOF has returned.
        self._replica_role_epoch += 1
        try:
            yield
        finally:
            self._replica_role_epoch += 1

    def _interrupted_replica_read(self, exc: Exception, start_epoch: int) -> bool:
        return (
            isinstance(exc, redis.ResponseError)
            and str(exc) == "UNBLOCKED force unblock from blocking operation, instance state changed (master -> replica?)"
            and (start_epoch % 2 == 1 or start_epoch != self._replica_role_epoch)
        )

    def start(self) -> None:
        for wid in range(self.cfg.workers):
            proto = 3 if (wid % 2 == 0) else 2
            t = threading.Thread(
                target=self._master_worker,
                args=(wid, proto),
                name=f"soak-w{wid}-r{proto}",
                daemon=True,
            )
            self._threads.append(t)
            t.start()

        for rid in range(self.cfg.replica_readers):
            proto = 3 if (rid % 2 == 0) else 2
            t = threading.Thread(
                target=self._replica_worker,
                args=(rid, proto),
                name=f"soak-rep{rid}-r{proto}",
                daemon=True,
            )
            self._threads.append(t)
            t.start()

    def pause(self, timeout_sec: float = 15.0) -> None:
        self._run_evt.clear()
        deadline = time.monotonic() + timeout_sec
        with self._all_idle:
            while self._in_flight > 0:
                rem = deadline - time.monotonic()
                if rem <= 0:
                    raise TimeoutError(f"{self._in_flight} soak operations did not drain")
                self._all_idle.wait(timeout=min(0.2, rem))

    def resume(self) -> None:
        self._run_evt.set()

    def stop(self) -> None:
        self._stop_evt.set()
        self._run_evt.set()
        for t in self._threads:
            t.join(timeout=5.0)

    def _record_fatal(self, who: str, exc: BaseException) -> None:
        with self._fatal_lock:
            if self.fatal_error is None:
                self.fatal_error = (who, exc)
        self._stop_evt.set()

    def _step_pipeline_burst(self, conn: redis.Redis, rng: random.Random, wid: int) -> str:
        """Issue a 16..48 command pipeline burst across all 3 modules to saturate server & executor queues."""
        depth = rng.randint(16, 48)
        pipe = conn.pipeline(transaction=False)
        for j in range(depth):
            slot = rng.randrange(64)
            kind = j % 4
            if kind == 0:
                hk = f"hidx:evc:pipe:{wid}:{slot}"
                pipe.hset(
                    hk,
                    mapping={
                        "cat": CATS[slot % len(CATS)],
                        "price": str((slot * 31 + j) % 9000 + 1),
                        "title": f"{WORDS[slot % len(WORDS)]} pipe",
                        "loc": "1.00,1.00",
                    },
                )
                pipe.expire(hk, 20)
            elif kind == 1:
                jk = f"jidx:evc:pipe:{wid}:{slot}"
                pipe.execute_command(
                    "JSON.SET", jk, "$",
                    json.dumps({"tags": [CATS[slot % len(CATS)]], "price": (slot * 17) % 9000 + 1, "title": "pipe"}),
                )
                pipe.expire(jk, 20)
            elif kind == 2:
                bk = f"bf:evc:pipe:{wid}:{slot}"
                pipe.execute_command("BF.ADD", bk, f"p{wid}:{j}")
                pipe.expire(bk, 20)
            else:
                pipe.execute_command("FT.SEARCH", "idx_h", f"@cat:{{{CATS[slot % len(CATS)]}}}", "LIMIT", "0", "5", "NOCONTENT")
        pipe.execute()
        return "pipeline.burst"

    def _is_benign_error(self, exc: Exception) -> bool:
        if isinstance(exc, (redis.ConnectionError, redis.TimeoutError)):
            return self.allow_transient_disconnect
        msg = str(exc)
        if isinstance(exc, redis.ResponseError) and "maxmemory" in msg and "command not allowed" in msg.lower():
            return self.expect_memory_pressure
        if any(sub in msg for sub in BENIGN_ERROR_SUBSTRINGS):
            return True
        if self.allow_transient_disconnect and any(sub in msg for sub in TRANSIENT_CHAOS_SUBSTRINGS):
            return True
        return False

    def _mixed_step(self, conn, rng, wid, primaries=None):
        module = rng.choices(self._families, weights=self._weights)[0]
        if module in FAMILIES:
            return step_state(conn, self.shadow, self.journal, rng, wid, module, self.allow_transient_disconnect)
        args = (conn, self.cfg, self.shadow, self.journal, rng, wid, self.cfg.workers)
        if module in ("search", "timeseries"):
            read_conn = rng.choice(primaries) if primaries else None
            if self.outage_trace and module == "search":
                with self.outage_trace.request(conn, wid) as request:
                    return step_search_write(*args, read_conn=read_conn, trace=request)
            step = step_search_write if module == "search" else step_timeseries
            return step(*args, read_conn=read_conn)
        if module == "noise":
            return step_noise(conn, self.cfg, self.shadow, rng, wid, self.cfg.workers)
        step = {"json": step_json, "bloom": step_bloom, "bitmap": step_bitmap, "graph": step_graph}[module]
        if self.outage_trace and module in ("json", "bloom"):
            try:
                with self.outage_trace.request(conn, wid) as request:
                    return step(*args, trace=request)
            except redis.exceptions.MovedError as error:
                if not self.allow_transient_disconnect:
                    raise
                if request.cms_precheck:
                    verify_precheck(request, error)
                    raise VerifiedCMSPrecheck(str(error)) from error
                if not request.json_read:
                    raise
                # The original rejection is already recorded. Check the pre-read model
                # before this worker can issue another write to its key partition.
                verify_redirect(request, error)
                raise VerifiedJSONRedirect(str(error)) from error
        return step(*args)

    def _master_worker(self, wid: int, proto: int) -> None:
        if isinstance(self.topo, ClusterTopology):
            self._cluster_write_worker(wid)
            return
        rng = random.Random(self.cfg.seed + wid * 7919)
        conn: Optional[redis.Redis] = None
        cur_port = -1

        while not self._stop_evt.is_set():
            if not self._run_evt.is_set():
                time.sleep(0.05)
                continue

            with self._pause_ack_lock:
                if not self._run_evt.is_set():
                    continue
                self._in_flight += 1

            try:
                target_port = self.topo.master.port
                if conn is None or cur_port != target_port:
                    if conn is not None:
                        try:
                            conn.close()
                        except Exception:
                            pass
                    conn = self.topo.master.connect(protocol=proto, decode_responses=False, timeout=10.0)
                    cur_port = target_port

                t0 = time.monotonic()
                if rng.random() < 0.15:
                    fam = self._step_pipeline_burst(conn, rng, wid)
                else:
                    fam = self._mixed_step(conn, rng, wid)
                self.latencies.record(fam, (time.monotonic() - t0) * 1000.0)

            except AssertionError as ae:
                self._record_fatal(f"worker-{wid}", ae)
                break
            except Exception as exc:
                if self._is_benign_error(exc):
                    self.latencies.record_error(type(exc).__name__)
                    if isinstance(exc, (redis.ConnectionError, redis.TimeoutError)):
                        conn = None
                        time.sleep(0.1)
                else:
                    self._record_fatal(f"worker-{wid}", exc)
                    break
            finally:
                with self._pause_ack_lock:
                    self._in_flight -= 1
                    if self._in_flight == 0:
                        self._all_idle.notify_all()

        if conn is not None:
            try:
                conn.close()
            except Exception:
                pass

    def _replica_worker(self, rid: int, proto: int) -> None:
        if isinstance(self.topo, ClusterTopology):
            self._cluster_search_worker(rid)
            return
        rng = random.Random(self.cfg.seed + 10000 + rid * 104729)
        conn: Optional[redis.Redis] = None
        cur_port = -1

        while not self._stop_evt.is_set():
            if not self._run_evt.is_set():
                time.sleep(0.05)
                continue

            with self._pause_ack_lock:
                if not self._run_evt.is_set():
                    continue
                self._in_flight += 1

            start_epoch = self._replica_role_epoch
            try:
                target_port = self.topo.replica.port
                if conn is None or cur_port != target_port:
                    if conn is not None:
                        try:
                            conn.close()
                        except Exception:
                            pass
                    conn = self.topo.replica.connect(protocol=proto, decode_responses=False, timeout=10.0)
                    cur_port = target_port

                t0 = time.monotonic()
                rc_pick = rng.random()
                if rc_pick >= 0.82 and not self.shadow.allkeys_eviction_active and not self.allow_transient_disconnect:
                    fam = read_control(conn, rng)
                elif rc_pick < 0.18:
                    fam = "replica." + step_bitmap_read(conn, self.cfg, rng)
                elif rc_pick < 0.36:
                    fam = "replica." + step_timeseries_read(conn, self.cfg, rng)
                elif rc_pick < 0.54:
                    fam = "replica." + step_graph_read(conn, self.cfg, rng)
                else:
                    fam = "replica." + step_search_read(conn, self.cfg, rng)
                self.latencies.record(fam, (time.monotonic() - t0) * 1000.0)
            except AssertionError as ae:
                self._record_fatal(f"replica-reader-{rid}", ae)
                break
            except Exception as exc:
                # Replica may temporarily be loading/reconnecting during replication/failover chaos
                if self._interrupted_replica_read(exc, start_epoch):
                    self.latencies.record_error("replica.role_change_unblocked")
                elif self._is_benign_error(exc) or isinstance(exc, (redis.ConnectionError, redis.TimeoutError)):
                    self.latencies.record_error(f"replica.{type(exc).__name__}")
                else:
                    self._record_fatal(f"replica-reader-{rid}", exc)
                    break
                if conn is not None:
                    conn.close()
                    conn = None
                time.sleep(0.15)
            finally:
                with self._pause_ack_lock:
                    self._in_flight -= 1
                    if self._in_flight == 0:
                        self._all_idle.notify_all()

        if conn is not None:
            try:
                conn.close()
            except Exception:
                pass

    def _cluster_write_worker(self, wid: int) -> None:
        assert isinstance(self.topo, ClusterTopology)
        rng = random.Random(self.cfg.seed + wid * 7919)
        rc = None
        p_conns: List[_PrimaryReader] = []
        cur_ports: Tuple[int, ...] = ()

        def _close_all() -> None:
            nonlocal rc, p_conns
            if rc is not None:
                try:
                    rc.close()
                except Exception:
                    pass
                rc = None
            for c in p_conns:
                try:
                    c.close()
                except Exception:
                    pass
            p_conns = []

        while not self._stop_evt.is_set():
            if not self._run_evt.is_set():
                time.sleep(0.05)
                continue

            with self._pause_ack_lock:
                if not self._run_evt.is_set():
                    continue
                self._in_flight += 1

            try:
                primaries = self.topo.primary_nodes()
                ports = tuple(n.port for n in primaries)
                if rc is None or cur_ports != ports or len(p_conns) != len(primaries):
                    _close_all()
                    rc = self.topo.connect_cluster(decode_responses=False, timeout=5.0)
                    p_conns = [_PrimaryReader(self, n, f"w{wid}") for n in primaries]
                    cur_ports = ports

                t0 = time.monotonic()
                fam = self._mixed_step(rc, rng, wid, p_conns)
                self.latencies.record(fam, (time.monotonic() - t0) * 1000.0)
            except AssertionError as ae:
                self._record_fatal(f"cluster-worker-{wid}", ae)
                break
            except Exception as exc:
                if isinstance(exc, (VerifiedJSONRedirect, VerifiedCMSPrecheck)) or self._is_benign_error(exc):
                    self.latencies.record_error(type(exc).__name__)
                    _close_all()
                    time.sleep(0.1)
                else:
                    self._record_fatal(f"cluster-worker-{wid}", exc)
                    break
            finally:
                with self._pause_ack_lock:
                    self._in_flight -= 1
                    if self._in_flight == 0:
                        self._all_idle.notify_all()
        _close_all()

    def _cluster_search_worker(self, rid: int) -> None:
        assert isinstance(self.topo, ClusterTopology)
        rng = random.Random(self.cfg.seed + 10000 + rid * 104729)
        p_conns: List[_PrimaryReader] = []
        cur_ports: Tuple[int, ...] = ()

        def _close_conns() -> None:
            nonlocal p_conns
            for c in p_conns:
                try:
                    c.close()
                except Exception:
                    pass
            p_conns = []

        while not self._stop_evt.is_set():
            if not self._run_evt.is_set():
                time.sleep(0.05)
                continue

            with self._pause_ack_lock:
                if not self._run_evt.is_set():
                    continue
                self._in_flight += 1

            try:
                primaries = self.topo.primary_nodes()
                ports = tuple(n.port for n in primaries)
                if not p_conns or cur_ports != ports:
                    _close_conns()
                    p_conns = [_PrimaryReader(self, n, f"search{rid}") for n in primaries]
                    cur_ports = ports

                t0 = time.monotonic()
                fam = step_cluster_search_read(p_conns, self.cfg, rng)
                self.latencies.record(fam, (time.monotonic() - t0) * 1000.0)
            except AssertionError as ae:
                self._record_fatal(f"cluster-search-{rid}", ae)
                break
            except Exception as exc:
                if self._is_benign_error(exc):
                    self.latencies.record_error(f"cluster_read.{type(exc).__name__}")
                    _close_conns()
                    time.sleep(0.15)
                else:
                    self._record_fatal(f"cluster-search-{rid}", exc)
                    break
            finally:
                with self._pause_ack_lock:
                    self._in_flight -= 1
                    if self._in_flight == 0:
                        self._all_idle.notify_all()
        _close_conns()
