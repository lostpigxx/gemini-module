# `gemini-module` 工业级生产就绪度审查报告

> **状态：已归档 / 全部清零（Resolved）**  
> 本报告为 `v1.2.0`（`main @ 9030551`）历史审查快照。报告中识别的**全部 P0 / P1 / P2 生产阻断与加固项已在 `v1.3.0` 清零**（由 `ci/search_p0_regression_test.py` 与 `ci/linux_combined_chaos_test.py` 持续回归），**全部 P3 运维项（原生 `CONFIG REWRITE`、Cluster RPC TLS/mTLS）已在 Phase 80 清零**（详见 [CHANGELOG.md](../CHANGELOG.md)）。

审查基线：`main @ 9030551`（`v1.2.0`），基于真机编译实测、全量单测/Sanitizer/集成/Cluster/SDK 测试、源码深度审计与自构造红队对抗实验，遵循 Clean-room 审查规范。

---

## 1. 实测环境与验证矩阵

- **真机环境**：macOS arm64、`Apple clang 21.0.0`、`CMake 4.4.0`、`Redis 7.2.11 (malloc=libc)`、`/usr/bin/python3`（含 `redis-py 7.0.1`）。

### 1.1 测试覆盖与验证矩阵

| 验证维度 | 执行命令 / 范围 | 结果 | 关键发现 |
|---|---|---|---|
| **GTest 全量单测（Normal + ASan/UBSan）** | `build/` & `build_asan/` | **PASS** | Bloom 13 套、JSON 6 套、Search 21 套全部通过 |
| **TSan 并发单测** | `build_tsan/` (`search_executor_test`, `cluster_rpc_test`) | **PASS** | 单元并发无竞争（未覆盖 `fork()` 路径） |
| **TCL 集成测试（7 套）** | `build/`（BF/CF/CMS/TopK/TDigest、JSON 137/137、Search 401/401） | **PASS** | 功能主路径通过 |
| **Search OOM/驱逐 & HA/多模块同载** | `ci/search_eviction_oom_test.py`, `ci/search_ha_multimodule_test.py` | **PASS** | 未覆盖 `aof-use-rdb-preamble no` 纯 RESP AOF 重写与 untracked 内存漂移 |
| **JSON Cluster 专项** | `ci/json_cluster_test.py` | **PASS** | 3/3 通过 |
| **SDK 兼容性（`redis-py 7.0.1` RESP2 & RESP3）** | `/usr/bin/python3 ci/sdk_compat_test.py` | **PASS（掩盖缺陷）** | 脚本用自定义 `info_get` 兜底 `list`；直调 RESP3 API 实际破坏返回类型（见 P1-3） |
| **3/6 节点 Redis 7 Cluster 全套** | `/usr/bin/python3 ci/cluster_test.py` | **PASS** | 9/9 阶段通过：路由、`CROSSSLOT`、500-slot 在线 `MIGRATE`、6 节点 3M+3R `SIGKILL` 故障转移、`ON_TIMEOUT`、HMAC |
| **三模块同载 + `repl-diskless-sync yes`** | 自构造主从全量+增量同步脚本 | **PASS** | `FT.CREATE`/`FT.SUGADD`/`FT.ALIASADD`/`JSON.SET` 同步一致 |
| **红队对抗实验** | 并发 `BGSAVE` 死锁、纯 RESP AOF、TopK `PSYNC`、只读从库 `FT.CONFIG SET`、TDigest 重尾、高基数泄漏、OOM 盲区 | **命中全部 P0/P1/P2** | 详见第 3–5 节 |

### 1.2 未覆盖盲区（待验证假设）
1. **Linux 生产环境（`jemalloc` + `glibc` + `x86_64`）**：本轮在 macOS arm64 (`malloc=libc`) 完成；Linux 下 `jemalloc` 碎片率、`pthread_rwlock_t` 在 `fork()` 子进程中的行为、以及 `x86_64` 无条件 `-mavx2` 路径需基于 `Dockerfile.redis7` 在 Linux 环境复测。
2. **24h+ 长稳 Soak 与高并发碎片**：`ci/run_full_soak.sh` 未跑长周期压测，高删改下 HNSW 墓碑膨胀与 `jemalloc` RSS 碎片曲线待定量实测。
3. **三模块混合高负载 + `BGSAVE` + 在线 `MIGRATE` + 主节点 `SIGKILL` 叠加故障**：现有测试仅覆盖单维度故障，叠加场景待补测。

