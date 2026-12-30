#!/usr/bin/env python3
"""
End-to-end client SDK compatibility test using official redis-py high-level APIs
(bf, cf, cms, topk, tdigest, json, ft) and gemini-bitmap (RB.*) across both RESP2 and RESP3.

Usage:
  python3 ci/sdk_compat_test.py [bloom.so] [json.so] [search.so] [bitmap.so]
"""

import json
import math
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import typing
from collections import Counter
from fractions import Fraction
from unittest.mock import patch

if not hasattr(typing, "Self"):
    typing.Self = typing.Any  # Python 3.10 compat for redis-py 8.x

import redis
from redis.commands.json.path import Path
from redis.commands.search.aggregation import AggregateRequest
from redis.commands.search import reducers
from redis.commands.search.field import (
    GeoField,
    NumericField,
    TagField,
    TextField,
    VectorField,
)
from redis.commands.search.index_definition import IndexDefinition, IndexType
from redis.commands.search.query import Query
from redis.commands.search.suggestion import Suggestion

from bitmap_commands import check_bitmap_commands
from json_limits import check_json_limits


def find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start_redis(port: int, modules: list[str], workdir: str, extra_args: tuple[str, ...] = ()) -> subprocess.Popen:
    cmd = [
        (os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or os.environ.get("REDIS_SERVER") or "valkey-server"),
        "--port", str(port),
        "--dir", workdir,
        "--dbfilename", "dump.rdb",
        "--save", "",
        "--loglevel", "warning",
    ]
    for m in modules:
        cmd.extend(["--loadmodule", os.path.abspath(m)])
    cmd.extend(extra_args)
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    deadline = time.time() + 10.0
    while time.time() < deadline:
        try:
            c = redis.Redis(host="127.0.0.1", port=port)
            if c.ping():
                c.close()
                return proc
        except Exception:
            time.sleep(0.1)
    proc.terminate()
    out, err = proc.communicate(timeout=5)
    raise RuntimeError(f"redis-server failed to start:\n{out.decode()}\n{err.decode()}")


def info_get(info, attr_name: str, *key_names: str):
    if hasattr(info, attr_name):
        return getattr(info, attr_name)
    if isinstance(info, dict):
        for k in key_names:
            if k in info:
                return info[k]
    raise AssertionError(f"Expected object/dict (not raw list) with {attr_name}/{key_names}, got {type(info).__name__}: {info!r}")


def test_bloom_sdk(r: redis.Redis) -> None:
    # 1. Bloom Filter
    bf = r.bf()
    assert bf.reserve("sdk:bf", 0.01, 1000) in (True, "OK", b"OK")
    assert bf.add("sdk:bf", "apple") == 1
    assert bf.add("sdk:bf", "apple") == 0
    assert bf.madd("sdk:bf", "banana", "cherry", "apple") == [1, 1, 0]
    assert bf.exists("sdk:bf", "apple") == 1
    assert bf.exists("sdk:bf", "missing") == 0
    assert bf.mexists("sdk:bf", "apple", "banana", "missing") == [1, 1, 0]
    assert bf.card("sdk:bf") == 3
    bf_info = bf.info("sdk:bf")
    assert int(info_get(bf_info, "insertedNum", "Number of items inserted")) == 3
    assert int(info_get(bf_info, "capacity", "Capacity")) >= 1000

    # SCANDUMP / LOADCHUNK round-trip
    it = 0
    while True:
        it, data = bf.scandump("sdk:bf", it)
        if it == 0:
            break
        bf.loadchunk("sdk:bf2", it, data)
    assert bf.mexists("sdk:bf2", "apple", "banana", "cherry", "missing") == [1, 1, 1, 0]

    # 2. Cuckoo Filter
    cf = r.cf()
    assert cf.reserve("sdk:cf", 1000) in (True, "OK", b"OK")
    assert cf.add("sdk:cf", "x") == 1
    assert cf.addnx("sdk:cf", "x") == 0
    assert cf.addnx("sdk:cf", "y") == 1
    assert cf.exists("sdk:cf", "x") == 1
    assert cf.mexists("sdk:cf", "x", "y", "z") == [1, 1, 0]
    assert cf.count("sdk:cf", "x") == 1
    assert cf.delete("sdk:cf", "x") == 1
    assert cf.exists("sdk:cf", "x") == 0
    cf_info = cf.info("sdk:cf")
    assert int(info_get(cf_info, "insertedNum", "Number of items inserted")) >= 1

    # 3. Count-Min Sketch
    cms = r.cms()
    assert cms.initbydim("sdk:cms1", 200, 5) in (True, "OK", b"OK")
    assert cms.initbydim("sdk:cms2", 200, 5) in (True, "OK", b"OK")
    assert cms.incrby("sdk:cms1", ["foo", "bar"], [3, 5]) == [3, 5]
    assert cms.incrby("sdk:cms2", ["foo", "baz"], [2, 7]) == [2, 7]
    assert cms.query("sdk:cms1", "foo", "bar", "none") == [3, 5, 0]
    assert cms.initbydim("sdk:cms_dst", 200, 5) in (True, "OK", b"OK")
    assert cms.merge("sdk:cms_dst", 2, ["sdk:cms1", "sdk:cms2"], [1, 2]) in (True, "OK", b"OK")
    assert cms.query("sdk:cms_dst", "foo", "bar", "baz") == [7, 5, 14]
    cms_info = cms.info("sdk:cms_dst")
    assert int(info_get(cms_info, "width", "width")) == 200
    assert int(info_get(cms_info, "depth", "depth")) == 5

    # 4. Top-K
    tk = r.topk()
    assert tk.reserve("sdk:tk", 3, 50, 4, 0.9) in (True, "OK", b"OK")
    tk.incrby("sdk:tk", ["hot", "warm", "cold", "tiny"], [100, 50, 20, 1])
    assert tk.query("sdk:tk", "hot", "warm", "tiny")[0] == 1
    counts = tk.count("sdk:tk", "hot", "warm")
    assert counts[0] >= 100 and counts[1] >= 50
    top_items = tk.list("sdk:tk")
    assert "hot" in [x.decode() if isinstance(x, bytes) else x for x in top_items]
    tk_info = tk.info("sdk:tk")
    assert int(info_get(tk_info, "k", "k")) == 3

    # 5. T-Digest
    td = r.tdigest()
    assert td.create("sdk:td", 100) in (True, "OK", b"OK")
    assert td.add("sdk:td", list(range(1, 101))) in (True, "OK", b"OK")
    q50 = td.quantile("sdk:td", 0.5)[0]
    assert 45.0 <= float(q50) <= 56.0, f"unexpected median {q50}"
    assert float(td.min("sdk:td")) == 1.0
    assert float(td.max("sdk:td")) == 100.0
    cdf_val = td.cdf("sdk:td", 50.0)[0]
    assert 0.4 <= float(cdf_val) <= 0.6
    tm = td.trimmed_mean("sdk:td", 0.1, 0.9)
    assert 45.0 <= float(tm) <= 56.0
    td_info = td.info("sdk:td")
    assert int(info_get(td_info, "compression", "Compression")) == 100


