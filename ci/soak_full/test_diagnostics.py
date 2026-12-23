"""Regression tests for full-stack soak diagnostics and transient failures."""

import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from .config import preset_config
from .orchestrator import _freeze_and_collect
from .shadow.model import OpJournal
from .topology import RedisNode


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
