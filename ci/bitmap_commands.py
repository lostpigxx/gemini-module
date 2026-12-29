"""Independent set checks for the Bitmap SDK client with decode_responses=True."""

import math

import redis


SHARD = 1 << 32
SIGNED_LIMIT = 1 << 63
MAX_ID = (1 << 64) - 1
BOUNDARIES = (
    0, 1, SHARD - 1, SHARD, SHARD + 1, SIGNED_LIMIT - 1, SIGNED_LIMIT, SIGNED_LIMIT + 1, MAX_ID - 1, MAX_ID,
)
PREFIX = "sdk:rb:model:"


def _id(value):
    return str(value) if value is not None and value >= SIGNED_LIMIT else value


def _expect(r, expected, *args):
    actual = r.execute_command(*args)
    if type(actual) is not type(expected) or actual != expected:
        raise AssertionError(f"{args!r}: expected {expected!r}, got {actual!r}")
    return actual


def _reject(r, error, *args):
    try:
        reply = r.execute_command(*args)
    except redis.ResponseError as exc:
        if not str(exc).startswith(error):
            raise AssertionError(f"{args!r}: expected {error!r}, got {exc!r}") from exc
    else:
        raise AssertionError(f"{args!r}: expected {error!r}, got {reply!r}")


def _contents(r, key, values):
    _expect(r, int(bool(values)), "EXISTS", key)
    _expect(r, len(values), "RB.CARD", key)
    _expect(r, list(map(_id, sorted(values))), "RB.RANGE", key, 0, MAX_ID)


def _order(r, key, values):
    ordered = sorted(values)
    _expect(r, _id(min(values, default=None)), "RB.MIN", key)
    _expect(r, _id(max(values, default=None)), "RB.MAX", key)
    for rank, value in enumerate(ordered + [None]):
        _expect(r, _id(value), "RB.SELECT", key, rank)
    for x in (*BOUNDARIES, 2, SHARD + 2, SIGNED_LIMIT - 2):
        _expect(r, sum(v <= x for v in values), "RB.RANK", key, x)
        _expect(r, _id(min((v for v in values if v >= x), default=None)), "RB.NEXT", key, x)
        _expect(r, _id(max((v for v in values if v <= x), default=None)), "RB.PREV", key, x)
        _expect(r, int(x in values), "RB.GET", key, x)
    for command in ("RB.MGET", "RB.EXISTS"):
        _expect(r, [int(v in values) for v in BOUNDARIES], command, key, *BOUNDARIES)


def _pages(r, key, values, lo, hi, count):
    ordered = sorted(v for v in values if lo <= v <= hi)
    _expect(r, len(ordered), "RB.CARD", key, lo, hi)
    for options, items in [((), ordered), (("REV",), ordered[::-1])]:
        for offset in range(0, len(items) + count, count):
            page = items[offset:offset + count]
            _expect(r, list(map(_id, page)), "RB.RANGE", key, lo, hi, "LIMIT", offset, count, *options)

    # Bound the loop by the model and feed back the actual cursor, including across gaps.
    cursor = "0"
    for offset in range(0, max(1, len(ordered)), count):
        end = offset + count
        expected = [str(ordered[end]) if end < len(ordered) else "0", list(map(_id, ordered[offset:end]))]
        cursor, _ = _expect(r, expected, "RB.SCAN", key, cursor, "COUNT", count, "MIN", lo, "MAX", hi)


def _writes(r):
    key = PREFIX + "points"
    values = set(BOUNDARIES)
    _expect(r, len(values), "RB.ADD", key, *reversed(BOUNDARIES), MAX_ID, 0)
    _contents(r, key, values)
    _errors(r, key, values)
    _order(r, key, values)
    for lo, hi, count in [
        (0, MAX_ID, 1), (SHARD - 1, MAX_ID - 1, 3), (SIGNED_LIMIT, MAX_ID, 2),
        (MAX_ID, MAX_ID, 1), (2, SHARD - 2, 2),
    ]:
        _pages(r, key, values, lo, hi, count)
    _expect(r, [], "RB.RANGE", key, 0, MAX_ID, "LIMIT", 0, 0)
    _expect(r, [str(SHARD), [SHARD - 1]], "RB.SCAN", key, 2, "COUNT", 1)
    _expect(r, ["0", []], "RB.SCAN", key, MAX_ID, "MAX", MAX_ID - 1)

    removed = (0, SHARD, MAX_ID, 0, 2)
    _expect(r, len(values.intersection(removed)), "RB.REM", key, *removed)
    values.difference_update(removed)
    _contents(r, key, values)
    _order(r, key, values)
    _expect(r, int(MAX_ID in values), "RB.SET", key, MAX_ID, 1)
    values.add(MAX_ID)
    _contents(r, key, values)
    flips = (SHARD, SIGNED_LIMIT, SHARD)
    bits = []
    for value in flips:
        values ^= {value}
        bits.append(int(value in values))
    _expect(r, bits, "RB.FLIP", key, *flips)
    _contents(r, key, values)

    for lo, hi in [(0, 4), (SHARD - 2, SHARD + 2), (SIGNED_LIMIT - 2, SIGNED_LIMIT + 2), (MAX_ID - 4, MAX_ID)]:
        interval = set(range(lo, hi + 1))
        _expect(r, len(interval - values), "RB.SETRANGE", key, lo, hi)
        values |= interval
        _contents(r, key, values)
        values ^= set(range(lo + 1, hi))
        _expect(r, len(values), "RB.FLIPRANGE", key, lo + 1, hi - 1)
        _contents(r, key, values)
        _expect(r, len(interval & values), "RB.CLEARRANGE", key, lo, hi)
        values -= interval
        _contents(r, key, values)
        _order(r, key, values)
    _pages(r, key, values, 0, MAX_ID, 1)


