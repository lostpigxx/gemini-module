# Valkey 9.1.1 Full 9-Module Benchmark Hotspots & Multi-Module Agent Audit (Before vs. After)

> Date: `2026-12-26` · Target: `Valkey server v=9.1.1` (`jemalloc-5.3.0`, Linux `aarch64` container)<br>
> Historical [9.1.1 report](https://github.com/lostpigxx/gemini-module/blob/5395338e68edbb3b0d01ddbb94645ffede5e9636/doc/benchmarks/head_to_head_report.md) and [raw JSON](https://github.com/lostpigxx/gemini-module/blob/5395338e68edbb3b0d01ddbb94645ffede5e9636/doc/benchmarks/head_to_head_results.json) · [Current 9.1.5 measurements](head_to_head_report.md)<br>
> Agent E2E protocol audit JSON: [agent_protocol_audit.json](agent_protocol_audit.json) (`161 checks, 0 findings`) · Demo: [`examples/agent_graphrag/`](../../examples/agent_graphrag/README.md)

This report tracks the full closed-loop cycle of **using real Valkey 9.1.1 9-module benchmarks + a 4-module AI Agent E2E workflow (`ratelimit + queue + search + graph`, RESP2 & RESP3)** to expose design defects and performance hotspots — and verifying every fix with measured before/after numbers.

---

## 1. Functional, RESP3 & Cross-Module Consistency Fixes (22 Findings → 0 Findings)

| Category | Module(s) | Issue Exposed by Agent E2E & Auditor | Fix Applied & Verified |
|---|---|---|---|
| **P0 Bug** | `gemini-search` (`FT.HYBRID`) | `WITHSCORES` + `NOCONTENT` silently dropped scores in both RESP2 and RESP3; RESP3 nested `__hybrid_score` in `extra_attributes` instead of top-level `"score"`. | Fixed across sync, async, and cluster scatter-gather paths (`search_query_cmds.cc`, `cluster_coordinator.cc`): RESP3 always emits top-level `"score"` via `ValkeyModule_ReplyWithDouble`; RESP2 `WITHSCORES NOCONTENT` emits inline score after `doc_id`. |
| **P1 Ergonomics** | `gemini-ratelimit` (`RL.SETTLE` / `RL.RELEASE`) | Clamped `remaining=0` and omitted `debt` after over-budget `MAX_DEBT` settlement, requiring an extra `RL.INFO` round-trip. | Added `debt` to `SettleRuleDelta` (`rl_types.h`, `rl_engine.cc`, `rl_commands.cc`), matching `RL.INFO`. |
| **RESP3 Booleans** | `ratelimit`, `queue`, `graph` | 9 boolean fields (`allowed`, `settled`, `duplicate`, `ok`, `paused`, `found`, `truncated`) returned RESP3 int `0/1`. | Switched all 9 to `ValkeyModule_ReplyWithBool` (native `#t`/`#f` in RESP3, automatic `1`/`0` in RESP2). |
| **RESP3 Doubles** | `gemini-graph` | `weight`, `total_weight`, `score`, `dead_adj_ratio` returned string-encoded bytes under RESP3. | Switched to `ValkeyModule_ReplyWithDouble` (native RESP3 `double`, automatic string in RESP2, matching `FT.SEARCH`/`FT.HYBRID`). |
| **Typed Error Codes** | `ratelimit`, `queue`, `graph` | Domain errors used generic `ERR ...` prose instead of machine-parseable prefixes like `gemini-crdt` (`CRDTSTALE`/`CRDTKEY`). | Standardized domain error prefixes: `RLDUPLEASE`/`RLRULENOTFOUND`/`RLMAXRULES`/`RLMAXLEASES`/`RLCONFLICT`/`RLOVERFLOW`; `QNOTFOUND`/`QEXISTS`/`QBADSTATE`/`QLEASEMISMATCH`/`QLEASEEXPIRED`/`QMAXJOBS`/`QDEPNOTFOUND`/`QDEPCYCLE`; `GSUPERSEDED`/`GNODENOTFOUND`/`GNODEEXISTS`/`GEDGENOTFOUND`/`GDEPTHLIMIT`/`GOVERFLOW`. |
| **Naming & Shape** | `queue`, `graph` | `Q.DEQUEUE` returned `attempt` while `Q.GET` returned `attempts`; `G.PPR` returned `[[node, score]]` vs `G.NEIGHBORS` `[{node, ...}]`. | Aligned `Q.DEQUEUE` to `attempts`; aligned `G.PPR` to `[{node, score}]` maps. |
| **Build Hygiene** | `.dockerignore` | `Dockerfile.valkey9` sent `5.23 GB` context due to `tools/crdt-syncer/target/`. | Excluded `tools/crdt-syncer/target/`; context dropped to `< 3 MB`, rebuilds dropped from `114 s → 16 s`. |

---

## 2. Performance & Memory Hotspots: Before vs. After (Valkey 9.1.1)

### Post-review measurements at `6578f27`

The [full report](https://github.com/lostpigxx/gemini-module/blob/5395338e68edbb3b0d01ddbb94645ffede5e9636/doc/benchmarks/head_to_head_report.md) and [raw results](https://github.com/lostpigxx/gemini-module/blob/5395338e68edbb3b0d01ddbb94645ffede5e9636/doc/benchmarks/head_to_head_results.json) cover all nine modules. Vector loading used the same 16-item pipeline on all servers. The Valkey Search 1.0.3 comparison enabled the coordinator on every cluster node. Both engines returned a known vector from every shard through each coordinator. All four single-node and cluster runs completed with zero request errors. The runner now rejects incomplete measurements.

- Search refreshed ownership before scatter. Filtered KNN on three nodes processed **23,304.2 QPS** with **0.455 ms P99** and **0 errors**. The earlier 50 ms cache could omit documents immediately after migration. Its throughput is excluded from the comparison.
- Graph used 5,000 nodes and 25,000 unique directed edges after 1,000 replacements. All 5,000 current adjacency sets matched. A two-hop traversal from three seeds can reach 93 nodes and 90 edges. A bound of 100 for each avoids order-dependent truncation. All 1,200 seed triples matched on nodes and directed endpoints in full, compact and Lua replies. COMPACT returned typed triples at **7,065.2 QPS** and Lua returned endpoint pairs at **5,999.6 QPS**. The previous comparison used stale edges and a 50-node limit and has been withdrawn.

### Original optimization measurements

These earlier measurements describe individual optimizations and use their original datasets. The graph topology and vector loading method changed during review.

| Module | Metric / Workload | Before | After | Improvement |
|---|---|---:|---:|---:|
| **`gemini-ratelimit`** | 5,000 Tenants Memory (3 rules + 2 leases) | `18.660 MB` | **`5.652 MB`** | **-69.7% (3.30× smaller)** |
| **`gemini-ratelimit`** | 3-rule Tenant, 1 active lease (`MEMORY USAGE`) | `3,584 B` | **`816 B`** | **-77.2% (4.39× smaller)** |
| **`gemini-ratelimit`** | `rl_bench` 3D `ACQUIRE+SETTLE` / GCRA | `1.81M` / `21.6M` ops/s | **`5.18M` / `44.0M` ops/s** | **2.86× / 2.04×** |
| **`gemini-queue`** | `sizeof(JobRecord)` / `QueueJobSlot` | `384 B` / `400 B` | **`144 B` / `152 B`** | **-62.5% / -62.0%** |
| **`gemini-queue`** | 30,000-Job Backlog Memory (`MEMORY USAGE`) | `18.775 MB` | **`9.275 MB`** | **-50.6% (2.02× smaller)** |
| **`gemini-queue`** | `q_bench` 50k Fill / Batch-32 Deq / 16k DAG ACK | `1.36M` / `1.91M` / `3.15 ms` | **`4.66M` / `3.66M` / `0.82 ms`** | **3.43× / 1.92× / 3.85×** |
| **`gemini-graph`** | `G.PPR` Unit (5k nodes, 25k non-unit edges, 20 iters) | `384 QPS` (`2.82 ms` P99) | **`2,248 QPS` (`0.50 ms` P99)** | **5.85× faster** |
| **`gemini-graph`** | `G.PPR` `WEIGHTED_SEEDS` (5k/25k, 20 iters) | `385 QPS` (`2.83 ms` P99) | **`2,065 QPS` (`0.78 ms` P99)** | **5.37× faster** |
| **`gemini-graph`** | `graph_bench` 50k nodes / 250k edges PPR | `106.63 ms/q` | **`9.13 ms/q`** | **11.7× faster** |
| **`gemini-search`** | `BM25 Single` (`@title:<w>`, 10k docs) | `10,889 QPS` (`0.20 ms` P99) | **`23,822 QPS` (`0.09 ms` P99)** | **2.19× (2.96× vs Redis Stack)** |
| **`gemini-search`** | `BM25 + TAG` (`<w1> <w2> @cat`, 10k docs) | `2,989 QPS` (`0.42 ms` P99) | **`13,094 QPS` (`0.11 ms` P99)** | **4.38× (2.56× vs Redis Stack)** |
| **`gemini-crdt`** | Rust `gemini-crdt-syncer` vs Python (3k keys) | Direct `13.5k` / HTTP `23.5` k/s | **Direct `66.1k` / HTTP2+zstd `69.7k` k/s** | **4.90× / 2,965×** |

### Key Implementation Techniques Behind the Gains
- **`gemini-ratelimit`**: Small-lease inline mode (`kSmallLeaseCap = 12`) with lazy `IndexedLeases*` allocation & drain-to-0 demotion, `CompactVec<T>` exact-growth storage, `InlineVec<T, N>` stack buffers, and zero-alloc `ValkeyModule_Replicate` fast paths.
- **`gemini-queue`**: Cold-split `JobExtra*` for optional/DAG fields (`extra == nullptr` for standard queued jobs), compact 5 B/bucket H2-tagged `SlotIdIndex`, and zero-copy stack-buffered `DequeueViews` + direct replication.
- **`gemini-graph`**: Dense/adaptive-sparse SoA PPR with lazy per-node CSR transition cache and L1 early convergence (`1e-6`), flat open-addressed BFS in `ExtractSubgraph`, and `G.SUBGRAPH ... COMPACT` `[src, dst, type]` triple mode.
- **`gemini-search`**: Monotonic `PostingList::Cursor` (`AdvanceTo` galloping), zero-copy `TagIndex` → `TextIndex` `DocCandRef` driving, deduplicated `ExpandStemTerms`, `TryEvaluateFastAndLimit` with `std::partial_sort`, lock-free atomic config cache, per-query topology refresh with a 256-word atomic slot bitmask, single-CRC RPC decode, and immediate pre-`poll()` socket flush.

---

## 3. Original verification summary (Linux Valkey 9.1.1 containers)

- **Multi-Module AI Agent E2E (`examples/agent_graphrag/demo.py`)**: `--mode full --protocol both` **161/161 checks, 0 findings** + `--mode graphrag` PASS.
- **Cross-Module SDK Compatibility (`ci/sdk_compat_test.py`)**: All 9 modules PASS under both **RESP2** and **RESP3**.
- **Shared-Library Symbol Isolation (`ci/check_so_exports.sh`)**: All 9 `.so` binaries export only whitelisted `ValkeyModule_OnLoad` / `ValkeyModule_OnUnload`.
- **Module Unit / ASan / Tcl / Cluster / Soak Suites**:
  - `gemini-ratelimit`: 48/48 CTest (Release + ASan/UBSan 0 leaks), 265/265 Tcl, 13/13 Repl, Cluster & Soak PASS.
  - `gemini-queue`: 61/61 CTest (Release + ASan/UBSan/LSan 0 leaks), 23/23 Tcl, 11/11 Repl, Cluster & Soak PASS.
  - `gemini-graph`: 34/34 CTest, 326/326 Tcl, 14/14 Agent E2E Tcl, Cluster & Soak PASS.
  - `gemini-search`: 484/484 CTest, 433/433 Tcl PASS.
