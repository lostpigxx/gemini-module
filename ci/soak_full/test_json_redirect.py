"""A paused shard may redirect a single diagnostic JSON read to its promoted replica."""

import json
import tempfile
import unittest
from unittest.mock import MagicMock, Mock, patch

import redis

from .cluster_topology import ClusterTopology
from .config import preset_config
from .outage_trace import OutageTrace
from .shadow.model import OpJournal, ShadowModel, digest_obj, make_json_doc
from .workload.runner import LatencyTracker, WorkerPool


KEY = "jidx:vol:85"
DOC = make_json_doc(KEY, 21)


def run_worker(topo, trace, cluster, action=7, disruption=True):
    """Force exactly one ordinary worker step on the cached route for the affected slot."""
    pool = WorkerPool(topo.cfg, topo, trace.shadow, OpJournal(), LatencyTracker())
    pool.allow_transient_disconnect = disruption
    pool.outage_trace = trace
    step = pool._mixed_step

    def once(conn, rng, wid, primaries):
        pool._stop_evt.set()
        choice = Mock()
        choice.choices.return_value = ["json"]
        choice.random.return_value = 0.1
        choice.randrange.side_effect = [21, action]  # index = 1 + 21 * 4
        return step(conn, choice, wid, primaries)

    with patch.object(topo, "connect_cluster", return_value=cluster):
        with patch.object(pool, "_mixed_step", side_effect=once):
            pool._cluster_write_worker(1)
    return pool


class JSONRedirectClusterTest(unittest.TestCase):
    def test_rejected_read_is_checked_on_both_nodes_and_counted_as_error(self):
        cfg = preset_config("smoke")
        cfg.modules = ("json",)
        cfg.sanitizer = "none"
        with tempfile.TemporaryDirectory() as tmp:
            cfg.report_dir = tmp
            topo = ClusterTopology(cfg)
            self.addCleanup(topo.stop)
            for node in topo.all_nodes():
                self.addCleanup(node.stop, force_kill=True)
            topo.start()
            shard = topo.shards[1]
            old = shard.primary.port
            with shard.primary.connect() as c:
                self.assertEqual(c.execute_command("JSON.SET", KEY, "$", json.dumps(DOC)), b"OK")
                self.assertEqual(c.wait(1, 2000), 1)
            model = ShadowModel()
            model.put(KEY, "json_idx", "vol", 21, digest=digest_obj(DOC))
            trace = OutageTrace(topo, model, 1)
            with topo.connect_cluster() as cluster:
                # Use a planned election to force the target deterministically. Only the event markers are simulated.
                trace.event("pause")
                trace.event("down")
                topo.failover_shard(1, use_kill9=False)
                trace.event("resume")
                self.assertNotEqual(old, shard.primary.port)
                self.assertEqual(cluster.get_node_from_key(KEY).port, old)
                pool = run_worker(topo, trace, cluster)
            trace.event("recovered")
            with self.assertRaisesRegex(AssertionError, "incomplete outage trace"):
                trace.finish("read")
            self.assertIsNone(pool.fatal_error)
            self.assertEqual(pool.latencies.total_ops(), 0)
            self.assertEqual(pool.latencies.error_counts(), {"VerifiedJSONRedirect": 1})
            row, = json.loads(trace.path.read_text())["operations"]
            batch, = row["batches"]
            cmd, = batch["commands"]
            self.assertEqual((cmd["cmd"], cmd["outcome"], row["retries"]), ("JSON.GET", "rejected", 0))
            self.assertIn("MovedError", row["error"])
            self.assertEqual(row["before"], row["after"])
            self.assertEqual(row["port"], old)
            self.assertEqual(row["redirect"]["target"], shard.primary.port)
            self.assertTrue(row["redirect"]["verified"])
            self.assertEqual({n["port"] for n in row["redirect"]["reads"]}, {old, shard.primary.port})
            for node in row["redirect"]["reads"]:
                self.assertEqual((node["version"], node["digest"]), (21, digest_obj(DOC)))


class JSONRedirectFailureTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.topo = MagicMock(spec=ClusterTopology)
        self.topo.cfg = preset_config("smoke")
        self.topo.cfg.report_dir = tmp.name
        self.topo.primary_nodes.return_value = []
        self.topo.shards = [Mock()]
        shard = self.topo.shards[0]
        shard.primary.port, shard.replica.port = 23266, 23696
        model = ShadowModel()
        with patch.object(OutageTrace, "snapshot", return_value=[]):
            self.trace = OutageTrace(self.topo, model, 0)
        model.put(KEY, "json_idx", "vol", 21, digest=digest_obj(DOC))
        for event in ("pause", "down", "resume"):
            self.trace.event(event)
        self.trace.before = [
            dict(port=23266, node_id="old", replication=self.primary("old", "a", 23696)),
            dict(port=23696, node_id="new", replication=self.replica("new", "a", 23266)),
        ]
        self.cluster = Mock()
        self.cluster.get_node_from_key.return_value.port = 23266
        self.client = self.cluster.get_redis_connection.return_value.client.return_value
        self.moved = redis.exceptions.MovedError("10306 127.0.0.1:23696")
        self.info = self.replica("old", "b", 23696)

    @staticmethod
    def primary(name, history, peer):
        return dict(role="master", run_id=name, master_replid=history, master_replid2="a", connected_slaves=1,
                    slave0=dict(port=peer, state="online"))

    @staticmethod
    def replica(name, history, primary):
        return dict(role="slave", run_id=name, master_replid=history, master_port=primary, master_link_status="up")

    def reject(self, *, error=None, action=7, disruption=True, client_id=73):
        self.client.reset_mock()
        self.client.parse_response.side_effect = [error or self.moved, client_id, self.info]
        pool = run_worker(self.topo, self.trace, self.cluster, action, disruption)
        self.client.connection.send_packed_command.assert_called_once()
        self.assertIsNotNone(pool.fatal_error)
        self.assertEqual(pool.latencies.total_ops(), 0)
        row = self.trace.rows[-1]
        self.assertEqual(row["before"], row["after"])
        self.assertEqual(row["retries"], 0)
        return pool.fatal_error[1], row

    @patch("ci.soak_full.workload.redirect.direct")
    def test_writes_pre_reads_ask_and_healthy_phase_are_not_eligible(self, direct):
        for action in (0, 3, 4, 5, 6):
            with self.subTest(action=action):
                self.assertIs(self.reject(action=action)[0], self.moved)
        self.assertIs(self.reject(disruption=False)[0], self.moved)
        ask = redis.exceptions.AskError(str(self.moved))
        self.assertIs(self.reject(error=ask)[0], ask)
        direct.assert_not_called()

    @patch("ci.soak_full.workload.redirect.direct")
    def test_wrong_address_slot_role_or_window_stops_before_observation(self, direct):
        for text in ("10305 127.0.0.1:23696", "10306 127.0.0.1:23266", "10306 127.0.0.2:23696"):
            with self.subTest(text=text):
                self.assertIn("original replica", str(self.reject(error=redis.exceptions.MovedError(text))[0]))
        with patch.dict(self.info, role="master"):
            self.assertIn("demotion", str(self.reject()[0]))
        self.assertIn("command evidence", str(self.reject(client_id=redis.ResponseError("missing client"))[0]))
        self.trace.event("recovered")
        self.assertIn("observed outage", str(self.reject()[0]))
        self.trace.events.clear()
        self.assertIn("observed outage", str(self.reject()[0]))
        direct.assert_not_called()

    @patch("ci.soak_full.workload.redirect.direct")
    def test_failed_observation_cannot_become_a_transient_disconnect(self, direct):
        direct.side_effect = redis.TimeoutError("read timeout")
        exc, row = self.reject()
        self.assertIsInstance(exc, AssertionError)
        self.assertIn("read timeout", row["redirect"]["error"])
        self.assertIn("MovedError", row["error"])
        self.assertFalse(row["redirect"]["verified"])

    @patch("ci.soak_full.workload.redirect.direct")
    def test_both_nodes_must_match_identity_route_and_original_document(self, direct):
        slots = [[5461, 10922, [b"127.0.0.1", 23696, b"new"]]]
        raw = json.dumps([DOC]).encode()
        for change, reason in [
            ({"old_doc": None}, "missing"),
            ({"old_doc": json.dumps([dict(DOC, price=-1)])}, "digest mismatch"),
            ({"new_doc": json.dumps([dict(DOC, _v=20)])}, "mismatched JSON"),
            ({"old_id": b"other"}, "node identity"),
            ({"new_run": "restarted"}, "node identity"),
            ({"slots": []}, "slot owner"),
            ({"history": "c"}, "promoted pair"),
        ]:
            with self.subTest(change=change):
                primary, replica = Mock(), Mock()
                direct.return_value.__enter__.side_effect = [primary, replica]
                primary.info.return_value = self.primary(
                    change.get("new_run", "new"), change.get("history", "b"), 23266
                )
                replica.info.return_value = self.info
                primary.execute_command.side_effect = [b"new", slots, change.get("new_doc", raw)]
                replica.execute_command.side_effect = [
                    change.get("old_id", b"old"), change.get("slots", slots), b"OK", change.get("old_doc", raw)
                ]
                exc, row = self.reject()
                self.assertIn(reason, str(exc))
                self.assertFalse(row["redirect"]["verified"])
