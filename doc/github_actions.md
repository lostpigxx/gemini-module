# GitHub Actions CI/CD 规则与说明

本文档说明 `gemini-module` 仓库在 GitHub Actions 上配置的全部自动化流水线规则、各 Job 与本地测试脚本的映射关系，以及发版与排障注意事项。

---

## 1. Workflow 总览

| Workflow 文件 | 名称 | 触发条件 | 并发策略 | 作用 |
| --- | --- | --- | --- | --- |
| `.github/workflows/ci.yml` | **CI** | `push` 到 `main`、`pull_request` 到 `main`、单模块演练调用 | 同一分支重复推送自动取消旧任务（`cancel-in-progress: true`） | 增量可维护性检查、Clang 静态分析、模糊测试、Rust 同步服务验证、Linux x86_64 和 ARM64 编译及运行时测试，x86_64 另跑完整集成、兼容、集群、原子槽迁移、Chaos 和 Soak 测试 |
| `.github/workflows/soak.yml` | **Soak** | 仅手动触发 | 两个架构并行，单边失败时另一边继续 | Linux x86_64 和 ARM64 分别运行九模块 `mini` 长测 1 小时 |
| `.github/workflows/release.yml` | **Module package rehearsal** | 手动选择分支和一个模块 | 按分支、模块并发 | 调用全量 CI，为一次内部验收保留两个原生架构的归档及报告 |

> 工作流均使用只读仓库权限，外部 Action 固定到提交 SHA。没有标签触发器或正式发布任务。

---

## 2. CI 流水线详解（`.github/workflows/ci.yml`）

`CI` 在 Linux 上并行运行 **7 个任务**。可维护性检查单独报告，详细阈值和复现步骤见[增量可维护性检查](maintainability.md)。

| Job ID | Runner / 容器 | `CI_MODE` / 目标 | 超时 | 覆盖内容 |
| --- | --- | --- | --- | --- |
| `maintainability` | Ubuntu 24.04 | Python / Lizard | 5 min | 逐函数增量检查、重复代码、私有头文件边界和 Git 热点摘要 |
| `linux-static-analysis-and-fuzz` | Ubuntu 24.04 | Clang | 20 min | 增量 clang-format、clang-tidy、九模块 libFuzzer |
| `linux-crdt-syncer` | `valkey/valkey:9.1.5` | Rust | 20 min | 单元测试、E2E、隔离、运维、MQ 与 Soak |
| `linux-valkey9-gtest` | `valkey/valkey:9.1.5` (Debian 13 / GCC 14) | `CI_MODE=gtest` | 20 min | 9 模块 Normal 和 ASan+UBSan GTest，TSan 运行 Search 的 `search_executor_test` 和 `cluster_rpc_test` |
| `linux-arm64-gtest` | `ubuntu-22.04-arm` + `valkey/valkey:9.1.5` | Release + CTest + `CI_MODE=smoke` | 15 min | 构建 9 个模块并运行全部 GTest，随后只读挂载同一批模块，验证九模块加载、SDK 双协议和 JSON 的 RDB/AOF 重启恢复 |
| `linux-bitmap-avx2` | `ubuntu-22.04` (x86_64) | `-mavx2` 编译 | 10 min | 通过 CTest 并行运行 Bitmap 与 TimeSeries 的 x86-64 AVX2 SIMD 路径 GTest |
| `linux-valkey9-runtime` | `valkey/valkey:9.1.5` + RedisBloom 2.6.25 | `CI_MODE=integration-and-soak` | 20 min | Valkey 9.1.5 全 9 模块 Tcl/Python 集成、4 组 RedisBloom 兼容与 RDB 互迁对拍、Cluster、9 模块联合 `CLUSTER MIGRATESLOTS` 原子槽迁移、Chaos、Config&mTLS 与并行 Soak |

常规 Release 构建保留默认优化。CI 中的 ASan/UBSan 和 TSan 测试使用 `-O1 -DNDEBUG`，并保留调试信息与全部检测选项。`ci/run_ctest.sh` 根据 CPU 数和可用内存上限选择 1 至 4 个并行进程，每 2 GiB 内存分配一个进程，至少一个。

### 测试有效性与失败定位

