"""ASan/UBSan/TSan concurrency & UAF chaos phases (doc/soak/full-stack-soak-design.md §12).

Covers:
  - P_asan_client_kill: AD12 CLIENT KILL cancelling in-flight BlockClient / SearchExecutor queries
  - P_asan_lazyfree_race: lazyfree bio-thread free callbacks racing with reads, writes, FLUSHDB ASYNC & BGSAVE
  - P_asan_ddl_query_race: FT.ALTER + FT.DROPINDEX DD racing against concurrent async queries & cursors
  - P_asan_defrag_race: activedefrag / MEMORY PURGE & allocation churn racing against SearchExecutor
"""

from __future__ import annotations

import json
import random
import threading
import time
from typing import List, Optional

import redis

from ..shadow.model import make_vec_bytes
from ..workload.search_wl import CATS, WORDS
from .extreme import _unlink_prefix


class AsanConcurrencyChaosMixin:
    """Mixin providing asan-concurrency chaos phases on ChaosEngine."""

    def _assert_no_sanitizer_hits(self, phase_label: str) -> None:
        for node in self.topo.all_nodes():
            if not node.is_alive():
                raise AssertionError(f"{phase_label}: {node.name} crashed!")
            bugs = node.check_log_for_bugs()
            if bugs:
                raise AssertionError(f"{phase_label}: Bug/Sanitizer hit on {node.name}: {bugs[:3]}")

    # ── 1. AD12: CLIENT KILL cancelling in-flight BlockClient queries ─────
    def _p_asan_client_kill(self, round_idx: int) -> str:
        is_smoke = self.cfg.mode == "smoke"
        n_victims = 6 if is_smoke else 12
        dur_sec = 4.0 if is_smoke else min(25.0, max(10.0, float(self.cfg.phase_sec)))
        dim = self.cfg.budget.vec_dim
        pad_prefix = f"vec:evc:ckpad:{round_idx}:"
        pad_n = 320 if is_smoke else 800

        # Temporarily pad idx_v so KNN(EF_RUNTIME 512) & HYBRID queries stay in BlockClient long enough to be killed mid-flight
        pad_c = self.topo.master.connect(decode_responses=False, timeout=20.0)
        try:
            pipe = pad_c.pipeline(transaction=False)
            for i in range(pad_n):
                vb, _ = make_vec_bytes(f"ckpad:{round_idx}:{i}", 1, dim)
                pipe.hset(
                    f"{pad_prefix}{i}",
                    mapping={
                        "_k": f"{pad_prefix}{i}",
                        "_v": "1",
                        "cat": CATS[i % len(CATS)],
                        "title": f"{WORDS[i % len(WORDS)]} ckpad",
                        "emb": vb,
                    },
                )
            pipe.execute()
        finally:
            pad_c.close()

        stop_evt = threading.Event()
        queries_sent = [0]
        kills_sent = [0]
        blocked_kills = [0]
        reconnects = [0]
        name_prefix = f"soak_kill_r{round_idx}_"

        def _new_victim_conn() -> redis.Redis:
            kwargs = {
                "host": "127.0.0.1",
                "port": self.topo.master.port,
                "decode_responses": False,
                "socket_timeout": 3.0,
                "socket_connect_timeout": 3.0,
                "single_connection_client": True,
            }
            try:
                from redis.backoff import NoBackoff
                from redis.retry import Retry

                kwargs["retry"] = Retry(NoBackoff(), 0)
            except Exception:
                pass
            try:
                from redis.maint_notifications import MaintNotificationsConfig

                kwargs["maint_notifications_config"] = MaintNotificationsConfig(enabled=False)
            except Exception:
                pass
            return redis.Redis(**kwargs)

        def _victim(vid: int) -> None:
            v_rng = random.Random(self.cfg.seed + round_idx * 4099 + vid * 97)
            conn: Optional[redis.Redis] = None
            while not stop_evt.is_set():
                try:
                    if conn is None:
                        conn = _new_victim_conn()
                        conn.client_setname(f"{name_prefix}v{vid}")
                    act = v_rng.randrange(4)
                    if act == 0:
                        conn.execute_command(
                            "FT.SEARCH", "idx_h", "*",
                            "SORTBY", "price", "DESC", "LIMIT", "0", "200",
                        )
                    elif act == 1:
                        res = conn.execute_command(
                            "FT.AGGREGATE", "idx_h", "*",
                            "GROUPBY", "1", "@cat", "REDUCE", "COUNT", "0", "AS", "cnt",
                            "WITHCURSOR", "COUNT", "2", "MAXIDLE", "1000",
                        )
                        if isinstance(res, (list, tuple)) and len(res) >= 2 and int(res[1]) > 0:
                            cid_cur = int(res[1])
                            res2 = conn.execute_command("FT.CURSOR", "READ", "idx_h", str(cid_cur), "COUNT", "2")
                            cid_cur2 = int(res2[1]) if isinstance(res2, (list, tuple)) and len(res2) >= 2 else 0
                            if cid_cur2 > 0:
                                try:
                                    conn.execute_command("FT.CURSOR", "DEL", "idx_h", str(cid_cur2))
                                except redis.ResponseError:
                                    pass
                    elif act == 2:
                        qb, _ = make_vec_bytes(f"ck:{round_idx}:{vid}:{queries_sent[0]}", 1, dim)
                        conn.execute_command(
                            "FT.SEARCH", "idx_v", "*=>[KNN 20 @emb $q EF_RUNTIME 512]",
                            "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                        )
                    else:
                        qb, _ = make_vec_bytes(f"ckh:{round_idx}:{vid}:{queries_sent[0]}", 1, dim)
                        conn.execute_command(
                            "FT.HYBRID", "idx_v", "SEARCH", WORDS[vid % len(WORDS)],
                            "VSIM", "@emb", "$q", "KNN", "20",
                            "COMBINE", "RRF", "PARAMS", "2", "q", qb,
                            "NOCONTENT", "LIMIT", "0", "20", "DIALECT", "2",
                        )
                    queries_sent[0] += 1
                except (redis.ConnectionError, redis.TimeoutError, OSError):
                    reconnects[0] += 1
                    if conn is not None:
                        try:
                            conn.close()
                        except Exception:
                            pass
                        conn = None
                except redis.ResponseError:
                    # Expected for killed/expired cursors
                    pass
            if conn is not None:
                try:
                    conn.close()
                except Exception:
                    pass

        threads = [
            threading.Thread(target=_victim, args=(vid,), name=f"soak-kill-v{vid}", daemon=True)
            for vid in range(n_victims)
        ]
        for t in threads:
            t.start()

        killer = self.topo.master.connect(decode_responses=True, timeout=10.0)
        try:
            deadline = time.monotonic() + dur_sec
            while time.monotonic() < deadline:
                try:
                    clients = killer.client_list()
                    victims = [
                        c for c in clients
                        if str(c.get("name", "")).startswith(name_prefix)
                    ]
                    # Prefer clients currently blocked in BlockClient / SearchExecutor (flags contains 'b')
                    blocked = [c for c in victims if "b" in str(c.get("flags", ""))]
                    if blocked:
                        target = self.rng.choice(blocked)
                        killed = int(killer.execute_command("CLIENT", "KILL", "ID", str(target["id"])))
                        kills_sent[0] += killed
                        blocked_kills[0] += killed
                    elif victims:
                        target = self.rng.choice(victims)
                        killed = int(killer.execute_command("CLIENT", "KILL", "ID", str(target["id"])))
                        kills_sent[0] += killed
                except Exception:
                    pass
                time.sleep(0.005)
        finally:
            stop_evt.set()
            for t in threads:
                t.join(timeout=5.0)

        try:
            if kills_sent[0] < 1 or reconnects[0] < 1:
                raise AssertionError(
                    f"P_asan_client_kill: ineffective kill storm (kills={kills_sent[0]}, reconnects={reconnects[0]})"
                )
            # Verify server still cleanly executes SearchExecutor queries after kill storm
            killer.execute_command("FT.SEARCH", "idx_h", "*", "LIMIT", "0", "1", "NOCONTENT")
            self._assert_no_sanitizer_hits("P_asan_client_kill")
        finally:
            try:
                _unlink_prefix(killer, pad_prefix)
                self.topo.wait_lazyfree_drained(self.topo.master, timeout_sec=15.0)
            except Exception:
                pass
            killer.close()

        return (
            f"victims={n_victims}, queries={queries_sent[0]}, kills={kills_sent[0]}"
            f"(blocked={blocked_kills[0]}), reconnects={reconnects[0]} OK"
        )

    # ── 2. Lazyfree bio-thread free races (UNLINK / EXPIRE / FLUSHDB ASYNC) ─
    def _p_asan_lazyfree_race(self, round_idx: int) -> str:
        is_smoke = self.cfg.mode == "smoke"
        dur_sec = 4.0 if is_smoke else min(20.0, max(10.0, float(self.cfg.phase_sec)))
        prefix = f"evc:lfrace:{round_idx}:"
        h_prefix = f"hidx:evc:lfrace:{round_idx}:"
        bf_cap = 150_000 if is_smoke else 600_000
        json_blob = "L" * (32768 if is_smoke else 131072)

        stop_evt = threading.Event()
        ops = [0]
        errs: List[BaseException] = []

        def _lf_writer(tid: int) -> None:
            w_rng = random.Random(self.cfg.seed + round_idx * 3571 + tid * 53)
            wc = self.topo.master.connect(decode_responses=False, timeout=15.0)
            try:
                seq = 0
                while not stop_evt.is_set():
                    seq += 1
                    slot = seq % 24
                    bfk = f"{prefix}bf:{tid}:{slot}"
                    jk = f"{prefix}json:{tid}:{slot}"
                    hk = f"{h_prefix}{tid}:{slot}"
                    try:
                        # Create large-effort BF + JSON + indexed HASH, then UNLINK or rapid PEXPIRE
                        wc.unlink(bfk)
                        wc.execute_command("BF.RESERVE", bfk, 0.01, bf_cap, "NONSCALING")
                        wc.execute_command("BF.ADD", bfk, f"v{seq}")
                        wc.execute_command("JSON.SET", jk, "$", f'{{"v":{seq},"blob":"{json_blob}"}}')
                        wc.hset(hk, mapping={"cat": CATS[seq % len(CATS)], "price": str(seq), "title": "lfrace"})
                        if w_rng.random() < 0.5:
                            wc.unlink(bfk, jk, hk)
                        else:
                            wc.pexpire(bfk, 30)
                            wc.pexpire(jk, 30)
                            wc.pexpire(hk, 30)
                        ops[0] += 3
                    except redis.ResponseError as re_err:
                        if not any(s in str(re_err) for s in ("OOM", "BUSY", "exists")):
                            errs.append(re_err)
                            break
            except Exception as exc:
                errs.append(exc)
            finally:
                wc.close()

        def _lf_reader(tid: int) -> None:
            r_rng = random.Random(self.cfg.seed + round_idx * 5003 + tid * 71)
            rc = self.topo.master.connect(decode_responses=False, timeout=10.0)
            try:
                while not stop_evt.is_set():
                    slot = r_rng.randrange(24)
                    wt = r_rng.randrange(2)
                    try:
                        rc.execute_command("BF.EXISTS", f"{prefix}bf:{wt}:{slot}", "v1")
                        rc.execute_command("JSON.GET", f"{prefix}json:{wt}:{slot}", "$.v")
                        rc.execute_command("FT.SEARCH", "idx_h", "lfrace", "LIMIT", "0", "5", "NOCONTENT")
                    except redis.ResponseError:
                        pass
            except Exception as exc:
                errs.append(exc)
            finally:
                rc.close()

        threads = [
            threading.Thread(target=_lf_writer, args=(0,), daemon=True),
            threading.Thread(target=_lf_writer, args=(1,), daemon=True),
            threading.Thread(target=_lf_reader, args=(0,), daemon=True),
            threading.Thread(target=_lf_reader, args=(1,), daemon=True),
        ]
        for t in threads:
            t.start()

        # Simultaneously exercise FLUSHDB ASYNC on dedicated DB 1 + BGSAVE under fork lock
        db1 = self.topo.master.connect(decode_responses=False, timeout=20.0)
        flush_cycles = 0
        try:
            db1.select(1)
            deadline = time.monotonic() + dur_sec
            bgsave_done = False
            while time.monotonic() < deadline:
                pipe = db1.pipeline(transaction=False)
                for i in range(12):
                    pipe.execute_command("BF.RESERVE", f"db1:bf:{i}", 0.01, 50_000, "NONSCALING")
                    pipe.execute_command("JSON.SET", f"db1:json:{i}", "$", f'{{"b":"{"F" * 16384}"}}')
                pipe.execute()
                db1.execute_command("FLUSHDB", "ASYNC")
                flush_cycles += 1
                if not bgsave_done:
                    with self.topo.fork_lock:
                        self.topo.wait_no_fork_in_progress(timeout_sec=60.0)
                        try:
                            db1.bgsave()
                            self.topo.wait_no_fork_in_progress(timeout_sec=60.0)
                        except redis.ResponseError:
                            pass
                    bgsave_done = True
                time.sleep(0.1)
        finally:
            stop_evt.set()
            for t in threads:
                t.join(timeout=5.0)
            try:
                db1.select(1)
                db1.execute_command("FLUSHDB", "ASYNC")
            except Exception:
                pass
            db1.close()

        if errs:
            raise AssertionError(f"P_asan_lazyfree_race worker error: {errs[0]}")

        mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
        try:
            _unlink_prefix(mc, prefix)
            _unlink_prefix(mc, h_prefix)
            self.topo.wait_lazyfree_drained(self.topo.master, timeout_sec=30.0)
            self._assert_no_sanitizer_hits("P_asan_lazyfree_race")
        finally:
            mc.close()

        return f"lf_ops={ops[0]}, db1_flush_async={flush_cycles}, BGSAVE+bio OK"

    # ── 3. FT.ALTER + FT.DROPINDEX DD racing against async queries/cursors ─
    def _p_asan_ddl_query_race(self, round_idx: int) -> str:
        is_smoke = self.cfg.mode == "smoke"
        cycles = 4 if is_smoke else 10
        n_docs = 80 if is_smoke else 200
        dim = self.cfg.budget.vec_dim
        deadline = time.monotonic() + (10.0 if is_smoke else max(15.0, float(self.cfg.phase_sec)))

        mc = self.topo.master.connect(decode_responses=False, timeout=30.0)
        completed = 0
        total_queries = 0
        try:
            for c in range(cycles):
                if c > 0 and time.monotonic() >= deadline:
                    break
                prefix = f"race:{round_idx}:{c}:"
                idx_name = f"idx_race_{round_idx}_{c}"

                mc.execute_command(
                    "FT.CREATE", idx_name, "ON", "HASH", "PREFIX", "1", prefix,
                    "SCHEMA",
                    "cat", "TAG",
                    "price", "NUMERIC", "SORTABLE",
                    "title", "TEXT",
                    "emb", "VECTOR", "HNSW", "DIM", str(dim), "DISTANCE_METRIC", "L2",
                )
                pipe = mc.pipeline(transaction=False)
                for i in range(n_docs):
                    vb, _ = make_vec_bytes(f"race:{round_idx}:{c}:{i}", 1, dim)
                    pipe.hset(
                        f"{prefix}{i}",
                        mapping={
                            "cat": CATS[i % len(CATS)],
                            "price": str((i * 19) % 1000 + 1),
                            "title": f"{WORDS[i % len(WORDS)]} race",
                            "tag2": f"t{i % 5}",
                            "emb": vb,
                        },
                    )
                pipe.execute()

                stop_evt = threading.Event()
                q_count = [0]

                def _querier(qid: int) -> None:
                    q_rng = random.Random(self.cfg.seed + round_idx * 7907 + c * 41 + qid * 17)
                    qc = self.topo.master.connect(decode_responses=False, timeout=5.0)
                    try:
                        while not stop_evt.is_set():
                            act = q_rng.randrange(4)
                            try:
                                if act == 0:
                                    qc.execute_command("FT.SEARCH", idx_name, "*", "SORTBY", "price", "DESC", "LIMIT", "0", "20")
                                elif act == 1:
                                    res = qc.execute_command(
                                        "FT.AGGREGATE", idx_name, "*",
                                        "GROUPBY", "1", "@cat", "REDUCE", "COUNT", "0", "AS", "cnt",
                                        "WITHCURSOR", "COUNT", "2", "MAXIDLE", "1000",
                                    )
                                    if isinstance(res, (list, tuple)) and len(res) >= 2 and int(res[1]) > 0:
                                        res2 = qc.execute_command("FT.CURSOR", "READ", idx_name, str(int(res[1])), "COUNT", "2")
                                        cid2 = int(res2[1]) if isinstance(res2, (list, tuple)) and len(res2) >= 2 else 0
                                        if cid2 > 0:
                                            try:
                                                qc.execute_command("FT.CURSOR", "DEL", idx_name, str(cid2))
                                            except redis.ResponseError:
                                                pass
                                elif act == 2:
                                    qb, _ = make_vec_bytes(f"rq:{qid}:{q_count[0]}", 1, dim)
                                    qc.execute_command(
                                        "FT.SEARCH", idx_name, "*=>[KNN 8 @emb $q EF_RUNTIME 64]",
                                        "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                                    )
                                else:
                                    qc.execute_command("FT.INFO", idx_name)
                                q_count[0] += 1
                            except redis.ResponseError:
                                # Expected once FT.DROPINDEX DD executes
                                pass
                            except (redis.ConnectionError, redis.TimeoutError):
                                break
                    finally:
                        qc.close()

                q_threads = [
                    threading.Thread(target=_querier, args=(qid,), daemon=True)
                    for qid in range(4)
                ]
                for t in q_threads:
                    t.start()

                try:
                    time.sleep(0.05)
                    mc.execute_command("FT.ALTER", idx_name, "SCHEMA", "ADD", "tag2", "TAG")
                    time.sleep(0.05)
                    mc.execute_command("FT.DROPINDEX", idx_name, "DD")
                    time.sleep(0.04)
                finally:
                    stop_evt.set()
                    for t in q_threads:
                        t.join(timeout=5.0)

                _unlink_prefix(mc, prefix)
                total_queries += q_count[0]
                completed += 1

            self.topo.wait_lazyfree_drained(self.topo.master, timeout_sec=20.0)
            self._assert_no_sanitizer_hits("P_asan_ddl_query_race")
            return f"cycles={completed}/{cycles}, concurrent_queries={total_queries}, ALTER+DROPINDEX_DD OK"
        finally:
            mc.close()

    # ── 4. ActiveDefrag / MEMORY PURGE racing against SearchExecutor ──────
    def _p_asan_defrag_race(self, round_idx: int) -> str:
        is_smoke = self.cfg.mode == "smoke"
        n_keys = 300 if is_smoke else 1500
        j_pfx = f"json:evc:dfrace:{round_idx}:"
        b_pfx = f"bf:evc:dfrace:{round_idx}:"
        h_pfx = f"hidx:evc:dfrace:{round_idx}:"

        stop_evt = threading.Event()
        q_ops = [0]

        def _search_reader(rid: int) -> None:
            rc = self.topo.master.connect(decode_responses=False, timeout=10.0)
            dim = self.cfg.budget.vec_dim
            try:
                while not stop_evt.is_set():
                    try:
                        rc.execute_command("FT.SEARCH", "idx_h", "*", "LIMIT", "0", "10", "NOCONTENT")
                        rc.execute_command("FT.SEARCH", "idx_j", "*", "LIMIT", "0", "10", "NOCONTENT")
                        qb, _ = make_vec_bytes(f"dfr:{rid}:{q_ops[0]}", 1, dim)
                        rc.execute_command(
                            "FT.SEARCH", "idx_v", "*=>[KNN 5 @emb $q]",
                            "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                        )
                        q_ops[0] += 3
                    except redis.ResponseError:
                        pass
            finally:
                rc.close()

        readers = [threading.Thread(target=_search_reader, args=(i,), daemon=True) for i in range(2)]
        for t in readers:
            t.start()

        mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
        try:
            # Populate mixed-size JSON, BF, and indexed HASH keys
            pipe = mc.pipeline(transaction=False)
            for i in range(n_keys):
                pipe.execute_command(
                    "JSON.SET", f"{j_pfx}{i}", "$",
                    json.dumps({"i": i, "s": "d" * (64 + (i % 1024))}),
                )
                if i % 3 == 0:
                    pipe.execute_command("BF.RESERVE", f"{b_pfx}{i}", 0.01, 200, "EXPANSION", 2)
                    pipe.execute_command("BF.ADD", f"{b_pfx}{i}", f"df_{i}")
                if i % 2 == 0:
                    pipe.hset(f"{h_pfx}{i}", mapping={"cat": CATS[i % len(CATS)], "price": str(i), "title": "defrag"})
            pipe.execute()

            # Delete odd keys to punch holes and trigger defrag
            pipe = mc.pipeline(transaction=False)
            for i in range(1, n_keys, 2):
                pipe.unlink(f"{j_pfx}{i}")
                if i % 3 == 0:
                    pipe.unlink(f"{b_pfx}{i}")
            pipe.execute()
            self.topo.wait_lazyfree_drained(self.topo.master, timeout_sec=20.0)

            if self.topo.master.is_jemalloc:
                try:
                    mc.config_set("activedefrag", "yes")
                    mc.config_set("active-defrag-ignore-bytes", "1mb")
                    mc.config_set("active-defrag-threshold-lower", "5")
                    time.sleep(0.5)
                    mc.execute_command("MEMORY", "PURGE")
                except Exception:
                    pass
                finally:
                    try:
                        mc.config_set("active-defrag-ignore-bytes", "64mb")
                        mc.config_set("active-defrag-threshold-lower", "10")
                    except Exception:
                        pass

            # Verify surviving even keys were not corrupted by defrag / concurrent queries
            for i in range(0, min(n_keys, 100), 2):
                got = json.loads(mc.execute_command("JSON.GET", f"{j_pfx}{i}", "$.i"))
                if got != [i]:
                    raise AssertionError(f"P_asan_defrag_race: JSON corrupted on {j_pfx}{i}: got={got!r}")
                if i % 3 == 0 and mc.execute_command("BF.EXISTS", f"{b_pfx}{i}", f"df_{i}") != 1:
                    raise AssertionError(f"P_asan_defrag_race: BF corrupted on {b_pfx}{i}")

            _unlink_prefix(mc, j_pfx)
            _unlink_prefix(mc, b_pfx)
            _unlink_prefix(mc, h_pfx)
            self.topo.wait_lazyfree_drained(self.topo.master, timeout_sec=20.0)
        finally:
            stop_evt.set()
            for t in readers:
                t.join(timeout=5.0)
            try:
                self._assert_no_sanitizer_hits("P_asan_defrag_race")
            finally:
                mc.close()

        if not self.topo.master.is_jemalloc:
            return f"keys={n_keys}, concurrent_search_ops={q_ops[0]}, SKIP_ACTIVEDEFRAG (non-jemalloc)"
        return f"keys={n_keys}, concurrent_search_ops={q_ops[0]}, jemalloc=True OK"
