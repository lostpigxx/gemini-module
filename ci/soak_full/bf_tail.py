"""Controlled one-pair rollback on a single expiring filter in an isolated soak cluster."""

import os
import signal
import time
from contextlib import ExitStack, contextmanager

import redis
from redis.crc import key_slot

from .outage_guard import covers, direct, identity, linked, pair, snapshot
from .outage_probe import control
from .outage_trace import compact, outcome

KEY = "bf:vol:19"
COUNTER = control(KEY)
SEED = [f"item@19:{i}" for i in range(15)]


def items(version):
    return SEED + [f"item@19:v{i}" for i in range(2, version + 1)]


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def commands(native, version):
    item = f"item@19:v{version}"
    insert = ["HSET", KEY, item, 1] if native else ["BF.ADD", KEY, item]
    return [insert, ["INCR", COUNTER]]


def position(client):
    info = client.execute_command("INFO", "server", "replication")
    return dict(compact(info), run_id=info["run_id"])


def write(client, native, version, row):
    """Bracket each reply on one exclusive socket. On failure preserve the partial row, never retry."""
    row.update(client=client.client_id(), positions=[position(client)], commands=[])
    for command in commands(native, version):
        entry = dict(command=command, start_ns=time.monotonic_ns())
        row["commands"].append(entry)
        try:
            entry["reply"] = client.execute_command(*command)
        except redis.RedisError as exc:
            entry.update(outcome=outcome(command[0], exc), error=repr(exc))
            raise
        finally:
            entry["reply_ns"] = time.monotonic_ns()
        entry["outcome"] = outcome(command[0], entry["reply"])
        row["positions"].append(position(client))
    row["end_client"] = client.client_id()


def read(client, native, version):
    probes = items(version)
    stats = client.info("stats")
    data = dict(expire_at=client.pexpiretime(KEY), counter=int(client.get(COUNTER)),
                expired=stats["expired_keys"], evicted=stats["evicted_keys"])
    if native:
        data["count"] = client.hlen(KEY)
        data["hits"] = [int(value == b"1") for value in client.hmget(KEY, probes)]
    else:
        data["count"] = client.execute_command("BF.CARD", KEY)
        data["hits"] = client.execute_command("BF.MEXISTS", KEY, *probes)
    data["reader"] = position(client)
    return data


def inspect(topo, report, name, version):
    shard = topo.shards[1]
    require(topo.wait_converged(15), "replicas did not converge")
    require(topo.slot_owner_shard(report["slot"]) == 1, "slot changed shard")
    stage = report[name] = dict(pair=pair(shard), values=[])
    for node in stage["pair"]:
        with direct(node["port"]) as client:
            client.execute_command("READONLY")
            stage["values"].append(read(client, report["native"], version))


@contextmanager
def paused(node):
    pid = node.pid()
    os.kill(pid, signal.SIGSTOP)
    try:
        # The process belongs to this test. Do not start the fault window on signal delivery alone.
        _, status = os.waitpid(pid, os.WUNTRACED)
        require(os.WIFSTOPPED(status), "server exited before the pause")
        yield
    finally:
        if node.is_alive():
            os.kill(pid, signal.SIGCONT)


def await_election(peer):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        sample = snapshot(peer.port)
        if sample["role"] == "master":
            return sample
        time.sleep(0.1)
    raise AssertionError("no election while old primary was stopped")


def interrupt(topo, writer, report):
    """Disconnect only in the lost-tail case. Resume the candidate before the writer for a real election."""
    shard = topo.shards[1]
    mode, version = report["mode"], report["version"]
    clock = report["clock"] = dict(inject=time.monotonic_ns())
    row = report["window"] = {}
    with ExitStack() as hold:
        with paused(shard.replica):
            if mode == "isolated":
                killed = writer.execute_command("CLIENT", "KILL", "TYPE", "REPLICA")
                require(killed == 1, "replication link not interrupted")
            clock["paused"] = time.monotonic_ns()
            write(writer, report["native"], version, row)
            row["immediate"] = read(writer, report["native"], version)
            if mode == "isolated":
                hold.enter_context(paused(shard.primary))
            clock["resume"] = time.monotonic_ns()
        if mode == "isolated":
            report["elected"] = await_election(shard.replica)
        elif mode == "planned":
            row["wait"] = writer.wait(1, 2000)
            report["confirmed"] = pair(shard)
            topo.failover_shard(1, use_kill9=False)
    topo.wait_cluster_ok(timeout_sec=20)
    clock["recovered"] = time.monotonic_ns()


