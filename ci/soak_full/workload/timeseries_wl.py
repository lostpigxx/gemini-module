"""gemini-timeseries (TS.*) mixed Gorilla/uncompressed, rules, and label-index workload for full-stack soak."""

from __future__ import annotations

import random
import time
from typing import Optional

import redis

from ..config import SoakConfig
from ..shadow.model import OpJournal, ShadowModel

METRICS = ("cpu", "mem", "lat", "io")
ENVS = ("prod", "stage")
HOSTS = ("h0", "h1", "h2", "h3", "h4", "h5", "h6", "h7")
AGGS = ("avg", "sum", "min", "max", "count", "std.p", "twa")


def _ts_key(idx: int) -> str:
    # Hash-tag by group so multi-key TS.MADD / TS.CREATERULE work cleanly in Redis Cluster.
    grp = idx % 4
    return f"ts:{{{grp}}}:{idx}"


def _agg_key(grp: int) -> str:
    return f"ts:{{{grp}}}:agg:{grp}"


def _peer_key(idx: int, n: int, rng: random.Random) -> str:
    grp = idx % 4
    candidates = [k for k in range(grp, n, 4)]
    if not candidates:
        return _ts_key(idx)
    return _ts_key(rng.choice(candidates))


def bootstrap_timeseries(
    r: redis.Redis,
    cfg: SoakConfig,
    shadow: ShadowModel,
    rng: random.Random,
) -> None:
    n = max(8, cfg.budget.timeseries_keys)
    now_ms = int(time.time() * 1000)

    # Create 4 compaction destination series (1 per hash-tag group)
    for grp in range(4):
        akey = _agg_key(grp)
        r.execute_command(
            "TS.CREATE", akey,
            "RETENTION", 60_000,
            "DUPLICATE_POLICY", "LAST",
            "LABELS", "role", "compaction", "grp", str(grp), "env", "prod",
        )
        shadow.put(akey, "timeseries", "gold", 1)

    for i in range(n):
        key = _ts_key(i)
        grp = i % 4
        enc = "UNCOMPRESSED" if (i % 4 == 3) else "COMPRESSED"
        chunk_sz = 256 if (i % 3 == 0) else 512
        # Bound gold keys with 30s retention so I10 leak regression measures true leaks, not unbounded growth.
        key_class = "gold" if (i % 5 == 0) else ("vol" if (i % 5 == 1) else "evc")
        retention = 30_000 if (key_class == "gold" or i % 2 == 0) else 0
        dup = ("LAST", "MAX", "SUM")[i % 3]
        metric = METRICS[i % len(METRICS)]
        env = ENVS[i % len(ENVS)]
        host = HOSTS[i % len(HOSTS)]

        r.execute_command(
            "TS.CREATE", key,
            "RETENTION", retention,
            "ENCODING", enc,
            "CHUNK_SIZE", chunk_sz,
            "DUPLICATE_POLICY", dup,
            "LABELS", "metric", metric, "env", env, "host", host, "grp", str(grp),
        )

        # Wire 1 compaction rule per hash-tag group from key i == grp -> agg_key(grp)
        if i < 4:
            r.execute_command("TS.CREATERULE", key, _agg_key(grp), "AGGREGATION", "avg", 5000)

        # Seed initial samples so chunks and summaries are populated from the start
        base_ts = now_ms - 16_000
        for s in range(16):
            val = round(10.0 + (i % 20) + rng.uniform(-2.0, 2.0), 3)
            r.execute_command("TS.ADD", key, base_ts + s * 1000, val, "ON_DUPLICATE", "LAST")

        ttl_dl = 0.0
        if key_class == "vol":
            ttl = rng.randint(60, 600)
            r.expire(key, ttl)
            ttl_dl = time.time() + ttl
        shadow.put(key, "timeseries", key_class, 1, ttl_deadline=ttl_dl)