def _errors(r, key, values):
    for invalid in (-1, MAX_ID + 1):
        _reject(r, "offset is not an unsigned", "RB.ADD", key, 42, invalid)
        _reject(r, "offset is not an unsigned", "RB.REM", key, 0, invalid)
        _reject(r, "invalid cursor", "RB.SCAN", key, invalid)
    _reject(r, "COUNT must be", "RB.SCAN", key, 0, "COUNT", 0)
    _reject(r, "start must be", "RB.SETRANGE", key, 2, 1)
    _contents(r, key, values)


def _message(sub, kind, channel, data):
    msg = sub.get_message(timeout=2)
    if not msg or (msg["type"], msg["channel"], msg["data"]) != (kind, channel, data):
        raise AssertionError(f"Expected {(kind, channel, data)!r}, got {msg!r}")


def _overwrite(r, dest, args, expected, *, wrong_type=False):
    existed = r.exists(dest)
    expiry = -2
    if existed:
        r.expire(dest, 300)
        expiry = r.pexpiretime(dest)
        assert expiry > 0, (args, expiry)

    channel = "__keyspace@0__:" + dest
    marker = PREFIX + "done"
    with r.pubsub() as sub:
        sub.subscribe(channel, marker)
        _message(sub, "subscribe", channel, 1)
        _message(sub, "subscribe", marker, 2)
        if wrong_type:
            _reject(r, "WRONGTYPE", *args)
        else:
            _expect(r, len(expected), *args)
        # A marker on the same subscriber exposes both missing and duplicate events without sleeps.
        r.publish(marker, "done")
        if existed and not wrong_type:
            _message(sub, "message", channel, "del")
        _message(sub, "message", marker, "done")

    _contents(r, dest, expected)
    if not wrong_type:
        expiry = -1 if expected else -2
    _expect(r, expiry, "PEXPIRETIME", dest)


def _algebra(r):
    a, b, c, dest, missing, string = [PREFIX + name for name in ("a", "b", "c", "dest", "missing", "string")]
    left = {0, SHARD, SIGNED_LIMIT - 1, SIGNED_LIMIT, MAX_ID}
    right = {1, SHARD, SIGNED_LIMIT + 1, MAX_ID}
    third = {0, SHARD, MAX_ID - 1}
    inputs = {a: left, b: right, c: third, missing: set(), dest: {42}}
    for key, values in inputs.items():
        if values:
            _expect(r, len(values), "RB.ADD", key, *sorted(values))
    for x, y in [(a, b), (a, a), (missing, a), (missing, missing)]:
        first, second = inputs[x], inputs[y]
        _expect(r, int(bool(first & second)), "RB.INTERSECTS", x, y)
        _expect(r, int(first <= second), "RB.SUBSET", x, y)
        ratio = len(first & second) / len(first | second) if first or second else 1.0
        assert math.isclose(float(r.execute_command("RB.JACCARD", x, y)), ratio)

    cases = [
        ("AND", dest, (a, b), left & right),
        ("AND", c, (a, dest), left & inputs[dest]),
        ("AND", string, (a, b), left & right),
        ("AND", dest, (a, c, b), left & third & right),
        ("AND", a, (a, b), left & right),
        ("AND", b, (a, b), left & right),
        ("AND", dest, (a, a), left),
        ("OR", string, (a, missing, b), left | right),
        ("OR", missing, (a, b, c), left | right | third),
        ("XOR", dest, (a, b, c), left ^ right ^ third),
        ("XOR", a, (a, b, b), left),
        ("SYMDIFF", dest, (a, b), left ^ right),
        ("SYMDIFF", string, (a, a), set()),
        ("DIFF", b, (a, b, c), left - (right | third)),
        ("ANDNOT", dest, (a, b, c), left - (right | third)),
        ("ANDOR", dest, (a, b, c), left & (right | third)),
        ("AND", missing, (a, missing), set()),
        ("AND", dest, (a, missing), set()),
        ("AND", dest, (a, dest), left & inputs[dest]),
        ("NOT", a, (a, "MIN", MAX_ID - 3, "MAX", MAX_ID), set(range(MAX_ID - 3, MAX_ID + 1)) - left),
    ]
    for op, target, sources, result in cases:
        if target == string:
            r.set(string, "original")
        if op != "NOT":
            _expect(r, len(result), "RB.OPCARD", op, *sources)
        _overwrite(r, target, ("RB.OP", op, target, *sources), result)
        for key, values in inputs.items():
            if key != target:
                _contents(r, key, values)
        r.delete(target)
        if inputs.get(target):
            _expect(r, len(inputs[target]), "RB.ADD", target, *sorted(inputs[target]))

    r.set(string, "not a bitmap")
    _overwrite(r, dest, ("RB.OP", "AND", dest, a, string), inputs[dest], wrong_type=True)
    r.delete(*inputs, string)


def check_bitmap_commands(r):
    """Run on a fresh SDK database and restore both server settings even on failure."""
    events = "notify-keyspace-events"
    optimize = "GeminiBitmap.auto-optimize-on-op"
    saved = {name: r.config_get(name)[name] for name in (events, optimize)}
    try:
        _writes(r)
        r.config_set(events, "Kg")
        for mode in ("no", "yes"):
            r.config_set(optimize, mode)
            _algebra(r)
    finally:
        for name, value in saved.items():
            r.config_set(name, value)
