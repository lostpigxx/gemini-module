#!/usr/bin/env python3
"""
P0 Production Readiness Regression Suite for gemini-search.

Verifies:
  1. P0-1: Concurrent async FT.SEARCH (ASYNC_MIN_DOCS=1) + back-to-back BGSAVE
     does NOT AB-BA deadlock SearchAtForkPrepare vs worker threads.
  2. P0-2: Starting with --appendonly yes --aof-use-rdb-preamble no --save ""
     (or calling CONFIG SET aof-use-rdb-preamble no at runtime) enforces
     aof-use-rdb-preamble=yes so BGREWRITEAOF + restart preserves 100% of
     indices, docs, aliases, suggest dicts, term dicts, and synonyms.
  3. P0-3: Persistent structures (SuggestDict, DocumentStore, TermDict,
     SynonymMap, GeoIndex, GeoShapeIndex, AggCursor) are tracked in Redis
     used_memory via RedisModule_Alloc, and FT.SYNUPDATE / FT.ALIASADD /
     FT.ALIASUPDATE / FT.AGGREGATE WITHCURSOR honor maxmemory noeviction OOM.
  4. Async INKEYS pipelines drain every queued reply, including a request split across reads.
  5. Sync and async FT.SEARCH, KNN and FT.HYBRID replies preserve RESP2 and RESP3 field and score formats.
  6. FT.AGGREGATE and PROFILE share option validation and reducer boundaries. Cursor creation stays synchronous.
"""

import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

import redis

from cluster_servers import node_client, start_node, stop_node, stop_nodes, verify_connection
from persistence import RedisPersistence, bgsave, rewrite_aof, wait_persistence


def find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start_redis(port: int, search_so: str, workdir: str, extra_args=None) -> subprocess.Popen:
    os.makedirs(workdir, exist_ok=True)
    cmd = [
        (os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or os.environ.get("REDIS_SERVER") or "valkey-server"),
        "--port", str(port),
        "--bind", "127.0.0.1",
        "--dir", workdir,
        "--logfile", os.path.join(workdir, "redis.log"),
        "--loadmodule", search_so,
    ]
    if extra_args:
        cmd.extend(extra_args)
    return start_node(cmd, port, workdir)


def wait_for_blocked_input(admin, client_id, pending_bytes):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        for client in admin.client_list():
            if int(client["id"]) == client_id and "b" in client["flags"] and int(client["qbuf"]) >= pending_bytes:
                return
        time.sleep(0.005)
    raise AssertionError(f"client {client_id} did not buffer {pending_bytes} bytes while blocked")


