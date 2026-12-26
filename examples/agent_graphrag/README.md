# Multi-Module AI Agent Runtime & Bi-Temporal GraphRAG Demo

An end-to-end, self-contained **Valkey 9.1.5** AI Agent sample that runs **four native modules inside one Valkey process** — [`gemini-ratelimit`](../../modules/gemini-ratelimit/README.md) + [`gemini-queue`](../../modules/gemini-queue/README.md) + [`gemini-search`](../../modules/gemini-search/README.md) + [`gemini-graph`](../../modules/gemini-graph/README.md) — plus a built-in **RESP2 / RESP3 Protocol & Ergonomics Auditor** designed to surface real cross-module API friction and edge cases early.

## End-to-End Architecture

```mermaid
flowchart TD
    Req["Agent Request (Tenant SRE Copilot)"] --> RL1["gemini-ratelimit<br/>RL.ACQUIRE (RPM + TPM + Concurrency Lease)"]
    RL1 -->|"Rejected (retry_after_ms)"| Backoff["Backpressure / Q.NACK DELAY"]
    RL1 -->|"Allowed"| Plan["LLM Plan -> RL.SETTLE (Refund unused tokens)"]
    Plan --> Q["gemini-queue: Tool-Call DAG<br/>(Q.ENQUEUE DEPENDS_ON + DEDUP_KEY)"]
    Q --> W["Worker: Q.DEQUEUE BLOCK + Q.RENEW + Q.NACK Retry + DLQ Replay"]
    W --> S["gemini-search: FT.HYBRID (BM25 + HNSW RRF)"]
    S -->|"Weighted Seeds"| G["gemini-graph: G.PPR + G.SUBGRAPH + G.SHORTESTPATH (CURRENT vs AT &lt;ts&gt;)"]
    G --> Syn["LLM Synthesize -> RL.SETTLE (MAX_DEBT overage)"]
    Syn --> WB["Memory Writeback: HSET new episode + G.EDGE.SUPERSEDE"]
```

## Covered Workflows & Edge Cases

1. **LLM Gateway Quota & Two-Phase Settlement (`gemini-ratelimit`)**:
   - Single-key composite rules: `GCRA` (RPM) + `TOKEN_BUCKET` with `MAX_DEBT` (TPM) + `CONCURRENCY` lease pool.
   - `RL.PEEK`, `RL.ACQUIRE`, `RL.RENEW`, `RL.RELEASE REFUND_ALL`, `RL.SETTLE ACTUAL` (both refund & controlled over-budget debt), concurrency rejection (`blocking_rule` + `retry_after_ms`), duplicate settle idempotency, and duplicate live lease error handling.
2. **Tool-Call DAG Orchestration (`gemini-queue`)**:
   - 7-node workflow DAG with `DEPENDS_ON`, `DEDUP_KEY` idempotency, `Q.RENEW` heartbeats, `Q.NACK` exponential backoff + stale-lease protection, zero-polling `Q.DEQUEUE ... BLOCK`, `ON_DEP_FAIL IGNORE`, and `Q.DLQ.LIST` / `Q.DLQ.REPLAY`.
3. **Hybrid Retrieval + Bi-Temporal Memory Writeback (`gemini-search` + `gemini-graph`)**:
   - Pure Vector RAG vs. `FT.HYBRID` → `G.PPR WEIGHTED_SEEDS` → `G.SUBGRAPH` multi-hop recall.
   - Live episodic writeback (`HSET`) + atomic `G.EDGE.SUPERSEDE`, verifying `CURRENT` vs. historical `AT <ts>` time slices and duplicate-supersede rejection.
4. **RESP2 vs. RESP3 Protocol Auditor (`protocol_audit.py`)**:
   - Runs the entire workflow under both `protocol=2` and `protocol=3` and records every reply-shape discrepancy, RESP3 type mismatch (bool-as-int, double-as-str), error-code ambiguity, and cross-module naming mismatch.

## Quick Start (Linux Container / Valkey 9.1.5)

Rebuild the [Linux image](../../ci/README.md) with the 9.1.5 dependencies before running the demo.

```bash
# Full 4-module Agent workflow under both RESP2 and RESP3
docker run --rm -v "$PWD:/work" --entrypoint python3 gemini-module:valkey9 \
  /work/examples/agent_graphrag/demo.py --auto-start --so-dir /src/build --protocol both

# Legacy Search + Graph only demo
docker run --rm -v "$PWD:/work" --entrypoint python3 gemini-module:valkey9 \
  /work/examples/agent_graphrag/demo.py --auto-start --so-dir /src/build --mode graphrag
```

## Files

- [`demo.py`](demo.py): CLI entry point (`--mode full|graphrag`, `--protocol 2|3|both`, `--audit-json`).
- [`agent_workflow.py`](agent_workflow.py): 4-module SRE Incident Copilot runtime.
- [`protocol_audit.py`](protocol_audit.py): Strict RESP2/RESP3 schema & ergonomics auditor.
