#!/usr/bin/env python3
"""Bi-Temporal AI Agent Memory & GraphRAG Demo (gemini-search + gemini-graph).

Demonstrates capabilities unique to running gemini-search and gemini-graph inside
the same Valkey 9.1.5 process:
  1. Multi-hop GraphRAG: FT.HYBRID (BM25 + HNSW RRF) -> G.PPR (WEIGHTED_SEEDS) -> G.SUBGRAPH
     vs. Pure Vector RAG (*=>[KNN ...]), showing how graph diffusion recovers 2-hop
     dependencies and architectural decisions invisible to vector similarity alone.
  2. Bi-Temporal Memory Evolution: G.EDGE.SUPERSEDE atomically replaces outdated facts
     while preserving full historical auditability (CURRENT vs. AT <timestamp>).
  3. Impact Path Tracing: G.SHORTESTPATH across current and historical topologies.

Zero external API keys or ML downloads required (uses deterministic 64D semantic topic
embeddings to model realistic vector similarity vs. multi-hop structural distance).

Usage:
  # Auto-start a local valkey-server with ./build/gemini_{search,graph}.so:
  python3 examples/agent_graphrag/demo.py --auto-start

  # Or connect to an already-running Valkey 9.1.5 server with both modules loaded:
  python3 examples/agent_graphrag/demo.py --host 127.0.0.1 --port 6379
"""

from __future__ import annotations

import argparse
import math
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

import redis

DIM = 64

# Concept axes for deterministic 64D unit embeddings (realistic semantic clustering:
# directly related docs share concept axes; 2-hop structural dependencies do not).
CONCEPT_GROUPS: dict[str, list[int]] = {
    "checkout":   [0, 1, 2, 3, 4, 5],
    "latency":    [4, 5, 6, 7, 8, 9],
    "outage":     [8, 9, 10, 11, 12],
    "billing":    [14, 15, 16, 17, 18],
    "payment":    [16, 17, 18, 19, 20],
    "ledger":     [22, 23, 24, 25, 26],
    "migration":  [26, 27, 28, 29, 30],
    "adr":        [28, 29, 30, 31, 32],
    "oncall":     [34, 35, 36, 37, 38],
    "region":     [40, 41, 42, 43, 44],
    "auth":       [46, 47, 48, 49, 50],
    "compliance": [52, 53, 54, 55, 56],
}


def embed_text(text: str) -> bytes:
    """Deterministic 64D L2-normalized embedding over semantic concept axes."""
    vec = [0.0] * DIM
    tokens = [t.strip(".,:;?!()[]{}\"'").lower() for t in text.split()]
    for tok in tokens:
        for concept, axes in CONCEPT_GROUPS.items():
            if concept in tok or tok in concept:
                for ax in axes:
                    vec[ax] += 1.0
        # Small deterministic lexical fingerprint in tail dims (56..63)
        h = sum((i + 1) * ord(c) for i, c in enumerate(tok)) % 8
        vec[56 + h] += 0.15
    norm = math.sqrt(sum(x * x for x in vec))
    if norm > 0.0:
        vec = [x / norm for x in vec]
    return struct.pack(f"<{DIM}f", *vec)


def to_str(val: Any) -> str:
    return val.decode("utf-8", errors="replace") if isinstance(val, bytes) else str(val)


def parse_kv_pairs(seq: Any) -> dict[str, Any]:
    if isinstance(seq, dict):
        return {to_str(k): v for k, v in seq.items()}
    if isinstance(seq, list):
        return {to_str(seq[i]): seq[i + 1] for i in range(0, len(seq) - 1, 2)}
    return {}