def run(topo, report):
    """Build the same generation and volatile lifetime as the mixed workload, with one writer and no eviction."""
    v, native = report["version"], report["native"]
    slot = report["slot"] = key_slot(KEY.encode())
    require(slot == key_slot(COUNTER.encode()) == 10480 and topo.slot_owner_shard(slot) == 1, "wrong slot")
    shard = topo.shards[1]
    report.update(prefix=[], suffix=[])
    with direct(shard.primary.port) as writer:
        if native:
            require(writer.hset(KEY, mapping=dict.fromkeys(SEED, 1)) == len(SEED), "bad HASH seed")
        else:
            require(writer.execute_command("BF.RESERVE", KEY, 0.01, 200, "EXPANSION", 2) == b"OK", "reserve")
            require(writer.execute_command("BF.MADD", KEY, *SEED) == [1] * len(SEED), "bad BF seed")
        require(writer.pexpire(KEY, 180000), "missing seed")
        report["expire_at"] = writer.pexpiretime(KEY)
        for i in range(2, v):
            report["prefix"].append({})
            write(writer, native, i, report["prefix"][-1])
        report["prefix_wait"] = writer.wait(1, 2000)
        inspect(topo, report, "before", v - 1)
        interrupt(topo, writer, report)
    inspect(topo, report, "recovered", v)
    # Keep the disputed item untouched. Use the same filter, TTL and native counter after recovery.
    with direct(shard.primary.port) as writer:
        for i in range(v + 1, v + 6):
            report["suffix"].append({})
            write(writer, native, i, report["suffix"][-1])
        report["suffix_wait"] = writer.wait(1, 2000)
    inspect(topo, report, "continued", v + 5)


def check_write(row, native, version, rank, writer, client, previous, disconnected=False):
    require(type(client) is int and row["client"] == row["end_client"] == client, "writer reconnected")
    require(len(row["commands"]) == 2 and len(row["positions"]) == 3, "incomplete write pair")
    for entry, command, expected in zip(row["commands"], commands(native, version), (1, rank), strict=True):
        require(entry["command"] == command and type(entry.get("reply")) is int and entry["reply"] == expected
                and entry["outcome"] == outcome(command[0], expected),
                f"unverified write v{version}: {entry}")
    offsets = []
    for sample in row["positions"]:
        require(sample["role"] == "master" and sample["run_id"] == writer["run_id"]
                and sample["master_replid"] == writer["master_replid"], "writer changed")
        if disconnected:
            require(sample["connected_slaves"] == 0 and "slave0" not in sample, "unexpected receiver")
        else:
            require(sample["connected_slaves"] == 1 and sample["slave0"]["port"] == writer["slave0"]["port"]
                    and sample["slave0"]["offset"] <= sample["master_repl_offset"], "unexpected acknowledgement")
        offsets.append(sample["master_repl_offset"])
    require(previous <= offsets[0] < offsets[1] < offsets[2], "missing or unordered replication")
    return offsets[-1]


def check_stream(report, field, versions, pair_at_end, lost, previous=0):
    writer, peer = pair_at_end
    rows = report[field]
    require(len(rows) == len(versions) > 0, "incomplete stream")
    for version, row in zip(versions, rows, strict=True):
        previous = check_write(row, report["native"], version, version - 1 - lost, writer, rows[0]["client"], previous)
    require(report[field + "_wait"] == 1 and linked(writer, peer)
            and previous <= writer["master_repl_offset"] and covers(peer, writer, previous),
            f"unconfirmed {field}")


def check_values(data, source, version, expire_at, missing=None):
    reader = data["reader"]
    require(reader["run_id"] == source["run_id"] and reader["role"] == source["role"]
            and reader["master_replid"] == source["master_replid"], "wrong reader")
    expected = [1] * len(items(version))
    if missing is not None:
        expected[len(items(missing)) - 1] = 0
    require(data["hits"] == expected and data["count"] == sum(expected), f"wrong members through v{version}")
    require(data["counter"] == sum(expected) - len(SEED), "native counter mismatch")
    require(data["expire_at"] == expire_at > 0 and data["expired"] == data["evicted"] == 0, "lifetime changed")


