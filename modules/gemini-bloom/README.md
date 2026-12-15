# gemini-bloom (`gemini_bloom.so`)

Probabilistic data structures for **Redis 7** (7.2.11) and **Valkey 9** (9.0.x / 9.1.x), bundled into a single `gemini_bloom.so` module (`GeminiBloom`).

## Supported Data Types

| Data Type | RDB Type Name | RedisBloom RDB Compatibility | AOF Rewrite Replay |
|---|---|---|---|
| **Scalable Bloom Filter** | `MBbloom--` | Compatible (bidirectional RDB migration) | `BF.LOADCHUNK` |
| **Scaling Cuckoo Filter** | `MBcuckoo-` | Command-compatible (private RDB format) | `CF.LOADCHUNK` |
| **Count-Min Sketch** | `MBcms----` | Command-compatible (private RDB format) | `CMS.LOADCHUNK` (internal) |
| **Top-K (HeavyKeeper)** | `MBtopk---` | Command-compatible (private RDB format) | `TOPK.LOADCHUNK` (internal) |
| **T-Digest** | `MBtdigest` | Command-compatible (private RDB format) | `TDIGEST.LOADCHUNK` (internal) |

> **Note**: `gemini-bloom` shares the `BF.*` command names and `MBbloom--` RDB type name with RedisBloom, so it cannot be loaded into the same Redis instance alongside RedisBloom. Only `BF.*` supports RDB-level migration to/from RedisBloom.

## Commands

### Bloom Filter (`BF.*`)

| Command | Flags | Description |
|---|---|---|
| `BF.RESERVE key error_rate capacity [EXPANSION exp] [NONSCALING]` | `write deny-oom` | Create an empty Bloom filter with custom error rate and initial capacity. |
| `BF.ADD key item` | `write deny-oom` | Add an item (auto-creates filter if missing). |
| `BF.MADD key item [item ...]` | `write deny-oom` | Add one or more items. |
| `BF.INSERT key [CAPACITY cap] [ERROR err] [EXPANSION exp] [NOCREATE] [NONSCALING] ITEMS item [...]` | `write deny-oom` | Create (optional) and add one or more items. |
| `BF.EXISTS key item` | `readonly` | Check whether an item may exist in the filter. |
| `BF.MEXISTS key item [item ...]` | `readonly` | Check membership of multiple items. |
| `BF.INFO key [CAPACITY \| SIZE \| FILTERS \| ITEMS \| EXPANSION]` | `readonly` | Return filter metadata and statistics. |
| `BF.CARD key` | `readonly` | Return the number of items inserted. |
| `BF.SCANDUMP key iterator` | `readonly fast` | Incrementally serialize filter chunks. |
| `BF.LOADCHUNK key iterator data` | `write deny-oom` | Restore filter chunks produced by `BF.SCANDUMP`. |

### Cuckoo Filter (`CF.*`)

| Command | Flags | Description |
|---|---|---|
| `CF.RESERVE key capacity [BUCKETSIZE b] [MAXITERATIONS m] [EXPANSION e] [MAXEXPANSIONS me]` | `write deny-oom` | Create an empty Cuckoo filter (`MAXEXPANSIONS` is a GeminiBloom extension, `1..65535`). |
| `CF.ADD key item` | `write deny-oom` | Add an item (allows duplicates). |
| `CF.ADDNX key item` | `write deny-oom` | Add an item only if it does not already exist. |
| `CF.INSERT key [CAPACITY cap] [NOCREATE] ITEMS item [...]` | `write deny-oom` | Insert multiple items. |
| `CF.INSERTNX key [CAPACITY cap] [NOCREATE] ITEMS item [...]` | `write deny-oom` | Insert multiple items if they do not already exist. |
| `CF.EXISTS key item` | `readonly` | Check whether an item exists. |
| `CF.MEXISTS key item [item ...]` | `readonly` | Check existence of multiple items. |
| `CF.DEL key item` | `write` | Remove one occurrence of an item. |
| `CF.COUNT key item` | `readonly` | Return the estimated count of an item. |
| `CF.INFO key` | `readonly` | Return filter metadata. |
| `CF.SCANDUMP key iterator` | `readonly fast` | Incrementally serialize filter chunks. |
| `CF.LOADCHUNK key iterator data` | `write deny-oom` | Restore filter chunks produced by `CF.SCANDUMP`. |

Both `CF.EXISTS` and `CF.MEXISTS` return zero per item for missing keys and keys of another type.

`CF.INFO` reports `Number of items inserted` as a **cumulative** counter (it does not decrease on
`CF.DEL`, unlike RedisBloom 2.6.25 which reports remaining live items).

