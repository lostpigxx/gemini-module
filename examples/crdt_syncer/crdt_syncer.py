#!/usr/bin/env python3
"""Cross-datacenter syncer for gemini-crdt keys (example, Python standard library only).

One syncer runs per site. It finds CRDT keys on the local primary (SCAN ... TYPE GmCRDT---,
optionally keyspace events), and pushes each key to every remote site with

    local_ctx = CRDT.CONTEXT key                      (local)
    delta     = CRDT.DELTA key [CONTEXT remote_ctx]   (local)
    new_ctx   = CRDT.MERGE key delta                  (remote, directly or through HTTP)

caching the remote context per key, so that later pushes only carry what the remote site lacks.
Merges are idempotent, so the transport only needs at-least-once delivery.

Subcommands:
    run       push local keys to the peers (and optionally serve the HTTP receiver)
    serve     run only the HTTP receiver that applies pushed deltas to the local primary
    gc-floor  collect tombstones that wait for a decommissioned site (CRDT.GC key FLOOR)

Examples:
    crdt_syncer.py run --site dc1 --redis redis://127.0.0.1:6379 \\
        --peer dc2=redis://10.0.2.10:6379 --peer dc3=http://10.0.3.10:8080 --events
    crdt_syncer.py serve --redis redis://127.0.0.1:6379 --listen 0.0.0.0:8080
    crdt_syncer.py gc-floor --redis redis://dc1:6379 --redis redis://dc2:6379 --all

Credentials are taken from the URL user part and the environment variable named by
--password-env (default CRDT_SYNCER_PASSWORD); passwords are never accepted on the command line.
"""

import argparse
import base64
import collections
import http.client
import http.server
import logging
import os
import queue
import random
import signal
import socket
import sys
import threading
import time
import urllib.parse

LOG = logging.getLogger("crdt_syncer")
CRDT_TYPE = "GmCRDT---"


# ---------------------------------------------------------------------------
# RESP client
# ---------------------------------------------------------------------------


class RespError(Exception):
    """Error reply; `code` is the first word (CRDTSTALE, CRDTKEY, MOVED, ...)."""

    def __init__(self, message):
        super().__init__(message)
        self.message = message
        self.code = message.split(" ", 1)[0] if message else ""


class RespClient:
    def __init__(self, host, port, user=None, password=None, db=0, timeout=10.0):
        self.host, self.port = host, port
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.buf = bytearray()
        if password is not None:
            if user:
                self.execute("AUTH", user, password)
            else:
                self.execute("AUTH", password)
        if db:
            self.execute("SELECT", db)

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def _fill(self):
        chunk = self.sock.recv(1 << 16)
        if not chunk:
            raise ConnectionError("connection closed by %s:%d" % (self.host, self.port))
        self.buf.extend(chunk)

    def _line(self):
        while True:
            idx = self.buf.find(b"\r\n")
            if idx >= 0:
                line = bytes(self.buf[:idx])
                del self.buf[: idx + 2]
                return line
            self._fill()

    def _exact(self, n):
        while len(self.buf) < n:
            self._fill()
        data = bytes(self.buf[:n])
        del self.buf[:n]
        return data

    def read_reply(self):
        line = self._line()
        kind, payload = line[:1], line[1:]
        if kind == b"+":
            return payload.decode()
        if kind == b"-":
            raise RespError(payload.decode(errors="replace"))
        if kind == b":":
            return int(payload)
        if kind == b"$":
            n = int(payload)
            if n < 0:
                return None
            return self._exact(n + 2)[:-2]
        if kind == b"*":
            n = int(payload)
            if n < 0:
                return None
            return [self.read_reply() for _ in range(n)]
        raise RespError("ERR unexpected reply type %r" % kind)

    def send(self, *args):
        out = bytearray(b"*%d\r\n" % len(args))
        for a in args:
            if isinstance(a, str):
                a = a.encode()
            elif isinstance(a, int):
                a = str(a).encode()
            out += b"$%d\r\n%s\r\n" % (len(a), a)
        self.sock.sendall(out)

    def execute(self, *args):
        self.send(*args)
        return self.read_reply()


