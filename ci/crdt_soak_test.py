#!/usr/bin/env python3
"""
Multi-site soak test for gemini-crdt (Redis 7 & Valkey 9).

Three sites run concurrent writers on CRDT keys of all five types while one syncer process per
site (examples/crdt_syncer, direct and HTTP transports, keyspace events) keeps them in sync.
During the run the test rewrites AOF files, restarts site dc2 from its AOF, and fails site dc1
over to its replica. At the end it waits for convergence and asserts:
  - no server crashed;
  - every key has the same state_digest on all sites, counters equal the sum of all increments;
  - all tombstones are collected and dot_conflicts is 0;
  - the replica of dc1 holds the same digests as its primary.

Usage:
  SOAK_DURATION_SEC=30 python3 ci/crdt_soak_test.py [./build/gemini_crdt.so]

Environment: REDIS_SERVER_BIN (server binary), GEMINI_TEST_PORT_BASE (sequential server ports).
"""

from contextlib import ExitStack, closing
import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

from persistence import rewrite_aof
from soak_resp import RespClient as AdminClient

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SYNCER = os.path.join(ROOT, "examples", "crdt_syncer", "crdt_syncer.py")
SYNCER_BIN = os.environ.get("CRDT_SYNCER_BIN", "").strip()
sys.path.insert(0, os.path.dirname(SYNCER))
import crdt_syncer as cs  # noqa: E402

RespClient, RespError = cs.RespClient, cs.RespError
DURATION = float(os.environ.get("SOAK_DURATION_SEC", "30"))
NKEYS = 40


def server_port_base():
    raw = os.environ.get("GEMINI_TEST_PORT_BASE")
    if not raw:
        return None
    base = int(raw)
    if not 1 <= base <= 65532:
        raise ValueError("GEMINI_TEST_PORT_BASE must be in 1..65532 for four consecutive ports")
    return base


def reserve_port(stack, port=0):
    reservation = stack.enter_context(socket.socket())
    if port:
        # Like Valkey, allow a fixed address still in TIME_WAIT after a previous run.
        reservation.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    reservation.bind(("127.0.0.1", port))
    if port:
        # A second SO_REUSEADDR socket can share a bind, but not an active listener.
        reservation.listen()
    return reservation


def launch(cmd, log_path, reservation=None):
    with open(log_path, "ab") as log:
        # Neither executable accepts a bound socket. Release only this child's
        # reservation at handoff; close() is a no-op on subsequent restarts.
        if reservation is not None:
            reservation.close()
        return subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT)


def find_server_bin():
    for env_key in ("VALKEY_SERVER_BIN", "REDIS_SERVER_BIN", "REDIS_SERVER"):
        if os.environ.get(env_key):
            return os.environ[env_key]
    p = shutil.which("valkey-server")
    if p:
        return p
    raise RuntimeError("valkey-server not found in PATH")


def _parse_info(raw):
    text = raw.decode(errors="replace") if isinstance(raw, (bytes, bytearray)) else str(raw)
    out = {}
    for line in text.splitlines():
        if ":" in line and not line.startswith("#"):
            k, v = line.split(":", 1)
            out[k] = v.strip()
    return out


class Server:
    def __init__(self, name, bin_path, mod_path, workdir, reservation, args):
        self.name, self.bin, self.mod = name, bin_path, os.path.abspath(mod_path)
        self.reservation = reservation
        self.port = reservation.getsockname()[1]
        self.dir = os.path.join(workdir, name)
        os.makedirs(self.dir, exist_ok=True)
        self.args = args
        self.proc = None
        self.exits = []
        self.generation = 0

    def start(self):
        cmd = [self.bin, "--bind", "127.0.0.1", "--port", str(self.port), "--dir", self.dir, "--save", "",
               "--enable-debug-command", "yes", "--notify-keyspace-events", "Ed", "--loadmodule", self.mod] + self.args
        self.proc = launch(cmd, os.path.join(self.dir, "server.log"), self.reservation)
        self.generation += 1
        deadline = time.time() + 30
        try:
            while time.time() < deadline:
                if self.proc.poll() is not None:
                    raise RuntimeError("%s pid %d exited (%s) before binding port %d" % (
                        self.name, self.proc.pid, self.proc.returncode, self.port))
                c = None
                try:
                    c = self.client()
                    fields = _parse_info(c.execute("INFO", "server", "persistence"))
                    actual = fields.get("process_id")
                    if actual and actual != str(self.proc.pid):
                        raise RuntimeError("Port %d belongs to pid %s, expected %d" % (
                            self.port, actual, self.proc.pid))
                    if actual == str(self.proc.pid) and fields.get("loading") == "0":
                        c.execute("EXISTS", "__soak_probe__")
                        c.close()
                        return
                except RuntimeError:
                    raise
                except (OSError, RespError, ConnectionError):
                    pass
                finally:
                    if c is not None:
                        c.close()
                time.sleep(0.05)
            raise RuntimeError("%s pid %d failed to start on port %d" % (self.name, self.proc.pid, self.port))
        except Exception:
            if self.proc.poll() is None:
                self.proc.kill()
                self.proc.wait()
            raise

    def stop(self):
        c = None
        try:
            c = self.client()
            fields = _parse_info(c.execute("INFO", "server"))
            if fields.get("process_id") == str(self.proc.pid):
                c.execute("SHUTDOWN", "NOSAVE")
            else:
                self.proc.terminate()
        except ConnectionError:
            pass  # the server closes the connection when it shuts down
        except (OSError, RespError) as e:
            print("SHUTDOWN of %s failed (%s); sending SIGTERM" % (self.name, e))
            self.proc.terminate()
        finally:
            if c is not None:
                c.close()
        try:
            self.exits.append(self.proc.wait(timeout=20))
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.exits.append(self.proc.wait())
        self.proc = None

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def client(self):
        return RespClient("127.0.0.1", self.port, timeout=30)

    def url(self):
        return "redis://127.0.0.1:%d" % self.port


