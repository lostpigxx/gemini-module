# gemini-module

> **Release: `v1.1.0`** — Target: **Redis 7** (baseline Redis 7.2.11) · See [CHANGELOG.md](CHANGELOG.md) for release notes.

A collection of Redis 7 modules, built from scratch with C++20.

## Modules

### gemini-bloom — Probabilistic Data Structures

RedisBloom-family probabilistic data types, all served by a single `redis_bloom.so`:

| Type | RDB type name | Commands |
|---|---|---|
| Scalable Bloom Filter | `MBbloom--` (RedisBloom-compatible) | `BF.RESERVE`, `BF.ADD`, `BF.MADD`, `BF.INSERT`, `BF.EXISTS`, `BF.MEXISTS`, `BF.INFO`, `BF.CARD`, `BF.SCANDUMP`, `BF.LOADCHUNK` |
| Scaling Cuckoo Filter | `MBcuckoo-` (private) | `CF.RESERVE`, `CF.ADD`, `CF.ADDNX`, `CF.INSERT`, `CF.INSERTNX`, `CF.EXISTS`, `CF.MEXISTS`, `CF.DEL`, `CF.COUNT`, `CF.INFO`, `CF.SCANDUMP`, `CF.LOADCHUNK` |
| Count-Min Sketch | `MBcms----` (private) | `CMS.INITBYDIM`, `CMS.INITBYPROB`, `CMS.INCRBY`, `CMS.QUERY`, `CMS.MERGE`, `CMS.INFO` |
| Top-K (HeavyKeeper) | `MBtopk---` (private) | `TOPK.RESERVE`, `TOPK.ADD`, `TOPK.INCRBY`, `TOPK.QUERY`, `TOPK.COUNT`, `TOPK.LIST`, `TOPK.INFO` |
| T-Digest | `MBtdigest` (private) | `TDIGEST.CREATE`, `TDIGEST.ADD`, `TDIGEST.RESET`, `TDIGEST.MERGE`, `TDIGEST.QUANTILE`, `TDIGEST.CDF`, `TDIGEST.RANK`, `TDIGEST.REVRANK`, `TDIGEST.BYRANK`, `TDIGEST.BYREVRANK`, `TDIGEST.TRIMMED_MEAN`, `TDIGEST.MIN`, `TDIGEST.MAX`, `TDIGEST.INFO` |

Only the Bloom Filter shares RedisBloom's RDB type name and supports RDB-level migration to/from RedisBloom.
CF / CMS / Top-K / T-Digest are command-compatible but use private RDB formats. CMS / Top-K / T-Digest also
register a private `*.LOADCHUNK` command used only for AOF rewrite replay. See
[modules/gemini-bloom/DESIGN.md](modules/gemini-bloom/DESIGN.md) and
[doc/gemini-bloom/audit-and-optimization-plan.md](doc/gemini-bloom/audit-and-optimization-plan.md) for details.

### gemini-json — JSON Data Type

JSON data type with JSONPath-based operations, compatible with the RedisJSON command set:
`JSON.SET`, `JSON.GET`, `JSON.DEL`, `JSON.TYPE`, `JSON.CLEAR`, `JSON.TOGGLE`,
`JSON.ARRAPPEND`, `JSON.ARRINDEX`, `JSON.ARRINSERT`, `JSON.ARRLEN`, `JSON.ARRPOP`, `JSON.ARRTRIM`,
`JSON.STRAPPEND`, `JSON.STRLEN`, `JSON.NUMINCRBY`, `JSON.NUMMULTBY`,
`JSON.OBJKEYS`, `JSON.OBJLEN`, `JSON.MGET`, `JSON.MSET`, `JSON.MERGE`,
`JSON.DEBUG`, `JSON.RESP`, `JSON.FORGET`.

Key features: compact 24-byte `JsonValue` DOM with ≤21B inline SSO strings, 32-byte SKO `ObjEntry`, contiguous **Typed Numeric Arrays** (`int64_t[]`/`double[]`, 8 B/elem with transparent lazy boxing), ARM NEON / x86-64 SSE2 / SWAR SIMD parser & serializer, RFC 9535 JSONPath filter functions (`length`/`count`/`match`/`search`) with LRU path cache & precompiled regexes, dual-mode RDB (native binary + RedisJSON `COMPAT` text), Redis 7 KeySpecs, and keyspace notifications for `gemini-search` `ON JSON`.
Design doc: [modules/gemini-json/DESIGN.md](modules/gemini-json/DESIGN.md).

