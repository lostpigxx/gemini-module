"""Receiver identity, historical coverage and fail-closed write controls."""

import tempfile
import time
import unittest
from unittest.mock import Mock, patch

import redis

from .config import preset_config
from .outage_guard import GUARDED_WRITE, PeerCheck, covers
from . import outage_probe
from .outage_probe import KEYS, control, submit, verify_recovery
from .topology import RedisNode, find_free_port


class GuardTests(unittest.TestCase):
    def setUp(self):
        self.primary = dict(role="master", master_replid="a", node_id="primary", run_id="p1", port=20001,
                            master_repl_offset=5, connected_slaves=1, slave0=dict(port=20002, state="online"))
        self.peer = dict(role="slave", master_replid="a", node_id="peer", run_id="p2", port=20002,
                         slave_repl_offset=20, master_link_status="up", master_port=20001)
        self.promoted = dict(self.peer, role="master", master_replid="b", master_replid2="a",
                             second_repl_offset=21, master_repl_offset=300)
        self.report = {}
        with patch("ci.soak_full.outage_guard.pair", return_value=(self.primary, self.peer)):
            self.guard = PeerCheck(None, 500, self.report)
        self.rows = []
        self.assertTrue(self.write(1))

    def write(self, seq, *, target=None, source=None, client=17, last=17, wait=1, replies=None):
        writer = Mock()
        info = dict(self.primary, master_repl_offset=seq * 10) if source is None else source
        writer.parse_response.side_effect = [client, *(replies or [b"OK", seq]), info, wait, last]
        with patch("ci.soak_full.outage_guard.snapshot", return_value=target or self.peer) as snapshot:
            if isinstance(target, Exception):
                snapshot.side_effect = target
            proceed = submit(writer, KEYS["json"], seq, True, self.rows, self.guard)
        writer.connection.send_packed_command.assert_called_once()
        self.assertEqual(writer.connection.pack_commands.call_args.args[0][-2], ("WAIT", 1, 1000))
        return proceed

    def test_only_a_linked_replica_can_renew_a_permit(self):
        with patch("ci.soak_full.outage_guard.time.time_ns", return_value=100000000):
            self.assertTrue(self.write(2))
        self.assertEqual(self.guard.issued_ms, 100)
        self.assertFalse(self.write(3, target=dict(self.promoted, second_repl_offset=31)))
        self.assertEqual(self.rows[-1]["decision"], "confirmed")
        self.assertEqual(self.guard.issued_ms, 100)
        self.assertEqual(self.rows[-1]["permit"], [100, 600, "a", "p1"])

    def test_no_confirm_on_changed_identity_stale_history_disconnect_or_stalled_offset(self):
        for case in [
            dict(target=dict(self.peer, run_id="restarted")), dict(target=dict(self.peer, node_id="other")),
            dict(target=dict(self.peer, master_port=20003)), dict(target=dict(self.peer, master_link_status="down")),
            dict(target=dict(self.peer, slave_repl_offset=19)), dict(target=dict(self.peer, master_replid="b")),
            dict(target=dict(self.promoted, second_repl_offset=20)), dict(target=redis.ConnectionError("late")),
            dict(target=dict(self.promoted, master_repl_offset=19)),
            dict(target=dict(self.promoted, master_replid="a", master_replid2="other")),
            dict(source=dict(self.primary, run_id="restarted", master_repl_offset=20)),
            dict(source=dict(self.primary, master_repl_offset=10)), dict(client=18, last=18), dict(last=19),
            dict(last=redis.ConnectionError("after WAIT")), dict(wait=0), dict(wait=2),
            dict(replies=[redis.ResponseError("invalid"), 2]), dict(replies=[b"OK", redis.TimeoutError()]),
            dict(replies=[b"OK", redis.exceptions.MovedError("8621 127.0.0.1:20002")], wait=2),
        ]:
            with self.subTest(case=case):
                self.assertFalse(self.write(2, **case))
                self.assertEqual(self.rows[-1]["decision"], "reconcile")
                self.assertEqual(self.report["verified_prefix"], 1)

    def test_recovery_must_cover_the_old_offset_on_the_same_process(self):
        self.assertTrue(self.write(2))
        self.assertTrue(covers(self.promoted, self.primary, 20))
        self.assertFalse(covers(self.promoted, self.primary, 21))
        for bad in (dict(self.promoted, master_replid2="other"), dict(self.promoted, run_id="restart"),
                    dict(self.promoted, node_id="other"), dict(self.promoted, second_repl_offset=20),
                    dict(self.primary, master_replid="b"), dict(self.promoted, master_repl_offset=19),
                    dict(self.promoted, master_replid="a", master_replid2="other")):
            replica = self.peer if bad["port"] == 20001 else self.primary
            with self.subTest(bad=bad), patch("ci.soak_full.outage_guard.pair", return_value=(bad, replica)):
                with self.assertRaises(AssertionError):
                    self.guard.audit(None, self.rows)
                self.assertNotIn("recovered_prefix", self.report)
        with patch("ci.soak_full.outage_guard.pair", return_value=(self.promoted, self.primary)):
            self.guard.audit(None, self.rows)
        self.assertEqual(self.report["recovered_prefix"], 2)

    def test_unavailable_node_never_discards_the_other_readback(self):
        self.assertFalse(self.write(2, wait=0))
        key, = KEYS["json"]
        observed = {"port": 20002, key: 1, control(key): 1}
        shard = Mock()
        shard.primary.port = 20001
        report = {}
        down = redis.exceptions.ClusterDownError("The cluster is down")
        with patch.object(outage_probe, "readback", side_effect=[down, observed]):
            with self.assertRaisesRegex(AssertionError, "readback"):
                outage_probe.read_pair(shard, [key], self.rows, report)
        first, second = report["after"]
        self.assertIn("ClusterDown", first["read_error"])
        self.assertIn("JSON 1 < 2", second["strict_errors"])

    def test_unconfirmed_tail_still_reconciles_all_successes(self):
        self.assertTrue(self.write(2))
        self.assertFalse(self.write(3, wait=0))
        key, = KEYS["json"]
        after = [{"port": n["port"], "replication": n, key: 2, control(key): 2} for n in (self.primary, self.peer)]
        result = dict(batches=self.rows, wait=True, no_promotion=False, before=after, after=after,
                      peer_check=self.report, continuation={})
        with self.assertRaisesRegex(AssertionError, "JSON 2 < 3"):
            verify_recovery([key], result)
        for data in after:
            self.assertEqual(data["wait_prefix_errors"], [])
            self.assertEqual(len(data["strict_errors"]), 2)
            data[key] = data[control(key)] = 3
        with self.assertRaisesRegex(AssertionError, "reconciliation"):
            verify_recovery([key], result)
        self.assertEqual(self.rows[-1]["decision"], "reconcile")