def test_tdigest_reads(raw: redis.Redis, protocol: int) -> None:
    # Use the raw client so redis-py command callbacks cannot hide a reply type change.
    run = raw.execute_command
    empty, pending, merged = "sdk:td:empty", "sdk:td:pending", "sdk:td:merged"
    run("TDIGEST.CREATE", empty)
    run("TDIGEST.CREATE", pending)
    run("TDIGEST.ADD", pending, 30, 10, 20)
    run("TDIGEST.MERGE", merged, 1, pending)
    raw.set("sdk:td:string", "not a sketch")

    cases = (
        ("QUANTILE", [0, 0.5, 1], [10, 20, 30], "invalid quantile"),
        ("CDF", ["-inf", 20, "+inf"], [0, 0.5, 1], "invalid value"),
        ("RANK", ["-inf", 10, "+inf"], [-1, 0, 3], "invalid value"),
        ("REVRANK", ["-inf", 10, "+inf"], [3, 2, -1], "invalid value"),
        ("BYRANK", [0, 2, 3], [10, 30, math.inf], "invalid rank"),
        ("BYREVRANK", [0, 2, 3], [30, 10, -math.inf], "invalid rank"),
    )

    def reject(message, *args):
        try:
            run(*args)
        except redis.ResponseError as exc:
            assert str(exc).startswith(message), (args, exc)
        else:
            raise AssertionError(f"Expected {message} for {args}")

    for key, buffered in ((empty, 0), (pending, 3), (merged, 0)):
        info = run("TDIGEST.INFO", key)
        fields = info if protocol == 3 else dict(zip(info[::2], info[1::2]))
        assert fields[b"Unmerged nodes"] == buffered, fields
        before = raw.dump(key)
        for op, inputs, expected, message in cases:
            command = "TDIGEST." + op
            integer = op in ("RANK", "REVRANK")
            wire_type = int if integer else (float if protocol == 3 else bytes)
            # Exercise both the inline buffer and its first heap-backed size.
            for count in (32, 33):
                args = (inputs * 11)[:count]
                result = run(command, key, *args)
                assert type(result) is list and len(result) == count, (command, key, result)
                for i, item in enumerate(result):
                    assert type(item) is wire_type, (protocol, command, key, item)
                    if key == empty:
                        assert (item == -2 if integer else math.isnan(float(item))), (command, item)
                    else:
                        assert float(item) == expected[i % len(expected)], (command, key, i, item)
            reject(message, command, key, *(inputs * 11), "nan")
        assert raw.dump(key) == before, f"Queries changed {key}"

    for op, _, _, _ in cases:
        command = "TDIGEST." + op
        reject("wrong number of arguments", command, "sdk:td:missing")
        reject("key does not exist", command, "sdk:td:missing", "bad")
        reject("WRONGTYPE", command, "sdk:td:string", "bad")
    reject("T-Digest: quantile should be in [0,1]", "TDIGEST.QUANTILE", pending, 0, "inf", "bad")
    for op in ("TDIGEST.BYRANK", "TDIGEST.BYREVRANK"):
        reject("invalid rank", op, pending, 1, "0.5")
        reject("T-Digest: rank needs to be non negative", op, pending, 0, -1, "bad")


def as_json_val(v):
    if isinstance(v, (str, bytes)):
        return json.loads(v)
    return v


def test_json_commands(r: redis.Redis, protocol: int) -> list[dict]:
    """Replay independent commands before r.json() installs response decoders."""
    fixture = os.path.join(os.path.dirname(__file__), "fixtures", "json_commands.jsonl")
    with open(fixture, encoding="utf-8") as f:
        cases = [json.loads(line) for line in f]
    case_count = 420
    if [case["id"] for case in cases] != list(range(1, case_count + 1)):
        raise AssertionError(f"{fixture}: expected consecutive case IDs 1 through {case_count}")
    if len({(case["initial"], tuple(case["argv"])) for case in cases}) != len(cases):
        raise AssertionError(f"{fixture}: duplicate command input")

    for case in cases:
        argv = case["argv"]
        label = f"RESP{protocol} JSON case {case['id']} {argv!r}"
        if r.execute_command("JSON.SET", "k", "$", case["initial"]) != "OK":
            raise AssertionError(f"{label}: failed to set initial document")
        try:
            actual = {"reply": r.execute_command(*argv)}
        except redis.ResponseError as exc:
            actual = {"error": str(exc)}
        # Failed writes must also leave the expected document behind.
        actual["after"] = r.execute_command("JSON.GET", "k")
        if argv[0] == "JSON.MGET" and r.exists("missing"):
            raise AssertionError(f"{label}: materialized a missing key")
        expected = case["expected"]
        # Python equates False with 0 and True with 1, even inside a list.
        if json.dumps(actual, sort_keys=True) != json.dumps(expected, sort_keys=True):
            raise AssertionError(f"{label}: expected {expected!r}, got {actual!r}")
        r.delete("k")
    print(f"  PASS: {len(cases)} gemini-json command cases [RESP{protocol}]")
    return cases


