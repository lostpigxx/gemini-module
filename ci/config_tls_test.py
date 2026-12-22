#!/usr/bin/env python3
"""Integration test for:
  1. Native Redis 7 / Valkey 9 CONFIG GET / SET / REWRITE across all nine modules.
  2. Cluster RPC mTLS on a three-node Redis 7 / Valkey 9 Cluster.

Usage:
  python3 ci/config_tls_test.py  # defaults to ./build/gemini_*.so
"""

from __future__ import annotations

import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

from cluster_helpers import bus_port, cluster_ports
from cluster_servers import cluster_client, node_clients, start_node, stop_nodes

import redis


def find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def server_bin() -> str:
    for env_key in ("VALKEY_SERVER_BIN", "REDIS_SERVER_BIN", "REDIS_SERVER"):
        if os.environ.get(env_key):
            return os.environ[env_key]
    p = shutil.which("valkey-server")
    if p:
        return p
    raise RuntimeError("valkey-server not found in PATH")


def wait_ping(port: int, proc: subprocess.Popen, timeout: float = 10.0) -> redis.Redis:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"Server pid {proc.pid} on port {port} exited with {proc.returncode}")
        try:
            c = redis.Redis(host="127.0.0.1", port=port, decode_responses=True, protocol=2)
            if c.ping():
                assert c.info("server")["process_id"] == proc.pid, port
                return c
        except redis.ConnectionError:
            time.sleep(0.1)
    raise RuntimeError(f"Server on port {port} did not respond to PING")


def stop_proc(proc: subprocess.Popen | None) -> None:
    if not proc:
        return
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)


