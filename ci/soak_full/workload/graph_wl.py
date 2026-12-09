"""gemini-graph (G.*) bi-temporal property graph & PPR workload for full-stack soak."""

from __future__ import annotations

import random
import time

import redis

from ..config import SoakConfig
from ..shadow.model import OpJournal, ShadowModel

LABELS = ("Entity", "Doc", "Topic", "Agent")
EDGE_TYPES = ("RELATES", "MENTIONS", "DEPENDS", "CITES")
MAX_NODES_PER_KEY = 20


def _graph_key(idx: int) -> str:
    # Hash-tag by group so COPY / multi-key ops work cleanly in Redis Cluster.
    grp = idx % 4
    return f"g:{{{grp}}}:{idx}"


def _node_id(idx: int) -> str:
    return f"n{idx % MAX_NODES_PER_KEY}"


def bootstrap_graph(
    r: redis.Redis,
    cfg: SoakConfig,
    shadow: ShadowModel,
    rng: random.Random,
) -> None:
    n = max(8, cfg.budget.graph_keys)
    base_ts = 1_700_000_000_000

    for i in range(n):
        key = _graph_key(i)
        key_class = "gold" if (i % 5 == 0) else ("vol" if (i % 5 == 1) else "evc")

        # Seed 10 nodes and 14 bi-temporal edges per graph key
        for u in range(10):
            r.execute_command(
                "G.NODE.SET", key, f"n{u}",
                "LABELS", "1", LABELS[(i + u) % len(LABELS)],
                "PROPS", "2", "score", f"{(u + 1) * 0.1:.2f}", "grp", str(i % 4),
            )
        for e in range(14):
            u = f"n{e % 10}"
            v = f"n{(e * 3 + 1) % 10}"
            if u == v:
                v = f"n{(e + 1) % 10}"
            vf = base_ts + e * 1000
            r.execute_command(
                "G.EDGE.ADD", key, u, v, EDGE_TYPES[e % len(EDGE_TYPES)],
                "WEIGHT", f"{1.0 + (e % 5) * 0.5:.2f}",
                "VALID_FROM", str(vf),
                "PROPS", "1", "seq", str(e),
            )

        ttl_dl = 0.0
        if key_class == "vol":
            ttl = rng.randint(60, 600)
            r.expire(key, ttl)
            ttl_dl = time.time() + ttl
        shadow.put(key, "graph", key_class, 1, ttl_deadline=ttl_dl)


