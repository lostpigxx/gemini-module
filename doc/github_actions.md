# GitHub Actions CI/CD 规则与说明

本文档说明 `gemini-module` 仓库在 GitHub Actions 上配置的全部自动化流水线规则、各 Job 与本地测试脚本的映射关系，以及发版与排障注意事项。

---

## 1. Workflow 总览

| Workflow 文件 | 名称 | 触发条件 | 并发策略 | 作用 |
| --- | --- | --- | --- | --- |
| `.github/workflows/ci.yml` | **CI** | `push` 到 `main`、`pull_request` 到 `main`、Release 调用 | 同一分支重复推送自动取消旧任务（`cancel-in-progress: true`） | 8 模块多平台并行编译（Ninja + `ccache`）、单元测试（Normal/ASan/UBSan/TSan/AVX2）、集成/兼容/Cluster/Chaos/Soak 全量回归 |
| `.github/workflows/release.yml` | **Release** | `push` 任意 `v*` 标签（如 `v1.5.0`）或手动演练 | 默认并行 | 版本号校验、三平台 8 模块 Release 打包、生成 `SHA256SUMS.txt` 并仅推送标签时自动发布 GitHub Release |

> Release 通过 `workflow_call` 对标签指向的提交重新执行完整 CI。CI 通过后才会构建发布包。只有 `publish-release` 可写入仓库内容，其他任务使用只读权限。外部 Action 均固定到提交 SHA。

---

## 2. CI 流水线详解（`.github/workflows/ci.yml`）

`CI` 共拆分为 **9 个并行 Job**（8 个定义，Valkey 运行时矩阵展开为 2 个），统一开启 Ninja + `ccache`（Linux 两个同时编译三种配置的 GTest 任务各限 2 GB，macOS 限 1 GB，其余各限 500 MB）以缩短端到端反馈时间：

| Job ID | Runner / 容器 | `CI_MODE` / 目标 | 超时 | 覆盖内容 |
| --- | --- | --- | --- | --- |
| `linux-redis7-gtest` | `ubuntu-22.04` (x86_64) | `CI_MODE=gtest` | 25 min | 每组配置、编译和测试合计限时 1,200 秒。全 8 模块 Normal GTest、ASan+UBSan GTest、以及 `gemini-search` TSan 并发单测 |
| `linux-arm64-gtest` | `ubuntu-22.04-arm` | Release + CTest | 15 min | 构建 8 个模块并运行全部 GTest |
| `linux-bitmap-avx2` | `ubuntu-22.04` (x86_64) | `-mavx2` 编译 | 10 min | 通过 CTest 并行运行 Bitmap 与 TimeSeries 的 x86-64 AVX2 SIMD 路径 GTest |
| `linux-redis7-integration` | `ubuntu-22.04` + Redis 7.2.11 + RedisBloom 2.6.25 | `CI_MODE=integration` | 15 min | 运行器自检、Soak 进程故障注入、16 组 Tcl（含重启与 Search+Graph E2E）、4 组 RedisBloom 兼容/RDB 迁移、13 组 Python 集成/Cluster/Chaos/Config&mTLS/P0 回归 |
| `linux-redis7-soak` | `ubuntu-22.04` + Redis 7.2.11 | `CI_MODE=soak` | 15 min | 全 8 模块 + Search Cluster 共 13 组并行轻量 Soak（各 20s–30s） |
| `linux-valkey9-gtest` | `valkey/valkey:9.0.5` (Debian 13 / GCC 14) | `CI_MODE=gtest` | 15 min | GCC 14 下全 8 模块 Normal / ASan+UBSan / TSan GTest |
| `linux-valkey9-runtime` | `valkey/valkey:9.0.5` 和 `valkey/valkey:9.1.1` | `CI_MODE=integration-and-soak` | 15 min | Valkey 9 原生双入口集成、Cluster、Chaos、Config&mTLS 与并行 Soak（每个版本 44 组，RedisBloom 对照由 Redis 集成任务负责） |
| `macos-arm64-gtest` | `macos-15` (Apple Silicon) | Release + Normal GTest，ASan+UBSan GTest | 15 min | 同一台机器上独立构建八模块与两套测试。仅 sanitizer 步骤设置 `ASAN_OPTIONS=detect_container_overflow=0` |

常规 Release 构建保留默认优化。CI 中的 ASan/UBSan 和 TSan 测试使用 `-O1 -DNDEBUG`，并保留调试信息与全部检测选项。`ci/run_ctest.sh` 根据 CPU 数和可用内存上限选择 1 至 4 个并行进程，每 2 GiB 内存分配一个进程，至少一个。

### 测试有效性与失败定位

- macOS 两套测试共享一次节点申请，分别使用 `build` 和 `build_asan`。依赖安装成功且任务未取消时，
  即使普通构建或测试失败，也会继续运行 sanitizer 并保留原失败状态。
- Redis 运行时固定 redis-py 8.1.0，Valkey 使用镜像发行版的 python3-redis。两条协议路径分别指定版本。
- 运行时核验服务端版本。集成任务要求 OpenSSL，Redis 集成还要求 RedisBloom。Python 断言关闭、CTest 选集为空、
  非正并发数或超时均报错。`SKIP_BUILD=1` 只适用于 `integration`、`soak`、`integration-and-soak`。
- Linux 运行器按任务回收派生进程。失败时打印子任务日志并保留本机临时目录，托管 runner 销毁后只能查看已打印部分。
  Redis 的两个运行时任务共享模块缓存，仅集成任务负责写入。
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
# 1. 全量 Docker CI（默认依次运行 Dockerfile.redis7 与 Dockerfile.valkey9）
SOAK_DURATION_SEC=30 bash ci/run_all_envs.sh

