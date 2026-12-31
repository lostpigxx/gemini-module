"""Bounded evidence for one paused shard. No writes or retries by the observer."""

import itertools
import json
import time
from contextlib import contextmanager
from pathlib import Path

import redis
from redis.crc import key_slot

from .shadow.model import digest_obj

REDIS_PY = "6.1.0"


def compact(info):
    fields = ("role", "master_replid", "master_replid2", "master_repl_offset", "second_repl_offset",
              "master_link_status", "slave_repl_offset", "connected_slaves", "slave0", "master_port", "run_id")
    return {k: info[k] for k in fields if k in info}


def exchange(client, commands):
    """Send once on an exclusively held socket. Preserve parsed replies even on partial reads."""
    conn = client.connection
    replies = []
    times = []
    try:
        conn.send_packed_command(conn.pack_commands(commands))
        for cmd in commands:
            try:
                replies.append(client.parse_response(conn, cmd[0]))
            except redis.ResponseError as error:
                replies.append(error)
            times.append(time.time_ns())
    except (redis.ConnectionError, redis.TimeoutError) as error:
        conn.disconnect()
        return replies, times, error
    return replies, times, None


def record_diagnostics(batch, tail, error):
    """Record the optional replies after a complete workload batch, including any read failure."""
    for i, field in enumerate(("client", "replication")):
        if i >= len(tail):
            problem = repr(error) if i == len(tail) else "unread"
        elif field == "client" and type(tail[i]) is int:
            batch[field] = tail[i]
            continue
        elif field == "replication" and isinstance(tail[i], dict):
            batch[field] = compact(tail[i])
            continue
        else:
            problem = repr(tail[i])
        batch.setdefault("diagnostic_errors", {})[field] = problem


def outcome(name, reply):
    if isinstance(reply, redis.ResponseError):
        return "rejected"
    if isinstance(reply, Exception):
        return "unknown"
    if name in ("HSET", "INCR") and (type(reply) is not int or reply < 0):
        return "unexpected"
    if name == "RB.ADD" and (type(reply) is not int or reply != 1):  # The control adds a fresh, unique ID.
        return "unexpected"
    if name == "BF.ADD":
        return {0: "positive", 1: "inserted"}.get(reply, "unexpected") if type(reply) is int else "unexpected"
    if name in ("JSON.SET", "JSON.MERGE", "EVAL"):
        return "success" if reply == b"OK" else "unexpected"
    if name == "CMS.INCRBY" and not (isinstance(reply, list) and len(reply) == 1 and type(reply[0]) is int):
        return "unexpected"
    return "success"


def model(rec):
    if rec is None:
        return None
    return {"version": rec.version, "digest": rec.digest, "ttl": rec.ttl_deadline,
            "hot": rec.meta.get("hot"), "items": rec.meta.get("items")}


def describe(cmd, reply):
    name = cmd[0]
    data = {"cmd": name, "outcome": outcome(name, reply), "reply": reply}
    if name == "HSET":
        data["version"] = int(dict(zip(cmd[2::2], cmd[3::2], strict=True))["_v"])
    elif name in ("JSON.MERGE", "EVAL") or (name == "JSON.SET" and cmd[2] == "$"):
        data["version"] = json.loads(cmd[-1])["_v"]
    elif name == "JSON.GET" and isinstance(reply, bytes):
        doc = json.loads(reply)[0]
        data["reply"] = {"version": doc.get("_v"), "digest": digest_obj(doc)}
    else:
        data["args"] = cmd[2:]
    return data


class Request:
    """Single-key JSON, BF, CMS and indexed HASH operations on the paused shard."""

    def __init__(self, trace, cluster, worker):
        self.trace = trace
        self.cluster = cluster
        self.worker = worker
        self.key = None
        self.client = None
        self.row = None
        self.rebuilt = False
        self.pending = None
        self.json_read = False

    def bind(self, key):
        node = self.cluster.get_node_from_key(key)
        if node.port not in self.trace.ports:
            return self.cluster
        self.key = key
        self.row = dict(seq=next(self.trace.sequence), key=key, worker=self.worker, slot=key_slot(key.encode()),
                        port=node.port, retries=0, before=model(self.trace.shadow.get(key)), batches=[])
        self.client = self.cluster.get_redis_connection(node).client()
        return self

    @property
    def nodes_manager(self):
        return self.cluster.nodes_manager

    def _send(self, commands):
        # Send each batch once. After a transport error exchange disconnects the socket, so only
        # a new batch can reconnect, and its CLIENT ID must be recorded independently.
        started = time.time_ns()
        info = ("INFO", "server", "replication") if self.json_read else ("INFO", "replication")
        replies, times, error = exchange(self.client, commands + [("CLIENT ID",), info])
        batch = dict(start_ns=started, received_ns=times, commands=[])
        self.row["batches"].append(batch)
        for i, cmd in enumerate(commands):
            batch["commands"].append(describe(cmd, replies[i] if i < len(replies) else error))
        if error and len(replies) < len(commands):
            batch["unknown"] = repr(error)
            raise error
        record_diagnostics(batch, replies[len(commands):], error)
        workload = replies[:len(commands)]
        for reply in workload:
            if isinstance(reply, Exception):
                raise reply
        return workload

    def execute_command(self, *cmd):
        if self.pending is not None:
            self.pending.append(cmd)
            return self
        return self._send([cmd])[0]

    def pipeline(self, transaction):
        if transaction:
            raise AssertionError("outage diagnostics require the non-transactional cluster path")
        self.pending = []
        return self

    def execute(self):
        commands, self.pending = self.pending, None
        return self._send(commands)

    def eval(self, *args):
        return self.execute_command("EVAL", *args)

    def hset(self, key, mapping):
        pairs = tuple(itertools.chain.from_iterable(mapping.items()))
        return self.execute_command("HSET", key, *pairs)

    def exists(self, key):
        return self.execute_command("EXISTS", key)

    def expire(self, key, ttl):
        return self.execute_command("EXPIRE", key, ttl)

    def unlink(self, key):
        return self.execute_command("UNLINK", key)


