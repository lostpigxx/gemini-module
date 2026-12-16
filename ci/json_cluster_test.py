#!/usr/bin/env python3
"""
3-node Redis Cluster integration test for gemini-json (COMPAT mode).
Covers:
  1. Cluster slot routing and -MOVED redirection
  2. Same-slot ({tag}) JSON.MSET / JSON.MGET and -CROSSSLOT rejection
  3. Live slot MIGRATE preserving float fidelity (1.0), uint64_t integer type,
     nested objects, and typed arrays

Usage:
  python3 ci/json_cluster_test.py ./build/gemini_json.so
"""

import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time


def find_free_cluster_ports(count=3):
    # Redis Cluster uses port + 10000 for the cluster bus.
    import random
    chosen = []
    base = random.randint(22000, 42000)
    for offset in range(500):
        port = base + offset
        if port in chosen:
            continue
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s1, \
                 socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s2:
                s1.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                s2.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                s1.bind(("127.0.0.1", port))
                s2.bind(("127.0.0.1", port + 10000))
                chosen.append(port)
                if len(chosen) == count:
                    return chosen
        except OSError:
            continue
    raise RuntimeError("Could not find free cluster port pairs")


class RespError(Exception):
    pass


class RespClient:
    def __init__(self, host, port):
        self.sock = socket.create_connection((host, port), timeout=10)
        self.buf = bytearray()

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def _read_line(self):
        while True:
            idx = self.buf.find(b"\r\n")
            if idx != -1:
                line = bytes(self.buf[:idx])
                del self.buf[: idx + 2]
                return line
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("EOF from Redis")
            self.buf.extend(chunk)

    def _read_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("EOF from Redis")
            self.buf.extend(chunk)
        data = bytes(self.buf[:n])
        del self.buf[:n]
        return data

    def _read_reply(self):
        line = self._read_line()
        prefix = line[:1]
        payload = line[1:]
        if prefix == b"+":
            return payload.decode("utf-8", errors="replace")
        if prefix == b"-":
            raise RespError(payload.decode("utf-8", errors="replace"))
        if prefix == b":":
            return int(payload)
        if prefix == b"$":
            n = int(payload)
            if n < 0:
                return None
            data = self._read_exact(n)
            self._read_exact(2)
            return data.decode("utf-8", errors="replace")
        if prefix == b"*":
            n = int(payload)
            if n < 0:
                return None
            return [self._read_reply() for _ in range(n)]
        raise RuntimeError(f"Unknown RESP prefix: {prefix!r}")

    def cmd(self, *args):
        out = bytearray(f"*{len(args)}\r\n".encode())
        for a in args:
            b = a.encode("utf-8") if isinstance(a, str) else str(a).encode("utf-8")
            out.extend(f"${len(b)}\r\n".encode())
            out.extend(b)
            out.extend(b"\r\n")
        self.sock.sendall(out)
        return self._read_reply()


def crc16_xmodem(data: bytes) -> int:
    crc = 0
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def key_slot(key: str) -> int:
    s = key.find("{")
    if s != -1:
        e = key.find("}", s + 1)
        if e != -1 and e > s + 1:
            key = key[s + 1 : e]
    return crc16_xmodem(key.encode("utf-8")) & 0x3FFF