def check_stage(stage, version, expire_at, missing=None):
    require(len(stage["values"]) == 2 and linked(*stage["pair"]), "incomplete stage")
    for data, source in zip(stage["values"], stage["pair"], strict=True):
        check_values(data, source, version, expire_at, missing)


def boundary(report):
    """Resolve exactly one in-flight pair from the old history. Never infer loss from a missing hit."""
    old, peer = report["before"]["pair"]
    primary, replica = report["recovered"]["pair"]
    mode = report["mode"]
    require(mode in ("planned", "paused", "isolated"), "unknown scenario")
    expected = (old, peer) if mode == "paused" else (peer, old)
    require(identity(primary) == identity(expected[0]) and identity(replica) == identity(expected[1]),
            "wrong takeover process")
    if mode == "paused":
        require(primary["master_replid"] == old["master_replid"], "history changed without election")
        cut = primary["master_repl_offset"]
    else:
        require(primary["master_replid2"] == old["master_replid"]
                and primary["master_replid"] != old["master_replid"], "unknown takeover history")
        cut = primary["second_repl_offset"] - 1
    require(old["master_repl_offset"] <= cut <= primary["master_repl_offset"]
            and old["slave0"]["offset"] <= cut and peer["slave_repl_offset"] <= cut
            and covers(replica, primary, cut), "lost confirmed prefix")
    row = report["window"]
    clock = report["clock"]
    end = check_write(row, report["native"], report["version"], report["version"] - 1, old,
                      report["prefix"][-1]["client"], old["master_repl_offset"], mode == "isolated")
    first, last = row["commands"]
    require(clock["inject"] <= clock["paused"] <= first["start_ns"] <= first["reply_ns"]
            <= last["start_ns"] <= last["reply_ns"] <= clock["resume"] <= clock["recovered"], "outside fault")
    if mode == "planned":
        source, receiver = report["confirmed"]
        require(row.get("wait") == 1 and identity(source) == identity(old) and identity(receiver) == identity(peer)
                and source["master_replid"] == old["master_replid"] and end <= source["master_repl_offset"] <= cut
                and linked(source, receiver) and covers(receiver, old, end)
                and receiver["slave_repl_offset"] <= cut, "unverified planned acknowledgement")
    else:
        require("wait" not in row, "unexpected WAIT")
    if end <= cut:
        require(mode != "isolated", "did not reproduce isolated rollback")
        return cut, 0
    require(row["positions"][0]["master_repl_offset"] >= cut, "cut inside pair")
    require(mode == "isolated", "unexpected or acknowledged rollback")
    elected = report["elected"]
    require(identity(elected) == identity(peer) and elected["role"] == "master"
            and elected["master_replid"] == primary["master_replid"]
            and elected["master_replid2"] == old["master_replid"] and elected["second_repl_offset"] == cut + 1,
            "inconsistent election")
    return cut, 1


def audit(report):
    require(report["slot"] == key_slot(KEY.encode()) == key_slot(COUNTER.encode()) and report["retries"] == 0,
            "inconsistent control or retries")
    v, expiry = report["version"], report["expire_at"]
    before, recovered, continued = report["before"], report["recovered"], report["continued"]
    check_stream(report, "prefix", range(2, v), before["pair"], 0)
    check_stage(before, v - 1, expiry)
    cut, lost = boundary(report)
    missing = v if lost else None
    check_values(report["window"]["immediate"], before["pair"][0], v, expiry)
    check_stage(recovered, v, expiry, missing)
    for earlier, later in zip(recovered["pair"], continued["pair"], strict=True):
        require(identity(earlier) == identity(later) and earlier["master_replid"] == later["master_replid"],
                "history changed during continuation")
    check_stream(report, "suffix", range(v + 1, v + 6), continued["pair"], lost,
                 recovered["pair"][0]["master_repl_offset"])
    check_stage(continued, v + 5, expiry, missing)
    deltas = [cmd["reply_ns"] - report["clock"]["inject"] for cmd in report["window"]["commands"]]
    return dict(history=before["pair"][0]["master_replid"], retained_offset=cut, missing_version=missing,
                lost_commands=2 * lost, lost_by_key={KEY: 1, COUNTER: 1} if lost else {},
                first_lost_delta_ns=deltas[0] if lost else None, last_lost_delta_ns=deltas[1] if lost else None,
                pre_loss_ns=0, window_lost_commands=2 * lost)
