# gemini-ratelimit

> Native C++20 AI Gateway Rate Limiter & Composite Quota Engine for **Valkey 9.1+** (`9.1.1+`) (`gemini_ratelimit.so`, module `GeminiRateLimit`, RDB type `GmRLimit-`).

`gemini-ratelimit` packs multi-dimensional rate limiting and quota enforcement (**GCRA**, **Token Bucket with Debt**, **Sliding Window Counter**, and **Lease-Based Concurrency**) into a single Redis key with atomic all-or-nothing deduction (`RL.ACQUIRE`) and two-phase LLM usage settlement (`RL.SETTLE` / `RL.RELEASE`).

## Commands (`RL.*`)

### Rule Management
- `RL.CREATE key [TTL <ms>] RULE <name> <type> ... [RULE ...]`
  - `GCRA LIMIT <n> PERIOD <ms> [BURST <n>]`
  - `TOKEN_BUCKET CAPACITY <n> REFILL <n> PERIOD <ms> [MAX_DEBT <n>]`
  - `SLIDING_WINDOW LIMIT <n> PERIOD <ms>`
  - `CONCURRENCY LIMIT <n> [DEFAULT_TTL <ms>]`
- `RL.RULE.SET key <name> <type> ... [NOW <ms>]` — Add or update a rule.
- `RL.RULE.DEL key <name>` — Remove a rule (returns `1` or `0`).
- `RL.RESET key [RULE <name>] [NOW <ms>]` — Reset one rule. Omit `RULE` to reset the whole key. Empty names and repeated options are invalid.

An update takes effect at `NOW`, which defaults to the primary's clock in milliseconds.
The primary propagates that timestamp to replicas and the AOF. When testing with
a simulated clock, use the same nondecreasing time base for **all** commands
on the key, including updates. Mixing simulated timestamps with the server
clock can expire leases or advance windows unexpectedly.

- A token bucket first accrues at its old rate. The new capacity and debt ceiling
  then clamp the resulting balance. GCRA carries the outstanding request cost
  into the new rate. Both algorithms preserve fractional quota across period
  changes, including a change back to the original period. A period change
  fails atomically if the extra fractional credit needs a reduced denominator
  larger than `INT64_MAX`. This can happen after several unrelated periods.
  A rate or period change for either algorithm fails while
  a live lease reserves a positive cost on that rule. Settle or release those
  leases first, or wait for expiry. This also applies to the `default` rule
  configured by `RL.THROTTLE`.
- A sliding window's period can change once both old counters are empty and
  no live lease holds a positive reservation on that window. Changing only
  the limit preserves the counters.
- Deleting, resetting or changing the type of a rule cancels its lease entries.
  Losing the last entry retires the lease immediately. Other entries remain
  valid. Recreating a rule with the same name does not revive old reservations.

### Hot Path
- `RL.ACQUIRE key [LEASE <id> [TTL <ms>]] [NOW <ms>] COST <rule1> <n1> [<rule2> <n2> ...]`
  - All rules must pass before any charge is applied. On rejection, `remaining` and
    `reset_after_ms` reflect the actual balances of the requested rules at `NOW`.
    `blocking_rule` identifies the rule with the longest `retry_after_ms`.
    Concurrency waits for enough slots to expire, accounting for each lease's
    weight. A zero-slot request adds no delay to the concurrency reset time.
  - A lease ID must be nonempty. Acquiring or renewing a lease requires a
    positive TTL whose absolute deadline fits in signed 64-bit milliseconds.
- `RL.SETTLE key <lease_id> [NOW <ms>] [ACTUAL <rule1> <n1> ... | ADJUST <rule1> <delta1> ...]`
  - Releases concurrency slots and refunds unused estimated tokens or debits
    overage up to `MAX_DEBT`. Each explicit mode requires at least one pair.
    Only surviving lease entries can be adjusted. Reserve a rule with cost
    zero if you plan to charge it later. Omit both modes to accept all original
    charges and release the lease.
- `RL.RELEASE key <lease_id> [REFUND_ALL] [NOW <ms>]`
  - Releases a lease early, for example after cancellation. Optional `REFUND_ALL` returns eligible reserved quota.

  Both settlement and release report the applied whole-unit change in each
  adjustment's delta. Negative adjustments are limited to the reservation.
  Sliding-window refunds apply to the original window while it is current
  or previous. Older windows receive no refund. GCRA and token buckets deduct
  elapsed recovery, rounding the refundable amount down to whole units.
  Token buckets carry fractional refill credit across writes until full.
  GCRA charges that would overflow signed 64-bit microsecond arrival times
  fail atomically, including during settlement.
- `RL.RENEW key <lease_id> TTL <ms> [NOW <ms>]`
  - Extends an active lease's expiration to `now_ms + ttl_ms`.
- `RL.THROTTLE key <limit> <period_ms> <burst> [COST <n>] [NOW <ms>]`
  - Zero-setup single-rule GCRA fast path (`redis-cell`-style `[allowed, limit, remaining, retry_after_ms, reset_after_ms]`).

### Lease IDs and retries