### 1.3 关键性能与内存放大实测（`redis-server 7.2.11`）

| 模块 / 场景 | 默认构建 (`-O0`) | Release (`-O3`) | 内存实测 (`used_memory` vs RSS) |
|---|---|---|---|
| **Bloom** `BF.ADD` / `BF.EXISTS` (`cap=100k`, 2k ops) | 29.6k / 47.8k QPS | 29.0k / 48.4k QPS | `used` +226 KB / `RSS` +288 KB (**1.27×**) |
| **JSON** `JSON.SET` / `JSON.GET` Filter (`2k × 160B`) | 35.0k / 33.3k QPS | 40.1k / 38.1k QPS | raw=312 KB → `used` +2.53 MB (**8.1×**) / `RSS` +2.85 MB (**9.1×**) |
| **Search** 建索引（5k HASH: TEXT+TAG+NUM+HNSW128D） | **2,132 docs/s** | **18,578 docs/s** (**8.7×**) | raw≈2.81 MB → `used` +16.17 MB (**5.8×**) / `RSS` +24.14 MB (**8.6×**) |
| **Search** `FT.SEARCH` BM25 / HNSW KNN / `FT.AGGREGATE` | 44 / 3.84k / 111 QPS | 468 (**10.8×**) / 4.55k / 612 (**5.6×**) QPS | 同上 |
| **Search** `FT.SUGADD`（10k × 200B payload） | — | — | `used` **+0.02 MB** vs `RSS` **+13.47 MB**（**673× 盲区**） |

---

## 2. 分模块就绪度评级

| 模块 | 评级 | 一句话依据 |
|---|---|---|
| **`gemini-json`** (`redis_json.so`) | **可上核心生产（附带条件）** | DOM 全量走 `RMAlloc`、POSIX NFA 正则免回溯崩溃、解析/路径深度与步数有硬上限、集群/MIGRATE/Diskless 复制稳定；上线前需切换 Release 构建并评估小文档 8–9× 内存放大与 `JSON.DEBUG` KeySpecs 缺口。 |
| **`gemini-bloom`** (`redis_bloom.so`) | **可上核心生产（限 BF/CF/CMS）；Top-K 与 T-Digest 仅限非核心试点** | BF/CF/CMS 全路径 `RMAlloc` 且持久化/并发健壮；但 **Top-K 存在 `PSYNC` 后主从永久分叉（P1-1）**、**T-Digest 重尾 `p9999` 误差达 96.7%（P2-2）**、全线缺 RESP3 Map 且单命令内存上限偏大。 |
| **`gemini-search`** (`redis_search.so`) | **仅限非核心试点（清零 P0 前禁止核心生产）** | 存在 **100% 确定性复现的 `BGSAVE`/fork AB-BA 主线程永久死锁**、**纯 RESP `BGREWRITEAOF` 100% 丢索引**、大量常驻内存绕过 `used_memory` 致 `maxmemory` 失盲、`TextIndex::Remove` 高基数泄漏与只读从库 `FT.CONFIG SET` 越权篡改。 |

---

## 3. P0（生产阻断：崩溃 / 数据丢失或损坏 / 死锁 / 安全漏洞）

### P0-1：`gemini-search` 异步查询 / Cluster RPC 与 `fork()`（`BGSAVE`/`BGREWRITEAOF`/`PSYNC`）存在确定性 AB-BA 主线程永久死锁
- **代码位置**：
  - `modules/gemini-search/src/search_commands.cc:17-30`：`SearchAtForkPrepare` 先独占加锁 `g_config_mutex`、`g_term_dicts_mutex` 等全局锁，再逐个独占加锁 `entry_ptr->Mutex()`。
  - `modules/gemini-search/src/search_query_cmds.cc:1714, 1926, 1954`：异步工作线程持有 `e.Mutex()` 读锁期间调用 `GetMaxSearchResults()` 申请 `g_config_mutex`。
  - 同类反向锁序也出现在 Cluster RPC（`search_query_cmds.cc:2326-2346`、`search_agg_cmds.cc:261-275`）与 `FT.SPELLCHECK`（`search_aux_cmds.cc:476-491`）。
