# Future Module Roadmap

本文档记录 `gemini-module` 规划的三个新原生模块方向（目前均已落地完成，保留作为立项背景与协同关系参考），均遵循项目统一规范：

- **技术栈**：C++20、Clean-room 实现、`-fno-exceptions`、单入口 `ValkeyModule_OnLoad`（官方 `valkeymodule.h`）
- **目标版本**：Valkey 9.1+（`9.1.1+`）
- **工程标准**：紧凑二进制 RDB、分块 AOF 重写、确定性 `PSYNC` 复制、`DEBUG DIGEST`、`KeySpecs` / ACL、`CONFIG`、`INFO`、跨平台 GNU ld 隔离、GTest + Tcl + Sanitizer + Benchmark

---

## 1. `gemini-ratelimit` — AI Gateway 级限流与配额引擎（优先）

- **产物与命名**：`gemini_ratelimit.so` / 模块名 `GeminiRateLimit` / RDB 类型 `GmRLimit-` / 命令前缀 `RL.*`
- **状态**：已完成（`modules/gemini-ratelimit`）

### 背景与痛点
- 传统 `redis-cell` 仅覆盖单维度请求次数（GCRA），多年未维护且不支持 Valkey 9。
- 大模型网关（LLM Gateway）与多租户 Agent 平台需要**三维耦合 + 两阶段结算**：
  1. **RPM**（请求速率）
  2. **TPM / TPD**（Token / 成本预算：请求前按预估扣减，响应结束后按真实 `usage` 多退少补 / 补扣透支）
  3. **Concurrency Slot**（并发槽位：长耗时推理/工具调用需带租约 TTL，客户端异常崩溃可自动回收）
- 用多个 Key + Lua 脚本拼接不仅存在高脚本开销，在 Redis Cluster 下还会带来跨槽与原子回滚难题。

### 核心能力规划
- **单 Key 复合配额对象**：一个 Key 内紧凑维护多条限流/配额规则（GCRA、Token Bucket、Sliding Window Counter、Concurrency Lease Pool）。
- **单命令原子预扣（`RL.ACQUIRE`）**：一次调用原子校验并扣减多个维度（如 `RPM + TPM(预估) + 并发槽位`），任一维度超限则全部回滚，并返回瓶颈维度、剩余额度与精确 `retry_after_ms`。
- **两阶段结算（`RL.SETTLE` / `RL.RELEASE`）**：推理完成后释放并发租约，并按实际消耗对 Token 桶执行 Refund 或补扣（允许可控透支），支持 `lease_id` 幂等防重复结算。
- **动态策略与运维**：支持热更新配额规则、干跑试算（`RL.PEEK`）、重置（`RL.RESET`）、指标查询（`RL.INFO` / `INFO GeminiRateLimit`）。

### 关键工程点
- 主节点采样服务端毫秒时间并通过 `RedisModule_Replicate` 固化时间戳，确保主从 `PSYNC` 与 AOF 字节级确定性。
- 单租户对象百字节级紧凑布局，O(1) 速率计算 + 并发租约小顶堆过期清理。

---

## 2. `gemini-crdt` — 多活无冲突复制数据类型（CRDT）

- **产物与命名**：`gemini_crdt.so` / 模块名 `GeminiCRDT` / 命令前缀 `CRDT.*`
- **状态**：已完成并支持 Valkey 9.1 在线槽迁移（`CLUSTER MIGRATESLOTS`），并配套生产级 Rust 跨机房同步守护进程 [`tools/crdt-syncer`](tools/crdt-syncer/README.md)，见 [modules/gemini-crdt/README.md](modules/gemini-crdt/README.md)、[doc/gemini-crdt/crdt-design.md](doc/gemini-crdt/crdt-design.md) 与 [doc/gemini-crdt/crdt-writer-reclamation-rfc.md](doc/gemini-crdt/crdt-writer-reclamation-rfc.md)

### 背景与痛点
- 开源 Redis / Valkey 仅支持单主异步复制，跨地域多活（Active-Active）双写时容易出现计数丢失或集合覆盖。
- CRDT（Conflict-Free Replicated Data Types）是 Redis Enterprise CRDB 的核心商业卖点之一；将其以开源原生模块形态提供给 Valkey 9 社区具有极高辨识度与技术壁垒。

