# gemini-graph (`gemini_graph.so`)

Clean-room C++20 **Bi-Temporal Property Graph** module (`gemini_graph.so`, `GeminiGraph`) for **Valkey 9.1+** (`9.1.1+`), designed for AI Agent memory, GraphRAG, and low-latency multi-hop traversal.

## Highlights

- **Labeled Property Graph (LPG)**: compact `uint32_t` IDs, graph-local `SymbolTable` string interning, 24-byte SSO `PropValue`, and 16-byte cache-friendly `AdjEntry` dual adjacency lists (`OUT` + `IN`) with automatic dead-entry compaction.
- **First-Class Bi-Temporal Edges**: `VALID_FROM` / `VALID_TO` intervals, historical time-slicing (`AT <ts>` / `AT ALL` / default `CURRENT`), `G.EDGE.EXPIRE`, and atomic `G.EDGE.SUPERSEDE`.
- **AI Agent Retrieval Primitives**: `G.NEIGHBORS`, bounded multi-seed `G.SUBGRAPH`, unweighted BFS / weighted Dijkstra `G.SHORTESTPATH`, and active-frontier `G.PPR` (Personalized PageRank with `WEIGHTED_SEEDS` to compose directly with `gemini-search` `FT.HYBRID`).
- **Production Persistence & Ops**: `GmGraph--` binary RDB preserving `EdgeId` across reload/`COPY`/`PSYNC`, 64 KB chunked AOF rewrite (`G.LOADCHUNK`), canonical 128-bit `DEBUG DIGEST`, `mem_usage2`, `copy2`, `free_effort2`, `KeySpecs`, ACL categories, `CONFIG GET/SET/REWRITE`, and `INFO GeminiGraph`.

## Time filters and edge identity

The default `AT CURRENT` selects open-ended edges (no finite `VALID_TO`). It never
reads the clock. A future `VALID_FROM` is visible immediately if the edge is
open-ended. A future `VALID_TO` or `G.EDGE.EXPIRE ... AT <future>` excludes it
immediately. The active and expired counts in `G.INFO` use the same rule.

For validity at a particular instant, pass `AT <timestamp_ms>`. It tests
`valid_from <= timestamp_ms < valid_to`. Supply the current Unix time in
milliseconds for validity now. `AT ALL` ignores validity windows. On edge creation,
`CREATED_AT` records creation time separately from valid time. It defaults to
execution time. A timestamp written as `*` resolves to the primary's execution time.

`G.EDGE.SET` and `G.EDGE.EXPIRE` can correct individual windows. After
`G.EDGE.SUPERSEDE`, a changed start must be at least the predecessor's end,
and a changed end must be at most the successor's start. Gaps are allowed.
Reopening an edge with a successor fails. Replay preserves historical overlaps
written by earlier versions. Property and weight edits leave these windows intact.

Live edge IDs survive a rebuild. Physical deletion, including cascade deletion,
frees IDs for reuse, lowest first. Invalidate cached IDs on deletion.

Traversal order is unspecified. New edges append to adjacency lists, while RDB
reload, full sync and `COPY` rebuild them in edge ID order. After ID reuse this
can change which neighbors fit a `LIMIT`, the contents of a truncated subgraph
and the path chosen among equal-length BFS paths. For a stable list, fetch the
complete set and sort it by a stable application key before taking a page.

## Property types

`PROPS` recognizes the exact lowercase literals `null`, `true` and `false`, then tries
a signed 64-bit integer, a finite double and finally a string. Doubles use the
shortest round-trip decimal representation in replies. Numeric conversion can
change spelling or precision. Use `STRING_PROPS` to preserve the supplied bytes,
including leading zeros, explicit signs, large identifiers and literal words.
Both blocks can appear together on any property write.

```text
G.NODE.SET people user1 PROPS 1 age 30 STRING_PROPS 2 zip 007 phone +8613800000000
```

## Commands (18)