- **复现方法与实测结果**：
  ```bash
  # 加载 redis_search.so，将异步阈值调低后并发执行 FT.SEARCH 与 BGSAVE
  redis-cli FT.CONFIG SET ASYNC_MIN_DOCS 1
  # 写入少量文档后，多线程循环执行 FT.SEARCH idx "hello"，同时主线程循环触发 BGSAVE
  ```
  第 1 次 `BGSAVE` 即可触发主线程与工作线程 AB-BA 互等，整个 `redis-server` 永久挂死（`PING`/`SHUTDOWN` 均无响应，只能 `SIGKILL`）。

### P0-2：`gemini-search` 在 `aof-use-rdb-preamble no` 下执行 `BGREWRITEAOF` 100% 丢失所有搜索元数据
- **代码位置**：`modules/gemini-search/src/search_index_cmds.cc:490-491`、`modules/gemini-search/src/redis_search_module.cc:24-33`。
- **根因**：索引定义、别名、词典、同义词与建议树仅通过 `aux_save2` 持久化，不作为 keyspace 键注册 AOF 重写回调；纯 RESP `BGREWRITEAOF` 不触发 `aux_save2`。
- **复现方法与实测结果**：
  ```bash
  redis-server --loadmodule ./build/modules/gemini-search/redis_search.so \
    --appendonly yes --aof-use-rdb-preamble no --save ""
  # 执行 FT.CREATE idx ... / FT.SUGADD sg "hello" 1.0 → 执行 BGREWRITEAOF → 重启
  # 重启后：FT._LIST 返回空列表，FT.SUGLEN sg 返回 0（100% 丢失）
  ```

### P0-3：`gemini-search` 大量常驻内存绕过 `RedisModule_Alloc`，导致 `used_memory` / `maxmemory` 失盲与容器 OOM Killer 强杀
- **代码位置**：
  - `modules/gemini-search/src/document_store.h:13-20`：`Document::fields` 使用标准 `std::unordered_map<std::string, std::string>`，全量拷贝索引字段且绕过 `RedisModule_Alloc`。
  - `modules/gemini-search/src/geo_index.h:38-39`、`modules/gemini-search/src/suggest_dict.h:20-68`、`modules/gemini-search/src/search_state.cc:26`：`GeoIndex`、`GeoShapeIndex`、`SuggestDict`、`TermDict`、`SynonymTable`、`g_cursors` 以及 `RmVector<std::string>` / `RmUnorderedMap<std::string, ...>` 内嵌的 `std::string` 堆缓冲均走系统 `malloc`/`operator new`。
  - `modules/gemini-search/src/search_commands.cc:128-142`：`FT.SYNUPDATE`、`FT.ALIASADD`、`FT.ALIASUPDATE`、`FT.AGGREGATE ... WITHCURSOR` 缺失 `deny-oom` 保护。
- **复现与实测**：写入 10,000 条 `FT.SUGADD`（每条 200B payload），`INFO memory` 中 `used_memory` 仅增长 **0.02 MB**，但进程真实 `RSS` 暴涨 **+13.47 MB**（**673× 盲区**），`maxmemory` 驱逐与 `noeviction` 拒绝均失效。

---

## 4. P1（核心缺陷：结果错误 / 复制或集群不一致 / 严重兼容性破坏）

