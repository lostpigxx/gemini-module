# gemini-crdt 后续事项

本文记录首版尚未实现或尚未验证的事项。每一项给出现状、需要完成的工作和验收方法。设计依据见 [crdt-design.md](crdt-design.md)，已知限制见该文 15 节。

| 编号 | 事项 | 类别 | 状态 |
|---|---|---|---|
| 1 | 同步器的 Kafka 与 NATS 传输 | 功能 | 待实现 |
| 2 | Valkey 9 在线槽迁移 | 功能 | 已完成 |
| 3 | 写入者回收（`GMCD` v2 两阶段代际折叠） | 语义改动 | 已完成 |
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

## 2. Valkey 9 在线槽迁移（已完成）

**已落地改动。**

- 通过 `ValkeyModule_OnLoad` 加载时声明 `VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION`（`1 << 5`），并订阅 `ValkeyModuleEvent_AtomicSlotMigration`（`19`），在槽导入中止或完成时按槽范围清理分块暂存区（Redis 7 入口 `RedisModule_OnLoad` 不启用该选项与事件）。
- `CRDT.LOADCHUNK` 仅在 AOF 加载（`REDISMODULE_CTX_FLAGS_LOADING`）、Valkey 9 槽导入客户端（`VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT`）或主从复制链路（`REDISMODULE_CTX_FLAGS_REPLICATED`）下接受；普通客户端调用仍返回 `ERR CRDT.LOADCHUNK is only accepted while loading`。在非加载态下通过 `RedisModule_ReplicateVerbatim` 传播到目标节点 AOF 与从节点。
- 经 `CRDT.LOADCHUNK` 解码创建的对象 `own` 为空，目标节点首次本地写入自动分配新写入者；槽导入流式增量阶段因携带 `REPLICATED` 标志不会在目标端独立触发 GC。

**验收结果。** `ci/crdt_atomic_slot_migration_test.py` 在 **Valkey 9.0.5** 与 **Valkey 9.1.1** 上均输出 `RESULT: SUPPORTED`，覆盖多块大集合迁移、目标主/从节点 `DEBUG DIGEST-VALUE` 一致、普通客户端 `CRDT.LOADCHUNK` 拒绝、新写入者分配及目标节点关闭 RDB 前导下的 AOF 重启回放。

## 3. 写入者回收（已完成，`GMCD` v2）

**已落地改动。** 完整协议详见 [crdt-writer-reclamation-rfc.md](crdt-writer-reclamation-rfc.md)，现已一步到位升级至 `GMCD` v2（`kCodecVersion = 2`，`kCrdtRdbEncVer = 2`）：

- **三元组写入者与代际水位**：`WriterId` 升级为 `(site, gen, wid)`，状态与增量新增单调递增的 `write_gen` 与 `folded_gen`（不变量：`folded_gen == 0 || write_gen >= folded_gen + 1`），`peers[site]` 同步携带 `write_gen`，`CONTEXT` 携带 `(write_gen, folded_gen)`。
- **两代分离的计数器折叠（`FoldedCounter`）**：采用 `Int128 value` + `active` + `reset_gen` + `rdot` 确定性折叠 `gen < folded_gen` 的所有计数器贡献；保留净值为 `0` 的可见 OR-Map 计数字段，彻底回收已删除的 OR-Map 计数字段（关闭原 D17 限制），并在跨代并发 `CRDT.CLEAR` 下保持半格三律（P1–P3）。
- **隐式无限上下文定理与死亡写入者回收**：对任意 `w.gen < folded_gen` 且 `w ∉ ctx` 的写入者，合并与 `base`/墓碑校验将其语义视为 `(0, kMaxTimestamp]` 且零存活条目，避免死亡写入者回弹或迟到增量复活僵尸数据；`ExtractDelta` 在请求方 `folded_gen` 落后或仍持有已回收写入者时自动回退至 `FULL` 增量。
- **`DEL` 后重建保护与持久化**：`CrdtProcessState` 将删除恢复元数据拆分为两张互斥锁保护的表——单站点键的 `single_site_wg_`（上限 4096 项 FIFO，仅保留 `write_gen`）与多站点未恢复键的 `pending_recovery_`（无数量上限、永不被无关删除淘汰，仅在对象重新同步并恢复 `folded_gen` 与全部原对端成员后清除），并通过 RDB `aux_save2`/`aux_load`（AUX v5，向下兼容预发布 v1–v4 并对 v1–v3 已淘汰快照保留独立的 `legacy_evicted_write_gen_` 迁移下界）持久化，在主节点、从节点及增量 AOF 回放路径保持一致；`INFO GeminiCRDT` 暴露 `pending_recovery_entries`、`pending_recovery_bytes`、`single_site_remembered_entries` 与 `legacy_evicted_write_gen` 便于容量估算；多站点键被本地 `DEL` 后在恢复折叠基线与成员关系前禁止普通折叠与跨旧代计数器重置，且拒绝迟到的预折叠增量（`CRDTSTALE`）。
- **命令、配置与指标**：新增 `CRDT.COMPACT key [FORCE | ADVANCE <gen> | FOLD <gen>]`（归入 `@crdt` 与 `@crdt-sync`；客户端 `ADVANCE`/`FOLD` 逐阶段校验 `GenerationStable`，仅复制/加载/槽导入路径无条件回放；`FORCE` 单次强制折叠一代但保留 `peers` 记录，永久退役成员机制列为后续增强）、`GeminiCRDT.writer-compact-threshold`（默认 `256`，范围 `0..65536`，`0` 禁用自动折叠），`CRDT.INFO` 增加 `write_gen` / `folded_gen`（`vv` 格式化为 `site/g<gen>/<hex>`），`INFO GeminiCRDT` 增加 `writers_reclaimed` / `writer_compactions`，`examples/crdt_syncer/crdt_syncer.py` 升级为 `GMCD` v2。