def step_timeseries(
    r: redis.Redis,
    cfg: SoakConfig,
    shadow: ShadowModel,
    journal: OpJournal,
    rng: random.Random,
    worker_id: int,
    num_workers: int,
    read_conn: Optional[redis.Redis] = None,
) -> str:
    n = max(8, cfg.budget.timeseries_keys)
    stride = max(1, n // max(1, num_workers))
    idx = (worker_id + rng.randrange(stride) * max(1, num_workers)) % n
    key = _ts_key(idx)
    grp = idx % 4
    op = rng.random()

    if op < 0.30:
        # TS.ADD with '*' (tests deterministic replication + Gorilla append + compaction + retention)
        val = round(20.0 + rng.uniform(-15.0, 80.0), 3)
        metric = METRICS[idx % len(METRICS)]
        env = ENVS[idx % len(ENVS)]
        host = HOSTS[idx % len(HOSTS)]
        r.execute_command(
            "TS.ADD", key, "*", val,
            "RETENTION", 30_000,
            "ON_DUPLICATE", "LAST",
            "LABELS", "metric", metric, "env", env, "host", host, "grp", str(grp),
        )
        if (idx % 5) != 1:
            shadow.put(key, "timeseries", "gold" if (idx % 5 == 0) else "evc", 1)
        elif shadow.get(key) is None:
            ttl = rng.randint(60, 300)
            r.expire(key, ttl)
            shadow.put(key, "timeseries", "vol", 1, ttl_deadline=time.time() + ttl)
        journal.record(f"w{worker_id}", "TS.ADD", key, str(val))
        return "ts.add"

    if op < 0.44:
        # Multi-key TS.MADD within the same hash-tag group
        peer = _peer_key(idx, n, rng)
        v1 = round(rng.uniform(0.0, 100.0), 2)
        v2 = round(rng.uniform(0.0, 100.0), 2)
        r.execute_command("TS.MADD", key, "*", v1, peer, "*", v2)
        return "ts.madd"

    if op < 0.54:
        # TS.INCRBY / TS.DECRBY on worker-local counter series
        ckey = f"ts:{{{grp}}}:cnt:{worker_id}"
        cmd = "TS.INCRBY" if rng.random() < 0.7 else "TS.DECRBY"
        r.execute_command(cmd, ckey, round(rng.uniform(0.5, 5.0), 2), "RETENTION", 30_000)
        shadow.put(ckey, "timeseries", "evc", 1)
        return "ts.incrby"

    if op < 0.70:
        # TS.RANGE / TS.REVRANGE with aggregation or count limit
        now_ms = int(time.time() * 1000)
        from_ts = now_ms - 60_000
        if rng.random() < 0.6:
            agg = rng.choice(AGGS)
            r.execute_command("TS.RANGE", key, from_ts, "+", "AGGREGATION", agg, 5000, "COUNT", 16)
            return "ts.range_agg"
        r.execute_command("TS.REVRANGE", key, "-", "+", "COUNT", 12)
        return "ts.revrange"

    if op < 0.82:
        # Label-index queries (route to single-node read_conn in cluster mode)
        idx_conn = read_conn if read_conn is not None else r
        metric = rng.choice(METRICS)
        env = rng.choice(ENVS)
        sub = rng.random()
        if sub < 0.35:
            idx_conn.execute_command("TS.QUERYINDEX", f"metric={metric}", f"env={env}")
            return "ts.queryindex"
        if sub < 0.65:
            idx_conn.execute_command("TS.MGET", "WITHLABELS", "FILTER", f"metric={metric}", f"env={env}")
            return "ts.mget"
        now_ms = int(time.time() * 1000)
        idx_conn.execute_command(
            "TS.MRANGE", now_ms - 30_000, "+", "COUNT", 8,
            "AGGREGATION", "avg", 5000,
            "FILTER", f"metric={metric}",
            "GROUPBY", "host", "REDUCE", "avg",
        )
        return "ts.mrange"

    if op < 0.90:
        # TS.GET (including LATEST on compaction dest) or TS.INFO
        if rng.random() < 0.5:
            target = _agg_key(grp) if rng.random() < 0.4 else key
            r.execute_command("TS.GET", target, "LATEST")
            return "ts.get"
        r.execute_command("TS.INFO", key)
        return "ts.info"

    if op < 0.95:
        # TS.ALTER updating labels (exercises live LabelIndex upsert)
        metric = METRICS[idx % len(METRICS)]
        env = rng.choice(ENVS)
        host = HOSTS[idx % len(HOSTS)]
        r.execute_command(
            "TS.ALTER", key,
            "LABELS", "metric", metric, "env", env, "host", host, "grp", str(grp),
        )
        return "ts.alter"

    # TS.DEL on a small old window
    now_ms = int(time.time() * 1000)
    r.execute_command("TS.DEL", key, now_ms - 180_000, now_ms - 170_000)
    return "ts.del"


def step_timeseries_read(r: redis.Redis, cfg: SoakConfig, rng: random.Random) -> str:
    n = max(8, cfg.budget.timeseries_keys)
    idx = rng.randrange(n)
    key = _ts_key(idx)
    choice = rng.random()
    now_ms = int(time.time() * 1000)

    if choice < 0.30:
        r.execute_command("TS.REVRANGE", key, "-", "+", "COUNT", 10)
        return "ts.revrange"
    if choice < 0.55:
        agg = rng.choice(AGGS)
        r.execute_command("TS.RANGE", key, now_ms - 60_000, "+", "AGGREGATION", agg, 5000, "COUNT", 12)
        return "ts.range_agg"
    if choice < 0.75:
        metric = rng.choice(METRICS)
        r.execute_command("TS.QUERYINDEX", f"metric={metric}")
        return "ts.queryindex"
    if choice < 0.90:
        r.execute_command("TS.GET", _agg_key(idx % 4), "LATEST")
        return "ts.get"
    r.execute_command("TS.INFO", key)
    return "ts.info"