### P1-1：`gemini-bloom` `TOPK` 在 `PSYNC` / `MIGRATE` / `RESTORE` 后主从永久分叉
- **代码位置**：`modules/gemini-bloom/src/topk_rdb.cc:34-47`（`WriteTopkSketch` 未持久化 `TopkSketch::rngState_`）、`modules/gemini-bloom/src/topk_sketch.cc:160-180`（`FromLoadedBuffer` 将 `rngState_` 重置为初始默认种子）。
- **复现与实测**：主库 `TOPK.RESERVE tk 5 4 3 0.7` 写入 100 条 `pre_*` 后挂接从库完成 `PSYNC`，再同步写入 200 轮 `heavy_{0..7}` + `noise_*`，随后双边执行 `TOPK.LIST tk WITHCOUNT`：
  - `master : ['heavy_4', 24, 'heavy_3', 23, 'heavy_1', 22, 'heavy_5', 18, 'heavy_7', 17]`
  - `replica: ['heavy_6', 25, 'heavy_1', 24, 'heavy_3', 23, 'heavy_2', 20, 'heavy_4', 20]`
  - 主从 Top-5 成员与计数发生永久性分叉。

### P1-2：`gemini-search` `FT.CONFIG` 误注册为 `readonly` 且缺少参数校验（只读从库越权篡改）
- **代码位置**：`modules/gemini-search/src/search_commands.cc:145`（`{"FT.CONFIG", FtConfigCommand, "readonly"}`）、`modules/gemini-search/src/search_aux_cmds.cc:719-779`（未校验 `TIMEOUT`/`MAXEXPANSIONS`/`MAXPREFIXRESULTS`/`MINPREFIX`/`MINSTEMLEN` 合法性；`FT._DEBUG` 亦缺 `admin` 标记）。
- **复现与实测**：在 `--replica-read-only yes` 只读从库执行：
  ```bash
  redis-cli -p <replica_port> FT.CONFIG SET MAXEXPANSIONS not_a_number   # 返回 OK
  redis-cli -p <replica_port> FT.CONFIG SET TIMEOUT -999                 # 返回 OK
  ```
  普通只读客户端不仅可写入非法值，还可将 `ASYNC_MIN_DOCS` 设为 `1` 主动诱发 P0-1 死锁或篡改 `CLUSTER_ENABLED`。

### P1-3：三大模块全线缺失 RESP3 Map，实测破坏 `redis-py 7.0.1 (protocol=3)` 业务调用
- **代码位置**：全仓库 0 处调用 `RedisModule_ReplyWithMap`；`ci/sdk_compat_test.py:72-83` 通过自定义 `info_get()` 兜底 `list` 掩盖了该问题。
- **复现与实测**（`/usr/bin/python3` + `redis-py 7.0.1`，`Redis(protocol=3)`）：
  - `r3.bf().info("b1")` 返回 `list` `['Capacity', 1000, ...]`（非 `BFInfo`/`dict`）
  - `r3.ft("idx").info()` 返回 `list` `['index_name', 'idx', ...]`（业务访问 `fi["num_docs"]` 直接抛 `TypeError`）
  - `r3.ft("idx").search(Query("hello"))` 返回 `list` `[1, 'd:1', ...]`（非 `Result`/`dict`）
  - `r3.ft("idx").aggregate(...)` 返回 `list` `[1, ['t', 'hello world', 'c', '1']]`（非 `AggregateResult`/`dict`）

### P1-4：`gemini-search` `TextIndex::Remove()` 高基数无界内存泄漏
- **代码位置**：`modules/gemini-search/src/text_index.cc:323-331` 写入 `stem_map_` / `phonetic_map_`，但 `modules/gemini-search/src/text_index.cc:371-380` 清理空词项时完全遗漏这两张表。
- **影响**：高频新增/删除唯一词项场景下内存单调膨胀，即便删除全部文档也不会释放，直至 `FT.DROPINDEX`。

### P1-5：`gemini-search` 未拦截非 DB 0 的 `FT.CREATE` 且未订阅 `SWAPDB`
- **代码位置**：`modules/gemini-search/src/search_keyspace.cc:653`、`modules/gemini-search/src/search_commands.cc:166-171`。
- **影响**：在 DB 1 执行 `FT.CREATE` 返回 `OK` 但静默不建索引；`SWAPDB 0 1` 后 DB 0 残留已移出 key 的幽灵检索结果。

