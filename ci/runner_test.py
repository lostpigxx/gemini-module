"""Regression checks for CI false positives and isolation. No live server required."""
from contextlib import ExitStack
import errno
import importlib
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import MagicMock, Mock, call, patch

import all_modules_atomic_slot_migration_test as asm
import bitmap_soak_test as bitmap
import bloom_migrate_test as migration
import bloom_soak_test as bloom
import crdt_soak_test as crdt
import graph_soak_test as graph
import json_soak_test as json_soak
import linux_combined_chaos_test as chaos
import queue_soak_test as queue
import ratelimit_soak_test as ratelimit
import timeseries_soak_test as timeseries
import redis
import search_cluster_soak_test as cluster
import search_eviction_oom_test as eviction
import search_ha_multimodule_test as ha
import search_p0_regression_test as p0
import search_soak_test as search
from cluster_helpers import bus_port, cluster_ports, paused_node
from linux_combined_chaos_test import expected_read_error, verify_write_recovery, write_live_hash
from persistence import RedisPersistence, bgsave, rewrite_aof, wait_persistence
from search_checks import check_groups, check_hits
from soak_resp import RespError, renew_lease
from soak_server import SoakServer, startup_deadline
from valkey_runtime import require_runtime


with patch.object(sys, "path", [str(Path(__file__).resolve().parents[1] / "tools/crdt-syncer/tests"), *sys.path]):
    import mq_soak_test as mq


