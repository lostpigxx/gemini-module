"""Exercise migration recovery against six real Valkey nodes without Gemini modules."""

import random
import unittest
from unittest.mock import patch

import redis

from .chaos.engine import ChaosEngine
from .cluster_topology import ClusterTopology
from .config import preset_config
from .migration_recovery import recover_slots, verify_recovered_records
from .shadow.model import OpJournal, ShadowModel
from .workload.runner import LatencyTracker, WorkerPool


KEY = "hidx:gold:20"
SLOT = 10711


class MigrationRecoveryTests(unittest.TestCase):
    def setUp(self):
        cfg = preset_config("smoke")
        cfg.modules = ()
        cfg.sanitizer = "none"
        self.topo = ClusterTopology(cfg)
        self.addCleanup(self.stop_nodes)
        self.topo.start()
        self.shadow = ShadowModel()
        journal = OpJournal()
        pool = WorkerPool(cfg, self.topo, self.shadow, journal, LatencyTracker())
        self.engine = ChaosEngine(cfg, self.topo, self.shadow, journal, pool, random.Random(1))
        with self.topo.shards[1].primary.connect() as client:
            self.assertEqual(client.execute_command("CLUSTER", "KEYSLOT", KEY), SLOT)
            client.hset(KEY, mapping={"_k": KEY, "_v": 7})
            self.assertEqual(client.wait(1, 2000), 1)
        self.shadow.put(KEY, "hash_idx", "gold", 7)

    def stop_nodes(self):
        for node in self.topo.all_nodes():
            node.stop(force_kill=True)
        self.topo.stop()

    def test_failover_after_migrate_before_owner_change(self):
        before = self.shadow.get(KEY)
        failover = self.topo.failover_shard

        def kill(*args, **kwargs):
            # Only this native control drains replication before SIGKILL.
            self.assertTrue(self.topo.wait_converged(10))
            self.assertEqual(self.topo.slot_owner_shard(SLOT), 1)
            for shard in self.topo.shards:
                for node in (shard.primary, shard.replica):
                    with node.connect() as client:
                        keys = client.execute_command("CLUSTER", "GETKEYSINSLOT", SLOT, 10)
                        self.assertEqual(keys, [KEY.encode()] if shard.shard_id == 2 else [])
            return failover(*args, **kwargs)

        with patch.object(self.topo, "failover_shard", kill):
            report = self.engine.run_phase("P_cluster_migrate_kill", 1)
        self.assertIn("interrupted_slot=10711, batch=1", report)
        self.assertIn("returned=1", report)
        with self.topo.connect_cluster() as client:
            self.assertEqual(client.hget(KEY, "_v"), b"7")
        self.assertEqual(self.shadow.get(KEY), before)
        owner = self.topo.slot_owner_shard(SLOT)
        self.assertEqual(owner, 1)
        for shard in self.topo.shards:
            for node in (shard.primary, shard.replica):
                with node.connect() as client:
                    keys = client.execute_command("CLUSTER", "GETKEYSINSLOT", SLOT, 10)
                    self.assertEqual(keys, [KEY.encode()] if shard.shard_id == owner else [])

    def prepare(self):
        src, dst = self.topo.shards[1:]
        self.source = self.enter_client(src.primary)
        self.target = self.enter_client(dst.primary)
        self.target.execute_command("CLUSTER", "SETSLOT", SLOT, "IMPORTING", src.primary_id)
        self.source.execute_command("CLUSTER", "SETSLOT", SLOT, "MIGRATING", dst.primary_id)

    def enter_client(self, node):
        client = node.connect()
        self.addCleanup(client.close)
        return client

    def test_cancel_then_complete(self):
        self.prepare()
        plan, = recover_slots(self.topo, [SLOT], 1, 2)
        self.assertEqual((plan.owner, len(plan.misplaced)), (1, 0))
        self.assertEqual(self.source.hget(KEY, "_v"), b"7")
        self.assertEqual(self.topo.migrate_slot(SLOT, 1, 2), 1)
        plan, = recover_slots(self.topo, [SLOT], 1, 2)
        self.assertEqual((plan.owner, len(plan.misplaced)), (2, 0))
        self.assertEqual(self.target.hget(KEY, "_v"), b"7")

    def test_partial_binary_move_retains_expiry_and_unmoved_value(self):
        binary = b"{hidx:gold:20}\xff\0"
        src, dst = self.topo.shards[1:]
        with src.primary.connect() as client:
            client.set(binary, b"\xff\x01", px=180000)
            expiry = client.pexpiretime(binary)
        self.prepare()
        self.source.execute_command("MIGRATE", "127.0.0.1", dst.primary.port, "", 0, 5000, "KEYS", binary)
        plan, = recover_slots(self.topo, [SLOT], 1, 2)
        self.assertEqual(plan.misplaced, {binary})
        self.assertEqual(self.source.get(binary), b"\xff\x01")
        self.assertLess(abs(self.source.pexpiretime(binary) - expiry), 100)
        self.assertEqual(self.source.hget(KEY, "_v"), b"7")
        again, = recover_slots(self.topo, [SLOT], 1, 2)
        self.assertFalse(again.misplaced)

    def test_conflicting_values_are_never_replaced(self):
        self.prepare()
        self.target.execute_command("ASKING")
        self.target.hset(KEY, mapping={"_v": 99})
        with self.assertRaisesRegex(redis.ResponseError, "BUSYKEY"):
            self.topo.migrate_slot(SLOT, 1, 2)
        with self.assertRaisesRegex(AssertionError, "conflicting copies"):
            recover_slots(self.topo, [SLOT], 1, 2)
        self.assertEqual(self.source.hget(KEY, "_v"), b"7")
        self.target.execute_command("ASKING")
        self.assertEqual(self.target.hget(KEY, "_v"), b"99")

    def test_uncertain_ownership_or_replication_blocks_changes(self):
        self.prepare()
        execute = redis.Redis.execute_command
        changes = []

        def disagree(client, *args, **kwargs):
            if args[:2] == ("CLUSTER", "SETSLOT"):
                changes.append(args)
            result = execute(client, *args, **kwargs)
            if args[:2] == ("CLUSTER", "SLOTS") and client.connection.port == self.topo.shards[0].replica.port:
                for row in result:
                    if row[0] <= SLOT <= row[1]:
                        row[2][2] = b"unknown"
            return result

        with patch.object(redis.Redis, "execute_command", disagree):
            with self.assertRaisesRegex(AssertionError, "inconsistent owners"):
                recover_slots(self.topo, [SLOT], 1, 2)
            with patch.object(self.topo, "wait_converged", return_value=False):
                with self.assertRaisesRegex(AssertionError, "did not converge"):
                    recover_slots(self.topo, [SLOT], 1, 2)
            with self.assertRaisesRegex(AssertionError, "unexpected"):
                recover_slots(self.topo, [SLOT], 0, 2)
        self.assertEqual(changes, [])

    def test_missing_or_rolled_back_data_never_rebases_model(self):
        before = self.shadow.get(KEY)
        plans = recover_slots(self.topo, [SLOT], 1, 2)
        with self.topo.shards[1].primary.connect() as client:
            client.hset(KEY, "_v", 6)
            with self.assertRaisesRegex(AssertionError, "HASH mismatch"):
                verify_recovered_records(self.topo, self.shadow, plans)
            client.delete(KEY)
            with self.assertRaisesRegex(AssertionError, "Gold HASH key missing"):
                verify_recovered_records(self.topo, self.shadow, plans)
        self.assertEqual(self.shadow.get(KEY), before)
        with self.assertRaisesRegex(AssertionError, "no successful MIGRATE"):
            self.topo.migrate_slot(SLOT, 1, 2, interrupt_after_batch=True)

    def test_unknown_migrate_reply_stops_recovery_without_retry(self):
        self.topo.migrate_slot(SLOT, 1, 2, interrupt_after_batch=True)
        execute = redis.Redis.execute_command
        attempts = []

        def disconnect(client, *args, **kwargs):
            result = execute(client, *args, **kwargs)
            if args[0] == "MIGRATE":
                attempts.append(args)
                raise redis.ConnectionError("lost reply")
            return result

        with patch.object(redis.Redis, "execute_command", disconnect):
            with self.assertRaisesRegex(redis.ConnectionError, "lost reply"):
                recover_slots(self.topo, [SLOT], 1, 2)
        self.assertEqual(len(attempts), 1)
        self.assertNotIn("REPLACE", attempts[0])
        # A fresh inspection should only need to close the stale marker.
        plan, = recover_slots(self.topo, [SLOT], 1, 2)
        self.assertFalse(plan.misplaced)
        with self.topo.shards[1].primary.connect() as client:
            self.assertEqual(client.hget(KEY, "_v"), b"7")

    def test_unresolved_marker_or_missed_cut_does_not_pass(self):
        self.prepare()
        with self.assertRaisesRegex(AssertionError, "did not confirm"):
            recover_slots(self.topo, [SLOT], 1, 2, interrupted=SLOT)
        execute = redis.Redis.execute_command

        def skip_stable(client, *args, **kwargs):
            if args == ("CLUSTER", "SETSLOT", SLOT, "STABLE"):
                return b"OK"
            return execute(client, *args, **kwargs)

        with patch.object(redis.Redis, "execute_command", skip_stable):
            with self.assertRaisesRegex(AssertionError, "unexpected migration state"):
                recover_slots(self.topo, [SLOT], 1, 2)
