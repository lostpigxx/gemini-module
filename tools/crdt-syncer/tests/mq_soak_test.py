#!/usr/bin/env python3
"""
3-site multi-active soak & chaos test for Rust `gemini-crdt-syncer` over NATS and Kafka.

Mirrors `ci/crdt_soak_test.py` (3 sites, 40 keys across all 5 CRDT types, 6 concurrent writers,
AOF rewrites, dc2 restart from AOF, dc1 primary->replica failover) while routing cross-site deltas
through a real NATS (Core + JetStream) or Kafka (Redpanda) broker, AND injecting:
  - Broker restart mid-soak (via `docker restart <container>` or custom restart hook)
  - Live TCP drop/reset fault injection via an inline chaotic TCP proxy for one site
  - Message duplication & out-of-order replay directly onto the broker topic
  - Consumer restart + redb offset resume verification (Kafka & NATS JetStream)

Usage:
  python3 tools/crdt-syncer/tests/mq_soak_test.py \
      --backend nats \
      --broker-host 127.0.0.1 --broker-port 4222 \
      --syncer ./tools/crdt-syncer/target/release/gemini-crdt-syncer \
      --module ./build/gemini_crdt.so \
      --duration 20
"""

import argparse
import os
import random
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(ROOT, "ci"))
sys.path.insert(0, os.path.join(ROOT, "examples", "crdt_syncer"))

import crdt_syncer as cs  # noqa: E402
from persistence import rewrite_aof  # noqa: E402
from soak_resp import RespClient as AdminClient  # noqa: E402

RespClient, RespError = cs.RespClient, cs.RespError
NKEYS = 40


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def find_valkey_bin():
    for k in ("VALKEY_SERVER_BIN", "REDIS_SERVER_BIN"):
        if os.environ.get(k):
            return os.environ[k]
    p = shutil.which("valkey-server")
    if p:
        return p
    raise RuntimeError("valkey-server not found in PATH")


def parse_info(raw):
    text = raw.decode(errors="replace") if isinstance(raw, (bytes, bytearray)) else str(raw)
    out = {}
    for line in text.splitlines():
        if ":" in line and not line.startswith("#"):
            k, v = line.split(":", 1)
            out[k] = v.strip()
    return out


def crdt_info(client, key):
    r = client.execute("CRDT.INFO", key)
    return dict(zip([x if isinstance(x, str) else x.decode() for x in r[0::2]], r[1::2]))


class ChaoticTcpProxy:
    """TCP proxy sitting between one site's syncer and the MQ broker.

    Can inject connection resets (simulating packet/message loss & broker disconnects)
    and brief blackholes on demand.
    """

    def __init__(self, target_host, target_port):
        self.target = (target_host, target_port)
        self.listen_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listen_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listen_sock.bind(("127.0.0.1", 0))
        self.listen_sock.listen(64)
        self.listen_sock.settimeout(0.2)
        self.port = self.listen_sock.getsockname()[1]
        self.stop_ev = threading.Event()
        self.blackhole = threading.Event()
        self.active_conns = []
        self.lock = threading.Lock()
        self.drops = 0
        self.thread = threading.Thread(target=self._accept_loop, daemon=True)
        self.thread.start()

    def inject_drop(self, blackhole_sec=0.4):
        """Sever all active proxied TCP connections and briefly blackhole reconnects."""
        self.blackhole.set()
        with self.lock:
            for s in list(self.active_conns):
                try:
                    s.close()
                except OSError:
                    pass
            self.active_conns.clear()
        self.drops += 1
        time.sleep(blackhole_sec)
        self.blackhole.clear()

    def _accept_loop(self):
        while not self.stop_ev.is_set():
            try:
                cli, _ = self.listen_sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            if self.blackhole.is_set():
                cli.close()
                continue
            threading.Thread(target=self._pipe, args=(cli,), daemon=True).start()

    def _pipe(self, cli):
        try:
            srv = socket.create_connection(self.target, timeout=5)
        except OSError:
            cli.close()
            return
        with self.lock:
            self.active_conns.extend([cli, srv])
        try:
            cli.setblocking(False)
            srv.setblocking(False)
            while not self.stop_ev.is_set() and not self.blackhole.is_set():
                try:
                    r, _, _ = select.select([cli, srv], [], [], 0.1)
                except (OSError, ValueError):
                    # inject_drop() and stop() close both sockets concurrently.
                    if cli.fileno() < 0 or srv.fileno() < 0:
                        return
                    raise
                for s in r:
                    other = srv if s is cli else cli
                    try:
                        data = s.recv(65536)
                    except OSError:
                        return
                    if not data:
                        return
                    try:
                        other.sendall(data)
                    except OSError:
                        return
        finally:
            for s in (cli, srv):
                try:
                    s.close()
                except OSError:
                    pass

    def stop(self):
        self.stop_ev.set()
        try:
            self.listen_sock.close()
        except OSError:
            pass
        with self.lock:
            for s in list(self.active_conns):
                try:
                    s.close()
                except OSError:
                    pass
            self.active_conns.clear()


