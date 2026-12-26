"""Full Multi-Module AI Agent Workflow (ratelimit + queue + search + graph).

Exercises a realistic multi-tenant SRE Incident Triage & Remediation Copilot inside a
single Valkey 9.1.5 instance:
  1. gemini-ratelimit: Composite LLM Gateway quotas (RPM GCRA + TPM Token Bucket with
     MAX_DEBT + Concurrency Lease Pool), two-phase RL.ACQUIRE -> RL.SETTLE (refund &
     over-budget debt), RL.RENEW, RL.RELEASE REFUND_ALL, rejection backpressure feeding
     into Q.NACK DELAY, and edge-case probes.
  2. gemini-queue: Agent Tool-Call DAG (plan -> [hybrid_search -> graph_expand,
     temporal_audit, pager_notify(ON_DEP_FAIL IGNORE)] -> synthesize), DEDUP_KEY
     idempotency, transient failure retry via Q.NACK exponential backoff, Q.RENEW,
     lease expiration reclaim via Q.TICK, DLQ inspection & Q.DLQ.REPLAY, and blocking
     zero-polling Q.DEQUEUE BLOCK.
  3. gemini-search + gemini-graph: Multi-hop GraphRAG (FT.HYBRID -> G.PPR -> G.SUBGRAPH)
     vs Pure Vector RAG, bi-temporal audit (CURRENT vs AT <ts>), live memory writeback
     (HSET + G.EDGE.SUPERSEDE), and zero-hit / duplicate-supersede edge probes.
"""

from __future__ import annotations

import json
import math
import struct
import threading
import time
from typing import Any

import redis

from protocol_audit import ProtocolAuditor, normalize_map, to_str

DIM = 64

