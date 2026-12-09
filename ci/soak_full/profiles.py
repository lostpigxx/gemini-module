"""Targeted soak profiles orthogonal to scale/duration modes (--mode).

A ProfileSpec customizes topology, workload weights, chaos phases, Redis config
overrides, and verification thresholds without duplicating orchestrator logic.
"""

from __future__ import annotations

import dataclasses
from typing import Dict, List, Optional

from .config import ALL_CHAOS_PHASES, SoakConfig

DEFAULT_WORKLOAD_WEIGHTS: Dict[str, float] = {
    "json": 0.18,
    "search": 0.24,
    "bloom": 0.16,
    "bitmap": 0.10,
    "timeseries": 0.14,
    "graph": 0.12,
    "noise": 0.06,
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
    zipf_alpha: float = 0.0
    hnsw_recall_k: int = 5
    vec_dim_override: Optional[int] = None


PROFILE_REGISTRY: Dict[str, ProfileSpec] = {
    "default": ProfileSpec(
        name="default",
        description="Full-stack mixed soak (master+replica, all 6 modules, P2..P8 chaos).",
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
            "json": 0.18,
            "search": 0.24,
            "bloom": 0.16,
            "bitmap": 0.10,
            "timeseries": 0.14,
            "graph": 0.12,
            "noise": 0.06,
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
            "P_cluster_migrate_kill",
            "P_cluster_outage",
            "P_cluster_expire_evict",
        ],
        workload_weights={
            "json": 0.18,
            "search": 0.30,
            "bloom": 0.14,
            "bitmap": 0.10,
            "timeseries": 0.12,
            "graph": 0.10,
            "noise": 0.06,
        },
        extra_redis_conf=[
            "aof-load-truncated yes",
        ],
    ),
    "extreme-hnsw": ProfileSpec(
        name="extreme-hnsw",
        description=(
            "Extreme data-shape & HNSW soak: high-frequency HNSW delete/insert churn with "
            "recall@10 and memory-bloat checks, 256MB Bloom + 4MB JSON big-key latency spikes "
            "(UNLINK/eviction/RDB/AOF), 128-level deep JSON nesting & numeric boundaries, "
            "Zipf hotspot traffic + LFU retention, and high-frequency DDL (FT.CREATE initial "
            "scan under concurrent writes/deletes + FT.ALTER + FT.DROPINDEX DD)."
        ),
        topology_kind="master_replica",
        default_phases=[
            "P_extreme_hnsw_churn",
            "P_extreme_large_keys",
            "P_extreme_json_edge",
            "P_extreme_ddl_storm",
            "P_extreme_zipf_lfu",
        ],
        workload_weights={
            "json": 0.18,
            "search": 0.36,
            "bloom": 0.14,
            "bitmap": 0.08,
            "timeseries": 0.10,
            "graph": 0.08,
            "noise": 0.06,
        },
        extra_redis_conf=[
            "aof-load-truncated yes",
            "latency-monitor-threshold 20",
        ],
        min_recall_threshold=0.85,
        zipf_alpha=1.2,
        hnsw_recall_k=10,
        vec_dim_override=128,
    ),
    "asan-concurrency": ProfileSpec(
        name="asan-concurrency",
        description=(
            "ASan/UBSan/TSan concurrency & UAF soak: CLIENT KILL cancelling in-flight "
            "BlockClient / SearchExecutor queries (AD12), lazyfree bio-thread free races "
            "(UNLINK/EXPIRE/FLUSHDB ASYNC + BGSAVE), FT.DROPINDEX DD / FT.ALTER racing "
            "against live async queries & cursors, and activedefrag / MEMORY PURGE "
            "concurrency across all 4 modules."
        ),
        topology_kind="master_replica",
        default_phases=[
            "P_asan_client_kill",
            "P_asan_lazyfree_race",
            "P_asan_ddl_query_race",
            "P_asan_defrag_race",
        ],
        workload_weights={
            "json": 0.18,
            "search": 0.30,
            "bloom": 0.14,
            "bitmap": 0.10,
            "timeseries": 0.12,
            "graph": 0.10,
            "noise": 0.06,
        },
        extra_redis_conf=[
            "aof-load-truncated yes",
            "lazyfree-lazy-eviction yes",
            "lazyfree-lazy-expire yes",
            "lazyfree-lazy-server-del yes",
            "lazyfree-lazy-user-del yes",
            "lazyfree-lazy-user-flush yes",
        ],
    ),
    "tx-script-edge": ProfileSpec(
        name="tx-script-edge",
        description=(
            "Cross-DB, transaction, Lua/FUNCTION replication & module-ops soak: "
            "DB 1 FLUSHDB ASYNC isolation, MOVE/RENAME/RESTORE ABSTTL across prefixes, "
            "MULTI/EXEC 3-module atomic ops + E8 PEXPIRE 1 + WATCH conflict abort, "
            "Lua EVAL & Redis 7 FUNCTION (FCALL) effects replication, MODULE UNLOAD "
            "rejection safety, and COMMAND INFO flags audit (§11 Q6)."
        ),
        topology_kind="master_replica",
        default_phases=[
            "P_tx_cross_db",
            "P_tx_multi_watch",
            "P_tx_lua_function",
            "P_tx_module_ops",
        ],
        workload_weights={
            "json": 0.18,
            "search": 0.24,
            "bloom": 0.16,
            "bitmap": 0.10,
            "timeseries": 0.14,
            "graph": 0.12,
            "noise": 0.06,
        },
        extra_redis_conf=["aof-load-truncated yes"],
    ),
    "quantized-search": ProfileSpec(
        name="quantized-search",
        description=(
            "Quantized vector & advanced search feature soak: SQ8 and 1-bit BQ + "
            "two-stage RERANK SQ8 + OVERSAMPLE + BGSAVE/replica consistency, Adaptive "
            "Filtered HNSW (low/med/high selectivity) + VECTOR_RANGE, GEOSHAPE "
            "(FLAT/SPHERICAL WITHIN) + CJK custom DICT + ismissing() + FILTER expr index, "
            "and FT.HYBRID (RRF & LINEAR) + multi-reducer FT.AGGREGATE under live churn."
        ),
        topology_kind="master_replica",
        default_phases=[
            "P_qsearch_quant_hnsw",
            "P_qsearch_filtered_range",
            "P_qsearch_geo_cjk_filter",
            "P_qsearch_hybrid_churn",
        ],
        workload_weights={
            "json": 0.14,
            "search": 0.42,
            "bloom": 0.12,
            "bitmap": 0.08,
            "timeseries": 0.10,
            "graph": 0.08,
            "noise": 0.06,
        },
        extra_redis_conf=["aof-load-truncated yes"],
    ),
    "rdb-fuzz-upgrade": ProfileSpec(
        name="rdb-fuzz-upgrade",
        description=(
            "RDB malformed/truncated fuzz soak & cross-version upgrade (PS9): "
            "mutated/truncated RESTORE fuzzing across all module data types, "
            "truncated live dump.rdb cold-start fuzzing (verifying zero SIGSEGV/ASan), "
            "and cross-version (--prev-build-dir) RDB reload integrity across all 4 modules."
        ),
        topology_kind="master_replica",
        default_phases=[
            "P_rdb_restore_fuzz",
            "P_rdb_file_fuzz",
            "P_rdb_upgrade_ps9",
        ],
        workload_weights={
            "json": 0.18,
            "search": 0.24,
            "bloom": 0.16,
            "bitmap": 0.10,
            "timeseries": 0.14,
            "graph": 0.12,
            "noise": 0.06,
        },
        extra_redis_conf=["aof-load-truncated yes"],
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
    cfg.zipf_alpha = spec.zipf_alpha
    cfg.hnsw_recall_k = spec.hnsw_recall_k
    if spec.vec_dim_override is not None:
        cfg.budget.vec_dim = 32 if cfg.mode == "smoke" else spec.vec_dim_override
    if not phases_overridden:
        cfg.phases = list(spec.default_phases)
    return cfg