def parse_hybrid_results(raw: Any) -> list[tuple[str, float]]:
    """Parse FT.HYBRID reply (dict or RESP2 list) into [(doc_key, weight), ...]."""
    if isinstance(raw, dict):
        kv = parse_kv_pairs(raw)
        items = kv.get("results", [])
        out: list[tuple[str, float]] = []
        for rank, entry in enumerate(items):
            ekv = parse_kv_pairs(entry)
            doc_id = to_str(ekv.get("id", ekv.get("__key", "")))
            raw_score = ekv.get("score", ekv.get("__score"))
            score = float(to_str(raw_score)) if raw_score is not None else round(1.0 / (rank + 1), 4)
            if doc_id:
                out.append((doc_id, score))
        return out
    if not isinstance(raw, list):
        return []
    out = []
    if len(raw) >= 2 and to_str(raw[0]) == "total_results":
        kv = parse_kv_pairs(raw)
        for rank, entry in enumerate(kv.get("results", [])):
            ekv = parse_kv_pairs(entry)
            doc_id = to_str(ekv.get("id", ekv.get("__key", "")))
            raw_score = ekv.get("score", ekv.get("__score"))
            score = float(to_str(raw_score)) if raw_score is not None else round(1.0 / (rank + 1), 4)
            if doc_id:
                out.append((doc_id, score))
        return out
    i = 1
    while i < len(raw):
        doc_id = to_str(raw[i])
        score = 1.0
        i += 1
        if i < len(raw) and not isinstance(raw[i], list):
            try:
                score = float(to_str(raw[i]))
                i += 1
            except ValueError:
                pass
        if i < len(raw) and isinstance(raw[i], list):
            i += 1
        out.append((doc_id, score))
    return out


def parse_knn_results(raw: Any) -> list[str]:
    """Parse FT.SEARCH NOCONTENT reply (list or dict) -> [key1, ...]."""
    if isinstance(raw, dict):
        kv = parse_kv_pairs(raw)
        items = kv.get("results", [])
        out: list[str] = []
        for entry in items:
            if isinstance(entry, (dict, list)):
                ekv = parse_kv_pairs(entry)
                doc_id = to_str(ekv.get("id", ekv.get("__key", "")))
                if doc_id:
                    out.append(doc_id)
            else:
                out.append(to_str(entry))
        return out
    if not isinstance(raw, list) or len(raw) < 2:
        return []
    return [to_str(x) for x in raw[1:]]


def parse_ppr_results(raw: Any) -> list[tuple[str, float]]:
    """Parse G.PPR reply [{node, score}, ...] (RESP3 dicts or RESP2 flat KV lists)."""
    if not isinstance(raw, list):
        return []
    out: list[tuple[str, float]] = []
    for item in raw:
        if isinstance(item, (dict, list)):
            kv = parse_kv_pairs(item)
            if "node" in kv and "score" in kv:
                out.append((to_str(kv["node"]), float(to_str(kv["score"]))))
            elif isinstance(item, list) and len(item) >= 2:
                out.append((to_str(item[0]), float(to_str(item[1]))))
    return out


def find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start_local_redis(
    repo_root: Path, so_dir: Path | None = None, load_all_agent_modules: bool = True
) -> tuple[subprocess.Popen[bytes], int, tempfile.TemporaryDirectory[str]]:
    if so_dir is None:
        so_dir = repo_root / "build"
        if not (so_dir / "gemini_search.so").exists() and (repo_root / "build_linux" / "gemini_search.so").exists():
            so_dir = repo_root / "build_linux"
    mod_names = ["gemini_search.so", "gemini_graph.so"]
    if load_all_agent_modules:
        mod_names = ["gemini_ratelimit.so", "gemini_queue.so"] + mod_names
    mod_paths = [so_dir / name for name in mod_names]
    for p in mod_paths:
        if not p.exists():
            raise SystemExit(
                f"Module not found: {p}\n"
                "Build in Linux container first (e.g. gemini-module:valkey9)."
            )
    port = find_free_port()
    tmpdir = tempfile.TemporaryDirectory(prefix="gemini_agent_")
    server_bin = os.environ.get("VALKEY_SERVER_BIN") or os.environ.get("REDIS_SERVER_BIN") or "valkey-server"
    cmd = [
        server_bin,
        "--bind", "127.0.0.1",
        "--port", str(port),
        "--dir", tmpdir.name,
        "--save", "",
        "--appendonly", "no",
        "--loglevel", "warning",
    ]
    for p in mod_paths:
        cmd.extend(["--loadmodule", str(p)])
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    r = redis.Redis(host="127.0.0.1", port=port)
    for _ in range(100):
        try:
            if r.ping():
                return proc, port, tmpdir
        except Exception:
            time.sleep(0.05)
    proc.terminate()
    raise SystemExit("Failed to start local valkey-server with agent modules")


