# Changelog

All notable changes to `gemini-module` are documented in this file.

## [Unreleased]

> All modules currently remain **unstable**. Commands, configuration and internal RDB/AOF/AUX/RPC formats can change on `main` without compatibility with historical snapshots.

### Cluster soak migration recovery

- Interrupt a successful key transfer before the slot handoff. Verify ownership and key placement on all six nodes, return misplaced keys without overwriting conflicts, and check recovered data against the original model. The fault test leaves production replication and write acknowledgements unchanged.

### Bloom failover regression

- Reproduce one missing BF member after a controlled replication interruption. Pair each insert with a same-slot native counter, verify the takeover history and compare both nodes before and after continuing on the same filter. Keep the original membership check and production writes unchanged.

### Internal module packages

- Replaced the global tag release workflow with a read-only rehearsal for Bitmap, Bloom or JSON. Native Linux CI validates the single-library archives and records their exact SHA256 digests. All builds remain unstable. No tag can trigger publication.

### Bloom membership checks in the soak harness

- Preserve the existing filter's samples and expiry when `BF.ADD` returns 0 on a singleton. Record add replies and failed membership probes in the operation journal. Trace delayed reads from the initial `EXISTS` only when a member sample is available. Module writes and replication are unchanged.

### Independent module versions

- Each library reports its own version, development status, build type and Git SHA. A sibling JSON file records the linked library's SHA256. Bitmap, Bloom and JSON now register their independent 1.0.0 targets as `10000` in `MODULE LIST`. The other six retain `10502`. All nine remain unstable. Independent version reporting itself does not alter persistence formats.
- Incremental builds now refresh the module Git SHA after consecutive commits in a regular checkout, including when CMake runs from the build directory.

### Release readiness tracking

