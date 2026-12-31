"""Keep BF membership and expiry evidence across the paused shard's recovery."""

import json
import os
import tempfile
import unittest
from pathlib import Path
from unittest.mock import MagicMock, Mock, patch

import redis

from .cluster_topology import ClusterTopology
from .config import preset_config
from .outage_trace import OutageTrace
from .shadow.model import OpJournal, ShadowModel
from .workload.bloom_wl import step_bloom


KEY = "bf:vol:19"
ITEM = "item@19:v69"


class LifetimeTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.tmp = Path(directory.name)
        self.cfg = preset_config("smoke")
        self.cfg.report_dir = directory.name
        self.model = ShadowModel()
        self.model.put(KEY, "bf", "vol", 68, ttl_deadline=1900000000, meta={"items": ["prior"]})
        self.journal = OpJournal()
        self.cluster = MagicMock()
        self.cluster.get_node_from_key.return_value.port = 23456
        self.client = self.cluster.get_redis_connection.return_value.client.return_value

    def run_step(self, choice, request=None):
        rng = Mock()
        rng.randint.return_value = 60
        rng.randrange.side_effect = [choice, 4, 0]  # worker 3 reaches index 19
        return step_bloom(self.cluster, self.cfg, self.model, self.journal, rng, 3, 4, trace=request)

    def journal_text(self):
        path = self.tmp / "journal"
        self.journal.dump(path)
        return path.read_text()

    def trace(self):
        topo = MagicMock()
        topo.cfg = self.cfg
        topo.shards[0].primary.port = 23456
        with patch.object(OutageTrace, "snapshot", return_value=[]):
            return OutageTrace(topo, self.model, 0)

    def assert_no_delayed_probe(self):
        trace = self.trace()
        with trace.request(self.cluster, 3) as req, patch.object(req, "bind", wraps=req.bind) as bind:
            self.assertEqual(self.run_step(9, req), "bloom.read")
        with patch.object(trace, "snapshot", return_value=[]):
            with self.assertRaisesRegex(AssertionError, "incomplete outage trace"):
                trace.finish("empty")
        bind.assert_not_called()
        self.cluster.get_node_from_key.assert_not_called()
        self.cluster.get_redis_connection.assert_not_called()
        self.cluster.exists.assert_not_called()
        self.assertEqual(trace.rows, [])
        self.assertEqual(trace.generation, {})
        self.assertEqual(json.loads(trace.path.read_text())["operations"], [])

    def test_delayed_read_without_record_does_not_count_as_evidence(self):
        self.model.delete(KEY)
        self.assert_no_delayed_probe()

    def test_delayed_read_without_items_does_not_count_as_evidence(self):
        self.model.put(KEY, "bf", "vol", 68, meta={"items": []})
        self.assert_no_delayed_probe()

    def test_positive_does_not_erase_previous_members_at_cardinality_one(self):
        self.cluster.execute_command.side_effect = [0, 1, 1]
        self.run_step(0)
        rec = self.model.get(KEY)
        self.assertEqual(rec.meta["items"], ["prior", ITEM])
        self.assertEqual(rec.ttl_deadline, 1900000000)
        self.cluster.expire.assert_not_called()
        self.assertIn(f"BF.ADD {KEY} {ITEM} reply=0", self.journal_text())
        self.cluster.execute_command.side_effect = [0]
        with self.assertRaisesRegex(AssertionError, "live key .*item=prior"):
            self.run_step(9)

    def test_new_insertion_with_cardinality_one_starts_a_new_sample(self):
        self.cluster.execute_command.side_effect = [1, 1, 1]
        self.run_step(0)
        self.assertEqual(self.model.get(KEY).meta["items"], [ITEM])
        self.cluster.expire.assert_called_once()
        self.assertIn(f"BF.ADD {KEY} {ITEM} reply=1", self.journal_text())

    def test_invalid_add_reply_does_not_commit_model(self):
        for invalid in (None, 2, True):
            self.cluster.execute_command.side_effect = [invalid, 20, 1]
            with self.assertRaisesRegex(AssertionError, "BF.ADD"):
                self.run_step(0)
            self.assertEqual(self.model.get(KEY).version, 68)

    def test_delayed_negative_preserves_read_replies_and_failure(self):
        trace = self.trace()
        info = {"role": "master"}
        self.client.parse_response.side_effect = [1, 7, info, 0, 7, info, 1, 7, info]
        self.cluster.execute_command.return_value = 0
        with self.assertRaisesRegex(AssertionError, "BF read false negative"):
            with trace.request(self.cluster, 3) as req:
                self.run_step(9, req)
        self.assertIn(f"BF.EXISTS {KEY} prior reply=0", self.journal_text())
        row, = trace.rows
        self.assertEqual(row["slot"], 10480)
        self.assertEqual(row["before"], row["after"])
        self.assertEqual([b["commands"][0]["cmd"] for b in row["batches"]], ["EXISTS", "BF.EXISTS", "EXISTS"])
        self.assertEqual([b["commands"][0]["reply"] for b in row["batches"]], [1, 0, 1])
        self.assertIn("false negative", row["error"])
        self.assertLessEqual(row["batches"][1]["received_ns"][0], row["end_ns"])
        self.assertEqual(self.client.connection.send_packed_command.call_count, 3)

    def test_untraced_read_records_miss_before_checking_liveness(self):
        self.cluster.execute_command.return_value = 0
        self.cluster.exists.side_effect = [1, 1]
        with patch("ci.soak_full.shadow.model.time.time", return_value=1798620079.575):
            with self.assertRaisesRegex(AssertionError, "BF read false negative"):
                self.run_step(9)
        self.assertIn(f"1798620079.575 [w3] BF.EXISTS {KEY} prior reply=0 delayed=True", self.journal_text())
        self.assertEqual(self.model.get(KEY).version, 68)

    def test_missing_volatile_key_and_live_key_remain_distinct(self):
        self.cluster.execute_command.return_value = 0
        self.cluster.exists.side_effect = [1, 0]
        self.assertEqual(self.run_step(9), "bloom.read")
        self.assertIsNone(self.model.get(KEY))

    def test_inline_negative_is_not_hidden_by_an_already_positive_add(self):
        self.cluster.execute_command.side_effect = [0, 1, 0]
        with self.assertRaisesRegex(AssertionError, "BF false negative on live key"):
            self.run_step(0)
        self.assertIn(f"BF.EXISTS {KEY} {ITEM} reply=0 delayed=False", self.journal_text())

    def test_rejected_or_unknown_add_is_recorded_and_never_replayed(self):
        for exc in (redis.ResponseError("WRONGTYPE"), redis.TimeoutError("read timeout")):
            with self.subTest(error=exc):
                self.cluster.execute_command.reset_mock()
                self.cluster.execute_command.side_effect = exc
                with self.assertRaises(type(exc)) as caught:
                    self.run_step(0)
                self.assertIs(caught.exception, exc)
                self.cluster.execute_command.assert_called_once_with("BF.ADD", KEY, ITEM)
                self.assertEqual(self.model.get(KEY).version, 68)
                self.assertIn(f"BF.ADD {KEY} {ITEM} error={exc!r}", self.journal_text())

    def test_delayed_read_timeout_preserves_original_error_in_trace_and_journal(self):
        trace = self.trace()
        timeout = redis.TimeoutError("read timeout")
        self.client.parse_response.side_effect = [1, 7, {}, timeout]
        with self.assertRaises(redis.TimeoutError) as caught:
            with trace.request(self.cluster, 3) as req:
                self.run_step(9, req)
        self.assertIs(caught.exception, timeout)
        trace.finish("interrupted", interrupted=True)
        row, = json.loads(trace.path.read_text())["operations"]
        self.assertEqual(row["error"], repr(timeout))
        self.assertEqual(row["batches"][1]["commands"][0]["outcome"], "unknown")
        self.assertIn(f"BF.EXISTS {KEY} prior error={timeout!r} delayed=True", self.journal_text())
        self.assertEqual(row["before"], row["after"])
        self.assertEqual(self.client.connection.send_packed_command.call_count, 2)

    def test_positive_does_not_increment_model_generation(self):
        trace = self.trace()
        # Supply an extra reply for the erroneous EXPIRE in the old implementation.
        self.client.parse_response.side_effect = [x for reply in (1, 0, 1, 1, 1) for x in (reply, 7, {})]
        with trace.request(self.cluster, 3) as req:
            self.run_step(0, req)
        row, = trace.rows
        self.assertEqual([b["commands"][0]["cmd"] for b in row["batches"]],
                         ["EXISTS", "BF.ADD", "BF.CARD", "BF.EXISTS"])
        self.assertEqual(row["model_generation"], 1)
        self.assertEqual(row["batches"][1]["commands"][0]["outcome"], "positive")
        self.assertEqual(row["before"]["ttl"], row["after"]["ttl"])
        self.assertEqual(row["after"]["items"], ["prior", ITEM])

    def test_singleton_false_positive_preserves_real_expiry_and_membership(self):
        self.cfg.build_dir = os.environ.get("BUILD_DIR", self.cfg.build_dir)
        self.cfg.modules = ("bloom",)
        topo = ClusterTopology(self.cfg)
        self.addCleanup(topo.stop)
        for node in topo.all_nodes():
            self.addCleanup(node.stop, force_kill=True)
        topo.start()
        with topo.shards[1].primary.connect() as primary, topo.connect_cluster() as cluster:
            self.cluster = cluster
            # This pair collides on the current BF format with a single inserted item.
            primary.execute_command("BF.RESERVE", KEY, 0.5, 10, "NONSCALING")
            self.assertEqual(primary.execute_command("BF.ADD", KEY, "prior680"), 1)
            self.assertEqual(primary.execute_command("BF.EXISTS", KEY, ITEM), 1)
            self.assertTrue(primary.pexpire(KEY, 180000))
            expiry = primary.pexpiretime(KEY)
            self.assertEqual(primary.wait(1, 2000), 1)
            self.model.put(KEY, "bf", "vol", 68, ttl_deadline=expiry / 1000, meta={"items": ["prior680"]})
            trace = OutageTrace(topo, self.model, 1)
            for choice in (0, 9):
                with trace.request(cluster, 3) as req:
                    self.run_step(choice, req)
            self.assertEqual(primary.pexpiretime(KEY), expiry)
            self.assertEqual(self.model.get(KEY).meta["items"], ["prior680", ITEM])
            self.assertEqual(trace.rows[0]["batches"][1]["commands"][0]["reply"], 0)
            self.assertEqual([b["commands"][0]["cmd"] for b in trace.rows[1]["batches"]],
                             ["EXISTS", "BF.EXISTS", "BF.EXISTS"])
            # No outage was injected. Inspect both nodes without claiming a completed fault window.
            after = trace.snapshot({KEY})
            self.assertEqual(len(after), 2)
            for node in after:
                self.assertEqual(node["keys"][KEY]["card"], 1)
                self.assertEqual(node["keys"][KEY]["hits"], [1, 1])
