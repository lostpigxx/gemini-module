"""Regression tests for full-stack soak diagnostics and transient failures."""

import os
import tempfile
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from unittest.mock import Mock, patch

import redis

from .config import preset_config
from .orchestrator import _freeze_and_collect
from .shadow.model import OpJournal, ShadowModel
from .topology import MasterReplicaTopology, RedisNode
from .workload.runner import LatencyTracker, WorkerPool


class DiagnosticTests(unittest.TestCase):
    def test_complete_reports_survive_collection_and_cleanup(self):
        cfg = preset_config("mini")
        with tempfile.TemporaryDirectory() as reports:
            cfg.report_dir = reports
            with tempfile.TemporaryDirectory() as work:
                node = RedisNode("node_b", 10031, work, cfg)
                node.write_conf()
                self.assertIn(f'logfile "{node.log_path}"', Path(node.conf_path).read_text())
                log = Path(node.log_path)
                first = "=== VALKEY BUG REPORT START ===\nstack frame\n" + "info\n" * 400
                log.write_text(first)
                topo = Mock()
                topo.all_nodes.return_value = [node]
                topo.snapshot_info.return_value = {}
                _freeze_and_collect(reports, topo, OpJournal(), "test")
                last = "=== VALKEY BUG REPORT END ===\n"
                with log.open("a") as output:
                    output.write(last)
            self.assertTrue(log.is_relative_to(Path(reports)))
            self.assertEqual(log.read_text(), first + last)
            self.assertIn("VALKEY BUG REPORT START", node.check_log_for_bugs()[0])
            self.assertEqual((Path(reports) / "node_b_log_tail.txt").read_text(), "info\n" * 120)
            # Reusing a report folder must not replay an old run's failure.
            fresh = RedisNode("node_b", 10031, work, cfg)
            self.assertFalse(fresh.check_log_for_bugs())

    def test_sanitizer_file_survives_without_server_log(self):
        cfg = preset_config("smoke")
        cfg.sanitizer = "asan"
        with tempfile.TemporaryDirectory() as reports:
            cfg.report_dir = reports
            with tempfile.TemporaryDirectory() as work:
                node = RedisNode("node_a", 10032, work, cfg)
                with patch("ci.soak_full.topology._find_sanitizer_runtime", return_value=None):
                    with patch("ci.soak_full.topology.subprocess.Popen", side_effect=OSError) as start:
                        with self.assertRaises(OSError):
                            node.start()
                self.assertIn(f"log_path={node.log_dir}/asan.log", start.call_args.kwargs["env"]["ASAN_OPTIONS"])
                Path(node.log_path).unlink()
                Path(node.log_dir, "asan.log.42").write_text("ERROR: AddressSanitizer\n")
            self.assertIn("asan.log.42", node.check_log_for_bugs()[0])


class ReplicaTransitionTests(unittest.TestCase):
    def setUp(self):
        cfg = preset_config("smoke")
        cfg.build_dir = os.environ.get("BUILD_DIR", cfg.build_dir)
        self.pool = WorkerPool(cfg, Mock(), ShadowModel(), OpJournal(), LatencyTracker())
        self.interrupted = redis.ResponseError(
            "UNBLOCKED force unblock from blocking operation, instance state changed (master -> replica?)"
        )

    def test_only_overlapping_reads_match_even_if_reply_is_delayed(self):
        before = self.pool._replica_role_epoch
        self.assertFalse(self.pool._interrupted_replica_read(self.interrupted, before))
        with self.pool.replica_demotion():
            during = self.pool._replica_role_epoch
            self.assertTrue(self.pool._interrupted_replica_read(self.interrupted, before))
            self.assertFalse(self.pool._is_benign_error(self.interrupted))
            self.assertFalse(self.pool._interrupted_replica_read(redis.ResponseError("UNBLOCKED unrelated"), during))
            self.assertFalse(self.pool._interrupted_replica_read(ValueError(str(self.interrupted)), during))
        self.assertTrue(self.pool._interrupted_replica_read(self.interrupted, during))
        self.assertTrue(self.pool._interrupted_replica_read(self.interrupted, before))
        self.assertFalse(self.pool._interrupted_replica_read(self.interrupted, self.pool._replica_role_epoch))

    def test_reader_reconnects_and_counts_interruption_separately(self):
        first = True

        def read(*args):
            nonlocal first
            if first:
                first = False
                with self.pool.replica_demotion():
                    raise self.interrupted
            self.pool._stop_evt.set()
            return "search.ft_search_hash"

        with patch("ci.soak_full.workload.runner.random.Random") as rng, \
                patch("ci.soak_full.workload.runner.step_search_read", side_effect=read):
            rng.return_value.random.return_value = 0.6
            self.pool._replica_worker(0, 3)
        self.assertIsNone(self.pool.fatal_error)
        self.assertEqual(self.pool.topo.replica.connect.call_count, 2)
        self.assertEqual(self.pool.latencies.error_counts(), {"replica.role_change_unblocked": 1})
        self.assertEqual(self.pool.latencies.total_ops(), 1)

    def test_unexpected_unblock_is_fatal(self):
        with patch("ci.soak_full.workload.runner.random.Random") as rng, \
                patch("ci.soak_full.workload.runner.step_search_read", side_effect=self.interrupted):
            rng.return_value.random.return_value = 0.6
            self.pool._replica_worker(0, 2)
        self.assertEqual(self.pool.fatal_error, ("replica-reader-0", self.interrupted))

    def test_failed_demotion_closes_the_window(self):
        with self.assertRaises(RuntimeError):
            with self.pool.replica_demotion():
                raise RuntimeError("replication failed")
        self.assertFalse(self.pool._interrupted_replica_read(self.interrupted, self.pool._replica_role_epoch))

    def test_valkey_cancels_a_blocked_command_during_demotion(self):
        # Use a blocking list read to make the same server-side cancellation
        # deterministic, without depending on the duration of an FT.SEARCH.
        topo = MasterReplicaTopology(self.pool.cfg)
        self.addCleanup(topo.stop)
        topo.start()
        with topo.replica.connect() as admin, topo.replica.connect() as reader, ThreadPoolExecutor(1) as executor:
            admin.replicaof("NO", "ONE")
            start = self.pool._replica_role_epoch
            reply = executor.submit(reader.blpop, "soak:empty", 8)
            deadline = time.monotonic() + 5
            while not admin.info("clients")["blocked_clients"]:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(0.01)
            with self.pool.replica_demotion():
                admin.replicaof("127.0.0.1", topo.master.port)
            with self.assertRaises(redis.ResponseError) as error:
                reply.result(timeout=5)
            self.assertTrue(self.pool._interrupted_replica_read(error.exception, start))
            self.assertTrue(topo.wait_converged())
