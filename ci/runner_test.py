"""Regression checks for CI false positives and isolation. No live server required."""
from pathlib import Path
import subprocess
import sys
import threading
import unittest
from unittest.mock import Mock, patch

import bitmap_soak_test as bitmap
import json_soak_test as json_soak
import redis
from cluster_helpers import cluster_ports
from linux_combined_chaos_test import expected_failover_error
from persistence import wait_persistence


class RunnerTest(unittest.TestCase):
    def test_bitmap_worker_handshake_and_zero_activity_fail(self):
        errors, stop, work = [], threading.Event(), Mock()
        with patch.object(bitmap.socket, "create_connection") as open_socket, \
                patch.object(bitmap.RespClient, "cmd", return_value={"proto": 2}):
            bitmap.run_worker(0, 1234, 3, work, errors, stop)
            open_socket.return_value.close.assert_called_once()
        work.assert_not_called()
        self.assertTrue(stop.is_set())
        with self.assertRaisesRegex(RuntimeError, "Expected RESP3"):
            bitmap.check_workers(errors, [0])
        for counts in ([], [0, 0], [120, 0]):
            with self.assertRaisesRegex(RuntimeError, "Missing Bitmap"):
                bitmap.check_workers([], counts)

    def test_unexpected_chaos_errors_fail_even_during_election(self):
        shards = {"01234567"}
        for writer in (True, False):
            for msg in ("ERR unexpected", "WRONGTYPE", "cluster shard unavailable (deadbeef)",
                        "cluster shard query failed (01234567): ERR internal"):
                self.assertFalse(expected_failover_error(redis.ResponseError(msg), shards, writer))
        error = redis.ResponseError("cluster shard query failed (01234567): DISCONNECTED: socket poll error")
        self.assertTrue(expected_failover_error(error, shards, False))
        self.assertFalse(expected_failover_error(error, shards, True))
        self.assertTrue(expected_failover_error(redis.ConnectionError("Connection refused"), shards, True))

    def test_json_protocol_must_survive_restart(self):
        first, second = Mock(), Mock()
        first.cmd.return_value = {"proto": 3}
        second.cmd.return_value = ["proto", 2]
        protocol = json_soak.negotiate_protocol(first, "3")
        with self.assertRaisesRegex(RuntimeError, "Expected RESP3"):
            json_soak.negotiate_protocol(second, protocol)
        second.cmd.assert_called_once_with("HELLO", "3")

    def test_replication_deadlines(self):
        result = subprocess.run(["tclsh", str(Path(__file__).with_name("replication_test.tcl"))],
                                text=True, capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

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
