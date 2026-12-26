"""Extra Head-to-Head Benchmark Suites for Valkey 9.1.5 (Modules 6-9).

Covers the four modules added to complete full 9-module Valkey 9.1.5 benchmarking:
  - ratelimit : gemini-ratelimit (RL.*) vs production EVALSHA Lua (GCRA + Composite 3D)
  - queue     : gemini-queue (Q.*) vs BullMQ-style multi-key EVALSHA Lua (FIFO/Priority/DAG/Delayed)
  - crdt      : gemini-crdt (CRDT.*) vs Native Valkey + Tombstone GC + Rust vs Python crdt-syncer
  - graph     : gemini-graph (G.*) bi-temporal KG ops + 2-hop subgraph vs Lua Set-BFS
"""

from __future__ import annotations

import json
import os
import random
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any


# ---------------------------------------------------------------------------
# Lua Baselines (fair EVALSHA equivalents running on the exact same Valkey 9.1.5)
# ---------------------------------------------------------------------------

# 1a. Single-rule GCRA Lua (equivalent to RL.THROTTLE)
LUA_GCRA = """
local key = KEYS[1]
local limit = tonumber(ARGV[1])
local period_ms = tonumber(ARGV[2])
local burst = tonumber(ARGV[3])
local cost = tonumber(ARGV[4])
local now_us = tonumber(ARGV[5])

local emission = math.floor((period_ms * 1000) / limit)
local delay_tol = emission * burst
local tat = tonumber(redis.call('GET', key)) or now_us
if tat < now_us then tat = now_us end
local new_tat = tat + emission * cost
local allow_at = new_tat - delay_tol
if now_us >= allow_at then
  redis.call('SET', key, tostring(new_tat), 'PX', period_ms * 2)
  local rem = math.floor((now_us + delay_tol - new_tat) / emission)
  if rem < 0 then rem = 0 end
  return {1, burst, rem, 0, math.floor((new_tat - now_us) / 1000)}
else
  local retry_ms = math.ceil((allow_at - now_us) / 1000)
  return {0, burst, 0, retry_ms, math.floor((tat - now_us) / 1000)}
end
"""

# 1b. Composite 3D AI Gateway Lua (RPM GCRA + TPM Token Bucket w/ debt + Concurrency Lease)
LUA_COMP_ACQUIRE = """
local s_key, c_key, l_key = KEYS[1], KEYS[2], KEYS[3]
local lease_id = ARGV[1]
local ttl_ms = tonumber(ARGV[2])
local now_ms = tonumber(ARGV[3])
local rpm_cost = tonumber(ARGV[4])
local tpm_cost = tonumber(ARGV[5])
local conc_cost = tonumber(ARGV[6])

local rpm_lim, rpm_per, rpm_burst = 1000000, 60000, 1000000
local tpm_cap, tpm_refill, tpm_per = 100000000, 100000000, 60000
local conc_lim = tonumber(ARGV[7])

-- Evict expired concurrency leases
local expired = redis.call('ZRANGEBYSCORE', c_key, '-inf', now_ms)
if #expired > 0 then
  redis.call('ZREMRANGEBYSCORE', c_key, '-inf', now_ms)
  redis.call('HDEL', l_key, unpack(expired))
end

local active = redis.call('ZCARD', c_key)
if active + conc_cost > conc_lim then
  return {0, 'conc', 100}
end

local vals = redis.call('HMGET', s_key, 'tat', 'tok', 'ts')
local now_us = now_ms * 1000
local emission = math.floor((rpm_per * 1000) / rpm_lim)
local delay_tol = emission * rpm_burst
local tat = tonumber(vals[1]) or now_us
if tat < now_us then tat = now_us end
local new_tat = tat + emission * rpm_cost
if now_us < (new_tat - delay_tol) then
  return {0, 'rpm', 100}
end

local tok = tonumber(vals[2]) or tpm_cap
local last_ts = tonumber(vals[3]) or now_ms
if now_ms > last_ts then
  tok = math.min(tpm_cap, tok + math.floor((now_ms - last_ts) * tpm_refill / tpm_per))
end
if tok < tpm_cost then
  return {0, 'tpm', 100}
end

-- Commit all 3 dimensions atomically
tok = tok - tpm_cost
redis.call('HSET', s_key, 'tat', new_tat, 'tok', tok, 'ts', now_ms)
if conc_cost > 0 then
  redis.call('ZADD', c_key, now_ms + ttl_ms, lease_id)
  redis.call('HSET', l_key, lease_id, tpm_cost)
end
return {1, '', tok}
"""

LUA_COMP_SETTLE = """
local s_key, c_key, l_key = KEYS[1], KEYS[2], KEYS[3]
local lease_id = ARGV[1]
local actual_tpm = tonumber(ARGV[2])
local max_debt = tonumber(ARGV[3])
local tpm_cap = 100000000

local reserved = tonumber(redis.call('HGET', l_key, lease_id))
if not reserved then
  return {0, 'not_found', 0}
end
redis.call('ZREM', c_key, lease_id)
redis.call('HDEL', l_key, lease_id)

local delta = actual_tpm - reserved
local tok = tonumber(redis.call('HGET', s_key, 'tok')) or tpm_cap
tok = tok - delta
if tok > tpm_cap then tok = tpm_cap end
if tok < -max_debt then tok = -max_debt end
redis.call('HSET', s_key, 'tok', tok)
return {1, 'settled', delta}
"""

# 2. BullMQ-style Multi-Key Queue Lua (Priority + Delayed + Active + DAG deps)
LUA_Q_ENQUEUE = """
local ready_k, delayed_k, jobs_k, deps_rem_k, deps_children_k = KEYS[1], KEYS[2], KEYS[3], KEYS[4], KEYS[5]
local job_id = ARGV[1]
local payload = ARGV[2]
local prio = tonumber(ARGV[3])
local delay_ms = tonumber(ARGV[4])
local now_ms = tonumber(ARGV[5])
local dep_cnt = tonumber(ARGV[6])

redis.call('HSET', jobs_k, job_id, payload)
local pending = 0
for i = 1, dep_cnt do
  local pid = ARGV[6 + i]
  if redis.call('HEXISTS', jobs_k, pid .. ':done') == 0 then
    pending = pending + 1
    local cur = redis.call('HGET', deps_children_k, pid)
    if cur then
      redis.call('HSET', deps_children_k, pid, cur .. ',' .. job_id)
    else
      redis.call('HSET', deps_children_k, pid, job_id)
    end
  end
end

if pending > 0 then
  redis.call('HSET', deps_rem_k, job_id, pending)
  return 'PENDING'
elseif delay_ms > 0 then
  redis.call('ZADD', delayed_k, now_ms + delay_ms, job_id)
  return 'DELAYED'
else
  redis.call('ZADD', ready_k, -prio, job_id)
  return 'READY'
end
"""