### 核心能力规划
- **核心 CRDT 数据结构**：
  - `PN-Counter`：多区域可增可减分布式计数器（点赞、库存、全局配额汇总）。
  - `OR-Set`（Observed-Remove Set）：解决并发 Add/Remove 语义冲突（购物车、在线成员、黑名单）。
  - `LWW-Register` / `MV-Register`：单值 LWW 与保留并发冲突分支的多值寄存器。
  - `OR-Map`：嵌套字段级无冲突 Map，不同机房修改同一实体不同字段互不覆盖。
- **Delta-State 同步协议**：
  - 提供 `CRDT.DELTA`（按版本向量提取增量）与 `CRDT.MERGE`（幂等/交换/结合合并）。
  - 无需修改 Valkey 内核复制协议，配套生产级 Rust 跨机房同步守护进程 `tools/crdt-syncer`（Direct RESP / HTTP/2+zstd / NATS & Kafka MQ / `redb` Checkpoint）及零依赖 Python 参考实现 `examples/crdt_syncer`。

### 关键工程点
- **Dotted Version Vector (DVV)** 与因果稳定点（Causal Stability）驱动的墓碑（Tombstone）GC，避免删除元数据无限膨胀。
- **Hybrid Logical Clock (HLC)** 对抗跨机房时钟漂移。
- 基于 Property-Based Testing / Fuzz 严格验证半格三律（交换律、结合律、幂等律）与随机分区收敛性。

---

## 3. `gemini-queue` — 原生延迟 / 优先级 / DAG 任务队列

- **产物与命名**：`gemini_queue.so` / 模块名 `GeminiQueue` / RDB 类型 `GmQueue--` / 命令前缀 `Q.*`
- **状态**：已完成（`modules/gemini-queue`）

### 背景与痛点
- Redis 原生 `Streams` 不支持延迟投递、优先级调度、DAG 任务依赖、指数退避重试与死信队列。
- BullMQ / Celery / Asynq 等客户端框架不得不在 Redis 中维护十几个辅助 Key 和大量 Lua 脚本，导致高主线程 CPU 消耗、高内存放大以及 Cluster 下的 `CROSSSLOT` 痛点。

### 核心能力规划
- **单 Key 原生状态机**：`PENDING -> DELAYED -> READY -> ACTIVE(带租约) -> COMPLETED / RETRYING / DEAD(DLQ)`。
- **原生 C++ 索引结构**：延迟小顶堆 / 时间轮、优先级堆、租约超时堆（Visibility Timeout 自动回收僵尸任务）与紧凑载荷表。
- **DAG 任务依赖** 通过 `Q.ENQUEUE ... DEPENDS_ON 2 jobA jobB` 声明。每条依赖平均以 O(1) 从未满足集合中删除，父任务全部完成后自动推进子任务。
- **阻塞消费与死信运维**：基于 `RM_BlockClient` 实现原生 `Q.DEQUEUE ... BLOCK <ms>` 零轮询消费；支持 `Q.NACK` 指数退避重试、幂等 `DEDUP_KEY` 与 `Q.DLQ.REPLAY`。

### 关键工程点
- 利用 `RM_CreateTimer` + 批量上限保护推进延迟与租约到期，防止单次 Tick 阻塞主线程。
- 所有定时状态迁移均通过确定性时间戳经 `RM_Replicate` 广播到从库与 AOF。
- RDB/AOF 完整保真活跃租约、延迟时间与 DAG 依赖图。

---

## 优先级与协同关系

| 优先级 | 模块 | 定位与协同 |
| :--- | :--- | :--- |
| **P0（已完成）** | `gemini-ratelimit` | 与 `gemini-search`（RAG 检索）+ `gemini-graph`（Agent 记忆图谱）组成 AI 基础设施三件套 |
| **P1（已完成）** | `gemini-queue` | 替代 BullMQ/Lua 重型脚本栈，覆盖通用异步队列与 Agent DAG 编排 |
| **P2（已完成）** | `gemini-crdt` | 攻克开源多活无冲突复制空白，配套生产级 Rust `tools/crdt-syncer`（`gemini-crdt-syncer`）与 Python 参考实现形成完整方案 |
