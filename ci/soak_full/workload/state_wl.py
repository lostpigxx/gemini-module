"""Bounded Queue, RateLimit and CRDT workflows and their read-only state checks."""

from __future__ import annotations

import time

from ..shadow.model import ShadowModel

FAMILIES = ("queue", "ratelimit", "crdt")
CRDT_TYPES = ("counter", "set", "lww", "mvreg", "map")
# All seven control keys travel together when the cluster profile migrates their slot.
CONTROL_TAG = "{soak-control}"
KINDS = ("queue", "ratelimit") + CRDT_TYPES
CONTROLS = {kind: 100 + i for i, kind in enumerate(KINDS)}


def fields(reply):
    """redis-py returns a map for RESP3 and alternating field/value pairs for RESP2."""
    if isinstance(reply, dict):
        return reply
    if not isinstance(reply, list) or len(reply) % 2:
        raise AssertionError(f"Invalid map reply: {reply!r}")
    result = dict(zip(reply[::2], reply[1::2]))
    if len(result) * 2 != len(reply):
        raise AssertionError(f"Duplicate fields: {reply!r}")
    return result


def expect(actual, expected, label):
    if actual != expected:
        raise AssertionError(f"{label}: expected {expected!r}, got {actual!r}")


def queue_cycle(cmd, key, version):
    payload = str(version).encode()
    parent = fields(cmd("Q.ENQUEUE", key, payload, "ID", "parent", "LEASE_TTL", 60000))
    expect(parent[b"state"], b"READY", key)
    child = fields(cmd("Q.ENQUEUE", key, payload, "ID", "child", "DEPENDS_ON", 1, "parent"))
    expect(child[b"state"], b"PENDING", key)
    jobs = cmd("Q.DEQUEUE", key, "WORKER", "soak")
    expect(len(jobs), 1, key)
    job = fields(jobs[0])
    expect((job[b"id"], job[b"payload"]), (b"parent", payload), key)
    lease = job[b"lease_id"]
    now = time.time_ns() // 1_000_000
    expect(cmd("Q.RENEW", key, "parent", "LEASE", lease, "TTL", 60000, "NOW", now), now + 60000, key)
    ack = fields(cmd("Q.ACK", key, "parent", "LEASE", lease, "RESULT", payload))
    expect((ack[b"ok"], ack[b"unblocked_ready"]), (1, 1), key)


def replay_child(cmd, key, version):
    jobs = cmd("Q.DEQUEUE", key, "WORKER", "retry", "LEASE_TTL", 60000)
    expect(len(jobs), 1, key)
    job = fields(jobs[0])
    expect((job[b"id"], job[b"payload"]), (b"child", str(version).encode()), key)
    cmd("Q.NACK", key, "child", "LEASE", job[b"lease_id"], "DEAD")
    expect(fields(cmd("Q.GET", key, "child"))[b"state"], b"DEAD", key)
    expect(cmd("Q.DLQ.REPLAY", key, "ID", "child"), 1, key)


def limiter_cycle(cmd, key, version, reuse=False):
    # Use a logical clock so the exact balance is observable even hours later.
    if reuse:
        cmd("RL.RESET", key, "NOW", 1000)
    else:
        expect(cmd("RL.CREATE", key, "RULE", "tokens", "TOKEN_BUCKET", "CAPACITY", 100,
                   "REFILL", 100, "PERIOD", 60000, "RULE", "slots", "CONCURRENCY",
                   "LIMIT", 1, "DEFAULT_TTL", 10000), b"OK", key)

    def acquire(lease):
        return fields(cmd("RL.ACQUIRE", key, "LEASE", lease, "TTL", 10000,
                          "NOW", 1000, "COST", "tokens", 40, "slots", 1))

    expect(acquire("first")[b"allowed"], 1, key)
    denied = acquire("blocked")
    expect((denied[b"allowed"], denied[b"blocking_rule"]), (0, b"slots"), key)
    expect(cmd("RL.RENEW", key, "first", "TTL", 20000, "NOW", 1000), 21000, key)
    actual = 1 + version % 40
    settle = fields(cmd("RL.SETTLE", key, "first", "NOW", 1000, "ACTUAL", "tokens", actual))
    expect((settle[b"settled"], settle[b"status"]), (1, b"settled"), key)
    expect(fields(cmd("RL.SETTLE", key, "first", "NOW", 1000))[b"settled"], 0, key)
    expect(acquire("next")[b"allowed"], 1, key)
    release = fields(cmd("RL.RELEASE", key, "next", "REFUND_ALL", "NOW", 1000))
    expect(release[b"settled"], 1, key)


def crdt_cycle(cmd, key, kind, version):
    value = str(version).encode()
    if kind == "counter":
        expect(cmd("CRDT.COUNTER.INCRBY", key, version + 3), version + 3, key)
        expect(cmd("CRDT.COUNTER.DECRBY", key, 3), version, key)
    elif kind == "set":
        expect(cmd("CRDT.SET.ADD", key, value, "discard"), 2, key)
        expect(cmd("CRDT.SET.REM", key, "discard"), 1, key)
    elif kind == "map":
        expect(cmd("CRDT.MAP.SET", key, "keep", value, "discard", "x"), 2, key)
        expect(cmd("CRDT.MAP.DEL", key, "discard"), 1, key)
        expect(cmd("CRDT.MAP.INCRBY", key, "count", 2), 2, key)
    else:
        for v in (b"old", value):
            expect(cmd(f"CRDT.{kind.upper()}.SET", key, v), b"OK", key)
    delta = cmd("CRDT.DELTA", key)
    if not isinstance(delta, bytes) or not delta.startswith(b"GMCD"):
        raise AssertionError(f"{key}: missing CRDT delta")
    # Rebuild under the same key (CRDT key binding), then redeliver the identical delta.
    expect(cmd("DEL", key), 1, key)
    expect(fields(cmd("CRDT.MERGE", key, delta))[b"changed"], 1, key)
    expect(fields(cmd("CRDT.MERGE", key, delta))[b"changed"], 0, key)