def seed_agent_memory(r: redis.Redis) -> dict[str, int]:
    """Populate both gemini-search (episodic memory docs) and gemini-graph (bi-temporal KG)."""
    r.flushdb()

    # 1. Create gemini-search index over agent episodic memory documents
    r.execute_command(
        "FT.CREATE", "mem_idx", "ON", "HASH", "PREFIX", "1", "mem:",
        "SCHEMA",
        "title", "TEXT", "WEIGHT", "2.0",
        "content", "TEXT",
        "entity_id", "TAG",
        "topic", "TAG",
        "vec", "VECTOR", "HNSW", "10",
        "TYPE", "FLOAT32", "DIM", str(DIM), "DISTANCE_METRIC", "COSINE",
        "M", "16", "EF_CONSTRUCTION", "100",
    )

    docs = [
        # Directly mention checkout / latency / outage (high vector similarity to the user query)
        (
            "mem:svc_checkout",
            "svc_checkout",
            "service",
            "Checkout API Service Runbook",
            "Checkout API handles cart submission. Checkout latency spikes during regional outage.",
        ),
        (
            "mem:inc_404",
            "inc_404",
            "incident",
            "INC-404: Checkout Latency Spike in US-East",
            "Checkout latency crossed 2.5s during US-East outage; traced to synchronous downstream calls.",
        ),
        (
            "mem:alice",
            "alice",
            "person",
            "Alice — Checkout Primary On-Call (Q1)",
            "Alice is on-call for checkout latency alerts and regional outage triage.",
        ),
        # 1-hop & 2-hop structural knowledge: intentionally does NOT mention 'checkout' or 'outage'
        (
            "mem:svc_billing",
            "svc_billing",
            "service",
            "Billing Core Engine",
            "Billing processes invoice settlement and card capture for internal services.",
        ),
        (
            "mem:svc_ledger",
            "svc_ledger",
            "service",
            "Double-Entry Ledger Service",
            "Ledger stores immutable accounting entries and reconciles financial balances.",
        ),
        (
            "mem:adr_012",
            "adr_012",
            "decision",
            "ADR-012: Async Settlement Cutover",
            "Architecture decision ADR-012 mandates migrating synchronous billing settlement onto async ledger queues.",
        ),
        (
            "mem:carol",
            "carol",
            "person",
            "Carol — Ledger & Settlement Owner",
            "Carol leads ledger reliability and owns ADR-012 settlement architecture.",
        ),
        (
            "mem:dave",
            "dave",
            "person",
            "Dave — Checkout Owner (Q2+)",
            "Dave took over checkout API operations and capacity planning in June.",
        ),
        (
            "mem:svc_auth",
            "svc_auth",
            "service",
            "Identity & Auth Service",
            "Auth issues OAuth2 tokens and enforces session compliance policies.",
        ),
    ]

    for key, entity_id, topic, title, content in docs:
        r.hset(
            key,
            mapping={
                "entity_id": entity_id,
                "topic": topic,
                "title": title,
                "content": content,
                "vec": embed_text(f"{title} {content}"),
            },
        )

    # 2. Build Bi-Temporal Knowledge Graph in gemini-graph (same Redis/Valkey instance!)
    T1 = 1767225600000  # 2026-01-01T00:00:00Z
    T1_MID = 1772323200000  # 2026-03-01T00:00:00Z (historical Q1 audit point)
    T2 = 1780272000000  # 2026-06-01T00:00:00Z (re-org & region migration)

    nodes = [
        ("svc_checkout", "Service", "Checkout API"),
        ("svc_billing", "Service", "Billing Engine"),
        ("svc_ledger", "Service", "Double-Entry Ledger"),
        ("svc_auth", "Service", "Auth Service"),
        ("inc_404", "Incident", "INC-404 Checkout Latency"),
        ("adr_012", "Decision", "ADR-012 Async Settlement"),
        ("alice", "Person", "Alice"),
        ("carol", "Person", "Carol"),
        ("dave", "Person", "Dave"),
        ("region_us_east", "Region", "us-east-1"),
        ("region_eu_west", "Region", "eu-west-1"),
    ]
    for nid, label, name in nodes:
        r.execute_command("G.NODE.SET", "kg:org", nid, "LABELS", "1", label, "PROPS", "1", "name", name)

    # Temporal edges valid from T1 (2026-01-01)
    edge_alice_checkout = int(
        r.execute_command(
            "G.EDGE.ADD", "kg:org", "alice", "svc_checkout", "OWNS",
            "WEIGHT", "1.0", "VALID_FROM", str(T1),
        )
    )
    r.execute_command(
        "G.EDGE.ADD", "kg:org", "inc_404", "svc_checkout", "AFFECTS",
        "WEIGHT", "1.0", "VALID_FROM", str(T1),
    )
    r.execute_command(
        "G.EDGE.ADD", "kg:org", "svc_checkout", "svc_billing", "DEPENDS_ON",
        "WEIGHT", "1.0", "VALID_FROM", str(T1),
    )
    r.execute_command(
        "G.EDGE.ADD", "kg:org", "svc_billing", "svc_ledger", "DEPENDS_ON",
        "WEIGHT", "1.0", "VALID_FROM", str(T1),
    )
    r.execute_command(
        "G.EDGE.ADD", "kg:org", "adr_012", "svc_billing", "GOVERNS",
        "WEIGHT", "1.0", "VALID_FROM", str(T1),
    )
    r.execute_command(
        "G.EDGE.ADD", "kg:org", "adr_012", "svc_ledger", "TARGETS",
        "WEIGHT", "1.0", "VALID_FROM", str(T1),
    )
    r.execute_command(
        "G.EDGE.ADD", "kg:org", "carol", "svc_ledger", "OWNS",
        "WEIGHT", "1.0", "VALID_FROM", str(T1),
    )
    r.execute_command(
        "G.EDGE.ADD", "kg:org", "carol", "adr_012", "AUTHORED",
        "WEIGHT", "1.0", "VALID_FROM", str(T1),
    )
    edge_billing_region = int(
        r.execute_command(
            "G.EDGE.ADD", "kg:org", "svc_billing", "region_us_east", "DEPLOYED_IN",
            "WEIGHT", "1.0", "VALID_FROM", str(T1),
        )
    )

    return {
        "T1": T1,
        "T1_MID": T1_MID,
        "T2": T2,
        "edge_alice_checkout": edge_alice_checkout,
        "edge_billing_region": edge_billing_region,
    }


