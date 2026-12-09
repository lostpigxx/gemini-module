# gemini-graph

Clean-room C++20 **Bi-Temporal Property Graph** module (`redis_graph.so`, `GeminiGraph`) for **Redis 7** and **Valkey 9**, designed for AI Agent memory, GraphRAG, and low-latency multi-hop traversal.

## Features

- **Labeled Property Graph (LPG)** with compact `uint32_t` IDs, String Interning, 24-byte SSO `PropValue`, and 16-byte cache-friendly `AdjEntry` dual adjacency lists (`OUT` + `IN`).
- **First-class Bi-Temporal Edges**: `VALID_FROM` / `VALID_TO`, historical time-slicing (`AT <ts>` / `AT ALL` / default `CURRENT`), `G.EDGE.EXPIRE`, and atomic `G.EDGE.SUPERSEDE`.
- **AI Agent Retrieval Primitives**: `G.NEIGHBORS`, bounded multi-seed `G.SUBGRAPH`, unweighted/weighted `G.SHORTESTPATH`, and `G.PPR` (Personalized PageRank with `WEIGHTED_SEEDS` to compose directly with `gemini-search` `FT.HYBRID`).
- **Production Persistence & Ops**: `GmGraph--` binary RDB, 64 KB chunked AOF rewrite (`G.LOADCHUNK`), canonical `DEBUG DIGEST`, `MEMORY USAGE` (`mem_usage2`), `COPY` (`copy2`), `KeySpecs`, ACL categories, `CONFIG GET/SET`, and `INFO GeminiGraph`.

## Quick Start

```bash
cmake -B build && cmake --build build --target redis_graph -j
redis-server --loadmodule ./build/redis_graph.so
```

```redis
# 1. Create entities & temporal relationship
G.NODE.SET mem:u1 alice LABELS 1 Person PROPS 1 name Alice
G.EDGE.ADD mem:u1 alice proj_a WORKS_ON VALID_FROM 1000 AUTOCREATE

# 2. Atomically supersede an outdated fact
G.EDGE.SUPERSEDE mem:u1 0 alice proj_b WORKS_ON AT 2000 AUTOCREATE

# 3. Query current vs historical state
G.NEIGHBORS mem:u1 alice DIR OUT           # -> proj_b
G.NEIGHBORS mem:u1 alice DIR OUT AT 1500   # -> proj_a

# 4. Multi-hop subgraph & Personalized PageRank
G.SUBGRAPH mem:u1 SEEDS 1 alice DEPTH 2 DIR OUT
G.PPR mem:u1 SEEDS 1 alice 1.0 WEIGHTED_SEEDS ITER 20 TOPK 5 EXCLUDE_SEEDS
```

## Command Reference

| Command | Description |
|---|---|
| `G.NODE.SET` | Idempotent node upsert (`LABELS`, `PROPS`, `NX`/`XX`, `REPLACE_PROPS`) |
| `G.NODE.GET` / `DEL` / `EXISTS` | Node point lookup, cascade delete, existence check |
| `G.NODES` | Cursor-based node scan with optional `LABEL` filter |
| `G.EDGE.ADD` / `GET` / `SET` / `DEL` | Directed weighted temporal edge CRUD (`AUTOCREATE`, `VALID_FROM`, `VALID_TO`) |
| `G.EDGE.EXPIRE` | Logically expire an edge at `AT <ts|*>` while preserving history |
| `G.EDGE.SUPERSEDE` | Atomically expire old edge and create replacement edge with `superseded_by` link |
| `G.NEIGHBORS` | Filtered 1-hop neighborhood (`DIR`, `TYPES`, `AT`, `LIMIT`, `WITH_PROPS`) |
| `G.SUBGRAPH` | Bounded multi-seed $k$-hop BFS subgraph extraction (`MAX_NODES`, `MAX_EDGES`, `LABELS`) |
| `G.SHORTESTPATH` | Unweighted BFS or weighted Dijkstra shortest path |
| `G.PPR` | Active-frontier Personalized PageRank (`WEIGHTED_SEEDS`, `ALPHA`, `ITER`, `TOPK`, `EXCLUDE_SEEDS`) |
| `G.DEGREE` | Filtered node degree (`DIR`, `TYPES`, `AT`) |
| `G.INFO` | Graph statistics (nodes, active/expired edges, memory, dead adjacency ratio) |
| `G.LOADCHUNK` | Chunked binary restore command used by AOF rewrite |