class Site:
    """Primary plus a gate that pauses the writers during restarts and failovers."""

    def __init__(self, name, primary, replica=None):
        self.name, self.primary, self.replica = name, primary, replica
        self.lock = threading.Lock()
        self.cond = threading.Condition(self.lock)
        self.is_open = True
        self.inflight = 0

    def try_enter(self, stop):
        with self.lock:
            while not self.is_open:
                if stop.is_set():
                    return False
                self.cond.wait(timeout=0.2)
            if stop.is_set():
                return False
            self.inflight += 1
            return True

    def exit(self):
        with self.lock:
            self.inflight -= 1
            if self.inflight == 0:
                self.cond.notify_all()

    def pause(self):
        with self.lock:
            self.is_open = False
            if not self.cond.wait_for(lambda: self.inflight == 0, timeout=30):
                raise TimeoutError(f"{self.name} writers did not drain")

    def resume(self):
        with self.lock:
            self.is_open = True
            self.cond.notify_all()


def wait_replica_caught_up(primary, replica, timeout=15.0):
    """Waits until `replica` has applied at least `primary`'s current master_repl_offset."""
    pc = primary.client()
    try:
        target = int(_parse_info(pc.execute("INFO", "replication"))["master_repl_offset"])
    finally:
        pc.close()
    deadline = time.time() + timeout
    while time.time() < deadline:
        rc = replica.client()
        try:
            rinfo = _parse_info(rc.execute("INFO", "replication"))
        finally:
            rc.close()
        if rinfo.get("master_link_status") == "up" and int(rinfo.get("slave_repl_offset", "-1")) >= target:
            return
        time.sleep(0.05)
    raise RuntimeError("replica %s did not catch up to %s offset %d" % (replica.name, primary.name, target))


class Syncers:
    def __init__(self, workdir, http_reservation):
        self.workdir = workdir
        self.procs = {}
        self.http_reservation = http_reservation
        self.http_port = http_reservation.getsockname()[1]

    def start(self, sites):
        self.stop()
        urls = {s.name: s.primary.url() for s in sites}
        for s in sites:
            base_cmd = [SYNCER_BIN] if SYNCER_BIN else [sys.executable, SYNCER]
            cmd = base_cmd + ["--log-level", "WARNING", "run", "--site", s.name,
                   "--redis", urls[s.name], "--scan-interval", "0.3", "--refresh-interval", "1", "--events"]
            for o in sites:
                if o is s:
                    continue
                if o.name == "dc3":
                    cmd += ["--peer", "dc3=http://127.0.0.1:%d" % self.http_port]
                else:
                    cmd += ["--peer", "%s=%s" % (o.name, urls[o.name])]
            listener = None
            if s.name == "dc3":
                cmd += ["--listen", "127.0.0.1:%d" % self.http_port]
                listener = self.http_reservation
            log_path = os.path.join(self.workdir, "syncer_%s.log" % s.name)
            self.procs[s.name] = launch(cmd, log_path, listener)
        time.sleep(0.5)

    def stop(self):
        for p in self.procs.values():
            p.terminate()
            try:
                p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
        self.procs = {}


def key_type(i):
    return ("counter", "set", "lww", "mvreg", "map")[i % 5]