def run_demo(r: redis.Redis) -> None:
    print("=" * 78)
    print("  gemini-module: Bi-Temporal AI Agent Memory & GraphRAG End-to-End Demo")
    print("  Engine: gemini-search (FT.HYBRID) + gemini-graph (G.PPR / G.EDGE.SUPERSEDE)")
    print("=" * 78)

    meta = seed_agent_memory(r)
    query_text = "checkout latency outage"
    qvec = embed_text(query_text)

    # Ground-truth evidence required to answer:
    # "Checkout latency spiked during the outage — what downstream dependency,
    #  migration ADR, and owner are involved?"
    gold_entities = {"svc_checkout", "inc_404", "svc_billing", "svc_ledger", "adr_012", "carol"}

    # ------------------------------------------------------------------
    # Scenario A: Pure Vector RAG vs. Gemini GraphRAG (FT.HYBRID + G.PPR)
    # ------------------------------------------------------------------
    print("\n[Scenario A] Multi-Hop Reasoning: Pure Vector RAG vs. Search + Graph PPR")
    print(f'  Agent Query: "{query_text}"')
    print("  Goal: Identify affected service, downstream billing/ledger chain, ADR-012 & owner.\n")

    # 1. Pure Vector KNN baseline
    t0 = time.perf_counter()
    vec_raw = r.execute_command(
        "FT.SEARCH", "mem_idx", "*=>[KNN 3 @vec $v]",
        "PARAMS", "2", "v", qvec, "NOCONTENT", "DIALECT", "2",
    )
    t_vec_ms = (time.perf_counter() - t0) * 1000.0
    vec_keys = parse_knn_results(vec_raw)
    vec_entities = [to_str(r.hget(k, "entity_id")) for k in vec_keys]
    vec_hits = set(vec_entities) & gold_entities

    # 2. Gemini GraphRAG: FT.HYBRID (BM25 + HNSW RRF) -> G.PPR (WEIGHTED_SEEDS) -> G.SUBGRAPH
    t1 = time.perf_counter()
    hyb_raw = r.execute_command(
        "FT.HYBRID", "mem_idx",
        "SEARCH", query_text,
        "VSIM", "@vec", "$v", "KNN", "3",
        "COMBINE", "RRF",
        "PARAMS", "2", "v", qvec,
        "LIMIT", "0", "3", "DIALECT", "2",
    )
    hyb_hits = parse_hybrid_results(hyb_raw)
    seeds: list[tuple[str, float]] = []
    for doc_key, score in hyb_hits:
        eid = to_str(r.hget(doc_key, "entity_id"))
        if eid and r.execute_command("G.NODE.EXISTS", "kg:org", eid):
            seeds.append((eid, max(score, 0.01)))

    # Feed FT.HYBRID seeds + RRF weights directly into G.PPR (same Redis process!)
    ppr_args: list[str] = ["G.PPR", "kg:org", "SEEDS", str(len(seeds))]
    for eid, w in seeds:
        ppr_args.extend([eid, f"{w:.6f}"])
    ppr_args.extend(["WEIGHTED_SEEDS", "DIR", "BOTH", "ITER", "20", "TOPK", "5", "EXCLUDE_SEEDS"])
    ppr_raw = r.execute_command(*ppr_args)
    ppr_ranked = parse_ppr_results(ppr_raw)

    # Extract compact 2-hop evidence subgraph for LLM prompt context
    seed_ids = [eid for eid, _ in seeds]
    sub_raw = r.execute_command(
        "G.SUBGRAPH", "kg:org", "SEEDS", str(len(seed_ids)), *seed_ids,
        "DEPTH", "2", "DIR", "BOTH", "MAX_NODES", "12", "MAX_EDGES", "20",
    )
    t_graphrag_ms = (time.perf_counter() - t1) * 1000.0

    graphrag_entities = [eid for eid, _ in seeds] + [nid for nid, _ in ppr_ranked]
    graphrag_hits = set(graphrag_entities) & gold_entities

    print(f"  1) Pure Vector RAG (KNN top-3)  [{t_vec_ms:.2f} ms]")
    print(f"     Retrieved entities : {vec_entities}")
    print(f"     Gold evidence hit  : {len(vec_hits)}/{len(gold_entities)}  (missed: {sorted(gold_entities - vec_hits)})")

    print(f"\n  2) Gemini GraphRAG (FT.HYBRID -> G.PPR -> G.SUBGRAPH)  [{t_graphrag_ms:.2f} ms]")
    print(f"     Hybrid seeds       : {[(e, round(w, 4)) for e, w in seeds]}")
    print(f"     G.PPR 2-hop ranked : {[(n, round(s, 4)) for n, s in ppr_ranked]}")
    print(f"     Gold evidence hit  : {len(graphrag_hits)}/{len(gold_entities)}  (recovered: {sorted(graphrag_hits - vec_hits)})")

    # Sanity assertions so demo doubles as a self-checking E2E test
    sub_kv = parse_kv_pairs(sub_raw)
    assert len(graphrag_hits) > len(vec_hits), "GraphRAG should beat pure Vector RAG on multi-hop recall"
    assert "svc_billing" in graphrag_hits and "adr_012" in graphrag_hits, "GraphRAG must recover 2-hop billing & ADR-012"
    assert len(sub_kv.get("nodes", [])) >= 6, f"G.SUBGRAPH should return >= 6 nodes, got {sub_kv}"

    # ------------------------------------------------------------------
    # Scenario B: Bi-Temporal Fact Evolution (G.EDGE.SUPERSEDE + AT <ts>)
    # ------------------------------------------------------------------
    print("\n[Scenario B] Bi-Temporal Memory Evolution (Zero Stale-Fact Hallucination)")
    print("  Event at 2026-06-01 (T2):")
    print("    - Dave replaces Alice as owner of svc_checkout (G.EDGE.SUPERSEDE)")
    print("    - svc_billing migrates from region_us_east -> region_eu_west (G.EDGE.SUPERSEDE)\n")

    t2 = str(meta["T2"])
    t1_mid = str(meta["T1_MID"])

    new_owner_edge = r.execute_command(
        "G.EDGE.SUPERSEDE", "kg:org", str(meta["edge_alice_checkout"]),
        "dave", "svc_checkout", "OWNS", "AT", t2,
    )
    new_region_edge = r.execute_command(
        "G.EDGE.SUPERSEDE", "kg:org", str(meta["edge_billing_region"]),
        "svc_billing", "region_eu_west", "DEPLOYED_IN", "AT", t2,
    )

    def neighbor_ids(node: str, direction: str, edge_type: str, at_clause: list[str]) -> list[str]:
        raw = r.execute_command(
            "G.NEIGHBORS", "kg:org", node, "DIR", direction, "TYPES", "1", edge_type, *at_clause
        )
        ids: list[str] = []
        if isinstance(raw, list):
            for entry in raw:
                if isinstance(entry, (list, dict)):
                    kv = parse_kv_pairs(entry)
                    if "node" in kv:
                        ids.append(to_str(kv["node"]))
                    elif isinstance(entry, list) and entry:
                        ids.append(to_str(entry[0]))
        return ids

    cur_owners = neighbor_ids("svc_checkout", "IN", "OWNS", [])
    hist_owners = neighbor_ids("svc_checkout", "IN", "OWNS", ["AT", t1_mid])
    cur_regions = neighbor_ids("svc_billing", "OUT", "DEPLOYED_IN", [])
    hist_regions = neighbor_ids("svc_billing", "OUT", "DEPLOYED_IN", ["AT", t1_mid])

    print(f"  Superseded edge IDs     : owner->{new_owner_edge}, region->{new_region_edge}")
    print(f"  svc_checkout owner NOW  : {cur_owners}   (2026-03-01 audit: {hist_owners})")
    print(f"  svc_billing region NOW  : {cur_regions}   (2026-03-01 audit: {hist_regions})")

    assert cur_owners == ["dave"], f"Expected current owner ['dave'], got {cur_owners}"
    assert hist_owners == ["alice"], f"Expected historical owner ['alice'], got {hist_owners}"
    assert cur_regions == ["region_eu_west"], f"Expected current region ['region_eu_west'], got {cur_regions}"
    assert hist_regions == ["region_us_east"], f"Expected historical region ['region_us_east'], got {hist_regions}"

    # ------------------------------------------------------------------
    # Scenario C: Time-Sliced Impact Path Tracing (G.SHORTESTPATH)
    # ------------------------------------------------------------------
    print("\n[Scenario C] Impact Path Tracing Across Time Slices (G.SHORTESTPATH)")
    cur_path_raw = r.execute_command(
        "G.SHORTESTPATH", "kg:org", "svc_checkout", "region_eu_west", "DIR", "OUT",
    )
    old_path_raw = r.execute_command(
        "G.SHORTESTPATH", "kg:org", "svc_checkout", "region_us_east", "DIR", "OUT", "AT", t1_mid,
    )
    stale_path_now = r.execute_command(
        "G.SHORTESTPATH", "kg:org", "svc_checkout", "region_us_east", "DIR", "OUT",
    )

    def fmt_path(raw: Any) -> str:
        if not raw:
            return "(no path)"
        if isinstance(raw, (dict, list)):
            kv = parse_kv_pairs(raw) if isinstance(raw, dict) or (raw and to_str(raw[0]) in ("nodes", "found")) else {}
            if "nodes" in kv and isinstance(kv["nodes"], list):
                return " -> ".join(to_str(x) for x in kv["nodes"]) if kv["nodes"] else "(no path)"
            if isinstance(raw, list):
                return " -> ".join(to_str(x) for x in raw)
        return to_str(raw)

    print(f"  NOW  (svc_checkout -> region_eu_west) : {fmt_path(cur_path_raw)}")
    print(f"  NOW  (svc_checkout -> region_us_east) : {fmt_path(stale_path_now)}")
    print(f"  Q1   (svc_checkout -> region_us_east) : {fmt_path(old_path_raw)}")

    # Print Graph memory & stats
    ginfo_raw = r.execute_command("G.INFO", "kg:org")
    ginfo = parse_kv_pairs(ginfo_raw)
    print(
        f"\n[Graph Stats] nodes={ginfo.get('node_count')}, active_edges={ginfo.get('active_edge_count')}, "
        f"expired_edges={ginfo.get('expired_edge_count')}, memory_bytes={ginfo.get('memory_bytes')}"
    )
    print("\nALL DEMO ASSERTIONS PASSED.")


