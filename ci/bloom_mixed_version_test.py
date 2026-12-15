#!/usr/bin/env python3
"""Comprehensive 4-boundary mixed-version verification: HEAD <-> 9670937 (1.5.2).

Covers all 4 reviewer boundaries + precheck verification:
  Boundary 1: multi1024  — single CF.INSERT creating 1,024 layers (1 B/layer)
  Boundary 2: multi1025  — single CF.INSERT creating 1,025 layers (1 B/layer)
  Boundary 3: large32m   — CF.RESERVE 33554432 BUCKETSIZE 1 (32 MiB layer 0)
  Boundary 4: large64m   — CF.RESERVE 33554433 BUCKETSIZE 1 (64 MiB layer 0, out of
                           mixed-version online-repl / incremental-AOF scope)

Matrix verified:
  1. Online replication: HEAD master -> 9670937 replica
     - multi1024: WAIT=1, replica EXISTS=1, CF.COUNT=1024, CF.EXISTS=1
     - multi1025: WAIT=1, replica EXISTS=1, CF.COUNT=1025, CF.EXISTS=1  (NOW FIXED!)
     - large32m:  WAIT=1, replica EXISTS=1, CF.EXISTS(probe)=1
     - large64m:  confirmed out-of-scope (9670937 rejects MAXEXPANSIONS), AND
                  bloom_compat_precheck.py --host flags both multi1025 (>1024 layers)
                  and large64m (>32 MiB) with exit code 2!
  2. Incremental AOF rollback (before BGREWRITEAOF): HEAD AOF -> 9670937 restart
     under BOTH aof-use-rdb-preamble=no and aof-use-rdb-preamble=yes:
     - multi1024: recovered on 9670937 with CF.COUNT=1024
     - multi1025: recovered on 9670937 with CF.COUNT=1025  (NOW FIXED!)
     - large32m:  recovered on 9670937 with CF.EXISTS(probe)=1
     - bloom_compat_precheck.py --aof passes (exit 0) for these 3 keys!
     - large64m:  bloom_compat_precheck.py --aof detects MAXEXPANSIONS (exit 2)
  3. Rewritten AOF (BGREWRITEAOF) rollback: HEAD AOF -> 9670937 restart
     under BOTH aof-use-rdb-preamble=no and aof-use-rdb-preamble=yes:
     - multi1024 + large32m + large64m (all <= 1024 layers): ALL 3 recovered on 9670937!
     - multi1025 (1025 layers): bloom_compat_precheck.py detects >1024 layers BEFORE
       rollback (exit 2), confirming the documented 1.5.2 RDB/BGREWRITEAOF limit.
  4. Reverse direction (recommended rolling upgrade): 9670937 master -> HEAD replica
     - All 4 boundaries (including multi1025 & large64m): WAIT=1, replica matches 100%!
"""

import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time


class RespError(Exception):
    pass