class GuardScriptTests(unittest.TestCase):
    def test_native_write_checks_clock_and_history_before_effect(self):
        cfg = preset_config("smoke")
        cfg.modules = ()
        cfg.sanitizer = "none"
        with tempfile.TemporaryDirectory() as tmp:
            cfg.report_dir = tmp
            node = RedisNode("guard", find_free_port(), tmp, cfg)
            node.write_conf()
            try:
                node.start(timeout_sec=10)
                with node.connect() as client:
                    history = client.info("replication")["master_replid"]
                    process = client.info("server")["run_id"]
                    now = time.time_ns() // 1_000_000
                    for start, end, token, error in [(now - 1000, now, history, "expired"),
                                                     (now + 10000, now + 20000, history, "expired"),
                                                     (now, now + 10000, "old", "history")]:
                        with self.assertRaisesRegex(redis.ResponseError, f"C2GUARD {error}"):
                            client.eval(GUARDED_WRITE, 1, "key", start, end, token, process, "INCR")
                        self.assertIsNone(client.get("key"))
                    with self.assertRaisesRegex(redis.ResponseError, "C2GUARD history"):
                        client.eval(GUARDED_WRITE, 1, "key", now, now + 10000, history, "old-process", "INCR")
                    actual = client.eval(GUARDED_WRITE, 1, "key", now, now + 10000, history, process, "INCR")
                    self.assertEqual(actual, 1)
                    self.assertEqual(client.get("key"), b"1")
            finally:
                node.stop(force_kill=True)
