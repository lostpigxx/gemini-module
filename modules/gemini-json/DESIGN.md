# gemini-json 设计文档

## 1. 概述

### 1.1 产品定位
`gemini-json`（`gemini_json.so`）是面向 **Valkey 9.1+**（基线 Valkey 9.1.1）的 Clean-room C++20 JSON 数据类型模块，提供与 RedisJSON 命令集兼容的 JSONPath 读写、数组/对象/字符串/数值原地操作、RFC 7396 Merge Patch、RDB/AOF 持久化及与 `gemini-search`（`ON JSON`）联动的 keyspace 通知。

### 1.2 支持命令列表

| 类别 | 命令 |
|---|---|
| 读写与合并 | `JSON.SET`, `JSON.GET`, `JSON.MGET`, `JSON.MSET`, `JSON.MERGE`, `JSON.DEL`, `JSON.FORGET` |
| 类型与状态 | `JSON.TYPE`, `JSON.CLEAR`, `JSON.TOGGLE`, `JSON.RESP`, `JSON.DEBUG` |
| 数组操作 | `JSON.ARRAPPEND`, `JSON.ARRINDEX`, `JSON.ARRINSERT`, `JSON.ARRLEN`, `JSON.ARRPOP`, `JSON.ARRTRIM` |
| 字符串操作 | `JSON.STRAPPEND`, `JSON.STRLEN` |
| 数值操作 | `JSON.NUMINCRBY`, `JSON.NUMMULTBY` |
| 对象操作 | `JSON.OBJKEYS`, `JSON.OBJLEN` |

- 全命令已接入动态 `KeySpecs`（含 `JSON.MGET`、`JSON.MSET`、`JSON.DEBUG`），支持 Cluster 路由校验与 ACL。

---

## 2. 架构与数据结构设计

### 2.1 源码结构

| 文件 | 职责 |
|---|---|
| `json_value.h / .cc` | 紧凑 DOM（`JsonValue`、`ObjEntry`、Object 哈希索引、深度限制 `kMaxJsonDepth = 128`） |
| `json_simd.h` | 跨平台字符扫描内核（ARM NEON / x86-64 SSE2 / 64-bit SWAR 回退） |
| `json_parse.h / .cc` | 高吞吐递归下降 JSON 解析器（含深度/长度/非法转义防护） |
| `json_serialize.h / .cc` | 向量化块拷贝 JSON 序列化器与缩进/格式选项 |
| `json_path.h / .cc` | JSONPath 解析器、LRU 路径缓存、预编译正则与 RFC 9535 Filter 求值引擎 |
| `json_type.h / .cc` | Valkey 9.1 `ValkeyModuleType` 回调（RDB、AOF、`mem_usage2`、`copy2`、`free_effort2`、`defrag`、`digest`） |
| `json_commands.h / .cc` | 全部 `JSON.*` 命令入口、参数校验、KeySpecs 与 keyspace 通知 |
| `gemini_json_module.cc` | `ValkeyModule_OnLoad`、`CLUSTER MIGRATESLOTS` 支持与 `COMPAT` 模式开关 |
| `include/gemini_alloc.h` | `ValkeyModule_Alloc` / 标准分配器测试桩统一封装（`GEMINI_TESTING`） |

### 2.2 紧凑 DOM 内存布局（Phases 1–10）
- **`JsonValue`（16 字节，直接命中 jemalloc 16B size class）**：
  - 区分 `kNull`、`kBool`、`kInteger`（`int64_t` 与 `kFlagUnsigned` 标记的 `uint64_t` 精确大整数，零额外内存）、`kNumber`（`double`，序列化保真补 `.0`）、`kString`、`kArray`、`kObject`。
  - **短字符串内联（SSO）**：`<= 13` 字节的字符串直接内联在 16B 节点中，零额外堆分配；堆字符串（`HeapStrData`）与数组（`ArrayHeader`）采用 8B 头 + 数据单次连续分配，空容器零额外分配。
  - **紧凑数值数组（Typed Numeric Array）**：纯有符号整数数组（`kFlagIntArray`）与纯浮点数组（`kFlagDoubleArray`）直接以连续 `int64_t[]` / `double[]`（8 字节/元素）存储，零子节点堆分配；混合整数与浮点或遇到无符号整数/非数值元素时透明按需退化（`EnsureBoxedArray`）以严格保留逐元素类型，并在 Parser、Serializer、Clone、Destroy、Defrag、Digest、RDB 二进制持久化（`kTagIntArray`/`kTagDoubleArray`/`kTagUnsigned`）、`JSON.ARR*`/`JSON.RESP` 全路径走零装箱快路径。
