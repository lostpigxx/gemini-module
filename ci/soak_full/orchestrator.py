#!/usr/bin/env python3
"""Orchestrator for the Gemini Full-Stack Soak Test (nine modules).

Standalone entry point — intentionally NOT invoked by ci/run_tests.sh.
Use ci/run_full_soak.sh or `python3 -m ci.soak_full.orchestrator --mode <smoke|mini|full|marathon>`.
"""

from __future__ import annotations

import argparse
import datetime
import json
import os
import random
import subprocess
import sys
import time
import traceback
from typing import List, Optional, Tuple

from ..valkey_runtime import require_runtime
from .chaos.engine import ChaosEngine
from .cluster_topology import ClusterTopology
from .config import ALL_CHAOS_PHASES, SoakConfig, preset_config, validate_config
from .monitor.sampler import TelemetrySampler
from .profiles import apply_profile, available_profiles
from .report.render import render_report
from .shadow.model import OpJournal, ShadowModel
from .topology import BaseTopology, MasterReplicaTopology
from .verify.checkpoint import CheckpointResult, CheckpointVerifier
from .workload.bloom_wl import bootstrap_bloom
from .workload.json_wl import bootstrap_json
from .workload.bitmap_wl import bootstrap_bitmap
from .workload.timeseries_wl import bootstrap_timeseries
from .workload.graph_wl import bootstrap_graph
from .workload.noise_wl import bootstrap_noise
from .workload.state_wl import bootstrap_state
from .workload.runner import LatencyTracker, WorkerPool
from .workload.search_wl import bootstrap_search


def parse_args(argv: Optional[List[str]] = None) -> SoakConfig:
    p = argparse.ArgumentParser(description="Gemini Full-Stack Soak Test")
    p.add_argument(
        "--mode",
        choices=["smoke", "stress", "mini", "4g1h", "full", "marathon"],
        default="full",
        help="Preset scale & duration (default: full = 4GB / 24h)",
    )
    p.add_argument(
        "--profile",
        choices=available_profiles(),
        default="default",
        help=f"Targeted soak profile orthogonal to --mode (default: default; available: {', '.join(available_profiles())})",
    )
    p.add_argument("--seed", type=int, default=None)
    p.add_argument("--duration", type=int, default=None, help="Override total duration (seconds)")
    p.add_argument("--steady-sec", type=int, default=None, help="Override steady-state duration per round (seconds)")
    p.add_argument("--phase-sec", type=int, default=None, help="Override chaos phase duration (seconds)")
    p.add_argument("--maxmemory-mb", type=int, default=None, help="Override per-node maxmemory (MB)")
    p.add_argument("--workers", type=int, default=None, help="Master worker threads")
    p.add_argument("--replica-readers", type=int, default=None, help="Replica read worker threads")
    p.add_argument(
        "--phases",
        type=str,
        default=None,
        help=f"Comma-separated chaos phases (default: {','.join(ALL_CHAOS_PHASES)})",
    )
    p.add_argument("--build-dir", type=str, default="build", help="Directory containing gemini_*.so")
    p.add_argument(
        "--sanitizer",
        choices=["auto", "none", "asan", "tsan"],
        default="auto",
        help="Sanitizer runtime preload & env options (default: auto-detect from .so linkage)",
    )
    p.add_argument(
        "--redis-server",
        type=str,
        default=os.environ.get("VALKEY_SERVER_BIN")
        or os.environ.get("REDIS_SERVER_BIN")
        or os.environ.get("REDIS_SERVER")
        or "valkey-server",
    )
    p.add_argument("--report-dir", type=str, default="")
    p.add_argument("--trace-outage", action="store_true", help="Single-attempt diagnostics for cluster smoke")
    p.add_argument("--keep-on-fail", action="store_true", help="Keep workdir on failure for triage")
    args = p.parse_args(argv)

    cfg = preset_config(args.mode)
    apply_profile(cfg, args.profile, phases_overridden=args.phases is not None)
    if args.seed is not None:
        cfg.seed = args.seed
    if args.duration is not None:
        cfg.duration_sec = args.duration
    if args.steady_sec is not None:
        cfg.steady_sec = args.steady_sec
    if args.phase_sec is not None:
        cfg.phase_sec = args.phase_sec
    if args.maxmemory_mb is not None:
        cfg.maxmemory_mb = args.maxmemory_mb
        cfg.evict_drop_mb = max(32, int(args.maxmemory_mb * 0.75))
    if args.workers is not None:
        cfg.workers = args.workers
    if args.replica_readers is not None:
        cfg.replica_readers = args.replica_readers
    if args.phases is not None:
        cfg.phases = [s.strip() for s in args.phases.split(",") if s.strip()]
    cfg.build_dir = args.build_dir
    cfg.sanitizer = args.sanitizer
    cfg.redis_server = args.redis_server
    cfg.keep_on_fail = args.keep_on_fail
    if args.trace_outage:
        import redis
        from .outage_trace import REDIS_PY
        if (cfg.mode != "smoke" or cfg.profile != "cluster-failover" or "P_cluster_outage" not in cfg.phases
                or redis.__version__ != REDIS_PY):
            p.error(f"--trace-outage requires cluster-failover smoke with P_cluster_outage and redis-py=={REDIS_PY}")
        cfg.trace_outage = True

    if args.report_dir:
        cfg.report_dir = os.path.abspath(args.report_dir)
    else:
        stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
        cfg.report_dir = os.path.abspath(os.path.join("soak_reports", f"{cfg.mode}_{cfg.profile}_{stamp}"))
    return cfg


