"""Real negative controls for soak and cluster tests, with disposable servers only."""
from contextlib import ExitStack, nullcontext
import os
from pathlib import Path
import signal
import socket
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

import bloom_soak_test as bloom
import graph_soak_test as graph
import json_soak_test as json_soak
import linux_combined_chaos_test as chaos
import queue_soak_test as queue
import ratelimit_soak_test as ratelimit
import search_cluster_soak_test as cluster
import search_eviction_oom_test as eviction
import search_ha_multimodule_test as ha
import search_p0_regression_test as p0
import search_soak_test as search
from cluster_helpers import bus_port, cluster_ports
from cluster_servers import cluster_client, migrate_keys, node_client, node_clients, start_node, stop_nodes
from redis.exceptions import ResponseError
from soak_server import SoakServer


class SoakServerTest(unittest.TestCase):
    build = Path(os.environ.get("BUILD_DIR", "build")).resolve()

    @classmethod
    def setUpClass(cls):
        cls.json_path = str(cls.build / "gemini_json.so")
        cls.search_path = str(cls.build / "gemini_search.so")

    def test_search_fixtures_reject_wrong_owner_and_abnormal_exit(self):
        for module in (ha, p0, eviction):
            with self.subTest(module=module.__name__), tempfile.TemporaryDirectory() as directory:
                port = search.find_free_port()
                modules = [self.search_path] if module is ha else self.search_path
                server = module.start_redis(port, modules, directory)
                process = server if module is p0 else server.proc
                try:
                    with self.assertRaisesRegex(RuntimeError, "belongs to pid|exited|Already managing port"):
                        module.start_redis(port, modules, directory)
                    self.assertIsNone(process.poll())
                    process.kill()
                    self.assertEqual(process.wait(timeout=5), -signal.SIGKILL)
                finally:
                    with self.assertRaisesRegex(RuntimeError, "exited unexpectedly: -9"):
                        if module is p0:
                            p0.stop_node(server)
                        else:
                            server.stop()

    def test_replica_price_divergence_fails_with_unchanged_counts(self):
        cmd = ha.RespClient.cmd

        def change_price(client, *args):
            reply = cmd(client, *args)
            if args == ("GET", "expiry-fence"):
                self.assertEqual(reply, "done")
                self.assertEqual(cmd(client, "CONFIG", "SET", "replica-read-only", "no"), "OK")
                try:
                    self.assertEqual(cmd(client, "JSON.SET", "j:129", "$.price", "999"), "OK")
                finally:
                    cmd(client, "CONFIG", "SET", "replica-read-only", "yes")
            return reply

        with tempfile.TemporaryDirectory() as directory, patch.object(ha.RespClient, "cmd", change_price):
            with self.assertRaisesRegex(AssertionError, "j:129.*999"):
                ha.test_psync_and_live_replication(self.json_path, self.search_path, directory)

    def test_graph_write_failure_is_fatal(self):
        cmd = graph.RespClient.cmd

        def reject_writes(client, *args):
            if args[0] in ("G.NODE.SET", "G.EDGE.ADD"):
                raise graph.RespError("ERR node not found")
            return cmd(client, *args)

        with patch.object(graph.RespClient, "cmd", reject_writes), patch.dict(os.environ, SOAK_DURATION_SEC="1"), \
                patch.object(sys, "argv", ["graph", str(self.build / "gemini_graph.so")]):
            with self.assertRaisesRegex(AssertionError, "node not found"):
                graph.main()

    def test_occupied_port(self):
        # The competing instance is ours too. Never point an injection at a service
        # discovered on a busy host port.
        with tempfile.TemporaryDirectory() as directory:
            port = search.find_free_port()
            owner = search.start_redis(self.search_path, port, directory)
            try:
                client = owner.client
                self.assertEqual(client.cmd("SET", "sentinel", "original"), "OK")
                for module, path in ((json_soak, self.json_path), (search, self.search_path)):
                    with self.subTest(module=module.__name__), \
                            patch.object(module, "find_free_port", return_value=port), \
                            patch.object(sys, "argv", ["soak", path]):
                        with self.assertRaisesRegex(RuntimeError, "belongs to pid|exited unexpectedly"):
                            module.main()
                        self.assertIsNone(owner.proc.poll())
                        self.assertEqual(client.cmd("DBSIZE"), 1)
                        self.assertEqual(client.cmd("GET", "sentinel"), "original")
                owner.stop()
            finally:
                if owner.client is not None:
                    owner.abort()

    def test_cluster_collision_does_not_assign_slots(self):
        ports = cluster_ports(3)
        with tempfile.TemporaryDirectory() as directory, ExitStack() as stack:
            port = ports[0]
            owner = SoakServer([(os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or os.environ.get("REDIS_SERVER") or "valkey-server"), "--port", str(port), "--dir", directory, "--save", "",
                                "--cluster-enabled", "yes", "--cluster-config-file", "nodes.conf",
                                "--loadmodule", self.json_path, "--loadmodule", self.search_path],
                               port, directory, search.RespClient, 10)
            stack.callback(owner.stop)
            with patch.object(cluster, "cluster_ports", return_value=ports), \
                    patch.object(sys, "argv", ["cluster", self.json_path, self.search_path]):
                with self.assertRaisesRegex(RuntimeError, "exited at startup|belongs to pid|No live test process"):
                    cluster.main()
            self.assertIsNone(owner.proc.poll())
            self.assertEqual(owner.client.cmd("DBSIZE"), 0)
            info = owner.client.cmd("CLUSTER", "INFO").splitlines()
            self.assertIn("cluster_slots_assigned:0", info)
            self.assertIn("cluster_known_nodes:1", info)

    def test_cluster_create_rejects_replacement_before_first_write_or_meet(self):
        for index in (0, 1):
            with self.subTest(node=index), tempfile.TemporaryDirectory() as directory, ExitStack() as stack:
                ports = cluster_ports(6)
                procs, replacements = [], []
                stack.callback(stop_nodes, procs)
                for port in ports:
                    procs.append(cluster.start_cluster_node(port, [], str(Path(directory) / str(port))))
                nodes = node_clients(ports, decode_responses=True, protocol=3)
                for node in nodes:
                    stack.callback(node.close)

                def replace():
                    procs[index].kill()
                    self.assertEqual(procs[index].wait(timeout=5), -signal.SIGKILL)
                    nodes[index].connection_pool.disconnect()
                    port = ports[index]
                    # At MEET the cluster creation timer is already armed.
                    command = [(os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or os.environ.get("REDIS_SERVER") or "valkey-server"), "--port", str(port), "--dir", directory,
                               "--save", "", "--cluster-enabled", "yes"]
                    with patch("soak_server.startup_deadline", return_value=nullcontext(time.monotonic() + 10)):
                        replacement = SoakServer(command, port, directory, search.RespClient, 10)
                    stack.callback(replacement.stop)
                    replacements.append(replacement)

                command = nodes[0].cluster

                def intercept(op, *args):
                    if op == "MEET" and not replacements:
                        # A replacement listening on its default cluster bus
                        # must not join asynchronously through another node.
                        replace()
                        self.assertEqual(args, ("127.0.0.1", ports[1], bus_port(ports[1])))
                    return command(op, *args)

                if index == 0:
                    replace()
                with patch.object(nodes[0], "cluster", intercept), \
                        self.assertRaisesRegex(RuntimeError, "No live test process"):
                    chaos.create_cluster(nodes, ports)
                info = replacements[0].client.cmd("CLUSTER", "INFO").splitlines()
                self.assertIn("cluster_slots_assigned:0", info)
                self.assertIn("cluster_known_nodes:1", info)
                with self.assertRaisesRegex(RuntimeError, "exited unexpectedly: -9"):
                    stop_nodes(procs)

    def test_migrate_never_follows_a_replaced_destination(self):
        with tempfile.TemporaryDirectory() as directory, ExitStack() as stack:
            ports = cluster_ports(2)
            procs, replacements = [], []
            stack.callback(stop_nodes, procs)
            for port in ports:
                node_dir = Path(directory) / str(port)
                node_dir.mkdir()
                procs.append(start_node([(os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or os.environ.get("REDIS_SERVER") or "valkey-server"), "--port", str(port), "--bind", "127.0.0.1",
                                         "--dir", str(node_dir), "--save", ""], port, node_dir))
            source, target = node_clients(ports, protocol=2)
            stack.callback(source.close)
            stack.callback(target.close)
            source.set("control", b"\x00\xff\r\n")
            migrate_keys(source, ports[1], ["control"])
            self.assertIsNone(source.get("control"))
            self.assertEqual(target.get("control"), b"\x00\xff\r\n")

            # Swap *after* PID verification, just before native MIGRATE.
            command = source.execute_command

            def intercept(*args):
                self.assertEqual(args[0], "MIGRATE")
                procs[1].kill()
                self.assertEqual(procs[1].wait(timeout=5), -signal.SIGKILL)
                replacement = search.start_redis(self.search_path, ports[1], directory)
                stack.callback(replacement.stop)
                replacements.append(replacement)
                return command(*args)

            source.set("sentinel", b"original")
            with patch.object(source, "execute_command", intercept), \
                    self.assertRaises((ResponseError, ConnectionError, RuntimeError)):
                migrate_keys(source, ports[1], ["sentinel"])
            self.assertEqual(source.get("sentinel"), b"original")
            self.assertEqual(replacements[0].client.cmd("DBSIZE"), 0)
            with self.assertRaisesRegex(RuntimeError, "exited unexpectedly: -9"):
                stop_nodes(procs)

    def test_cluster_pool_rechecks_pid_and_reports_dead_node(self):
        with tempfile.TemporaryDirectory() as directory, ExitStack() as stack:
            port, other = cluster_ports(2)
            procs = []
            stack.callback(stop_nodes, procs)
            for p in (port, other):
                node_dir = Path(directory) / str(p)
                node_dir.mkdir()
                procs.append(cluster.start_cluster_node(p, [], str(node_dir)))
            client = node_client(host="127.0.0.1", port=port, protocol=2)
            stack.callback(client.close)
            client.execute_command("CLUSTER", "ADDSLOTS", *range(16384))
            routed = cluster_client(host="127.0.0.1", port=port, protocol=2)
            stack.callback(routed.close)
            primary = routed.get_node_from_key("sentinel")
            self.assertEqual(primary.port, port)
            procs[0].kill()
            self.assertEqual(procs[0].wait(timeout=5), -signal.SIGKILL)
            replacement = search.start_redis(self.search_path, port, directory)
            stack.callback(replacement.stop)
            client.connection_pool.disconnect()
            with self.assertRaisesRegex(RuntimeError, "No live test process"):
                client.set("sentinel", "unexpected")
            primary.redis_connection.connection_pool.disconnect()
            with self.assertRaisesRegex(RuntimeError, "No live test process"):
                routed.set("sentinel", "unexpected")
            self.assertEqual(replacement.client.cmd("DBSIZE"), 0)
            with self.assertRaisesRegex(RuntimeError, "exited unexpectedly: -9"):
                stop_nodes(procs)
            self.assertEqual(procs[1].returncode, 0)

    def test_unknown_lease_commands_fail_soak(self):
        for module, name, target in ((queue, "queue", "Q.ACK"), (ratelimit, "ratelimit", "RL.RENEW")):
            command = module.RespClient.cmd

            def inject(client, op, *args):
                return command(client, "INVALID_FOR_SOAK_TEST" if op == target else op, *args)

            path = str(self.build / f"gemini_{name}.so")
            with self.subTest(command=target), patch.dict(os.environ, SOAK_DURATION_SEC="1"), \
                    patch.object(sys, "argv", ["soak", path]), patch.object(module.RespClient, "cmd", inject):
                with self.assertRaisesRegex(AssertionError, "unknown command"):
                    module.main()

    def test_bloom_cannot_reconnect_to_replacement(self):
        with tempfile.TemporaryDirectory() as directory, ExitStack() as stack:
            port = search.find_free_port()
            owner = search.start_redis(self.search_path, port, directory)
            stack.callback(owner.stop)
            clients = []
            for proto in (2, 3):
                client = bloom._redis_connect(port, proto)
                stack.callback(client.close)
                self.assertEqual(client.info("server")["process_id"], owner.proc.pid)
                clients.append(client)
            owner.stop()
            replacement = search.start_redis(self.search_path, port, directory)
            stack.callback(replacement.stop)
            for client in clients:
                client.connection.disconnect()
                with self.assertRaisesRegex(RuntimeError, "lost its original connection"):
                    client.set("sentinel", "unexpected")
                self.assertEqual(replacement.client.cmd("DBSIZE"), 0)

    def test_crash_after_save(self):
        for module, path in ((json_soak, self.json_path), (search, self.search_path)):
            with self.subTest(module=module.__name__), ExitStack() as stack:
                stack.enter_context(patch.dict(os.environ, RESP_PROTOCOL="3", SOAK_DURATION_SEC="1", SOAK_BGSAVE="1"))
                stack.enter_context(patch.object(sys, "argv", ["soak", path]))
                command = module.RespClient.cmd
                start = module.start_redis
                servers = []

                def capture(*args):
                    servers.append(start(*args))
                    return servers[-1]

                def crash(client, *args):
                    result = command(client, *args)
                    if args == ("SAVE",):
                        self.assertEqual(result, "OK")
                        self.assertIs(client, servers[0].client)
                        servers[0].proc.kill()
                        self.assertEqual(servers[0].proc.wait(timeout=5), -9)
                    return result

                stack.enter_context(patch.object(module, "start_redis", capture))
                stack.enter_context(patch.object(module.RespClient, "cmd", crash))
                with self.assertRaisesRegex(RuntimeError, "exited unexpectedly: -9"):
                    module.main()
                self.assertEqual(len(servers), 1, "Unexpected replacement after a failed shutdown")
                self.assertIsNone(servers[0].client)

    def test_stalled_shutdown_reaps_child(self):
        with tempfile.TemporaryDirectory() as directory:
            server = json_soak.start_redis(search.find_free_port(), directory, self.json_path, False)
            try:
                server.proc.send_signal(signal.SIGSTOP)
                pid, status = os.waitpid(server.proc.pid, os.WUNTRACED)
                self.assertEqual(pid, server.proc.pid)
                self.assertTrue(os.WIFSTOPPED(status))
                server.stop_timeout = 0.1
                with self.assertRaises(socket.timeout):
                    server.stop()
                self.assertEqual(server.proc.returncode, -signal.SIGKILL)
                self.assertIsNone(server.client)
            finally:
                if server.client is not None:
                    server.abort()

    def test_crash_during_stop(self):
        with tempfile.TemporaryDirectory() as directory:
            server = search.start_redis(self.search_path, search.find_free_port(), directory)
            try:
                with patch.object(server.proc, "terminate", server.proc.kill):
                    with self.assertRaisesRegex(RuntimeError, "exited abnormally: -9"):
                        server.stop()
                self.assertEqual(server.proc.returncode, -9)
            finally:
                if server.client is not None:
                    server.abort()


if __name__ == "__main__":
    SoakServerTest.build = Path(sys.argv.pop(1)).resolve()
    unittest.main(verbosity=2)
