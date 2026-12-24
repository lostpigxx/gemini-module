# gemini-queue 设计文档

## 1. 概述

`gemini-queue`（`gemini_queue.so`，模块名 `GeminiQueue`，RDB 类型 `GmQueue--`）是面向 **Valkey 9.1+（9.1.1+）** 的 Clean-room C++20 原生延迟 / 优先级 / DAG 任务队列模块，以单 Key 紧凑状态机替代多 Key + 重型 Lua 脚本队列栈。

## 2. 源码结构与跨平台隔离

| 文件 | 职责 | 是否包含 `valkeymodule.h` |
| :--- | :--- | :---: |
| `include/gemini_alloc.h` | `ValkeyModule_Alloc` / `std::malloc` 测试桩（`GEMINI_TESTING`）、`RmAllocator<T>` 与透明 `RmStringMap` | 仅非测试构建 |
| `q_types.h` | `JobState`、`BackoffType`、`OnDepFail`、`EnqueueOpts`、`JobSnapshot`、`TickResult`、`QErr` | 否 |
| `q_engine.h/.cc` | `QueueEngine` 状态机、槽位池、五大自动压缩堆索引、DAG 依赖推进与失败级联、去重表 | 否 |
| `q_codec.h/.cc` | `GMQU` v2 规范二进制编解码（兼容读取 v1）、64 KB 分块与表示无关 Canonical 128-bit Digest | 否 |
| `q_type.h/.cc` | `GmQueue--` RDB / AOF / `mem_usage2` / `copy2` / `free_effort2` / `defrag` / `digest` 回调 | 是 |
| `q_schedule.h` | 按到期时间和终态数索引队列，有界选择待推进的键 | 否 |
| `q_timer.h/.cc` | 全局活跃队列注册表（支持 `FlushDB`/`SwapDB`/`RdbLoad`）与主节点周期性推进定时器 | 是 |
| `q_commands.h/.cc` | 15 条 `Q.*` 命令、`BlockClientOnKeys` 零轮询阻塞消费、确定性 `NOW` 复制、`KeySpecs` | 是 |
| `gemini_queue_module.cc` | `ValkeyModule_OnLoad` 单入口（官方 `valkeymodule.h`）、`CONFIG` 与 `INFO GeminiQueue` | 是 |

## 3. 核心设计要点

### 3.1 槽位、堆和死信

`RmVector<JobSlot>` 与 `free_slots_` 支持槽位复用。队列通过 `(slot_id, gen)` 识别过期引用，通过透明哈希 `RmStringMap` 查找任务。五个自动压缩的堆分别维护就绪优先级、延迟、租约、终态和去重期限。死信按槽位下标组成双向链表，按 ID 重放或清理队首都能直接摘除节点。按 `COUNT` 重放时，遇到冲突保留其顺序，后续扫描只访问仍在队列中的死信。

### 3.2 DAG 与重放

- 新依赖只能指向已存在的任务。原始 `deps` 保留输入顺序，未满足的父 ID 用哈希集合维护。删除一条依赖平均为 O(1)。父任务完成时按创建顺序处理子任务，若有 k 个子任务，排序最多需要 O(k log k)，还需计入各次入堆开销。
- 父任务进入 `DEAD` 或 `CANCELLED` 后，显式栈迭代处理 `FAIL` 或 `IGNORE`。一次级联原子提交。即使超出本轮剩余的 `LIMIT`，也会处理完整棵依赖子树，随后按实际工作量扣除预算。
- 尚未执行即因依赖失败的死信，重放时先核验所有父 ID 和创建次序。仍在执行链中的父任务重新挂接，已完成的父任务视为满足。缺失、同名复用或仍失败的必要父任务会阻止重放。即使父任务曾完成但已被清理，也需要显式 `FORCE` 才能跳过。新挂接使用新一代槽位引用，防止旧反向边再次生效。
- 已经执行过的死信无需重新检查历史依赖，包括 `IGNORE` 放行的失败父任务。两种重放模式均检查去重记录的当前归属。

### 3.3 领取与定时推进

- 首次成功领取时主节点为租约序列生成 52 位随机起点，通过 `LEASE_SEED` 确定性传播。阻塞领取也使用该路径。到期时间以操作时间戳为准，到期后即使尚未回收也会拒绝确认、拒绝和续租操作。工作端应传回领取时的租约 ID，正常使用服务端时钟。
- `Q.DEQUEUE ... BLOCK <ms>` 使用 `RedisModule_BlockClientOnKeys`。就绪时通过 `RedisModule_SignalKeyAsReady` 唤醒消费者，竞争失败的回调继续等待。每次领取最多内联推进 256 份工作，优先级只对已进入 `READY` 的任务生效。
- 仅主节点调用 `Q.TICK` 并将时间、预算、终态上限复制到副本和 AOF。定时器每轮按到期顺序选取至多 `tick-batch-limit` 个键，处理后把仍有积压的键移到同批末尾。终态数索引使下调上限后无需在配置回调中遍历全部键，无 TTL 的空闲队列也能分轮收敛。
- 模块关闭隐式写通知，仅在逻辑状态实际变化时通知 `WATCH`。节点本地去重命中统计不进入持久化摘要，也不触发写通知。

## 4. 微基准

运行 Release 构建的 `q_bench`，可测量完整生命周期、50,000 条任务的优先级写入与批量领取，以及 5,000 个一对十工作流。程序直接调用引擎，结果不含 Redis 命令处理和网络开销。内存值为引擎对自身数据结构的估算。

大规模 DAG 基准分别取 N 为 4,000、8,000 和 16,000，比较 N 个独立父任务、N 个父任务汇合到一个子任务、一个父任务扇出到 N 个子任务三种情形。父任务均设置 `KEEP_COMPLETED 0`。每种情形测量三次，仅统计全部 `ACK` 的耗时，输出中位数和折算到每条边的时间，并检查最终所有子任务都已就绪。