def parse_redis_url(url, password_env):
    """redis://[user@]host:port[/db] -> dict of RespClient arguments."""
    if "://" not in url:
        url = "redis://" + url
    u = urllib.parse.urlparse(url)
    if u.scheme != "redis":
        raise ValueError("unsupported URL scheme in %s" % url)
    if u.password:
        raise ValueError("put passwords in the environment variable %s, not in the URL" % password_env)
    db = int(u.path.lstrip("/") or 0)
    password = os.environ.get(password_env) if password_env else None
    return {"host": u.hostname or "127.0.0.1", "port": u.port or 6379, "user": u.username,
            "password": password, "db": db}


# ---------------------------------------------------------------------------
# Cluster-aware connection
# ---------------------------------------------------------------------------


def _crc16(data):
    crc = 0
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) if crc & 0x8000 else (crc << 1)
            crc &= 0xFFFF
    return crc


def key_slot(key):
    if isinstance(key, str):
        key = key.encode()
    s = key.find(b"{")
    if s >= 0:
        e = key.find(b"}", s + 1)
        if e > s + 1:
            key = key[s + 1:e]
    return _crc16(key) % 16384


class Connection:
    """A standalone server or a Redis Cluster / Valkey cluster, routed by key slot."""

    def __init__(self, url, cluster=False, password_env="CRDT_SYNCER_PASSWORD"):
        self.opts = parse_redis_url(url, password_env)
        self.cluster = cluster
        self.lock = threading.Lock()
        self.nodes = {}
        self.slots = [None] * 16384
        if cluster:
            self.refresh_slots()
        else:
            self.main = self._client(self.opts["host"], self.opts["port"])

    def _client(self, host, port):
        o = dict(self.opts)
        o["host"], o["port"] = host, port
        if self.cluster:
            o["db"] = 0
        return RespClient(**o)

    def _node(self, addr):
        c = self.nodes.get(addr)
        if c is None:
            c = self.nodes[addr] = self._client(addr[0], addr[1])
        return c

    def refresh_slots(self):
        seed = self._node((self.opts["host"], self.opts["port"]))
        for entry in seed.execute("CLUSTER", "SLOTS"):
            lo, hi, primary = entry[0], entry[1], entry[2]
            host = primary[0].decode() or self.opts["host"]
            addr = (host, int(primary[1]))
            for s in range(lo, hi + 1):
                self.slots[s] = addr

    def primaries(self):
        if not self.cluster:
            return [self.main]
        return [self._node(a) for a in sorted({a for a in self.slots if a is not None})]

    def execute(self, key, *args):
        with self.lock:
            if not self.cluster:
                return self.main.execute(*args)
            addr = self.slots[key_slot(key)]
            asking = False
            for _ in range(5):
                node = self._node(addr)
                try:
                    if asking:
                        node.execute("ASKING")
                    return node.execute(*args)
                except RespError as e:
                    if e.code in ("MOVED", "ASK"):
                        target = e.message.split()[2]
                        host, port = target.rsplit(":", 1)
                        addr = (host or self.opts["host"], int(port))
                        asking = e.code == "ASK"
                        if e.code == "MOVED":
                            self.refresh_slots()
                        continue
                    raise
            raise RespError("ERR too many cluster redirections")

    def close(self):
        for c in list(self.nodes.values()):
            c.close()
        if not self.cluster:
            self.main.close()


# ---------------------------------------------------------------------------
# CONTEXT encoding (used by gc-floor to intersect site contexts)
# ---------------------------------------------------------------------------


def _varint(data, pos):
    shift = value = 0
    n = len(data)
    for i in range(10):
        if pos >= n:
            raise ValueError("truncated varint")
        b = data[pos]
        pos += 1
        if i == 9 and b > 1:
            raise ValueError("varint overflow")
        value |= (b & 0x7F) << shift
        if not (b & 0x80):
            if i > 0 and b == 0:
                raise ValueError("non-minimal varint")
            return value, pos
        shift += 7
    raise ValueError("varint too long")


def _put_varint(out, v):
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            return