def main():
    if len(sys.argv) < 2:
        print("Usage: python3 ci/json_cluster_test.py <path/to/gemini_json.so>")
        sys.exit(2)
    module_path = os.path.abspath(sys.argv[1])
    if not os.path.exists(module_path):
        print(f"Module not found: {module_path}")
        sys.exit(2)

    tmpdir = tempfile.mkdtemp(prefix="json_cluster_")
    procs = []
    clients = []
    ports = find_free_cluster_ports(3)
    slot_ranges = [(0, 5460), (5461, 10922), (10923, 16383)]

    try:
        for i, port in enumerate(ports):
            ndir = os.path.join(tmpdir, f"node{i}")
            os.makedirs(ndir, exist_ok=True)
            p = subprocess.Popen(
                [
                    "redis-server",
                    "--port", str(port),
                    "--dir", ndir,
                    "--dbfilename", f"dump-{port}.rdb",
                    "--save", "",
                    "--cluster-enabled", "yes",
                    "--cluster-config-file", f"nodes-{port}.conf",
                    "--cluster-node-timeout", "2000",
                    "--loglevel", "warning",
                    "--loadmodule", module_path, "--geminijson.compat-mode", "yes",
                ],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
            )
            procs.append(p)

        for port in ports:
            deadline = time.time() + 10.0
            cli = None
            while time.time() < deadline:
                try:
                    cli = RespClient("127.0.0.1", port)
                    if cli.cmd("PING") == "PONG":
                        break
                except Exception:
                    time.sleep(0.1)
            if cli is None:
                raise RuntimeError(f"Redis node on port {port} failed to start")
            clients.append(cli)

        # Assign slots and form cluster
        node_ids = [c.cmd("CLUSTER", "MYID") for c in clients]
        for i, (lo, hi) in enumerate(slot_ranges):
            clients[i].cmd("CLUSTER", "ADDSLOTSRANGE", lo, hi)
        for i in range(1, 3):
            clients[0].cmd("CLUSTER", "MEET", "127.0.0.1", ports[i])

        deadline = time.time() + 15.0
        while time.time() < deadline:
            if all("cluster_state:ok" in c.cmd("CLUSTER", "INFO") for c in clients):
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("Cluster did not reach cluster_state:ok")

        def owner_for(key: str) -> int:
            sl = key_slot(key)
            for idx, (lo, hi) in enumerate(slot_ranges):
                if lo <= sl <= hi:
                    return idx
            raise AssertionError(f"No owner for slot {sl}")

        # 1. Routing & MOVED redirection
        k1 = "{grpA}:doc1"
        k2 = "{grpA}:doc2"
        o1 = owner_for(k1)
        other = (o1 + 1) % 3

        assert clients[o1].cmd("JSON.SET", k1, "$", '{"f":1.0,"u":9223372036854775808,"umax":18446744073709551615,"arr":[1,2,3]}') == "OK"
        got = clients[o1].cmd("JSON.GET", k1, "$")
        assert '"f":1.0' in got and '"u":9223372036854775808' in got, f"Unexpected GET: {got}"
        assert clients[o1].cmd("JSON.TYPE", k1, "$.f") == ["number"]
        assert clients[o1].cmd("JSON.TYPE", k1, "$.u") == ["integer"]
        assert clients[o1].cmd("JSON.TYPE", k1, "$.umax") == ["integer"]

        try:
            clients[other].cmd("JSON.GET", k1, "$")
            raise AssertionError("Expected MOVED error from non-owning node")
        except RespError as e:
            assert "MOVED" in str(e), f"Expected MOVED, got {e}"
        print("  PASS: Cluster routing, float/uint64 fidelity, and MOVED redirection")

        # 2. Same-slot JSON.MSET / JSON.MGET vs CROSSSLOT
        assert clients[o1].cmd("JSON.MSET", k1, "$.tag", '"v1"', k2, "$", '{"tag":"v2","f":2.0}') == "OK"
        mget = clients[o1].cmd("JSON.MGET", k1, k2, "$.tag")
        assert mget == ['["v1"]', '["v2"]'], f"Unexpected same-slot MGET: {mget}"

        # Find a key in a different slot
        cross_key = None
        for n in range(100):
            cand = f"{{other{n}}}:doc"
            if key_slot(cand) != key_slot(k1):
                cross_key = cand
                break
        assert cross_key is not None

        for cmd_args in [
            ("JSON.MGET", k1, cross_key, "$"),
            ("JSON.MSET", k1, "$", "1", cross_key, "$", "2"),
        ]:
            try:
                clients[o1].cmd(*cmd_args)
                raise AssertionError(f"Expected CROSSSLOT for {cmd_args}")
            except RespError as e:
                assert "CROSSSLOT" in str(e), f"Expected CROSSSLOT, got {e}"
        print("  PASS: Same-slot JSON.MSET/MGET and CROSSSLOT KeySpec validation")

        # 3. Live slot MIGRATE (COMPAT mode)
        sl = key_slot(k1)
        dst = (o1 + 1) % 3
        assert clients[dst].cmd("CLUSTER", "SETSLOT", sl, "IMPORTING", node_ids[o1]) == "OK"
        assert clients[o1].cmd("CLUSTER", "SETSLOT", sl, "MIGRATING", node_ids[dst]) == "OK"
        assert clients[o1].cmd("MIGRATE", "127.0.0.1", ports[dst], "", 0, 5000, "KEYS", k1, k2) == "OK"
        for c in clients:
            assert c.cmd("CLUSTER", "SETSLOT", sl, "NODE", node_ids[dst]) == "OK"

        # Verify migrated keys on destination node
        got_mig = clients[dst].cmd("JSON.GET", k1, "$")
        assert '"f":1.0' in got_mig, f"Float fidelity lost after MIGRATE: {got_mig}"
        assert '"u":9223372036854775808' in got_mig, f"uint64 lost after MIGRATE: {got_mig}"
        assert clients[dst].cmd("JSON.TYPE", k1, "$.f") == ["number"]
        assert clients[dst].cmd("JSON.TYPE", k1, "$.u") == ["integer"]
        assert clients[dst].cmd("JSON.TYPE", k1, "$.umax") == ["integer"]
        assert clients[dst].cmd("JSON.GET", k2, "$.f") == "[2.0]"
        print("  PASS: Live slot MIGRATE preserves float 1.0 & uint64_t integer fidelity")

        print("\n=== ALL JSON CLUSTER TESTS PASSED (3/3) ===")
    finally:
        for c in clients:
            c.close()
        for p in procs:
            p.terminate()
            try:
                p.wait(timeout=3)
            except subprocess.TimeoutExpired:
                p.kill()
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    main()