- Valkey 9.1.5 运行时容器使用镜像发行版的 `python3-redis`（RESP2 与 RESP3 双路径均覆盖）。
- 两种架构均核验 `EXPECTED_SERVER="Valkey server v=9.1.5 "`，x86_64 完整集成还要求 OpenSSL 与参考模块 `/opt/redisbloom.so`（`REQUIRE_REDISBLOOM=1`）。Python 断言关闭、CTest 选集为空、
  非正并发数或超时均报错。`SKIP_BUILD=1` 只适用于 `smoke`、`integration`、`soak`、`integration-and-soak`。
- 集成阶段优先启动九模块迁槽和三节点集群，Soak 交错安排 20 秒和 30 秒的任务。PR 设置 `SKIP_SOAK_ON_FAILURE=1`，集成失败时输出日志并跳过 Soak。main 和单模块演练继续收集两阶段结果。
- 迁槽时先隔离回放 B2 的本地 AOF，再让副本重新入群。正向和反向都检查两个主节点的四种查询。Bloom 每跳核对 RDB 代次，CRDT 逐个验证六个写线程的执行结果。
- Linux 运行器按任务回收派生进程。失败时打印子任务日志并保留本机临时目录，托管 runner 销毁后只能查看已打印部分。
- 集群脚本以客户端端口为一组加锁，同时探测默认总线、测试总线和 RPC 端口。锁只协调遵守同一协议的任务。
  建群和连接池重连时检查进程归属、加载状态，MEET 显式指定测试总线。原生 MIGRATE 经单次回环中继复用核验过的目标连接。
  出现端口冲突先对照期望和实际 PID。若启动超时，检查握手、INFO 和客户端版本。
- 显式重写和后台快照要同时检查启动回复、次数变化和子进程状态。BF 还核对活动基文件换代。
  CMS、Top-K、T-Digest 分别在同进程回放和新进程加载后核对数据。Queue 和 RateLimit 校验续期时间与写入结果。
  Search 集群压力测试跨节点删除游标后，再从原节点确认游标不存在。
- 复查复制时，按 PSYNC 序号查看主库 online、副本 link、syncing 和已接收字节。
  复查六节点故障切换时，逐节点比较键数、索引文档数、indexing，再看汇总命中与 ID。
  详见[稳定性审查报告](ci-stability-2026-12-16.md)。

### 本地等价运行方式

```bash
# 1. 全量 Valkey 9.1 离线 Docker CI（自动准备 valkey9-deps 并运行 Dockerfile.valkey9）
SOAK_DURATION_SEC=30 bash ci/run_all_envs.sh

# 2. 纯离线运行（前提已加载 gemini-module:valkey9-deps-9.1.5）
OFFLINE=1 SOAK_DURATION_SEC=30 bash ci/run_all_envs.sh

# 3. 在 Linux 上构建 Release 模块并运行 GTest
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target all gemini_tests -j"$(nproc)"
bash ci/run_ctest.sh build

# 4. 在 Linux x86_64 上运行 Normal、ASan/UBSan 和 TSan GTest
CI_MODE=gtest JOB_TIMEOUT_SEC=1200 bash ci/run_tests.sh

# 5. 用步骤 3 的模块运行 ARM64 冒烟测试，需安装 Valkey 9.1.5、redis-py 和 Tcl
CI_MODE=smoke SKIP_BUILD=1 EXPECTED_SERVER="Valkey server v=9.1.5 " bash ci/run_tests.sh
```

---

## 3. 单模块内部演练（`.github/workflows/release.yml`）

常规 PR 和 main 在 `linux-arm64-gtest` 和 `linux-valkey9-runtime` 中分别复用本机编译的九库，运行[验包与反例](../ci/module_package_test.py)。每个架构各验 Bitmap、Bloom、JSON 三个包，摘要输出到日志，常规运行不上传归档。