def decode_context(data):
    """GMCD v2 CONTEXT bytes -> (write_gen, folded_gen, {(site, gen, wid): [(lo, hi), ...]})."""
    if len(data) < 8 or data[:4] != b"GMCD" or data[4] != 2 or data[5] != 2 or data[6] != 0 or data[7] != 0:
        raise ValueError("not a GMCD v2 CONTEXT encoding")
    nbytes = len(data)
    pos = 8
    ns, pos = _varint(data, pos)
    sites = []
    for _ in range(ns):
        n, pos = _varint(data, pos)
        if pos + n > nbytes:
            raise ValueError("truncated site name")
        sites.append(bytes(data[pos:pos + n]))
        pos += n
    nw, pos = _varint(data, pos)
    writers = []
    for _ in range(nw):
        s, pos = _varint(data, pos)
        if s >= len(sites):
            raise ValueError("site index out of range")
        gen, pos = _varint(data, pos)
        if pos + 8 > nbytes:
            raise ValueError("truncated writer id")
        wid = int.from_bytes(data[pos:pos + 8], "little")
        pos += 8
        writers.append((sites[s], gen, wid))
    write_gen, pos = _varint(data, pos)
    folded_gen, pos = _varint(data, pos)
    if folded_gen > 0 and write_gen < folded_gen + 1:
        raise ValueError("invalid generation pair")
    m, pos = _varint(data, pos)
    ctx = {}
    for _ in range(m):
        w, pos = _varint(data, pos)
        if w >= len(writers):
            raise ValueError("writer index out of range")
        k, pos = _varint(data, pos)
        ivs = []
        for _ in range(k):
            lo, pos = _varint(data, pos)
            hi, pos = _varint(data, pos)
            if lo >= hi:
                raise ValueError("invalid interval")
            ivs.append((lo, hi))
        ctx[writers[w]] = ivs
    if pos != nbytes:
        raise ValueError("trailing bytes in CONTEXT")
    return write_gen, folded_gen, ctx


def intervals_include(a, b):
    """True when normalized interval list `a` covers every point in `b`."""
    i = 0
    for lo, hi in b:
        while i < len(a) and a[i][1] < hi:
            i += 1
        if i >= len(a) or a[i][0] > lo:
            return False
    return True


def context_includes(remote, local):
    """True when decoded CONTEXT `remote` covers every dot and generation watermark in `local`."""
    r_wg, r_fg, r_ctx = remote
    l_wg, l_fg, l_ctx = local
    if r_wg < l_wg or r_fg < l_fg:
        return False
    for w, ivs in l_ctx.items():
        if not ivs:
            continue
        if w[1] < r_fg and w not in r_ctx:
            continue
        a_ivs = r_ctx.get(w)
        if not a_ivs or not intervals_include(a_ivs, ivs):
            return False
    if l_fg > 0:
        for w in r_ctx:
            if w[1] < l_fg and w not in l_ctx:
                return False
    return True


def encode_context(ctx, write_gen=0, folded_gen=0):
    ctx = {w: ivs for w, ivs in ctx.items() if ivs}
    sites = sorted({w[0] for w in ctx})
    site_index = {s: i for i, s in enumerate(sites)}
    writers = sorted(ctx, key=lambda w: (site_index[w[0]], w[1], w[2]))
    out = bytearray(b"GMCD\x02\x02\x00\x00")
    _put_varint(out, len(sites))
    for s in sites:
        _put_varint(out, len(s))
        out += s
    _put_varint(out, len(writers))
    for w in writers:
        _put_varint(out, site_index[w[0]])
        _put_varint(out, w[1])
        out += w[2].to_bytes(8, "little")
    _put_varint(out, write_gen)
    _put_varint(out, folded_gen)
    _put_varint(out, len(writers))
    for i, w in enumerate(writers):
        _put_varint(out, i)
        _put_varint(out, len(ctx[w]))
        for lo, hi in ctx[w]:
            _put_varint(out, lo)
            _put_varint(out, hi)
    return bytes(out)


