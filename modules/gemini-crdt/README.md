# gemini-crdt

> Native C++20 conflict-free replicated data types for multi-active deployments on **Redis 7** and **Valkey 9**
> (`gemini_crdt.so`, module `GeminiCRDT`, RDB type `GmCRDT---`).

`gemini-crdt` stores PN-Counters, OR-Sets, LWW-Registers, MV-Registers and OR-Maps as module keys. Every site
accepts writes locally. Sites exchange delta states through `CRDT.CONTEXT` / `CRDT.DELTA` / `CRDT.MERGE`; merging
is commutative, associative and idempotent, so all sites converge regardless of order, duplication or partitions.
The module does not change the server's replication protocol: primary/replica replication, RDB, AOF and cluster
routing work as for any other key, and cross-site transport is done by a separate syncer process
(`examples/crdt_syncer`).

The full design (data model, delta protocol, tombstone collection, encoding, persistence and test plan) is in
[`doc/gemini-crdt/crdt-design.md`](../../doc/gemini-crdt/crdt-design.md).

## Data model in brief

- **Writers & reclamation (`GMCD` v2).** Each event is identified by a dot `(writer, t)`. A writer is
  `(site-id, gen, random 64-bit id)` and belongs to one object instance during one primary term. Restarts, failovers,
  reloads, `RESTORE`/`MIGRATE` and re-creation after `DEL` all start a new writer, so a lost tail can never be
  re-issued under the same dots. Retired writers are reclaimed online via Two-Phase Generation Folding
  (`CRDT.COMPACT` or automatically via `GeminiCRDT.writer-compact-threshold`), folding old counter slots into a 128-bit
  `FoldedCounter` and dropping dead writers without blocking writes.
- **Clock.** `t` is a hybrid logical clock (48-bit milliseconds + 16-bit counter); remote timestamps further ahead
  than `GeminiCRDT.max-clock-drift-ms` are clamped and counted.
- **Key binding.** An object remembers the database and key name it was created under. After `RENAME`, `COPY`,
  `MOVE`, `SWAPDB` or `RESTORE` under another name, reads still work and writes, `CRDT.CONTEXT`, `CRDT.DELTA` and
  `CRDT.MERGE` return `CRDTKEY`.
- **Tombstones.** Removes keep tombstones until every known site has seen them (causal stability). They are
  collected automatically after merges that change the key, by `CRDT.GC`, or below an operator floor
  (`CRDT.GC key FLOOR ctx`).
  A site that falls below the collection floor receives a full delta instead of an incremental one.

## Commands (`CRDT.*`)

| Type | Commands |
|---|---|
| PN-Counter | `CRDT.COUNTER.INCRBY key delta`, `CRDT.COUNTER.DECRBY key delta`, `CRDT.COUNTER.GET key` |
| OR-Set (add-wins) | `CRDT.SET.ADD key member...`, `CRDT.SET.REM key member...`, `CRDT.SET.MEMBERS key`, `CRDT.SET.ISMEMBER key member`, `CRDT.SET.CARD key` |
| LWW-Register | `CRDT.LWW.SET key value`, `CRDT.LWW.GET key` |
| MV-Register | `CRDT.MVREG.SET key value`, `CRDT.MVREG.GET key` (all concurrent values, in dot order) |
| OR-Map | `CRDT.MAP.SET key field value...`, `CRDT.MAP.GET key field`, `CRDT.MAP.GETALL key`, `CRDT.MAP.DEL key field...`, `CRDT.MAP.INCRBY key field delta`, `CRDT.MAP.LEN key` |
| Any type | `CRDT.CLEAR key` (observed remove of everything; the key and its context stay) |
| Synchronization | `CRDT.CONTEXT key`, `CRDT.DELTA key [CONTEXT ctx]`, `CRDT.MERGE key delta`, `CRDT.GC key [FLOOR ctx]`, `CRDT.COMPACT key [FORCE \| ADVANCE gen \| FOLD gen]` |
| Inspection | `CRDT.INFO key` (type, binding, sites, writers, values, tombstones, version vector, `write_gen`, `folded_gen`, `state_digest`, ...) |
| Internal | `CRDT.LOADCHUNK key idx total chunk` (AOF rewrite output; accepted only while loading) |

Counter values beyond `int64` are returned as RESP3 big numbers (RESP2: bulk strings). `CRDT.MAP.GETALL`,
`CRDT.INFO` and `CRDT.MERGE` reply with maps in RESP3 and flat arrays in RESP2.