def check_json_coverage(r: redis.Redis, protocol: int, cases: list[dict], sdk: Counter) -> None:
    """List only checked command inputs. Exclude setup and state verification calls."""
    commands = set(r.execute_command("COMMAND LIST", "FILTERBY", "MODULE", "GeminiJSON"))
    covered = {case["argv"][0] for case in cases}
    if commands != covered or not sdk or not sdk.keys() <= commands:
        raise AssertionError(f"RESP{protocol} JSON coverage: missing={commands - covered}, "
                             f"unexpected={covered - commands}, SDK={sdk}")

    original = Counter()
    scenarios = {cmd: {"success": [], "miss": [], "error": []} for cmd in commands}
    for case in cases:
        cmd = case["argv"][0]
        if case["id"] <= 321:
            original[cmd] += 1
            continue
        scenario = case["scenario"]
        expected = case["expected"]
        if scenario == "miss":
            # MERGE reports a missing parent as an error. The distinct syntax
            # error case is still required. Neither can change this document.
            assert expected["after"] == case["initial"], case
            if cmd == "JSON.MERGE":
                assert expected["error"] == "path does not exist", case
            else:
                assert expected["reply"] in (None, 0, [], "[]", [None, None]), case
        else:
            assert ("error" in expected) == (scenario == "error"), case
        scenarios[cmd][scenario].append(str(case["id"]))

    print(f"GeminiJSON RESP{protocol} coverage ({len(commands)} commands)")
    print("| Command | First 321 (count) | Success IDs | Miss IDs | Error IDs | SDK calls |")
    print("|---|---:|---|---|---|---:|")
    for cmd in sorted(commands):
        row = scenarios[cmd]
        if not all(row.values()):
            raise AssertionError(f"RESP{protocol} missing JSON scenario for {cmd}: {row}")
        ids = " | ".join(", ".join(group) for group in row.values())
        print(f"| {cmd} | {original[cmd]} | {ids} | {sdk[cmd]} |")


def test_json_sdk(r: redis.Redis) -> None:
    j = r.json()
    doc = {
        "user": {"name": "Alice", "age": 30, "active": True},
        "tags": ["redis", "cpp"],
        "items": [{"id": 1, "price": 10}, {"id": 2, "price": 50}],
    }
    assert j.set("sdk:doc:1", "$", doc) in (True, "OK", b"OK")
    got = as_json_val(j.get("sdk:doc:1", "$"))
    assert isinstance(got, list) and got[0]["user"]["name"] == "Alice"

    assert as_json_val(j.numincrby("sdk:doc:1", "$.user.age", 5)) == [35]
    assert j.toggle("sdk:doc:1", "$.user.active") in ([0], [False])
    assert j.arrappend("sdk:doc:1", "$.tags", "search") == [3]
    assert j.arrlen("sdk:doc:1", "$.tags") == [3]
    assert j.arrindex("sdk:doc:1", "$.tags", "cpp") == [1]
    assert j.strappend("sdk:doc:1", " Smith", "$.user.name") == [11]
    assert j.strlen("sdk:doc:1", "$.user.name") == [11]
    assert sorted(j.objkeys("sdk:doc:1", "$.user")[0]) == ["active", "age", "name"]
    assert j.objlen("sdk:doc:1", "$.user") == [3]

    # Merge + MGET + filter
    assert j.merge("sdk:doc:1", "$.user", {"role": "admin"}) in (True, "OK", b"OK")
    assert as_json_val(j.get("sdk:doc:1", "$.user.role")) == ["admin"]
    assert j.set("sdk:doc:2", "$", {"user": {"name": "Bob"}}) in (True, "OK", b"OK")
    mget_res = [as_json_val(x) for x in j.mget(["sdk:doc:1", "sdk:doc:2"], "$.user.name")]
    assert mget_res == [["Alice Smith"], ["Bob"]]

    expensive = as_json_val(j.get("sdk:doc:1", "$.items[?(@.price > 20)].id"))
    assert expensive == [2]

    assert j.delete("sdk:doc:1", "$.user.role") == 1
    assert j.clear("sdk:doc:1", "$.tags") == 1
    assert j.arrlen("sdk:doc:1", "$.tags") == [0]


def search_total_and_ids(res) -> tuple[int, list[str]]:
    if hasattr(res, "total") and hasattr(res, "docs"):
        return int(res.total), [d.id for d in res.docs]
    if isinstance(res, dict):
        return int(res["total_results"]), [d["id"] for d in res["results"]]
    raise AssertionError(f"Expected Result or RESP3 dict (not raw list), got {type(res).__name__}: {res!r}")


def agg_row_count(res) -> int:
    if hasattr(res, "rows"):
        return len(res.rows)
    if isinstance(res, dict) and "results" in res:
        return len(res["results"])
    raise AssertionError(f"Expected AggregateResult or RESP3 dict (not raw list), got {type(res).__name__}: {res!r}")