- **`ObjectData`（24B 头 + 内联 `ObjEntry[]`）与有序哈希对象**：
  - `ObjectData` 与 `ObjEntry[]`（24B/槽，含 `<= 11B` 短键内联 SKO）合并为**单次连续分配**，彻底省去每对象独立分配 `ObjectData` 的开销；解析结束时自动调用 `ObjectShrinkToFit()` / `ArrayShrinkToFit()` 消除 2× 几何扩容残留空槽。
  - 对象在字段数 `> 16`（`kObjHashThreshold = 16`）时按 `0.75` 最大负载因子建立 2 的幂开放寻址哈希索引 `hash_idx`，小对象零哈希表开销，大对象保持按插入顺序遍历与均摊 $O(1)$ 查找/更新/删除（墓碑标记 + 阈值压缩）。

### 2.3 SWAR / SIMD Parser & Serializer
- `json_simd.h` 提供 `FindNextSpecialInString`（检测 `"`、`\`、`< 0x20`、`>= 0x80`）与 `FindNextEscapeInSerialize`（检测 `"`、`\`、`< 0x20`）。
- 编译期自动分派 ARM64 NEON（16B/step）、x86-64 SSE2（16B/step）或通用 64-bit SWAR（8B/step），尾部不足向量宽度安全落回标量循环，ASan/UBSan 零越界。
- 序列化器通过抽样递归估算容量（`EstimateReserve`）一次预分配目标缓冲区，并在无缩进紧凑模式下走无分支快路径；浮点数通过 `FormatJsonDouble` 保证最短表示无 `.`/`e` 时自动补 `.0`，确保 `COMPAT` RDB 与 AOF 重写后不丢失 `number`/`integer` 类型区分。

### 2.4 JSONPath 与 RFC 9535 过滤引擎
- **路径缓存**：所有 `JSON.*` 命令统一通过 `ParsePathCached` 复用解析后的 `JsonPath` AST，热路径解析开销接近零。
- **正则预编译（Thompson NFA）**：Filter 中的正则模式在解析阶段一次性编译为二进制安全、UTF-8 感知、线性时间（防 ReDoS）的 RAII Thompson NFA（`CompiledRegex` / `std::shared_ptr`），正确处理内嵌 `U+0000` 字符。标准函数 `match()` / `search()` 按 RFC 9485 I-Regexp 解析（`^` 与 `$` 为普通字面字符，`.` 排除 `\n` 与 `\r`，`match()` 隐式全串匹配、`search()` 子串匹配）；扩展运算符 `=~` 保留 ERE 锚点（`^`/`$`）与任意字符 `.` 语义。
- **RFC 9535 函数**：支持 `length()`、`count()`、`match()`、`search()`，可与比较运算及 `&&`/`||`/`!` 任意组合。
- **DoS 求值预算**：对递归下降（`..`）、通配符展开与 Filter 求值步数设置上限，防止畸形路径打挂主线程。

---

## 3. 持久化、运维回调与 `gemini-search` 联动

