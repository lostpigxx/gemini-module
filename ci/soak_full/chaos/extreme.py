"""Extreme-HNSW targeted soak chaos phases (doc/soak/full-stack-soak-design.md §12).

Covers:
  - P_extreme_hnsw_churn: high-frequency HNSW delete/insert/update + recall@K & memory-bloat checks
  - P_extreme_large_keys: 256MB Bloom + 4MB JSON big-key UNLINK/eviction/RDB/AOF latency spikes
  - P_extreme_json_edge: 128-level deep JSON nesting, recursive JSONPath, numeric boundaries
  - P_extreme_ddl_storm: FT.CREATE initial scan under concurrent writes/deletes + FT.ALTER + FT.DROPINDEX DD
  - P_extreme_zipf_lfu: Zipf hotspot traffic with TopK heavy-hitter & volatile-lfu retention checks
"""

from __future__ import annotations

import collections
import json
import random
import threading
import time
from typing import Any, Dict, List, Optional, Tuple

import redis

from ..shadow.model import make_vec_bytes
from ..workload.search_wl import CATS, WORDS
from ..workload.zipf import zipf_rank


def parse_ft_info(raw: Any) -> Dict[str, Any]:
    """Decode FT.INFO reply (RESP2 flat list or RESP3 dict) into a str-keyed dict."""
    if isinstance(raw, dict):
        return {
            (k.decode() if isinstance(k, bytes) else str(k)): v
            for k, v in raw.items()
        }
    out: Dict[str, Any] = {}
    if isinstance(raw, (list, tuple)):
        it = iter(raw)
        for k, v in zip(it, it):
            ks = k.decode() if isinstance(k, bytes) else str(k)
            out[ks] = v
    return out


def _as_float(val: Any, default: float = 0.0) -> float:
    if val is None:
        return default
    if isinstance(val, bytes):
        val = val.decode(errors="replace")
    try:
        return float(val)
    except (TypeError, ValueError):
        return default


def _as_int(val: Any, default: int = 0) -> int:
    if val is None:
        return default
    if isinstance(val, bytes):
        val = val.decode(errors="replace")
    try:
        return int(float(val))
    except (TypeError, ValueError):
        return default


def _count_live_prefix(r: redis.Redis, prefix: str) -> int:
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


def _unlink_prefix(r: redis.Redis, prefix: str) -> int:
    cursor = 0
    removed = 0
    while True:
        cursor, keys = r.scan(cursor=cursor, match=f"{prefix}*", count=500)
        if keys:
            removed += int(r.unlink(*keys))
        if cursor == 0:
            break
    return removed


def _make_nested_json_str(depth: int, leaf_val: int) -> str:
    """Build an exact `depth`-level nested JSON object string iteratively."""
    assert depth >= 1
    prefix = '{"n":' * (depth - 1)
    leaf = f'{{"leaf":{leaf_val},"tag":"deep{depth}"}}'
    suffix = "}" * (depth - 1)
    return prefix + leaf + suffix