def intersect_contexts(contexts):
    """Intersects decoded CONTEXTs (either `(wg, fg, ctx)` tuples or bare `ctx` dicts).

    Under GMCD v2, if a site has `w.gen < folded_gen` and `w not in ctx`, `w` was reclaimed on that
    site and semantically covers `(0, inf]` (identity for intersection on `w`).
    """
    norm = []
    for c in contexts:
        if isinstance(c, tuple):
            norm.append((c[-2], c[-1]))  # (folded_gen, ctx)
        else:
            norm.append((0, c))
    if not norm:
        return {}
    all_writers = set()
    for _, ctx in norm:
        all_writers.update(ctx.keys())
    result = {}
    for w in all_writers:
        cur = None
        for fg, ctx in norm:
            b = ctx.get(w)
            if b is None:
                if w[1] < fg:
                    continue  # reclaimed on this site -> implicit (0, inf]
                cur = []
                break
            if cur is None:
                cur = list(b)
                continue
            out, i, j = [], 0, 0
            while i < len(cur) and j < len(b):
                lo, hi = max(cur[i][0], b[j][0]), min(cur[i][1], b[j][1])
                if lo < hi:
                    out.append((lo, hi))
                if cur[i][1] < b[j][1]:
                    i += 1
                else:
                    j += 1
            cur = out
            if not cur:
                break
        if cur:
            result[w] = cur
    return result


# ---------------------------------------------------------------------------
# Transports
# ---------------------------------------------------------------------------


class StaleError(Exception):
    """The remote site rejected the delta (CRDTSTALE); carries its current context or None."""

    def __init__(self, context):
        super().__init__("CRDTSTALE")
        self.context = context


class KeyBindingError(Exception):
    """The key is read-only on the remote site (CRDTKEY)."""


class Transport:
    """send(key, delta) -> remote context bytes, or None when the transport has no reply."""

    def send(self, key, delta):
        raise NotImplementedError

    def close(self):
        pass


class DirectTransport(Transport):
    """Connects to the remote primary and runs CRDT.MERGE there."""

    def __init__(self, url, cluster=False, password_env="CRDT_SYNCER_PASSWORD"):
        self.url, self.cluster, self.password_env = url, cluster, password_env
        self.conn = None

    def _c(self):
        if self.conn is None:
            self.conn = Connection(self.url, self.cluster, self.password_env)
        return self.conn

    def send(self, key, delta):
        try:
            reply = self._c().execute(key, "CRDT.MERGE", key, delta)
        except RespError as e:
            if e.code == "CRDTSTALE":
                raise StaleError(self._c().execute(key, "CRDT.CONTEXT", key))
            if e.code == "CRDTKEY":
                raise KeyBindingError(e.message)
            raise
        except (OSError, ConnectionError):
            self.close()
            raise
        return dict(zip(reply[0::2], reply[1::2]))["context"]

    def close(self):
        if self.conn is not None:
            self.conn.close()
            self.conn = None


def _b64(key):
    return base64.urlsafe_b64encode(key).decode()


class HttpTransport(Transport):
    """POSTs the delta to the remote HttpReceiver (/v1/merge)."""

    def __init__(self, url, timeout=10.0):
        u = urllib.parse.urlparse(url)
        self.host, self.port = u.hostname, u.port or 80
        self.timeout = timeout
        self.conn = None

    def send(self, key, delta):
        # One persistent HTTP/1.1 connection per peer; reopened after any failure.
        if self.conn is None:
            self.conn = http.client.HTTPConnection(self.host, self.port, timeout=self.timeout)
        try:
            self.conn.request("POST", "/v1/merge?key=" + _b64(key), body=delta,
                              headers={"Content-Type": "application/octet-stream"})
            resp = self.conn.getresponse()
            body = resp.read()
        except (OSError, http.client.HTTPException) as e:
            self.close()
            if isinstance(e, http.client.HTTPException):
                raise ConnectionError("HTTP error from %s:%d: %s" % (self.host, self.port, e)) from e
            raise
        if resp.status == 200:
            return body
        if resp.status == 409:
            raise StaleError(body or None)
        if resp.status == 423:
            raise KeyBindingError(body.decode(errors="replace"))
        raise ConnectionError("HTTP %d from %s:%d: %s" % (resp.status, self.host, self.port,
                                                         body.decode(errors="replace")))

    def close(self):
        if self.conn is not None:
            self.conn.close()
            self.conn = None