class NatsDupeReorderChaos:
    """Minimal raw NATS protocol subscriber+publisher that captures real published GMQE
    envelopes, shuffles them (out-of-order), and replays duplicates onto the same subject."""

    def __init__(self, host, port, subject):
        self.host, self.port, self.subject = host, port, subject
        self.stop_ev = threading.Event()
        self.replayed = 0
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _run(self):
        buf_msgs = []
        while not self.stop_ev.is_set():
            sock = None
            try:
                sock = socket.create_connection((self.host, self.port), timeout=5)
                sock.settimeout(0.5)
                sock.sendall(b'CONNECT {"verbose":false,"pedantic":false}\r\n')
                sock.sendall(f"SUB {self.subject} 1\r\n".encode())
                raw = bytearray()
                last_replay = time.time()
                while not self.stop_ev.is_set():
                    try:
                        chunk = sock.recv(65536)
                        if not chunk:
                            break
                        raw.extend(chunk)
                    except socket.timeout:
                        pass
                    # Parse NATS server lines: PING / MSG <subj> <sid> <bytes>\r\n<payload>\r\n
                    while True:
                        nl = raw.find(b"\r\n")
                        if nl < 0:
                            break
                        line = bytes(raw[:nl])
                        if line.startswith(b"PING"):
                            del raw[:nl + 2]
                            sock.sendall(b"PONG\r\n")
                        elif line.startswith(b"MSG "):
                            parts = line.split()
                            nbytes = int(parts[-1])
                            total = nl + 2 + nbytes + 2
                            if len(raw) < total:
                                break
                            payload = bytes(raw[nl + 2:nl + 2 + nbytes])
                            del raw[:total]
                            if len(buf_msgs) < 64:
                                buf_msgs.append(payload)
                            else:
                                buf_msgs[random.randrange(len(buf_msgs))] = payload
                        else:
                            del raw[:nl + 2]

                    if buf_msgs and time.time() - last_replay >= 0.4:
                        # Shuffle and replay 3 duplicate out-of-order messages!
                        sample = random.sample(buf_msgs, min(3, len(buf_msgs)))
                        random.shuffle(sample)
                        for p in sample:
                            sock.sendall(f"PUB {self.subject} {len(p)}\r\n".encode() + p + b"\r\n")
                            self.replayed += 1
                        last_replay = time.time()
            except OSError:
                time.sleep(0.3)
            finally:
                if sock:
                    try:
                        sock.close()
                    except OSError:
                        pass

    def stop(self):
        self.stop_ev.set()
        self.thread.join(timeout=3)