### gemini-search — Full-Text, Vector & Hybrid Search

Clean-room search engine targeting **Redis 7**, indexing Redis Hash (`ON HASH`) and JSON (`ON JSON`) documents.

Field types: `TEXT` (BM25 + WAND Top-K pruning, TFIDF/DISMAX/DOCSCORE scoring, English/French/German/Spanish stemming, UTF-8 CJK bigram + custom dictionary FMM segmentation, phonetic matching), `TAG` (`SEPARATOR`, `CASESENSITIVE`), `NUMERIC`, `VECTOR` (`FLAT` / thread-safe dense-ID `HNSW` with direct RDB graph persistence `encver 14`, ARM NEON / AVX2 SIMD kernels, `FLOAT32`/`FLOAT64`/`FLOAT16`/`BFLOAT16`, `QUANTIZATION SQ8` & 1-bit `BQ` with two-stage `RERANK FP16|SQ8` + `OVERSAMPLE` `encver 15`, and selectivity-aware **Adaptive Filtered HNSW**), `GEO` (0.5° spatial grid), `GEOSHAPE` (`FLAT`/`SPHERICAL`).

Query & indexing features: boolean combinations (`DIALECT 1/2`), prefix / suffix / infix / fuzzy / optional terms, synonyms, exact phrase with `SLOP` / `INORDER`, `ismissing(@f)` / `isempty(@f)`, numeric ranges, `GEOFILTER`, KNN (`EF_RUNTIME`, `OVERSAMPLE`, `AS`), `VECTOR_RANGE`, **`FT.HYBRID` (BM25 + Vector RRF/LINEAR fusion)**, per-index fine-grained `shared_mutex` + full-path non-blocking async offload (`FT.SEARCH`, `FT.HYBRID`, `FT.AGGREGATE` via `RedisModule_BlockClient`), timer-driven **background incremental indexing** (`FT.CREATE` via `RedisModule_CreateTimer` + `RedisModule_ScanCursor`, `FT.INFO` `indexing`/`percent_indexed`), `HIGHLIGHT` / `SUMMARIZE`, `SORTBY` / `LIMIT 0 0` / `RETURN AS` / `WITHPAYLOADS` / `WITHSORTKEYS` / `EXPLAINSCORE`, full Master-Replica `PSYNC` replication, and **Redis Cluster Distributed Scatter-Gather (Phases 66–72)** (automatic Cluster Bus topology discovery, binary TCP RPC with optional `CLUSTER_AUTH_TOKEN` HMAC-SHA256 mutual auth & inflight quotas, two-step DDL broadcast/rollback & `aux_save2` v2 persistence + SchemaSync self-healing, `FT.SEARCH` Query-Then-Fetch + $M$-way merger, `FT.HYBRID` global fusion + optional 2-Phase BM25 DFS, `FT.AGGREGATE` two-phase Map-Reduce across all 12 reducers + cross-node `FT.CURSOR`, live `MIGRATE` dedup, and slot-aware Master-Replica failover).

| Category | Commands |
|---|---|
| Index management | `FT.CREATE`, `FT.ALTER`, `FT.DROPINDEX` (`DD`), `FT.INFO`, `FT._LIST`, `FT.ALIASADD`, `FT.ALIASUPDATE`, `FT.ALIASDEL`, `FT.TAGVALS` |
| Documents (legacy) | `FT.ADD` (`PAYLOAD`), `FT.DEL` |
| Query | `FT.SEARCH`, `FT.HYBRID`, `FT.AGGREGATE` (multi-key `SORTBY MAX`, KNN, rich `APPLY` functions), `FT.CURSOR`, `FT.EXPLAIN`, `FT.EXPLAINCLI`, `FT.PROFILE` |
| Autocomplete | `FT.SUGADD`, `FT.SUGGET`, `FT.SUGDEL`, `FT.SUGLEN` |
| Spellcheck / dictionaries / synonyms | `FT.SPELLCHECK`, `FT.DICTADD`, `FT.DICTDEL`, `FT.DICTDUMP`, `FT.SYNUPDATE`, `FT.SYNDUMP` |
| Configuration / debug | `FT.CONFIG` (`ON_TIMEOUT`, `MAXSEARCHRESULTS`, `ASYNC_MIN_DOCS`, `BG_INDEX_MIN_KEYS`, `CLUSTER_*`, ...), `FT._DEBUG` (`CLUSTER [PING]`) |