- Defined how to compare module writes with native commands during asynchronous failover. The [Q1 and C2 criteria](doc/release-readiness.md#q1-故障与恢复预算) require evidence for every missing write and separate data loss from recovery time. Default write behavior is unchanged.
- Updated the [shared tracker](doc/release-readiness.md) with independent 1.0.0 acceptance plans for Bitmap, Bloom and JSON, including all three deployment topologies and all five Bloom data structures. No release or version change was made.

### Cluster soak reads

- Treat a redirected CMS pre-write EXISTS as a rejected operation only after confirming the promotion and the original hot counter on both nodes. Discard the stale route without replaying or sending the increment.
- During shard outage tracing, count a standalone `JSON.GET` redirect as a failed read and discard the stale route only after confirming the promotion, slot owner and full document on both nodes. Keep the rejection and the independent observations in the report. Coverage requires a complete, successful batch sent after observing the outage and before cluster and replica recovery. Replies may arrive later. The checker never replays writes.

- Both Cluster workers now send direct coordinator reads once and check the selected primary before each command. This prevents redis-py from replaying a Search request on a restarted former primary. The soak records failed reads in its operation journal and reports unexpected connection, timeout and cursor cleanup failures. Module behavior and write routing are unchanged.

### Bloom Cuckoo filter precision and deletion

- **Breaking change.** CF uses 16-bit fingerprints, RDB encoding 2 and a versioned SCANDUMP header. [Rebuild v1 filters offline from source data](modules/gemini-bloom/README.md#rebuilding-cuckoo-filters). Old command AOFs can load with missing or changed keys. Do not reuse old data directories or mix builds.
- Slot storage doubles. Capacity is limited to 2^29 items before bucket rounding. The 1 GiB layer and 2 GiB chain limits remain in effect.
- `CF.DEL` selects the matching layer with the most buckets to preserve remaining occurrences after legal deletions. The [B2 precision check](ci/bloom_cf_accuracy.py) covers both former overcount cases and cross-layer collisions with unchanged budgets.

### Bitmap command regression coverage

- The SDK suite checks Bitmap replies against Python sets over RESP2 and RESP3, including unsigned ID types, pagination, cursor termination and the effects of `RB.OP` on contents, TTLs and keyspace notifications.

### `crdt-syncer` and `gemini-graph` complexity decomposition

- `crdt-syncer`: Split all remaining `CCN > 25` and `NLOC > 150` functions (`gmcd::decode_context` CCN 27 → 11, `syncer::process_peer_batch` CCN 36 → 9 / NLOC 262 → 78, `main::cmd_run` CCN 48 → 14 / NLOC 274 → 108, and `Metrics::new` NLOC 155 → 128) into cohesive stage/service helpers, clearing all `NLOC > 150` and `CCN > 25` violations in `crdt-syncer`, and added malformed-section unit tests for `decode_context`.
- `gemini-graph`: Decompose all 8 remaining `CCN > 25` functions — `DecodeGraph` (CCN 49 → 6), `FindShortestPath` (CCN 33 → 6), `CmdEdgeAdd` (CCN 32 → 9, reusing `ReplicateWithConcreteTs`), `CmdNeighbors` (CCN 27 → 8), `CmdSubgraph` (CCN 47 → 15), `CmdShortestPath` (CCN 31 → 13), `ParsePpr` (CCN 40 → 5), and `CmdLoadChunk` (CCN 31 → 13) — sharing `ParseCountedStrings`, `TryParseCommonFilterOption`, and `ParseTimestampArg`, clearing all `CCN > 25` violations in `gemini-graph` while reducing repeated 15-line windows repo-wide (59 → 52), and added `DecodeGraph` boundary unit tests.

### CRDT merge, delta extraction, and compaction decomposition

- `gemini-crdt`: Decompose the last three `CCN > 25` functions in the module — `CrdtState::Merge` (CCN 178 → 15, NLOC 426 → 48), `CrdtState::ExtractDelta` (CCN 61 → 12, NLOC 139 → 26), and `CmdCompact` (CCN 66 → 16, NLOC 172 → 30) — into single-responsibility helpers with shared writer-reclamation checks (`WriterReclaimedIn`), clearing all `NLOC > 150` and `CCN > 25` violations in `gemini-crdt` with unchanged behavior.
- `modules/gemini-crdt/tests/crdt_object_test.cc`: Add boundary unit tests covering tombstone conflict generation filtering, peer-only merge `data_changed` semantics, `ExtractDelta` upgrade to `full` on reclaimed requester writers, and `FULL` delta writer reclamation with `remap_out` and `kMaxWriters` crediting/atomic rejection.

### JSON command regression coverage

- Both RESP protocols now check 420 fixed inputs and report coverage for every registered JSON command. The SDK suite also tests depth, regex, path evaluation and reply limits, including the final document after a rejected write.

### Reference workloads and recovery budgets

- Added [Q1 inputs](ci/fixtures/q1_workload.py) and [proposed acceptance budgets](doc/release-readiness.md#q1-参考负载) for Bitmap, Bloom and JSON. A standalone [CF reproduction](doc/release-readiness.md#q1-单机抽查) shows a false negative after deleting an inserted item from a scaled filter. Bloom B2 remains blocked.

### Chunk staging decomposition

- `include/gemini_chunk_staging.h`: Split `ChunkStagingTable::FeedImpl` (CCN 55 → 13, NLOC 128 → 35) into five private helpers (`ResolveKeyScopedInteractive`, `ValidateContinuationOrder`, `CheckInteractiveLimits`, `StartChunkSequence`, and `AppendContinuationChunk`) with documented input, ownership, and failure-state invariants, reducing `include/` CCN > 25 functions from 1 to 0 with unchanged behavior.
- `tests/gemini_common_test.cc`: Add unit tests covering invalid chunk index/total bounds, 3-chunk transfers, `next_idx` out-of-order erasure, chunk-0 replacement vs continuation byte-budget enforcement and `max_entries` interaction, exact chunk-0 retry TTL refresh and single-chunk conflict semantics, replay vs interactive ownership/eviction isolation, and streaming callback failure cleanup.

### Cluster recovery regressions

- JSON mutations now check the document against the expected version and digest before modifying it. A shard recovery fails when replicas do not catch up. Optional traces now include indexed HASH writes.
- [C2](doc/release-readiness.md#c2-分片恢复回归) checks acknowledged writes and the full set of successful replies on both nodes. It also detects repeated increments, substituted Bitmap members and elections back to the original port. Rollbacks after successful replies still block Cluster acceptance for Bitmap, Bloom and JSON.
- The single-writer probe now fails on unexpected command rejections, including when another write in the same batch receives a replica acknowledgement. Only fully successful batches with a verified acknowledgement extend the confirmed prefix. Both nodes must still retain every successful write in a partial batch.
- The [single-writer experiment](doc/release-readiness.md#c2-旧主写入与接管副本核验) can now verify the designated replica's identity and replication history after each WAIT, and optionally reject stale writes on the server. Unconfirmed writes require reconciliation. Successful JSON, BF and CMS writes still rolled back during automatic failover.

### Cluster outage diagnostics

- Add opt-in [per-command traces and single-module controls](doc/soak/outage-evidence.md) for shard recovery. After failover, the probes observed rollback of JSON, BF, CMS, Bitmap and same-slot native counter writes that the former primary had reported as successful. Cluster acceptance remains blocked.
- Preserve completed workload replies and errors when the optional `CLIENT ID` or `INFO` diagnostics fail. The trace records diagnostic errors separately so a successful write still updates the shadow model.

### JSON command regression coverage

- The SDK suite now checks 321 JSON command cases over both RESP2 and RESP3. It verifies replies, errors and the stored document after each command, including failed writes.

### Maintainability gate and quality rules refinement

- `ci/maintainability.py`: Exclude confirmed pure Rust `#[cfg(test)]` `mod`/`fn` blocks while preserving production line numbers (failing closed to preserve source on unsupported or unclosed syntax), exclude `include/mock_valkeymodule_io.h` and `include/gemini_fuzz_env.h` without filtering unrelated `fuzzy*` headers, and scope Lizard suppression checks (`GENERATED CODE` / `#lizard forgive`) strictly to comment tokens instead of raw substring matches.
- `.clang-tidy`: Extend `HeaderFilterRegex` to cover `.hpp` headers in addition to `.h` while continuing to exclude `include/third_party/`.
- Docs (`AGENTS.md`, `CLAUDE.md`, `doc/maintainability.md`): Remove the conflicting unconditional `git push` after every commit in `CLAUDE.md`, clarify high-risk negative-control triggers, document incremental refactoring guidance for legacy high-CCN functions, and align host pre-check vs Linux formal verification wording.

### JSON read-path optimization

- `gemini-json`: Added interned key-ID caching (`ObjectGetByInternId`) across `PathSegment`, `FilterStep`, and `UnionMember`, templated read-only path evaluation (`EvaluateSimplePathReadOnly` / `EvaluatePathReadOnly`) that skips `PathMatch` construction and object-key copies, added O(1) root/MRU hits in `PathLruCache`, added buffer-reusing serializers (`JsonSerializeInto` / `JsonSerializeSingleArrayInto` / `JsonSerializeArrayInto`) with a clean-string fast path, and added a zero-`AutoMemory` single-path fast path in `JSON.GET` (plus cached path reuse in `JSON.MGET`).

### `gemini-bitmap` materialized `RB.OP AND` & dense memory optimization

- Compacted `BitsetContainer` to an exact 8,192-byte (8 KiB) allocation by storing `bitset_card` in `Container`'s existing alignment padding (`sizeof(Container) == 16`), cutting 1M-bit dense bitmap memory by 20% (`160.37 KB` → `128.37 KB`, parity with native Valkey bitmaps).
- Upgraded NEON and AVX2 bitset popcount/store kernels to block-accumulated reductions (cutting NEON horizontal reductions from 256 to 1 per container), eliminated redundant zero-fill/memcpy/run-scan work on dense `Bitset × Bitset` operations, and added non-aliased in-place destination reuse (`Roaring32::AssignAnd` / `BitmapAndInto`) in `RB.OP AND` (boosting dense 1M-bit `RB.OP AND` from `45.6k` to `81.5k` QPS on Valkey 9.1.5, 1.24× vs native `BITOP AND`).

### RateLimit lease scaling and Queue dequeue/memory optimization

- `gemini-ratelimit`: Added an O(1) earliest-expiry fast path in `ReadConcurrency` and `ActiveLeaseCountAt` when no indexed lease has expired yet, and eliminated redundant `ReadConcurrency`/`EvaluateRule` re-evaluations on already-rejected rules in `EvaluateCosts`.
- `gemini-queue`: Introduced 16-byte exact-size `CompactRmString` (15-byte inline SSO + exact-size heap allocation with active defrag support) for `job_id`, `payload`, and inline `worker_id` (eliminating per-job 240 B `JobExtra` heap allocations during `Q.DEQUEUE`), shrank `ReadyEntry` from 24 B to 16 B by dropping redundant `gen`, and added a due-head fast short-circuit in `DequeueViews` before invoking `Tick`.

### Graph PPR, subgraph, and edge storage optimization

- `gemini-graph`: Added a Hybrid Sparse-Push to Transposed Dense-Pull transition with a mutation-invalidated `PprPullCsr` cache and fused L1 convergence tracking in `ComputePPR`, upgraded `ExtractSubgraph`'s `FlatIdSet` to a 256-slot stack-inline hash set, and shrank `EdgeRecord` from 80 B to a single 64 B cache line via lazy `LazyPropVec` edge property allocation (with active defrag support).

### `gemini-timeseries` raw `TS.RANGE` decode & reply optimization

- Replaced bit-by-bit `GorillaDecodeStream` DoD/value branching with `std::countl_one` peek/consume helpers (`GorillaDecodeFirstDelta`, `GorillaDecodeDoD`, `GorillaDecodeValue`) in `ts_gorilla.h`.
- Added chunk-summary pre-sizing (`ReserveRawRangeOutput`, capped for `COUNT`, `FILTER_BY_TS`, and `FILTER_BY_VALUE`) and an interior-chunk fast path in `ExecuteRangeQuery`, eliminating geometric vector reallocations during raw `TS.RANGE`/`TS.REVRANGE`/`TS.MRANGE` scans without over-reserving on selective filters.
- Optimized RESP2 sample replies (`ReplyWithSampleValue`) with `std::to_chars` + exact-length `ValkeyModule_ReplyWithStringBuffer` (preserving RESP2 Bulk String `$` wire compatibility, RESP3 native doubles, and `nan`/`inf`/`-inf`/`-0` edge cases).

### Bloom sketch reads

- Share read-only key checks and INFO reply framing across CMS, Top-K and T-Digest. Return one
  integer per binary item in argument order for CMS.QUERY, TOPK.QUERY and TOPK.COUNT.

### Search aggregate shard replies (Phase 105)

- Decode raw rows and partial groups in place for distributed `FT.AGGREGATE` and `FT.PROFILE`.
  Share field validation and retain only complete entries when a shard reply is malformed.

### CRDT delta merges

- Separate `CRDT.MERGE` recovery checks, change publication and context replies. Preserve the
  distinction between an empty delta, a peer update and a change to the stored data.

### Search cluster request decoding (Phase 104)

- Share binary parameter and slot range decoding across distributed `FT.SEARCH`, `FT.HYBRID` and
  `FT.AGGREGATE` requests. Keep field order, size limits and partial decoding behavior unchanged.

### CRDT observed removals

- Share the single removal event for `CRDT.CLEAR`, `CRDT.SET.REM` and `CRDT.MAP.DEL`. Check pending
  counter recovery before clearing, deleting or overwriting a field. Preserve concurrent updates.

### JSON serialization

- Share array and object formatting across documents and JSONPath replies. Keep reply wrappers
  outside the document depth limit and include formatting in the reply byte limit.

### Queue background scheduling

- Separate the timer's due-key checks from `Q.TICK` execution. Preserve round-robin scheduling
  across databases and charge cleanup and complete dependency cascades to the shared budget.

### Search KNN query suffixes (Phase 103)

- Read KNN clauses directly from the query and validate optional arguments together.
  Preserve option order, duplicate overrides and error precedence across search, aggregation and diagnostics.

### Search distributed BM25 term statistics (Phase 102)

- Share field selection and stemming rules with query evaluation. Reuse each shard’s distinct terms
  to compute document frequencies for two-phase `FT.SEARCH` and `FT.HYBRID` scoring.

### Queue delivery retries

- Use the same validated `Q.NACK` options for local updates and replication. Preserve binary errors,
  the primary's timestamp and the difference between immediate retries and configured backoff.

### CRDT state validation

- Share generation, counter and tombstone checks between GMCD decoding and invariant diagnostics.
  Keep local events, peer deltas and complete states distinct when checking observed dots.

### JSON multi-key writes

- Share child path evaluation and depth checks between `JSON.SET` and `JSON.MSET`.
  Repeated keys see earlier edits in the same batch. Only a successful batch publishes changes and notifies observers.

### Search English stemming (Phase 101)

- Share ordered suffix rules for English indexing and query expansion. Preserve existing stems and
  handle possessives that leave an empty word without reading past its end.

### Queue dead-letter replay

- Parse `Q.DLQ.REPLAY` selectors once and replicate the same ID order, count, policy and timing.
  Keyword-named jobs keep their literal IDs through replication and AOF recovery.

### Queue enqueue decisions

- Resolve job IDs and dependencies before eviction. New and replayed jobs share parent links and
  scheduling rules while retaining the original deduplication windows and error order.
  Keep siblings in creation order on replay and reload without sorting already ordered links.

### RateLimit chunk imports

- Separate `RL.LOADCHUNK` request validation, staging, installation and replication.
  Count accepted chunks even if final validation fails. Only successful imports replace the key and propagate.

### Search field expressions (Phase 100)

- Use the same parser for quoted phrases, grouped queries and expanded words with or without a field name.
  Keep tag values, range parameters and vector attributes scoped to their own expressions.

### CRDT counter merges

- Share the folded-generation reset rules for standalone and Map counters in both merge directions.
  Preserve writer remapping, conflict counts and the visibility of live counters whose sum is zero.

### JSON.SET conditional writes

- Check NX and XX consistently for keys and matched paths, and share missing-leaf errors with JSON.MSET.

### RateLimit snapshot decoding

- Decode complete GMRL v1 records directly from the input and buffer partial records across AOF chunks.
  Rule and lease counts share checks that distinguish invalid data from direct import limits.

### Search suggestion dictionaries (Phase 99)

- Share key lookup and dictionary updates across local, forwarded and replayed suggestion commands.
  Updates preserve the key expiry and deleting the last suggestion removes the key.

### Queue tick scheduling

- Share live deadline checks between Q.TICK and the wake-up index. Preserve cleanup rotation, equal-deadline
  ordering and the full cost of an atomic dependency cascade across dequeue, timer and replay paths.

### CRDT writer retention

- Share the writer references used by generation folding, table compaction and GMCD v2 encoding.
  Scan live entries directly and keep reset writers and both sides of tombstones until they are no longer needed.

### Cluster FT.SEARCH replies (Phase 98)

- Share row encoding across standalone and clustered searches. RESP2 and RESP3 retain their score,
  sort key and payload formats, including missing payloads and KNN distance projections.

### RateLimit rule writes

- Share key lookup, allocation and cleanup between RL.RULE.SET and RL.THROTTLE. Install a new limiter
  only after a successful, admitted write. Preserve existing keys, expirations and WATCH on rejection.

### JSON read-only paths

- Share optional path evaluation for JSON.TYPE, JSON.ARRLEN, JSON.STRLEN, JSON.OBJLEN, JSON.OBJKEYS and JSON.RESP.
  Preserve legacy root replies, repeated JSONPath matches, compact numeric storage and structured reply limits.

### Queue snapshot decoding

- Check GMQU v2 job and dedup counts against the shared byte budget before resetting the queue.
  Job records and retained dedup entries now use the same state validation during RDB and AOF loads.

### CRDT soak startup

- Reserve the four Valkey ports and the syncer's HTTP port until each child is launched. Keep the same
  endpoints across restarts and failover, and continue to reject an unexpected Valkey PID. Reject a fixed
  port range that cannot fit four valid server ports.

### Search failover checks during slot migration

- Require all three nodes to agree on slot ownership and Search roles before the migration test issues FT.DROPINDEX DD.
  The former primary must also follow the promoted node and catch up within the existing takeover deadline.

### RateLimit cost options

- Share COST and NOW parsing between RL.ACQUIRE and RL.PEEK. Preserve their distinct LEASE handling, error
  order, read-only predictions and replication of the resolved lease duration.

### JSON container comparisons

- Share exact numeric comparisons across JSON.ARRINDEX and JSONPath filters. Preserve compact array storage,
  evaluation limits and object equality regardless of key order. JSON.MERGE retains its stricter comparison.

### CRDT counter decoding

- Share GMCD v2 counter validation between standalone counters and map fields. Keep signed 128-bit limits,
  writer ordering and the distinct causal coverage rules for snapshots, peer deltas and local events.

### Queue dequeue claims

- Share Q.DEQUEUE job selection, lease handling and deterministic replay between immediate and blocked consumers.
  Preserve option errors, worker IDs and the explicit clock across wakeups.

### Bloom T-Digest centroid rebuilds

- Separate the in-place sweep over sorted observations from validation and storage. Batch flushes, merges and
  read-only query copies retain the same alternating sweep direction, tail weights and exact endpoints.

### Bloom merge key declarations

- Share command registration and counted key positions for CMS.MERGE and TDIGEST.MERGE. Keep the destination
  writable and the declared sources read-only, including aliases and keys named like trailing options.

### Bloom sketch creation and AOF replay

- Share ownership transfer and failure cleanup for newly created and restored sketches. Keep the existing memory
  budgets, single-payload T-Digest replay and byte-offset replay for large Count-Min and Top-K sketches.

### JSON merge comparisons

- Reuse the parsed JSON.MERGE path and compare numeric arrays in either storage layout without boxing them.
  Strict comparisons preserve numeric types, signed zero and object key order so unchanged patches keep WATCH and TTL intact.

### Queue enqueue options

- Separate Q.ENQUEUE option parsing from queue updates and deterministic replication. Preserve repeated
  options, dependency order, deduplication, error precedence and the primary's effective lease duration.

### JSON numeric updates

- Share validation, overflow checks and writes for JSON.NUMINCRBY and JSON.NUMMULTBY. Preserve integer precision,
  one reply per JSONPath match and a single update per location. A non-finite result or failed array conversion leaves every
  target unchanged.

### RateLimit rule options

- Use the same option definitions for RL.CREATE, RL.RULE.SET and replication. Preserve per-algorithm
  validation, repeated options, default GCRA bursts and concurrency lease durations.

### Bloom T-Digest read commands

- Share batch validation and reply handling across quantile, CDF and rank queries. Read pending observations through
  one private merged view per command and preserve RESP2 and RESP3 numeric types and boundary values.

### Valkey test server readiness

- Close self-connected loopback sockets before probing standalone and replication test servers. Keep
  the startup deadlines, process identity checks and strict INFO validation.

### JSON array commands

- Share validation and deepest-first edits across JSON array writes. Preserve one reply per path match and one write
  per array location. Use the same exact integer conversion for ARRINDEX on compact arrays and JSON equality checks.

### Queue and RateLimit renewal checks

- Check renewal deadlines against Valkey time on the same connection to avoid false failures at client clock
  boundaries. Keep the exact TTL bounds and the implicit server timestamp for both commands.

### Bloom T-Digest persistence

- Share centroid validation and sketch restoration between RDB and TDIGEST.LOADCHUNK. Keep both formats unchanged
  and preserve the order of buffered observations independently of the sorted centroids.

### TimeSeries read options

- Share label and filter parsing across TS.MGET and both multi-series range commands. Forward and reverse
  range queries now validate bounds, alignment and aggregation options together, preserving error order and
  the GROUPBY input limit for EMPTY buckets.

### Bloom and Cuckoo filter creation and transfer

- Share filter creation, memory checks and key ownership for explicit reserves, first writes and chunk imports.
  Keep separate option limits, layer formats, Cuckoo item counts, Bloom events and replicated cleanup of failed loads.

### Bloom sketch merges

- Share source counting, key discovery and argument storage for CMS.MERGE and TDIGEST.MERGE. Preserve CMS weight
  rounding, destination aliasing, T-Digest compression selection and rollback on allocation failure.

### Aggregate execution (Phase 97)

- Share FT.AGGREGATE query execution across synchronous and worker paths, including streamed GROUPBY, KNN score
  projection and remaining pipeline stages. Reuse shard slot filtering and coordinate the same plan for FT.PROFILE.
- Share cursor registration and RESP2/RESP3 replies while retaining coordinator IDs and protocol-specific field order.

### Aggregate command options (Phase 96)

- Parse each group with its consecutive reducers. Bound REDUCE and SORTBY arguments by their declared counts and share option validation across FT.AGGREGATE, FT.PROFILE and search commands.

### Search command options (Phase 95)

- Share numeric bounds between FILTER and query ranges. Separate field lists, formatting, filters and sorting in the option parser while preserving the restricted option set of FT.EXPLAIN and FT.EXPLAINCLI.

### FT.HYBRID execution (Phase 94)

- Share vector and text evaluation across local and shard queries. Synchronous and asynchronous requests apply the same fusion, pagination and reply formatting while keeping the full hit count and protocol-specific score fields.

### Search scoring (Phase 93)

- Separate text scoring, boolean evaluation and candidate selection for scored queries. Share field selection and filter execution with unscored queries while preserving field weights, global BM25 statistics and per-term DISMAX scores.

### Search query evaluation (Phase 92)

- Separate boolean evaluation, field lookups and AND planning. Share candidate matching and rare-term selection with paged queries while preserving expiry checks, filter order and range distance aliases.

### FT.SEARCH execution and replies (Phase 91)

- Share local query evaluation, result ordering, pagination and reply layout between synchronous and asynchronous searches. Preserve the total hit count for sliced, sorted and WAND results and the existing protocol-specific score and KNN behavior.
- Use the same shard request and scatter limit checks for FT.SEARCH and FT.PROFILE SEARCH.

### `gemini-search` Product Quantization (`QUANTIZATION PQ`, Phase 90)

- Add `QUANTIZATION PQ` to FLAT and HNSW. Each shard trains its own codebook in the background. Use `PQ_NBITS 4|8`, `PQ_M`, `PQ_TRAIN_SIZE` and `PQ_ROTATE ON|OFF` to configure encoding. Inspect `pq_state` in `FT.INFO` to follow training.
- Preserve frozen PQ training samples and trained codebooks across snapshots, including cluster `SKIPINITIALSCAN` recovery. Propagate committed codebooks to replicas and the incremental AOF.
- Use PQ4 SIMD FastScan to prune FLAT candidates while retaining floating-point distances and stable document ID tie-breaking. Optional FP16 or SQ8 reranking applies to both KNN results and range thresholds.
- Correct the inner product distance for FP16 reranking and fix rounding when a FLOAT16 mantissa carries into the exponent.

### Search shard reads (Phase 89)

- FT.SEARCH, FT.HYBRID and FT.AGGREGATE now share slot ownership and index readiness checks. Migration tests verify that all three report pending SKIPINITIALSCAN membership on local and remote shards and resume serving results after synchronization.

### Async FT.SEARCH replies (Phase 88)

- Share RESP2 and RESP3 reply encoding for asynchronous KNN and regular searches. Keep a shared count-only fast path for synchronous and asynchronous queries. Verify counts, errors, binary and missing payloads, projected fields, scores and sort keys with actual executor submissions.

### JSON recursive mutations (Phase 87)

- Share location deduplication, descendant pruning and deepest-first ordering across JSON.SET, JSON.MSET, JSON.DEL, JSON.FORGET, JSON.CLEAR and JSON.MERGE. Object merge patches retain nested targets unless a matched array replaces their subtree. Recursive reads still return repeated matches.

### Valkey 9.1.5 across all nine modules (Phase 86)

- Adopt the official Valkey 9.1.5 module header and use 9.1.5 for local runtime tests, full-stack soak, examples and benchmarks. Rebuild the offline dependency image and the module image before using cached builds.
- Reject stale benchmark images and partial updates to reports from a different Valkey version. Redis Stack and Valkey Bundle remain independent comparison targets.

### Async Search pipelines (Phase 85)

- Pin CI and offline builds to Valkey 9.1.5. Servers running 9.1.0 or 9.1.1 need a server upgrade to 9.1.2 or later to drain partial requests after unblocking. Search warns on affected servers. Regression tests cover long and fragmented FT.SEARCH INKEYS pipelines with actual executor submissions on RESP2 and RESP3.

### Search result filtering (Phase 84)

- INKEYS and GEOFILTER now use the same ordered intersection for ordinary FT.SEARCH requests on the main thread, worker threads and shards. Scored results retain their scores and ordering.

### Bloom and Cuckoo membership

- BF and CF share EXISTS and MEXISTS key handling, loading checks and reply shapes. Bloom still uses its batched lookup path.

### Search query filters (Phase 83)

- Ordinary FT.SEARCH numeric FILTER options now use one implementation for synchronous, asynchronous and shard execution. KNN candidate selection stays separate.

### Valkey 9.1.1 Benchmarks, Multi-Module Agent E2E & Hotspots (Phase 82)

- **All-9-Module Valkey 9.1.1 Head-to-Head Benchmark Suite**: Upgraded `ci/head_to_head_bench.py` (+ `ci/bench_extra_modules.py`, `ci/gen_bench_charts.py`) to Valkey 9.1.1 across all 9 modules, adding `ratelimit` vs EVALSHA Lua, `queue` vs BullMQ-style multi-key Lua, `crdt` + Rust `gemini-crdt-syncer` vs Python syncer (Direct RESP / HTTP/2+zstd / `redb` resume), and `graph` vs Lua Set-BFS. Published updated SVG charts, raw JSON, and before/after hotspot audit in `doc/benchmarks/head_to_head_report.md` and `doc/benchmarks/valkey91_hotspots_and_audit.md`.
- **Multi-Module AI Agent Workflow & RESP2/RESP3 Auditor**: Extended `examples/agent_graphrag/` (`demo.py`, `agent_workflow.py`, `protocol_audit.py`) to exercise `gemini-ratelimit` + `gemini-queue` + `gemini-search` + `gemini-graph` end-to-end under both RESP2 and RESP3 (161 checks, 0 findings).
- **RESP3 & Cross-Module API Convergence (Breaking)**:
  - `gemini-search`: Fixed `FT.HYBRID WITHSCORES NOCONTENT` silently dropping scores across sync, async, and cluster paths; RESP3 now always emits top-level `score` as a native RESP3 `double` (matching `FT.SEARCH`).
  - `gemini-ratelimit`: Added `debt` to `RL.SETTLE`/`RL.RELEASE` adjustment maps; switched `allowed`/`settled` to `ValkeyModule_ReplyWithBool`; standardized typed domain error prefixes (`RLDUPLEASE`, `RLRULENOTFOUND`, `RLMAXRULES`, `RLMAXLEASES`, `RLCONFLICT`, `RLOVERFLOW`).
  - `gemini-queue`: Switched `duplicate`/`ok`/`paused` to `ValkeyModule_ReplyWithBool`; aligned `Q.DEQUEUE` item field `attempt` → `attempts` (matching `Q.GET`); standardized typed domain error prefixes (`QNOTFOUND`, `QEXISTS`, `QBADSTATE`, `QLEASEMISMATCH`, `QLEASEEXPIRED`, `QMAXJOBS`, `QDEPNOTFOUND`, `QDEPCYCLE`).
  - `gemini-graph`: Switched `found`/`truncated` to `ValkeyModule_ReplyWithBool` and floating-point fields (`weight`, `total_weight`, `score`, `dead_adj_ratio`) to `ValkeyModule_ReplyWithDouble`; aligned `G.PPR` replies to `[{node, score}]` maps (matching `G.NEIGHBORS`); standardized typed domain error prefixes (`GSUPERSEDED`, `GNODENOTFOUND`, `GNODEEXISTS`, `GEDGENOTFOUND`, `GDEPTHLIMIT`, `GOVERFLOW`); added `G.SUBGRAPH ... COMPACT` `[src, dst, type]` triple mode.
- **Performance & Memory Hotspot Fixes**:
  - `gemini-ratelimit`: Small-lease inline mode (`kSmallLeaseCap = 12`) with lazy `IndexedLeases*` promotion/drain-to-0 demotion, `CompactVec<T>`, stack-buffered `InlineVec<T, N>`, and zero-alloc replication — cutting 5k-tenant memory **-69.7%** (`18.66 → 5.65 MB`) and boosting `rl_bench` 3D `ACQUIRE+SETTLE` **2.86×**.
  - `gemini-queue`: Cold-split optional/DAG fields into lazy `JobExtra*` (`sizeof(JobRecord)` `384 B → 144 B`), compact 5 B/bucket H2-tagged `SlotIdIndex`, and zero-copy stack-buffered `DequeueViews` — cutting 30k-job memory **-50.6%** (`18.78 → 9.28 MB`) and boosting `q_bench` fill **3.43×** / batch-32 dequeue **1.92×** / 16k DAG ACK **3.85×**.
  - `gemini-graph`: Dense/adaptive-sparse SoA PPR with lazy per-node CSR transition cache + L1 early convergence. The benchmark checks all outgoing neighbor sets after `G.EDGE.SUPERSEDE` and compares the complete two-hop node and edge results for every seed triple before timing.
  - `gemini-search` (Phase 82): Added monotonic `PostingList::Cursor`, zero-copy `TagIndex` → `TextIndex` `DocCandRef` driving, deduplicated `ExpandStemTerms`, `TryEvaluateFastAndLimit` with `std::partial_sort`, lock-free atomic config cache, a per-query ownership refresh with atomic slot masks, single-CRC RPC decode and immediate pre-`poll()` flush. `FT.HYBRID` preserves small scores in RESP2, RESP3 and document attributes across sync, async and cluster queries.
  - The Valkey Search comparison starts all three coordinators, probes every shard from every node, and aborts on worker errors.
  - Queue now shares dependency ordering, lease validation and completion options. RateLimit shares lease removal across settlement and release, and reuses `DefragVector` with a smaller starting capacity.
  - Excluded `tools/crdt-syncer/target/` in `.dockerignore` (reducing `Dockerfile.valkey9` build context from `5.23 GB` to `< 3 MB`).

### CI and releases

- AI contributors now use a separate Git worktree and branch for each task by default.
- CRDT MQ soak tests drain local writes before replica promotion and AOF restart. They fail on replication timeout or worker failure and still require exact counter sums at all three sites.

- Added shared AI development guidelines and a maintainability check for C++ and Rust. CI warns about function length and duplicate blocks formed solely by deletions. It blocks regressions in complexity, new copies and private header dependencies relative to the target branch. Unambiguous parameter renames retain their baseline. Search integration tests now verify numeric filter boundaries on both synchronous and asynchronous paths.
- GitHub Actions now tests and packages Linux x86_64 and ARM64 only. Future releases will no longer include a macOS ARM64 archive.
- Enabled `ENABLE_STDLIB_HARDENING=ON` across all GTest CI jobs (Normal, ASan/UBSan, TSan, ARM64 Release, and AVX2) together with `ci/check_stdlib_hardening_cmake.sh`, added an incremental `.clang-format` + `.clang-tidy` CI gate (`ci/check_static_analysis.sh`), and expanded Clang `libFuzzer` targets plus committed seed corpora and corpus regression (`ci/run_fuzzers.sh`) from 2 modules to all 9 modules (11 fuzzer targets total).
- Fixed a `gemini-ratelimit` `QuotaLimiter::RestoreState` invariant gap discovered by `ratelimit_codec_fuzzer`, rejecting snapshots/chunks whose concurrency `active_slots` disagree with leased reservations, whose lease entries reference missing/mismatched/duplicate rules, whose lease `seq` is zero/duplicate/`>= next_seq`, or whose initialized token-bucket balance is out of bounds.
- Fixed a `gemini-queue` `QueueEngine::Dequeue` wrap-around bug where `next_lease_id == UINT64_MAX` wrapped to `lease_id == 0`, producing an invalid active job state.

### Valkey 9.1+ Only Convergence

- **Valkey 9.1+ Baseline**: Converged all nine modules, Docker builds, CI workflows, and test harnesses to **Valkey 9.1+** (`9.1.1+`). The prior Redis 7 + Valkey 9 dual-compatible state is preserved on archive branch `archive/redis7-valkey9`.
- **Official `valkeymodule.h` & Pure `ValkeyModule_OnLoad`**: Replaced `include/redismodule.h` with official Valkey 9.1.1 `include/valkeymodule.h`, renamed `mock_redismodule_io.h` → `mock_valkeymodule_io.h` and `redis_module_api` → `valkey_module_api`, removed `RedisModule_OnLoad` exports and Redis 7 runtime fallback guards, and switched `gemini-crdt` to native `ValkeyModule_ClusterKeySlotC`.
- **All-9-Module Atomic Slot Migration (`CLUSTER MIGRATESLOTS`)**: Enabled `VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION` across all nine modules with `ValkeyModuleEvent_AtomicSlotMigration` staging cleanup (`gemini-graph`, `gemini-ratelimit`, `gemini-queue`, `gemini-crdt`), importing-slot timer gating (`gemini-queue`), target AOF replication on `RL.LOADCHUNK`, multi-packet `TS.LOADCHUNK` import gating, and Search pending-retry cleanup. Verified by `ci/all_modules_atomic_slot_migration_test.py` (all 9 modules loaded simultaneously, target replica sync, AOF reload, and cancelled migration cleanup).
- **Valkey 9.1 Hash Field Expiration (`gemini-search`)**: Added `"hexpired"` keyspace notification handling in `gemini-search` so `ON HASH` indexes stay synchronized with Valkey 9.1 `HEXPIRE` / `HPEXPIRE` / `HSETEX` field-level expirations.
- **Offline Valkey 9.1 CI with RedisBloom Reference Compat**: Added `ci/Dockerfile.valkey9-deps`, converted `Dockerfile.valkey9` to pure offline builds (`--network=none`) including vendored `RedisBloom 2.6.25` for compatibility and RDB migration verification directly on Valkey 9.1.1, and removed Redis 7 / Valkey 9.0.5 CI jobs and `deps/redis-7.2.11.tar.gz`.

### Breaking changes for fresh deployments

- Search requires AUX v8 (legacy AUX `SuggestDict` storage and lazy migration removed; `FT.SUG*` uses `GmSugDict` DB keys exclusively; adds trained `FLAT PQ` codebook persistence), HNSW graph v3 (with PQ codebook/codes), `IndexSpec` v2 and cluster RPC v2. Historical index keys, older snapshots and the `aof-partial-merge` setting are unsupported. Use the same build on every node.
- TimeSeries requires RDB v2 and `GMTS` v2 chunks (legacy v1 RDB/chunk read fallbacks removed).
- Queue requires `GMQU` v2 snapshots, always enforces active lease deadlines on `ACK`/`NACK`/`RENEW`, and checks dependencies on `Q.DLQ.REPLAY` unless `FORCE` is given (legacy `GMQU` v1, `CHECK_DEPS`, and `ReplayPolicy::kLegacy` compatibility paths removed).
- RateLimit always stamps `NOW` on `RL.RULE.SET` updates (removing legacy timestamp-less GCRA replay scaling), always requires a surviving reservation on `RL.SETTLE` (removing the legacy unreserved-rule replay shim), and rejects empty-entry orphaned leases during snapshot decode.
- JSON supports native binary v2 and RedisJSON-compatible text v3. Configure `GeminiJSON.compat-mode` and `GeminiBloom.*` through native settings. Both modules reject positional load arguments.
- Graph and Bitmap replay use current command semantics. Historical repeated edge replacements and the `DIFF1` alias are unsupported.

### Active defragmentation & unified containers

- Added zero-self-pointer, `RMAlloc`-backed defrag-native containers (`DefragString`, `DefragVector`, `DefragHashMap`, `DefragHashSet`, `DefragBTreeMap`, and self-pointer-free `RmSmallVec`) in `include/gemini_defrag_containers.h` / `include/gemini_alloc.h`.
- Implemented active `ValkeyModule_DefragAlloc` memory defragmentation across `gemini-graph` (`DefragGraph`, with incremental cursor yielding), `gemini-queue` (`DefragQueue`, with incremental cursor yielding), `gemini-crdt` (`DefragCrdt`), and `gemini-ratelimit` (`DefragRateLimit`), replacing prior no-op stubs.

### Search

- Fixed short unfiltered HNSW KNN pages after deletes disconnected the graph. If traversal cannot find enough live vectors, Search scans live slots within the query deadline. This fallback can increase latency on heavily fragmented indexes.
- Added submitted and completed background task counts to `INFO GeminiSearch`.

### JSON search during slot migration

- Fixed a window where `FT.SEARCH` could miss migrated JSON documents even after the cluster agreed on the new slot owner. Upgrade GeminiJSON and GeminiSearch together. The importing primary now indexes local JSON values during the transfer and respects the configured JSONPath and reply limits.

### gemini-search cluster RPC (Phase 86)
- Without a shared token or mTLS, RPC now listens on loopback only. Configure authentication before
  upgrading a multi-host cluster. TLS clients require a matching IP SAN. Peer discovery starts
  closed and a failed address bind no longer falls back to a wildcard.

### gemini-ratelimit (`gemini_ratelimit.so`)
- **AI Gateway Composite Rate Limiter & Quota Engine**: Added `gemini_ratelimit.so` (`GeminiRateLimit`, RDB type `GmRLimit-`) with 12 `RL.*` commands packing **GCRA** (microsecond `__int128`), **Token Bucket with `MAX_DEBT`**, **O(1) Weighted Sliding Window Counter**, and **Lease-Based Concurrency** into a single Redis key.
- **Two-phase settlement** — `RL.ACQUIRE` applies all costs atomically. Use a fresh lease ID per request and reserve each rule that `RL.SETTLE` may adjust, even if its initial cost is zero. Deleting, resetting or replacing the last reserved rule retires the lease.
- **Quota accounting** — Token buckets retain fractional refill across restarts. Concurrent requests report when enough slots will be free. Rejected requests report the unchanged balances and leave `WATCH` intact. `RL.RULE.SET` accepts a trailing `NOW` and rejects rate or window changes that would invalidate active charges.
- **Upgrade guidance for #105** — Take a verified RDB snapshot before upgrading and use the same module build on all nodes. Historical incremental AOF commands can have different accounting semantics. See the [rate limiter guide](modules/gemini-ratelimit/README.md). Command AOF rewrites now stream large keys beyond the client import limits. `RL.LOADCHUNK` rejects keys owned by other data types.
- **Persistence, Deterministic Replication & Verification**: `GMRL` v1 binary RDB with reserve-DoS guards, 64 KB chunked AOF rewrite (`RL.LOADCHUNK`) with `FLUSHDB`/`SWAPDB` staging hooks, canonical 128-bit `DEBUG DIGEST`, explicit `NOW` + canonical rule + absolute `PEXPIREAT` `PSYNC` replication, native `CONFIG GET/SET/REWRITE` (`GeminiRateLimit.*`), `INFO GeminiRateLimit`, GTest/Fuzz/RDB suites (ASan+UBSan), Tcl integration + PSYNC suites, 3-node Cluster (`ci/ratelimit_cluster_test.py`), soak (`ci/ratelimit_soak_test.py`), and cross-engine Redis 7 → Valkey 9 migration coverage.

### gemini-queue (`gemini_queue.so`)
- **Native Delayed, Priority & DAG Task Queue**: Added `gemini_queue.so` (`GeminiQueue`, RDB type `GmQueue--`) with 15 `Q.*` commands (`Q.ENQUEUE`, `Q.DEQUEUE`, `Q.ACK`, `Q.NACK`, `Q.RENEW`, `Q.CANCEL`, `Q.GET`, `Q.INFO`, `Q.PAUSE`, `Q.RESUME`, `Q.DLQ.LIST`, `Q.DLQ.REPLAY`, `Q.DLQ.PURGE`, `Q.TICK`, and internal `Q.LOADCHUNK`).
- **Single-Key State Machine & DAG Orchestration**: Maintains five auto-compacting heaps (`ready`, `delay`, `lease`, `terminal`, `dedup`), bounded inline promotion on `Q.DEQUEUE`, zero-polling `BLOCK` waiters via `ValkeyModule_BlockClient`, random 52-bit lease sequence seeds (`LEASE_SEED`), exponential/fixed backoff retries, lifecycle and TTL deduplication, iterative `DEPENDS_ON` / `ON_DEP_FAIL` (`FAIL` / `IGNORE`) DAG cascades, and dependency-aware `Q.DLQ.REPLAY`.
- **Persistence, Operations & Verification**: `GMQU` v2 binary RDB, 64 KiB chunked AOF rewrite (`Q.LOADCHUNK`) with `FLUSHDB`/`SWAPDB`/atomic-slot-migration staging hooks, deterministic `PSYNC` replication, active defrag (`DefragQueue`), canonical 128-bit `DEBUG DIGEST`, native `CONFIG` (`GeminiQueue.*`), `INFO GeminiQueue`, GTest/Fuzz/RDB suites (ASan+UBSan), Tcl + replication suites, and 3-node Cluster (`ci/queue_cluster_test.py`).

### gemini-crdt (`gemini_crdt.so`)
- **Multi-Active CRDT Data Types**: Added `gemini_crdt.so` (`GeminiCRDT`, RDB type `GmCRDT---`) with 26 `CRDT.*` commands for PN-Counter, add-wins OR-Set, LWW-Register (hybrid logical clock), MV-Register and OR-Map, plus `CRDT.CLEAR` and `CRDT.COMPACT`.
- **Delta Synchronization & Writer Reclamation (`GMCD` v2)**: `CRDT.CONTEXT` / `CRDT.DELTA` / `CRDT.MERGE` on generation-tagged per-writer dots `(site, gen, wid)`; a new writer after every restart, failover, reload, `RESTORE`/`MIGRATE` and re-creation; online Two-Phase Generation Folding (`CRDT.COMPACT key [FORCE | ADVANCE gen | FOLD gen]` and automatic `GeminiCRDT.writer-compact-threshold`) folding retired counter writers into a 128-bit `FoldedCounter` and reclaiming dead writers and deleted OR-Map counter fields without write pauses; `CRDTSTALE` for deltas whose base context the key does not contain; key-name binding with `CRDTKEY`; causal-stability tombstone collection with full-delta fallback, `GeminiCRDT.max-tombstones` watermark cap, and `CRDT.GC key FLOOR ctx`; per-key limits of 1024 sites and 65536 writers enforced on every write, merge and load.
- **Persistence, Replication & Verification**: `GMCD` v2 canonical encoding in RDB (`encver = 2`), 64 KiB chunked AOF rewrite (`CRDT.LOADCHUNK`) with `FLUSHDB`/`SWAPDB`/atomic-slot-migration staging hooks, Valkey 9 atomic slot migration (`CLUSTER MIGRATESLOTS`) verified on Valkey 9.0.5 and 9.1.1, active defrag (`DefragCrdt`), deterministic replication of event deltas, `CRDT.GC FLOOR` and `CRDT.COMPACT ADVANCE/FOLD`, `DEBUG DIGEST`, native `CONFIG` (`GeminiCRDT.*`, including `max-tombstones` and `writer-compact-threshold`), `INFO GeminiCRDT`, `@crdt` / `@crdt-sync` ACL categories where the server supports them; GTest unit, property (semilattice laws, partitioned convergence, writer reclamation, clock skew), fuzz and RDB suites (ASan+UBSan), Tcl single-server, replication/failover and multi-site suites, 3-node Cluster (`ci/crdt_cluster_test.py`), Valkey 9 atomic slot migration (`ci/crdt_atomic_slot_migration_test.py`), multi-site soak with the syncer (`ci/crdt_soak_test.py`), and SDK, `CONFIG REWRITE` and cross-engine coverage.
- **Production Rust Syncer (`tools/crdt-syncer`)**: Added `gemini-crdt-syncer` (Rust single binary, `tools/crdt-syncer/README.md`) featuring per-peer concurrent async workers, two-stage local Valkey pipelining, hot-key coalescing, HTTP/2 + zstd batching (`/v1/merge-batch` with `/v1/merge` interop), `rustls` TLS/mTLS, embedded `redb` checkpoints & offline `checkpoint inspect|prune|compact` CLI, optional NATS (Core + JetStream with DLQ) and pure-Rust Kafka (`rskafka` with DLQ & offset resume) transports (`--features nats,kafka,mq`), `SIGHUP` hot-reload, per-peer bytes/keys rate limiting, Prometheus `/metrics` + `/healthz` + `/readyz`, optional OpenTelemetry OTLP/HTTP tracing (`--features otel`), `gc-floor`, Dockerfile, and GitHub Actions `linux-crdt-syncer` regression CI.
- **Example Syncer**: `examples/crdt_syncer/crdt_syncer.py` (Python standard library) with `GMCD` v2 context support, direct and HTTP transports, cluster routing, keyspace-event and SCAN change detection, and a `gc-floor` command for decommissioned sites.

## [v1.5.2] - 2026-12-10

### Features (`gemini-search` — Phases 82–83)
- **RaBitQ Vector Quantization (`QUANTIZATION RABITQ`, Phase 82)**: Added optional zero-training streaming 1-bit RaBitQ quantization for both `FLAT` and `HNSW` vector fields (default remains `QUANTIZATION NONE` / FP32). Uses 3-round deterministic sign-flip FWHT orthogonal rotation (zero matrix storage, deterministic across RDB & `PSYNC`), 8-byte `RabitqMeta { norm, inv_l1_norm }`, Charikar arc-cosine symmetric graph pruning, ARM64 NEON & x86-64 AVX2 4-bit query bit-plane `AND + POPCNT` asymmetric distance across `COSINE`/`L2`/`IP`, optional two-stage `RERANK FP16|SQ8` + `OVERSAMPLE`, `FT.INFO` `quantization` reporting, and direct HNSW RDB graph persistence. On 10k × 128D COSINE, `RaBitQ+FP16` achieves Recall@10 **`0.7092 / 0.8680 / 0.9512`** at `ef=32/64/128` (+0.19 to +0.26 over `BQ+FP16`, surpassing FP32 `0.9128`).
- **Flattened HNSW Layer 0 Adjacency List (Phase 83)**: Replaced triple-nested per-node `RmVector` adjacency lists with a single contiguous `layer0_neighbors_` array (`stride = m_max0_`) + `layer0_counts_` and sparse `upper_slot_` / `upper_neighbors_` for upper layers (`lc >= 1`, ~6% of nodes), eliminating per-node heap allocations and pointer chasing while keeping the RDB v2 wire format 100% compatible. Cuts HNSW graph memory to ~150–190 B/node (~0.30 GB per 1M × 768D RaBitQ vectors; ~3.04 GB per 10M × 768D vs ~32 GB FP32) and boosts HNSW throughput +4%–5.4%.

### Performance & Reliability (`gemini-json` & `gemini-search` — Phase 81)
- **`gemini-json` Compact Nested DOM**: Added a bounded static short-key intern pool (4,096 keys, ≤24B, LazyFree-safe), `CompactObjData` (`len <= 16`, 2B key ID + 16B inline `JsonValue`), `kFlagInlineArray`, and zero-unpack read iteration (`ObjectKeyAt`/`ObjectValueAt`), slashing 10k nested document memory **9.77 → 5.34 MB (-45.3%)**, beating Valkey JSON (5.60 MB) and Redis Stack (10.90 MB). Hardened recursive JSONPath mutations (`$..x`, `$..[0]`, `$..*`) with deepest-first execution and OOM null-guards.
- **`gemini-search` `FT.HYBRID` RRF, `BQ+FP16` & 8B Postings**: Added exact O(N) `nth_element` + `string_view` RRF Top-K fast path and candidate-driven multi-term AND (`FT.HYBRID` single-thread **391.9 → 627.4 QPS, +60.1%**; 6-worker 1-node **4,203 → 5,159.5 QPS**), un-clamped `BQ+FP16` `EF_RUNTIME` scaling + ARM64 NEON FP16→FP32 FMA (`Filtered KNN ef=64` **7,394 → 10,813 QPS**), and 8-byte `Posting` + flattened `flat_doc_terms_` (`ftidx` **40.84 → 39.66 MB**).

### Testing, CI & Examples
- **Full 6-Module Verification**: Expanded `ci/run_benchmarks.sh`, `ci/cross_engine_migrate_test.py` (Redis 7.2.11 → Valkey 9.0.5 / 9.1 RDB upgrade + live `PSYNC`), and `ci/soak_full/` chaos checks (9-type `RESTORE` fuzzing, `PS9` upgrade, §11 Q6 `COMMAND INFO` audit) to all 6 modules, stabilized parallel CI `/tmp` isolation and `repl-diskless-sync-delay 0`, and added the Bi-Temporal AI Agent Memory & GraphRAG end-to-end example.

## [v1.5.1] - 2026-12-10

### Performance (`gemini-timeseries` & `gemini-search`)
- **`gemini-timeseries` Memory & Aggregation Speedup**: Added Gorilla chunk `ShrinkToFit()` on seal/rebuild with 4 KiB boundary clamping (100k sine series memory **13.68 → 7.00 B/sample, -48.8%**, beating RedisTimeSeries 7.47 B/sample), upgraded `GorillaBitReader` to 64-bit MSB-first buffered decoding with streaming `ForEachSample`, and specialized simple aggregation fast paths (`AVG`/`SUM`/`MIN`/`MAX`/`RANGE`/`COUNT`/`FIRST`/`LAST`) with incremental bucket cursors (`TS.RANGE AGGREGATION avg` **861.6 → 1,618.7 QPS, 1.88× / 1.31× vs RTS**; `TS.MRANGE` **642.3 → 885.5 QPS, 1.38× / 1.04× vs RTS**).
- **`gemini-search` Filtered HNSW KNN & FP32 Vector Throughput**: Added O(1) forward `NumericIndex::MatchesDoc` predicate pushdown and zero-copy `TagIndex::ForEachDocOr` for `TAG + NUMERIC` conjunctions, 4-way unrolled NEON/AVX2 `DotProduct` + precomputed FP32 Cosine `inv_norms_`, L1-resident `uint64_t` allowed bitset, `thread_local` heap reuse, top-K max-heap brute force, and neighbor prefetching (`Filtered HNSW ef=64` **3,130 → 8,616 QPS, 2.75× / 1.41× vs Redis Stack**; `Unfiltered HNSW FP32 ef=64` **7,182 → 8,614 QPS, +20.0%**).
- **`gemini-search` `BM25 + TAG`, `FT.AGGREGATE` & Full-Text Memory/Ingest**: Added batched `TextIndex::MarkCandidatesMatchingMultiTerms` with monotonic galloping cursors and deferred TAG sorting (`BM25 + TAG` **2,686 → 5,367 QPS, 2.00× / 1.05× vs Redis Stack**), dictionary-encoded `SortableColumn` + zero-copy `TryStreamingNumericRangeDictGroupBy` (`FT.AGGREGATE` **830 → 4,515 QPS, 5.44× / 3.57× vs Redis Stack**), compact `FlatRmStringMap` in `DocumentStore`, lazy sorted/reversed term arrays, and flat `extra_pos_pool_` in `TextIndex` (10k ingest **5,719 → 7,281 docs/s, +27.3%**; memory **44.02 → 40.84 MB**).

## [v1.5.0] - 2026-12-09

### gemini-graph (`gemini_graph.so`)
- **Clean-Room Bi-Temporal Property Graph Module**: Added `gemini_graph.so` (`GeminiGraph`, RDB type `GmGraph--`) with 18 `G.*` commands designed for AI Agent memory and GraphRAG — compact `uint32_t` IDs, `SymbolTable` string interning, 24-byte SSO `PropValue`, and 16-byte dual adjacency lists (`OUT` + `IN`) with automatic dead-entry compaction.
- **Bi-Temporal Modeling & Graph Retrieval**: First-class edge intervals (`VALID_FROM`/`VALID_TO`), time-slicing (`AT <ts>` / `AT ALL` / `CURRENT`), `G.EDGE.EXPIRE`, atomic `G.EDGE.SUPERSEDE`, bounded multi-seed `G.SUBGRAPH`, BFS/Dijkstra `G.SHORTESTPATH`, and active-frontier `G.PPR` (`WEIGHTED_SEEDS` + 3.3× unit-weight fast path, composable with `gemini-search` `FT.HYBRID`).
- **Persistence, Ops & Verification**: `GMGR` v1 binary RDB preserving `EdgeId` across reload/`COPY`/`PSYNC`, 64 KB chunked AOF rewrite (`G.LOADCHUNK`), canonical 128-bit `DEBUG DIGEST`, native `CONFIG GET/SET/REWRITE` (`GeminiGraph.*`), `INFO GeminiGraph`, GTest/Fuzz/RDB suites (92.8% line / 76.9% branch coverage), Tcl + Search+Graph Agent E2E, 3-node Cluster `MIGRATE` (`ci/graph_cluster_test.py`), and soak (`ci/graph_soak_test.py`).

### gemini-timeseries (`gemini_timeseries.so`)
- **Clean-Room Time Series Module**: Added `gemini_timeseries.so` (`GeminiTimeSeries`, RDB type `GmTSeries`) with 18 `TS.*` commands (`redis-py` `r.ts()` compatible), Gorilla Delta-of-Delta/XOR compressed chunks (~4.29 B/sample), ARM64 NEON / x86-64 AVX2 uncompressed reductions, and O(1) `ChunkSummary` zero-decompression aggregation fast path.
- **Aggregations, Compaction & Label Index**: 13 aggregators (including Welford/Chan parallel variance and overflow-hardened TWA), `TS.CREATERULE` automatic downsampling with live `LATEST` open-bucket queries, and LazyFree-safe per-DB multi-label inverted index (`TS.MRANGE`/`TS.MREVRANGE`/`TS.MGET`/`TS.QUERYINDEX` with `GROUPBY ... REDUCE ...`).
- **Persistence, Ops & Verification**: Binary RDB preserving `OpenBucket` state, 64 KB chunked AOF rewrite (`TS.LOADCHUNK`), deterministic `*` timestamp `PSYNC` replication, native `CONFIG GET/SET/REWRITE` (`GeminiTimeSeries.*`), `INFO GeminiTimeSeries`, 3-node Cluster (`ci/timeseries_cluster_test.py`), soak (`ci/timeseries_soak_test.py`), and 5-module `ci/soak_full` integration (`ci/soak_full/workload/timeseries_wl.py`).

### Cross-Module (Operations, CI & Production Hardening — Phase 80)
- **Unified Library Naming (`gemini_*.so`) & Build Versioning**: Renamed all 6 module CMake targets and shared libraries from `redis_*.so` to `gemini_*.so` (`gemini_bloom.so`, `gemini_json.so`, `gemini_search.so`, `gemini_bitmap.so`, `gemini_timeseries.so`, `gemini_graph.so`) and added generated `gemini_version.h` to expose consistent `version` and `git_sha` across `MODULE LIST` and `INFO Gemini*`.
- **Native `CONFIG GET/SET` & `CONFIG REWRITE` Persistence**: Registered standard Redis 7 / Valkey 9 module configs (`RedisModule_Register*Config` + `RedisModule_LoadConfigs`) across all 6 modules (`GeminiBloom.*`, `GeminiJSON.*`, `GeminiBitmap.*`, `GeminiSearch.*`, `GeminiTimeSeries.*`, `GeminiGraph.*`), keeping `FT.CONFIG` and `CONFIG SET GeminiSearch.*` synchronized while preserving legacy module load-argument compatibility.
- **Optional Cluster RPC TLS / mTLS (`gemini-search`, Phase 80)**: Added non-blocking OpenSSL TLS 1.2+/mTLS support to `ClusterRpcServer` and `ClusterRpcClient` (`GeminiSearch.cluster-tls-enabled`, `cluster-tls-cert-file`, `cluster-tls-key-file`, `cluster-tls-ca-file`, `cluster-tls-auth-clients`, plus legacy `CLUSTER_TLS_*` load args), exposed `cluster_rpc_tls` in `INFO GeminiSearch`, added GTest `ClusterRpcTest.TlsMtlsRoundTripAndRejectPlaintextOrUntrusted`, and added `ci/config_tls_test.py` (wired into `ci/run_tests.sh`) covering 6-module `CONFIG REWRITE` and 3-node Cluster mTLS.
- **Multi-Module Benchmarks & Integration**: Added per-module Head-to-Head benchmarks with full `Redis Stack 7.2.0` (`RedisBloom`/`RedisJSON`/`RediSearch`/`RedisTimeSeries`) and `gemini-bitmap` vs Redis Native Bitmap comparisons (`doc/benchmarks/head_to_head_report.md`), expanded `ci/sdk_compat_test.py` and `ci/config_tls_test.py` to all 6 modules, expanded `ci/soak_full/` to all 6 modules (`json`/`bloom`/`search`/`bitmap`/`timeseries`/`graph`), and added cross-engine `Redis 7.2.11 → Valkey 9` RDB upgrade + live `PSYNC` test (`ci/cross_engine_migrate_test.py`).

## [v1.4.0] - 2026-12-08

### gemini-bitmap (`redis_bitmap.so`)
- **64-bit Adaptive Roaring Bitmap Module**: Added clean-room C++20 `redis_bitmap.so` with 29 `RB.*` commands, inline 32-bit fast path + on-demand 64-bit sharding (`0 .. 2^64 - 1`), and 3-container adaptive compression (`Array` / `Bitset` / `Run`).
- **SIMD & Multi-Way Set Algebra**: Added ARM64 NEON and x86-64 runtime CPUID AVX2 fused bitset popcount for zero-materialization `RB.OPCARD`/`RB.INTERSECTS`/`RB.SUBSET`/`RB.JACCARD`, and min-heap pairwise merge for multi-way `RB.OP OR`/`XOR` ($O(\log K)$ intermediate copies).
- **Persistence, Security & Observability**: Added private RDB (`GmBitmap-` v1) with strict decode-time container normalization (`Container::Normalize()`), bounded wire pre-checks, $O(n \log n)$ out-of-order `RB.LOADCHUNK` replay, canonical `DEBUG DIGEST`, `defrag`/`copy2`/`mem_usage2`, ACL `@bitmap`, `KeySpecs`/`getkeys-api`, and `INFO GeminiBitmap` runtime metrics (`simd_backend`, op/persistence counters).

### Build, CI & Documentation
- **Parallel GitHub Actions & Faster Builds**: Split Linux Redis 7 / Valkey 9 CI into parallel GTest, AVX2 SIMD, Integration/Cluster/Chaos, and Soak jobs with Ninja + `ccache`, and deduplicated GTest compilation via shared static test libraries (`bloom_test_lib`, `json_test_lib`, `search_test_lib`, `bitmap_test_lib`).
- **Unified Benchmarks & 4-Module Docs**: Wired `bitmap_bench` into `ci/run_benchmarks.sh` and updated `README.md`, `CLAUDE.md`, `ci/README.md`, and `doc/roadmap.md` to cover all four modules.

## [v1.3.0] - 2026-12-05

Production-readiness & performance release resolving all P0/P1/P2/P3 findings from the industrial production readiness audit (`doc/PRODUCTION_READINESS_AUDIT.md`), adding native **Redis 7 + Valkey 9** dual compatibility (single `.so`), native RESP3 Map support, online HNSW tombstone compaction, runtime x86_64 AVX2/FMA CPUID dispatch, Phase 78 search/JSON performance optimizations, reproducible head-to-head benchmarks, and expanded Redis 7 + Valkey 9 CI coverage.

### Cross-Module (Redis 7 & Valkey 9 Dual Compatibility)
- **Phase 79 — Native Redis 7 (7.2.11) + Valkey 9 (9.0.5 / 9.1.1) Dual Compatibility**:
  - Exported native `ValkeyModule_OnLoad` alongside `RedisModule_OnLoad` across all three modules (`redis_bloom.so`, `redis_json.so`, `redis_search.so`) so a single `.so` loads natively on both Redis 7 and Valkey 9 (eliminating Valkey's `Legacy Redis Module` notice).
  - Fixed `getkeys-api` `SIGSEGV` on Valkey 9 (`VM_WrongArity` with `ctx->client == NULL` during `processInputBuffer` key prefetching) in `CMS.MERGE` and `TDIGEST.MERGE` by handling `RedisModule_IsKeysPositionRequest(ctx)` before any argument-error or reply calls.
  - Added missing `<algorithm>` includes for GCC 14 (Debian 13 / `valkey:9.0.5` & `9.1.1`) and replaced disallowed empty `--dbfilename ""` flags across test harnesses.
  - Verified full 24/24 CI pass on both **Valkey 9.0.5** and **Valkey 9.1.1**, plus cross-engine **Redis 7.2.11 → Valkey 9.0.5 / 9.1.1** in-place RDB upgrade (all 6 module types + Search `aux_save2`/HNSW/JSON/Alias/Suggest/Synonym/Dict) and live **Redis 7.2.11 Master → Valkey 9.0.5 Replica** full + incremental `PSYNC`.

### gemini-search (`redis_search.so`)
- **Phase 78 — Candidate-Driven `AND` Filtering, Zero-Copy Streaming `GROUPBY` & Adaptive Async Offload**:
  - Added `TextIndex::MarkCandidatesMatchingTerm` and flattened `kAnd` evaluation in `QueryEvaluator` to filter candidates in-place after selective `TAG`/`NUMERIC`/`GEO`/`VECTOR` conjuncts (`BM25 + TAG` QPS **605 → 2,793 (+4.61×)**, P99 **2.30ms → 0.44ms**).
  - Added zero-copy streaming `TryStreamingGroupBy` fast path (sync & async `FT.AGGREGATE`) reading `SortableColumn`/`Document::fields` directly without $N \times$ `FieldsCopy()`, plus projected field reads in Cluster Map-Reduce (`FT.AGGREGATE` 1-node 6-worker QPS **583 → 4,941 (+8.48×)**).
  - Enabled adaptive default `ASYNC_MIN_DOCS=5000` while keeping single-term slice queries synchronous on the main thread (1-node 6-worker HNSW KNN **12.2k → 17.3k QPS**, Filtered KNN **3.5k → 11.5k QPS**).
- **Production Readiness Hardening (P0/P1/P2/P3 Closure)**:
  - **Fork Deadlock Elimination**: Fixed `SearchAtForkPrepare`/`Parent` lock ordering to eliminate deterministic AB-BA deadlock between `fork()` (`BGSAVE`/`BGREWRITEAOF`/`PSYNC`) and async query / Cluster RPC worker threads.
  - **AOF Preamble Protection**: Enforced `aof-use-rdb-preamble=yes` on `OnLoad` and `CONFIG SET` so `BGREWRITEAOF` always preserves `aux_save2` index/alias/dict/synonym/suggest metadata.
  - **Full `RedisModule_Alloc` Memory Accounting**: Routed `DocumentStore` (plus vector deduplication), `SuggestDict` (plus empty `TrieNode` pruning in `SuggestDict::Del`), `TermDict`, `SynonymMap`, `GeoIndex`, `GeoShapeIndex`, and `AggCursor` through `RedisModule_Alloc`; added `deny-oom` on `FT.SYNUPDATE`/`FT.ALIAS*` and OOM guard on `WITHCURSOR`.
  - **Security, Isolation & Lifecycle**: Marked `FT.CONFIG`/`FT._DEBUG` as `admin`, blocked `FT.CONFIG SET` on read-only replicas, validated all config parameters, rejected `FT.CREATE` on `db != 0`, subscribed to `RedisModuleEvent_SwapDB` and standalone `RedisModuleEvent_Shutdown`, and added `±30s` timestamp + SplitMix64 nonce replay protection to Cluster RPC HMAC auth. See Phase 86 for the bind fallback fix.
  - **Query Timeout, Memory Sampling & Configurability**: Propagated thread-local query deadline into `TextIndex` fuzzy/infix expansion, `FLAT`/`HNSW` vector search, and `SORTBY` loops; sampled `DocumentStore::MemoryUsage()` in `SearchMemUsage2`/`FT.INFO`; made `SearchExecutor` thread count adaptive/configurable via `GEMINI_SEARCH_THREADS`; registered `INFO modules` stats callback (`RedisModule_RegisterInfoFunc`).
  - **High-Cardinality Leak Fix**: Cleaned up `stem_map_` and `phonetic_map_` in `TextIndex::Remove()` via `term_stems_` reverse mapping.
- **Native RESP3 Map Support**: Added native RESP3 Map responses (`RedisModule_ReplyWithMap`) across `FT.INFO`, `FT.SEARCH` (sync, async, and Cluster), `FT.HYBRID`, and `FT.AGGREGATE`, verified against strict `redis-py` 7/8 `protocol=3` assertions.
- **Online HNSW Tombstone Compaction**: Added online tombstone compaction in `HnswIndex` to reclaim deleted slots without rebuilding from scratch.
- **Runtime CPUID AVX2/FMA Dispatch**: Replaced compile-time `-mavx2 -mfma` flags on `x86_64` with runtime CPUID dispatch for portable SIMD acceleration without `SIGILL` on older CPUs.
- **Phase 76 — Exact Quoted Phrase, Suffix Stem Expansion, `DEFAULT_SCORER`, `FT.AGGREGATE`/`FT._LIST` Order & `FT.INFO` Keys**:
  - Aligned quoted phrases (`"alpha beta"`) to exact adjacent matching (`slop=0, inorder=true`, ignoring outer `SLOP`, matching RediSearch); added `FT.CONFIG GET/SET DEFAULT_SCORER`, `SORTABLE` support in `FT.ALTER`, stem-derived expansion in `TextIndex::ExpandSuffixTerms`/`SuffixLookup` (`*ick` -> `quick`, `quickly`), `FT.AGGREGATE` group-key-first output ordering, creation-ordered `FT._LIST`, and extended `FT.INFO` compatibility keys (`max_doc_id`, `num_records`, `sortable_values_size_mb`, `key_table_size_mb`, `hash_indexing_failures`, `cleaning`).
- **Phase 77 — `TextIndex` Compact 12-Byte `Posting` & `term_id`-Indexed Postings/Stats**:
  - Compacted `TextIndex::Posting` from 24 bytes to 12 bytes (trivially copyable, inline single position, pooled `extra_positions_` with `free_pos_slots_` reuse for multi-occurrence postings, zero position overhead under `NOOFFSETS`) and replaced string-keyed `postings_`/`term_stats_` hash maps with `uint32_t tid`-indexed `RmVector`s. Cuts 20k-doc × 40-word index `used_memory` delta by **37.1%** (`+42.03 MB` → `+26.43 MB`), RSS by **30.0%** (`102.63 MB` → `71.88 MB`), and indexing time by ~10%.

### gemini-bloom (`redis_bloom.so`)
- **Top-K `PSYNC`/Migration Determinism**: Persisted `TopkSketch::rngState_` in RDB (`encver 2`, backward-compatible with `v1`) and `TOPK.LOADCHUNK`, eliminating master-replica divergence after `PSYNC`/`MIGRATE`/`RESTORE`.
- **T-Digest Tail Accuracy**: Upgraded T-Digest with `delta = 2 * compression`, singleton min/max endpoints, and Dunning-Ertl `k2`/`k3` tail weight bound (cutting Pareto `p9999` relative error from `96.7%` to `0.08%`).
- **RESP3 Map, OOM Guard & Observability**: Returned native RESP3 Maps from `BF.INFO`/`CF.INFO`/`CMS.INFO`/`TOPK.INFO`/`TDIGEST.INFO`, added pre-allocation `maxmemory` guard (`bloom_mem_guard.h`) on oversized `RESERVE`/`INIT` commands, and exposed `INFO modules` metrics.

### gemini-json (`redis_json.so`)
- **Compact 24-Byte `ObjEntry`**: Shrunk `JsonValue::ObjEntry` from 32B to 24B (`<=11B` inline SKO keys, 24-bit heap key lengths), cutting 10k nested-doc memory footprint by **14.6%** (`11.44 MB → 9.77 MB`).
- **Observability & Cluster KeySpecs**: Exposed `INFO modules` metrics (`compat_mode`, `rdb_format`) and fixed `JSON.DEBUG` KeySpecs `(2, 2, 1)` so `JSON.DEBUG MEMORY` enforces Redis Cluster slot routing while `JSON.DEBUG HELP` remains keyless.

### Build, CI & Benchmarks
- **Valkey 9 Docker & GitHub Actions CI**: Added `Dockerfile.valkey9` (`valkey/valkey:9.0.5`, configurable `BASE_IMAGE` for `9.1`), updated `ci/run_tests.sh` and `ci/run_all_envs.sh` for dual Redis 7 + Valkey 9 execution, and added the `linux-valkey9` GitHub Actions job.
- **Head-to-Head Benchmarks & Charts**: Added reproducible Docker head-to-head benchmark suite (`ci/head_to_head_bench.py`) and zero-dependency SVG chart generator (`ci/gen_bench_charts.py`) comparing `gemini-module` vs `Valkey Bundle 9.0.5` and `RedisBloom 2.6.25`, with charts embedded in `README.md` and full report in `doc/benchmarks/head_to_head_report.md`.
- **Default Release Build**: Defaulted `CMAKE_BUILD_TYPE=Release` in root `CMakeLists.txt` and `Dockerfile.redis7`.
- **Expanded Verification & Chaos Testing**: Added `ci/search_p0_regression_test.py` (fork deadlock, AOF preamble, OOM, `FT.CONFIG`, `SWAPDB`, Top-K `PSYNC`), `ci/linux_combined_chaos_test.py` (6-node 3M+3R Cluster concurrent `BGSAVE` + live `MIGRATE` + `SIGKILL` failover + RESP3), strict RESP3 assertions in `ci/sdk_compat_test.py`, and expanded Tcl coverage across all three modules; wired `json_cluster_test.py`, `linux_combined_chaos_test.py`, and TSan unit tests into CI and added GitHub Actions workflow.

## [v1.2.0] - 2026-12-02

### gemini-search (`redis_search.so`)
- **Phase 73 — RediSearch Correctness, Wire-Protocol Alignment & `RedisModule_Alloc` Accounting**:
  - Fixed `LIMIT` pagination to return true pre-`LIMIT` total hit count across sync/async/KNN/WAND/`FT.HYBRID`/Cluster paths, fixed `@field:(a b)` / `@field:(a -b)` field-scoped boolean group parsing, added general `PARAMS` `$var` substitution (TEXT/NUMERIC/TAG/GEO/VECTOR_RANGE), fixed `ON JSON` atomic `TAG` semantics, fixed `FT.SPELLCHECK` returning candidate terms + scores, and fixed `FT.SUGGET FUZZY` prefix matching.
  - Aligned wire protocol for `WITHSCORES` / `EXPLAINSCORE`, `FT.AGGREGATE` / `FT.CURSOR` (leading `row_count`, `TOLIST` RESP array, clean numeric formatting), `FT.CONFIG GET` nested pairs, `FT.SYNDUMP` inverted `[term, [groups]]`, `FT.INFO` (`attributes`, `index_options`, `total_index_memory_sz_mb`), and legacy `FT.ADD <score>`.
  - Routed all core index storage (`TextIndex`, `DocumentStore`, `TagIndex`, `NumericIndex`, `SortIndex`, `FlatVectorIndex`, `HnswIndex`) through `RedisModule_Alloc` (`search_alloc.h`) so index memory is tracked in Redis `used_memory` and enforced by `maxmemory`, compacted `TextIndex::Posting` with inline `SmallPositions`, and added `uint32_t` galloping `LookupAnd` + `SORTBY` `std::partial_sort` / `MatchAll` fast paths.
- **Phase 74 — Stemmer `-ly` Fix, Phrase/NOOFFSETS/`FT.DEL` Parity, Default `LIMIT 0 10` & Inverted Index Compaction**:
  - Fixed Porter2 English stemmer `-li` rule (`quickly -> quick`, `slowly -> slow`), enforced in-order semantics on quoted phrases with `SLOP`, degraded `NOOFFSETS` phrase queries gracefully to term intersection, and aligned `FT.DEL` to return `1`/`0` and delete the underlying Redis key.
  - Added RediSearch-standard default `LIMIT 0 10` on `FT.SEARCH`, added zero-sort `uint32_t` postings slice fast paths (`LookupSlice` / `PrefixLookupSlice`), interned `TextIndex::doc_terms_` to `uint32_t` term IDs (cutting forward-table memory ~6×), and added accurate `TextIndex::MemoryUsage()` + `doc_table_size_mb`/`gc_stats`/`dialect_stats`/`number_of_uses` in `FT.INFO`.
- **Phase 75 — Production Hardening, High-Cardinality Term Reuse, Eviction/OOM & HA/Multi-Module Verification**:
  - Added `TextIndex::free_term_ids_` slot reuse so high-cardinality unique-term insert/delete churn keeps `term_id_to_str_` and `term_str_to_id_` strictly bounded (verified under Normal & ASan GTest).
  - Added real atomic runtime counters in `IndexEntry::stats` for `FT.INFO` (`number_of_uses`, `dialect_stats` `dialect_1..4`, `total_indexing_time`), mid-loop `TIMEOUT` deadline checks in `FT.AGGREGATE` `APPLY`/`FILTER` stages, and triangle-inequality length pre-filtering in `TextIndex::ExpandFuzzyTerms` / `FuzzyTermsWithDf`.
  - Added production verification suites: `ci/search_eviction_oom_test.py` (`allkeys-lru` / `volatile-lru` eviction zero-ghost-doc parity & `noeviction` OOM boundary) and `ci/search_ha_multimodule_test.py` (Master→Replica PSYNC + live HASH/JSON/`FT.DEL`/`PEXPIRE` replication, `BGREWRITEAOF` + pure RESP AOF replay, and `redis_json.so` + `redis_search.so` bidirectional load-order independence & concurrent `ON JSON` + `BGSAVE` recovery).
  - Verified 100k-doc 30-minute soak (`ci/search_soak_test.py`), Normal/ASan/TSan GTest, `redis-py` RESP2/RESP3 SDK compat, 3-node & 6-node Cluster tests, and 30s Cluster soak (291k ops).

## [v1.1.0] - 2026-11-28

### gemini-json (`redis_json.so`)
- **Typed Numeric Arrays (`int64_t[]` / `double[]`)**: Pure integer and numeric arrays are now stored contiguously at `8 B/elem` inside the existing 24-byte `JsonValue` layout (`kFlagIntArray` / `kFlagDoubleArray`) with zero per-element heap allocations, lossless `int -> double` promotion (`|v| <= 2^53`), transparent lazy boxing (`EnsureBoxedArray`) on mixed types or element mutation, and zero-boxing fast paths across Parser, Serializer, `Clone`/`Destroy`/`Defrag`, `Digest`, binary RDB (`kTagIntArray`/`kTagDoubleArray`, backward-compatible with `kTagArray`), `JSON.ARR*`, and `JSON.RESP`. Cuts 100k int array DOM footprint from `3,367 KB` to **`1,024 KB` (-69.6%)**.

### gemini-search (`redis_search.so`)
- **Phase 62 — HNSW Direct RDB Graph Persistence (`encver 14`)**: Compact live-node serialization & strict bounds-checked deserialization of `HnswIndex` layered neighbor graphs (`FP32` / `SQ8` / `BQ`), cutting 2k×768d reload time from `~91 ms` to `0.16 ms` (**~550× faster**).
- **Phase 63 — BQ Two-Stage Oversample & Rerank (`encver 15`)**: Optional `RERANK FP16|SQ8` and `OVERSAMPLE <n>` on `QUANTIZATION BQ` fields (with query-level override in `FT.SEARCH`, `FT.AGGREGATE`, and `FT.HYBRID ... VSIM`), combining BQ coarse speed with FP16/SQ8 precision recall.
- **Phase 64 — Background Incremental Async Indexing**: Non-blocking `FT.CREATE` initial scan via Redis 7 `RedisModule_CreateTimer` + `RedisModule_ScanCursor` time-sliced batches (`BG_INDEX_MIN_KEYS`, `BG_INDEX_BATCH_KEYS`, `BG_INDEX_TICK_MS`), `FT.INFO` `indexing`/`percent_indexed` progress reporting, and safe cancellation on `FT.DROPINDEX`/`FLUSHDB`.
- **Phase 65 — Adaptive Filtered HNSW**: Selectivity-aware `HnswIndex::KnnQueryFiltered` that dynamically switches between exact brute-force (low selectivity / small candidate sets) and zero-allocation epoch-bitset Filtered HNSW graph traversal (medium/high selectivity, with connectivity-preserving hops, `ef_runtime` scaling, BQ+FP16/SQ8 rerank, and exact fallback).
- **Phases 66–72 — Redis Cluster Distributed Scatter-Gather**:
  - **Phase 66 — Cluster Infrastructure, Binary RPC & Topology Discovery**: Zero-overhead standalone guard, Cluster Bus `Hello` port/epoch auto-discovery, non-blocking multiplexed binary TCP RPC (`GMSC` magic, dual header/payload CRC32, 32 MiB frame guard), `FT._DEBUG CLUSTER [PING]`, `CLUSTER_*` `FT.CONFIG` controls, and R5 `std::shared_ptr<IndexEntry>` safe index lifetime.
  - **Phase 67 — Distributed DDL, `aux_save2` v2 Persistence & Schema Self-Healing**: Two-step DDL broadcast (`FT.CREATE`/`DROPINDEX`/`ALTER`/`ALIAS*`/`SYNUPDATE`/`DICT*`) with automatic compensation rollback on shard conflict, `kSearchAuxEncVer = 2` cluster persistence (no bare Redis DB index keys) + HNSW restart recovery, and `kRpcSchemaSyncReq/Resp` automatic catch-up for newly joined/lagging nodes.
  - **Phase 68 — `FT.SEARCH` Query-Then-Fetch & $M$-way Merger**: Lock-only remote shard execution (zero remote Redis main-thread touch), $M$-way heap merger (`cluster_merger`) with deterministic `doc_id` deduplication across BM25 / `SORTBY` / KNN (`FLAT`/`HNSW`/`SQ8`/`BQ+Rerank`/Filtered HNSW/`VECTOR_RANGE`), verified by 10k-doc GTest and 3,000-doc / 33-query standalone golden parity test.
  - **Phase 69 — `FT.HYBRID` Global Fusion, 2-Phase BM25 DFS & Cluster Aux Commands**: Global RRF/LINEAR fusion across shards, optional 2-Phase BM25 DFS (`CLUSTER_BM25_DFS`) for exact global IDF parity under heavy shard skew, cluster `FT.INFO` (including weighted background indexing progress & `cluster_shards`), `FT.TAGVALS`, `FT.SPELLCHECK`, slot-routed `FT.SUG*`, and `FT.PROFILE SEARCH`.
  - **Phase 70 — `FT.AGGREGATE` Two-Phase Map-Reduce & Cluster `FT.CURSOR`**: Serializable partial states & parallel reducers for all 12 `REDUCE` functions (Chan parallel `STDDEV`, 14-bit sparse/dense HLL `COUNT_DISTINCTISH`, exact-then-T-Digest `QUANTILE`, weighted reservoir `RANDOM_SAMPLE`, etc.), `ClusterAggPlanner` pushdown split, `CLUSTER_AGG_MAX_GROUPS` quota protection, and 24-bit node-tagged cross-node `FT.CURSOR READ`/`DEL`/`MAXIDLE`.
  - **Phase 71 — Fault Tolerance, Live `MIGRATE` Consistency, Failover & Security Hardening**: Self-contained FIPS 180-4 HMAC-SHA256 mutual request/response authentication (`CLUSTER_AUTH_TOKEN`, covering opcode, flags, direction, `request_id`, and payload), dynamic cluster peer IP whitelist with live connection revalidation, server/client inflight RPC concurrency quotas, max connections & pre-auth/outbound DoS guards, slot-aware Master-Replica failover (`owns_slots` via `CLUSTER SLOTS` + fast `FAIL`/`PFAIL` disconnect), unified `ON_TIMEOUT FAIL` vs `RETURN` (scoped strictly to timeout/unreachable faults) + `cluster_partial_results_total` metric, verified with concurrent 500-slot live `MIGRATE` and 6-node (3M+3R) `SIGKILL` failover tests.
  - **Phase 72 — Cluster Soak, Benchmarks & Documentation**: Added `ci/search_cluster_soak_test.py` (3-node mixed `HSET`/`JSON.SET`/`DEL`/`FT.SEARCH`/`FT.HYBRID`/`FT.AGGREGATE`/`FT.CURSOR`/`MIGRATE` soak wired into `ci/run_tests.sh` as job #22; 59.9k ops in 20s with `+0.12 MB` memory delta) and `ci/search_cluster_bench.py` (12k-doc 1N vs 3N scaling: `4.2×–5.9×` QPS scaling on BM25/Deep/Hybrid/Aggregate, `~0.50 ms` coordinator RPC overhead on HNSW KNN-10, `65%–98%` Query-Then-Fetch bandwidth savings).
  - **Post-Phase 72 Security, Concurrency & State-Machine Hardening (`0ff4285`)**: Fixed strict weak ordering in `FT.AGGREGATE`/`FT.PROFILE` `SORTBY`, signed integer overflows in `LIMIT`/`TIMEOUT`, `RedisModule_UnblockClient` vs `DisconnectCallback` UAF (`BlockedClientRegistry`), `ClusterManager::Shutdown()` AB-BA deadlock & `ResponseSender` UAF (`OutboundSink`), replica DDL `schema_epoch` drift, WAND `term_stats_` / `g_aliases` / `g_config` / CRC32 data races, glibc fork-safe `BGSAVE`/`PSYNC` (`pthread_atfork`), cross-peer RPC response validation, Coordinator merge/reduce offloading off `IoLoop`, Docker/NAT bind fallback, SchemaSync index replacement & deferred `ON JSON` recovery, and macOS ephemeral port probing in CI cluster scripts.
- **Client SDK Compatibility Fixes**: Added `FT.CREATE` `SCORE`/`SCORE_FIELD`/`PAYLOAD_FIELD`/`NOFIELDS` and standard `VECTOR FLAT|HNSW <attr_count>` parsing, fixed `ON HASH` auto-indexing of `VECTOR` fields in `IndexHashKey`, and added `SCORER`/`VERBATIM`/`ADDSCORES` support in `FT.AGGREGATE`.

### Tooling, Tests & Documentation
- Parallelized all 22 Docker CI test jobs in `ci/run_tests.sh` (Stage 1 Normal + ASan parallel build, Stage 2 22 concurrent jobs including `ci/cluster_test.py` and `ci/search_cluster_soak_test.py`) and added `.dockerignore` (`build_*/`, `.git/`), cutting Docker build context from `1.28 GB` to `<500 KB` and full CI wall time from `~6.5 min` to `~60s`.
- Expanded `ci/cluster_test.py` to 9 end-to-end Redis 7 Cluster test stages covering all 3 modules (routing/`MOVED`/`CROSSSLOT`/6-type `MIGRATE` + `gemini-search` Phases 66–71 including 3,000-doc golden parity, concurrent 500-slot `MIGRATE`, and 6-node 3M+3R failover + RPC auth).
- Fixed `CMS.MERGE` and `TDIGEST.MERGE` in `gemini-bloom` to register `"getkeys-api"` (`RedisModule_IsKeysPositionRequest`) alongside Redis 7 `SetCommandInfo` KeySpecs so Redis Cluster enforces `CROSSSLOT` on all source keys.
- Added `ci/sdk_compat_test.py` (`redis-py` end-to-end compatibility test across all 3 modules for RESP2 & RESP3) and wired it into `ci/run_tests.sh`.
- Added unified `ci/run_benchmarks.sh` script for `bloom_bench`, `json_bench`, and `search_bench`.
- Added `modules/gemini-json/DESIGN.md`, `doc/roadmap.md`, and `doc/v1.1-development-plan.md`, and updated `.gitignore` for `build_*` directories.

## [v1.0.0] - 2026-11-26

First production-ready release of `gemini-module`, a C++20 Redis 7 module suite containing **gemini-bloom**, **gemini-json**, and **gemini-search**, fully verified under GTest, ASan/UBSan, fuzz/differential testing, and Docker Redis 7.2.11 CI (Tcl, Compat, Soak, and RDB Migration).

### Target Platform
- Unified on **Redis 7** (baseline Redis 7.2.11) with full Redis 7 Module API support (`mem_usage2`, `copy2`, `free_effort2`, `aux_save2`, KeySpecs, RESP2/RESP3 dual protocol, and `PSYNC` replication).

---

### gemini-bloom (`redis_bloom.so`)
- **5 Probabilistic Data Structures**: Scalable Bloom Filter (`MBbloom--`, RDB-compatible with RedisBloom 2.6), Scaling Cuckoo Filter (`MBcuckoo-`), Count-Min Sketch (`MBcms----`), Top-K HeavyKeeper (`MBtopk---`), and T-Digest (`MBtdigest`).
- **Performance & Memory Optimizations (Phases 1–5)**:
  - Bloom: word-aligned MurmurHash, `FastMod64` division-free modulo, software prefetching, zero-copy RDB load.
  - Cuckoo: LUT fingerprint hashing, stack-allocated kick path, borrow-free SWAR byte counting.
  - CMS & Top-K: `FastMod32` + integer merge, precomputed decay LUT, batched `IncrBy`, `O(1)` hash-indexed HeavyKeeper heap, and 32 MiB chunked AOF rewrite (`CMS.LOADCHUNK` / `TOPK.LOADCHUNK`).
  - T-Digest: Dunning-Ertl `k1` scale function with accurate tail interpolation (p99.9 error < 1%), `O(log C)` zero-allocation rank/quantile queries, and read-only replica support (`REPLICAOF`).
- **Hardening & Verification**: Redis 7 KeySpecs, `mem_usage2`, RDB truncation/corruption fuzz suite, 370/370 RedisBloom 2.6 compatibility tests (RESP3 & RESP2), 4-direction RDB migration tests, and 5-submodule soak tests.

---

### gemini-json (`redis_json.so`)
- **RedisJSON-Compatible Command Set**: `JSON.SET`, `JSON.GET`, `JSON.DEL`/`FORGET`, `JSON.TYPE`, `JSON.CLEAR`, `JSON.TOGGLE`, `JSON.ARR*`, `JSON.STR*`, `JSON.NUM*`, `JSON.OBJ*`, `JSON.MGET`, `JSON.MSET`, `JSON.MERGE`, `JSON.DEBUG`, `JSON.RESP`.
- **Performance & Architecture**:
  - Compact 24-byte `JsonValue` DOM + 32-byte small-key-optimized `ObjEntry`.
  - Fast parser/serializer with ARM NEON / SSE2 / SWAR SIMD string scanning.
  - Full JSONPath engine with RFC 9535 filter functions, precompiled regexes, and path cache.
  - Fast RDB serialization/deserialization + keyspace notifications for `gemini-search` `ON JSON` integration.
- **Hardening & Verification**: DoS evaluation budgets, depth/OOM guards, RDB byte-by-byte truncation/corruption fuzzing, and RESP3/RESP2 soak tests.

---

### gemini-search (`redis_search.so`)
- **Clean-Room Full-Text, Vector & Hybrid Search (Phases 0–61)**:
  - **Field Types**: `TEXT` (BM25, TFIDF, DISMAX, DOCSCORE, English/French/German/Spanish stemming, CJK bigram + custom dictionary FMM segmentation, Double Metaphone phonetic), `TAG` (`SEPARATOR`, `CASESENSITIVE`), `NUMERIC` (including multi-value arrays), `VECTOR` (`FLAT` & thread-safe dense-ID `HNSW`, NEON/AVX2 SIMD, `FLOAT32`/`FLOAT64`/`FLOAT16`/`BFLOAT16`, `SQ8` 4× & 1-bit `BQ` 32× quantization), `GEO` (0.5° spatial grid), `GEOSHAPE` (`FLAT`/`SPHERICAL`).
  - **Query Engine**: `DIALECT 1/2`, boolean combinations, prefix/suffix/infix/fuzzy/optional terms, synonyms, exact phrase with `SLOP`/`INORDER`, `ismissing(@f)`/`isempty(@f)`, `VECTOR_RANGE`, `FT.HYBRID` (RRF/LINEAR fusion), `FT.AGGREGATE` + `FT.CURSOR`, `HIGHLIGHT`/`SUMMARIZE`, `FT.SUG*`, `FT.SPELLCHECK`, `FT.PROFILE`.
  - **Concurrency & Performance (Phases 56–60)**: Per-index `shared_mutex` + full-path non-blocking async offload (`FT.SEARCH`, `FT.HYBRID`, `FT.AGGREGATE` via `RedisModule_BlockClient`); pre-quantized BQ HNSW + zero-allocation `GreedySearchLayer` (`7.47 us/op` 2k×768d KNN-10); WAND Top-K BM25 pruning wired into `FT.SEARCH`.
  - **Persistence & `ON JSON` (Phases 59 & 61)**: RDB `encver 13` (persisting `QUANTIZATION BQ`, `DICT`, `LANGUAGE_FIELD`, backward-compatible with `1..12`), `aux_save2`/`aux_load`, `AofRewriteSearch` closure, `mem_usage2`, RDB byte-by-byte fuzzing, and `ON JSON` multi-value array wildcard indexing (`$.tags[*]`, `$.items[*].title`, `$.prices[*]`).
- **Verification**: 17 GTest suites (normal & ASan/UBSan), 380/380 Tcl integration tests (including `ON JSON` + `gemini-json`, BGSAVE/AOF restart, and `PSYNC` replication), and RESP3/RESP2 soak tests (520k+ ops each).
