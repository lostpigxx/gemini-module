"""Single missing version in one live filter, including writes after promotion."""

import json
import os
import subprocess
import tempfile
import unittest
from copy import deepcopy
from pathlib import Path

import redis

from ..valkey_runtime import require_runtime
from . import bf_tail
from .cluster_topology import ClusterTopology
from .config import preset_config
from .outage_guard import direct
from .outage_trace import REDIS_PY
from .shadow.model import ShadowModel
from .verify.cluster_records import verify_record


class BloomTailTests(unittest.TestCase):
    def run_case(self, version, mode, native=False):
        cfg = preset_config("smoke")
        cfg.build_dir = os.environ.get("BUILD_DIR", cfg.build_dir)
        cfg.modules = () if native else ("bloom",)
        cfg.sanitizer = "none"
        self.assertEqual(redis.__version__, REDIS_PY)
        require_runtime(subprocess.check_output([cfg.redis_server, "--version"], text=True, timeout=10))
        topo = ClusterTopology(cfg)
        report = dict(version=version, mode=mode, native=native, redis_py=REDIS_PY, retries=0)
        root = Path(os.environ.get("BF_TAIL_DIR", cfg.build_dir))
        root.mkdir(parents=True, exist_ok=True)
        path = Path(tempfile.mkdtemp(prefix=f"tail-{mode}-{version}-", dir=root)) / "report.json"
        print(f"BF tail evidence: {path}", flush=True)
        try:
            topo.start()
            bf_tail.run(topo, report)
            report["rpo"] = bf_tail.audit(report)
            self.assertEqual(report["rpo"]["lost_commands"], 2 if mode == "isolated" else 0)
            if not native:
                self.check_strict(topo.shards[1], report)
            return report
        except Exception as exc:
            report["error"] = repr(exc)
            raise
        finally:
            for node in topo.all_nodes():
                node.stop(force_kill=True)
            topo.stop()
            path.write_text(json.dumps(report, indent=2, default=repr))

    def check_strict(self, shard, report):
        # Preserve the original workload expectation, including the old primary's successful reply.
        model = ShadowModel()
        version = report["version"]
        model.put(bf_tail.KEY, "bf", "vol", version + 5, meta={"items": bf_tail.items(version + 5)})
        report["strict_i8"] = []
        for node in (shard.primary, shard.replica):
            sample = dict(port=node.port, missing=None)
            report["strict_i8"].append(sample)
            with direct(node.port) as client:
                client.execute_command("READONLY")
                if report["mode"] == "isolated":
                    item = f"item@19:v{version}"
                    with self.assertRaisesRegex(AssertionError, f"I8: .*item={item}$") as failure:
                        verify_record(client, model.get(bf_tail.KEY))
                    sample.update(missing=item, error=str(failure.exception))
                else:
                    verify_record(client, model.get(bf_tail.KEY))

    def test_native_hash_control(self):
        self.run_case(55, "isolated", native=True)

    def test_unconfirmed_write_retained_without_election(self):
        self.run_case(55, "paused")

    def test_planned_transfer_retains_acknowledged_write(self):
        report = self.run_case(69, "planned")
        wrong = deepcopy(report)
        wrong["confirmed"][0]["master_replid"] = "unrelated"
        with self.assertRaises(AssertionError):
            bf_tail.audit(wrong)
        for node in report["recovered"]["values"]:
            node["hits"][-1] = 0
            node["count"] -= 1
            node["counter"] -= 1
        with self.assertRaises(AssertionError):
            bf_tail.audit(report)

    def test_v55_joint_tail_and_invalid_evidence(self):
        report = self.run_case(55, "isolated")
        self.assertEqual(report["continued"]["values"][0]["hits"][-7:], [1, 0, 1, 1, 1, 1, 1])
        for mutation in ("prefix", "extra", "control", "expiry", "ack", "boundary", "identity", "readback",
                         "window", "partial", "duplicate", "reply", "positive"):
            with self.subTest(mutation=mutation):
                broken = deepcopy(report)
                self.corrupt(broken, mutation)
                if mutation == "boundary":
                    with self.assertRaisesRegex(AssertionError, "cut inside pair"):
                        bf_tail.boundary(broken)
                with self.assertRaises(AssertionError):
                    bf_tail.audit(broken)

    @staticmethod
    def corrupt(report, mutation):
        row = report["window"]
        recovered = report["recovered"]
        if mutation == "prefix":
            recovered["values"][1]["hits"][-2] = 0
        elif mutation == "extra":
            report["continued"]["values"][0]["hits"][-1] = 0
        elif mutation == "control":
            recovered["values"][0]["counter"] += 1
        elif mutation == "expiry":
            recovered["values"][1]["expire_at"] += 1
        elif mutation == "ack":
            row["wait"] = 1
        elif mutation == "boundary":
            # Force a cut exactly after BF.ADD and before INCR, with otherwise consistent positions.
            cut = row["positions"][1]["master_repl_offset"]
            for sample in (recovered["pair"][0], report["elected"]):
                sample.update(second_repl_offset=cut + 1, master_repl_offset=cut)
            recovered["pair"][1]["slave_repl_offset"] = cut
        elif mutation == "identity":
            recovered["pair"][0]["run_id"] = "different-process"
        elif mutation == "readback":
            recovered["values"][1] = recovered["values"][0]
        elif mutation == "window":
            report["clock"]["resume"] = row["commands"][0]["start_ns"]
        elif mutation == "partial":
            row["commands"].pop()
        elif mutation == "duplicate":
            report["suffix"][1]["commands"][1]["reply"] += 1
        elif mutation == "reply":
            row["commands"][1]["reply"] = None
        elif mutation == "positive":
            row["commands"][0]["reply"] = 0

    def test_v69_joint_tail(self):
        self.run_case(69, "isolated")
