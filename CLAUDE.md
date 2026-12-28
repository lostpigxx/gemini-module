# CLAUDE.md

项目级指令，所有使用 Claude Code 的协作者自动遵守。

## AI 开发规范

@AGENTS.md

修改前查找同一规则的全部执行路径。按 [增量检查规则](doc/maintainability.md) 验证复杂度和重复代码。函数有效行数超过 150 行仅告警。提交时附行为对照和已执行的测试。

## 构建与测试

```bash
# 构建
cmake -B build
cmake --build build -j$(nproc)

# Tcl 集成测试（需要 valkey-server 9.1.5 可用）
tclsh modules/gemini-bloom/tests/tcl/bloom_test.tcl ./build/gemini_bloom.so
tclsh modules/gemini-json/tests/tcl/json_test.tcl ./build/gemini_json.so
tclsh modules/gemini-search/tests/tcl/search_test.tcl ./build/gemini_search.so
tclsh modules/gemini-bitmap/tests/tcl/bitmap_test.tcl ./build/gemini_bitmap.so
tclsh modules/gemini-timeseries/tests/tcl/timeseries_test.tcl ./build/gemini_timeseries.so
tclsh modules/gemini-graph/tests/tcl/graph_test.tcl ./build/gemini_graph.so
tclsh modules/gemini-ratelimit/tests/tcl/ratelimit_test.tcl ./build/gemini_ratelimit.so
tclsh modules/gemini-ratelimit/tests/tcl/ratelimit_repl_test.tcl ./build/gemini_ratelimit.so
tclsh modules/gemini-queue/tests/tcl/queue_test.tcl ./build/gemini_queue.so
tclsh modules/gemini-queue/tests/tcl/queue_repl_test.tcl ./build/gemini_queue.so
tclsh modules/gemini-crdt/tests/tcl/crdt_test.tcl ./build/gemini_crdt.so
tclsh modules/gemini-crdt/tests/tcl/crdt_repl_test.tcl ./build/gemini_crdt.so
tclsh modules/gemini-crdt/tests/tcl/crdt_multisite_test.tcl ./build/gemini_crdt.so
```

## 编码规范

- 代码列宽 **120 字符**，不是 80
- 缩进用 **2 空格**（tab = 2 spaces）
- 函数名**首字母大写**（PascalCase），例如 `AppendLayer`、`ComputeHash`
- 指针 `*` 和引用 `&` **跟着类型**，不跟变量名：`int* ptr`，不是 `int *ptr`

## 规则

### 1. Clean-room 实现原则

gemini-search 模块必须严格遵守 clean-room 实现原则。RediSearch 采用 RSALv2/SSPL 许可证，引用其源码存在许可证风险。

- 只依赖公开文档（redis.io 命令语法、行为说明）
- 禁止阅读、引用或抓取 RediSearch 的 GitHub 源码
- 数据结构和算法必须独立设计
- 兼容的命令接口没问题（参考 Oracle v. Google），但禁止复制实现

### 2. 跨平台链接：禁止在测试编译单元中传递 valkeymodule.h

macOS ld64 会静默丢弃未引用的 `extern` 符号，但 GNU ld (Linux) 要求所有 `extern` 符号可解析。详见 `doc/cross_platform_linking.md`。

- 不要在编译进测试二进制的文件中 include `valkeymodule.h`（直接或间接）
- 包装了 `valkeymodule.h` 的头文件（`bloom_rdb.h`、`bloom_commands.h`、`bloom_config.h`）不能被与测试共享的纯算法文件（`bloom_filter.cc`、`sb_chain.cc`、`murmur2.cc`）include
- 保持 include 最小化——只 include 文件实际使用的头文件

### 3. Docker 离线化

Dockerfile 必须支持纯离线构建（面向无外网的内网环境）。所有外部依赖的源码以 tarball 形式放在 `deps/` 目录中，Dockerfile 从本地文件解压编译，禁止在构建过程中使用 `git clone`、`wget`、`curl` 等网络操作获取源码。打包 tarball 时在 macOS 上必须设置 `COPYFILE_DISABLE=1` 以排除 `._` 资源分叉文件。

### 4. Commit 规范

- gemini-search 相关的 commit message 必须包含 phase 编号（例如 "Phase 1"、"Phase 2"）
- 在本任务独立 worktree/分支上先完成验证与自检再提交，按任务需要或用户指令推送远端并创建 PR，不要在每次中间提交后无条件 `git push`

### 5. 目标服务端版本范围

- **gemini-bloom / gemini-json / gemini-search / gemini-bitmap / gemini-timeseries / gemini-graph / gemini-ratelimit / gemini-queue / gemini-crdt**：原生面向 **Valkey 9.1.5+**（单入口 `ValkeyModule_OnLoad`，官方 `include/third_party/valkeymodule.h`，全 9 模块支持 `CLUSTER MIGRATESLOTS` 原子槽迁移、原生 ACL 分类、`ClusterKeySlotC` 与 Hash 字段级过期同步；Redis 7 双兼容历史快照保留于归档分支 `archive/redis7-valkey9`；Docker 离线 CI 覆盖 `Dockerfile.valkey9` + `ci/Dockerfile.valkey9-deps`，兼容性对拍继续以 RedisBloom 2.6.25 等 Redis 模块为对照）

### 6. 项目阶段：初期迭代 / Unstable（暂不发布 Release）

- 本仓库整体仍处于**初期快速迭代的 `unstable` 阶段**，**暂不计划发布任何正式 Release**（不要主动升级 `CMakeLists.txt` 版本号、打 `v*` tag、推动封版或将发版作为默认后续任务，除非用户明确提出）。
- 变更记录统一追加到 `CHANGELOG.md` 的 `[Unreleased]` 段落，不切分新版本号。
- **不背负历史版本兼容包袱**：在 `main` 上允许直接进行破坏性改动（命令语义、配置项、内部 RDB/AOF/AUX/RPC 二进制格式等），无需为历史提交或旧版快照保留多版本兼容/升级降级代码（仅保留外部对照所需的兼容边界，例如 `gemini-bloom` 与 RedisBloom 的 `MBbloom--` RDB 互通，以及对齐公开 Redis/Valkey 模块命令语义的部分）。

### 7. 仅支持 Linux（不再构建或测试 macOS）

- 本仓库已完全收敛至 **Linux（x86_64 / ARM64）**，不再维护 macOS 平台的构建、测试、打包或 CI 规则。
- **禁止执行 macOS 本地构建与测试**：即使当前宿主机是 macOS，也不要在 macOS 宿主机上运行 `cmake` / `ctest` / `clang++` 构建或测试，也不要为 macOS 增加平台特判或兼容代码；所有构建、单测、静态分析、libFuzzer 与集成/Soak 验证统一在 Linux 容器（如 `valkey/valkey:9.1.5`、`gemini-module:valkey9` 或 Ubuntu 24.04 Linux 容器）中完成。