| Command | Flags | Description |
|---|---|---|
| `G.NODE.SET key id [LABELS n l...] [PROPS n k v...] [STRING_PROPS n k v...] [NX \| XX] [REPLACE_PROPS]` | `write deny-oom` | Idempotent node upsert. |
| `G.NODE.GET key id` | `readonly` | Return labels, properties and degrees. Computing degrees scans both adjacency lists. |
| `G.NODE.DEL key id [id ...]` | `write` | Cascade-delete one or more nodes and their incident edges. |
| `G.NODE.EXISTS key id` | `readonly fast` | Return `1` if node exists, `0` otherwise. |
| `G.NODES key [CURSOR c] [COUNT n] [LABEL l]` | `readonly` | Cursor-based node scan with optional label filter. |
| `G.EDGE.ADD key src dst type [WEIGHT w] [VALID_FROM ts \| *] [VALID_TO ts \| *] [CREATED_AT ts \| *] [PROPS n k v...] [STRING_PROPS n k v...] [AUTOCREATE]` | `write deny-oom` | Add a directed weighted bi-temporal edge and return the assigned `EdgeId`. |
| `G.EDGE.GET key edge_id` | `readonly fast` | Retrieve an edge's endpoints, type, weight, temporal span, and properties. |
| `G.EDGE.SET key edge_id [WEIGHT w] [VALID_FROM ts] [VALID_TO ts] [PROPS n k v...] [STRING_PROPS n k v...] [REPLACE_PROPS]` | `write deny-oom` | Update an existing edge's weight, temporal bounds, or properties. |
| `G.EDGE.DEL key edge_id [edge_id ...]` | `write` | Physically delete one or more edges. |
| `G.EDGE.EXPIRE key edge_id [AT ts \| *]` | `write` | Set the end of the interval and remove the edge from CURRENT immediately. |
| `G.EDGE.SUPERSEDE key old_edge_id src dst type [AT ts \| *] [CREATED_AT ts \| *] [WEIGHT w] [PROPS n k v...] [STRING_PROPS n k v...] [AUTOCREATE]` | `write deny-oom` | Requires an open-ended edge with no successor. Repeated calls on the same old edge fail. AT sets valid time and CREATED_AT defaults to execution time. |
| `G.NEIGHBORS key node [DIR OUT \| IN \| BOTH] [TYPES n t...] [AT ts \| CURRENT \| ALL] [LIMIT n] [WITH_PROPS]` | `readonly` | Filtered 1-hop neighborhood query. |
| `G.SUBGRAPH key SEEDS n s... [DEPTH d] [DIR ...] [TYPES ...] [LABELS ...] [AT ...] [MAX_NODES n] [MAX_EDGES n] [WITH_PROPS] [COMPACT]` | `readonly` | Bounded multi-seed $k$-hop BFS subgraph extraction (`COMPACT` returns `[src, dst, type]` edge triples). |
| `G.SHORTESTPATH key src dst [DIR ...] [TYPES ...] [AT ...] [MAX_DEPTH d] [WEIGHTED]` | `readonly` | Unweighted BFS or weighted Dijkstra shortest path. |
| `G.PPR key SEEDS n s [w]... [WEIGHTED_SEEDS] [ALPHA a] [ITER i] [TOPK k] [DIR ...] [TYPES ...] [AT ...] [EXCLUDE_SEEDS]` | `readonly` | Active-frontier Personalized PageRank returning `[{"node": id, "score": s}, ...]` maps (cached transitions + early convergence). |
| `G.DEGREE key node [DIR ...] [TYPES ...] [AT ...]` | `readonly` | Filtered node degree. |
| `G.INFO key` | `readonly` | Graph statistics (nodes, active/expired edges, memory, dead adjacency ratio). |
| `G.LOADCHUNK key seq total payload` | `write deny-oom` | Internal chunked binary restore command emitted by AOF rewrite. |

The registered defrag callback leaves graph values in place. Active defragmentation
does not move graph allocations. `MAX_NODES` and `MAX_EDGES` override the subgraph
defaults and accept values through 4,294,967,295. Choose bounds appropriate for
the workload. The configured depth cap still applies.

## Query boundaries

- `G.NODES LABEL` rejects an empty label. Start at cursor 0, keep the same filter
  and pass each returned cursor back until it is 0. Deleting earlier entries does
  not skip surviving nodes. This is a live scan. New entries behind the cursor
  may be missed. Restart after an upgrade, graph replacement or node ID rebuild.
- `G.SUBGRAPH` counts each valid seed once toward `MAX_NODES`. A budget of zero
  returns empty lists and reports truncation if any seed exists. Every returned
  edge has both endpoints in the node list. Passing `COMPACT` emits lightweight
  3-element `[src, dst, type]` arrays for `edges` instead of full temporal maps.
- `G.PPR` returns an array of maps `[{"node": ext_id, "score": double}, ...]`
  (aligned with `G.NEIGHBORS`). It accepts one `SEEDS` block. Weighted seeds
  require one positive finite weight per ID. The parser respects counted lists,
  including literal keyword names. If numeric IDs and type names allow both
  interpretations, put `WEIGHTED_SEEDS` before `SEEDS` for weighted input, or
  put `TYPES` before `SEEDS` for equal weights. Normalization scales seed and
  edge weights by their respective maxima to keep probabilities finite. Power
  iteration stops early once the L1 score change drops below `1e-6`.
