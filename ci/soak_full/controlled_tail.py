"""Single-writer C2 controls for one interrupted batch on shard 1."""

import os
import signal
import time
from contextlib import ExitStack, contextmanager

import redis

from .outage_guard import covers, identity, linked, pair, snapshot
from .outage_trace import compact, outcome


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def position(client):
    info = client.execute_command("INFO", "server", "replication")
    return dict(compact(info), run_id=info["run_id"])


def write_batch(client, commands, row):
    """Bracket each reply on one exclusive socket. On failure preserve the partial row, never retry."""
    row.update(client=client.client_id(), positions=[position(client)], commands=[])
    for command in commands:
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


def interrupt(topo, writer, report, commands, observe):
    """Disconnect only in the lost-tail case. Resume the candidate before the writer for a real election."""
    shard = topo.shards[1]
    mode = report["mode"]
    clock = report["clock"] = dict(inject=time.monotonic_ns())
    row = report["window"] = {}
    with ExitStack() as hold:
        with paused(shard.replica):
            if mode == "isolated":
                killed = writer.execute_command("CLIENT", "KILL", "TYPE", "REPLICA")
                require(killed == 1, "replication link not interrupted")
            clock["paused"] = time.monotonic_ns()
            write_batch(writer, commands, row)
            row["immediate"] = observe(writer)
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


def check_batch(row, commands, replies, writer, client, previous, disconnected=False):
    """Validate one ordered, fully replied batch. Return its last applied offset on the writer."""
    require(type(client) is int and row["client"] == row["end_client"] == client, "writer reconnected")
    require(len(row["commands"]) == len(commands) == len(replies) > 0
            and len(row["positions"]) == len(commands) + 1, "incomplete write batch")
    for entry, command, expected in zip(row["commands"], commands, replies, strict=True):
        require(entry["command"] == command and type(entry.get("reply")) is type(expected) and entry["reply"] == expected
                and entry["outcome"] == outcome(command[0], expected),
                f"unverified write: {entry}")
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
    require(previous <= offsets[0] and all(a < b for a, b in zip(offsets, offsets[1:])), "missing or unordered replication")
    return offsets[-1]


def boundary(report, commands, replies, client):
    """Infer one batch from replica history alone. A cut inside a batch cannot excuse any discrepancy."""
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
    end = check_batch(row, commands, replies, old, client, old["master_repl_offset"], mode == "isolated")
    times = [clock["inject"], clock["paused"]]
    for entry in row["commands"]:
        times.extend((entry["start_ns"], entry["reply_ns"]))
    times.extend((clock["resume"], clock["recovered"]))
    require(times == sorted(times), "outside fault")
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


def loss_summary(report, cut, lost):
    """Only call after independently verifying the acknowledged prefix and both readbacks."""
    entries = report["window"]["commands"] if lost else []
    by_key = {}
    for entry in entries:
        key = entry["command"][1]
        by_key[key] = by_key.get(key, 0) + 1
    deltas = [entry["reply_ns"] - report["clock"]["inject"] for entry in entries]
    return dict(history=report["before"]["pair"][0]["master_replid"], retained_offset=cut,
                lost_commands=len(entries), lost_by_key=by_key,
                first_lost_delta_ns=deltas[0] if lost else None, last_lost_delta_ns=deltas[-1] if lost else None,
                pre_loss_ns=0, window_lost_commands=len(entries))
