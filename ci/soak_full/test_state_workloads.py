"""Manual checks for the soak harness. Run with python3 -m unittest ci.soak_full.test_state_workloads."""

import os
import time
import unittest
from unittest.mock import patch

from .config import MODULES, preset_config, validate_config
from .orchestrator import _dataset_bytes
from .profiles import apply_profile, available_profiles
from .shadow.model import ShadowModel
from .topology import MasterReplicaTopology
from .workload.runner import LatencyTracker
from .workload.state_wl import (
    CRDT_TYPES, FAMILIES, KINDS, bootstrap_state, control_key, verify_controls, write_state,
)


class WorkloadTests(unittest.TestCase):
    def test_empty_dataset_underflow(self):
        self.assertEqual(_dataset_bytes({"used_memory": 99, "used_memory_overhead": 100}), 0)
        self.assertEqual(_dataset_bytes({"used_memory": 157, "used_memory_overhead": 100}), 57)

    def test_every_profile_runs_all_modules(self):
        for name in available_profiles():
            with self.subTest(profile=name):
                cfg = apply_profile(preset_config("marathon"), name)
                self.assertAlmostEqual(sum(cfg.workload_weights.values()), 1.0)
                for module in MODULES:
                    self.assertGreater(cfg.workload_weights[module], 0.0)
                for module in FAMILIES:
                    filename = f"gemini_{module}.so"
                    with patch("os.path.isfile", side_effect=lambda p: not p.endswith(filename)):
                        self.assertIn(filename, validate_config(cfg))

    def test_pressure_and_reads_do_not_count_as_completed_cycles(self):
        tracker = LatencyTracker()
        for name in FAMILIES:
            tracker.record(f"{name}.pressure", 1)
            tracker.record(f"replica.{name}.read", 1)
        with self.assertRaisesRegex(AssertionError, "No completed workload"):
            tracker.require_progress({})
        for name in ("queue", "ratelimit"):
            tracker.record(f"{name}.cycle", 1)
        for kind in CRDT_TYPES[:-1]:
            tracker.record(f"crdt.{kind}.cycle", 1)
        with self.assertRaisesRegex(AssertionError, "No completed CRDT"):
            tracker.require_progress({})
        tracker.record(f"crdt.{CRDT_TYPES[-1]}.cycle", 1)
        counts = tracker.require_progress({})
        with self.assertRaisesRegex(AssertionError, "No completed workload"):
            tracker.require_progress(counts)


class LiveStateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cfg = preset_config("smoke")
        cfg.build_dir = os.environ.get("BUILD_DIR", cfg.build_dir)
        cls.topo = MasterReplicaTopology(cfg)
        cls.addClassCleanup(cls.topo.stop)
        cls.topo.start()

    def test_reuse_and_retention(self):
        for proto in (2, 3):
            with self.subTest(protocol=proto), self.topo.master.connect(protocol=proto) as primary, \
                    self.topo.replica.connect(protocol=proto) as replica:
                shadow = ShadowModel()
                bootstrap_state(primary, shadow)
                for kind in KINDS:
                    for version in range(1, 4):
                        write_state(primary, shadow, f"{kind}:repeat", kind, version, reuse=True)
                self.assertEqual(shadow.count(), 2 * len(KINDS))
                # Advance the queue past the longest preset without sleeping for three days.
                later = int(time.time() * 1000) + 73 * 3600 * 1000
                primary.execute_command("Q.TICK", control_key("queue"), "NOW", later)
                self.assertTrue(self.topo.wait_converged())
                verify_controls(shadow, lambda key: (primary, replica))

    def test_identical_but_wrong_replicas_fail(self):
        changes = {
            "queue": ("Q.ENQUEUE", "extra"),
            "ratelimit": ("RL.ACQUIRE", "LEASE", "extra", "NOW", 1000, "COST", "tokens", 1, "slots", 1),
            "counter": ("CRDT.COUNTER.INCRBY", 1),
            "set": ("CRDT.SET.ADD", "discard"),
            "map": ("CRDT.MAP.SET", "discard", "stale"),
            "lww": ("CRDT.LWW.SET", "stale"),
            "mvreg": ("CRDT.MVREG.SET", "stale"),
        }
        with self.topo.master.connect() as primary, self.topo.replica.connect() as replica:
            for kind, (cmd, *args) in changes.items():
                with self.subTest(kind=kind):
                    shadow = ShadowModel()
                    bootstrap_state(primary, shadow)
                    primary.execute_command(cmd, control_key(kind), *args)
                    self.assertTrue(self.topo.wait_converged())
                    self.assertEqual(primary.execute_command("DEBUG", "DIGEST"),
                                     replica.execute_command("DEBUG", "DIGEST"))
                    with self.assertRaisesRegex(AssertionError, f"primary {kind}:"):
                        verify_controls(shadow, lambda key: (primary, replica))
