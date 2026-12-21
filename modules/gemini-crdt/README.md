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

- **Writers.** Each event is identified by a dot `(writer, t)`. A writer is `(site-id, random 64-bit id)` and belongs
  to one object instance during one primary term. Restarts, failovers, reloads, `RESTORE`/`MIGRATE` and re-creation
  after `DEL` all start a new writer, so a lost tail can never be re-issued under the same dots.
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
| Synchronization | `CRDT.CONTEXT key`, `CRDT.DELTA key [CONTEXT ctx]`, `CRDT.MERGE key delta`, `CRDT.GC key [FLOOR ctx]` |
| Inspection | `CRDT.INFO key` (type, binding, sites, writers, values, tombstones, version vector, `state_digest`, ...) |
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

```text
loadmodule /path/to/gemini_crdt.so
GeminiCRDT.site-id dc1
```

`INFO GeminiCRDT` reports `site_id`, `hlc`, `epoch`, `writers_created`, `local_events`, `merges`, `merges_changed`,
`stale_base_rejections`, `invalid_delta_rejections`, `key_binding_rejections`, `writer_limit_rejections`,
`deltas_served`, `full_deltas_served`, `tombstones_collected`, `tombstone_cap_compactions`, `clock_drift_clamps`,
`dot_conflicts`, `loadchunks_executed`, `loadchunk_incomplete_keys`, `rdb_loads`, `rdb_saves` and `aof_rewrites`. `dot_conflicts` counts dots received with different contents and must
stay `0`; a non-zero value means a corrupted or forged delta reached the server. A steadily growing
`full_deltas_served` means some site's context is below the collection floor.

## ACL

All commands carry `@write` or `@read` and `@fast` or `@slow`. On servers that support module ACL categories
(Valkey 9), every command is also in `@crdt`, and `CRDT.CONTEXT`, `CRDT.DELTA`, `CRDT.MERGE` and `CRDT.GC` are in
`@crdt-sync`. A syncer user can then be defined as:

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
- **Cluster.** All commands are single-key with key specs. Classic resharding with `MIGRATE` preserves the state and
  `DEBUG DIGEST-VALUE`; the next write on the target uses a new writer.

## Not supported in this release

- **Valkey 9 atomic slot migration (`CLUSTER MIGRATESLOTS`).** The module does not declare support for atomic slot
  migration, so Valkey 9.0.5 and 9.1.0 refuse the command with
  `ERR The module GeminiCRDT does not support atomic slot migrations...` before any data is sent; keys stay on the
  source (see `ci/crdt_atomic_slot_migration_test.py`). Valkey checks every loaded module, so once this module is
  loaded no slot of that node can be migrated this way, including slots without CRDT keys. In the Valkey sources (`src/cluster_migrateslots.c`) the
  migration snapshot is produced by the AOF rewrite callbacks, while `CRDT.LOADCHUNK` is accepted only while an AOF
  is being loaded and objects created that way must not continue an existing writer. Supporting it needs a design
  change and is left for a later release. Use classic `MIGRATE`-based resharding.
- At most 1024 sites and 65536 writers per key. A write, merge or load that would exceed either limit is rejected
  and leaves the key unchanged.
- Members and map fields are limited to 64 KiB, values to 16 MiB.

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