def writer(site, seed, stop, expected, exp_lock):
    rnd = random.Random(seed)
    writes = 0
    c = None
    c_of = None
    while not stop.is_set():
        if not site.try_enter(stop):
            break
        try:
            if c is not None and c_of != (site.primary, site.primary.generation):
                c.close()
                c = None
            if c is None:
                c_of = (site.primary, site.primary.generation)
                c = site.primary.client()
            i = rnd.randrange(NKEYS)
            k = "soak:%d" % i
            t = key_type(i)
            m = "m%d" % rnd.randrange(8)
            if t == "counter":
                d = rnd.randint(-5, 10)
                c.execute("CRDT.COUNTER.INCRBY", k, d)
                with exp_lock:
                    expected[k] = expected.get(k, 0) + d
            elif t == "set":
                r = rnd.random()
                if r < 0.6:
                    c.execute("CRDT.SET.ADD", k, m)
                elif r < 0.97:
                    c.execute("CRDT.SET.REM", k, m)
                else:
                    c.execute("CRDT.CLEAR", k)
            elif t == "lww":
                c.execute("CRDT.LWW.SET", k, "%s-%d" % (site.name, rnd.randrange(1000)))
            elif t == "mvreg":
                c.execute("CRDT.MVREG.SET", k, "%s-%d" % (site.name, rnd.randrange(1000)))
            else:
                r = rnd.random()
                if r < 0.4:
                    c.execute("CRDT.MAP.SET", k, m, str(rnd.randrange(100)))
                elif r < 0.7:
                    c.execute("CRDT.MAP.DEL", k, m)
                else:
                    try:
                        c.execute("CRDT.MAP.INCRBY", k, "n" + m, rnd.randint(-3, 3))
                    except RespError as e:
                        if "not a counter" not in e.message:
                            raise
                        continue
            writes += 1
        finally:
            site.exit()
        time.sleep(rnd.random() * 0.004)
    if c is not None:
        c.close()
    return writes


def run_writer(site, seed, stop, expected, exp_lock, results, worker=None):
    name = threading.current_thread().name
    try:
        writes = (worker or writer)(site, seed, stop, expected, exp_lock)
        if not stop.is_set():
            raise AssertionError("writer exited before stop")
        results[name] = writes
    except BaseException as exc:
        results[name] = exc
        stop.set()


def check_writers(threads, results):
    deadline = time.monotonic() + 30
    for thread in threads:
        thread.join(timeout=max(0, deadline - time.monotonic()))
        if thread.is_alive():
            raise TimeoutError(f"{thread.name} did not stop")
    for name, result in results.items():
        if isinstance(result, BaseException):
            raise AssertionError(f"{name} failed: {result}") from result
    for thread in threads:
        assert (results.get(thread.name) or 0) > 0, f"No successful writes from {thread.name}"


def digests(server, keys):
    c = server.client()
    out = {}
    for k in keys:
        r = c.execute("CRDT.INFO", k)
        if r is None:
            out[k] = None
        else:
            d = dict(zip(r[0::2], r[1::2]))
            out[k] = (d["state_digest"], d["tombstones"])
    c.close()
    return out


def info_field(server, field):
    text = server.client().execute("INFO", "GeminiCRDT").decode()
    return int(text.split("GeminiCRDT_%s:" % field)[1].split()[0])


def main():
    mod_path = sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_crdt.so"
    if not os.path.exists(mod_path):
        print("ERROR: module not found: %s" % mod_path, file=sys.stderr)
        sys.exit(1)
    bin_path = find_server_bin()
    with ExitStack() as sockets:
        # Claim fixed server ports first, even when they fall in the ephemeral range.
        base = server_port_base()
        ports = [reserve_port(sockets, base + i if base is not None else 0) for i in range(4)]
        http = reserve_port(sockets)
        run_soak(bin_path, mod_path, ports, http)