LUA_Q_DEQUEUE = """
local ready_k, delayed_k, active_k, jobs_k = KEYS[1], KEYS[2], KEYS[3], KEYS[4]
local count = tonumber(ARGV[1])
local now_ms = tonumber(ARGV[2])
local lease_ttl = tonumber(ARGV[3])

-- Promote due delayed jobs (bounded 256 like gemini-queue)
local due = redis.call('ZRANGEBYSCORE', delayed_k, '-inf', now_ms, 'LIMIT', 0, 256)
if #due > 0 then
  for _, jid in ipairs(due) do
    redis.call('ZREM', delayed_k, jid)
    redis.call('ZADD', ready_k, 0, jid)
  end
end

local popped = redis.call('ZPOPMIN', ready_k, count)
local res = {}
for i = 1, #popped, 2 do
  local jid = popped[i]
  redis.call('ZADD', active_k, now_ms + lease_ttl, jid)
  res[#res + 1] = {jid, redis.call('HGET', jobs_k, jid) or ''}
end
return res
"""

LUA_Q_ACK = """
local ready_k, active_k, jobs_k, deps_rem_k, deps_children_k = KEYS[1], KEYS[2], KEYS[3], KEYS[4], KEYS[5]
local job_id = ARGV[1]
local result = ARGV[2]

if redis.call('ZREM', active_k, job_id) == 0 then
  return 0
end
redis.call('HSET', jobs_k, job_id .. ':done', result)
local children_csv = redis.call('HGET', deps_children_k, job_id)
local unblocked = 0
if children_csv then
  redis.call('HDEL', deps_children_k, job_id)
  for cid in string.gmatch(children_csv, '([^,]+)') do
    local rem = redis.call('HINCRBY', deps_rem_k, cid, -1)
    if rem <= 0 then
      redis.call('HDEL', deps_rem_k, cid)
      redis.call('ZADD', ready_k, 0, cid)
      unblocked = unblocked + 1
    end
  end
end
return unblocked
"""

# 3. Native Set-based 2-hop Bounded BFS Lua (baseline for G.SUBGRAPH DEPTH 2)
LUA_GRAPH_SUBGRAPH_D2 = """
local prefix = ARGV[1]
local max_nodes = tonumber(ARGV[2])
local max_edges = tonumber(ARGV[3])
local visited = {}
local nodes = {}
local edges = 0
local frontier = {}

local edge_list = {}

for i = 4, #ARGV do
  local s = ARGV[i]
  if not visited[s] and #nodes < max_nodes then
    visited[s] = true
    nodes[#nodes + 1] = s
    frontier[#frontier + 1] = s
  end
end

for depth = 1, 2 do
  local next_f = {}
  for _, u in ipairs(frontier) do
    local nbrs = redis.call('SMEMBERS', prefix .. u)
    for _, v in ipairs(nbrs) do
      if edges >= max_edges then break end
      if not visited[v] then
        if #nodes < max_nodes then
          visited[v] = true
          nodes[#nodes + 1] = v
          next_f[#next_f + 1] = v
          edges = edges + 1
          edge_list[#edge_list + 1] = {u, v}
        end
      else
        edges = edges + 1
        edge_list[#edge_list + 1] = {u, v}
      end
    end
    if edges >= max_edges then break end
  end
  frontier = next_f
end
return {nodes, edge_list}
"""


def _find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def _parse_kv(raw: Any) -> dict[str, Any]:
    if isinstance(raw, dict):
        return {(k.decode() if isinstance(k, bytes) else str(k)): v for k, v in raw.items()}
    if isinstance(raw, list) and len(raw) % 2 == 0:
        return {
            (raw[i].decode() if isinstance(raw[i], bytes) else str(raw[i])): raw[i + 1]
            for i in range(0, len(raw), 2)
        }
    return {}


# ---------------------------------------------------------------------------
# Suite A: gemini-ratelimit vs Production Lua
# ---------------------------------------------------------------------------

