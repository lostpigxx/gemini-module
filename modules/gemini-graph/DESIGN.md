# gemini-graph 设计文档

## 1. 概述

`gemini-graph`（`gemini_graph.so`，模块名 `GeminiGraph`，RDB 类型 `GmGraph--`）是面向 **Valkey 9.1+（9.1.1+）** 的 Clean-room C++20 内存属性图模块。它采用标准 Redis 原语路线（18 条 `G.*` 命令），与 `gemini-search` 保持 0% 代码重叠，专注 AI Agent 记忆与 GraphRAG 所需的拓扑存储、Bi-Temporal 时序演进、多跳子图提取与 Personalized PageRank 排序。

## 2. 源码结构与跨平台隔离

| 文件 | 职责 | 是否包含 `valkeymodule.h` |
|---|---|---|
| `include/gemini_alloc.h` | `ValkeyModule_Alloc` / `std::malloc` 测试桩及 `RmAllocator<T>`（`GEMINI_TESTING`） | 仅非测试构建 |
| `graph_types.h` | `NodeId`/`EdgeId`/`SymId`、`TemporalSpan`、`AdjEntry`（16B）、`TimeFilter`、`GraphErr` | 否 |
| `graph_symbol.h/.cc` | 图内字符串驻留表 `SymbolTable` 与 24B SSO `PropValue` | 否 |
| `graph_store.h/.cc` | `Graph` 存储引擎：`NodeStore`、`EdgeStore`、`ExtIdMap`、出入双邻接表、`LabelIndex`、CRUD 与 `SupersedeEdge` | 否 |
| `graph_traversal.h/.cc` | `QueryNeighbors`、多源有界 `ExtractSubgraph`、无权 BFS / 带权 Dijkstra `FindShortestPath` | 否 |
| `graph_algo.h/.cc` | 稀疏活跃前沿 `ComputePPR`（Personalized PageRank） | 否 |
| `graph_codec.h/.cc` | `GMGR` v1 紧凑二进制编解码器、64 KB 分块与表示无关 Canonical 128-bit Digest | 否 |
| `graph_type.h/.cc` | `GmGraph--` RDB / AOF / `mem_usage2` / `copy2` / `free_effort2` / `digest` 回调。已注册的 `defrag` 直接返回，不移动图对象。 | 是 |
| `graph_commands.h/.cc` | 18 条 `G.*` 命令、`*` 时间戳确定性复制、`KeySpecs` 与 ACL | 是 |
| `gemini_graph_module.cc` | `ValkeyModule_OnLoad` 单入口（官方 `valkeymodule.h`）、`CONFIG` 与 `INFO GeminiGraph` | 是 |

## 3. 核心设计要点

1. **紧凑内存与缓存友好布局**：
   - `AdjEntry` 严格 16 字节（单条 64B Cache Line 连续装载 4 条边），内联 `neighbor`、`edge_id`、`type_id` 与 `flags`（`deleted` / `expired`）。默认 `AT CURRENT` 用内联标志判断有效期是否没有上界，不检查当前时钟。指定 `AT ts` 按左闭右开区间判断。
   - `PropValue` 严格 24 字节，支持 ≤ 15 字节内联 SSO；Label / EdgeType / Property Key 统一由 `SymbolTable` 驻留为 `uint32_t`。
   - 删边/删点采用邻接表墓碑标记 + 超过 25% 自动原地压缩，避免高频写场景内存碎片。
2. **一等公民 Bi-Temporal 记忆模型**：
   - 每条边记录 `(valid_from_ms, valid_to_ms, created_ms, superseded_by)`。
   - `G.EDGE.SUPERSEDE` 原子失效旧边并写入新边，同时保留完整历史时间切片（`AT <ts>` / `AT ALL`）。
   - `G.EDGE.SET` 和 `G.EDGE.EXPIRE` 修改的边界不得跨过前驱终点或后继起点。相邻窗口可以留空。
     旧 AOF 和复制流中的历史重叠按原样恢复，不阻碍独立的权重或属性更新。
   - 所有带 `*` 或默认当前时间的写命令在主节点解析为具体毫秒整数后经 `RedisModule_Replicate` 广播，确保主从 `PSYNC` 一致性。
3. **持久化与表示无关摘要**：
   - RDB 保存紧凑 `GMGR` v1 流，节点槽位密集重排，同时保留存活边的原始 `EdgeId`（配合最小堆 `free_edges_` 确定性复用），确保 RDB 重载、AOF 重写增量重放、`COPY` 与 `PSYNC` 主从复制下 `EdgeId` 严格一致。
   - AOF 重写按 64 KiB 分块。交互式 `G.LOADCHUNK` 按数据库和键绑定客户端，连续递增接收。
     同连接冲突的首块会终止暂存，其他连接无法追加或覆盖。最终解码成功后再次核对目标类型。
     旧 AOF 和复制流回放跨类型替换时，安装成功后发出删除旧文档的键空间通知，清理关联索引。
   - 解码拒绝悬空后继、多个前驱或成环的替代链。`DEBUG DIGEST` 按外部 ID 排序节点，
     从每个链头依次混入边和属性内容，再将各链的 128 位摘要排序后汇总。升级后需重新采集摘要基线。