Design doc: [modules/gemini-search/DESIGN.md](modules/gemini-search/DESIGN.md). Roadmaps & plans:
[Project Roadmap](doc/roadmap.md),
[v1.1 Plan](doc/v1.1-development-plan.md) (P62–65),
[Cluster Scatter-Gather RFC](doc/gemini-search/cluster-scatter-gather-design.md) (P66–72),
[v1](doc/gemini-search/development-plan.md) (P0–12),
[v2](doc/gemini-search/development-plan-v2.md) (P13–26),
[v3](doc/gemini-search/development-plan-v3.md) (P27–31),
[v4](doc/gemini-search/development-plan-v4.md) (P32–35),
[v5](doc/gemini-search/development-plan-v5.md) (P37–41),
[v6](doc/gemini-search/development-plan-v6.md) (P42–46),
[v7](doc/gemini-search/development-plan-v7.md) (P47–51),
[v8](doc/gemini-search/development-plan-v8.md) (P52–54),
[v9](doc/gemini-search/development-plan-v9.md) (P55–58),
[audit & v10](doc/gemini-search/audit-and-optimization-plan.md) (P59–61).

## Project Structure

```
gemini-module/
├── CMakeLists.txt              # Umbrella project
├── Dockerfile.redis7           # Offline Redis 7.2.11 CI image
├── ci/                         # Parallel CI runner, SDK compat, Cluster, Soak & Benchmark scripts
├── include/                    # Shared headers (redismodule.h, test mocks)
├── modules/
│   ├── gemini-bloom/           # Bloom / CF / CMS / Top-K / T-Digest module
│   ├── gemini-json/            # JSON module
│   └── gemini-search/          # Full-text, Vector & Hybrid search module
└── doc/                        # Architecture roadmaps and development plans
```

## Build

Requires CMake 3.14+ and a C++20 compiler.

```bash
cmake -B build
cmake --build build -j$(nproc)
```

Output files:

| Module | Shared Library |
|--------|---------------|
| gemini-bloom | `build/redis_bloom.so` |
| gemini-json | `build/redis_json.so` |
| gemini-search | `build/redis_search.so` |

### Sanitizers (ASan / UBSan / TSan)

```bash
# AddressSanitizer + UndefinedBehaviorSanitizer
cmake -B build_asan -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
cmake --build build_asan -j$(nproc)

# ThreadSanitizer (mutually exclusive with ENABLE_ASAN)
cmake -B build_tsan -DENABLE_TSAN=ON
cmake --build build_tsan -j$(nproc)
```

## Load Modules

```bash
# Load a single module
redis-server --loadmodule ./build/redis_bloom.so

# Load multiple modules
redis-server \
  --loadmodule ./build/redis_bloom.so \
  --loadmodule ./build/redis_json.so \
  --loadmodule ./build/redis_search.so
```

## Run Tests

### Unit Tests (Google Test)

```bash
# Build and run all tests for a specific module
cmake --build build --target bloom_test
cmake --build build --target json_test
cmake --build build --target search_test
```

If GTest is not in a standard path:

```bash
cmake -B build -DGTest_DIR=/opt/homebrew/lib/cmake/GTest
```

### Integration Tests (TCL)

Requires a `redis-server` binary in `$PATH`:

