# gemini-timeseries 设计文档

## 1. 概述

`gemini-timeseries`（`gemini_timeseries.so`，模块名 `GeminiTimeSeries`）是面向 **Valkey 9.1+（9.1.1+）** 的 Clean-room C++20 高性能时序数据模块，提供全套 `TS.*` 命令（兼容 `redis-py` `r.ts()`）、Gorilla Delta-of-Delta/XOR 压缩块、`ChunkSummary` O(1) 聚合快路径、Compaction Rules 自动降采样、Per-DB 多标签倒排索引、私有二进制 RDB 持久化与分块 `TS.LOADCHUNK` AOF 重写。

## 2. 源码结构与跨平台隔离

| 文件 | 职责 | 是否包含 `valkeymodule.h` |
|---|---|---|
| `include/gemini_alloc.h` | `ValkeyModule_Alloc` / 标准分配器测试桩统一封装（`GEMINI_TESTING`） | 仅非测试构建 |
| `ts_types.h` | 基础枚举与 POD（`Sample`、`ChunkSummary`、`AggType`、`DuplicatePolicy`、`ComputeBucketStart`/`End`） | 否 |
| `ts_gorilla.h/.cc` | 位流读写器、Delta-of-Delta 时间戳与 XOR IEEE-754 浮点编解码器 | 否 |
| `ts_simd.h` | ARM64 NEON / x86-64 运行时 CPUID AVX2 / 标量无压缩块归约 | 否 |
| `ts_chunk.h/.cc` | `TsChunk`（压缩/非压缩双模式）、`ChunkSummary` 预计算、乱序重编码与恢复 | 否 |
| `ts_aggregation.h/.cc` | 13 种聚合器（Welford/Chan 并行方差 + TWA 梯形积分）、桶对齐、`GROUPBY REDUCE` | 否 |
| `ts_compaction.h/.cc` | `CompactionRule` 状态机、开放桶 `OpenBucket` 与 `LATEST` 实时读出 | 否 |
| `ts_series.h/.cc` | `TimeSeries` 核心对象（块数组、二分查找、Retention 裁剪、`DUPLICATE_POLICY`、`IGNORE`） | 否 |
| `ts_label_index.h/.cc` | Per-DB 多标签倒排索引、6 种过滤表达式解析与集合求交/差 | 否 |
| `ts_codec.h/.cc` | `TS.LOADCHUNK` 分块二进制编解码器 | 否 |
| `ts_type.h/.cc` | `GmTSeries` RDB / AOF / `mem_usage2` / `copy2` / `unlink2` / `defrag` / `digest` 回调 | 是 |
| `ts_commands.h/.cc` | 18 条 `TS.*` 命令、`*` 时间戳确定性复制、`KeySpecs` 与 ACL | 是 |
| `gemini_timeseries_module.cc` | `ValkeyModule_OnLoad` 单入口（官方 `valkeymodule.h`）、`CONFIG`、`INFO`、事件订阅 | 是 |

## 3. 核心设计要点

1. **Gorilla Delta-of-Delta + XOR 无损压缩与零溢出算术**：
   - 时间戳差分使用无符号 64-bit 模运算 + 两补码分段编码（0 / 7 / 9 / 12 / 32 / 64 bit），在 `INT64_MIN .. INT64_MAX` 全域无符号溢出 UB。
   - 浮点值采用 IEEE-754 64-bit XOR 窗口复用编码；尾块保留增量编码游标，顺序追加完全 O(1)。
   - 典型 1s 周期监控指标压缩后约 **4.29 B/sample**（含元数据开销，相对未压缩 16.66 B/sample 节省 ~74% 内存）。
2. **`ChunkSummary` 零解压聚合快路径**：
   - 每个 `TsChunk` 实时维护 `ChunkSummary`（`first`/`last`/`min`/`max`/`sum`/Welford `mean` & `m2`/`count`/`has_nan`）。
   - `TS.RANGE`/`TS.MRANGE` 中完全落入单个时间桶的块直接通过 Chan 并行方差合并公式 O(1) 归并，跳过 Gorilla 解压。
3. **100% LazyFree 安全的 Per-DB 标签倒排索引**：
   - `unlink2` 始终在 Redis 主线程执行并负责从 `LabelIndexManager` 移除键，`free` 回调绝不触碰倒排索引，彻底消除 LazyFree 后台线程竞态。
   - 配合 `rdb_load`、`copy2` 及 Keyspace/Server 事件（`rename_from`/`rename_to`/`move_from`/`move_to`/`restore`/`FlushDB`/`SwapDB`），确保索引与键空间严格一致。
4. **持久化与主从 `PSYNC` 确定性**：
   - RDB（`GmTSeries`，`encver = 2`，兼容读取 `encver = 1`）完整保存压缩块比特流、来源键存在标记与 `CompactionRule` 的 `OpenBucket` 状态，重启后 `LATEST` 实时降采样桶零丢失。
   - AOF 重写采用流式分块 `TS.LOADCHUNK`（按 `aof-chunk-bytes` 目标上限逐包生成并发射，自动切分超大块与大元数据列表；仅单条原子元数据项本身超过上限时可超出）。
   - 所有带 `*` 时间戳的写入（`TS.ADD`/`TS.MADD`/`TS.INCRBY`/`TS.DECRBY`）在主节点解析为具体毫秒时间戳后通过 `RedisModule_Replicate` 广播，保证主从 `DEBUG DIGEST` 严格一致。

## 4. 持久化格式、复杂度与运维边界

- **RDB 与 AOF 布局**：
  - RDB 类型名 `GmTSeries`（`encver = 2`，兼容读取 `encver = 1`），依次写入序列元数据（`retention_ms`、`chunk_size`、`encoding`、`duplicate_policy`、`ignore` 阈值、来源键存在标记与来源键）、标签对、Compaction Rules（含目标 Key、聚合器、桶宽、对齐偏移及实时 `OpenBucket` 状态）和压缩/非压缩 `TsChunk` 列表。
  - AOF 重写按 `geminitimeseries.aof-chunk-bytes`（默认 64 KB）流式分块发射 `TS.LOADCHUNK`（不整键缓存），自动切分超大物理块与大元数据列表；降采样规则及未关闭的桶随头部恢复。
- **典型复杂度与内存特征**：
  - 顺序追加（`TS.ADD`）：均摊 $O(1)$（尾块保留 Gorilla 位流游标，满块自动切分并按 `RETENTION` 裁剪头部过期块）。
  - 乱序写入：定位目标块 $O(\log B)$ + 块内局部重编码。有降采样规则时，额外扫描受影响桶内保留的样本。TWA 边界变化时也会重算相邻桶。
  - 范围聚合（`TS.RANGE`/`TS.MRANGE`）：二分定位起止块 $O(\log B)$；整块落入单桶时直接读取 `ChunkSummary` $O(1)$ 合并，无过滤条件的未压缩单桶切片在至少 16 个样本时可通过 NEON/AVX2 计算最小值、最大值、极差、总和与均值。
- **运维配置与观测**：
  - 原生 `CONFIG GET/SET/REWRITE` 支持 7 项 `GeminiTimeSeries.*` 参数（默认保留期、块大小、编码、重复策略、`IGNORE` 阈值与 AOF 分块大小）。
  - `INFO GeminiTimeSeries` 暴露 `version`、`git_sha`、`compressed_chunks`/`uncompressed_chunks`、标签索引状态、降采样尝试/成功/超保留期跳过/删除计数，以及主进程持久化的 `rdb_saves`/`aof_rewrites` 与进程内逐键回调计数。