- `G.SHORTESTPATH WEIGHTED` still considers finite routes if another route
  overflows. An unreachable destination returns `found=false` (`0` in RESP2).
  A selected path whose total weight exceeds the double range returns a
  `GOVERFLOW` error in either mode.
- **RESP3 Native Types & Typed Error Prefixes**: Under RESP3 (`HELLO 3`),
  `found` (`G.SHORTESTPATH`) and `truncated` (`G.SUBGRAPH`) reply as native
  Booleans (`#t`/`#f`), and numeric doubles (`weight`, `total_weight`, `score`,
  `dead_adj_ratio`) reply as native Doubles (`,...`); RESP2 auto-downgrades to
  integers (`1`/`0`) and bulk strings. Domain errors carry typed prefixes:
  `GNODENOTFOUND`, `GNODEEXISTS`, `GEDGENOTFOUND`, `GSUPERSEDED`, `GDEPTHLIMIT`,
  and `GOVERFLOW` (syntax/arity errors remain `ERR`, type mismatches remain
  `WRONGTYPE`).

## Writes, recovery and monitoring

Graph writes invalidate `WATCH` on changes, including a completed graph
replacement. Rejected commands, unchanged updates, missing deletions and
partial uploads leave watched transactions intact. `G.EDGE.ADD` now uses
the slow ACL category and omits the `fast` flag. Review ACLs based on
`@fast` or `@slow` when upgrading.

`G.LOADCHUNK` is an internal restore command. For interactive use, send
consecutive chunks starting at 0 over one direct client connection. Only one
transfer may own a database/key pair. Other connections cannot append to or
replace it. An immediate identical first-chunk retry is idempotent. A conflicting
start on the same connection cancels the upload and requires a restart.
Serialize uploads on that connection. The five-argument protocol carries no
independent transfer ID or checksum. Staging expires after 60 seconds of
inactivity and shares a 256 MiB budget. The target must be empty or a graph.
The final chunk rechecks its type before replacing it.

AOF and replication replay can restore larger graphs and earlier cross-type
replacements. Historical replacements notify indexes to remove the old
document. Plan for the encoded graph and the decoded graph to coexist in memory.
Sparse edge IDs retain their values without allocating records for unused IDs.
Filling a gap leaves existing edge records in place.

`DEBUG DIGEST` now includes entire successor chains. Collect new reference
digests after upgrading. `G.INFO` and `MEMORY USAGE` estimate both copies of
long external IDs. `INFO GeminiGraph` reports `persistence_counter_scope` as
`process_local_key_callbacks`. The `rdb_saves`, `rdb_loads` and `aof_rewrites`
counters track key callbacks in this process. For example, `SAVE` and `DUMP`
can advance the parent counter. Child process counters for `BGSAVE` and
`BGREWRITEAOF` remain private to those processes. Use the server's
`INFO persistence` for background job status.

## Runtime Configuration (`CONFIG GET/SET`)

All parameters support Valkey 9.1+ native `CONFIG GET/SET` and `CONFIG REWRITE` (module namespace `GeminiGraph.*`):

| Parameter | Default | Range | Description |
|---|---|---|---|
| `GeminiGraph.max-depth` | `10` | `1 .. 64` | Maximum allowed traversal depth for `G.SUBGRAPH` and `G.SHORTESTPATH` |
| `GeminiGraph.default-max-nodes` | `1000` | `1 .. 1000000` | Default `MAX_NODES` budget for `G.SUBGRAPH` |
| `GeminiGraph.default-max-edges` | `5000` | `1 .. 5000000` | Default `MAX_EDGES` budget for `G.SUBGRAPH` |
| `GeminiGraph.ppr-max-iters` | `50` | `1 .. 500` | Upper bound on `ITER` for `G.PPR` |

## Examples

```bash
# Build & load
cmake -B build && cmake --build build --target gemini_graph -j
valkey-server --loadmodule ./build/gemini_graph.so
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

## Testing & Further Reading

```bash
# Unit, Fuzz & RDB tests (GTest)
cmake --build build --target graph_test

# Integration tests (TCL) & Search+Graph Agent E2E
tclsh modules/gemini-graph/tests/tcl/graph_test.tcl ./build/gemini_graph.so
tclsh modules/gemini-graph/tests/tcl/graph_agent_e2e_test.tcl ./build/gemini_search.so ./build/gemini_graph.so

# 3-Node Cluster & Soak tests
python3 ci/graph_cluster_test.py ./build/gemini_graph.so
SOAK_DURATION_SEC=20 python3 ci/graph_soak_test.py ./build/gemini_graph.so

# Microbenchmark
cmake --build build --target graph_bench && ./build/modules/gemini-graph/graph_bench
```

- Architecture, memory layout & bi-temporal design: [DESIGN.md](DESIGN.md)