def _freeze_and_collect(
    report_dir: str,
    topo: BaseTopology,
    journal: OpJournal,
    reason: str,
) -> None:
    try:
        journal.dump(os.path.join(report_dir, "op_journal_tail.log"), last_n=10000)
    except Exception:
        pass
    try:
        snap = topo.snapshot_info()
        with open(os.path.join(report_dir, "failure_info_snapshot.json"), "w", encoding="utf-8") as f:
            json.dump({"reason": reason, "nodes": snap}, f, indent=2, default=str)
    except Exception:
        pass
    for node in topo.all_nodes():
        try:
            tail = node.read_log_tail(120)
            with open(os.path.join(report_dir, f"{node.name}_log_tail.txt"), "w", encoding="utf-8") as f:
                f.write(tail)
        except Exception:
            pass


def _dataset_bytes(memory):
    # Valkey's unsigned dataset counter can wrap near zero after RESETSTAT
    # when estimated overhead slightly exceeds allocated memory on an empty node.
    return max(0, int(memory["used_memory"]) - int(memory["used_memory_overhead"]))


def run_soak(cfg: SoakConfig) -> int:
    err = validate_config(cfg)
    if err:
        print(f"ERROR: {err}", file=sys.stderr)
        return 2

    try:
        banner = subprocess.check_output([cfg.redis_server, "--version"], text=True, timeout=10)
        require_runtime(banner.strip())
    except (OSError, subprocess.SubprocessError, ValueError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2

    os.makedirs(cfg.report_dir, exist_ok=True)
    rng = random.Random(cfg.seed)
    topo: BaseTopology = (
        ClusterTopology(cfg) if cfg.topology_kind == "cluster_3x2" else MasterReplicaTopology(cfg)
    )
    shadow = ShadowModel()
    journal = OpJournal()
    latencies = LatencyTracker()
    sampler = TelemetrySampler(cfg, topo, cfg.report_dir)

    phase_log: List[Tuple[str, float, str]] = []
    checkpoints: List[CheckpointResult] = []
    passed = True
    failure_reason: Optional[str] = None
    start_ts = time.time()
    deadline = start_ts + cfg.duration_sec

    print(
        f"[soak] starting mode={cfg.mode} profile={cfg.profile} seed={cfg.seed} "
        f"maxmemory={cfg.maxmemory_mb}MB duration={cfg.duration_sec}s "
        f"workers={cfg.workers}+{cfg.replica_readers} phases={cfg.phases} "
        f"report_dir={cfg.report_dir}",
        flush=True,
    )

    pool: Optional[WorkerPool] = None
    try:
        # ── P0: Bootstrap topology & initial dataset ───────────────────────
        t0 = time.monotonic()
        topo.start()
        sampler.start()
        if isinstance(topo, ClusterTopology):
            mc = topo.connect_cluster(decode_responses=False, timeout=30.0)
            ddl_c = topo.shards[0].primary.connect(decode_responses=False, timeout=30.0)
            try:
                bootstrap_bloom(mc, cfg, shadow, rng)
                bootstrap_json(mc, cfg, shadow, rng)
                bootstrap_search(mc, cfg, shadow, rng, ddl_conn=ddl_c)
                bootstrap_bitmap(mc, cfg, shadow, rng)
                bootstrap_timeseries(mc, cfg, shadow, rng)
                bootstrap_graph(mc, cfg, shadow, rng)
                bootstrap_state(mc, shadow)
                bootstrap_noise(mc, cfg, shadow, rng)
            finally:
                ddl_c.close()
                mc.close()
            topo.wait_converged(timeout_sec=60.0)
        else:
            mc = topo.master.connect(decode_responses=False, timeout=30.0)
            try:
                bootstrap_bloom(mc, cfg, shadow, rng)
                bootstrap_json(mc, cfg, shadow, rng)
                bootstrap_search(mc, cfg, shadow, rng)
                bootstrap_bitmap(mc, cfg, shadow, rng)
                bootstrap_timeseries(mc, cfg, shadow, rng)
                bootstrap_graph(mc, cfg, shadow, rng)
                bootstrap_state(mc, shadow)
                bootstrap_noise(mc, cfg, shadow, rng)
            finally:
                mc.close()
            topo.wait_repl_synced(timeout_sec=60.0)
        phase_log.append(("P0_bootstrap", time.monotonic() - t0, f"shadow_keys={shadow.count()}"))
        print(f"[soak] P0_bootstrap done ({time.monotonic() - t0:.1f}s, keys={shadow.count()})", flush=True)

        pool = WorkerPool(cfg, topo, shadow, journal, latencies)
        verifier = CheckpointVerifier(cfg, topo, shadow, pool, rng)
        chaos = ChaosEngine(cfg, topo, shadow, journal, pool, rng)

        # Initial baseline checkpoint
        cp0 = verifier.run_checkpoint("P0_after_bootstrap", full_scan=False)
        checkpoints.append(cp0)
        if not cp0.passed:
            raise AssertionError(f"P0 checkpoint failed: {cp0.error}")
        b0 = verifier.record_baseline(start_ts, is_warmup=True)
        print(f"[soak] P0 checkpoint PASS (master={b0:.2f} MB)", flush=True)

        pool.start()

        # ── Main loop: [P1_steady -> shuffled chaos phases] × K rounds ────
        round_idx = 0
        consecutive_leak_violations = 0
        while time.time() < deadline:
            round_idx += 1

            # P1: Steady mixed workload (I14: sync_full must not increase during non-chaos steady phase)
            t_p1 = time.monotonic()
            sync_full_before = {}
            for pnode in topo.primary_nodes():
                try:
                    c_sf = pnode.connect(decode_responses=True, timeout=5.0)
                    sync_full_before[pnode.name] = int(c_sf.info("stats").get("sync_full", 0))
                    c_sf.close()
                except Exception:
                    pass
            cycles_before = latencies.cycle_counts()
            steady_end = min(deadline, time.time() + cfg.steady_sec)
            while time.time() < steady_end:
                if pool.fatal_error is not None:
                    who, exc = pool.fatal_error
                    raise AssertionError(f"Fatal error in {who}: {exc}") from exc
                time.sleep(0.5)
            for pnode in topo.primary_nodes():
                if pnode.name in sync_full_before:
                    c_sf = pnode.connect(decode_responses=True, timeout=5.0)
                    sf_after = int(c_sf.info("stats").get("sync_full", 0))
                    c_sf.close()
                    if sf_after > sync_full_before[pnode.name]:
                        raise AssertionError(
                            f"I14: Unexpected sync_full during steady phase on {pnode.name}: "
                            f"{sync_full_before[pnode.name]} -> {sf_after}"
                        )
            elapsed = time.monotonic() - t_p1
            if elapsed >= 5:
                latencies.require_progress(cycles_before)
            progress = f"ops={latencies.total_ops()} cycles={latencies.cycle_counts()}"
            phase_log.append((f"R{round_idx}:P1_steady", elapsed, progress))
            print(f"[soak] R{round_idx}:P1_steady done ({progress})", flush=True)

            # Shuffled chaos phases
            order = list(cfg.phases)
            rng.shuffle(order)
            for ph in order:
                if time.time() >= deadline and round_idx > 1:
                    break
                if pool.fatal_error is not None:
                    who, exc = pool.fatal_error
                    raise AssertionError(f"Fatal error in {who}: {exc}") from exc

                t_ph = time.monotonic()
                print(f"[soak] R{round_idx}:{ph} starting...", flush=True)
                detail = chaos.run_phase(ph, round_idx)
                dur_ph = time.monotonic() - t_ph
                phase_log.append((f"R{round_idx}:{ph}", dur_ph, detail))
                print(f"[soak] R{round_idx}:{ph} done ({dur_ph:.1f}s): {detail}", flush=True)

                cp = verifier.run_checkpoint(f"R{round_idx}:{ph}", full_scan=False)
                checkpoints.append(cp)
                if not cp.passed:
                    raise AssertionError(f"Checkpoint R{round_idx}:{ph} failed: {cp.error}")
                print(
                    f"[soak] checkpoint R{round_idx}:{ph} PASS "
                    f"(master={cp.master_used_mb:.1f}MB, replica={cp.replica_used_mb:.1f}MB)",
                    flush=True,
                )

            # Only record round baseline after a complete round (skip partial final round)
            if time.time() < deadline:
                base_mb = verifier.record_baseline(start_ts, cleanup_ephemeral=(cfg.mode != "smoke"))
                ok_leak, slope = verifier.check_leak_regression()
                print(f"[soak] R{round_idx} baseline={base_mb:.2f}MB slope={slope:+.2f}MB/h", flush=True)
                if not ok_leak:
                    consecutive_leak_violations += 1
                    if consecutive_leak_violations >= 2:
                        raise AssertionError(
                            f"I10: Memory leak detected: slope={slope:+.2f} MB/h > {cfg.leak_slope_mb_per_hour} MB/h"
                        )
                else:
                    consecutive_leak_violations = 0

            if cfg.mode == "smoke":
                break

        # ── P9: Final full checkpoint + cleanup memory reclamation check ───
        pool.pause()
        pool.stop()
        if pool.fatal_error is not None:
            who, exc = pool.fatal_error
            raise AssertionError(f"Fatal error in {who}: {exc}") from exc

        t_p9 = time.monotonic()
        latencies.require_progress({})
        cp_final = verifier.run_checkpoint("P9_final_full", full_scan=True)
        checkpoints.append(cp_final)
        if not cp_final.passed:
            raise AssertionError(f"P9 final checkpoint failed: {cp_final.error}")

        pool = None

        # Verify FLUSHALL reclaims memory cleanly and leaves 0 docs / 0 indices
        end_mb = 0.0
        end_dataset_mb = 0.0
        raw_dataset_mb = 0.0
        for pnode in topo.primary_nodes():
            mc = pnode.connect(decode_responses=True, timeout=20.0)
            try:
                mc.flushall()
            finally:
                mc.close()
        topo.wait_lazyfree_drained(timeout_sec=30.0)
        if not topo.wait_converged(timeout_sec=30.0):
            raise AssertionError("P9: Replicas did not converge after FLUSHALL")
        if isinstance(topo, ClusterTopology):
            # Cluster mode preserves schema definitions across FLUSHALL; verify 0 docs then DROPINDEX
            p0 = topo.primary_nodes()[0].connect(decode_responses=True, timeout=20.0)
            try:
                for idx_name in list(p0.execute_command("FT._LIST")):
                    cnt = int(p0.execute_command("FT.SEARCH", idx_name, "*", "LIMIT", "0", "0")[0])
                    if cnt != 0:
                        raise AssertionError(f"P9: Cluster index {idx_name} still has {cnt} docs after FLUSHALL")
                    p0.execute_command("FT.DROPINDEX", idx_name)
            finally:
                p0.close()
            if not topo.wait_converged(timeout_sec=30.0):
                raise AssertionError("P9: Replicas did not converge after DROPINDEX")
        for node in topo.all_nodes():
            with node.connect(decode_responses=True, timeout=20.0) as conn:
                remaining = conn.dbsize()
                if remaining:
                    raise AssertionError(f"P9: {remaining} keys remained on {node.name} after FLUSHALL")
        for pnode in topo.primary_nodes():
            mc = pnode.connect(decode_responses=True, timeout=20.0)
            try:
                rem_indices = mc.execute_command("FT._LIST")
                if rem_indices:
                    raise AssertionError(f"P9: Indices remained on {pnode.name} after cleanup: {rem_indices}")
                # Valkey counts per-command latency histograms as dataset memory.
                # Release statistics only on the disposable nodes after the last checkpoint.
                raw_dataset_mb += _dataset_bytes(mc.info("memory")) / (1024.0 * 1024.0)
                mc.config_resetstat()
                mem = mc.info("memory")
                end_mb += int(mem.get("used_memory", 0)) / (1024.0 * 1024.0)
                end_dataset_mb += _dataset_bytes(mem) / (1024.0 * 1024.0)
            finally:
                mc.close()

        # P9 memory reclamation assertion (dataset memory must return near 0 after FLUSHALL + DROPINDEX)
        max_post_flush_dataset_mb = max(4.0, len(topo.primary_nodes()) * 2.0)
        if end_dataset_mb > max_post_flush_dataset_mb:
            raise AssertionError(
                f"P9: Post-FLUSHALL used_memory_dataset too high: {end_dataset_mb:.2f}MB > {max_post_flush_dataset_mb:.2f}MB"
            )
        # I9: Eviction-counted peak memory must not exceed maxmemory by an unbounded margin
        max_allowed_evict_mb = cfg.maxmemory_mb * 1.15
        if sampler.max_evict_counted_mb > max_allowed_evict_mb:
            raise AssertionError(
                f"I9: Peak eviction-counted memory {sampler.max_evict_counted_mb:.2f}MB > "
                f"{max_allowed_evict_mb:.2f}MB (1.15x maxmemory={cfg.maxmemory_mb}MB)"
            )
        # I16: Final log check across all nodes
        for node in topo.all_nodes():
            bugs = node.check_log_for_bugs()
            if bugs:
                raise AssertionError(f"I16: Bug/Sanitizer markers in {node.name} log at P9: {bugs[:3]}")

        cleanup = (f"keys=0, before_resetstat_mb={raw_dataset_mb:.2f}, "
                   f"post_flush_dataset_mb={end_dataset_mb:.2f}, total_mb={end_mb:.2f}")
        phase_log.append(("P9_final", time.monotonic() - t_p9, cleanup))
        print(f"[soak] P9_final PASS ({cleanup})", flush=True)

    except BaseException as exc:
        passed = False
        failure_reason = f"{type(exc).__name__}: {exc}\n{traceback.format_exc()}"
        print(f"[soak] FAILED: {exc}", file=sys.stderr, flush=True)
        _freeze_and_collect(cfg.report_dir, topo, journal, failure_reason)
    finally:
        if pool is not None:
            pool.stop()
            if pool.outage_trace:
                # A phase may fail before the checkpoint, with nodes still unavailable.
                try:
                    pool.outage_trace.finish("interrupted", interrupted=True)
                except Exception as exc:
                    print(f"[soak] failed to save partial outage trace: {exc}", file=sys.stderr)
        sampler.stop()
        _, slope = (True, 0.0)
        try:
            _, slope = verifier.check_leak_regression()  # type: ignore[possibly-undefined]
        except Exception:
            pass
        report_path = render_report(
            report_dir=cfg.report_dir,
            cfg=cfg,
            passed=passed,
            elapsed_sec=time.time() - start_ts,
            total_ops=latencies.total_ops(),
            phase_log=phase_log,
            checkpoints=checkpoints,
            latencies=latencies.summary(),
            error_counts=latencies.error_counts(),
            max_used_mb=sampler.max_used_mb,
            max_frag_ratio=sampler.max_frag_ratio,
            leak_slope=slope,
            failure_reason=failure_reason,
        )
        print(f"[soak] report written to {report_path}", flush=True)
        if not (not passed and cfg.keep_on_fail):
            topo.stop()
        else:
            print(f"[soak] --keep-on-fail set; instances left in {topo.base_dir}", flush=True)

    return 0 if passed else 1


def main() -> int:
    cfg = parse_args()
    return run_soak(cfg)


if __name__ == "__main__":
    sys.exit(main())
