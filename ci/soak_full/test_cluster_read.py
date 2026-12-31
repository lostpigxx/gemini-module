"""Exercise coordinator selection and redis-py disconnects on both Cluster read paths."""

import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

import redis

from .cluster_topology import ClusterTopology
from .config import preset_config
from .shadow.model import OpJournal, ShadowModel
from .workload.runner import LatencyTracker, WorkerPool
from .workload.search_wl import step_cluster_search_read, step_search_read


class ClusterReadTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cfg = preset_config("smoke")
        cfg.modules = ("search",)
        cfg.sanitizer = "none"
        cls.topo = ClusterTopology(cfg)
        cls.addClassCleanup(cls.stop_nodes)
        cls.topo.start()
        with cls.topo.shards[1].primary.connect() as client:
            client.execute_command("FT.CREATE", "idx_h", "ON", "HASH", "PREFIX", "1", "hidx:", "SCHEMA", "cat", "TAG")
            client.hset("hidx:gold:20", "cat", "test")  # Slot 10711 on the shard that will change roles.
            if client.wait(1, 2000) != 1:
                raise AssertionError("replica did not acknowledge seed tag")

    @classmethod
    def stop_nodes(cls):
        for node in cls.topo.all_nodes():
            node.stop(force_kill=True)
        cls.topo.stop()

    def run_read(self, mixed, read, *, disruption=False):
        pool = WorkerPool(self.topo.cfg, self.topo, ShadowModel(), OpJournal(), LatencyTracker())
        pool.allow_transient_disconnect = disruption

        def once(clients):
            pool._stop_evt.set()
            return read(clients)

        if mixed:
            with patch.object(pool, "_mixed_step", side_effect=lambda rc, rng, wid, clients: once(clients)):
                pool._cluster_write_worker(1)
        else:
            with patch("ci.soak_full.workload.runner.step_cluster_search_read", side_effect=lambda cs, *args: once(cs)):
                pool._cluster_search_worker(1)
        return pool

    @staticmethod
    def tagvals(clients):
        return clients[1].execute_command("FT.TAGVALS", "idx_h", "cat")

    def test_lost_response_is_not_replayed_on_the_restarted_coordinator(self):
        for mixed in (True, False):
            with self.subTest(mixed=mixed):
                ports = []
                original = redis.Redis.parse_response

                def lose_reply(client, conn, command, **kwargs):
                    result = original(client, conn, command, **kwargs)
                    if command == "FT.TAGVALS":
                        ports.append(conn.port)
                        if len(ports) == 1:
                            self.topo.failover_shard(1, use_kill9=True)
                            raise redis.ConnectionError("lost response across failover")
                    return result

                old = self.topo.shards[1].primary.port
                with patch.object(redis.Redis, "parse_response", lose_reply):
                    pool = self.run_read(mixed, self.tagvals, disruption=True)
                self.assertNotEqual(self.topo.shards[1].primary.port, old)
                self.assertEqual(ports, [old])
                self.assertIsNone(pool.fatal_error)
                self.assertEqual(pool.latencies.total_ops(), 0)
                self.assertEqual(sum(pool.latencies.error_counts().values()), 1)
                with tempfile.TemporaryDirectory() as tmp:
                    log = Path(tmp) / "journal"
                    pool.journal.dump(log)
                    failure = log.read_text()
                self.assertIn(f"FT.TAGVALS port={old} start_ns=", failure)
                self.assertIn("end_ns=", failure)
                self.assertIn("disruption=True error=ConnectionError", failure)
                with self.topo.shards[1].primary.connect() as recovered:
                    self.assertEqual(recovered.execute_command("FT.TAGVALS", "idx_h", "cat"), [b"test"])

    def test_role_change_between_commands_does_not_send_to_old_port(self):
        def read(clients):
            rng = Mock()
            rng.randrange.return_value = 6  # FT.TAGVALS, then FT.SUGGET
            return step_search_read(clients[1], self.topo.cfg, rng)

        original = redis.Redis.parse_response
        commands = []
        primaries = self.topo.primary_nodes()

        def change_role(client, conn, command, **kwargs):
            result = original(client, conn, command, **kwargs)
            if command.startswith("FT."):
                commands.append(command)
                if command == "FT.TAGVALS":
                    primaries[1] = self.topo.shards[1].replica
            return result

        with patch.object(self.topo, "primary_nodes", side_effect=lambda: list(primaries)), \
                patch.object(redis.Redis, "parse_response", change_role):
            pool = self.run_read(True, read, disruption=True)
        self.assertEqual(commands, ["FT.TAGVALS"])
        self.assertIsNone(pool.fatal_error)
        self.assertEqual(pool.latencies.total_ops(), 0)

    def test_endpoint_errors_always_fail_and_healthy_reads_cannot_hide_timeouts(self):
        for mixed in (True, False):
            for error, disruption in (
                (redis.ResponseError("cluster shard RPC endpoint not ready (23ebc3ef)"), True),
                (redis.ResponseError("cluster shard RPC endpoint not ready (23ebc3ef)"), False),
                (redis.ConnectionError("lost connection"), False),
                (redis.TimeoutError("timed out"), False),
            ):
                with self.subTest(mixed=mixed, error=error, disruption=disruption):
                    original = redis.Redis.parse_response
                    attempts = []

                    def fail(client, conn, command, **kwargs):
                        result = original(client, conn, command, **kwargs)
                        if command == "FT.TAGVALS":
                            attempts.append(conn.port)
                            raise error
                        return result

                    with patch.object(redis.Redis, "parse_response", fail):
                        pool = self.run_read(mixed, self.tagvals, disruption=disruption)
                    self.assertEqual(attempts, [self.topo.shards[1].primary.port])
                    self.assertIsNotNone(pool.fatal_error)
                    self.assertIs(pool.fatal_error[1], error)

    def test_cursor_cleanup_propagates_rpc_errors(self):
        readers = [Mock(), Mock(), Mock()]
        readers[0].execute_command.return_value = [[], 10]
        readers[1].execute_command.return_value = [[], 11]
        readers[2].execute_command.side_effect = redis.ResponseError("cluster shard RPC endpoint not ready (23ebc3ef)")
        rng = Mock()
        rng.randrange.side_effect = [0, 5]
        with self.assertRaisesRegex(redis.ResponseError, "RPC endpoint"):
            step_cluster_search_read(readers, self.topo.cfg, rng)
