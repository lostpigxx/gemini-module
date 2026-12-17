# gemini-timeseries (`gemini_timeseries.so`)

Clean-room C++20 Time Series module (`GeminiTimeSeries`) for **Redis 7** (7.2.11) and **Valkey 9** (9.0.x / 9.1.x), providing Gorilla Delta-of-Delta/XOR compressed chunks, 13 aggregations, automatic compaction rules (`LATEST`), per-DB multi-label inverted indexing, and full persistence/replication/Cluster support.

## Quick Start

```bash
# Build
cmake -B build && cmake --build build --target gemini_timeseries --parallel

# Load into Redis 7 or Valkey 9
redis-server --loadmodule ./build/gemini_timeseries.so
```

```bash
redis-cli TS.CREATE sensor:1 RETENTION 86400000 DUPLICATE_POLICY last LABELS metric temp region us
redis-cli TS.CREATE sensor:1:avg LABELS metric temp_avg region us
redis-cli TS.CREATERULE sensor:1 sensor:1:avg AGGREGATION avg 60000

redis-cli TS.ADD sensor:1 1000 22.5
redis-cli TS.ADD sensor:1 2000 23.5
redis-cli TS.RANGE sensor:1 - + AGGREGATION avg 1000
redis-cli TS.MRANGE - + WITHLABELS FILTER metric=temp GROUPBY region REDUCE avg
```

## Supported Commands

| Category | Commands |
|---|---|
| Creation & Schema | `TS.CREATE`, `TS.ALTER`, `TS.INFO [DEBUG]` |
| Ingestion & Mutation | `TS.ADD`, `TS.MADD`, `TS.INCRBY`, `TS.DECRBY`, `TS.DEL` |
| Single-Series Queries | `TS.GET [LATEST]`, `TS.RANGE`, `TS.REVRANGE` |
| Multi-Series Queries | `TS.QUERYINDEX`, `TS.MGET [LATEST]`, `TS.MRANGE`, `TS.MREVRANGE` (`GROUPBY ... REDUCE ...`) |
| Compaction Rules | `TS.CREATERULE`, `TS.DELETERULE` |
| Internal replay | `TS.LOADCHUNK` (AOF), `TS._MIGRATEOUT` (replication and AOF) |

Late inserts, duplicate updates, and `TS.DEL` deletions rebuild affected compaction buckets
from retained source samples (removing buckets that become empty and rebuilding the open
bucket when the tail moves). TWA also refreshes neighbouring buckets when interpolation
endpoints change. Samples already evicted by retention cannot be reconstructed during a refresh.

`TS.INFO` reports `totalSamples` as the visible sample count within retention (and `storedSamples`
in `TS.INFO DEBUG` for the physical sample count). `chunkCount` counts physical chunks.
Deleting the tail or increasing/removing retention prunes the expired prefix first.
Deleting a source range removes the corresponding closed buckets. Direct writes in
gaps, at non-bucket timestamps or in the current open bucket are preserved.
A manual overwrite at the timestamp of a closed bucket is still treated as
the rule's output when that bucket is refreshed or deleted.

### Persistence and upgrades

This version reads v1 and v2 snapshots and AOF records. It writes v2 to distinguish
an empty source key from an absent source and to preserve open aggregation state.
AOF rewrite can split a large physical chunk across several `TS.LOADCHUNK` records.
The reader reassembles its original bytes before appending it, preserving chunk
boundaries and floating-point reduction order.

Migrate the source and all destinations together when possible. For a split
transfer, pause writes to the group until the last endpoint arrives. A source
cannot flush a closed bucket to a destination on a different shard.

During a split `MIGRATE`, the server propagates a deletion on the source shard.
The module emits `TS._MIGRATEOUT` before that deletion so replicas and AOF replay
preserve the remaining peer's links. Only replication and loading can run it.
Upgrade replicas and migration targets before primaries. Older modules cannot
read the new format or replay the migration command. Keep a pre-upgrade backup
for rollback.

Label queries omit keys the caller cannot read. This also applies to `TS.QUERYINDEX` and to source series before `GROUPBY` reduction.

Because `LATEST` reads the source series' open bucket, `WATCH`/`MULTI` transactions that depend
on a compaction destination's `LATEST` value should `WATCH` both the destination and source keys.

### Aggregators (13)

`avg`, `sum`, `min`, `max`, `range`, `count`, `first`, `last`, `std.p`, `std.s`, `var.p`, `var.s`, `twa`.

### Filter Operators (6)

`l=v`, `l!=v`, `l=` (label missing), `l!=` (label exists), `l=(v1,v2,...)`, `l!=(v1,v2,...)`.

## Runtime Configuration (`CONFIG GET/SET`)

| Parameter | Default | Description |
|---|---|---|
| `geminitimeseries.retention-policy` | `0` | Default retention window in ms (`0` = unlimited) |
| `geminitimeseries.chunk-size-bytes` | `4096` | Default chunk size in bytes (`[48 .. 1048576]`, multiple of 8) |
| `geminitimeseries.chunk-type` | `compressed` | Default encoding (`compressed` / `uncompressed`) |
| `geminitimeseries.duplicate-policy` | `block` | Default duplicate policy (`block`/`first`/`last`/`min`/`max`/`sum`) |
| `geminitimeseries.ignore-max-time-diff` | `0` | Default `IGNORE` max timestamp difference (ms) |
| `geminitimeseries.ignore-max-val-diff` | `0` | Default `IGNORE` max value difference |
| `geminitimeseries.aof-chunk-bytes` | `65536` | Target maximum payload size per `TS.LOADCHUNK` during streaming AOF rewrite (chunks and metadata lists are split to fit. One indivisible metadata entry plus its header may exceed the target) |

## Sparse series and memory

With `AGGREGATION ... EMPTY`, missing buckets between observed samples carry
the previous value for `last`. For `twa`, they use the mean of the linearly
interpolated values at the two bucket boundaries. The requested window
after `COUNT` can expand up to 1,000,000 buckets per series. Larger windows
return only populated buckets. Use a smaller `COUNT` or a wider bucket
to keep gap filling enabled.

Ungrouped multi-series queries emit one series at a time. `GROUPBY` applies
`COUNT` after reduction and skips missing `EMPTY` gap buckets (`avg`/`min`/`max`/`range`/`first`/`std.*`/`var.*`)
so only real observations (and defined `sum`/`count`/`last`/`twa` fills) enter reducers; timestamps where
every series in a group is missing are omitted. With `EMPTY`, `GROUPBY` rejects more than 1,000,000
input buckets across the group query before sending results.

`INFO GeminiTimeSeries` reports `label_index_estimated_bytes` for the logical
payload of keys, label records and posting IDs across databases. This estimate
excludes hash table overhead, spare capacity and temporary query buffers.
The STL allocations remain outside Redis memory accounting.

## Testing & Further Reading

```bash
# Unit & Fuzz tests (GTest)
cmake --build build --target timeseries_test

# Integration tests (TCL)
tclsh modules/gemini-timeseries/tests/tcl/timeseries_test.tcl ./build/gemini_timeseries.so

# 3-Node Cluster & Soak tests
python3 ci/timeseries_cluster_test.py ./build/gemini_timeseries.so
SOAK_DURATION_SEC=10 python3 ci/timeseries_soak_test.py ./build/gemini_timeseries.so

# Microbenchmark
cmake --build build --target ts_bench && ./build/modules/gemini-timeseries/ts_bench
```

- Architecture, Gorilla encoding & LazyFree-safe label index design: [DESIGN.md](DESIGN.md)