Use a fresh ID per business request, such as a UUID. Keep the same ID for
retries of that request. A repeated acquisition while the lease is live
returns a duplicate-ID error. After settlement or release, repeating that
operation returns `not_found` unless the ID has been reused. The server
stores only current leases. A late settlement, release or renewal can affect
a **new** lease with the same ID, even after restart. Avoid reuse throughout
the possible retry and message delivery interval. After an ambiguous timeout,
reconcile the original request before acquiring again. A missing lease
alone does not prove whether a charge was applied.

- `RL.ACQUIRE`, `RL.PEEK`, `RL.SETTLE`, and `RL.RELEASE` return native RESP3 booleans (`true`/`false`) for `allowed` and `settled` under `HELLO 3`, downgrading automatically to integer `1`/`0` under RESP2.

### Typed Domain Errors

Domain errors use machine-parseable uppercase prefixes (syntax/arity errors remain `ERR ...` and type mismatches remain `WRONGTYPE ...`):
- `RLDUPLEASE` — lease ID is already active on the key
- `RLRULENOTFOUND` — referenced rule does not exist on the key
- `RLMAXRULES` — configured `max-rules-per-key` limit reached
- `RLMAXLEASES` — configured `max-leases-per-key` limit reached
- `RLCONFLICT` — rule update blocked by outstanding reservations or active window counts
- `RLOVERFLOW` — timestamp, TAT, or fractional-period credit arithmetic overflow

### Inspection & Internal
- `RL.PEEK key [NOW <ms>] [COST <rule1> <n1> ...]` — Read-only simulation. Returns predicted balances on success and actual balances on rejection.
- `RL.INFO key [NOW <ms>]` — Inspect rule configs, remaining quotas, active slots, debt, and memory usage.
- `RL.LOADCHUNK key <idx> <total> <data>` — Administrative command for 64 KiB AOF chunks.
  Direct imports belong to one client and database. They allow up to 4,096 chunks
  per key and 16 staged keys with 64 MiB of combined payload. Disconnecting
  clears the client's staging. A complete import may replace a limiter or
  create a missing key. Other destination types return `WRONGTYPE`. Normal client
  imports and primary RESTORE operations enforce the configured key limits.
  Replicas accept restored data under the codec limits to allow replication
  from a primary with higher settings. This also applies to writable replicas.

  AOF and replication replay decode records incrementally with the module's
  hard limits of 256 rules and 1,000,000 leases per key. Valid rewritten keys
  may exceed the interactive byte and chunk limits.

Rule updates, resets, deletions and replacement of the default rule may
scan all leases. Inspection and rejection can visit multiple expiry groups.
Allow for this cost on large keys. Rejected requests, failed writes and
quota operations with no state change preserve `WATCH`. Removing expired leases
counts as a change even if a requested lease is missing.

## Persistence and deployment notes

RDB and rewritten AOF values use the `GMRL` v1 binary format. GCRA and token
bucket records store fractional credit from period changes alongside token
refill remainders. Snapshot decode strictly rejects malformed records, including
orphaned empty-entry leases. `RL.RULE.SET` always replicates explicit `NOW`
timestamps, and `RL.SETTLE` always requires a surviving reservation on the lease
for every adjusted rule. Use the same module build across primaries and
replicas.

## Example: AI Gateway LLM Request Lifecycle

```redis
# 1. Provision tenant quota (RPM + TPM with debt + Concurrency)
RL.CREATE rl:tenant:acme \
  RULE rpm GCRA LIMIT 60 PERIOD 60000 BURST 10 \
  RULE tpm TOKEN_BUCKET CAPACITY 100000 REFILL 100000 PERIOD 60000 MAX_DEBT 10000 \
  RULE conc CONCURRENCY LIMIT 5 DEFAULT_TTL 30000

# 2. Pre-request atomic reservation (estimate 4000 tokens + 1 RPM + 1 concurrent slot)
RL.ACQUIRE rl:tenant:acme LEASE req-42 TTL 30000 COST rpm 1 tpm 4000 conc 1

# 3. Post-stream settlement with actual usage (1200 tokens -> refunds 2800 + frees slot)
RL.SETTLE rl:tenant:acme req-42 ACTUAL tpm 1200
```

## Configuration & Metrics

- `CONFIG GET/SET GeminiRateLimit.max-rules-per-key` (default `16`, range `1..256`)
- `CONFIG GET/SET GeminiRateLimit.max-leases-per-key` (default `4096`, range `1..1000000`)
- `CONFIG GET/SET GeminiRateLimit.default-lease-ttl-ms` (default `60000`, range `100..86400000`)
- `INFO GeminiRateLimit` — Exposes `acquires`, `allowed`, `rejected`, `throttles`, `settles`, `releases`, `renews`, `expired_leases`, `rdb_loads` and `loadchunks_executed`.
  `rdb_loads` counts successfully decoded limiter values, including RESTORE.
  `loadchunks_executed` counts accepted chunks, including intermediate chunks
  and the last chunk of a payload that subsequently fails decoding.
- Use `INFO persistence` for server-wide save and rewrite status. The module
  removed `rdb_saves` and `aof_rewrites` because their per-key callbacks
  run in child processes during background saves and rewrites. Foreground
  serialization such as `DUMP` could also increment the old save field.