def test_search_sdk(r: redis.Redis) -> None:
    # 1. ON HASH index with TEXT, TAG, NUMERIC, GEO, VECTOR (HNSW)
    ft = r.ft("sdk:idx")
    schema = (
        TextField("title", weight=2.0),
        TagField("cat"),
        NumericField("price", sortable=True),
        GeoField("loc"),
        VectorField(
            "vec",
            "HNSW",
            {
                "TYPE": "FLOAT32",
                "DIM": 4,
                "DISTANCE_METRIC": "COSINE",
            },
        ),
    )
    ft.create_index(
        schema,
        definition=IndexDefinition(prefix=["sdk:p:"], index_type=IndexType.HASH),
    )

    v1 = struct.pack("<4f", 1.0, 0.0, 0.0, 0.0)
    v2 = struct.pack("<4f", 0.0, 1.0, 0.0, 0.0)
    v3 = struct.pack("<4f", 0.9, 0.1, 0.0, 0.0)
    r.hset("sdk:p:1", mapping={"title": "fast redis search engine", "cat": "db,tech", "price": "100", "loc": "-122.4,37.7", "vec": v1})
    r.hset("sdk:p:2", mapping={"title": "modern vector database", "cat": "ai,db", "price": "250", "loc": "-122.41,37.71", "vec": v2})
    r.hset("sdk:p:3", mapping={"title": "redis fulltext engine", "cat": "db", "price": "50", "loc": "116.4,39.9", "vec": v3})

    # Basic text + sort + paging
    total, ids = search_total_and_ids(ft.search(Query("redis").sort_by("price", asc=True).paging(0, 10)))
    assert total == 2 and ids == ["sdk:p:3", "sdk:p:1"], f"got {total}, {ids}"

    # Tag + Numeric + Geo
    t_tag, id_tag = search_total_and_ids(ft.search(Query("@cat:{ai} @price:[200 300]")))
    assert t_tag == 1 and id_tag == ["sdk:p:2"]
    t_geo, _ = search_total_and_ids(ft.search(Query("@loc:[-122.4 37.7 5 km]")))
    assert t_geo == 2

    # KNN query via redis-py Query + query_params
    q_knn = (
        Query("*=>[KNN 2 @vec $qv AS score]")
        .return_fields("title", "score")
        .dialect(2)
    )
    t_knn, id_knn = search_total_and_ids(ft.search(q_knn, query_params={"qv": v1}))
    assert t_knn == 2 and id_knn[0] == "sdk:p:1"

    # Aggregation
    agg_req = (
        AggregateRequest("*")
        .group_by(["@cat"], reducers.count().alias("cnt"), reducers.avg("@price").alias("avg_p"))
        .sort_by("@avg_p", max=10)
    )
    assert agg_row_count(ft.aggregate(agg_req)) >= 2

    # Info, Tagvals, Aliases, Synonyms, Autocomplete
    info = ft.info()
    assert int(info_get(info, "num_docs", "num_docs")) == 3
    assert int(info_get(info, "indexing", "indexing")) == 0
    tags = ft.tagvals("cat")
    assert "db" in [t.decode() if isinstance(t, bytes) else t for t in tags]

    ft.aliasadd("sdk:alias")
    assert search_total_and_ids(r.ft("sdk:alias").search(Query("redis")))[0] == 2
    ft.aliasdel("sdk:alias")

    ft.sugadd("sdk:sug", Suggestion("redis search", 10.0))
    ft.sugadd("sdk:sug", Suggestion("redis json", 5.0))
    sugs = ft.sugget("sdk:sug", "red")
    assert len(sugs) == 2

    ft.synupdate("g1", False, "fast", "quick")
    assert search_total_and_ids(ft.search(Query("quick")))[0] == 1

    # 2. ON JSON index + redis-py json() integration
    ft_json = r.ft("sdk:jidx")
    ft_json.create_index(
        (
            TextField("$.title", as_name="title"),
            TagField("$.tags[*]", as_name="tags"),
            NumericField("$.prices[*]", as_name="prices"),
        ),
        definition=IndexDefinition(prefix=["sdk:j:"], index_type=IndexType.JSON),
    )
    r.json().set(
        "sdk:j:1",
        Path.root_path(),
        {"title": "json vector search", "tags": ["fast", "cpp"], "prices": [10, 99]},
    )
    jt, jids = search_total_and_ids(ft_json.search(Query("@tags:{cpp} @prices:[90 100]")))
    assert jt == 1 and jids == ["sdk:j:1"]

    ft.dropindex()
    ft_json.dropindex()


def test_bitmap_sdk(r: redis.Redis, r_raw: redis.Redis, protocol: int) -> None:
    u64_max = (1 << 64) - 1
    i64_max = (1 << 63) - 1
    i64_over = 1 << 63

    check_bitmap_commands(r)

    # 32-bit + 64-bit writes & unsigned 64-bit RESP boundary
    assert r.execute_command("RB.ADD", "sdk:rb:a", 1, 42, 1 << 32, i64_max, i64_over, u64_max) == 6
    assert r.execute_command("RB.CARD", "sdk:rb:a") == 6
    assert r.execute_command("RB.GET", "sdk:rb:a", 42) == 1
    assert r.execute_command("RB.GET", "sdk:rb:a", 99) == 0
    assert r.execute_command("RB.MGET", "sdk:rb:a", 1, 99, u64_max) == [1, 0, 1]
    assert r.execute_command("RB.MIN", "sdk:rb:a") == 1
    assert r.execute_command("RB.MAX", "sdk:rb:a") == str(u64_max)
    assert r.execute_command("RB.SELECT", "sdk:rb:a", 3) == i64_max
    assert r.execute_command("RB.SELECT", "sdk:rb:a", 4) == str(i64_over)
    assert r.execute_command("RB.RANK", "sdk:rb:a", i64_max) == 4

    # Range container + pagination + scan
    assert r.execute_command("RB.SETRANGE", "sdk:rb:b", 40, 5000) == 4961
    assert r.execute_command("RB.CARD", "sdk:rb:b") == 4961
    rng = r.execute_command("RB.RANGE", "sdk:rb:b", 40, 50, "LIMIT", 0, 5)
    assert rng == [40, 41, 42, 43, 44]
    cur, vals = r.execute_command("RB.SCAN", "sdk:rb:b", 40, "COUNT", 3)
    assert vals == [40, 41, 42] and cur == "43"

    # Zero-materialization SIMD analytics
    assert r.execute_command("RB.INTERSECTS", "sdk:rb:a", "sdk:rb:b") == 1
    assert r.execute_command("RB.OPCARD", "AND", "sdk:rb:a", "sdk:rb:b") == 1
    assert r.execute_command("RB.SUBSET", "sdk:rb:a", "sdk:rb:b") == 0
    jac = float(r.execute_command("RB.JACCARD", "sdk:rb:a", "sdk:rb:b"))
    assert abs(jac - (1.0 / (6 + 4961 - 1))) < 1e-6

    # Materialized set algebra
    assert r.execute_command("RB.OP", "AND", "sdk:rb:out", "sdk:rb:a", "sdk:rb:b") == 1
    assert r.execute_command("RB.MIN", "sdk:rb:out") == 42

    # RB.STAT: strict RESP3 Map vs RESP2 flat array
    stat = r.execute_command("RB.STAT", "sdk:rb:a")
    if protocol == 3:
        assert isinstance(stat, dict), f"Expected RESP3 dict from RB.STAT, got {type(stat).__name__}: {stat!r}"
        assert int(stat["cardinality"]) == 6
        assert int(stat["memory_bytes"]) > 0
    else:
        assert isinstance(stat, list)
        stat_map = dict(zip(stat[0::2], stat[1::2]))
        assert int(stat_map["cardinality"]) == 6

    # Binary RB.EXPORT / RB.IMPORT round-trip
    blob = r_raw.execute_command("RB.EXPORT", "sdk:rb:a")
    assert isinstance(blob, (bytes, bytearray)) and len(blob) > 0
    assert r_raw.execute_command("RB.IMPORT", "sdk:rb:imported", blob) in (True, "OK", b"OK")
    assert r.execute_command("RB.CARD", "sdk:rb:imported") == 6
    assert r.execute_command("RB.OPCARD", "SYMDIFF", "sdk:rb:a", "sdk:rb:imported") == 0

    # INFO GeminiBitmap section
    info_raw = r_raw.execute_command("INFO", "GeminiBitmap")
    info_text = info_raw.decode("utf-8", errors="replace") if isinstance(info_raw, (bytes, bytearray)) else str(info_raw)
    assert "geminibitmap_simd_backend:" in info_text.lower() or "simd_backend" in info_text.lower()