def main() -> None:
    parser = argparse.ArgumentParser(description="Multi-Module AI Agent & Bi-Temporal GraphRAG Demo")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=6379)
    parser.add_argument(
        "--mode",
        choices=["full", "graphrag"],
        default="full",
        help="'full' runs ratelimit+queue+search+graph workflow + protocol auditor; 'graphrag' runs legacy search+graph demo",
    )
    parser.add_argument(
        "--protocol",
        choices=["2", "3", "both"],
        default="both",
        help="RESP protocol version(s) to exercise in --mode full (default: both)",
    )
    parser.add_argument(
        "--audit-json",
        type=Path,
        default=None,
        help="Optional path to write structured protocol/API audit JSON report",
    )
    parser.add_argument(
        "--auto-start",
        action="store_true",
        help="Start a temporary local valkey-server loading required gemini_*.so modules",
    )
    parser.add_argument(
        "--so-dir",
        type=Path,
        default=None,
        help="Directory containing gemini_*.so modules (default: ./build or /src/build)",
    )
    args = parser.parse_args()

    # Allow importing sibling modules when invoked from repo root
    script_dir = str(Path(__file__).resolve().parent)
    if script_dir not in sys.path:
        sys.path.insert(0, script_dir)

    proc = None
    tmpdir = None
    try:
        host = args.host
        port = args.port
        if args.auto_start:
            repo_root = Path(__file__).resolve().parents[2]
            proc, port, tmpdir = start_local_redis(
                repo_root, args.so_dir, load_all_agent_modules=(args.mode == "full")
            )
            host = "127.0.0.1"

        if args.mode == "graphrag":
            r = redis.Redis(host=host, port=port, decode_responses=False)
            r.ping()
            run_demo(r)
            return

        from agent_workflow import run_full_agent_workflow
        from protocol_audit import ProtocolAuditor

        auditor = ProtocolAuditor()
        protocols = [2, 3] if args.protocol == "both" else [int(args.protocol)]
        summaries = []
        for proto in protocols:
            summaries.append(run_full_agent_workflow(host, port, proto, auditor, verbose=True))

        auditor.print_report()
        if args.audit_json is not None:
            args.audit_json.parent.mkdir(parents=True, exist_ok=True)
            args.audit_json.write_text(auditor.to_json() + "\n", encoding="utf-8")
            print(f"\nSaved protocol audit JSON to {args.audit_json}")
        print("\nALL MULTI-MODULE AGENT WORKFLOW ASSERTIONS PASSED.")
    finally:
        if proc is not None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        if tmpdir is not None:
            tmpdir.cleanup()


if __name__ == "__main__":
    main()
