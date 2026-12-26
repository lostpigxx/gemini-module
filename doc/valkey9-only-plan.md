# Valkey 9.1.5 运行基线与迁移记录

当前九个模块以 **Valkey 9.1.5** 为基线。所有开发和测试环境请按 [CI 指南](../ci/README.md) 构建。下文保留首次切换到 Valkey 9.1 时的版本和验收记录。

## 历史迁移计划

> **归档基线**：已从最新 `main`（`7e6c512`）创建并推送归档分支 `archive/redis7-valkey9`，完整保留当前 9 个模块的 Redis 7（7.2.11）+ Valkey 9（9.0.x / 9.1.x）双兼容实现、CI 与跨引擎迁移测试。
>
> **迁移当时的目标版本**：**Valkey 9.1.x+**（最低要求 9.1.1+）· **状态**：Phase 0–4 已在 `feat/valkey9-only` 分支全部完成并验证通过。

---

## 一、已确认边界与决策

| 决策项 | 最终决定 |
| :--- | :--- |
| **1. 最低支持版本** | **Valkey 9.1.x+**（不再保留 Valkey 9.0.x 兼容与 CI 矩阵；9.1+ 新 API 直接作为强依赖使用，无需运行时判空降级） |
| **2. 版本号与历史兼容** | **不升级版本号**（项目处于未发布阶段，维持当前 `CMakeLists.txt` 版本）；**不背负历史兼容包袱**（可彻底清理 Redis 7 兼容路径、双入口、降级分支及历史旧版格式兼容） |
| **3. 对拍与基准对照** | **继续以 Redis 官方模块（RedisBloom / Redis Stack 等）为对照**，不改以 Valkey 官方模块为对照；保留 `deps/redisbloom-2.6.25.tar.gz`、`ci/bloom_compat_test.py`、`ci/bloom_migrate_test.py` 及 `ci/head_to_head_bench.py` 中的 Redis 模块对照 |
| **4. 离线构建约束** | 遵守 [CLAUDE.md](../CLAUDE.md) 规则 3，为 Valkey 9.1 补齐预加载依赖镜像（`ci/Dockerfile.valkey9-deps`），确保常规构建支持 `--network=none` 纯离线运行 |

收口后的三大核心收益：
1. **CI 与维护成本减半**：砍掉 Redis 7 与 Valkey 9.0.5 构建/集成/Soak 矩阵，统一在 Valkey 9.1 + GCC 14+ 工具链上迭代。
2. **解除头文件与降级束缚**：直接采用 Valkey 9.1 官方 `valkeymodule.h` 与纯 `ValkeyModule_OnLoad` 入口，所有 9.1 API（自定义 ACL 分类、外部内存记账、原子槽迁移等）作为一等能力直接使用。
3. **解锁 Valkey 9 专属内核能力**：重点攻克 **9 模块全量支持 `CLUSTER MIGRATESLOTS`（原子槽迁移）**，并适配 Hash 字段级过期与 9.1 外部内存精确记账。

---

## 二、分阶段实施路线

```mermaid
flowchart LR
  P0["Phase 0: CI / Docker / 测试底座收口"] --> P1["Phase 1: 切换 valkeymodule.h（纯重构）"]
  P1 --> P2["Phase 2: 9 模块原子槽迁移 ASM"]
  P2 --> P3["Phase 3: Valkey 9.1 专属引擎特性"]
  P3 --> P4["Phase 4: 基准、文档与验收收口"]
```

---

### Phase 0：基础设施、CI 矩阵与对拍环境收口

> **目标**：移除 Redis 7 与 Valkey 9.0.5 运行时矩阵，建立纯 Valkey 9.1 离线化容器，同时保留以 Redis 模块为对照的兼容性对拍链路。

1. **Valkey 9.1 离线容器化（遵守 `CLAUDE.md` 规则 3）**
   - 新增 `ci/Dockerfile.valkey9-deps`（基于 `valkey/valkey:9.1.1`，预装 `build-essential`、`cmake`、`ninja-build`、`ccache`、`libgtest-dev`、`libssl-dev`、`openssl`、`python3`、`redis-py`、`tcl` 并预编译 `libgtest.a`）。
   - 改造 `Dockerfile.valkey9` 基于 `gemini-module:valkey9-deps` 纯离线构建（`--network=none`），从本地 `deps/redisbloom-2.6.25.tar.gz` 编译 `/opt/redisbloom.so`。
