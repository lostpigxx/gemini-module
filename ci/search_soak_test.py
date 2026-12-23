#!/usr/bin/env python3
"""Soak test for gemini-search (Redis 7, zero external Python dependencies).

Usage:
    python3 ci/search_soak_test.py <path/to/gemini_search.so>

Environment variables:
    SOAK_DURATION_SEC   Test duration in seconds (default: 60)
    SOAK_INIT_DOCS      Initial hash doc count / keyspace scale (default: 500; e.g. 20000)
    SOAK_VEC_DOCS       Initial HNSW vector doc count (default: 200; e.g. 2000)
    SOAK_BGSAVE         Enable periodic BGSAVE + post-soak restart check ("1"/"0", default: "1")
    RESP_PROTOCOL       Force RESP protocol version ("2" or "3"); auto-detect if unset.
"""

from collections import Counter
import os
import random
import shutil
import socket
import struct
import sys
import tempfile
import time

from persistence import bgsave, wait_persistence
from search_checks import check_groups, check_hits
from soak_server import SoakServer
from soak_resp import RespError, read_bulk, resp_length, split_header


def search_total(res):
    if isinstance(res, dict):
        return int(res.get(b"total_results", res.get("total_results", 0)))
    return int(res[0])


TEXT_QUERIES = ("quick", "qui*", "quick brown", "@title:(quick -slow)", "redis search")


def track_title(matches, key, title):
    # The generated vocabulary has just two words with prefix qui. The
    # default English stemmer also matches quickly for the term quick.
    words = set(title.split())
    quick = bool(words & {"quick", "quickly"})
    predicates = (quick, quick, quick and "brown" in words,
                  quick and "slow" not in words, {"redis", "search"} <= words)
    for query, present in zip(TEXT_QUERIES, predicates):
        if present:
            matches[query].add(key)
        else:
            matches[query].discard(key)
    return title


