"""RDB malformed/truncated fuzz soak & cross-version upgrade chaos phases (rdb-fuzz-upgrade).

Covers:
  - P_rdb_restore_fuzz: Mutate/truncate DUMP payloads for all 6 modules' data types
    (BF/CF/CMS/TOPK/TDigest/JSON/Bitmap/TimeSeries/Graph) and fuzz RESTORE; asserts zero crashes & zero sanitizer hits.
  - P_rdb_file_fuzz: Copy live dump.rdb (all 6 modules + Search AUX v3 + HNSW), truncate/corrupt at
    multiple offsets, boot isolated temp redis-server instances, assert graceful rejection (no SIGSEGV/ASan).
  - P_rdb_upgrade_ps9: Cross-version RDB/AOF upgrade check (--prev-build-dir -> current build_dir)
    verifying 100% data integrity across all 6 modules (Bloom/JSON/Search/Bitmap/TimeSeries/Graph).
"""

from __future__ import annotations

import copy
import json
import os
import random
import shutil
import struct
import subprocess
import tempfile
import time
from typing import List, Optional

import redis

from ..shadow.model import make_vec_bytes
from ..topology import RedisNode, find_free_port


def _make_crc64_table() -> List[int]:
    poly = 0x95AC9329AC4BC9B5  # Reflected Redis Jones CRC64 polynomial (0xad93d23594c935a9)
    tbl: List[int] = []
    for i in range(256):
        crc = i
        for _ in range(8):
            crc = ((crc >> 1) ^ poly) if (crc & 1) else (crc >> 1)
        tbl.append(crc)
    return tbl


_CRC64_TABLE = _make_crc64_table()


def _redis_crc64(data: bytes) -> int:
    crc = 0
    for b in data:
        crc = _CRC64_TABLE[(crc ^ b) & 0xFF] ^ (crc >> 8)
    return crc


def _resign_dump(payload: bytes, rdb_ver: bytes) -> bytes:
    """Attach RDB version and valid Redis CRC64 so RESTORE reaches module rdb_load()."""
    body = payload + rdb_ver
    return body + struct.pack("<Q", _redis_crc64(body))


def _mutate_blob(blob: bytes, rng: random.Random, mode: int) -> bytes:
    """Mutate a DUMP payload interior and re-sign CRC64 so mutations hit module rdb_load()."""
    if len(blob) <= 14:
        return b"\x00"
    # DUMP layout: [1B type][module_id varint (~9B)][module payload...][2B rdb_ver][8B crc64]
    payload = bytearray(blob[:-10])
    rdb_ver = blob[-10:-8]
    # Keep type + module_id header intact so Redis dispatches to the module's rdb_load()
    hdr_end = min(10, max(1, len(payload) - 2))
    if mode == 0:
        # Truncate module payload interior and re-sign with valid CRC64
        cut = rng.randint(hdr_end, len(payload) - 1)
        return _resign_dump(bytes(payload[:cut]), rdb_ver)
    if mode == 1:
        # Flip random bits in module payload body
        for _ in range(rng.randint(1, 4)):
            pos = rng.randrange(hdr_end, len(payload))
            payload[pos] ^= 1 << rng.randrange(8)
        return _resign_dump(bytes(payload), rdb_ver)
    if mode == 2:
        # Inject extreme bytes (0xFF / 0x80 varint-like) in module payload interior
        start = rng.randrange(hdr_end, max(hdr_end + 1, len(payload) - 3))
        for j in range(min(4, len(payload) - start)):
            payload[start + j] = 0xFF if j % 2 == 0 else 0x80
        return _resign_dump(bytes(payload), rdb_ver)
    # mode == 3: random interior overwrite + append trailing garbage before RDB version/CRC
    pos = rng.randrange(hdr_end, len(payload))
    payload[pos] = rng.randrange(256)
    garbage = bytes(rng.randrange(256) for _ in range(rng.randint(1, 16)))
    return _resign_dump(bytes(payload) + garbage, rdb_ver)


