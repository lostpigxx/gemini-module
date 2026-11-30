"""Lightweight Zipfian / power-law key index selector respecting worker partitioning."""

from __future__ import annotations

import random


def zipf_rank(rng: random.Random, n: int, alpha: float) -> int:
    """Sample a 0-based rank in [0, n-1] with approximate Zipf(alpha) skew.

    Uses inverse-CDF sampling on the continuous Pareto approximation
    P(X >= x) = (1 + x)^(-alpha) bounded to [0, n-1], which is O(1) with
    zero precomputation tables and concentrates ~70-85% of traffic on the
    hottest keys when alpha ~= 1.2.
    """
    if n <= 1:
        return 0
    if alpha <= 0.0:
        return rng.randrange(n)
    # Bounded Pareto / Zipf inverse CDF: u in [0, 1) -> rank in [0, n-1]
    u = rng.random()
    inv_exp = -1.0 / alpha
    max_tail = float(n) ** (-alpha)
    # Map u linearly onto [max_tail, 1.0] so x stays strictly in [0, n-1]
    t = max_tail + u * (1.0 - max_tail)
    rank = int((t ** inv_exp) - 1.0)
    if rank < 0:
        return 0
    if rank >= n:
        return n - 1
    return rank


def pick_worker_index(
    rng: random.Random,
    total: int,
    worker_id: int,
    num_workers: int,
    zipf_alpha: float = 0.0,
) -> int:
    """Pick a key index in worker_id's disjoint partition, optionally Zipf-skewed."""
    if total <= 0:
        return 0
    nw = max(1, num_workers)
    slots = max(1, total // nw)
    slot = zipf_rank(rng, slots, zipf_alpha) if zipf_alpha > 0.0 else rng.randrange(slots)
    return (worker_id + slot * nw) % total
