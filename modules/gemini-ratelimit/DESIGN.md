# gemini-ratelimit 设计文档

## 1. 概述

`gemini-ratelimit`（`gemini_ratelimit.so`，模块名 `GeminiRateLimit`，RDB 类型 `GmRLimit-`）是面向 **Redis 7（7.2.11）** 与 **Valkey 9（9.0.x / 9.1.x）** 的 Clean-room C++20 复合限流与配额引擎模块，聚焦 AI Gateway 多维原子限流（RPM + TPM + 并发槽位）与 LLM 两阶段结算场景。

## 2. 源码结构与跨平台隔离

| 文件 | 职责 | 是否包含 `redismodule.h` |
| :--- | :--- | :--- |
| `rm_alloc.h` | `RedisModule_Alloc` / `std::malloc` 测试桩及 `RmAllocator<T>` | 仅非测试构建 |
| `rl_types.h` | `RuleType`、`RuleConfig`、`RuleState`、`LeaseRecord`、`AcquireResult`、`RlErr` | 否 |
| `rl_engine.h/.cc` | `QuotaLimiter` 核心引擎：GCRA / TokenBucket / SlidingWindow / Concurrency、两阶段原子扣减与结算、租约堆压缩 | 否 |
| `rl_codec.h/.cc` | `GMRL` v1 紧凑二进制编解码、64 KB 分块与表示无关 Canonical 128-bit Digest | 否 |
| `rl_type.h/.cc` | `GmRLimit-` RDB / AOF / `mem_usage2` / `copy2` / `free_effort2` / `defrag` / `digest` 回调 | 是 |
| `rl_commands.h/.cc` | 12 条 `RL.*` 命令、确定性 `NOW` 复制、`KeySpecs` 与 ACL | 是 |
| `redis_ratelimit_module.cc` | `RedisModule_OnLoad` + `ValkeyModule_OnLoad` 双入口、`CONFIG` 与 `INFO GeminiRateLimit` | 是 |

## 3. 核心设计要点

1. **整数高精度算法（零浮点漂移）**：
   - `GCRA` 使用微秒级 `tat_us` 与 `__int128` 运算，状态仅 8 字节。
   - `TOKEN_BUCKET` 使用 `kTokenScale = 1,000,000` 缩放整数与按已折算时间推进 `last_refill_ms`，支持 `MAX_DEBT` 可控透支。
   - `SLIDING_WINDOW` 采用 O(1) 空间双桶加权滑动窗口计数器，避免逐请求日志内存膨胀。
   - `CONCURRENCY` 与 `LeaseRecord` 联动，支持 `TTL` 自动过期回收、续期（`RL.RENEW`）与提前释放（`RL.RELEASE`）。
2. **两阶段原子性 & 有界堆内存**：
   - `RL.ACQUIRE` 先在只读快照上校验所有请求规则，全部通过后才统一提交状态变更与租约；任一拒绝零写入、不触发 `Replicate`。
   - 租约最小堆在 `leases_` 清空时立即重置，且在堆尺寸超过 `max(64, leases_.size() * 4)` 时自动重建压缩，消除高频 `ACQUIRE+SETTLE` 场景下的僵尸堆项堆积（空载复合 Key 仅 ~762 B）。
3. **确定性 `PSYNC` 复制与持久化**：
   - 主节点在未显式传入 `NOW <ms>` 时采样 `RedisModule_Milliseconds()`，执行后经 `RedisModule_Replicate` 显式携带 `NOW <resolved_ms>` 广播到副本和 AOF。
   - RDB 保存紧凑 `GMRL` v1 流，AOF 重写按 64 KB 切分为 `RL.LOADCHUNK`，`DEBUG DIGEST` 按规则名与租约 ID 规范序计算 128-bit 摘要。

## 4. 微基准表现（Apple M5 Pro arm64, Release）

- **单维 `GCRA` (`RL.THROTTLE`)**：**22.0 M ops/sec**（~45.4 ns/op）
- **三维复合 `ACQUIRE + SETTLE`（RPM + TPM + Concurrency）**：**4.82 M pairs/sec**（~207.5 ns/pair），空载内存占用 **762 bytes/key**