```bash
# gemini-bloom
tclsh modules/gemini-bloom/tests/tcl/bloom_test.tcl ./build/redis_bloom.so

# gemini-bloom Cuckoo Filter / Count-Min Sketch / Top-K / T-Digest
tclsh modules/gemini-bloom/tests/tcl/cf_test.tcl ./build/redis_bloom.so
tclsh modules/gemini-bloom/tests/tcl/cms_test.tcl ./build/redis_bloom.so
tclsh modules/gemini-bloom/tests/tcl/topk_test.tcl ./build/redis_bloom.so
tclsh modules/gemini-bloom/tests/tcl/tdigest_test.tcl ./build/redis_bloom.so

# gemini-json
tclsh modules/gemini-json/tests/tcl/json_test.tcl ./build/redis_json.so

# gemini-search
tclsh modules/gemini-search/tests/tcl/search_test.tcl ./build/redis_search.so
```

### Benchmarks

```bash
# Run Release benchmarks for all 3 modules (bloom_bench / json_bench / search_bench)
bash ci/run_benchmarks.sh
bash ci/run_benchmarks.sh --out bench_report.md bloom json search

# Cluster vs Standalone benchmark for gemini-search (15k docs, 128d HNSW, QTF bandwidth)
python3 ci/search_cluster_bench.py ./build/redis_search.so
```

## Soak Tests（长稳压测体系）

项目提供**两层**长稳测试：
1. **轻量级单模块 / Cluster Soak（`ci/*_soak_test.py`）**：已集成在 `ci/run_tests.sh` Stage 2 中，随 Docker CI 自动并行运行（30s–300s）。
2. **全栈长稳框架（[ci/soak_full/](ci/soak_full/)）**：同时加载 `redis_json.so`、`redis_bloom.so`、`redis_search.so` 三个模块，独立于 `ci/run_tests.sh` 手动或定时触发（设计文档见 [doc/soak/full-stack-soak-design.md](doc/soak/full-stack-soak-design.md)）。

### 1. 轻量级 Soak（单模块 / Cluster，含在 CI 中）

| 脚本 | 覆盖范围 | 环境变量 / 默认时长 | 独立运行方式 |
|---|---|---|---|
| `ci/bloom_soak_test.py` | `BF`/`CF`/`CMS`/`TOPK`/`TDIGEST` 随机操作、不变量与内存稳定性 | `SOAK_DURATION_SEC`（默认 `300`）、`RESP_PROTOCOL=2\|3` | `SOAK_DURATION_SEC=60 python3 ci/bloom_soak_test.py ./build/redis_bloom.so` |
| `ci/json_soak_test.py` | `JSON.*` 全命令、路径、RDB/内存一致性 | `SOAK_DURATION_SEC`（默认 `30`）、`RESP_PROTOCOL=2\|3` | `SOAK_DURATION_SEC=30 python3 ci/json_soak_test.py ./build/redis_json.so` |
| `ci/search_soak_test.py` | `FT.*` 索引/查询/聚合/游标/向量不变量 | `SOAK_DURATION_SEC`（默认 `60`）、`RESP_PROTOCOL=2\|3` | `SOAK_DURATION_SEC=60 python3 ci/search_soak_test.py ./build/redis_search.so` |
| `ci/search_cluster_soak_test.py` | 3 节点 Cluster 混合读写、分布式查询、跨节点游标与 `MIGRATE` | `SOAK_DURATION_SEC`（默认 `30`） | `SOAK_DURATION_SEC=30 python3 ci/search_cluster_soak_test.py ./build/redis_json.so ./build/redis_search.so` |

### 2. 全栈长稳框架（`ci/soak_full/`）

通过**正交双轴参数** `--mode`（规模/时长）与 `--profile`（定向压测场景）驱动，需本机安装 `redis-server` 与 Python `redis` 包。

#### 规模预设（`--mode`）

| Mode | maxmemory | 时长 | Workers（主 + 备） | 初始数据规模 | 用途 |
|---|---|---|---|---|---|
| `smoke` | 128 MB | ~90s（1 轮） | 4 + 2 | ~640 keys | 本地快速端到端验证 |
| `mini` | 1 GB | 1h | 8 + 2 | ~25.5k keys | PR 门禁 / ASan 专项验证 |
| `4g1h` | 4 GB | 1h | 16 + 4 | ~101k keys | 快速 4GB 满载验收 |
| `full` | 4 GB | 24h | 16 + 4 | ~101k keys | Nightly 全栈长稳（默认） |
| `marathon` | 4 GB | 72h | 16 + 4 | ~101k keys | 发版前极限长稳 |

