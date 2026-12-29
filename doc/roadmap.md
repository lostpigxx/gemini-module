# gemini-module Post-v1.0.0 演进规划（Roadmap）

> 当前主线以 [Valkey 9.1.5](../README.md) 为基线。各模块的发布准备进度见[统一跟踪表](release-readiness.md)。下文中的旧版本仅用于说明当时的设计或验收环境。

> 历史版本从 **`v1.0.0`**（2026-11-26）到 **`v1.5.2`**（2026-12-10，Redis 7.2.11 & Valkey 9.0.5 / 9.1.1，C++20 Clean-room）
>
> 当时的六个模块包括 `gemini-bloom`（BF/CF/CMS/Top-K/T-Digest）、`gemini-json`、`gemini-search`、`gemini-bitmap`（64-bit Roaring Bitmap）、`gemini-timeseries`（Time Series）、`gemini-graph`（Bi-Temporal Property Graph）

---

## 一、v1.1 — 生产可用性与工程化闭环（✅ 已发布 `v1.1.0`，2026-11-28）

> 详细实施方案见 [v1.1-development-plan.md](./v1.1-development-plan.md)。以下条目（含提前交付的 Phases 66–72 Cluster Scatter-Gather 与深度安全加固）均已合入 `main` 并通过本地 macOS（Redis 7.2.11）及 Docker Redis 7.2.11 全量 22 项并行 CI 验证。

1. **✅ 工程化、CI 并行化与文档收口**
   - 清理 `.gitignore`（忽略 `build_*` 构建目录），新增 `.dockerignore` 并将 `ci/run_tests.sh` 改造为 22 任务全并行（全量 CI 从 ~6.5 min 降至 ~60s）。
   - 新增统一三模块 Benchmark 回归脚本 `ci/run_benchmarks.sh`（`bloom_bench` / `json_bench` / `search_bench`）。
   - 补齐 [modules/gemini-json/DESIGN.md](../modules/gemini-json/DESIGN.md) 设计文档。
2. **✅ `gemini-search` v1.1 核心能力升级（Phases 62–65）**
   - **P62 — HNSW 图结构直接 RDB 序列化（`encver 14`）**：持久化 `HnswIndex` 分层邻接表与量化向量数据，2k×768d 重启加载从 `~91 ms` 降至 `0.16 ms`（~550× 提速）。
   - **P63 — BQ 两阶段检索（Oversample & Rerank，`encver 15`）**：在保留 BQ 32× 压缩与超低延迟粗排的同时，支持可选 `RERANK FP16|SQ8` 与 `OVERSAMPLE`（索引级与查询级覆盖）。
   - **P64 — 后台增量异步建索引（Background Indexing）**：将 `FT.CREATE` 存量扫描改造为基于 Redis 7 Timer + ScanCursor 的时间片异步推进（`BG_INDEX_MIN_KEYS` / `BG_INDEX_BATCH_KEYS` / `BG_INDEX_TICK_MS`），并在 `FT.INFO` 中暴露 `indexing` 与 `percent_indexed`。
   - **P65 — 自适应 Filtered HNSW**：针对 `(@tag:{...} @ts:[...])=>[KNN ...]` 过滤联合检索，按过滤选择度动态切换暴力扫描（低选择度/小候选集）与零分配 epoch-bitset 连通性保持 Filtered HNSW 图遍历（中高选择度），兼容 `EF_RUNTIME` 与 BQ+FP16/SQ8 重排。
3. **✅ 主流客户端 SDK 端到端兼容性测试**
   - 新增 `ci/sdk_compat_test.py`，基于 `redis-py` 官方高层 API（`bf()` / `cf()` / `cms()` / `topk()` / `tdigest()`、`json()`、`ft()`）验证 RESP2 与 RESP3 返回值解析 100% 兼容，并修复 `FT.CREATE`/`ON HASH` 向量/`FT.AGGREGATE` 协议细节后接入 Docker CI。
4. **✅ 3 节点 Redis 7 Cluster 集成测试（提前完成）**
   - 新增 `ci/cluster_test.py` 并接入 Docker CI，验证多节点路由、`MOVED`、`CROSSSLOT` 以及全部 6 种模块类型（BF/CF/CMS/Top-K/T-Digest/JSON）的在线跨槽位 `MIGRATE`；补齐 `CMS.MERGE`/`TDIGEST.MERGE` 的 `"getkeys-api"` 支持。