def test_timeseries_sdk(r: redis.Redis, protocol: int) -> None:
    ts = r.ts()
    ts.create(
        "sdk:ts:1",
        retention_msecs=60000,
        chunk_size=128,
        duplicate_policy="last",
        labels={"env": "prod", "region": "us", "metric": "cpu"},
    )
    ts.create(
        "sdk:ts:2",
        retention_msecs=60000,
        duplicate_policy="last",
        labels={"env": "prod", "region": "eu", "metric": "cpu"},
    )
    ts.create("sdk:ts:agg", labels={"env": "prod", "agg": "1s"})
    ts.createrule("sdk:ts:1", "sdk:ts:agg", aggregation_type="avg", bucket_size_msec=1000)

    assert ts.add("sdk:ts:1", 1000, 10.0) == 1000
    assert ts.add("sdk:ts:1", 1500, 30.0) == 1500
    assert ts.add("sdk:ts:1", 2100, 50.0) == 2100
    res_madd = ts.madd([("sdk:ts:2", 1000, 5.0), ("sdk:ts:2", 2000, 15.0)])
    assert res_madd == [1000, 2000], res_madd

    last = ts.get("sdk:ts:1")
    assert last[0] == 2100 and abs(float(last[1]) - 50.0) < 1e-6, last

    # Compaction rule flushed [1000, 2000) -> 20.0; LATEST shows [2000, 3000) -> 50.0
    agg_last = ts.get("sdk:ts:agg")
    assert agg_last[0] == 1000 and abs(float(agg_last[1]) - 20.0) < 1e-6, agg_last
    agg_latest = ts.get("sdk:ts:agg", latest=True)
    assert agg_latest[0] == 2000 and abs(float(agg_latest[1]) - 50.0) < 1e-6, agg_latest

    rng = ts.range("sdk:ts:1", 1000, 2500, aggregation_type="avg", bucket_size_msec=1000)
    assert len(rng) == 2 and abs(float(rng[0][1]) - 20.0) < 1e-6, rng

    rev = ts.revrange("sdk:ts:1", "-", "+", count=2)
    assert [x[0] for x in rev] == [2100, 1500], rev

    q = ts.queryindex(["metric=cpu", "env=prod"])
    assert sorted(q) == ["sdk:ts:1", "sdk:ts:2"], q

    # mget & mrange & mrevrange in BOTH RESP2 and RESP3
    mg = ts.mget(["metric=cpu"], with_labels=True)
    assert len(mg) == 2, mg
    mr = ts.mrange("-", "+", filters=["metric=cpu"], with_labels=True)
    assert len(mr) == 2, mr
    mrev = ts.mrevrange("-", "+", filters=["metric=cpu"], with_labels=True)
    assert len(mrev) == 2, mrev

    ts.incrby("sdk:ts:cnt", 5.0, timestamp=1000)
    ts.decrby("sdk:ts:cnt", 2.0, timestamp=2000)
    cnt = ts.get("sdk:ts:cnt")
    assert cnt[0] == 2000 and abs(float(cnt[1]) - 3.0) < 1e-6, cnt

    info = ts.info("sdk:ts:1")
    if isinstance(info, dict):
        assert info["totalSamples"] == 3, info
        assert info["duplicatePolicy"] == "last", info
    else:
        assert info.total_samples == 3, info
        assert info.duplicate_policy == "last", info

    ts.deleterule("sdk:ts:1", "sdk:ts:agg")
    assert ts.delete("sdk:ts:2", 1000, 1500) == 1
    ts.alter("sdk:ts:1", labels={"env": "stage"})
    assert ts.queryindex(["env=stage"]) == ["sdk:ts:1"]


def _as_map(val, protocol: int) -> dict:
    if protocol == 3:
        assert isinstance(val, dict), f"Expected RESP3 dict, got {type(val).__name__}: {val!r}"
        return val
    assert isinstance(val, list), f"Expected RESP2 list, got {type(val).__name__}: {val!r}"
    return dict(zip(val[0::2], val[1::2]))