def test_json_rejects_positional_mode(json_so: str) -> None:
    with tempfile.TemporaryDirectory(prefix="gemini_json_config_") as directory:
        result = subprocess.run(
            [server_bin(), "--port", "0", "--unixsocket", os.path.join(directory, "test.sock"),
             "--dir", directory, "--loadmodule", os.path.abspath(json_so), "COMPAT"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=5, check=False,
        )
        assert result.returncode != 0 and "GeminiJSON.compat-mode" in result.stdout, result.stdout


def test_native_config_rewrite(
    bloom_so: str, json_so: str, search_so: str, bitmap_so: str, ts_so: str, graph_so: str, rl_so: str, queue_so: str, crdt_so: str
) -> None:
    print("=== [1/2] Native CONFIG GET / SET / CONFIG REWRITE across all 9 modules ===")
    workdir = tempfile.mkdtemp(prefix="gemini_cfg_rewrite_")
    conf_path = os.path.join(workdir, "redis.conf")
    port = find_free_port()
    with open(conf_path, "w", encoding="utf-8") as f:
        f.write(
            f"bind 127.0.0.1\n"
            f"port {port}\n"
            f"dir {workdir}\n"
            f"save \"\"\n"
            f"appendonly no\n"
            f"loglevel warning\n"
            f"loadmodule {os.path.abspath(bloom_so)}\n"
            f"loadmodule {os.path.abspath(json_so)}\n"
            f"loadmodule {os.path.abspath(search_so)}\n"
            f"loadmodule {os.path.abspath(bitmap_so)}\n"
            f"loadmodule {os.path.abspath(ts_so)}\n"
            f"loadmodule {os.path.abspath(graph_so)}\n"
            f"loadmodule {os.path.abspath(rl_so)}\n"
            f"loadmodule {os.path.abspath(queue_so)}\n"
            f"loadmodule {os.path.abspath(crdt_so)}\n"
            f"GeminiCRDT.site-id cfgtest\n"
        )

    srv = server_bin()
    proc = None
    try:
        proc = subprocess.Popen([srv, conf_path])
        r = wait_ping(port, proc)

        # Verify all 9 module namespaces are exposed via native CONFIG GET
        bf_cfg = r.config_get("GeminiBloom.*")
        js_cfg = r.config_get("GeminiJSON.*")
        bm_cfg = r.config_get("GeminiBitmap.*")
        ft_cfg = r.config_get("GeminiSearch.*")
        ts_cfg = r.config_get("GeminiTimeSeries.*")
        gr_cfg = r.config_get("GeminiGraph.*")
        rl_cfg = r.config_get("GeminiRateLimit.*")
        q_cfg = r.config_get("GeminiQueue.*")
        crdt_cfg = r.config_get("GeminiCRDT.*")
        assert "GeminiBloom.bf-initial-size" in bf_cfg, bf_cfg
        assert "GeminiJSON.compat-mode" in js_cfg, js_cfg
        assert "GeminiBitmap.aof-chunk-bytes" in bm_cfg, bm_cfg
        assert "GeminiSearch.timeout" in ft_cfg, ft_cfg
        assert "GeminiSearch.aof-partial-merge" not in ft_cfg, ft_cfg
        assert "GeminiSearch.cluster-tls-enabled" in ft_cfg, ft_cfg
        assert "GeminiTimeSeries.chunk-type" in ts_cfg, ts_cfg
        assert "GeminiTimeSeries.duplicate-policy" in ts_cfg, ts_cfg
        assert "GeminiGraph.max-depth" in gr_cfg, gr_cfg
        assert "GeminiGraph.ppr-max-iters" in gr_cfg, gr_cfg
        assert "GeminiRateLimit.max-rules-per-key" in rl_cfg, rl_cfg
        assert "GeminiRateLimit.default-lease-ttl-ms" in rl_cfg, rl_cfg
        assert "GeminiQueue.max-jobs-per-key" in q_cfg, q_cfg
        assert "GeminiQueue.tick-interval-ms" in q_cfg, q_cfg
        assert crdt_cfg.get("GeminiCRDT.site-id") == "cfgtest", crdt_cfg
        assert "GeminiCRDT.max-clock-drift-ms" in crdt_cfg, crdt_cfg
        assert "GeminiCRDT.auto-gc" in crdt_cfg, crdt_cfg
        assert "GeminiCRDT.max-tombstones" in crdt_cfg, crdt_cfg
        assert "GeminiCRDT.writer-compact-threshold" in crdt_cfg, crdt_cfg

        # Mutate configs via native CONFIG SET
        r.config_set("GeminiBloom.bf-initial-size", "512")
        r.config_set("GeminiBloom.bf-error-rate", "0.005")
        r.config_set("GeminiBitmap.aof-chunk-bytes", "131072")
        r.config_set("GeminiBitmap.auto-optimize-on-op", "yes")
        r.config_set("GeminiSearch.timeout", "1234")
        r.config_set("GeminiSearch.default-scorer", "TFIDF")
        r.config_set("GeminiSearch.on-timeout", "RETURN")
        r.config_set("GeminiSearch.cluster-bm25-dfs", "yes")
        r.config_set("GeminiTimeSeries.chunk-type", "uncompressed")
        r.config_set("GeminiTimeSeries.duplicate-policy", "last")
        r.config_set("GeminiTimeSeries.ignore-max-val-diff", "1e-7")
        r.config_set("GeminiGraph.max-depth", "12")
        r.config_set("GeminiGraph.ppr-max-iters", "80")
        r.config_set("GeminiRateLimit.max-rules-per-key", "32")
        r.config_set("GeminiRateLimit.default-lease-ttl-ms", "45000")
        r.config_set("GeminiQueue.max-jobs-per-key", "50000")
        r.config_set("GeminiQueue.tick-interval-ms", "100")
        r.config_set("GeminiCRDT.max-clock-drift-ms", "12000")
        r.config_set("GeminiCRDT.auto-gc", "no")
        r.config_set("GeminiCRDT.max-tombstones", "2048")
        r.config_set("GeminiCRDT.writer-compact-threshold", "128")

        # Verify FT.CONFIG reflects CONFIG SET immediately
        ft_to = r.execute_command("FT.CONFIG", "GET", "TIMEOUT")
        assert ft_to == [["TIMEOUT", "1234"]], f"FT.CONFIG out of sync: {ft_to}"
        ft_sc = r.execute_command("FT.CONFIG", "GET", "DEFAULT_SCORER")
        assert ft_sc == [["DEFAULT_SCORER", "TFIDF"]], f"FT.CONFIG scorer out of sync: {ft_sc}"

        # Verify immutable configs reject runtime CONFIG SET
        for imm in ("GeminiJSON.compat-mode", "GeminiSearch.cluster-tls-enabled", "GeminiCRDT.site-id"):
            try:
                r.config_set(imm, "yes")
                raise AssertionError(f"Expected immutable config {imm} to reject CONFIG SET")
            except redis.ResponseError:
                pass

        # Persist via CONFIG REWRITE and restart server
        r.config_rewrite()
        r.close()
        stop_proc(proc)
        proc = None

        proc = subprocess.Popen([srv, conf_path])
        r = wait_ping(port, proc)
        assert r.config_get("GeminiBloom.bf-initial-size")["GeminiBloom.bf-initial-size"] == "512"
        assert r.config_get("GeminiBloom.bf-error-rate")["GeminiBloom.bf-error-rate"] == "0.005"
        assert r.config_get("GeminiBitmap.aof-chunk-bytes")["GeminiBitmap.aof-chunk-bytes"] == "131072"
        assert r.config_get("GeminiBitmap.auto-optimize-on-op")["GeminiBitmap.auto-optimize-on-op"] == "yes"
        assert r.config_get("GeminiSearch.timeout")["GeminiSearch.timeout"] == "1234"
        assert r.config_get("GeminiSearch.default-scorer")["GeminiSearch.default-scorer"] == "TFIDF"
        assert r.config_get("GeminiSearch.on-timeout")["GeminiSearch.on-timeout"] == "RETURN"
        assert r.config_get("GeminiSearch.cluster-bm25-dfs")["GeminiSearch.cluster-bm25-dfs"] == "yes"
        assert r.config_get("GeminiTimeSeries.chunk-type")["GeminiTimeSeries.chunk-type"] == "uncompressed"
        assert r.config_get("GeminiTimeSeries.duplicate-policy")["GeminiTimeSeries.duplicate-policy"] == "last"
        assert abs(float(r.config_get("GeminiTimeSeries.ignore-max-val-diff")["GeminiTimeSeries.ignore-max-val-diff"]) - 1e-7) < 1e-12
        assert r.config_get("GeminiGraph.max-depth")["GeminiGraph.max-depth"] == "12"
        assert r.config_get("GeminiGraph.ppr-max-iters")["GeminiGraph.ppr-max-iters"] == "80"
        assert r.config_get("GeminiRateLimit.max-rules-per-key")["GeminiRateLimit.max-rules-per-key"] == "32"
        assert r.config_get("GeminiRateLimit.default-lease-ttl-ms")["GeminiRateLimit.default-lease-ttl-ms"] == "45000"
        assert r.config_get("GeminiQueue.max-jobs-per-key")["GeminiQueue.max-jobs-per-key"] == "50000"
        assert r.config_get("GeminiQueue.tick-interval-ms")["GeminiQueue.tick-interval-ms"] == "100"
        assert r.config_get("GeminiCRDT.site-id")["GeminiCRDT.site-id"] == "cfgtest"
        assert r.config_get("GeminiCRDT.max-clock-drift-ms")["GeminiCRDT.max-clock-drift-ms"] == "12000"
        assert r.config_get("GeminiCRDT.auto-gc")["GeminiCRDT.auto-gc"] == "no"
        assert r.config_get("GeminiCRDT.max-tombstones")["GeminiCRDT.max-tombstones"] == "2048"
        assert r.config_get("GeminiCRDT.writer-compact-threshold")["GeminiCRDT.writer-compact-threshold"] == "128"
        r.close()
        print("  PASS: Native CONFIG GET/SET/REWRITE verified across all 9 modules")
    finally:
        stop_proc(proc)
        shutil.rmtree(workdir, ignore_errors=True)


def test_cluster_rpc_loopback(search_so: str) -> None:
    # Use the address read back from the listener. A wildcard request must
    # still be confined to loopback without a token or mutual TLS.
    port = cluster_ports(1)[0]
    with tempfile.TemporaryDirectory(prefix="gemini_rpc_bind_") as workdir:
        logfile = os.path.join(workdir, "server.log")
        proc = subprocess.Popen([
            server_bin(), "--bind", "127.0.0.1", "--port", str(port),
            "--cluster-port", str(bus_port(port)),
            "--dir", workdir, "--save", "", "--cluster-enabled", "yes",
            "--logfile", logfile, "--loglevel", "notice",
            "--loadmodule", os.path.abspath(search_so), "CLUSTER_RPC_BIND", "0.0.0.0",
        ])
        try:
            wait_ping(port, proc).close()
            with open(logfile, encoding="utf-8") as log:
                assert "RPC server listening on 127.0.0.1:" in log.read()
        finally:
            stop_proc(proc)
    print("  PASS: Cluster RPC without authentication stays on loopback")


def test_cluster_rpc_mtls(search_so: str) -> None:
    print("=== [2/2] 3-Node Cluster RPC mTLS (GeminiSearch.cluster-tls-*) ===")
    if not shutil.which("openssl"):
        raise RuntimeError("Missing openssl for Cluster mTLS tests")

    workdir = tempfile.mkdtemp(prefix="gemini_cluster_mtls_")
    procs: list[subprocess.Popen] = []
    clients, rc = [], None
    try:
        # Generate CA + node cert/key
        ca_key = os.path.join(workdir, "ca.key")
        ca_crt = os.path.join(workdir, "ca.crt")
        node_key = os.path.join(workdir, "node.key")
        node_csr = os.path.join(workdir, "node.csr")
        node_crt = os.path.join(workdir, "node.crt")
        extensions = os.path.join(workdir, "node.ext")
        with open(extensions, "w") as out:
            out.write("subjectAltName=IP:127.0.0.1\n")
        subprocess.check_call(
            ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
             "-keyout", ca_key, "-out", ca_crt, "-days", "1", "-subj", "/CN=GeminiTestCA"],
            stdout=subprocess.DEVNULL,
        )
        subprocess.check_call(
            ["openssl", "req", "-newkey", "rsa:2048", "-nodes",
             "-keyout", node_key, "-out", node_csr, "-subj", "/CN=127.0.0.1"],
            stdout=subprocess.DEVNULL,
        )
        subprocess.check_call(
            ["openssl", "x509", "-req", "-in", node_csr, "-CA", ca_crt, "-CAkey", ca_key,
             "-CAcreateserial", "-extfile", extensions, "-out", node_crt, "-days", "1"],
            stdout=subprocess.DEVNULL,
        )

        ports = cluster_ports(3)
        srv = server_bin()
        for idx, p in enumerate(ports):
            ndir = os.path.join(workdir, f"n{idx}")
            os.makedirs(ndir, exist_ok=True)
            cmd = [
                srv,
                "--bind", "127.0.0.1",
                "--port", str(p),
                "--dir", ndir,
                "--save", "",
                "--appendonly", "no",
                "--loglevel", "warning",
                "--cluster-port", str(bus_port(p)),
                "--cluster-enabled", "yes",
                "--cluster-config-file", f"nodes_{idx}.conf",
                "--cluster-node-timeout", "5000",
                "--loadmodule", os.path.abspath(search_so),
                "--GeminiSearch.cluster-tls-enabled", "yes",
                "--GeminiSearch.cluster-tls-cert-file", node_crt,
                "--GeminiSearch.cluster-tls-key-file", node_key,
                "--GeminiSearch.cluster-tls-ca-file", ca_crt,
                "--GeminiSearch.cluster-tls-auth-clients", "yes",
            ]
            procs.append(start_node(cmd, p, ndir))

        clients = node_clients(ports, decode_responses=True, protocol=2)
        # Verify INFO GeminiSearch reports cluster_rpc_tls:1 on all 3 nodes
        for idx, c in enumerate(clients):
            info_res = c.execute_command("INFO", "GeminiSearch")
            if isinstance(info_res, dict):
                tls_val = info_res.get("GeminiSearch_cluster_rpc_tls", info_res.get("cluster_rpc_tls"))
                assert int(tls_val) == 1, f"Node {idx} missing cluster_rpc_tls=1: {info_res}"
            else:
                info_txt = info_res.decode() if isinstance(info_res, bytes) else str(info_res)
                assert "cluster_rpc_tls:1" in info_txt, f"Node {idx} missing cluster_rpc_tls:1:\n{info_txt}"

        # Form 3-node cluster
        slot_ranges = [(0, 5460), (5461, 10922), (10923, 16383)]
        for c, (lo, hi) in zip(clients, slot_ranges):
            c.execute_command("CLUSTER", "ADDSLOTS", *range(lo, hi + 1))
        for p in ports[1:]:
            clients[0].execute_command("CLUSTER", "MEET", "127.0.0.1", p, bus_port(p))

        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            if all("cluster_state:ok" in c.execute_command("CLUSTER", "INFO") for c in clients):
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("Cluster did not reach cluster_state:ok")

        # Wait for Cluster Bus Hello RPC port discovery & verify mTLS RPC PING
        deadline = time.monotonic() + 15.0
        ping_ok = False
        while time.monotonic() < deadline:
            res = clients[0].execute_command("FT._DEBUG", "CLUSTER", "PING", "2000")
            flat = str(res)
            if flat.count("OK") >= 2 or flat.count("ok") >= 2:
                ping_ok = True
                break
            time.sleep(0.2)
        assert ping_ok, f"mTLS FT._DEBUG CLUSTER PING failed: {res}"

        # Distributed DDL broadcast + cross-shard FT.SEARCH over mTLS
        clients[0].execute_command(
            "FT.CREATE", "tlsidx", "ON", "HASH", "PREFIX", "1", "tdoc:",
            "SCHEMA", "title", "TEXT", "score", "NUMERIC", "SORTABLE",
        )
        rc = cluster_client(host="127.0.0.1", port=ports[0], decode_responses=True, protocol=2)
        for i in range(30):
            rc.hset(f"tdoc:{i}", mapping={"title": f"mtls cluster item {i}", "score": str(i * 10)})

        res = clients[0].execute_command("FT.SEARCH", "tlsidx", "mtls", "NOCONTENT", "LIMIT", "0", "50")
        total = int(res["total_results"]) if isinstance(res, dict) else int(res[0])
        assert total == 30, f"Expected 30 hits over mTLS cluster search, got: {res}"

        agg = clients[0].execute_command(
            "FT.AGGREGATE", "tlsidx", "*", "GROUPBY", "0", "REDUCE", "COUNT", "0", "AS", "cnt"
        )
        agg_cnt = len(agg["results"]) if isinstance(agg, dict) else int(agg[0])
        assert agg_cnt == 1 and "30" in str(agg), f"Expected count=30 over mTLS FT.AGGREGATE, got: {agg}"

    finally:
        try:
            stop_nodes(procs)
        finally:
            if rc:
                rc.close()
            for c in clients:
                c.close()
            shutil.rmtree(workdir, ignore_errors=True)
    print("  PASS: 3-Node Cluster RPC mTLS (PING + DDL + FT.SEARCH + FT.AGGREGATE)")