需要给 [T1](release-readiness.md#t1-独立成品测试入口) 留包时，手动选择分支和一个模块。只读工作流调用该提交的完整 CI，仅为选中的模块打包。两个架构分别保留 14 天的 Actions artifact，名称包含模块、架构、提交与尝试次数。使用前确认整轮 CI 成功。每份包含一个 `.tar.gz` 和同名附加 `.report.json` 的单库加载报告。不能用一侧的成功代替另一侧。不要用标签演练。

### 离线复现

在目标原生 Linux 的干净检出中准备 Release 构建，使用 Valkey 9.1.5、Python 3.10+ 及 binutils。以下示例选中一个模块，输出目录应为空。核验下载的归档时跳过构建和打包，填写对应工作流的完整提交及日志中独立记录的归档 SHA256，保持源码文档和版本清单与该提交一致。

```bash
sha=$(git rev-parse HEAD)
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target gemini_json -j2
python3 ci/module_package.py json "$sha" packages pack linux-arm64 build
python3 ci/module_package.py json "$sha" packages verify linux-arm64 "$archive_sha256"
```

- x86_64 改用 `linux-x86_64`。在已有三库构建上运行 `python3 ci/module_package_test.py build linux-arm64 "$sha" packages` 可复现整组正反例。
- [打包工具](../ci/module_package.py)仅在 `pack` 加载受信任的本地编译结果。它核对 [V1](../ci/module-versions.csv) 身份、单库加载、编码版本和 ELF 架构，补充构建工具、动态依赖及库 SHA256。包中只允许目标库、`manifest.json`、模块 README、LICENSE 和[验收及回退说明](../ci/package-guide.md)。`verify` 不执行包内代码。必须从独立可信的日志取摘要，不能用收到的文件自证。
- 正式交付保持关闭。离线 `handoff` 仅接受形如 `json/v1.0.0` 的精确模块标签字符串，必须匹配版本、提交、稳定构建、双架构及另外审定的 D1 报告摘要。D1 由模块身份字段、`result=accepted` 和按平台列出归档 SHA256 的 `archives` 组成。当前批准列表为空，内部包不具备交付资格。将来独立授权后也只允许把两份验证过的原字节写到全新目录，禁止重编、重封或覆盖。工具不访问 GitHub、不创建标签、不发布。

---

## 4. 手动长测与本地脚本

在 **Actions → Soak → Run workflow** 中选择 `main`，手动启动 [Soak 工作流](../.github/workflows/soak.yml)。它只接受 `workflow_dispatch`，没有定时任务，也不会在推送、PR 或 Release 时运行。

- `ubuntu-22.04` 和 `ubuntu-22.04-arm` 各自在原生架构的 Valkey 9.1.5 容器中构建九个模块，执行 `ci/run_full_soak.sh mini --profile default --duration 3600`，主从各配置 1 GB 内存预算。
- 每个任务的超时为 90 分钟，其中构建和长测步骤最多运行 80 分钟，预留时间安装依赖和上传报告。
- 在每个任务的摘要查看结果。按架构和运行尝试次数区分的 `soak-mini-linux-<arch>-attempt-<n>` 产物保留 14 天，包含报告、CSV、SQLite 和控制台日志。`disk.csv` 每 30 秒记录一次工作区和 `/tmp` 的可用空间。失败时也会上传已生成的诊断文件。

其他长测规模和专项测试可在本地按需运行。

- `ci/run_full_soak.sh` 支持九模块混合负载、6 档规模和 8 种场景，详见[长测说明](../ci/README.md#2-full-stack-soak-cisoak_full)。
- `ci/bitmap_heavy_soak_test.py`：2 GB / 30 分钟 `gemini-bitmap` 重载专项压测。
- `ci/head_to_head_bench.py` & `ci/gen_bench_charts.py`：与 RedisBloom / Redis Native / Redis Stack 等 Redis 模块的容器对标基准与图表生成。
- `ci/run_benchmarks.sh` & `ci/search_cluster_bench.py`：C++ 微基准与集群扩展性基准。

---

## 5. 已知平台特性与 CI 避坑记录

1. **Ubuntu 22.04 GCC 11 TSan** 中的 `libtsan` 未拦截 glibc 2.35 的 `pthread_cond_clockwait`。测试中对条件变量超时等待统一使用 `wait_until(system_clock::now() + ...)`（走 `pthread_cond_timedwait`）避免误报。
2. **`redis-py` 8.x 协议默认值** 可能为 RESP3。依赖 RESP2 列表返回格式的测试脚本（如 `ci/search_cluster_soak_test.py`）需显式传入 `protocol=2`。
3. **Valkey 9 配置校验** 禁止空 `--dbfilename ""`，所有测试脚手架需指定非空文件名（配合 `--save ""` 禁用自动快照）。