def test_graph_sdk(r: redis.Redis, r_raw: redis.Redis, protocol: int) -> None:
    k = "sdk:graph:1"
    assert r.execute_command("G.NODE.SET", k, "alice", "LABELS", 1, "Person", "PROPS", 2, "name", "Alice", "age", 30) == 1
    assert r.execute_command("G.NODE.EXISTS", k, "alice") == 1
    node = _as_map(r.execute_command("G.NODE.GET", k, "alice"), protocol)
    assert node["id"] == "alice" and "Person" in node["labels"]

    e0 = r.execute_command("G.EDGE.ADD", k, "alice", "proj_a", "WORKS_ON", "VALID_FROM", 1000, "WEIGHT", "1.0", "AUTOCREATE")
    e1 = r.execute_command("G.EDGE.SUPERSEDE", k, e0, "alice", "proj_b", "WORKS_ON", "AT", 2000, "WEIGHT", "1.0", "AUTOCREATE")
    r.execute_command("G.EDGE.ADD", k, "proj_b", "svc_auth", "DEPENDS_ON", "WEIGHT", "1.0", "AUTOCREATE")
    r.execute_command("G.EDGE.ADD", k, "svc_auth", "db_pg", "DEPENDS_ON", "WEIGHT", "2.0", "AUTOCREATE")
    r.execute_command("G.EDGE.ADD", k, "proj_b", "db_pg", "DEPENDS_ON", "WEIGHT", "10.0", "AUTOCREATE")

    cur_nbrs = r.execute_command("G.NEIGHBORS", k, "alice", "DIR", "OUT")
    assert len(cur_nbrs) == 1 and _as_map(cur_nbrs[0], protocol)["node"] == "proj_b"
    hist_nbrs = r.execute_command("G.NEIGHBORS", k, "alice", "DIR", "OUT", "AT", 1500)
    assert len(hist_nbrs) == 1 and _as_map(hist_nbrs[0], protocol)["node"] == "proj_a"

    sub = _as_map(r.execute_command("G.SUBGRAPH", k, "SEEDS", 1, "alice", "DEPTH", 2, "DIR", "OUT"), protocol)
    assert len(sub["nodes"]) == 4 and int(sub["truncated"]) == 0

    sp = _as_map(r.execute_command("G.SHORTESTPATH", k, "proj_b", "db_pg", "WEIGHTED"), protocol)
    assert int(sp["found"]) == 1 and int(sp["length"]) == 2 and float(sp["total_weight"]) == 3.0

    ppr = r.execute_command("G.PPR", k, "SEEDS", 1, "alice", "1.0", "WEIGHTED_SEEDS", "ITER", 20, "TOPK", 5, "EXCLUDE_SEEDS")
    assert len(ppr) == 3 and _as_map(ppr[0], protocol)["node"] == "proj_b"

    ginfo = _as_map(r.execute_command("G.INFO", k), protocol)
    assert int(ginfo["active_edge_count"]) == 4 and int(ginfo["expired_edge_count"]) == 1
    assert int(ginfo["edge_count"]) == 5 and int(ginfo["memory_bytes"]) > 0

    info_raw = r_raw.execute_command("INFO", "GeminiGraph")
    info_text = info_raw.decode("utf-8", errors="replace") if isinstance(info_raw, (bytes, bytearray)) else str(info_raw)
    assert "GmGraph--" in info_text or "gmgraph--" in info_text.lower()


def check_rate_changes(r: redis.Redis, r_raw: redis.Redis, protocol: int) -> None:
    # Both rules start empty and recover one unit per period. Keep an exact
    # reference across changes, including a restore while the fast rate is active.
    def rules(period):
        return (("b", "TOKEN_BUCKET", "CAPACITY", 2, "REFILL", 1, "PERIOD", period),
                ("g", "GCRA", "LIMIT", 1, "PERIOD", period, "BURST", 2))

    for slow, fast, switch, duration in (
        (86_400_000, 1, 80_000, 1),
        (60_000, 1_000, 20_000, 1_000),
        (60_000, 1_000, 30_000, 1_000),
        (997, 31, 111, 17),
    ):
        key = f"sdk:rl:change:{switch}:{duration}"
        b, g = rules(slow)
        r.execute_command("RL.CREATE", key, "RULE", *b, "RULE", *g)
        costs = ("COST", "b", 2, "g", 2)
        initial = r.execute_command("RL.ACQUIRE", key, "NOW", 0, *costs)
        assert _as_map(initial, protocol)["allowed"] == 1
        for spec in rules(fast):
            r.execute_command("RL.RULE.SET", key, *spec, "NOW", switch)
        restored = key + ":copy"
        r_raw.restore(restored, 0, r_raw.dump(key))
        end = switch + duration
        for spec in rules(slow):
            r.execute_command("RL.RULE.SET", restored, *spec, "NOW", end)
        recovered = Fraction(switch, slow) + Fraction(duration, fast)
        ready = end + math.ceil((2 - recovered) * slow)
        for now, allowed in ((ready - 1, 0), (ready, 1)):
            reply = _as_map(r.execute_command("RL.ACQUIRE", restored, "NOW", now, *costs), protocol)
            assert reply["allowed"] == allowed, (restored, now, reply)
            assert reply["retry_after_ms"] == ready - now, (restored, now, reply)
            results = _as_map(reply["rules"], protocol)
            assert set(results) == {"b", "g"}, results
            for result in results.values():
                assert _as_map(result, protocol)["retry_after_ms"] == ready - now, (restored, now, reply)


def test_ratelimit_sdk(r: redis.Redis, r_raw: redis.Redis, protocol: int) -> None:
    check_rate_changes(r, r_raw, protocol)
    k = "sdk:rl:1"
    assert r.execute_command(
        "RL.CREATE", k,
        "RULE", "rpm", "GCRA", "LIMIT", 60, "PERIOD", 60000, "BURST", 5,
        "RULE", "tpm", "TOKEN_BUCKET", "CAPACITY", 10000, "REFILL", 10000, "PERIOD", 60000, "MAX_DEBT", 2000,
        "RULE", "win", "SLIDING_WINDOW", "LIMIT", 50, "PERIOD", 60000,
        "RULE", "conc", "CONCURRENCY", "LIMIT", 2, "DEFAULT_TTL", 10000,
    ) == "OK"

    acq = _as_map(
        r.execute_command("RL.ACQUIRE", k, "LEASE", "l1", "TTL", 10000, "NOW", 1000, "COST", "rpm", 1, "tpm", 4000, "win", 1, "conc", 1),
        protocol,
    )
    assert int(acq["allowed"]) == 1 and acq["lease_id"] == "l1"

    settle = _as_map(r.execute_command("RL.SETTLE", k, "l1", "NOW", 1000, "ACTUAL", "tpm", 1200), protocol)
    assert int(settle["settled"]) == 1 and settle["status"] == "settled"

    rlinfo = _as_map(r.execute_command("RL.INFO", k, "NOW", 1000), protocol)
    assert int(rlinfo["rule_count"]) == 4 and int(rlinfo["active_leases"]) == 0

    th = r.execute_command("RL.THROTTLE", "sdk:rl:fast", 10, 1000, 3, "COST", 1, "NOW", 1000)
    assert int(th[0]) == 1 and int(th[2]) == 2

    info_raw = r_raw.execute_command("INFO", "GeminiRateLimit")
    info_text = info_raw.decode("utf-8", errors="replace") if isinstance(info_raw, (bytes, bytearray)) else str(info_raw)
    assert "GmRLimit-" in info_text or "gmrlimit-" in info_text.lower()

    # A v1 limiter with its last rule deleted. Verify the fixture on a new
    # key, then try to finish an import after a hash acquired the name.
    payload = struct.pack("<4sHQII", b"GMRL", 1, 1, 0, 0)
    index = r.ft("sdk:rl:index")
    index.create_index((TextField("title"),),
                       definition=IndexDefinition(prefix=["sdk:rl:doc:"], index_type=IndexType.HASH))
    limiter, doc = "sdk:rl:doc:1", "sdk:rl:doc:2"
    assert r.execute_command("RL.LOADCHUNK", limiter, 0, 1, payload) == "OK"
    with r.client() as client:
        assert client.execute_command("RL.LOADCHUNK", doc, 0, 2, payload[:8]) == "OK"
        client.hset(doc, "title", "pending")
        try:
            client.execute_command("RL.LOADCHUNK", doc, 1, 2, payload[8:])
        except redis.ResponseError as exc:
            assert "WRONGTYPE" in str(exc), exc
        else:
            raise AssertionError("RL.LOADCHUNK replaced an indexed hash")
    assert r.hget(doc, "title") == "pending"
    assert search_total_and_ids(index.search(Query("pending"))) == (1, [doc])
    index.dropindex(delete_documents=True)
    assert not r.exists(doc) and r.type(limiter) == "GmRLimit-"