2. **验证并保留 RedisBloom 对拍测试**
   - **优先验证方案**：直接用 `valkey-server`（9.1.1）通过其 Legacy Redis Module 加载能力运行 `/opt/redisbloom.so`，验证 `ci/bloom_compat_test.py` 与 `ci/bloom_migrate_test.py`（RESP2 / RESP3 共 4 组对拍）能否全绿：
     - 若 `redisbloom.so` 在 Valkey 9.1 下完全兼容并全绿：直接将两个脚本中的服务端切换为 `valkey-server`，彻底移除 `Dockerfile.redis7`、`ci/Dockerfile.redis7-deps` 与 `deps/redis-7.2.11.tar.gz`。
     - 若 `redisbloom.so` 存在 Valkey 9.1 加载或 RDB 兼容差异：将 `bloom_compat_test.py` / `bloom_migrate_test.py` 改造为双服务端启动（`gemini_bloom.so` 跑在 `valkey-server 9.1`，对照组 `redisbloom.so` 跑在 `redis-server`），仅保留一个极简的 `redis-server` 测试夹具，不用于承载任何 `gemini_*.so`。
3. **精简 GitHub Actions 与脚本**
   - 更新 `.github/workflows/ci.yml`：
     - 移除 `linux-redis7-gtest`、`linux-redis7-integration`、`linux-redis7-soak`；
     - `linux-valkey9-gtest` 基础容器从 `valkey/valkey:9.0.5` 升级为 `valkey/valkey:9.1.1`；
     - `linux-valkey9-runtime` 收口为单一 `valkey/valkey:9.1.1`（移除 `9.0.5` 矩阵项），并接入 RedisBloom 4 组对拍测试；
     - 保留 `linux-arm64-gtest` 和 `linux-bitmap-avx2`，CI 仅覆盖 Linux x86_64 和 ARM64。
     - 移除 `TSAN_CXX=/usr/bin/g++-13` 等仅针对 Ubuntu 22.04 GCC 11 的特判。
   - 删除跨引擎测试 `ci/cross_engine_migrate_test.py`；精简 `ci/run_all_envs.sh` 默认仅构建测试 `valkey9`。
4. **统一测试脚手架的服务端查找逻辑**
   - 更新 `ci/run_tests.sh` 及全部 `ci/*.py`、`modules/*/tests/tcl/*.tcl`：
     - 默认使用 `valkey-server`（优先读取 `VALKEY_SERVER_BIN`，保留 `REDIS_SERVER_BIN` 兼容覆盖）；
     - 启动前明确校验服务端为 `Valkey server v=9.1.*`（或更高版本），不再回退到 `redis-server`。

**Phase 0 验收**：
- `Dockerfile.valkey9` 离线构建成功，且在 Valkey 9.1.1 下跑通全部集成、Cluster、Chaos、Soak 及 4 组 RedisBloom 对拍测试；
- GitHub Actions 精简后全绿，总 CI 耗时显著下降。

---

### Phase 1：切换官方 `valkeymodule.h` 与纯 `ValkeyModule_OnLoad`（纯重构，零行为变更）

> **目标**：彻底脱离 Redis 7 头文件、双入口与运行期降级逻辑；本阶段**严禁混入业务逻辑修改**，确保 diff 纯净可回溯。

1. **引入 Valkey 9.1 官方头文件**
   - `include/third_party/valkeymodule.h` 单独以 `SYSTEM INTERFACE` 暴露，保留仓库自有 `include/*.h` 的严格编译器告警检查。
   - 更新 `CMakeLists.txt` 中的接口库名称（`redis_module_api` → `valkey_module_api`）。
2. **迁移共享头文件与测试 Mock**
   - 更新 `include/module_key_spec.h`、`include/module_key_acl.h`、`include/gemini_json_api.h`、`include/mock_redismodule_io.h`（同步重命名为 `include/mock_valkeymodule_io.h` 并更新各单测引用）。
3. **9 个模块入口与 API 符号机械替换**
   - 全部 9 个模块删除 `RedisModule_OnLoad` 导出，仅保留 `extern "C" int ValkeyModule_OnLoad(...)` + `ValkeyModule_Init(...)`。
   - 全量将 `RedisModule_*` / `REDISMODULE_*` 替换为 `ValkeyModule_*` / `VALKEYMODULE_*`（严格遵守 `CLAUDE.md` 规则 2：纯算法测试编译单元依然严禁传递 include `valkeymodule.h`）。
4. **删除所有兼容降级与历史兼容分支**
   - `ValkeyModule_AddACLCategory`、`ValkeyModule_SetCommandACLCategories`、`ValkeyModule_SetCommandInfo`、`ValkeyModule_ThreadSafeContextTryLock`、`ValkeyModule_ReplyWithBigNumber`、`ValkeyModule_ReplyWithMap` 等 9.1 必定存在的 API 全部改为直接调用并严格检查返回值，删除函数指针判空回退代码；
   - 清理因未发布状态而无需背负的旧版 Redis 7/历史格式兼容代码路径（保留 `gemini-bloom` 与 `RedisBloom` 对拍所需的 `MBbloom--` RDB 格式互通，以及 `gemini-json` 对齐 RedisJSON 语义所需的接口）。

