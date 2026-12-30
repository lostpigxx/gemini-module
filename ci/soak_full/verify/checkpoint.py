"""Quiesced checkpoint oracle: I1..I16 invariants + HNSW recall + leak regression."""

from __future__ import annotations

import dataclasses
import json
import random
import time
from typing import Dict, List, Optional, Tuple

import redis

from ..chaos.extreme import parse_ft_info
from ..cluster_topology import ClusterTopology, parse_kv_list
from ..config import SoakConfig
from ..shadow.model import ShadowModel, digest_obj, make_vec_bytes
from ..topology import BaseTopology, MasterReplicaTopology
from ..workload.state_wl import verify_controls
from ..workload.runner import WorkerPool


@dataclasses.dataclass
class CheckpointResult:
    label: str
    ts: float
    passed: bool
    checks: Dict[str, str]
    master_used_mb: float
    replica_used_mb: float
    error: Optional[str] = None


def _count_prefix_keys(r: redis.Redis, prefix: str) -> int:
    """Count live (non-expired) keys matching prefix (SCAN may include logically expired keys)."""
    cursor = 0
    total = 0
    while True:
        cursor, keys = r.scan(cursor=cursor, match=f"{prefix}*", count=500)
        if keys:
            pipe = r.pipeline(transaction=False)
            for k in keys:
                pipe.exists(k)
            total += sum(int(x) for x in pipe.execute())
        if cursor == 0:
            break
    return total


def _ft_total_docs(r: redis.Redis, idx: str) -> int:
    res = r.execute_command("FT.SEARCH", idx, "*", "LIMIT", "0", "0")
    return int(res[0])


