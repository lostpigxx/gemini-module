# gemini-crdt 后续事项

本文记录首版尚未实现或尚未验证的事项。每一项给出现状、需要完成的工作和验收方法。设计依据见 [crdt-design.md](crdt-design.md)，已知限制见该文 15 节。

| 编号 | 事项 | 类别 | 状态 |
|---|---|---|---|
| 1 | 同步器的 Kafka 与 NATS 传输 | 功能 | 待实现 |
| 2 | Valkey 9 在线槽迁移 | 功能 | 待实现 |
| 3 | 写入者回收 | 语义改动，需先设计 | 待设计 |
| 4 | 信任边界加固 | 安全 | 已完成 |
| 5 | 尚未验证的部分 | 验证 | 进行中 |

## 1. 同步器的 Kafka 与 NATS 传输

**现状。** 示例同步器 `examples/crdt_syncer/crdt_syncer.py` 实现了直连（`DirectTransport`）与 HTTP（`HttpTransport`）两种传输。消息队列只有接口 `BroadcastTransport`，其 `send()` 抛出 `NotImplementedError`；接口注释给出了两种主题布局：所有站点共用一个主题发布事件增量，或按站点分主题并以确认主题回传上下文。

**需要完成的工作。**

- 选定主题布局并实现 Kafka 与 NATS 的发送端和接收端。接收端对每条消息执行 `CRDT.MERGE`；遇到 `CRDTSTALE` 时不重试该消息，由周期性的带上下文推送补齐缺口；遇到 `CRDTKEY` 时跳过并计数，与现有传输一致。
- 客户端库作为可选依赖，未安装时直连与 HTTP 传输照常可用。
- 在同步器 README 中写明消息格式、主题命名与运行参数。

**验收方法。**

- 以 Kafka 和 NATS 分别运行三站点的长时间运行测试（与 `ci/crdt_soak_test.py` 相同的写入负载、重启与故障切换），结束后各站点每个键的 `CRDT.INFO` 摘要一致，计数器键的值与写入总和相等。
- 在测试中注入消息重复、乱序、丢失与代理重启，结论不变。
- 未安装客户端库时，现有同步器测试全部通过。

## 2. Valkey 9 在线槽迁移

**现状。** 首版不支持 `CLUSTER MIGRATESLOTS`。模块没有声明支持在线槽迁移，Valkey 9.0.x / 9.1.x 在发送任何数据之前以 `ERR The module GeminiCRDT does not support atomic slot migrations...` 拒绝迁移。Valkey 检查的是已加载的全部模块，因此加载本模块后，该节点的所有槽（包括没有 CRDT 键的槽）都不能在线迁移；基于 `MIGRATE` 的槽迁移不受影响。按 Valkey 源码（`src/cluster_migrateslots.c`），迁移快照由 AOF 重写回调生成命令流，本模块的 AOF 重写输出为 `CRDT.LOADCHUNK`，而该命令只在加载 AOF 期间接受（设计 7.2 节）。

**需要完成的工作。**

- 对照 Valkey 源码确认目标节点接收迁移快照时的执行上下文（上下文标志、服务端事件），据此设计 `CRDT.LOADCHUNK` 在槽导入期间的接受条件。普通客户端调用 `CRDT.LOADCHUNK` 仍须拒绝，不能为此放宽加载限制。
- 保证经迁移创建的对象不带有效的本地写入者，目标节点上的第一次本地写入生成新写入者（设计 3.1 节）。
- 处理迁移中途取消或失败：目标节点上不残留分块未完整的键，源节点数据不变。
- 确认目标节点的从节点与 AOF 得到与目标主节点一致的状态。
- 上述各点满足后再在模块选项中声明支持在线槽迁移。

**验收方法。**

- `ci/crdt_atomic_slot_migration_test.py` 走到服务端接受迁移的分支并输出 `RESULT: SUPPORTED`：迁移后目标端每个键的读取结果与 `DEBUG DIGEST-VALUE` 等于源端，键名绑定检查为 ok，写入者数不变；目标端的下一次写入使该键写入者数加一，`INFO GeminiCRDT` 的 `writers_created` 加一。
- 测试集包含需要拆成多个 `CRDT.LOADCHUNK` 的大集合，以及迁移中途取消的场景。
- 在 Valkey 9.0.x 与 9.1.x 上通过；普通客户端执行 `CRDT.LOADCHUNK` 仍返回 `ERR CRDT.LOADCHUNK is only accepted while loading`。

## 3. 写入者回收

**现状。** 写入者只增不减。每次重启、故障切换、`RESTORE` 或 `MIGRATE` 加载，或本地删除后重建，之后的第一次写入都会为该键增加一个写入者，占用一个写入者表项和一个上下文区间，计数器再多一个槽。单个对象的写入者上限为 65536：达到上限后，需要新写入者的本地写入返回 `ERR CRDT writer limit reached for this key`，带来新写入者的合并被拒绝，状态保持可加载。两个各自未超限、并集超限的站点无法收敛。周期性删除重建或依靠过期后重建的用法因此不支持（设计 15 节第 3 条）。

**需要完成的工作。** 这是语义改动，需先完成设计，再实现。设计需要回答：

