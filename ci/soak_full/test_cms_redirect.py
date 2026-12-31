"""The pre-write EXISTS is the only eligible CMS command. Never replay an increment."""

import json
import tempfile
import unittest
from unittest.mock import Mock, patch

import redis

from .cluster_topology import ClusterTopology
from .config import preset_config
from .outage_trace import OutageTrace
from .shadow.model import OpJournal, ShadowModel
from .workload.runner import LatencyTracker, WorkerPool


KEY = "cms:vol:3"


def run_once(topo, trace, cluster, *, active=True, family=6):
    pool = WorkerPool(topo.cfg, topo, trace.shadow, OpJournal(), LatencyTracker())
    pool.allow_transient_disconnect = active
    pool.outage_trace = trace
    step = pool._mixed_step

    def once(conn, rng, wid, primaries):
        pool._stop_evt.set()
        choice = Mock()
        choice.choices.return_value = ["bloom"]
        choice.randrange.side_effect = [family, 0, 0]
        choice.randint.return_value = 2
        return step(conn, choice, wid, primaries)

    with patch.object(topo, "connect_cluster", return_value=cluster):
        with patch.object(pool, "_mixed_step", side_effect=once):
            pool._cluster_write_worker(3)
    return pool


class CMSRedirectTests(unittest.TestCase):
    def setUp(self):
        self.cfg = preset_config("smoke")
        self.cfg.modules = ("bloom",)
        self.cfg.sanitizer = "none"
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.cfg.report_dir = tmp.name
        self.model = ShadowModel()
        self.model.put(KEY, "cms", "vol", 125, meta={"hot": 383})

    def test_stale_route_rejected_before_any_write(self):
        topo = ClusterTopology(self.cfg)
        self.addCleanup(topo.stop)
        for node in topo.all_nodes():
            self.addCleanup(node.stop, force_kill=True)
        topo.start()
        shard = topo.shards[1]
        old = shard.primary.port
        with shard.primary.connect() as client:
            client.execute_command("CMS.INITBYDIM", KEY, 128, 4)
            self.assertEqual(client.execute_command("CMS.INCRBY", KEY, "hot", 383, "warm", 3), [383, 3])
            self.assertEqual(client.wait(1, 2000), 1)
        trace = OutageTrace(topo, self.model, 1)
        with topo.connect_cluster() as cluster:
            # Deterministic promotion and real routing. Simulate only the outage markers.
            for event in ("pause", "down"):
                trace.event(event)
            topo.failover_shard(1, use_kill9=False)
            trace.event("resume")
            self.assertEqual(cluster.get_node_from_key(KEY).port, old)
            self.assertNotEqual(old, shard.primary.port)
            pool = run_once(topo, trace, cluster)
        trace.event("recovered")
        with self.assertRaisesRegex(AssertionError, "incomplete outage trace"):
            trace.finish("precheck")
        self.assertIsNone(pool.fatal_error)
        self.assertEqual(pool.latencies.total_ops(), 0)
        self.assertEqual(pool.latencies.error_counts(), {"VerifiedCMSPrecheck": 1})
        report = json.loads(trace.path.read_text())
        row, = report["operations"]
        batch, = row["batches"]
        cmd, = batch["commands"]
        self.assertEqual((cmd["cmd"], cmd["outcome"], row["retries"]), ("EXISTS", "rejected", 0))
        self.assertIn("MovedError", row["error"])
        self.assertEqual((row["key"], row["slot"], row["port"]), (KEY, 9355, old))
        self.assertEqual(row["before"], row["after"])
        self.assertEqual(row["after"]["hot"], 383)
        self.assertTrue(row["redirect"]["verified"])
        self.assertEqual([(r["port"], r["hot"]) for r in row["redirect"]["reads"]],
                         [(shard.primary.port, 383), (old, 383)])
        for node in report["after"]:
            self.assertEqual(node["keys"][KEY]["hot"], [383])

    def simulate(self, replies, *, before=None, info=None, **kwargs):
        topo = Mock(spec=ClusterTopology)
        topo.cfg = self.cfg
        topo.primary_nodes.return_value = []
        topo.shards = [Mock()]
        topo.shards[0].primary.port = 20839
        topo.shards[0].replica.port = 21578
        cluster = Mock()
        cluster.get_node_from_key.return_value.port = 20839
        with patch.object(OutageTrace, "snapshot", return_value=before or []), patch.object(topo, "connect_cluster"):
            trace = OutageTrace(topo, self.model, 0)
        for event in ("pause", "down", "resume"):
            trace.event(event)
        client = cluster.get_redis_connection.return_value.client.return_value
        client.parse_response.side_effect = [r for reply in replies for r in (reply, 9, info or {})]
        pool = run_once(topo, trace, cluster, **kwargs)
        self.assertEqual(client.connection.send_packed_command.call_count, len(replies))
        return pool, trace.rows[0]

    def test_later_commands_bf_and_normal_phase_stay_strict(self):
        moved = redis.exceptions.MovedError("9355 127.0.0.1:21578")
        for prefix, options in [([0], {}), ([1], {}), ([1, [385]], {}), ([], {"active": False}), ([], {"family": 0})]:
            with self.subTest(prefix=prefix, options=options):
                pool, row = self.simulate([*prefix, moved], **options)
                self.assertIs(pool.fatal_error[1], moved)
                self.assertEqual(row["before"], row["after"])
                self.assertNotIn("redirect", row)
                self.assertEqual(row["retries"], 0)
        ask = redis.exceptions.AskError(str(moved))
        self.assertIs(self.simulate([ask])[0].fatal_error[1], ask)

    def test_normal_increment_still_checks_the_lower_bound(self):
        pool, row = self.simulate([1, [385], [384]])
        self.assertIn("CMS undercount", str(pool.fatal_error[1]))
        self.assertEqual(row["before"], row["after"])
        pool, row = self.simulate([1, [385], [386]])
        self.assertIsNone(pool.fatal_error)
        self.assertEqual(row["after"]["hot"], 385)
        self.assertEqual(pool.latencies.total_ops(), 1)

    def setup_promotion(self):
        primary = dict(role="master", run_id="old", master_replid="a", connected_slaves=1,
                       slave0=dict(port=21578, state="online"))
        replica = dict(role="slave", run_id="new", master_replid="a", master_port=20839, master_link_status="up")
        before = [dict(port=20839, node_id="old", replication=primary),
                  dict(port=21578, node_id="new", replication=replica)]
        demoted = dict(replica, run_id="old", master_port=21578, master_replid="b")
        promoted = dict(primary, run_id="new", master_replid="b", master_replid2="a",
                        slave0=dict(port=20839, state="online"))
        slots = [[5461, 10922, [b"127.0.0.1", 21578, b"new"]]]
        moved = redis.exceptions.MovedError("9355 127.0.0.1:21578")
        return before, demoted, promoted, slots, moved

    def test_observation_requires_exact_evidence_on_both_nodes(self):
        before, demoted, promoted, slots, moved = self.setup_promotion()
        for first, second in [([382], [383]), ([383], [384]), ([383], None), ([383], [383, 1]),
                              (["383"], [383]), ([383], redis.TimeoutError("read timeout"))]:
            with self.subTest(first=first, second=second), patch("ci.soak_full.workload.redirect.direct") as direct:
                a, b = Mock(), Mock()
                a.info.return_value, b.info.return_value = promoted, demoted
                a.execute_command.side_effect = [b"new", slots, first]
                b.execute_command.side_effect = [b"old", slots, b"OK", second]
                direct.return_value.__enter__.side_effect = [a, b]
                pool, row = self.simulate([moved], before=before, info=demoted)
                self.assertIsNotNone(pool.fatal_error)
                self.assertIsInstance(pool.fatal_error[1], AssertionError)
                self.assertFalse(row["redirect"]["verified"])
                a.execute_command.assert_called_with("CMS.QUERY", KEY, "hot")
                self.assertEqual(row["before"], row["after"])
                self.assertEqual(pool.latencies.total_ops(), 0)
                if first == [383]:
                    self.assertEqual(len(row["redirect"]["reads"]), 2)

    def test_missing_model_cannot_excuse_a_rejection(self):
        self.model.delete(KEY)
        before, demoted, _, _, moved = self.setup_promotion()
        pool, row = self.simulate([moved], before=before, info=demoted)
        self.assertIn("stable expected record", str(pool.fatal_error[1]))
        self.assertFalse(row["redirect"]["verified"])