def run_soak(bin_path, mod_path, ports, http):
    workdir = tempfile.mkdtemp(prefix="gemini_crdt_soak_")
    servers = []
    syncers = Syncers(workdir, http)
    stop = threading.Event()
    ok = False
    try:
        p1 = Server("dc1a", bin_path, mod_path, workdir, ports[0],
                    ["--GeminiCRDT.site-id", "dc1", "--GeminiCRDT.writer-compact-threshold", "4"])
        r1 = Server("dc1b", bin_path, mod_path, workdir, ports[1],
                    ["--GeminiCRDT.site-id", "dc1", "--GeminiCRDT.writer-compact-threshold", "4"])
        p2 = Server("dc2", bin_path, mod_path, workdir, ports[2],
                    ["--GeminiCRDT.site-id", "dc2", "--appendonly", "yes", "--appendfsync", "everysec"])
        p3 = Server("dc3", bin_path, mod_path, workdir, ports[3],
                    ["--GeminiCRDT.site-id", "dc3", "--appendonly", "yes", "--aof-use-rdb-preamble", "no"])
        servers = [p1, r1, p2, p3]
        for s in servers:
            s.start()
        r1.client().execute("REPLICAOF", "127.0.0.1", str(p1.port))
        sites = [Site("dc1", p1, r1), Site("dc2", p2), Site("dc3", p3)]
        syncers.start(sites)

        expected, exp_lock, results = {}, threading.Lock(), {}
        threads = [threading.Thread(target=run_writer, name=f"{s.name}-{i}", daemon=True,
                                    args=(s, 1000 * j + i, stop, expected, exp_lock, results))
                   for j, s in enumerate(sites) for i in range(2)]
        for t in threads:
            t.start()

        rnd = random.Random(7)
        deadline = time.monotonic() + DURATION
        events = []
        # Exercise every fault before varying subsequent maintenance.
        required = ("rewrite", "restart", "failover")
        while time.monotonic() < deadline:
            if stop.wait(min(2.0 + rnd.random() * 2, deadline - time.monotonic())):
                break
            if time.monotonic() >= deadline:
                break
            action = required[len(events)] if len(events) < len(required) else rnd.choice(["rewrite", "restart"])
            if action == "rewrite":
                s = rnd.choice([p2, p3])
                with closing(AdminClient("127.0.0.1", s.port)) as admin:
                    rewrite_aof(admin, 10)
                events.append("BGREWRITEAOF %s" % s.name)
            elif action == "restart":
                sites[1].pause()
                p2.stop()
                p2.start()
                sites[1].resume()
                events.append("restart dc2 from AOF")
            else:
                site = sites[0]
                site.pause()
                old, new = site.primary, site.replica
                wait_replica_caught_up(old, new)
                c = old.client()
                newc = new.client()
                try:
                    newc.execute("REPLICAOF", "NO", "ONE")
                    c.execute("REPLICAOF", "127.0.0.1", str(new.port))
                finally:
                    c.close()
                    newc.close()
                site.primary, site.replica = new, old
                syncers.start(sites)
                site.resume()
                events.append("failover dc1 %s -> %s" % (old.name, new.name))
        stop.set()
        check_writers(threads, results)
        print("chaos events: %s" % "; ".join(events))
        print("writes per worker: %s" % results)
        if DURATION >= 30:
            assert len(events) >= len(required), f"Missing required chaos events: {events}"

        keys = ["soak:%d" % i for i in range(NKEYS)]
        primaries = [s.primary for s in sites]
        converged = False
        last = None
        conv_deadline = time.time() + 120
        while time.time() < conv_deadline:
            snap = [digests(p, keys) for p in primaries]
            if all(snap[0][k] is not None and snap[0][k][1] == 0 and all(s[k] == snap[0][k] for s in snap)
                   for k in keys):
                converged = True
                break
            last = snap
            time.sleep(1)
        if not converged:
            diff = [k for k in keys if not all(s[k] == last[0][k] for s in last)]
            raise AssertionError("sites did not converge; differing keys: %s; tombstones: %s" % (
                diff, {k: [s[k][1] if s[k] else None for s in last] for k in keys if last[0][k] and last[0][k][1]}))
        for p in primaries:
            c = p.client()
            for k, v in expected.items():
                got = c.execute("CRDT.COUNTER.GET", k)
                assert got == v, "%s %s: %s != %s" % (p.name, k, got, v)
            c.close()
        wait_replica_caught_up(sites[0].primary, sites[0].replica)
        assert digests(sites[0].primary, keys) == digests(sites[0].replica, keys), "dc1 replica differs"
        for s in servers:
            assert s.alive(), "%s is not running" % s.name
            assert info_field(s, "dot_conflicts") == 0, s.name
            for code in s.exits:
                assert code == 0, "%s exited with %s" % (s.name, code)
            with open(os.path.join(s.dir, "server.log"), "rb") as f:
                assert b"crashed by signal" not in f.read(), "%s crashed" % s.name
        for name, proc in syncers.procs.items():
            assert proc.poll() is None, "syncer %s exited" % name
        ok = True
        print("PASS: gemini-crdt soak (%.0f s, %d keys, %d counter keys exact)" % (DURATION, NKEYS, len(expected)))
    finally:
        stop.set()
        syncers.stop()
        for s in servers:
            if s.alive():
                s.stop()
        if ok:
            shutil.rmtree(workdir, ignore_errors=True)
        else:
            print("logs kept in %s" % workdir)


if __name__ == "__main__":
    main()