- 一个写入者在什么条件下可以回收。至少要求它的全部事件在所有成员站点上因果稳定，且不再出现在任何站点尚未合并的增量中。
- 回收后它在点存储、计数槽与偏移、墓碑、上下文和 `peers` 中的信息如何折叠，计数器的值如何保持不变。
- 各站点如何对回收达成一致，回收前后的增量如何合并，未完成回收的站点如何与已完成的站点同步。
- 编码版本、旧版本 RDB 与 AOF 的加载，以及新旧版本站点混合运行时的行为。

**验收方法。**

- 设计文档补充上述规则，并给出合并在回收前后仍满足交换律、结合律与幂等律的论证。
- 属性测试加入长时间的重启、故障切换与删除重建循环：写入者数保持有界，各站点读取结果与摘要收敛，计数器值与写入总和相等。
- 旧版本写出的 RDB 与 AOF 可被新版本加载；新旧版本站点混合运行的测试收敛，或在设计中明确规定不允许混合运行并由模块拒绝。

## 4. 信任边界加固（已完成）

**已落地改动。**

1. **拒绝冒用活跃本地写入者的外部增量。** `CrdtObject::MergeExternal`（`CRDT.MERGE` 入口）在合并前校验增量范围是否试图为当前主节点时期内活跃的本地写入者 `own` 引入未知时间戳；若是，拒绝合并且不修改状态与时钟，计入 `INFO GeminiCRDT` 的 `invalid_delta_rejections`。
2. **校验墓碑移除集来源。** 解码器对 `FULL` 增量要求移除集与回收下界均满足 `CheckStateRules`（移除集全部属于增量范围），对带非空 `base` 的增量要求移除集全部被 `base ∪ range` 覆盖；`CrdtState::Merge` 在修改状态前校验每条墓碑的移除集均被增量范围或接收方当前上下文覆盖，否则拒绝整个增量并保持状态不变。
3. **满 1024 站点时的增量提取。** `CrdtState::ExtractDelta` 在对象已满 `kMaxSites`（1024）且本站点不在站点表中时，省略 `origin` 与本站点的 `peers` 项并照常返回可合并的增量。

另外新增了 `GeminiCRDT.max-tombstones`（默认 `10000`，`0` 为不限）墓碑水位保护：当分区或慢站点导致单键墓碑数超过上限时，主节点自动将最旧一半墓碑折入 `gc_floor` 并以 `CRDT.GC key FLOOR` 确定性复制到从节点，计入 `tombstone_cap_compactions`，防止单键 OOM 与分区恢复时的巨型增量风暴（落后站点按 4.4 节自动回退到全量增量收敛）。

**验收结果。** 已由单元测试（`RejectsForgedDeltaImpersonatingActiveLocalWriter`、`RejectsDeltaWithUnseenTombstoneRemoveSet`、`SiteLimitRejectsMerge`、`CompactTombstonesCapsGrowthAndConvergesViaFullDelta`、`RejectsSemanticViolations`）、属性测试、模糊测试及 Tcl 单机/主从测试覆盖通过。仍建议通过 ACL 将同步命令仅授予同步器用户。

## 5. 尚未验证的部分

**现状。** 以下部分在首版开发中没有运行或没有完整运行：

| 部分 | 现状 |
|---|---|
| GitHub Actions | `ci.yml` 与 `release.yml` 中 gemini-crdt 的构建、测试与打包没有在 Actions 上运行过。完整的 `ci/cross_engine_migrate_test.py` 依赖 `gemini-module:redis7` 镜像，只运行过其中的 CRDT 部分 |
| `ci/config_tls_test.py` 的 TLS 部分 | 只运行了 CONFIG REWRITE 部分（Valkey 9.0.5 / 9.1.0），TLS 部分与 Redis 7.2.11 上的运行未做 |
| 真实 redis-py | `ci/sdk_compat_test.py` 的 CRDT 部分以模拟 redis-py 5.x 回复转换的替身运行过（RESP2 与 RESP3），未用真实 redis-py 运行 |
| 性能基准 | `crdt_bench` 可以构建，但没有在受控环境中测量，文档中没有性能数字 |

**需要完成的工作。**

- 在 GitHub Actions 上运行完整 CI，修复只在 CI 环境中出现的问题。
- 在具备 TLS 证书的环境中运行 `config_tls_test.py` 的全部内容，覆盖 Redis 7.2.11 与 Valkey 9.x。
- 安装 redis-py 5.x 后运行 `sdk_compat_test.py`。
- 在独占的机器上运行 `ci/run_benchmarks.sh crdt`，记录本地写入、`CRDT.DELTA`、`CRDT.MERGE` 与墓碑回收在不同对象规模下的耗时。

**验收方法。**

- Actions 上 Redis 7 与 Valkey 9 两个目标的 CI 任务通过，发布任务生成的压缩包包含 `gemini_crdt.so`。
- `config_tls_test.py` 与 `sdk_compat_test.py` 在 Redis 7.2.11、Valkey 9.0.x、Valkey 9.1.x 上通过。
- 基准结果连同机器、编译选项与数据规模写入模块 README。