**验收结果。** 已通过 C++ 单元/编解码/属性/模糊/RDB 测试（ASan+UBSan 84/84，含 `V2WriterReclamationAcrossAllTypesAndMapDeletedCounter`、`V2ConcurrentCounterClearAcrossFoldedAndUnfoldedReplicas`、`V2StaleDeltaCannotResurrectReclaimedWriters`、`WriterReclamationKeepsWritersBoundedUnderRestarts` 及含随机 `SafeCompact` 的 P1–P10 属性测试）、Tcl 单机/主从/三站点测试、集群测试及多站点长稳测试。

## 4. 信任边界加固（已完成）

**已落地改动。**

1. **拒绝冒用活跃本地写入者的外部增量。** `CrdtObject::MergeExternal`（`CRDT.MERGE` 入口）在合并前校验增量范围是否试图为当前主节点时期内活跃的本地写入者 `own` 引入未知时间戳；若是，拒绝合并且不修改状态与时钟，计入 `INFO GeminiCRDT` 的 `invalid_delta_rejections`。
2. **校验墓碑移除集来源。** 解码器对 `FULL` 增量要求移除集与回收下界均满足 `CheckStateRules`（移除集全部属于增量范围），对带非空 `base` 的增量要求移除集全部被 `base ∪ range` 覆盖；`CrdtState::Merge` 在修改状态前校验每条墓碑的移除集均被增量范围或接收方当前上下文覆盖，否则拒绝整个增量并保持状态不变。
3. **满 1024 站点时的增量提取。** `CrdtState::ExtractDelta` 在对象已满 `kMaxSites`（1024）且本站点不在站点表中时，省略 `origin` 与本站点的 `peers` 项并照常返回可合并的增量。

另外新增了 `GeminiCRDT.max-tombstones`（默认 `10000`，`0` 为不限）墓碑水位保护：当分区或慢站点导致单键墓碑数超过上限时，主节点自动将最旧一半墓碑折入 `gc_floor` 并以 `CRDT.GC key FLOOR` 确定性复制到从节点，计入 `tombstone_cap_compactions`，防止单键 OOM 与分区恢复时的巨型增量风暴（落后站点按 4.4 节自动回退到全量增量收敛）。

**验收结果。** 已由单元测试（`RejectsForgedDeltaImpersonatingActiveLocalWriter`、`RejectsDeltaWithUnseenTombstoneRemoveSet`、`SiteLimitRejectsMerge`、`CompactTombstonesCapsGrowthAndConvergesViaFullDelta`、`RejectsSemanticViolations`）、属性测试、模糊测试及 Tcl 单机/主从测试覆盖通过。仍建议通过 ACL 将同步命令仅授予同步器用户。

## 5. 尚未验证的部分

**现状。** 本机及容器验证已补齐绝大多数项目，仅剩 GitHub Actions 远端流水线待 PR 触发：

| 部分 | 现状 |
|---|---|
| `ci/cross_engine_migrate_test.py` | **已验证通过**（全 9 模块，Redis 7.2.11 → Valkey 9.0.5 原地 RDB 升级 + 实时 `PSYNC` + `DEBUG DIGEST` 一致 + 新写入者分配） |
| `ci/config_tls_test.py` | **已验证通过**（全 9 模块 `CONFIG REWRITE` + 3 节点 Cluster mTLS，覆盖 Redis 7.2.11 与 Valkey 9.0.5；Valkey 9.1.1 完成 `CONFIG REWRITE`） |
| 真实 `redis-py`（`ci/sdk_compat_test.py`） | **已验证通过**（真实 `redis-py 8.1.0` on Redis 7.2.11、`redis-py 6.1.0` on Valkey 9.0.5 & 9.1.1，全 9 模块 RESP2 & RESP3） |
| 性能基准（`crdt_bench`） | **已实测并写入** [modules/gemini-crdt/README.md](../../modules/gemini-crdt/README.md)（`GMCD` v2：`COUNTER.INCRBY` 1.73M ops/s、`MERGE` 1.16M ops/s、`SET.ADD` 725k ops/s） |
| GitHub Actions | 待提 PR 在 GitHub Actions 上跑完整 CI 与三平台 Release 打包验证 |

**剩余验收项。**

- 提 PR 后在 GitHub Actions 上确认 Redis 7 与 Valkey 9 CI 全部通过，发布任务产物包含 `gemini_crdt.so`。
