"""Regression checks for CI false positives and isolation. No live server required."""
from pathlib import Path
import subprocess
import sys
import unittest
from unittest.mock import Mock

from cluster_helpers import cluster_ports
from persistence import wait_persistence


class RunnerTest(unittest.TestCase):
    def test_port_reservation_survives_probe_close(self):
        reserved = cluster_ports(6) + cluster_ports(6)
        other = subprocess.check_output([
            sys.executable, "-c", "from cluster_helpers import cluster_ports; print(*cluster_ports(6))"
        ], cwd=Path(__file__).parent, text=True)
        ports = reserved + list(map(int, other.split()))
        self.assertEqual(len({p + offset for p in ports for offset in (0, 10000, 20000)}), 54)

    def test_failed_or_scheduled_rewrite_is_not_success(self):
        client = Mock()
        idle = "aof_rewrite_in_progress:0\r\naof_rewrite_scheduled:"
        client.cmd.side_effect = [idle + "1\r\naof_last_bgrewrite_status:ok",
                                  idle + "0\r\naof_last_bgrewrite_status:err"]
        with self.assertRaisesRegex(AssertionError, "aof_last_bgrewrite_status"):
            wait_persistence(client, "aof", 1)
        client.cmd.side_effect = None
        client.cmd.return_value = "rdb_bgsave_in_progress:1"
        with self.assertRaises(TimeoutError):
            wait_persistence(client, "rdb", 0)

    def test_detached_child_is_reaped_and_fails_job(self):
        result = subprocess.run([
            sys.executable, str(Path(__file__).with_name("run_isolated.py")), sys.executable, "-c",
            "import subprocess; print(subprocess.Popen(['sleep', '10'], start_new_session=True).pid)"
        ], text=True, capture_output=True, timeout=8)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Leaked test process", result.stderr)
        self.assertFalse(Path(f"/proc/{int(result.stdout)}").exists())


if __name__ == "__main__":
    unittest.main()
