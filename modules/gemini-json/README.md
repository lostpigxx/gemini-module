# gemini-json (`gemini_json.so`)

RedisJSON-compatible JSON data type (`gemini_json.so`, `GeminiJSON`) for **Redis 7** (7.2.11) and **Valkey 9** (9.0.x / 9.1.x) with RFC 9535 JSONPath support.

## Highlights

- **Compact DOM**: 16-byte `JsonValue` (matching jemalloc's 16B size class) with inline SSO strings (≤13 bytes), exact `int64_t`/`uint64_t` integers, single-allocation `ObjectData + ObjEntry[]` (24B SKO entries, ≤11B inline keys) with post-parse shrink-to-fit, and contiguous typed numeric arrays (`int64_t[]` / `double[]`, 8 B/element) with transparent lazy boxing. Read-only paths use temporary scalar views and leave typed arrays compact.
- **SIMD Parser & Serializer**: ARM NEON, x86-64 SSE2, and SWAR fast paths with sampling pre-allocation and float `.0` type fidelity across `JSON.GET`, `COMPAT` RDB, and AOF rewrite.
- **RFC 9535 JSONPath**: Supports both modern `$`-rooted paths and legacy `.`-rooted paths, filter expressions, and functions (`length`, `count`, `match`, `search`) with LRU path cache and precompiled regexes.
  Each path accepts up to four regexes. Backreferences and counted group repetition are unsupported.
  Counted repeats on simple atoms are limited to 64, with a combined pattern and count budget of 512.
  Standard `match()`/`search()` implement the core RFC 9485 I-Regexp subset (`^` and `$` are literal characters, `.` excludes CR and LF, binary-safe `U+0000`; Unicode character property escapes `\p{...}` / `\P{...}` are not yet supported), while the extended `=~` operator supports `^`/`$` anchors.
  INFO exposes the live compiled count and NFA memory bytes.
- **Dual-Mode RDB & Integration**: Native binary RDB and RedisJSON `COMPAT` text mode, Redis 7 KeySpecs, and keyspace notifications for `gemini-search` (`ON JSON`).

## Upgrading from older AOF files

Negative array indices smaller than `-len` on non-empty arrays now clamp to index `0`, and `JSON.DEL` / `JSON.FORGET` deleting the last remaining element or member of a root array or object now deletes the key itself, matching RedisJSON v8.12.0 (Redis 8.12.2). Earlier builds treated indices smaller than `-len` as out of bounds and kept empty `[]`/`{}` root keys after deletion. Replaying a historical incremental AOF that contains raw commands relying on those older behaviors (for example `JSON.DEL k $[-4,1]`, `JSON.SET k $[-4,1] 44`, `JSON.NUMINCRBY k $[*][-2] 10`, or `JSON.DEL k $[0]` followed by `JSON.ARRAPPEND`/`JSON.SET ... NX`) under the new module can produce different results.

Before upgrading an instance with an existing AOF:
1. Back up the current RDB/AOF files.
2. Pause writes on the old module build, run `BGREWRITEAOF`, and confirm the rewrite completes cleanly (`aof_last_bgrewrite_status:ok` with no pending incremental AOF tail).
3. Verify recovery from the rewritten snapshot/AOF, then upgrade to the new module build.

## Switching persistence modes

Back up the snapshot before switching. Both modes register `GmJsonDo-` (native binary)
and `ReJSON-RL` (COMPAT text). The mode selects the default for new keys and
root replacements. Existing keys retain their original type across child updates,
COPY and SAVE. A mixed snapshot requires a reader supporting both names.
For a single-format export, pause writes, logically reinsert each document under
the desired mode, restore its absolute expiration, and verify TYPE and contents
before saving and testing the snapshot on the target. Switching modes alone
does not convert old keys. Older single-type builds require the original backup.

## Evaluation limits

A command shares 2,000,000 evaluation steps and 500,000 matches across paths and keys.
Filter operands, wildcard counts, deep comparisons and union members consume steps.
Exhaustion returns an error before applying mutations. JSON.GET and JSON.MGET
limit the combined serialized payload, including repeated matches and formatting.
JSON.RESP and JSON.OBJKEYS preflight structured replies including protocol framing.
All four use `GeminiJSON.max-reply-bytes` (64 MiB by default). Request smaller
slices or raise the limit for larger documents, accounting for client buffer memory.

## Commands

| Command | Flags | Description |
|---|---|---|
| `JSON.SET key path value [NX \| XX]` | `write deny-oom` | Set the JSON value at `path` (creates key if `path` is root `$` or `.`). |
| `JSON.GET key [INDENT s] [NEWLINE s] [SPACE s] [path ...]` | `readonly` | Return the JSON value(s) at one or more paths. |
| `JSON.DEL key [path]` | `write` | Delete the value at `path` (defaults to root; deletes key if root). |
| `JSON.FORGET key [path]` | `write` | Alias for `JSON.DEL`. |
| `JSON.MGET key [key ...] path` | `readonly` | Return the value at `path` across multiple keys. |
| `JSON.MSET key path value [key path value ...]` | `write deny-oom` | Atomically set values across multiple keys and paths. |
| `JSON.MERGE key path value` | `write deny-oom` | RFC 7396 JSON Merge Patch at `path`. |
| `JSON.TYPE key [path]` | `readonly` | Return the JSON type (`null`, `boolean`, `integer`, `number`, `string`, `object`, `array`). |
| `JSON.CLEAR key [path]` | `write` | Clear container values (arrays/objects) and set numbers to `0`. |
| `JSON.TOGGLE key path` | `write` | Toggle boolean value(s) at `path`. |
| `JSON.NUMINCRBY key path value` | `write deny-oom` | Increment numeric value(s) at `path` by `value`. |
| `JSON.NUMMULTBY key path value` | `write deny-oom` | Multiply numeric value(s) at `path` by `value`. |
| `JSON.STRAPPEND key [path] value` | `write deny-oom` | Append a JSON string to string value(s) at `path`. |
| `JSON.STRLEN key [path]` | `readonly` | Return the length of string value(s) at `path`. |
| `JSON.ARRAPPEND key path value [value ...]` | `write deny-oom` | Append one or more JSON values to array(s) at `path`. |
| `JSON.ARRINDEX key path value [start [stop]]` | `readonly` | Find the first index of `value` in array(s) at `path`. |
| `JSON.ARRINSERT key path index value [value ...]` | `write deny-oom` | Insert JSON value(s) into array(s) before `index`. |
| `JSON.ARRLEN key [path]` | `readonly` | Return the length of array(s) at `path`. |
| `JSON.ARRPOP key [path [index]]` | `write` | Remove and return an element from array(s) (defaults to last element). |
| `JSON.ARRTRIM key path start stop` | `write` | Trim array(s) to the inclusive slice `[start, stop]`. |
| `JSON.OBJKEYS key [path]` | `readonly` | Return keys of object(s) at `path`. |
| `JSON.OBJLEN key [path]` | `readonly` | Return the number of keys in object(s) at `path`. |
| `JSON.RESP key [path]` | `readonly` | Return the JSON value at `path` encoded as RESP. |
| `JSON.DEBUG MEMORY key [path]` | `readonly` | Report memory usage in bytes for a key or sub-value. |

## Runtime Configuration (`CONFIG GET/SET`)

| Parameter | Default | Mutability | Description |
|---|---|---|---|
| `GeminiJSON.max-reply-bytes` | `67108864` | Runtime, 1 byte to 1 GiB | Byte budget for GET, MGET, RESP and OBJKEYS. |
| `GeminiJSON.compat-mode` | `no` | Immutable (load-time / `redis.conf`) | Enable RedisJSON `COMPAT` RDB mode (`ReJSON-RL` text format) instead of native binary RDB; also accepted via legacy `COMPAT` module load arg. |

## Examples

```bash
redis-cli JSON.SET user:1 '$' '{"name":"Alice","age":30,"tags":["redis","cpp"],"scores":[10,20,30]}'
redis-cli JSON.NUMINCRBY user:1 '$.age' 1
redis-cli JSON.ARRAPPEND user:1 '$.tags' '"search"'
redis-cli JSON.GET user:1 '$.scores[?(@ > 15)]'
redis-cli JSON.MERGE user:1 '$' '{"active":true}'
```

## Testing & Further Reading

```bash
# Unit tests
cmake --build build --target json_test

# Integration tests (TCL)
tclsh modules/gemini-json/tests/tcl/json_test.tcl ./build/gemini_json.so

# 3-node Redis Cluster tests (COMPAT mode, MOVED, CROSSSLOT, MIGRATE)
python3 ci/json_cluster_test.py ./build/gemini_json.so
```

- Architecture & DOM/SIMD design: [DESIGN.md](DESIGN.md)
- Optimization notes: [doc/gemini-json/audit-and-optimization-plan.md](../../doc/gemini-json/audit-and-optimization-plan.md)