def verify_state(client, key, kind, version):
    """Use independent command-level expectations, including on read-only replicas."""
    cmd = client.execute_command
    value = str(version).encode()
    if kind == "queue":
        info = fields(cmd("Q.INFO", key))
        expect((info[b"completed"], info[b"ready"], info[b"active"]), (1, 1, 0), key)
        parent = fields(cmd("Q.GET", key, "parent"))
        child = fields(cmd("Q.GET", key, "child"))
        expect((parent[b"state"], parent[b"result"]), (b"COMPLETED", value), key)
        expect((child[b"state"], child[b"payload"]), (b"READY", value), key)
    elif kind == "ratelimit":
        info = fields(cmd("RL.INFO", key, "NOW", 1000))
        expect((info[b"rule_count"], info[b"active_leases"]), (2, 0), key)
        rules = fields(fields(cmd("RL.PEEK", key, "NOW", 1000))[b"rules"])
        expect(fields(rules[b"tokens"])[b"remaining"], 100 - (1 + version % 40), key)
        expect(fields(rules[b"slots"])[b"remaining"], 1, key)
    elif kind == "counter":
        expect(cmd("CRDT.COUNTER.GET", key), version, key)
    elif kind == "set":
        expect(cmd("CRDT.SET.MEMBERS", key), [value], key)
    elif kind == "map":
        expect(fields(cmd("CRDT.MAP.GETALL", key)), {b"keep": value, b"count": b"2"}, key)
    elif kind == "lww":
        expect(cmd("CRDT.LWW.GET", key), value, key)
    elif kind == "mvreg":
        expect(cmd("CRDT.MVREG.GET", key), [value], key)
    else:
        raise ValueError(kind)


def write_state(client, shadow: ShadowModel, key, kind, version, reuse=False):
    # One writer owns each key. Detect lost state before the next write can hide it.
    previous = shadow.get(key)
    if previous is not None:
        verify_state(client, key, kind, previous.version)
    # An expected OOM may interrupt a cycle. Only publish fully validated versions.
    shadow.delete(key)
    cmd = client.execute_command
    reuse = reuse and previous is not None and kind in ("queue", "ratelimit", "counter")
    if not reuse:
        client.delete(key)
    if reuse and kind == "queue":
        version = previous.version
        replay_child(cmd, key, version)
    elif reuse and kind == "counter":
        version = previous.version + 1
        expect(cmd("CRDT.COUNTER.INCRBY", key, 1), version, key)
    elif kind == "queue":
        queue_cycle(cmd, key, version)
    elif kind == "ratelimit":
        limiter_cycle(cmd, key, version, reuse)
    else:
        crdt_cycle(cmd, key, kind, version)
    verify_state(client, key, kind, version)
    shadow.put(key, family(kind), "gold", version, meta={"kind": kind})


def family(kind):
    return "crdt" if kind in CRDT_TYPES else kind


def control_key(kind):
    return f"{kind}:{CONTROL_TAG}"


def bootstrap_state(client, shadow):
    # Controls are never replaced by live traffic. Only the allkeys eviction
    # reconciler may retire a missing control before calling this again.
    for kind, version in CONTROLS.items():
        key = control_key(kind)
        if shadow.get(key) is None:
            write_state(client, shadow, key, kind, version)


def verify_control_set(client):
    for kind, version in CONTROLS.items():
        verify_state(client, control_key(kind), kind, version)


def step_state(client, shadow, journal, rng, wid, module, transient):
    if transient or shadow.allkeys_eviction_active:
        # A handoff or eviction can split a cycle. Keep pressure on separate
        # bounded keys without assuming state survives between commands.
        key = f"{module}:pressure:{wid}"
        if module == "queue":
            client.delete(key)
            client.execute_command("Q.ENQUEUE", key, "item")
        elif module == "ratelimit":
            client.execute_command("RL.THROTTLE", key, 100, 1000, 10)
        else:
            client.execute_command("CRDT.COUNTER.INCRBY", key, 1)
        return f"{module}.pressure"

    kind = rng.choice(CRDT_TYPES) if module == "crdt" else module
    slot = rng.randrange(2)
    key = f"{kind}:soak:{wid}:{slot}"
    version = rng.randrange(1, 1 << 31)
    journal.record(f"w{wid}", kind, key, f"seed_value={version}, reuse={slot == 1}")
    write_state(client, shadow, key, kind, version, reuse=slot == 1)
    return f"crdt.{kind}.cycle" if module == "crdt" else f"{module}.cycle"


def read_control(client, rng):
    kind = rng.choice(KINDS)
    verify_state(client, control_key(kind), kind, CONTROLS[kind])
    return f"replica.{family(kind)}.read"


def verify_controls(shadow, pair_for_key):
    records = [rec for name in FAMILIES for rec in shadow.snapshot_by_module(name)]
    keys = {rec.key for rec in records}
    for kind in KINDS:
        if control_key(kind) not in keys:
            raise AssertionError(f"Missing {kind} control record")
    for rec in records:
        primary, replica = pair_for_key(rec.key)
        for role, conn in (("primary", primary), ("replica", replica)):
            try:
                verify_state(conn, rec.key, rec.meta["kind"], rec.version)
            except (AssertionError, KeyError) as exc:
                raise AssertionError(f"{role} {rec.key}: {exc}") from exc
    return f"PASS ({len(records)} keys on primary and replica)"