class RespClient:
    def __init__(self, host, port, timeout=15.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.buf = bytearray()

    def close(self):
        try:
            self.sock.close()
        except Exception:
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
                raise EOFError("Connection closed")
            self.buf.extend(chunk)

    def _read_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("Connection closed")
            self.buf.extend(chunk)
        data = bytes(self.buf[:n])
        del self.buf[:n]
        return data

    def _read_resp(self):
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
            length = int(payload)
            if length == -1:
                return None
            data = self._read_exact(length)
            assert self._read_exact(2) == b"\r\n"
            return data
        if prefix == b"*":
            count = int(payload)
            if count == -1:
                return None
            return [self._read_resp() for _ in range(count)]
        raise ValueError(f"Unexpected RESP prefix: {line!r}")

    def cmd(self, *args):
        parts = [f"*{len(args)}\r\n".encode()]
        for arg in args:
            b = arg if isinstance(arg, bytes) else str(arg).encode()
            parts.append(f"${len(b)}\r\n".encode())
            parts.append(b)
            parts.append(b"\r\n")
        self.sock.sendall(b"".join(parts))
        return self._read_resp()


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start_redis(module_path, port, workdir, extra_args=None):
    logfile = os.path.join(workdir, f"redis_{port}.log")
    args = [
        "redis-server",
        "--port", str(port),
        "--bind", "127.0.0.1",
        "--daemonize", "no",
        "--dir", workdir,
        "--logfile", logfile,
        "--save", "",
        "--loadmodule", module_path,
    ]
    if extra_args:
        args.extend(extra_args)
    proc = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    deadline = time.time() + 15.0
    while time.time() < deadline:
        try:
            c = RespClient("127.0.0.1", port, timeout=2.0)
            if c.cmd("PING") == "PONG":
                return proc, c, logfile
            c.close()
        except Exception:
            if proc.poll() is not None:
                break
            time.sleep(0.05)
    log_text = ""
    if os.path.exists(logfile):
        with open(logfile, "r", errors="replace") as f:
            log_text = f.read()
    stop_redis(proc)
    raise RuntimeError(f"redis-server failed to start on {port}:\n{log_text}")


def stop_redis(proc, client=None):
    if client is not None:
        try:
            client.cmd("SHUTDOWN", "NOSAVE")
        except Exception:
            pass
        client.close()
    if proc is not None and proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def wait_replica_up(c_r):
    deadline = time.time() + 15.0
    while time.time() < deadline:
        info = c_r.cmd("INFO", "replication").decode()
        if "master_link_status:up" in info:
            return
        time.sleep(0.1)
    raise AssertionError("Replica never synced with master")


def wait_bgrewriteaof(c):
    assert c.cmd("BGREWRITEAOF") == "Background append only file rewriting started"
    deadline = time.time() + 20.0
    while time.time() < deadline:
        pinfo = c.cmd("INFO", "persistence").decode()
        if "aof_rewrite_in_progress:0" in pinfo:
            assert "aof_last_bgrewrite_status:ok" in pinfo, f"BGREWRITEAOF failed:\n{pinfo}"
            return
        time.sleep(0.05)
    raise AssertionError("BGREWRITEAOF timed out")


def run_precheck(precheck_script, *extra_args):
    return subprocess.run(
        [sys.executable, precheck_script, *extra_args],
        capture_output=True,
        text=True,
    )


def configure_boundary_params(c):
    for opt, val in [
        ("cf-max-expansions", "1025"),
        ("cf-bucket-size", "1"),
        ("cf-expansion", "1"),
        ("cf-max-iterations", "1"),
    ]:
        assert c.cmd("CONFIG", "SET", f"GeminiBloom.{opt}", val) == "OK"


def test_online_repl_new_to_old(new_mod, old_mod, precheck_script):
    print("\n=== 1. Online replication: HEAD master -> 9670937 replica (4 boundaries) ===")
    d1 = tempfile.mkdtemp(prefix="mix4_m_")
    d2 = tempfile.mkdtemp(prefix="mix4_r_")
    p_m = p_r = None
    c_m = c_r = None
    try:
        mport, rport = free_port(), free_port()
        p_m, c_m, _ = start_redis(new_mod, mport, d1)
        p_r, c_r, log_r = start_redis(
            old_mod, rport, d2, ["--replicaof", "127.0.0.1", str(mport)]
        )
        wait_replica_up(c_r)
        configure_boundary_params(c_m)

        # Boundaries 1 & 2: 1024 and 1025 layers in a single CF.INSERT
        for n in (1024, 1025):
            key = f"multi{n}"
            res = c_m.cmd("CF.INSERT", key, "CAPACITY", "1", "ITEMS", *(["x"] * n))
            assert sum(res) == n, f"{key}: master inserted {sum(res)} != {n}"
            assert c_m.cmd("WAIT", "1", "10000") == 1
            assert c_r.cmd("EXISTS", key) == 1, f"{key}: missing on old replica!"
            assert c_r.cmd("CF.EXISTS", key, "x") == 1
            cnt_r = c_r.cmd("CF.COUNT", key, "x")
            assert cnt_r == n, f"{key}: old replica CF.COUNT={cnt_r} != {n}"
            print(f"  PASS {key}: WAIT=1, old replica EXISTS=1, CF.COUNT={cnt_r}")

        # Boundary 3: 32 MiB single layer
        assert c_m.cmd("CF.RESERVE", "large32m", "33554432", "BUCKETSIZE", "1") == "OK"
        assert c_m.cmd("CF.ADD", "large32m", "probe32") == 1
        assert c_m.cmd("WAIT", "1", "10000") == 1
        assert c_r.cmd("EXISTS", "large32m") == 1, "large32m missing on old replica"
        assert c_r.cmd("CF.EXISTS", "large32m", "probe32") == 1
        assert c_r.cmd("CF.COUNT", "large32m", "probe32") == 1
        print("  PASS large32m (32 MiB): WAIT=1, old replica EXISTS=1, CF.COUNT(probe32)=1")

        # Verify zero errors in old replica log so far
        with open(log_r, "r", errors="replace") as f:
            rlog = f.read()
        assert "ERR" not in rlog, f"Unexpected error in old replica log:\n{rlog}"

        # Boundary 4: 64 MiB single layer (out of mixed-version online-repl scope)
        assert c_m.cmd("CF.RESERVE", "large64m", "33554433", "BUCKETSIZE", "1") == "OK"
        assert c_m.cmd("WAIT", "1", "10000") == 1
        r_exists_64 = c_r.cmd("EXISTS", "large64m")
        assert r_exists_64 == 0, f"Unexpected large64m on 9670937: {r_exists_64}"
        print("  CONFIRMED large64m (64 MiB): outside online-repl envelope (9670937 rejects MAXEXPANSIONS)")

        # Verify precheck catches BOTH multi1025 (>1024 layers for RDB/BGREWRITEAOF) and large64m (>32 MiB)
        pc = run_precheck(precheck_script, "--host", "127.0.0.1", "--port", str(mport))
        assert pc.returncode == 2, f"Expected precheck exit 2, got {pc.returncode}:\n{pc.stdout}\n{pc.stderr}"
        assert "multi1025" in pc.stdout and "numLayers=1025 > 1024" in pc.stdout, pc.stdout
        assert "large64m" in pc.stdout and "32 MiB" in pc.stdout, pc.stdout
        assert "multi1024" not in pc.stdout and "large32m" not in pc.stdout, pc.stdout
        print("  PASS precheck --host: flagged multi1025 (>1024 layers) and large64m (>32 MiB), passed multi1024 & large32m")
    finally:
        stop_redis(p_r, c_r)
        stop_redis(p_m, c_m)
        shutil.rmtree(d1, ignore_errors=True)
        shutil.rmtree(d2, ignore_errors=True)


def test_aof_incremental_rollback(new_mod, old_mod, precheck_script, preamble):
    print(f"\n=== 2. Incremental AOF rollback (HEAD -> 9670937), preamble={preamble} ===")
    d = tempfile.mkdtemp(prefix=f"mix4_aof_inc_{preamble}_")
    p1 = p2 = None
    c1 = c2 = None
    try:
        port1 = free_port()
        p1, c1, _ = start_redis(
            new_mod, port1, d,
            ["--appendonly", "yes", "--appendfsync", "always", "--aof-use-rdb-preamble", preamble],
        )
        configure_boundary_params(c1)
        for n in (1024, 1025):
            res = c1.cmd("CF.INSERT", f"multi{n}", "CAPACITY", "1", "ITEMS", *(["x"] * n))
            assert sum(res) == n
        assert c1.cmd("CF.RESERVE", "large32m", "33554432", "BUCKETSIZE", "1") == "OK"
        assert c1.cmd("CF.ADD", "large32m", "probe32") == 1
        stop_redis(p1, c1)
        p1 = c1 = None

        aof_dir = os.path.join(d, "appendonlydir")
        pc = run_precheck(precheck_script, "--aof", aof_dir)
        assert pc.returncode == 0, f"Expected precheck --aof exit 0, got {pc.returncode}:\n{pc.stdout}\n{pc.stderr}"

        # Rollback to 9670937 and verify ALL 3 keys (multi1024, multi1025, large32m) recover!
        port2 = free_port()
        p2, c2, _ = start_redis(
            old_mod, port2, d,
            ["--appendonly", "yes", "--aof-use-rdb-preamble", preamble],
        )
        assert c2.cmd("CF.COUNT", "multi1024", "x") == 1024
        assert c2.cmd("CF.COUNT", "multi1025", "x") == 1025
        assert c2.cmd("CF.EXISTS", "large32m", "probe32") == 1
        assert c2.cmd("CF.COUNT", "large32m", "probe32") == 1
        print(f"  PASS preamble={preamble}: precheck=0, 9670937 recovered multi1024 (1024), multi1025 (1025), large32m")
    finally:
        stop_redis(p1, c1)
        stop_redis(p2, c2)
        shutil.rmtree(d, ignore_errors=True)


def test_aof_incremental_large64m_precheck(new_mod, precheck_script, preamble):
    print(f"\n=== 3. Incremental AOF precheck for large64m, preamble={preamble} ===")
    d = tempfile.mkdtemp(prefix=f"mix4_aof_64m_{preamble}_")
    p1 = c1 = None
    try:
        port1 = free_port()
        p1, c1, _ = start_redis(
            new_mod, port1, d,
            ["--appendonly", "yes", "--appendfsync", "always", "--aof-use-rdb-preamble", preamble],
        )
        configure_boundary_params(c1)
        assert c1.cmd("CF.RESERVE", "large64m", "33554433", "BUCKETSIZE", "1") == "OK"
        stop_redis(p1, c1)
        p1 = c1 = None

        aof_dir = os.path.join(d, "appendonlydir")
        pc = run_precheck(precheck_script, "--aof", aof_dir)
        assert pc.returncode == 2 and "MAXEXPANSIONS" in pc.stdout, (
            f"Expected precheck --aof to flag MAXEXPANSIONS (exit 2), got {pc.returncode}:\n{pc.stdout}"
        )
        print(f"  PASS preamble={preamble}: precheck --aof flagged large64m MAXEXPANSIONS before rollback")
    finally:
        stop_redis(p1, c1)
        shutil.rmtree(d, ignore_errors=True)


def test_aof_rewrite_rollback(new_mod, old_mod, precheck_script, preamble):
    print(f"\n=== 4. Rewritten AOF (BGREWRITEAOF) rollback (HEAD -> 9670937), preamble={preamble} ===")
    d = tempfile.mkdtemp(prefix=f"mix4_aof_rw_{preamble}_")
    p1 = p2 = None
    c1 = c2 = None
    try:
        port1 = free_port()
        p1, c1, _ = start_redis(
            new_mod, port1, d,
            ["--appendonly", "yes", "--appendfsync", "always", "--aof-use-rdb-preamble", preamble],
        )
        configure_boundary_params(c1)
        res = c1.cmd("CF.INSERT", "multi1024", "CAPACITY", "1", "ITEMS", *(["x"] * 1024))
        assert sum(res) == 1024
        assert c1.cmd("CF.RESERVE", "large32m", "33554432", "BUCKETSIZE", "1") == "OK"
        assert c1.cmd("CF.ADD", "large32m", "probe32") == 1
        assert c1.cmd("CF.RESERVE", "large64m", "33554433", "BUCKETSIZE", "1") == "OK"
        assert c1.cmd("CF.ADD", "large64m", "probe64") == 1
        wait_bgrewriteaof(c1)
        stop_redis(p1, c1)
        p1 = c1 = None

        aof_dir = os.path.join(d, "appendonlydir")
        pc = run_precheck(precheck_script, "--aof", aof_dir)
        assert pc.returncode == 0, f"Expected precheck --aof exit 0 after rewrite, got {pc.returncode}:\n{pc.stdout}"

        port2 = free_port()
        p2, c2, _ = start_redis(
            old_mod, port2, d,
            ["--appendonly", "yes", "--aof-use-rdb-preamble", preamble],
        )
        assert c2.cmd("CF.COUNT", "multi1024", "x") == 1024
        assert c2.cmd("CF.EXISTS", "large32m", "probe32") == 1
        assert c2.cmd("CF.EXISTS", "large64m", "probe64") == 1
        print(f"  PASS preamble={preamble}: after BGREWRITEAOF, 9670937 recovered multi1024, large32m, AND large64m")
    finally:
        stop_redis(p1, c1)
        stop_redis(p2, c2)
        shutil.rmtree(d, ignore_errors=True)


def test_aof_rewrite_1025_precheck(new_mod, precheck_script):
    print("\n=== 5. Rewritten AOF (preamble=no) precheck catches multi1025 (>1024 layers) ===")
    d = tempfile.mkdtemp(prefix="mix4_aof_rw1025_")
    p1 = c1 = None
    try:
        port1 = free_port()
        p1, c1, _ = start_redis(
            new_mod, port1, d,
            ["--appendonly", "yes", "--appendfsync", "always", "--aof-use-rdb-preamble", "no"],
        )
        configure_boundary_params(c1)
        res = c1.cmd("CF.INSERT", "multi1025", "CAPACITY", "1", "ITEMS", *(["x"] * 1025))
        assert sum(res) == 1025
        wait_bgrewriteaof(c1)
        stop_redis(p1, c1)
        p1 = c1 = None

        aof_dir = os.path.join(d, "appendonlydir")
        pc = run_precheck(precheck_script, "--aof", aof_dir)
        assert pc.returncode == 2 and "numLayers=1025 > 1024" in pc.stdout, (
            f"Expected precheck --aof to catch 1025 layers (exit 2), got {pc.returncode}:\n{pc.stdout}"
        )
        print("  PASS: precheck --aof caught multi1025 (>1024 layers) in rewritten AOF before rollback")
    finally:
        stop_redis(p1, c1)
        shutil.rmtree(d, ignore_errors=True)


def test_recommended_upgrade_old_to_new(old_mod, new_mod):
    print("\n=== 6. Recommended upgrade order: 9670937 master -> HEAD replica (all 4 boundaries) ===")
    d1 = tempfile.mkdtemp(prefix="mix4_up_m_")
    d2 = tempfile.mkdtemp(prefix="mix4_up_r_")
    p_m = p_r = None
    c_m = c_r = None
    try:
        mport, rport = free_port(), free_port()
        p_m, c_m, _ = start_redis(old_mod, mport, d1)
        p_r, c_r, _ = start_redis(
            new_mod, rport, d2, ["--replicaof", "127.0.0.1", str(mport)]
        )
        wait_replica_up(c_r)
        # Keep config aligned on old master & new replica (as in rolling upgrade)
        configure_boundary_params(c_m)
        configure_boundary_params(c_r)

        for n in (1024, 1025):
            key = f"multi{n}"
            res = c_m.cmd("CF.INSERT", key, "CAPACITY", "1", "ITEMS", *(["x"] * n))
            assert sum(res) == n
            assert c_m.cmd("WAIT", "1", "10000") == 1
            assert c_r.cmd("CF.COUNT", key, "x") == n
        for key, cap, probe in [("large32m", "33554432", "p32"), ("large64m", "33554433", "p64")]:
            assert c_m.cmd("CF.RESERVE", key, cap, "BUCKETSIZE", "1") == "OK"
            assert c_m.cmd("CF.ADD", key, probe) == 1
            assert c_m.cmd("WAIT", "1", "10000") == 1
            assert c_r.cmd("CF.EXISTS", key, probe) == 1
        print("  PASS: old 9670937 master -> HEAD replica synced all 4 boundaries (1024, 1025, 32 MiB, 64 MiB)")
    finally:
        stop_redis(p_r, c_r)
        stop_redis(p_m, c_m)
        shutil.rmtree(d1, ignore_errors=True)
        shutil.rmtree(d2, ignore_errors=True)


def main():
    if len(sys.argv) not in (3, 4):
        print(
            f"Usage: {sys.argv[0]} <head.so> <9670937.so> [bloom_compat_precheck.py]",
            file=sys.stderr,
        )
        sys.exit(1)
    new_mod = os.path.abspath(sys.argv[1])
    old_mod = os.path.abspath(sys.argv[2])
    precheck = (
        os.path.abspath(sys.argv[3])
        if len(sys.argv) == 4
        else os.path.join(os.path.dirname(os.path.abspath(__file__)), "bloom_compat_precheck.py")
    )

    test_online_repl_new_to_old(new_mod, old_mod, precheck)
    test_aof_incremental_rollback(new_mod, old_mod, precheck, "no")
    test_aof_incremental_rollback(new_mod, old_mod, precheck, "yes")
    test_aof_incremental_large64m_precheck(new_mod, precheck, "no")
    test_aof_incremental_large64m_precheck(new_mod, precheck, "yes")
    test_aof_rewrite_rollback(new_mod, old_mod, precheck, "no")
    test_aof_rewrite_rollback(new_mod, old_mod, precheck, "yes")
    test_aof_rewrite_1025_precheck(new_mod, precheck)
    test_recommended_upgrade_old_to_new(old_mod, new_mod)

    print("\nALL 4-BOUNDARY MIXED-VERSION & PRECHECK TESTS PASSED")


if __name__ == "__main__":
    main()