class BroadcastTransport(Transport):
    """Interface for message queues (Kafka, NATS); not implemented in this example.

    Preferred layout: every local event delta (CRDT.DELTA without CONTEXT on a fresh key, or the
    deltas written to the replication stream) is published unchanged to one topic shared by all
    sites, message = {"site": <origin>, "key": <base64 key>, "delta": <base64 delta>}; receivers run
    CRDT.MERGE and ignore CRDTSTALE, because a periodic per-site push with contexts (this syncer
    with a direct or HTTP transport) closes any gap. Per-site topics crdt.delta.<site> with
    acknowledgements on crdt.ack.<site> = {"key", "context"} are the alternative when contexts must
    flow through the queue. send() returns None: no context comes back synchronously.
    """

    def send(self, key, delta):
        raise NotImplementedError("message-queue transports are described, not implemented")


# ---------------------------------------------------------------------------
# HTTP receiver
# ---------------------------------------------------------------------------


class HttpReceiver:
    """Applies pushed deltas to the local primary: 200 + context, 409 + current context."""

    def __init__(self, listen, conn_factory, pool_size=8):
        host, port = listen.rsplit(":", 1)
        pool = queue.LifoQueue()

        def run(*args):
            # Connections to the local primary are pooled across request threads.
            try:
                c = pool.get_nowait()
            except queue.Empty:
                c = conn_factory()
            try:
                result = c.execute(*args)
            except (OSError, ConnectionError):
                c.close()
                raise
            except RespError:
                pool.put(c)
                raise
            if pool.qsize() < pool_size:
                pool.put(c)
            else:
                c.close()
            return result

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):
                LOG.debug("http: " + fmt, *args)

            def _reply(self, code, body=b""):
                self.send_response(code)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_POST(self):
                u = urllib.parse.urlparse(self.path)
                q = urllib.parse.parse_qs(u.query)
                if u.path != "/v1/merge" or "key" not in q:
                    return self._reply(404)
                key = base64.urlsafe_b64decode(q["key"][0])
                delta = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                try:
                    reply = run(key, "CRDT.MERGE", key, delta)
                    return self._reply(200, dict(zip(reply[0::2], reply[1::2]))["context"])
                except RespError as e:
                    if e.code == "CRDTSTALE":
                        try:
                            return self._reply(409, run(key, "CRDT.CONTEXT", key) or b"")
                        except (OSError, ConnectionError, RespError) as e2:
                            return self._reply(503, str(e2).encode())
                    if e.code == "CRDTKEY":
                        return self._reply(423, e.message.encode())
                    return self._reply(503 if e.code in ("LOADING", "BUSY", "MASTERDOWN") else 400,
                                       e.message.encode())
                except (OSError, ConnectionError) as e:
                    return self._reply(503, str(e).encode())

        self.server = http.server.ThreadingHTTPServer((host, int(port)), Handler)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)

    def start(self):
        self.thread.start()
        LOG.info("HTTP receiver listening on %s:%d", *self.server.server_address[:2])

    def stop(self):
        self.server.shutdown()
        self.server.server_close()


# ---------------------------------------------------------------------------
# Change detection
# ---------------------------------------------------------------------------