5. **✅ `gemini-json` 紧凑数值数组 Typed Numeric Arrays（提前完成）**
   - 落地 [optimization-plan-v2.md](./gemini-json/optimization-plan-v2.md) Phase 9 方案 B：`int64_t[]`/`double[]` 连续存储（8 B/elem）+ 无损提升 + 按需惰性装箱，100k 整数数组 DOM 内存从 `3,367 KB` 降至 **`1,024 KB`（-69.6%）**。

---

## 二、v1.2 – v1.4 — 生产加固、Valkey 9 双兼容与新模块（✅ 已发布）

1. **✅ `v1.2.0`（2026-12-02）— `gemini-search` 协议对齐、内存纳管与高基数稳定性（Phases 73–75）**
   - 补齐 `LIMIT` 总命中数、`PARAMS` 变量替换、`WITHSCORES`/`FT.AGGREGATE`/`FT.INFO` 线协议对齐与 `RedisModule_Alloc` 内存统计；新增 OOM/驱逐与 HA 多模块同载验证套件。
2. **✅ `v1.3.0`（2026-12-05）— 生产就绪度清零、Valkey 9 双引擎兼容与性能跃升（Phases 76–79）**
   - 清零 [PRODUCTION_READINESS_AUDIT.md](./PRODUCTION_READINESS_AUDIT.md) 全部 P0/P1/P2 项（`fork()` AB-BA 死锁、`aof-use-rdb-preamble` 保护、全量 `RedisModule_Alloc`、Top-K `PSYNC` 确定性、T-Digest 重尾精度、原生 RESP3 Map、HNSW 在线墓碑压缩、运行时 CPUID AVX2/FMA 分发）。
   - 单 `.so` 双入口（`RedisModule_OnLoad` + `ValkeyModule_OnLoad`）原生兼容 **Redis 7.2.11** 与 **Valkey 9.0.5 / 9.1.1**，验证跨引擎 RDB 升级与实时 `PSYNC`；落地 Phase 78 性能与内存优化并产出可复现 Head-to-Head Benchmark 报告。
3. **✅ `v1.4.0`（2026-12-08）— 新模块 `gemini-bitmap`（`RB.*`）与 CI 提速**
   - 交付 Clean-room C++20 64-bit Adaptive Roaring Bitmap 模块（`gemini_bitmap.so`，29 条 `RB.*` 命令、32/64 位自适应、Array/Bitset/Run 三容器、ARM64 NEON & x86-64 运行时 CPUID AVX2 零物化 SIMD 集合分析、最小堆多路 `OR`/`XOR`、RDB/AOF/Cluster/ACL/`INFO GeminiBitmap` 与 2 GB 重载 Soak）。
   - GitHub Actions 作业并行化 + Ninja + ccache + GTest 共享静态库去重编译。

---

## 三、v1.5 — 生态补齐、运维标准化、AI Agent 图引擎与性能优化（✅ 已发布 `v1.5.0` / `v1.5.1` / `v1.5.2`）

1. **✅ 运维标准化与集群安全增强（Phase 80，已完成）**
   - 全 6 模块接入标准 `RedisModule_Register*Config` + `RedisModule_LoadConfigs`，支持原生 `CONFIG GET/SET` 与 `CONFIG REWRITE` 持久化，同时保持 `FT.CONFIG` 与传统模块加载参数兼容。
   - `gemini-search` Cluster RPC 新增非阻塞 OpenSSL TLS 1.2+ / mTLS 加密传输（`GeminiSearch.cluster-tls-*`），由 `ci/config_tls_test.py` 端到端验证。
   - 统一 6 模块动态库与 CMake 目标命名为 `gemini_*.so`，并引入自动生成的 `gemini_version.h` 统一暴露 `version` 与 `git_sha`。
2. **✅ `gemini-bitmap` 生态集成与对比基准（已完成）**
   - 接入 `ci/head_to_head_bench.py --only-bitmap`（对比 Redis 原生 `SETBIT`/`BITOP`/`BITCOUNT` 并生成 `bitmap_comparison.svg`）、`ci/soak_full` 多模块压测与 `ci/cross_engine_migrate_test.py` 跨引擎 Redis 7 → Valkey 9 RDB/PSYNC 验证。
3. **✅ 新模块：`gemini-timeseries`（`TS.*`，PR #21 已合入）**
   - Clean-room C++20 时序模块（`gemini_timeseries.so`，18 条 `TS.*` 命令，兼容 `redis-py` `r.ts()`）：Gorilla Delta-of-Delta/XOR 压缩块、`ChunkSummary` O(1) 零解压聚合快路径、13 种聚合器（含溢出加固 TWA）、Compaction Rule 自动降采样（`LATEST`）、LazyFree 安全 Per-DB 多标签倒排索引，并已接入 3 节点 Cluster、Soak 与 `ci/soak_full` 五模块同载压测。
