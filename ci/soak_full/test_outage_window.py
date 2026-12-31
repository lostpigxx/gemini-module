"""Keep only complete socket sends within the observed outage as coverage."""

import json
import tempfile
import unittest
from unittest.mock import MagicMock, Mock, patch

import redis

from .cluster_topology import ClusterTopology
from .outage_trace import OutageTrace
from .shadow.model import ShadowModel


class OutageWindowTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        topo = MagicMock()
        topo.cfg.report_dir = tmp.name
        topo.cfg.seed = 20261231
        topo.shards[0].primary.port = 23456
        self.cluster = Mock()
        self.cluster.get_node_from_key.return_value.port = 23456
        self.client = self.cluster.get_redis_connection.return_value.client.return_value
        self.snapshot = patch.object(OutageTrace, "snapshot", return_value=[])
        self.snapshot.start()
        self.addCleanup(self.snapshot.stop)
        self.trace = OutageTrace(topo, ShadowModel(), 0)

    def events(self, *names):
        for name in names:
            self.trace.event(name)

    def send(self, *replies):
        self.client.parse_response.side_effect = [*replies, 9, {"role": "master"}]
        with self.trace.request(self.cluster, 1) as req:
            pipe = req.bind("json:vol:77").pipeline(transaction=False)
            for _ in replies:
                pipe.execute_command("EXISTS", "json:vol:77")
            pipe.execute()

    def insufficient(self):
        with self.assertRaisesRegex(AssertionError, "incomplete outage trace"):
            self.trace.finish("empty")
        report = json.loads(self.trace.path.read_text())
        self.assertEqual(len(report["operations"]), len(self.trace.rows))
        self.assertEqual(report["events"], self.trace.events)

    def test_only_before_or_after_success_is_insufficient(self):
        self.send(1)
        self.events("pause", "down", "resume", "recovered")
        self.send(1)
        self.insufficient()

    def test_missing_event_clock_is_insufficient(self):
        self.send(1)
        self.insufficient()

    def test_unfinished_or_unobserved_outage_is_insufficient(self):
        self.events("pause", "down", "resume")
        self.send(1)
        self.insufficient()

    def test_crossing_either_boundary_is_insufficient(self):
        self.events("pause")
        wire = self.client.connection
        wire.send_packed_command.side_effect = lambda _: self.events("down")
        self.send(1)
        self.events("resume")
        wire.send_packed_command.side_effect = lambda _: self.events("recovered")
        self.send(1)
        self.insufficient()

    def test_packing_can_finish_after_recovery(self):
        self.events("pause", "down", "resume")
        self.client.connection.pack_commands.side_effect = lambda _: self.events("recovered")
        self.send(1)
        self.insufficient()

    def test_rejection_partial_reply_and_send_timeout_do_not_count(self):
        self.events("pause", "down")
        with self.assertRaises(redis.ResponseError):
            self.send(redis.ResponseError("rejected"))
        with self.assertRaises(redis.TimeoutError):
            self.send(1, redis.TimeoutError("missing second reply"))
        self.client.connection.send_packed_command.side_effect = redis.TimeoutError("socket send")
        with self.assertRaises(redis.TimeoutError):
            self.send(1)
        self.events("resume", "recovered")
        self.insufficient()
        rows = json.loads(self.trace.path.read_text())["operations"]
        self.assertEqual(len(rows[2]["batches"][0]["send_mono_ns"]), 1)
        self.assertEqual([c["outcome"] for c in rows[1]["batches"][0]["commands"]], ["success", "unknown"])

    def test_complete_send_can_receive_replies_after_recovery(self):
        self.events("pause", "down")
        replies = iter([1, 9, {"role": "master"}])

        def delayed(conn, command):
            if command == "EXISTS":
                self.events("resume", "recovered")
            return next(replies)

        self.client.parse_response.side_effect = delayed
        with self.trace.request(self.cluster, 1) as req:
            req.bind("json:vol:77").exists("json:vol:77")
        self.trace.finish("delayed")
        report = json.loads(self.trace.path.read_text())
        batch = report["operations"][0]["batches"][0]
        start, end = batch["send_mono_ns"]
        self.assertLessEqual(report["clock"]["down"], start)
        self.assertLessEqual(start, end)
        self.assertLess(end, report["clock"]["recovered"])
        self.assertGreaterEqual(batch["reply_mono_ns"][0], report["clock"]["recovered"])
        self.assertEqual(len(batch["received_ns"]), 3)

    def test_boundary_is_inclusive_at_down_exclusive_at_recovery(self):
        with patch("ci.soak_full.outage_trace.time.monotonic_ns", return_value=20):
            self.events("pause", "down")
            self.send(1)
        with patch("ci.soak_full.outage_trace.time.monotonic_ns", return_value=21):
            self.events("resume", "recovered")
            self.send(1)
        self.trace.finish("boundary")
        self.trace.rows.pop(0)
        self.insufficient()

    def test_recovery_marker_requires_healthy_cluster_and_caught_up_replica(self):
        topo = Mock()
        topo.shards = [Mock(), Mock(), Mock()]
        observer = topo.shards[2].primary.connect.return_value
        observer.execute_command.return_value = "cluster_state:fail"
        calls = []
        topo.wait_cluster_ok.side_effect = lambda **kwargs: calls.append("ok")

        def caught_up(**kwargs):
            calls.append("converged")
            return True

        topo.wait_converged.side_effect = caught_up
        with patch("ci.soak_full.cluster_topology.os.kill"), patch("ci.soak_full.cluster_topology.time.sleep"):
            ClusterTopology.outage_shard(topo, 1, event=calls.append)
        self.assertEqual(calls, ["pause", "down", "resume", "ok", "converged", "recovered"])