class ChangeScanner:
    """Full SCAN passes plus keys announced by keyspace events (pushed first)."""

    def __init__(self, conn_factory, count=500, events=False, db=0):
        self.conn_factory = conn_factory
        self.count = count
        self.db = db
        self.hot = collections.OrderedDict()
        self.lock = threading.Lock()
        if events:
            threading.Thread(target=self._listen, daemon=True).start()

    def _listen(self):
        # One subscriber per primary; the set of primaries is re-read after any connection loss.
        while True:
            threads = []
            try:
                conn = self.conn_factory()
                addrs = [(n.host, n.port) for n in conn.primaries()]
                opts = conn.opts
                conn.close()
                for addr in addrs:
                    t = threading.Thread(target=self._listen_node, args=(opts, addr), daemon=True)
                    t.start()
                    threads.append(t)
                for t in threads:
                    t.join()
            except (OSError, ConnectionError, RespError) as e:
                LOG.debug("keyspace event subscription failed: %s", e)
            time.sleep(1)

    def _listen_node(self, opts, addr):
        try:
            o = dict(opts)
            o["host"], o["port"], o["db"] = addr[0], addr[1], 0
            node = RespClient(**o)
            node.sock.settimeout(None)
            node.execute("PSUBSCRIBE", "__keyevent@%d__:crdt.*" % self.db)
            while True:
                msg = node.read_reply()
                if isinstance(msg, list) and len(msg) == 4 and msg[0] == b"pmessage":
                    # CRDT.GC does not change a key's causal context; skip waking the syncer.
                    if isinstance(msg[2], bytes) and msg[2].endswith(b":crdt.gc"):
                        continue
                    with self.lock:
                        self.hot[msg[3]] = None
        except (OSError, ConnectionError, RespError) as e:
            LOG.debug("keyspace event connection to %s:%d lost: %s", addr[0], addr[1], e)

    def take_hot(self):
        with self.lock:
            keys = list(self.hot)
            self.hot.clear()
        return keys

    def scan(self, conn):
        for node in conn.primaries():
            cursor = b"0"
            while True:
                cursor, keys = node.execute("SCAN", cursor, "COUNT", self.count, "TYPE", CRDT_TYPE)
                for k in keys:
                    yield k
                if cursor == b"0":
                    break


# ---------------------------------------------------------------------------
# Peer state and the per-key push step
# ---------------------------------------------------------------------------


class KeyState:
    __slots__ = ("remote_ctx", "local_ctx", "pushed_at", "stale", "failures", "retry_at", "blocked")

    def __init__(self):
        self.remote_ctx = None
        self.local_ctx = None
        self.pushed_at = 0.0
        self.stale = 0
        self.failures = 0
        self.retry_at = 0.0
        self.blocked = False


class PeerLink:
    def __init__(self, site, transport, capacity=100000):
        self.site = site
        self.transport = transport
        self.capacity = capacity
        self.keys = collections.OrderedDict()

    def state(self, key):
        st = self.keys.get(key)
        if st is None:
            st = self.keys[key] = KeyState()
            if len(self.keys) > self.capacity:
                self.keys.popitem(last=False)
        else:
            self.keys.move_to_end(key)
        return st


class Stats:
    def __init__(self):
        self.c = collections.Counter()

    def __str__(self):
        return " ".join("%s=%d" % kv for kv in sorted(self.c.items()))