def run_ratelimit_suite(r, measure_ops, get_mem_mb, quick: bool) -> dict[str, Any]:
    r.flushall()
    sha_gcra = r.script_load(LUA_GCRA)
    sha_acq = r.script_load(LUA_COMP_ACQUIRE)
    sha_set = r.script_load(LUA_COMP_SETTLE)

    n_gcra = 5000 if quick else 20000
    n_comp = 1500 if quick else 5000
    n_peek = 3000 if quick else 10000
    n_tenants = 1000 if quick else 5000

    # 1. Single-rule GCRA: RL.THROTTLE vs Lua GCRA
    rl_throttle = measure_ops(
        lambda i: r.execute_command("RL.THROTTLE", "rl:gcra:bench", "1000000", "60000", "1000000", "COST", "1", "NOW", str(10000 + i)),
        n_gcra,
        warmup=100,
    )
    lua_gcra = measure_ops(
        lambda i: r.evalsha(sha_gcra, 1, "lua:gcra:bench", "1000000", "60000", "1000000", "1", str((10000 + i) * 1000)),
        n_gcra,
        warmup=100,
    )

    # 2. Composite 3D (RPM + TPM + Concurrency): RL.ACQUIRE+RL.SETTLE vs Lua
    r.execute_command(
        "RL.CREATE", "rl:comp:bench",
        "RULE", "rpm", "GCRA", "LIMIT", "1000000", "PERIOD", "60000", "BURST", "1000000",
        "RULE", "tpm", "TOKEN_BUCKET", "CAPACITY", "100000000", "REFILL", "100000000", "PERIOD", "60000", "MAX_DEBT", "1000000",
        "RULE", "conc", "CONCURRENCY", "LIMIT", "1000", "DEFAULT_TTL", "30000",
    )

    def rl_acq_settle(i: int) -> None:
        lid = f"l{i}"
        now = str(100000 + i)
        r.execute_command("RL.ACQUIRE", "rl:comp:bench", "LEASE", lid, "TTL", "30000", "NOW", now, "COST", "rpm", "1", "tpm", "4000", "conc", "1")
        r.execute_command("RL.SETTLE", "rl:comp:bench", lid, "NOW", now, "ACTUAL", "tpm", "1500")

    def lua_acq_settle(i: int) -> None:
        lid = f"l{i}"
        now = str(100000 + i)
        r.evalsha(sha_acq, 3, "{lc}:s", "{lc}:c", "{lc}:l", lid, "30000", now, "1", "4000", "1", "1000")
        r.evalsha(sha_set, 3, "{lc}:s", "{lc}:c", "{lc}:l", lid, "1500", "1000000")

    rl_comp = measure_ops(rl_acq_settle, n_comp, warmup=50)
    lua_comp = measure_ops(lua_acq_settle, n_comp, warmup=50)

    # 3. RL.PEEK read-only simulation
    rl_peek = measure_ops(
        lambda i: r.execute_command("RL.PEEK", "rl:comp:bench", "NOW", str(200000 + i), "COST", "rpm", "1", "tpm", "4000", "conc", "1"),
        n_peek,
        warmup=100,
    )

    # 4. Hotspot probe: Active lease scaling (100 / 1000 / 3500 live leases on a single key)
    lease_levels = [100, 1000, 3500]
    lease_scaling: list[dict[str, Any]] = []
    n_probe = 300 if quick else 800
    for n_live in lease_levels:
        k = f"rl:scale:{n_live}"
        r.delete(k)
        r.execute_command(
            "RL.CREATE", k,
            "RULE", "rpm", "GCRA", "LIMIT", "1000000", "PERIOD", "60000", "BURST", "1000000",
            "RULE", "tpm", "TOKEN_BUCKET", "CAPACITY", "100000000", "REFILL", "100000000", "PERIOD", "60000", "MAX_DEBT", "1000000",
            "RULE", "conc", "CONCURRENCY", "LIMIT", str(n_live), "DEFAULT_TTL", "60000",
        )
        pipe = r.pipeline(transaction=False)
        for j in range(n_live):
            # Stagger expiries across 100 buckets so expiry-group traversal is realistic
            ttl = 10000 + (j % 100) * 500
            pipe.execute_command(
                "RL.ACQUIRE", k, "LEASE", f"live:{j}", "TTL", str(ttl), "NOW", "1000",
                "COST", "rpm", "1", "tpm", "100", "conc", "1",
            )
            if j % 200 == 199:
                pipe.execute()
        pipe.execute()

        # Allowed path (no new lease, checks quota while N leases live)
        acq_allow = measure_ops(
            lambda i: r.execute_command("RL.ACQUIRE", k, "NOW", "2000", "COST", "rpm", "1", "tpm", "10"),
            n_probe,
            warmup=30,
        )
        # Rejected concurrency path (conc is full at n_live -> scans expiry groups for retry_after_ms!)
        acq_reject = measure_ops(
            lambda i: r.execute_command("RL.ACQUIRE", k, "LEASE", f"rej:{i}", "TTL", "10000", "NOW", "2000", "COST", "conc", "1"),
            n_probe,
            warmup=30,
        )
        rl_info_m = measure_ops(
            lambda i: r.execute_command("RL.INFO", k, "NOW", "2000"),
            min(n_probe, 400),
            warmup=20,
        )
        mem_kb = round(int(r.execute_command("MEMORY", "USAGE", k)) / 1024.0, 2)
        lease_scaling.append({
            "active_leases": n_live,
            "acquire_allow": acq_allow,
            "acquire_reject_conc": acq_reject,
            "rl_info": rl_info_m,
            "memory_kb": mem_kb,
        })

    # 5. Multi-tenant memory footprint (gemini-ratelimit single key vs Lua 3-key per tenant)
    r.execute_command("FLUSHALL", "SYNC")
    base_rl = get_mem_mb(r)
    pipe = r.pipeline(transaction=False)
    for t in range(n_tenants):
        tk = f"rl:t:{t}"
        pipe.execute_command(
            "RL.CREATE", tk,
            "RULE", "rpm", "GCRA", "LIMIT", "60", "PERIOD", "60000", "BURST", "10",
            "RULE", "tpm", "TOKEN_BUCKET", "CAPACITY", "100000", "REFILL", "100000", "PERIOD", "60000", "MAX_DEBT", "10000",
            "RULE", "conc", "CONCURRENCY", "LIMIT", "5", "DEFAULT_TTL", "30000",
        )
        pipe.execute_command("RL.ACQUIRE", tk, "LEASE", "a", "TTL", "30000", "NOW", "1000", "COST", "rpm", "1", "tpm", "500", "conc", "1")
        pipe.execute_command("RL.ACQUIRE", tk, "LEASE", "b", "TTL", "30000", "NOW", "1000", "COST", "rpm", "1", "tpm", "500", "conc", "1")
        if t % 200 == 199:
            pipe.execute()
    pipe.execute()
    rl_mem_mb = round(get_mem_mb(r)["used_mb"] - base_rl["used_mb"], 3)

    r.execute_command("FLUSHALL", "SYNC")
    sha_acq = r.script_load(LUA_COMP_ACQUIRE)
    base_lua = get_mem_mb(r)
    pipe = r.pipeline(transaction=False)
    for t in range(n_tenants):
        pipe.evalsha(sha_acq, 3, f"{{lt:{t}}}:s", f"{{lt:{t}}}:c", f"{{lt:{t}}}:l", "a", "30000", "1000", "1", "500", "1", "5")
        pipe.evalsha(sha_acq, 3, f"{{lt:{t}}}:s", f"{{lt:{t}}}:c", f"{{lt:{t}}}:l", "b", "30000", "1000", "1", "500", "1", "5")
        if t % 200 == 199:
            pipe.execute()
    pipe.execute()
    lua_mem_mb = round(get_mem_mb(r)["used_mb"] - base_lua["used_mb"], 3)

    return {
        "gcra_throttle": {"gemini": rl_throttle, "lua": lua_gcra},
        "composite_acquire_settle": {"gemini": rl_comp, "lua": lua_comp},
        "rl_peek": rl_peek,
        "lease_scaling": lease_scaling,
        "memory_tenants": {
            "n_tenants": n_tenants,
            "gemini_mb": rl_mem_mb,
            "lua_mb": lua_mem_mb,
        },
    }


# ---------------------------------------------------------------------------
# Suite B: gemini-queue vs BullMQ-Style Multi-Key Lua
# ---------------------------------------------------------------------------