# 2. 单独运行 Redis 7 或 Valkey 9（可替换 BASE_IMAGE=valkey/valkey:9.1.1）
ENVS=redis7 SOAK_DURATION_SEC=30 bash ci/run_all_envs.sh
ENVS=valkey9 SOAK_DURATION_SEC=30 bash ci/run_all_envs.sh
docker build --build-arg BASE_IMAGE=valkey/valkey:9.1.1 -f Dockerfile.valkey9 -t gemini-module:valkey91 .
docker run --rm -e SOAK_DURATION_SEC=30 gemini-module:valkey91

# 3. 本地 macOS Release + Normal / ASan GTest
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target all gemini_tests -j"$(sysctl -n hw.ncpu)"
bash ci/run_ctest.sh build

cmake -B build_asan -G Ninja -DENABLE_ASAN=ON -DENABLE_UBSAN=ON -DCMAKE_CXX_FLAGS_RELEASE="-O1 -DNDEBUG"
cmake --build build_asan --target gemini_tests -j"$(sysctl -n hw.ncpu)"
ASAN_OPTIONS=detect_container_overflow=0 bash ci/run_ctest.sh build_asan
```

---

## 3. Release 流水线详解（`.github/workflows/release.yml`）

- **触发方式**：确保根目录 `CMakeLists.txt` 的 `project(gemini_modules VERSION X.Y.Z ...)` 与 tag 一致后推送 `v*` 标签：
  ```bash
  git tag -a v1.5.0 -m "Release v1.5.0: ..."
  git push origin v1.5.0
  ```
- **手动演练** 在 Actions → Release → Run workflow 选择分支。流程使用 `v<项目版本>-dry-run` 打包，运行只读的 `dry-run` 任务下载并检查三个归档和 SHA256 校验和。演练不会创建标签或发布 Release。
- **preflight** 只校验一次版本号，去掉标签的 `v` 前缀与预发布后缀后须与 CMake 版本相同。校验失败会跳过全部 CI 和打包。
- **ci** 复用同一提交的 `ci.yml`，失败或取消时跳过构建和发布。
- **build-artifacts**（3 平台矩阵并行，`fail-fast: false`，macOS 静态链接 OpenSSL）：

| Runner | 产物名 | 打包内容 |
| --- | --- | --- |
| `ubuntu-22.04` | `gemini-module-<tag>-linux-x86_64.tar.gz` | `gemini_bloom.so`、`gemini_json.so`、`gemini_search.so`、`gemini_bitmap.so`、`gemini_timeseries.so`、`gemini_graph.so`、`gemini_ratelimit.so`、`gemini_queue.so`、`LICENSE`、`README.md`、`CHANGELOG.md` |
| `ubuntu-22.04-arm` | `gemini-module-<tag>-linux-arm64.tar.gz` | 同上 |
| `macos-15` | `gemini-module-<tag>-darwin-arm64.tar.gz` | 同上 |

- **标签推送专用的 `publish-release`**：等待三平台全部构建成功后，核对三个归档可读并生成、校验 `SHA256SUMS.txt`，通过 `softprops/action-gh-release@v3.0.6` 自动创建/更新对应标签的 GitHub Release。

---

## 4. 不在 Actions 自动运行范围的本地脚本

以下重负载或按需脚本需在本地手动触发，不纳入每次 push 的 Actions CI：
- `ci/run_full_soak.sh`：全栈 6 模块长稳压测（6 档规模 / 8 种故障画像）。
- `ci/bitmap_heavy_soak_test.py`：2 GB / 30 分钟 `gemini-bitmap` 重载专项压测。
- `ci/cross_engine_migrate_test.py`：跨引擎 `Redis 7.2.11 → Valkey 9` RDB 升级与实时 `PSYNC` 专项验证。
- `ci/head_to_head_bench.py` & `ci/gen_bench_charts.py`：与 Valkey Bundle / RedisBloom / Redis Native / Redis Stack 的容器对标基准与图表生成。
- `ci/run_benchmarks.sh` & `ci/search_cluster_bench.py`：C++ 微基准与集群扩展性基准。

---

## 5. 已知平台特性与 CI 避坑记录

1. **macOS Runner 版本**：GitHub 已下线 `macos-14`，统一使用 `macos-15`；Xcode 16.4 libc++ 尚未支持浮点 `std::from_chars`，`gemini-json` 通过模板 SFINAE 回退至 `std::strtod` 并以 `std::isfinite` 区分溢出与次正规数下溢。
2. **macOS ASan + Homebrew GTest**：Homebrew 预编译的 `libgtest.a` 未带 ASan 插桩，需在 macOS ASan 步骤设置 `ASAN_OPTIONS=detect_container_overflow=0` 避免 `GTestIsInitialized()` 误报。
3. **Ubuntu 22.04 GCC 11 TSan**：GCC 11 `libtsan` 未拦截 glibc 2.35 的 `pthread_cond_clockwait`，测试中对条件变量超时等待统一使用 `wait_until(system_clock::now() + ...)`（走 `pthread_cond_timedwait`）避免误报。
4. **`redis-py` 8.x 协议默认值**：`pip install redis` 可能拉取默认启用 RESP3 的版本，依赖 RESP2 列表返回格式的测试脚本（如 `ci/search_cluster_soak_test.py`）需显式传入 `protocol=2`。
5. **Valkey 9 配置校验**：Valkey 9 禁止空 `--dbfilename ""`，所有测试脚手架需指定非空文件名（配合 `--save ""` 禁用自动快照）。
6. **费用说明**：公开仓库完全免费；若转为私有仓库，免费账号每月含 2,000 分钟额度，且 macOS runner 按 **10×** 计费（额度用尽自动停止，不会默认扣费）。
