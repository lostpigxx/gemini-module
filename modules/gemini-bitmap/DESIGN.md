# gemini-bitmap 设计文档

## 1. 概述

`gemini-bitmap`（`gemini_bitmap.so`）是面向 **Valkey 9.1+（9.1.1+）** 的 Clean-room C++20 高性能压缩位图模块，提供全套 `RB.*` 命令、64-bit 自适应 Roaring 引擎、SIMD 融合集合分析、私有二进制 RDB 持久化与分块 AOF 重写。

## 2. 源码结构与跨平台隔离

| 文件 | 职责 | 是否包含 `valkeymodule.h` |
|---|---|---|
| `include/gemini_alloc.h` | `ValkeyModule_Alloc` / 标准分配器测试桩统一封装（`GEMINI_TESTING`） | 仅非测试构建 |
| `bitmap_simd.h` | ARM64 NEON / x86-64 运行时 CPUID AVX2 / 标量融合位运算与 `POPCNT` | 否 |
| `bitmap_container.h/.cc` | `ArrayContainer` / `BitsetContainer` / `RunContainer` 与 3×3 容器运算 | 否 |
| `roaring32.h/.cc` | 32-bit 有序容器表（`uint16_t -> Container`）与原地维护 | 否 |
| `roaring_bitmap.h/.cc` | 64-bit 自适应封装（内联 `low_shard_` + 按需 `high_shards_`） | 否 |
| `bitmap_ops.h/.cc` | 多路集合代数（基数升序早停）与零物化 `OpCard`/`Jaccard`/`Subset` | 否 |
| `bitmap_codec.h/.cc` | `RB.EXPORT`/`RB.IMPORT` 与 `RB.LOADCHUNK` 紧凑二进制编解码 | 否 |
| `bitmap_type.h/.cc` | `GmBitmap-` RDB/AOF/`mem_usage2`/`copy2`/`defrag`/`digest` 回调 | 是 |
| `bitmap_commands.h/.cc` | 29 条 `RB.*` 命令、无符号 64-bit 解析、DoS 防护与 `KeySpecs` | 是 |
| `gemini_bitmap_module.cc` | `ValkeyModule_OnLoad` 单入口（官方 `valkeymodule.h`） | 是 |

## 3. 核心设计要点

1. **三容器自适应**：
   - `Array`（基数 $\le 4096$，有序 `uint16_t[]`，倾斜交集采用 Galloping Search）。
   - `Bitset`（基数 $> 4096$，`uint64_t[1024]` = 8 KB，ARM64 NEON / x86-64 运行时 CPUID AVX2 向量化与单遍融合 `POPCNT`）。
   - `Run`（RLE 有序 `(start, length)` 对，满容器 `[0..65535]` 仅占 4 字节，`RB.SETRANGE` 直接生成）。
2. **64-bit 自适应与独立所有权**：
   - 32-bit 偏移直接命中内联 `low_shard_`，零额外指针跳转；写入 $\ge 2^{32}$ 偏移时自动分配有序 `high_shards_`，全部删除后自动释放回归 32-bit。
   - 不做跨 Key CoW 共享，所有常驻位图数据结构走 `RMAlloc`/`RMFree`（命令执行期短生命周期临时缓冲使用标准容器），确保 `MEMORY USAGE`、`maxmemory` 与 `defrag` 精确安全。
3. **私有 RDB 与 Canonical Digest**：
   - 类型名 `GmBitmap-`（`encver = 1`），开启 `REDISMODULE_OPTIONS_HANDLE_IO_ERRORS`，严格校验分片/容器递增顺序与载荷长度。
   - `DigestBitmap` 始终按逻辑有序元素计算摘要，保证 `Array` / `Bitset` / `Run` 表示差异不影响主从 `DEBUG DIGEST` 一致性。
4. **安全与运维防护**：
   - `RB.SETRANGE` / `RB.FLIPRANGE` / `RB.OP NOT` 限制单次最大跨度（`end - start < 16 << 32`，未对齐时最多触及 17 个高 32 位分片），防止恶意全 64-bit 范围打爆内存。
   - `RB.RANGE` / `RB.SCAN` 具备结果集上限保护；所有解码入口（RDB / `RB.IMPORT` / `RB.LOADCHUNK`）强制执行容器规范化（`Run <= 2048 runs`、`Bitset > 4096 card`），`aof_rewrite` 每个 `RB.LOADCHUNK` 的载荷上限为 `max(16384, aof-chunk-bytes)` 字节，默认 64 KiB，最大 16 MiB。

## 4. 持久化格式、复杂度与运维边界

- **二进制线格式与 RDB 布局**：
  - RDB 类型名 `GmBitmap-`（`encver = 1`），依次序列化高 32 位分片数、递增有序的 `(high32, container_count)`、以及各容器的 `(key16, type_tag, payload)`（`Array`: `card + uint16[]`；`Bitset`: 固定 `1024 × uint64`；`Run`: `n_runs + (start, len_minus_1)[]`）。
  - `RB.EXPORT`/`RB.IMPORT` 与 `RB.LOADCHUNK` 复用 `bitmap_codec` 编解码器，解码前先执行字节长度边界预检，防范恶意截断/放大载荷。
- **典型时间与空间复杂度**：
  - 点查/点写（`RB.GET`/`RB.ADD`）：$O(\log S + \log C)$（$S$ 为高 32 位分片数，32-bit 场景 $S=1$ 零跳转；$C$ 为单分片容器数，Array 容器内二分查找，Bitset 容器 $O(1)$）。
  - 零物化分析（`RB.OPCARD`/`RB.INTERSECTS`/`RB.SUBSET`/`RB.JACCARD`）：按基数升序早停，Bitset × Bitset 走单遍 NEON/AVX2 融合 `POPCNT`，零目标 Key 分配与零写放大。
  - 多路 `RB.OP OR`/`XOR`：采用最小堆两两合并，中间拷贝开销 $O(\log K)$。
- **运维配置与观测**：
  - 原生 `CONFIG GET/SET/REWRITE` 支持 `GeminiBitmap.aof-chunk-bytes` 与 `GeminiBitmap.auto-optimize-on-op`。
  - `INFO GeminiBitmap` 暴露 `version`、`git_sha`、`simd_backend`（`neon` / `avx2` / `scalar`）及操作/持久化计数。