def test_queue_sdk(r: redis.Redis, r_raw: redis.Redis, protocol: int) -> None:
    k = "sdk:q:1"
    r1 = _as_map(r.execute_command("Q.ENQUEUE", k, "step_root", "ID", "root", "PRIORITY", 10, "LEASE_TTL", 30000), protocol)
    assert r1["id"] == "root" and r1["state"] == "READY"
    r2 = _as_map(r.execute_command("Q.ENQUEUE", k, "step_child", "ID", "child", "DEPENDS_ON", 1, "root"), protocol)
    assert r2["id"] == "child" and r2["state"] == "PENDING"

    dq = r.execute_command("Q.DEQUEUE", k, "WORKER", "sdk-w")
    assert len(dq) == 1
    j0 = _as_map(dq[0], protocol)
    assert j0["id"] == "root"

    ack = _as_map(r.execute_command("Q.ACK", k, "root", "LEASE", j0["lease_id"], "RESULT", "ok"), protocol)
    assert int(ack["ok"]) == 1 and int(ack["unblocked_ready"]) == 1

    qinfo = _as_map(r.execute_command("Q.INFO", k), protocol)
    assert int(qinfo["completed"]) == 1 and int(qinfo["ready"]) == 1

    info_raw = r_raw.execute_command("INFO", "GeminiQueue")
    info_text = info_raw.decode("utf-8", errors="replace") if isinstance(info_raw, (bytes, bytearray)) else str(info_raw)
    assert "GmQueue--" in info_text or "gmqueue--" in info_text.lower()


def test_crdt_sdk(r: redis.Redis, r_raw: redis.Redis, protocol: int) -> None:
    c = "sdk:crdt:counter"
    assert r.execute_command("CRDT.COUNTER.INCRBY", c, 10) == 10
    assert r.execute_command("CRDT.COUNTER.DECRBY", c, 3) == 7
    assert int(r.execute_command("CRDT.COUNTER.GET", c)) == 7
    big = "sdk:crdt:big"
    r.execute_command("CRDT.COUNTER.INCRBY", big, 2**63 - 1)
    # Values beyond int64 are a RESP3 big number or a RESP2 bulk string.
    assert int(r.execute_command("CRDT.COUNTER.INCRBY", big, 2**63 - 1)) == 2**64 - 2

    s = "sdk:crdt:set"
    assert r.execute_command("CRDT.SET.ADD", s, "a", "b", "c") == 3
    assert r.execute_command("CRDT.SET.REM", s, "b") == 1
    assert sorted(r.execute_command("CRDT.SET.MEMBERS", s)) == ["a", "c"]
    assert r.execute_command("CRDT.SET.ISMEMBER", s, "a") == 1
    assert r.execute_command("CRDT.SET.CARD", s) == 2

    assert r.execute_command("CRDT.LWW.SET", "sdk:crdt:lww", "v1") == "OK"
    assert r.execute_command("CRDT.LWW.GET", "sdk:crdt:lww") == "v1"
    assert r.execute_command("CRDT.LWW.GET", "sdk:crdt:missing") is None
    assert r.execute_command("CRDT.MVREG.SET", "sdk:crdt:mv", "x") == "OK"
    assert r.execute_command("CRDT.MVREG.GET", "sdk:crdt:mv") == ["x"]

    m = "sdk:crdt:map"
    assert r.execute_command("CRDT.MAP.SET", m, "f1", "v1", "f2", "v2") == 2
    assert int(r.execute_command("CRDT.MAP.INCRBY", m, "n", 5)) == 5
    assert _as_map(r.execute_command("CRDT.MAP.GETALL", m), protocol) == {"f1": "v1", "f2": "v2", "n": "5"}
    assert r.execute_command("CRDT.MAP.LEN", m) == 3

    # Binary sync payloads through the raw client: a full delta rebuilds a deleted key.
    ctx = r_raw.execute_command("CRDT.CONTEXT", s)
    assert isinstance(ctx, bytes) and ctx[:4] == b"GMCD"
    full = r_raw.execute_command("CRDT.DELTA", s)
    assert isinstance(full, bytes) and full[:4] == b"GMCD"
    assert r.delete(s) == 1
    merged = _as_map(r_raw.execute_command("CRDT.MERGE", s, full), protocol)
    assert int(merged[b"changed"]) == 1
    assert sorted(r.execute_command("CRDT.SET.MEMBERS", s)) == ["a", "c"]
    # A delta computed against a context the key no longer contains is rejected with CRDTSTALE.
    st = "sdk:crdt:stale"
    r.execute_command("CRDT.SET.ADD", st, "x")
    base = r_raw.execute_command("CRDT.CONTEXT", st)
    r.execute_command("CRDT.SET.ADD", st, "y")
    inc = r_raw.execute_command("CRDT.DELTA", st, "CONTEXT", base)
    assert r.delete(st) == 1
    try:
        r_raw.execute_command("CRDT.MERGE", st, inc)
        raise AssertionError("CRDT.MERGE of a stale delta was accepted")
    except redis.ResponseError as e:
        assert str(e).startswith("CRDTSTALE"), e
    assert r.execute_command("EXISTS", st) == 0

    # A copy keeps the object bound to the source key name: reads work, writes get CRDTKEY.
    assert r.execute_command("COPY", s, "sdk:crdt:copy") == 1
    assert sorted(r.execute_command("CRDT.SET.MEMBERS", "sdk:crdt:copy")) == ["a", "c"]
    try:
        r.execute_command("CRDT.SET.ADD", "sdk:crdt:copy", "z")
        raise AssertionError("write to a copied CRDT key was accepted")
    except redis.ResponseError as e:
        assert str(e).startswith("CRDTKEY"), e

    info = _as_map(r.execute_command("CRDT.INFO", m), protocol)
    assert info["type"] == "MAP" and int(info["values"]) == 3 and info["binding"] == "ok", info

    # V2 writer compaction (CRDT.COMPACT) returns a map in RESP3 / flat pairs in RESP2.
    cmp = _as_map(r.execute_command("CRDT.COMPACT", c), protocol)
    assert int(cmp["folded_gen"]) >= 1 and int(cmp["write_gen"]) >= int(cmp["folded_gen"]) + 1 \
        and int(cmp["writers_reclaimed"]) == 1, cmp
    assert int(r.execute_command("CRDT.COUNTER.GET", c)) == 7

    info_raw = r_raw.execute_command("INFO", "GeminiCRDT")
    info_text = info_raw.decode("utf-8", errors="replace") if isinstance(info_raw, (bytes, bytearray)) else str(info_raw)
    assert "GmCRDT---" in info_text


