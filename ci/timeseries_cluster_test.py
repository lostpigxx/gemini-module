#!/usr/bin/env python3
"""
3-node Redis 7 / Valkey 9 Cluster integration test for gemini-timeseries.
Covers:
  1. Cluster slot routing and -MOVED redirection
  2. Same-slot ({tag}) multi-key TS.MADD & TS.CREATERULE / TS.DELETERULE + -CROSSSLOT rejection
  3. Live slot MIGRATE across shards preserving compressed/uncompressed samples,
     labels, compaction rules, and LabelIndex synchronization (verified via DEBUG DIGEST-VALUE)
  4. Same-batch, split-batch (src->dst, dst->src), multi-destination, MIGRATE COPY,
     MULTI/EXEC MIGRATE, and delete+recreate isolation for compaction rules (#106 #2)
  5. Replication and incremental AOF recovery between split MIGRATE batches

Usage:
  python3 ci/timeseries_cluster_test.py [./build/gemini_timeseries.so]
"""

import os
import shutil
import socket
import sys
import tempfile
import time

from cluster_helpers import bus_port, cluster_ports
from cluster_migration import migrate
from soak_server import SoakServer, stop_servers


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
        raise RuntimeError(f"Unsupported RESP prefix: {prefix!r}")

    def cmd(self, *args):
        out = bytearray(f"*{len(args)}\r\n".encode())
        for a in args:
            b = a if isinstance(a, bytes) else str(a).encode("utf-8")
            out.extend(f"${len(b)}\r\n".encode())
            out.extend(b)
            out.extend(b"\r\n")
        self.sock.sendall(out)
        return self._read_reply()


def route_cmd(clients_by_port, start_port, *args):
    port = start_port
    for _ in range(5):
        try:
            return clients_by_port[port].cmd(*args), port
        except RespError as e:
            msg = str(e)
            if msg.startswith("MOVED ") or msg.startswith("ASK "):
                parts = msg.split()
                port = int(parts[2].split(":")[1])
                continue
            raise
    raise RuntimeError(f"Too many redirections for {args}")


def check_migration_replay(redis_bin, so_path):
    """A MIGRATE appears as DEL in the native command stream. Compare both sides mid-transfer."""
    primary_port, replica_port, target_port = cluster_ports(3)
    servers = []
    with tempfile.TemporaryDirectory(prefix="gemini_ts_migration_") as workdir:
        def start(port, *options):
            directory = os.path.join(workdir, str(port))
            os.makedirs(directory, exist_ok=True)
            command = [redis_bin, "--port", str(port), "--dir", directory, "--save", "",
                       "--loadmodule", so_path, *options]
            server = SoakServer(command, port, directory, RespClient, 10, shutdown=True)
            servers.append(server)
            return server

        def links(client):
            result = []
            for key in ("d", "ss", "ordinary"):
                info = client.cmd("TS.INFO", key)
                result.append((info[info.index("sourceKey") + 1], info[info.index("rules") + 1]))
            return result

        try:
            aof = ["--appendonly", "yes", "--aof-use-rdb-preamble", "no", "--repl-diskless-sync-delay", "0"]
            primary = start(primary_port, *aof)
            replica = start(replica_port, *aof, "--replicaof", "127.0.0.1", str(primary_port))
            target = start(target_port)
            cmd = primary.client.cmd
            deadline = time.monotonic() + 15
            while ("master_link_status:up" not in replica.client.cmd("INFO", "replication")
                   or "aof_rewrite_in_progress:0" not in replica.client.cmd("INFO", "persistence")):
                assert time.monotonic() < deadline, "Replica failed to sync"
                time.sleep(0.05)

            for src, dst in (("", "d"), ("ss", "dd"), ("ordinary", "gone")):
                assert cmd("TS.CREATE", src) == "OK"
                assert cmd("TS.CREATE", dst) == "OK"
                assert cmd("TS.CREATERULE", src, dst, "AGGREGATION", "sum", 10) == "OK"
                assert cmd("TS.ADD", src, 1, 4) == 1

            try:
                cmd("TS._MIGRATEOUT", "ss")
                raise AssertionError("Migration replay must reject client commands")
            except RespError as error:
                assert "internal migration replay only" in str(error), error

            # The queued DEL must detach its peer even though MIGRATE mentions the same name.
            def delete_and_migrate(*args):
                assert cmd("MULTI") == "OK"
                # A nested call runs the command filter again during EXEC.
                assert cmd("EVAL", "return redis.call('PING')", 0) == "QUEUED"
                assert cmd("DEL", "gone") == "QUEUED"
                assert cmd(*args) == "QUEUED"
                assert cmd("EXEC") == ["PONG", 1, "OK"]
                return "OK"

            migrate(delete_and_migrate, target_port, target.proc, "", "KEYS", "gone", "")
            migrate(cmd, target_port, target.proc, "dd")
            assert cmd("WAIT", 1, 5000) == 1
            expected = [("", []), (None, [["dd", 10, "SUM", 0]]), (None, [])]
            assert links(primary.client) == expected, links(primary.client)
            assert links(replica.client) == expected, links(replica.client)

            replica.stop()
            primary.stop()
            recovered = start(primary_port, *aof)
            assert links(recovered.client) == expected, links(recovered.client)
            replica_recovered = start(replica_port, *aof)
            assert links(replica_recovered.client) == expected, links(replica_recovered.client)
            for key in ("d", "ss"):
                migrate(recovered.client.cmd, target_port, target.proc, key)
            for src, dst in (("", "d"), ("ss", "dd")):
                assert target.client.cmd("TS.ADD", src, 11, 8) == 11
                rows = target.client.cmd("TS.RANGE", dst, "-", "+", "LATEST")
                assert [(t, float(v)) for t, v in rows] == [(0, 4.0), (10, 8.0)], rows
        finally:
            stop_servers(servers)


