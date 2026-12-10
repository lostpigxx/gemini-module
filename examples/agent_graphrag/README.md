# Bi-Temporal AI Agent Memory & GraphRAG Demo

An end-to-end, self-contained demo showcasing **`gemini-search` + `gemini-graph`** running together inside a single **Redis 7** or **Valkey 9** process — a capability neither Redis Stack nor Valkey Bundle provides out of the box.

## Why Search + Bi-Temporal Graph in One Process?

```mermaid
flowchart LR
    Q["Agent Query"] --> H["gemini-search: FT.HYBRID<br/>(BM25 + HNSW RRF)"]
    H -->|"Weighted seed entities"| P["gemini-graph: G.PPR<br/>(WEIGHTED_SEEDS, 2-hop)"]
    P --> S["gemini-graph: G.SUBGRAPH<br/>(Evidence Subgraph)"]
    T["G.EDGE.SUPERSEDE<br/>(VALID_FROM / VALID_TO)"] -.->|"CURRENT vs AT &lt;ts&gt;"| P
    S --> LLM["Grounded LLM Context<br/>(Sub-ms, Zero Stale Facts)"]
```

1. **Multi-Hop GraphRAG (`FT.HYBRID` → `G.PPR` → `G.SUBGRAPH`)**: Recovers 2-hop downstream dependencies (`svc_billing` → `svc_ledger`), architectural decisions (`adr_012`), and true owners (`carol`) that share no keywords or vector proximity with the user's query.
2. **Bi-Temporal Memory (`G.EDGE.SUPERSEDE` + `AT <ts>`)**: Atomically supersedes outdated facts (e.g., on-call handoff or region migration) while preserving exact historical state for incident audits — eliminating stale-fact hallucinations common in pure vector stores.
3. **Time-Sliced Impact Tracing (`G.SHORTESTPATH`)**: Traces dependency paths on both `CURRENT` and historical (`AT <ts>`) topologies in sub-millisecond latency.

## Quick Start

No external API keys or ML downloads are required (the demo uses deterministic 64D semantic topic embeddings to isolate retrieval behavior).

```bash
# 1. Build gemini_search.so and gemini_graph.so (if not already built)
cmake -B build && cmake --build build --target gemini_search gemini_graph -j

# 2. Run the demo (auto-starts an ephemeral local redis-server)
python3 examples/agent_graphrag/demo.py --auto-start
```

Or connect to an existing Redis 7 / Valkey 9 instance with both modules loaded:

```bash
redis-server --loadmodule ./build/gemini_search.so --loadmodule ./build/gemini_graph.so
python3 examples/agent_graphrag/demo.py --host 127.0.0.1 --port 6379
```

## Plugging in a Real Embedding Model & LLM

Replace `embed_text(text)` in [demo.py](demo.py) with your preferred embedding model (e.g., Gemini `text-embedding-004`, OpenAI `text-embedding-3-small`, or local `sentence-transformers`) and update `DIM` to match, then pass the retrieved documents + `G.SUBGRAPH` triples directly into your LLM system prompt.