def run_queue_suite(r, measure_ops, get_mem_mb, quick: bool) -> dict[str, Any]:
    r.flushall()
    sha_enq = r.script_load(LUA_Q_ENQUEUE)
    sha_deq = r.script_load(LUA_Q_DEQUEUE)
    sha_ack = r.script_load(LUA_Q_ACK)

    n_life = 1000 if quick else 3000
    n_batch_jobs = 1600 if quick else 3200
    n_dags = 120 if quick else 400
    n_delayed = 1500 if quick else 4000
    payload_str = json.dumps({"tool": "search", "query": "checkout latency outage", "tenant": "acme"})

    # 1. Single-job full lifecycle: ENQUEUE -> DEQUEUE -> ACK
    q_seq = [0]

    def q_cycle(_i: int) -> None:
        q_seq[0] += 1
        jid = f"j{q_seq[0]}"
        r.execute_command("Q.ENQUEUE", "q:life", payload_str, "ID", jid, "PRIORITY", str(q_seq[0] % 10), "KEEP_COMPLETED", "0")
        deq = r.execute_command("Q.DEQUEUE", "q:life", "COUNT", "1", "WORKER", "w1")
        jm = _parse_kv(deq[0])
        r.execute_command("Q.ACK", "q:life", jid, "LEASE", str(jm["lease_id"]), "RESULT", '{"ok":true}')

    lua_seq = [0]

    def lua_cycle(_i: int) -> None:
        lua_seq[0] += 1
        jid = f"j{lua_seq[0]}"
        now = str(10000 + lua_seq[0])
        r.evalsha(sha_enq, 5, "{bq}:r", "{bq}:d", "{bq}:j", "{bq}:dr", "{bq}:dc", jid, payload_str, str(lua_seq[0] % 10), "0", now, "0")
        r.evalsha(sha_deq, 4, "{bq}:r", "{bq}:d", "{bq}:a", "{bq}:j", "1", now, "30000")
        r.evalsha(sha_ack, 5, "{bq}:r", "{bq}:a", "{bq}:j", "{bq}:dr", "{bq}:dc", jid, '{"ok":true}')

    q_life = measure_ops(q_cycle, n_life, warmup=50)
    lua_life = measure_ops(lua_cycle, n_life, warmup=50)

    # 2. Batch Dequeue (COUNT 16) throughput
    r.flushall()
    sha_enq = r.script_load(LUA_Q_ENQUEUE)
    sha_deq = r.script_load(LUA_Q_DEQUEUE)
    sha_ack = r.script_load(LUA_Q_ACK)

    pipe = r.pipeline(transaction=False)
    for i in range(n_batch_jobs):
        pipe.execute_command("Q.ENQUEUE", "q:batch", payload_str, "ID", f"b{i}", "PRIORITY", str(i % 20), "KEEP_COMPLETED", "0")
        if i % 200 == 199:
            pipe.execute()
    pipe.execute()

    n_batches = n_batch_jobs // 16
    q_batch = measure_ops(
        lambda i: r.execute_command("Q.DEQUEUE", "q:batch", "COUNT", "16", "WORKER", "w1"),
        n_batches - 5,
        warmup=5,
    )
    q_batch["jobs_per_sec"] = round(q_batch["qps"] * 16, 1)

    pipe = r.pipeline(transaction=False)
    for i in range(n_batch_jobs):
        pipe.evalsha(sha_enq, 5, "{bb}:r", "{bb}:d", "{bb}:j", "{bb}:dr", "{bb}:dc", f"b{i}", payload_str, str(i % 20), "0", "10000", "0")
        if i % 200 == 199:
            pipe.execute()
    pipe.execute()

    lua_batch = measure_ops(
        lambda i: r.evalsha(sha_deq, 4, "{bb}:r", "{bb}:d", "{bb}:a", "{bb}:j", "16", "10000", "30000"),
        n_batches - 5,
        warmup=5,
    )
    lua_batch["jobs_per_sec"] = round(lua_batch["qps"] * 16, 1)

    # 3. 5-Node AI Agent DAG Workflow (plan -> [t1, t2, t3] -> summarize)
    r.flushall()
    sha_enq = r.script_load(LUA_Q_ENQUEUE)
    sha_deq = r.script_load(LUA_Q_DEQUEUE)
    sha_ack = r.script_load(LUA_Q_ACK)

    q_dag_seq = [0]

    def q_run_dag(_i: int) -> None:
        q_dag_seq[0] += 1
        p = f"d{q_dag_seq[0]}:"
        pipe_d = r.pipeline(transaction=False)
        pipe_d.execute_command("Q.ENQUEUE", "q:dag", payload_str, "ID", f"{p}plan", "PRIORITY", "10", "KEEP_COMPLETED", "0")
        pipe_d.execute_command("Q.ENQUEUE", "q:dag", payload_str, "ID", f"{p}t1", "DEPENDS_ON", "1", f"{p}plan", "KEEP_COMPLETED", "0")
        pipe_d.execute_command("Q.ENQUEUE", "q:dag", payload_str, "ID", f"{p}t2", "DEPENDS_ON", "1", f"{p}plan", "KEEP_COMPLETED", "0")
        pipe_d.execute_command("Q.ENQUEUE", "q:dag", payload_str, "ID", f"{p}t3", "DEPENDS_ON", "1", f"{p}plan", "KEEP_COMPLETED", "0")
        pipe_d.execute_command("Q.ENQUEUE", "q:dag", payload_str, "ID", f"{p}sum", "DEPENDS_ON", "3", f"{p}t1", f"{p}t2", f"{p}t3", "KEEP_COMPLETED", "0")
        pipe_d.execute()
        # Execute 3 stages: plan -> [t1, t2, t3] -> sum
        j0 = _parse_kv(r.execute_command("Q.DEQUEUE", "q:dag", "COUNT", "1", "WORKER", "w")[0])
        r.execute_command("Q.ACK", "q:dag", j0["id"], "LEASE", str(j0["lease_id"]))
        js = r.execute_command("Q.DEQUEUE", "q:dag", "COUNT", "3", "WORKER", "w")
        pipe_a = r.pipeline(transaction=False)
        for raw_j in js:
            jm = _parse_kv(raw_j)
            pipe_a.execute_command("Q.ACK", "q:dag", jm["id"], "LEASE", str(jm["lease_id"]))
        pipe_a.execute()
        j_end = _parse_kv(r.execute_command("Q.DEQUEUE", "q:dag", "COUNT", "1", "WORKER", "w")[0])
        r.execute_command("Q.ACK", "q:dag", j_end["id"], "LEASE", str(j_end["lease_id"]))

    lua_dag_seq = [0]

    def lua_run_dag(_i: int) -> None:
        lua_dag_seq[0] += 1
        p = f"d{lua_dag_seq[0]}:"
        now = str(10000 + lua_dag_seq[0])
        pipe_d = r.pipeline(transaction=False)
        pipe_d.evalsha(sha_enq, 5, "{bd}:r", "{bd}:d", "{bd}:j", "{bd}:dr", "{bd}:dc", f"{p}plan", payload_str, "10", "0", now, "0")
        pipe_d.evalsha(sha_enq, 5, "{bd}:r", "{bd}:d", "{bd}:j", "{bd}:dr", "{bd}:dc", f"{p}t1", payload_str, "5", "0", now, "1", f"{p}plan")
        pipe_d.evalsha(sha_enq, 5, "{bd}:r", "{bd}:d", "{bd}:j", "{bd}:dr", "{bd}:dc", f"{p}t2", payload_str, "5", "0", now, "1", f"{p}plan")
        pipe_d.evalsha(sha_enq, 5, "{bd}:r", "{bd}:d", "{bd}:j", "{bd}:dr", "{bd}:dc", f"{p}t3", payload_str, "5", "0", now, "1", f"{p}plan")
        pipe_d.evalsha(sha_enq, 5, "{bd}:r", "{bd}:d", "{bd}:j", "{bd}:dr", "{bd}:dc", f"{p}sum", payload_str, "8", "0", now, "3", f"{p}t1", f"{p}t2", f"{p}t3")
        pipe_d.execute()
        j0 = r.evalsha(sha_deq, 4, "{bd}:r", "{bd}:d", "{bd}:a", "{bd}:j", "1", now, "30000")[0]
        r.evalsha(sha_ack, 5, "{bd}:r", "{bd}:a", "{bd}:j", "{bd}:dr", "{bd}:dc", j0[0], "ok")
        js = r.evalsha(sha_deq, 4, "{bd}:r", "{bd}:d", "{bd}:a", "{bd}:j", "3", now, "30000")
        pipe_a = r.pipeline(transaction=False)
        for item in js:
            pipe_a.evalsha(sha_ack, 5, "{bd}:r", "{bd}:a", "{bd}:j", "{bd}:dr", "{bd}:dc", item[0], "ok")
        pipe_a.execute()
        j_end = r.evalsha(sha_deq, 4, "{bd}:r", "{bd}:d", "{bd}:a", "{bd}:j", "1", now, "30000")[0]
        r.evalsha(sha_ack, 5, "{bd}:r", "{bd}:a", "{bd}:j", "{bd}:dr", "{bd}:dc", j_end[0], "ok")

    q_dag = measure_ops(q_run_dag, n_dags, warmup=10)
    q_dag["jobs_per_sec"] = round(q_dag["qps"] * 5, 1)
    lua_dag = measure_ops(lua_run_dag, n_dags, warmup=10)
    lua_dag["jobs_per_sec"] = round(lua_dag["qps"] * 5, 1)

    # 4. Delayed Burst Promotion (Q.TICK LIMIT 256 over simultaneous deadline)
    r.flushall()
    pipe = r.pipeline(transaction=False)
    for i in range(n_delayed):
        pipe.execute_command("Q.ENQUEUE", "q:del", payload_str, "ID", f"dl{i}", "DELAY", "1000", "NOW", "10000", "KEEP_COMPLETED", "0")
        if i % 250 == 249:
            pipe.execute()
    pipe.execute()
    tick_lats: list[float] = []
    promoted_total = 0
    t0 = time.perf_counter()
    while True:
        s = time.perf_counter()
        n = int(r.execute_command("Q.TICK", "q:del", "NOW", "20000", "LIMIT", "256"))
        tick_lats.append((time.perf_counter() - s) * 1000.0)
        promoted_total += n
        if n == 0:
            break
    elapsed_del = time.perf_counter() - t0
    tick_lats.sort()
    delayed_burst = {
        "jobs_promoted": promoted_total,
        "ticks": len(tick_lats),
        "elapsed_s": round(elapsed_del, 4),
        "promoted_per_sec": round(promoted_total / elapsed_del, 1) if elapsed_del > 0 else 0.0,
        "tick_p50_ms": round(tick_lats[len(tick_lats) // 2], 3) if tick_lats else 0.0,
        "tick_p99_ms": round(tick_lats[min(len(tick_lats) - 1, int(len(tick_lats) * 0.99))], 3) if tick_lats else 0.0,
    }

    # 5. Backlog Depth Scaling & Memory (gemini-queue single key vs BullMQ multi-key)
    depths = [1000, 5000, 15000] if quick else [1000, 10000, 30000]
    depth_scaling: list[dict[str, Any]] = []
    for d in depths:
        r.execute_command("FLUSHALL", "SYNC")
        sha_enq = r.script_load(LUA_Q_ENQUEUE)
        pipe = r.pipeline(transaction=False)
        for i in range(d):
            pipe.execute_command("Q.ENQUEUE", "q:depth", payload_str, "ID", f"k{i}", "PRIORITY", str(i % 100))
            if i % 500 == 499:
                pipe.execute()
        pipe.execute()
        q_mem_mb = round(int(r.execute_command("MEMORY", "USAGE", "q:depth")) / (1024 * 1024), 3)
        enq_seq = [0]

        def enq_extra(_i: int) -> None:
            enq_seq[0] += 1
            r.execute_command("Q.ENQUEUE", "q:depth", payload_str, "ID", f"extra{enq_seq[0]}", "PRIORITY", str(enq_seq[0] % 100))

        enq_d = measure_ops(enq_extra, 300 if quick else 800, warmup=20)
        deq_d = measure_ops(
            lambda i: r.execute_command("Q.DEQUEUE", "q:depth", "COUNT", "1", "WORKER", "w1"),
            300 if quick else 800,
            warmup=20,
        )
        info_d = measure_ops(lambda i: r.execute_command("Q.INFO", "q:depth"), 200, warmup=20)

        # Compare memory against BullMQ multi-key at same depth
        r.execute_command("FLUSHALL", "SYNC")
        sha_enq = r.script_load(LUA_Q_ENQUEUE)
        base_m = get_mem_mb(r)
        pipe = r.pipeline(transaction=False)
        for i in range(d):
            pipe.evalsha(sha_enq, 5, "{bm}:r", "{bm}:d", "{bm}:j", "{bm}:dr", "{bm}:dc", f"k{i}", payload_str, str(i % 100), "0", "10000", "0")
            if i % 500 == 499:
                pipe.execute()
        pipe.execute()
        lua_mem_mb = round(get_mem_mb(r)["used_mb"] - base_m["used_mb"], 3)

        depth_scaling.append({
            "depth": d,
            "q_enqueue": enq_d,
            "q_dequeue": deq_d,
            "q_info": info_d,
            "gemini_mem_mb": q_mem_mb,
            "lua_mem_mb": lua_mem_mb,
        })

    return {
        "lifecycle_1": {"gemini": q_life, "lua": lua_life},
        "batch_dequeue_16": {"gemini": q_batch, "lua": lua_batch},
        "dag_5node": {"gemini": q_dag, "lua": lua_dag},
        "delayed_burst": delayed_burst,
        "depth_scaling": depth_scaling,
    }


# ---------------------------------------------------------------------------
# Suite C: gemini-crdt + Rust crdt-syncer vs Python crdt_syncer
# ---------------------------------------------------------------------------

def _start_valkey_crdt(port: int, site_id: str, so_path: str, workdir: str) -> subprocess.Popen[bytes]:
    d = os.path.join(workdir, f"vk_{site_id}_{port}")
    os.makedirs(d, exist_ok=True)
    log_f = open(os.path.join(d, "valkey.log"), "wb")
    proc = subprocess.Popen(
        [
            "valkey-server",
            "--bind", "127.0.0.1",
            "--port", str(port),
            "--dir", d,
            "--save", "",
            "--appendonly", "no",
            "--loglevel", "warning",
            "--notify-keyspace-events", "Ed",
            "--loadmodule", so_path,
            "--GeminiCRDT.site-id", site_id,
        ],
        stdout=log_f,
        stderr=subprocess.STDOUT,
    )
    import redis
    c = redis.Redis(host="127.0.0.1", port=port)
    for _ in range(100):
        try:
            if c.ping():
                c.close()
                return proc
        except Exception:
            time.sleep(0.05)
    proc.terminate()
    raise RuntimeError(f"valkey-server failed to start for {site_id} on {port}")


def run_crdt_suite(
    r, measure_ops, get_mem_mb, quick: bool, so_path: str, syncer_bin: str, py_syncer: str
) -> dict[str, Any]:
    import redis

    r.flushall()
    n_ops = 4000 if quick else 15000
    n_delta = 500 if quick else 2000
    n_tomb = 1500 if quick else 4000
    n_sync_keys = 1000 if quick else 3000

    # 1. Single-node CRDT ops vs Native Valkey
    crdt_incr = measure_ops(lambda i: r.execute_command("CRDT.COUNTER.INCRBY", "c:cnt", "1"), n_ops, warmup=100)
    nat_incr = measure_ops(lambda i: r.execute_command("INCRBY", "n:cnt", "1"), n_ops, warmup=100)

    crdt_sadd = measure_ops(lambda i: r.execute_command("CRDT.SET.ADD", "c:set", f"m:{i}"), n_ops, warmup=100)
    nat_sadd = measure_ops(lambda i: r.execute_command("SADD", "n:set", f"m:{i}"), n_ops, warmup=100)

    crdt_mset = measure_ops(
        lambda i: r.execute_command("CRDT.MAP.SET", "c:map", f"f:{i % 200}", f"val:{i}"), n_ops, warmup=100
    )
    nat_hset = measure_ops(
        lambda i: r.execute_command("HSET", "n:map", f"f:{i % 200}", f"val:{i}"), n_ops, warmup=100
    )

    # 2. Delta & Merge throughput (100-event delta + fresh 1-event merge)
    r.delete("c:dsrc", "c:ddst")
    for i in range(100):
        r.execute_command("CRDT.SET.ADD", "c:dsrc", f"e:{i}")
    delta_100_bytes = len(r.execute_command("CRDT.DELTA", "c:dsrc"))
    crdt_delta_100 = measure_ops(lambda i: r.execute_command("CRDT.DELTA", "c:dsrc"), n_delta, warmup=30)

    # Pre-generate fresh single-event deltas from a second key
    deltas_1: list[bytes] = []
    r.delete("c:mgen")
    ctx_prev = None
    n_fresh_merge = 500 if quick else 1500
    for i in range(n_fresh_merge + 60):
        r.execute_command("CRDT.SET.ADD", "c:mgen", f"item:{i}")
        if ctx_prev is None:
            d = r.execute_command("CRDT.DELTA", "c:mgen")
        else:
            d = r.execute_command("CRDT.DELTA", "c:mgen", "CONTEXT", ctx_prev)
        deltas_1.append(d)
        ctx_prev = r.execute_command("CRDT.CONTEXT", "c:mgen")
    # CRDT key binding requires matching key name -> delete c:mgen and merge deltas into c:mgen
    r.delete("c:mgen")
    merge_idx = [0]

    def merge_fresh_one(_i: int) -> None:
        idx = merge_idx[0]
        merge_idx[0] = idx + 1
        r.execute_command("CRDT.MERGE", "c:mgen", deltas_1[idx])

    crdt_merge_fresh = measure_ops(merge_fresh_one, n_fresh_merge, warmup=50)

    # 3. Hotspot probe: Tombstone accumulation & CRDT.GC impact
    r.delete("c:tomb")
    pipe = r.pipeline(transaction=False)
    for i in range(n_tomb):
        pipe.execute_command("CRDT.SET.ADD", "c:tomb", f"t:{i}")
        if i % 250 == 249:
            pipe.execute()
    pipe.execute()
    n_rem = int(n_tomb * 0.8)
    pipe = r.pipeline(transaction=False)
    for i in range(n_rem):
        pipe.execute_command("CRDT.SET.REM", "c:tomb", f"t:{i}")
        if i % 250 == 249:
            pipe.execute()
    pipe.execute()

    tomb_mem_before_kb = round(int(r.execute_command("MEMORY", "USAGE", "c:tomb")) / 1024.0, 2)
    tomb_delta_before_bytes = len(r.execute_command("CRDT.DELTA", "c:tomb"))
    tomb_members_before = measure_ops(lambda i: r.execute_command("CRDT.SET.MEMBERS", "c:tomb"), 150, warmup=10)
    tomb_delta_before = measure_ops(lambda i: r.execute_command("CRDT.DELTA", "c:tomb"), 150, warmup=10)

    floor_ctx = r.execute_command("CRDT.CONTEXT", "c:tomb")
    t_gc0 = time.perf_counter()
    r.execute_command("CRDT.GC", "c:tomb", "FLOOR", floor_ctx)
    gc_ms = round((time.perf_counter() - t_gc0) * 1000.0, 3)

    tomb_mem_after_kb = round(int(r.execute_command("MEMORY", "USAGE", "c:tomb")) / 1024.0, 2)
    tomb_delta_after_bytes = len(r.execute_command("CRDT.DELTA", "c:tomb"))
    tomb_members_after = measure_ops(lambda i: r.execute_command("CRDT.SET.MEMBERS", "c:tomb"), 150, warmup=10)
    tomb_delta_after = measure_ops(lambda i: r.execute_command("CRDT.DELTA", "c:tomb"), 150, warmup=10)

    # 4. Dual-site Cross-DC Sync: Rust gemini-crdt-syncer vs Python examples/crdt_syncer
    syncer_results: dict[str, Any] = {}
    has_rust = bool(syncer_bin) and os.path.isfile(syncer_bin) and os.access(syncer_bin, os.X_OK)
    has_py = bool(py_syncer) and os.path.isfile(py_syncer)

    with tempfile.TemporaryDirectory(prefix="crdt_sync_bench_") as workdir:
        modes: list[tuple[str, str]] = []
        if has_py:
            modes.append(("py_direct", "Python (Direct RESP)"))
            modes.append(("py_http", "Python (HTTP/1.1)"))
        if has_rust:
            modes.append(("rs_direct", "Rust (Direct Pipeline)"))
            modes.append(("rs_http", "Rust (HTTP/2 Batch+zstd)"))

        for mode_id, label in modes:
            p1, p2 = _find_free_port(), _find_free_port()
            dc1 = _start_valkey_crdt(p1, "dc1", so_path, workdir)
            dc2 = _start_valkey_crdt(p2, "dc2", so_path, workdir)
            rx_proc = None
            try:
                c1 = redis.Redis(host="127.0.0.1", port=p1)
                pipe = c1.pipeline(transaction=False)
                for i in range(n_sync_keys):
                    pipe.execute_command("CRDT.MAP.SET", f"bk:{i}", "user", f"u{i}", "payload", "x" * 128)
                    if i % 300 == 299:
                        pipe.execute()
                pipe.execute()
                c1.close()

                is_rust = mode_id.startswith("rs_")
                is_http = mode_id.endswith("_http")
                if is_http:
                    hp = _find_free_port()
                    rx_cmd = (
                        [syncer_bin, "--log-level", "ERROR", "serve", "--redis", f"redis://127.0.0.1:{p2}", "--listen", f"127.0.0.1:{hp}"]
                        if is_rust
                        else [sys.executable, py_syncer, "--log-level", "ERROR", "serve", "--redis", f"redis://127.0.0.1:{p2}", "--listen", f"127.0.0.1:{hp}"]
                    )
                    rx_proc = subprocess.Popen(rx_cmd)
                    time.sleep(0.35)
                    peer_spec = f"dc2=http://127.0.0.1:{hp}"
                else:
                    peer_spec = f"dc2=redis://127.0.0.1:{p2}"

                cmd = (
                    [
                        syncer_bin, "--log-level", "ERROR", "run",
                        "--site", "dc1", "--redis", f"redis://127.0.0.1:{p1}",
                        "--peer", peer_spec, "--once", "1",
                        "--batch-size", "128", "--concurrency", "16",
                    ]
                    if is_rust
                    else [
                        sys.executable, py_syncer, "--log-level", "ERROR", "run",
                        "--site", "dc1", "--redis", f"redis://127.0.0.1:{p1}",
                        "--peer", peer_spec, "--once", "1",
                    ]
                )
                t0 = time.perf_counter()
                subprocess.run(cmd, check=True)
                elapsed = time.perf_counter() - t0

                c2 = redis.Redis(host="127.0.0.1", port=p2)
                assert c2.dbsize() == n_sync_keys, f"{mode_id}: expected {n_sync_keys} keys on dc2, got {c2.dbsize()}"
                c2.close()

                syncer_results[mode_id] = {
                    "label": label,
                    "keys": n_sync_keys,
                    "elapsed_s": round(elapsed, 4),
                    "keys_per_sec": round(n_sync_keys / elapsed, 1),
                }
            finally:
                if rx_proc and rx_proc.poll() is None:
                    rx_proc.terminate()
                    rx_proc.wait(timeout=5)
                dc1.terminate()
                dc2.terminate()
                dc1.wait(timeout=5)
                dc2.wait(timeout=5)

        # 5. Rust redb Checkpoint Incremental Resume verification
        if has_rust:
            p1, p2 = _find_free_port(), _find_free_port()
            dc1 = _start_valkey_crdt(p1, "dc1", so_path, workdir)
            dc2 = _start_valkey_crdt(p2, "dc2", so_path, workdir)
            ckpt_path = os.path.join(workdir, "bench.redb")
            n_ckpt = 500 if quick else 1500
            n_mut = 100
            try:
                c1 = redis.Redis(host="127.0.0.1", port=p1)
                pipe = c1.pipeline(transaction=False)
                for i in range(n_ckpt):
                    pipe.execute_command("CRDT.MAP.SET", f"ck:{i}", "v", "1", "p", "y" * 64)
                    if i % 250 == 249:
                        pipe.execute()
                pipe.execute()

                base_cmd = [
                    syncer_bin, "--log-level", "ERROR", "run",
                    "--site", "dc1", "--redis", f"redis://127.0.0.1:{p1}",
                    "--peer", f"dc2=redis://127.0.0.1:{p2}",
                    "--checkpoint-path", ckpt_path, "--once", "1",
                    "--batch-size", "128", "--concurrency", "16",
                ]
                t0 = time.perf_counter()
                subprocess.run(base_cmd, check=True)
                cold_s = time.perf_counter() - t0

                # Record full_deltas_served before incremental pass
                def _get_stat(raw_info: Any, name: str) -> int:
                    if isinstance(raw_info, dict):
                        for k, v in raw_info.items():
                            ks = k.decode("utf-8", "replace") if isinstance(k, bytes) else str(k)
                            if ks == name or ks.endswith("_" + name):
                                return int(v)
                        return 0
                    txt = raw_info.decode("utf-8", "replace") if isinstance(raw_info, bytes) else str(raw_info)
                    for line in txt.splitlines():
                        if ":" in line:
                            k, v = line.split(":", 1)
                            if k.strip() == name or k.strip().endswith("_" + name):
                                return int(v.strip())
                    return 0

                full_before = _get_stat(c1.execute_command("INFO", "GeminiCRDT"), "full_deltas_served")

                # Mutate 100 keys and resume from redb checkpoint
                pipe = c1.pipeline(transaction=False)
                for i in range(n_mut):
                    pipe.execute_command("CRDT.MAP.SET", f"ck:{i}", "v", "2")
                pipe.execute()

                t1 = time.perf_counter()
                subprocess.run(base_cmd, check=True)
                resume_s = time.perf_counter() - t1

                full_delta_inc = _get_stat(c1.execute_command("INFO", "GeminiCRDT"), "full_deltas_served") - full_before
                c1.close()

                syncer_results["rs_checkpoint_resume"] = {
                    "total_keys": n_ckpt,
                    "mutated_keys": n_mut,
                    "cold_sync_s": round(cold_s, 4),
                    "incremental_resume_s": round(resume_s, 4),
                    "full_deltas_on_resume": full_delta_inc,
                }
            finally:
                dc1.terminate()
                dc2.terminate()
                dc1.wait(timeout=5)
                dc2.wait(timeout=5)

    return {
        "single_node": {
            "counter_incr": {"crdt": crdt_incr, "native": nat_incr},
            "set_add": {"crdt": crdt_sadd, "native": nat_sadd},
            "map_set": {"crdt": crdt_mset, "native": nat_hset},
            "delta_100": {**crdt_delta_100, "delta_bytes": delta_100_bytes},
            "merge_fresh_1": crdt_merge_fresh,
        },
        "tombstone_gc": {
            "total_added": n_tomb,
            "tombstones": n_rem,
            "gc_ms": gc_ms,
            "mem_before_kb": tomb_mem_before_kb,
            "mem_after_kb": tomb_mem_after_kb,
            "delta_bytes_before": tomb_delta_before_bytes,
            "delta_bytes_after": tomb_delta_after_bytes,
            "members_before": tomb_members_before,
            "members_after": tomb_members_after,
            "delta_before": tomb_delta_before,
            "delta_after": tomb_delta_after,
        },
        "syncer": syncer_results,
    }


# ---------------------------------------------------------------------------
# Suite D: gemini-graph Bi-Temporal KG Benchmark (Module 9)
# ---------------------------------------------------------------------------

def run_graph_suite(r, measure_ops, get_mem_mb, quick: bool) -> dict[str, Any]:
    r.flushall()

    n_nodes = 2000 if quick else 5000
    n_edges = 10000 if quick else 25000
    n_ops = 400 if quick else 1200
    T1 = 1767225600000
    T1_MID = 1772323200000
    T2 = 1780272000000

    # 1. Measure G.NODE.SET
    node_set = measure_ops(
        lambda i: r.execute_command(
            "G.NODE.SET", "kg:b", f"n{i}", "LABELS", "1", "Service" if i % 3 == 0 else "Entity",
            "PROPS", "2", "tier", str(i % 5), "name", f"Node_{i}",
        ),
        min(n_nodes, 2000 if quick else 4000),
        warmup=50,
    )
    # Fill remaining nodes
    loaded_nodes = min(n_nodes, 2000 if quick else 4000)
    if loaded_nodes < n_nodes:
        pipe = r.pipeline(transaction=False)
        for i in range(loaded_nodes, n_nodes):
            pipe.execute_command("G.NODE.SET", "kg:b", f"n{i}", "LABELS", "1", "Entity", "PROPS", "1", "tier", str(i % 5))
            if i % 400 == 399:
                pipe.execute()
        pipe.execute()

    # Deterministic topology (mix of hubs + random links)
    rng = random.Random(42)
    edge_pairs: list[tuple[str, str, str, float]] = []
    edge_types = ["DEPENDS_ON", "OWNS", "GOVERNS", "CALLS", "DEPLOYED_IN"]
    # Both sides must represent the same directed simple graph. Reserve the
    # replacement endpoints too, so SUPERSEDE cannot introduce parallel edges.
    n_sup = min(400 if quick else 1000, n_edges // 5)
    replacements = [f"n{(i * 13 + 7) % n_nodes}" for i in range(n_sup)]
    used = [{i} for i in range(n_nodes)]
    for i, dst in enumerate(replacements):
        used[i].add(int(dst[1:]))
    for i in range(n_edges):
        u = f"n{i % n_nodes}"
        # 25% point to top-100 hub nodes for realistic GraphRAG skew
        v_idx = rng.randrange(0, 100) if rng.random() < 0.25 else rng.randrange(0, n_nodes)
        while v_idx in used[i % n_nodes]:
            v_idx = (v_idx + 1) % n_nodes
        used[i % n_nodes].add(v_idx)
        v = f"n{v_idx}"
        etype = edge_types[i % len(edge_types)]
        w = round(0.5 + (i % 10) * 0.2, 2)
        edge_pairs.append((u, v, etype, w))

    # 2. Measure G.EDGE.ADD
    n_edge_bench = min(n_edges, 2000 if quick else 5000)
    edge_ids: list[int] = []

    def add_one_edge(i: int) -> None:
        u, v, et, w = edge_pairs[i]
        eid = int(r.execute_command("G.EDGE.ADD", "kg:b", u, v, et, "WEIGHT", str(w), "VALID_FROM", str(T1)))
        edge_ids.append(eid)

    edge_add = measure_ops(add_one_edge, n_edge_bench, warmup=0)
    # Bulk-load remaining edges
    pipe = r.pipeline(transaction=False)
    for i in range(n_edge_bench, n_edges):
        u, v, et, w = edge_pairs[i]
        pipe.execute_command("G.EDGE.ADD", "kg:b", u, v, et, "WEIGHT", str(w), "VALID_FROM", str(T1))
        if i % 400 == 399:
            edge_ids.extend(int(x) for x in pipe.execute())
    rem_res = pipe.execute()
    if rem_res:
        edge_ids.extend(int(x) for x in rem_res)

    # 3. Preserve historical edges and change the current topology at T2.
    edge_supersede = measure_ops(
        lambda i: r.execute_command(
            "G.EDGE.SUPERSEDE", "kg:b", str(edge_ids[i]),
            edge_pairs[i][0], replacements[i], edge_pairs[i][2], "AT", str(T2),
        ),
        n_sup,
        warmup=0,
    )

    graph_mem_mb = round(int(r.execute_command("MEMORY", "USAGE", "kg:b")) / (1024 * 1024), 3)

    # Read back CURRENT outside the timed section. Do not accidentally benchmark
    # a pre-SUPERSEDE topology, a partial load, or a lossy Set projection.
    pipe = r.pipeline(transaction=False)
    for i in range(n_nodes):
        pipe.execute_command("G.NEIGHBORS", "kg:b", f"n{i}", "DIR", "OUT")
    current = []
    for i, rows in enumerate(pipe.execute()):
        targets = {_parse_kv(row)["node"] for row in rows}
        if len(targets) != len(rows) or len(rows) != n_edges // n_nodes:
            raise ValueError(f"Unexpected current out-degree or parallel edges for n{i}")
        current.append(targets)

    # Both implementations stay loaded, so the same queries can be checked
    # against each other before collecting any traversal timings.
    sha_sub = r.script_load(LUA_GRAPH_SUBGRAPH_D2)
    base_lua_mem = get_mem_mb(r)
    pipe = r.pipeline(transaction=False)
    for i, targets in enumerate(current):
        pipe.sadd(f"ng:adj:n{i}", *sorted(targets))
    pipe.execute()
    for i in range(n_nodes):
        pipe.smembers(f"ng:adj:n{i}")
    for i, targets in enumerate(pipe.execute()):
        if targets != current[i]:
            raise ValueError(f"Graph and Lua have different neighbors for n{i}")
    lua_graph_mem_mb = round(get_mem_mb(r)["used_mb"] - base_lua_mem["used_mb"], 3)

    # With 3 seeds, fanout 5 and depth 2, a traversal visits at most 93 nodes
    # and 90 edges. Avoid order-dependent truncation of unordered Lua sets.
    seeds = [(f"n{i}", f"n{(i + 7) % n_nodes}", f"n{(i + 19) % n_nodes}") for i in range(n_ops)]
    bound = 100

    def subgraph(i: int, *options: str):
        return r.execute_command(
            "G.SUBGRAPH", "kg:b", "SEEDS", 3, *seeds[i], "DEPTH", 2, "DIR", "OUT",
            "MAX_NODES", bound, "MAX_EDGES", bound, *options,
        )

    def lua_subgraph(i: int):
        return r.evalsha(sha_sub, 0, "ng:adj:", bound, bound, *seeds[i])

    for i in range(n_ops):
        nodes, edges = lua_subgraph(i)
        expected = sorted(nodes), sorted(tuple(edge) for edge in edges)
        compact = _parse_kv(subgraph(i, "COMPACT"))
        full = _parse_kv(subgraph(i))
        pairs = sorted((src, dst) for src, dst, _ in compact["edges"])
        expanded = sorted((edge["src"], edge["dst"]) for edge in map(_parse_kv, full["edges"]))
        if compact["truncated"] or full["truncated"]:
            raise ValueError(f"Unexpected subgraph truncation for {seeds[i]}")
        if (sorted(compact["nodes"]), pairs) != expected or (sorted(full["nodes"]), expanded) != expected:
            raise ValueError(f"Graph and Lua have different two-hop results for {seeds[i]}")

    # 4. Query benchmarks: G.NEIGHBORS, G.SUBGRAPH, G.SHORTESTPATH, G.PPR
    nbr_cur = measure_ops(
        lambda i: r.execute_command("G.NEIGHBORS", "kg:b", f"n{i % n_nodes}", "DIR", "OUT"),
        n_ops,
        warmup=30,
    )
    nbr_hist = measure_ops(
        lambda i: r.execute_command("G.NEIGHBORS", "kg:b", f"n{i % n_nodes}", "DIR", "OUT", "AT", str(T1_MID)),
        n_ops,
        warmup=30,
    )
    sub_d2 = measure_ops(subgraph, n_ops, warmup=30)
    sub_d2_compact = measure_ops(lambda i: subgraph(i, "COMPACT"), n_ops, warmup=30)
    lua_sub_d2 = measure_ops(lua_subgraph, n_ops, warmup=30)
    sp_bfs = measure_ops(
        lambda i: r.execute_command(
            "G.SHORTESTPATH", "kg:b", f"n{i % n_nodes}", f"n{(i * 31 + 5) % n_nodes}", "DIR", "OUT", "MAX_DEPTH", "4",
        ),
        n_ops,
        warmup=30,
    )
    sp_weighted = measure_ops(
        lambda i: r.execute_command(
            "G.SHORTESTPATH", "kg:b", f"n{i % n_nodes}", f"n{(i * 31 + 5) % n_nodes}",
            "DIR", "OUT", "MAX_DEPTH", "4", "WEIGHTED",
        ),
        n_ops,
        warmup=30,
    )
    ppr_unit = measure_ops(
        lambda i: r.execute_command(
            "G.PPR", "kg:b", "SEEDS", "3",
            f"n{i % n_nodes}", f"n{(i + 7) % n_nodes}", f"n{(i + 19) % n_nodes}",
            "DIR", "OUT", "ITER", "20", "TOPK", "10", "EXCLUDE_SEEDS",
        ),
        min(n_ops, 500),
        warmup=20,
    )
    ppr_weighted = measure_ops(
        lambda i: r.execute_command(
            "G.PPR", "kg:b", "WEIGHTED_SEEDS", "SEEDS", "3",
            f"n{i % n_nodes}", "0.6", f"n{(i + 7) % n_nodes}", "0.3", f"n{(i + 19) % n_nodes}", "0.1",
            "DIR", "OUT", "ITER", "20", "TOPK", "10", "EXCLUDE_SEEDS",
        ),
        min(n_ops, 500),
        warmup=20,
    )

    return {
        "n_nodes": n_nodes,
        "n_edges": n_edges,
        "superseded_edges": n_sup,
        "verified_adjacency_sets": len(current),
        "verified_traversals": n_ops,
        "subgraph_bound": bound,
        "node_set": node_set,
        "edge_add": edge_add,
        "edge_supersede": edge_supersede,
        "neighbors_current": nbr_cur,
        "neighbors_at_ts": nbr_hist,
        "subgraph_d2": {"gemini": sub_d2, "gemini_compact": sub_d2_compact, "lua": lua_sub_d2},
        "shortestpath_bfs": sp_bfs,
        "shortestpath_weighted": sp_weighted,
        "ppr_unit": ppr_unit,
        "ppr_weighted": ppr_weighted,
        "memory": {
            "gemini_graph_mb": graph_mem_mb,
            "lua_sets_mb": lua_graph_mem_mb,
        },
    }
