# gemini-module Post-v1.0.0 演进规划（Roadmap）

> 基线版本：**`v1.0.0`**（2026-11-26）→ 当前版本：**`v1.4.0`**（2026-12-08，Redis 7.2.11 & Valkey 9.0.5 / 9.1.1，C++20 Clean-room）  
> 现有模块：`gemini-bloom`（BF/CF/CMS/Top-K/T-Digest）、`gemini-json`、`gemini-search`、`gemini-bitmap`（64-bit Roaring Bitmap）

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
   - 交付 Clean-room C++20 64-bit Adaptive Roaring Bitmap 模块（`redis_bitmap.so`，29 条 `RB.*` 命令、32/64 位自适应、Array/Bitset/Run 三容器、ARM64 NEON & x86-64 运行时 CPUID AVX2 零物化 SIMD 集合分析、最小堆多路 `OR`/`XOR`、RDB/AOF/Cluster/ACL/`INFO GeminiBitmap` 与 2 GB 重载 Soak）。
   - GitHub Actions 作业并行化 + Ninja + ccache + GTest 共享静态库去重编译。

---

## 三、下一步演进方向（v1.5+ / v2.0 规划）

1. **新模块：`gemini-timeseries`（`TS.*`，补齐 Redis Stack 四大件）**
   - Clean-room C++20 实现，复用现有 Redis 7 / Valkey 9 双入口、SIMD、RDB/AOF/PSYNC、Cluster 与 Fuzz/Soak 体系。
   - 核心能力：Gorilla / Delta-of-Delta 压缩块、多标签倒排索引（`TS.MRANGE` / `TS.MGET` / `TS.QUERYINDEX`）、Compaction Rule 自动降采样、`RETENTION` / `DUPLICATE_POLICY`、Redis 7 KeySpecs。
2. **`gemini-bitmap` 生态集成与对比基准**
   - 接入 `ci/head_to_head_bench.py`（对比原生 `SETBIT`/`BITOP`/`BITCOUNT`）、`ci/soak_full` 四模块同载压测与跨引擎 Redis 7 → Valkey 9 RDB/PSYNC 验证。
3. **运维标准化与集群安全增强（P3 收口）**
   - 接入标准 `RedisModule_Register*Config`（支持原生 `CONFIG GET/SET` + `CONFIG REWRITE` 持久化）。
   - 为 `gemini-search` Cluster RPC 增加可选 TLS/mTLS 加密传输。

---

## 四、v2.0 — 架构跃迁与深度优化

1. **✅ `gemini-search` 分布式集群查询（Cluster Scatter-Gather，Phases 66–72，已完成）**
   - 完整落地 [cluster-scatter-gather-design.md](./gemini-search/cluster-scatter-gather-design.md) 全部 7 个阶段（Phases 66–72）：
     - **P66**：Cluster Bus 自动拓扑与 RPC 端口发现、非阻塞二进制 TCP RPC 框架（`GMSC` 双 CRC32）、`FT._DEBUG CLUSTER [PING]`、`CLUSTER_*` 配置与 `std::shared_ptr<IndexEntry>` 并发安全生命周期。
     - **P67**：两阶段 DDL 广播与冲突补偿回滚、`aux_save2` v2 集群持久化（无 DB 裸 key）、HNSW 重启恢复与新节点加入自动 SchemaSync 自愈。
     - **P68**：`FT.SEARCH` Query-Then-Fetch + $M$-way 归并堆（远端零 Redis 主线程锁竞争），3,000 文档 / 33 组合查询与单机 100% 黄金对拍一致。
     - **P69**：`FT.HYBRID` 全局 RRF/LINEAR 融合、可选 2-Phase BM25 DFS 全局精确 IDF、`FT.INFO` / `FT.TAGVALS` / `FT.SPELLCHECK` / `FT.SUG*` / `FT.PROFILE` 集群化。
     - **P70**：`FT.AGGREGATE` 两阶段 Map-Reduce（全 12 种 `REDUCE` 并行合并）与 24-bit 节点标签跨节点透明 `FT.CURSOR` + `CLUSTER_AGG_MAX_GROUPS` 配额防护。
     - **P71**：在线 500-slot 并发 `MIGRATE` 零重复一致性、6 节点（3M+3R）主从 `SIGKILL` Failover 自动恢复、`ON_TIMEOUT FAIL/RETURN` + `cluster_partial_results_total` 观测、`CLUSTER_AUTH_TOKEN` 鉴权与 IP 白名单 / 并发配额加固。
     - **P72**：新增 `ci/search_cluster_soak_test.py` 接入 Docker 22 项并行 CI（60s 内全通过）、新增 `ci/search_cluster_bench.py`（3 节点吞吐扩展 `4.2×–5.9×`、Query-Then-Fetch 带宽节省 `65%–98%`）并完成文档收口。
2. **`gemini-search` 千万级向量扩展（按需）**
   - **Product Quantization (PQ，乘积量化)**：面向千万级高维向量（如 768d/1536d）提供 64× 压缩（子空间 k-means 码本 + ADC 查表距离），以及评估 mmap / 磁盘混合存储。
   - 多语言分词增强（统计/HMM 分词、更多语种词干与音似编码）。
3. **`gemini-bloom` 维护策略**
   - 5 个子模块已在 v1.0 完成深度优化、Fuzz 与全量 Soak 闭环，并在 v1.1 补齐 Cluster `CROSSSLOT`/`MIGRATE` 与 `redis-py` 验证，默认进入稳定维护模式；仅在有明确业务需求时按需补充（如 `CF`/`CMS`/`Top-K`/`T-Digest` 与 RedisBloom RDB 互通或 `BF.DEBUG`）。