`CRDT.MERGE` returns `CRDTSTALE` without changing the key when the delta was computed against a context this key
does not contain (for example after the key was deleted and re-created); the syncer then fetches the current
context and asks for a new delta.

## Example: two sites

```redis
# site dc1                                   # site dc2
CRDT.SET.ADD cart:42 apple pear              CRDT.SET.ADD cart:42 plum
CRDT.CONTEXT cart:42            -> ctx1      CRDT.CONTEXT cart:42            -> ctx2
CRDT.DELTA cart:42 CONTEXT ctx2 -> d1        CRDT.DELTA cart:42 CONTEXT ctx1 -> d2
CRDT.MERGE cart:42 d2                        CRDT.MERGE cart:42 d1
CRDT.SET.MEMBERS cart:42                     CRDT.SET.MEMBERS cart:42
# 1) "apple" 2) "pear" 3) "plum"             # 1) "apple" 2) "pear" 3) "plum"
```

In production the exchange is done by `examples/crdt_syncer/crdt_syncer.py`, which watches keyspace events and
SCAN, keeps one context per key and peer, retries `CRDTSTALE`, and talks to peers directly or over HTTP.

## Configuration

| Config | Default | Notes |
|---|---|---|
| `GeminiCRDT.site-id` | empty | Immutable; set in the config file or on the command line. Without it the server is a read-only site: reads and `CRDT.MERGE` work, local writes are rejected. Primaries and replicas of one site use the same value. |
| `GeminiCRDT.max-clock-drift-ms` | `5000` | Range `0..86400000`. |
| `GeminiCRDT.auto-gc` | `yes` | Collect stable tombstones after each `CRDT.MERGE` that changes the key. |
| `GeminiCRDT.max-tombstones` | `10000` | Range `0..10000000` (`0` disables). When a key exceeds this cap on the primary (e.g. during a partition), the oldest tombstones are folded into `gc_floor` down to half the cap and replicated via `CRDT.GC key FLOOR`. |
| `GeminiCRDT.writer-compact-threshold` | `256` | Range `0..65536` (`0` disables). When writers in the current generation reach this threshold on a primary with known peers, Two-Phase Generation Folding advances `write_gen` and folds retired writers into `folded_gen` automatically. |

```text
loadmodule /path/to/gemini_crdt.so
GeminiCRDT.site-id dc1
```

`INFO GeminiCRDT` reports `site_id`, `hlc`, `epoch`, `writers_created`, `local_events`, `merges`, `merges_changed`,
`stale_base_rejections`, `invalid_delta_rejections`, `key_binding_rejections`, `writer_limit_rejections`,
`deltas_served`, `full_deltas_served`, `tombstones_collected`, `tombstone_cap_compactions`, `writers_reclaimed`,
`writer_compactions`, `clock_drift_clamps`, `dot_conflicts`, `loadchunks_executed`, `loadchunk_incomplete_keys`,
`rdb_loads`, `rdb_saves` and `aof_rewrites`. `dot_conflicts` counts dots received with different contents and must
stay `0`; a non-zero value means a corrupted or forged delta reached the server. A steadily growing
`full_deltas_served` means some site's context is below the collection floor.

## ACL

All commands carry `@write` or `@read` and `@fast` or `@slow`. On servers that support module ACL categories
(Valkey 9), every command is also in `@crdt`, and `CRDT.CONTEXT`, `CRDT.DELTA`, `CRDT.MERGE`, `CRDT.GC` and
`CRDT.COMPACT` are in `@crdt-sync`. A syncer user can then be defined as:

```text
ACL SETUSER crdt-syncer on >syncer-password -@all +@crdt-sync +scan +ping +psubscribe +cluster|slots &__keyevent@0__:crdt.* ~*
```

On Redis 7.2 the custom categories are not available; grant the four synchronization commands individually.

**Trust boundary.** `CRDT.MERGE` rejects external deltas that try to forge unknown timestamps for the key's active
local writer or whose tombstone remove sets reference dots outside the delta range and receiver context
(`invalid_delta_rejections`), and `CRDT.DELTA` omits `origin` when a key already holds 1024 sites and the serving site
is not among them. Even so, `CRDT.MERGE` can still inject arbitrary events under other writer identities, so grant the
synchronization commands only to the syncer user.

