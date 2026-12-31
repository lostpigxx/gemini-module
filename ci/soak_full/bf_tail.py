"""Controlled one-pair rollback on a single expiring filter in an isolated soak cluster."""

from redis.crc import key_slot

from . import controlled_tail as tail
from .controlled_tail import position, require
from .outage_guard import covers, direct, identity, linked, pair
from .outage_probe import control

KEY = "bf:vol:19"
COUNTER = control(KEY)
SEED = [f"item@19:{i}" for i in range(15)]


def items(version):
    return SEED + [f"item@19:v{i}" for i in range(2, version + 1)]


def commands(native, version):
    item = f"item@19:v{version}"
    insert = ["HSET", KEY, item, 1] if native else ["BF.ADD", KEY, item]
    return [insert, ["INCR", COUNTER]]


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
            tail.write_batch(writer, commands(native, i), report["prefix"][-1])
        report["prefix_wait"] = writer.wait(1, 2000)
        inspect(topo, report, "before", v - 1)
        tail.interrupt(topo, writer, report, commands(native, v), lambda client: read(client, native, v))
    inspect(topo, report, "recovered", v)
    # Keep the disputed item untouched. Use the same filter, TTL and native counter after recovery.
    with direct(shard.primary.port) as writer:
        for i in range(v + 1, v + 6):
            report["suffix"].append({})
            tail.write_batch(writer, commands(native, i), report["suffix"][-1])
        report["suffix_wait"] = writer.wait(1, 2000)
    inspect(topo, report, "continued", v + 5)


def check_stream(report, field, versions, pair_at_end, lost, previous=0):
    writer, peer = pair_at_end
    rows = report[field]
    require(len(rows) == len(versions) > 0, "incomplete stream")
    for version, row in zip(versions, rows, strict=True):
        previous = tail.check_batch(row, commands(report["native"], version), (1, version - 1 - lost),
                                    writer, rows[0]["client"], previous)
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
    version = report["version"]
    return tail.boundary(report, commands(report["native"], version), (1, version - 1), report["prefix"][-1]["client"])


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
    return dict(tail.loss_summary(report, cut, lost), missing_version=missing)