#### 定向场景（`--profile`）

| Profile | 拓扑 | 覆盖重点 |
|---|---|---|
| `default` | 1 主 1 备 | 全栈均衡读写 + 过期（P2）/ 8 种淘汰策略（P3）/ 持久化（P4）/ 复制（P5）/ 切主（P6）/ 管理命令（P7）/ 碎片整理（P8） |
| `crash-recovery` | 1 主 1 备 | `WAIT 1` 持久化屏障 + 随机 `kill -9` 主库 AOF 恢复（PS6）、旧主 `kill -9` 升备并重连同步（FO3）、截断 AOF 启动容错（PS7） |
| `cluster-failover` | 3 主 3 从 Cluster | 并发读写 + 过期/淘汰叠加 live slot `MIGRATE`、单分片 `kill -9` Failover、单分片短暂不可达（`CLUSTERDOWN` 自愈）、跨分片 `FT.SEARCH` / `FT.AGGREGATE` / `FT.HYBRID` / 跨节点 `FT.CURSOR` |
| `asan-concurrency` | 1 主 1 备（ASan/UBSan/TSan） | 自动探测 `.so` 并预加载 Sanitizer 运行时；覆盖 `CLIENT KILL` 强杀在途 `BlockClient`/`SearchExecutor`（AD12）、`lazyfree` bio 并发释放（`UNLINK`/`EXPIRE`/`FLUSHDB ASYNC` + `BGSAVE`）、`FT.ALTER`/`FT.DROPINDEX DD` 与在途异步查询/游标竞态、`activedefrag`/`MEMORY PURGE` 并发 |
| `extreme-hnsw` | 1 主 1 备 | HNSW 高频删插与 `recall@10` / 内存退化校验（非 smoke 自动 `dim=128`）、256MB Bloom + 4MB JSON 大 Key 延迟毛刺（`UNLINK`/过期/`BGSAVE`/`BGREWRITEAOF`）、128 层深嵌套与数值边界、Zipf 热点流量（TopK / `volatile-lfu` 保留率）、高频 DDL（`FT.CREATE` initial scan 并发写删 + `FT.ALTER` + `FT.DROPINDEX DD`） |
| `tx-script-edge` | 1 主 1 备 | 跨 DB 隔离（DB 1 `FLUSHDB ASYNC`、`MOVE`/`RENAME`/`RESTORE ABSTTL`）、`MULTI/EXEC` 三模块原子批处理 + E8 `PEXPIRE 1` + `WATCH` 冲突回滚、Lua `EVAL` & Redis 7 `FUNCTION`（`FCALL`）effects 复制、`MODULE UNLOAD` 拒绝保护与 `COMMAND INFO` flags 审计（§11 Q6） |
| `quantized-search` | 1 主 1 备 | `SQ8` & 1-bit `BQ` + 两阶段 `RERANK SQ8` + `OVERSAMPLE` + `BGSAVE`/备库一致性、Adaptive Filtered HNSW（低/中/高选择率）+ `VECTOR_RANGE`、`GEOSHAPE`（`FLAT`/`SPHERICAL WITHIN`）+ CJK 自定义词典 + `ismissing()` + `FILTER` 表达式索引、`FT.HYBRID`（`RRF`/`LINEAR`）+ 5-Reducer `FT.AGGREGATE` |
| `rdb-fuzz-upgrade` | 1 主 1 备（推荐 ASan） | 全 6 种模块数据类型 `DUMP`/`RESTORE` 畸形/截断 Fuzz、真实 `dump.rdb` 多切点截断冷启容错、跨版本（`--prev-build-dir`）RDB 升级加载校验（PS9） |

#### 启动示例