def find_free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class RespClient:
    def __init__(self, host, port, timeout=60.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.f = self.sock.makefile("rb")

    def close(self):
        try:
            self.f.close()
        except Exception:
            pass
        try:
            self.sock.close()
        except Exception:
            pass

    @staticmethod
    def encode_cmd(*args):
        parts = [f"*{len(args)}\r\n".encode()]
        for a in args:
            b = a if isinstance(a, (bytes, bytearray)) else str(a).encode("utf-8")
            parts.append(f"${len(b)}\r\n".encode())
            parts.append(b)
            parts.append(b"\r\n")
        return b"".join(parts)

    def read_resp(self):
        line = self.f.readline()
        if not line:
            raise EOFError("Connection closed")
        if not line.endswith(b"\r\n"):
            raise EOFError("Incomplete RESP header")
        line = line[:-2]
        prefix, body = split_header(line)
        if prefix == b"+":
            return body.decode("utf-8", "replace")
        if prefix == b"-":
            raise RespError(body.decode("utf-8", "replace"))
        if prefix == b":":
            return int(body)
        if prefix == b",":
            return float(body)
        if prefix == b"_":
            return None
        if prefix == b"#":
            return body == b"t"
        if prefix in (b"$", b"="):
            return read_bulk(prefix, body, self.f.read)
        if prefix == b"*":
            n = resp_length(prefix, body)
            if n < 0:
                return None
            return [self.read_resp() for _ in range(n)]
        if prefix == b"%":
            n = resp_length(prefix, body)
            d = {}
            for _ in range(n):
                k = self.read_resp()
                v = self.read_resp()
                d[k] = v
            return d
        if prefix == b"~":
            n = resp_length(prefix, body)
            return [self.read_resp() for _ in range(n)]
        raise RuntimeError(f"Unsupported RESP prefix: {prefix!r} ({line!r})")

    def cmd(self, *args):
        self.sock.sendall(self.encode_cmd(*args))
        return self.read_resp()

    def pipeline_exec(self, commands):
        buf = b"".join(self.encode_cmd(*c) for c in commands)
        self.sock.sendall(buf)
        return [self.read_resp() for _ in range(len(commands))]

    def info_dict(self, section):
        raw = self.cmd("INFO", section)
        out = {}
        for ln in raw.splitlines():
            if ":" in ln and not ln.startswith("#"):
                k, v = ln.split(":", 1)
                out[k] = v
        return out


def start_redis(module_path, port, workdir):
    cmd = [
        (os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or os.environ.get("REDIS_SERVER") or "valkey-server"),
        "--port", str(port),
        "--dir", workdir,
        "--dbfilename", "soak.rdb",
        "--save", "",
        "--appendonly", "no",
        "--loglevel", "warning",
        "--loadmodule", os.path.abspath(module_path),
    ]
    return SoakServer(cmd, port, workdir, RespClient, 60, stop_timeout=10)


def negotiate_protocol(cli, requested):
    if requested not in ("auto", "2", "3"):
        raise ValueError(f"Unknown RESP_PROTOCOL={requested}")
    if requested == "2":
        return 2
    try:
        reply = cli.cmd("HELLO", "3")
    except RespError as exc:
        if requested != "auto" or "NOPROTO" not in str(exc):
            raise
        return 2
    if reply["proto"] != 3:
        raise RuntimeError(f"Expected RESP3, got {reply!r}")
    return 3


def vec_bytes(vals):
    return struct.pack(f"<{len(vals)}f", *vals)


def make_title(rng, vocab, words_per_doc):
    return " ".join(rng.choices(vocab, k=words_per_doc))


def main():
    if len(sys.argv) < 2:
        print("Usage: search_soak_test.py <gemini_search.so>", file=sys.stderr)
        sys.exit(2)

    module_path = sys.argv[1]
    duration = int(os.environ.get("SOAK_DURATION_SEC", "60"))
    init_docs = int(os.environ.get("SOAK_INIT_DOCS", "500"))
    vec_docs = int(os.environ.get("SOAK_VEC_DOCS", "200"))
    do_bgsave = os.environ.get("SOAK_BGSAVE", "1") != "0"
    keyspace_cap = max(init_docs, 500)
    words_per_doc = 16 if init_docs >= 5000 else 4
    workdir = tempfile.mkdtemp(prefix="search_soak_")
    port = find_free_port()
    server = None

    try:
        server = start_redis(module_path, port, workdir)
        cli = server.client
        proto = negotiate_protocol(cli, os.environ.get("RESP_PROTOCOL", "auto"))
        print(
            f"gemini-search soak test: duration={duration}s, init_docs={init_docs}, "
            f"vec_docs={vec_docs}, bgsave={do_bgsave}, protocol=RESP{proto}"
        )

        # 1. Create ON HASH index (TAG + NUMERIC SORTABLE + TEXT + GEO)
        cli.cmd(
            "FT.CREATE", "soak_hash", "ON", "HASH", "PREFIX", "1", "item:",
            "SCHEMA",
            "cat", "TAG",
            "price", "NUMERIC", "SORTABLE",
            "title", "TEXT",
            "loc", "GEO",
        )

        # 2. Create HNSW vector index
        cli.cmd(
            "FT.CREATE", "soak_vec",
            "SCHEMA",
            "tag", "TAG",
            "emb", "VECTOR", "HNSW", "DIM", "4", "DISTANCE_METRIC", "L2",
            "M", "8", "EF_CONSTRUCTION", "64",
        )

        rng = random.Random(2026)
        cats = ["alpha", "beta", "gamma", "delta"]
        core_words = [
            "quick", "quickly", "brown", "fox", "redis",
            "search", "engine", "slow", "vector", "geo",
        ]
        vocab = core_words + [f"w{i}" for i in range(300)]

        # A permanent match for each text query makes even small runs meaningful.
        matches = {query: set() for query in TEXT_QUERIES}
        control = "item:control"
        title = track_title(matches, control, "quick brown redis search")
        assert cli.cmd("HSET", control, "cat", "alpha", "price", 1, "title", title, "loc", "0,0") == 4
        expected_cats = {control: "alpha"}
        cat_counts = Counter(expected_cats.values())
        vec_keys = set()

        # Pipelined warm-up population
        t_warm = time.monotonic()
        batch = 500
        for base in range(0, init_docs, batch):
            cmds = []
            end = min(base + batch, init_docs)
            for i in range(base, end):
                cat = rng.choice(cats)
                key = f"item:{i}"
                cmds.append((
                    "HSET", key,
                    "cat", cat,
                    "price", str(rng.randint(1, 10000)),
                    "title", track_title(matches, key, make_title(rng, vocab, words_per_doc)),
                    "loc", f"{rng.uniform(-10, 10):.4f},{rng.uniform(-10, 10):.4f}",
                ))
                expected_cats[key] = cat
                cat_counts[cat] += 1
            cli.pipeline_exec(cmds)

        for base in range(0, vec_docs, 200):
            cmds = []
            end = min(base + 200, vec_docs)
            for i in range(base, end):
                v = [rng.random() for _ in range(4)]
                doc_id = f"v:{i}"
                cmds.append((
                    "FT.ADD", "soak_vec", doc_id, "1.0", "FIELDS",
                    "tag", rng.choice(cats), "emb", vec_bytes(v),
                ))
                vec_keys.add(doc_id)
            cli.pipeline_exec(cmds)

        warm_s = time.monotonic() - t_warm
        mi_start = cli.info_dict("memory")
        mem_start = int(mi_start["used_memory"])
        rss_start = int(mi_start["used_memory_rss"])
        print(
            f"Warmup done in {warm_s:.2f}s — used_memory={mem_start/1048576:.2f} MB, "
            f"rss={rss_start/1048576:.2f} MB",
            flush=True,
        )

        ops = 0
        checks = 0
        bgsaves = 0
        expected_saves = None
        query_lat_ms = []
        soak_start = time.monotonic()
        deadline = soak_start + duration
        next_bgsave = soak_start + max(8.0, min(180.0, duration / 3.0))
        next_report = soak_start + 60.0

        while time.monotonic() < deadline:
            now = time.monotonic()
            if now >= next_report:
                mi_now = cli.info_dict("memory")
                u_mb = int(mi_now["used_memory"]) / 1048576.0
                r_mb = int(mi_now["used_memory_rss"]) / 1048576.0
                d_mb = (int(mi_now["used_memory"]) - mem_start) / 1048576.0
                cur_p50 = cur_p95 = 0.0
                if query_lat_ms:
                    s_lat = sorted(query_lat_ms[-2000:])
                    cur_p50 = s_lat[len(s_lat) // 2]
                    cur_p95 = s_lat[int(len(s_lat) * 0.95)]
                print(
                    f"[t={int(now - soak_start):4d}s] ops={ops} checks={checks} bgsaves={bgsaves} "
                    f"live={len(expected_cats)} vec={len(vec_keys)} "
                    f"used={u_mb:.2f}MB ({d_mb:+.2f}MB) rss={r_mb:.2f}MB "
                    f"p50={cur_p50:.2f}ms p95={cur_p95:.2f}ms",
                    flush=True,
                )
                next_report = now + 60.0
            if do_bgsave and now >= next_bgsave:
                # Check the previous child's result before a new save can overwrite it.
                expected_saves = bgsave(cli, 60, defer=True, previous=expected_saves)
                bgsaves += 1
                next_bgsave = now + max(10.0, min(300.0, duration / 3.0))

            action = rng.random()
            if action < 0.30:
                # Upsert hash doc (churn within bounded keyspace)
                idx = rng.randint(0, keyspace_cap - 1)
                key = f"item:{idx}"
                cat = rng.choice(cats)
                cli.cmd(
                    "HSET", key,
                    "cat", cat,
                    "price", str(rng.randint(1, 10000)),
                    "title", track_title(matches, key, make_title(rng, vocab, words_per_doc)),
                    "loc", f"{rng.uniform(-10, 10):.4f},{rng.uniform(-10, 10):.4f}",
                )
                old_cat = expected_cats.get(key)
                if old_cat is not None:
                    cat_counts[old_cat] -= 1
                expected_cats[key] = cat
                cat_counts[cat] += 1
            elif action < 0.38 and expected_cats:
                # Delete hash doc via UNLINK or FT.DEL (verifying return 1 + underlying key deletion)
                idx = rng.randint(0, keyspace_cap - 1)
                key = f"item:{idx}"
                if key in expected_cats:
                    track_title(matches, key, "")
                    old_cat = expected_cats.pop(key)
                    cat_counts[old_cat] -= 1
                    if rng.random() < 0.5:
                        cli.cmd("UNLINK", key)
                    else:
                        dres = cli.cmd("FT.DEL", "soak_hash", key)
                        if int(dres) != 1:
                            raise AssertionError(f"FT.DEL {key} expected 1, got {dres}")
                        if int(cli.cmd("EXISTS", key)) != 0:
                            raise AssertionError(f"FT.DEL {key} did not delete underlying key")
                        checks += 1
            elif action < 0.46:
                # HNSW upsert/delete
                vid = f"v:{rng.randint(0, max(vec_docs * 2, 200) - 1)}"
                if vid in vec_keys and rng.random() < 0.3:
                    dres = cli.cmd("FT.DEL", "soak_vec", vid)
                    if int(dres) != 1:
                        raise AssertionError(f"FT.DEL soak_vec {vid} expected 1, got {dres}")
                    vec_keys.remove(vid)
                else:
                    v = [rng.random() for _ in range(4)]
                    cli.cmd(
                        "FT.ADD", "soak_vec", vid, "1.0", "FIELDS",
                        "tag", rng.choice(cats), "emb", vec_bytes(v),
                    )
                    vec_keys.add(vid)
            elif action < 0.62:
                # FT.SEARCH TAG with PARAMS + LIMIT 0 10 (exact total count oracle!)
                cat = rng.choice(cats)
                ts = time.perf_counter()
                res = cli.cmd(
                    "FT.SEARCH", "soak_hash", "@cat:{$c}",
                    "PARAMS", "2", "c", cat, "NOCONTENT", "LIMIT", "0", "10",
                )
                query_lat_ms.append((time.perf_counter() - ts) * 1000.0)
                expected_count = cat_counts[cat]
                if search_total(res) != expected_count:
                    raise AssertionError(
                        f"TAG count mismatch for {cat}: got {search_total(res)}, expected {expected_count}"
                    )
                ids = [row["id"] for row in res["results"]] if isinstance(res, dict) else res[1:]
                assert len(set(ids)) == len(ids) == min(10, expected_count), ids
                assert all(expected_cats[k] == cat for k in ids), (cat, ids)
                checks += 1
            elif action < 0.78:
                sub = rng.randint(0, 5)
                ts = time.perf_counter()
                if sub == 5:
                    res = cli.cmd("FT.SEARCH", "soak_hash", "*", "SORTBY", "price", "ASC", "NOCONTENT",
                                  "LIMIT", "0", "10")
                    check_hits(res, expected_cats, 10)
                else:
                    query = TEXT_QUERIES[sub]
                    scored = query == "redis search"
                    limit = 5 if scored else 10
                    options = ["WITHSCORES"] if scored else []
                    if sub != 0:  # Also exercise the default LIMIT.
                        options.extend(["LIMIT", "0", str(limit)])
                    res = cli.cmd("FT.SEARCH", "soak_hash", query, "NOCONTENT", *options)
                    check_hits(res, matches[query], limit, withscores=scored)
                query_lat_ms.append((time.perf_counter() - ts) * 1000.0)
                checks += 1
            elif action < 0.86:
                # FT.AGGREGATE with cursor + full drain (verifying leading row_count)
                res = cli.cmd(
                    "FT.AGGREGATE", "soak_hash", "*",
                    "GROUPBY", "1", "@cat", "REDUCE", "COUNT", "0", "AS", "cnt",
                    "WITHCURSOR", "COUNT", "2", "MAXIDLE", "5000",
                )
                check_groups(res, cat_counts, lambda cid: cli.cmd(
                    "FT.CURSOR", "READ", "soak_hash", str(cid), "COUNT", "2"))
                checks += 1
            elif action < 0.94 and vec_keys:
                # HNSW KNN query
                q = vec_bytes([rng.random() for _ in range(4)])
                ts = time.perf_counter()
                res = cli.cmd(
                    "FT.SEARCH", "soak_vec", "*=>[KNN 5 @emb $q]",
                    "PARAMS", "2", "q", q, "NOCONTENT",
                )
                query_lat_ms.append((time.perf_counter() - ts) * 1000.0)
                check_hits(res, vec_keys, 5, knn=True)
                checks += 1
            else:
                # FT.PROFILE + FT.INFO
                cli.cmd("FT.PROFILE", "soak_hash", "SEARCH", "QUERY", "*", "LIMIT", "0", "5")
                info = cli.cmd("FT.INFO", "soak_hash")
                if not info:
                    raise AssertionError(f"Invalid FT.INFO: {info}")
                checks += 1

            ops += 1

        if do_bgsave:
            wait_persistence(cli, "rdb", 60, expected_saves=expected_saves)

        # Final ground-truth check before restart
        total_res = cli.cmd("FT.SEARCH", "soak_hash", "*", "LIMIT", "0", "0")
        if search_total(total_res) != len(expected_cats):
            raise AssertionError(
                f"Final doc count mismatch: got {search_total(total_res)}, expected {len(expected_cats)}"
            )
        for cat in cats:
            cres = cli.cmd("FT.SEARCH", "soak_hash", f"@cat:{{{cat}}}", "LIMIT", "0", "0")
            if search_total(cres) != cat_counts[cat]:
                raise AssertionError(
                    f"Final TAG count mismatch for {cat}: got {search_total(cres)}, expected {cat_counts[cat]}"
                )

        mi_end = cli.info_dict("memory")
        mem_end = int(mi_end["used_memory"])
        rss_end = int(mi_end["used_memory_rss"])
        mem_growth_mb = (mem_end - mem_start) / (1024 * 1024)
        rss_growth_mb = (rss_end - rss_start) / (1024 * 1024)

        p50 = p95 = 0.0
        if query_lat_ms:
            query_lat_ms.sort()
            p50 = query_lat_ms[len(query_lat_ms) // 2]
            p95 = query_lat_ms[int(len(query_lat_ms) * 0.95)]

        # Optional SAVE + restart RDB persistence check
        restart_s = 0.0
        if do_bgsave:
            cli.cmd("SAVE")
            server.stop()
            t_rst = time.monotonic()
            server = start_redis(module_path, port, workdir)
            cli = server.client
            negotiate_protocol(cli, str(proto))
            restart_s = time.monotonic() - t_rst
            post_total = cli.cmd("FT.SEARCH", "soak_hash", "*", "LIMIT", "0", "0")
            if search_total(post_total) != len(expected_cats):
                raise AssertionError(
                    f"Post-restart doc count mismatch: got {search_total(post_total)}, expected {len(expected_cats)}"
                )
            for query in TEXT_QUERIES:
                res = cli.cmd("FT.SEARCH", "soak_hash", query, "NOCONTENT")
                check_hits(res, matches[query], 10)
            if vec_keys:
                q = vec_bytes([0.5, 0.5, 0.5, 0.5])
                vk = cli.cmd(
                    "FT.SEARCH", "soak_vec", "*=>[KNN 5 @emb $q]",
                    "PARAMS", "2", "q", q, "NOCONTENT",
                )
                check_hits(vk, vec_keys, 5, knn=True)

        max_growth = max(16.0, init_docs * 0.002)
        if mem_growth_mb > max_growth:
            raise AssertionError(
                f"Excessive memory growth during soak: {mem_growth_mb:.2f} MB > {max_growth:.2f} MB"
            )

        server.stop()
        print(
            f"PASS: soak completed — ops={ops}, checks={checks}, bgsaves={bgsaves}, "
            f"live_docs={len(expected_cats)}, vec_docs={len(vec_keys)}, "
            f"query_p50={p50:.2f}ms, query_p95={p95:.2f}ms, restart={restart_s:.2f}s, "
            f"mem_delta={mem_growth_mb:+.2f} MB (end={mem_end/1048576:.2f} MB), "
            f"rss_delta={rss_growth_mb:+.2f} MB (end={rss_end/1048576:.2f} MB)"
        )
    finally:
        if server is not None and server.client is not None:
            server.abort()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    main()
