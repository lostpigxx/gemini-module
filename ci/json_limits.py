"""Exercise the published JSON depth, evaluation and output limits on a fresh SDK connection."""

import redis


def _reject(r, error, *command):
    try:
        r.execute_command(*command)
    except redis.ResponseError as exc:
        if str(exc) != error:
            raise AssertionError(f"{command[0]}: expected {error!r}, got {str(exc)!r}") from exc
    else:
        raise AssertionError(f"{command[0]} should have failed with {error!r}")


def _depth(r, key):
    run = r.execute_command
    nested = "[" * 128 + "7" + "]" * 128
    assert run("JSON.SET", key, "$", nested) == "OK"
    assert run("JSON.GET", key, "$") == f"[{nested}]"
    for path, value in (("$", f"[{nested}]"), ("$[0]", nested)):
        _reject(r, "maximum nesting depth exceeded", "JSON.SET", key, path, value)
        assert run("JSON.GET", key) == nested


def _regex(r, key):
    # 448 pattern bytes plus 64 counted repetitions exhaust the 512-unit budget.
    pattern = "a" * 443 + "a{64}"
    document = '["' + "a" * (443 + 64) + '"]'
    run = r.execute_command
    assert run("JSON.SET", key, "$", document) == "OK"
    assert run("JSON.GET", key, f'$[?(match(@,"{pattern}"))]') == document
    _reject(r, "unsupported or oversized regex pattern", "JSON.DEL", key, f'$[?(match(@,"{pattern}a"))]')
    assert run("JSON.GET", key) == document


def _evaluation(r, key, other):
    run = r.execute_command
    error = "JSONPath evaluation limit exceeded"
    # Two initial steps plus 1,998 visits and 1,000 union probes per visit.
    # One successful probe requires one extra step to visit the matching value.
    path = "$[*][" + ",".join(map(str, range(1000))) + "]"
    tail = ",[]" * 1997 + "]"
    assert run("JSON.SET", key, "$", "[[]" + tail) == "OK"
    assert run("JSON.GET", key, path) == "[]"
    assert run("JSON.SET", key, "$[0]", "[7]") == "OK"
    _reject(r, error, "JSON.GET", key, path)
    _reject(r, error, "JSON.DEL", key, path)
    assert run("JSON.GET", key) == "[[7]" + tail

    # 500,000 matches of a single slot count before deduplication. Adding one
    # match on another key exhausts the shared budget and rolls back both keys.
    assert run("JSON.SET", key, "$", "[[7]]") == "OK"
    assert run("JSON.SET", other, "$", "[9]") == "OK"
    path = "$" + "".join("[" + ",".join(["0"] * n) + "]" for n in (1000, 500))
    assert run("JSON.GET", key, path) == "[7" + ",7" * 499999 + "]"
    _reject(r, error, "JSON.MSET", other, "$[0]", "1", key, path, "2")
    assert run("JSON.MGET", other, key, ".") == ["[9]", "[[7]]"]


def _replies(r, key, protocol):
    run = r.execute_command
    setting = "GeminiJSON.max-reply-bytes"
    saved = r.config_get(setting)[setting]
    document = '[{"x":null},null]'
    assert run("JSON.SET", key, "$", document) == "OK"
    # GET/MGET count serialized payloads. RESP/OBJKEYS also count the wire
    # framing, including the protocol-specific null ($-1 or _).
    null = b"$-1\r\n" if protocol == 2 else b"_\r\n"
    keys = b"*2\r\n*1\r\n$1\r\nx\r\n" + null
    values = b"*2\r\n*3\r\n+{\r\n$1\r\nx\r\n" + null + null
    cases = (
        (("JSON.GET", key, "$[*]"), document, len(document)),
        (("JSON.MGET", key, key, "."), [document, document], 2 * len(document)),
        (("JSON.OBJKEYS", key, "$[*]"), [["x"], None], len(keys)),
        (("JSON.RESP", key, "$[*]"), [["{", "x", None], None], len(values)),
    )
    try:
        for command, expected, size in cases:
            r.config_set(setting, size)
            assert run(*command) == expected, command
            r.config_set(setting, size - 1)
            _reject(r, "JSON reply byte limit exceeded", *command)
            assert r.ping() is True, command
    finally:
        r.config_set(setting, saved)
    assert run("JSON.GET", key) == document


def check_json_limits(r: redis.Redis, protocol: int) -> None:
    key, other = "sdk:json:limits", "sdk:json:other"
    try:
        _depth(r, key)
        _regex(r, key)
        _evaluation(r, key, other)
        _replies(r, key, protocol)
    finally:
        r.delete(key, other)
    print(f"  PASS: gemini-json depth, regex, evaluation and reply limits [RESP{protocol}]")