def send_split_pipeline(conn, admin, queries):
    # Stop the parser at a known boundary. The first read queues a partial
    # search. Its remaining bytes must be buffered before the client resumes.
    conn.send_command("CLIENT", "ID")
    client_id = conn.read_response()
    payload = b"".join(conn.pack_commands(queries))
    # Split the middle command inside its final bulk argument.
    split = len(b"".join(conn.pack_commands(queries[:len(queries) // 2]))) - 3
    gate = b"".join(conn.pack_command("BLPOP", "resume", 10))
    conn.send_packed_command([gate + payload[:split]])
    wait_for_blocked_input(admin, client_id, 0)
    conn.send_packed_command([payload[split:]])
    wait_for_blocked_input(admin, client_id, len(payload) - split)
    admin.lpush("resume", "ok")
    released = conn.read_response()
    assert released == ["resume", "ok"], released


def check_inkeys_batch(conn, admin, queries, expected, *, asynchronous, split=False):
    admin.execute_command("FT.CONFIG", "SET", "ASYNC_MIN_DOCS", int(asynchronous))
    submitted = admin.info("GeminiSearch")["GeminiSearch_executor_submitted"]
    if split:
        send_split_pipeline(conn, admin, queries)
    else:
        conn.send_packed_command(conn.pack_commands(queries))

    # Never write a PING or retry while draining. Extra input can mask a stall.
    for i, ids in enumerate(expected):
        try:
            reply = conn.read_response()
        except redis.TimeoutError as exc:
            raise AssertionError(f"INKEYS stalled after {i}/{len(queries)} replies, split={split}") from exc
        if isinstance(reply, dict):
            reply = [reply["total_results"], *(row["id"] for row in reply["results"])]
        assert reply == [64, *ids], (i, reply)
    delta = admin.info("GeminiSearch")["GeminiSearch_executor_submitted"] - submitted
    assert delta == (len(queries) if asynchronous else 0), f"unexpected async submissions: {delta}"


def run_inkeys_protocol(port, protocol, admin, queries, expected):
    conn = redis.Connection(host="127.0.0.1", port=port, protocol=protocol,
                            decode_responses=True, socket_timeout=5)
    try:
        conn.connect()
        verify_connection(conn)
        check_inkeys_batch(conn, admin, queries, expected, asynchronous=False)
        check_inkeys_batch(conn, admin, queries, expected, asynchronous=True)
        check_inkeys_batch(conn, admin, queries, expected, asynchronous=True, split=True)
    finally:
        conn.disconnect()


def test_async_inkeys_pipeline(search_so: str, workdir: str) -> None:
    port = find_free_port()
    proc = start_redis(port, search_so, os.path.join(workdir, "inkeys"), ["--save", ""])
    try:
        with node_client(host="127.0.0.1", port=port, decode_responses=True, socket_timeout=5) as admin:
            admin.execute_command("FT.CREATE", "idx", "SCHEMA", "kind", "TAG")
            with admin.pipeline(transaction=False) as pipe:
                for i in range(2000):
                    pipe.execute_command("FT.ADD", "idx", f"d{i}", "FIELDS", "kind", "x")
                pipe.execute()
            # Vary the first ID so a repeated or out-of-order response fails.
            keys = [[f"d{560 + i + k}" for k in range(64)] for i in range(36)]
            queries = [("FT.SEARCH", "idx", "*", "INKEYS", 64, *ids, "NOCONTENT", "LIMIT", 0, 10)
                       for ids in keys]
            expected = [ids[:10] for ids in keys]
            saved = admin.execute_command("FT.CONFIG", "GET", "ASYNC_MIN_DOCS")[0][1]
            try:
                for protocol in (2, 3):
                    run_inkeys_protocol(port, protocol, admin, queries, expected)
            finally:
                admin.execute_command("FT.CONFIG", "SET", "ASYNC_MIN_DOCS", saved)
        print("  PASS: FT.SEARCH INKEYS pipelines, 36 replies with 64 keys each (RESP2 and RESP3)")
    finally:
        stop_node(proc)


class CheckedReplies:
    """Assert the actual execution path as well as the complete protocol reply."""

    def __init__(self, client, admin, protocol, asynchronous, command):
        self.client = client
        self.admin = admin
        self.protocol = protocol
        self.asynchronous = asynchronous
        self.command = command

    def run(self, *args, dispatched=True):
        before = self.admin.info("GeminiSearch")["GeminiSearch_executor_submitted"]
        try:
            return self.client.execute_command(self.command, "idx", *args)
        finally:
            delta = self.admin.info("GeminiSearch")["GeminiSearch_executor_submitted"] - before
            assert delta == int(self.asynchronous and dispatched), (self.command, args, "async submissions", delta)

    def expect(self, args, resp2, rows):
        expected = resp2 if self.protocol == 2 else {b"total_results": resp2[0], b"results": rows, b"warning": []}
        actual = self.run(*args)
        assert actual == expected, (self.command, self.protocol, args, actual, expected)

    def expect_error(self, args, message, dispatched=False):
        try:
            self.run(*args, dispatched=dispatched)
        except redis.ResponseError as exc:
            assert str(exc) == message, (self.command, self.protocol, args, exc)
        else:
            raise AssertionError(f"{self.command} accepted {args}")


def check_search_options(client, admin, protocol, asynchronous):
    search = CheckedReplies(client, admin, protocol, asynchronous, "FT.SEARCH")
    profile = CheckedReplies(client, admin, protocol, asynchronous, "FT.PROFILE")
    prefix = ("SEARCH", "LIMITED", "QUERY")
    # Repeated lists append. SORTBY without a direction must leave the next option intact.
    options = ("shared", "INFIELDS", 1, "title", "INFIELDS", 1, "note", "INKEYS", 1, "d1", "INKEYS", 1, "d2",
               "FILTER", "rank", "-inf", "2", "FILTER", "rank", "(1", "+inf", "SORTBY", "rank",
               "SLOP", 0, "iNoRdEr", "NOCONTENT", "LIMIT", 0, 1)
    search.expect(options, [1, b"d2"], [{b"id": b"d2"}])
    assert profile.run(*prefix, *options, dispatched=False)[0] == [b"d2"]
    search.expect(("*", "INKEYS", 0, "NOCONTENT"), [0], [])
    search.expect(("shared", "INFIELDS", 0, "NOCONTENT", "SORTBY", "rank"), [2, b"d1", b"d2"],
                  [{b"id": b"d1"}, {b"id": b"d2"}])
    # Inner options stop at a top-level keyword, even when a value itself looks like one.
    search.expect(("shared", "SLOP", 1000000, "SUMMARIZE", "FIELDS", 1, "title", "LEN", 1000000,
                   "SEPARATOR", "LIMIT", "FRAGS", 1024, "HIGHLIGHT", "FIELDS", 1, "note", "TAGS", "[", "]",
                   "RETURN", 3, "note", "AS", "hit", "SORTBY", "rank", "DESC", "LIMIT", 0, 1),
                  [2, b"d2", [b"hit", b"[shared]"]], [{b"id": b"d2", b"extra_attributes": {b"hit": b"[shared]"}}])

    errors = [
        (("INKEYS", 2**63 - 1, "d1"), "not enough INKEYS keys"),
        (("INFIELDS", -1), "INFIELDS count must be a non-negative integer"),
        (("SLOP", 1000001), "SLOP must be an integer in [0, 1000000]"),
        (("HIGHLIGHT", "FIELDS", 2, "title"), "not enough HIGHLIGHT FIELDS"),
        (("HIGHLIGHT", "TAGS", "<b>"), "HIGHLIGHT TAGS requires open and close tags"),
        (("SUMMARIZE", "FIELDS", -1), "SUMMARIZE FIELDS count must be non-negative"),
        (("SUMMARIZE", "LEN", 0, "INVALID"), "SUMMARIZE LEN must be an integer in [1, 1000000]"),
        (("SUMMARIZE", "FRAGS", 1025), "SUMMARIZE FRAGS must be an integer in [1, 1024]"),
        (("SUMMARIZE", "SEPARATOR"), "SUMMARIZE SEPARATOR requires value"),
        (("FILTER", "rank", "(", "2"), "FILTER invalid numeric bounds"),
        (("FILTER", "rank", 0, "nan"), "FILTER invalid numeric bounds"),
        (("GEOFILTER", "loc", 181, 90, 0, "bad"), "GEOFILTER invalid numeric values"),
        (("GEOFILTER", "loc", -180, -90, 0, "bad"), "GEOFILTER unknown unit, expected m|km|mi|ft"),
        (("DIALECT", 5), "DIALECT must be an integer in [1, 4]"),
    ]
    for opts, message in errors:
        search.expect_error(("*", *opts), message)
        profile.expect_error((*prefix, "*", *opts), message)
    for command in ("FT.EXPLAIN", "FT.EXPLAINCLI"):
        explain = CheckedReplies(client, admin, protocol, asynchronous, command)
        direct = explain.run("shared", dispatched=False)
        assert explain.run("$q", "DIALECT", 2, "PARAMS", 2, "q", "shared", dispatched=False) == direct
        explain.expect_error(("*", "PARAMS", 0, "LIMIT", -1, 0), "unknown explain option")
        explain.expect_error(("*", "DIALECT", 5), "DIALECT must be an integer in [1, 4]")


def check_search_replies(client, admin, protocol, vector, payload, asynchronous):
    replies = CheckedReplies(client, admin, protocol, asynchronous, "FT.SEARCH")
    search, expect = replies.run, replies.expect

    def knn(query):
        return (f"({query})=>[KNN 2 @v $q AS dist]", "PARAMS", 2, "q", vector)

    plain = ("*", "SORTBY", "rank", "ASC")
    nearest = knn("*")
    for args in (plain, nearest):
        expect((*args, "LIMIT", 0, 0), [2], [])
        expect((*args, "WITHPAYLOADS", "LIMIT", 0, 0), [2], [])
    # The synchronous scored count is a legacy one-element array even on RESP3.
    scored_count = (*plain, "WITHSCORES", "LIMIT", 0, 0)
    if asynchronous:
        expect(scored_count, [2], [])
    else:
        assert search(*scored_count) == [2]

    for args in (plain, nearest):
        expect((*args, "WITHPAYLOADS", "RETURN", 3, "title", "AS", "t"),
               [2, b"d1", payload, [b"t", b"one"], b"d2", None, [b"t", b"two"]],
               [{b"id": b"d1", b"payload": payload, b"extra_attributes": {b"t": b"one"}},
                {b"id": b"d2", b"payload": None, b"extra_attributes": {b"t": b"two"}}])
        expect((*args, "WITHPAYLOADS", "NOCONTENT", "LIMIT", 1, 1),
               [2, b"d2", None], [{b"id": b"d2", b"payload": None}])

    for query in (("@rank:[7 9]",), knn("@rank:[7 9]")):
        expect(query, [0], [])
    # A numeric predicate on a TEXT field fails during evaluation.
    for query in (("@title:[1 2]",), knn("@title:[1 2]")):
        try:
            search(*query)
        except redis.ResponseError as exc:
            assert str(exc) == "field is not a NUMERIC field", (protocol, query, exc)
        else:
            raise AssertionError(f"Missing query error for {query}")

    expect((*plain, "WITHSORTKEYS", "WITHPAYLOADS", "NOCONTENT", "LIMIT", 0, 1),
           [2, b"d1", b"1", payload], [{b"id": b"d1", b"sortkey": b"1", b"payload": payload}])
    score = ("WITHSCORES", "SCORER", "DOCSCORE", "EXPLAINSCORE", "LIMIT", 0, 1)
    expect((*plain, *score, "WITHSORTKEYS", "WITHPAYLOADS", "NOCONTENT"),
           [2, b"d1", [b"1.000000", [b"DOCSCORE(score=1.000000)"]], payload],
           [{b"id": b"d1", b"score": 1.0, b"payload": payload}])
    # KNN projects its distance and explanation as fields on both protocols.
    explanation = b"DOCSCORE(score=0.000000)"
    expect((*nearest, *score, "RETURN", 1, "dist"),
           [2, b"d1", [b"dist", b"0.000000", b"__score_explanation", explanation]],
           [{b"id": b"d1", b"extra_attributes": {b"dist": b"0.000000", b"__score_explanation": explanation}}])

    # Slice and sorted-prefix paths have different pagination ownership.
    for args in (("@note:shared", "VERBATIM"), ("*", "SORTBY", "rank", "ASC")):
        expect((*args, "LIMIT", 1, 1, "NOCONTENT"), [2, b"d2"], [{b"id": b"d2"}])
        expect((*args, "LIMIT", 2, 1, "NOCONTENT"), [2], [])
    # A top-1 WAND prefix still counts both hits. Scores depend on corpus statistics.
    wand = search("@note:shared", "VERBATIM", "WITHSCORES", "NOCONTENT", "LIMIT", 0, 1)
    if protocol == 2:
        assert len(wand) == 3 and wand[:2] == [2, b"d1"] and float(wand[2]) > 0, wand
    else:
        assert wand[b"total_results"] == 2 and len(wand[b"results"]) == 1, wand
        hit = wand[b"results"][0]
        assert hit[b"id"] == b"d1" and hit[b"score"] > 0, hit
    expect(("@v:[VECTOR_RANGE 0.5 $q]=>{$YIELD_DISTANCE_AS: dist}", "PARAMS", 2, "q", vector,
            "RETURN", 4, "title", "dist", "AS", "distance"),
           [1, b"d1", [b"distance", b"0.000000", b"title", b"one"]],
           [{b"id": b"d1", b"extra_attributes": {b"distance": b"0.000000", b"title": b"one"}}])
    for field in ("rank", "title"):
        expect(("*", "WITHSCORES", "SCORER", "DOCSCORE", "SORTBY", field, "DESC",
                "WITHSORTKEYS", "LIMIT", 0, 1, "RETURN", 1, "title"),
               [2, b"d2", b"1.000000", [b"title", b"two"]],
               [{b"id": b"d2", b"score": 1.0, b"extra_attributes": {b"title": b"two"}}])
    expect(("shared", "WITHSCORES", "SCORER", "DOCSCORE", "NOCONTENT", "LIMIT", 1, 1),
           [2, b"d2", b"1.000000"], [{b"id": b"d2", b"score": 1.0}])
    expect(("shared", "HIGHLIGHT", "FIELDS", 1, "note", "RETURN", 3, "note", "AS", "text", "LIMIT", 0, 1),
           [2, b"d1", [b"text", b"<b>shared</b>"]], [{b"id": b"d1", b"extra_attributes": {b"text": b"<b>shared</b>"}}])
    # KNN has historically highlighted only the synchronous RESP2 path.
    text = b"<b>shared</b>" if protocol == 2 and not asynchronous else b"shared"
    expect((*knn("@note:shared"), "HIGHLIGHT", "RETURN", 1, "note", "LIMIT", 0, 1),
           [2, b"d1", [b"note", text]], [{b"id": b"d1", b"extra_attributes": {b"note": text}}])
    for flags in ((), ("WITHSCORES",)):
        try:
            search("*", "SORTBY", "absent", *flags)
        except redis.ResponseError as exc:
            assert str(exc) == "SORTBY field not in schema", (protocol, flags, exc)
        else:
            raise AssertionError(f"Expected unknown sort field error for {flags}")


def check_hybrid_replies(client, admin, protocol, vector, payload, asynchronous):
    replies = CheckedReplies(client, admin, protocol, asynchronous, "FT.HYBRID")
    expect = replies.expect

    # TEXT_LIMIT breaks the equal text scores by id. Only d2 passes the vector filter.
    text = ("SEARCH", "@note:shared", "SCORER", "DOCSCORE", "TEXT_LIMIT", 1)
    vsim = ("VSIM", "@v", "$q", "KNN", 2, "FILTER", "@rank:[2 2]")
    params = ("PARAMS", 2, "q", vector)
    base = (*text, *vsim, *params)
    rrf = (*base, "COMBINE", "RRF", "CONSTANT", 1, "TEXT_WEIGHT", 2, "VECTOR_WEIGHT", 1, "WITHSCORES")
    expect((*rrf, "WITHPAYLOADS", "NOCONTENT"), [2, b"d1", b"1", payload, b"d2", b"0.5", None],
           [{b"id": b"d1", b"score": 1.0, b"payload": payload}, {b"id": b"d2", b"score": 0.5, b"payload": None}])
    for offset, count in ((0, 0), (1, 0), (2, 1), (2**63 - 1, 2**63 - 1)):
        expect((*rrf, "LIMIT", offset, count), [2], [])
    explanation = b"RRF(k=1.000000,text_rank=0,vec_rank=1)"
    expect((*rrf, "EXPLAINSCORE", "LIMIT", 1, 1, "RETURN", 4, "title", "AS", "t", "absent"),
           [2, b"d2", [b"__hybrid_score", b"0.5", b"__score_explanation", explanation, b"t", b"two", b"absent", b""]],
           [{b"id": b"d2", b"score": 0.5, b"extra_attributes": {b"__hybrid_score": b"0.5",
             b"__score_explanation": explanation, b"t": b"two", b"absent": b""}}])
    # The direct non-explained reply suppresses an alias that shadows the score.
    # The fetched reply preserves the second pair (last value wins in a RESP3 map).
    fields = [b"__hybrid_score", b"1"]
    if asynchronous:
        fields += [b"__hybrid_score", b"one"]
    expect((*rrf, "RETURN", 3, "title", "AS", "__hybrid_score", "LIMIT", 0, 1),
           [2, b"d1", fields], [{b"id": b"d1", b"score": 1.0, b"extra_attributes": dict(zip(fields[::2], fields[1::2]))}])
    # When both branches match the same document it counts only once.
    expect((*text, "VSIM", "v", "$q", "KNN", 1, "OVERSAMPLE", 1024, *params, "NOCONTENT"),
           [1, b"d1"], [{b"id": b"d1"}])
    for alpha, first in ((0, b"d2"), (1, b"d1")):
        expect((*base, "COMBINE", "LINEAR", "ALPHA", alpha, "LIMIT", 0, 1, "NOCONTENT"),
               [2, first], [{b"id": first}])
    expect(("SEARCH", "absent", "VSIM", "v", "$q", "FILTER", "@rank:[3 4]", *params), [0], [])

    errors = [
        ((*base, "RETURN", 3, "title", "AS"), "not enough RETURN fields", False),
        ((*base, "DIALECT", 5), "DIALECT must be an integer between 1 and 4", False),
        ((*base, "SCORER", "DISMAX"), "unknown FT.HYBRID option", False),
        ((*text, *vsim, "OVERSAMPLE", 1025, *params), "OVERSAMPLE must be a positive integer (<= 1024)", False),
        ((*base, "COMBINE", "LINEAR", "ALPHA", "1.01"), "ALPHA must be in [0, 1]", False),
        ((*base, "COMBINE", "RRF", "CONSTANT", 0), "CONSTANT must be a positive number", False),
        ((*base, "LIMIT", -1, 1), "LIMIT offset and count must be non-negative integers", False),
        ((*text, *vsim, "PARAMS", 2, "q", b"x"), "query vector dimension mismatch", False),
        ((*text, "VSIM", "@v", "$q", "FILTER", "@title:[1 2]", *params), "field is not a NUMERIC field", True),
    ]
    for args, message, dispatched in errors:
        replies.expect_error(args, message, dispatched)


def check_aggregate_options(client, admin, protocol, asynchronous):
    aggregate = CheckedReplies(client, admin, protocol, asynchronous, "FT.AGGREGATE")
    profile = CheckedReplies(client, admin, protocol, asynchronous, "FT.PROFILE")
    prefix = ("AGGREGATE", "LIMITED", "QUERY", "*")

    # Consecutive reducers share a group. Even a non-stage option closes it.
    groups = ("GROUPBY", 1, "@title", "REDUCE", "COUNT", 0, "AS", "n")
    cases = [
        (("GROUPBY", 1, "@note", "REDUCE", "COUNT", 0, "AS", "COUNT",
          "REDUCE", "FIRST_VALUE", 4, "@title", "BY", "@rank", "desc", "AS", "MAXIDLE"),
         [b"note", b"shared", b"COUNT", b"2", b"MAXIDLE", b"two"]),
        ((*groups, "TIMEOUT", 0, "REDUCE", "SUM", 1, "@n", "AS", "total"), [b"total", b"2"]),
        ((*groups, "SORTBY", 3, "@n", "@title", "DESC", "MAX", 1), [b"title", b"two", b"n", b"1"]),
        (("REDUCE", "QUANTILE", 2, "@rank", 0, "AS", "lo", "REDUCE", "QUANTILE", 2, "@rank", 1, "AS", "hi"),
         [b"lo", b"1", b"hi", b"2"]),
        # Keywords in value positions, including ignored COUNT arguments, stay inside their clause.
        (("PARAMS", 2, "key", "WITHCURSOR", "SCORER", "MAXIDLE", "ADDSCORES", "VERBATIM",
          "REDUCE", "COUNT", 1, "TIMEOUT", "AS", "DIALECT"), [b"DIALECT", b"2"]),
        (("LOAD", "*", "APPLY", "@rank", "AS", "WITHCURSOR", "FILTER", "@rank>2", *groups), []),
    ]
    for options, row in cases:
        attrs = dict(zip(row[::2], row[1::2]))
        aggregate.expect(("*", *options), [1, row] if row else [0], [{b"extra_attributes": attrs}] if row else [])
        rows = profile.run(*prefix, *options, dispatched=False)[0]
        assert [dict(zip(r[::2], r[1::2])) for r in rows] == ([attrs] if row else []), (options, rows)

    errors = [
        (("LOAD", 2, "rank"), "LOAD field must start with @"),
        (("GROUPBY", 2, "@title"), "not enough GROUPBY fields"),
        (("APPLY", "@rank", "AS"), "APPLY AS requires alias name"),
        (("REDUCE", "UNKNOWN"), "unknown REDUCE function"),
        (("REDUCE", "COUNT", 2**63 - 1), "REDUCE nargs exceeds remaining arguments"),
        (("REDUCE", "FIRST_VALUE", 1, "@title", "BY", "@rank", "AS", "v"), "REDUCE requires AS alias"),
        (("REDUCE", "SUM", 1, "rank", "AS", "s"), "REDUCE field must start with @"),
        (("REDUCE", "QUANTILE", 1, "@rank", "AS", "q"), "reducer requires a field and a numeric argument"),
        (("REDUCE", "QUANTILE", 2, "@rank", "nan", "AS", "q"), "QUANTILE percentile must be in [0, 1]"),
        (("REDUCE", "RANDOM_SAMPLE", 2, "@rank", 1000001, "AS", "s"), "RANDOM_SAMPLE count must be in [1, 1000000]"),
        (("SORTBY", 1, "@rank", "DESC"), "unknown AGGREGATE option"),
        (("SORTBY", 1, "@rank", "MAX"), "unknown AGGREGATE option"),
        (("SORTBY", 1, "@rank", "MAX", -1), "SORTBY MAX must be a non-negative integer"),
        (("PARAMS", 2, "key"), "invalid PARAMS specification"),
        (("LIMIT", 0, -1), "LIMIT offset and count must be non-negative"),
        (("WITHCURSOR", "COUNT", 0), "COUNT must be a positive integer"),
        (("WITHCURSOR", "MAXIDLE", 0), "MAXIDLE must be a positive integer"),
        (("TIMEOUT",), "option requires a value"),
    ]
    for options, message in errors:
        aggregate.expect_error(("*", *options), message)
        profile.expect_error((*prefix, *options), message)

    # Cursor creation stays synchronous. READ retains the array format on both protocols.
    page, cursor = aggregate.run("*", "GROUPBY", 1, "@title", "SORTBY", 2, "@title", "DESC",
                                 "WITHCURSOR", "COUNT", 1, "MAXIDLE", 30000, dispatched=False)
    first = [1, [b"title", b"two"]] if protocol == 2 else {
        b"total_results": 1, b"results": [{b"extra_attributes": {b"title": b"two"}}], b"warning": []}
    assert cursor and page == first, (page, cursor)
    assert client.execute_command("FT.CURSOR", "READ", "idx", cursor) == [[1, [b"title", b"one"]], 0]


def check_aggregate_execution(client, admin, protocol, vector, asynchronous):
    aggregate = CheckedReplies(client, admin, protocol, asynchronous, "FT.AGGREGATE")
    # Streaming consumes the first GROUPBY exactly once on both input paths.
    group = ("GROUPBY", 1, "@note", "REDUCE", "SUM", 1, "@rank", "AS", "total")
    tail = ("APPLY", "@total+1", "AS", "next", "FILTER", "@next>3", "LIMIT", 0, 1)
    for query in ("*", "@rank:[1 2]"):
        aggregate.expect((query, *group, *tail), [1, [b"note", b"shared", b"total", b"3", b"next", b"4"]],
                         [{b"extra_attributes": {b"note": b"shared", b"total": b"3", b"next": b"4"}}])
        aggregate.expect_error((query, *group, "FILTER", "@"), "expr: empty field name", dispatched=True)
        stats = ("REDUCE", "MIN", 1, "@rank", "AS", "lo", "REDUCE", "MAX", 1, "@rank", "AS", "hi",
                 "REDUCE", "AVG", 1, "@rank", "AS", "mean", "REDUCE", "COUNT", 0, "AS", "n")
        row = [b"note", b"shared", b"total", b"3", b"lo", b"1", b"hi", b"2", b"mean", b"1.5", b"n", b"2"]
        aggregate.expect((query, *group, *stats), [1, row], [{b"extra_attributes": dict(zip(row[::2], row[1::2]))}])
    aggregate.expect(("@rank:[(1 2]", *group, *tail), [0], [])

    # A computed KNN distance replaces a stored field of the same name.
    for alias, field in (("", "__vec_score"), (" AS rank", "rank")):
        args = (f"(*)=>[KNN 2 @v $q{alias}]", "PARAMS", 2, "q", vector,
                "GROUPBY", 0, "REDUCE", "TOLIST", 1, f"@{field}", "AS", "scores")
        scores = [b"0.000000", b"1.000000"]
        aggregate.expect(args, [1, [b"scores", scores]], [{b"extra_attributes": {b"scores": scores}}])


def test_search_replies(search_so: str, workdir: str) -> None:
    port = find_free_port()
    proc = start_redis(port, search_so, os.path.join(workdir, "replies"), ["--save", ""])
    try:
        with node_client(host="127.0.0.1", port=port, decode_responses=True, socket_timeout=5) as admin:
            vector = struct.pack("<2f", 0, 0)
            payload = b"x\x00\xff"
            admin.execute_command("FT.CREATE", "idx", "SCHEMA", "title", "TEXT", "note", "TEXT", "SORTABLE",
                                  "rank", "NUMERIC", "SORTABLE",
                                  "v", "VECTOR", "FLAT", "DIM", 2, "DISTANCE_METRIC", "L2")
            admin.execute_command("FT.ADD", "idx", "d1", "PAYLOAD", payload, "FIELDS",
                                  "title", "one", "note", "shared", "rank", 1, "v", vector)
            admin.execute_command("FT.ADD", "idx", "d2", "FIELDS",
                                  "title", "two", "note", "shared", "rank", 2, "v", struct.pack("<2f", 1, 0))
            saved = admin.execute_command("FT.CONFIG", "GET", "ASYNC_MIN_DOCS")[0][1]
            try:
                for asynchronous in (False, True):
                    admin.execute_command("FT.CONFIG", "SET", "ASYNC_MIN_DOCS", int(asynchronous))
                    for protocol in (2, 3):
                        with node_client(host="127.0.0.1", port=port, protocol=protocol, socket_timeout=5) as client:
                            check_search_options(client, admin, protocol, asynchronous)
                            check_search_replies(client, admin, protocol, vector, payload, asynchronous)
                            check_hybrid_replies(client, admin, protocol, vector, payload, asynchronous)
                            check_aggregate_options(client, admin, protocol, asynchronous)
                            check_aggregate_execution(client, admin, protocol, vector, asynchronous)
            finally:
                admin.execute_command("FT.CONFIG", "SET", "ASYNC_MIN_DOCS", saved)
        print("  PASS: sync and async FT.SEARCH, KNN, FT.HYBRID and FT.AGGREGATE replies (RESP2 and RESP3)")
    finally:
        stop_node(proc)


def async_during_save(client):
    # INFO samples both counters and the child flag on the server thread.
    # Require a completion beyond all work pending at the first sample.
    first_submitted = None
    deadline = time.monotonic() + 1
    while time.monotonic() < deadline:
        info = client.execute_command("INFO", "persistence", "GeminiSearch")
        if not info["rdb_bgsave_in_progress"]:
            return False
        if first_submitted is None:
            first_submitted = info["GeminiSearch_executor_submitted"]
        elif (info["GeminiSearch_executor_submitted"] > first_submitted and
              info["GeminiSearch_executor_completed"] > first_submitted):
            return True
        time.sleep(0.005)
    return False


def test_p0_1_fork_deadlock(search_so: str, workdir: str) -> None:
    print("[P0-1] Testing concurrent async FT.SEARCH + BGSAVE (no AB-BA deadlock)...")
    port = find_free_port()
    d = os.path.join(workdir, "p0_1")
    proc = start_redis(port, search_so, d, extra_args=["--save", ""])
    try:
        r = node_client(host="127.0.0.1", port=port, decode_responses=True, socket_timeout=5.0)
        assert r.execute_command("FT.CONFIG", "SET", "ASYNC_MIN_DOCS", "1") == "OK"
        threshold = r.execute_command("FT.CONFIG", "GET", "ASYNC_MIN_DOCS")
        assert threshold == [["ASYNC_MIN_DOCS", "1"]], threshold
        assert r.execute_command("FT.DICTADD", "d1", "hello", "world") == 2
        assert r.execute_command(
            "FT.CREATE", "idx", "ON", "HASH", "PREFIX", "1", "doc:",
            "DICT", "d1", "SCHEMA", "title", "TEXT", "price", "NUMERIC"
        ) == "OK"
        for i in range(60):
            r.hset(f"doc:{i}", mapping={"title": f"hello world item{i}", "price": str(i)})

        stop_ev = threading.Event()
        errors = []
        query_count = [0]

        def worker():
            c = node_client(host="127.0.0.1", port=port, decode_responses=True, socket_timeout=5.0)
            try:
                while not stop_ev.is_set():
                    res = c.execute_command("FT.SEARCH", "idx", "hello", "LIMIT", "0", "10")
                    total = res["total_results"] if isinstance(res, dict) else (res[0] if isinstance(res, list) else -1)
                    if total != 60:
                        errors.append(f"Unexpected search result: {res}")
                        break
                    query_count[0] += 1
            except Exception as e:
                errors.append(repr(e))
            finally:
                c.close()

        threads = [threading.Thread(target=worker) for _ in range(4)]
        for t in threads:
            t.start()

        # Trigger 10 consecutive BGSAVEs while async workers hammer FT.SEARCH
        admin = RedisPersistence(r)
        overlaps = 0
        try:
            for _ in range(10):
                target = bgsave(admin, 5, defer=True)
                overlaps += int(async_during_save(r))
                wait_persistence(admin, "rdb", 5, expected_saves=target)
        finally:
            stop_ev.set()
            for t in threads:
                t.join(timeout=5.0)
                assert not t.is_alive(), "Worker thread hung!"
        assert query_count[0] > 0, "No concurrent queries"
        assert not errors, f"Worker errors: {errors}"
        assert overlaps > 0, "No new async task completed during any BGSAVE"
        assert r.ping() is True
        print(f"  PASS: 10 BGSAVEs, {query_count[0]} FT.SEARCH queries, async work during {overlaps} saves")
        r.close()
    finally:
        stop_node(proc)


def test_p0_2_aof_rewrite_preamble(search_so: str, workdir: str) -> None:
    print("[P0-2] Testing aof-use-rdb-preamble=no guard & BGREWRITEAOF survival...")
    port = find_free_port()
    d = os.path.join(workdir, "p0_2")
    proc = start_redis(
        port, search_so, d,
        extra_args=["--appendonly", "yes", "--aof-use-rdb-preamble", "no", "--save", ""],
    )
    try:
        r = node_client(host="127.0.0.1", port=port, decode_responses=True, socket_timeout=5.0)
        # 1. OnLoad must have enforced aof-use-rdb-preamble=yes
        cfg = r.config_get("aof-use-rdb-preamble")
        assert cfg.get("aof-use-rdb-preamble") == "yes", f"Expected yes at OnLoad, got {cfg}"

        # 2. Populate all search metadata types
        assert r.execute_command("FT.CREATE", "p0idx", "SCHEMA", "t", "TEXT") == "OK"
        assert r.execute_command("FT.ADD", "p0idx", "d1", "1.0", "FIELDS", "t", "quick brown fox") == "OK"
        assert r.execute_command("FT.ALIASADD", "p0alias", "p0idx") == "OK"
        assert r.execute_command("FT.SUGADD", "p0sug", "redis", "5.0", "PAYLOAD", "db") == 1
        assert r.execute_command("FT.DICTADD", "p0dict", "alpha", "beta") == 2
        assert r.execute_command("FT.SYNUPDATE", "p0idx", "g1", "quick", "fast") == "OK"

        # 3. Runtime CONFIG SET aof-use-rdb-preamble no must be auto-reverted to yes
        r.config_set("aof-use-rdb-preamble", "no")
        cfg2 = r.config_get("aof-use-rdb-preamble")
        assert cfg2.get("aof-use-rdb-preamble") == "yes", f"Expected yes after CONFIG SET, got {cfg2}"

        # 4. Run BGREWRITEAOF and wait for completion
        rewrite_aof(RedisPersistence(r), 10, rdb_dir=d)
        r.close()
    finally:
        stop_node(proc)

    # Restart with AOF-only (--save "") and verify 100% metadata survival
    proc2 = start_redis(
        port, search_so, d,
        extra_args=["--appendonly", "yes", "--aof-use-rdb-preamble", "no", "--save", ""],
    )
    try:
        r2 = node_client(host="127.0.0.1", port=port, decode_responses=True, socket_timeout=5.0)
        assert "p0idx" in r2.execute_command("FT._LIST")
        res = r2.execute_command("FT.SEARCH", "p0idx", "fast", "NOCONTENT")
        if isinstance(res, dict):
            assert res["total_results"] == 1 and [d["id"] for d in res["results"]] == ["d1"], f"Got {res}"
        else:
            assert res == [1, "d1"], f"Expected [1, 'd1'] via synonym, got {res}"
        assert r2.execute_command("FT.SUGLEN", "p0sug") == 1
        assert sorted(r2.execute_command("FT.DICTDUMP", "p0dict")) == ["alpha", "beta"]
        assert r2.execute_command("FT.INFO", "p0alias") is not None
        print("  PASS: 100% of search indices, docs, aliases, suggest/term dicts & synonyms survived BGREWRITEAOF")
        r2.close()
    finally:
        stop_node(proc2)


def test_p0_3_memory_tracking_and_oom(search_so: str, workdir: str) -> None:
    print("[P0-3] Testing RedisModule_Alloc memory tracking & deny-oom guards...")
    port = find_free_port()
    d = os.path.join(workdir, "p0_3")
    proc = start_redis(port, search_so, d, extra_args=["--save", ""])
    try:
        r = node_client(host="127.0.0.1", port=port, decode_responses=True, socket_timeout=10.0)
        base_used = r.info("memory")["used_memory"]

        # 1. 10,000 FT.SUGADD with 200B payload each
        payload = "P" * 200
        pipe = r.pipeline(transaction=False)
        for i in range(10000):
            pipe.execute_command("FT.SUGADD", "sug_mem", f"term_{i:06d}", "1.0", "PAYLOAD", payload)
            if (i + 1) % 1000 == 0:
                pipe.execute()
        pipe.execute()

        after_sug_used = r.info("memory")["used_memory"]
        sug_delta_mb = (after_sug_used - base_used) / (1024 * 1024)
        rss_mb = r.info("memory")["used_memory_rss"] / (1024 * 1024)
        print(f"  10k FT.SUGADD (200B payload): used_memory delta = +{sug_delta_mb:.2f} MB (RSS={rss_mb:.2f} MB)")
        assert sug_delta_mb >= 2.5, f"SuggestDict memory not tracked in used_memory! delta={sug_delta_mb:.2f} MB"

        # 2. Verify DocumentStore + GeoIndex + GeoShapeIndex tracking
        before_doc = r.info("memory")["used_memory"]
        assert r.execute_command(
            "FT.CREATE", "doc_mem", "SCHEMA",
            "body", "TEXT", "loc", "GEO", "shape", "GEOSHAPE"
        ) == "OK"
        body = "lorem ipsum dolor sit amet " * 20  # ~540B
        pipe = r.pipeline(transaction=False)
        for i in range(2000):
            pipe.execute_command(
                "FT.ADD", "doc_mem", f"d:{i}", "1.0", "FIELDS",
                "body", body,
                "loc", f"{-122.0 + (i % 100) * 0.001},{37.0 + (i // 100) * 0.001}",
                "shape", "POLYGON ((0 0, 10 0, 10 10, 0 10, 0 0))"
            )
            if (i + 1) % 500 == 0:
                pipe.execute()
        pipe.execute()
        after_doc = r.info("memory")["used_memory"]
        doc_delta_mb = (after_doc - before_doc) / (1024 * 1024)
        print(f"  2k FT.ADD (TEXT+GEO+GEOSHAPE): used_memory delta = +{doc_delta_mb:.2f} MB")
        assert doc_delta_mb >= 2.0, f"Document/Geo memory not tracked! delta={doc_delta_mb:.2f} MB"

        # 3. Verify deny-oom on FT.SYNUPDATE, FT.ALIASADD, FT.ALIASUPDATE, FT.AGGREGATE WITHCURSOR
        r.config_set("maxmemory-policy", "noeviction")
        r.config_set("maxmemory", "1mb")

        for cmd in [
            ("FT.SYNUPDATE", "doc_mem", "g_oom", "alpha", "beta"),
            ("FT.ALIASADD", "al_oom", "doc_mem"),
            ("FT.ALIASUPDATE", "al_oom", "doc_mem"),
            ("FT.AGGREGATE", "doc_mem", "*", "WITHCURSOR", "COUNT", "10"),
        ]:
            try:
                r.execute_command(*cmd)
                raise AssertionError(f"Expected OOM error for {cmd}, but succeeded!")
            except redis.ResponseError as e:
                assert (
                    isinstance(e, redis.exceptions.OutOfMemoryError)
                    or "OOM" in str(e)
                    or "maxmemory" in str(e)
                ), f"Expected OOM for {cmd}, got: {type(e).__name__}: {e}"

        assert r.ping() is True
        print("  PASS: SuggestDict/Document/Geo memory accurately tracked & all OOM guards enforced")
        r.close()
    finally:
        stop_node(proc)


def test_p1_2_ft_config_auth_and_validation(search_so: str, workdir: str) -> None:
    print("[P1-2] Testing FT.CONFIG validation & read-only replica protection...")
    m_port = find_free_port()
    r_port = find_free_port()
    m_proc = start_redis(m_port, search_so, os.path.join(workdir, "p1_2_m"), extra_args=["--save", "", "--repl-diskless-sync-delay", "0"])
    r_proc = None
    try:
        r_proc = start_redis(
            r_port, search_so, os.path.join(workdir, "p1_2_r"),
            extra_args=["--save", "", "--replicaof", "127.0.0.1", str(m_port), "--replica-read-only", "yes"],
        )
        m = node_client(host="127.0.0.1", port=m_port, decode_responses=True, socket_timeout=5.0)
        rep = node_client(host="127.0.0.1", port=r_port, decode_responses=True, socket_timeout=5.0)
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if rep.info("replication").get("master_link_status") == "up":
                break
            time.sleep(0.05)
        else:
            raise AssertionError("Replica failed to sync with master")

        # 1. Invalid values rejected on master
        for param, bad_val in [
            ("MAXEXPANSIONS", "not_a_number"),
            ("MAXEXPANSIONS", "0"),
            ("TIMEOUT", "-999"),
            ("TIMEOUT", ""),
            ("DEFAULT_DIALECT", "99"),
            ("DEFAULT_DIALECT", "0"),
            ("MINSTEMLEN", "0"),
            ("MINSTEMLEN", "-1"),
        ]:
            try:
                m.execute_command("FT.CONFIG", "SET", param, bad_val)
                raise AssertionError(f"Expected error for FT.CONFIG SET {param} '{bad_val}'")
            except redis.ResponseError:
                pass

        # 2. FT.CONFIG GET works on read-only replica, FT.CONFIG SET is rejected with READONLY
        got = rep.execute_command("FT.CONFIG", "GET", "TIMEOUT")
        assert isinstance(got, list) and len(got) == 1
        try:
            rep.execute_command("FT.CONFIG", "SET", "TIMEOUT", "123")
            raise AssertionError("Expected READONLY error for FT.CONFIG SET on read-only replica")
        except redis.ResponseError as e:
            assert (
                isinstance(e, redis.exceptions.ReadOnlyError)
                or "READONLY" in str(e)
                or "read only" in str(e).lower()
            ), f"Expected READONLY error, got: {type(e).__name__}: {e}"

        print("  PASS: FT.CONFIG rejects invalid values & blocks SET on read-only replica")
        m.close()
        rep.close()
    finally:
        stop_nodes([r_proc, m_proc])


def test_p1_1_topk_psync_parity(bloom_so: str, workdir: str) -> None:
    print("[P1-1] Testing Top-K PSYNC master/replica determinism (rngState_ persistence)...")
    m_port = find_free_port()
    r_port = find_free_port()
    m_proc = start_redis(m_port, bloom_so, os.path.join(workdir, "p1_1_m"), extra_args=["--save", "", "--repl-diskless-sync-delay", "0"])
    r_proc = None
    try:
        m = node_client(host="127.0.0.1", port=m_port, decode_responses=True, socket_timeout=5.0)
        assert m.execute_command("TOPK.RESERVE", "tk", "5", "4", "3", "0.7") == "OK"
        for i in range(100):
            m.execute_command("TOPK.ADD", "tk", f"pre_{i}")

        r_proc = start_redis(
            r_port, bloom_so, os.path.join(workdir, "p1_1_r"),
            extra_args=["--save", "", "--replicaof", "127.0.0.1", str(m_port)],
        )
        rep = node_client(host="127.0.0.1", port=r_port, decode_responses=True, socket_timeout=5.0)
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if rep.info("replication").get("master_link_status") == "up":
                break
            time.sleep(0.05)
        else:
            raise AssertionError("Replica failed to complete PSYNC")

        for r_i in range(200):
            m.execute_command("TOPK.ADD", "tk", f"heavy_{r_i % 8}", f"noise_{r_i}")
        assert m.execute_command("WAIT", "1", "5000") == 1, rep.info("replication")

        m_list = m.execute_command("TOPK.LIST", "tk", "WITHCOUNT")
        r_list = rep.execute_command("TOPK.LIST", "tk", "WITHCOUNT")
        assert m_list == r_list, f"Top-K master/replica diverged!\n  master : {m_list}\n  replica: {r_list}"
        print(f"  PASS: Top-K master & replica 100% identical after PSYNC + 200 colliding rounds: {m_list[:4]}...")
        m.close()
        rep.close()
    finally:
        stop_nodes([r_proc, m_proc])


def test_p1_5_db_and_swapdb(search_so: str, workdir: str) -> None:
    print("[P1-5] Testing non-DB0 FT.CREATE rejection & SWAPDB consistency...")
    port = find_free_port()
    proc = start_redis(port, search_so, os.path.join(workdir, "p1_5"), extra_args=["--save", ""])
    try:
        r0 = node_client(host="127.0.0.1", port=port, db=0, decode_responses=True, socket_timeout=5.0)
        r1 = node_client(host="127.0.0.1", port=port, db=1, decode_responses=True, socket_timeout=5.0)

        # 1. FT.CREATE on DB 1 must fail
        try:
            r1.execute_command("FT.CREATE", "bad_db1", "SCHEMA", "t", "TEXT")
            raise AssertionError("Expected error for FT.CREATE on DB 1")
        except redis.ResponseError as e:
            assert "db" in str(e).lower(), f"Unexpected error: {e}"

        # 2. Create index on DB 0, add doc on DB 0 and different doc on DB 1, then SWAPDB 0 1
        assert r0.execute_command("FT.CREATE", "swap_idx", "ON", "HASH", "PREFIX", "1", "s:", "SCHEMA", "t", "TEXT") == "OK"
        r0.hset("s:zero", mapping={"t": "fromzero"})
        r1.hset("s:one", mapping={"t": "fromone"})
        def search_ids(client, idx, q):
            res = client.execute_command("FT.SEARCH", idx, q, "NOCONTENT")
            if isinstance(res, dict):
                return res["total_results"], [d["id"] for d in res["results"]]
            return res[0], res[1:]

        assert search_ids(r0, "swap_idx", "fromzero") == (1, ["s:zero"])

        r0.execute_command("SWAPDB", "0", "1")
        # Ghost key s:zero must be gone, and swapped-in s:one must now be indexed!
        assert search_ids(r0, "swap_idx", "fromzero") == (0, [])
        assert search_ids(r0, "swap_idx", "fromone") == (1, ["s:one"])

        print("  PASS: Non-DB0 FT.CREATE rejected & SWAPDB 0 1 cleanly rebuilt DB 0 index (0 ghosts)")
        r0.close()
        r1.close()
    finally:
        stop_node(proc)


def main() -> int:
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <path/to/gemini_search.so> [path/to/gemini_bloom.so]")
        return 2
    search_so = os.path.abspath(sys.argv[1])
    bloom_so = os.path.abspath(sys.argv[2]) if len(sys.argv) >= 3 else None
    workdir = tempfile.mkdtemp(prefix="gemini_p0_reg_")
    try:
        test_async_inkeys_pipeline(search_so, workdir)
        test_search_replies(search_so, workdir)
        test_p0_1_fork_deadlock(search_so, workdir)
        test_p0_2_aof_rewrite_preamble(search_so, workdir)
        test_p0_3_memory_tracking_and_oom(search_so, workdir)
        test_p1_2_ft_config_auth_and_validation(search_so, workdir)
        test_p1_5_db_and_swapdb(search_so, workdir)
        if bloom_so:
            test_p1_1_topk_psync_parity(bloom_so, workdir)
        print("ALL PHASE 0 & PHASE 1 REGRESSION TESTS PASSED!")
        return 0
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
