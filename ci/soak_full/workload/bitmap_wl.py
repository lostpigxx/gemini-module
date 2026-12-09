"""gemini-bitmap (RB.*) mixed 32/64-bit + SIMD analytics workload for full-stack soak."""

from __future__ import annotations

import random
import time

import redis

from ..config import SoakConfig
from ..shadow.model import OpJournal, ShadowModel

U64_MAX = (1 << 64) - 1
HIGH64_BASE = 1 << 33


def _bitmap_key(idx: int) -> str:
    # Hash-tag by group so multi-key RB.OP / RB.OPCARD works cleanly in Redis Cluster.
    grp = idx % 4
    return f"rb:{{{grp}}}:{idx}"


def _peer_key(idx: int, n: int, rng: random.Random) -> str:
    grp = idx % 4
    # Pick another key in the exact same hash-tag group.
    candidates = [k for k in range(grp, n, 4)]
    if not candidates:
        return _bitmap_key(idx)
    return _bitmap_key(rng.choice(candidates))


def bootstrap_bitmap(
    r: redis.Redis,
    cfg: SoakConfig,
    shadow: ShadowModel,
    rng: random.Random,
) -> None:
    n = max(4, cfg.budget.bitmap_keys)
    for i in range(n):
        key = _bitmap_key(i)
        mode = i % 3
        if mode == 0:
            # Sparse 32-bit + 64-bit Array containers
            vals = [rng.randint(0, 500_000) for _ in range(16)]
            vals.extend([HIGH64_BASE + rng.randint(0, 100_000), U64_MAX - (i % 100)])
            r.execute_command("RB.ADD", key, *vals)
        elif mode == 1:
            # Run (RLE) container
            base = (i % 20) * 1000
            r.execute_command("RB.SETRANGE", key, base, base + rng.randint(500, 4000))
        else:
            # Dense-ish scattered points (Array -> Bitset transition)
            base = (i % 5) * 65536
            pts = [base + j * 3 for j in range(120)]
            r.execute_command("RB.ADD", key, *pts)

        key_class = "gold" if (i % 5 == 0) else ("vol" if (i % 5 == 1) else "evc")
        ttl_dl = 0.0
        if key_class == "vol":
            ttl = rng.randint(60, 600)
            r.expire(key, ttl)
            ttl_dl = time.time() + ttl
        shadow.put(key, "bitmap", key_class, 1, ttl_deadline=ttl_dl)


def step_bitmap(
    r: redis.Redis,
    cfg: SoakConfig,
    shadow: ShadowModel,
    journal: OpJournal,
    rng: random.Random,
    worker_id: int,
    num_workers: int,
) -> str:
    n = max(4, cfg.budget.bitmap_keys)
    stride = max(1, n // max(1, num_workers))
    idx = (worker_id + rng.randrange(stride) * max(1, num_workers)) % n
    key = _bitmap_key(idx)
    op = rng.random()

    if op < 0.28:
        # Point / batch 32-bit + 64-bit add
        vals = [rng.randint(0, 200_000) for _ in range(rng.randint(2, 8))]
        if rng.random() < 0.35:
            vals.append(HIGH64_BASE + rng.randint(0, 50_000))
        r.execute_command("RB.ADD", key, *vals)
        if (idx % 5) != 1:
            shadow.put(key, "bitmap", "gold" if (idx % 5 == 0) else "evc", 1)
        elif shadow.get(key) is None:
            ttl = rng.randint(60, 300)
            r.expire(key, ttl)
            shadow.put(key, "bitmap", "vol", 1, ttl_deadline=time.time() + ttl)
        journal.record(f"w{worker_id}", "RB.ADD", key, str(len(vals)))
        return "bitmap.add"

    if op < 0.42:
        # Range write / clear / flip
        start = rng.randint(0, 100_000)
        end = start + rng.randint(10, 2000)
        cmd = rng.choice(("RB.SETRANGE", "RB.CLEARRANGE", "RB.FLIPRANGE"))
        r.execute_command(cmd, key, start, end)
        if (idx % 5) != 1:
            shadow.put(key, "bitmap", "gold" if (idx % 5 == 0) else "evc", 1)
        elif shadow.get(key) is None:
            ttl = rng.randint(60, 300)
            r.expire(key, ttl)
            shadow.put(key, "bitmap", "vol", 1, ttl_deadline=time.time() + ttl)
        journal.record(f"w{worker_id}", cmd, key, f"{start}:{end}")
        return "bitmap.range_write"

    if op < 0.54:
        # Point remove
        vals = [rng.randint(0, 200_000) for _ in range(4)]
        r.execute_command("RB.REM", key, *vals)
        return "bitmap.rem"

    if op < 0.72:
        # Zero-materialization SIMD analytics
        peer = _peer_key(idx, n, rng)
        sub = rng.random()
        if sub < 0.45:
            alg = rng.choice(("AND", "OR", "XOR", "DIFF", "SYMDIFF"))
            r.execute_command("RB.OPCARD", alg, key, peer)
            return "bitmap.opcard"
        if sub < 0.70:
            r.execute_command("RB.JACCARD", key, peer)
            return "bitmap.jaccard"
        if sub < 0.85:
            r.execute_command("RB.INTERSECTS", key, peer)
            return "bitmap.intersects"
        r.execute_command("RB.SUBSET", key, peer)
        return "bitmap.subset"

    if op < 0.84:
        # Materialized set algebra into same-slot scratch destination
        peer = _peer_key(idx, n, rng)
        grp = idx % 4
        dest = f"rb:{{{grp}}}:tmp:{worker_id}"
        alg = rng.choice(("AND", "OR", "XOR", "DIFF"))
        r.execute_command("RB.OP", alg, dest, key, peer)
        r.expire(dest, 120)
        return "bitmap.op"

    if op < 0.94:
        # Order statistics / pagination / scan
        sub = rng.random()
        if sub < 0.35:
            r.execute_command("RB.CARD", key)
        elif sub < 0.65:
            r.execute_command("RB.RANGE", key, 0, 500_000, "LIMIT", 0, 16)
        elif sub < 0.85:
            r.execute_command("RB.SCAN", key, 0, "COUNT", 16)
        else:
            r.execute_command("RB.SELECT", key, 0)
        return "bitmap.read"

    # Admin / compaction / stats
    if rng.random() < 0.5:
        r.execute_command("RB.STAT", key)
        return "bitmap.stat"
    r.execute_command("RB.OPTIMIZE", key)
    return "bitmap.optimize"


def step_bitmap_read(r: redis.Redis, cfg: SoakConfig, rng: random.Random) -> str:
    n = max(4, cfg.budget.bitmap_keys)
    idx = rng.randrange(n)
    key = _bitmap_key(idx)
    peer = _peer_key(idx, n, rng)
    choice = rng.random()
    if choice < 0.35:
        r.execute_command("RB.OPCARD", "AND", key, peer)
        return "bitmap.opcard"
    if choice < 0.65:
        r.execute_command("RB.CARD", key)
        return "bitmap.card"
    if choice < 0.85:
        r.execute_command("RB.RANGE", key, 0, 200_000, "LIMIT", 0, 10)
        return "bitmap.range"
    r.execute_command("RB.STAT", key)
    return "bitmap.stat"
