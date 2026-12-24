# gemini-crdt 设计文档

## 1. 概述

`gemini-crdt`（`gemini_crdt.so`，模块名 `GeminiCRDT`，RDB 类型 `GmCRDT---`）是面向 **Valkey 9.1+（9.1.1+）** 的 C++20 无冲突复制数据类型模块，提供 PN-Counter、OR-Set、LWW-Register、MV-Register 与 OR-Map 五种类型，以及按因果上下文提取与合并增量的同步命令。各站点独立接受写入，由同步器在站点之间交换增量，合并满足交换律、结合律与幂等律。

完整设计见 [`doc/gemini-crdt/crdt-design.md`](../../doc/gemini-crdt/crdt-design.md)。本文只概述源码结构与实现要点。

## 2. 源码结构与跨平台隔离

| 文件 | 职责 | 是否包含 `valkeymodule.h` |
| :--- | :--- | :--- |
| `include/gemini_alloc.h` | `ValkeyModule_Alloc` / `std::malloc` 测试桩（`GEMINI_TESTING`），`RmAllocator<T>` 及 `RmVector`、`RmMap`、`RmString` | 仅非测试构建 |
| `crdt_types.h` | `CrdtType`、`Dot`、`CrdtErr`、长度与数量上限 | 否 |
| `crdt_hlc.h/.cc` | 混合逻辑时钟：48 位毫秒与 16 位计数，远端时间戳按 `max-clock-drift-ms` 截断 | 否 |
| `crdt_context.h/.cc` | 因果上下文：每个写入者一组左开右闭区间，并、交、差与包含判断 | 否 |
| `crdt_object.h/.cc` | 写入者表、点存储、墓碑、`gc_floor`、`peers`；本地事件构造、增量提取与合并、因果稳定点与墓碑回收 | 否 |
| `crdt_codec.h/.cc` | `GMCD` 编码：STATE、DELTA、CONTEXT 三种载荷的规范编码与严格校验，状态摘要 | 否 |
| `crdt_type.h/.cc` | `GmCRDT---` 的 RDB、AOF 重写、`mem_usage2`、`copy2`、`free_effort2`、`digest` 回调 | 是 |
| `crdt_commands.h/.cc` | 25 条 `CRDT.*` 命令、KeySpecs 与 ACL 分类、写入者管理、键名绑定、复制与键空间通知、`CRDT.LOADCHUNK` 暂存区 | 是 |
| `gemini_crdt_module.cc` | `ValkeyModule_OnLoad` 单入口（官方 `valkeymodule.h`）、`CONFIG`、`INFO GeminiCRDT`、服务端事件订阅 | 是 |

不包含 `valkeymodule.h` 的四个源文件组成 `crdt_core_test_lib`，由单元测试、属性测试与模糊测试直接链接。`crdt_type.cc` 只链接进 `crdt_rdb_test`，与其他模块的测试隔离方式相同。

## 3. 实现要点

1. **写入者与点**。点为 `(writer, t)`，写入者为 `(site-id, 64 位随机数)`。每个对象实例在内存中记录当前写入者及其所属的主节点时期；进程重启、故障切换、重新加载、`RESTORE`、`MIGRATE` 以及删除后重建的键都使用新的写入者，丢失的尾部事件不会以同一组点重新分配。
2. **增量同步**。`CRDT.DELTA` 以请求方的上下文计算增量；增量携带基准上下文，接收方的上下文不包含该基准时返回 `CRDTSTALE`，状态不变。请求方低于发送方的回收下界时，发送方返回带回收下界的全量增量。
3. **墓碑回收**。各站点的已知上下文保存在 `peers` 中，稳定点为全部成员站点上下文的交集。合并改变状态后自动回收稳定点以下的墓碑；`CRDT.GC key FLOOR ctx` 供运维人员在站点长期离线时指定下界。
4. **键名绑定**。对象保存创建时的库号与键名哈希。改名、复制、跨库移动或以其他键名恢复后，读取照常，写入与同步命令返回 `CRDTKEY`。
5. **写入者与站点上限**。单键最多 1024 个站点、65536 个写入者。本地写、合并、增量提取与加载在超限时一律拒绝且不改变状态，已写入的状态因此总能重新加载。
6. **持久化与复制**。RDB 保存完整状态；AOF 重写按 64 KiB 切分为 `CRDT.LOADCHUNK`，只在加载 AOF 期间接受。本地写以事件增量的 `CRDT.MERGE` 形式复制，从节点应用的点与主节点相同。
7. **集群**。全部命令为单键命令并声明 KeySpecs。经 `MIGRATE` 的槽迁移与 Valkey 9 在线原子槽迁移（`CLUSTER MIGRATESLOTS`）均保留完整状态、摘要、目标从节点与 AOF 状态，目标端首次写入生成新写入者（`ci/crdt_atomic_slot_migration_test.py`）。

## 4. 测试

| 层级 | 文件 |
| :--- | :--- |
| 单元测试 | `crdt_hlc_test`、`crdt_context_test`、`crdt_object_test`、`crdt_codec_test`、`crdt_rdb_test` |
| 属性测试与模糊测试 | `crdt_property_test`（半格三律、随机分区收敛、时钟偏差）、`crdt_fuzz_test`（变异编码不致崩溃，接受的编码可重新规范编码） |
| Tcl 集成测试 | `crdt_test.tcl`（单服务端）、`crdt_repl_test.tcl`（主从与故障切换）、`crdt_multisite_test.tcl`（多站点、分区、键重建、AOF 尾部丢失） |
| Python 集成测试 | `ci/crdt_cluster_test.py`、`ci/crdt_atomic_slot_migration_test.py`、`ci/all_modules_atomic_slot_migration_test.py`、`ci/crdt_soak_test.py`，以及 `sdk_compat_test.py`、`config_tls_test.py` 中的 CRDT 部分 |