class Syncer:
    def __init__(self, local, peers, refresh_interval=60.0, max_backoff=60.0, stats=None):
        self.local = local
        self.peers = peers
        self.refresh = refresh_interval
        self.max_backoff = max_backoff
        self.stats = stats or Stats()

    def _backoff(self, st, now):
        st.failures += 1
        delay = min(self.max_backoff, 0.1 * (2 ** min(st.failures, 10)))
        st.retry_at = now + delay * (0.5 + random.random() / 2)

    def push(self, peer, key):
        """One single-key sync step (design 10.2). Returns a short outcome string."""
        now = time.monotonic()
        st = peer.state(key)
        if now < st.retry_at:
            return "deferred"
        try:
            local_ctx = self.local.execute(key, "CRDT.CONTEXT", key)
        except RespError as e:
            if e.code == "CRDTKEY":
                self.stats.c["skipped_key_binding"] += 1
                return "local-binding"
            if e.code == "WRONGTYPE":
                return "not-crdt"
            raise
        if local_ctx is None:
            return "missing"
        if st.blocked:
            if local_ctx == st.local_ctx and now - st.pushed_at < self.refresh:
                self.stats.c["skipped_key_binding"] += 1
                return "remote-binding"
            st.blocked = False
        if local_ctx == st.local_ctx and now - st.pushed_at < self.refresh:
            self.stats.c["unchanged"] += 1
            return "unchanged"
        if st.remote_ctx is not None and now - st.pushed_at < self.refresh:
            try:
                if context_includes(decode_context(st.remote_ctx), decode_context(local_ctx)):
                    st.local_ctx = local_ctx
                    self.stats.c["already_covered"] += 1
                    return "already-covered"
            except (ValueError, IndexError):
                pass
        for _ in range(3):
            if st.remote_ctx is None:
                delta = self.local.execute(key, "CRDT.DELTA", key)
            else:
                delta = self.local.execute(key, "CRDT.DELTA", key, "CONTEXT", st.remote_ctx)
            if delta is None:
                return "missing"
            try:
                new_ctx = peer.transport.send(key, delta)
            except StaleError as e:
                self.stats.c["stale"] += 1
                st.remote_ctx = e.context
                continue
            except KeyBindingError as e:
                LOG.warning("key %r is read-only on %s (%s); skipped until the binding is restored",
                            key, peer.site, e)
                self.stats.c["skipped_key_binding"] += 1
                st.blocked, st.local_ctx, st.pushed_at = True, local_ctx, now
                return "remote-binding"
            except (OSError, ConnectionError, RespError) as e:
                LOG.warning("push of %r to %s failed: %s", key, peer.site, e)
                self.stats.c["errors"] += 1
                self._backoff(st, now)
                return "error"
            st.remote_ctx = new_ctx
            st.local_ctx, st.pushed_at = local_ctx, now
            st.stale = st.failures = 0
            self.stats.c["pushed"] += 1
            return "pushed"
        st.stale += 1
        st.remote_ctx = None
        LOG.error("key %r rejected as stale by %s three times in a row; deferred", key, peer.site)
        self.stats.c["stale_deferred"] += 1
        self._backoff(st, now)
        return "stale"

    def push_key(self, key):
        for peer in self.peers:
            self.push(peer, key)


# ---------------------------------------------------------------------------
# Command line
# ---------------------------------------------------------------------------


def parse_peer(spec, cluster, password_env):
    site, _, url = spec.partition("=")
    if not site or not url:
        raise ValueError("--peer expects SITE=URL, got %r" % spec)
    if url.startswith("http://"):
        return PeerLink(site, HttpTransport(url))
    return PeerLink(site, DirectTransport(url, cluster, password_env))


def cmd_run(args):
    def local_factory():
        return Connection(args.redis, args.cluster, args.password_env)

    peers = [parse_peer(p, args.peer_cluster, args.password_env) for p in args.peer]
    receiver = None
    if args.listen:
        receiver = HttpReceiver(args.listen, local_factory)
        receiver.start()
    db = parse_redis_url(args.redis, args.password_env)["db"]
    scanner = ChangeScanner(local_factory, count=args.scan_count, events=args.events, db=db)
    syncer = Syncer(None, peers, refresh_interval=args.refresh_interval)
    LOG.info("site %s: %d peer(s): %s", args.site, len(peers), ", ".join(p.site for p in peers))
    next_scan = 0.0
    last_report = time.monotonic()
    passes = 0
    try:
        while True:
            try:
                if syncer.local is None:
                    syncer.local = local_factory()
                for key in scanner.take_hot():
                    syncer.push_key(key)
                now = time.monotonic()
                if now >= next_scan:
                    for key in scanner.scan(syncer.local):
                        syncer.push_key(key)
                        for hot in scanner.take_hot():
                            syncer.push_key(hot)
                    passes += 1
                    next_scan = time.monotonic() + args.scan_interval
                    if args.once and passes >= args.once:
                        break
            except (OSError, ConnectionError, RespError) as e:
                # The local primary is restarting, loading, or failed over: reconnect and rescan.
                LOG.warning("local server error: %s", e)
                syncer.stats.c["local_errors"] += 1
                if syncer.local is not None:
                    syncer.local.close()
                syncer.local = None
                next_scan = 0.0
                time.sleep(0.5)
            if time.monotonic() - last_report >= args.report_interval:
                LOG.info("stats: %s", syncer.stats)
                last_report = time.monotonic()
            time.sleep(0.01)
    except KeyboardInterrupt:
        pass
    finally:
        LOG.info("final stats: %s", syncer.stats)
        if receiver:
            receiver.stop()
    return 0