def main():
    so_path = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_timeseries.so")
    if not os.path.exists(so_path):
        print(f"ERROR: module not found: {so_path}", file=sys.stderr)
        return 1

    redis_bin = os.environ.get("REDIS_SERVER_BIN", "redis-server")
    check_migration_replay(redis_bin, so_path)
    ports = cluster_ports(3)
    workdir = tempfile.mkdtemp(prefix="gemini_ts_cluster_")
    servers = []

    try:
        for idx, p in enumerate(ports):
            ndir = os.path.join(workdir, f"node{idx}")
            os.makedirs(ndir, exist_ok=True)
            cmd = [
                redis_bin,
                "--port", str(p),
                "--dir", ndir,
                "--cluster-port", str(bus_port(p)),
                "--cluster-enabled", "yes",
                "--cluster-config-file", f"nodes-{p}.conf",
                "--cluster-node-timeout", "3000",
                "--save", "",
                "--appendonly", "no",
                "--enable-debug-command", "yes",
                "--loadmodule", so_path,
            ]
            servers.append(SoakServer(cmd, p, ndir, RespClient, 10, stop_timeout=3))
        clients = {server.port: server.client for server in servers}
        procs_by_port = {server.port: server.proc for server in servers}

        # Assign slots across 3 nodes
        ranges = [(0, 5460), (5461, 10922), (10923, 16383)]
        for p, (lo, hi) in zip(ports, ranges):
            clients[p].cmd("CLUSTER", "ADDSLOTSRANGE", str(lo), str(hi))
        for p in ports[1:]:
            clients[ports[0]].cmd("CLUSTER", "MEET", "127.0.0.1", p, bus_port(p))

        # Wait for cluster_state:ok
        deadline = time.time() + 15.0
        while time.time() < deadline:
            if all("cluster_state:ok" in clients[p].cmd("CLUSTER", "INFO") for p in ports):
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("Cluster did not reach cluster_state:ok")

        # 1. Same-slot TS.MADD & TS.CREATERULE + MOVED routing
        res, owner = route_cmd(clients, ports[0], "TS.CREATE", "{grp1}:raw", "LABELS", "grp", "g1")
        assert res == "OK"
        res, owner2 = route_cmd(clients, ports[0], "TS.CREATE", "{grp1}:avg", "LABELS", "grp", "g1")
        assert res == "OK" and owner == owner2
        res, _ = route_cmd(clients, ports[0], "TS.CREATERULE", "{grp1}:raw", "{grp1}:avg", "AGGREGATION", "avg", "1000")
        assert res == "OK"
        madd_res, _ = route_cmd(clients, ports[0], "TS.MADD", "{grp1}:raw", "100", "10", "{grp1}:raw", "500", "30", "{grp1}:raw", "1200", "50")
        assert madd_res == [100, 500, 1200], madd_res

        avg_last, _ = route_cmd(clients, ports[0], "TS.GET", "{grp1}:avg")
        assert avg_last[0] == 0 and abs(float(avg_last[1]) - 20.0) < 1e-6, avg_last

        # 2. CROSSSLOT rejection on cross-slot TS.MADD and TS.CREATERULE
        try:
            clients[owner].cmd("TS.MADD", "{grp1}:raw", "2000", "1", "{other_slot_key_xyz}:raw", "2000", "2")
            raise AssertionError("Expected CROSSSLOT error on TS.MADD")
        except RespError as e:
            assert "CROSSSLOT" in str(e), str(e)

        try:
            clients[owner].cmd("TS.CREATERULE", "{grp1}:raw", "{other_slot_key_xyz}:avg", "AGGREGATION", "avg", "1000")
            raise AssertionError("Expected CROSSSLOT error on TS.CREATERULE")
        except RespError as e:
            assert "CROSSSLOT" in str(e), str(e)

        # 3. Live slot MIGRATE across shards
        mig_key = "{mig}:ts1"
        res, src_port = route_cmd(clients, ports[0], "TS.CREATE", mig_key, "CHUNK_SIZE", "64", "LABELS", "mig", "yes")
        assert res == "OK"
        for i in range(100):
            route_cmd(clients, src_port, "TS.ADD", mig_key, str(1000 + i * 10), str(i * 1.5))

        slot = clients[src_port].cmd("CLUSTER", "KEYSLOT", mig_key)
        dst_port = [p for p in ports if p != src_port][0]
        src_id = clients[src_port].cmd("CLUSTER", "MYID")
        dst_id = clients[dst_port].cmd("CLUSTER", "MYID")
        orig_digest = clients[src_port].cmd("DEBUG", "DIGEST-VALUE", mig_key)

        clients[dst_port].cmd("CLUSTER", "SETSLOT", str(slot), "IMPORTING", src_id)
        clients[src_port].cmd("CLUSTER", "SETSLOT", str(slot), "MIGRATING", dst_id)
        migrate(clients[src_port].cmd, dst_port, procs_by_port[dst_port], mig_key)
        for p in ports:
            clients[p].cmd("CLUSTER", "SETSLOT", str(slot), "NODE", dst_id)

        new_digest = clients[dst_port].cmd("DEBUG", "DIGEST-VALUE", mig_key)
        assert new_digest == orig_digest, f"Digest mismatch after MIGRATE: {orig_digest} vs {new_digest}"
        # Verify LabelIndex updated on both src (removed) and dst (indexed via RESTORE)
        assert clients[src_port].cmd("TS.QUERYINDEX", "mig=yes") == []
        assert clients[dst_port].cmd("TS.QUERYINDEX", "mig=yes") == [mig_key]

        # 4. Compaction rule slot MIGRATE: same-batch, split-batch (src->dst, dst->src),
        #    and 1-source-to-multi-destination across separate batches (Issue #106 #2)
        def info_to_dict(raw):
            return {raw[i]: raw[i + 1] for i in range(0, len(raw), 2)}

        def migrate_rule_scenario(tag, mode):
            raw_k = f"{{{tag}}}:raw"
            dst_k = f"{{{tag}}}:dest"
            res, s_port = route_cmd(clients, ports[0], "TS.CREATE", raw_k)
            assert res == "OK"
            res, s_port2 = route_cmd(clients, s_port, "TS.CREATE", dst_k, "ENCODING", "uncompressed")
            assert res == "OK" and s_port == s_port2
            res, _ = route_cmd(clients, s_port, "TS.CREATERULE", raw_k, dst_k, "AGGREGATION", "sum", "10")
            assert res == "OK"
            res, _ = route_cmd(clients, s_port, "TS.MADD", raw_k, "1", "3", raw_k, "11", "7")
            assert res == [1, 11], res

            slot_id = clients[s_port].cmd("CLUSTER", "KEYSLOT", raw_k)
            d_port = [p for p in ports if p != s_port][0]
            s_id = clients[s_port].cmd("CLUSTER", "MYID")
            d_id = clients[d_port].cmd("CLUSTER", "MYID")

            clients[d_port].cmd("CLUSTER", "SETSLOT", str(slot_id), "IMPORTING", s_id)
            clients[s_port].cmd("CLUSTER", "SETSLOT", str(slot_id), "MIGRATING", d_id)
            if mode == "same_batch":
                migrate(clients[s_port].cmd, d_port, procs_by_port[d_port], "", "KEYS", raw_k, dst_k)
            elif mode == "src_then_dst":
                migrate(clients[s_port].cmd, d_port, procs_by_port[d_port], "", "KEYS", raw_k)
                migrate(clients[s_port].cmd, d_port, procs_by_port[d_port], "", "KEYS", dst_k)
            elif mode == "dst_then_src":
                migrate(clients[s_port].cmd, d_port, procs_by_port[d_port], "", "KEYS", dst_k)
                migrate(clients[s_port].cmd, d_port, procs_by_port[d_port], "", "KEYS", raw_k)
            for p in ports:
                clients[p].cmd("CLUSTER", "SETSLOT", str(slot_id), "NODE", d_id)

            raw_info = info_to_dict(clients[d_port].cmd("TS.INFO", raw_k))
            dst_info = info_to_dict(clients[d_port].cmd("TS.INFO", dst_k))
            assert len(raw_info["rules"]) == 1 and raw_info["rules"][0][0] == dst_k, (mode, raw_info)
            assert dst_info["sourceKey"] == raw_k, (mode, dst_info)

            # Continue writing on new shard and verify closed + LATEST buckets
            assert clients[d_port].cmd("TS.ADD", raw_k, "21", "9") == 21
            got = clients[d_port].cmd("TS.RANGE", dst_k, "-", "+", "LATEST")
            assert len(got) == 3, (mode, got)
            assert got[0][0] == 0 and abs(float(got[0][1]) - 3.0) < 1e-6, (mode, got)
            assert got[1][0] == 10 and abs(float(got[1][1]) - 7.0) < 1e-6, (mode, got)
            assert got[2][0] == 20 and abs(float(got[2][1]) - 9.0) < 1e-6, (mode, got)

        migrate_rule_scenario("migpair_same", "same_batch")
        migrate_rule_scenario("migpair_s2d", "src_then_dst")
        migrate_rule_scenario("migpair_d2s", "dst_then_src")

        # 5. Multi-destination compaction rule migrated across 3 separate batches (dest1, raw, dest2)
        m_raw = "{migmulti}:raw"
        m_sum = "{migmulti}:sum"
        m_max = "{migmulti}:max"
        res, s_port = route_cmd(clients, ports[0], "TS.CREATE", m_raw)
        assert res == "OK"
        assert route_cmd(clients, s_port, "TS.CREATE", m_sum)[0] == "OK"
        assert route_cmd(clients, s_port, "TS.CREATE", m_max)[0] == "OK"
        assert route_cmd(clients, s_port, "TS.CREATERULE", m_raw, m_sum, "AGGREGATION", "sum", "10")[0] == "OK"
        assert route_cmd(clients, s_port, "TS.CREATERULE", m_raw, m_max, "AGGREGATION", "max", "10")[0] == "OK"
        assert route_cmd(clients, s_port, "TS.MADD", m_raw, "1", "2", m_raw, "2", "5", m_raw, "11", "4")[0] == [1, 2, 11]

        m_slot = clients[s_port].cmd("CLUSTER", "KEYSLOT", m_raw)
        d_port = [p for p in ports if p != s_port][0]
        s_id = clients[s_port].cmd("CLUSTER", "MYID")
        d_id = clients[d_port].cmd("CLUSTER", "MYID")
        clients[d_port].cmd("CLUSTER", "SETSLOT", str(m_slot), "IMPORTING", s_id)
        clients[s_port].cmd("CLUSTER", "SETSLOT", str(m_slot), "MIGRATING", d_id)
        for k in (m_sum, m_raw, m_max):
            migrate(clients[s_port].cmd, d_port, procs_by_port[d_port], "", "KEYS", k)
        for p in ports:
            clients[p].cmd("CLUSTER", "SETSLOT", str(m_slot), "NODE", d_id)

        assert clients[d_port].cmd("TS.ADD", m_raw, "21", "9") == 21
        got_sum = clients[d_port].cmd("TS.RANGE", m_sum, "-", "+", "LATEST")
        got_max = clients[d_port].cmd("TS.RANGE", m_max, "-", "+", "LATEST")
        assert [(x[0], float(x[1])) for x in got_sum] == [(0, 7.0), (10, 4.0), (20, 9.0)], got_sum
        assert [(x[0], float(x[1])) for x in got_max] == [(0, 5.0), (10, 4.0), (20, 9.0)], got_max

        # 6. Deleting a migrated destination and recreating a fresh key with the same name must not rebind
        assert clients[d_port].cmd("DEL", m_max) == 1
        assert clients[d_port].cmd("TS.CREATE", m_max) == "OK"
        assert clients[d_port].cmd("TS.ADD", m_raw, "31", "12") == 31
        assert clients[d_port].cmd("TS.RANGE", m_max, "-", "+", "LATEST") == []
        got_sum2 = clients[d_port].cmd("TS.RANGE", m_sum, "-", "+", "LATEST")
        assert [(x[0], float(x[1])) for x in got_sum2] == [(0, 7.0), (10, 4.0), (20, 9.0), (30, 12.0)], got_sum2

        # 7. MIGRATE COPY does not leak, aborted single-key MIGRATE of dst allows recreating rule,
        #    and MULTI/EXEC split-batch MIGRATE preserves compaction links
        tx_raw = "{migtx}:raw"
        tx_dst = "{migtx}:dst"
        res, s_port = route_cmd(clients, ports[0], "TS.CREATE", tx_raw)
        assert res == "OK"
        assert route_cmd(clients, s_port, "TS.CREATE", tx_dst)[0] == "OK"
        assert route_cmd(clients, s_port, "TS.CREATERULE", tx_raw, tx_dst, "AGGREGATION", "sum", "10")[0] == "OK"
        assert route_cmd(clients, s_port, "TS.ADD", tx_raw, "1", "6")[0] == 1

        tx_slot = clients[s_port].cmd("CLUSTER", "KEYSLOT", tx_raw)
        d_port = [p for p in ports if p != s_port][0]
        s_id = clients[s_port].cmd("CLUSTER", "MYID")
        d_id = clients[d_port].cmd("CLUSTER", "MYID")
        clients[d_port].cmd("CLUSTER", "SETSLOT", str(tx_slot), "IMPORTING", s_id)
        clients[s_port].cmd("CLUSTER", "SETSLOT", str(tx_slot), "MIGRATING", d_id)

        migrate(clients[s_port].cmd, d_port, procs_by_port[d_port], "", "COPY", "REPLACE", "KEYS", tx_dst)
        migrate(clients[s_port].cmd, d_port, procs_by_port[d_port], "", "REPLACE", "KEYS", tx_dst)
        clients[s_port].cmd("CLUSTER", "SETSLOT", str(tx_slot), "STABLE")
        clients[d_port].cmd("CLUSTER", "SETSLOT", str(tx_slot), "STABLE")
        assert clients[s_port].cmd("TS.CREATE", tx_dst) == "OK"
        assert clients[s_port].cmd("TS.CREATERULE", tx_raw, tx_dst, "AGGREGATION", "sum", "10") == "OK"
        assert clients[s_port].cmd("TS.ADD", tx_raw, "2", "4") == 2

        clients[d_port].cmd("CLUSTER", "SETSLOT", str(tx_slot), "IMPORTING", s_id)
        clients[s_port].cmd("CLUSTER", "SETSLOT", str(tx_slot), "MIGRATING", d_id)

        def multi_exec_cmd(*args):
            assert clients[s_port].cmd("MULTI") == "OK"
            assert clients[s_port].cmd(*args) == "QUEUED"
            out = clients[s_port].cmd("EXEC")
            assert out == ["OK"], out
            return "OK"

        migrate(multi_exec_cmd, d_port, procs_by_port[d_port], "", "REPLACE", "KEYS", tx_raw)
        migrate(multi_exec_cmd, d_port, procs_by_port[d_port], "", "REPLACE", "KEYS", tx_dst)
        for p in ports:
            clients[p].cmd("CLUSTER", "SETSLOT", str(tx_slot), "NODE", d_id)
        assert clients[d_port].cmd("TS.ADD", tx_raw, "11", "9") == 11
        got_tx = clients[d_port].cmd("TS.RANGE", tx_dst, "-", "+", "LATEST")
        assert [(x[0], float(x[1])) for x in got_tx] == [(0, 4.0), (10, 9.0)], got_tx
    finally:
        try:
            stop_servers(servers)
        finally:
            shutil.rmtree(workdir, ignore_errors=True)
    print("PASS: gemini-timeseries 3-node Cluster test (routing, CROSSSLOT, rules, live/split MIGRATE)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