Keep the source stable during a dump. If the final layer counts disagree with the header, the import
fails and removes the incomplete destination. Retry from the header with a consistent dump.
`COPY`, RDB and AOF preserve the next expected layer of an unfinished import.

### Count-Min Sketch (`CMS.*`)

| Command | Flags | Description |
|---|---|---|
| `CMS.INITBYDIM key width depth` | `write deny-oom` | Initialize a sketch by width and depth. |
| `CMS.INITBYPROB key error probability` | `write deny-oom` | Initialize a sketch by error rate and probability. |
| `CMS.INCRBY key item increment [item increment ...]` | `write deny-oom` | Increment counts of one or more items. |
| `CMS.QUERY key item [item ...]` | `readonly` | Query estimated counts of one or more items. |
| `CMS.MERGE dest numkeys src [src ...] [WEIGHTS w ...]` | `write deny-oom getkeys-api` | Merge multiple sketches into `dest` (supports Redis 7 KeySpecs). |
| `CMS.INFO key` | `readonly` | Return width, depth, and total count. |

Unlike RedisBloom 2.6.25, `CMS.INCRBY` accepts negative increments if counters do not
underflow. Items share counters. Decrementing one item can cause another item's
estimate to fall below its true count. Use only nonnegative increments when the
upper-bound guarantee matters.