class _LatencyProbe:
    """Background PING probe measuring main-thread stalls on master."""

    def __init__(self, node: Any, interval_sec: float = 0.01):
        self._node = node
        self._interval = interval_sec
        self._stop = threading.Event()
        self._lock = threading.Lock()
        self._samples_ms: List[float] = []
        self._thread: Optional[threading.Thread] = None

    def start(self) -> None:
        self._thread = threading.Thread(target=self._run, name="soak-lat-probe", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        if self._thread is not None:
            self._thread.join(timeout=3.0)

    def reset(self) -> None:
        with self._lock:
            self._samples_ms.clear()

    def stats(self) -> Tuple[int, float, float]:
        with self._lock:
            if not self._samples_ms:
                return 0, 0.0, 0.0
            s = sorted(self._samples_ms)
            n = len(s)
            return n, s[min(n - 1, int(n * 0.99))], s[-1]

    def _run(self) -> None:
        conn: Optional[redis.Redis] = None
        try:
            conn = self._node.connect(decode_responses=True, timeout=5.0)
            while not self._stop.is_set():
                t0 = time.monotonic()
                try:
                    conn.ping()
                    dt_ms = (time.monotonic() - t0) * 1000.0
                    with self._lock:
                        self._samples_ms.append(dt_ms)
                except Exception:
                    try:
                        conn.close()
                    except Exception:
                        pass
                    conn = None
                    try:
                        conn = self._node.connect(decode_responses=True, timeout=5.0)
                    except Exception:
                        pass
                self._stop.wait(self._interval)
        finally:
            if conn is not None:
                try:
                    conn.close()
                except Exception:
                    pass


class ExtremeHnswChaosMixin:
    """Mixin providing extreme-hnsw chaos phases on ChaosEngine."""

    # ── 1. High-Frequency HNSW Delete/Insert Churn + Recall & Memory Bloat ─
    def _p_extreme_hnsw_churn(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
        churn_prefix = f"vec:evc:hchurn:{round_idx}:"
        try:
            info0 = parse_ft_info(mc.execute_command("FT.INFO", "idx_v"))
            docs_before = _as_int(info0.get("num_docs"), 0)
            vec_mb_before = _as_float(info0.get("vector_index_sz_mb"), 0.0)

            if not hasattr(self, "_hnsw_baseline_mb"):
                self._hnsw_baseline_mb = max(vec_mb_before, 0.05)
                self._hnsw_baseline_docs = max(docs_before, 1)

            is_smoke = self.cfg.mode == "smoke"
            is_large = self.cfg.maxmemory_mb >= 4096
            pool_size = (
                100
                if is_smoke
                else (
                    min(2500, max(600, self.cfg.budget.vec_keys // 4))
                    if is_large
                    else min(600, max(250, self.cfg.budget.vec_keys // 2))
                )
            )
            waves = 4 if is_smoke else (15 if is_large else 10)
            deadline = time.monotonic() + (8.0 if is_smoke else max(15.0, float(self.cfg.phase_sec)))
            dim = self.cfg.budget.vec_dim
            total_ops = 0
            completed_waves = 0
            peak_vec_mb = vec_mb_before

            for w in range(waves):
                if w > 0 and time.monotonic() >= deadline:
                    break
                # Insert / overwrite full churn pool
                pipe = mc.pipeline(transaction=False)
                for i in range(pool_size):
                    k = f"{churn_prefix}{i}"
                    cat = CATS[(i + w) % len(CATS)]
                    title = f"{WORDS[(i + w) % len(WORDS)]} {WORDS[(i * 3 + w) % len(WORDS)]}"
                    vb, _ = make_vec_bytes(f"hchurn:{round_idx}:{i}", w + 1, dim)
                    pipe.hset(k, mapping={"_k": k, "_v": str(w + 1), "cat": cat, "title": title, "emb": vb})
                pipe.execute()
                total_ops += pool_size

                # Run filtered & unfiltered KNN under live churn
                for qi in range(3):
                    qb, _ = make_vec_bytes(f"hchurn_q:{round_idx}:{w}:{qi}", 1, dim)
                    q_str = "*=>[KNN 10 @emb $q]" if qi % 2 == 0 else f"(@cat:{{{CATS[qi]}}})=>[KNN 10 @emb $q]"
                    mc.execute_command(
                        "FT.SEARCH", "idx_v", q_str,
                        "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                    )

                info_mid = parse_ft_info(mc.execute_command("FT.INFO", "idx_v"))
                peak_vec_mb = max(peak_vec_mb, _as_float(info_mid.get("vector_index_sz_mb"), 0.0))

                # Delete 65% of churn pool via UNLINK
                del_indices = [i for i in range(pool_size) if (i + w) % 20 < 13]
                del_keys = [f"{churn_prefix}{i}" for i in del_indices]
                del_set = set(k.encode() for k in del_keys)
                if del_keys:
                    mc.unlink(*del_keys)
                    total_ops += len(del_keys)

                # Verify KNN NEVER returns any just-deleted key
                for qi in range(3):
                    qb, _ = make_vec_bytes(f"hchurn_postdel:{round_idx}:{w}:{qi}", 1, dim)
                    res = mc.execute_command(
                        "FT.SEARCH", "idx_v", "*=>[KNN 10 @emb $q EF_RUNTIME 128]",
                        "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                    )
                    for doc_id in res[1:]:
                        if doc_id in del_set:
                            raise AssertionError(
                                f"HNSW churn wave {w} returned deleted key {doc_id!r}"
                            )

                # Re-insert half of deleted slots with fresh embeddings (tests slot reuse / tombstones)
                reins = del_indices[::2]
                if reins:
                    pipe = mc.pipeline(transaction=False)
                    for i in reins:
                        k = f"{churn_prefix}{i}"
                        cat = CATS[(i + w + 2) % len(CATS)]
                        vb, _ = make_vec_bytes(f"hchurn_re:{round_idx}:{i}", w + 100, dim)
                        pipe.hset(k, mapping={"_k": k, "_v": str(w + 100), "cat": cat, "title": "reins", "emb": vb})
                    pipe.execute()
                    total_ops += len(reins)
                completed_waves += 1

            # Cleanup churn pool & drain lazyfree
            _unlink_prefix(mc, churn_prefix)
            self.topo.wait_lazyfree_drained(self.topo.master, timeout_sec=30.0)

            # Pause workers briefly for deterministic HNSW vs FLAT recall@K & memory check
            self.pool.pause(timeout_sec=15.0)
            try:
                info_after = parse_ft_info(mc.execute_command("FT.INFO", "idx_v"))
                docs_after = _as_int(info_after.get("num_docs"), 0)
                vec_mb_after = _as_float(info_after.get("vector_index_sz_mb"), 0.0)

                # Memory bloat check: ensure post-cleanup HNSW index size did not grow unboundedly
                scale_factor = max(1.0, float(docs_after) / float(self._hnsw_baseline_docs))
                allowed_mb = max(
                    self._hnsw_baseline_mb * scale_factor * self.cfg.hnsw_max_mem_bloat_ratio,
                    self._hnsw_baseline_mb + 16.0,
                )
                if vec_mb_after > allowed_mb:
                    raise AssertionError(
                        f"HNSW memory bloat after churn: vector_index_sz_mb={vec_mb_after:.2f}MB "
                        f"(docs={docs_after}) > allowed {allowed_mb:.2f}MB "
                        f"(baseline={self._hnsw_baseline_mb:.2f}MB, docs={self._hnsw_baseline_docs})"
                    )

                # Recall@K degradation check against FLAT ground truth
                k = min(self.cfg.hnsw_recall_k, max(1, docs_after))
                q_n = 15 if is_smoke else 40
                avg_recall = 1.0
                if docs_after >= 10:
                    recall_sum = 0.0
                    for qi in range(q_n):
                        qb, _ = make_vec_bytes(f"hchurn_recall:{round_idx}:{qi}", 1, dim)
                        h_res = mc.execute_command(
                            "FT.SEARCH", "idx_v", f"*=>[KNN {k} @emb $q EF_RUNTIME 256]",
                            "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                        )
                        f_res = mc.execute_command(
                            "FT.SEARCH", "idx_vflat", f"*=>[KNN {k} @emb $q]",
                            "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                        )
                        h_ids = set(h_res[1:])
                        f_ids = set(f_res[1:])
                        for doc_id in h_ids:
                            if not mc.exists(doc_id):
                                raise AssertionError(f"HNSW post-churn recall returned deleted key {doc_id!r}")
                        if f_ids:
                            recall_sum += len(h_ids & f_ids) / float(len(f_ids))
                    avg_recall = recall_sum / float(q_n)
                    if avg_recall < self.cfg.min_recall_threshold:
                        raise AssertionError(
                            f"HNSW recall@{k} degraded after churn: {avg_recall:.3f} < {self.cfg.min_recall_threshold:.2f}"
                        )
            finally:
                self.pool.resume()

            return (
                f"waves={completed_waves}, ops={total_ops}, recall@{k}={avg_recall:.3f}, "
                f"vec_mb={vec_mb_before:.2f}->peak={peak_vec_mb:.2f}->post={vec_mb_after:.2f} (docs={docs_after})"
            )
        finally:
            try:
                _unlink_prefix(mc, churn_prefix)
            except Exception:
                pass
            mc.close()

    # ── 2. 256MB Bloom + 4MB JSON Big-Key Latency Spikes ──────────────────
    def _p_extreme_large_keys(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=60.0)
        probe = _LatencyProbe(self.topo.master, interval_sec=0.01)
        big_bf = f"bf:evc:big256m:{round_idx}"
        big_json = f"json:evc:big4m:{round_idx}"
        exp_bf = f"bf:evc:bigexp:{round_idx}"
        exp_json = f"json:evc:bigexp:{round_idx}"

        # Full 256MB Bloom + 4MB JSON whenever maxmemory >= 1024MB; safe scaled size in 128MB smoke
        full_big = self.cfg.maxmemory_mb >= 1024
        bf_cap = 140_000_000 if full_big else 9_000_000  # 256MB vs 16MB
        json_bytes = (4 * 1024 * 1024) if full_big else (1024 * 1024)  # 4MB vs 1MB

        probe.start()
        try:
            # A. 4MB JSON repeated full replacement (JSON.SET $)
            # Measure used_memory_dataset (excluding replication backlog & client buffers,
            # which legitimately grow by 4MB per JSON.SET command).
            payload_prefix = '{"_k":"' + big_json + '","_v":'
            blob = "J" * (json_bytes - 128)
            json_usage = 0
            ds_after_first = 0
            for rep in range(1, 5):
                doc_str = f'{payload_prefix}{rep},"blob":"{blob}"}}'
                mc.execute_command("JSON.SET", big_json, "$", doc_str)
                if rep == 1:
                    json_usage = int(mc.memory_usage(big_json) or 0)
                    ds_after_first = int(mc.info("memory").get("used_memory_dataset", 0))
            if json_usage < int(json_bytes * 0.7):
                raise AssertionError(
                    f"Large JSON MEMORY USAGE unexpectedly small: {json_usage} < {int(json_bytes * 0.7)}"
                )
            self.topo.wait_lazyfree_drained(self.topo.master, timeout_sec=15.0)
            ds_after_last = int(mc.info("memory").get("used_memory_dataset", 0))
            # Repeated in-place replacements should not accumulate extra copies of the 4MB payload
            if ds_after_last - ds_after_first > json_bytes * 2 + (8 * 1024 * 1024):
                raise AssertionError(
                    f"Large JSON replacement dataset bloat: delta={(ds_after_last - ds_after_first)/(1024*1024):.1f}MB"
                )

            # B. 256MB (or 16MB smoke) Bloom creation + operations
            mc.execute_command("BF.RESERVE", big_bf, 0.001, bf_cap, "NONSCALING")
            bf_items = [f"bigitem:{round_idx}:{i}" for i in range(64)]
            mc.execute_command("BF.MADD", big_bf, *bf_items)
            for it in bf_items[:8]:
                if mc.execute_command("BF.EXISTS", big_bf, it) != 1:
                    raise AssertionError(f"Big BF false negative on {big_bf} item={it}")
            bf_usage = int(mc.memory_usage(big_bf) or 0)
            bf_mb = bf_usage / (1024.0 * 1024.0)
            expected_min_mb = 200.0 if full_big else 12.0
            if bf_mb < expected_min_mb:
                raise AssertionError(f"Big BF size {bf_mb:.1f}MB < expected {expected_min_mb:.1f}MB")

            # C. BGSAVE + BGREWRITEAOF while 256MB Bloom + 4MB JSON are live
            fork_p99 = 0.0
            fork_max = 0.0
            with self.topo.fork_lock:
                self.topo.wait_no_fork_in_progress(timeout_sec=120.0)
                probe.reset()
                mc.bgsave()
                self.topo.wait_no_fork_in_progress(timeout_sec=120.0)
                mc.bgrewriteaof()
                self.topo.wait_no_fork_in_progress(timeout_sec=120.0)
                _, fork_p99, fork_max = probe.stats()

            # D. UNLINK big keys & verify lazyfree does not block main thread
            used_before_unlink = int(mc.info("memory").get("used_memory", 0))
            probe.reset()
            t_ul = time.monotonic()
            mc.unlink(big_bf, big_json)
            unlink_cmd_ms = (time.monotonic() - t_ul) * 1000.0
            self.topo.wait_lazyfree_drained(self.topo.master, timeout_sec=30.0)
            _, ul_p99, ul_max = probe.stats()
            if unlink_cmd_ms > self.cfg.large_key_unlink_max_ms:
                raise AssertionError(
                    f"Big-key UNLINK blocked main thread for {unlink_cmd_ms:.1f}ms > {self.cfg.large_key_unlink_max_ms:.1f}ms"
                )
            used_after_unlink = int(mc.info("memory").get("used_memory", 0))
            reclaimed_mb = (used_before_unlink - used_after_unlink) / (1024.0 * 1024.0)

            # E. Big-key lazy expiration (E4: lazyfree-lazy-expire yes)
            exp_cap = 20_000_000 if full_big else 4_000_000  # ~32MB vs ~8MB
            mc.execute_command("BF.RESERVE", exp_bf, 0.001, exp_cap, "NONSCALING")
            mc.execute_command("BF.ADD", exp_bf, "exp_probe")
            mc.execute_command("JSON.SET", exp_json, "$", f'{{"blob":"{"E" * (json_bytes // 2)}"}}')
            mc.pexpire(exp_bf, 150)
            mc.pexpire(exp_json, 150)
            time.sleep(0.35)
            # Touch expired keys to trigger lazy expire -> bio free
            mc.exists(exp_bf, exp_json)
            self.topo.wait_lazyfree_drained(self.topo.master, timeout_sec=30.0)

            # Collect LATENCY LATEST summary
            lat_events: List[str] = []
            try:
                raw_lat = mc.execute_command("LATENCY", "LATEST")
                for ev in raw_lat or []:
                    name = ev[0].decode() if isinstance(ev[0], bytes) else str(ev[0])
                    lat_events.append(f"{name}={int(ev[2])}ms")
            except Exception:
                pass
            lat_s = ",".join(lat_events[:4]) if lat_events else "none"
            return (
                f"bf={bf_mb:.1f}MB, json={json_usage/(1024*1024):.1f}MB, "
                f"unlink={unlink_cmd_ms:.1f}ms(probe_p99={ul_p99:.1f}ms/max={ul_max:.1f}ms), "
                f"reclaimed={reclaimed_mb:.1f}MB, fork_probe_max={fork_max:.1f}ms, latency=[{lat_s}]"
            )
        finally:
            probe.stop()
            try:
                mc.unlink(big_bf, big_json, exp_bf, exp_json)
            except Exception:
                pass
            mc.close()

    # ── 3. 128-Level Deep Nesting + Numeric Boundaries ────────────────────
    def _p_extreme_json_edge(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
        rc = self.topo.replica.connect(decode_responses=False, timeout=20.0)
        deep_key = f"json:evc:deep128:{round_idx}"
        bad_deep_key = f"json:evc:deep129:{round_idx}"
        num_key = f"json:evc:numedge:{round_idx}"
        mem_key = f"json:evc:memchk:{round_idx}"
        try:
            # A. Exact 128-level deep nesting + recursive JSONPath $..
            deep128 = _make_nested_json_str(128, round_idx)
            mc.execute_command("JSON.SET", deep_key, "$", deep128)

            got_leaf = json.loads(mc.execute_command("JSON.GET", deep_key, "$..leaf"))
            if got_leaf != [round_idx]:
                raise AssertionError(f"128-level $..leaf mismatch: got={got_leaf!r}, expected={[round_idx]}")

            inc_res = json.loads(mc.execute_command("JSON.NUMINCRBY", deep_key, "$..leaf", "5"))
            if inc_res != [round_idx + 5]:
                raise AssertionError(f"128-level NUMINCRBY mismatch: got={inc_res!r}, expected={[round_idx + 5]}")

            # Verify replication of 128-level nested doc
            self.topo.wait_repl_synced(timeout_sec=15.0)
            rep_leaf = json.loads(rc.execute_command("JSON.GET", deep_key, "$..leaf"))
            if rep_leaf != [round_idx + 5]:
                raise AssertionError(f"Replica 128-level $..leaf mismatch: got={rep_leaf!r}")

            # B. 129-level nesting must be cleanly rejected without crashing
            deep129 = _make_nested_json_str(129, round_idx)
            rejected_129 = False
            try:
                mc.execute_command("JSON.SET", bad_deep_key, "$", deep129)
            except redis.ResponseError:
                rejected_129 = True
            if not rejected_129:
                raise AssertionError("Expected 129-level JSON nesting to be rejected")

            # C. Numeric boundaries: int64 max/min, overflow, NaN/Inf/1e9999, float precision
            int64_max = 9223372036854775807
            int64_min = -9223372036854775808
            init_num = (
                f'{{"imax":{int64_max},"imin":{int64_min},'
                f'"f":0.1,"big":1e308,"neg_zero":-0.0}}'
            )
            mc.execute_command("JSON.SET", num_key, "$", init_num)
            got_imax = json.loads(mc.execute_command("JSON.GET", num_key, "$.imax"))[0]
            got_imin = json.loads(mc.execute_command("JSON.GET", num_key, "$.imin"))[0]
            if got_imax != int64_max or got_imin != int64_min:
                raise AssertionError(f"int64 boundary mismatch: got ({got_imax}, {got_imin})")

            # Float precision: 0.1 + 0.2 ~= 0.3
            f_res = json.loads(mc.execute_command("JSON.NUMINCRBY", num_key, "$.f", "0.2"))[0]
            if abs(float(f_res) - 0.3) > 1e-12:
                raise AssertionError(f"Float precision mismatch: 0.1+0.2={f_res!r}")

            # int64 max + 1: must either promote cleanly or return ResponseError without corruption
            try:
                mc.execute_command("JSON.NUMINCRBY", num_key, "$.imax", "1")
            except redis.ResponseError:
                pass
            # Verify document is still valid JSON
            json.loads(mc.execute_command("JSON.GET", num_key, "$"))

            # Double overflow (1e308 * 10 -> Inf): MUST be rejected and original value preserved
            mult_overflow_rejected = False
            try:
                mc.execute_command("JSON.NUMMULTBY", num_key, "$.big", "10")
            except redis.ResponseError:
                mult_overflow_rejected = True
            if not mult_overflow_rejected:
                raise AssertionError("Expected JSON.NUMMULTBY 1e308 * 10 overflow to be rejected")
            big_after = json.loads(mc.execute_command("JSON.GET", num_key, "$.big"))[0]
            if float(big_after) != 1e308:
                raise AssertionError(f"Overflow mutated $.big: got={big_after!r}")

            # NaN / Infinity / -Infinity / 1e9999 must all be rejected
            for bad_lit in ("NaN", "Infinity", "-Infinity", "1e9999", '{"x":NaN}', '{"x":Infinity}'):
                rejected = False
                try:
                    mc.execute_command("JSON.SET", f"json:evc:badlit:{round_idx}", "$", bad_lit)
                except redis.ResponseError:
                    rejected = True
                if not rejected:
                    raise AssertionError(f"Invalid JSON numeric literal was accepted: {bad_lit!r}")

            # D. JSON.DEBUG MEMORY vs MEMORY USAGE sanity check
            mc.execute_command("JSON.SET", mem_key, "$", json.dumps({"arr": list(range(200)), "s": "m" * 4096}))
            dbg_mem = int(mc.execute_command("JSON.DEBUG", "MEMORY", mem_key))
            redis_mem = int(mc.memory_usage(mem_key) or 0)
            if dbg_mem <= 0 or redis_mem <= 0:
                raise AssertionError(f"Invalid memory stats: JSON.DEBUG MEMORY={dbg_mem}, MEMORY USAGE={redis_mem}")
            ratio = dbg_mem / float(redis_mem)
            if not (0.25 <= ratio <= 4.0):
                raise AssertionError(
                    f"JSON.DEBUG MEMORY ({dbg_mem}) vs MEMORY USAGE ({redis_mem}) diverged (ratio={ratio:.2f})"
                )

            return f"deep128+repl OK, deep129 rejected, int64/overflow/NaN/Inf OK, mem_ratio={ratio:.2f}"
        finally:
            try:
                mc.unlink(deep_key, bad_deep_key, num_key, mem_key, f"json:evc:badlit:{round_idx}")
            except Exception:
                pass
            mc.close()
            rc.close()

    # ── 4. High-Frequency DDL Storm (Initial Scan + ALTER + DROPINDEX DD) ─
    def _p_extreme_ddl_storm(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=30.0)
        is_smoke = self.cfg.mode == "smoke"
        is_large = self.cfg.maxmemory_mb >= 4096
        cycles = 3 if is_smoke else (12 if is_large else 8)
        pre_n = 120 if is_smoke else (1500 if is_large else 400)
        storm_threads_n = 2 if not is_large else 4
        deadline = time.monotonic() + (12.0 if is_smoke else max(20.0, float(self.cfg.phase_sec)))
        completed = 0
        total_concurrent_ops = 0

        try:
            for c in range(cycles):
                if c > 0 and time.monotonic() >= deadline:
                    break
                prefix = f"ddls:{round_idx}:{c}:"
                idx_name = f"idx_ddl_{round_idx}_{c}"

                # Step 1: Pre-populate existing keys before FT.CREATE (forces real initial scan)
                pipe = mc.pipeline(transaction=False)
                for i in range(pre_n):
                    k = f"{prefix}pre:{i}"
                    pipe.hset(
                        k,
                        mapping={
                            "cat": CATS[i % len(CATS)],
                            "price": str((i * 17) % 5000 + 1),
                            "title": f"{WORDS[i % len(WORDS)]} ddl{c}",
                            "extra_num": str(i + 1),
                        },
                    )
                pipe.execute()

                # Step 2: Spawn concurrent writers & deleters hammering the exact same prefix
                stop_evt = threading.Event()
                run_evt = threading.Event()
                run_evt.set()
                in_flight_lock = threading.Lock()
                in_flight = [0]
                ops_counter = [0]
                worker_err: List[BaseException] = []

                def _storm_worker(tid: int) -> None:
                    w_rng = random.Random(self.cfg.seed + round_idx * 997 + c * 31 + tid * 13)
                    wc = self.topo.master.connect(decode_responses=False, timeout=10.0)
                    try:
                        seq = 0
                        while not stop_evt.is_set():
                            if not run_evt.is_set():
                                time.sleep(0.01)
                                continue
                            with in_flight_lock:
                                if not run_evt.is_set():
                                    continue
                                in_flight[0] += 1
                            try:
                                if w_rng.random() < 0.35:
                                    # Delete either a pre-existing or dynamic key
                                    if w_rng.random() < 0.5:
                                        dk = f"{prefix}pre:{w_rng.randrange(pre_n)}"
                                    else:
                                        dk = f"{prefix}dyn:{tid}:{w_rng.randrange(max(1, seq + 1))}"
                                    wc.unlink(dk)
                                else:
                                    seq += 1
                                    uk = f"{prefix}dyn:{tid}:{seq % 200}"
                                    wc.hset(
                                        uk,
                                        mapping={
                                            "cat": CATS[seq % len(CATS)],
                                            "price": str((seq * 23) % 5000 + 1),
                                            "title": f"{WORDS[seq % len(WORDS)]} live",
                                            "extra_num": str((seq % 1000) + 1),
                                        },
                                    )
                                ops_counter[0] += 1
                            except redis.ResponseError as re_err:
                                # Benign if OOM/BUSY during storm
                                msg = str(re_err)
                                if not any(s in msg for s in ("OOM", "BUSY", "not found")):
                                    worker_err.append(re_err)
                                    break
                            except Exception as exc:
                                worker_err.append(exc)
                                break
                            finally:
                                with in_flight_lock:
                                    in_flight[0] -= 1
                    finally:
                        wc.close()

                threads = [
                    threading.Thread(target=_storm_worker, args=(tid,), daemon=True)
                    for tid in range(storm_threads_n)
                ]
                for t in threads:
                    t.start()

                try:
                    # Step 3: FT.CREATE initial scan under concurrent writes/deletes
                    mc.execute_command(
                        "FT.CREATE", idx_name, "ON", "HASH", "PREFIX", "1", prefix,
                        "SCHEMA",
                        "cat", "TAG",
                        "price", "NUMERIC", "SORTABLE",
                        "title", "TEXT",
                    )

                    # Wait for initial scan to finish (indexing == 0)
                    scan_dl = time.monotonic() + 30.0
                    while time.monotonic() < scan_dl:
                        info = parse_ft_info(mc.execute_command("FT.INFO", idx_name))
                        if _as_int(info.get("indexing"), 0) == 0:
                            break
                        time.sleep(0.02)
                    else:
                        raise AssertionError(f"DDL storm {idx_name} initial scan did not complete in 30s")

                    # Step 4: Briefly pause storm writers and assert exact doc count == live keyspace
                    run_evt.clear()
                    wait_dl = time.monotonic() + 5.0
                    while time.monotonic() < wait_dl:
                        with in_flight_lock:
                            if in_flight[0] == 0:
                                break
                        time.sleep(0.01)

                    ks_cnt = _count_live_prefix(mc, prefix)
                    idx_cnt = int(mc.execute_command("FT.SEARCH", idx_name, "*", "LIMIT", "0", "0")[0])
                    if idx_cnt != ks_cnt:
                        raise AssertionError(
                            f"DDL initial-scan invariant failed on {idx_name}: "
                            f"FT.SEARCH={idx_cnt} != keyspace={ks_cnt}"
                        )

                    # Step 5: Resume storm writers & run FT.ALTER SCHEMA ADD under concurrent writes
                    run_evt.set()
                    time.sleep(0.03)
                    mc.execute_command("FT.ALTER", idx_name, "SCHEMA", "ADD", "extra_num", "NUMERIC")
                    sentinel_k = f"{prefix}sentinel"
                    mc.hset(
                        sentinel_k,
                        mapping={"cat": "alpha", "price": "10", "title": "sentinel", "extra_num": "77777"},
                    )
                    alt_res = mc.execute_command("FT.SEARCH", idx_name, "@extra_num:[77777 77777]", "NOCONTENT")
                    if int(alt_res[0]) < 1:
                        raise AssertionError(
                            f"DDL FT.ALTER field not searchable on {idx_name}: {alt_res!r}"
                        )

                    # Step 6: FT.DROPINDEX DD while storm writers are STILL actively writing same prefix!
                    time.sleep(0.03)
                    mc.execute_command("FT.DROPINDEX", idx_name, "DD")
                    time.sleep(0.05)
                finally:
                    stop_evt.set()
                    run_evt.set()
                    for t in threads:
                        t.join(timeout=5.0)

                if worker_err:
                    raise AssertionError(f"DDL storm worker error in cycle {c}: {worker_err[0]}")

                # Step 7: Verify index is gone and post-DD writes do not resurrect/corrupt it
                existing = {
                    x.decode() if isinstance(x, bytes) else str(x)
                    for x in mc.execute_command("FT._LIST")
                }
                if idx_name in existing:
                    raise AssertionError(f"DDL FT.DROPINDEX DD left {idx_name} in FT._LIST")

                post_k = f"{prefix}post_dd"
                mc.hset(post_k, mapping={"cat": "alpha", "price": "1", "title": "post"})
                dropped_ok = False
                try:
                    mc.execute_command("FT.INFO", idx_name)
                except redis.ResponseError:
                    dropped_ok = True
                if not dropped_ok:
                    raise AssertionError(f"Post-DD write resurrected {idx_name}")

                _unlink_prefix(mc, prefix)
                total_concurrent_ops += ops_counter[0]
                completed += 1

            # Verify core permanent indices survived the DDL storm
            for core_idx in ("idx_h", "idx_j", "idx_v", "idx_vflat"):
                if not mc.execute_command("FT.INFO", core_idx):
                    raise AssertionError(f"Core index {core_idx} missing after DDL storm")

            self.topo.wait_lazyfree_drained(self.topo.master, timeout_sec=20.0)
            return f"cycles={completed}/{cycles}, concurrent_ops={total_concurrent_ops}, initial_scan+ALTER+DD OK"
        finally:
            mc.close()

    # ── 5. Zipf Hotspot Traffic + TopK Heavy Hitters + LFU Retention ──────
    def _p_extreme_zipf_lfu(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
        topk_key = f"topk:evc:zipf:{round_idx}"
        hot_prefix = f"evc:zhot:{round_idx}:"
        cold_prefix = f"evc:zcold:{round_idx}:"
        fill_prefix = f"evc:zfill:{round_idx}:"
        orig_mm = f"{self.cfg.maxmemory_mb}mb"
        is_smoke = self.cfg.mode == "smoke"

        try:
            # A. TopK heavy-hitter accuracy under Zipf(1.2) stream
            mc.execute_command("TOPK.RESERVE", topk_key, 5, 64, 4, 0.9)
            true_counts: collections.Counter = collections.Counter()
            stream_n = 600 if is_smoke else 1500
            vocab = 80
            pipe = mc.pipeline(transaction=False)
            for _ in range(stream_n):
                r = zipf_rank(self.rng, vocab, 1.25)
                item = f"zitem_{r}"
                true_counts[item] += 1
                pipe.execute_command("TOPK.ADD", topk_key, item)
            pipe.execute()

            tk_list = [
                (x.decode() if isinstance(x, bytes) else str(x))
                for x in mc.execute_command("TOPK.LIST", topk_key)
            ]
            top2_true = [it for it, _ in true_counts.most_common(2)]
            for heavy in top2_true:
                if heavy not in tk_list:
                    raise AssertionError(
                        f"Zipf TopK missed heavy hitter {heavy!r}: topk={tk_list}, true_top5={true_counts.most_common(5)}"
                    )
            mc.unlink(topk_key)

            # B. volatile-lfu hot-key vs cold-key retention under Zipf access skew
            is_large = self.cfg.maxmemory_mb >= 4096
            n_group = 40 if is_smoke else (200 if is_large else 120)
            val_bytes = b"Z" * (32768 if is_large else 8192)
            fill_bytes = b"F" * (65536 if is_large else 32768)

            mc.config_set("lfu-log-factor", "0")
            mc.config_set("maxmemory-policy", "volatile-lfu")

            pipe = mc.pipeline(transaction=False)
            for i in range(n_group):
                pipe.set(f"{hot_prefix}{i}", val_bytes, ex=120)
                pipe.set(f"{cold_prefix}{i}", val_bytes, ex=120)
            pipe.execute()

            # Hammer hot keys so their LFU counters rise well above cold keys
            pipe = mc.pipeline(transaction=False)
            for _ in range(15):
                for i in range(n_group):
                    pipe.get(f"{hot_prefix}{i}")
            pipe.execute()

            # Tighten maxmemory slightly & inject volatile filler keys until ~half of the hot+cold
            # pool is evicted (checking evicted_keys periodically so we don't wipe out both groups).
            used_mb = max(16, int(mc.info("memory").get("used_memory", 0)) // (1024 * 1024))
            tight_mb = min(self.cfg.maxmemory_mb, used_mb + 1)
            evicted_before = int(mc.info("stats").get("evicted_keys", 0))
            target_evictions = max(10, n_group * (2 if is_large else 1))
            mc.config_set("maxmemory", f"{tight_mb}mb")
            mc.config_set("maxmemory-eviction-tenacity", "100")

            fill_iters = 240 if is_smoke else (800 if is_large else 600)
            for i in range(fill_iters):
                try:
                    mc.set(f"{fill_prefix}{i}", fill_bytes, ex=120)
                except redis.ResponseError:
                    break
                if (i + 1) % 8 == 0:
                    ev_now = int(mc.info("stats").get("evicted_keys", 0))
                    if ev_now - evicted_before >= target_evictions:
                        break

            mc.config_set("maxmemory-eviction-tenacity", "10")
            mc.config_set("maxmemory", orig_mm)
            mc.config_set("maxmemory-policy", "volatile-lru")
            mc.config_set("lfu-log-factor", "10")

            pipe = mc.pipeline(transaction=False)
            for i in range(n_group):
                pipe.exists(f"{hot_prefix}{i}")
            hot_kept = sum(int(x) for x in pipe.execute())

            pipe = mc.pipeline(transaction=False)
            for i in range(n_group):
                pipe.exists(f"{cold_prefix}{i}")
            cold_kept = sum(int(x) for x in pipe.execute())

            if cold_kept < n_group and hot_kept < cold_kept:
                raise AssertionError(
                    f"LFU retention inversion under Zipf skew: hot_kept={hot_kept}/{n_group} < cold_kept={cold_kept}/{n_group}"
                )

            return f"topk_zipf_top2={top2_true} OK, lfu_retention hot={hot_kept}/{n_group} vs cold={cold_kept}/{n_group}"
        finally:
            try:
                mc.config_set("maxmemory-eviction-tenacity", "10")
                mc.config_set("maxmemory", orig_mm)
                mc.config_set("maxmemory-policy", "volatile-lru")
                mc.config_set("lfu-log-factor", "10")
            except Exception:
                pass
            try:
                mc.unlink(topk_key)
                _unlink_prefix(mc, hot_prefix)
                _unlink_prefix(mc, cold_prefix)
                _unlink_prefix(mc, fill_prefix)
                self.topo.wait_lazyfree_drained(self.topo.master, timeout_sec=20.0)
            except Exception:
                pass
            mc.close()