class RunnerTest(unittest.TestCase):
    def test_valkey_runtime_pin(self):
        current = "Valkey server v=9.1.5 sha=00000000:0 malloc=jemalloc-5.3.0"
        require_runtime(current)
        for token in ("9.1.1", "9.1.4", "9.1.50", "9.1.5-rc1", "9.2.0"):
            with self.subTest(token=token), self.assertRaisesRegex(ValueError, "9.1.5"):
                require_runtime(current.replace("9.1.5", token))
        with self.assertRaises(ValueError):
            require_runtime(current.replace("Valkey", "Redis"))

    def test_partial_bench_rejects_old_or_unknown_runtime(self):
        from head_to_head_bench import load_previous_results
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "results.json"
            for previous in ("{}", '{"environment":{"valkey_server":"Valkey server v=9.1.1 sha=old"}}'):
                path.write_text(previous)
                with self.assertRaisesRegex(ValueError, "full benchmark"):
                    load_previous_results(path)
                self.assertEqual(path.read_text(), previous)
            path.write_text('{"environment":{"valkey_server":"Valkey server v=9.1.5 sha=ok"},"graph":{"n":1}}')
            self.assertEqual(load_previous_results(path)["graph"], {"n": 1})

    def test_mq_replica_timeout_prevents_promotion(self):
        primary, replica = Mock(), Mock()
        primary.client.return_value.execute.return_value = b"master_repl_offset:42\r\n"
        site = mq.Site("dc1", primary)
        with patch.object(crdt.time, "time", side_effect=[0, 6]):
            with self.assertRaisesRegex(RuntimeError, "did not catch up"):
                mq.promote_replica(site, replica)
        replica.client.assert_not_called()
        self.assertIs(site.primary, primary)

    def test_mq_promotion_keeps_old_primary_fenced_until_rerouted(self):
        primary, replica = Mock(), Mock()
        site = mq.Site("dc1", primary)

        def require_paused(*args, **kwargs):
            self.assertFalse(site.is_open)
            self.assertIs(site.primary, primary)

        replica.client.return_value.execute.side_effect = require_paused
        with patch.object(mq, "wait_replica_caught_up", side_effect=require_paused) as wait:
            mq.promote_replica(site, replica)
        wait.assert_called_once_with(primary, replica, timeout=5.0)
        replica.client.return_value.execute.assert_called_once_with("REPLICAOF", "NO", "ONE")
        self.assertIs(site.primary, replica)
        self.assertTrue(site.is_open)

    def test_mq_counter_ack_is_counted_before_handoff(self):
        site = crdt.Site("dc1", Mock(port=4321, generation=1))
        stop, expected = threading.Event(), {}
        client = Mock(port=4321)

        def ack(*args):
            stop.set()
            self.assertEqual(site.inflight, 1)
            self.assertEqual(args[0], "CRDT.COUNTER.INCRBY")

        client.execute.side_effect = ack
        with patch.object(mq, "RespClient", return_value=client), patch.object(mq.random, "Random") as rng:
            rng.return_value.randrange.return_value = 15
            rng.return_value.randint.return_value = 6
            self.assertEqual(mq.writer_loop(site, 1, stop, expected, threading.Lock()), 1)
        self.assertEqual(expected, {"k:15": 6})
        self.assertEqual(site.inflight, 0)

    def test_replica_replay_requires_incremental_aof_before_rejoin(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(asm, "start_node") as start:
            (Path(tmp) / "appendonlydir").mkdir()
            with self.assertRaisesRegex(AssertionError, "incremental AOF is empty"):
                asm.verify_replica_aof(10000, tmp, [], [], ["k"], {"k": b"digest"})
            start.assert_not_called()

    def test_cutover_requires_fresh_queries_from_every_worker(self):
        queries = asm.CutoverQueries([10000, 10001], 46)
        # Old traffic, even from every worker, cannot satisfy a new phase.
        for key in queries.counts:
            queries.counts[key] = 100
        with self.assertRaisesRegex(AssertionError, "missing query traffic"):
            queries.require_traffic("streaming", timeout=0)
        stuck = Mock()
        stuck.is_alive.return_value = True
        queries.threads = [stuck]
        with self.assertRaisesRegex(AssertionError, "Stuck query worker"):
            with queries:
                pass

    def test_takeover_requires_matching_slot_replica_and_ddl_views(self):
        def client(moved=True, upstream="B2", search_role=b"replica", offset=42, replid="id", link="up"):
            a_slots = "8192-13361 13363-16383" if moved else "8192-16383"
            b2_slots = "0-8191 13362" if moved else "0-8191"
            nodes = (
                f"A ip master - 0 0 1 connected {a_slots}\n"
                f"B ip myself,slave {upstream} 0 0 4 connected\n"
                f"B2 ip master - 0 0 4 connected {b2_slots}\n"
            )
            roles = {b"A": b"master", b"B": search_role, b"B2": b"master"}
            search = [[b"node_id", key, b"role", role] for key, role in roles.items()]
            replies = {("CLUSTER", "NODES"): nodes.encode(), ("FT._DEBUG", "CLUSTER"): [b"nodes", search]}
            c = Mock()
            c.execute_command.side_effect = lambda *cmd: replies[cmd]
            c.info.return_value = dict(master_link_status=link, master_replid=replid,
                                       master_repl_offset=42, slave_repl_offset=offset)
            return c

        for observer, stale in (("B", dict(moved=False)), ("A", dict(upstream="A")),
                                ("B2", dict(search_role=b"master")), ("B", dict(offset=41)),
                                ("B", dict(replid="old")), ("B", dict(link="down"))):
            clients = {"A": client(), "B": client(), "B2": client()}
            clients[observer] = client(**stale)
            with self.subTest(observer=observer, **stale):
                with self.assertRaisesRegex(AssertionError, "DDL takeover incomplete"):
                    asm.wait_ddl_takeover(clients, 13362, "B", "B2", deadline=0)
                # Only a fraction of a polling interval remains on the original takeover clock.
                with patch.object(asm, "time") as clock:
                    clock.monotonic.side_effect = [0, 1]
                    clock.sleep.side_effect = lambda delay: clients.update({observer: client()})
                    asm.wait_ddl_takeover(clients, 13362, "B", "B2", deadline=0.01)
                    clock.sleep.assert_called_once_with(0.01)

    def test_crdt_checks_each_writer_and_propagates_exceptions(self):
        for outcome, reason in ((0, "No successful writes"), (RuntimeError("injected"), "injected")):
            stop, results = threading.Event(), {"dc1-0": 100}
            thread = threading.Thread(target=crdt.run_writer, name="dc3-1",
                                      args=(None, 0, stop, {}, threading.Lock(), results))
            with self.subTest(outcome=outcome), patch.object(crdt, "writer") as writer:
                if isinstance(outcome, Exception):
                    writer.side_effect = outcome
                else:
                    stop.set()
                    writer.return_value = outcome
                thread.start()
                with self.assertRaisesRegex(AssertionError, reason):
                    crdt.check_writers([thread], results)

    def test_bloom_chain_rejects_stale_or_missing_snapshot(self):
        client = Mock()
        for marker in (None, b"0"):
            client.get.return_value = marker
            with self.assertRaisesRegex(AssertionError, "expected snapshot 1"):
                migration.check_snapshot(client, 2)
        client.get.return_value = b"1"
        migration.check_snapshot(client, 2)

    def test_graph_requires_nonempty_exact_keys_across_restart(self):
        client = Mock()
        for expected, keys in ((set(), []), ({"g"}, []), ({"g"}, ["g", "unexpected"])):
            client.cmd.return_value = keys
            with self.subTest(keys=keys), self.assertRaisesRegex(AssertionError, "Graph key mismatch"):
                graph.check_graph_keys(client, expected)

    def test_bloom_first_write_must_succeed_for_every_scenario(self):
        for scene in bloom.SCENARIOS:
            client = Mock()
            client.execute_command.side_effect = [b"OK", redis.ResponseError("filter expansion failed")]
            with self.subTest(name=scene["name"]), patch.dict(bloom.stats), self.assertRaises(redis.ResponseError):
                bloom.run_scenario(client, scene, 1)

    def test_bloom_batch_requires_one_valid_reply_per_item(self):
        for cmd in ("BF.MADD", "BF.INSERT", "BF.MEXISTS"):
            for reply in ([], [1], [1, 2], [1, redis.ResponseError("filter expansion failed")]):
                with self.subTest(cmd=cmd, reply=reply), self.assertRaises(AssertionError):
                    bloom.check_batch(cmd, reply, 2)
        bloom.check_batch("BF.MADD", [1, 0], 2)
        with self.assertRaises(AssertionError):
            bloom.check_batch("BF.MEXISTS", [1, 0], 2)

    def test_search_rejects_missing_duplicate_and_invented_hits(self):
        for result in ([1, "a"], [2, "a", "a"], [2, "a", "ghost"],
                       {"total_results": 2, "results": [{"id": "a"}, {"id": "ghost"}]}):
            with self.subTest(result=result), self.assertRaises(AssertionError):
                check_hits(result, {"a", "b", "c"}, 2, knn=True)
        check_hits([2, b"a", b"b"], {"a", "b", "c"}, 2, knn=True)
        matches = {q: set() for q in search.TEXT_QUERIES}
        search.track_title(matches, "doc", "quickly brown redis search")
        for ids in matches.values():
            with self.assertRaises(AssertionError):
                check_hits([0], ids, 10)
        search.track_title(matches, "doc", "")
        self.assertFalse(any(matches.values()))

    def test_search_cursor_must_return_all_groups_exactly_once(self):
        expected = {"alpha": 3, "beta": 5}
        first = [{"total_results": 1, "results": [{"extra_attributes": {"cat": "alpha", "cnt": "3"}}]}, 7]
        last = [[1, ["cat", "beta", "cnt", "5"]], 0]
        read = Mock(return_value=last)
        check_groups(first, expected, read)
        read.assert_called_once_with(7)
        for bad in ([[0], 0], [[1, ["cat", "alpha", "cnt", "5"]], 0],
                    [[1, ["cat", "beta", "cnt", "4"]], 0], [[0], 7]):
            with self.subTest(bad=bad), self.assertRaises(AssertionError):
                check_groups(first, expected, Mock(return_value=bad))

    def test_live_replication_rejects_stale_index_after_field_update(self):
        client = Mock()
        client.cmd.side_effect = [["live hashdoc hnew42", "live", "1052"], [1, "h:42"], [1, "h:42"]]
        with self.assertRaisesRegex(AssertionError, "htok42"):
            ha.check_live_document(client, "h", 42)

    def test_volatile_lru_requires_written_and_evicted_keys(self):
        permanent = {f"vol:perm:{i}" for i in range(100)}
        hits = [100, *permanent]
        written = {"vol:tmp:1"}
        for live, created, delta, result in ((permanent, set(), 0, hits),
                                              (permanent | written, written, 0, hits),
                                              (permanent, written, 0, hits),
                                              (permanent, written, 1, [100] + ["vol:perm:0"] * 100)):
            with self.assertRaises(AssertionError):
                eviction.check_volatile_evictions(live, created, delta, result)
        eviction.check_volatile_evictions(permanent, written, 1, hits)

    def test_async_progress_requires_new_work_while_child_is_active(self):
        initial = dict(rdb_bgsave_in_progress=1, GeminiSearch_executor_submitted=4, GeminiSearch_executor_completed=3)
        idle = dict(initial, rdb_bgsave_in_progress=0)
        for submitted, completed, active, expected in ((4, 3, 1, False), (5, 4, 1, False),
                                                       (5, 5, 0, False), (5, 5, 1, True)):
            client = Mock()
            client.execute_command.side_effect = [
                initial, dict(rdb_bgsave_in_progress=active, GeminiSearch_executor_submitted=submitted,
                              GeminiSearch_executor_completed=completed), idle]
            self.assertEqual(p0.async_during_save(client), expected)

    def test_integration_clients_reject_bad_frames(self):
        for name in ("bitmap_cluster", "graph_cluster", "json_cluster", "queue_cluster",
                     "ratelimit_cluster", "timeseries_cluster", "search_ha_multimodule", "search_eviction_oom"):
            cls = importlib.import_module(name + "_test").RespClient
            client = cls.__new__(cls)
            for frame in (b"$2\r\nOK!!", b"$-2\r\n", b"*-2\r\n", b"*1\r\n$-2\r\n", b"$+2\r\nOK\r\n"):
                with self.subTest(module=name, frame=frame), self.assertRaises(RespError):
                    client.buf = bytearray(frame)
                    client._read_reply()
            client.buf = bytearray(b"*3\r\n$2\r\nOK\r\n$-1\r\n*-1\r\n")
            self.assertEqual(client._read_reply(), ["OK", None, None])

    def test_redis_persistence_requires_a_new_successful_snapshot(self):
        idle = dict(rdb_bgsave_in_progress=0, rdb_last_bgsave_status="ok", rdb_saves=2)
        for reply, info, reason in (
            ("PONG", idle, "did not start"),
            ("Background saving started", idle, "Expected rdb_saves=3"),
            ("Background saving started", dict(idle, rdb_saves=3, rdb_last_bgsave_status="err"), "status failed"),
        ):
            client = Mock()
            client.execute_command.side_effect = [idle, reply, info]
            admin = RedisPersistence(client)
            with self.assertRaisesRegex(AssertionError, reason):
                target = bgsave(admin, 1, defer=True)
                wait_persistence(admin, "rdb", 1, expected_saves=target)

    def test_rewrite_requires_new_active_base(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp) / "appendonlydir"
            folder.mkdir()
            (folder / "appendonly.aof.manifest").write_text("file old.base.rdb seq 1 type b\n")
            (folder / "old.base.rdb").write_bytes(b"old")
            (folder / "unreferenced.base.rdb").write_bytes(b"new")
            client = Mock()
            client.cmd.side_effect = [["auto-aof-rewrite-percentage", "100"], "OK", self.idle_info(1),
                                      "Background append only file rewriting started", self.idle_info(2), "OK"]
            with self.assertRaisesRegex(AssertionError, "did not replace"):
                rewrite_aof(client, 1, rdb_dir=tmp)

    def test_chaos_requires_seed_keys_and_unique_index_ids(self):
        client = Mock()
        client.cluster.return_value = [(0, 16383, ("127.0.0.1", 10000))]
        expected = {"ch:{t0}:0": 13006, "ch:{t1}:1": 8943}
        for keys, hits in ((["ch:{t0}:0"], ["ch:{t0}:0"]),
                           (list(expected), ["ch:{t1}:1"] * 2)):
            client.keys.return_value = keys
            client.execute_command.return_value = {"total_results": len(hits), "results": [{"id": k} for k in hits]}
            with self.assertRaises(AssertionError):
                chaos.check_seed_hashes([(10000, client)], expected)

    def test_multimodule_inventory_rejects_matching_but_incomplete_sets(self):
        keys = set()
        for offset in (0, 250, 500):
            for n in range(250):
                if n and n % 7 == 0:
                    keys.remove(f"mmj:{offset + n - 1}")
                else:
                    keys.add(f"mmj:{offset + n}")
        keys.remove("mmj:0")
        client = Mock()
        client.cmd.return_value = [len(keys), *keys]
        with patch.object(ha, "scan_prefix", return_value=keys), self.assertRaisesRegex(AssertionError, "mmj:0"):
            ha.check_multimodule_inventory(client, "missing JSON")

    def test_bitmap_worker_handshake_and_zero_activity_fail(self):
        errors, stop, work = [], threading.Event(), Mock()
        with patch.object(bitmap.socket, "create_connection") as open_socket, \
                patch.object(bitmap.RespClient, "cmd", return_value={"proto": 2}):
            bitmap.run_worker(0, lambda: bitmap.RespClient("127.0.0.1", 1234, proto=3), work, errors, stop)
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
                    return self.idle_info(events.count(("BGREWRITEAOF",)))
                if args == ("BGREWRITEAOF",):
                    return "Background append only file rewriting started"
                return "OK"

            admin.cmd.side_effect = command
            bitmap.start_maintenance(admin, "BGREWRITEAOF", final_snapshot=True)
            info = ("INFO", "persistence")
            self.assertEqual(events, [info, ("CONFIG", "GET", setting), ("CONFIG", "SET", setting, 0),
                                      info, ("SAVE",), ("BGREWRITEAOF",), info, ("CONFIG", "SET", setting, "75")])

    @staticmethod
    def idle_info(count):
        return ("rdb_bgsave_in_progress:0\r\nrdb_last_bgsave_status:ok\r\n"
                "aof_rewrite_in_progress:0\r\naof_rewrite_scheduled:0\r\n"
                f"aof_last_bgrewrite_status:ok\r\naof_rewrites:{count}\r\n")

    def test_rewrite_requires_new_successful_child(self):
        started = "Background append only file rewriting started"
        for reply, final, reason in (
            ("PONG", self.idle_info(5), "did not start"),
            (started, self.idle_info(4), "Expected one"),
            (started, self.idle_info(6), "Expected one"),
            (started, self.idle_info("+5"), "Bad aof_rewrites"),
            (started, self.idle_info(5).replace("rewrite_status:ok", "rewrite_status:err"), "status failed"),
        ):
            with self.subTest(reply=reply, final=final):
                client = Mock()
                client.cmd.side_effect = [["auto-aof-rewrite-percentage", "75"], "OK", self.idle_info(4), reply, final]
                with self.assertRaisesRegex(AssertionError, reason):
                    rewrite_aof(client, 1)

    def test_bgsave_requires_one_successful_child(self):
        def idle(count):
            return self.idle_info(5) + f"rdb_saves:{count}\r\n"

        started = "Background saving started"
        for reply, final, reason in (
            ("PONG", idle(5), "did not start"),
            (started, idle(4), "Expected rdb_saves=5"),
            (started, idle(6), "Expected rdb_saves=5"),
            (started, idle("+5"), "Bad rdb_saves"),
            (started, idle(5).replace("bgsave_status:ok", "bgsave_status:err"), "status failed"),
        ):
            with self.subTest(reply=reply, final=final):
                client = Mock()
                client.cmd.side_effect = [idle(4), reply, final]
                with self.assertRaisesRegex(AssertionError, reason):
                    bgsave(client, 1)
        client = Mock()
        client.cmd.side_effect = [idle(4), started, idle(5), started, idle(5), idle(5)]
        first = bgsave(client, 1, defer=True)
        second = bgsave(client, 1, defer=True, previous=first)
        self.assertEqual((first, second), (5, 6))
        with self.assertRaisesRegex(AssertionError, "Expected rdb_saves=6"):
            bgsave(client, 1, defer=True, previous=second)
        with self.assertRaisesRegex(AssertionError, "Expected rdb_saves=6"):
            wait_persistence(client, "rdb", 1, expected_saves=second)

    def test_renew_uses_server_time_across_client_clock_boundaries(self):
        # The queue failure in CI had a client window of 1798369464680 ms.
        server_ms = 1_798_369_464_681
        for cmd, ttl in (("Q.RENEW", 120), ("RL.RENEW", 2000)):
            for client_ms in (server_ms - 1, server_ms + 1):
                client = Mock()
                client.cmd.side_effect = lambda name, *_: (
                    ["1798369464", "681999"] if name == "TIME" else server_ms + ttl
                )
                with self.subTest(command=cmd, client_ms=client_ms), \
                        patch("time.time_ns", return_value=client_ms * 1_000_000):
                    self.assertEqual(renew_lease(client, cmd, "key", ttl_ms=ttl), server_ms + ttl)
                    self.assertEqual(client.cmd.call_args_list, [
                        call("TIME"), call(cmd, "key", "TTL", str(ttl)), call("TIME"),
                    ])

    def test_renew_requires_absolute_expiry_in_command_window(self):
        for cmd, ttl in (("Q.RENEW", 120), ("RL.RENEW", 2000)):
            for value in (1, True, ttl, ttl + 999, ttl + 1000, ttl + 1001, ttl + 1002, float(ttl + 1000)):
                client = Mock()
                client.cmd.side_effect = [["1", "999"], value, ["1", "1000"]]
                with self.subTest(command=cmd, value=value):
                    if type(value) is int and value in (ttl + 1000, ttl + 1001):
                        self.assertEqual(renew_lease(client, cmd, "key", ttl_ms=ttl), value)
                    else:
                        with self.assertRaisesRegex(AssertionError, "expiry"):
                            renew_lease(client, cmd, "key", ttl_ms=ttl)

    def test_renew_rejects_one_ms_error_even_with_client_skew(self):
        for cmd, ttl in (("Q.RENEW", 120), ("RL.RENEW", 2000)):
            for error in (-1, 1):
                client = Mock()
                client.cmd.side_effect = [["2", "0"], 2000 + ttl + error, ["2", "999"]]
                with self.subTest(command=cmd, error=error), \
                        patch("time.time_ns", return_value=(2000 + error) * 1_000_000):
                    with self.assertRaisesRegex(AssertionError, "expiry"):
                        renew_lease(client, cmd, "key", ttl_ms=ttl)

    def test_renew_rejects_invalid_clock_samples(self):
        for sample in (None, ["1"], ["1", "1000000"], ["+1", "0"], ["1", "0_0"], [1, True]):
            client = Mock()
            client.cmd.return_value = sample
            with self.subTest(sample=sample), self.assertRaisesRegex(AssertionError, "TIME"):
                renew_lease(client, "Q.RENEW", "key", ttl_ms=120)
            client.cmd.assert_called_once_with("TIME")
        client = Mock()
        client.cmd.side_effect = [["2", "0"], 2120, ["1", "999999"]]
        with self.assertRaisesRegex(AssertionError, "expiry"):
            renew_lease(client, "Q.RENEW", "key", ttl_ms=120)

    def test_dag_and_settlement_require_effective_success(self):
        child = ["id", "child", "duplicate", 0, "state", "PENDING"]
        queue.check_dag_child(child, "parent")
        for reply in ("PONG", 1, ["id", "parent", *child[2:]], [*child[:3], 1, *child[4:]], [*child[:-1], "INVALID"]):
            with self.subTest(reply=reply), self.assertRaisesRegex(AssertionError, "Invalid DAG"):
                queue.check_dag_child(reply, "parent")

        success = ["settled", 1, "status", "settled", "adjustments", []]
        with patch("ratelimit_soak_test.time.time_ns", return_value=1_000_000_000):
            for cmd in ("RL.SETTLE", "RL.RELEASE"):
                self.assertTrue(ratelimit.check_settlement(cmd, success, 1100))
                for status in ("not_found", "expired"):
                    stale = ["settled", 0, "status", status, "adjustments", []]
                    self.assertFalse(ratelimit.check_settlement(cmd, stale, 1000))
                    with self.assertRaises(AssertionError):
                        ratelimit.check_settlement(cmd, stale, 1100)
                for reply in ("PONG", 1, ["settled", 0, *success[2:]]):
                    with self.subTest(reply=reply), self.assertRaises(AssertionError):
                        ratelimit.check_settlement(cmd, reply, 1100)

    def test_cursor_delete_requires_success_then_absence_on_owner(self):
        peer, owner = Mock(), Mock()
        peer.execute_command.side_effect = redis.ResponseError("delete failed")
        with self.assertRaisesRegex(redis.ResponseError, "delete failed"):
            cluster.delete_cursor(peer, owner, 7)
        peer.execute_command.side_effect = None
        peer.execute_command.return_value = "PONG"
        with self.assertRaisesRegex(AssertionError, "DEL reply"):
            cluster.delete_cursor(peer, owner, 7)
        owner.execute_command.assert_not_called()
        peer.execute_command.return_value = "OK"
        with self.assertRaisesRegex(AssertionError, "still readable"):
            cluster.delete_cursor(peer, owner, 7)
        owner.execute_command.side_effect = redis.ResponseError("read failed")
        with self.assertRaisesRegex(redis.ResponseError, "read failed"):
            cluster.delete_cursor(peer, owner, 7)
        owner.execute_command.side_effect = redis.ResponseError("cursor not found")
        cluster.delete_cursor(peer, owner, 7)
        owner.execute_command.assert_called_with("FT.CURSOR", "READ", "csoak_h", "7")

    def test_startup_alarm_bypasses_transport_retry(self):
        with self.assertRaisesRegex(TimeoutError, "startup deadline"), startup_deadline(1234, 0.1):
            try:
                time.sleep(1)
            except OSError:
                self.fail("transport could retry after the startup alarm")

    def test_startup_deadline_covers_partial_info_and_hello(self):
        previous = signal.getsignal(signal.SIGALRM)
        for module in (json_soak, search, bitmap):
            sock, peer = socket.socketpair()
            with self.subTest(module=module.__name__), sock, peer, tempfile.TemporaryDirectory() as directory, \
                    patch("soak_server.subprocess.Popen") as spawn, patch.object(socket, "create_connection",
                                                                              return_value=sock):
                spawn.return_value.poll.return_value = None
                sock.settimeout(2)
                peer.sendall(b"$123\r\nx")
                stop = threading.Event()

                def drip():
                    while not stop.wait(0.02):
                        try:
                            peer.sendall(b"x")
                        except OSError:
                            break

                thread = threading.Thread(target=drip)
                thread.start()
                try:
                    with self.assertRaisesRegex(TimeoutError, "startup deadline"):
                        SoakServer(["valkey-server"], 1234, directory, module.RespClient, 0.15)
                finally:
                    stop.set()
                    thread.join()
                self.assertEqual(signal.getsignal(signal.SIGALRM), previous)
                self.assertEqual(signal.getitimer(signal.ITIMER_REAL)[0], 0)
                spawn.return_value.kill.assert_called_once()
                spawn.return_value.wait.assert_called_once()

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

    def test_index_deadline_interrupts_blocked_read(self):
        previous = signal.getsignal(signal.SIGALRM)
        sock, peer = socket.socketpair()
        with sock, peer:
            sock.settimeout(2)
            with self.assertRaisesRegex(AssertionError, "JSON indexing exceeded"):
                with chaos.index_deadline("blocked", 0.05):
                    sock.recv(1)
        self.assertEqual(signal.getsignal(signal.SIGALRM), previous)
        self.assertEqual(signal.getitimer(signal.ITIMER_REAL), (0, 0))

    def test_late_idle_index_is_rejected(self):
        masters = [(10000 + i, Mock()) for i in range(3)]
        for i, (_, client) in enumerate(masters):
            client.cluster.return_value = str(i)
            client.keys.return_value = [f"k{i}"]

        def info(busy):
            return dict(indexing=busy, percent_indexed=1 - busy, num_docs=3 - busy, cluster_shards=[
                dict(node_id=str(i), num_docs=1 - (busy if not i else 0), indexing=busy if not i else 0)
                for i in range(3)])

        hits = dict(total_results=3, results=[dict(id=f"k{i}") for i in range(3)])
        masters[0][1].execute_command.side_effect = [info(1), hits, info(0), hits, hits]
        with patch.object(chaos, "time") as clock:
            clock.monotonic.return_value = 0
            clock.sleep.side_effect = lambda _: setattr(clock.monotonic, "return_value", 2.1)
            with self.assertRaisesRegex(AssertionError, "late FT.INFO"):
                chaos.check_json_index(masters, {f"k{i}": i for i in range(3)}, "delayed")

        replica = MagicMock()
        replica.info.return_value = {"master_port": 10000}
        replica.keys.return_value = ["k0"]
        pipe = replica.pipeline.return_value.__enter__.return_value
        pipe.execute.return_value = ("OK", "OK", dict(indexing=1, percent_indexed=0, num_docs=0))
        replica.execute_command.side_effect = [dict(indexing=0, percent_indexed=1, num_docs=1),
                                               dict(total_results=1, results=[dict(id="k0")])]
        with patch.object(chaos, "time") as clock, patch.object(chaos, "wait_for_seed"):
            clock.monotonic.return_value = 0
            clock.sleep.side_effect = lambda _: setattr(clock.monotonic, "return_value", 2.1)
            with self.assertRaisesRegex(AssertionError, "TAKEOVER late FT.INFO"):
                chaos.check_promotion_progress((0, *masters[0]), [(3, 10003, replica)])

    def test_verified_server_rejects_replaced_worker_endpoint(self):
        with tempfile.TemporaryDirectory() as directory, patch("soak_server.subprocess.Popen") as spawn:
            proc = spawn.return_value
            proc.pid, proc.poll.return_value, proc.wait.return_value = 123, None, 0
            primary, stranger = Mock(), Mock()
            primary.cmd.side_effect = ["process_id:123\r\nloading:0\r\n", "PONG"]
            stranger.cmd.return_value = "process_id:321\r\nloading:0\r\n"
            server = SoakServer(["valkey-server"], 1234, directory, Mock(side_effect=[primary, stranger]), 1)
            self.assertIs(server.client, primary)
            with self.assertRaisesRegex(RuntimeError, "belongs to pid 321, expected 123"):
                server.connect()
            stranger.cmd.assert_called_once_with("INFO", "server", "persistence")
            stranger.close.assert_called_once()
            server.stop()
            proc.terminate.assert_called_once()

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

    def test_crdt_fixed_port_base_must_fit_four_listeners(self):
        for base in ("0", "-1", "65533"):
            with self.subTest(base=base), patch.dict(crdt.os.environ, GEMINI_TEST_PORT_BASE=base):
                with self.assertRaisesRegex(ValueError, "GEMINI_TEST_PORT_BASE"):
                    crdt.server_port_base()

    def test_crdt_fixed_port_can_be_reserved_after_shutdown(self):
        with socket.socket() as previous:
            previous.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            previous.bind(("127.0.0.1", 0))
            previous.listen()
            endpoint = previous.getsockname()
            with socket.create_connection(endpoint, timeout=1) as client:
                previous.accept()[0].close()
                self.assertEqual(client.recv(1), b"")  # Server side enters TIME_WAIT.
        with ExitStack() as stack:
            reservation = crdt.reserve_port(stack, endpoint[1])
            self.assertEqual(reservation.getsockname(), endpoint)
            # A second reservation also sets SO_REUSEADDR. It must fail, not take a different port.
            with self.assertRaises(OSError) as error:
                crdt.reserve_port(stack, endpoint[1])
            self.assertEqual(error.exception.errno, errno.EADDRINUSE)

    def test_crdt_reserves_pending_listeners_until_launch(self):
        pending, logs = set(), []

        def track(factory, field):
            def create(*args, **kwargs):
                obj = factory(*args, **kwargs)
                pending.add(getattr(obj, field))
                return obj
            return create

        def launch(cmd, stdout, stderr):
            logs.append(stdout)
            if "--port" in cmd:
                port = int(cmd[cmd.index("--port") + 1])
            elif "--listen" in cmd:
                port = int(cmd[cmd.index("--listen") + 1].split(":")[1])
            else:
                port = None
            if port is not None:
                pending.remove(port)
                with socket.socket() as child:
                    child.bind(("127.0.0.1", port))
            for reserved in pending:
                with socket.socket() as probe, self.assertRaises(OSError) as error:
                    probe.bind(("127.0.0.1", reserved))
                self.assertEqual(error.exception.errno, errno.EADDRINUSE)
            if "--listen" in cmd:
                raise RuntimeError("injected at HTTP launch")
            proc = Mock(pid=123)
            proc.poll.return_value = None
            return proc

        with (tempfile.TemporaryDirectory() as directory,
              patch.dict(crdt.os.environ, GEMINI_TEST_PORT_BASE=""),
              patch.object(sys, "argv", ["soak", __file__]),
              patch.object(crdt, "find_server_bin", return_value="valkey-server"),
              patch.object(crdt.tempfile, "mkdtemp", return_value=directory),
              patch.object(crdt, "Server", side_effect=track(crdt.Server, "port")),
              patch.object(crdt, "Syncers", side_effect=track(crdt.Syncers, "http_port")),
              patch.object(crdt, "RespClient") as client,
              patch.object(crdt.subprocess, "Popen", side_effect=launch)):
            client.return_value.execute.return_value = b"process_id:123\r\nloading:0\r\n"
            with self.assertRaisesRegex(RuntimeError, "injected at HTTP launch"):
                crdt.main()
        self.assertFalse(pending)
        self.assertEqual(len(logs), 7)
        self.assertTrue(all(log.closed for log in logs))

    def test_port_reservation_survives_probe_close(self):
        reserved = cluster_ports(6) + cluster_ports(6)
        other = subprocess.check_output([
            sys.executable, "-c", "from cluster_helpers import cluster_ports; print(*cluster_ports(6))"
        ], cwd=Path(__file__).parent, text=True)
        ports = reserved + list(map(int, other.split()))
        self.assertEqual(len({p + offset for p in ports for offset in (0, 10000, 20000)}), 54)
        self.assertEqual(len({n for p in ports for n in (p, p + 10000, bus_port(p), p + 20000)}), 72)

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

    def test_all_soak_clients_reject_malformed_info(self):
        body = b"rdb_bgsave_in_progress:0\r\nrdb_last_bgsave_status:ok\r\n"
        self.assertEqual(len(body), 53)
        for module in (search, json_soak, bitmap, graph, timeseries, queue, ratelimit):
            for header, data, end, valid in [
                    (b"$53", body, b"\r\n", True), (b"=57", b"txt:" + body, b"\r\n", True),
                    (b"$53", body, b"!!", False), (b"$ 53", body, b"\r\n", False),
                    (b"$5_3", body, b"\r\n", False), (b"$53\r", body, b"\r\n", False),
                    (b"+rdb_bgsave_in_progress:0\rrdb_last_bgsave_status:ok", b"", b"", False),
                    (b"$+53", body, b"\r\n", False), (b"=53", body, b"\r\n", False),
                    (b"=57", b"txt!" + body, b"\r\n", False)]:
                sock, peer = socket.socketpair()
                options = {"proto": 2} if module is bitmap else {}
                with self.subTest(module=module.__name__, header=header, end=end), sock, peer, \
                        patch.object(socket, "create_connection", return_value=sock):
                    client = module.RespClient("127.0.0.1", 1234, **options)
                    try:
                        peer.sendall(header + b"\r\n" + data + end)
                        peer.shutdown(socket.SHUT_WR)
                        if valid:
                            wait_persistence(client, "rdb", 1)
                        else:
                            with self.assertRaises(search.RespError):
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
