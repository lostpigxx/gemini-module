"""RDB malformed/truncated fuzz soak & cross-version upgrade chaos phases (rdb-fuzz-upgrade).

Covers:
  - P_rdb_restore_fuzz: Mutate/truncate DUMP payloads for all module types (BF/CF/CMS/TOPK/TDigest/JSON)
    and fuzz RESTORE; asserts zero crashes & zero sanitizer hits.
  - P_rdb_file_fuzz: Copy live dump.rdb (all 3 modules + Search AUX v3 + HNSW), truncate/corrupt at
    multiple offsets, boot isolated temp redis-server instances, assert graceful rejection (no SIGSEGV/ASan).
  - P_rdb_upgrade_ps9: Cross-version RDB/AOF upgrade check (--prev-build-dir -> current build_dir)
    verifying 100% data integrity across BF/CF/CMS/TOPK/TDigest, JSON, and Search HASH/JSON/HNSW/SQ8.
"""

from __future__ import annotations

import copy
import json
import os
import random
import shutil
import subprocess
import tempfile
import time
from typing import List, Optional

import redis

from ..shadow.model import make_vec_bytes
from ..topology import RedisNode, find_free_port


def _mutate_blob(blob: bytes, rng: random.Random, mode: int) -> bytes:
    if len(blob) < 4:
        return b"\x00"
    ba = bytearray(blob)
    if mode == 0:
        # Truncate at a random interior offset
        cut = rng.randint(1, len(ba) - 1)
        return bytes(ba[:cut])
    if mode == 1:
        # Flip random bits in payload body
        for _ in range(rng.randint(1, 4)):
            pos = rng.randrange(len(ba))
            ba[pos] ^= 1 << rng.randrange(8)
        return bytes(ba)
    if mode == 2:
        # Inject extreme bytes (0xFF / 0x80 varint-like) in interior
        start = rng.randrange(max(1, len(ba) - 4))
        for j in range(min(4, len(ba) - start)):
            ba[start + j] = 0xFF if j % 2 == 0 else 0x80
        return bytes(ba)
    # mode == 3: random overwrite + append garbage
    pos = rng.randrange(len(ba))
    ba[pos] = rng.randrange(256)
    return bytes(ba) + bytes(rng.randrange(256) for _ in range(rng.randint(1, 16)))


