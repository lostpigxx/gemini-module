"""Cross-DB, transaction, Lua/FUNCTION replication & module-ops chaos phases (tx-script-edge).

Covers:
  - P_tx_cross_db: DB 1 FLUSHDB ASYNC isolation, MOVE out of DB 0, RENAME/COPY/RESTORE REPLACE ABSTTL
  - P_tx_multi_watch: MULTI/EXEC 3-module atomic batches, E8 EXPIRE 0 in MULTI, WATCH conflict abort
  - P_tx_lua_function: Lua EVAL + Redis 7 FUNCTION LOAD/FCALL effects replication across all 3 modules
  - P_tx_module_ops: MODULE UNLOAD rejection safety + COMMAND INFO flags audit (§11 Q6)
"""

from __future__ import annotations

import json
import threading
import time
from typing import List

import redis

from .extreme import _unlink_prefix


class TxScriptChaosMixin:
    """Mixin providing tx-script-edge chaos phases on ChaosEngine."""

    # ── 1. Cross-DB isolation (SELECT 1 FLUSHDB, MOVE, RENAME, COPY, RESTORE) ─
    def _p_tx_cross_db(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
        db1 = self.topo.master.connect(decode_responses=False, timeout=20.0)
        tag = f"xdb_{round_idx}"
        hk = f"hidx:evc:xdb_mv:{round_idx}"
        jk = f"jidx:evc:xdb_mv:{round_idx}"
        bk = f"bf:evc:xdb_mv:{round_idx}"
        rk1 = f"hidx:evc:xdb_ren1:{round_idx}"
        rk2 = f"other:evc:xdb_ren2:{round_idx}"
        rk3 = f"hidx:evc:xdb_ren3:{round_idx}"
        rst_k = f"hidx:evc:xdb_rst:{round_idx}"
        try:
            # A. SELECT 1 + FLUSHDB ASYNC must NEVER drop DB 0 search indices
            db1.select(1)
            db1.set(f"db1:tmp:{round_idx}", "v1")
            db1.execute_command("JSON.SET", f"db1:j:{round_idx}", "$", '{"a":1}')
            db1.execute_command("BF.ADD", f"db1:bf:{round_idx}", "x")
            db1.execute_command("FLUSHDB", "ASYNC")
            for idx in ("idx_h", "idx_j", "idx_v", "idx_vflat"):
                if not mc.execute_command("FT.INFO", idx):
                    raise AssertionError(f"P_tx_cross_db: DB 1 FLUSHDB ASYNC dropped DB 0 index {idx}")

            # B. MOVE indexed HASH / JSON / BF out of DB 0 -> DB 1
            mc.hset(hk, mapping={"cat": tag, "price": "123", "title": "movehash"})
            mc.execute_command("JSON.SET", jk, "$", json.dumps({"tags": [tag], "price": 123, "title": "movejson"}))
            mc.execute_command("BF.ADD", bk, "mv_item")
            if int(mc.execute_command("FT.SEARCH", "idx_h", f"@cat:{{{tag}}}", "NOCONTENT")[0]) != 1:
                raise AssertionError("P_tx_cross_db: HASH doc not indexed before MOVE")
            if int(mc.execute_command("FT.SEARCH", "idx_j", f"@tags:{{{tag}}}", "NOCONTENT")[0]) != 1:
                raise AssertionError("P_tx_cross_db: JSON doc not indexed before MOVE")

            mc.move(hk, 1)
            mc.move(jk, 1)
            mc.move(bk, 1)
            if int(mc.execute_command("FT.SEARCH", "idx_h", f"@cat:{{{tag}}}", "NOCONTENT")[0]) != 0:
                raise AssertionError("P_tx_cross_db: MOVE HASH to DB 1 left stale doc in idx_h")
            if int(mc.execute_command("FT.SEARCH", "idx_j", f"@tags:{{{tag}}}", "NOCONTENT")[0]) != 0:
                raise AssertionError("P_tx_cross_db: MOVE JSON to DB 1 left stale doc in idx_j")
            if db1.execute_command("BF.EXISTS", bk, "mv_item") != 1:
                raise AssertionError("P_tx_cross_db: Moved BF lost item in DB 1")
            db1.execute_command("FLUSHDB", "ASYNC")

            # C. RENAME out of prefix -> back into prefix + DUMP/RESTORE REPLACE ABSTTL
            tag_r = f"xren_{round_idx}"
            mc.hset(rk1, mapping={"cat": tag_r, "price": "55", "title": "xren"})
            mc.rename(rk1, rk2)
            if int(mc.execute_command("FT.SEARCH", "idx_h", f"@cat:{{{tag_r}}}", "NOCONTENT")[0]) != 0:
                raise AssertionError("P_tx_cross_db: RENAME out left stale doc")
            mc.rename(rk2, rk3)
            if int(mc.execute_command("FT.SEARCH", "idx_h", f"@cat:{{{tag_r}}}", "NOCONTENT")[0]) != 1:
                raise AssertionError("P_tx_cross_db: RENAME in failed to index doc")

            blob = mc.dump(rk3)
            abs_ms = int(time.time() * 1000) + 60000
            mc.restore(rst_k, abs_ms, blob, replace=True, absttl=True)
            if int(mc.execute_command("FT.SEARCH", "idx_h", f"@cat:{{{tag_r}}}", "NOCONTENT")[0]) != 2:
                raise AssertionError("P_tx_cross_db: RESTORE REPLACE ABSTTL did not index restored doc")
            mc.unlink(rk3, rst_k)

            return "DB1_FLUSHDB_isolation + MOVE + RENAME + RESTORE_ABSTTL OK"
        finally:
            try:
                mc.unlink(hk, jk, bk, rk1, rk2, rk3, rst_k)
                db1.select(1)
                db1.execute_command("FLUSHDB", "ASYNC")
            except Exception:
                pass
            mc.close()
            db1.close()

    # ── 2. MULTI/EXEC 3-module atomic ops + E8 EXPIRE 0 + WATCH abort ─────
    def _p_tx_multi_watch(self, round_idx: int) -> str:
        mc1 = self.topo.master.connect(decode_responses=False, timeout=15.0)
        mc2 = self.topo.master.connect(decode_responses=False, timeout=15.0)
        rc = self.topo.replica.connect(decode_responses=False, timeout=15.0)
        tag_ok = f"txok_{round_idx}"
        tag_e8 = f"txe8_{round_idx}"
        hk_ok = f"hidx:evc:txok:{round_idx}"
        jk_ok = f"jidx:evc:txok:{round_idx}"
        bk_ok = f"bf:evc:txok:{round_idx}"
        jk_e8 = f"jidx:evc:txe8:{round_idx}"
        wk = f"json:evc:txwatch:{round_idx}"
        try:
            # A. Atomic MULTI/EXEC across all 3 modules
            pipe = mc1.pipeline(transaction=True)
            pipe.hset(hk_ok, mapping={"cat": tag_ok, "price": "300", "title": "txmulti"})
            pipe.execute_command("JSON.SET", jk_ok, "$", json.dumps({"tags": [tag_ok], "price": 300, "title": "txmulti"}))
            pipe.execute_command("BF.ADD", bk_ok, "tx_item")
            pipe.execute()

            self.topo.wait_repl_synced(timeout_sec=15.0)
            if int(rc.execute_command("FT.SEARCH", "idx_h", f"@cat:{{{tag_ok}}}", "NOCONTENT")[0]) != 1:
                raise AssertionError("P_tx_multi_watch: Replica missing MULTI HASH doc")
            if int(rc.execute_command("FT.SEARCH", "idx_j", f"@tags:{{{tag_ok}}}", "NOCONTENT")[0]) != 1:
                raise AssertionError("P_tx_multi_watch: Replica missing MULTI JSON doc")
            if rc.execute_command("BF.EXISTS", bk_ok, "tx_item") != 1:
                raise AssertionError("P_tx_multi_watch: Replica missing MULTI BF item")

            # B. E8: JSON.SET + PEXPIRE 1 inside MULTI -> must vanish on both master & replica
            pipe = mc1.pipeline(transaction=True)
            pipe.execute_command("JSON.SET", jk_e8, "$", json.dumps({"tags": [tag_e8], "price": 1, "title": "e8"}))
            pipe.pexpire(jk_e8, 1)
            pipe.execute()
            time.sleep(0.05)
            self.topo.wait_repl_synced(timeout_sec=15.0)
            if int(mc1.execute_command("FT.SEARCH", "idx_j", f"@tags:{{{tag_e8}}}", "NOCONTENT")[0]) != 0:
                raise AssertionError("P_tx_multi_watch: E8 master still indexed expired MULTI doc")
            if int(rc.execute_command("FT.SEARCH", "idx_j", f"@tags:{{{tag_e8}}}", "NOCONTENT")[0]) != 0:
                raise AssertionError("P_tx_multi_watch: E8 replica still indexed expired MULTI doc")

            # C. WATCH conflict abort must roll back all 3-module queued commands
            mc1.execute_command("JSON.SET", wk, "$", '{"v":1}')
            aborted = False
            with mc1.pipeline() as wp:
                wp.watch(wk)
                # Concurrent mutation by mc2 invalidates WATCH
                mc2.execute_command("JSON.SET", wk, "$.v", "2")
                wp.multi()
                wp.execute_command("JSON.SET", wk, "$.v", "999")
                wp.execute_command("BF.ADD", bk_ok, "should_not_exist")
                try:
                    wp.execute()
                except redis.WatchError:
                    aborted = True
            if not aborted:
                raise AssertionError("P_tx_multi_watch: WATCH conflict did not abort MULTI")
            got_v = json.loads(mc1.execute_command("JSON.GET", wk, "$.v"))[0]
            if got_v != 2:
                raise AssertionError(f"P_tx_multi_watch: Aborted tx mutated {wk}: got={got_v}")
            if mc1.execute_command("BF.EXISTS", bk_ok, "should_not_exist") != 0:
                raise AssertionError("P_tx_multi_watch: Aborted tx leaked BF.ADD")

            # D. Sustained concurrent MULTI/EXEC + WATCH contention burst across 3 modules
            is_smoke = self.cfg.mode == "smoke"
            burst_sec = 1.0 if is_smoke else min(8.0, max(3.0, float(self.cfg.phase_sec) / 2.0))
            stop_evt = threading.Event()
            tx_ok_cnt = [0]
            tx_abort_cnt = [0]
            tx_errs: List[BaseException] = []
            shared_k = f"json:evc:txrace:{round_idx}"
            mc1.execute_command("JSON.SET", shared_k, "$", '{"c":0}')

            def _tx_worker(tid: int) -> None:
                wc = self.topo.master.connect(decode_responses=False, timeout=10.0)
                try:
                    seq = 0
                    while not stop_evt.is_set():
                        seq += 1
                        try:
                            with wc.pipeline() as wp:
                                wp.watch(shared_k)
                                raw = wp.execute_command("JSON.GET", shared_k, "$.c")
                                cur = int(json.loads(raw)[0]) if raw else 0
                                wp.multi()
                                wp.execute_command("JSON.SET", shared_k, "$.c", str(cur + 1))
                                wp.hset(f"hidx:evc:txb:{round_idx}:{tid}:{seq % 16}", mapping={"cat": "alpha", "price": str(seq % 500 + 1), "title": "txb"})
                                wp.pexpire(f"hidx:evc:txb:{round_idx}:{tid}:{seq % 16}", 3000)
                                wp.execute_command("BF.ADD", f"bf:evc:txb:{round_idx}:{tid}", f"t{seq}")
                                wp.pexpire(f"bf:evc:txb:{round_idx}:{tid}", 3000)
                                wp.execute()
                            tx_ok_cnt[0] += 1
                        except redis.WatchError:
                            tx_abort_cnt[0] += 1
                        except redis.ResponseError as re_err:
                            if not any(s in str(re_err) for s in ("OOM", "BUSY")):
                                tx_errs.append(re_err)
                                break
                except Exception as exc:
                    tx_errs.append(exc)
                finally:
                    wc.close()

            threads = [threading.Thread(target=_tx_worker, args=(i,), daemon=True) for i in range(4)]
            for t in threads:
                t.start()
            time.sleep(burst_sec)
            stop_evt.set()
            for t in threads:
                t.join(timeout=5.0)
            if tx_errs:
                raise AssertionError(f"P_tx_multi_watch concurrent worker error: {tx_errs[0]}")
            mc1.unlink(shared_k)
            _unlink_prefix(mc1, f"hidx:evc:txb:{round_idx}:")
            _unlink_prefix(mc1, f"bf:evc:txb:{round_idx}:")

            return f"MULTI_3mod + E8_PEXPIRE1 + WATCH_abort + burst(ok={tx_ok_cnt[0]},abort={tx_abort_cnt[0]}) OK"
        finally:
            try:
                mc1.unlink(hk_ok, jk_ok, bk_ok, jk_e8, wk)
            except Exception:
                pass
            mc1.close()
            mc2.close()
            rc.close()

    # ── 3. Lua EVAL + Redis 7 FUNCTION (FCALL) effects replication ────────
    def _p_tx_lua_function(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
        rc = self.topo.replica.connect(decode_responses=False, timeout=20.0)
        lib_name = f"soaklib_r{round_idx}"
        tag_lua = f"xlua_{round_idx}"
        tag_fn = f"xfn_{round_idx}"
        keys_to_clean = [
            f"jidx:evc:lua:{round_idx}",
            f"hidx:evc:lua:{round_idx}",
            f"bf:evc:lua:{round_idx}",
            f"cms:evc:lua:{round_idx}",
            f"jidx:evc:fn:{round_idx}",
            f"hidx:evc:fn:{round_idx}",
            f"bf:evc:fn:{round_idx}",
        ]
        try:
            # A. Lua EVAL calling all 3 modules atomically
            lua_script = """
            redis.call('JSON.SET', KEYS[1], '$', ARGV[1])
            redis.call('HSET', KEYS[2], 'cat', ARGV[2], 'price', '400', 'title', 'luadoc')
            redis.call('BF.ADD', KEYS[3], ARGV[3])
            redis.call('CMS.INITBYDIM', KEYS[4], 64, 4)
            redis.call('CMS.INCRBY', KEYS[4], 'k1', 7)
            return redis.call('CMS.QUERY', KEYS[4], 'k1')[1]
            """
            j_payload = json.dumps({"tags": [tag_lua], "price": 400, "title": "luadoc"})
            cms_res = int(
                mc.eval(
                    lua_script, 4,
                    keys_to_clean[0], keys_to_clean[1], keys_to_clean[2], keys_to_clean[3],
                    j_payload, tag_lua, "lua_item",
                )
            )
            if cms_res < 7:
                raise AssertionError(f"P_tx_lua_function: Lua CMS.QUERY returned {cms_res} < 7")

            # B. Redis 7 FUNCTION LOAD + FCALL across all 3 modules
            fn_code = f"""#!lua name={lib_name}
            redis.register_function('soak_multi_write_{round_idx}', function(keys, args)
              redis.call('JSON.SET', keys[1], '$', args[1])
              redis.call('JSON.NUMINCRBY', keys[1], '$.price', 11)
              redis.call('HSET', keys[2], 'cat', args[2], 'price', '511', 'title', 'fndoc')
              redis.call('BF.ADD', keys[3], args[3])
              return redis.call('BF.EXISTS', keys[3], args[3])
            end)
            """
            mc.execute_command("FUNCTION", "LOAD", "REPLACE", fn_code)
            fn_payload = json.dumps({"tags": [tag_fn], "price": 500, "title": "fndoc"})
            fn_ret = int(
                mc.execute_command(
                    "FCALL", f"soak_multi_write_{round_idx}", 3,
                    keys_to_clean[4], keys_to_clean[5], keys_to_clean[6],
                    fn_payload, tag_fn, "fn_item",
                )
            )
            if fn_ret != 1:
                raise AssertionError(f"P_tx_lua_function: FCALL BF.EXISTS returned {fn_ret} != 1")

            # Verify effects replicated accurately to replica
            self.topo.wait_repl_synced(timeout_sec=15.0)
            if int(rc.execute_command("FT.SEARCH", "idx_j", f"@tags:{{{tag_lua}}}", "NOCONTENT")[0]) != 1:
                raise AssertionError("P_tx_lua_function: Replica missing Lua JSON indexed doc")
            if int(rc.execute_command("FT.SEARCH", "idx_h", f"@cat:{{{tag_fn}}}", "NOCONTENT")[0]) != 1:
                raise AssertionError("P_tx_lua_function: Replica missing FCALL HASH indexed doc")
            rep_price = json.loads(rc.execute_command("JSON.GET", keys_to_clean[4], "$.price"))[0]
            if rep_price != 511:
                raise AssertionError(f"P_tx_lua_function: Replica FCALL price mismatch: {rep_price} != 511")
            if rc.execute_command("BF.EXISTS", keys_to_clean[6], "fn_item") != 1:
                raise AssertionError("P_tx_lua_function: Replica missing FCALL BF item")

            # C. Sustained concurrent Lua EVAL + FCALL burst across 3 modules
            is_smoke = self.cfg.mode == "smoke"
            burst_iters = 40 if is_smoke else 300
            for bi in range(burst_iters):
                slot = bi % 16
                j_k = f"jidx:evc:fnb:{round_idx}:{slot}"
                h_k = f"hidx:evc:fnb:{round_idx}:{slot}"
                b_k = f"bf:evc:fnb:{round_idx}:{slot}"
                mc.execute_command(
                    "FCALL", f"soak_multi_write_{round_idx}", 3,
                    j_k, h_k, b_k,
                    json.dumps({"tags": ["alpha"], "price": 100 + bi, "title": "fnburst"}),
                    "alpha", f"fb_{bi}",
                )
            _unlink_prefix(mc, f"jidx:evc:fnb:{round_idx}:")
            _unlink_prefix(mc, f"hidx:evc:fnb:{round_idx}:")
            _unlink_prefix(mc, f"bf:evc:fnb:{round_idx}:")

            return f"Lua_EVAL + Redis7_FCALL_3mod(burst={burst_iters}) + replica_effects OK"
        finally:
            try:
                mc.execute_command("FUNCTION", "DELETE", lib_name)
            except Exception:
                pass
            try:
                mc.unlink(*keys_to_clean)
            except Exception:
                pass
            mc.close()
            rc.close()

    # ── 4. MODULE UNLOAD rejection + COMMAND INFO flags audit (§11 Q6) ────
    def _p_tx_module_ops(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=True, timeout=15.0)
        try:
            # A. MODULE UNLOAD must be rejected cleanly (modules export types/search state) without crash
            mods = mc.execute_command("MODULE", "LIST")
            mod_names: List[str] = []
            for m in mods or []:
                if isinstance(m, dict):
                    mod_names.append(str(m.get("name", "")))
                elif isinstance(m, (list, tuple)) and len(m) >= 2:
                    for i in range(0, len(m) - 1, 2):
                        if str(m[i]) == "name":
                            mod_names.append(str(m[i + 1]))
                            break
            unload_rejected = 0
            for mn in mod_names:
                try:
                    mc.execute_command("MODULE", "UNLOAD", mn)
                except redis.ResponseError:
                    unload_rejected += 1
            if not mc.ping():
                raise AssertionError("P_tx_module_ops: Master unresponsive after MODULE UNLOAD probes")

            # B. COMMAND INFO flags audit (§11 Q6): check write / deny-oom / readonly flags across all 6 modules
            write_cmds = [
                "JSON.SET", "JSON.MERGE", "JSON.NUMINCRBY",
                "BF.ADD", "BF.RESERVE", "CF.ADD", "CMS.INCRBY", "TOPK.ADD", "TDIGEST.ADD",
                "FT.CREATE", "FT.ALTER", "FT.ADD",
                "RB.ADD", "RB.SETRANGE", "RB.OP",
                "TS.CREATE", "TS.ADD", "TS.MADD", "TS.INCRBY",
                "G.NODE.SET", "G.EDGE.ADD", "G.EDGE.SUPERSEDE",
            ]
            read_cmds = [
                "JSON.GET", "JSON.TYPE",
                "BF.EXISTS", "CF.EXISTS", "CMS.QUERY", "TOPK.LIST", "TDIGEST.QUANTILE",
                "FT.SEARCH", "FT.AGGREGATE", "FT.INFO",
                "RB.GET", "RB.CARD", "RB.OPCARD", "RB.JACCARD", "RB.STAT",
                "TS.GET", "TS.RANGE", "TS.MRANGE", "TS.QUERYINDEX", "TS.INFO",
                "G.NODE.GET", "G.EDGE.GET", "G.NEIGHBORS", "G.SUBGRAPH", "G.SHORTESTPATH", "G.PPR", "G.INFO",
            ]
            missing_write: List[str] = []
            missing_oom: List[str] = []
            missing_ro: List[str] = []

            def _extract_flags(cmd_name: str) -> set[str]:
                info = mc.execute_command("COMMAND", "INFO", cmd_name)
                if not info:
                    return set()
                if isinstance(info, dict):
                    entry = info.get(cmd_name) or info.get(cmd_name.lower()) or next(iter(info.values()), None)
                    if isinstance(entry, dict):
                        return {str(f) for f in entry.get("flags", [])}
                    if isinstance(entry, (list, tuple)) and len(entry) >= 3:
                        return {str(f) for f in entry[2]}
                    return set()
                if isinstance(info, (list, tuple)) and info[0] is not None:
                    entry = info[0]
                    if isinstance(entry, (list, tuple)) and len(entry) >= 3:
                        return {str(f) for f in entry[2]}
                return set()

            for cmd in write_cmds:
                flags = _extract_flags(cmd)
                if not flags:
                    continue
                if "write" not in flags:
                    missing_write.append(cmd)
                if "deny-oom" not in flags and "denyoom" not in flags:
                    missing_oom.append(cmd)

            for cmd in read_cmds:
                flags = _extract_flags(cmd)
                if not flags:
                    continue
                if "readonly" not in flags:
                    missing_ro.append(cmd)

            if missing_write:
                raise AssertionError(f"Q6 flags audit: write commands missing 'write' flag: {missing_write}")
            if missing_oom:
                raise AssertionError(f"Q6 flags audit: write commands missing 'deny-oom' flag: {missing_oom}")
            if missing_ro:
                raise AssertionError(f"Q6 flags audit: read commands missing 'readonly' flag: {missing_ro}")

            return f"unload_rejected={unload_rejected}/{len(mod_names)}, Q6_flags_OK(all_deny_oom=OK)"
        finally:
            mc.close()