## 4. 持久化格式、复杂度与运维边界

- **二进制线格式（`GMGR` v1）与 `EdgeId` 保真**：
  - RDB 类型名 `GmGraph--`（`encver = 1`），使用紧凑 `GMGR` 魔数头 + 版本号，仅编码仍被引用的符号，并同步重映射标签、边类型及属性键。运行中的符号表在重载后回收旧条目。依次写入 `SymbolTable`、活跃节点表（密集重排 `NodeId`）、活跃边表（显式保留原始 `EdgeId`、端点、类型、权重、`(valid_from, valid_to, created_ms, superseded_by)` 及属性）。
  - 解码重建双向邻接表、外部 ID 和标签索引。首个空洞之前保留连续边槽，后续存活边按 ID 放入有序表。
    空洞压缩为半开区间，新删除的 ID 进入最小堆。分配时取两者最小值。已有稀疏尾部时，
    填空洞和追加仅插入有序表，避免一次写入搬移整段存量边。`G.EDGE.ADD` 归入慢命令。
- **典型复杂度与防护上限**：
  - 节点哈希查找平均为 $O(1)$，连续边槽按 ID 直接访问，稀疏边按有序表查找。删除、过期、替代边以及改变 CURRENT 状态的 `G.EDGE.SET` 可扫描源点出边表和终点入边表。仅改权重无需扫描。属性和标签的有序数组插入、删除可能移动后续元素。删点按邻居分组，每个方向只扫描一次对端邻接表，再批量压缩墓碑。
  - `G.NODE.SET` 和删点维护标签索引，每个变动标签可能移动该标签下的全部节点 ID。`G.INFO` 统计需遍历节点和边槽。`G.NEIGHBORS` 和 `G.DEGREE` 可扫描整个邻接表。
  - 标签分页从 `lower_bound(cursor)` 继续，游标指向上次最后返回的节点 ID 的下一槽位。
    删除已扫描项不会跳过后续存活项。重建节点 ID 或替换图后应从零重新扫描。
  - `G.SUBGRAPH` 和 `G.SHORTESTPATH` 受 `GeminiGraph.max-depth` 限制。`default-max-nodes` 和 `default-max-edges` 仅为子图默认值，客户端可分别覆盖到 4294967295。高扇出查询仍可能长时间占用主线程。
  - 子图遍历仅将已输出的种子记入访问集合。带权最短路径将溢出候选排在所有有限候选之后。
    选中路径的累计权重不能表示时返回错误。
  - 新边按插入顺序追加，重载、全量同步和 `COPY` 按边 ID 重建邻接表。ID 复用后，截断结果与等长路径的选择可能改变。
  - 个性化 PageRank（`G.PPR`）：维护稀疏活跃前沿（`n <= 16384` 直接走 SoA 密集数组，大图先走扁平开放寻址表、前沿扩张时自动晋升为密集数组），按节点惰性缓存过滤并归一化后的转移边（消除逐迭代 `EdgeStore` 查找与重复除法），并在 L1 变化量 `< 1e-6` 时提前收敛；迭代次数受 `GeminiGraph.ppr-max-iters` 上限保护。
  - `G.SUBGRAPH` 支持可选 `COMPACT` 标志，以轻量 3 元数组 `[src, dst, type]` 替代 9/10 字段时间边 Map；`G.PPR` 返回 `[{"node": ..., "score": ...}, ...]` Map 列表，与 `G.NEIGHBORS` 保持一致。RESP3 原生返回 Bool（`found`/`truncated`）与 Double（`weight`/`total_weight`/`score`/`dead_adj_ratio`），领域错误采用统一大写前缀（`GNODENOTFOUND`/`GNODEEXISTS`/`GEDGENOTFOUND`/`GSUPERSEDED`/`GDEPTHLIMIT`/`GOVERFLOW`）。
  - `G.PPR` 分别验证等权和带权的完整语法，歧义时要求前置 `TYPES` 或 `WEIGHTED_SEEDS`。
    种子权重和同一节点的邻边权重分别按最大值缩放后归一化。
  - 写命令关闭隐式变更通知，数据实际改变时显式触发 `WATCH`。内存估算包括节点记录和外部 ID 索引的堆缓冲。
  - `INFO GeminiGraph` 中的持久化计数仅统计本进程的逐键回调。后台任务状态以服务端 `INFO persistence` 为准。
- **与 `gemini-search` 的组合模式（GraphRAG）**：
  - 两者保持 0% 代码耦合：业务侧先调用 `FT.HYBRID` 召回带权重的种子实体，再通过 `G.PPR ... WEIGHTED_SEEDS` 或 `G.SUBGRAPH` 沿 Bi-Temporal 记忆图扩展多跳上下文（已由 `graph_agent_e2e_test.tcl` 端到端验证）。