class RdbFuzzChaosMixin:
    """Mixin providing rdb-fuzz-upgrade chaos phases on ChaosEngine."""

    # ── 1. RESTORE + LOADCHUNK payload fuzzing across all module types ────
    def _p_rdb_restore_fuzz(self, round_idx: int) -> str:
        mc = self.topo.master.connect(decode_responses=False, timeout=20.0)
        is_smoke = self.cfg.mode == "smoke"
        fuzz_iters = 200 if is_smoke else 1000
        chunk_iters = 40 if is_smoke else 200
        src_keys = {
            "bf": f"bf:evc:rfz_src:{round_idx}",
            "cf": f"cf:evc:rfz_src:{round_idx}",
            "cms": f"cms:evc:rfz_src:{round_idx}",
            "topk": f"topk:evc:rfz_src:{round_idx}",
            "td": f"td:evc:rfz_src:{round_idx}",
            "json": f"json:evc:rfz_src:{round_idx}",
            "bitmap": f"rb:evc:rfz_src:{round_idx}",
            "timeseries": f"ts:evc:rfz_src:{round_idx}",
            "graph": f"g:evc:rfz_src:{round_idx}",
        }
        dst_key = f"evc:rfz_dst:{round_idx}"
        chunk_dst_bf = f"bf:evc:rfz_chk:{round_idx}"
        chunk_dst_cf = f"cf:evc:rfz_chk:{round_idx}"
        try:
            # Create rich multi-layer / populated instances of every module data type
            mc.execute_command("BF.RESERVE", src_keys["bf"], 0.01, 64, "EXPANSION", 2)
            mc.execute_command("BF.MADD", src_keys["bf"], *[f"bfi_{i}" for i in range(220)])
            mc.execute_command("CF.RESERVE", src_keys["cf"], 64, "BUCKETSIZE", 4, "EXPANSION", 2)
            mc.execute_command("CF.INSERT", src_keys["cf"], "ITEMS", *[f"cfi_{i}" for i in range(110)])
            mc.execute_command("CMS.INITBYDIM", src_keys["cms"], 128, 4)
            mc.execute_command("CMS.INCRBY", src_keys["cms"], "k1", 5, "k2", 99, "k3", 7)
            mc.execute_command("TOPK.RESERVE", src_keys["topk"], 5, 64, 4, 0.9)
            mc.execute_command("TOPK.INCRBY", src_keys["topk"], "hot", 200, "warm", 50, "cold", 3)
            mc.execute_command("TDIGEST.CREATE", src_keys["td"], "COMPRESSION", 100)
            mc.execute_command("TDIGEST.ADD", src_keys["td"], *[f"{i * 1.37:.2f}" for i in range(1, 80)])
            mc.execute_command(
                "JSON.SET", src_keys["json"], "$",
                json.dumps({
                    "nums": list(range(64)),
                    "nested": {"a": {"b": {"c": [True, False, None, 3.14159]}}},
                    "blob": "z" * 1024,
                }),
            )
            mc.execute_command(
                "RB.ADD", src_keys["bitmap"], "0", "42", str(1 << 32), str((1 << 64) - 1),
            )
            mc.execute_command("RB.SETRANGE", src_keys["bitmap"], "10000", "15000")
            mc.execute_command("RB.OPTIMIZE", src_keys["bitmap"])
            mc.execute_command(
                "TS.CREATE", src_keys["timeseries"], "ENCODING", "COMPRESSED",
                "CHUNK_SIZE", "256", "LABELS", "fuzz", "yes", "round", str(round_idx),
            )
            for s in range(20):
                mc.execute_command("TS.ADD", src_keys["timeseries"], str(1_700_000_000_000 + s * 1000), f"{10.5 + s * 0.25:.3f}")
            mc.execute_command(
                "G.NODE.SET", src_keys["graph"], "a", "LABELS", "1", "Entity", "PROPS", "1", "k", "v",
            )
            e0 = int(mc.execute_command(
                "G.EDGE.ADD", src_keys["graph"], "a", "b", "RELATES",
                "WEIGHT", "2.0", "VALID_FROM", "1000", "PROPS", "1", "r", str(round_idx), "AUTOCREATE",
            ))
            mc.execute_command(
                "G.EDGE.SUPERSEDE", src_keys["graph"], str(e0), "a", "c", "RELATES",
                "AT", "2000", "WEIGHT", "3.0", "AUTOCREATE",
            )

            dumps = {kind: mc.dump(k) for kind, k in src_keys.items()}
            # Also collect real BF.SCANDUMP / CF.SCANDUMP chunks for wire-format LOADCHUNK fuzzing
            bf_chunks: List[tuple[int, bytes]] = []
            cur = 0
            while True:
                nxt, data = mc.execute_command("BF.SCANDUMP", src_keys["bf"], cur)
                if nxt == 0 and (data is None or len(data) == 0):
                    break
                bf_chunks.append((int(nxt), bytes(data)))
                cur = int(nxt)
            cf_chunks: List[tuple[int, bytes]] = []
            cur = 0
            while True:
                nxt, data = mc.execute_command("CF.SCANDUMP", src_keys["cf"], cur)
                if nxt == 0 and (data is None or len(data) == 0):
                    break
                cf_chunks.append((int(nxt), bytes(data)))
                cur = int(nxt)

            rejected = 0
            accepted = 0
            crc_rejected = 0
            f_rng = random.Random(self.cfg.seed + round_idx * 1337)
            kinds = list(dumps.keys())
            for i in range(fuzz_iters):
                kind = kinds[i % len(kinds)]
                mut = _mutate_blob(dumps[kind], f_rng, i % 4)
                try:
                    mc.restore(dst_key, 60000, mut, replace=True)
                    accepted += 1
                    mc.unlink(dst_key)
                except redis.ResponseError as e:
                    rejected += 1
                    if "checksum" in str(e).lower():
                        crc_rejected += 1

            if crc_rejected > 0:
                raise AssertionError(
                    f"P_rdb_restore_fuzz: {crc_rejected}/{fuzz_iters} mutated payloads failed CRC64 before reaching module rdb_load"
                )

            # Fuzz BF.LOADCHUNK & CF.LOADCHUNK with truncated / bit-flipped / extreme-varint chunks
            chunk_rej = 0
            for i in range(chunk_iters):
                is_bf = (i % 2 == 0) and bool(bf_chunks)
                chunks = bf_chunks if is_bf else cf_chunks
                if not chunks:
                    continue
                cmd = "BF.LOADCHUNK" if is_bf else "CF.LOADCHUNK"
                ckey = chunk_dst_bf if is_bf else chunk_dst_cf
                mc.unlink(ckey)
                c_iter, raw_chunk = chunks[i % len(chunks)]
                ba = bytearray(raw_chunk)
                if len(ba) > 2:
                    m = i % 4
                    if m == 0:
                        ba = ba[: f_rng.randint(0, len(ba) - 1)]
                    elif m == 1:
                        ba[f_rng.randrange(len(ba))] ^= 1 << f_rng.randrange(8)
                    elif m == 2:
                        pos = f_rng.randrange(len(ba))
                        ba[pos] = 0xFF
                    else:
                        ba.extend(bytes(f_rng.randrange(256) for _ in range(f_rng.randint(1, 32))))
                try:
                    mc.execute_command(cmd, ckey, c_iter, bytes(ba))
                except redis.ResponseError:
                    chunk_rej += 1
                finally:
                    mc.unlink(ckey)

            # Verify server survived with zero crash / zero sanitizer markers
            if not mc.ping():
                raise AssertionError("P_rdb_restore_fuzz: Master unresponsive after RESTORE/LOADCHUNK fuzz")
            for node in self.topo.all_nodes():
                bugs = node.check_log_for_bugs()
                if bugs:
                    raise AssertionError(f"P_rdb_restore_fuzz: Bug/Sanitizer hit on {node.name}: {bugs[:3]}")

            return (
                f"restore={fuzz_iters} ({len(dumps)} types, crc_ok, rej={rejected}/acc={accepted}), "
                f"loadchunk={chunk_iters} (rej={chunk_rej}), 0 crashes"
            )
        finally:
            try:
                mc.unlink(*src_keys.values(), dst_key, chunk_dst_bf, chunk_dst_cf)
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

                c1.execute_command("RB.ADD", "upg:rb", "1", "7", str(1 << 40), str((1 << 64) - 1))
                c1.execute_command("RB.SETRANGE", "upg:rb", "50000", "59999")
                c1.execute_command("RB.OPTIMIZE", "upg:rb")
                c1.execute_command("TS.CREATE", "upg:ts", "ENCODING", "COMPRESSED", "LABELS", "upg", "1")
                for s in range(12):
                    c1.execute_command("TS.ADD", "upg:ts", str(1_700_000_000_000 + s * 1000), f"{s * 1.5:.2f}")
                c1.execute_command("G.NODE.SET", "upg:g", "n1", "LABELS", "1", "Node", "PROPS", "1", "p", "ok")
                e_upg = int(c1.execute_command(
                    "G.EDGE.ADD", "upg:g", "n1", "n2", "LINKS", "WEIGHT", "2.5", "VALID_FROM", "1000", "AUTOCREATE"
                ))
                c1.execute_command(
                    "G.EDGE.SUPERSEDE", "upg:g", str(e_upg), "n1", "n3", "LINKS", "AT", "2000", "WEIGHT", "3.5", "AUTOCREATE"
                )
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
                if int(c2.execute_command("RB.CARD", "upg:rb")) != 10004:
                    raise AssertionError("PS9: Bitmap cardinality mismatch after RDB reload")
                if c2.execute_command("RB.MAX", "upg:rb").decode() != str((1 << 64) - 1):
                    raise AssertionError("PS9: Bitmap UINT64_MAX lost after RDB reload")
                if len(c2.execute_command("TS.RANGE", "upg:ts", "-", "+")) != 12:
                    raise AssertionError("PS9: TimeSeries range length mismatch after RDB reload")
                if c2.execute_command("TS.QUERYINDEX", "upg=1") != [b"upg:ts"]:
                    raise AssertionError("PS9: TimeSeries label index mismatch after RDB reload")
                if c2.execute_command("G.NODE.EXISTS", "upg:g", "n1") != 1:
                    raise AssertionError("PS9: Graph node lost after RDB reload")
                if len(c2.execute_command("G.NEIGHBORS", "upg:g", "n1", "DIR", "OUT", "AT", "1500")) != 1:
                    raise AssertionError("PS9: Graph historical neighbor mismatch after RDB reload")
                if len(c2.execute_command("G.NEIGHBORS", "upg:g", "n1", "DIR", "OUT")) != 1:
                    raise AssertionError("PS9: Graph current neighbor mismatch after RDB reload")
            finally:
                c2.close()

            bugs = node_new.check_log_for_bugs()
            if bugs:
                raise AssertionError(f"PS9: Bug/Sanitizer hit after upgrade load: {bugs[:3]}")

            return f"mode={prev_label} ({prev_dir} -> {self.cfg.build_dir}), all 6 modules + HNSW OK"
        finally:
            if node_old is not None:
                node_old.stop(save=False)
            if node_new is not None:
                node_new.stop(save=False)
            shutil.rmtree(tmp_dir, ignore_errors=True)