**Phase 1 验收**：
- `nm -g build/gemini_*.so` 确认全部 9 个模块仅导出 `ValkeyModule_OnLoad`；
- 全套 GTest（Normal / ASan+UBSan / TSan / AVX2）+ Valkey 9.1.1 Integration / Cluster / Chaos / Soak + RedisBloom 对拍 100% 通过。

---

### Phase 2：全 9 模块支持 Valkey 9 原子槽迁移（`CLUSTER MIGRATESLOTS`）

> **核心痛点**：Valkey 9 执行 `CLUSTER MIGRATESLOTS` 前会检查节点上**所有已加载模块**；只要任意一个模块未设置 `VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION`，整节点所有槽都无法在线原子迁移。

本阶段按模块复杂度分 **3 个批次** 推进，每批独立合入与验收：

#### Batch 2A：单 Key 自包含数据结构（5 个模块）
- 涉及：`gemini-json`、`gemini-bitmap`、`gemini-bloom`、`gemini-graph`、`gemini-ratelimit`
- 改造要点：
  1. 对照 Valkey 9.1 源码（`src/cluster_migrateslots.c`）确认目标端接收槽快照命令流时的执行上下文（ctx flags / client flags / server event）。
  2. 审视各模块 `aof_rewrite` 生成的 `*.LOADCHUNK`（及 `JSON.SET`）在槽导入期间的权限与并发边界：确保槽导入能正常重建大对象，同时普通客户端不可滥用内部 `*.LOADCHUNK`。
  3. 审视**迁移中途取消/失败**场景：确认目标端半截分块对象能被安全回滚或清理，不残留损坏键，源端数据与 `DEBUG DIGEST-VALUE` 不变。
  4. 在 `ValkeyModule_SetModuleOptions` 中启用 `VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION`。

#### Batch 2B：含定时器 / 阻塞客户端 / Writer 状态（2 个模块）
- 涉及：`gemini-queue`、`gemini-crdt`
- `gemini-queue` 改造要点：
  - 源端槽迁出完成后停止该槽滞留键的调度与清理，对阻塞在 `Q.DEQUEUE ... BLOCK` 上的客户端按集群槽变更行为正确解除阻塞并返回 `MOVED`；
  - 目标端迁入后恢复延迟堆、租约超时堆与定时器调度，保证迁入后 `Q.ACK` / `Q.NACK` 租约与从库复制一致。
- `gemini-crdt` 改造要点（直接完成 [crdt-followups.md](gemini-crdt/crdt-followups.md) 第 2 项）：
  - 在目标端槽导入上下文放行 `CRDT.LOADCHUNK`，普通客户端仍返回 `ERR CRDT.LOADCHUNK is only accepted while loading`；
  - 保证迁入对象不携带源端有效本地 writer，目标端首次本地写入分配新 writer；
  - 使 `ci/crdt_atomic_slot_migration_test.py` 走通支持分支并输出 `RESULT: SUPPORTED`。

#### Batch 2C：含全局二级索引 / 跨 Key 规则（2 个模块）
- 涉及：`gemini-timeseries`、`gemini-search`
- `gemini-timeseries` 改造要点：
  - 槽导入、迁出及中途取消时，保证 per-DB 多标签倒排索引（`TS.MRANGE` / `TS.MGET` / `TS.QUERYINDEX`）严格一致，不出现幽灵 key 或漏索引；
  - 明确并验证带 `TS.CREATERULE` 的源/目标键在原子迁槽后的行为（同槽 hash-tag 规则保留，跨槽处理逻辑明确且有测试覆盖）。
- `gemini-search` 改造要点：
  - 订阅槽迁移与键变更生命周期事件，保证迁出槽文档从源节点倒排/HNSW 索引及时清理、迁入槽文档在目标节点增量建索引；
  - 验证分布式 Scatter-Gather `FT.SEARCH` / `FT.HYBRID` / `FT.AGGREGATE` 在原子槽迁移切换窗口内不漏文档、不重复文档、不崩溃。

**Phase 2 验收**：
- 新增**全 9 模块同时加载**的 Valkey 9.1 原子槽迁移端到端测试（覆盖：普通槽、9 模块混合槽、需多分块 `LOADCHUNK` 的大对象、迁移中途取消、迁移后目标端从库 `PSYNC` 与 `DEBUG DIGEST-VALUE` 逐键比对）；
- 在 Valkey 9.1.1 上全部通过。

---

### Phase 3：深度集成 Valkey 9.1 专属引擎能力

> **目标**：基于 Valkey 9.1.1 官方 `src/valkeymodule.h` 实际提供的 API 落地收益。