### 3.1 RDB 双模式持久化
- **原生二进制模式（默认，`encver = 2`）**：按紧凑类型标签直接序列化 DOM 树，跳过二次 JSON 文本解析。
- **兼容文本模式（`--geminijson.compat-mode yes`，`encver = 3`，type name `ReJSON-RL`）**：新键使用 UTF-8 JSON 文本。两种模式均注册 `GmJsonDo-` 和 `ReJSON-RL`，可双向读取。已有键保留原类型和编码，切换配置后执行 SAVE 仍可能生成混合快照。迁移到仅支持一种格式的系统前需逐键转换并检查类型。
- 反序列化包含完整的字节级截断、非法类型/长度、超深嵌套（`> 128`）防护，经字节级模糊测试验证。

### 3.2 Valkey 9.1 ModuleType 回调
- `AofRewriteJson`：写出 `JSON.SET <key> $ <json>`。
- `CopyJson2`：独立深拷贝 DOM 树（支持 `COPY`）。
- `FreeEffortJson2`：按子树规模返回释放代价，使大文档 `UNLINK` 走异步 lazy-free。
- `DefragJson`：递归迁移 `JsonValue`、数组、对象表、长字符串与堆键缓冲区，支持 `activedefrag`。
- `JsonMemUsage` / `DigestJson`：精确统计 DOM 内存占用与确定性摘要。

### 3.3 Keyspace 通知
- 所有写命令（`JSON.SET`/`DEL`/`MERGE`/`ARR*`/`STR*`/`NUM*`/`CLEAR`/`TOGGLE`）均调用 `RedisModule_NotifyKeyspaceEvent`，触发 `gemini-search` 的 `ON JSON` 实时增量建索引。

---

## 4. 性能基线与测试体系

### 4.1 性能基线（`json_bench`，Apple Silicon ARM64 NEON）

| 指标 | 实测结果 |
|---|---:|
| `sizeof(JsonValue)` / `sizeof(ObjEntry)` | `16 B` / `24 B`（`<=13B` SSO / `<=11B` SKO，单次分配 `ObjectData+ObjEntry[]`） |
| 100k 整数数组 DOM 内存（Typed Array） | **`800 KB`**（`8.0 B/elem`，含 `ShrinkToFit`，较装箱省 **75%+**） |
| Parse small (`~110 B`) / large (`~1 MB`) | `347.5 MB/s` / `316.3 MB/s` |
| Parse / Serialize 256 KB clean string (SIMD) | `20.3 GB/s` / `25.5 GB/s` |
| Serialize large (`~1 MB`) / escaped (`~200 KB`) | `591 MB/s` / `1,480 MB/s` |
| Object build (`5k keys`) | `118.3 us/op` |
| Path cached + eval (`$.records[150].name`) | `0.03 us/op` |
| RDB Binary / Text Load (`~50 KB`) | `99.9 us/op` / `97.1 us/op` |

详细演进记录见 [audit-and-optimization-plan.md](../../doc/gemini-json/audit-and-optimization-plan.md) 与 [optimization-plan-v2.md](../../doc/gemini-json/optimization-plan-v2.md)。

### 4.2 测试矩阵
- **GTest（普通 + ASan/UBSan）**：6 套单测（`json_value_test`、`json_parse_test`、`json_path_test`、`json_rdb_test`、`json_asan_test`、`json_stress_test`），含 RDB 截断/篡改模糊测试、浮点 `.0` 保真与 `uint64_t` 大整数边界单测。
- **Tcl 集成测试**：`modules/gemini-json/tests/tcl/json_test.tcl`（137 用例，含 `COPY`、`activedefrag`、KeySpecs、Compat RDB、Typed Numeric Arrays、空路径/legacy 严格报错与 `uint64_t` 保真）。
- **SDK 兼容、Cluster & Soak**：`ci/sdk_compat_test.py`（`redis-py` RESP2/RESP3）、`ci/json_cluster_test.py`（3 节点 Valkey 9.1 Cluster `COMPAT` 路由、`MOVED`、`CROSSSLOT` 与 `MIGRATE`）、`ci/cluster_test.py`、`ci/all_modules_atomic_slot_migration_test.py` 与 `ci/json_soak_test.py`（RESP2/RESP3 长稳压测）。