Additional `CMS.*` differences from RedisBloom 2.6.25:
- `CMS.INITBYPROB` uses the textbook Cormode-Muthukrishnan sizing formulas `width = ceil(e / error)` and `depth = ceil(ln(1 / probability))` (e.g., `(0.01, 0.01)` yields `width=272, depth=5` vs. RedisBloom's `200, 7`).
- `CMS.MERGE` accepts non-negative floating-point `WEIGHTS`: all source contributions are summed per counter (and for `CMS.INFO count`) using order-independent compensated summation before applying a single floor step (snapping IEEE-754 representation error within `num_sources * DBL_EPSILON * max(1, sum)` below an integer while keeping genuinely sub-integer sums like `0.999999` truncated; RedisBloom 2.6.25 rejects non-integer weights). Merges whose resulting total count would exceed `INT64_MAX` are rejected atomically before mutating the destination. Legacy RDB/`CMS.LOADCHUNK` snapshots saved by pre-fix versions with `totalCount > INT64_MAX` are accepted on load with `totalCount` clamped to `INT64_MAX`, so `CMS.INFO` never reports negative counts and subsequent positive `CMS.INCRBY` calls reject overflow cleanly.

### Top-K (`TOPK.*`)

| Command | Flags | Description |
|---|---|---|
| `TOPK.RESERVE key topk [width depth decay]` | `write deny-oom` | Initialize a HeavyKeeper Top-K sketch. |
| `TOPK.ADD key item [item ...]` | `write deny-oom` | Add items; returns any evicted items. |
| `TOPK.INCRBY key item increment [item increment ...]` | `write deny-oom` | Increment item counts; returns any evicted items. |
| `TOPK.QUERY key item [item ...]` | `readonly` | Check whether items are currently in the Top-K list. |
| `TOPK.COUNT key item [item ...]` | `readonly` | Return estimated counts for items. |
| `TOPK.LIST key [WITHCOUNT]` | `readonly` | List current Top-K items (optionally with counts). |
| `TOPK.INFO key` | `readonly` | Return `k`, `width`, `depth`, and `decay`. |

### T-Digest (`TDIGEST.*`)

| Command | Flags | Description |
|---|---|---|
| `TDIGEST.CREATE key [COMPRESSION compression]` | `write deny-oom` | Create an empty T-Digest sketch. Above 4,194,304 centroids, compression folds adjacent interior pairs to preserve all observations at reduced precision. |
| `TDIGEST.ADD key value [value ...]` | `write deny-oom` | Add observations to the sketch. |
| `TDIGEST.RESET key` | `write deny-oom` | Clear all observations while preserving compression. |
| `TDIGEST.MERGE dest numkeys src [src ...] [COMPRESSION c] [OVERRIDE]` | `write deny-oom getkeys-api` | Merge multiple sketches into `dest` (supports Redis 7 KeySpecs). |
| `TDIGEST.QUANTILE key quantile [quantile ...]` | `readonly` | Estimate values at given quantiles (`0..1`). |
| `TDIGEST.CDF key value [value ...]` | `readonly` | Estimate cumulative distribution fractions for values. |
| `TDIGEST.RANK key value [value ...]` | `readonly` | Return estimated ascending ranks of values. |
| `TDIGEST.REVRANK key value [value ...]` | `readonly` | Return estimated descending ranks of values. |
| `TDIGEST.BYRANK key rank [rank ...]` | `readonly` | Return estimated values at ascending ranks. |
| `TDIGEST.BYREVRANK key rank [rank ...]` | `readonly` | Return estimated values at descending ranks. |
| `TDIGEST.TRIMMED_MEAN key low_cut_quantile high_cut_quantile` | `readonly` | Estimate the mean excluding tails outside `[low, high]`. |
| `TDIGEST.MIN key` / `TDIGEST.MAX key` | `readonly` | Return the minimum / maximum observation. |
| `TDIGEST.INFO key` | `readonly` | Return compression, capacity, observations, and centroid stats. |

Quantiles must be in `[0, 1]`, ranks must be nonnegative, and trim cuts must satisfy
`0 <= low < high <= 1`. An invalid argument fails the entire query. `TDIGEST.CREATE` and
`TDIGEST.MERGE` accept floating-point `COMPRESSION` values in `[1, 1000000]` (while `TDIGEST.INFO`
reports integer-truncated `Compression`, unlike RedisBloom 2.6.25 which rejects non-integer
compression).

### Memory Budget Scope (`maxmemory`)

On servers with `maxmemory` configured, `gemini-bloom` checks remaining `maxmemory` before publishing
initial key creations (`BF.RESERVE`/`ADD`/`MADD`/`INSERT`, `CF.RESERVE`/`ADD`/`INSERT`,
`CMS.INITBYDIM`/`INITBYPROB`, `TOPK.RESERVE`, `TDIGEST.CREATE`), `*.LOADCHUNK` header/payload loads,
and `TDIGEST.MERGE` (new key, `OVERRIDE`, and in-place merges, including temporary merge buffers).
Subsequent incremental growth of existing keys (e.g. BF/CF auto-scaling layers and Top-K new entry
name strings) is governed by Redis's normal `deny-oom` command flag rather than the creation budget.

## Runtime Configuration (`CONFIG GET/SET`)

All parameters support Redis 7 / Valkey 9 native `CONFIG GET/SET` and `CONFIG REWRITE` (module namespace `GeminiBloom.*`). Legacy `loadmodule` arguments (`ERROR_RATE`, `INITIAL_SIZE`, `EXPANSION`, `CF_*`) act as initial defaults and are overridden by native `GeminiBloom.*` settings in `redis.conf` / `CONFIG REWRITE`. `BF.*` and `CF.*` creation commands freeze their effective parameters into the replication stream and AOF so replicas and restarts stay consistent even after runtime config changes (`NONSCALING` Bloom filters always store canonical expansion `0`; newly created Cuckoo filters with initial layer size `<= 32 MiB` replicate an empty or 1-layer `CF.LOADCHUNK` shell — followed by `CF.INSERT`/`CF.INSERTNX ... NOCREATE` for multi-item inserts — falling back to `CF.RESERVE ... MAXEXPANSIONS` only when initial layer size exceeds `32 MiB`; see [Mixed-Version Replication, Upgrade Order, and Rollback](#mixed-version-replication-upgrade-order-and-rollback-152--153) below):

| Parameter | Default | Range | Description |
|---|---|---|---|
| `GeminiBloom.bf-error-rate` | `0.01` | `(0, 1)` | Default false-positive error rate for auto-created Bloom filters |
| `GeminiBloom.bf-initial-size` | `100` | `1 .. 2^30` | Default initial capacity for auto-created Bloom filters |
| `GeminiBloom.bf-expansion` | `2` | `1 .. 32768` | Default scaling expansion factor for Bloom filters |
| `GeminiBloom.cf-bucket-size` | `2` | `1 .. 255` | Default bucket size for auto-created Cuckoo filters |
| `GeminiBloom.cf-initial-size` | `1024` | `1 .. 2^30` | Default initial capacity for auto-created Cuckoo filters |
| `GeminiBloom.cf-max-iterations` | `20` | `1 .. 65535` | Default max kick iterations before scaling a Cuckoo filter |
| `GeminiBloom.cf-expansion` | `1` | `0 .. 32768` | Default expansion factor for Cuckoo filters (`0` = non-scaling) |
| `GeminiBloom.cf-max-expansions` | `32` | `1 .. 65535` | Default maximum number of filter expansions for Cuckoo filters |

### Mixed-Version Replication, Upgrade Order, and Rollback (`1.5.2` ↔ `1.5.3+`)

Because `1.5.2` (`9670937`) does not recognize `CF.RESERVE ... MAXEXPANSIONS` and hardcodes `kCfMaxLayers = 1024` in RDB / `CF.LOADCHUNK` deserialization, mixed-version compatibility is bounded as follows:

| Scenario | Old master (`1.5.2`) → New replica | New master → Old replica (`1.5.2`) | New AOF / RDB → Old rollback (`1.5.2`) |
|---|---|---|---|
| `BF.*`, `CMS.*`, `TOPK.*`, `TDIGEST.*` | Supported | Supported | Supported (legacy `1.5.2` CMS RDBs with `totalCount > INT64_MAX` load on new versions clamped to `INT64_MAX`) |
| `CF.*` with initial layer `<= 32 MiB` (rounded to power-of-two buckets × `bucketSize`, e.g. `<= 33,554,432` with `BUCKETSIZE 1`) and `<= 1,024` layers | Supported | Supported | Supported (incremental AOF, `BGREWRITEAOF` with `aof-use-rdb-preamble yes/no`, and RDB) |
| `CF.*` with initial layer `<= 32 MiB` and `> 1,024` layers (including single-command `CF.INSERT` creating `1,025+` layers) | Supported | Supported for online replication (replicates 1-layer `CF.LOADCHUNK` shell + `CF.INSERT NOCREATE`) | **Incremental AOF (before `BGREWRITEAOF`)**: Supported.<br>**RDB, full sync, and `BGREWRITEAOF` (`preamble yes/no`)**: **Not supported** (`1.5.2` rejects `numLayers > 1024` with `ERR corrupted header payload` / RDB load failure) |
| `CF.*` with initial layer `> 32 MiB` (e.g. `CF.RESERVE k 33554433 BUCKETSIZE 1` → `64 MiB` after power-of-two bucket rounding) | Supported | **Not supported** (replicates `CF.RESERVE ... MAXEXPANSIONS`, which `1.5.2` rejects with `ERR unrecognized option`, silently dropping the key even though `WAIT` returns `1`) | **Incremental AOF**: **Not supported** (`1.5.2` rejects `MAXEXPANSIONS`).<br>**RDB and `BGREWRITEAOF` (`preamble yes/no`)**: Supported for `<= 1,024` layers and per-layer size `<= 512 MiB` (default `proto-max-bulk-len`) |

**Recommended rolling upgrade order**
1. **Upgrade replicas first, then promote/upgrade the master.** `old master (1.5.2) → new replica` is fully supported with no layer-count or layer-size restrictions.
2. **Avoid running a new master with `1.5.2` replicas** if workloads may create Cuckoo filters with initial layer `> 32 MiB` or trigger a full sync / RDB load with `> 1,024`-layer Cuckoo filters.

**Pre-flight check before mixed-version failover or rollback to `1.5.2`**

Run [`ci/bloom_compat_precheck.py`](../../ci/bloom_compat_precheck.py) (zero external dependencies) against the live instance and/or AOF directory before promoting a new master over `1.5.2` replicas or rolling back to `1.5.2`:

```bash
# Check live keyspace (CF.SCANDUMP headers + config) and AOF files before rollback
python3 ci/bloom_compat_precheck.py --host 127.0.0.1 --port 6379 --aof /path/to/appendonlydir

# Run built-in precheck unit tests
python3 ci/bloom_compat_precheck.py --self-test
```

The tool exits `0` when safe and `2` with a per-key / per-AOF report if any CF key exceeds `1,024` layers, has an initial layer `> 32 MiB`, or if any AOF file contains `CF.RESERVE ... MAXEXPANSIONS` or a `> 1,024`-layer `CF.LOADCHUNK` header.

## Examples

```bash
# Bloom Filter
redis-cli BF.RESERVE users 0.01 10000
redis-cli BF.MADD users alice bob charlie
redis-cli BF.MEXISTS users alice dave

# Count-Min Sketch
redis-cli CMS.INITBYPROB clicks 0.001 0.01
redis-cli CMS.INCRBY clicks /home 5 /docs 2
redis-cli CMS.QUERY clicks /home /docs

# T-Digest
redis-cli TDIGEST.CREATE latency COMPRESSION 100
redis-cli TDIGEST.ADD latency 12.5 18.0 45.2 103.8
redis-cli TDIGEST.QUANTILE latency 0.5 0.95 0.99
```

## Testing & Further Reading

```bash
# Unit tests
cmake --build build --target bloom_test

# Integration tests (TCL)
tclsh modules/gemini-bloom/tests/tcl/bloom_test.tcl ./build/gemini_bloom.so
tclsh modules/gemini-bloom/tests/tcl/cf_test.tcl ./build/gemini_bloom.so
tclsh modules/gemini-bloom/tests/tcl/cms_test.tcl ./build/gemini_bloom.so
tclsh modules/gemini-bloom/tests/tcl/topk_test.tcl ./build/gemini_bloom.so
tclsh modules/gemini-bloom/tests/tcl/tdigest_test.tcl ./build/gemini_bloom.so
```

- Architecture & RDB compatibility design: [DESIGN.md](DESIGN.md)
- Audit & optimization notes: [doc/gemini-bloom/audit-and-optimization-plan.md](../../doc/gemini-bloom/audit-and-optimization-plan.md)