## Persistence, replication and cluster

- **RDB** stores the complete state including contexts, tombstones, collection floor, peer contexts and key binding.
  RDB files are interchangeable between Redis 7.2.11 and Valkey 9.0.x / 9.1.x.
- **AOF rewrite** with `aof-use-rdb-preamble no` emits `CRDT.LOADCHUNK` commands of at most 64 KiB.
- **Replication** sends every local write as a `CRDT.MERGE` of its event delta (and collections as
  `CRDT.GC key FLOOR ctx`), so replicas apply exactly the same dots. Replicas reject local writes and external merges with `READONLY`.
- **Cluster.** All commands are single-key with key specs. Both classic `MIGRATE` resharding and Valkey 9 atomic slot
  migration (`CLUSTER MIGRATESLOTS`) preserve state, `DEBUG DIGEST-VALUE`, replicas, and AOF; the next write on the
  target allocates a new writer (`ci/crdt_atomic_slot_migration_test.py`, verified on Valkey 9.0.5 and 9.1.1).

## Limits

- At most 1024 sites and 65536 writers per key. A write, merge or load that would exceed either limit is rejected
  and leaves the key unchanged.
- Members and map fields are limited to 64 KiB, values to 16 MiB.

## Writer reclamation (`CRDT.COMPACT`) operational notes

Two-phase generation folding (`CRDT.COMPACT` and `GeminiCRDT.writer-compact-threshold`) relies on the
same known-site membership model as `CRDT.GC`:

- Ensure all active sites for a key have synchronized at least once (so every site appears in `peers`)
  before enabling low `writer-compact-threshold` values or invoking `CRDT.COMPACT`, otherwise a site that
  has never synced the key could still write in an older generation while another site folds it.
- Ensure `CRDT.COMPACT key ADVANCE <g>` is durably replicated/persisted before folding `g - 1` so a
  crash/failover cannot roll a node's `write_gen` backwards below `folded_gen + 1`. Keep Redis's default
  `aof-use-rdb-preamble yes` when using `BGREWRITEAOF` so RDB `aux_save2` persists deleted keys' generation
  lower bounds across restarts.
- `CRDT.COMPACT key FORCE` bypasses `GenerationStable` to force-fold **one generation** and collect
  tombstones up to that generation, but retains peer entries in `peers`; subsequent safe `CRDT.COMPACT`
  or automatic compaction calls will continue waiting for an unreachable peer until it reconnects or
  `FORCE` is invoked again (permanent site retirement membership is tracked as a future follow-up).

## Benchmarks (`crdt_bench`)

Measured on Apple Silicon (`Darwin arm64`, Release `-O2`, `GMCD` v2, `bash ci/run_benchmarks.sh crdt`):

| Operation | Scale | Throughput | Latency / Size |
|---|---|---|---|
| `SET.ADD` (new member, delta encoded) | 200,000 ops | **0.725 M ops/s** | 1,380 ns/op |
| `COUNTER.INCRBY` (delta encoded) | 200,000 ops | **1.732 M ops/s** | 577 ns/op |
| `MERGE` (single-event deltas) | 200,000 ops | **1.162 M ops/s** | 860 ns/op |
| `DELTA` (100 missing events, encoded) | 2,000 ops | **0.060 M ops/s** | 16.6 µs/op (2,799 B) |
| `STATE` encode (whole OR-Set) | 200,000 members | — | 42.9 ns/member (5.40 MB) |
| `STATE` decode (whole OR-Set) | 200,000 members | — | 447.4 ns/member (39.8 MB RAM) |

## Tests

```bash
cmake --build build --target crdt_test            # gtest: unit, property (semilattice laws, convergence), fuzz, RDB
tclsh modules/gemini-crdt/tests/tcl/crdt_test.tcl ./build/gemini_crdt.so
tclsh modules/gemini-crdt/tests/tcl/crdt_repl_test.tcl ./build/gemini_crdt.so
tclsh modules/gemini-crdt/tests/tcl/crdt_multisite_test.tcl ./build/gemini_crdt.so
python3 ci/crdt_cluster_test.py ./build/gemini_crdt.so
python3 ci/crdt_atomic_slot_migration_test.py ./build/gemini_crdt.so   # Valkey 9; prints SKIP on Redis
SOAK_DURATION_SEC=30 python3 ci/crdt_soak_test.py ./build/gemini_crdt.so
```