### P1-6：`gemini-search` `TIMEOUT` 无法在底层检索/排序/模糊展开循环中打断
- **代码位置**：`modules/gemini-search/src/query_parser.cc:114, 529`（`deadline_ms` 未透传至 `VectorIndex`/`HnswIndex`/`TextIndex::ExpandFuzzyTerms`/`ExpandInfixTerms`/`SortResultIdsByField`）。
- **影响**：同步 KNN/SORTBY/高展开模糊查询超时后仍持续占满主线程并返回结果，无法止血慢查询。

### P1-7：`gemini-search` 单机模式未订阅 `RedisModuleEvent_Shutdown`
- **代码位置**：`modules/gemini-search/src/cluster_topology.cc:328-350`（仅集群模式订阅并调用 `GetSearchExecutor().Shutdown()`），单机优雅退出存在跨 TU 静态析构顺序 UAF 隐患。

---

## 5. P2（成本与稳定性：性能退化 / 内存放大 / 边界隐患 / 长稳风险）

### P2-1：默认构建为 Debug (`-O0`)，线上性能劣化 8–11×
- **代码位置**：`CMakeLists.txt:1-35`、`Dockerfile.redis7:36`、`ci/run_tests.sh:65-66`。未设置默认 `CMAKE_BUILD_TYPE=Release`，按文档或 Dockerfile 构建直接产出 `-O0` 二进制（实测 Search BM25 QPS 退化 **10.8×**，建索引吞吐退化 **8.7×**）。

### P2-2：`gemini-bloom` T-Digest 采用平权等宽分桶，重尾分位数精度大幅劣化
- **代码位置**：`modules/gemini-bloom/src/tdigest_sketch.h:17-21`（使用固定 `totalWeight / compression` 桶宽而非标准 arcsin $k_1$ 尺度函数）。
- **实测**（200,000 条 Pareto($\alpha=1.5$) 重尾样本，`COMPRESSION 100`）：
  - `true=(p99=21.67, p999=108.30, p9999=510.65)` vs `est=(p99=21.95, p999=125.27, p9999=1004.46)`
  - 相对误差：`p99=1.3%`、**`p999=15.7%`**、**`p9999=96.7%`**，无法满足线上尾延迟/SLO 监控精度要求。

### P2-3：`gemini-search` Cluster RPC 缺重放保护与 TLS，默认关闭鉴权且回退监听 `0.0.0.0`
- **代码位置**：`modules/gemini-search/src/cluster_rpc.cc:812-840`、`modules/gemini-search/src/cluster_topology.cc:291-306`。
- **风险**：HMAC-SHA256 仅覆盖 `(opcode, flags, request_id, body)`，无时间戳/nonce/重放窗口且明文传输，截获的 `FT.DROPINDEX DD` 等 DDL 帧可被无限重放；绑定指定地址失败时静默回退 `0.0.0.0`。

### P2-4：`gemini-bloom` 单命令内存上限过高，单次调用即可击穿 `maxmemory`
- **代码位置**：`modules/gemini-bloom/src/bloom_filter.h:60-61`（单层 2 GiB / 总 4 GiB）、`modules/gemini-bloom/src/cuckoo_filter.h:25-26`（1 GiB / 2 GiB）、`modules/gemini-bloom/src/topk_sketch.h:32`（128M cells = **1 GiB**）。在 `maxmemory 16mb` + `noeviction` 下单条 `BF.RESERVE` 可直接将 `used_memory` 推至 95.5 MB（超限 6×）。

### P2-5：`gemini-search` 架构级内存放大（8.6×）、HNSW 墓碑不在线压缩与 `SearchMemUsage2` 阻塞
- **代码位置**：`modules/gemini-search/src/document_store.h:13-20`、`modules/gemini-search/src/hnsw_index.cc:337-380`、`modules/gemini-search/src/search_rdb.cc:576-655`（`SearchMemUsage2` 忽略 `sample_size` 做 $O(N \cdot F)$ 全量遍历，大索引下 `MEMORY USAGE` 会阻塞主线程）。