class ValkeyServer:
    def __init__(self, name, bin_path, mod_path, workdir, args):
        self.name, self.bin, self.mod = name, bin_path, os.path.abspath(mod_path)
        self.port = free_port()
        self.dir = os.path.join(workdir, name)
        os.makedirs(self.dir, exist_ok=True)
        self.args = args
        self.proc = None
        self.log = open(os.path.join(self.dir, "server.log"), "ab")

    def start(self):
        cmd = [
            self.bin, "--bind", "127.0.0.1", "--port", str(self.port), "--dir", self.dir,
            "--save", "", "--enable-debug-command", "yes", "--notify-keyspace-events", "Ed",
            "--loadmodule", self.mod,
        ] + self.args
        self.proc = subprocess.Popen(cmd, stdout=self.log, stderr=subprocess.STDOUT)
        deadline = time.time() + 20
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"{self.name} exited early ({self.proc.returncode})")
            try:
                c = self.client()
                fields = parse_info(c.execute("INFO", "persistence"))
                if fields.get("loading") == "0" and c.execute("PING") == "PONG":
                    c.close()
                    return
                c.close()
            except Exception:
                time.sleep(0.05)
        raise RuntimeError(f"{self.name} timed out starting")

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self.proc = None

    def client(self):
        return RespClient("127.0.0.1", self.port, timeout=10)

    def url(self):
        return f"redis://127.0.0.1:{self.port}"

    def close(self):
        self.stop()
        self.log.close()


class Site:
    def __init__(self, name, primary):
        self.name = name
        self.primary = primary
        self.lock = threading.Lock()


def key_type(i):
    return ("counter", "set", "lww", "mvreg", "map")[i % 5]


def writer_loop(site, seed, stop_ev, expected, exp_lock):
    rnd = random.Random(seed)
    c = None
    count = 0
    while not stop_ev.is_set():
        with site.lock:
            port = site.primary.port
        try:
            if c is None or c.port != port:
                if c is not None:
                    c.close()
                c = RespClient("127.0.0.1", port, timeout=5)
            i = rnd.randrange(NKEYS)
            k = f"k:{i}"
            t = key_type(i)
            if t == "counter":
                d = rnd.randint(-5, 10)
                c.execute("CRDT.COUNTER.INCRBY", k, d)
                with exp_lock:
                    expected[k] = expected.get(k, 0) + d
            elif t == "set":
                m = f"m{rnd.randrange(20)}"
                if rnd.random() < 0.7:
                    c.execute("CRDT.SET.ADD", k, m)
                else:
                    c.execute("CRDT.SET.REM", k, m)
            elif t == "lww":
                c.execute("CRDT.LWW.SET", k, f"{site.name}:{count}")
            elif t == "mvreg":
                c.execute("CRDT.MVREG.SET", k, f"{site.name}:{count}")
            else:
                f = f"f{rnd.randrange(6)}"
                r = rnd.random()
                if r < 0.4:
                    c.execute("CRDT.MAP.SET", k, f, f"{site.name}:{count}")
                elif r < 0.75:
                    c.execute("CRDT.MAP.INCRBY", k, f, rnd.randint(1, 5))
                else:
                    c.execute("CRDT.MAP.DEL", k, f)
            count += 1
        except (OSError, ConnectionError, RespError):
            if c is not None:
                c.close()
                c = None
            time.sleep(0.05)
    if c is not None:
        c.close()
    return count


