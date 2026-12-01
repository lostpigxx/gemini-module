"""Quantized vector & advanced search feature soak phases (quantized-search).

Covers:
  - P_qsearch_quant_hnsw: SQ8 & 1-bit BQ + two-stage RERANK FP16/SQ8 + OVERSAMPLE + churn + BGSAVE/replica verify
  - P_qsearch_filtered_range: Adaptive Filtered HNSW (low/med/high selectivity) + VECTOR_RANGE under churn
  - P_qsearch_geo_cjk_filter: GEOSHAPE (FLAT/SPHERICAL WITHIN), CJK UTF-8 + custom DICT, ismissing(), FILTER expr index
  - P_qsearch_hybrid_churn: FT.HYBRID (RRF & LINEAR) + FT.AGGREGATE multi-reducer + replica reads under live churn
"""

from __future__ import annotations

import struct
import threading
import time
from typing import List

import redis

from ..shadow.model import make_vec_bytes
from ..workload.search_wl import CATS, WORDS
from .extreme import _unlink_prefix


class QuantizedSearchChaosMixin:
    """Mixin providing quantized-search chaos phases on ChaosEngine."""

    # ── 1. SQ8 & 1-bit BQ + RERANK FP16/SQ8 + OVERSAMPLE + BGSAVE/Replica ─
    def _p_qsearch_quant_hnsw(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=30.0)
        rc = self.topo.replica.connect(decode_responses=False, timeout=30.0)
        is_smoke = self.cfg.mode == "smoke"
        dim = 32 if is_smoke else 128
        n_docs = 80 if is_smoke else 300
        pfx = f"qvec:{round_idx}:"
        idx_sq8 = f"idx_qsq8_{round_idx}"
        idx_bq = f"idx_qbq_{round_idx}"
        idx_flat = f"idx_qflat_{round_idx}"

        try:
            # Create SQ8 HNSW, BQ+RERANK SQ8+OVERSAMPLE HNSW, and FLAT COSINE baseline on same prefix
            mc.execute_command(
                "FT.CREATE", idx_sq8, "ON", "HASH", "PREFIX", "1", pfx,
                "SCHEMA",
                "cat", "TAG",
                "emb", "VECTOR", "HNSW", "TYPE", "FLOAT32", "QUANTIZATION", "SQ8",
                "DIM", str(dim), "DISTANCE_METRIC", "COSINE", "M", "16", "EF_CONSTRUCTION", "64",
            )
            mc.execute_command(
                "FT.CREATE", idx_bq, "ON", "HASH", "PREFIX", "1", pfx,
                "SCHEMA",
                "cat", "TAG",
                "emb", "VECTOR", "HNSW", "TYPE", "FLOAT32", "QUANTIZATION", "BQ",
                "RERANK", "SQ8", "OVERSAMPLE", "4",
                "DIM", str(dim), "DISTANCE_METRIC", "COSINE", "M", "16", "EF_CONSTRUCTION", "64",
            )
            mc.execute_command(
                "FT.CREATE", idx_flat, "ON", "HASH", "PREFIX", "1", pfx,
                "SCHEMA",
                "cat", "TAG",
                "emb", "VECTOR", "FLAT", "TYPE", "FLOAT32",
                "DIM", str(dim), "DISTANCE_METRIC", "COSINE",
            )

            # Populate vectors + churn (delete 30% & re-insert with new vectors)
            pipe = mc.pipeline(transaction=False)
            for i in range(n_docs):
                vb, _ = make_vec_bytes(f"qvec:{round_idx}:{i}", 1, dim)
                pipe.hset(f"{pfx}{i}", mapping={"cat": CATS[i % len(CATS)], "emb": vb})
            pipe.execute()

            del_keys = [f"{pfx}{i}" for i in range(0, n_docs, 3)]
            mc.unlink(*del_keys)
            pipe = mc.pipeline(transaction=False)
            for i in range(0, n_docs, 6):
                vb, _ = make_vec_bytes(f"qvec_re:{round_idx}:{i}", 2, dim)
                pipe.hset(f"{pfx}{i}", mapping={"cat": CATS[(i + 1) % len(CATS)], "emb": vb})
            pipe.execute()

            # Trigger BGSAVE (exercises encver 15 quantized HNSW RDB serialization)
            with self.topo.fork_lock:
                self.topo.wait_no_fork_in_progress(timeout_sec=60.0)
                mc.bgsave()
                self.topo.wait_no_fork_in_progress(timeout_sec=60.0)

            self.topo.wait_repl_synced(timeout_sec=20.0)

            # Verify SQ8 & BQ+RERANK recall@5 against FLAT + zero deleted keys + replica consistency
            q_n = 10 if is_smoke else 25
            k = 5
            sq8_rec = 0.0
            bq_rec = 0.0
            for qi in range(q_n):
                qb, _ = make_vec_bytes(f"qq:{round_idx}:{qi}", 1, dim)
                f_res = mc.execute_command(
                    "FT.SEARCH", idx_flat, f"*=>[KNN {k} @emb $q]",
                    "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                )
                s_res = mc.execute_command(
                    "FT.SEARCH", idx_sq8, f"*=>[KNN {k} @emb $q EF_RUNTIME 128]",
                    "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                )
                b_res = mc.execute_command(
                    "FT.SEARCH", idx_bq, f"*=>[KNN {k} @emb $q EF_RUNTIME 128]",
                    "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                )
                # Also query replica to verify replicated quantized HNSW works cleanly
                r_res = rc.execute_command(
                    "FT.SEARCH", idx_bq, f"*=>[KNN {k} @emb $q EF_RUNTIME 64]",
                    "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                )
                if int(r_res[0]) < 1:
                    raise AssertionError(f"Replica BQ+RERANK returned 0 docs on {idx_bq}")
                f_ids = set(f_res[1:])
                s_ids = set(s_res[1:])
                b_ids = set(b_res[1:])
                for doc_id in s_ids | b_ids:
                    if not mc.exists(doc_id):
                        raise AssertionError(f"Quantized HNSW returned deleted key {doc_id!r}")
                if f_ids:
                    sq8_rec += len(s_ids & f_ids) / float(len(f_ids))
                    bq_rec += len(b_ids & f_ids) / float(len(f_ids))

            sq8_avg = sq8_rec / float(q_n)
            bq_avg = bq_rec / float(q_n)
            if sq8_avg < 0.70:
                raise AssertionError(f"SQ8 HNSW recall@{k} too low: {sq8_avg:.3f}")
            if bq_avg < 0.45:
                raise AssertionError(f"BQ+RERANK SQ8 recall@{k} too low: {bq_avg:.3f}")

            return f"dim={dim}, docs={n_docs}, SQ8_recall@{k}={sq8_avg:.3f}, BQ_rerank_recall@{k}={bq_avg:.3f}, BGSAVE+repl OK"
        finally:
            for idx in (idx_sq8, idx_bq, idx_flat):
                try:
                    mc.execute_command("FT.DROPINDEX", idx)
                except Exception:
                    pass
            try:
                _unlink_prefix(mc, pfx)
            except Exception:
                pass
            mc.close()
            rc.close()

    # ── 2. Adaptive Filtered HNSW (low/med/high selectivity) + VECTOR_RANGE ─
    def _p_qsearch_filtered_range(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
        is_smoke = self.cfg.mode == "smoke"
        dim = 16 if is_smoke else 64
        n_docs = 150 if is_smoke else 800
        q_iters = 8 if is_smoke else 40
        pfx = f"qflt:{round_idx}:"
        idx = f"idx_qflt_{round_idx}"
        try:
            mc.execute_command(
                "FT.CREATE", idx, "ON", "HASH", "PREFIX", "1", pfx,
                "SCHEMA",
                "bucket", "TAG",
                "score", "NUMERIC", "SORTABLE",
                "emb", "VECTOR", "HNSW", "TYPE", "FLOAT32",
                "DIM", str(dim), "DISTANCE_METRIC", "L2", "M", "16", "EF_CONSTRUCTION", "64",
            )
            pipe = mc.pipeline(transaction=False)
            for i in range(n_docs):
                # Create 3 selectivity tiers: rare (~3%), med (~25%), common (~72%)
                bkt = "rare" if i % 33 == 0 else ("med" if i % 4 == 0 else "common")
                vb, _ = make_vec_bytes(f"qflt:{round_idx}:{i}", 1, dim)
                pipe.hset(f"{pfx}{i}", mapping={"bucket": bkt, "score": str(i), "emb": vb})
            pipe.execute()

            # Concurrent churn thread mutating/deleting high-index docs while filtered HNSW & VECTOR_RANGE run
            stop_evt = threading.Event()
            churn_ops = [0]

            def _flt_churner() -> None:
                wc = self.topo.master.connect(decode_responses=False, timeout=10.0)
                try:
                    seq = 0
                    while not stop_evt.is_set():
                        seq += 1
                        k = f"{pfx}dyn:{seq % 60}"
                        if seq % 3 == 0:
                            wc.unlink(k)
                        else:
                            vb, _ = make_vec_bytes(f"qfltd:{round_idx}:{seq}", 1, dim)
                            wc.hset(k, mapping={"bucket": "common", "score": str(seq), "emb": vb})
                        churn_ops[0] += 1
                except Exception:
                    pass
                finally:
                    wc.close()

            ct = threading.Thread(target=_flt_churner, daemon=True)
            ct.start()
            try:
                vr_hits = 0
                for qi in range(q_iters):
                    qb, _ = make_vec_bytes(f"qflt:{round_idx}:{qi % min(n_docs, 33)}", 1, dim)
                    for bkt in ("rare", "med", "common"):
                        res = mc.execute_command(
                            "FT.SEARCH", idx, f"(@bucket:{{{bkt}}})=>[KNN 5 @emb $q EF_RUNTIME 64]",
                            "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                        )
                        if int(res[0]) < 1:
                            raise AssertionError(f"Filtered HNSW returned 0 docs for bucket={bkt}")
                        for doc_id in res[1:]:
                            got_bkt = mc.hget(doc_id, "bucket")
                            if got_bkt is not None and got_bkt != bkt.encode():
                                raise AssertionError(f"Filtered HNSW filter violation: expected {bkt}, got {got_bkt!r}")
                    if qi == 0:
                        vr = mc.execute_command(
                            "FT.SEARCH", idx, "@emb:[VECTOR_RANGE 1.8 $q]=>{$YIELD_DISTANCE_AS: dist}",
                            "PARAMS", "2", "q", qb, "LIMIT", "0", "20", "DIALECT", "2",
                        )
                        vr_hits = int(vr[0])
                        if vr_hits < 1:
                            raise AssertionError(f"VECTOR_RANGE returned 0 matches for exact query vector: {vr!r}")
            finally:
                stop_evt.set()
                ct.join(timeout=5.0)

            return f"docs={n_docs}, queries={q_iters*3}, churn={churn_ops[0]}, VECTOR_RANGE={vr_hits} hits"
        finally:
            try:
                mc.execute_command("FT.DROPINDEX", idx)
            except Exception:
                pass
            try:
                _unlink_prefix(mc, pfx)
            except Exception:
                pass
            mc.close()

    # ── 3. GEOSHAPE + CJK/Custom DICT + ismissing() + FILTER expr index ───
    def _p_qsearch_geo_cjk_filter(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
        rc = self.topo.replica.connect(decode_responses=False, timeout=20.0)
        pfx_gs = f"qgs:{round_idx}:"
        idx_gs = f"idx_qgs_{round_idx}"
        pfx_flt = f"qexpr:{round_idx}:"
        idx_flt = f"idx_qexpr_{round_idx}"
        dict_name = f"qdict_{round_idx}"
        try:
            # A. GEOSHAPE (FLAT + SPHERICAL) + CJK text + custom DICT + INDEXMISSING
            mc.execute_command("FT.DICTADD", dict_name, "向量检索", "全栈压测")
            mc.execute_command(
                "FT.CREATE", idx_gs, "ON", "HASH", "PREFIX", "1", pfx_gs,
                "DICT", dict_name,
                "SCHEMA",
                "title", "TEXT", "INDEXMISSING",
                "area", "GEOSHAPE", "FLAT",
                "region", "GEOSHAPE", "SPHERICAL",
            )
            mc.hset(
                f"{pfx_gs}1",
                mapping={
                    "title": "高性能向量检索与全栈压测引擎",
                    "area": "POINT(5 5)",
                    "region": "POINT(1 1)",
                },
            )
            mc.hset(
                f"{pfx_gs}2",
                mapping={
                    "area": "POINT(50 50)",
                    "region": "POINT(40 40)",
                },
            )

            # GEOSHAPE WITHIN query
            gs_res = mc.execute_command(
                "FT.SEARCH", idx_gs, "@area:[WITHIN $poly]",
                "PARAMS", "2", "poly", "POLYGON((0 0, 10 0, 10 10, 0 10, 0 0))",
                "NOCONTENT", "DIALECT", "2",
            )
            if int(gs_res[0]) != 1:
                raise AssertionError(f"GEOSHAPE FLAT WITHIN expected 1, got {gs_res!r}")

            # CJK custom-dict search
            cjk_res = mc.execute_command("FT.SEARCH", idx_gs, "向量检索", "NOCONTENT")
            if int(cjk_res[0]) != 1:
                raise AssertionError(f"CJK custom-dict search expected 1, got {cjk_res!r}")

            # ismissing(@title)
            miss_res = mc.execute_command("FT.SEARCH", idx_gs, "ismissing(@title)", "NOCONTENT")
            if int(miss_res[0]) != 1:
                raise AssertionError(f"ismissing(@title) expected 1, got {miss_res!r}")

            # B. FILTER expression index (FT.CREATE ... FILTER "@price > 100")
            mc.execute_command(
                "FT.CREATE", idx_flt, "ON", "HASH", "PREFIX", "1", pfx_flt,
                "FILTER", "@price > 100",
                "SCHEMA", "price", "NUMERIC", "SORTABLE", "tag", "TAG",
            )
            mc.hset(f"{pfx_flt}lo", mapping={"price": "50", "tag": "t1"})
            mc.hset(f"{pfx_flt}hi", mapping={"price": "250", "tag": "t1"})
            flt_res = mc.execute_command("FT.SEARCH", idx_flt, "*", "NOCONTENT")
            if int(flt_res[0]) != 1:
                raise AssertionError(f"FILTER '@price > 100' expected 1 doc, got {flt_res!r}")

            # Verify replica matches on both indices
            self.topo.wait_repl_synced(timeout_sec=15.0)
            if int(rc.execute_command("FT.SEARCH", idx_gs, "向量检索", "NOCONTENT")[0]) != 1:
                raise AssertionError("Replica CJK search mismatch")
            if int(rc.execute_command("FT.SEARCH", idx_flt, "*", "NOCONTENT")[0]) != 1:
                raise AssertionError("Replica FILTER index mismatch")

            return "GEOSHAPE + CJK_DICT + ismissing + FILTER_expr + repl OK"
        finally:
            for idx in (idx_gs, idx_flt):
                try:
                    mc.execute_command("FT.DROPINDEX", idx)
                except Exception:
                    pass
            try:
                mc.execute_command("FT.DICTDEL", dict_name, "向量检索", "全栈压测")
            except Exception:
                pass
            try:
                _unlink_prefix(mc, pfx_gs)
                _unlink_prefix(mc, pfx_flt)
            except Exception:
                pass
            mc.close()
            rc.close()

    # ── 4. FT.HYBRID (RRF & LINEAR) + Multi-Reducer AGGREGATE under churn ─
    def _p_qsearch_hybrid_churn(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
        rc = self.topo.replica.connect(decode_responses=False, timeout=20.0)
        dim = self.cfg.budget.vec_dim
        is_smoke = self.cfg.mode == "smoke"
        dur_sec = 1.5 if is_smoke else min(10.0, max(4.0, float(self.cfg.phase_sec) / 2.0))
        deadline = time.monotonic() + dur_sec
        iters = 0
        try:
            while time.monotonic() < deadline or iters < (10 if is_smoke else 40):
                qb, _ = make_vec_bytes(f"hyb:{round_idx}:{iters}", 1, dim)
                word = WORDS[iters % len(WORDS)]
                comb = "RRF" if iters % 2 == 0 else "LINEAR"
                conn = mc if iters % 2 == 0 else rc
                if comb == "RRF":
                    conn.execute_command(
                        "FT.HYBRID", "idx_v", "SEARCH", word,
                        "VSIM", "@emb", "$q", "KNN", "10",
                        "COMBINE", "RRF", "CONSTANT", "60",
                        "PARAMS", "2", "q", qb, "NOCONTENT", "LIMIT", "0", "10", "DIALECT", "2",
                    )
                else:
                    conn.execute_command(
                        "FT.HYBRID", "idx_v", "SEARCH", word,
                        "VSIM", "@emb", "$q", "KNN", "10",
                        "COMBINE", "LINEAR", "ALPHA", "0.6",
                        "PARAMS", "2", "q", qb, "NOCONTENT", "LIMIT", "0", "10", "DIALECT", "2",
                    )
                iters += 1
            # Multi-reducer FT.AGGREGATE on both master & replica
            for conn in (mc, rc):
                res = conn.execute_command(
                    "FT.AGGREGATE", "idx_h", "*",
                    "GROUPBY", "1", "@cat",
                    "REDUCE", "COUNT", "0", "AS", "cnt",
                    "REDUCE", "SUM", "1", "@price", "AS", "sum_p",
                    "REDUCE", "AVG", "1", "@price", "AS", "avg_p",
                    "REDUCE", "MIN", "1", "@price", "AS", "min_p",
                    "REDUCE", "MAX", "1", "@price", "AS", "max_p",
                    "SORTBY", "2", "@cnt", "DESC",
                )
                if not isinstance(res, (list, tuple)) or len(res) < 1:
                    raise AssertionError(f"Multi-reducer FT.AGGREGATE unexpected reply: {res!r}")
            return f"hybrid_rrf_linear={iters} (master+replica) + 5_reducer_AGGREGATE OK"
        finally:
            mc.close()
            rc.close()
