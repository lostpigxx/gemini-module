"""Opt-in outage controls for one writer and one designated replica on the same Linux clock."""

import time

import redis
from redis.backoff import NoBackoff
from redis.retry import Retry

from .outage_trace import compact, exchange


# Each invocation protects one command only. The client supplies the last sample time and lifetime.
# These checks only apply to cooperative writers using this script.
GUARDED_WRITE = r"""
local now = redis.call("TIME")
local ms = now[1] * 1000 + math.floor(now[2] / 1000)
if ms < tonumber(ARGV[1]) or ms >= tonumber(ARGV[2]) then
  return redis.error_reply("C2GUARD expired")
end
local info = redis.call("INFO", "server", "replication")
if not info:find("\nrole:master\r\n", 1, true)
   or not info:find("\nrun_id:" .. ARGV[4] .. "\r\n", 1, true)
   or not info:find("\nmaster_replid:" .. ARGV[3] .. "\r\n", 1, true) then
  return redis.error_reply("C2GUARD history")
end
return redis.call(ARGV[5], KEYS[1], unpack(ARGV, 6))
"""


def direct(port, *, timeout=10):
    return redis.Redis(host="127.0.0.1", port=port, socket_timeout=timeout, single_connection_client=True,
                       retry=Retry(NoBackoff(), 0))


def snapshot(port):
    """Read node and process identities with replication state in a single socket exchange."""
    commands = [("CLIENT ID",), ("CLUSTER MYID",), ("INFO", "server", "replication"), ("CLIENT ID",)]
    with direct(port) as client:
        replies, _, error = exchange(client, commands)
    if error:
        raise error
    first, node, info, last = replies
    if (type(first) is not int or first != last or not isinstance(node, bytes)
            or not isinstance(info, dict) or not info.get("run_id") or not info.get("master_replid")
            or info.get("role") not in ("master", "slave") or type(info.get("master_repl_offset")) is not int):
        raise AssertionError(f"invalid node sample on {port}")
    return dict(compact(info), port=port, node_id=node.decode(), run_id=info["run_id"],
                master_port=info.get("master_port"), time_ns=time.time_ns())


def identity(sample):
    return sample["port"], sample["node_id"], sample["run_id"]


def linked(primary, peer):
    return (primary["role"] == "master" and primary.get("connected_slaves") == 1
            and primary.get("slave0", {}).get("port") == peer["port"]
            and primary["slave0"].get("state") == "online" and peer["role"] == "slave"
            and peer.get("master_port") == primary["port"] and peer.get("master_link_status") == "up"
            and peer["master_replid"] == primary["master_replid"])


def pair(shard):
    primary = snapshot(shard.primary.port)
    peer = snapshot(shard.replica.port)
    if (primary["node_id"] != shard.primary_id or peer["node_id"] != shard.replica_id
            or not linked(primary, peer)):
        raise AssertionError(f"unverified pair: {primary}, {peer}")
    return primary, peer


def covers(sample, source, offset):
    """Offsets name the last applied byte. The second ID limit names the next byte for PSYNC."""
    if type(offset) is not int or offset < 0:
        return False
    field = "slave_repl_offset" if sample["role"] == "slave" else "master_repl_offset"
    if type(sample.get(field)) is not int or sample[field] < offset:
        return False
    history = source["master_replid"]
    if sample["role"] == "slave" or sample["port"] == source["port"]:
        return sample["master_replid"] == history
    return (sample["master_replid"] != history and sample.get("master_replid2") == history
            and type(sample.get("second_repl_offset")) is int and sample["second_repl_offset"] > offset)


class PeerCheck:
    """Bind each WAIT to the original replica. A positive result cannot override the strict oracle."""

    def __init__(self, shard, ttl_ms, report):
        self.issued_ms = time.time_ns() // 1_000_000
        self.primary, self.peer = pair(shard)
        self.offset = self.primary["master_repl_offset"]
        self.ttl_ms = ttl_ms
        self.report = report
        report.update(before=[self.primary, self.peer], ttl_ms=ttl_ms, verified_prefix=0)

    def encode(self, commands, row, end):
        """Keep the business commands in the log. Record the exact arguments added on the wire."""
        wire = list(commands)
        wire[end] = ("INFO", "server", "replication")
        if self.ttl_ms:
            permit = [self.issued_ms, self.issued_ms + self.ttl_ms,
                      self.primary["master_replid"], self.primary["run_id"]]
            row["permit"] = permit
            for i in range(1, end):
                name, key, *args = commands[i]
                wire[i] = ("EVAL", GUARDED_WRITE, 1, key, *permit, name, *args)
        return wire

    def observe(self, row, status):
        """Return true only when a verified, still-following replica permits a fresh batch."""
        row["confirmation"] = status
        row["decision"] = "reconcile"
        if status != "replica_ack":
            if all(s == "rejected" for s in row["outcomes"]):
                row["decision"] = "rejected"
            return False
        # A slow sample consumes its own validity period. No reference to the fault schedule.
        issued = time.time_ns() // 1_000_000
        try:
            target = row["receiver"] = snapshot(self.peer["port"])
        except (redis.RedisError, AssertionError, OSError) as exc:
            row["receiver_error"] = repr(exc)
            return False
        source = row["replication"]
        offset = source.get("master_repl_offset")
        if row["seq"] != self.report["verified_prefix"] + 1 or type(offset) is not int or offset <= self.offset:
            row["receiver_error"] = "non-contiguous batch or stalled offset"
        elif (row["writer_run_id"] != self.primary["run_id"] or identity(target) != identity(self.peer)
              or source["master_replid"] != self.primary["master_replid"]):
            row["receiver_error"] = "wrong writer, receiver or history"
        elif not covers(target, self.primary, offset):
            row["receiver_error"] = "receiver does not cover the writer's offset"
        elif target["role"] == "slave" and not linked(dict(source, port=self.primary["port"]), target):
            row["receiver_error"] = "receiver no longer linked to writer"
        if "receiver_error" in row:
            return False
        row["decision"] = "confirmed"
        self.report["verified_prefix"] = row["seq"]
        self.offset = offset
        if target["role"] == "master":
            return False
        self.issued_ms = issued
        return True

    def audit(self, shard, rows):
        """Recheck the actual owner of the old history, without rewriting any earlier client decision."""
        primary, replica = pair(shard)
        self.report["after"] = [primary, replica]
        if {identity(primary), identity(replica)} != {identity(self.primary), identity(self.peer)}:
            raise AssertionError("different process or cluster node after recovery")
        if primary["port"] == self.primary["port"] and primary["master_replid"] != self.primary["master_replid"]:
            raise AssertionError("original port returned on a new history")
        for row in rows:
            if row["decision"] != "confirmed":
                continue
            offset = row["replication"]["master_repl_offset"]
            if not covers(primary, self.primary, offset):
                raise AssertionError(f"recovered primary does not cover batch {row['seq']}")
        self.report["recovered_prefix"] = self.report["verified_prefix"]
