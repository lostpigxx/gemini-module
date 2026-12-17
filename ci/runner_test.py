"""Regression checks for CI false positives and isolation. No live server required."""
from pathlib import Path
import signal
import socket
import subprocess
import sys
import threading
import time
import unittest
from unittest.mock import Mock, patch

import bitmap_soak_test as bitmap
import json_soak_test as json_soak
import redis
import search_soak_test as search
from cluster_helpers import cluster_ports, paused_node
from linux_combined_chaos_test import expected_read_error, verify_write_recovery, write_live_hash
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

    def test_bitmap_reserves_rewrite_across_final_save(self):
        setting = "auto-aof-rewrite-percentage"
        for config in ([setting, "75"], {setting: "75"}):
            admin, events = Mock(), []

            def command(*args):
                events.append(args)
                if args == ("CONFIG", "GET", setting):
                    return config
                if args == ("INFO", "persistence"):
                    return ("rdb_bgsave_in_progress:0\r\nrdb_last_bgsave_status:ok\r\n"
                            "aof_rewrite_in_progress:0\r\naof_rewrite_scheduled:0\r\naof_last_bgrewrite_status:ok")

            admin.cmd.side_effect = command
            bitmap.start_maintenance(admin, "BGREWRITEAOF", final_snapshot=True)
            self.assertEqual(events, [("CONFIG", "GET", setting), ("CONFIG", "SET", setting, 0),
                                      ("INFO", "persistence"), ("INFO", "persistence"), ("SAVE",),
                                      ("BGREWRITEAOF",), ("CONFIG", "SET", setting, "75")])

    def test_unexpected_chaos_errors_fail_even_during_election(self):
        shards = {"01234567"}
        for msg in ("ERR unexpected", "WRONGTYPE", "cluster shard unavailable (deadbeef)",
                    "cluster shard query failed (01234567): ERR internal"):
            self.assertFalse(expected_read_error(redis.ResponseError(msg), shards))
        error = redis.ResponseError("cluster shard query failed (01234567): DISCONNECTED: socket poll error")
        self.assertTrue(expected_read_error(error, shards))

    def test_chaos_write_errors_require_affected_slot_and_node(self):
        client, election = Mock(), threading.Event()
        election.set()
        # ch:{w6}:1226 maps to slot 1883, ch:{w0}:1000 to 10141.
        def write(i, port):
            client.get_node_from_key.return_value.port = port
            return write_live_hash(client, i, election, range(5461, 10923), {10001, 10004}, {})

        for error in (redis.TimeoutError(), redis.ConnectionError(), redis.exceptions.ReadOnlyError()):
            client.hset.side_effect = error
            with self.assertRaisesRegex(RuntimeError, "slot=1883 target=10000"):
                write(1226, 10000)
            with self.assertRaisesRegex(RuntimeError, "slot=1883 target=10001"):
                write(1226, 10001)
            with self.assertRaisesRegex(RuntimeError, "slot=10141 target=10000"):
                write(1000, 10000)
            self.assertFalse(write(1000, 10001))
        client.hset.side_effect = redis.ResponseError("WRONGTYPE")
        with self.assertRaisesRegex(RuntimeError, "WRONGTYPE"):
            write(1000, 10001)
        election.clear()
        client.hset.side_effect = redis.TimeoutError()
        with self.assertRaisesRegex(RuntimeError, "target=10001"):
            write(1000, 10001)

    def test_chaos_requires_new_write_and_owner_readback(self):
        client, owner = Mock(), Mock()
        owner.cluster.return_value = [(0, 16383, ("127.0.0.1", 10001))]
        client.hset.return_value = 3
        client.hget.return_value = "chaosdoc recovered 10001"
        owner.hget.return_value = None
        with self.assertRaises(AssertionError):
            verify_write_recovery(client, [(10001, owner)], {"cj:{w6}:0": 1883}, {})
        client.hset.assert_called_once()
        client.hget.assert_called_once()
        owner.hget.assert_called_once()

    def test_chaos_checks_every_transient_slot_after_promotion(self):
        client, owner, election = Mock(), Mock(), threading.Event()
        election.set()
        failed = {}
        client.get_node_from_key.return_value.port = 10001
        client.hset.side_effect = redis.exceptions.ReadOnlyError()
        for i in (1007, 1007, 1010):
            self.assertFalse(write_live_hash(client, i, election, range(5461, 10923), {10001, 10004}, failed))
        self.assertEqual(failed, {6010: "ch:{w7}:1007", 7535: "ch:{w10}:1010"})
        owner.cluster.return_value = [(5461, 10922, ("127.0.0.1", 10004))]
        client.hget.return_value = owner.hget.return_value = "chaosdoc recovered 10004"
        client.hset.reset_mock()
        client.hset.side_effect = [3, 3, redis.TimeoutError("still unavailable")]
        with self.assertRaisesRegex(RuntimeError, "slot=7535 owner=10004.*still unavailable"):
            verify_write_recovery(client, [(10004, owner)], {"cj:{w0}:1": 10141}, failed)
        self.assertEqual([call.args[0] for call in client.hset.call_args_list],
                         ["ch:recovered:cj:{w0}:1", "ch:recovered:ch:{w7}:1007", "ch:recovered:ch:{w10}:1010"])
        self.assertEqual(owner.hget.call_count, 2)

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

    def test_rpc_waits_for_stop_and_resumes_on_error(self):
        with subprocess.Popen(["sleep", "10"]) as proc:
            send = proc.send_signal
            delivery = threading.Timer(0.05, send, args=(signal.SIGSTOP,))

            def delayed_send(sig):
                if sig == signal.SIGSTOP:
                    delivery.start()
                else:
                    send(sig)

            try:
                with patch.object(proc, "send_signal", delayed_send):
                    with self.assertRaisesRegex(RuntimeError, "injected RPC failure"):
                        with paused_node(proc):
                            state = Path(f"/proc/{proc.pid}/status").read_text()
                            self.assertIn("State:\tT", state)
                            raise RuntimeError("injected RPC failure")
                proc.terminate()
                proc.wait(timeout=1)  # A stopped process cannot handle SIGTERM.
            finally:
                delivery.cancel()
                proc.kill()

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

    def test_persistence_rejects_late_idle_status(self):
        client = Mock()
        client.cmd.return_value = ("aof_rewrite_in_progress:0\r\naof_rewrite_scheduled:0\r\n"
                                   "aof_last_bgrewrite_status:ok")
        with patch("persistence.time.monotonic", side_effect=[0, 0.01, 1.01]):
            with self.assertRaises(TimeoutError):
                wait_persistence(client, "aof", 1)

    def test_persistence_interrupts_partial_frame(self):
        sock, peer = socket.socketpair()
        with sock, peer, patch.object(bitmap.socket, "create_connection", return_value=sock):
            client = bitmap.RespClient("127.0.0.1", 1234, proto=2)
            sock.settimeout(3)
            peer.sendall(b"$80\r\npartial")
            start = time.monotonic()
            with self.assertRaises(TimeoutError):
                wait_persistence(client, "aof", 0.1)
            self.assertLess(time.monotonic() - start, 2)

    def test_buffered_persistence_requires_complete_resp(self):
        body = b"rdb_bgsave_in_progress:0\r\nrdb_last_bgsave_status:ok\r\n"
        header = f"${len(body)}\r\n".encode()
        for frame, error in [(b"$99", EOFError), (b"$999\r\n" + body, EOFError),
                             (header + body + b"\r", search.RespError), (header + body + b"!!", search.RespError),
                             (header + body + b"\r\n", None)]:
            sock, peer = socket.socketpair()
            with self.subTest(frame=frame), sock, peer, patch.object(socket, "create_connection", return_value=sock):
                client = search.RespClient("127.0.0.1", 1234)
                try:
                    peer.sendall(frame)
                    peer.shutdown(socket.SHUT_WR)
                    if error:
                        with self.assertRaises(error):
                            wait_persistence(client, "rdb", 1)
                    else:
                        wait_persistence(client, "rdb", 1)
                finally:
                    client.close()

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