### P2-6：`gemini-search` 硬编码 2 线程线程池与 x86_64 无条件 `-mavx2 -mfma -mpopcnt`
- **代码位置**：`modules/gemini-search/src/search_state.cc:24`（`g_executor(2)` 不可配置）、`modules/gemini-search/CMakeLists.txt:35-53`（无运行时 CPUID 分发，不支持 AVX2 的 x86_64 虚机将 `SIGILL` 崩溃）。

### P2-7：`gemini-json` 小文档 8–9× 内存放大与 POSIX 正则嵌套有界量词尾延迟
- 2,000 × 160B 文档实测 `used` 2.53 MB（8.1×）/ `RSS` 2.85 MB（9.1×）；嵌套有界量词正则单次可达 ~8.5ms 主线程耗时。

---

## 6. P3（工程与运维：协议细节 / 可观测性 / 构建 CI / 文档缺口）

1. **零 `INFO modules` 指标暴露**：三模块均未注册 `RedisModule_RegisterInfoFunc`，Prometheus `redis_exporter` 无法标准采集。
2. **缺乏标准 `CONFIG GET/SET` + `CONFIG REWRITE`**：三模块均未接入 `RedisModule_Register*Config`。
3. **`JSON.DEBUG` 缺 KeySpecs**：`modules/gemini-json/src/json_commands.cc:1972` 注册为 `0,0,0`，Cluster 下不校验 `MOVED`。
4. **CI 与构建脚本缺口**：根 `CMakeLists.txt` 未接入 CTest；`ci/run_tests.sh` 未跑 TSan、未测 `aof-use-rdb-preamble no` `BGREWRITEAOF`、未测 `ASYNC_MIN_DOCS=1` 并发 `BGSAVE`、未测 Top-K `PSYNC` 一致性；`index_spec.cc:9` 存在 `-Wmissing-field-initializers` 警告。

---

## 7. 分阶段整改路线图（按 ROI 排序）

### Phase 0（上线前必须清零的最小阻断集合）
1. **消除 `gemini-search` `fork()` AB-BA 死锁（P0-1）**：获取 `entry->Mutex()` 前快照配置/词典，或将热路径只读配置改为 `std::atomic` 无锁读取；补充「`ASYNC_MIN_DOCS=1` 并发查询 + 高频 `BGSAVE`」CI 回归。
2. **修复纯 RESP `BGREWRITEAOF` 丢索引（P0-2）**：启动时检查 `aof-use-rdb-preamble` 并在关闭时告警/拒绝，或补齐纯 RESP AOF 重写，纳入 CI。
3. **修复 `FT.CONFIG` 权限与参数校验（P1-2）**：改为 `write admin`（或拆分只读/管理并拒绝只读从库 `SET`），对所有数值型配置补齐合法性范围校验。
4. **修复 `TopkSketch` RDB 持久化 `rngState_`（P1-1）**：写入 RDB/LOADCHUNK 并在 `FromLoadedBuffer` 恢复，消除主从分叉。
5. **默认构建切换为 `Release`（P2-1）**：根 `CMakeLists.txt` 默认 `Release`，同步更新 `Dockerfile.redis7` 与文档。
6. **修复 `TextIndex::Remove` `stem_map_`/`phonetic_map_` 泄漏（P1-4）**。

### Phase 1（核心生产稳定与生态兼容性闭环）
7. **补齐 `gemini-search` 内存纳管（P0-3）**：将 `Document::fields`、`GeoIndex`、`GeoShapeIndex`、`SuggestDict`、`TermDict`、`SynonymTable`、`g_cursors` 与内嵌字符串全面纳入 `RedisModule_Alloc`；补齐 `FT.SYNUPDATE`/`FT.ALIAS*`/`FT.CURSOR` `deny-oom` 与上限；为 `gemini-bloom` 增加可配单 key 内存上限（P2-4）。
8. **实现 RESP3 Map 支持（P1-3）**：按客户端协议版本输出 `RedisModule_ReplyWithMap`，移除 `ci/sdk_compat_test.py` 的 `list` 兜底并改为严格类型断言。
9. **补齐 `TIMEOUT` 底层循环中断（P1-6）、非 DB 0 拒绝 + `SWAPDB` 处理（P1-5）、单机 `Shutdown` 事件订阅（P1-7）**。

