# gemini-bitmap (`gemini_bitmap.so`)

Clean-room C++20 **64-bit Adaptive Roaring Bitmap** module for **Valkey 9.1.5+**.

## Highlights

- **Adaptive 64-bit Roaring Architecture**: zero-overhead inline 32-bit fast path (`high32 == 0`) with seamless on-demand 64-bit sharding (`0 .. 2^64 - 1`).
- **3-Container Adaptive Compression**: `Array` (sparse, $\le 4096$), `Bitset` (dense, 8 KB SIMD-accelerated), and `Run` (RLE, 4 bytes per contiguous range).
- **Zero-Materialization Analytics**: `RB.OPCARD`, `RB.INTERSECTS`, `RB.SUBSET`, `RB.JACCARD` compute set analytics directly in memory with ARM64 NEON / x86-64 runtime CPUID AVX2 fused bitset popcount — 2-way queries allocate no workspace, and 3+-way `RB.OPCARD` streams shard/container merges through a reusable single-container (8 KB) scratch buffer with no intermediate bitmap materialization.
- **Native Valkey 9.1.5+**: single `.so` exporting `ValkeyModule_OnLoad` with `CLUSTER MIGRATESLOTS` support, private binary RDB (`GmBitmap-`), chunked AOF rewrite (`RB.LOADCHUNK`), `KeySpecs`, `mem_usage2`, `copy2`, `defrag`, and canonical `DEBUG DIGEST`.

> **RESP 64-bit Integer Note**: Because RESP2/RESP3 integers are signed 64-bit (`int64_t`), offsets and return values `<= 2^63 - 1` are returned as RESP Integers while values in `[2^63, 2^64 - 1]` are automatically returned as decimal Bulk Strings.
>
> **Command Semantics**:
> - `RB.NEXT key val` / `RB.PREV key val` are **inclusive** (`>= val` / `<= val`); `RB.RANK key val` counts elements `<= val` (closed interval).
> - `RB.RANGE ... LIMIT offset count [REV]` applies `offset` in the selected traversal order (descending when `REV` is specified).
> - `RB.SCAN key cursor ...` always returns its cursor as a decimal Bulk String. It names the next element (inclusive lower bound). `"0"` ends iteration. The elements themselves follow the integer boundary above.
> - `RB.RANGE` returns at most 100,000 values by default. Explicit counts are capped at 1,000,000. Advance the offset by the number returned to continue. `RB.SCAN` defaults to 100 values and caps `COUNT` at 100,000. Follow its cursor until zero.
> - `DIFF` and `ANDNOT` subtract the union of the remaining inputs from the first.
> - `RB.OP` and `RB.IMPORT` unconditionally overwrite `dest` regardless of its previous type (matching native `BITOP` / `SUNIONSTORE`).
> - `RB.OP` reads all sources before replacing the destination, even when one of the sources is the destination. Replacing an existing key clears its TTL and emits one generic `del` notification. An empty result removes the destination. A missing destination emits no `del`. A source type error leaves the destination and its TTL unchanged.
> - `RB.OPTIMIZE` compacts local container representations in place without changing logical content or `DEBUG DIGEST`, and is intentionally not replicated.
> - `INFO GeminiBitmap` persistence fields: `rdb_saves`, `aof_rewrites`, `rdb_last_bgsave_status`, `aof_last_bgrewrite_status`, and `aof_rewrites_consecutive_failures` mirror the server's `INFO persistence` job counters in the parent process (including background `BGSAVE`/`BGREWRITEAOF`). `rdb_keys_saved_in_process` and `aof_keys_rewritten_in_process` count per-key module serialization callbacks executed in the main process only (e.g., foreground `SAVE`, `DUMP`, `MIGRATE`); forked child updates are not propagated back to the parent.

## Commands

| Category | Commands |
|---|---|
| **Point & Batch Write** | `RB.ADD key v1 [v2 ...]` · `RB.REM key v1 [v2 ...]` · `RB.SET key off bit [off bit ...]` · `RB.FLIP key v1 [v2 ...]` |
| **Range Write** | `RB.SETRANGE key start end` · `RB.CLEARRANGE key start end` · `RB.FLIPRANGE key start end` |
| **Point & Batch Read** | `RB.GET key offset` · `RB.MGET key off1 [off2 ...]` · `RB.EXISTS key v1 [v2 ...]` |
| **Cardinality & Order Stats** | `RB.CARD key [start end]` · `RB.MIN key` · `RB.MAX key` · `RB.RANK key val` · `RB.SELECT key rank` · `RB.NEXT key val` · `RB.PREV key val` |
| **Pagination & Scan** | `RB.RANGE key start end [LIMIT offset count] [REV]` · `RB.SCAN key cursor [COUNT n] [MIN min] [MAX max]` |
| **Zero-Materialization Analytics** | `RB.OPCARD <AND\|OR\|XOR\|DIFF\|ANDNOT\|SYMDIFF\|ANDOR> k1 [k2 ...]` · `RB.INTERSECTS k1 k2` · `RB.SUBSET k1 k2` · `RB.JACCARD k1 k2` |
| **Materialized Set Algebra** | `RB.OP <AND\|OR\|XOR\|DIFF\|ANDNOT\|SYMDIFF\|ANDOR\|NOT> dest k1 [k2 ...]` (`NOT` supports `[MIN s] [MAX e]`) |
| **Admin & Wire Interop** | `RB.OPTIMIZE key` · `RB.STAT key` · `RB.EXPORT key` · `RB.IMPORT key bytes` · `RB.LOADCHUNK key chunk` |

## Runtime Configuration (`CONFIG GET/SET`)

All parameters support Valkey 9.1.5+ native `CONFIG GET/SET` and `CONFIG REWRITE` (module namespace `GeminiBitmap.*`):

| Parameter | Default | Range | Description |
|---|---|---|---|
| `GeminiBitmap.aof-chunk-bytes` | `65536` | `4096 .. 16777216` | Target payload size in bytes per `RB.LOADCHUNK` during AOF rewrite. Values below 16384 use 16384 so a whole bitset record fits. |
| `GeminiBitmap.auto-optimize-on-op` | `no` | `yes` / `no` | Automatically run container compaction after materialized `RB.OP` writes |

## Examples

```bash
# 64-bit offsets (e.g., Snowflake IDs) in < 1 KB memory
redis-cli RB.ADD dau:2026-12-05 1001 4294967296 18446744073709551615
redis-cli RB.SETRANGE active:vip 1000 1000000

# Zero-materialization retention / cohort intersection count
redis-cli RB.OPCARD AND dau:2026-12-05 active:vip
redis-cli RB.JACCARD dau:2026-12-05 active:vip

# Order statistics & pagination
redis-cli RB.SELECT active:vip 500
redis-cli RB.RANGE active:vip 1000 2000 LIMIT 0 10 REV
```

## Testing & Further Reading

```bash
# Unit tests & microbenchmark
cmake -B build && cmake --build build --target gemini_bitmap bitmap_test bitmap_bench -j
./build/modules/gemini-bitmap/bitmap_bench

# Integration tests (TCL)
tclsh modules/gemini-bitmap/tests/tcl/bitmap_test.tcl ./build/gemini_bitmap.so

# 3-node Cluster & soak tests
python3 ci/bitmap_cluster_test.py ./build/gemini_bitmap.so
SOAK_DURATION_SEC=30 python3 ci/bitmap_soak_test.py ./build/gemini_bitmap.so
```

- Architecture & container/SIMD design: [DESIGN.md](DESIGN.md)
