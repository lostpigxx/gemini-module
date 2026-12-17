"""Real negative controls for the Python RDB restart tests, with disposable servers only."""
from contextlib import ExitStack
import os
from pathlib import Path
import signal
import socket
import sys
import tempfile
import unittest
from unittest.mock import patch

import bloom_soak_test as bloom
import json_soak_test as json_soak
import search_soak_test as search


class SoakServerTest(unittest.TestCase):
    build = Path(os.environ.get("BUILD_DIR", "build")).resolve()

    @classmethod
    def setUpClass(cls):
        cls.json_path = str(cls.build / "gemini_json.so")
        cls.search_path = str(cls.build / "gemini_search.so")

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