```bash
# 基本用法（脚本会在缺失 .so 时自动编译 build/）
ci/run_full_soak.sh [smoke|mini|4g1h|full|marathon] [--profile <name>] [extra args...]

# 1. 各 Profile 本地快速冒烟（~15-60s，128MB）
ci/run_full_soak.sh smoke                              # 默认全栈综合 soak（P2..P8）
ci/run_full_soak.sh smoke --profile crash-recovery     # kill -9 崩溃恢复
ci/run_full_soak.sh smoke --profile cluster-failover   # 3主3从 Cluster 故障迁移
ci/run_full_soak.sh smoke --profile asan-concurrency   # 并发与 UAF 竞态
ci/run_full_soak.sh smoke --profile extreme-hnsw       # 极端数据形态与 HNSW 删插
ci/run_full_soak.sh smoke --profile tx-script-edge     # 跨 DB / 事务 / Lua & FUNCTION 复制 / Flags 审计
ci/run_full_soak.sh smoke --profile quantized-search   # SQ8/BQ 量化向量 / GEOSHAPE / CJK / HYBRID
ci/run_full_soak.sh smoke --profile rdb-fuzz-upgrade   # RDB 截断 Fuzz + 跨版本升级（可加 --prev-build-dir）

# 2. 真实 ASan+UBSan / TSan 并发与 RDB Fuzz 压测（自动探测并注入 DYLD_INSERT_LIBRARIES / LD_PRELOAD）
cmake -B build_asan -DENABLE_ASAN=ON -DENABLE_UBSAN=ON && cmake --build build_asan --target redis_bloom redis_json redis_search -j$(nproc)
BUILD_DIR=build_asan ci/run_full_soak.sh mini --profile asan-concurrency --duration 180 --steady-sec 15 --phase-sec 18
BUILD_DIR=build_asan ci/run_full_soak.sh smoke --profile rdb-fuzz-upgrade

cmake -B build_tsan -DENABLE_TSAN=ON && cmake --build build_tsan --target redis_bloom redis_json redis_search -j$(nproc)
BUILD_DIR=build_tsan ci/run_full_soak.sh smoke --profile asan-concurrency

# 3. 高密度 4GB 极端 HNSW / 大 Key 压测（10.1 万 key / 1 万 dim-128 向量 / 256MB Bloom + 4MB JSON）
ci/run_full_soak.sh 4g1h --profile extreme-hnsw --duration 300 --steady-sec 20 --phase-sec 30

# 4. 完整中长时 / 24h / 72h 压测
ci/run_full_soak.sh mini --profile cluster-failover --seed 12345 --keep-on-fail
ci/run_full_soak.sh 4g1h
ci/run_full_soak.sh full --maxmemory-mb 4096 --duration 86400

# 5. 直接通过 Python 模块入口运行
python3 -m ci.soak_full.orchestrator --mode smoke --profile extreme-hnsw --build-dir build
```

#### 常用参数与产物

- `--seed <int>`：固定随机种子以便复现；`--duration <sec>` / `--steady-sec <sec>` / `--phase-sec <sec>` / `--maxmemory-mb <mb>` / `--workers <n>` / `--replica-readers <n>` / `--phases <list>`：覆盖预设参数；`--sanitizer <auto|none|asan|tsan>`：控制 Sanitizer 运行时注入；`--keep-on-fail`：失败时保留 Redis 工作目录与日志供排查。
- 每次运行结束后会在 `soak_reports/<mode>_<profile>_<timestamp>/` 生成 `report.md`、`metrics.csv`、`metrics.sqlite`（失败时额外输出 `op_journal_tail.log`、`failure_info_snapshot.json` 与各节点日志尾部）。

## CI 与验证脚本总览（`ci/`）

Docker CI 统一面向 **Redis 7**（离线构建，支持无外网环境；`ci/run_tests.sh` 在 Stage 1 完成 Normal + ASan 并行编译与 GTest，Stage 2 并行运行全部 **22 个**集成/兼容/Cluster/Soak 任务，60s soak 配置下约 60 秒完成）：

| 环境 | Redis | RedisBloom | Dockerfile |
|---|---|---|---|
| redis7 | 7.2.11 | 2.6.25 | `Dockerfile.redis7` |

### `ci/` 目录脚本清单