class OutageTrace:
    """One instance per smoke outage. Workers are drained at both snapshot boundaries."""

    def __init__(self, topo, shadow, index):
        self.seed = topo.cfg.seed
        self.shard = topo.shards[index]
        self.shadow = shadow
        self.ports = {self.shard.primary.port, self.shard.replica.port}
        self.sequence = itertools.count(1)
        self.path = Path(topo.cfg.report_dir, f"outage-{time.time_ns()}.json")
        self.rows = []
        self.events = []
        self.generation = {}
        self.dropped = 0
        with topo.connect_cluster() as client:
            keys = {rec.key for module in ("json", "json_idx", "bf", "cms", "hash_idx")
                    for rec in shadow.snapshot_by_module(module)
                    if client.get_node_from_key(rec.key).port in self.ports}
        self.before = self.snapshot(keys)

    def event(self, name):
        self.events.append([name, time.time_ns()])

    @contextmanager
    def request(self, cluster, worker):
        req = Request(self, cluster, worker)
        try:
            yield req
        except Exception as exc:
            if req.row is not None:
                req.row["error"] = repr(exc)
            raise
        finally:
            if req.row is not None:
                self.record(req)
            if req.client is not None:
                try:
                    req.client.close()
                except Exception as exc:
                    if "error" not in req.row:
                        raise
                    req.row["close_error"] = repr(exc)

    def record(self, req):
        row = req.row
        rec = self.shadow.get(req.key)
        prior = row["before"]
        # Model generations only. Expiry/recreation between reads is not observable in general.
        generation = self.generation.get(req.key, 1 if prior else 0)
        if rec and (not prior or req.rebuilt):
            generation += 1
        self.generation[req.key] = generation
        row.update(after=model(rec), model_generation=generation, end_ns=time.time_ns())
        if len(self.rows) < 2048:
            self.rows.append(row)
        else:
            self.dropped += 1

    def snapshot(self, keys):
        result = []
        for node in (self.shard.primary, self.shard.replica):
            with node.connect() as client:
                client.execute_command("READONLY")
                stats = client.info("stats")
                state = {"port": node.port, "time_ns": time.time_ns(),
                         "node_id": client.execute_command("CLUSTER", "MYID").decode(),
                         "replication": compact(client.info("server", "replication")),
                         "evicted": stats["evicted_keys"], "expired": stats["expired_keys"], "keys": {}}
                for key in sorted(keys):
                    rec = self.shadow.get(key)
                    entry = {"pttl": client.pttl(key), "model": model(rec)}
                    state["keys"][key] = entry
                    if entry["pttl"] == -2:
                        continue
                    if key.startswith("bf:"):
                        items = rec.meta["items"] if rec else []
                        entry["card"] = client.execute_command("BF.CARD", key)
                        if items:
                            entry["hits"] = client.execute_command("BF.MEXISTS", key, *items)
                    elif key.startswith("hidx:"):
                        entry["version"] = client.hget(key, "_v")
                    elif key.startswith("cms:"):
                        entry["hot"] = client.execute_command("CMS.QUERY", key, "hot")
                    else:
                        entry["version"] = client.execute_command("JSON.GET", key, "$._v")
                result.append(state)
        return result

    def finish(self, label, interrupted=False):
        keys = set(self.generation)
        report = dict(redis_py=redis.__version__, protocol=2, seed=self.seed, checkpoint=label,
                      events=self.events, before=self.before,
                      operations=sorted(self.rows, key=lambda row: row["seq"]), dropped=self.dropped)
        try:
            if not interrupted:
                report["after"] = self.snapshot(keys)
        finally:
            self.path.write_text(json.dumps(report, default=repr, indent=2))
        if interrupted:
            return
        # A verified redirect is still a rejection. Require at least one complete workload batch.
        complete = any(batch["commands"] and all(cmd["outcome"] in ("success", "inserted", "positive")
                                                 for cmd in batch["commands"])
                       for row in self.rows for batch in row["batches"])
        if not complete or self.dropped:
            raise AssertionError(f"incomplete outage trace ({len(self.rows)} retained, {self.dropped} dropped)")
