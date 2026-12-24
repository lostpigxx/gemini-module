# gemini-ratelimit 设计文档

## 1. 概述

`gemini-ratelimit`（`gemini_ratelimit.so`，模块名 `GeminiRateLimit`，RDB 类型 `GmRLimit-`）是面向 **Valkey 9.1+（9.1.1+）** 的 Clean-room C++20 复合限流与配额引擎模块，聚焦 AI Gateway 多维原子限流（RPM + TPM + 并发槽位）与 LLM 两阶段结算场景。

## 2. 源码结构与跨平台隔离

| 文件 | 职责 | 是否包含 `valkeymodule.h` |
| :--- | :--- | :--- |
| `include/gemini_alloc.h` | `ValkeyModule_Alloc` / `std::malloc` 测试桩及 `RmAllocator<T>`（`GEMINI_TESTING`） | 仅非测试构建 |
| `rl_types.h` | `RuleType`、`RuleConfig`、`RuleState`、`LeaseRecord`、`AcquireResult`、`RlErr` | 否 |
| `rl_engine.h/.cc` | `QuotaLimiter` 核心引擎：GCRA / TokenBucket / SlidingWindow / Concurrency、两阶段原子扣减与结算、租约堆压缩 | 否 |
| `rl_codec.h/.cc` | `GMRL` v1 紧凑二进制编解码、64 KB 分块与表示无关 Canonical 128-bit Digest | 否 |
| `rl_type.h/.cc` | `GmRLimit-` RDB / AOF / `mem_usage2` / `copy2` / `free_effort2` / `defrag` / `digest` 回调 | 是 |
| `rl_commands.h/.cc` | 12 条 `RL.*` 命令、确定性 `NOW` 复制、`KeySpecs`，`RL.LOADCHUNK` 单独声明 `admin`，其余命令使用服务器按标志分配的分类 | 是 |
| `gemini_ratelimit_module.cc` | `ValkeyModule_OnLoad` 单入口（官方 `valkeymodule.h`）、`CONFIG` 与 `INFO GeminiRateLimit` | 是 |

## 3. 核心设计要点

1. **整数高精度算法（零浮点漂移）**：
   - `GCRA` 用 `tat_us` 和 `tat_credit` 记录理论到达时间，按 `LIMIT` 缩放后用 `__int128` 运算，保留不足一微秒的余量。
   - `TOKEN_BUCKET` 以 `kTokenScale = 1,000,000` 缩放整数。每次推进将上次的除法余数加入分子，余额、重试时间和回满时间都使用同一份余数，回满后清零。v1 中令牌桶未使用的 `tat_us` 字段保存该余数，旧数据读为 0。
   - 两种算法额外保存改期产生的最简分数 `f = n/d`。GCRA 的精确理论到达时间（微秒）为 `tat_us - (tat_credit + f) / LIMIT`，令牌桶的精确缩放余额为 `tokens_scaled + (refill_remainder + f) / PERIOD`。定周期下的扣款与时间推进只改变整数刻度，`0 ≤ f < 1` 不改变整数准入判断和向上取整的等待时间。计算整单位退款上限时须扣除这部分余量。恢复完毕或被新容量、债务上下限截断时清零。
   - 改期时将旧刻度下的 `(a + n/d) × 新周期 / 旧周期` 拆为整数与余数计算，每一步最多相加两个 64 位非负有符号整数的乘积。约分后若分母大于 `INT64_MAX`，拒绝本次变更，原规则和租约保持不变。
   - `SLIDING_WINDOW` 采用 O(1) 空间双桶加权滑动窗口计数器，避免逐请求日志内存膨胀。
   - `CONCURRENCY` 与 `LeaseRecord` 联动，支持 `TTL` 自动过期回收、续期（`RL.RENEW`）与提前释放（`RL.RELEASE`）。
2. **两阶段原子性 & 有界堆内存**：
   - `RL.ACQUIRE` 先在只读快照上校验所有请求规则，全部通过后才统一提交状态变更与租约；任一拒绝零写入、不触发 `Replicate`。
   - 租约最小堆在 `leases_` 清空时立即重置，且在堆尺寸超过 `max(64, leases_.size() * 4)` 时自动重建压缩，消除高频 `ACQUIRE+SETTLE` 场景下的僵尸堆项堆积。
   - 生产构建通过 `RmAllocator` 为规则、租约哈希表、字符串、到期堆、按截止时间排序的索引和分块暂存区分配内存。单元测试使用 `malloc` 桩。部分命令解析及编码临时缓冲仍使用标准分配器。
   - 并发规则按截止时间合并槽位数。查询先扣除已过期的组，再按截止时间累加能释放的槽位，直到足以满足新申请。下调并发上限后，原有超额占用也计入所需槽位数。最坏情况下要遍历全部到期组。
   - 拒绝复合申请时保留每条规则的重试时间，余额与重置时间按同刻的实际状态返回。仅在提交真实变更后调用 `RedisModule_SignalModifiedKey`，单独淘汰过期租约也属于变更。
   - `RL.RULE.SET` 和 `RL.THROTTLE` 在副本状态上试算配置变更。令牌桶先按旧速率补充，GCRA 将剩余成本折算为新速率下的理论到达时间，超出可表示范围则拒绝。存在未结正成本预留时禁止变更速率或周期，滑窗改期还要求旧计数已经清零。
   - 单规则重置、删除、改型会扫描租约，删除关联明细并注销已无明细的租约。结算只接受仍在租约中的规则，允许预留 0 后补扣。客户端应为每次请求生成新 ID，避免迟到的重试影响下一笔业务。
3. **确定性 `PSYNC` 复制与持久化**：
   - 主节点在未显式传入 `NOW <ms>` 时采样 `RedisModule_Milliseconds()`，执行后经 `RedisModule_Replicate` 显式携带 `NOW <resolved_ms>` 广播到副本和 AOF。
   - RDB 保存 `GMRL` v1 流，AOF 重写预先计算长度并逐块发出 64 KiB 的 `RL.LOADCHUNK`。回放逐条解码规则和租约，仅保留当前块及一条跨块记录的编码数据，全部校验通过后才安装新值。已解码状态和排序用的指针数组随键大小增长。GCRA 和令牌桶将改期余量的分子与分母存入 v1 未使用的前后窗口计数字段，旧值 `0/0` 表示无余量。`DEBUG DIGEST` 包含令牌余数和改期余量，按规则名与租约 ID 规范序计算 128 位摘要。
   - 回放的块数上限由 v1 编码字段长度、每键 256 条规则和 1,000,000 条租约推导。交互导入仍受每键 4,096 块、全局 16 个暂存键和 64 MiB 总预算限制，禁止覆盖其他类型的键。
   - 旧版无时间戳的规则更新按原算法回放。旧版向未预留规则补扣的结算只在加载及复制上下文兼容。升级前先用旧版本保存快照或完成重写，详见 [升级说明](README.md#upgrading-existing-data)。

## 4. 持久化观测

`INFO GeminiRateLimit` 中的 `rdb_loads` 按成功解码的键计数，`loadchunks_executed` 按接收的分块计数。
后台保存和重写在子进程中执行。请通过 `INFO persistence` 查看服务器级状态。