| 脚本 / 目录 | 类别 | 说明 | 独立运行方式 |
|---|---|---|---|
| `ci/run_all_envs.sh` | 一键 Docker CI | 构建 `Dockerfile.redis7` 镜像并执行容器内全量 `ci/run_tests.sh` | `bash ci/run_all_envs.sh`（可传 `SOAK_DURATION_SEC=30`） |
| `ci/run_tests.sh` | 主 CI 编排 | Stage 1（Normal + ASan 编译与 GTest）+ Stage 2（22 个并行任务） | 容器内自动执行；本机也可 `BUILD_DIR=build bash ci/run_tests.sh`（需 `/opt/redisbloom.so`） |
| `ci/bloom_compat_test.py` | 行为兼容对拍 | 同启 `gemini-bloom` 与 RedisBloom 2.6.25，逐命令对比 `BF.*` 返回值（RESP3/RESP2） | `python3 ci/bloom_compat_test.py ./build/redis_bloom.so /opt/redisbloom.so` |
| `ci/bloom_migrate_test.py` | RDB 双向迁移 | 4 方向 RDB 迁入迁出（RB↔GB、同构、多跳链式）校验 `BF.EXISTS` 一致性 | `python3 ci/bloom_migrate_test.py ./build/redis_bloom.so /opt/redisbloom.so` |
| `ci/sdk_compat_test.py` | SDK 端到端 | 使用 `redis-py` 高层 API 端到端验证三模块（RESP2 & RESP3） | `python3 ci/sdk_compat_test.py ./build/redis_bloom.so ./build/redis_json.so ./build/redis_search.so` |
| `ci/cluster_test.py` | Cluster 集成 | 9 阶段 Redis 7 Cluster：路由/`MOVED`/`CROSSSLOT`/6 类型 `MIGRATE`、Search Phases 66–71（RPC、DDL 回滚/自愈、3k 文档黄金对拍、`FT.HYBRID`/DFS、`FT.AGGREGATE` 全 12 Reducer + 跨节点游标、500-slot `MIGRATE`、6 节点 `SIGKILL` Failover、`CLUSTER_AUTH_TOKEN`） | `python3 ci/cluster_test.py ./build/redis_bloom.so ./build/redis_json.so ./build/redis_search.so` |
| `ci/*_soak_test.py` | 轻量 Soak | `bloom_soak_test.py`、`json_soak_test.py`、`search_soak_test.py`、`search_cluster_soak_test.py`（见上文 Soak 章节） | 见上文 Soak 表格 |
| `ci/run_full_soak.sh` + `ci/soak_full/` | 全栈 Soak | 独立三模块全栈长稳与 5 个定向 Profile（不在 `run_tests.sh` 中自动运行） | `ci/run_full_soak.sh <mode> [--profile <name>]` |
| `ci/run_benchmarks.sh` | 模块微基准 | 编译并运行 `bloom_bench` / `json_bench` / `search_bench`，支持输出 Markdown 报告 | `bash ci/run_benchmarks.sh [--out report.md]` |
| `ci/search_cluster_bench.py` | Cluster 基准 | 15k 文档 / 128d HNSW 单机 vs 3 节点 Cluster 吞吐、协调延迟与 QTF 带宽基准 | `python3 ci/search_cluster_bench.py ./build/redis_search.so` |

### 运行 Redis 7 Docker CI

```bash
# 构建并运行全量 CI（默认 bloom 300s / json 30s / search 60s / cluster-soak 30s）
docker build -f Dockerfile.redis7 -t gemini-module:redis7 .
docker run --rm gemini-module:redis7

# 缩短 CI 内轻量 soak 测试时间
docker run --rm \
  -e SOAK_DURATION_SEC=30 \
  -e JSON_SOAK_DURATION_SEC=30 \
  -e SEARCH_SOAK_DURATION_SEC=30 \
  -e CLUSTER_SOAK_DURATION_SEC=30 \
  gemini-module:redis7

# 或通过脚本一键构建并运行
SOAK_DURATION_SEC=30 bash ci/run_all_envs.sh
```

### 离线构建

所有外部依赖源码以 tarball 形式存放在 `deps/` 目录中，Dockerfile 从本地文件解压编译，支持纯离线构建（无外网内网环境）。