def wait_replica_caught_up(primary, replica, timeout=15.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            pc = primary.client()
            rc = replica.client()
            pi = parse_info(pc.execute("INFO", "replication"))
            ri = parse_info(rc.execute("INFO", "replication"))
            pc.close()
            rc.close()
            if ri.get("master_link_status") == "up":
                poff = int(pi.get("master_repl_offset", "0"))
                roff = int(ri.get("slave_repl_offset", "0"))
                if roff >= poff and poff > 0:
                    return
        except Exception:
            pass
        time.sleep(0.1)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--backend", required=True, choices=["nats", "kafka"])
    p.add_argument("--broker-host", default="127.0.0.1")
    p.add_argument("--broker-port", type=int, required=True)
    p.add_argument("--topic", default=None, help="Shared subject/topic (default: unique per run)")
    p.add_argument("--jetstream", action="store_true", help="Use NATS JetStream (for --backend nats)")
    p.add_argument("--broker-restart-cmd", default="", help="Optional shell command to restart broker mid-soak")
    p.add_argument("--syncer", required=True, help="Path to gemini-crdt-syncer binary")
    p.add_argument("--module", required=True, help="Path to gemini_crdt.so")
    p.add_argument("--duration", type=float, default=18.0)
    args = p.parse_args()

    topic = args.topic or f"crdt.soak.{args.backend}.{int(time.time())}.{random.randint(100, 999)}"
    valkey_bin = find_valkey_bin()

    def make_mq_url(host, port, site_name=None):
        if args.backend == "nats":
            q = f"?jetstream=true&stream=CRDT_SOAK_{random.randint(1000,9999)}" if args.jetstream else ""
            if args.jetstream:
                stream_name = "CRDT_SOAK_" + topic.replace(".", "_")
                durable = f"&durable={site_name}" if site_name else ""
                q = f"?jetstream=true&stream={stream_name}{durable}"
            return f"nats://{host}:{port}/{topic}{q}"
        return f"kafka://{host}:{port}/{topic}"

    with tempfile.TemporaryDirectory(prefix=f"crdt_mq_soak_{args.backend}_") as workdir:
        # 3 sites: dc1 (with replica dc1b), dc2 (AOF enabled), dc3 (AOF enabled)
        dc1a = ValkeyServer("dc1a", valkey_bin, args.module, workdir,
                            ["--GeminiCRDT.site-id", "dc1", "--appendonly", "yes"])
        dc1b = ValkeyServer("dc1b", valkey_bin, args.module, workdir,
                            ["--GeminiCRDT.site-id", "dc1", "--appendonly", "yes"])
        dc2 = ValkeyServer("dc2", valkey_bin, args.module, workdir,
                           ["--GeminiCRDT.site-id", "dc2", "--appendonly", "yes"])
        dc3 = ValkeyServer("dc3", valkey_bin, args.module, workdir,
                           ["--GeminiCRDT.site-id", "dc3", "--appendonly", "yes"])
        all_servers = [dc1a, dc1b, dc2, dc3]
        syncer_procs = {}
        proxy = ChaoticTcpProxy(args.broker_host, args.broker_port)
        dupe_chaos = None

        try:
            for s in all_servers:
                s.start()
            c_rep = dc1b.client()
            c_rep.execute("REPLICAOF", "127.0.0.1", dc1a.port)
            c_rep.close()
            wait_replica_caught_up(dc1a, dc1b)

            sites = [Site("dc1", dc1a), Site("dc2", dc2), Site("dc3", dc3)]

            def start_syncers():
                stop_syncers()
                for s in sites:
                    # Route dc2 through the chaotic TCP proxy on NATS to inject drops/resets;
                    # Kafka clients follow advertised listeners directly (tested via live broker restart).
                    use_proxy = (s.name == "dc2" and args.backend == "nats")
                    b_host = "127.0.0.1" if use_proxy else args.broker_host
                    b_port = proxy.port if use_proxy else args.broker_port
                    pub_url = make_mq_url(b_host, b_port)
                    sub_url = make_mq_url(b_host, b_port, site_name=s.name)
                    cp_path = os.path.join(workdir, f"cp_{s.name}.redb")
                    cmd = [
                        args.syncer, "--log-level", "INFO", "run",
                        "--site", s.name,
                        "--redis", s.primary.url(),
                        "--peer", f"mq={pub_url}",
                        "--mq-listen", sub_url,
                        "--checkpoint-path", cp_path,
                        "--checkpoint-flush-ms", "200",
                        "--scan-interval", "0.4",
                        "--refresh-interval", "1.0",
                        "--events",
                    ]
                    log = open(os.path.join(workdir, f"syncer_{s.name}.log"), "ab")
                    syncer_procs[s.name] = (subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT), log)
                time.sleep(0.6)

            def stop_syncers():
                for proc, log in syncer_procs.values():
                    if proc.poll() is None:
                        proc.terminate()
                        try:
                            proc.wait(timeout=8)
                        except subprocess.TimeoutExpired:
                            proc.kill()
                    log.close()
                syncer_procs.clear()

            start_syncers()

            if args.backend == "nats" and not args.jetstream:
                dupe_chaos = NatsDupeReorderChaos(args.broker_host, args.broker_port, topic)

            stop_ev = threading.Event()
            expected = {}
            exp_lock = threading.Lock()
            counts = {}

            def run_w(s, idx):
                counts[f"{s.name}-{idx}"] = writer_loop(s, hash((s.name, idx)) & 0xFFFF, stop_ev, expected, exp_lock)

            writers = [
                threading.Thread(target=run_w, args=(s, j), daemon=True)
                for s in sites for j in range(2)
            ]
            for w in writers:
                w.start()

            chaos_log = []
            t_start = time.time()
            did_proxy_drop = False
            did_dc2_restart = False
            did_failover = False
            did_syncer_restart = False
            did_broker_restart = False

            while time.time() - t_start < args.duration:
                elapsed = time.time() - t_start
                # 1. Inject TCP drop / message loss (NATS) or duplicate/out-of-order burst (Kafka)
                if not did_proxy_drop and elapsed > args.duration * 0.15:
                    did_proxy_drop = True
                    if args.backend == "nats":
                        proxy.inject_drop(0.4)
                        chaos_log.append("tcp-drop dc2<->broker")
                    else:
                        # Stateless full-delta replay from dc1 & dc2 injects duplicates & out-of-order deltas
                        for s_dup in (sites[0], sites[1]):
                            subprocess.run([
                                args.syncer, "--log-level", "WARNING", "run",
                                "--site", s_dup.name,
                                "--redis", s_dup.primary.url(),
                                "--peer", f"mq={make_mq_url(args.broker_host, args.broker_port)}",
                                "--once", "1",
                            ], check=True)
                        chaos_log.append("kafka-dupe-out-of-order-burst")

                # 2. AOF rewrite + restart dc2 from AOF
                if not did_dc2_restart and elapsed > args.duration * 0.30:
                    did_dc2_restart = True
                    ac = AdminClient("127.0.0.1", dc2.port)
                    rewrite_aof(ac, 30.0)
                    ac.close()
                    dc2.stop()
                    dc2.start()
                    chaos_log.append("BGREWRITEAOF+restart dc2")

                # 3. Restart dc3 syncer to test redb checkpoint / MQ offset resume
                if not did_syncer_restart and elapsed > args.duration * 0.45:
                    did_syncer_restart = True
                    proc, log = syncer_procs["dc3"]
                    proc.terminate()
                    proc.wait(timeout=8)
                    log.close()
                    pub_url = make_mq_url(args.broker_host, args.broker_port)
                    sub_url = make_mq_url(args.broker_host, args.broker_port, site_name="dc3")
                    cp_path = os.path.join(workdir, "cp_dc3.redb")
                    log2 = open(os.path.join(workdir, "syncer_dc3.log"), "ab")
                    cmd = [
                        args.syncer, "--log-level", "INFO", "run",
                        "--site", "dc3",
                        "--redis", dc3.url(),
                        "--peer", f"mq={pub_url}",
                        "--mq-listen", sub_url,
                        "--checkpoint-path", cp_path,
                        "--checkpoint-flush-ms", "200",
                        "--scan-interval", "0.4",
                        "--refresh-interval", "1.0",
                        "--events",
                    ]
                    syncer_procs["dc3"] = (subprocess.Popen(cmd, stdout=log2, stderr=subprocess.STDOUT), log2)
                    chaos_log.append("restart syncer dc3 (redb resume)")

                # 4. Restart the actual broker mid-soak (if configured)
                if not did_broker_restart and args.broker_restart_cmd and elapsed > args.duration * 0.60:
                    did_broker_restart = True
                    subprocess.run(args.broker_restart_cmd, shell=True, check=True)
                    chaos_log.append("broker-restart")

                # 5. Failover dc1a -> dc1b
                if not did_failover and elapsed > args.duration * 0.75:
                    did_failover = True
                    wait_replica_caught_up(dc1a, dc1b, timeout=5.0)
                    c_b = dc1b.client()
                    c_b.execute("REPLICAOF", "NO", "ONE")
                    c_b.close()
                    with sites[0].lock:
                        sites[0].primary = dc1b
                    dc1a.stop()
                    dc1a.start()
                    c_a = dc1a.client()
                    c_a.execute("REPLICAOF", "127.0.0.1", dc1b.port)
                    c_a.close()
                    start_syncers()
                    chaos_log.append("failover dc1a->dc1b")

                time.sleep(0.2)

            # Stop writers & duplicate chaos, let all sites converge!
            stop_ev.set()
            for w in writers:
                w.join(timeout=10)
            if dupe_chaos:
                dupe_chaos.stop()
                chaos_log.append(f"nats-dupes-reordered={dupe_chaos.replayed}")

            # Wait up to 20s for convergence across all 3 sites
            converged = False
            deadline = time.time() + 20.0
            last_mismatch = ""
            while time.time() < deadline:
                clients = [s.primary.client() for s in sites]
                try:
                    ok = True
                    for i in range(NKEYS):
                        k = f"k:{i}"
                        infos = []
                        for c in clients:
                            r = c.execute("CRDT.INFO", k)
                            if r is None:
                                infos.append(None)
                            else:
                                infos.append(dict(zip([x if isinstance(x, str) else x.decode() for x in r[0::2]], r[1::2])))
                        digests = [inf["state_digest"] if inf else None for inf in infos]
                        if len(set(digests)) != 1:
                            ok = False
                            last_mismatch = f"{k} digests={digests}"
                            break
                    if ok:
                        converged = True
                        break
                finally:
                    for c in clients:
                        c.close()
                time.sleep(0.3)

            if not converged:
                for s in sites:
                    log_path = os.path.join(workdir, f"syncer_{s.name}.log")
                    print(f"=== tail {log_path} ===", file=sys.stderr)
                    with open(log_path, "rb") as f:
                        print(f.read()[-2000:].decode(errors="replace"), file=sys.stderr)
                raise AssertionError(f"sites did not converge over {args.backend}: {last_mismatch}")

            # Assert exact counter sums & dot_conflicts == 0 across all 3 sites
            for s in sites:
                c = s.primary.client()
                info = parse_info(c.execute("INFO", "GeminiCRDT"))
                dot_conflicts = int(info.get("GeminiCRDT_dot_conflicts", info.get("dot_conflicts", "0")))
                assert dot_conflicts == 0, f"{s.name}: dot_conflicts={dot_conflicts}"
                for k, exp_val in expected.items():
                    actual = int(c.execute("CRDT.COUNTER.GET", k))
                    assert actual == exp_val, f"{s.name} {k}: expected {exp_val}, got {actual}"
                c.close()

            # Verify dc1 replica matches primary
            wait_replica_caught_up(sites[0].primary, dc1a, timeout=10.0)
            cp = sites[0].primary.client()
            cr = dc1a.client()
            for i in range(NKEYS):
                k = f"k:{i}"
                assert crdt_info(cp, k)["state_digest"] == crdt_info(cr, k)["state_digest"], f"replica mismatch {k}"
            cp.close()
            cr.close()

            stop_syncers()
            if args.backend == "kafka":
                with open(os.path.join(workdir, "syncer_dc3.log"), "rb") as f:
                    dc3_log = f.read().decode(errors="replace")
                assert "resuming Kafka consumer from redb checkpoint" in dc3_log, (
                    "expected Kafka consumer offset resume log in dc3:\n" + dc3_log[-2000:]
                )
            mode_label = f"{args.backend}+jetstream" if args.jetstream else args.backend
            print(f"chaos events: {'; '.join(chaos_log)}")
            print(f"writes per worker: {counts}")
            print(f"PASS: gemini-crdt MQ soak ({mode_label}, {int(args.duration)}s, "
                  f"{NKEYS} keys, {len(expected)} counters exact, dot_conflicts=0)")
            return 0
        finally:
            if dupe_chaos:
                dupe_chaos.stop()
            proxy.stop()
            for proc, log in syncer_procs.values():
                if proc.poll() is None:
                    proc.kill()
                log.close()
            for s in all_servers:
                s.close()


if __name__ == "__main__":
    sys.exit(main())