def cmd_serve(args):
    receiver = HttpReceiver(args.listen, lambda: Connection(args.redis, args.cluster, args.password_env))
    receiver.start()
    try:
        while True:
            time.sleep(3600)
    except KeyboardInterrupt:
        receiver.stop()
    return 0


def cmd_gc_floor(args):
    """CRDT.GC key FLOOR <intersection of the remaining sites' contexts> on every remaining site."""
    conns = [Connection(u, args.cluster, args.password_env) for u in args.redis]
    try:
        if args.all:
            keys = list(dict.fromkeys(ChangeScanner(None).scan(conns[0])))
        else:
            keys = [k.encode() for k in args.key]
        total = 0
        for key in keys:
            ctxs = []
            skip = False
            for c in conns:
                try:
                    raw = c.execute(key, "CRDT.CONTEXT", key)
                except RespError as e:
                    LOG.warning("CRDT.CONTEXT %r failed on %s:%d: %s", key, c.opts["host"], c.opts["port"], e)
                    skip = True
                    break
                ctxs.append(decode_context(raw) if raw is not None else (0, 0, {}))
            if skip:
                continue
            floor = intersect_contexts(ctxs)
            if not floor:
                continue
            enc = encode_context(floor)
            for c in conns:
                try:
                    total += c.execute(key, "CRDT.GC", key, "FLOOR", enc)
                except RespError as e:
                    LOG.warning("CRDT.GC %r FLOOR failed on %s:%d: %s", key, c.opts["host"], c.opts["port"], e)
        print("collected %d tombstone(s) on %d key(s)" % (total, len(keys)))
    finally:
        for c in conns:
            c.close()
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("--log-level", default="INFO")
    p.add_argument("--password-env", default="CRDT_SYNCER_PASSWORD",
                   help="environment variable holding the server password (optional)")
    sub = p.add_subparsers(dest="command", required=True)

    r = sub.add_parser("run", help="push local keys to the peers")
    r.add_argument("--site", required=True, help="site-id of the local site (for logs)")
    r.add_argument("--redis", required=True, help="local primary, redis://[user@]host:port[/db]")
    r.add_argument("--cluster", action="store_true", help="the local site is a cluster")
    r.add_argument("--peer", action="append", default=[], help="SITE=redis://host:port or SITE=http://host:port")
    r.add_argument("--peer-cluster", action="store_true", help="direct peers are clusters")
    r.add_argument("--listen", help="also run the HTTP receiver on HOST:PORT")
    r.add_argument("--events", action="store_true", help="subscribe to __keyevent@<db>__:crdt.* events")
    r.add_argument("--scan-interval", type=float, default=5.0)
    r.add_argument("--scan-count", type=int, default=500)
    r.add_argument("--refresh-interval", type=float, default=60.0,
                   help="push unchanged keys again after this many seconds (forwards peer progress)")
    r.add_argument("--report-interval", type=float, default=60.0)
    r.add_argument("--once", type=int, default=0, help="exit after this many full passes")
    r.set_defaults(func=cmd_run)

    s = sub.add_parser("serve", help="run only the HTTP receiver")
    s.add_argument("--redis", required=True)
    s.add_argument("--cluster", action="store_true")
    s.add_argument("--listen", required=True)
    s.set_defaults(func=cmd_serve)

    g = sub.add_parser("gc-floor", help="collect tombstones that wait for a decommissioned site")
    g.add_argument("--redis", action="append", required=True, help="primary of each remaining site")
    g.add_argument("--cluster", action="store_true")
    g.add_argument("--key", action="append", default=[])
    g.add_argument("--all", action="store_true", help="all CRDT keys of the first site")
    g.set_defaults(func=cmd_gc_floor)

    args = p.parse_args(argv)

    def _terminate(signum, frame):
        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, _terminate)
    logging.basicConfig(level=getattr(logging, args.log_level.upper(), logging.INFO),
                        format="%(asctime)s %(levelname)s %(message)s")
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