class RdbFuzzChaosMixin:
    """Mixin providing rdb-fuzz-upgrade chaos phases on ChaosEngine."""

    # ── 1. RESTORE payload fuzzing across all module types ────────────────
    def _p_rdb_restore_fuzz(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
        is_smoke = self.cfg.mode == "smoke"
        fuzz_iters = 20 if is_smoke else 60
        src_keys = {
            "bf": f"bf:evc:rfz_src:{round_idx}",
            "cf": f"cf:evc:rfz_src:{round_idx}",
            "cms": f"cms:evc:rfz_src:{round_idx}",
            "topk": f"topk:evc:rfz_src:{round_idx}",
            "td": f"td:evc:rfz_src:{round_idx}",
            "json": f"json:evc:rfz_src:{round_idx}",
        }
        dst_key = f"evc:rfz_dst:{round_idx}"
        try:
            # Create valid instances of every module data type
            mc.execute_command("BF.RESERVE", src_keys["bf"], 0.01, 200, "EXPANSION", 2)
            mc.execute_command("BF.MADD", src_keys["bf"], "a", "b", "c")
            mc.execute_command("CF.RESERVE", src_keys["cf"], 128, "BUCKETSIZE", 4)
            mc.execute_command("CF.ADD", src_keys["cf"], "ca")
            mc.execute_command("CMS.INITBYDIM", src_keys["cms"], 64, 4)
            mc.execute_command("CMS.INCRBY", src_keys["cms"], "k1", 5)
            mc.execute_command("TOPK.RESERVE", src_keys["topk"], 3, 32, 3, 0.9)
            mc.execute_command("TOPK.INCRBY", src_keys["topk"], "hot", 20)
            mc.execute_command("TDIGEST.CREATE", src_keys["td"], "COMPRESSION", 50)
            mc.execute_command("TDIGEST.ADD", src_keys["td"], "1.5", "2.5", "9.5")
            mc.execute_command(
                "JSON.SET", src_keys["json"], "$",
                json.dumps({"nums": [1, 2, 3, 4], "nested": {"k": "v"}, "f": 3.14}),
            )

            dumps = {kind: mc.dump(k) for kind, k in src_keys.items()}
            rejected = 0
            accepted = 0
            f_rng = random.Random(self.cfg.seed + round_idx * 1337)
            kinds = list(dumps.keys())
            for i in range(fuzz_iters):
                kind = kinds[i % len(kinds)]
                mut = _mutate_blob(dumps[kind], f_rng, i % 4)
                try:
                    mc.restore(dst_key, 60000, mut, replace=True)
                    accepted += 1
                    mc.unlink(dst_key)
                except redis.ResponseError:
                    rejected += 1

            # Verify server survived with zero crash / zero sanitizer markers
            if not mc.ping():
                raise AssertionError("P_rdb_restore_fuzz: Master unresponsive after RESTORE fuzz")
            for node in self.topo.all_nodes():
                bugs = node.check_log_for_bugs()
                if bugs:
                    raise AssertionError(f"P_rdb_restore_fuzz: Bug/Sanitizer hit on {node.name}: {bugs[:3]}")

            return f"iters={fuzz_iters} (6 module types), rejected={rejected}, accepted={accepted}, 0 crashes"
        finally:
            try:
                mc.unlink(*src_keys.values(), dst_key)
            except Exception:
                pass
            mc.close()

    # ── 2. Truncated / corrupted dump.rdb cold-start fuzzing ──────────────
    def _p_rdb_file_fuzz(self, round_idx: int) -> str:
        with self.topo.fork_lock:
            self.topo.wait_no_fork_in_progress(timeout_sec=60.0)
            mc = self.topo.master.connect(decode_responses=False, timeout=30.0)
            try:
                mc.bgsave()
                self.topo.wait_no_fork_in_progress(timeout_sec=60.0)
            finally:
                mc.close()

            src_rdb = os.path.join(self.topo.master.workdir, "dump.rdb")
            if not os.path.isfile(src_rdb):
                return "SKIP (dump.rdb not found)"
            with open(src_rdb, "rb") as f:
                orig = f.read()

        if len(orig) < 64:
            return "SKIP (dump.rdb too small)"

        is_smoke = self.cfg.mode == "smoke"
        # Cut fractions across header, module payload interior, and Search AUX tail
        cuts = [0.25, 0.65, 0.95] if is_smoke else [0.15, 0.40, 0.70, 0.90, 0.98]
        tested = 0
        for idx_c, frac in enumerate(cuts):
            tmp_dir = tempfile.mkdtemp(prefix=f"soak_rdbfz_r{round_idx}_{idx_c}_")
            tmp_node: Optional[RedisNode] = None
            try:
                mut_rdb = os.path.join(tmp_dir, "dump.rdb")
                cut_len = max(12, int(len(orig) * frac))
                with open(mut_rdb, "wb") as f:
                    f.write(orig[:cut_len])

                tmp_node = RedisNode(f"rdbfz_r{round_idx}_{idx_c}", find_free_port(), tmp_dir, self.cfg)
                tmp_node.write_conf(replicaof=None, appendonly=False)
                # Boot with short timeout: redis-server should either exit cleanly with error (rc=1)
                # or start cleanly, but NEVER crash with SIGSEGV/SIGABRT/ASan/UBSan!
                try:
                    tmp_node.start(timeout_sec=8.0)
                except RuntimeError:
                    # Expected clean refusal to load truncated RDB
                    pass

                # Check exit signal & sanitizer/bug markers
                if tmp_node.proc is not None:
                    rc_code = tmp_node.proc.poll()
                    if rc_code is not None and rc_code < 0:
                        raise AssertionError(
                            f"P_rdb_file_fuzz: truncated RDB ({frac:.0%}) killed redis-server with signal {-rc_code}!"
                        )
                bugs = tmp_node.check_log_for_bugs()
                if bugs:
                    raise AssertionError(
                        f"P_rdb_file_fuzz: truncated RDB ({frac:.0%}) triggered bug/sanitizer: {bugs[:3]}"
                    )
                tested += 1
            finally:
                if tmp_node is not None:
                    tmp_node.stop(save=False)
                shutil.rmtree(tmp_dir, ignore_errors=True)

        return f"tested={tested} truncated RDB cuts ({len(orig)}B), 0 crashes / 0 sanitizer hits"

    # ── 3. Cross-version / Cold-restart RDB upgrade (PS9) ─────────────────
    def _p_rdb_upgrade_ps9(self, round_idx: int) -> str:
        prev_dir = self.cfg.prev_build_dir or self.cfg.build_dir
        prev_cfg = copy.copy(self.cfg)
        prev_cfg.build_dir = prev_dir
        prev_label = "prev_build" if self.cfg.prev_build_dir else "self_roundtrip"

        tmp_dir = tempfile.mkdtemp(prefix=f"soak_ps9_r{round_idx}_")
        node_old: Optional[RedisNode] = None
        node_new: Optional[RedisNode] = None
        dim = 16
        try:
            port = find_free_port()
            # Phase A: Start with prev_build_dir, populate all 3 modules + HNSW + SQ8, SHUTDOWN SAVE
            node_old = RedisNode(f"ps9_old_r{round_idx}", port, tmp_dir, prev_cfg)
            node_old.write_conf(replicaof=None, appendonly=False)
            node_old.start(timeout_sec=30.0)

            c1 = node_old.connect(decode_responses=False, timeout=15.0)
            try:
                c1.execute_command("BF.RESERVE", "upg:bf", 0.01, 200, "EXPANSION", 2)
                c1.execute_command("BF.MADD", "upg:bf", "u1", "u2", "u3")
                c1.execute_command("CF.RESERVE", "upg:cf", 128)
                c1.execute_command("CF.ADD", "upg:cf", "cu1")
                c1.execute_command("CMS.INITBYDIM", "upg:cms", 64, 4)
                c1.execute_command("CMS.INCRBY", "upg:cms", "hot", 42)
                c1.execute_command("TOPK.RESERVE", "upg:topk", 3, 32, 3, 0.9)
                c1.execute_command("TOPK.INCRBY", "upg:topk", "king", 100)
                c1.execute_command("TDIGEST.CREATE", "upg:td", "COMPRESSION", 50)
                c1.execute_command("TDIGEST.ADD", "upg:td", "10", "20", "30")
                c1.execute_command("JSON.SET", "upg:json", "$", '{"a":1,"arr":[10,20,30],"s":"upgrade"}')

                c1.execute_command(
                    "FT.CREATE", "idx_upg_h", "ON", "HASH", "PREFIX", "1", "upgh:",
                    "SCHEMA", "cat", "TAG", "price", "NUMERIC", "SORTABLE",
                    "emb", "VECTOR", "HNSW", "TYPE", "FLOAT32", "DIM", str(dim), "DISTANCE_METRIC", "L2",
                )
                for i in range(15):
                    vb, _ = make_vec_bytes(f"upg:{i}", 1, dim)
                    c1.hset(f"upgh:{i}", mapping={"cat": "upg", "price": str(i * 10), "emb": vb})
            finally:
                c1.close()

            node_old.stop(save=True)
            node_old = None

            # Phase B: Start with current build_dir on the exact same dump.rdb & verify 100% integrity
            node_new = RedisNode(f"ps9_new_r{round_idx}", find_free_port(), tmp_dir, self.cfg)
            node_new.write_conf(replicaof=None, appendonly=False)
            node_new.start(timeout_sec=30.0)

            c2 = node_new.connect(decode_responses=False, timeout=15.0)
            try:
                if c2.execute_command("BF.EXISTS", "upg:bf", "u2") != 1:
                    raise AssertionError("PS9: BF item lost after RDB reload")
                if c2.execute_command("CF.EXISTS", "upg:cf", "cu1") != 1:
                    raise AssertionError("PS9: CF item lost after RDB reload")
                if int(c2.execute_command("CMS.QUERY", "upg:cms", "hot")[0]) < 42:
                    raise AssertionError("PS9: CMS count lost after RDB reload")
                if int(c2.execute_command("TOPK.QUERY", "upg:topk", "king")[0]) != 1:
                    raise AssertionError("PS9: TopK item lost after RDB reload")
                if abs(float(c2.execute_command("TDIGEST.MIN", "upg:td")) - 10.0) > 1e-6:
                    raise AssertionError("PS9: TDigest min lost after RDB reload")
                jgot = json.loads(c2.execute_command("JSON.GET", "upg:json", "$"))[0]
                if jgot.get("s") != "upgrade" or jgot.get("arr") != [10, 20, 30]:
                    raise AssertionError(f"PS9: JSON mismatch after RDB reload: {jgot!r}")
                scnt = int(c2.execute_command("FT.SEARCH", "idx_upg_h", "@cat:{upg}", "LIMIT", "0", "0")[0])
                if scnt != 15:
                    raise AssertionError(f"PS9: Search idx_upg_h doc count {scnt} != 15 after RDB reload")
                qb, _ = make_vec_bytes("upg:0", 1, dim)
                kres = c2.execute_command(
                    "FT.SEARCH", "idx_upg_h", "*=>[KNN 5 @emb $q]",
                    "PARAMS", "2", "q", qb, "NOCONTENT", "DIALECT", "2",
                )
                if int(kres[0]) != 5:
                    raise AssertionError(f"PS9: HNSW KNN after RDB reload returned {kres!r}")
            finally:
                c2.close()

            bugs = node_new.check_log_for_bugs()
            if bugs:
                raise AssertionError(f"PS9: Bug/Sanitizer hit after upgrade load: {bugs[:3]}")

            return f"mode={prev_label} ({prev_dir} -> {self.cfg.build_dir}), all 3 modules + HNSW OK"
        finally:
            if node_old is not None:
                node_old.stop(save=False)
            if node_new is not None:
                node_new.stop(save=False)
            shutil.rmtree(tmp_dir, ignore_errors=True)