def main() -> int:
    bloom_so = sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_bloom.so"
    json_so = sys.argv[2] if len(sys.argv) > 2 else "./build/gemini_json.so"
    search_so = sys.argv[3] if len(sys.argv) > 3 else "./build/gemini_search.so"
    bitmap_so = sys.argv[4] if len(sys.argv) > 4 else "./build/gemini_bitmap.so"
    ts_so = sys.argv[5] if len(sys.argv) > 5 else "./build/gemini_timeseries.so"
    graph_so = sys.argv[6] if len(sys.argv) > 6 else "./build/gemini_graph.so"
    rl_so = sys.argv[7] if len(sys.argv) > 7 else "./build/gemini_ratelimit.so"
    queue_so = sys.argv[8] if len(sys.argv) > 8 else "./build/gemini_queue.so"
    crdt_so = sys.argv[9] if len(sys.argv) > 9 else "./build/gemini_crdt.so"

    for p in (bloom_so, json_so, search_so, bitmap_so, ts_so, graph_so, rl_so, queue_so, crdt_so):
        if not os.path.exists(p):
            print(f"ERROR: module not found: {p}", file=sys.stderr)
            return 1

    test_json_rejects_positional_mode(json_so)
    test_native_config_rewrite(bloom_so, json_so, search_so, bitmap_so, ts_so, graph_so, rl_so, queue_so, crdt_so)
    test_cluster_rpc_loopback(search_so)
    test_cluster_rpc_mtls(search_so)
    print("\nAll native CONFIG & Cluster RPC mTLS tests PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
