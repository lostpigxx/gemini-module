"""Replay the indexed HASH overwrites seen during shard recovery, with a same-slot counter."""

from redis.crc import key_slot

from . import controlled_tail as tail
from .controlled_tail import require
from .outage_guard import covers, direct, linked, pair
from .outage_probe import control
from .workload.search_wl import hash_fields


def case(gold):
    # Original key, index, prefix version and slot from the two mixed failures.
    return ("hidx:gold:16", 16, 19, 7234) if gold else ("hidx:vol:88", 88, 7, 6492)


def batch(gold, initial):
    key, idx, prefix, _ = case(gold)
    fields = hash_fields(key, idx, prefix if initial else prefix + 1)
    commands = [["HSET", key, *(part for item in fields.items() for part in item)]]
    replies = [len(fields) if initial else 0]  # HSET counts new fields, not updated fields.
    if not gold:
        commands.append(["EXPIRE", key, 180 if initial else 480])
        replies.append(True)
    commands.append(["INCR", control(key)])
    replies.append(1 if initial else 2)
    return commands, replies


def server_ms(client):
    seconds, micros = client.time()
    return seconds * 1000 + micros // 1000


def read(client, key):
    return dict(time_ms=server_ms(client), reader=tail.position(client),
                fields={k.decode(): v.decode() for k, v in client.hgetall(key).items()},
                expire_at=client.pexpiretime(key), counter=int(client.get(control(key))))


def inspect(topo, report, stage):
    key, _, _, slot = case(report["gold"])
    require(topo.wait_converged(15) and topo.slot_owner_shard(slot) == 1, "unstable HASH slot")
    state = report[stage] = dict(pair=pair(topo.shards[1]), values=[])
    for node in state["pair"]:
        with direct(node["port"]) as client:
            client.execute_command("READONLY")
            state["values"].append(read(client, key))
    if report["indexed"]:
        with direct(topo.shards[0].primary.port) as coordinator:
            # Query both versions' distinct numeric terms. The stale posting must disappear.
            _, idx, prefix, _ = case(report["gold"])
            state["index"] = []
            for version in (prefix, prefix + 1):
                price = hash_fields(key, idx, version)["price"]
                hits = coordinator.execute_command("FT.SEARCH", "idx_h", f"@price:[{price} {price}]", "NOCONTENT")
                state["index"].append([hits[0], *(item.decode() for item in hits[1:])])


def run(topo, report):
    """One isolated cluster per case. Record the original replies and never rewrite the model."""
    gold = report["gold"]
    key, _, _, slot = case(gold)
    report["slot"] = key_slot(key.encode())
    require(report["slot"] == slot == key_slot(control(key).encode()), "wrong control slot")
    if report["indexed"]:
        with direct(topo.shards[0].primary.port) as client:
            client.execute_command("FT.CREATE", "idx_h", "ON", "HASH", "PREFIX", "1", "hidx:",
                                   "SCHEMA", "price", "NUMERIC", "SORTABLE")
    with direct(topo.shards[1].primary.port) as writer:
        report["seed"] = dict(time_ms=server_ms(writer))
        tail.write_batch(writer, batch(gold, True)[0], report["seed"])
        report["seed"]["wait"] = writer.wait(1, 2000)
        inspect(topo, report, "before")
        report["renew_ms"] = server_ms(writer)
        tail.interrupt(topo, writer, report, batch(gold, False)[0], lambda client: read(client, key))
    inspect(topo, report, "recovered")


def check_read(data, node, gold, initial, expiry):
    key, idx, prefix, _ = case(gold)
    reader = data["reader"]
    require(all(node[field] == reader[field] for field in ("role", "run_id", "master_replid")), "reader changed")
    require(data["fields"] == hash_fields(key, idx, prefix if initial else prefix + 1), "HASH payload mismatch")
    require(data["counter"] == (1 if initial else 2), "native counter mismatch")
    require(data["expire_at"] == expiry, "expiry differs from expected lifetime")


def check_stage(report, stage, initial, expiry):
    state = report[stage]
    require(len(state["values"]) == 2 and linked(*state["pair"]), "incomplete replica evidence")
    for node, data in zip(state["pair"], state["values"], strict=True):
        check_read(data, node, report["gold"], initial, expiry)
    if report["indexed"]:
        key = case(report["gold"])[0]
        want = [[1, key], [0]] if initial else [[0], [1, key]]
        require(state["index"] == want, "Search disagrees with HASH")


def audit(report):
    gold = report["gold"]
    key, _, prefix, slot = case(gold)
    require(report["slot"] == slot == key_slot(key.encode()) == key_slot(control(key).encode())
            and report["retries"] == 0, "unverified routing")
    seed = report["seed"]
    old, peer = report["before"]["pair"]
    offset = tail.check_batch(seed, *batch(gold, True), old, seed["client"], 0)
    require(seed["wait"] == 1 and offset <= old["master_repl_offset"] and covers(peer, old, offset),
            "unconfirmed prefix")
    first = report["before"]["values"][0]
    latest = report["window"]["immediate"]
    if gold:
        require(first["expire_at"] == latest["expire_at"] == -1, "unexpected expiry on gold key")
    else:
        # Bound each absolute deadline using the old primary's clock before any recovered reads.
        for start, data, seconds in [(seed["time_ms"], first, 180), (report["renew_ms"], latest, 480)]:
            require(start <= data["expire_at"] - seconds * 1000 <= data["time_ms"], "invalid EXPIRE result")
    check_stage(report, "before", True, first["expire_at"])
    check_read(latest, old, gold, False, latest["expire_at"])
    cut, lost = tail.boundary(report, *batch(gold, False), seed["client"])
    check_stage(report, "recovered", bool(lost), (first if lost else latest)["expire_at"])
    return dict(tail.loss_summary(report, cut, lost), expected_version=prefix if lost else prefix + 1)