1. **`gemini-search` 适配 Valkey 9.1 Hash 字段级过期（`HEXPIRE` / `HPEXPIRE` / `HSETEX`）**（已完成）
   - 在 `modules/gemini-search/src/search_keyspace.cc` 订阅并处理 Valkey 9.1 主动与惰性字段过期发出的 `"hexpired"` 通知，确保 `ON HASH` 索引实时清理过期字段并在全部字段过期时移除文档，已在 `search_test.tcl` 增加专项回归。
2. **全面采用 Valkey 9.1 原生槽位计算 API（`ValkeyModule_ClusterKeySlotC`）**（已完成）
   - 在 `gemini-crdt`、`gemini-graph`、`gemini-ratelimit`、`gemini-queue`、`gemini-search` 的槽迁移/暂存清理路径统一使用 Valkey 9.1 原生 `ValkeyModule_ClusterKeySlotC`，移除手写 CRC16 实现。
3. **关于外部内存记账与无 fork 选项的核查结论**
   - 经核对 Valkey 9.1.1 官方 `src/valkeymodule.h`（tag `9.1.1`），`ValkeyModule_IncrExternalMemory` / `VALKEYMODULE_OPTIONS_HANDLE_FORKLESS` 尚未进入 9.1.1 正式发布分支（属于后续 9.2+ 演进项），留待升级至 Valkey 9.2+ 时再行接入。

**Phase 3 验收**：
- 新增 `gemini-search` `ON HASH` + `HEXPIRE`/`HPEXPIRE`/`HSETEX` 专项回归测试；
- 5 个集群模块槽位计算统一采用原生 `ValkeyModule_ClusterKeySlotC`（全量 ASan/TSan 与 9 模块原子槽迁移测试通过）；
- `ValkeyModule_IncrExternalMemory` / `VALKEYMODULE_OPTIONS_HANDLE_FORKLESS` 确认未进入 Valkey 9.1.1 官方头文件，延后至后续 Valkey 9.2+ 迭代。

---

### Phase 4：基准对照、文档同步与最终验收

1. **性能基准更新（保持以 Redis 模块为对照）**
   - 更新 `ci/head_to_head_bench.py` 与 [head_to_head_report.md](benchmarks/head_to_head_report.md)：被测侧统一运行于 **Valkey 9.1**，对照基线继续保持 **Redis 模块（RedisBloom / Redis Stack 的 RedisJSON / RediSearch / RedisTimeSeries / Redis 原生 Bitmap）**。
2. **全仓文档同步**
   - 更新 [CLAUDE.md](../CLAUDE.md)（规则 5 改为 Valkey 9.1+ Only）、[README.md](../README.md)、[doc/README.md](README.md)、[doc/github_actions.md](github_actions.md)、[ci/README.md](../ci/README.md)、[future.md](../future.md) 以及全部 9 个模块的 `README.md` / `DESIGN.md`；
   - 更新 [doc/gemini-crdt/crdt-followups.md](gemini-crdt/crdt-followups.md) 标记 Valkey 9 在线槽迁移已完成；
   - 更新 `CHANGELOG.md`（不升级版本号，在 Unreleased 段落记录收口至 Valkey 9.1+ Only，并注明如需 Redis 7 支持请使用归档分支 `archive/redis7-valkey9`）。
3. **最终验收**
   - 本地离线容器 CI 与 GitHub Actions 全部通过，覆盖 Linux x86_64 的 Valkey 9.1.1 运行时、GTest Normal/ASan/UBSan/TSan/AVX2 和 Linux ARM64 的 Release GTest。
   - 手动运行 `.github/workflows/release.yml`，确认 Linux x86_64 和 ARM64 两份发布包均含 9 个模块并通过 SHA256 校验。

---

## 三、关键风险与执行守则

1. **Phase 1 与 Phase 2 严格隔离**：先完成纯机械的 `valkeymodule.h` 切换并确保全量 CI 全绿，再开始原子槽迁移改造，避免大面积符号替换与语义改动混杂。
2. **RedisBloom 对拍先行验证**：Phase 0 第一步先在 Valkey 9.1.1 容器中实测 `/opt/redisbloom.so` 能否顺利跑完 `bloom_compat_test.py` 与 `bloom_migrate_test.py`，据此决定是否完全删除 `deps/redis-7.2.11.tar.gz`。
3. **原子槽迁移的短板效应**：9 个模块全部完成 Batch 2A–2C 后，多模块混部场景才能真正开启 `CLUSTER MIGRATESLOTS`。
4. **本地 macOS 测试环境**：本地当前仅安装了 `redis-server`（尚未安装 `valkey-server`），开始 Phase 0 后建议通过 `brew install valkey` 安装 Valkey 9.1 或统一在 `Dockerfile.valkey9` 容器内执行集成测试。
