# gemini-ratelimit

> Native C++20 AI Gateway Rate Limiter & Composite Quota Engine for **Redis 7** & **Valkey 9** (`gemini_ratelimit.so`, module `GeminiRateLimit`, RDB type `GmRLimit-`).

`gemini-ratelimit` packs multi-dimensional rate limiting and quota enforcement (**GCRA**, **Token Bucket with Debt**, **Sliding Window Counter**, and **Lease-Based Concurrency**) into a single Redis key with atomic all-or-nothing deduction (`RL.ACQUIRE`) and two-phase LLM usage settlement (`RL.SETTLE` / `RL.RELEASE`).

## Commands (`RL.*`)

### Rule Management
- `RL.CREATE key [TTL <ms>] RULE <name> <type> ... [RULE ...]`
  - `GCRA LIMIT <n> PERIOD <ms> [BURST <n>]`
  - `TOKEN_BUCKET CAPACITY <n> REFILL <n> PERIOD <ms> [MAX_DEBT <n>]`
  - `SLIDING_WINDOW LIMIT <n> PERIOD <ms>`
  - `CONCURRENCY LIMIT <n> [DEFAULT_TTL <ms>]`
- `RL.RULE.SET key <name> <type> ...` — Add or hot-update a rule (clamping existing state smoothly).
- `RL.RULE.DEL key <name>` — Remove a rule (returns `1` or `0`).
- `RL.RESET key [RULE <name>] [NOW <ms>]` — Reset state and active leases for the key or a single rule.

### Hot Path
- `RL.ACQUIRE key [LEASE <id> [TTL <ms>]] [NOW <ms>] COST <rule1> <n1> [<rule2> <n2> ...]`
  - Atomically evaluates all requested rules; if any rule rejects, **zero** rules are deducted and `blocking_rule` + `retry_after_ms` are returned.
- `RL.SETTLE key <lease_id> [NOW <ms>] [ACTUAL <rule1> <n1> ... | ADJUST <rule1> <delta1> ...]`
  - Releases concurrency slots and refunds unused estimated tokens (or debits overage up to `MAX_DEBT`). Idempotent by `lease_id`.
- `RL.RELEASE key <lease_id> [REFUND_ALL] [NOW <ms>]`
  - Early lease release (e.g., cancelled upstream request); optional `REFUND_ALL` returns eligible reserved quota.

  Both settlement and release report the applied whole-unit change in each
  adjustment's delta. Negative adjustments are limited to the reservation.
  Sliding-window refunds apply to the original window while it is current
  or previous. Older windows receive no refund. GCRA and token buckets deduct
  elapsed recovery at the current rate, rounding the refundable amount down
  to whole units. Extra charges apply at settlement time, subject to debt
  and storage limits.
- `RL.RENEW key <lease_id> TTL <ms> [NOW <ms>]`
  - Extends an active lease's expiration to `now_ms + ttl_ms`.
- `RL.THROTTLE key <limit> <period_ms> <burst> [COST <n>] [NOW <ms>]`
  - Zero-setup single-rule GCRA fast path (`redis-cell`-style `[allowed, limit, remaining, retry_after_ms, reset_after_ms]`).

### Inspection & Internal
- `RL.PEEK key [NOW <ms>] [COST <rule1> <n1> ...]` — Read-only dry-run evaluation.
- `RL.INFO key [NOW <ms>]` — Inspect rule configs, remaining quotas, active slots, debt, and memory usage.
- `RL.LOADCHUNK key <idx> <total> <data>` — Administrative command for 64 KiB AOF chunks.
  Direct imports belong to one client and database. Staging is limited to 16 keys
  with 64 MiB of combined payload and clears on disconnect. Normal client
  imports and primary RESTORE operations enforce the configured key limits.
  Replicas accept restored data under the codec limits to allow replication
  from a primary with higher settings. This also applies to writable replicas.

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