def step_graph(
    r: redis.Redis,
    cfg: SoakConfig,
    shadow: ShadowModel,
    journal: OpJournal,
    rng: random.Random,
    worker_id: int,
    num_workers: int,
) -> str:
    n = max(8, cfg.budget.graph_keys)
    idx = (worker_id + rng.randrange(max(1, n // max(1, num_workers))) * num_workers) % n
    key = _graph_key(idx)
    u = _node_id(rng.randrange(MAX_NODES_PER_KEY))
    v = _node_id(rng.randrange(MAX_NODES_PER_KEY))
    if u == v:
        v = _node_id((int(u[1:]) + 1) % MAX_NODES_PER_KEY)
    ts_cur = int(time.time() * 1000)

    op = rng.random()
    if op < 0.24:
        # G.NODE.SET (bounded node set n0..n19)
        r.execute_command(
            "G.NODE.SET", key, u,
            "LABELS", "1", rng.choice(LABELS),
            "PROPS", "2", "score", f"{rng.uniform(0.1, 10.0):.2f}", "ts", str(ts_cur),
        )
        journal.record(f"w{worker_id}", "G.NODE.SET", key)
        if idx % 5 != 1:
            shadow.put(key, "graph", "gold" if (idx % 5 == 0) else "evc", 1)
        else:
            ttl = rng.randint(60, 600)
            r.expire(key, ttl)
            shadow.put(key, "graph", "vol", 1, ttl_deadline=time.time() + ttl)
        return "graph.node_set"

    if op < 0.44:
        # G.EDGE.ADD with bi-temporal interval (keep edge count bounded via periodic cleanup)
        r.execute_command(
            "G.EDGE.ADD", key, u, v, rng.choice(EDGE_TYPES),
            "WEIGHT", f"{rng.uniform(0.5, 5.0):.2f}",
            "VALID_FROM", str(ts_cur),
            "PROPS", "1", "w", str(worker_id),
            "AUTOCREATE",
        )
        journal.record(f"w{worker_id}", "G.EDGE.ADD", key)
        if idx % 5 != 1:
            shadow.put(key, "graph", "gold" if (idx % 5 == 0) else "evc", 1)
        return "graph.edge_add"

    if op < 0.54:
        # G.EDGE.SUPERSEDE or G.EDGE.EXPIRE on an existing edge from G.NEIGHBORS
        nb = r.execute_command("G.NEIGHBORS", key, u, "DIR", "OUT", "LIMIT", "4")
        eid = _extract_first_edge_id(nb)
        if eid is not None:
            if rng.random() < 0.5:
                r.execute_command(
                    "G.EDGE.SUPERSEDE", key, str(eid), u, v, rng.choice(EDGE_TYPES),
                    "AT", str(ts_cur + 100),
                    "WEIGHT", f"{rng.uniform(0.5, 5.0):.2f}",
                    "AUTOCREATE",
                )
                journal.record(f"w{worker_id}", "G.EDGE.SUPERSEDE", key)
                return "graph.edge_supersede"
            r.execute_command("G.EDGE.EXPIRE", key, str(eid), "AT", str(ts_cur + 100))
            journal.record(f"w{worker_id}", "G.EDGE.EXPIRE", key)
            return "graph.edge_expire"
        return "graph.neighbors"

    if op < 0.62:
        # Bounded node churn on non-gold keys (keeps memory flat under long soaks)
        if idx % 5 != 0:
            victim = _node_id(rng.randrange(10, MAX_NODES_PER_KEY))
            r.execute_command("G.NODE.DEL", key, victim)
            journal.record(f"w{worker_id}", "G.NODE.DEL", key)
            return "graph.node_del"
        r.execute_command("G.INFO", key)
        return "graph.info"

    if op < 0.74:
        r.execute_command("G.NEIGHBORS", key, u, "DIR", "BOTH", "LIMIT", "16")
        return "graph.neighbors"

    if op < 0.84:
        r.execute_command(
            "G.SUBGRAPH", key, "SEEDS", "1", u,
            "DEPTH", "2", "DIR", "BOTH", "MAX_NODES", "20",
        )
        return "graph.subgraph"

    if op < 0.92:
        r.execute_command("G.SHORTESTPATH", key, u, v, "WEIGHTED", "MAX_DEPTH", "6")
        return "graph.shortestpath"

    if op < 0.97:
        r.execute_command(
            "G.PPR", key, "SEEDS", "1", u, "1.0", "WEIGHTED_SEEDS",
            "ITER", "10", "TOPK", "5",
        )
        return "graph.ppr"

    # COPY to same hash-tag slot (evictable scratch key)
    grp = idx % 4
    ckey = f"g:{{{grp}}}:copy:{worker_id}"
    r.execute_command("COPY", key, ckey, "REPLACE")
    shadow.put(ckey, "graph", "evc", 1)
    journal.record(f"w{worker_id}", "COPY", ckey)
    return "graph.copy"


def step_graph_read(
    r: redis.Redis,
    cfg: SoakConfig,
    rng: random.Random,
) -> str:
    """Read-only Graph query against a replica node."""
    n = max(8, cfg.budget.graph_keys)
    key = _graph_key(rng.randrange(n))
    u = _node_id(rng.randrange(10))
    v = _node_id((int(u[1:]) + 3) % 10)
    pick = rng.random()
    if pick < 0.25:
        r.execute_command("G.NODE.GET", key, u)
        return "graph.node_get"
    if pick < 0.50:
        r.execute_command("G.NEIGHBORS", key, u, "DIR", "BOTH", "LIMIT", "16")
        return "graph.neighbors"
    if pick < 0.70:
        r.execute_command("G.SUBGRAPH", key, "SEEDS", "1", u, "DEPTH", "2", "MAX_NODES", "20")
        return "graph.subgraph"
    if pick < 0.85:
        r.execute_command("G.SHORTESTPATH", key, u, v, "WEIGHTED", "MAX_DEPTH", "6")
        return "graph.shortestpath"
    r.execute_command("G.PPR", key, "SEEDS", "1", u, "1.0", "WEIGHTED_SEEDS", "ITER", "10", "TOPK", "5")
    return "graph.ppr"


def _extract_first_edge_id(nb_resp) -> int | None:
    """Extract first integer edge_id from G.NEIGHBORS reply (RESP2 list or RESP3 map)."""
    if not isinstance(nb_resp, list) or not nb_resp:
        return None
    first = nb_resp[0]
    if isinstance(first, dict):
        for k in (b"edge_id", "edge_id"):
            if k in first:
                try:
                    return int(first[k])
                except (TypeError, ValueError):
                    return None
    elif isinstance(first, list):
        for i in range(0, len(first) - 1, 2):
            if first[i] in (b"edge_id", "edge_id"):
                try:
                    return int(first[i + 1])
                except (TypeError, ValueError):
                    return None
    return None
