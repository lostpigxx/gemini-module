# GitHub Actions CI/CD 规则与说明

本文档说明 `gemini-module` 仓库在 GitHub Actions 上配置的全部自动化流水线规则、各 Job 与本地测试脚本的映射关系，以及发版与排障注意事项。

---

## 1. Workflow 总览

| Workflow 文件 | 名称 | 触发条件 | 并发策略 | 作用 |
| --- | --- | --- | --- | --- |
| `.github/workflows/ci.yml` | **CI** | `push` 到 `main`、`pull_request` 到 `main` | 同一分支重复推送自动取消旧任务（`cancel-in-progress: true`） | 多平台编译、单元测试（Normal/ASan/UBSan/TSan）、集成/兼容/Cluster/Chaos/Soak 全量回归 |
| `.github/workflows/release.yml` | **Release** | `push` 任意 `v*` 标签（如 `v1.3.0`） | 默认并行 | 三平台 Release 打包、生成 `SHA256SUMS.txt` 并自动发布 GitHub Release |

> 注：`ci.yml` 故意不监听 `tags: ["v*"]`，避免推送 `main` 与打版本标签时对同一个 commit 重复跑两次 CI。

---

## 2. CI 流水线详解（`.github/workflows/ci.yml`）

`CI` 包含 3 个并行 Job：

### 2.1 `linux-redis7` — `Linux (Ubuntu 22.04, Redis 7.2.11)`
- **运行环境**：`ubuntu-22.04`（x86_64），超时 `25 分钟`。
- **依赖缓存**：使用 `actions/cache@v4` 缓存从 `deps/redis-7.2.11.tar.gz` 与 `deps/redisbloom-2.6.25.tar.gz` 编译出的 `/opt/gemini-ci-deps`（含 `redis-server`、`redis-cli`、`/opt/redisbloom.so`）。
- **执行入口**：
  ```bash
  SOAK_DURATION_SEC=30 JSON_SOAK_DURATION_SEC=30 \
  SEARCH_SOAK_DURATION_SEC=30 CLUSTER_SOAK_DURATION_SEC=30 \
  bash ci/run_tests.sh
  ```
- **覆盖内容（共 28 项任务）**：
  - Stage 1：编译 `redis_bloom.so`、`redis_json.so`、`redis_search.so`；并行跑 Normal GTest、ASan GTest、TSan 并发单测（`search_executor_test` + `cluster_rpc_test`）。
  - Stage 2：7 组 Tcl 集成测试、4 组 RedisBloom 兼容与双向 RDB 迁移（RESP2/RESP3）、7 组 Python 集成测试（`sdk_compat`、`search_eviction_oom`、`search_ha_multimodule`、`json_cluster`、`cluster_test`、`linux_combined_chaos`、`search_p0_regression`）、7 组轻量 Soak（各 30s）。
- **本地等价命令**：
  ```bash
  ENVS=redis7 SOAK_DURATION_SEC=30 bash ci/run_all_envs.sh
  # 或直接运行 Dockerfile.redis7
  docker build -f Dockerfile.redis7 -t gemini-module:redis7 .
  docker run --rm -e SOAK_DURATION_SEC=30 gemini-module:redis7
  ```

### 2.2 `linux-valkey9` — `Linux (Valkey 9.0.5)`
- **运行环境**：`ubuntu-22.04` 宿主机 + `valkey/valkey:9.0.5` 官方容器（Debian 13 / GCC 14.2），超时 `25 分钟`。
- **执行入口**：与 `linux-redis7` 相同，直接调用 `bash ci/run_tests.sh`（Soak 均设为 30s）。
- **覆盖内容（共 24 项任务）**：由于容器内不含 `/opt/redisbloom.so`，自动跳过 4 组 RedisBloom 对照任务，其余 Normal/ASan/TSan GTest + 7 组 Tcl + 7 组 Python 单机/Cluster/Chaos + 7 组 Soak 全部执行。
- **本地等价命令**：
  ```bash
  ENVS=valkey9 SOAK_DURATION_SEC=30 bash ci/run_all_envs.sh
  # 测试 Valkey 9.1：
  docker build --build-arg BASE_IMAGE=valkey/valkey:9.1 -f Dockerfile.valkey9 -t gemini-module:valkey91 .
  docker run --rm -e SOAK_DURATION_SEC=30 gemini-module:valkey91
  ```