def run_protocol(port: int, protocol: int) -> None:
    if not __debug__:
        raise RuntimeError("SDK checks require Python assertions")
    print(f"\n--- Running redis-py {redis.__version__} SDK compat (RESP{protocol}) ---")
    r = redis.Redis(
        host="127.0.0.1",
        port=port,
        protocol=protocol,
        decode_responses=True,
        encoding_errors="replace",
    )
    r_raw = redis.Redis(
        host="127.0.0.1",
        port=port,
        protocol=protocol,
        decode_responses=False,
    )
    try:
        r.flushdb()
        test_bloom_sdk(r)
        test_tdigest_reads(r_raw, protocol)
        print(f"  PASS: gemini-bloom SDK (BF/CF/CMS/TopK/T-Digest) [RESP{protocol}]")
        cases = test_json_commands(r, protocol)
        check_json_limits(r, protocol)
        with patch.object(r, "execute_command", wraps=r.execute_command) as calls:
            test_json_sdk(r)
        check_json_coverage(r, protocol, cases, Counter(call.args[0] for call in calls.call_args_list))
        print(f"  PASS: gemini-json SDK (JSON.*) [RESP{protocol}]")
        test_search_sdk(r)
        print(f"  PASS: gemini-search SDK (FT.* ON HASH & ON JSON) [RESP{protocol}]")
        test_bitmap_sdk(r, r_raw, protocol)
        print(f"  PASS: gemini-bitmap SDK (RB.* 64-bit / SIMD / RESP3 Map) [RESP{protocol}]")
        test_timeseries_sdk(r, protocol)
        print(f"  PASS: gemini-timeseries SDK (TS.* Gorilla / Rules / Index) [RESP{protocol}]")
        test_graph_sdk(r, r_raw, protocol)
        print(f"  PASS: gemini-graph SDK (G.* Bi-Temporal / Subgraph / PPR / RESP3 Map) [RESP{protocol}]")
        test_ratelimit_sdk(r, r_raw, protocol)
        print(f"  PASS: gemini-ratelimit SDK (RL.* Composite / Settle / Throttle / RESP3 Map) [RESP{protocol}]")
        test_queue_sdk(r, r_raw, protocol)
        print(f"  PASS: gemini-queue SDK (Q.* Priority / DAG / Lease / RESP3 Map) [RESP{protocol}]")
        test_crdt_sdk(r, r_raw, protocol)
        print(f"  PASS: gemini-crdt SDK (CRDT.* Counter / Set / Register / Map / Delta-Merge) [RESP{protocol}]")
    finally:
        r_raw.close()
        r.close()


def main() -> int:
    bloom_so = sys.argv[1] if len(sys.argv) > 1 else "./build/gemini_bloom.so"
    json_so = sys.argv[2] if len(sys.argv) > 2 else "./build/gemini_json.so"
    search_so = sys.argv[3] if len(sys.argv) > 3 else "./build/gemini_search.so"
    bitmap_so = (
        sys.argv[4]
        if len(sys.argv) > 4
        else os.path.join(os.path.dirname(search_so) or "./build", "gemini_bitmap.so")
    )
    ts_so = (
        sys.argv[5]
        if len(sys.argv) > 5
        else os.path.join(os.path.dirname(search_so) or "./build", "gemini_timeseries.so")
    )
    graph_so = (
        sys.argv[6]
        if len(sys.argv) > 6
        else os.path.join(os.path.dirname(search_so) or "./build", "gemini_graph.so")
    )
    rl_so = (
        sys.argv[7]
        if len(sys.argv) > 7
        else os.path.join(os.path.dirname(search_so) or "./build", "gemini_ratelimit.so")
    )
    queue_so = (
        sys.argv[8]
        if len(sys.argv) > 8
        else os.path.join(os.path.dirname(search_so) or "./build", "gemini_queue.so")
    )
    crdt_so = (
        sys.argv[9]
        if len(sys.argv) > 9
        else os.path.join(os.path.dirname(search_so) or "./build", "gemini_crdt.so")
    )

    for p in (bloom_so, json_so, search_so, bitmap_so, ts_so, graph_so, rl_so, queue_so, crdt_so):
        if not os.path.exists(p):
            print(f"ERROR: module not found: {p}", file=sys.stderr)
            return 1

    port = find_free_port()
    workdir = tempfile.mkdtemp(prefix="gemini_sdk_compat_")
    proc = None
    try:
        # gemini-crdt accepts writes only on a server with a site identifier.
        proc = start_redis(port, [bloom_so, json_so, search_so, bitmap_so, ts_so, graph_so, rl_so, queue_so, crdt_so], workdir,
                           ("--GeminiCRDT.site-id", "sdk"))
        run_protocol(port, 2)
        run_protocol(port, 3)
        print("\nAll redis-py SDK compatibility tests PASSED (RESP2 & RESP3)!")
        return 0
    finally:
        if proc:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
