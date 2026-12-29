"""Chaos Engine executing phases P2_expire through P8_defrag."""

from __future__ import annotations

import glob
import json
import os
import random
import shutil
import struct
import tempfile
import threading
import time
from typing import List

import redis

from ..cluster_topology import ClusterTopology
from ..config import SoakConfig
from ..outage_trace import OutageTrace
from ..shadow.model import OpJournal, ShadowModel, digest_obj, make_json_doc, make_vec_bytes
from ..topology import BaseTopology, MasterReplicaTopology, RedisNode, find_free_port
from ..workload.runner import WorkerPool
from ..workload.state_wl import bootstrap_state, control_key
from ..workload.search_wl import exercise_temp_index_lifecycle
from .asan_concurrency import AsanConcurrencyChaosMixin
from .extreme import ExtremeHnswChaosMixin
from .quantized_search import QuantizedSearchChaosMixin
from .rdb_fuzz import RdbFuzzChaosMixin
from .tx_script import TxScriptChaosMixin


EVICTION_POLICIES = [
    "noeviction",
    "volatile-lru",
    "volatile-lfu",
    "volatile-ttl",
    "volatile-random",
    "allkeys-lru",
    "allkeys-lfu",
    "allkeys-random",
]


class ChaosEngine(
    ExtremeHnswChaosMixin,
    AsanConcurrencyChaosMixin,
    TxScriptChaosMixin,
    QuantizedSearchChaosMixin,
    RdbFuzzChaosMixin,
):
    def __init__(
        self,
        cfg: SoakConfig,
        topo: BaseTopology,
        shadow: ShadowModel,
        journal: OpJournal,
        pool: WorkerPool,
        rng: random.Random,
    ):
        self.cfg = cfg
        self.topo = topo
        self.shadow = shadow
        self.journal = journal
        self.pool = pool
        self.rng = rng
        self._evict_round = 0

    def run_phase(self, phase: str, round_idx: int) -> str:
        handlers = {
            "P2_expire": self._p2_expire,
            "P3_evict": self._p3_evict,
            "P4_persist": self._p4_persist,
            "P5_repl": self._p5_repl,
            "P6_failover": self._p6_failover,
            "P7_admin": self._p7_admin,
            "P8_defrag": self._p8_defrag,
            "P_compound_fork_evict_ddl": self._p_compound_fork_evict_ddl,
            "P_compound_cursor_chaos": self._p_compound_cursor_chaos,
            "P_crash_ps6": self._p_crash_ps6,
            "P_crash_fo3": self._p_crash_fo3,
            "P_crash_ps7": self._p_crash_ps7,
            "P_cluster_migrate": self._p_cluster_migrate,
            "P_cluster_failover": self._p_cluster_failover,
            "P_cluster_migrate_kill": self._p_cluster_migrate_kill,
            "P_cluster_outage": self._p_cluster_outage,
            "P_cluster_expire_evict": self._p_cluster_expire_evict,
            "P_extreme_hnsw_churn": self._p_extreme_hnsw_churn,
            "P_extreme_large_keys": self._p_extreme_large_keys,
            "P_extreme_json_edge": self._p_extreme_json_edge,
            "P_extreme_ddl_storm": self._p_extreme_ddl_storm,
            "P_extreme_zipf_lfu": self._p_extreme_zipf_lfu,
            "P_asan_client_kill": self._p_asan_client_kill,
            "P_asan_lazyfree_race": self._p_asan_lazyfree_race,
            "P_asan_ddl_query_race": self._p_asan_ddl_query_race,
            "P_asan_defrag_race": self._p_asan_defrag_race,
            "P_tx_cross_db": self._p_tx_cross_db,
            "P_tx_multi_watch": self._p_tx_multi_watch,
            "P_tx_lua_function": self._p_tx_lua_function,
            "P_tx_module_ops": self._p_tx_module_ops,
            "P_qsearch_quant_hnsw": self._p_qsearch_quant_hnsw,
            "P_qsearch_filtered_range": self._p_qsearch_filtered_range,
            "P_qsearch_geo_cjk_filter": self._p_qsearch_geo_cjk_filter,
            "P_qsearch_hybrid_churn": self._p_qsearch_hybrid_churn,
            "P_rdb_restore_fuzz": self._p_rdb_restore_fuzz,
            "P_rdb_file_fuzz": self._p_rdb_file_fuzz,
            "P_rdb_restart_ps9": self._p_rdb_restart_ps9,
        }
        fn = handlers.get(phase)
        if fn is None:
            raise ValueError(f"Unknown chaos phase: {phase}")
        self.pool.expect_memory_pressure = phase in {
            "P3_evict", "P_compound_fork_evict_ddl", "P_cluster_expire_evict", "P_extreme_zipf_lfu",
        }
        try:
            return fn(round_idx)
        finally:
            self.pool.expect_memory_pressure = False

    # ── P2: Expiration (E1..E7) ────────────────────────────────────────────
    def _p2_expire(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=15.0)
        rc = self.topo.replica.connect(decode_responses=False, timeout=15.0)
        try:
            # E1: Active expiration storm with hz=100
            mc.config_set("hz", "100")
            storm_n = 200 if self.cfg.mode == "smoke" else 2000
            pipe = mc.pipeline(transaction=False)
            for i in range(storm_n):
                k = f"hidx:vol:expstorm:{round_idx}:{i}"
                pipe.hset(k, mapping={"cat": "alpha", "price": "10", "title": "storm"})
                pipe.pexpire(k, 300)
                jk = f"jidx:vol:expstorm:{round_idx}:{i}"
                pipe.execute_command("JSON.SET", jk, "$", '{"tags":["alpha"],"price":10,"title":"storm"}')
                pipe.pexpire(jk, 300)
                bk = f"bf:vol:expstorm:{round_idx}:{i}"
                pipe.execute_command("BF.ADD", bk, f"v{i}")
                pipe.pexpire(bk, 300)
            pipe.execute()
            time.sleep(0.6)
            mc.config_set("hz", "10")

            # E2 & E5: Strict logical expiration on Master AND Replica (active expire OFF)
            mc.execute_command("DEBUG", "SET-ACTIVE-EXPIRE", "0")
            try:
                k_live = f"hidx:vol:lexp_live:{round_idx}"
                k_dead = f"hidx:vol:lexp_dead:{round_idx}"
                k_pers = f"hidx:vol:lexp_pers:{round_idx}"
                tag = f"lexp_{round_idx}"
                mc.hset(k_live, mapping={"cat": tag, "price": "1", "title": "live"})
                mc.hset(k_dead, mapping={"cat": tag, "price": "2", "title": "dead"})
                mc.hset(k_pers, mapping={"cat": tag, "price": "3", "title": "pers"})
                mc.pexpire(k_dead, 200)
                mc.pexpire(k_pers, 200)
                mc.persist(k_pers)

                # Wait for replica to sync before TTL elapses
                self.topo.wait_repl_synced(timeout_sec=10.0)
                time.sleep(0.35)

                # Master strict assertion
                m_res = mc.execute_command("FT.SEARCH", "idx_h", f"@cat:{{{tag}}}", "NOCONTENT")
                if int(m_res[0]) != 2:
                    raise AssertionError(f"E2 Master returned logically expired doc: {m_res}")

                # Replica strict assertion (before Master sends DEL)
                r_res = rc.execute_command("FT.SEARCH", "idx_h", f"@cat:{{{tag}}}", "NOCONTENT")
                if int(r_res[0]) != 2:
                    raise AssertionError(f"E5 Replica returned logically expired doc: {r_res}")

                # E3: JSON.SET preserves existing TTL
                jt = f"json:vol:ttlkeep:{round_idx}"
                mc.execute_command("JSON.SET", jt, "$", '{"a":1}')
                mc.expire(jt, 120)
                mc.execute_command("JSON.SET", jt, "$.a", "2")
                if mc.ttl(jt) <= 0:
                    raise AssertionError(f"E3 JSON.SET cleared TTL on {jt}")
                mc.unlink(k_live, k_dead, k_pers, jt)
            finally:
                mc.execute_command("DEBUG", "SET-ACTIVE-EXPIRE", "1")

            # E7: Same-name key isolation with EXPIRE/DEL
            mc.set("idx_h", "soak_user_key", ex=1)
            if mc.get("idx_h") != b"soak_user_key":
                raise AssertionError("E7 SET idx_h failed")
            mc.delete("idx_h")
            if not mc.execute_command("FT.INFO", "idx_h"):
                raise AssertionError("E7 DEL idx_h corrupted index")
            return f"storm={storm_n*3} keys, E2/E5 strict expiry OK"
        finally:
            mc.close()
            rc.close()

    # ── P3: Eviction (8 policies + maxmemory pressure) ─────────────────────
    def _begin_allkeys_eviction(self):
        # Let multi-command cycles finish before any persistent key can disappear.
        self.pool.pause()
        self.shadow.allkeys_eviction_active = True
        self.pool.resume()

    def _p3_evict(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=15.0)
        # Rotate through 2-3 policies per round (or all 8 across rounds).
        # In smoke mode (single round), explicitly cover all 3 policy families: noeviction, volatile-*, allkeys-*.
        policies_this_round: List[str] = []
        if self.cfg.mode == "smoke":
            policies_this_round = ["noeviction", "volatile-lru", "allkeys-lru"]
        else:
            for _ in range(4):
                policies_this_round.append(EVICTION_POLICIES[self._evict_round % len(EVICTION_POLICIES)])
                self._evict_round += 1

        try:
            orig_mm = f"{self.cfg.maxmemory_mb}mb"
            drop_mm = f"{self.cfg.evict_drop_mb}mb"
            fill_val = b"E" * self.cfg.budget.evict_fill_value_bytes
            evicted_before = int(mc.info("stats").get("evicted_keys", 0))

            for pol in policies_this_round:
                if pol.startswith("allkeys-") and not self.shadow.allkeys_eviction_active:
                    self._begin_allkeys_eviction()
                mc.config_set("maxmemory-policy", pol)
                if pol == "noeviction":
                    # Lower maxmemory temporarily to trigger OOM on writes, verify reads still work
                    used = int(mc.info("memory").get("used_memory", 0))
                    tight_mb = max(16, int(used // (1024 * 1024)))
                    mc.config_set("maxmemory", f"{tight_mb}mb")
                    oom_seen = False
                    for i in range(60):
                        try:
                            mc.set(f"evc:oom:{round_idx}:{i}", fill_val)
                        except redis.ResponseError as e:
                            if "OOM" in str(e) or "maxmemory" in str(e):
                                oom_seen = True
                                break
                            raise
                    # Readonly commands must still succeed under noeviction OOM
                    mc.execute_command("FT.SEARCH", "idx_h", "*", "LIMIT", "0", "1", "NOCONTENT")
                    mc.config_set("maxmemory", orig_mm)
                    # Cleanup any OOM filler keys
                    pipe = mc.pipeline(transaction=False)
                    for i in range(60):
                        pipe.unlink(f"evc:oom:{round_idx}:{i}")
                    pipe.execute()
                    self.journal.record("chaos", "EVICT_NOEVICT", pol, f"oom_seen={oom_seen}")
                else:
                    mem_info = mc.info("memory")
                    evict_used = max(0, int(mem_info.get("used_memory", 0)) - int(mem_info.get("mem_not_counted_for_evict", 0)))
                    used_mb = max(16, evict_used // (1024 * 1024))
                    headroom = 8 if self.cfg.mode == "smoke" else (16 if self.cfg.mode == "stress" else 64)
                    target_mb = min(self.cfg.evict_drop_mb, used_mb + headroom)
                    mc.config_set("maxmemory", f"{target_mb}mb")
                    mc.config_set("maxmemory-eviction-tenacity", "100")
                    # Fill mixed evictable data across all 3 modules + native strings to trigger real module evictions
                    fill_iters = 600 if self.cfg.mode == "smoke" else 4000
                    json_fill = '{"blob":"' + ("J" * max(1024, self.cfg.budget.evict_fill_value_bytes // 4)) + '","price":10,"tags":["alpha"],"title":"evc"}'
                    deadline = time.monotonic() + max(2.0, self.cfg.phase_sec / max(1, len(policies_this_round)))
                    for i in range(fill_iters):
                        if time.monotonic() >= deadline:
                            break
                        try:
                            m = i % 4
                            if m == 0:
                                mc.set(f"evc:fill:{round_idx}:{pol}:{i}", fill_val, ex=120)
                            elif m == 1:
                                jk = f"jidx:evc:efill:{round_idx}:{pol}:{i}"
                                mc.execute_command("JSON.SET", jk, "$", json_fill)
                                mc.expire(jk, 120)
                            elif m == 2:
                                hk = f"hidx:evc:efill:{round_idx}:{pol}:{i}"
                                mc.hset(hk, mapping={"cat": "alpha", "price": "99", "title": "evcfill", "pad": fill_val[:4096]})
                                mc.expire(hk, 120)
                            else:
                                bk = f"bf:evc:efill:{round_idx}:{pol}:{i}"
                                mc.execute_command("BF.RESERVE", bk, 0.01, 4000, "NONSCALING")
                                mc.execute_command("BF.ADD", bk, f"ev{i}")
                                mc.expire(bk, 120)
                        except redis.ResponseError:
                            break
                    # Verify search index definition survived allkeys-* eviction!
                    info = mc.execute_command("FT.INFO", "idx_h")
                    if not info:
                        raise AssertionError(f"idx_h lost under eviction policy {pol}")
                    mc.config_set("maxmemory-eviction-tenacity", "10")
                    mc.config_set("maxmemory", orig_mm)

            # Reset to default volatile-lru and remove temporary eviction filler keys
            mc.config_set("maxmemory-policy", "volatile-lru")
            mc.config_set("maxmemory", orig_mm)
            for pat in (
                f"evc:fill:{round_idx}:*",
                f"jidx:evc:efill:{round_idx}:*",
                f"hidx:evc:efill:{round_idx}:*",
                f"bf:evc:efill:{round_idx}:*",
            ):
                cursor = 0
                while True:
                    cursor, keys = mc.scan(cursor=cursor, match=pat, count=500)
                    if keys:
                        mc.unlink(*keys)
                    if cursor == 0:
                        break
            self.topo.wait_lazyfree_drained(self.topo.master)
            # If allkeys-* ran this round, reconcile shadow for gold keys legitimately evicted
            if any(p.startswith("allkeys-") for p in policies_this_round):
                self.pool.pause()
                try:
                    gold_recs = self.shadow.snapshot_by_class("gold")
                    for i in range(0, len(gold_recs), 500):
                        batch = gold_recs[i : i + 500]
                        pipe = mc.pipeline(transaction=False)
                        for rec in batch:
                            pipe.exists(rec.key)
                        for rec, ex in zip(batch, pipe.execute()):
                            if not ex:
                                self.shadow.delete(rec.key)
                    bootstrap_state(mc, self.shadow)
                    if not self.topo.wait_repl_synced(timeout_sec=30):
                        raise AssertionError("Eviction controls did not reach the replica")
                finally:
                    self.shadow.allkeys_eviction_active = False
                    self.pool.resume()
            else:
                self.shadow.allkeys_eviction_active = False
            evicted_after = int(mc.info("stats").get("evicted_keys", 0))
            return f"policies={policies_this_round}, evicted_delta={evicted_after - evicted_before}"
        finally:
            try:
                mc.config_set("maxmemory-policy", "volatile-lru")
                mc.config_set("maxmemory", f"{self.cfg.maxmemory_mb}mb")
                mc.config_set("maxmemory-eviction-tenacity", "10")
            except Exception:
                pass
            self.shadow.allkeys_eviction_active = False
            mc.close()

    # ── P4: Persistence (BGSAVE, BGREWRITEAOF, DEBUG RELOAD, DUMP/RESTORE) ─
    def _p4_persist(self, round_idx: int) -> str:
        with self.topo.fork_lock:
            self.topo.wait_no_fork_in_progress()
            mc = self.topo.master.connect(decode_responses=False, timeout=30.0)
            try:
                # PS1: BGSAVE under live traffic
                mc.bgsave()
                self.topo.wait_no_fork_in_progress()

                # PS2: BGREWRITEAOF (with RDB preamble -> exercises AuxSaveSearch)
                mc.bgrewriteaof()
                self.topo.wait_no_fork_in_progress()

                # PS8: DUMP / RESTORE round-trip for Bloom + JSON + indexed HASH
                test_pairs = [
                    (f"bf:evc:dr_src:{round_idx}", f"bf:evc:dr_dst:{round_idx}", "bf"),
                    (f"json:evc:dr_src:{round_idx}", f"json:evc:dr_dst:{round_idx}", "json"),
                    (f"hidx:evc:dr_src:{round_idx}", f"hidx:evc:dr_dst:{round_idx}", "hash"),
                ]
                mc.execute_command("BF.ADD", test_pairs[0][0], "dr_item")
                mc.execute_command("JSON.SET", test_pairs[1][0], "$", '{"dr":42}')
                mc.hset(test_pairs[2][0], mapping={"cat": "alpha", "price": "77", "title": "restored"})
                for src, dst, kind in test_pairs:
                    blob = mc.dump(src)
                    if not blob:
                        raise AssertionError(f"PS8 DUMP returned empty for {src}")
                    mc.restore(dst, 60000, blob, replace=True)
                    if kind == "bf" and mc.execute_command("BF.EXISTS", dst, "dr_item") != 1:
                        raise AssertionError("PS8 BF RESTORE lost item")
                    if kind == "json" and json.loads(mc.execute_command("JSON.GET", dst, "$"))[0]["dr"] != 42:
                        raise AssertionError("PS8 JSON RESTORE mismatch")
                mc.unlink(*[k for pair in test_pairs for k in pair[:2]])

                # PS3: DEBUG RELOAD on master (pause workers briefly to avoid spurious disconnect).
                # Note: DEBUG RELOAD silently drops expired keys locally without sending DEL to
                # replicas, so force a replica resync afterward to keep replication consistent.
                self.pool.pause()
                self.pool.allow_transient_disconnect = True
                try:
                    self.topo.wait_no_fork_in_progress()
                    mc.execute_command("DEBUG", "RELOAD")
                    # Verify search index survived DEBUG RELOAD via AUX v7
                    if not mc.execute_command("FT.INFO", "idx_h"):
                        raise AssertionError("PS3 idx_h missing after DEBUG RELOAD")
                    rc = self.topo.replica.connect(decode_responses=True, timeout=15.0)
                    try:
                        rc.replicaof("NO", "ONE")
                        time.sleep(0.2)
                        rc.replicaof("127.0.0.1", self.topo.master.port)
                    finally:
                        rc.close()
                    self.topo.wait_replica_online(timeout_sec=60.0)
                    self.topo.wait_no_fork_in_progress()
                finally:
                    self.pool.allow_transient_disconnect = False
                    self.pool.resume()

                return "BGSAVE + BGREWRITEAOF + DUMP/RESTORE + DEBUG RELOAD OK"
            finally:
                mc.close()

    # ── P5: Replication (partial sync + diskless/disk full sync) ───────────
    def _p5_repl(self, round_idx: int) -> str:
        with self.topo.fork_lock:
            self.topo.wait_no_fork_in_progress()
            mc = self.topo.master.connect(decode_responses=True, timeout=15.0)
            rc = self.topo.replica.connect(decode_responses=True, timeout=15.0)
            try:
                # RP3: Partial resync via CLIENT KILL TYPE replica
                p_before = int(mc.info("stats").get("sync_partial_ok", 0))
                mc.execute_command("CLIENT", "KILL", "TYPE", "replica")
                self.topo.wait_replica_online(timeout_sec=30.0)
                p_after = int(mc.info("stats").get("sync_partial_ok", 0))

                # RP1 / RP2: Full sync alternating diskless=yes (swapdb) vs diskless=no
                # In smoke mode (single round), exercise the stricter diskless=yes + swapdb path.
                diskless = "yes" if (self.cfg.mode == "smoke" or round_idx % 2 == 0) else "no"
                mc.config_set("repl-diskless-sync", diskless)
                rc.config_set("repl-diskless-load", "swapdb" if diskless == "yes" else "disabled")
                rc.replicaof("NO", "ONE")
                time.sleep(0.3)
                with self.pool.replica_demotion():
                    rc.replicaof("127.0.0.1", self.topo.master.port)
                self.topo.wait_replica_online(timeout_sec=60.0)
                self.topo.wait_no_fork_in_progress()
                return f"partial_ok_delta={p_after - p_before}, full_sync(diskless={diskless}) OK"
            finally:
                mc.close()
                rc.close()

    # ── P6: Failover (Master <-> Replica role swap) ────────────────────────
    def _p6_failover(self, round_idx: int) -> str:
        with self.topo.fork_lock:
            self.topo.wait_no_fork_in_progress()
            self.pool.pause()
            self.pool.allow_transient_disconnect = True
            try:
                self.topo.wait_repl_synced(timeout_sec=30.0)
                old_master = self.topo.master
                old_replica = self.topo.replica

                # Promote replica and demote old master
                rc = old_replica.connect(decode_responses=True, timeout=15.0)
                rc.replicaof("NO", "ONE")
                rc.close()

                mc = old_master.connect(decode_responses=True, timeout=15.0)
                mc.replicaof("127.0.0.1", old_replica.port)
                mc.close()

                self.topo.swap_roles()
                self.topo.wait_replica_online(timeout_sec=45.0)

                # Verify new master is writable & search index is intact
                nmc = self.topo.master.connect(decode_responses=True, timeout=15.0)
                try:
                    nmc.set(f"noise:failover:{round_idx}", "ok", ex=60)
                    if not nmc.execute_command("FT.INFO", "idx_h"):
                        raise AssertionError("P6 idx_h missing on promoted master")
                finally:
                    nmc.close()
                return f"swapped master -> {self.topo.master.name}:{self.topo.master.port}"
            finally:
                self.pool.allow_transient_disconnect = False
                self.pool.resume()

    # ── P7: Admin & Keyspace ops (RENAME, COPY, UNLINK, DDL churn, PAUSE) ──
    def _p7_admin(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=15.0)
        try:
            # AD3: RENAME indexed -> non-indexed -> indexed
            k1 = f"hidx:evc:ren_a:{round_idx}"
            k2 = f"other:evc:ren_b:{round_idx}"
            k3 = f"hidx:evc:ren_c:{round_idx}"
            tag = f"ren_{round_idx}"
            mc.hset(k1, mapping={"cat": tag, "price": "50", "title": "rename"})
            mc.rename(k1, k2)
            if int(mc.execute_command("FT.SEARCH", "idx_h", f"@cat:{{{tag}}}", "NOCONTENT")[0]) != 0:
                raise AssertionError("AD3 RENAME out of prefix left stale doc in idx_h")
            mc.rename(k2, k3)
            if int(mc.execute_command("FT.SEARCH", "idx_h", f"@cat:{{{tag}}}", "NOCONTENT")[0]) != 1:
                raise AssertionError("AD3 RENAME into prefix did not index doc")
            mc.unlink(k3)

            # AD4: COPY deep-copy for Bloom & JSON
            bsrc, bdst = f"bf:evc:cp_s:{round_idx}", f"bf:evc:cp_d:{round_idx}"
            mc.execute_command("BF.ADD", bsrc, "orig")
            mc.copy(bsrc, bdst, replace=True)
            mc.execute_command("BF.ADD", bdst, "only_dst")
            if mc.execute_command("BF.EXISTS", bsrc, "only_dst") != 0:
                raise AssertionError("AD4 BF COPY is not independent")
            jsrc, jdst = f"json:evc:cp_s:{round_idx}", f"json:evc:cp_d:{round_idx}"
            mc.execute_command("JSON.SET", jsrc, "$", '{"x":1}')
            mc.copy(jsrc, jdst, replace=True)
            mc.execute_command("JSON.SET", jdst, "$.x", "2")
            if json.loads(mc.execute_command("JSON.GET", jsrc, "$"))[0]["x"] != 1:
                raise AssertionError("AD4 JSON COPY is not independent")
            mc.unlink(bsrc, bdst, jsrc, jdst)

            # Temp index CREATE + ALTER + DROPINDEX DD churn
            for t in range(3):
                exercise_temp_index_lifecycle(mc, f"r{round_idx}_{t}")

            # AD7: Brief CLIENT PAUSE WRITE
            mc.execute_command("CLIENT", "PAUSE", "200", "WRITE")
            time.sleep(0.25)
            return "RENAME + COPY + DDL churn + CLIENT PAUSE OK"
        finally:
            mc.close()

    # ── P8: Defrag & Memory Purge ──────────────────────────────────────────
    def _p8_defrag(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=15.0)
        try:
            n = 300 if self.cfg.mode == "smoke" else 3000
            pipe = mc.pipeline(transaction=False)
            for i in range(n):
                pipe.execute_command("JSON.SET", f"json:evc:frag:{round_idx}:{i}", "$", json.dumps({"s": "a" * (32 + (i % 512))}))
            pipe.execute()
            # Delete 50% to create holes
            pipe = mc.pipeline(transaction=False)
            for i in range(0, n, 2):
                pipe.unlink(f"json:evc:frag:{round_idx}:{i}")
            pipe.execute()
            if self.topo.master.is_jemalloc:
                try:
                    mc.execute_command("MEMORY", "PURGE")
                except Exception:
                    pass
            # Clean remaining frag keys
            pipe = mc.pipeline(transaction=False)
            for i in range(1, n, 2):
                pipe.unlink(f"json:evc:frag:{round_idx}:{i}")
            pipe.execute()
            self.topo.wait_lazyfree_drained(self.topo.master)
            frag = float(mc.info("memory").get("mem_fragmentation_ratio", 0.0))
            if not self.topo.master.is_jemalloc:
                return f"SKIP_ACTIVEDEFRAG (non-jemalloc, hole_churn_ok, frag_ratio={frag:.2f})"
            return f"frag_ratio={frag:.2f}, jemalloc=True"
        finally:
            mc.close()

    # ── Compound 1: BGSAVE/AOF fork + allkeys-lru eviction + concurrent DDL ─
    def _p_compound_fork_evict_ddl(self, round_idx: int) -> str:
        """Compound chaos: simultaneous BGSAVE/BGREWRITEAOF + allkeys-lru eviction + DDL churn."""
        with self.topo.fork_lock:
            self.topo.wait_no_fork_in_progress(timeout_sec=60.0)
            mc = self.topo.master.connect(decode_responses=False, timeout=30.0)
            orig_mm = f"{self.cfg.maxmemory_mb}mb"
            fill_val = b"C" * self.cfg.budget.evict_fill_value_bytes
            is_smoke = self.cfg.mode == "smoke"
            stop_ddl = threading.Event()
            ddl_cycles = [0]
            ddl_errs: List[BaseException] = []

            def _ddl_churn_worker() -> None:
                dc = self.topo.master.connect(decode_responses=False, timeout=15.0)
                try:
                    c = 0
                    while not stop_ddl.is_set() and c < (4 if is_smoke else 12):
                        c += 1
                        tag = f"cmp_{round_idx}_{c}"
                        try:
                            exercise_temp_index_lifecycle(dc, tag)
                            ddl_cycles[0] += 1
                        except redis.ResponseError as re_err:
                            if not any(s in str(re_err) for s in ("OOM", "BUSY", "maxmemory")):
                                ddl_errs.append(re_err)
                                break
                        except Exception as exc:
                            ddl_errs.append(exc)
                            break
                finally:
                    dc.close()

            ddl_t = threading.Thread(target=_ddl_churn_worker, name="soak-cmp-ddl", daemon=True)
            try:
                ev_before = int(mc.info("stats").get("evicted_keys", 0))
                mem_info = mc.info("memory")
                evict_used = max(0, int(mem_info.get("used_memory", 0)) - int(mem_info.get("mem_not_counted_for_evict", 0)))
                used_mb = max(16, evict_used // (1024 * 1024))
                headroom = 6 if is_smoke else (16 if self.cfg.mode == "stress" else 48)
                target_mb = min(self.cfg.evict_drop_mb, used_mb + headroom)

                self._begin_allkeys_eviction()
                mc.config_set("maxmemory-policy", "allkeys-lru")
                mc.config_set("maxmemory", f"{target_mb}mb")
                mc.config_set("maxmemory-eviction-tenacity", "100")

                ddl_t.start()
                # Trigger BGSAVE while pumping evictable keys + concurrent DDL
                try:
                    mc.bgsave()
                except redis.ResponseError:
                    pass

                fill_n = 350 if is_smoke else 2000
                deadline = time.monotonic() + (3.0 if is_smoke else min(12.0, float(self.cfg.phase_sec)))
                for i in range(fill_n):
                    if time.monotonic() >= deadline:
                        break
                    try:
                        if i % 3 == 0:
                            mc.set(f"evc:cmp:{round_idx}:{i}", fill_val, ex=60)
                        elif i % 3 == 1:
                            jk = f"jidx:evc:cmp:{round_idx}:{i}"
                            mc.execute_command("JSON.SET", jk, "$", '{"tags":["alpha"],"price":12,"title":"cmp","b":"' + ("M" * 4096) + '"}')
                            mc.expire(jk, 60)
                        else:
                            hk = f"hidx:evc:cmp:{round_idx}:{i}"
                            mc.hset(hk, mapping={"cat": "alpha", "price": "12", "title": "cmp", "pad": fill_val[:4096]})
                            mc.expire(hk, 60)
                    except redis.ResponseError:
                        break

                self.topo.wait_no_fork_in_progress(timeout_sec=60.0)
                try:
                    mc.bgrewriteaof()
                except redis.ResponseError:
                    pass
                self.topo.wait_no_fork_in_progress(timeout_sec=60.0)

                stop_ddl.set()
                ddl_t.join(timeout=10.0)
                if ddl_errs:
                    raise AssertionError(f"P_compound_fork_evict_ddl DDL error: {ddl_errs[0]}")

                mc.config_set("maxmemory-eviction-tenacity", "10")
                mc.config_set("maxmemory-policy", "volatile-lru")
                mc.config_set("maxmemory", orig_mm)

                for pat in (f"evc:cmp:{round_idx}:*", f"jidx:evc:cmp:{round_idx}:*", f"hidx:evc:cmp:{round_idx}:*"):
                    cursor = 0
                    while True:
                        cursor, keys = mc.scan(cursor=cursor, match=pat, count=500)
                        if keys:
                            mc.unlink(*keys)
                        if cursor == 0:
                            break
                self.topo.wait_lazyfree_drained(self.topo.master, timeout_sec=30.0)

                # Reconcile any gold keys legitimately evicted under allkeys-lru
                self.pool.pause(timeout_sec=20.0)
                try:
                    gold_recs = self.shadow.snapshot_by_class("gold")
                    for i in range(0, len(gold_recs), 500):
                        batch = gold_recs[i : i + 500]
                        pipe = mc.pipeline(transaction=False)
                        for rec in batch:
                            pipe.exists(rec.key)
                        for rec, ex in zip(batch, pipe.execute()):
                            if not ex:
                                self.shadow.delete(rec.key)
                    bootstrap_state(mc, self.shadow)
                    if not self.topo.wait_repl_synced(timeout_sec=30):
                        raise AssertionError("Eviction controls did not reach the replica")
                finally:
                    self.shadow.allkeys_eviction_active = False
                    self.pool.resume()

                for core_idx in ("idx_h", "idx_j", "idx_v", "idx_vflat"):
                    if not mc.execute_command("FT.INFO", core_idx):
                        raise AssertionError(f"P_compound_fork_evict_ddl: core index {core_idx} lost")

                ev_after = int(mc.info("stats").get("evicted_keys", 0))
                return f"BGSAVE+BGREWRITEAOF+allkeys_lru(evicted={ev_after - ev_before})+ddl_cycles={ddl_cycles[0]} OK"
            finally:
                stop_ddl.set()
                if ddl_t.is_alive():
                    ddl_t.join(timeout=5.0)
                try:
                    mc.config_set("maxmemory-eviction-tenacity", "10")
                    mc.config_set("maxmemory-policy", "volatile-lru")
                    mc.config_set("maxmemory", orig_mm)
                except Exception:
                    pass
                self.shadow.allkeys_eviction_active = False
                mc.close()

    # ── Compound 2: FT.CURSOR across mass EXPIRE + UNLINK + DEBUG RELOAD (E6/Q9) ─
    def _p_compound_cursor_chaos(self, round_idx: int) -> str:
        """Exercise open FT.AGGREGATE cursors surviving mass expiry/delete and cleanly failing after DEBUG RELOAD."""
        mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
        is_smoke = self.cfg.mode == "smoke"
        n_docs = 60 if is_smoke else 240
        n_cursors = 12 if is_smoke else 28
        pfx = f"hidx:evc:curch:{round_idx}:"
        try:
            pipe = mc.pipeline(transaction=False)
            for i in range(n_docs):
                k = f"{pfx}{i}"
                pipe.hset(k, mapping={"cat": "alpha", "price": str(i + 1), "title": "curchaos"})
                pipe.pexpire(k, 350)
            pipe.execute()

            # Open a batch of cursors while short-TTL docs are live
            cids: List[int] = []
            for _ in range(n_cursors):
                res = mc.execute_command(
                    "FT.AGGREGATE", "idx_h", "*",
                    "GROUPBY", "1", "@cat", "REDUCE", "COUNT", "0", "AS", "cnt",
                    "WITHCURSOR", "COUNT", "1", "MAXIDLE", "15000",
                )
                if isinstance(res, (list, tuple)) and len(res) >= 2 and int(res[1]) > 0:
                    cids.append(int(res[1]))

            # E6: Wait for mass expiration + UNLINK half while cursors are open, then read first half
            half_keys = [f"{pfx}{i}" for i in range(0, n_docs, 2)]
            if half_keys:
                mc.unlink(*half_keys)
            time.sleep(0.45)

            mid = len(cids) // 2
            drained = 0
            for cid in cids[:mid]:
                cur = cid
                steps = 0
                while cur != 0 and steps < 20:
                    r2 = mc.execute_command("FT.CURSOR", "READ", "idx_h", str(cur), "COUNT", "2")
                    cur = int(r2[1]) if isinstance(r2, (list, tuple)) and len(r2) >= 2 else 0
                    steps += 1
                drained += 1

            # Q9: DEBUG RELOAD while second half of cursors are still open -> must cleanly reject cursor reads
            invalidated = 0
            with self.topo.fork_lock:
                self.pool.pause(timeout_sec=20.0)
                self.pool.allow_transient_disconnect = True
                try:
                    self.topo.wait_no_fork_in_progress(timeout_sec=60.0)
                    mc.execute_command("DEBUG", "RELOAD")
                    for cid in cids[mid:]:
                        rejected = False
                        try:
                            mc.execute_command("FT.CURSOR", "READ", "idx_h", str(cid), "COUNT", "2")
                        except redis.ResponseError:
                            rejected = True
                        if not rejected:
                            raise AssertionError(f"Q9: Cursor {cid} unexpectedly survived DEBUG RELOAD")
                        invalidated += 1
                    # Force replica resync after DEBUG RELOAD (matches P4_persist semantics)
                    rc = self.topo.replica.connect(decode_responses=True, timeout=15.0)
                    try:
                        rc.replicaof("NO", "ONE")
                        time.sleep(0.2)
                        rc.replicaof("127.0.0.1", self.topo.master.port)
                    finally:
                        rc.close()
                    self.topo.wait_replica_online(timeout_sec=60.0)
                    self.topo.wait_no_fork_in_progress(timeout_sec=60.0)
                finally:
                    self.pool.allow_transient_disconnect = False
                    self.pool.resume()

            return f"cursors={len(cids)}, E6_drained_after_expire={drained}, Q9_invalidated_after_reload={invalidated} OK"
        finally:
            try:
                cursor = 0
                while True:
                    cursor, keys = mc.scan(cursor=cursor, match=f"{pfx}*", count=500)
                    if keys:
                        mc.unlink(*keys)
                    if cursor == 0:
                        break
            except Exception:
                pass
            mc.close()

    # ── Crash-Recovery Helpers (PS6 / FO3 / PS7) ───────────────────────────
    def _write_durability_barrier(
        self,
        mc: redis.Redis,
        tag: str,
        fsync_on_master: bool = True,
    ) -> List[tuple[str, str, int]]:
        """Write confirmed barrier keys across JSON, indexed HASH, and BF, then WAIT 1."""
        barrier_keys: List[tuple[str, str, int]] = []
        if fsync_on_master:
            mc.config_set("appendfsync", "always")
        try:
            # 1. JSON barrier key (indexed by idx_j)
            jk = f"jidx:gold:barrier_{tag}"
            jrec = self.shadow.get(jk)
            jver = (jrec.version + 1) if jrec else 1
            jdoc = make_json_doc(jk, jver)
            mc.execute_command("JSON.SET", jk, "$", json.dumps(jdoc))
            self.shadow.put(
                jk,
                "json_idx",
                "gold",
                jver,
                digest=digest_obj(jdoc),
                meta={"tags": jdoc["tags"], "price": jdoc["price"]},
            )
            barrier_keys.append((jk, "json_idx", jver))

            # 2. HASH barrier key (indexed by idx_h)
            hk = f"hidx:gold:barrier_{tag}"
            hrec = self.shadow.get(hk)
            hver = (hrec.version + 1) if hrec else 1
            mc.hset(
                hk,
                mapping={
                    "_k": hk,
                    "_v": str(hver),
                    "cat": "alpha",
                    "price": str(1000 + hver),
                    "title": f"barrier {tag}",
                    "loc": "0.00,0.00",
                },
            )
            self.shadow.put(hk, "hash_idx", "gold", hver, meta={"cat": "alpha", "price": 1000 + hver})
            barrier_keys.append((hk, "hash_idx", hver))

            # 3. Bloom barrier key
            bk = f"bf:gold:barrier_{tag}"
            brec = self.shadow.get(bk)
            bver = (brec.version + 1) if brec else 1
            bitem = f"barrier@{tag}:v{bver}"
            if not mc.exists(bk):
                mc.execute_command("BF.RESERVE", bk, 0.01, 200, "EXPANSION", 2)
            mc.execute_command("BF.ADD", bk, bitem)
            items = list(brec.meta.get("items", [])) if brec else []
            items.append(bitem)
            self.shadow.put(bk, "bf", "gold", bver, meta={"items": items[-8:]})
            barrier_keys.append((bk, "bf", bver))

            # Ensure replica also received the barrier and advance acked_version for all gold keys
            acks = mc.execute_command("WAIT", 1, 5000)
            if int(acks) < 1:
                raise AssertionError(f"Durability barrier WAIT 1 returned {acks} < 1")
            self.shadow.mark_acked()
        finally:
            if fsync_on_master:
                try:
                    mc.config_set("appendfsync", "everysec")
                except Exception:
                    pass
        return barrier_keys

    def _verify_and_reconcile_after_crash(
        self,
        mc: redis.Redis,
        phase_label: str,
        barrier_keys: List[tuple[str, str, int]],
    ) -> str:
        """Verify zero loss of acked writes and reconcile un-fsynced tail in ShadowModel."""
        # 1. Verify explicit barrier keys across all 3 modules
        for key, mod, exp_ver in barrier_keys:
            if mod == "json_idx":
                raw = mc.execute_command("JSON.GET", key, "$")
                if raw is None:
                    raise AssertionError(f"{phase_label}: Acked JSON barrier key lost: {key}")
                got = json.loads(raw)[0]
                if int(got.get("_v", -1)) < exp_ver or got.get("_k") != key:
                    raise AssertionError(
                        f"{phase_label}: Acked JSON barrier mismatch on {key}: got={got.get('_v')} < {exp_ver}"
                    )
            elif mod == "hash_idx":
                got_v = mc.hget(key, "_v")
                if got_v is None or int(got_v) < exp_ver:
                    raise AssertionError(
                        f"{phase_label}: Acked HASH barrier lost/rolled back on {key}: got={got_v!r} < {exp_ver}"
                    )
            elif mod == "bf":
                rec = self.shadow.get(key)
                if not mc.exists(key) or rec is None:
                    raise AssertionError(f"{phase_label}: Acked BF barrier key lost: {key}")
                for it in rec.meta.get("items", []):
                    if mc.execute_command("BF.EXISTS", key, it) != 1:
                        raise AssertionError(f"{phase_label}: Acked BF barrier false negative on {key} item={it}")

        # 2. Verify all acked gold JSON keys & reconcile any un-fsynced version bumps
        reconciled = 0
        for mod in ("json", "json_idx"):
            for rec in self.shadow.snapshot_by_module(mod):
                raw = mc.execute_command("JSON.GET", rec.key, "$")
                if raw is None:
                    if rec.key_class == "gold" and rec.acked_version > 0:
                        raise AssertionError(f"{phase_label}: Acked gold JSON key lost: {rec.key}")
                    self.shadow.delete(rec.key)
                    reconciled += 1
                    continue
                got = json.loads(raw)[0]
                got_v = int(got.get("_v", -1))
                if got.get("_k") != rec.key:
                    raise AssertionError(f"{phase_label}: Corrupted JSON _k on {rec.key}: {got.get('_k')!r}")
                if rec.key_class == "gold" and rec.acked_version > 0 and got_v < rec.acked_version:
                    raise AssertionError(
                        f"{phase_label}: Acked gold JSON rolled back on {rec.key}: "
                        f"got _v={got_v} < acked={rec.acked_version}"
                    )
                if got_v > rec.version:
                    raise AssertionError(
                        f"{phase_label}: Unexpected future JSON version on {rec.key}: got {got_v} > {rec.version}"
                    )
                if got_v != rec.version or digest_obj(got) != rec.digest:
                    # Un-fsynced tail rolled back to an older valid version >= acked_version
                    meta = {"tags": got.get("tags", []), "price": got.get("price", 0)} if mod == "json_idx" else {}
                    self.shadow.put(
                        rec.key,
                        mod,
                        rec.key_class,
                        got_v,
                        digest=digest_obj(got),
                        ttl_deadline=rec.ttl_deadline,
                        meta=meta,
                        acked_version=min(rec.acked_version, got_v),
                    )
                    reconciled += 1

        # 3. Reconcile BF keys (discard un-fsynced items not present after recovery)
        for rec in self.shadow.snapshot_by_module("bf"):
            if not mc.exists(rec.key):
                if rec.key_class == "gold" and rec.acked_version > 0:
                    raise AssertionError(f"{phase_label}: Acked gold BF key lost: {rec.key}")
                self.shadow.delete(rec.key)
                reconciled += 1
                continue
            live_items = [it for it in rec.meta.get("items", []) if mc.execute_command("BF.EXISTS", rec.key, it) == 1]
            if len(live_items) != len(rec.meta.get("items", [])):
                self.shadow.put(
                    rec.key,
                    "bf",
                    rec.key_class,
                    rec.version,
                    ttl_deadline=rec.ttl_deadline,
                    meta={**rec.meta, "items": live_items},
                    acked_version=rec.acked_version,
                )
                reconciled += 1

        # 3b. Reconcile indexed HASH keys (verify acked gold keys, reconcile un-fsynced tail)
        for rec in self.shadow.snapshot_by_module("hash_idx"):
            hvals = mc.hmget(rec.key, "_k", "_v", "cat", "price")
            if all(v is None for v in hvals):
                if rec.key_class == "gold" and rec.acked_version > 0:
                    raise AssertionError(f"{phase_label}: Acked gold HASH key lost: {rec.key}")
                self.shadow.delete(rec.key)
                reconciled += 1
                continue
            got_k = hvals[0].decode() if isinstance(hvals[0], bytes) else str(hvals[0])
            got_v = int(hvals[1]) if hvals[1] is not None else -1
            if got_k != rec.key:
                raise AssertionError(f"{phase_label}: Corrupted HASH _k on {rec.key}: {got_k!r}")
            if rec.key_class == "gold" and rec.acked_version > 0 and got_v < rec.acked_version:
                raise AssertionError(
                    f"{phase_label}: Acked gold HASH rolled back on {rec.key}: got _v={got_v} < acked={rec.acked_version}"
                )
            if got_v != rec.version:
                got_cat = hvals[2].decode() if isinstance(hvals[2], bytes) else str(hvals[2] or "")
                got_price = int(hvals[3]) if hvals[3] is not None else 0
                self.shadow.put(
                    rec.key,
                    "hash_idx",
                    rec.key_class,
                    got_v,
                    ttl_deadline=rec.ttl_deadline,
                    meta={"cat": got_cat, "price": got_price},
                    acked_version=min(rec.acked_version, got_v),
                )
                reconciled += 1

        # 4. Verify core search indices survived crash recovery
        for idx in ("idx_h", "idx_j", "idx_v", "idx_vflat"):
            if not mc.execute_command("FT.INFO", idx):
                raise AssertionError(f"{phase_label}: Search index {idx} missing after crash recovery")

        return f"barriers={len(barrier_keys)} OK, reconciled={reconciled}"

    # ── P_crash_ps6: SIGKILL Master + AOF Recovery ─────────────────────────
    def _p_crash_ps6(self, round_idx: int) -> str:
        with self.topo.fork_lock:
            self.topo.wait_no_fork_in_progress()
            self.pool.pause()
            self.pool.allow_transient_disconnect = True
            try:
                mc = self.topo.master.connect(decode_responses=False, timeout=15.0)
                try:
                    barrier_keys = self._write_durability_barrier(mc, f"ps6_r{round_idx}", fsync_on_master=True)
                    # Exercise BGREWRITEAOF + kill-9 in smoke and even rounds; live_write in odd non-smoke rounds
                    kill_ctx = "bgrewriteaof" if (self.cfg.mode == "smoke" or round_idx % 2 == 0) else "live_write"
                    if kill_ctx == "bgrewriteaof":
                        try:
                            mc.bgrewriteaof()
                        except Exception:
                            kill_ctx = "live_write"
                finally:
                    mc.close()

                # Brief un-acked write burst and SIGKILL master while writes are actively in flight
                self.pool.resume()
                time.sleep(0.20)
                self.journal.record("chaos", "KILL9_MASTER", self.topo.master.name, f"ctx={kill_ctx}")
                self.topo.master.stop(force_kill=True)
                self.pool.pause()

                # Restart master from its existing conf + AOF
                self.topo.master.write_conf(replicaof=None)
                self.topo.master.start(timeout_sec=45.0)
                self.topo.wait_replica_online(timeout_sec=60.0)
                self.topo.wait_repl_synced(timeout_sec=60.0)

                mc2 = self.topo.master.connect(decode_responses=False, timeout=15.0)
                try:
                    detail = self._verify_and_reconcile_after_crash(mc2, "PS6", barrier_keys)
                finally:
                    mc2.close()
                return f"kill9_master({kill_ctx}) + AOF recovery OK ({detail})"
            finally:
                self.pool.allow_transient_disconnect = False
                self.pool.resume()

    # ── P_crash_fo3: SIGKILL Master -> Promote Replica -> Old Master Rejoins
    def _p_crash_fo3(self, round_idx: int) -> str:
        with self.topo.fork_lock:
            self.topo.wait_no_fork_in_progress()
            self.pool.pause()
            self.pool.allow_transient_disconnect = True
            try:
                mc = self.topo.master.connect(decode_responses=False, timeout=15.0)
                try:
                    barrier_keys = self._write_durability_barrier(mc, f"fo3_r{round_idx}", fsync_on_master=False)
                finally:
                    mc.close()

                old_master = self.topo.master
                old_replica = self.topo.replica

                # Resume live writes and SIGKILL old master mid-flight to create an un-replicated tail
                self.pool.resume()
                time.sleep(0.15)
                self.journal.record("chaos", "KILL9_FO3", old_master.name)
                old_master.stop(force_kill=True)
                self.pool.pause()

                # Promote replica to new master and persist its new standalone conf
                rc = old_replica.connect(decode_responses=True, timeout=15.0)
                try:
                    rc.replicaof("NO", "ONE")
                finally:
                    rc.close()
                old_replica.write_conf(replicaof=None)

                self.topo.swap_roles()

                # Restart old master as replica of new master (discards any diverged state via resync)
                old_master.write_conf(replicaof=("127.0.0.1", self.topo.master.port))
                old_master.start(timeout_sec=45.0)
                self.topo.wait_replica_online(timeout_sec=60.0)
                self.topo.wait_repl_synced(timeout_sec=60.0)

                nmc = self.topo.master.connect(decode_responses=False, timeout=15.0)
                try:
                    detail = self._verify_and_reconcile_after_crash(nmc, "FO3", barrier_keys)
                finally:
                    nmc.close()
                return f"kill9_fo3 -> new_master={self.topo.master.name}:{self.topo.master.port} ({detail})"
            finally:
                self.pool.allow_transient_disconnect = False
                self.pool.resume()

    # ── P_crash_ps7: Truncated / Corrupted AOF Tail Tolerance ──────────────
    def _p_crash_ps7(self, round_idx: int) -> str:
        with self.topo.fork_lock:
            self.topo.wait_no_fork_in_progress()
            tmp_dir = tempfile.mkdtemp(prefix=f"soak_ps7_r{round_idx}_")
            tmp_node: RedisNode | None = None
            try:
                src_aof_dir = os.path.join(self.topo.master.workdir, "appendonlydir")
                if not os.path.isdir(src_aof_dir):
                    return "SKIP (appendonlydir not found)"
                dst_aof_dir = os.path.join(tmp_dir, "appendonlydir")
                shutil.copytree(src_aof_dir, dst_aof_dir)

                incr_files = sorted(glob.glob(os.path.join(dst_aof_dir, "*.incr.aof")))
                if not incr_files:
                    return "SKIP (no *.incr.aof found)"
                target_aof = incr_files[-1]
                orig_size = os.path.getsize(target_aof)
                if orig_size > 32:
                    # Truncate mid-record at the tail to simulate power loss mid-write
                    cut = min(23, orig_size // 4)
                    with open(target_aof, "r+b") as f:
                        f.truncate(orig_size - cut)
                    mode_desc = f"truncated {cut}B from {orig_size}B"
                else:
                    # Append an incomplete module command record
                    with open(target_aof, "ab") as f:
                        f.write(b"*4\r\n$8\r\nJSON.SET\r\n$11\r\njson:evc:tr\r\n$1\r\n$\r\n$9\r\n{\"a\":")
                    mode_desc = "appended partial JSON.SET record"

                tmp_node = RedisNode(f"ps7_r{round_idx}", find_free_port(), tmp_dir, self.cfg)
                tmp_node.write_conf(
                    replicaof=None,
                    appendonly=True,
                    extra_lines=["aof-load-truncated yes"],
                )
                tmp_node.start(timeout_sec=45.0)
                bugs = tmp_node.check_log_for_bugs()
                if bugs:
                    raise AssertionError(f"PS7 truncated AOF triggered bug markers: {bugs[:3]}")
                tc = tmp_node.connect(decode_responses=True, timeout=10.0)
                try:
                    if not tc.execute_command("FT.INFO", "idx_h"):
                        raise AssertionError("PS7 idx_h missing after truncated AOF load")
                finally:
                    tc.close()
                return f"truncated AOF load OK ({mode_desc})"
            finally:
                if tmp_node is not None:
                    tmp_node.stop(save=False)
                shutil.rmtree(tmp_dir, ignore_errors=True)

    # ── Cluster Profile Phases (MIGRATE, Failover, Outage, Expire/Evict) ──
    def _start_cluster_disruption(self, outage_shard=None):
        # Drain multi-command cycles and replicate their results before the first
        # cut. Workers then continue on separate pressure keys throughout the fault.
        self.pool.pause()
        try:
            if not self.topo.wait_converged(timeout_sec=30.0):
                raise AssertionError("Replicas did not catch up before cluster disruption")
            if outage_shard is not None and self.cfg.trace_outage:
                self.pool.outage_trace = OutageTrace(self.topo, self.shadow, outage_shard)
            self.pool.allow_transient_disconnect = True
        finally:
            self.pool.resume()

    def _p_cluster_migrate(self, round_idx: int) -> str:
        assert isinstance(self.topo, ClusterTopology)
        self._start_cluster_disruption()
        try:
            # Collect populated slots across shards (HASH, JSON, VECTOR) to bounce continuously
            max_slots = 6 if self.cfg.mode == "smoke" else 16
            cand_keys = (
                [control_key("queue")]  # shared slot with RateLimit and all CRDT types
                + [r.key for r in self.shadow.snapshot_by_module("hash_idx")[:24]]
                + [r.key for r in self.shadow.snapshot_by_module("json_idx")[:24]]
                + [r.key for r in self.shadow.snapshot_by_module("vec")[:16]]
            )
            p0 = self.topo.shards[0].primary.connect(decode_responses=True, timeout=5.0)
            try:
                slots: List[int] = []
                seen: set[int] = set()
                for k in cand_keys:
                    s = int(p0.execute_command("CLUSTER", "KEYSLOT", k))
                    if s not in seen:
                        seen.add(s)
                        slots.append(s)
                    if len(slots) >= max_slots:
                        break
            finally:
                p0.close()

            deadline = time.monotonic() + (2.0 if self.cfg.mode == "smoke" else float(self.cfg.phase_sec))
            migrated_ops = 0
            total_keys = 0
            idx_cursor = 0
            while slots:
                s = slots[idx_cursor % len(slots)]
                idx_cursor += 1
                src_idx = self.topo.slot_owner_shard(s)
                dst_idx = (src_idx + 1) % 3
                moved = self.topo.migrate_slot(s, src_idx, dst_idx)
                total_keys += moved
                migrated_ops += 1
                self.journal.record("chaos", "CLUSTER_MIGRATE", f"slot:{s}", f"{src_idx}->{dst_idx} keys={moved}")
                # Verify source shard has 0 keys left in the migrated slot
                sc = self.topo.shards[src_idx].primary.connect(decode_responses=True, timeout=5.0)
                try:
                    rem = int(sc.execute_command("CLUSTER", "COUNTKEYSINSLOT", s))
                    if rem != 0:
                        raise AssertionError(f"P_cluster_migrate: slot {s} still has {rem} keys on src shard {src_idx}")
                finally:
                    sc.close()
                if migrated_ops >= 4 and time.monotonic() >= deadline:
                    break
                time.sleep(0.15)

            self.topo.wait_cluster_ok(timeout_sec=30.0)
            self.topo.wait_converged(timeout_sec=30.0)
            return f"migrated_ops={migrated_ops}, moved_keys={total_keys}, unique_slots={len(slots)}"
        finally:
            self.pool.allow_transient_disconnect = False

    def _p_cluster_failover(self, round_idx: int) -> str:
        assert isinstance(self.topo, ClusterTopology)
        self._start_cluster_disruption()
        self.shadow.unreconciled_failover = True
        try:
            # In non-smoke runs, perform multiple failovers across the phase window including
            # a round-trip flip (A -> B -> A) on the same shard to stress epoch & RPC churn.
            base = (round_idx - 1) % 3
            flip_plan = [base] if self.cfg.mode == "smoke" else [base, base, (base + 1) % 3, (base + 2) % 3]
            deadline = time.monotonic() + float(self.cfg.phase_sec)
            flips_done: List[str] = []

            for step_i, shard_idx in enumerate(flip_plan):
                if step_i > 0 and time.monotonic() >= deadline:
                    break
                self.journal.record("chaos", "CLUSTER_FAILOVER_KILL9", f"shard:{shard_idx}")
                detail = self.topo.failover_shard(shard_idx, use_kill9=True)
                flips_done.append(f"s{shard_idx}->{self.topo.shards[shard_idx].primary.name}")

                # Verify distributed FT.SEARCH + FT.HYBRID work on the newly promoted primary
                np_c = self.topo.shards[shard_idx].primary.connect(decode_responses=False, timeout=10.0)
                try:
                    if not np_c.execute_command("FT.INFO", "idx_h"):
                        raise AssertionError("P_cluster_failover: idx_h missing on promoted shard primary")
                    qb, _ = make_vec_bytes(f"fo_probe_{step_i}", 1, self.cfg.budget.vec_dim)
                    np_c.execute_command(
                        "FT.HYBRID", "idx_v", "SEARCH", "fast",
                        "VSIM", "@emb", "$q", "KNN", "5",
                        "COMBINE", "RRF", "PARAMS", "2", "q", qb,
                        "NOCONTENT", "LIMIT", "0", "5", "DIALECT", "2",
                    )
                finally:
                    np_c.close()

                # Let live traffic hammer the new primary before the next flip
                if step_i + 1 < len(flip_plan) and time.monotonic() < deadline:
                    time.sleep(min(3.0, max(0.5, deadline - time.monotonic())))

            # Pause briefly to reconcile shadow for any un-replicated tail lost to SIGKILL
            self.pool.pause(timeout_sec=20.0)
            rc = self.topo.connect_cluster(decode_responses=False, timeout=15.0)
            reconciled = 0
            try:
                for mod in ("json", "json_idx"):
                    for rec in self.shadow.snapshot_by_module(mod):
                        raw = rc.execute_command("JSON.GET", rec.key, "$")
                        if raw is None:
                            self.shadow.delete(rec.key)
                            reconciled += 1
                            continue
                        got = json.loads(raw)[0]
                        got_v = int(got.get("_v", -1))
                        if got.get("_k") != rec.key:
                            raise AssertionError(f"P_cluster_failover: corrupted JSON _k on {rec.key}")
                        if got_v != rec.version or digest_obj(got) != rec.digest:
                            meta = {"tags": got.get("tags", []), "price": got.get("price", 0)} if mod == "json_idx" else {}
                            self.shadow.put(
                                rec.key,
                                mod,
                                rec.key_class,
                                got_v,
                                digest=digest_obj(got),
                                ttl_deadline=rec.ttl_deadline,
                                meta=meta,
                            )
                            reconciled += 1
                for rec in self.shadow.snapshot_by_module("bf"):
                    if not rc.exists(rec.key):
                        self.shadow.delete(rec.key)
                        reconciled += 1
                        continue
                    live_items = [it for it in rec.meta.get("items", []) if rc.execute_command("BF.EXISTS", rec.key, it) == 1]
                    if len(live_items) != len(rec.meta.get("items", [])):
                        self.shadow.put(
                            rec.key,
                            "bf",
                            rec.key_class,
                            rec.version,
                            ttl_deadline=rec.ttl_deadline,
                            meta={**rec.meta, "items": live_items},
                        )
                        reconciled += 1
                for rec in self.shadow.snapshot_by_module("hash_idx"):
                    hvals = rc.hmget(rec.key, "_k", "_v", "cat", "price")
                    if all(v is None for v in hvals):
                        self.shadow.delete(rec.key)
                        reconciled += 1
                        continue
                    got_k = hvals[0].decode() if isinstance(hvals[0], bytes) else str(hvals[0])
                    got_v = int(hvals[1]) if hvals[1] is not None else -1
                    if got_k != rec.key:
                        raise AssertionError(f"P_cluster_failover: corrupted HASH _k on {rec.key}: {got_k!r}")
                    if got_v != rec.version:
                        got_cat = hvals[2].decode() if isinstance(hvals[2], bytes) else str(hvals[2] or "")
                        got_price = int(hvals[3]) if hvals[3] is not None else 0
                        self.shadow.put(
                            rec.key,
                            "hash_idx",
                            rec.key_class,
                            got_v,
                            ttl_deadline=rec.ttl_deadline,
                            meta={"cat": got_cat, "price": got_price},
                        )
                        reconciled += 1
            finally:
                rc.close()
                self.pool.resume()

            return f"flips={len(flips_done)} ({','.join(flips_done)}), reconciled={reconciled}"
        finally:
            self.shadow.unreconciled_failover = False
            self.pool.allow_transient_disconnect = False

    # ── Compound 3: Cluster live slot MIGRATE interrupted by SIGKILL failover ─
    def _p_cluster_migrate_kill(self, round_idx: int) -> str:
        """Start live slot MIGRATE from a shard while workers write, then SIGKILL source primary mid-flight."""
        assert isinstance(self.topo, ClusterTopology)
        self._start_cluster_disruption()
        self.shadow.unreconciled_failover = True
        try:
            target_shard = round_idx % 3
            dst_shard = (target_shard + 1) % 3
            cand_keys = (
                [r.key for r in self.shadow.snapshot_by_module("hash_idx")[:40]]
                + [r.key for r in self.shadow.snapshot_by_module("json_idx")[:40]]
                + [r.key for r in self.shadow.snapshot_by_module("vec")[:20]]
            )
            p0 = self.topo.shards[0].primary.connect(decode_responses=True, timeout=5.0)
            target_slots: List[int] = []
            try:
                seen: set[int] = set()
                for k in cand_keys:
                    s = int(p0.execute_command("CLUSTER", "KEYSLOT", k))
                    if s not in seen and self.topo.slot_owner_shard(s) == target_shard:
                        seen.add(s)
                        target_slots.append(s)
                    if len(target_slots) >= 6:
                        break
            finally:
                p0.close()

            mig_started = threading.Event()
            mig_moved = [0]

            def _bg_migrate() -> None:
                mig_started.set()
                for s in target_slots:
                    try:
                        mig_moved[0] += self.topo.migrate_slot(s, target_shard, dst_shard)
                    except Exception:
                        # Expected when source primary is SIGKILLed mid-migration
                        break

            mt = threading.Thread(target=_bg_migrate, name="soak-mig-kill", daemon=True)
            mt.start()
            mig_started.wait(timeout=2.0)
            time.sleep(0.05)

            # SIGKILL source primary mid-migration!
            self.journal.record("chaos", "CLUSTER_MIGRATE_KILL9", f"shard:{target_shard}")
            self.topo.failover_shard(target_shard, use_kill9=True)
            mt.join(timeout=10.0)

            # Clear any half-migrated MIGRATING/IMPORTING slot state cleanly
            for s in target_slots:
                for sh in self.topo.shards:
                    pc = sh.primary.connect(decode_responses=True, timeout=5.0)
                    try:
                        pc.execute_command("CLUSTER", "SETSLOT", s, "STABLE")
                    except Exception:
                        pass
                    finally:
                        pc.close()

            self.topo.wait_cluster_ok(timeout_sec=30.0)
            self.topo.wait_converged(timeout_sec=30.0)

            # Verify zero duplicate doc_ids after mid-migrate kill-9 failover & reconcile shadow
            p_chk = self.topo.shards[dst_shard].primary.connect(decode_responses=False, timeout=10.0)
            try:
                res = p_chk.execute_command("FT.SEARCH", "idx_h", "*", "LIMIT", "0", "30", "NOCONTENT")
                ids = res[1:]
                if len(ids) != len(set(ids)):
                    raise AssertionError(f"P_cluster_migrate_kill: duplicate doc_ids after recovery: {ids}")
            finally:
                p_chk.close()

            self.pool.pause(timeout_sec=20.0)
            rc = self.topo.connect_cluster(decode_responses=False, timeout=15.0)
            reconciled = 0
            try:
                for mod in ("json", "json_idx"):
                    for rec in self.shadow.snapshot_by_module(mod):
                        raw = rc.execute_command("JSON.GET", rec.key, "$")
                        if raw is None:
                            self.shadow.delete(rec.key)
                            reconciled += 1
                            continue
                        got = json.loads(raw)[0]
                        got_v = int(got.get("_v", -1))
                        if got.get("_k") != rec.key:
                            raise AssertionError(f"P_cluster_migrate_kill: corrupted JSON _k on {rec.key}")
                        if got_v != rec.version or digest_obj(got) != rec.digest:
                            meta = {"tags": got.get("tags", []), "price": got.get("price", 0)} if mod == "json_idx" else {}
                            self.shadow.put(
                                rec.key, mod, rec.key_class, got_v,
                                digest=digest_obj(got), ttl_deadline=rec.ttl_deadline, meta=meta,
                            )
                            reconciled += 1
                for rec in self.shadow.snapshot_by_module("bf"):
                    if not rc.exists(rec.key):
                        self.shadow.delete(rec.key)
                        reconciled += 1
                        continue
                    live_items = [it for it in rec.meta.get("items", []) if rc.execute_command("BF.EXISTS", rec.key, it) == 1]
                    if len(live_items) != len(rec.meta.get("items", [])):
                        self.shadow.put(
                            rec.key, "bf", rec.key_class, rec.version,
                            ttl_deadline=rec.ttl_deadline, meta={**rec.meta, "items": live_items},
                        )
                        reconciled += 1
                for rec in self.shadow.snapshot_by_module("hash_idx"):
                    hvals = rc.hmget(rec.key, "_k", "_v", "cat", "price")
                    if all(v is None for v in hvals):
                        self.shadow.delete(rec.key)
                        reconciled += 1
                        continue
                    got_k = hvals[0].decode() if isinstance(hvals[0], bytes) else str(hvals[0])
                    got_v = int(hvals[1]) if hvals[1] is not None else -1
                    if got_k != rec.key:
                        raise AssertionError(f"P_cluster_migrate_kill: corrupted HASH _k on {rec.key}: {got_k!r}")
                    if got_v != rec.version:
                        got_cat = hvals[2].decode() if isinstance(hvals[2], bytes) else str(hvals[2] or "")
                        got_price = int(hvals[3]) if hvals[3] is not None else 0
                        self.shadow.put(
                            rec.key, "hash_idx", rec.key_class, got_v,
                            ttl_deadline=rec.ttl_deadline, meta={"cat": got_cat, "price": got_price},
                        )
                        reconciled += 1
            finally:
                rc.close()
                self.pool.resume()

            return f"shard={target_shard}->{dst_shard}, slots={len(target_slots)}, moved_before_kill={mig_moved[0]}, reconciled={reconciled}"
        finally:
            self.shadow.unreconciled_failover = False
            self.pool.allow_transient_disconnect = False

    def _p_cluster_outage(self, round_idx: int) -> str:
        assert isinstance(self.topo, ClusterTopology)
        self._start_cluster_disruption(outage_shard=round_idx % 3)
        try:
            max_outages = 1 if self.cfg.mode == "smoke" else 3
            deadline = time.monotonic() + float(self.cfg.phase_sec)
            outages = 0
            cd_hits = 0
            for step_i in range(max_outages):
                if step_i > 0 and time.monotonic() >= deadline:
                    break
                shard_idx = (round_idx + step_i) % 3
                self.journal.record("chaos", "CLUSTER_OUTAGE", f"shard:{shard_idx}")
                trace = self.pool.outage_trace
                cd_seen, _ = self.topo.outage_shard(shard_idx, hold_sec=6.0, event=trace.event if trace else None)
                outages += 1
                if cd_seen:
                    cd_hits += 1
                # Verify distributed search & hybrid recover cleanly after CLUSTERDOWN
                p_c = self.topo.shards[(shard_idx + 1) % 3].primary.connect(decode_responses=False, timeout=10.0)
                try:
                    res = p_c.execute_command("FT.SEARCH", "idx_h", "*", "LIMIT", "0", "10", "NOCONTENT")
                    ids = res[1:]
                    if len(ids) != len(set(ids)):
                        raise AssertionError(f"P_cluster_outage: duplicate doc_ids after recovery: {ids}")
                    qb, _ = make_vec_bytes(f"outage_probe_{step_i}", 1, self.cfg.budget.vec_dim)
                    p_c.execute_command(
                        "FT.HYBRID", "idx_v", "SEARCH", "redis",
                        "VSIM", "@emb", "$q", "KNN", "5",
                        "COMBINE", "RRF", "PARAMS", "2", "q", qb,
                        "NOCONTENT", "LIMIT", "0", "5", "DIALECT", "2",
                    )
                finally:
                    p_c.close()
                if step_i + 1 < max_outages and time.monotonic() < deadline:
                    time.sleep(min(2.5, max(0.5, deadline - time.monotonic())))
            if cd_hits < 1:
                raise AssertionError(
                    f"P_cluster_outage: failed to observe cluster_state:fail during {outages} shard outage(s)"
                )
            return f"outages={outages}, clusterdown_hits={cd_hits}"
        finally:
            self.pool.allow_transient_disconnect = False

    def _p_cluster_expire_evict(self, round_idx: int) -> str:
        assert isinstance(self.topo, ClusterTopology)
        rc = self.topo.connect_cluster(decode_responses=False, timeout=15.0)
        p_conns = [s.primary.connect(decode_responses=True, timeout=10.0) for s in self.topo.shards]
        try:
            # 1. Cluster-wide active expiration storm across all 3 modules
            for pc in p_conns:
                pc.config_set("hz", "100")
            storm_n = 150 if self.cfg.mode == "smoke" else 1500
            for i in range(storm_n):
                hk = f"hidx:vol:cexp:{round_idx}:{i}"
                rc.hset(hk, mapping={"cat": "alpha", "price": "15", "title": "cluster storm"})
                rc.pexpire(hk, 300)
                jk = f"jidx:vol:cexp:{round_idx}:{i}"
                rc.execute_command("JSON.SET", jk, "$", '{"tags":["alpha"],"price":15,"title":"cluster storm"}')
                rc.pexpire(jk, 300)
                bk = f"bf:vol:cexp:{round_idx}:{i}"
                rc.execute_command("BF.ADD", bk, f"cv{i}")
                rc.pexpire(bk, 300)
            time.sleep(0.6)
            for pc in p_conns:
                pc.config_set("hz", "10")

            # 2. Eviction pressure (volatile-lru + noeviction) on target shard
            target_shard = round_idx % 3
            tpc = p_conns[target_shard]
            orig_mm = f"{self.cfg.maxmemory_mb}mb"
            fill_val = b"C" * self.cfg.budget.evict_fill_value_bytes
            ev_before = int(tpc.info("stats").get("evicted_keys", 0))

            # Pick a hash tag that routes directly to target_shard
            tag = ""
            for cand in range(200):
                t = f"cevc_{cand}"
                s = int(tpc.execute_command("CLUSTER", "KEYSLOT", f"{{{t}}}"))
                if self.topo.slot_owner_shard(s) == target_shard:
                    tag = t
                    break
            assert tag, "Failed to find hash tag for target shard"

            try:
                used_mb = max(16, int(tpc.info("memory").get("used_memory", 0)) // (1024 * 1024))
                headroom = 4 if self.cfg.mode == "smoke" else 64
                tpc.config_set("maxmemory-policy", "volatile-lru")
                tpc.config_set("maxmemory", f"{min(self.cfg.evict_drop_mb, used_mb + headroom)}mb")
                tpc.config_set("maxmemory-eviction-tenacity", "100")
                fill_n = 300 if self.cfg.mode == "smoke" else 2000
                for i in range(fill_n):
                    try:
                        rc.set(f"evc:cfill:{{{tag}}}:{round_idx}:{i}", fill_val, ex=120)
                    except redis.ResponseError:
                        break
                # Verify distributed FT.SEARCH still works under eviction pressure
                tpc.execute_command("FT.SEARCH", "idx_h", "*", "LIMIT", "0", "1", "NOCONTENT")
            finally:
                tpc.config_set("maxmemory-eviction-tenacity", "10")
                tpc.config_set("maxmemory-policy", "volatile-lru")
                tpc.config_set("maxmemory", orig_mm)

            # Cleanup eviction filler keys on target shard
            cursor = 0
            while True:
                cursor, keys = tpc.scan(cursor=cursor, match=f"evc:cfill:{{{tag}}}:{round_idx}:*", count=500)
                if keys:
                    tpc.unlink(*keys)
                if cursor == 0:
                    break
            self.topo.wait_lazyfree_drained(self.topo.shards[target_shard].primary)
            ev_after = int(tpc.info("stats").get("evicted_keys", 0))
            return f"storm={storm_n*3}, shard{target_shard}_evicted_delta={ev_after - ev_before}"
        finally:
            rc.close()
            for pc in p_conns:
                pc.close()