### 2.3 `macos-arm64` — `macOS (arm64, GTest Normal + ASan)`
- **运行环境**：`macos-15`（Apple Silicon / Xcode 16.4），超时 `20 分钟`。
- **执行内容**：无独立 `.sh` 脚本，直接在 `ci.yml` 中运行：
  1. `brew install googletest`
  2. Release 编译 3 个 `.so` 并执行 Normal GTest（`bloom_test`、`json_test`、`search_test`）。
  3. 在 `ASAN_OPTIONS=detect_container_overflow=0` 环境下编译并执行 ASan + UBSan GTest。
- **本地等价命令**：
  ```bash
  cmake -B build -DCMAKE_BUILD_TYPE=Release
  cmake --build build --target redis_bloom redis_json redis_search bloom_test json_test search_test -j$(sysctl -n hw.ncpu)

  cmake -B build_asan -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
  ASAN_OPTIONS=detect_container_overflow=0 cmake --build build_asan --target bloom_test json_test search_test -j$(sysctl -n hw.ncpu)
  ```

---

## 3. Release 流水线详解（`.github/workflows/release.yml`）

- **触发方式**：推送 `v*` 标签，例如：
  ```bash
  git tag -a v1.3.0 -m "Release v1.3.0: ..."
  git push origin v1.3.0
  ```
- **Job 1 — `build-artifacts`**（3 平台矩阵并行，`fail-fast: false`）：

| Runner | 产物名 | 打包内容 |
| --- | --- | --- |
| `ubuntu-22.04` | `gemini-module-<tag>-linux-x86_64.tar.gz` | `redis_bloom.so`、`redis_json.so`、`redis_search.so`、`LICENSE`、`README.md`、`CHANGELOG.md` |
| `ubuntu-22.04-arm` | `gemini-module-<tag>-linux-arm64.tar.gz` | 同上 |
| `macos-15` | `gemini-module-<tag>-darwin-arm64.tar.gz` | 同上 |

- **Job 2 — `publish-release`**：等待三平台全部构建成功后，下载产物生成 `SHA256SUMS.txt`，通过 `softprops/action-gh-release@v2` 自动创建/更新对应标签的 GitHub Release。

---

## 4. 不在 Actions 自动运行范围的本地脚本

以下重负载或按需脚本需在本地手动触发，不纳入每次 push 的 Actions CI：
- `ci/run_full_soak.sh`：全栈三模块长稳压测（5 档规模 / 8 种故障画像）。
- `ci/head_to_head_bench.py` & `ci/gen_bench_charts.py`：与 Valkey Bundle / RedisBloom / Redis Stack 的容器对标基准与图表生成。
- `ci/run_benchmarks.sh` & `ci/search_cluster_bench.py`：C++ 微基准与集群扩展性基准。

---

## 5. 已知平台特性与 CI 避坑记录

1. **macOS Runner 版本**：GitHub 已下线 `macos-14`，统一使用 `macos-15`；Xcode 16.4 libc++ 尚未支持浮点 `std::from_chars`，`gemini-json` 通过模板 SFINAE 回退至 `std::strtod` 并以 `std::isfinite` 区分溢出与次正规数下溢。
2. **macOS ASan + Homebrew GTest**：Homebrew 预编译的 `libgtest.a` 未带 ASan 插桩，需在 macOS ASan 步骤设置 `ASAN_OPTIONS=detect_container_overflow=0` 避免 `GTestIsInitialized()` 误报。
3. **Ubuntu 22.04 GCC 11 TSan**：GCC 11 `libtsan` 未拦截 glibc 2.35 的 `pthread_cond_clockwait`，测试中对条件变量超时等待统一使用 `wait_until(system_clock::now() + ...)`（走 `pthread_cond_timedwait`）避免误报。
4. **`redis-py` 8.x 协议默认值**：`pip install redis` 可能拉取默认启用 RESP3 的版本，依赖 RESP2 列表返回格式的测试脚本（如 `ci/search_cluster_soak_test.py`）需显式传入 `protocol=2`。
5. **Valkey 9 配置校验**：Valkey 9 禁止空 `--dbfilename ""`，所有测试脚手架需指定非空文件名（配合 `--save ""` 禁用自动快照）。
6. **费用说明**：公开仓库完全免费；若转为私有仓库，免费账号每月含 2,000 分钟额度，且 macOS runner 按 **10×** 计费（额度用尽自动停止，不会默认扣费）。