CONCEPT_GROUPS: dict[str, list[int]] = {
    "checkout": [0, 1, 2, 3, 4, 5],
    "latency": [4, 5, 6, 7, 8, 9],
    "outage": [8, 9, 10, 11, 12],
    "billing": [14, 15, 16, 17, 18],
    "payment": [16, 17, 18, 19, 20],
    "ledger": [22, 23, 24, 25, 26],
    "migration": [26, 27, 28, 29, 30],
    "adr": [28, 29, 30, 31, 32],
    "oncall": [34, 35, 36, 37, 38],
    "region": [40, 41, 42, 43, 44],
    "auth": [46, 47, 48, 49, 50],
    "compliance": [52, 53, 54, 55, 56],
    "remediation": [2, 6, 18, 28, 36, 42],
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
        h = sum((i + 1) * ord(c) for i, c in enumerate(tok)) % 8
        vec[56 + h] += 0.15
    norm = math.sqrt(sum(x * x for x in vec))
    if norm > 0.0:
        vec = [x / norm for x in vec]
    return struct.pack(f"<{DIM}f", *vec)


def parse_hybrid_with_audit(
    raw: Any, protocol: int, auditor: ProtocolAuditor, expect_scores: bool
) -> list[tuple[str, float, dict[str, str]]]:
    """Parse FT.HYBRID reply strictly and audit RESP2/RESP3 score placement."""
    out: list[tuple[str, float, dict[str, str]]] = []
    if protocol == 3:
        top = auditor.check_map_reply(
            "gemini-search", "FT.HYBRID", raw, protocol, ["total_results", "results"]
        )
        items = top.get("results", [])
        for rank, entry in enumerate(items):
            em = auditor.check_map_reply("gemini-search", "FT.HYBRID[item]", entry, protocol, ["id"])
            doc_id = to_str(em["id"])
            attrs = normalize_map(em["extra_attributes"]) if "extra_attributes" in em else {}
            attrs_str = {k: to_str(v) for k, v in attrs.items()}
            if expect_scores:
                if "score" in em:
                    score = auditor.check_float_field(
                        "gemini-search", "FT.HYBRID", em["score"], "score", protocol
                    )
                elif "__hybrid_score" in attrs_str:
                    auditor.record(
                        finding_id="hybrid-score-nested-in-extra-attributes",
                        severity="P1",
                        category="resp_shape",
                        module="gemini-search",
                        command="FT.HYBRID",
                        title="FT.HYBRID WITHSCORES nests __hybrid_score inside extra_attributes instead of top-level score",
                        details=(
                            "Under RESP3, FT.SEARCH puts document score at top-level 'score', whereas "
                            "FT.HYBRID puts '__hybrid_score' as a string inside 'extra_attributes' "
                            "(and drops it completely when NOCONTENT is combined with WITHSCORES)."
                        ),
                        recommendation=(
                            "Emit top-level 'score' (double/string matching FT.SEARCH) when WITHSCORES "
                            "is passed, even when NOCONTENT is also specified."
                        ),
                        protocol=protocol,
                        sample=em,
                    )
                    score = float(attrs_str["__hybrid_score"])
                else:
                    auditor.record(
                        finding_id="hybrid-withscores-dropped-with-nocontent",
                        severity="P0",
                        category="edge_case",
                        module="gemini-search",
                        command="FT.HYBRID",
                        title="FT.HYBRID WITHSCORES + NOCONTENT silently drops scores",
                        details=(
                            "Requested WITHSCORES + NOCONTENT, but neither 'score' nor '__hybrid_score' "
                            "was returned in the reply."
                        ),
                        recommendation="Always emit scores when WITHSCORES is requested, regardless of NOCONTENT.",
                        protocol=protocol,
                        sample=em,
                    )
                    score = round(1.0 / (rank + 1), 4)
            else:
                score = round(1.0 / (rank + 1), 4)
            out.append((doc_id, score, attrs_str))
        return out

    # RESP2: [total, doc1, [k, v, ...], ...]
    if not isinstance(raw, list) or not raw:
        return []
    i = 1
    rank = 0
    while i < len(raw):
        doc_id = to_str(raw[i])
        i += 1
        attrs_str: dict[str, str] = {}
        score: float | None = None
        if i < len(raw) and not isinstance(raw[i], list):
            try:
                score = float(to_str(raw[i]))
                i += 1
            except ValueError:
                pass
        if i < len(raw) and isinstance(raw[i], list):
            attrs_raw = normalize_map(raw[i])
            attrs_str = {k: to_str(v) for k, v in attrs_raw.items()}
            i += 1
        if expect_scores and score is None:
            if "__hybrid_score" in attrs_str:
                score = float(attrs_str["__hybrid_score"])
            else:
                auditor.record(
                    finding_id="hybrid-withscores-dropped-with-nocontent",
                    severity="P0",
                    category="edge_case",
                    module="gemini-search",
                    command="FT.HYBRID",
                    title="FT.HYBRID WITHSCORES + NOCONTENT silently drops scores",
                    details="Under RESP2, FT.HYBRID WITHSCORES NOCONTENT returned no score field at all.",
                    recommendation="Always emit scores when WITHSCORES is requested, regardless of NOCONTENT.",
                    protocol=protocol,
                    sample=raw,
                )
                score = round(1.0 / (rank + 1), 4)
        out.append((doc_id, score if score is not None else round(1.0 / (rank + 1), 4), attrs_str))
        rank += 1
    return out


def parse_knn_results(raw: Any, protocol: int) -> list[str]:
    if protocol == 3 and isinstance(raw, dict):
        top = normalize_map(raw)
        out: list[str] = []
        for entry in top.get("results", []):
            em = normalize_map(entry) if isinstance(entry, (dict, list)) else {"id": entry}
            if "id" in em:
                out.append(to_str(em["id"]))
        return out
    if isinstance(raw, list) and len(raw) >= 2:
        return [to_str(x) for x in raw[1:]]
    return []


def parse_ppr_with_audit(raw: Any, protocol: int, auditor: ProtocolAuditor) -> list[tuple[str, float]]:
    if not isinstance(raw, list):
        return []
    out: list[tuple[str, float]] = []
    for item in raw:
        em = auditor.check_map_reply("gemini-graph", "G.PPR[item]", item, protocol, ["node", "score"])
        sc = auditor.check_float_field("gemini-graph", "G.PPR", em["score"], "score", protocol)
        out.append((to_str(em["node"]), sc))
    return out


def seed_agent_memory(r: redis.Redis) -> dict[str, int]:
    """Populate gemini-search episodic memory + gemini-graph bi-temporal KG."""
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
        ("mem:svc_checkout", "svc_checkout", "service",
         "Checkout API Service Runbook",
         "Checkout API handles cart submission. Checkout latency spikes during regional outage."),
        ("mem:inc_404", "inc_404", "incident",
         "INC-404: Checkout Latency Spike in US-East",
         "Checkout latency crossed 2.5s during US-East outage; traced to synchronous downstream calls."),
        ("mem:alice", "alice", "person",
         "Alice — Checkout Primary On-Call (Q1)",
         "Alice is on-call for checkout latency alerts and regional outage triage."),
        ("mem:svc_billing", "svc_billing", "service",
         "Billing Core Engine",
         "Billing processes invoice settlement and card capture for internal services."),
        ("mem:svc_ledger", "svc_ledger", "service",
         "Double-Entry Ledger Service",
         "Ledger stores immutable accounting entries and reconciles financial balances."),
        ("mem:adr_012", "adr_012", "decision",
         "ADR-012: Async Settlement Cutover",
         "Architecture decision ADR-012 mandates migrating synchronous billing settlement onto async ledger queues."),
        ("mem:carol", "carol", "person",
         "Carol — Ledger & Settlement Owner",
         "Carol leads ledger reliability and owns ADR-012 settlement architecture."),
        ("mem:dave", "dave", "person",
         "Dave — Checkout Owner (Q2+)",
         "Dave took over checkout API operations and capacity planning in June."),
        ("mem:svc_auth", "svc_auth", "service",
         "Identity & Auth Service",
         "Auth issues OAuth2 tokens and enforces session compliance policies."),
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

    T1 = 1767225600000      # 2026-01-01T00:00:00Z
    T1_MID = 1772323200000  # 2026-03-01T00:00:00Z
    T2 = 1780272000000      # 2026-06-01T00:00:00Z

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

    edge_alice = int(r.execute_command(
        "G.EDGE.ADD", "kg:org", "alice", "svc_checkout", "OWNS", "WEIGHT", "1.0", "VALID_FROM", str(T1)
    ))
    r.execute_command("G.EDGE.ADD", "kg:org", "inc_404", "svc_checkout", "AFFECTS", "WEIGHT", "1.0", "VALID_FROM", str(T1))
    r.execute_command("G.EDGE.ADD", "kg:org", "svc_checkout", "svc_billing", "DEPENDS_ON", "WEIGHT", "1.0", "VALID_FROM", str(T1))
    r.execute_command("G.EDGE.ADD", "kg:org", "svc_billing", "svc_ledger", "DEPENDS_ON", "WEIGHT", "1.0", "VALID_FROM", str(T1))
    r.execute_command("G.EDGE.ADD", "kg:org", "adr_012", "svc_billing", "GOVERNS", "WEIGHT", "1.0", "VALID_FROM", str(T1))
    r.execute_command("G.EDGE.ADD", "kg:org", "adr_012", "svc_ledger", "TARGETS", "WEIGHT", "1.0", "VALID_FROM", str(T1))
    r.execute_command("G.EDGE.ADD", "kg:org", "carol", "svc_ledger", "OWNS", "WEIGHT", "1.0", "VALID_FROM", str(T1))
    r.execute_command("G.EDGE.ADD", "kg:org", "carol", "adr_012", "AUTHORED", "WEIGHT", "1.0", "VALID_FROM", str(T1))
    edge_region = int(r.execute_command(
        "G.EDGE.ADD", "kg:org", "svc_billing", "region_us_east", "DEPLOYED_IN", "WEIGHT", "1.0", "VALID_FROM", str(T1)
    ))

    return {
        "T1": T1,
        "T1_MID": T1_MID,
        "T2": T2,
        "edge_alice_checkout": edge_alice,
        "edge_billing_region": edge_region,
    }


def run_full_agent_workflow(
    host: str,
    port: int,
    protocol: int,
    auditor: ProtocolAuditor,
    verbose: bool = True,
) -> dict[str, Any]:
    """Execute the full 4-module AI Agent pipeline under the specified RESP protocol."""
    r = redis.Redis(host=host, port=port, protocol=protocol, decode_responses=False)
    r.flushdb()

    def log(msg: str) -> None:
        if verbose:
            print(msg)

    log("=" * 78)
    log(f"  Multi-Module AI Agent Workflow [RESP{protocol}]")
    log("  Modules: gemini-ratelimit + gemini-queue + gemini-search + gemini-graph")
    log("=" * 78)

    meta = seed_agent_memory(r)
    rl_key = "rl:tenant:acme-sre"
    q_key = "q:agent:acme-sre"

    # ------------------------------------------------------------------
    # Stage 1: Provision Tenant LLM Gateway Quota (gemini-ratelimit)
    # ------------------------------------------------------------------
    log("\n[Stage 1] LLM Gateway Quota Provisioning & Two-Phase Settlement (gemini-ratelimit)")
    r.execute_command(
        "RL.CREATE", rl_key,
        "RULE", "rpm", "GCRA", "LIMIT", "20", "PERIOD", "60000", "BURST", "5",
        "RULE", "tpm", "TOKEN_BUCKET", "CAPACITY", "10000", "REFILL", "10000", "PERIOD", "60000", "MAX_DEBT", "3000",
        "RULE", "conc", "CONCURRENCY", "LIMIT", "2", "DEFAULT_TTL", "15000",
    )

    # 1a. RL.PEEK read-only dry-run
    peek_raw = r.execute_command("RL.PEEK", rl_key, "COST", "rpm", "1", "tpm", "4000", "conc", "1")
    peek_map = auditor.check_map_reply(
        "gemini-ratelimit", "RL.PEEK", peek_raw, protocol, ["allowed", "rules"]
    )
    assert auditor.check_bool_field("gemini-ratelimit", "RL.PEEK", peek_map, "allowed", protocol)

    # 1b. RL.ACQUIRE for LLM Plan step (estimate 4000 tokens + 1 rpm + 1 conc)
    acq1_raw = r.execute_command(
        "RL.ACQUIRE", rl_key, "LEASE", "llm-plan-1", "TTL", "10000",
        "COST", "rpm", "1", "tpm", "4000", "conc", "1",
    )
    acq1 = auditor.check_map_reply(
        "gemini-ratelimit", "RL.ACQUIRE", acq1_raw, protocol,
        ["allowed", "blocking_rule", "retry_after_ms", "reset_after_ms", "lease_id", "rules"],
    )
    assert auditor.check_bool_field("gemini-ratelimit", "RL.ACQUIRE", acq1, "allowed", protocol)
    assert to_str(acq1["lease_id"]) == "llm-plan-1"

    # 1c. Renew lease mid-flight + test RL.RELEASE REFUND_ALL on a cancelled speculative call
    r.execute_command("RL.RENEW", rl_key, "llm-plan-1", "TTL", "12000")
    acq_cancel_raw = r.execute_command(
        "RL.ACQUIRE", rl_key, "LEASE", "llm-speculative-1", "TTL", "10000",
        "COST", "rpm", "1", "tpm", "2000", "conc", "1",
    )
    acq_cancel = auditor.check_map_reply("gemini-ratelimit", "RL.ACQUIRE", acq_cancel_raw, protocol)
    assert auditor.check_bool_field("gemini-ratelimit", "RL.ACQUIRE", acq_cancel, "allowed", protocol)

    # Now conc=2/2 is FULL -> 3rd concurrent LLM call must be rejected with blocking_rule="conc"
    acq_rej_raw = r.execute_command(
        "RL.ACQUIRE", rl_key, "LEASE", "llm-blocked-1", "TTL", "10000",
        "COST", "rpm", "1", "tpm", "1000", "conc", "1",
    )
    acq_rej = auditor.check_map_reply("gemini-ratelimit", "RL.ACQUIRE", acq_rej_raw, protocol)
    assert not auditor.check_bool_field("gemini-ratelimit", "RL.ACQUIRE", acq_rej, "allowed", protocol)
    assert to_str(acq_rej["blocking_rule"]) == "conc"
    retry_after_conc_ms = int(acq_rej["retry_after_ms"])
    assert retry_after_conc_ms > 0
    log(f"  Concurrency rejection verified: blocking_rule=conc, retry_after_ms={retry_after_conc_ms}")

    # Cancel speculative request and refund all tokens + free slot
    rel_raw = r.execute_command("RL.RELEASE", rl_key, "llm-speculative-1", "REFUND_ALL")
    rel_map = auditor.check_map_reply("gemini-ratelimit", "RL.RELEASE", rel_raw, protocol, ["settled", "status", "adjustments"])
    assert auditor.check_bool_field("gemini-ratelimit", "RL.RELEASE", rel_map, "settled", protocol)

    # Settle LLM Plan call with actual usage=1200 -> refund 2800 tokens + free conc slot
    set1_raw = r.execute_command("RL.SETTLE", rl_key, "llm-plan-1", "ACTUAL", "tpm", "1200")
    set1 = auditor.check_map_reply("gemini-ratelimit", "RL.SETTLE", set1_raw, protocol, ["settled", "status", "adjustments"])
    assert auditor.check_bool_field("gemini-ratelimit", "RL.SETTLE", set1, "settled", protocol)
    adjs1 = normalize_map(set1["adjustments"])
    tpm_adj1 = normalize_map(adjs1["tpm"])
    assert int(tpm_adj1["delta"]) == -2800, f"Expected -2800 refund delta, got {tpm_adj1}"
    log(f"  Plan LLM settled: est=4000, actual=1200, delta={tpm_adj1['delta']}, rem={tpm_adj1['remaining']}")

    # Edge probe: idempotent duplicate RL.SETTLE on already-settled lease -> status=not_found (settled=0)
    dup_set_raw = r.execute_command("RL.SETTLE", rl_key, "llm-plan-1", "ACTUAL", "tpm", "1200")
    dup_set = auditor.check_map_reply("gemini-ratelimit", "RL.SETTLE", dup_set_raw, protocol, ["settled", "status"])
    assert not auditor.check_bool_field("gemini-ratelimit", "RL.SETTLE", dup_set, "settled", protocol)
    assert to_str(dup_set["status"]) == "not_found"

    # Verify RL.THROTTLE (intentionally keeps redis-cell 5-element array compatibility)
    throt_raw = r.execute_command("RL.THROTTLE", "rl:fast:edge", "100", "60000", "10")
    assert isinstance(throt_raw, list) and len(throt_raw) == 5 and int(throt_raw[0]) == 1

    # Edge probe: duplicate live lease error code check
    r.execute_command("RL.ACQUIRE", rl_key, "LEASE", "dup-probe", "TTL", "5000", "COST", "conc", "1")
    try:
        r.execute_command("RL.ACQUIRE", rl_key, "LEASE", "dup-probe", "TTL", "5000", "COST", "conc", "1")
        raise AssertionError("Duplicate live lease should fail")
    except redis.ResponseError as exc:
        auditor.check_error_code("gemini-ratelimit", "RL.ACQUIRE", exc, "duplicate_lease", protocol)
    r.execute_command("RL.RELEASE", rl_key, "dup-probe", "REFUND_ALL")

    # ------------------------------------------------------------------
    # Stage 2: Tool-Call DAG Orchestration (gemini-queue)
    # ------------------------------------------------------------------
    log("\n[Stage 2] Tool-Call DAG Orchestration, Retry, DLQ & Blocking Dequeue (gemini-queue)")

    # Enqueue DAG:
    #   plan (priority 10)
    #     -> tool_hybrid_search (max_attempts 3, exp backoff 50ms)
    #          -> tool_graph_expand
    #     -> tool_temporal_audit
    #     -> tool_pager_notify (max_attempts 1 -> fails to DLQ; ignored by synthesize via ON_DEP_FAIL IGNORE? No, test separate ignore child!)
    #     -> synthesize (DEPENDS_ON tool_graph_expand, tool_temporal_audit)
    #   plus: post_audit_hook (DEPENDS_ON tool_pager_notify, ON_DEP_FAIL IGNORE)
    enq_plan_raw = r.execute_command(
        "Q.ENQUEUE", q_key, json.dumps({"tool": "plan", "query": "checkout latency outage"}),
        "ID", "plan", "PRIORITY", "10", "DEDUP_KEY", "inc-404-plan", "DEDUP_TTL", "60000",
    )
    enq_plan = auditor.check_map_reply("gemini-queue", "Q.ENQUEUE", enq_plan_raw, protocol, ["id", "state", "duplicate"])
    assert not auditor.check_bool_field("gemini-queue", "Q.ENQUEUE", enq_plan, "duplicate", protocol)

    # Dedup idempotency check
    enq_dup_raw = r.execute_command(
        "Q.ENQUEUE", q_key, json.dumps({"tool": "plan", "query": "checkout latency outage"}),
        "ID", "plan-dup", "DEDUP_KEY", "inc-404-plan", "DEDUP_TTL", "60000",
    )
    enq_dup = auditor.check_map_reply("gemini-queue", "Q.ENQUEUE", enq_dup_raw, protocol, ["id", "state", "duplicate"])
    assert auditor.check_bool_field("gemini-queue", "Q.ENQUEUE", enq_dup, "duplicate", protocol)
    assert to_str(enq_dup["id"]) == "plan"

    r.execute_command(
        "Q.ENQUEUE", q_key, json.dumps({"tool": "hybrid_search", "query": "checkout latency outage"}),
        "ID", "tool_hybrid_search", "PRIORITY", "8",
        "MAX_ATTEMPTS", "3", "BACKOFF", "EXP", "40", "MAX", "500",
        "DEPENDS_ON", "1", "plan",
    )
    r.execute_command(
        "Q.ENQUEUE", q_key, json.dumps({"tool": "graph_expand"}),
        "ID", "tool_graph_expand", "PRIORITY", "7",
        "DEPENDS_ON", "1", "tool_hybrid_search",
    )
    r.execute_command(
        "Q.ENQUEUE", q_key, json.dumps({"tool": "temporal_audit", "at": meta["T1_MID"]}),
        "ID", "tool_temporal_audit", "PRIORITY", "6",
        "DEPENDS_ON", "1", "plan",
    )
    r.execute_command(
        "Q.ENQUEUE", q_key, json.dumps({"tool": "pager_notify", "channel": "#sre-warroom"}),
        "ID", "tool_pager_notify", "PRIORITY", "5", "MAX_ATTEMPTS", "1",
        "DEPENDS_ON", "1", "plan",
    )
    r.execute_command(
        "Q.ENQUEUE", q_key, json.dumps({"tool": "post_notify_cleanup"}),
        "ID", "post_notify_cleanup", "PRIORITY", "4",
        "DEPENDS_ON", "1", "tool_pager_notify", "ON_DEP_FAIL", "IGNORE",
    )
    r.execute_command(
        "Q.ENQUEUE", q_key, json.dumps({"tool": "synthesize"}),
        "ID", "synthesize", "PRIORITY", "9",
        "DEPENDS_ON", "2", "tool_graph_expand", "tool_temporal_audit",
    )

    # Audit naming parity: Q.DEQUEUE ("attempts") vs Q.GET ("attempts")
    deq1_raw = r.execute_command("Q.DEQUEUE", q_key, "COUNT", "1", "WORKER", "agent-w1", "LEASE_TTL", "10000")
    assert isinstance(deq1_raw, list) and len(deq1_raw) == 1
    job_plan = auditor.check_map_reply(
        "gemini-queue", "Q.DEQUEUE[item]", deq1_raw[0], protocol,
        ["id", "payload", "lease_id", "attempts", "max_attempts", "priority", "lease_expire_at_ms"],
    )
    assert to_str(job_plan["id"]) == "plan"
    plan_lease = int(job_plan["lease_id"])

    # Heartbeat renew on active queue job
    new_exp = r.execute_command("Q.RENEW", q_key, "plan", "LEASE", str(plan_lease), "TTL", "15000")
    assert int(new_exp) > 0

    # Check Q.GET schema vs Q.DEQUEUE schema
    get_plan_raw = r.execute_command("Q.GET", q_key, "plan")
    get_plan = auditor.check_map_reply("gemini-queue", "Q.GET", get_plan_raw, protocol, ["id", "state", "attempts"])
    if "attempts" not in job_plan or int(job_plan["attempts"]) != int(get_plan["attempts"]):
        auditor.record(
            finding_id="queue-attempt-vs-attempts-naming",
            severity="P2",
            category="naming",
            module="gemini-queue",
            command="Q.DEQUEUE / Q.GET",
            title="Field name/value mismatch between Q.DEQUEUE and Q.GET attempts",
            details="Expected matching 'attempts' field in both Q.DEQUEUE and Q.GET.",
            recommendation="Keep 'attempts' consistent across Q.DEQUEUE and Q.GET.",
            protocol=protocol,
            sample={"dequeue": job_plan, "get": get_plan},
        )

    # ACK plan -> should unblock 3 children: tool_hybrid_search, tool_temporal_audit, tool_pager_notify
    ack_plan_raw = r.execute_command(
        "Q.ACK", q_key, "plan", "LEASE", str(plan_lease),
        "RESULT", json.dumps({"subqueries": ["checkout latency outage"]}),
    )
    ack_plan = auditor.check_map_reply(
        "gemini-queue", "Q.ACK", ack_plan_raw, protocol, ["ok", "unblocked_ready", "unblocked_delayed"]
    )
    auditor.check_bool_field("gemini-queue", "Q.ACK", ack_plan, "ok", protocol)
    assert int(ack_plan["unblocked_ready"]) == 3, f"Expected 3 unblocked jobs, got {ack_plan}"

    # ------------------------------------------------------------------
    # Stage 3: Execute Tools (with retry, DLQ, ON_DEP_FAIL IGNORE, Search+Graph)
    # ------------------------------------------------------------------
    log("\n[Stage 3] Executing Tool DAG + Hybrid GraphRAG & Bi-Temporal Audit")
    query_text = "checkout latency outage"
    qvec = embed_text(query_text)
    gold_entities = {"svc_checkout", "inc_404", "svc_billing", "svc_ledger", "adr_012", "carol"}

    # Dequeue tool_hybrid_search (highest priority=8) -> simulate 1st transient failure with backoff
    deq_hs1 = auditor.check_map_reply(
        "gemini-queue", "Q.DEQUEUE[item]",
        r.execute_command("Q.DEQUEUE", q_key, "COUNT", "1", "WORKER", "agent-w1")[0],
        protocol,
    )
    assert to_str(deq_hs1["id"]) == "tool_hybrid_search"
    nack_hs_raw = r.execute_command(
        "Q.NACK", q_key, "tool_hybrid_search", "LEASE", str(deq_hs1["lease_id"]),
        "ERROR", "transient downstream rate limit (429)", "DELAY", "60",
    )
    nack_hs = auditor.check_map_reply(
        "gemini-queue", "Q.NACK", nack_hs_raw, protocol,
        ["state", "next_visible_at_ms", "cascaded_dead", "unblocked_ready"],
    )
    assert to_str(nack_hs["state"]) == "DELAYED"

    # Edge probe: stale lease ACK after NACK should error
    try:
        r.execute_command("Q.ACK", q_key, "tool_hybrid_search", "LEASE", str(deq_hs1["lease_id"]))
        raise AssertionError("Stale lease ACK after NACK must fail")
    except redis.ResponseError as exc:
        auditor.check_error_code("gemini-queue", "Q.ACK", exc, "stale_lease_after_nack", protocol)

    # Meanwhile, dequeue tool_temporal_audit (priority=6) and run bi-temporal impact check
    deq_ta = auditor.check_map_reply(
        "gemini-queue", "Q.DEQUEUE[item]",
        r.execute_command("Q.DEQUEUE", q_key, "COUNT", "1", "WORKER", "agent-w2")[0],
        protocol,
    )
    assert to_str(deq_ta["id"]) == "tool_temporal_audit"
    sp_cur_raw = r.execute_command("G.SHORTESTPATH", "kg:org", "svc_checkout", "region_us_east", "DIR", "OUT")
    sp_cur = auditor.check_map_reply(
        "gemini-graph", "G.SHORTESTPATH", sp_cur_raw, protocol,
        ["found", "length", "total_weight", "nodes", "edges"],
    )
    assert auditor.check_bool_field("gemini-graph", "G.SHORTESTPATH", sp_cur, "found", protocol)
    auditor.check_float_field("gemini-graph", "G.SHORTESTPATH", sp_cur["total_weight"], "total_weight", protocol)
    r.execute_command(
        "Q.ACK", q_key, "tool_temporal_audit", "LEASE", str(deq_ta["lease_id"]),
        "RESULT", json.dumps({"path_q1": [to_str(x) for x in sp_cur["nodes"]]}),
    )

    # Dequeue tool_pager_notify (priority=5, max_attempts=1) -> force DEAD -> verify ON_DEP_FAIL IGNORE unblocks post_notify_cleanup
    deq_pn = auditor.check_map_reply(
        "gemini-queue", "Q.DEQUEUE[item]",
        r.execute_command("Q.DEQUEUE", q_key, "COUNT", "1", "WORKER", "agent-w2")[0],
        protocol,
    )
    assert to_str(deq_pn["id"]) == "tool_pager_notify"
    nack_pn = auditor.check_map_reply(
        "gemini-queue", "Q.NACK",
        r.execute_command(
            "Q.NACK", q_key, "tool_pager_notify", "LEASE", str(deq_pn["lease_id"]),
            "ERROR", "webhook 503", "DEAD",
        ),
        protocol,
    )
    assert to_str(nack_pn["state"]) == "DEAD"
    assert int(nack_pn["unblocked_ready"]) == 1, f"Expected post_notify_cleanup unblocked via IGNORE, got {nack_pn}"

    # Verify DLQ list & replay workflow (replay pager_notify later)
    dlq_items = r.execute_command("Q.DLQ.LIST", q_key, "OFFSET", "0", "COUNT", "10")
    assert isinstance(dlq_items, list) and len(dlq_items) == 1
    dlq_job = auditor.check_map_reply("gemini-queue", "Q.DLQ.LIST[item]", dlq_items[0], protocol, ["id", "state"])
    assert to_str(dlq_job["id"]) == "tool_pager_notify"

    # Consume post_notify_cleanup
    deq_clean = auditor.check_map_reply(
        "gemini-queue", "Q.DEQUEUE[item]",
        r.execute_command("Q.DEQUEUE", q_key, "COUNT", "1", "WORKER", "agent-w2")[0],
        protocol,
    )
    assert to_str(deq_clean["id"]) == "post_notify_cleanup"
    r.execute_command("Q.ACK", q_key, "post_notify_cleanup", "LEASE", str(deq_clean["lease_id"]))

    # Zero-polling blocking dequeue: wait for tool_hybrid_search retry delay to expire!
    blocked_holder: dict[str, Any] = {}

    def blocking_worker() -> None:
        rb = redis.Redis(host=host, port=port, protocol=protocol, decode_responses=False)
        try:
            blocked_holder["res"] = rb.execute_command(
                "Q.DEQUEUE", q_key, "COUNT", "1", "WORKER", "agent-blocking", "BLOCK", "2000"
            )
        finally:
            rb.close()

    bt = threading.Thread(target=blocking_worker)
    bt.start()
    time.sleep(0.12)
    r.execute_command("Q.TICK", q_key)
    bt.join(timeout=3.0)
    assert not bt.is_alive(), "Blocking Q.DEQUEUE worker timed out!"
    deq_hs2_raw = blocked_holder.get("res")
    assert isinstance(deq_hs2_raw, list) and len(deq_hs2_raw) == 1, f"Expected retried job, got {deq_hs2_raw}"
    deq_hs2 = auditor.check_map_reply("gemini-queue", "Q.DEQUEUE[blocked]", deq_hs2_raw[0], protocol)
    assert to_str(deq_hs2["id"]) == "tool_hybrid_search" and int(deq_hs2["attempts"]) == 2

    # Execute FT.HYBRID (first probe WITHSCORES + NOCONTENT edge case, then full WITHSCORES)
    hyb_nocontent_raw = r.execute_command(
        "FT.HYBRID", "mem_idx",
        "SEARCH", query_text,
        "VSIM", "@vec", "$v", "KNN", "3",
        "COMBINE", "RRF",
        "PARAMS", "2", "v", qvec,
        "LIMIT", "0", "3", "WITHSCORES", "NOCONTENT", "DIALECT", "2",
    )
    parse_hybrid_with_audit(hyb_nocontent_raw, protocol, auditor, expect_scores=True)

    # Full FT.HYBRID with content + WITHSCORES
    hyb_raw = r.execute_command(
        "FT.HYBRID", "mem_idx",
        "SEARCH", query_text,
        "VSIM", "@vec", "$v", "KNN", "3",
        "COMBINE", "RRF",
        "PARAMS", "2", "v", qvec,
        "LIMIT", "0", "3", "WITHSCORES", "DIALECT", "2",
    )
    hyb_hits = parse_hybrid_with_audit(hyb_raw, protocol, auditor, expect_scores=True)
    seeds = []
    for doc_key, score, attrs in hyb_hits:
        eid = attrs.get("entity_id") or to_str(r.hget(doc_key, "entity_id"))
        if eid and r.execute_command("G.NODE.EXISTS", "kg:org", eid):
            seeds.append((eid, max(score, 0.01)))

    # Pure Vector KNN baseline for recall comparison
    vec_raw = r.execute_command(
        "FT.SEARCH", "mem_idx", "*=>[KNN 3 @vec $v]",
        "PARAMS", "2", "v", qvec, "NOCONTENT", "DIALECT", "2",
    )
    vec_entities = [to_str(r.hget(k, "entity_id")) for k in parse_knn_results(vec_raw, protocol)]
    vec_hits = set(vec_entities) & gold_entities

    # ACK tool_hybrid_search with weighted seeds -> unblocks tool_graph_expand
    ack_hs = auditor.check_map_reply(
        "gemini-queue", "Q.ACK",
        r.execute_command(
            "Q.ACK", q_key, "tool_hybrid_search", "LEASE", str(deq_hs2["lease_id"]),
            "RESULT", json.dumps({"seeds": seeds}),
        ),
        protocol,
    )
    assert int(ack_hs["unblocked_ready"]) == 1

    # Dequeue tool_graph_expand -> read upstream RESULT via Q.GET -> run G.PPR + G.SUBGRAPH
    deq_ge = auditor.check_map_reply(
        "gemini-queue", "Q.DEQUEUE[item]",
        r.execute_command("Q.DEQUEUE", q_key, "COUNT", "1", "WORKER", "agent-w1")[0],
        protocol,
    )
    assert to_str(deq_ge["id"]) == "tool_graph_expand"
    upstream_hs = auditor.check_map_reply(
        "gemini-queue", "Q.GET", r.execute_command("Q.GET", q_key, "tool_hybrid_search"), protocol
    )
    upstream_seeds = json.loads(to_str(upstream_hs["result"]))["seeds"]

    ppr_args: list[str] = ["G.PPR", "kg:org", "WEIGHTED_SEEDS", "SEEDS", str(len(upstream_seeds))]
    for eid, w in upstream_seeds:
        ppr_args.extend([eid, f"{w:.6f}"])
    ppr_args.extend(["DIR", "BOTH", "ITER", "20", "TOPK", "5", "EXCLUDE_SEEDS"])
    ppr_raw = r.execute_command(*ppr_args)
    ppr_ranked = parse_ppr_with_audit(ppr_raw, protocol, auditor)

    seed_ids = [eid for eid, _ in upstream_seeds]
    sub_raw = r.execute_command(
        "G.SUBGRAPH", "kg:org", "SEEDS", str(len(seed_ids)), *seed_ids,
        "DEPTH", "2", "DIR", "BOTH", "MAX_NODES", "12", "MAX_EDGES", "20",
    )
    sub_map = auditor.check_map_reply("gemini-graph", "G.SUBGRAPH", sub_raw, protocol, ["nodes", "edges", "truncated"])
    auditor.check_bool_field("gemini-graph", "G.SUBGRAPH", sub_map, "truncated", protocol)

    # Also verify G.SUBGRAPH COMPACT (lightweight [src, dst, type] triples for LLM prompt assembly)
    sub_compact_raw = r.execute_command(
        "G.SUBGRAPH", "kg:org", "SEEDS", str(len(seed_ids)), *seed_ids,
        "DEPTH", "2", "DIR", "BOTH", "MAX_NODES", "12", "MAX_EDGES", "20", "COMPACT",
    )
    sub_compact = auditor.check_map_reply(
        "gemini-graph", "G.SUBGRAPH COMPACT", sub_compact_raw, protocol, ["nodes", "edges", "truncated"]
    )
    auditor.check_bool_field("gemini-graph", "G.SUBGRAPH COMPACT", sub_compact, "truncated", protocol)
    assert len(sub_compact["edges"]) == len(sub_map["edges"])
    assert all(isinstance(e, list) and len(e) == 3 for e in sub_compact["edges"])

    # Also audit G.NEIGHBORS weight type
    nbr_raw = r.execute_command("G.NEIGHBORS", "kg:org", "svc_checkout", "DIR", "OUT")
    if isinstance(nbr_raw, list) and nbr_raw:
        nbr0 = auditor.check_map_reply("gemini-graph", "G.NEIGHBORS[item]", nbr_raw[0], protocol)
        auditor.check_float_field("gemini-graph", "G.NEIGHBORS", nbr0["weight"], "weight", protocol)

    graphrag_entities = seed_ids + [nid for nid, _ in ppr_ranked]
    graphrag_hits = set(graphrag_entities) & gold_entities
    assert len(graphrag_hits) > len(vec_hits), f"GraphRAG ({graphrag_hits}) should beat Vector RAG ({vec_hits})"
    assert "svc_billing" in graphrag_hits and "adr_012" in graphrag_hits

    log(f"  Pure Vector RAG recall : {len(vec_hits)}/{len(gold_entities)} ({sorted(vec_hits)})")
    log(f"  GraphRAG (Hybrid+PPR)  : {len(graphrag_hits)}/{len(gold_entities)} ({sorted(graphrag_hits)})")

    ack_ge = auditor.check_map_reply(
        "gemini-queue", "Q.ACK",
        r.execute_command(
            "Q.ACK", q_key, "tool_graph_expand", "LEASE", str(deq_ge["lease_id"]),
            "RESULT", json.dumps({"ppr": ppr_ranked, "subgraph_nodes": len(sub_map["nodes"])}),
        ),
        protocol,
    )
    assert int(ack_ge["unblocked_ready"]) == 1, "tool_graph_expand + tool_temporal_audit done should unblock synthesize"

    # ------------------------------------------------------------------
    # Stage 4: Synthesize LLM Call (Over-Budget MAX_DEBT) + Bi-Temporal Writeback
    # ------------------------------------------------------------------
    log("\n[Stage 4] Final Synthesis (Over-Budget MAX_DEBT) + Live Memory Writeback")
    deq_syn = auditor.check_map_reply(
        "gemini-queue", "Q.DEQUEUE[item]",
        r.execute_command("Q.DEQUEUE", q_key, "COUNT", "1", "WORKER", "agent-w1")[0],
        protocol,
    )
    assert to_str(deq_syn["id"]) == "synthesize"

    # Pre-reserve 8500 tokens (remaining is ~8800), actual usage 10500 -> triggers controlled debt (<= 3000)
    acq_syn = auditor.check_map_reply(
        "gemini-ratelimit", "RL.ACQUIRE",
        r.execute_command(
            "RL.ACQUIRE", rl_key, "LEASE", "llm-synth-1", "TTL", "10000",
            "COST", "rpm", "1", "tpm", "8500", "conc", "1",
        ),
        protocol,
    )
    assert auditor.check_bool_field("gemini-ratelimit", "RL.ACQUIRE", acq_syn, "allowed", protocol)

    set_syn = auditor.check_map_reply(
        "gemini-ratelimit", "RL.SETTLE",
        r.execute_command("RL.SETTLE", rl_key, "llm-synth-1", "ACTUAL", "tpm", "10500"),
        protocol,
    )
    assert auditor.check_bool_field("gemini-ratelimit", "RL.SETTLE", set_syn, "settled", protocol)
    syn_tpm_adj = normalize_map(normalize_map(set_syn["adjustments"])["tpm"])
    assert int(syn_tpm_adj["delta"]) == 2000, f"Expected +2000 overage debit, got {syn_tpm_adj}"
    assert int(syn_tpm_adj["remaining"]) == 0, f"Expected clamped remaining=0 when in debt, got {syn_tpm_adj}"
    # Verify actual debt via RL.INFO (RL.SETTLE omits debt field and clamps remaining to 0)
    rl_mid_info = auditor.check_map_reply("gemini-ratelimit", "RL.INFO", r.execute_command("RL.INFO", rl_key), protocol)
    tpm_info = normalize_map(normalize_map(rl_mid_info["rules"])["tpm"])
    debt_val = int(tpm_info["debt"])
    assert debt_val > 0, f"Expected positive debt in RL.INFO after over-budget settle, got {tpm_info}"
    if "debt" not in syn_tpm_adj:
        auditor.record(
            finding_id="rl-settle-omits-debt-field",
            severity="P1",
            category="cross_module",
            module="gemini-ratelimit",
            command="RL.SETTLE",
            title="RL.SETTLE clamps remaining=0 and omits 'debt', requiring extra RL.INFO round-trip",
            details=(
                f"After over-budget settlement (delta=+2000, actual debt={debt_val}), RL.SETTLE returned "
                f"{syn_tpm_adj!r} with remaining=0 and no 'debt' field, forcing AI gateways to issue an "
                "extra RL.INFO call to monitor tenant overdraft."
            ),
            recommendation="Include 'debt' in RL.SETTLE adjustments (matching RL.INFO's remaining + debt pair).",
            protocol=protocol,
            sample=syn_tpm_adj,
        )
    else:
        assert int(syn_tpm_adj["debt"]) >= debt_val and int(syn_tpm_adj["debt"]) > 0, (
            f"Expected RL.SETTLE debt consistent with RL.INFO ({debt_val}), got {syn_tpm_adj}"
        )
    log(f"  Synthesis LLM over-budget settled into MAX_DEBT: delta=+{syn_tpm_adj['delta']}, rem=0, debt={debt_val}")

    # Live Memory Writeback: supersede outdated facts at T2 + write remediation episode to gemini-search
    t2 = str(meta["T2"])
    t1_mid = str(meta["T1_MID"])
    r.execute_command(
        "G.EDGE.SUPERSEDE", "kg:org", str(meta["edge_alice_checkout"]),
        "dave", "svc_checkout", "OWNS", "AT", t2,
    )
    r.execute_command(
        "G.EDGE.SUPERSEDE", "kg:org", str(meta["edge_billing_region"]),
        "svc_billing", "region_eu_west", "DEPLOYED_IN", "AT", t2,
    )

    # Edge probe: duplicate G.EDGE.SUPERSEDE on already-superseded edge must fail cleanly
    try:
        r.execute_command(
            "G.EDGE.SUPERSEDE", "kg:org", str(meta["edge_alice_checkout"]),
            "carol", "svc_checkout", "OWNS", "AT", t2,
        )
        raise AssertionError("Duplicate supersede on already-superseded edge should fail")
    except redis.ResponseError as exc:
        auditor.check_error_code("gemini-graph", "G.EDGE.SUPERSEDE", exc, "duplicate_supersede", protocol)

    # Write new episodic memory document into gemini-search
    r.hset(
        "mem:remediation_404",
        mapping={
            "entity_id": "dave",
            "topic": "remediation",
            "title": "INC-404 Remediation: Billing Migrated to eu-west-1",
            "content": "Dave owns checkout; billing cut over to region_eu_west under ADR-012 async ledger settlement.",
            "vec": embed_text("remediation checkout billing eu-west-1 dave adr_012"),
        },
    )

    # Verify Round-2 query immediately reflects both new search memory & bi-temporal graph truth
    sp_now_eu = auditor.check_map_reply(
        "gemini-graph", "G.SHORTESTPATH",
        r.execute_command("G.SHORTESTPATH", "kg:org", "svc_checkout", "region_eu_west", "DIR", "OUT"),
        protocol,
    )
    sp_now_us = auditor.check_map_reply(
        "gemini-graph", "G.SHORTESTPATH",
        r.execute_command("G.SHORTESTPATH", "kg:org", "svc_checkout", "region_us_east", "DIR", "OUT"),
        protocol,
    )
    sp_q1_us = auditor.check_map_reply(
        "gemini-graph", "G.SHORTESTPATH",
        r.execute_command("G.SHORTESTPATH", "kg:org", "svc_checkout", "region_us_east", "DIR", "OUT", "AT", t1_mid),
        protocol,
    )
    assert int(sp_now_eu["found"]) == 1
    assert int(sp_now_us["found"]) == 0
    assert int(sp_q1_us["found"]) == 1

    r.execute_command(
        "Q.ACK", q_key, "synthesize", "LEASE", str(deq_syn["lease_id"]),
        "RESULT", json.dumps({"owner_now": "dave", "region_now": "region_eu_west"}),
    )

    # Replay the dead-lettered pager_notify job and finish it cleanly
    replayed = int(r.execute_command("Q.DLQ.REPLAY", q_key, "ID", "tool_pager_notify"))
    assert replayed == 1
    deq_pn2 = auditor.check_map_reply(
        "gemini-queue", "Q.DEQUEUE[replayed]",
        r.execute_command("Q.DEQUEUE", q_key, "COUNT", "1", "WORKER", "agent-w2")[0],
        protocol,
    )
    assert to_str(deq_pn2["id"]) == "tool_pager_notify"
    r.execute_command("Q.ACK", q_key, "tool_pager_notify", "LEASE", str(deq_pn2["lease_id"]))

    # ------------------------------------------------------------------
    # Stage 5: Cross-Module Observability & Clean State Verification
    # ------------------------------------------------------------------
    log("\n[Stage 5] Cross-Module Observability & Convergence Checks")
    rl_info = auditor.check_map_reply("gemini-ratelimit", "RL.INFO", r.execute_command("RL.INFO", rl_key), protocol)
    q_info = auditor.check_map_reply("gemini-queue", "Q.INFO", r.execute_command("Q.INFO", q_key), protocol)
    g_info = auditor.check_map_reply("gemini-graph", "G.INFO", r.execute_command("G.INFO", "kg:org"), protocol)

    auditor.check_bool_field("gemini-queue", "Q.INFO", q_info, "paused", protocol)

    assert int(rl_info["active_leases"]) == 0, f"Leaked RL leases: {rl_info}"
    assert int(q_info["active"]) == 0 and int(q_info["ready"]) == 0 and int(q_info["dead"]) == 0, (
        f"Queue did not drain cleanly: {q_info}"
    )
    assert int(q_info["completed"]) == 7, f"Expected 7 completed DAG jobs, got {q_info['completed']}"
    assert int(g_info["expired_edge_count"]) == 2

    # Edge probe: FT.HYBRID zero-hit query fed gracefully
    zero_raw = r.execute_command(
        "FT.HYBRID", "mem_idx",
        "SEARCH", "nonexistent_quantum_flux_token_xyz",
        "VSIM", "@vec", "$v", "KNN", "3",
        "COMBINE", "RRF",
        "PARAMS", "2", "v", qvec,
        "LIMIT", "0", "3", "WITHSCORES", "DIALECT", "2",
    )
    zero_hits = parse_hybrid_with_audit(zero_raw, protocol, auditor, expect_scores=True)
    # Vector leg still returns candidates even when BM25 leg is empty -> verify non-empty RRF fallback
    assert len(zero_hits) > 0, "FT.HYBRID RRF should gracefully fall back to vector leg on 0 BM25 hits"

    log(
        f"  Converged cleanly: RL active_leases=0, Queue completed={q_info['completed']}/7 "
        f"(dead=0, active=0), Graph nodes={g_info['node_count']} active_edges={g_info['active_edge_count']} "
        f"expired_edges={g_info['expired_edge_count']}"
    )
    r.close()
    return {
        "protocol": protocol,
        "vec_recall": f"{len(vec_hits)}/{len(gold_entities)}",
        "graphrag_recall": f"{len(graphrag_hits)}/{len(gold_entities)}",
        "queue_completed": int(q_info["completed"]),
        "rl_active_leases": int(rl_info["active_leases"]),
        "graph_expired_edges": int(g_info["expired_edge_count"]),
    }
