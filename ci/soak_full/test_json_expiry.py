"""Root replacement clears expiry, including via Lua. Child writes keep it."""

import json
import os
import tempfile
import unittest
from unittest.mock import Mock

import redis

from .cluster_topology import ClusterTopology
from .config import preset_config
from .outage_trace import OutageTrace
from .shadow.model import OpJournal, ShadowModel, digest_obj, make_json_doc
from .workload.json_wl import step_json


class JSONExpiryTests(unittest.TestCase):
    def setUp(self):
        self.cfg = preset_config("smoke")
        self.cfg.build_dir = os.environ.get("BUILD_DIR", self.cfg.build_dir)
        self.cfg.modules = ("json",)
        self.cfg.sanitizer = "none"
        self.model = ShadowModel()

    def write(self, client, indexed, action, trace=None):
        rng = Mock()
        rng.random.return_value = 0.1 if indexed else 0.9
        rng.randrange.side_effect = [21, action]  # worker 1 of 4 selects index 85
        rng.randint.return_value = 120 if action == 0 else 1
        return step_json(client, self.cfg, self.model, OpJournal(), rng, 1, 4, trace=trace)

    def test_replacements_do_not_inherit_or_refresh_expiry(self):
        for indexed, key in [(True, "jidx:vol:85"), (False, "json:vol:85")]:
            for action in (0, 5):
                with self.subTest(key=key, action=action):
                    self.model.delete(key)
                    client = Mock()
                    client.execute_command.return_value = client.eval.return_value = b"OK"
                    client.expire.return_value = True
                    self.write(client, indexed, 0)
                    self.assertGreater(self.model.get(key).ttl_deadline, 0)
                    self.write(client, indexed, action)
                    self.assertEqual(self.model.get(key).ttl_deadline, 0)
                    self.write(client, indexed, 0)
                    client.expire.assert_called_once_with(key, 120)

    def test_expire_after_creation_records_only_confirmed_deadlines(self):
        key = "jidx:vol:85"
        client = Mock()
        client.execute_command.return_value = b"OK"
        client.expire.return_value = False
        self.write(client, True, 0)
        self.assertIsNone(self.model.get(key))
        client.expire.side_effect = redis.TimeoutError("lost reply")
        with self.assertRaises(redis.TimeoutError):
            self.write(client, True, 0)
        self.assertEqual(self.model.get(key).version, 1)
        self.assertEqual(self.model.get(key).ttl_deadline, 0)

    def test_failed_root_write_keeps_previous_model(self):
        key = "jidx:vol:85"
        self.model.put(key, "json_idx", "vol", 20, ttl_deadline=12345)
        before = self.model.get(key)
        for action in (0, 5):
            client = Mock()
            client.execute_command.side_effect = client.eval.side_effect = redis.ResponseError("rejected")
            with self.assertRaises(redis.ResponseError):
                self.write(client, True, action)
            self.assertEqual(self.model.get(key), before)

    def test_live_cluster_and_trace_agree_on_expiration(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.cfg.report_dir = tmp.name
        topo = ClusterTopology(self.cfg)
        self.addCleanup(topo.stop)
        for node in topo.all_nodes():
            self.addCleanup(node.stop, force_kill=True)
        topo.start()
        key = "jidx:vol:85"
        shard = topo.shards[1]
        doc = make_json_doc(key, 20)
        with topo.connect_cluster() as rc, shard.primary.connect() as owner:
            for action in (0, 5, 3, 4):
                with self.subTest(action=action):
                    self.assertEqual(owner.execute_command("JSON.SET", key, "$", json.dumps(doc)), b"OK")
                    self.assertTrue(owner.pexpire(key, 180000))
                    deadline = owner.pexpiretime(key)
                    self.assertEqual(owner.wait(1, 2000), 1)
                    self.model.put(key, "json_idx", "vol", 20, ttl_deadline=deadline / 1000, digest=digest_obj(doc))
                    trace = OutageTrace(topo, self.model, 1)
                    with trace.request(rc, 1) as req:
                        self.write(rc, True, action, req)
                    self.assertTrue(topo.wait_converged(15))
                    expected = -1 if action in (0, 5) else deadline
                    for node in (shard.primary, shard.replica):
                        with node.connect() as c:
                            c.execute_command("READONLY")
                            self.assertEqual(c.pexpiretime(key), expected)
                            value, = json.loads(c.execute_command("JSON.GET", key, "$"))
                            self.assertEqual(value["_v"], 21)
                            self.assertEqual(digest_obj(value), self.model.get(key).digest)
                    row, = trace.rows
                    self.assertEqual(row["before"]["ttl"], deadline / 1000)
                    self.assertEqual(row["after"]["ttl"], max(0, expected) / 1000)
