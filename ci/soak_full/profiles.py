"""Targeted soak profiles orthogonal to scale/duration modes (--mode).

A ProfileSpec customizes topology, workload weights, chaos phases, Redis config
overrides, and verification thresholds without duplicating orchestrator logic.
"""

from __future__ import annotations

import dataclasses
from typing import Dict, List

from .config import ALL_CHAOS_PHASES, SoakConfig

DEFAULT_WORKLOAD_WEIGHTS: Dict[str, float] = {
    "json": 0.28,
    "search": 0.34,
    "bloom": 0.26,
    "noise": 0.12,
}


@dataclasses.dataclass(frozen=True)
class ProfileSpec:
    name: str
    description: str
    topology_kind: str = "master_replica"
    default_phases: List[str] = dataclasses.field(default_factory=lambda: list(ALL_CHAOS_PHASES))
    workload_weights: Dict[str, float] = dataclasses.field(
        default_factory=lambda: dict(DEFAULT_WORKLOAD_WEIGHTS)
    )
    extra_redis_conf: List[str] = dataclasses.field(default_factory=list)
    min_recall_threshold: float = 0.65


PROFILE_REGISTRY: Dict[str, ProfileSpec] = {
    "default": ProfileSpec(
        name="default",
        description="Full-stack mixed soak (master+replica, all 3 modules, P2..P8 chaos).",
        topology_kind="master_replica",
        default_phases=list(ALL_CHAOS_PHASES),
        workload_weights=dict(DEFAULT_WORKLOAD_WEIGHTS),
    ),
    "crash-recovery": ProfileSpec(
        name="crash-recovery",
        description=(
            "SIGKILL (kill -9) crash-recovery soak: master kill + AOF replay (PS6), "
            "master kill + replica promotion + old-master rejoin (FO3), and truncated AOF "
            "tolerance (PS7), verified against WAIT-acked durability barriers."
        ),
        topology_kind="master_replica",
        default_phases=[
            "P_crash_ps6",
            "P_crash_fo3",
            "P_crash_ps7",
            "P4_persist",
        ],
        workload_weights={
            "json": 0.30,
            "search": 0.35,
            "bloom": 0.25,
            "noise": 0.10,
        },
        extra_redis_conf=[
            "aof-load-truncated yes",
            "appendfsync everysec",
        ],
    ),
    "cluster-failover": ProfileSpec(
        name="cluster-failover",
        description=(
            "3-Primary x 3-Replica Redis 7 Cluster soak: concurrent reads/writes + "
            "expiration + eviction combined with live slot MIGRATE, single-shard "
            "kill-9 failover, brief shard outage (CLUSTERDOWN recovery), and distributed "
            "FT.SEARCH / FT.AGGREGATE / FT.HYBRID / cross-node FT.CURSOR."
        ),
        topology_kind="cluster_3x2",
        default_phases=[
            "P_cluster_migrate",
            "P_cluster_failover",
            "P_cluster_outage",
            "P_cluster_expire_evict",
        ],
        workload_weights={
            "json": 0.25,
            "search": 0.45,
            "bloom": 0.20,
            "noise": 0.10,
        },
        extra_redis_conf=[
            "aof-load-truncated yes",
        ],
    ),
}


def available_profiles() -> List[str]:
    return sorted(PROFILE_REGISTRY.keys())


def apply_profile(cfg: SoakConfig, profile_name: str, phases_overridden: bool = False) -> SoakConfig:
    """Apply a registered ProfileSpec onto SoakConfig in place."""
    spec = PROFILE_REGISTRY.get(profile_name)
    if spec is None:
        raise ValueError(
            f"Unknown soak profile '{profile_name}'. Available: {', '.join(available_profiles())}"
        )
    cfg.profile = spec.name
    cfg.topology_kind = spec.topology_kind
    cfg.workload_weights = dict(spec.workload_weights)
    cfg.extra_redis_conf = list(spec.extra_redis_conf)
    cfg.min_recall_threshold = spec.min_recall_threshold
    if not phases_overridden:
        cfg.phases = list(spec.default_phases)
    return cfg