4. **✅ 新模块：`gemini-graph`（`G.*`，PR #22 已合入）**
   - Clean-room C++20 Bi-Temporal 属性图模块（`gemini_graph.so`，18 条 `G.*` 命令），面向 AI Agent 记忆与 GraphRAG：紧凑 16B 双邻接表 + 24B SSO `PropValue` + `SymbolTable` 驻留、一等公民 `VALID_FROM`/`VALID_TO` 时间切片与原子 `G.EDGE.SUPERSEDE`、多源有界 `G.SUBGRAPH`、BFS/Dijkstra `G.SHORTESTPATH` 与 `G.PPR`（`WEIGHTED_SEEDS` 与 `gemini-search` `FT.HYBRID` 组合），覆盖 GTest/Fuzz/RDB、Search+Graph E2E、3 节点 Cluster `MIGRATE` 与 Soak。

---

## 四、后续演进方向（v1.6+ / v2.0 规划）

1. **✅ 全栈压测与基准补齐（已完成）**
   - 已将 `gemini-graph` 与 `gemini-timeseries` 完整纳入 `ci/soak_full/` 六模块同载压测（含 9 类型 `RESTORE` fuzzing、`PS9` 6 模块升级校验与 §11 Q6 6 模块命令标志位审计）、`ci/run_benchmarks.sh`（全 6 模块 `*_bench` / `ts_bench`）与 `ci/cross_engine_migrate_test.py`（全 6 模块 Redis 7 → Valkey 9.0.5 / 9.1 RDB 升级与实时 PSYNC）。
2. **✅ `gemini-search` 千万级向量扩展（Phases 82–83，已完成）**
   - **Phase 82 — RaBitQ 量化（`QUANTIZATION RABITQ`，零训练流式 1-bit + FWHT）**：3 轮确定性随机符号翻转 FWHT 正交旋转（零矩阵内存、天然确定性 PSYNC/RDB）+ 8B `RabitqMeta` 无偏估计 + 4-bit Query Bit-Plane NEON/AVX2 `AND+POPCNT` 非对称距离 + 可选 `RERANK FP16|SQ8` 与 RDB 图直存。`RaBitQ+FP16` 在 10k×128D COSINE 下达到 `ef=32/64/128` Recall@10 **`0.7092 / 0.8680 / 0.9512`**（较 `BQ+FP16` 全面提升 +0.19 ~ +0.26，并超越 FP32 0.9128）。
   - **Phase 83 — HNSW Layer 0 扁平化连续邻接表**：将 Layer 0 邻接表压平为单块连续 `RmVector<uint32_t>`（stride=`m_max0_`，零节点堆分配与指针追踪），上层（`lc >= 1`，仅 ~6% 节点）稀疏索引存储；HNSW 图内存降至 **~150–170 B/node**，全系 HNSW 吞吐再提速 +4%–6%。
   - **后续按需**：多语言分词增强（统计/HMM 分词、更多语种词干与音似编码）及 mmap / 磁盘混合存储评估。
3. **`gemini-bloom` 维护策略**
   - 5 个子模块已在 v1.0 完成深度优化、Fuzz 与全量 Soak 闭环，并在 v1.1–v1.5 补齐 Cluster `CROSSSLOT`/`MIGRATE`、`redis-py` 与原生 `CONFIG REWRITE` 验证，进入稳定维护模式；仅在有明确业务需求时按需补充（如 `CF`/`CMS`/`Top-K`/`T-Digest` 与 RedisBloom RDB 互通或 `BF.DEBUG`）。

---

## 附录：已提前交付的 v2.0 架构能力（`v1.1.0` 完成）

- **✅ `gemini-search` 分布式集群查询（Cluster Scatter-Gather，Phases 66–72）**
  - 完整落地 [cluster-scatter-gather-design.md](./gemini-search/cluster-scatter-gather-design.md) 全部 7 个阶段：Cluster Bus 自动拓扑发现、二进制 TCP RPC（`GMSC` 双 CRC32 + HMAC-SHA256 + TLS/mTLS）、两阶段 DDL 广播/回滚与 `aux_save2` v2 SchemaSync 自愈、`FT.SEARCH` Query-Then-Fetch + $M$-way 归并、`FT.HYBRID` 全局融合 + 2-Phase BM25 DFS、`FT.AGGREGATE` 两阶段 Map-Reduce + 跨节点 `FT.CURSOR`、在线 500-slot `MIGRATE` 与 6 节点（3M+3R）Failover。