class CheckpointVerifier:
    def __init__(
        self,
        cfg: SoakConfig,
        topo: BaseTopology,
        shadow: ShadowModel,
        pool: WorkerPool,
        rng: random.Random,
    ):
        self.cfg = cfg
        self.topo = topo
        self.shadow = shadow
        self.pool = pool
        self.rng = rng
        self.baseline_points: List[Tuple[float, float]] = []  # (elapsed_hours, used_mb)

    def run_checkpoint(self, label: str, full_scan: bool = False) -> CheckpointResult:
        if isinstance(self.topo, ClusterTopology):
            return self._run_cluster_checkpoint(label, full_scan=full_scan)
        checks: Dict[str, str] = {}
        self.pool.pause(timeout_sec=20.0)
        mc: Optional[redis.Redis] = None
        rc: Optional[redis.Redis] = None
        paused_server = False
        try:
            # I1: Process liveness + bug markers in logs
            for node in (self.topo.master, self.topo.replica):
                if not node.is_alive():
                    raise AssertionError(f"I1: {node.name} is not alive")
                bugs = node.check_log_for_bugs()
                if bugs:
                    raise AssertionError(f"I1: Bug markers in {node.name} log: {bugs[:3]}")
            checks["I1_alive"] = "PASS"

            mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
            rc = self.topo.replica.connect(decode_responses=False, timeout=20.0)

            # Quiesce master writes & wait for replica + lazyfree convergence
            mc.execute_command("CLIENT", "PAUSE", "30000", "WRITE")
            paused_server = True
            if not self.topo.wait_repl_synced(timeout_sec=30.0):
                raise AssertionError("I14: Replica failed to converge during quiesced checkpoint")
            self.topo.wait_lazyfree_drained(timeout_sec=20.0)

            checks["state_workloads"] = verify_controls(self.shadow, lambda key: (mc, rc))

            # I5: Master-Replica DEBUG DIGEST consistency
            m_dig = mc.execute_command("DEBUG", "DIGEST")
            r_dig = rc.execute_command("DEBUG", "DIGEST")
            if m_dig != r_dig:
                # Inspect exact diverging keys. Note: MBtdigest performs lazy Compress()
                # during read-only TDIGEST.QUANTILE on master, so internal centroid arrays
                # may differ from an unread replica while representing the same distribution.
                # Every non-MBtdigest key must match bit-for-bit; MBtdigest keys must match
                # semantically (MIN, MAX, median within tolerance).
                diffs: List[str] = []
                td_checked = 0
                m_keys = set(mc.keys("*"))
                r_keys = set(rc.keys("*"))
                for k in sorted(m_keys - r_keys):
                    # Master's dict may temporarily retain logically expired keys that RDB full-sync skipped
                    if mc.exists(k):
                        diffs.append(f"only_on_master:{k!r}")
                        if len(diffs) >= 10:
                            break
                for k in sorted(r_keys - m_keys):
                    if rc.exists(k):
                        diffs.append(f"only_on_replica:{k!r}")
                        if len(diffs) >= 10:
                            break
                for k in sorted(m_keys & r_keys):
                    md = mc.execute_command("DEBUG", "DIGEST-VALUE", k)
                    rd = rc.execute_command("DEBUG", "DIGEST-VALUE", k)
                    if md == rd:
                        continue
                    ktype = mc.type(k)
                    if ktype == b"MBtdigest":
                        m_min = float(mc.execute_command("TDIGEST.MIN", k))
                        r_min = float(rc.execute_command("TDIGEST.MIN", k))
                        m_max = float(mc.execute_command("TDIGEST.MAX", k))
                        r_max = float(rc.execute_command("TDIGEST.MAX", k))
                        m_q50 = float(mc.execute_command("TDIGEST.QUANTILE", k, 0.5)[0])
                        r_q50 = float(rc.execute_command("TDIGEST.QUANTILE", k, 0.5)[0])
                        span = max(1.0, abs(m_max - m_min))
                        if (
                            abs(m_min - r_min) > 1e-6
                            or abs(m_max - r_max) > 1e-6
                            or abs(m_q50 - r_q50) > 0.05 * span
                        ):
                            diffs.append(
                                f"td_semantic_diff:{k!r}(m={m_min}/{m_q50:.2f}/{m_max},r={r_min}/{r_q50:.2f}/{r_max})"
                            )
                        td_checked += 1
                    elif ktype == b"MBtopk---":
                        # HeavyKeeper uses probabilistic decay on ReplicateVerbatim;
                        # verify top-1 heavy hitter matches on master and replica.
                        m_top = mc.execute_command("TOPK.LIST", k)
                        r_top = rc.execute_command("TOPK.LIST", k)
                        if (not m_top) != (not r_top) or (m_top and m_top[0] != r_top[0]):
                            diffs.append(f"topk_semantic_diff:{k!r}(m={m_top[:2]},r={r_top[:2]})")
                        td_checked += 1
                    else:
                        diffs.append(f"val_diff:{k!r}(type={ktype!r})")
                    if len(diffs) >= 10:
                        break
                if diffs:
                    raise AssertionError(
                        f"I5: Master/Replica DEBUG DIGEST mismatch: {m_dig!r} != {r_dig!r}; diffs={diffs}"
                    )
                checks["I5_repl_digest"] = f"PASS (exact except {td_checked} tdigest lazy-compress OK)"
            else:
                checks["I5_repl_digest"] = "PASS"

            # I6: Search index consistency vs keyspace (Master & Replica).
            # Under CLIENT PAUSE WRITE, live key count can only decrease as TTLs elapse during
            # the SCAN window, so sandwich-bound [ks_after, ks_before] eliminates wall-clock
            # false positives while still catching any 1-doc index drift.
            for idx, pfx in [("idx_h", "hidx:"), ("idx_j", "jidx:"), ("idx_v", "vec:")]:
                ks_before = _count_prefix_keys(mc, pfx)
                m_cnt = _ft_total_docs(mc, idx)
                r_cnt = _ft_total_docs(rc, idx)
                if m_cnt != ks_before or r_cnt != m_cnt:
                    ks_after = _count_prefix_keys(mc, pfx)
                    if not (ks_after <= m_cnt <= ks_before):
                        raise AssertionError(
                            f"I6: Master {idx} doc count {m_cnt} outside live keyspace {pfx}* bounds [{ks_after}, {ks_before}]"
                        )
                    if not (ks_after <= r_cnt <= ks_before):
                        raise AssertionError(
                            f"I6: Replica {idx} doc count {r_cnt} outside live keyspace {pfx}* bounds [{ks_after}, {ks_before}]"
                        )
            # I6b: TAG + NUMERIC filtered query consistency (Master vs Replica)
            m_tag_cnt = int(mc.execute_command("FT.SEARCH", "idx_h", "@cat:{alpha} @price:[1 10000]", "LIMIT", "0", "0")[0])
            r_tag_cnt = int(rc.execute_command("FT.SEARCH", "idx_h", "@cat:{alpha} @price:[1 10000]", "LIMIT", "0", "0")[0])
            m_tag_only = int(mc.execute_command("FT.SEARCH", "idx_h", "@cat:{alpha}", "LIMIT", "0", "0")[0])
            if not (m_tag_cnt <= m_tag_only and abs(m_tag_cnt - r_tag_cnt) <= 2):
                raise AssertionError(
                    f"I6: TAG+NUMERIC query drift on idx_h: m_tag_num={m_tag_cnt}, r_tag_num={r_tag_cnt}, m_tag={m_tag_only}"
                )
            checks["I6_index_consistency"] = "PASS"

            # I3 / I4: Gold & sampled JSON + HASH verification
            json_recs = self.shadow.snapshot_by_module("json") + self.shadow.snapshot_by_module("json_idx")
            sample = json_recs if full_scan else self.rng.sample(json_recs, min(len(json_recs), self.cfg.verify_sample_size))
            for rec in sample:
                raw = mc.execute_command("JSON.GET", rec.key, "$")
                if raw is None:
                    if rec.key_class == "gold" and not self.shadow.allkeys_eviction_active:
                        raise AssertionError(f"I3: Gold JSON key missing at checkpoint: {rec.key}")
                    continue
                got = json.loads(raw)[0]
                if got.get("_k") != rec.key or got.get("_v") != rec.version:
                    raise AssertionError(
                        f"I4: JSON version/key mismatch on {rec.key}: got _v={got.get('_v')} expected={rec.version}"
                    )
                if rec.digest and digest_obj(got) != rec.digest:
                    raise AssertionError(f"I4: JSON digest mismatch on {rec.key}")

            hash_recs = self.shadow.snapshot_by_module("hash_idx")
            h_sample = hash_recs if full_scan else self.rng.sample(hash_recs, min(len(hash_recs), self.cfg.verify_sample_size))
            for rec in h_sample:
                hvals = mc.hmget(rec.key, "_k", "_v", "cat", "price")
                if all(v is None for v in hvals):
                    if rec.key_class == "gold" and not self.shadow.allkeys_eviction_active:
                        raise AssertionError(f"I3: Gold HASH key missing at checkpoint: {rec.key}")
                    continue
                got_k = hvals[0].decode() if isinstance(hvals[0], bytes) else str(hvals[0])
                got_v = int(hvals[1]) if hvals[1] is not None else -1
                if got_k != rec.key or got_v != rec.version:
                    raise AssertionError(
                        f"I4: HASH version/key mismatch on {rec.key}: got _k={got_k!r} _v={got_v} expected={rec.version}"
                    )
                exp_cat = rec.meta.get("cat")
                got_cat = hvals[2].decode() if isinstance(hvals[2], bytes) else str(hvals[2] or "")
                if exp_cat and got_cat != exp_cat:
                    raise AssertionError(f"I4: HASH cat mismatch on {rec.key}: got={got_cat!r} expected={exp_cat!r}")
            checks["I3_I4_json_hash"] = f"PASS (json={len(sample)}, hash={len(h_sample)})"

            # I8: Probabilistic structures (BF/CF zero false negatives, CMS, TopK, TDigest)
            bf_recs = self.shadow.snapshot_by_module("bf")
            bf_sample = bf_recs if full_scan else self.rng.sample(bf_recs, min(len(bf_recs), max(20, self.cfg.verify_sample_size // 4)))
            for rec in bf_sample:
                if not mc.exists(rec.key):
                    if rec.key_class == "gold" and not self.shadow.allkeys_eviction_active:
                        raise AssertionError(f"I3: Gold BF key missing: {rec.key}")
                    continue
                for item in rec.meta.get("items", []):
                    if mc.execute_command("BF.EXISTS", rec.key, item) != 1:
                        if rec.key_class == "gold" and not self.shadow.allkeys_eviction_active:
                            raise AssertionError(f"I8: BF false negative on gold {rec.key} item={item}")
                        if mc.exists(rec.key):
                            raise AssertionError(f"I8: BF false negative on live {rec.key} item={item}")
                        break

            sketch_checked = 0
            strict_sketch = self.cfg.profile not in ("crash-recovery", "cluster-failover")
            for rec in self.shadow.snapshot_by_module("cf")[:20]:
                if mc.exists(rec.key):
                    items_to_check = rec.meta.get("items", []) if strict_sketch else rec.meta.get("items", [])[:1]
                    for it in items_to_check:
                        if mc.execute_command("CF.EXISTS", rec.key, it) != 1 and mc.exists(rec.key):
                            raise AssertionError(f"I8: CF false negative on {rec.key} item={it}")
                    sketch_checked += 1
            for rec in self.shadow.snapshot_by_module("cms")[:20]:
                if mc.exists(rec.key):
                    q = int(mc.execute_command("CMS.QUERY", rec.key, "hot")[0])
                    min_exp = int(rec.meta.get("hot", 10)) if strict_sketch else 10
                    if q < min_exp:
                        raise AssertionError(f"I8: CMS undercount on {rec.key}: got {q} < {min_exp}")
                    sketch_checked += 1
            for rec in self.shadow.snapshot_by_module("topk")[:20]:
                if mc.exists(rec.key):
                    if int(mc.execute_command("TOPK.QUERY", rec.key, "elephant")[0]) != 1:
                        raise AssertionError(f"I8: TopK missing heavy hitter 'elephant' on {rec.key}")
                    sketch_checked += 1
            for rec in self.shadow.snapshot_by_module("tdigest")[:20]:
                if mc.exists(rec.key):
                    qs = [float(x) for x in mc.execute_command("TDIGEST.QUANTILE", rec.key, 0.1, 0.5, 0.9)]
                    if not (qs[0] <= qs[1] + 1e-6 and qs[1] <= qs[2] + 1e-6):
                        raise AssertionError(f"I8: TDigest non-monotonic quantiles on {rec.key}: {qs}")
                    sketch_checked += 1
            checks["I8_bloom"] = f"PASS (bf={len(bf_sample)}, sketches={sketch_checked})"

            # I7: HNSW vs FLAT recall@K check + vector index memory observation
            vec_cnt = _ft_total_docs(mc, "idx_v")
            if vec_cnt >= 10:
                k = min(self.cfg.hnsw_recall_k, vec_cnt)
                q_n = 10 if self.cfg.mode == "smoke" else 30
                recall_sum = 0.0
                for qi in range(q_n):
                    qb, _ = make_vec_bytes(f"recall:{label}:{qi}", 1, self.cfg.budget.vec_dim)
                    h_res = mc.execute_command(
                        "FT.SEARCH", "idx_v", f"*=>[KNN {k} @emb $q EF_RUNTIME 256]",
                        "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                    )
                    f_res = mc.execute_command("FT.SEARCH", "idx_vflat", f"*=>[KNN {k} @emb $q]", "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2")
                    h_ids = set(h_res[1:])
                    f_ids = set(f_res[1:])
                    # Ensure no deleted key is returned
                    for doc_id in h_ids:
                        if not mc.exists(doc_id):
                            raise AssertionError(f"I7: HNSW KNN returned deleted key {doc_id}")
                    if f_ids:
                        recall_sum += len(h_ids & f_ids) / float(len(f_ids))
                avg_recall = recall_sum / float(q_n)
                if avg_recall < self.cfg.min_recall_threshold:
                    raise AssertionError(
                        f"I7: HNSW recall@{k} degraded to {avg_recall:.3f} < {self.cfg.min_recall_threshold:.2f}"
                    )
                vinfo = parse_ft_info(mc.execute_command("FT.INFO", "idx_v"))
                vec_sz = vinfo.get("vector_index_sz_mb", b"0")
                if isinstance(vec_sz, bytes):
                    vec_sz = vec_sz.decode(errors="replace")
                checks["I7_knn_recall"] = f"PASS (recall@{k}={avg_recall:.3f}, vec_sz={vec_sz}MB)"
            else:
                checks["I7_knn_recall"] = "SKIP (<10 vecs)"

            m_mem = int(mc.info("memory").get("used_memory", 0)) / (1024.0 * 1024.0)
            r_mem = int(rc.info("memory").get("used_memory", 0)) / (1024.0 * 1024.0)
            return CheckpointResult(
                label=label,
                ts=time.time(),
                passed=True,
                checks=checks,
                master_used_mb=m_mem,
                replica_used_mb=r_mem,
            )
        except Exception as exc:
            return CheckpointResult(
                label=label,
                ts=time.time(),
                passed=False,
                checks=checks,
                master_used_mb=0.0,
                replica_used_mb=0.0,
                error=str(exc),
            )
        finally:
            if paused_server and mc is not None:
                try:
                    mc.execute_command("CLIENT", "UNPAUSE")
                except Exception:
                    pass
            if mc is not None:
                mc.close()
            if rc is not None:
                rc.close()
            self.pool.resume()

    def record_baseline(
        self,
        start_ts: float,
        is_warmup: bool = False,
        cleanup_ephemeral: bool = False,
    ) -> float:
        """Record steady-state dataset memory (summed across primaries) after draining lazyfree.

        When cleanup_ephemeral=True (multi-round leak regression per design §6.3), pauses workers
        and unlinks all tracked vol/evc/noise keys first so the baseline is not skewed by TTL churn.
        """
        used_mb = 0.0
        if cleanup_ephemeral:
            self.pool.pause(timeout_sec=20.0)
            try:
                ephemeral_keys = self.shadow.delete_classes(("vol", "evc", "noise"))
                if ephemeral_keys:
                    if isinstance(self.topo, ClusterTopology):
                        rc = self.topo.connect_cluster(decode_responses=False, timeout=20.0)
                        try:
                            for k in ephemeral_keys:
                                try:
                                    rc.unlink(k)
                                except Exception:
                                    pass
                        finally:
                            rc.close()
                    else:
                        mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
                        try:
                            for i in range(0, len(ephemeral_keys), 500):
                                mc.unlink(*ephemeral_keys[i : i + 500])
                        finally:
                            mc.close()
                self.topo.wait_lazyfree_drained()
                self.topo.wait_converged(timeout_sec=30.0)
                used_mb = self._measure_primary_dataset_mb()
            finally:
                self.pool.resume()
        else:
            self.topo.wait_lazyfree_drained()
            used_mb = self._measure_primary_dataset_mb()
        if not is_warmup:
            elapsed_h = max(1e-6, (time.time() - start_ts) / 3600.0)
            self.baseline_points.append((elapsed_h, used_mb))
        return used_mb

    def _measure_primary_dataset_mb(self) -> float:
        used_mb = 0.0
        for pnode in self.topo.primary_nodes():
            mc = pnode.connect(decode_responses=True, timeout=10.0)
            try:
                if pnode.is_jemalloc:
                    try:
                        mc.execute_command("MEMORY", "PURGE")
                    except Exception:
                        pass
                mem = mc.info("memory")
                used_mb += int(mem.get("used_memory_dataset", mem.get("used_memory", 0))) / (1024.0 * 1024.0)
            finally:
                mc.close()
        return used_mb

    def _check_pair_digest(self, mc: redis.Redis, rc: redis.Redis, pair_label: str) -> str:
        m_dig = mc.execute_command("DEBUG", "DIGEST")
        r_dig = rc.execute_command("DEBUG", "DIGEST")
        if m_dig == r_dig:
            return "PASS"
        diffs: List[str] = []
        td_checked = 0
        m_keys = set(mc.keys("*"))
        r_keys = set(rc.keys("*"))
        for k in sorted(m_keys - r_keys):
            if mc.exists(k):
                diffs.append(f"only_on_primary:{k!r}")
                if len(diffs) >= 10:
                    break
        for k in sorted(r_keys - m_keys):
            if rc.exists(k):
                diffs.append(f"only_on_replica:{k!r}")
                if len(diffs) >= 10:
                    break
        for k in sorted(m_keys & r_keys):
            md = mc.execute_command("DEBUG", "DIGEST-VALUE", k)
            rd = rc.execute_command("DEBUG", "DIGEST-VALUE", k)
            if md == rd:
                continue
            ktype = mc.type(k)
            if ktype == b"MBtdigest":
                m_min = float(mc.execute_command("TDIGEST.MIN", k))
                r_min = float(rc.execute_command("TDIGEST.MIN", k))
                m_max = float(mc.execute_command("TDIGEST.MAX", k))
                r_max = float(rc.execute_command("TDIGEST.MAX", k))
                m_q50 = float(mc.execute_command("TDIGEST.QUANTILE", k, 0.5)[0])
                r_q50 = float(rc.execute_command("TDIGEST.QUANTILE", k, 0.5)[0])
                span = max(1.0, abs(m_max - m_min))
                if (
                    abs(m_min - r_min) > 1e-6
                    or abs(m_max - r_max) > 1e-6
                    or abs(m_q50 - r_q50) > 0.05 * span
                ):
                    diffs.append(f"td_semantic_diff:{k!r}")
                td_checked += 1
            elif ktype == b"MBtopk---":
                m_top = mc.execute_command("TOPK.LIST", k)
                r_top = rc.execute_command("TOPK.LIST", k)
                if (not m_top) != (not r_top) or (m_top and m_top[0] != r_top[0]):
                    diffs.append(f"topk_semantic_diff:{k!r}")
                td_checked += 1
            else:
                diffs.append(f"val_diff:{k!r}(type={ktype!r})")
            if len(diffs) >= 10:
                break
        if diffs:
            raise AssertionError(f"I5 ({pair_label}): DEBUG DIGEST mismatch: {m_dig!r} != {r_dig!r}; diffs={diffs}")
        return f"PASS(td={td_checked})"

    def _run_cluster_checkpoint(self, label: str, full_scan: bool = False) -> CheckpointResult:
        assert isinstance(self.topo, ClusterTopology)
        checks: Dict[str, str] = {}
        self.pool.pause(timeout_sec=20.0)
        p_conns: List[redis.Redis] = []
        r_conns: List[redis.Redis] = []
        rc_client = None
        paused_primaries: List[redis.Redis] = []
        try:
            # I1: All 6 cluster nodes alive & zero bug markers
            for node in self.topo.all_nodes():
                if not node.is_alive():
                    raise AssertionError(f"I1: cluster node {node.name} is not alive")
                bugs = node.check_log_for_bugs()
                if bugs:
                    raise AssertionError(f"I1: Bug markers in {node.name} log: {bugs[:3]}")
            checks["I1_alive"] = "PASS(6/6)"

            self.topo.wait_cluster_ok(timeout_sec=30.0)
            if not self.topo.wait_converged(timeout_sec=30.0):
                raise AssertionError("I14: Cluster replicas failed to converge during checkpoint")
            self.topo.wait_lazyfree_drained(timeout_sec=20.0)
            if self.pool.outage_trace:
                trace, self.pool.outage_trace = self.pool.outage_trace, None
                trace.finish(label)

            p_conns = [s.primary.connect(decode_responses=False, timeout=20.0) for s in self.topo.shards]
            r_conns = [s.replica.connect(decode_responses=False, timeout=20.0) for s in self.topo.shards]
            for rc in r_conns:
                rc.execute_command("READONLY")

            # Quiesce writes across all 3 primaries
            for pc in p_conns:
                pc.execute_command("CLIENT", "PAUSE", "30000", "WRITE")
                paused_primaries.append(pc)
            if not self.topo.wait_converged(timeout_sec=30.0):
                raise AssertionError("I14: Cluster replicas failed to sync after CLIENT PAUSE")

            # I5: Per-shard primary/replica DEBUG DIGEST consistency
            for idx, (pc, rc) in enumerate(zip(p_conns, r_conns)):
                self._check_pair_digest(pc, rc, f"shard{idx}")
            checks["I5_cluster_repl"] = "PASS(3/3)"

            # I6: Distributed index consistency across ALL 3 primaries + zero rejected RPC frames
            for idx_name, pfx in [("idx_h", "hidx:"), ("idx_j", "jidx:"), ("idx_v", "vec:")]:
                ks_before = sum(_count_prefix_keys(pc, pfx) for pc in p_conns)
                counts = [_ft_total_docs(pc, idx_name) for pc in p_conns]
                if any(c != ks_before for c in counts):
                    ks_after = sum(_count_prefix_keys(pc, pfx) for pc in p_conns)
                    for si, c in enumerate(counts):
                        if not (ks_after <= c <= ks_before):
                            raise AssertionError(
                                f"I6: Shard {si} {idx_name} total {c} outside live cluster keyspace "
                                f"{pfx}* bounds [{ks_after}, {ks_before}] (all_counts={counts})"
                            )
            for si, pc in enumerate(p_conns):
                dbg = parse_kv_list(pc.execute_command("FT._DEBUG", "CLUSTER"))
                rej = int(dbg.get("rpc_server_rejected_frames", 0))
                if rej != 0:
                    raise AssertionError(f"I6: Shard {si} rpc_server_rejected_frames={rej}")
            checks["I6_cluster_index"] = "PASS"

            # Unpause before RedisCluster client reads (CLIENT PAUSE WRITE allows reads anyway,
            # but unpausing here keeps cluster client latency crisp)
            for pc in paused_primaries:
                try:
                    pc.execute_command("CLIENT", "UNPAUSE")
                except Exception:
                    pass
            paused_primaries.clear()

            rc_client = self.topo.connect_cluster(decode_responses=False, timeout=15.0)
            pairs = {
                shard.primary.port: (primary, replica)
                for shard, primary, replica in zip(self.topo.shards, p_conns, r_conns)
            }
            checks["state_workloads"] = verify_controls(
                self.shadow, lambda key: pairs[rc_client.get_node_from_key(key).port]
            )

            # I3 / I4: Sampled JSON + HASH verification via RedisCluster
            json_recs = self.shadow.snapshot_by_module("json") + self.shadow.snapshot_by_module("json_idx")
            sample = json_recs if full_scan else self.rng.sample(json_recs, min(len(json_recs), self.cfg.verify_sample_size))
            for rec in sample:
                raw = rc_client.execute_command("JSON.GET", rec.key, "$")
                if raw is None:
                    if rec.key_class == "gold" and not self.shadow.allkeys_eviction_active:
                        raise AssertionError(f"I3: Gold JSON key missing in cluster: {rec.key}")
                    continue
                got = json.loads(raw)[0]
                if got.get("_k") != rec.key or got.get("_v") != rec.version:
                    raise AssertionError(
                        f"I4: Cluster JSON mismatch on {rec.key}: got _v={got.get('_v')} expected={rec.version}"
                    )
                if rec.digest and digest_obj(got) != rec.digest:
                    raise AssertionError(f"I4: Cluster JSON digest mismatch on {rec.key}")
            hash_recs = self.shadow.snapshot_by_module("hash_idx")
            h_sample = hash_recs if full_scan else self.rng.sample(hash_recs, min(len(hash_recs), self.cfg.verify_sample_size))
            for rec in h_sample:
                hvals = rc_client.hmget(rec.key, "_k", "_v", "cat", "price")
                if all(v is None for v in hvals):
                    if rec.key_class == "gold" and not self.shadow.allkeys_eviction_active:
                        raise AssertionError(f"I3: Gold HASH key missing in cluster: {rec.key}")
                    continue
                got_k = hvals[0].decode() if isinstance(hvals[0], bytes) else str(hvals[0])
                got_v = int(hvals[1]) if hvals[1] is not None else -1
                if got_k != rec.key or got_v != rec.version:
                    raise AssertionError(
                        f"I4: Cluster HASH mismatch on {rec.key}: got _k={got_k!r} _v={got_v} expected={rec.version}"
                    )
            checks["I3_I4_json_hash"] = f"PASS (json={len(sample)}, hash={len(h_sample)})"

            # I8: Sampled BF zero false negatives via RedisCluster
            bf_recs = self.shadow.snapshot_by_module("bf")
            bf_sample = bf_recs if full_scan else self.rng.sample(bf_recs, min(len(bf_recs), max(20, self.cfg.verify_sample_size // 4)))
            for rec in bf_sample:
                if not rc_client.exists(rec.key):
                    if rec.key_class == "gold" and not self.shadow.allkeys_eviction_active:
                        raise AssertionError(f"I3: Gold BF key missing in cluster: {rec.key}")
                    continue
                for item in rec.meta.get("items", []):
                    if rc_client.execute_command("BF.EXISTS", rec.key, item) != 1:
                        if rec.key_class == "gold" and not self.shadow.allkeys_eviction_active:
                            raise AssertionError(f"I8: Cluster BF false negative on gold {rec.key} item={item}")
                        if rc_client.exists(rec.key):
                            raise AssertionError(f"I8: Cluster BF false negative on live {rec.key} item={item}")
                        break
            checks["I8_bloom"] = f"PASS ({len(bf_sample)} checked)"

            # I7: Distributed HNSW vs FLAT recall check
            vec_cnt = _ft_total_docs(p_conns[0], "idx_v")
            if vec_cnt >= 10:
                k = min(5, vec_cnt)
                q_n = 10 if self.cfg.mode == "smoke" else 25
                recall_sum = 0.0
                for qi in range(q_n):
                    qb, _ = make_vec_bytes(f"crecall:{label}:{qi}", 1, self.cfg.budget.vec_dim)
                    h_res = p_conns[qi % len(p_conns)].execute_command(
                        "FT.SEARCH", "idx_v", f"*=>[KNN {k} @emb $q EF_RUNTIME 256]",
                        "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                    )
                    f_res = p_conns[(qi + 1) % len(p_conns)].execute_command(
                        "FT.SEARCH", "idx_vflat", f"*=>[KNN {k} @emb $q]",
                        "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                    )
                    h_ids = set(h_res[1:])
                    f_ids = set(f_res[1:])
                    if len(h_res[1:]) != len(h_ids):
                        raise AssertionError(f"I7: Duplicate doc_ids in distributed KNN: {h_res[1:]}")
                    for doc_id in h_ids:
                        if not rc_client.exists(doc_id):
                            raise AssertionError(f"I7: Distributed HNSW KNN returned deleted key {doc_id}")
                    if f_ids:
                        recall_sum += len(h_ids & f_ids) / float(len(f_ids))
                avg_recall = recall_sum / float(q_n)
                if avg_recall < self.cfg.min_recall_threshold:
                    raise AssertionError(
                        f"I7: Distributed HNSW recall@{k} degraded to {avg_recall:.3f} < {self.cfg.min_recall_threshold:.2f}"
                    )
                checks["I7_knn_recall"] = f"PASS (recall@{k}={avg_recall:.3f})"
            else:
                checks["I7_knn_recall"] = "SKIP (<10 vecs)"

            p_mem = sum(int(pc.info("memory").get("used_memory", 0)) for pc in p_conns) / (1024.0 * 1024.0)
            r_mem = sum(int(rc.info("memory").get("used_memory", 0)) for rc in r_conns) / (1024.0 * 1024.0)
            return CheckpointResult(
                label=label,
                ts=time.time(),
                passed=True,
                checks=checks,
                master_used_mb=p_mem,
                replica_used_mb=r_mem,
            )
        except Exception as exc:
            return CheckpointResult(
                label=label,
                ts=time.time(),
                passed=False,
                checks=checks,
                master_used_mb=0.0,
                replica_used_mb=0.0,
                error=str(exc),
            )
        finally:
            for pc in paused_primaries:
                try:
                    pc.execute_command("CLIENT", "UNPAUSE")
                except Exception:
                    pass
            if rc_client is not None:
                try:
                    rc_client.close()
                except Exception:
                    pass
            for c in p_conns + r_conns:
                try:
                    c.close()
                except Exception:
                    pass
            self.pool.resume()

    def check_leak_regression(self) -> Tuple[bool, float]:
        """Compute OLS slope (MB/hour) across round baselines (I10)."""
        pts = self.baseline_points
        if len(pts) < 3 or (pts[-1][0] - pts[0][0]) < (4.0 / 60.0):
            return True, 0.0
        n = len(pts)
        sx = sum(x for x, _ in pts)
        sy = sum(y for _, y in pts)
        sxx = sum(x * x for x, _ in pts)
        sxy = sum(x * y for x, y in pts)
        denom = n * sxx - sx * sx
        if abs(denom) < 1e-12:
            return True, 0.0
        slope = (n * sxy - sx * sy) / denom
        net_growth_mb = pts[-1][1] - pts[0][1]
        if net_growth_mb <= 5.0:
            return True, slope
        return slope <= self.cfg.leak_slope_mb_per_hour, slope