### Phase 2（精度、安全与可运维性增强）
10. **升级 T-Digest 为标准 arcsin ($k_1$) 尺度函数（P2-2）**，恢复 `p999`/`p9999` 精度。
11. **Cluster RPC 安全与扩展性加固（P2-3, P2-6）**：增加时间戳 + 防重放窗口（或 mTLS）、禁用 `0.0.0.0` 静默回退、开放 `SearchExecutor` 线程数配置、`x86_64` AVX2 改为运行时 CPUID 分发。
12. **生产可观测性与长稳（P2-5, P3）**：注册 `RedisModule_RegisterInfoFunc` 与标准配置 API；`SearchMemUsage2` 改为 $O(1)$ 增量统计；HNSW 增加按墓碑比例触发的增量压缩；为 `JSON.DEBUG` 补齐 KeySpecs；在 Docker Linux (`jemalloc`) 环境下补跑长稳 Soak 与叠加故障演练。

---

## 8. 整改闭环与 `v1.3.0` 复测结论（2026-12-04）

> 复测基线：`v1.3.0`（合入 commits `05dc68e`..`7e51592` 及后续 CI 收口）。

### 8.1 缺陷整改状态矩阵

| 编号 | 问题摘要 | 状态 | 关键提交与验证 |
|---|---|---|---|
| **P0-1** | `gemini-search` `fork()` AB-BA 主线程死锁 | **已闭环** | `c4c701d` 修复 `SearchAtForkPrepare/Parent` 锁序；`ci/search_p0_regression_test.py` 与 `ci/linux_combined_chaos_test.py` 并发 `ASYNC_MIN_DOCS=1` + `BGSAVE` 回归验证通过 |
| **P0-2** | `aof-use-rdb-preamble no` `BGREWRITEAOF` 丢元数据 | **已闭环** | `c4c701d` 在 `OnLoad` 与 `CONFIG SET` 强制保证 `aof-use-rdb-preamble=yes`，并纳入 `ci/search_p0_regression_test.py` |
| **P0-3** | `gemini-search` 内存绕过 `RedisModule_Alloc` 与 `maxmemory` 失盲 | **已闭环** | `c4c701d`、`0464179`、`b817311` 将 `DocumentStore`（含向量去重）、`SuggestDict`（含 `Del` 空节点裁剪）、`TermDict`、`SynonymMap`、`GeoIndex`、`GeoShapeIndex`、`AggCursor` 全面纳入 `RedisModule_Alloc`，补齐 `deny-oom` 与 `WITHCURSOR` OOM 校验 |
| **P1-1** | `gemini-bloom` Top-K `PSYNC`/`MIGRATE` 主从分叉 | **已闭环** | `05dc68e` 在 RDB `encver 2` 与 `TOPK.LOADCHUNK` 持久化 `rngState_`（兼容 `v1`），新增 `topk_rdb_test` 与 `PSYNC` 回归 |
| **P1-2** | `FT.CONFIG` 权限越权与缺少参数校验 | **已闭环** | `c4c701d` 将 `FT.CONFIG`/`FT._DEBUG` 标记为 `admin`、拦截只读从库 `SET` 并校验全部数值参数 |
| **P1-3** | 三大模块缺失原生 RESP3 Map | **已闭环** | `05dc68e`、`c4c701d`、`273a76c`、`95604cf`、`7e51592` 全线返回原生 `RedisModule_ReplyWithMap`，移除 `ci/sdk_compat_test.py` 的 `list` 兜底并兼容 `redis-py 7/8` |
| **P1-4** | `TextIndex::Remove` `stem_map_`/`phonetic_map_` 泄漏 | **已闭环** | `c4c701d` 引入 `term_stems_` 反向映射及时回收，新增 GTest 回归 |
| **P1-5** | 非 DB 0 `FT.CREATE` 与 `SWAPDB` 幽灵结果 | **已闭环** | `c4c701d`、`7e51592` 拒绝非 DB 0 建索引并订阅 `RedisModuleEvent_SwapDB`，补充 Tcl/回归用例 |
| **P1-6** | `TIMEOUT` 无法打断底层检索/排序/展开循环 | **已闭环** | `c4c701d` 将线程局部截止时间透传至模糊/中缀展开、`FLAT`/`HNSW` 检索与 `SORTBY` 循环 |
| **P1-7** | 单机模式未订阅 `Shutdown` 事件 | **已闭环** | `c4c701d` 在单机模式下订阅 `RedisModuleEvent_Shutdown` 优雅停止线程池 |
| **P2-1** | 默认构建为 `-O0` | **已闭环** | `95604cf` 将根 `CMakeLists.txt` 与 `Dockerfile.redis7` 默认构建切换为 `Release` |
| **P2-2** | T-Digest 重尾 `p9999` 误差 96.7% | **已闭环** | `05dc68e` 升级为 `delta=2*compression` + 端点单点 + Dunning-Ertl `k2/k3` 尾权界，Pareto `p9999` 误差降至 **0.08%** |
| **P2-3** | Cluster RPC 重放风险、TLS/mTLS 与 `0.0.0.0` 回退 | **已闭环** | `c4c701d` 补齐 `±30s` 时间戳 + SplitMix64 nonce 防重放窗口；Phase 80 新增基于 OpenSSL 的可选 Cluster RPC **TLS 1.2+/mTLS**（`GeminiSearch.cluster-tls-*`），覆盖单测与 3 节点 mTLS 集群端到端回归（`ci/config_tls_test.py`）。Phase 86 移除通配地址回退，未配置令牌或双向 TLS 时仅监听回环地址，拓扑发现前拒绝连接，TLS 客户端校验证书 IP SAN。 |
| **P2-4** | `gemini-bloom` 单命令内存击穿 `maxmemory` | **已闭环** | `05dc68e` 新增 `bloom_mem_guard.h` 预分配 `maxmemory` 防护 |
| **P2-5** | `SearchMemUsage2` 阻塞与 HNSW 墓碑不在线压缩 | **已闭环** | `c4c701d` 改为采样估算，`7254f4b` 实现 HNSW 在线墓碑压缩并补充单测 |
| **P2-6** | 硬编码 2 线程与 `x86_64` 无条件 AVX2 | **已闭环** | `c4c701d` 开放 `GEMINI_SEARCH_THREADS` 自适应配置，`b817311` 改为运行时 CPUID AVX2/FMA 分发 |
| **P3** | `INFO modules`、`CONFIG REWRITE`、`JSON.DEBUG` KeySpecs、CI 盲区 | **已闭环** | `05dc68e`、`387b886`、`c4c701d`、`cb71e4c` 补齐 `INFO modules`、`JSON.DEBUG` KeySpecs、P0 回归与 Linux 6 节点叠加混沌测试；Phase 80 为全线 4 模块（`GeminiBloom.*`、`GeminiJSON.*`、`GeminiBitmap.*`、`GeminiSearch.*`）接入原生 `RedisModule_Register*Config` + `CONFIG REWRITE` 持久化并纳入 `ci/config_tls_test.py`。后续 #88 将 7 个模块的 GTest 注册到 CTest，常规、ASan/UBSan 和 AVX2 任务按用例并行执行并汇总失败项。 |

### 8.2 `v1.3.0` 更新后分模块就绪度评级

| 模块 | 更新后评级 | 说明 |
|---|---|---|
| **`gemini-json`** (`redis_json.so`) | **可上核心生产** | Release 构建、`INFO modules`、`JSON.DEBUG` Cluster KeySpecs 与 `json_cluster_test` 已全线闭环 |
| **`gemini-bloom`** (`redis_bloom.so`) | **可上核心生产（全 5 子模块）** | Top-K `PSYNC` 一致性、T-Digest 重尾精度（0.08%）、RESP3 Map、`maxmemory` 预分配防护与 `INFO modules` 已全部闭环 |
| **`gemini-search`** (`redis_search.so`) | **可上核心生产** | 全部 P0/P1/P2/P3 已清零，通过 Linux 6 节点叠加混沌测试、原生 `CONFIG REWRITE` 持久化与 3 节点 Cluster RPC mTLS 端到端验证 |
