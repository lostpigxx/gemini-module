"""A pre-existing HASH is overwritten, renewed and counted in one observed fault."""

import json
import os
import tempfile
import unittest
from copy import deepcopy
from pathlib import Path

from . import hash_tail
from .cluster_topology import ClusterTopology
from .config import preset_config
from .outage_guard import direct
from .outage_probe import control
from .shadow.model import ShadowModel
from .verify.cluster_records import verify_record


class HashTailTests(unittest.TestCase):
    def scenario(self, mode, indexed=False, gold=False):
        cfg = preset_config("smoke")
        cfg.build_dir = os.environ.get("BUILD_DIR", cfg.build_dir)
        cfg.modules = ("search",) if indexed else ()
        cfg.sanitizer = "none"
        topo = ClusterTopology(cfg)
        report = dict(mode=mode, indexed=indexed, gold=gold, retries=0)
        key, _, prefix, _ = hash_tail.case(gold)
        root = Path(os.environ.get("HASH_TAIL_DIR", cfg.build_dir))
        root.mkdir(parents=True, exist_ok=True)
        path = Path(tempfile.mkdtemp(prefix=f"hash-{mode}-", dir=root)) / "report.json"
        print(f"HASH tail evidence: {path}", flush=True)
        try:
            topo.start()
            hash_tail.run(topo, report)
            report["rpo"] = hash_tail.audit(report)
            # Keep the unmodified I4 expectation from the original successful write.
            model = ShadowModel()
            model.put(key, "hash_idx", "gold" if gold else "vol", prefix + 1)
            report["i4"] = []
            for node in (topo.shards[1].primary, topo.shards[1].replica):
                with direct(node.port) as c:
                    c.execute_command("READONLY")
                    if mode == "isolated":
                        with self.assertRaisesRegex(AssertionError, f"I4: .*_v={prefix} expected={prefix+1}") as error:
                            verify_record(c, model.get(key))
                        report["i4"].append([node.port, str(error.exception)])
                    else:
                        verify_record(c, model.get(key))
            return report
        except Exception as exc:
            report["error"] = repr(exc)
            raise
        finally:
            for node in topo.all_nodes():
                node.stop(force_kill=True)
            topo.stop()
            path.write_text(json.dumps(report, indent=2, default=repr))

    def test_native_overwrite_and_expire_roll_back_together(self):
        report = self.scenario("isolated")
        self.assertEqual(report["rpo"]["lost_commands"], 3)
        key = hash_tail.case(False)[0]
        self.assertEqual(report["rpo"]["lost_by_key"], {key: 2, control(key): 1})
        for change in ("cut_at_hash", "cut_at_expiry", "count", "expiry", "field", "reply", "partial", "clock"):
            with self.subTest(change=change):
                bad = deepcopy(report)
                window, recovered = bad["window"], bad["recovered"]
                sample = recovered["values"][0]
                if change.startswith("cut"):
                    end = window["positions"][1 if change == "cut_at_hash" else 2]["master_repl_offset"]
                    recovered["pair"][0]["second_repl_offset"] = end + 1
                elif change == "count":
                    sample["counter"] += 1
                elif change == "expiry":
                    sample["expire_at"] += 1
                elif change == "field":
                    sample["fields"]["price"] = "0"
                elif change == "reply":
                    window["commands"][0]["reply"] = 1
                elif change == "partial":
                    window["commands"].pop()
                elif change == "clock":
                    window["commands"][1]["start_ns"] = 0
                with self.assertRaises(AssertionError):
                    hash_tail.audit(bad)

    def test_indexed_overwrite_has_same_boundary(self):
        self.assertEqual(self.scenario("isolated", indexed=True)["rpo"]["lost_commands"], 3)

    def test_indexed_gold_overwrite_without_expire(self):
        report = self.scenario("isolated", indexed=True, gold=True)
        self.assertEqual(report["rpo"]["lost_commands"], 2)
        self.assertEqual(report["rpo"]["expected_version"], 19)
        report["recovered"]["index"].reverse()
        with self.assertRaisesRegex(AssertionError, "Search"):
            hash_tail.audit(report)

    def test_replica_paused_without_election_retains_all(self):
        self.assertEqual(self.scenario("paused")["rpo"]["lost_commands"], 0)

    def test_acknowledged_transfer_requires_value_and_renewal(self):
        report = self.scenario("planned", indexed=True)
        self.assertEqual(report["rpo"]["lost_commands"], 0)
        for field in ("fields", "expire_at", "counter"):
            bad = deepcopy(report)
            for dest in bad["recovered"]["values"]:
                dest[field] = bad["before"]["values"][0][field]
            with self.subTest(field=field), self.assertRaises(AssertionError):
                hash_tail.audit(bad)
