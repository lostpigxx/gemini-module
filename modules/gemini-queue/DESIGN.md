# gemini-queue 设计文档

## 1. 概述

`gemini-queue`（`gemini_queue.so`，模块名 `GeminiQueue`，RDB 类型 `GmQueue--`）是面向 **Redis 7（7.2.11）** 与 **Valkey 9（9.0.x / 9.1.x）** 的 Clean-room C++20 原生延迟 / 优先级 / DAG 任务队列模块，以单 Key 紧凑状态机替代多 Key + 重型 Lua 脚本队列栈。

## 2. 源码结构与跨平台隔离

| 文件 | 职责 | 是否包含 `redismodule.h` |
| :--- | :--- | :---: |
| `rm_alloc.h` | `RedisModule_Alloc` / `std::malloc` 测试桩、`RmAllocator<T>` 与透明 `RmStringMap` | 仅非测试构建 |
| `q_types.h` | `JobState`、`BackoffType`、`OnDepFail`、`EnqueueOpts`、`JobSnapshot`、`TickResult`、`QErr` | 否 |
| `q_engine.h/.cc` | `QueueEngine` 状态机、槽位池、五大自动压缩堆索引、DAG 依赖推进与失败级联、去重表 | 否 |
| `q_codec.h/.cc` | `GMQU` v1 规范二进制编解码、64 KB 分块与表示无关 Canonical 128-bit Digest | 否 |
| `q_type.h/.cc` | `GmQueue--` RDB / AOF / `mem_usage2` / `copy2` / `free_effort2` / `defrag` / `digest` 回调 | 是 |
| `q_timer.h/.cc` | 全局活跃队列注册表（支持 `FlushDB`/`SwapDB`/`RdbLoad`）与主节点周期性推进定时器 | 是 |
| `q_commands.h/.cc` | 15 条 `Q.*` 命令、`BlockClientOnKeys` 零轮询阻塞消费、确定性 `NOW` 复制、`KeySpecs` | 是 |
| `redis_queue_module.cc` | `RedisModule_OnLoad` + `ValkeyModule_OnLoad` 双入口、`CONFIG` 与 `INFO GeminiQueue` | 是 |

## 3. 核心设计要点

1. **单 Key 稠密槽位表与五大有界自动压缩堆**：
   - 使用 `RmVector<JobSlot>` + `free_slots_` 与代数校验 `(slot_id, gen)`，配合透明哈希 `RmStringMap` 实现零分配查找。
   - 原生维护 `ready_heap_`（优先级大顶堆 + `ready_seq` FIFO）、`delay_heap_`、`lease_heap_`、`terminal_heap_` 与 `dedup_heap_`；堆尺寸超过 `max(64, live * 4)` 时自动重建压缩，空载内存仅 **812 bytes/key**。
2. **天然无环 DAG 与迭代式失败级联**：
   - 依赖仅允许指向入队时已存在的任务，按拓扑顺序创建天然无环；父任务 `ACK` 时 O(1) 递减子任务 `pending_deps` 并就绪；父任务进入 `DEAD`/`CANCELLED` 时通过显式栈迭代级联（支持 `ON_DEP_FAIL FAIL | IGNORE`），杜绝深链递归栈溢出。
   - 预算与单组原子性说明：在 `Q.TICK` / 后台定时器触发的末次租约过期级联中，单个父任务及其依赖子树的级联按**单组原子**执行（保证图状态一致性、不产生半级联中间态）；若单个大扇出依赖组的迁移数超过当前剩余 `LIMIT`，该组仍会完整提交，随后立即终止本轮循环并将全部实际迁移数计入后台定时器整轮预算，评估大规模扇出 DAG 时应结合扇出度规划主线程单步开销。
3. **零轮询阻塞消费与主节点确定性定时推进**：
   - `Q.DEQUEUE ... BLOCK <ms>` 基于 `RedisModule_BlockClientOnKeys`，`Q.ENQUEUE` / `Q.ACK` / `Q.NACK` / `Q.RESUME` / `Q.DLQ.REPLAY` / `Q.TICK` 在任务进入 `READY` 时调用 `RedisModule_SignalKeyAsReady` 精准唤醒；竞争失败的阻塞回调返回 `REDISMODULE_ERR` 继续等待，无忙等、无丢单。
   - 仅主节点运行周期定时器，通过 `RedisModule_Call(ctx, "Q.TICK", "sclcl!", ...)` 走标准命令链路以确定性 `NOW` 复制到从库与 AOF，保证主从 `PSYNC` 全库 `DEBUG DIGEST` 字节级一致。

## 4. 微基准表现（Apple M5 Pro arm64, Release）

- **完整生命周期（`ENQUEUE + DEQUEUE + ACK`）**：**4.68 M cycles/sec**（~213.5 ns/cycle），空载内存 **812 bytes/key**
- **50k 优先级批量写入 / 32-Batch 出队**：**4.95 M ops/sec**（652.1 B/job）/ **7.41 M ops/sec**
- **DAG 1→10 扇出编排（5k workflows / 55k jobs）**：**349.1 k workflows/sec**（**3.84 M jobs/sec**）
