"""Regression tests for partial replies, shadow transitions and the single-module control."""

import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import MagicMock, Mock, patch

import redis

from .config import preset_config
from .outage_probe import KEYS, check, control, issue
from .outage_trace import OutageTrace, outcome
from .shadow.model import OpJournal, ShadowModel, digest_obj, make_json_doc
from .workload.json_wl import step_json
from .workload.search_wl import step_search_write


class OutageTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        topo = MagicMock()
        topo.cfg.report_dir = tmp.name
        topo.cfg.seed = 20261229
        topo.shards = [Mock()]
        topo.shards[0].primary.port = 23456
        self.shadow = ShadowModel()
        with patch.object(OutageTrace, "snapshot", return_value=[]):
            self.trace = OutageTrace(topo, self.shadow, 0)
        self.cluster = Mock()
        self.cluster.get_node_from_key.return_value.port = 23456
        self.node = self.cluster.get_redis_connection.return_value
        self.client = self.node.client.return_value
        self.key = "json:vol:77"

    def test_disconnect_at_checkout_preserves_error_and_partial_trace(self):
        error = redis.ConnectionError("socket unavailable")
        self.node.client.side_effect = error
        with self.assertRaises(redis.ConnectionError) as caught:
            with self.trace.request(self.cluster, 0) as trace:
                trace.bind(self.key)
        self.assertIs(caught.exception, error)
        self.trace.finish("interrupted", interrupted=True)
        data = json.loads(Path(self.trace.path).read_text())
        self.assertEqual(data["operations"][0]["error"], repr(error))
        self.assertEqual(data["operations"][0]["batches"], [])
        self.assertNotIn("after", data)

    def test_control_keeps_acknowledged_prefix_across_disconnect(self):
        self.client.parse_response.side_effect = [17, b"OK", redis.ConnectionError("reset")]
        row = issue(self.client, [self.key], 3, True)
        self.assertEqual(row["outcomes"], ["success", "unknown"])
        self.assertEqual(len(row["received_ns"]), 2)
        self.assertNotIn("wait", row)
        self.client.connection.send_packed_command.assert_called_once()

    def run_json(self, action):
        key = "json:gold:0"
        self.shadow.put(key, "json", "gold", 1, digest=digest_obj(make_json_doc(key, 1)))
        rng = Mock()
        rng.random.return_value = 0.9  # plain JSON, no deep nesting
        rng.randrange.side_effect = [0, action]  # key index, operation
        rng.randint.return_value = 2
        with self.trace.request(self.cluster, 0) as trace:
            return step_json(self.cluster, preset_config("smoke"), self.shadow, OpJournal(), rng, 0, 4, trace)

    def test_json_success_survives_missing_diagnostics(self):
        timeout = redis.TimeoutError("late INFO")
        reset = redis.ConnectionError("no CLIENT ID")
        denied = redis.ResponseError("not allowed")
        info = {"role": "master"}
        for tail, errors, client, replication, disconnects in [
            ([13, info], {}, 13, info, 0),
            ([13, timeout], {"replication": repr(timeout)}, 13, None, 1),
            ([reset], {"client": repr(reset), "replication": "unread"}, None, None, 1),
            ([denied, info], {"client": repr(denied)}, None, info, 0),
            ([13, denied], {"replication": repr(denied)}, 13, None, 0),
        ]:
            with self.subTest(tail=tail):
                self.client.reset_mock()
                self.client.parse_response.side_effect = [b"OK", *tail]
                self.assertEqual(self.run_json(0), "json.set")
                row = self.trace.rows[-1]
                batch, = row["batches"]
                self.assertEqual(row["key"], "json:gold:0")
                self.assertEqual(row["before"]["version"], 1)
                self.assertEqual(row["after"]["version"], 2)
                self.assertEqual(row["after"]["digest"], digest_obj(make_json_doc(row["key"], 2)))
                self.assertNotIn("error", row)
                self.assertNotIn("unknown", batch)
                self.assertEqual(batch["commands"][0]["outcome"], "success")
                self.assertEqual(batch.get("diagnostic_errors", {}), errors)
                self.assertEqual(batch.get("client"), client)
                self.assertEqual(batch.get("replication"), replication)
                self.client.connection.send_packed_command.assert_called_once()
                self.assertEqual(self.client.connection.disconnect.call_count, disconnects)

    def test_json_pipeline_after_diagnostic_disconnect_uses_its_own_connection_id(self):
        doc = make_json_doc("json:gold:0", 1)
        self.client.parse_response.side_effect = [
            json.dumps([doc]).encode(), 13, redis.ConnectionError("lost INFO"),
            json.dumps([doc["price"] + 2]).encode(), b"OK", [int(not doc["flag"])], [3], [3],
            21, redis.TimeoutError("late INFO"),
        ]
        self.assertEqual(self.run_json(3), "json.multi_mutate")
        row = self.trace.rows[-1]
        self.assertEqual(row["after"]["version"], 2)
        self.assertEqual([b["client"] for b in row["batches"]], [13, 21])
        self.assertEqual([len(b["commands"]) for b in row["batches"]], [1, 5])
        self.assertEqual(self.client.connection.send_packed_command.call_count, 2)
        self.assertEqual(self.client.connection.disconnect.call_count, 2)

    def test_pipeline_returns_all_business_results_when_client_id_times_out(self):
        self.client.parse_response.side_effect = [b"OK", [1], redis.TimeoutError("late CLIENT ID")]
        with self.trace.request(self.cluster, 0) as trace:
            pipe = trace.bind(self.key).pipeline(transaction=False)
            pipe.execute_command("JSON.SET", self.key, "$._v", "2")
            pipe.execute_command("JSON.TOGGLE", self.key, "$.flag")
            self.assertEqual(pipe.execute(), [b"OK", [1]])
        self.client.connection.send_packed_command.assert_called_once()
        self.client.connection.disconnect.assert_called_once()

    def test_business_error_precedes_diagnostic_disconnect(self):
        rejected = redis.ResponseError("rejected write")
        self.client.parse_response.side_effect = [rejected, redis.ConnectionError("lost CLIENT ID")]
        with self.assertRaises(redis.ResponseError) as caught:
            self.run_json(0)
        self.assertIs(caught.exception, rejected)
        row = self.trace.rows[-1]
        self.assertEqual(row["before"], row["after"])
        self.assertEqual(row["error"], repr(rejected))
        self.assertEqual(row["batches"][0]["commands"][0]["outcome"], "rejected")
        self.assertIn("client", row["batches"][0]["diagnostic_errors"])
        self.client.connection.send_packed_command.assert_called_once()

    def test_partial_pipeline_preserves_prefix_and_never_replays(self):
        self.shadow.put(self.key, "json", "vol", 1)
        self.client.parse_response.side_effect = [b"[4]", b"OK", redis.TimeoutError("no reply")]
        with self.assertRaises(redis.TimeoutError):
            with self.trace.request(self.cluster, 0) as trace:
                pipe = trace.bind(self.key).pipeline(transaction=False)
                pipe.execute_command("JSON.NUMINCRBY", self.key, "$.price", "1")
                pipe.execute_command("JSON.SET", self.key, "$._v", "2")
                pipe.execute_command("JSON.TOGGLE", self.key, "$.flag")
                pipe.execute_command("JSON.ARRTRIM", self.key, "$.tags", "0", "3")
                pipe.execute()
        self.client.connection.send_packed_command.assert_called_once()
        self.client.connection.disconnect.assert_called_once()
        row = self.trace.rows[0]
        statuses = [c["outcome"] for c in row["batches"][0]["commands"]]
        self.assertEqual(statuses, ["success", "success", "unknown", "unknown"])
        self.assertEqual(row["before"], row["after"])

    def test_error_reply_does_not_hide_later_success(self):
        self.client.parse_response.side_effect = [redis.ResponseError("bad path"), [1], 13, {"role": "master"}]
        with self.assertRaisesRegex(redis.ResponseError, "bad path"):
            with self.trace.request(self.cluster, 0) as trace:
                pipe = trace.bind(self.key).pipeline(transaction=False)
                pipe.execute_command("JSON.SET", self.key, "$.x", "2")
                pipe.execute_command("JSON.TOGGLE", self.key, "$.flag")
                pipe.execute()
        batch = self.trace.rows[0]["batches"][0]
        self.assertEqual([c["outcome"] for c in batch["commands"]], ["rejected", "success"])
        self.assertEqual(batch["client"], 13)

    def test_wait_zero_is_not_a_rejection_and_reply_checks_both_client_ids(self):
        self.client.parse_response.side_effect = [11, b"OK", 3, {}, 0, 11]
        row = issue(self.client, [self.key], 3, True)
        self.assertEqual(row["wait"], 0)
        self.assertEqual(row["outcomes"], ["success", "success"])
        self.assertEqual(len(check([self.key], [row], {self.key: 2, control(self.key): 2})), 2)
        self.client.parse_response.side_effect = [11, b"OK", 3, {}, 1, 12]
        with self.assertRaisesRegex(AssertionError, "CLIENT ID"):
            issue(self.client, [self.key], 3, True)

    def test_bf_membership_and_nonnegative_cms_lower_bound(self):
        self.assertEqual(outcome("BF.ADD", 0), "positive")
        self.assertEqual(outcome("BF.ADD", 1), "inserted")
        self.assertEqual(outcome("CMS.INCRBY", []), "unexpected")
        self.assertEqual(outcome("CMS.INCRBY", redis.TimeoutError()), "unknown")
        bf, cms = KEYS["bloom"]
        rows = [dict(seq=1, replies=[1, 1, [3], 1]), dict(seq=2, replies=[0, 2, [6], 2])]
        data = {bf: [], cms: 6, control(bf): 2, control(cms): 2}
        self.assertEqual(check([bf, cms], rows, data), [])
        data[cms] = 5
        data[bf] = [1]
        self.assertEqual(check([bf, cms], rows, data), ["BF missing items [1]", "CMS 5 < 6"])

    def test_hash_overwrite_keeps_zero_reply_and_new_version(self):
        key = "hidx:gold:12"
        self.shadow.put(key, "hash_idx", "gold", 13)
        self.client.parse_response.side_effect = [0, 17, {"role": "master"}]
        rng = Mock()
        rng.randrange.side_effect = [0, 3]
        with self.trace.request(self.cluster, 0) as trace:
            step_search_write(self.cluster, preset_config("smoke"), self.shadow, OpJournal(), rng, 0, 4, trace=trace)
        row, = self.trace.rows
        self.assertEqual(row["key"], key)
        self.assertEqual(row["before"]["version"], 13)
        self.assertEqual(row["after"]["version"], 14)
        self.assertEqual(row["batches"][0]["commands"], [
            {"cmd": "HSET", "reply": 0, "outcome": "success", "version": 14}
        ])
