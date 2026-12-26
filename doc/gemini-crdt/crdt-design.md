# gemini-crdt 多活无冲突复制数据类型模块设计

> 当前主线以 [Valkey 9.1.5](../../modules/gemini-crdt/README.md) 为基线。下文中的旧版本仅用于说明当时的设计或验收环境。

> **文档状态**：设计提案 / 待审计（RFC），审计通过后进入实现  
> **基线版本**：`main` @ `e4ebd36`（`v1.5.2` 之后，已含 `gemini-ratelimit`）  
> **目标平台**：Redis 7（7.2.11）与 Valkey 9（9.0.x / 9.1.x），C++20，`-fno-exceptions`，单 `.so` 双入口（`RedisModule_OnLoad` + `ValkeyModule_OnLoad`）  
> **适用范围**：新增 `modules/gemini-crdt`（`gemini_crdt.so`，模块名 `GeminiCRDT`，RDB 类型 `GmCRDT---`，命令前缀 `CRDT.*`）、`examples/crdt_syncer/`、`ci/` 下的新增测试，以及共享构建与 CI 文件的接入  
> **Clean-room 声明**：本设计仅依据第 17 节所列公开学术文献与 Redis 7 / Valkey 9 公开 Module API（`redismodule.h`）独立完成，不参考任何商业 CRDT 数据库的源码、私有协议或内部文档。

---

## 目录

1. [背景、目标与非目标](#1-背景目标与非目标)
2. [总体架构](#2-总体架构)
3. [数据模型与语义](#3-数据模型与语义)
4. [增量同步协议](#4-增量同步协议)
5. [墓碑回收与因果稳定点](#5-墓碑回收与因果稳定点)
6. [编码格式](#6-编码格式)
7. [持久化与复制](#7-持久化与复制)
8. [命令参考](#8-命令参考)
9. [配置与运行指标](#9-配置与运行指标)
10. [跨机房同步器示例](#10-跨机房同步器示例)
11. [Redis 7 与 Valkey 9 兼容](#11-redis-7-与-valkey-9-兼容)
12. [源码结构与跨平台链接隔离](#12-源码结构与跨平台链接隔离)
13. [测试计划](#13-测试计划)
14. [实施计划与提交划分](#14-实施计划与提交划分)
15. [已知限制](#15-已知限制)
16. [待定取舍](#16-待定取舍)
17. [参考文献](#17-参考文献)

---

## 1. 背景、目标与非目标

### 1.1 背景

开源 Redis 与 Valkey 采用单主异步复制：同一数据集只有一个可写主节点，从节点按复制流顺序重放写命令。跨地域部署时，如果多个机房各自接受写入（多活，Active-Active），常见做法是在应用层双写，或用脚本把一个机房的写命令回放到另一个机房。并发写入同一个键时，这类做法会产生三类问题：

1. 计数丢失：两个机房同时对同一计数器执行增量，以整值同步时一方的结果覆盖另一方。
2. 集合覆盖：一个机房删除某成员的同时另一个机房新增同一成员，最终结果取决于回放顺序，各机房可能长期不一致。
3. 字段覆盖：两个机房修改同一实体的不同字段，以整值同步时一方的修改被另一方覆盖。

无冲突复制数据类型（Conflict-free Replicated Data Type，CRDT）为每种数据类型定义一个满足交换律、结合律和幂等律的合并运算，使各副本以任意顺序、任意次数接收彼此的状态后收敛到同一结果。本模块以 Redis 7 / Valkey 9 原生模块的形式提供 CRDT 数据类型、增量同步命令和跨机房同步器示例，不修改服务端内核的复制协议。

### 1.2 设计目标

| 编号 | 目标 | 验收标准 |
|---|---|---|
| G1 | 数据类型完整 | 提供 PN-Counter、OR-Set、LWW-Register、MV-Register、OR-Map 五种类型，语义符合第 3 节定义，并由基于事件因果图的语义判定测试覆盖并发场景。 |
| G2 | 增量同步 | `CRDT.DELTA` 按请求方的因果上下文提取增量，`CRDT.MERGE` 的合并运算满足交换律、结合律、幂等律；增量合并的结果与全量合并的结果一致。 |
| G3 | 墓碑有界 | 墓碑在因果稳定后回收；各站点持续同步时，墓碑数量随时间回落到零。计数器的槽与偏移不在此列，其增长方式见第 15 节。 |
| G4 | 时钟漂移容忍 | 事件时间戳由混合逻辑时钟（HLC）生成；因果上的后继写入在任何时钟偏差下都覆盖其前驱写入；点的唯一性与因果上下文的正确性不依赖时钟。 |
| G5 | 工程标准一致 | 紧凑二进制 RDB、分块 AOF 重写、确定性主从复制、`DEBUG DIGEST`、KeySpecs 与 ACL、原生 `CONFIG`、`INFO GeminiCRDT`、跨平台链接隔离、GTest + Tcl + Sanitizer + Benchmark，与仓库现有模块的组织方式一致。 |
| G6 | 双引擎 | 同一个 `gemini_crdt.so` 在 Redis 7.2.11、Valkey 9.0.5、Valkey 9.1.0 上加载运行；Redis 7 生成的 RDB 可由 Valkey 9 加载。 |

### 1.3 非目标

- 不提供跨键原子性与跨站点事务。每个键是一个独立的 CRDT 对象，各自收敛。
- 不拦截 Redis 原生的 `DEL`、`UNLINK`、`EXPIRE`、`FLUSHDB` 等删除操作。它们只作用于本站点，被删除的数据会由其他站点同步回来；跨站点的删除语义由 `CRDT.CLEAR` 提供（7.5 节）。
- 不支持 CRDT 键在键名或库号之间搬移后继续同步。`RENAME`、`MOVE`、`COPY`、`SWAPDB` 与以另一键名 `RESTORE` 之后，对象只允许读取（3.4 节）。
- 不提供跨站点的强一致读。读命令返回本站点当前已合并的状态。
- 同步器示例只实现直连与 HTTP 两种传输方式，Kafka 与 NATS 只定义适配接口。
- 不追求与任何商业 CRDT 产品的命令或协议兼容。

---

## 2. 总体架构

### 2.1 术语

| 术语 | 定义 |
|---|---|
| 站点（site） | 一个独立接受写入的 Redis / Valkey 部署单元，通常对应一个机房。一个站点包含一个或多个分片，每个分片由一个主节点及其从节点组成；由配置项 `GeminiCRDT.site-id` 标识，同一站点的所有节点配置相同的站点标识。 |
| 主节点时期（epoch） | 节点进程从加载模块或被提升为主节点开始、到进程退出或降为从节点为止的连续时期。进程内以全局计数器 `epoch` 标识，每次进入新的时期加一。 |
| 写入者（writer） | 产生本地事件的单位，标识为 `(站点, wid)`，`wid` 为 64 位随机数。一个写入者只属于一个节点上的一个对象实例在一个主节点时期内的本地写入（3.1 节）。 |
| 事件 | 主节点上一次改变 CRDT 状态的本地操作，例如一次集合新增、一次计数器增量或一次字段删除。 |
| 点（dot） | 事件的标识 `(写入者, t)`，其中 `t` 是事件的 HLC 时间戳。 |
| 混合逻辑时钟（HLC） | 由物理毫秒时间与逻辑计数组合而成的 64 位时间戳，在进程内单调递增，并随接收到的时间戳推进。 |
| 因果上下文 | 一个副本已知的点的集合，按写入者以有序区间表示（3.3 节），即版本向量加点云的形式（Dotted Version Vector，DVV）。 |
| 点存储 | 键中当前存活的数据条目集合，每个条目携带产生它的点。 |
| 移除集 `D_r` | 事件 `r` 观察到并移除的点的集合，例如删除集合成员时该成员当时的全部存活点。 |
| 墓碑 | 记录 `r → D_r`，用于把移除信息随增量传给其他站点，因果稳定后回收。 |
| 增量（delta） | 由 `CRDT.DELTA` 生成、由 `CRDT.MERGE` 合并的二进制状态片段。 |
| 基准上下文 | 计算增量时所依据的请求方上下文，随增量一起传递（4.2 节）。 |
| 因果稳定 | 所有已知站点的因果上下文都包含事件 `r` 时，称 `r` 在本站点因果稳定。 |
| 回收下界（gc floor） | 已回收墓碑所对应事件的集合，以因果上下文表示。 |
| 键名绑定 | 对象记录的创建位置（库号与键名）的摘要，用于识别被搬移到其他键名的对象（3.4 节）。 |

文中“从节点”专指 Redis / Valkey 主从复制中的 replica，“站点”专指 CRDT 意义上的独立写入单元，两者不混用。

### 2.2 模块组成与分层

```mermaid
flowchart TB
    Client["Client（redis-cli / redis-py）"] -->|"CRDT.* 读写命令"| Cmd

    subgraph SO["gemini_crdt.so"]
        Cmd["命令层 crdt_commands.cc<br/>参数解析 · 写入者与本地事件 · 键名绑定检查 · 复制 · 键空间通知"]
        Type["类型回调层 crdt_type.cc<br/>RDB · AOF 重写 · DEBUG DIGEST · COPY"]
        subgraph Core["纯 C++ 核心层（不包含 redismodule.h）"]
            Hlc["crdt_hlc<br/>混合逻辑时钟"]
            Ctx["crdt_context<br/>区间式因果上下文"]
            Obj["crdt_object<br/>五种类型 · 合并 · 增量提取 · 墓碑回收"]
            Codec["crdt_codec<br/>二进制编码 · 校验 · 规范摘要"]
        end
        Cmd --> Obj
        Type --> Codec
        Obj --> Ctx
        Obj --> Hlc
        Codec --> Obj
    end

    Syncer["跨机房同步器示例<br/>examples/crdt_syncer"] -->|"CRDT.CONTEXT / CRDT.DELTA"| Cmd
    Syncer -->|"CRDT.MERGE（远端站点）"| Remote["其他站点的 gemini_crdt.so"]
    Cmd -->|"CRDT.MERGE / CRDT.GC 进入复制流与 AOF"| Replica["本站点从节点"]
```

| 层 | 文件 | 职责 |
|---|---|---|
| 核心层 | `crdt_hlc.*`、`crdt_context.*`、`crdt_object.*`、`crdt_codec.*`、`crdt_types.h`、`rm_alloc.h` | 数据结构、合并运算、增量提取、墓碑回收、编码与校验。全部可在不加载服务端的情况下单元测试。 |
| 类型回调层 | `crdt_type.*` | `GmCRDT---` 数据类型的 RDB、AOF 重写、`mem_usage2`、`copy2`、`free_effort2`、`digest` 回调。 |
| 命令层 | `crdt_commands.*` | 25 条 `CRDT.*` 命令、KeySpecs 与 ACL 分类、写入者管理、键名绑定检查、复制与键空间通知、`CRDT.LOADCHUNK` 暂存区。 |
| 入口 | `redis_crdt_module.cc` | 双入口、`CONFIG` 注册、`INFO GeminiCRDT`、服务端事件订阅（`FlushDB`、`SwapDB`、`Loading`、`ReplicationRoleChanged`）。 |

### 2.3 数据流

模块涉及三类数据流：

1. **本地写入**：客户端在站点主节点执行写命令。命令层检查键名绑定，取得该对象在当前主节点时期的写入者（没有时生成），分配新点，构造只含该事件的事件增量 `δ`，用与远端合并相同的合并函数把 `δ` 应用到本地对象，然后把 `CRDT.MERGE key δ` 写入复制流与 AOF。
2. **站点间同步**：同步器取出目标站点上一次返回的因果上下文 `C_q`，在源站点执行 `CRDT.DELTA key CONTEXT C_q` 得到增量，在目标站点执行 `CRDT.MERGE key Δ`，再缓存目标站点返回的新上下文供下一轮使用。
3. **主从复制**：从节点按复制流重放 `CRDT.MERGE` 与 `CRDT.GC`。两者都是状态的确定性函数，主从状态一致，`DEBUG DIGEST-VALUE` 相同。

```mermaid
sequenceDiagram
    participant A as 站点 dc1 主节点
    participant S as 同步器
    participant B as 站点 dc2 主节点
    participant BR as dc2 从节点

    Note over A: CRDT.SET.ADD cart:42 apple<br/>写入者 w1 分配点 (w1, t1)，应用事件增量
    S->>S: 读取缓存的 dc2 上下文 C_q（首次为空）
    S->>A: CRDT.DELTA cart:42 CONTEXT C_q
    A-->>S: Δ（基准 C_q、C_q 之外的条目、墓碑、上下文区间、站点上下文表）
    S->>B: CRDT.MERGE cart:42 Δ
    B->>B: 基准检查，合并，按因果稳定点回收墓碑
    B->>BR: 复制流：CRDT.MERGE cart:42 Δ（可附带 CRDT.GC cart:42 FLOOR F）
    B-->>S: changed=1, context=dc2 合并后的上下文
    S->>S: 缓存 dc2 的新上下文
```

---

## 3. 数据模型与语义

### 3.1 写入者与点

点必须满足两个条件。第一是唯一性：同一个点只对应一份内容。第二是声明真实：副本在因果上下文中声明已知的点，必须确实已经应用到本副本；否则其他站点会按“见过却不持有”的规则（3.6 节）把对应条目判为已删除。

本地数据可能因以下操作丢失：`DEL`、过期、内存淘汰、`FLUSHDB` / `FLUSHALL`、进程重启时 AOF 末尾尚未落盘的写入、故障切换时从节点尚未复制的写入。丢失之前产生的事件可能已经被同步器送到其他站点。如果点以站点为单位编号，丢失之后再分配的点可能与丢失的点重复，新事件声明的区间也可能覆盖丢失的点。集群模式下同一站点有多个主节点，键在节点 X 上被本地删除、所在槽迁移到节点 Y 之后由同步重建时，节点 Y 的状态与时钟都无法推断节点 X 丢失了哪些点。

本设计以写入者为单位编号，规则如下：

1. 写入者标识为 `w = (σ, wid)`，`σ` 为站点标识，`wid` 为 64 位随机数，由 `RedisModule_GetRandomBytes` 生成。
2. 对象在内存中保存字段 `own = (w, epoch)`，记录本实例当前使用的写入者及其所属的主节点时期。该字段不写入 RDB，不参与复制与摘要，`copy2` 不复制它。
3. 本地写入时，若 `own` 为空或 `own.epoch` 不等于当前的全局 `epoch`，生成新的写入者并写入 `own`。
4. 节点在模块加载与每次 `ReplicationRoleChanged` 事件时把全局 `epoch` 加一，使此前的写入者全部失效，开销为 O(1)。

由此，一个写入者的全部事件都由同一个对象实例在同一个主节点时期内产生，并在产生时立即应用到该实例。该实例始终持有其写入者的全部历史。对象被删除后重建、经 RDB 或 AOF 重新加载、经 `RESTORE` 或 `MIGRATE` 写入、经历角色切换之后，后续写入都使用新的写入者，不会再以旧写入者的名义分配点或声明区间。写入者的粒度细于“站点 + 主节点时期”：进程重启与故障切换进入新的主节点时期，产生新的写入者；同一时期内本地删除后重建的键是新的对象实例，同样产生新的写入者。

**本地事件声明的上下文**。写入者 `w` 的一条命令产生事件 `t_1 < … < t_last`，事件增量声明 `w` 的区间：

```text
(m_w, t_last]       m_w = 对象上下文中 w 的最大已知时间戳；w 为新写入者时 m_w = t_1 − 1
```

键不存在时，本地写入创建新实例并生成新写入者，声明区间为 `(t_1 − 1, t_last]`，只包含本命令的新事件。键存在且写入者有效时，`w` 此前的全部事件都已在本实例中，`(m_w, t_last]` 与已有区间相接，同一写入者始终只有一个区间。

**示例**。dc1 执行 `CRDT.SET.ADD k apple`（点 `(w1, t1)`）并同步到 dc2；随后 dc1 执行 `DEL k` 与 `CRDT.SET.ADD k pear`。新实例使用新写入者 `w2`，点为 `(w2, t2)`，dc1 的上下文只有 `w2=(t2 − 1, t2]`。dc2 向 dc1 同步时，dc1 的上下文不含 `(w1, t1)`，apple 随增量送回；两站点收敛到 `{apple, pear}`。

**代价**。写入者数量随“重启、故障切换或本地删除之后再次写入”的次数增长。每个写入者在对象中占用一个写入者表项、一个上下文区间，计数器类型还占用一个计数槽（15 节，D3）。

### 3.2 混合逻辑时钟

**时间戳格式**。HLC 时间戳为 64 位无符号整数：

```text
t = (physical_ms << 16) | logical      其中 logical 占低 16 位
```

逻辑计数溢出时进位到物理部分，相当于时钟提前 1 ms。所有合法时间戳满足 `t ≤ 2^63 − 1`，可以按 RESP 整数返回。

**生成规则**。每个节点进程维护 `node_hlc`（本进程生成或接收过的最大时间戳）。生成新点时：

```text
t        = max(node_hlc + 1, now_ms << 16)
node_hlc = t
```

一条命令产生多个事件时（例如 `CRDT.SET.ADD` 一次新增多个成员），各事件依次取得连续的时间戳。写入者只存在于一个进程内，`node_hlc` 在进程内单调，因此同一写入者的时间戳严格递增；不同写入者的点由 `wid` 区分。

**接收规则**。`D` 表示配置项 `GeminiCRDT.max-clock-drift-ms`，即假设的任意两个节点之间的最大时钟偏差。合并增量时，节点用增量中出现的最大时间戳 `t_in` 推进时钟：

```text
node_hlc = max(node_hlc, min(t_in, ((now_ms + D) << 16) | 0xFFFF))
```

超过 `now + D` 的时间戳照常合并，只是不再推动本节点时钟，同时计入指标 `clock_drift_clamps`。某个站点时钟严重超前时，其他站点的时钟因此不会随之超前。截断点取 `now + D`：时钟偏差在 `D` 以内的正常节点之间，接收到的时间戳总能推进本节点时钟，HLC 保持其基本性质，即时间戳与事件的先后顺序一致，且与物理时间的差不超过 `D`；超出 `D` 的时间戳只可能来自时钟异常的节点，不予传播。

**持久化**。`node_hlc` 不持久化，进程重启后从物理时间重新开始。点的唯一性由写入者保证，不需要重启前后的时间戳连续。

**备选做法**。若以站点为单位编号，需要为每个主节点时期设定时钟下界 `B`，并要求新时期的点都不小于 `B`。按接收规则，旧主节点的时钟可以被推进到其物理时间加 `D`，两个节点的物理时间又可相差 `D`，下界至少要取 `(now_ms + 2D) << 16`；或者把接收截断改为 `now`，使下界可取 `now + D`。两种做法都依赖时钟假设，重启或切换后本站点的时间戳在一段时间内领先物理时间，并发 LWW 写入因此偏向本站点；并且两者都无法处理上文所述集群模式下跨节点的本地删除与重建。以写入者为单位编号之后，时钟下界不再需要，时钟只用于并发写入之间的 LWW 裁决。

**LWW 全序**。寄存器的“最后写入者”按 `(t, 站点名字节序, wid)` 字典序比较。点在全局唯一，因此比较结果确定。

**前提假设**。

1. 时钟偏差只影响并发写入之间的 LWW 裁决结果和截断次数，不影响收敛与删除的正确性。
2. 不同站点配置不同的 `site-id`。该假设只影响墓碑回收的成员集合：两个站点使用相同标识时，回收可能早于其中一个站点的进度，该站点随后收到全量增量（4.4 节），不会发生不一致。
3. `wid` 为 64 位随机数，同一个键内的写入者数量远小于 `2^32`，重复的概率可以忽略；合并时若发现同一点对应不同内容，计入指标 `dot_conflicts` 并记录警告日志。

### 3.3 因果上下文

因果上下文 `C` 对每个写入者保存一个有序区间列表：

```text
C[w] = [(lo_1, hi_1], (lo_2, hi_2], ...]     0 ≤ lo_1 < hi_1 < lo_2 < hi_2 < ...
```

区间互不相交且不相邻（相邻区间 `(a, b]`、`(b, c]` 规范化为 `(a, c]`）。一个区间表示“该写入者落在区间内的事件全部已知”，区间内不必每个整数都对应事件。

| 运算 | 定义 | 用途 |
|---|---|---|
| `Contains(C, (w, t))` | `t` 落在 `C[w]` 的某个区间内 | 判断点是否已知 |
| `Add(C, (w, t))` | 并入区间 `(t − 1, t]` | 应用墓碑时记录被移除的点 |
| `Union(C1, C2)` | 逐写入者区间并集并规范化 | 合并 |
| `Intersect(C1, C2)` | 逐写入者区间交集 | 计算因果稳定点 |
| `Subtract(C1, C2)` | 逐写入者区间差集 | 计算增量的上下文范围 |
| `Includes(C1, C2)` | `C2 ⊆ C1` | 全量回退判定；合并时的基准检查 |
| `MaxKnown(C, w)` | `C[w]` 最后一个区间的 `hi` | 本地事件的声明区间；`CRDT.INFO` 中的 `vv` |

**每个写入者一个区间**。设写入者 `w` 的第一个事件为 `t_1`，任一副本对 `w` 的已知范围都是 `(t_1 − 1, z]` 的形式：写入者所在实例的声明区间相接（3.1 节）；增量合并后接收方的上下文为 `R.ctx ∪ S.ctx`（4.5 节定理 2 的第 1 点，前提是基准检查通过），两个这种形式的区间的并集仍是这种形式；墓碑移除集中的点都属于源站点的上下文，不产生新的空洞。因此正常运行时每个写入者恰好一个区间，上下文等价于以写入者为下标、带起点的版本向量。编码与运算仍支持多个区间，用于处理请求方任意给出的上下文，并使解码器对任意输入都有确定的行为。

### 3.4 键名绑定

对象在创建时记录键名绑定 `binding = Hash64(库号, 键名)`，取仓库统一的 128 位规范摘要的前 8 字节，输入为库号的变长编码与键名字节。

| 时机 | 绑定的取值 |
|---|---|
| 本地写命令或 `CRDT.MERGE` 创建键 | 当前库号与命令中的键名 |
| `copy2`（`COPY`） | 沿用源对象的绑定 |
| `rdb_load`（启动加载、`DEBUG RELOAD`、全量同步、`RESTORE`、`MIGRATE`）与 `CRDT.LOADCHUNK` | 编码中保存的绑定 |
| `RENAME`、`MOVE`、`SWAPDB` | 对象实例不变，绑定不变 |

`CRDT.*` 命令执行前比较对象的绑定与当前库号、键名。不一致时，本地写命令、`CRDT.CLEAR`、`CRDT.CONTEXT`、`CRDT.DELTA`、`CRDT.MERGE`、`CRDT.GC` 返回 `CRDTKEY` 错误；`CRDT.COUNTER.GET` 等读命令与 `CRDT.INFO` 照常执行，`CRDT.INFO` 的 `binding` 字段显示 `mismatch`。

| 操作 | 结果 |
|---|---|
| `RENAME a b`、`MOVE`、`SWAPDB`、`COPY a b`、`COPY a a DB n`、以另一键名或库号 `RESTORE` | 目标位置的对象只读 |
| `RENAME b a`（改回原键名） | 绑定重新一致，恢复读写与同步 |
| 集群 `MIGRATE`（库号 0、键名不变）、以原键名 `RESTORE`、`DEBUG RELOAD`、RDB 与 AOF 加载 | 绑定一致，行为不变 |

**取舍说明**。写入者以对象实例为界（3.1 节），被搬移的对象所声明的区间只涉及它自己的写入者，其他站点同名键上的条目来自不同的写入者，搬移本身不会造成误删。绑定检查的作用在于保持同步单位的明确：同步以“库号 + 键名”为单位在站点之间对应，若允许搬移后的对象继续同步，键 `a` 在某一时刻的内容会被合并进其他站点的键 `b`，两个逻辑键的内容在所有站点上混合，并且无法撤销。检查也覆盖改名后又改回的情形：对象离开原键名期间的本地写入被拒绝，它的写入者历史保持完整，改回后可以继续使用。

需要把数据移到新键名时，应读取只读对象，在目标键上用 CRDT 写命令重新写入，再删除只读对象。

### 3.5 对象结构

每个 `GmCRDT---` 键保存一个 `CrdtObject`：

| 字段 | 内容 | 说明 |
|---|---|---|
| `type` | `COUNTER` / `SET` / `LWW` / `MVREG` / `MAP` | 首次写入或首次合并时确定，之后不可改变 |
| `binding` | 64 位键名绑定 | 3.4 节；持久化，参与 `DEBUG DIGEST`，不参与 `state_digest` |
| `own` | `(写入者下标, epoch)` 或空 | 3.1 节；只在内存中，不持久化、不复制、不参与摘要 |
| `sites` | 站点名驻留表 | 写入者与站点上下文表通过 32 位下标引用站点名 |
| `writers` | 写入者表 `(站点下标, wid)` | 点通过 32 位下标引用写入者，编码时按 `(站点名, wid)` 排序重映射 |
| `ctx` | 因果上下文 | 本对象已知的全部点 |
| `store` | 依类型而定 | 点存储（集合、寄存器、Map 寄存器字段）与计数槽（计数器、Map 计数字段） |
| `tombstones` | 有序映射 `r → D_r` | 按 `(写入者, t)` 排序，便于按区间批量回收 |
| `gc_floor` | 因果上下文 | 已回收墓碑所对应事件的集合 |
| `peers` | 站点 → 因果上下文 | 已知的其他站点因果上下文的下界，用于计算因果稳定点 |

核心层的数据结构草案（容器统一使用 `RmAllocator`，内存计入服务端 `used_memory`）：

```cpp
struct WriterId { uint32_t site; uint64_t wid; };
struct Dot { uint32_t writer; uint64_t t; };                         // 按 (writer, t) 排序

struct CounterSlot { uint32_t writer; uint64_t p, n, k, t; };        // 写入者累计增量
struct CounterBase { uint32_t writer; uint64_t bp, bn, bk, obs_t; Dot rdot; };  // 观察重置的偏移
struct CounterState { RmVector<CounterSlot> slots; RmVector<CounterBase> bases; };

struct SetState {
  RmMap<RmString, SmallVec<Dot>> members;                            // 成员 → 存活点
  RmMap<Dot, const RmString*> by_dot;                                // 点索引，支持按区间扫描
};

struct RegEntry { Dot dot; RmString value; };
struct RegisterState { RmVector<RegEntry> entries; };                // LWW 与 MV 共用

struct FieldState { RmVector<RegEntry> regs; CounterState counter; };
struct MapState {
  RmMap<RmString, FieldState> fields;
  RmMap<Dot, const RmString*> by_dot;                                // 仅索引寄存器条目
};

class CrdtObject {
  CrdtType type_;
  uint64_t binding_;
  std::optional<OwnWriter> own_;                                     // 不持久化
  SiteTable sites_;
  RmVector<WriterId> writers_;
  CausalContext ctx_, gc_floor_;
  RmMap<uint32_t, CausalContext> peers_;                             // 键为站点下标
  RmMap<Dot, RmVector<Dot>> tombstones_;
  std::variant<CounterState, SetState, RegisterState, MapState> payload_;
};
```

对象始终满足三条不变式，它们是第 4 节正确性论证的基础：

- **I1（存储包含于上下文）**：点存储、计数槽、重置偏移中的每个点都属于 `ctx`。
- **I2（移除完整）**：对 `ctx` 中的任意移除事件 `r`，有 `D_r ⊆ ctx`，且 `D_r` 中的点都不在点存储中。
- **I3（墓碑完整）**：任一曾作为点存储条目、现已不在点存储中而在 `ctx` 中的点 `d`，都存在移除事件 `r` 使 `d ∈ D_r`，并且要么墓碑 `r` 仍保留，要么 `r ∈ gc_floor`。

### 3.6 点存储的合并规则

集合、两种寄存器和 Map 的寄存器字段共用同一套点存储合并规则（dot kernel，Almeida 等，2018）。把状态记为 `(s, c, T)`，其中 `s` 是点存储条目集合，`c` 是因果上下文，`T` 是墓碑集合：

```text
(s1, c1, T1) ⊔ (s2, c2, T2) =
  s = { e ∈ s1 ∪ s2 :  e ∈ s1 ∩ s2
                     或 (e ∈ s1 且 dot(e) ∉ c2)
                     或 (e ∈ s2 且 dot(e) ∉ c1) }
  c = c1 ∪ c2
  T = (T1 ∪ T2) 中 r ∉ (floor1 ∪ floor2) 的部分
```

一个条目被保留，当且仅当双方都有它，或者没有它的一方从未见过它的点。一方见过某个点、却不持有该条目，说明该条目已被观察移除，合并结果中不再出现。这条规则既能传播移除，也能阻止已回收墓碑的条目被过时副本带回；它成立的前提是 3.1 节的声明真实。

墓碑的作用限于增量同步：增量只携带请求方未知的点（4.2 节），请求方早已持有、之后才被移除的条目只能靠墓碑通知请求方。

### 3.7 PN-Counter

计数器为每个写入者保存一个累计槽 `(p, n, k, t)`：`p` 为正增量累计，`n` 为负增量绝对值累计，`k` 为增量事件次数，`t` 为该写入者最近一次增量的点。

- **增量**：`CRDT.COUNTER.INCRBY key d` 由本实例的写入者 `w` 生成新点 `t'`，把 `w` 的槽更新为 `(p + max(d, 0), n + max(−d, 0), k + 1, t')`；`w` 为新写入者时从 `(0, 0, 0)` 开始。`p` 或 `n` 超过 `2^64 − 1` 时报错，不修改状态。
- **重置**：`CRDT.CLEAR key` 生成事件 `r`，对每个已观察到的槽 `i` 写入偏移 `(bp, bn, bk, obs_t, rdot) = (p_i, n_i, k_i, t_i, r)`。
- **取值**：

  ```text
  value = Σ_i contrib_i
  contrib_i = 0                           若 base_i.obs_t ≥ slot_i.t
            = (p_i − bp_i) − (n_i − bn_i)   否则（无偏移时 bp = bn = 0）
  ```

  用 128 位有符号整数求和；结果超出 `int64` 时以 RESP3 大数返回（RESP2 下为十进制字符串）。
- **合并**：同一写入者的两个槽取 `t` 较大者；同一写入者的两个偏移取 `obs_t` 较大者，`obs_t` 相同时取 `rdot` 较大者。写入者的全部事件都在同一实例上依次产生（3.1 节），每个新槽由前一个槽累加得到，因此同一写入者的 `(p, n, k)` 沿其事件序列单调，取较晚的槽等价于分量最大值。

重置采用观察移除语义：并发于重置的增量不被重置。示例：dc1 增 5、dc2 增 3 并互相同步后两站点均读到 8；随后 dc1 执行 `CRDT.CLEAR`，同时 dc2 再增 2。同步完成后两站点均读到 2，即 `(5 − 5) + (5 − 3)`。

故障切换的情形：dc1 主节点以写入者 `w1` 累计到 `p = 15`，该槽已同步到 dc2，但从节点只复制到 `p = 10`。从节点提升后进入新的主节点时期，再增 3 时使用新写入者 `w2`，槽为 `(p = 3)`；`w1` 的槽由 dc2 送回，`p = 15` 保持不变，合计 18。若 dc2 在此之前对 `w1` 的槽 `p = 15` 执行过重置，`w1` 的贡献为 0，合计 3。

计数槽与偏移不参与 3.6 节的点存储规则，也没有墓碑。每个写入者至多一个槽和一个偏移，元数据规模与写入者数成正比，不随回收减少（15 节，D17）。

### 3.8 OR-Set

集合采用新增优先（add-wins）的观察移除集合：

- **新增**：`CRDT.SET.ADD key m` 为成员 `m` 生成新点 `t`，并把 `m` 当前的全部存活点作为 `D_t` 写入墓碑 `t → D_t`。成员已存在时同样生成新点，使本次新增能够胜过其他站点并发的删除。
- **删除**：`CRDT.SET.REM key m1 m2 ...` 生成一个事件 `r`，`D_r` 为所列成员当前的全部存活点。所列成员都不存在时不生成事件，返回 0。
- **读取**：成员存在当且仅当它至少有一个存活点。`CRDT.SET.MEMBERS` 按成员字节序返回。

示例：dc1 删除 `apple`（观察到点 `(w1, 10)`），同时 dc2 新增 `apple`（新点 `(w2, 12)`）。合并后 `(w1, 10)` 被移除，`(w2, 12)` 不在 dc1 删除的观察范围内而保留，`apple` 存在。

### 3.9 LWW-Register 与 MV-Register

两种寄存器共用点存储：每次写入生成新点 `t`，值为 `v`，并把当前全部存活条目作为 `D_t` 写入墓碑。并发写入的条目同时保留，直到某个站点的后续写入观察到它们并将其取代。

- **MV-Register**：读取返回全部存活值，按点升序排列。无并发时只有一个值。
- **LWW-Register**：读取返回存活条目中按 3.2 节 LWW 全序最大者的值。

这种实现称为因果 LWW：因果上的后继写入一定观察到前驱，因此一定取代前驱，与双方时钟如何偏差无关；HLC 只用于在相互并发的写入之间做出确定的选择。经典 LWW 在合并时直接丢弃较小时间戳的值，当写入方时钟落后时，后发生的写入可能输给先发生的写入；因果 LWW 避免了这一点，代价是并发写入在被取代前额外占用存储（数量不超过并发写入的写入者数）。

### 3.10 OR-Map

Map 的每个字段包含两部分：寄存器条目（因果 LWW，规则同 3.9 节）与计数器状态（规则同 3.7 节）。

| 操作 | 语义 |
|---|---|
| `CRDT.MAP.SET key f v` | 为字段 `f` 写入新寄存器条目，取代 `f` 当前全部寄存器条目；若 `f` 有计数贡献，同一事件对其写入重置偏移。 |
| `CRDT.MAP.INCRBY key f d` | 对字段 `f` 的计数器增量；`f` 当前可见值为寄存器值时报错。 |
| `CRDT.MAP.DEL key f ...` | 一个事件移除所列字段的全部寄存器条目，并重置其计数器。 |
| 读取 | 字段可见当且仅当存在寄存器条目，或计数器存在未被重置的贡献（`Σ (k_i − bk_i) > 0`，按 3.7 节的规则逐写入者截断）。可见值优先取寄存器 LWW 值，否则取计数器值的十进制字符串。 |

不同站点修改同一实体的不同字段时，各字段独立合并，互不覆盖。删除字段与并发的字段更新同时发生时，更新保留（更新优先）。同一字段被一个站点当作寄存器写入、同时被另一个站点当作计数器增量时，两部分并存，读取以寄存器值为准，该字段上的 `CRDT.MAP.INCRBY` 报错，直到一次 `CRDT.MAP.SET` 或 `CRDT.MAP.DEL` 取代全部可见内容。

寄存器条目全部移除且没有计数器状态的字段从 Map 中删除。计数器状态（每写入者一个槽和一个偏移）在字段删除后仍然保留（15 节，D17）。

### 3.11 并发语义总表

| 并发场景 | 合并结果 |
|---|---|
| 两站点对同一计数器分别增 `a`、`b` | 值增加 `a + b` |
| 计数器重置与另一站点并发增 `b` | 值为 `b` |
| 计数器所在主节点故障切换，部分增量只到达其他站点 | 新主节点使用新写入者，旧写入者的槽由其他站点送回，增量不丢失 |
| 集合：一站点删除 `m`，另一站点并发新增 `m` | `m` 存在 |
| 集合：两站点并发删除同一成员 | `m` 不存在，各自墓碑在因果稳定后回收 |
| 集合：一站点本地 `DEL` 后重新写入 | 其他站点的内容同步回来，与新写入合并 |
| LWW：两站点并发写入 `x`、`y` | 读取 LWW 全序较大的一方；两条目保留至下一次写入 |
| LWW：站点 B 合并 A 的写入后再写 | B 的写入胜出，与时钟偏差无关 |
| MV：两站点并发写入 `x`、`y` | 读取 `[x, y]` |
| Map：两站点并发修改不同字段 | 两个字段的修改都保留 |
| Map：字段删除与并发的字段更新 | 更新保留 |
| Map：同一字段并发作为寄存器与计数器写入 | 读取寄存器值；计数器状态保留 |

---

## 4. 增量同步协议

### 4.1 请求上下文与版本向量

请求方把自己的完整因果上下文 `C_q` 交给源站点。正常运行时每个写入者一个区间（3.3 节），上下文与版本向量等价；协议仍以二进制形式传递完整的区间表，使任意形状的上下文都能得到精确的增量：

- `CRDT.CONTEXT key` 返回本站点该键的上下文编码（6.3 节的 `CONTEXT` 形式）。
- `CRDT.MERGE` 的回复中附带合并后的上下文编码，同步器直接缓存，无需额外往返。
- `CRDT.INFO key` 以可读的写入者到时间戳映射展示版本向量，用于排查问题，不用于协议。

### 4.2 增量提取

源站点 `S`（站点标识 `σ_S`）对请求上下文 `C_q` 计算增量：

```text
Delta(S, C_q):
  若 Includes(C_q, S.gc_floor) 不成立：返回 Full(S)            // 4.4 节
  Δ.base    = C_q                                             // 基准上下文
  Δ.ctx     = Subtract(S.ctx, C_q)
  Δ.store   = { e ∈ S.store      : dot(e)  ∉ C_q }
  Δ.slots   = { s ∈ S.slots      : dot(s)  ∉ C_q }
  Δ.bases   = { b ∈ S.bases      : rdot(b) ∉ C_q }
  Δ.T       = { (r, D_r) ∈ S.T   : r       ∉ C_q }
  Δ.peers   = S.peers ∪ { σ_S → S.ctx }                       // σ_S 未配置时省略后一项
  Δ.origin  = σ_S
```

集合与 Map 通过点索引 `by_dot` 按写入者、按 `C_q` 的补区间做范围扫描，非全量增量的提取代价为 `O(W·I + k·log n)`，其中 `W` 为写入者数，`I` 为每个写入者的区间数，`k` 为结果条目数，`n` 为对象条目数。

### 4.3 合并

接收方 `X` 合并增量 `Δ`（本地事件增量与远端增量走同一函数）：

```text
Merge(X, Δ):
  1. 类型检查：X 为空则采用 Δ.type；类型不同则报错
  2. 基准检查：Includes(X.ctx, Δ.base) 不成立则返回 CRDTSTALE 错误，状态不变
  3. 把 Δ 的站点与写入者下标重映射到 X 的表；pre_ctx = X.ctx
  4. 对每个墓碑 (r, D_r) ∈ Δ.T：
       从点存储删除 D_r 中的点；把 r 与 D_r 并入 X.ctx；
       若 r ∉ X.gc_floor 则保存墓碑 r → D_r
  5. 点存储规则：X 中点属于 Δ.ctx 而不属于 Δ.store 的条目被删除
  6. 对每个 e ∈ Δ.store：
       dot(e) 已在 X.store：跳过（内容不同则计入 dot_conflicts）
       dot(e) ∈ pre_ctx 或已在第 4 步被移除：跳过
       否则插入
  7. 计数槽与偏移按 3.7 节取较大者
  8. X.ctx = X.ctx ∪ Δ.ctx
     若 Δ 为全量：X.gc_floor = X.gc_floor ∪ Δ.gc_floor，删除 r ∈ X.gc_floor 的墓碑
  9. 对每个 (p, C) ∈ Δ.peers：X.peers[p] = X.peers[p] ∪ C
 10. 按 3.2 节的接收规则推进 node_hlc
 11. 返回 changed：上述任一步是否改变了状态
```

键名绑定检查（3.4 节）在调用 `Merge` 之前由命令层完成。基准检查保证增量计算时假定接收方已知的点确实都在接收方的上下文中，是 4.5 节定理 2 的前提。全量增量与本地事件增量的基准为空，总能通过检查：本地事件增量只声明本写入者的新事件（3.1 节），不需要基准。

`Merge` 只依赖对象状态与增量内容，不读取节点配置与时钟（第 10 步只影响进程级时钟，不影响键状态），因此在主节点与从节点上的结果相同。墓碑回收是单独的一步（第 5 节），由主节点决定并以显式参数复制。

### 4.4 全量回退

源站点已回收的墓碑无法再出现在增量中。如果请求方尚未见过这些移除事件，非全量增量会遗漏对应的删除。因此当 `gc_floor ⊄ C_q` 时，`CRDT.DELTA` 返回全量增量：`Δ.base` 为空，`Δ.ctx = S.ctx`，包含全部条目、计数槽、偏移、墓碑与 `gc_floor`，并置位 `FULL` 标志。接收方用 3.6 节的规则合并全量状态，依靠“见过却不持有”的规则完成删除，不需要已回收的墓碑。

全量回退保证任意回收时机都不会破坏正确性，只影响流量：回收下界越超前于某个站点的已知上下文，该站点越可能收到全量增量。第 5 节的稳定点规则使正常同步的站点不触发回退。

### 4.5 正确性论证

**定理 1（合并的半格性质）**。对满足 I1 的全量状态，3.6 节的合并运算满足交换律、结合律与幂等律。点存储与上下文部分是 dot kernel 的标准结论；计数槽与偏移按写入者取较大者，由于同一写入者的槽沿其事件序列单调（3.7 节），等价于逐分量取最大值，是半格；墓碑部分为 `(T1 ∪ T2) \ (floor1 ∪ floor2)`，是并集的函数，对参数对称、可结合、幂等；`gc_floor` 与 `peers` 为逐项并集。

**定理 2（增量等价）**。若 `S.gc_floor ⊆ C_q ⊆ R.ctx`（前者由 4.4 节的全量回退保证，后者由 4.3 节的基准检查保证），则 `Merge(R, Delta(S, C_q))` 与 `Merge(R, Full(S))` 的上下文、点存储、计数槽与偏移相同。

证明要点：

1. 上下文：`R.ctx ∪ (S.ctx \ C_q) = R.ctx ∪ S.ctx`，因为 `S.ctx ∩ C_q ⊆ C_q ⊆ R.ctx`。
2. `S` 中点 `d ∉ C_q` 的条目包含在增量中，与全量合并的判定相同。
3. `S` 中点 `d ∈ C_q` 的条目不在增量中。全量合并时 `d ∈ R.ctx`，保留与否取决于 `R` 是否持有它；增量合并时该条目不受影响，因为 `S` 持有它意味着 `S` 的墓碑都不包含 `d`（I2）。两者一致。
4. `R` 持有而 `S` 不持有的条目 `d`：若 `d ∉ C_q`，增量上下文包含 `d` 当且仅当 `S.ctx` 包含 `d`，判定与全量相同。若 `d ∈ C_q` 且 `d ∉ S.ctx`，两种合并都保留它（`S` 未见过 `d`，其墓碑不会包含 `d`）。若 `d ∈ C_q` 且 `d ∈ S.ctx`，全量合并删除它；由 I3，存在移除事件 `r ∋ d`，且墓碑 `r` 仍在 `S` 或 `r ∈ S.gc_floor ⊆ C_q`。若 `r ∈ C_q ⊆ R.ctx`，由 I2，`R` 已移除 `d`，与 `R` 持有 `d` 矛盾；所以 `r ∉ C_q`，墓碑 `r` 在增量中，增量合并同样删除 `d`。
5. 计数槽与偏移：请求方上下文包含某写入者槽的点，意味着它已合并过不早于该点的槽，因此省略不影响取较大者的结果。

**不变式的保持**。本地事件满足 I1–I3：新点属于声明区间，声明区间只含本写入者的新事件（3.1 节），被取代的条目随墓碑记录。非全量合并时，进入接收方上下文的移除事件 `r` 都属于 `Δ.ctx`，其墓碑要么在增量中（第 4 步应用），要么已在源站点回收，即 `r ∈ S.gc_floor ⊆ C_q`，与 `r ∈ Δ.ctx = S.ctx \ C_q` 矛盾，故 I2 保持；由第 5 步新删除的条目，其移除事件的墓碑同理随增量到达，I3 保持。全量合并通过 `gc_floor` 的并集保持 I3。墓碑回收只在提高 `gc_floor` 之后删除墓碑，I3 保持。

**定理 3（收敛）**。若每对站点之间最终都能完成至少一轮增量交换，则所有站点的上下文、点存储、计数槽与偏移相同。由定理 1 与定理 2，任意交换顺序的结果都等于全部状态的上确界。

上述定理在实现阶段由第 13 节的属性测试逐条验证。

### 4.6 乱序、重复、丢失与基准失效

- **重复**：合并幂等，同一增量合并多次与合并一次结果相同。同步器因此可以采用至少一次投递。
- **丢失**：同步器只在收到 `CRDT.MERGE` 回复后更新缓存的上下文。增量丢失时，下一轮基于旧上下文重新提取，内容覆盖丢失的部分。
- **乱序**：接收方未丢失状态时，其上下文只增不减，晚到的旧增量的基准仍被包含，合并结果正确，且不会撤销已经合并的更新。
- **基准失效**：接收方丢失了部分状态时（键被本地删除、进程重启时 AOF 末尾写入未落盘、故障切换到复制落后的从节点），同步器缓存的上下文可能超出接收方的实际上下文。此时 `CRDT.MERGE` 返回 `CRDTSTALE` 错误，状态不变，同步器改用接收方的当前上下文重新提取（10.2 节）。接收方的上下文只在丢失状态时缩小，重新取一次上下文后即可通过检查，不会反复拒绝。

拒绝基准失效的增量并非收敛所必需。若直接合并，接收方可能按“见过却不持有”的规则删除条目，却没有收到对应的墓碑，I3 暂时不成立；在它再次与源站点同步、取到墓碑之前，这一删除不能经由它转发给其他站点。拒绝的做法使 I1–I3 在任何时刻都成立，正确性论证与测试判定都可以直接以不变式为准（D15）。

### 4.7 交互样例

两站点 dc1、dc2 的交互如下。尖括号表示二进制串及其解码内容；`w1`、`w2` 分别为 dc1、dc2 在该键上的写入者，`t1`、`t2` 为 `w1` 的时间戳，`t3` 为 `w2` 的时间戳。

```text
# dc1（GeminiCRDT.site-id dc1）
127.0.0.1:7001> CRDT.SET.ADD cart:42 apple pear
(integer) 2
127.0.0.1:7001> CRDT.DELTA cart:42
"<DELTA SET: base 空, range w1=(t1−1,t2], 2 条目>"

# dc2（GeminiCRDT.site-id dc2）
127.0.0.1:7002> CRDT.MERGE cart:42 "<DELTA ...>"
1) "changed"
2) (integer) 1
3) "context"
4) "<CONTEXT w1=(t1−1,t2]>"
127.0.0.1:7002> CRDT.SET.REM cart:42 pear
(integer) 1
127.0.0.1:7002> CRDT.SET.MEMBERS cart:42
1) "apple"

# dc2 → dc1：以 dc1 的上下文提取增量，只包含删除事件及其墓碑
127.0.0.1:7002> CRDT.DELTA cart:42 CONTEXT "<CONTEXT w1=(t1−1,t2]>"
"<DELTA SET: base w1=(t1−1,t2], range w2=(t3−1,t3], 0 条目, 1 墓碑 (w2,t3)→{(w1,t2)}>"
127.0.0.1:7001> CRDT.MERGE cart:42 "<DELTA ...>"
1) "changed"
2) (integer) 1
3) "context"
4) "<CONTEXT w1=(t1−1,t2], w2=(t3−1,t3]>"
127.0.0.1:7001> CRDT.SET.MEMBERS cart:42
1) "apple"

# 基准失效：dc1 本地删除该键后，按旧缓存上下文计算的增量被拒绝
127.0.0.1:7001> DEL cart:42
(integer) 1
127.0.0.1:7001> CRDT.MERGE cart:42 "<DELTA SET: base w1=(t1−1,t2], ...>"
(error) CRDTSTALE delta base context is not covered by this key
```

---

## 5. 墓碑回收与因果稳定点

### 5.1 站点上下文表

`peers` 以站点为键，记录本对象已知的其他站点的因果上下文下界，来源有两个：

1. 增量的 `origin` 项：源站点在增量中附上 `σ_S → S.ctx`，接收方据此得知源站点至少已经见过这些点。
2. 增量的 `peers` 项：源站点转发它所知的其他站点上下文。链式拓扑（dc1 只与 dc2 同步、dc2 只与 dc3 同步）中，dc1 也能间接得知 dc3 的进度。

表项只增不减（逐项并集）。本站点自己的表项（来自其他站点的转发）不参与稳定点计算，本站点的已知上下文始终取 `ctx`。站点的主节点丢失数据后，表项可能高估该站点的进度；据此回收的墓碑若是该站点仍需要的，它随后收到全量增量（4.4 节），正确性不受影响。

### 5.2 稳定点计算

主节点在合并后计算稳定点，需要已配置的本站点标识 `σ`：

```text
members  = { ctx 中出现过的写入者所属的站点 } ∪ keys(peers) ∪ { σ }
known(σ) = ctx
known(m) = peers[m]，不存在时为空上下文
stable   = ∩_{m ∈ members} known(m)
```

事件 `r ∈ stable` 意味着所有已知站点都见过 `r`，由 I2 它们都已应用 `r` 的移除，墓碑 `r` 不再需要随增量传播。曾经写过该键的站点都属于 `members`，因此只要有一个站点尚未报告进度，稳定点就为空，不会提前回收它需要的墓碑。

### 5.3 回收与复制

若 `stable` 包含至少一个现存墓碑的事件，主节点执行回收：

```text
gc_floor = gc_floor ∪ stable
删除所有 r ∈ gc_floor 的墓碑
```

回收结果依赖本节点的 `site-id`，从节点的配置可能不同，因此从节点不自行计算，由主节点在复制流中追加 `CRDT.GC key FLOOR <stable 的编码>`。从节点执行带 `FLOOR` 参数的 `CRDT.GC` 时只做确定性的并集与删除。`CRDT.MERGE` 与随后的 `CRDT.GC` 在同一条命令内复制，由服务端包裹为原子事务。

计算代价为 `O(M·W·I)`（`M` 为成员数），删除代价为 `O(W·log T + 被回收数)`，墓碑按 `(写入者, t)` 排序，每个写入者的可回收墓碑是一段连续范围。对象没有墓碑时跳过计算。

### 5.4 自动回收与手动回收

- 自动回收：`GeminiCRDT.auto-gc yes`（默认）时，每次 `CRDT.MERGE` 改变状态后执行 5.2 与 5.3 节的计算。本地写命令不改变任何站点的已知上下文，不触发稳定点计算。
- 水位保护：`GeminiCRDT.max-tombstones`（默认 `10000`，`0` 为关闭）用于防止分区或慢站点期间热键覆盖导致墓碑无限累积。当主节点在本地写或 `CRDT.MERGE` 后发现单键墓碑数超过上限时，按 `(t, 规范点序)` 选取最旧的超额部分（回落至 `max-tombstones / 2`），按写入者前缀推进 `gc_floor` 并将有效下界以 `CRDT.GC key FLOOR` 显式复制到从节点，计入 `tombstone_cap_compactions`。
- 手动回收：`CRDT.GC key` 立即按 5.2 节计算并回收；`CRDT.GC key FLOOR <context>` 由运维人员直接指定回收下界。指定的下界不必是真实的稳定点：回收任意墓碑都不破坏正确性（4.4 节），只会使上下文不包含该下界的站点收到全量增量。

### 5.5 站点下线与未配置站点标识的节点

某站点永久下线后不再报告进度，稳定点不再前进，墓碑开始累积，`CRDT.INFO` 中的 `tombstones` 持续增长。处理方式是对受影响的键执行 `CRDT.GC key FLOOR <其余站点上下文的交集>`，由同步器示例提供批量执行的子命令。站点成员的显式配置列为待定取舍（D13）。

未配置 `site-id` 的节点不能产生本地事件，它提供的增量也没有 `origin` 项，因此不出现在其他站点的成员集合中。其他站点的回收不等待它的进度，它的上下文可能反复落后于回收下界，每次都收到全量增量。参与同步的只读站点应同样配置 `site-id`：即使从不写入，它也能通过增量的 `origin` 项报告进度，加入成员集合。

---

## 6. 编码格式

> **注**：本节记录首稿 `GMCD` v1 编码草案；实际落地实现已一步到位采用纯 `GMCD` v2 编码与写入者回收协议（`version = 2`、`RDB encver = 2`），编码细节以 [crdt-writer-reclamation-rfc.md](crdt-writer-reclamation-rfc.md) 为准。

### 6.1 基本编码

- 整数一律采用无符号 LEB128 变长编码（varint），单个 varint 不超过 10 字节，超长或溢出即判为损坏。`wid` 与 `binding` 以 8 字节小端定长整数编码。
- 字符串为 `varint 长度 + 原始字节`，二进制安全。
- 所有集合按规范顺序排列：站点按名字字节序，写入者按 `(站点名, wid)`，点按 `(写入者下标, t)`，成员与字段按字节序。同一对象的编码唯一，`DEBUG DIGEST` 与跨站点比较直接基于编码。

### 6.2 头部

| 偏移 | 长度 | 字段 | 取值 |
|---|---|---|---|
| 0 | 4 | 魔数 | `GMCD` |
| 4 | 1 | 版本 | `1` |
| 5 | 1 | 种类 | `0` = STATE（RDB 与 `CRDT.LOADCHUNK`），`1` = DELTA，`2` = CONTEXT |
| 6 | 1 | 类型 | `1` COUNTER，`2` SET，`3` LWW，`4` MVREG，`5` MAP；CONTEXT 为 `0` |
| 7 | 1 | 标志 | 位 0 = `FULL`（仅 DELTA）；其余位必须为 0 |

### 6.3 正文

```text
SiteTable   := varint n, n × Str                        // 按字节序排列，下标即站点编号
WriterTable := varint n, n × (varint site, u64 wid)     // 按 (站点名, wid) 排列，下标即写入者编号
Dot         := varint writer, varint t
Ctx         := varint m, m × (varint writer, varint k, k × (varint lo, varint hi))
Peers       := varint m, m × (varint site, Ctx)
Tombstones  := varint m, m × (Dot r, varint k, k × Dot)
Counter     := varint s, s × (varint writer, varint p, varint n, varint k, varint t)
               varint b, b × (varint writer, varint bp, varint bn, varint bk, varint obs_t, Dot rdot)

STATE   := SiteTable WriterTable u64 binding Ctx(ctx) Ctx(gc_floor) Peers Tombstones Payload
DELTA   := SiteTable WriterTable varint origin_plus_1 Ctx(base) Ctx(range) [Ctx(gc_floor)，仅 FULL]
           Peers Tombstones Payload
CONTEXT := SiteTable WriterTable Ctx

Payload(COUNTER)    := Counter
Payload(SET)        := varint m, m × (Str member, varint k, k × Dot)
Payload(LWW|MVREG)  := varint m, m × (Dot, Str value)
Payload(MAP)        := varint f, f × (Str field, varint r, r × (Dot, Str value), Counter)
```

`origin_plus_1` 为站点下标加一，0 表示增量没有来源站点（源站点未配置 `site-id`）。`base` 为 4.2 节的基准上下文，全量增量与本地事件增量为空。键名绑定只出现在 STATE 中，增量与上下文不携带。

### 6.4 校验规则与上限

解码器按以下规则拒绝输入，错误统一为 `ERR invalid CRDT payload`（版本不支持时为 `ERR unsupported CRDT encoding version`）：

| 类别 | 规则 |
|---|---|
| 结构 | 魔数、版本、种类、类型、保留标志位合法；无尾随字节；任何计数不超过 `剩余字节 / 该记录的最小字节数`，防止伪造计数引发巨量预分配。 |
| 规范性 | 站点表严格递增且无重复，每个站点至少被一个写入者、站点上下文表项或 `origin` 引用；写入者表按 `(站点名, wid)` 严格递增；区间满足 `lo < hi`、递增、不相交、不相邻；点、成员、字段严格递增。 |
| 范围 | 站点名 1–64 字节，字符集 `[A-Za-z0-9._:-]`；单个对象站点数不超过 1024，写入者数不超过 65536；`t ≤ 2^63 − 1`；集合成员与 Map 字段名不超过 64 KiB；寄存器值与 Map 字段值不超过 16 MiB。 |
| 语义 | 点存储、计数槽、偏移、墓碑事件的点都属于该编码的上下文（STATE 为 `ctx`，DELTA 为 `range`）；墓碑移除集中的点不出现在同一编码的点存储中；同一写入者至多一个计数槽与一个偏移；DELTA 的 `base` 与 `range` 不相交，`FULL` 增量的 `base` 为空。 |

长度上限在三处执行同一规则：写命令解析参数时、`CRDT.MERGE` 解码增量时、RDB 与 `CRDT.LOADCHUNK` 加载时。写命令拒绝超限参数，任何已写入的状态因此都能被重新加载。

### 6.5 摘要

- `DEBUG DIGEST-VALUE`：对 STATE 编码计算 128 位摘要（与其他模块相同的 FNV-1a + SplitMix64 混合），覆盖全部持久化字段（含 `binding`），用于主从一致性校验。`own` 不持久化，不参与摘要。
- `CRDT.INFO` 的 `state_digest`：只覆盖 `type`、`ctx`、点存储、计数槽与偏移，不含 `binding`、墓碑、`gc_floor`、`peers`。后三项受各站点回收时机影响，跨站点比较时应排除；`state_digest` 相同即表示两站点的数据已收敛。

---

## 7. 持久化与复制

### 7.1 RDB

- 数据类型名 `GmCRDT---`（9 字符），`encver = 1`。`rdb_save` 以单个字符串缓冲区写入 STATE 编码，`rdb_load` 解码并校验；`encver` 不匹配或解码失败时返回 `NULL`，由服务端报告加载错误。
- 模块不写 RDB 辅助数据：`node_hlc` 不持久化（3.2 节），`own` 只在内存中（3.1 节）。
- `copy2` 深拷贝对象，沿用源对象的 `binding`，不复制 `own`；`mem_usage2` 按容器节点与字符串累加估算；`free_effort2` 返回条目数加墓碑数，大对象交给后台线程释放；`defrag` 在第一个版本中不迁移内存，与 `gemini-ratelimit` 一致。

### 7.2 AOF 重写与分块加载

`aof-use-rdb-preamble yes`（服务端默认）时重写的基础文件为 RDB 格式，使用 `rdb_save`。关闭该选项时，`aof_rewrite` 把 STATE 编码按 64 KiB 切分为：

```text
CRDT.LOADCHUNK <key> <idx> <total> <chunk>
```

`CRDT.LOADCHUNK` 的暂存区设计如下：

| 项目 | 设计 |
|---|---|
| 执行条件 | 只在服务端加载 AOF 期间执行（`RedisModule_GetContextFlags` 含 `REDISMODULE_CTX_FLAGS_LOADING`）；其他情况下返回错误，客户端无法向暂存区写入数据。 |
| 复制 | 加载期间执行的命令不进入复制流，`CRDT.LOADCHUNK` 不需要复制。 |
| 生存期 | 暂存区属于一次加载过程。订阅 `Loading` 服务端事件，加载开始时清空，加载结束或失败时清空；结束时仍有未完成的键，记录警告日志并计入 `loadchunk_incomplete_keys`。 |
| 组织 | 按 `(db, key)` 组织；加载过程中 AOF 包含的 `FLUSHDB`、`FLUSHALL`、`SWAPDB` 通过 `FlushDB`、`SwapDB` 事件清理或交换对应的暂存。 |
| 上限 | 不设总字节上限：输入是服务端自己的 AOF 文件，暂存量不超过文件大小，最后一块到达后整体解码并按 6.4 节校验，失败时不写入键。分块序号与总数仍逐块校验。 |

`gemini-ratelimit` 的分块暂存区是可由客户端写入的进程级全局表；本模块不沿用这一做法。由于不设总字节上限，关闭 RDB 前导时大对象也能完整重放，不存在写出无法加载的 AOF 文件的情形。

### 7.3 主从复制

| 命令 | 复制内容 |
|---|---|
| 本地写命令（`CRDT.COUNTER.*`、`CRDT.SET.*`、`CRDT.LWW.SET`、`CRDT.MVREG.SET`、`CRDT.MAP.*` 写命令、`CRDT.CLEAR`） | `CRDT.MERGE key δ`，`δ` 为该命令生成的事件增量，含新写入者的写入者表项。没有生成事件（例如删除不存在的成员）时不复制。 |
| `CRDT.MERGE` | 状态改变时原样复制；自动回收发生时追加 `CRDT.GC key FLOOR <stable>`。状态未变时不复制，避免空闲同步产生复制流量。 |
| `CRDT.GC` | 回收发生时复制为 `CRDT.GC key FLOOR <实际使用的下界>`。 |
| `CRDT.LOADCHUNK` | 不复制（7.2 节）。 |
| 只读命令 | 不复制。 |

本地写命令不以原命令复制，原因有二：事件的点与时间戳取决于主节点的写入者与时钟，从节点重放原命令会得到不同的点；以合并函数应用事件增量，使本地写入、远端合并、复制重放走同一条代码路径。代价是 AOF 中本地写入以二进制增量出现，可读性下降（D4）。

### 7.4 故障切换、重启与可写从节点

- **故障切换**：从节点被提升为主节点（`ReplicationRoleChanged` 事件，含 `REPLICAOF NO ONE` 与集群故障切换）时全局 `epoch` 加一，此后每个键的第一次本地写入都生成新的写入者。旧主节点已发往其他站点、却未复制到本节点的事件属于旧写入者，由其他站点送回，不会与新写入者的点重复，也不在新写入者的声明区间内。主节点降为从节点时 `epoch` 同样加一。
- **重启**：进程重启后 `epoch` 从加载模块时重新开始，对象经 RDB 或 AOF 加载，`own` 为空，后续写入使用新的写入者。AOF 末尾未落盘的事件属于旧写入者，处理方式与故障切换相同。
- **同步器缓存**：切换或重启后本节点的上下文可能小于同步器缓存的上下文，按旧缓存计算的增量返回 `CRDTSTALE`（4.6 节），同步器改用当前上下文重新提取，丢失的数据由其他站点补回。
- **可写从节点**：从节点配置为 `replica-read-only no` 时，服务端允许客户端在从节点上执行写命令，但不会触发角色切换事件。本模块在从节点上只接受来自主节点复制链路（`REDISMODULE_CTX_FLAGS_REPLICATED`）或 AOF 加载（`REDISMODULE_CTX_FLAGS_LOADING`）的 `CRDT.MERGE` 与 `CRDT.GC`，其他客户端执行任何 CRDT 写命令均返回 `READONLY` 错误，从节点不产生本地事件。

### 7.5 本地删除与键搬移

| 操作 | 行为 |
|---|---|
| `DEBUG DIGEST-VALUE` | 见 6.5 节 |
| `DEL`、`UNLINK`、过期、内存淘汰、`FLUSHDB`、`FLUSHALL` | 只影响本站点。被删除的数据在下一轮同步时由其他站点的增量送回；删除后本地再写入的数据使用新的写入者，与送回的数据合并（3.1 节）。跨站点删除内容应使用 `CRDT.CLEAR`。 |
| `RENAME`、`MOVE`、`SWAPDB`、`COPY`、以另一键名或库号 `RESTORE` | 目标位置的对象只读（3.4 节）。 |
| 集群 `MIGRATE`、以原键名 `DUMP` / `RESTORE` | 经 RDB 回调完整保留上下文、墓碑、`gc_floor`、`peers` 与 `binding`，行为不变。 |
| Valkey 9 在线槽迁移（`CLUSTER MIGRATESLOTS`） | 已支持。`ValkeyModule_OnLoad` 声明 `VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION` 并订阅 `ValkeyModuleEvent_AtomicSlotMigration`；`CRDT.LOADCHUNK` 接受槽导入与复制链路并经 `ReplicateVerbatim` 同步目标端 AOF，普通客户端仍拒绝；目标端对象不带 `own`，首次写入生成新写入者（`ci/crdt_atomic_slot_migration_test.py` 已在 Valkey 9.0.5 与 9.1.1 通过）。 |
| `FLUSHDB` / `SWAPDB`（加载期间） | 清理或交换 `CRDT.LOADCHUNK` 暂存区（7.2 节）。 |

存放 CRDT 键的实例应使用 `maxmemory-policy noeviction`，或只淘汰带过期时间的键的策略（`volatile-*`）且不给 CRDT 键设置过期时间。被淘汰的 CRDT 键与本地 `DEL` 等价，数据会被其他站点送回，内存压力因此无法通过淘汰缓解。

---

## 8. 命令参考

### 8.1 命令总表

| 命令 | 语法 | 标志 | arity | 回复 |
|---|---|---|---|---|
| `CRDT.COUNTER.INCRBY` | `key delta` | `write deny-oom fast` | 3 | 整数（新值） |
| `CRDT.COUNTER.DECRBY` | `key delta` | `write deny-oom fast` | 3 | 整数（新值） |
| `CRDT.COUNTER.GET` | `key` | `readonly fast` | 2 | 整数；键不存在为 nil |
| `CRDT.SET.ADD` | `key member [member ...]` | `write deny-oom fast` | -3 | 新增成员数 |
| `CRDT.SET.REM` | `key member [member ...]` | `write fast` | -3 | 删除成员数 |
| `CRDT.SET.MEMBERS` | `key` | `readonly` | 2 | 成员数组（字节序） |
| `CRDT.SET.ISMEMBER` | `key member` | `readonly fast` | 3 | 0 / 1 |
| `CRDT.SET.CARD` | `key` | `readonly fast` | 2 | 整数 |
| `CRDT.LWW.SET` | `key value` | `write deny-oom fast` | 3 | `OK` |
| `CRDT.LWW.GET` | `key` | `readonly fast` | 2 | 字符串；无值为 nil |
| `CRDT.MVREG.SET` | `key value` | `write deny-oom fast` | 3 | `OK` |
| `CRDT.MVREG.GET` | `key` | `readonly fast` | 2 | 值数组（按点升序） |
| `CRDT.MAP.SET` | `key field value [field value ...]` | `write deny-oom fast` | -4 | 新增字段数 |
| `CRDT.MAP.GET` | `key field` | `readonly fast` | 3 | 字符串；字段不可见为 nil |
| `CRDT.MAP.GETALL` | `key` | `readonly` | 2 | 字段到值的映射（RESP2 为扁平数组） |
| `CRDT.MAP.DEL` | `key field [field ...]` | `write fast` | -3 | 删除字段数 |
| `CRDT.MAP.INCRBY` | `key field delta` | `write deny-oom fast` | 4 | 整数（新值） |
| `CRDT.MAP.LEN` | `key` | `readonly fast` | 2 | 可见字段数 |
| `CRDT.CLEAR` | `key` | `write fast` | 2 | 被移除的成员、字段或值的个数；计数器为 0 / 1 |
| `CRDT.CONTEXT` | `key` | `readonly fast` | 2 | 上下文编码；键不存在为 nil |
| `CRDT.DELTA` | `key [CONTEXT ctx]` | `readonly` | -2 | 增量编码；键不存在为 nil |
| `CRDT.MERGE` | `key delta` | `write deny-oom` | 3 | 映射 `changed`、`context` |
| `CRDT.INFO` | `key` | `readonly` | 2 | 映射（8.3 节） |
| `CRDT.GC` | `key [FLOOR ctx]` | `write` | -2 | 回收的墓碑数 |
| `CRDT.LOADCHUNK` | `key idx total chunk` | `write deny-oom` | 5 | `OK`（只在加载 AOF 期间接受，7.2 节） |

所有命令均为单键命令，键位于第 1 个参数。写命令首次作用于不存在的键时，以该命令对应的类型创建键；`CRDT.MERGE` 以增量的类型创建键。读命令作用于不存在的键时返回 nil、空数组或 0，与对应的 Redis 原生命令一致。

### 8.2 命令说明

**本地写命令的共同行为**。按以下顺序检查与执行：

1. 角色检查：本节点为从节点时返回 `READONLY` 错误（7.4 节）。
2. 站点标识：未配置 `GeminiCRDT.site-id` 时返回错误。
3. 键名绑定：键已存在且绑定不一致时返回 `CRDTKEY` 错误（3.4 节）。
4. 取得写入者：`own` 为空或已失效时生成新的写入者（3.1 节）。
5. 分配点，构造事件增量并经 `Merge` 应用；复制形式见 7.3 节；状态改变时发出模块键空间事件（8.5 节）。

**`CRDT.COUNTER.INCRBY` / `DECRBY`**。`delta` 为 `int64`；`DECRBY` 等价于以相反数调用 `INCRBY`，其中 `DECRBY key -9223372036854775808` 按无符号运算处理，不溢出。回复为本站点合并后的新值。

**`CRDT.SET.ADD` / `REM`**。新增已存在的成员时返回值不计入该成员，但仍生成新点（3.8 节）。`REM` 只对至少有一个存活点的成员生成移除事件。

**`CRDT.LWW.SET` / `CRDT.MVREG.SET`**。取代本站点当前观察到的全部值。清空寄存器使用 `CRDT.CLEAR`。

**`CRDT.MAP.SET`**。参数个数必须为偶数；同一命令中重复出现的字段以最后一次为准。回复为本次写入前不可见、写入后可见的字段数。

**`CRDT.CLEAR`**。对象类型对应的观察移除：集合移除全部成员，寄存器移除全部值，Map 移除全部字段，计数器写入重置偏移。没有可移除的内容时不生成事件，返回 0。键本身保留，其上下文继续用于阻止过时数据被带回。

**`CRDT.CONTEXT`**。检查键名绑定后返回 CONTEXT 编码。同步器把它作为 `CRDT.DELTA` 的 `CONTEXT` 参数。

**`CRDT.DELTA`**。检查键名绑定后提取增量。省略 `CONTEXT` 时以空上下文计算，等价于请求全部内容。增量的 `origin` 取本节点的 `site-id`（未配置时为空）。即使请求方已知全部内容，也返回一个只含 `origin` 与 `peers` 的小增量，使接收方能够更新站点上下文表；接收方合并后若状态未变则不产生复制流量。

**`CRDT.MERGE`**。在从节点上只接受来自主节点复制链路或 AOF 加载的调用。检查键名绑定，解码并校验增量，按 4.3 节合并，必要时自动回收墓碑。增量的基准上下文不被本键当前上下文包含时（键不存在视为空上下文）返回 `CRDTSTALE` 错误，状态不变。回复：

```text
127.0.0.1:7002> CRDT.MERGE cart:42 "<delta>"
1) "changed"
2) (integer) 1
3) "context"
4) "<context>"
```

**`CRDT.GC`**。不带 `FLOOR` 时按 5.2 节计算稳定点，需要已配置 `site-id`，且只在主节点执行；带 `FLOOR` 时以给定上下文并入回收下界，在从节点上只接受来自主节点复制链路或 AOF 加载的调用。回复为本次回收的墓碑数。

### 8.3 `CRDT.INFO` 字段

```text
127.0.0.1:7001> CRDT.INFO cart:42
 1) "type"                2) "SET"
 3) "binding"             4) "ok"
 5) "sites"               6) (integer) 2
 7) "writers"             8) (integer) 2
 9) "values"             10) (integer) 1
11) "entries"            12) (integer) 1
13) "tombstones"         14) (integer) 0
15) "context_intervals"  16) (integer) 2
17) "peers"              18) (integer) 1
19) "vv"                 20) 1) "dc1/9f3a2c1e5b7d4a60"
                             2) (integer) <t2>
                             3) "dc2/41c07e9a2d3b8f15"
                             4) (integer) <t3>
21) "gc_floor_intervals" 22) (integer) 1
23) "memory_bytes"       24) (integer) <估算值>
25) "state_digest"       26) "<32 位十六进制>"
```

| 字段 | 含义 |
|---|---|
| `type` | `COUNTER` / `SET` / `LWW` / `MVREG` / `MAP` |
| `binding` | `ok` 或 `mismatch`（3.4 节） |
| `sites` | 站点表大小 |
| `writers` | 写入者表大小 |
| `values` | 可见内容数：集合成员数、寄存器值数、Map 可见字段数、计数器槽数 |
| `entries` | 点存储条目数（含并发保留的寄存器值） |
| `tombstones` | 未回收的墓碑数 |
| `context_intervals` | 因果上下文的区间总数；正常运行时等于写入者数 |
| `peers` | 站点上下文表的表项数 |
| `vv` | 各写入者的最大已知时间戳（`MaxKnown`），写入者以 `站点/wid` 的十六进制形式显示 |
| `gc_floor_intervals` | 回收下界的区间总数 |
| `memory_bytes` | 与 `MEMORY USAGE` 相同口径的估算值 |
| `state_digest` | 6.5 节定义的收敛摘要 |

### 8.4 错误信息

| 错误 | 触发条件 |
|---|---|
| `WRONGTYPE Operation against a key holding the wrong kind of value` | 键不是 `GmCRDT---` 类型 |
| `WRONGTYPE CRDT key holds a different CRDT type (<TYPE>)` | 键的 CRDT 类型与命令不符，或增量类型与键不符 |
| `CRDTSTALE delta base context is not covered by this key` | 增量的基准上下文不被键的当前上下文包含（4.6 节）；调用方应以当前上下文重新提取增量 |
| `CRDTKEY key was created under another key name or database; only reads are allowed` | 键名绑定不一致（3.4 节） |
| `READONLY You can't write against a read only replica.` | 在从节点上由复制链路与 AOF 加载之外的客户端执行 CRDT 写命令（7.4 节） |
| `ERR CRDT site-id is not configured` | 未配置 `GeminiCRDT.site-id` 时执行本地写命令或不带 `FLOOR` 的 `CRDT.GC` |
| `ERR invalid CRDT payload` | 增量、上下文或分块解码失败、违反 6.4 节的校验规则 |
| `ERR unsupported CRDT encoding version` | 编码版本不是 1 |
| `ERR CRDT counter overflow` | 计数槽累计值超出 `2^64 − 1` |
| `ERR value is not an integer or out of range` | `delta`、`idx`、`total` 不是合法整数 |
| `ERR CRDT member or field too long` / `ERR CRDT value too long` | 超过 6.4 节的长度上限 |
| `ERR CRDT map field is not a counter` | 对可见值为寄存器值的字段执行 `CRDT.MAP.INCRBY` |
| `ERR wrong number of arguments for 'crdt.map.set' command` | `CRDT.MAP.SET` 的字段与值不成对 |
| `ERR syntax error` | 未知选项 |
| `ERR CRDT.LOADCHUNK is only accepted while loading` | 在加载 AOF 之外执行 `CRDT.LOADCHUNK` |
| `ERR invalid CRDT.LOADCHUNK index/total` / `ERR out-of-order CRDT.LOADCHUNK` | 分块序号非法或乱序 |

`CRDTSTALE`、`CRDTKEY`、`READONLY` 是错误的第一个单词（错误码），客户端与同步器按错误码识别，不解析其余文字。服务端的 `INFO errorstats` 按错误码分别计数。

### 8.5 KeySpecs、ACL 与键空间通知

**KeySpecs**。全部命令以 `begin_search index 1`、`find_keys range 0 1 0` 注册；写命令标记 `RW UPDATE`，可能创建键的命令再加 `INSERT`；读命令标记 `RO ACCESS`。`COMMAND GETKEYS` 与集群路由据此工作。

**ACL 分类**。分两层：

| 层 | 适用版本 | 做法 |
|---|---|---|
| 内置分类 | 全部目标版本（`RedisModule_SetCommandACLCategories` 自 Redis 7.2 起提供） | 每条命令登记内置分类：写命令为 `write`，读命令为 `read`，并按命令标志加 `fast` 或 `slow`。 |
| 自定义分类 | 提供 `RedisModule_AddACLCategory` 的服务端 | 加载时检查函数指针并调用，成功后新增 `crdt`（全部命令）与 `crdt-sync`（`CRDT.CONTEXT`、`CRDT.DELTA`、`CRDT.MERGE`、`CRDT.GC`）。Redis 7.2.11 不提供该接口，自定义分类不存在，加载照常成功。 |

`CRDT.MERGE` 能够注入任意事件，`CRDT.GC FLOOR` 能够提前回收墓碑，两者都只应授予同步器。以下逐条命令的授权写法在全部目标版本上有效，不依赖自定义分类：

```text
# 同步器：只允许同步所需的命令
ACL SETUSER crdt-syncer on ><password> resetkeys ~* resetchannels &__keyevent@0__:crdt.* -@all +crdt.context +crdt.delta +crdt.merge +crdt.gc +scan +ping +psubscribe +cluster|slots

# 应用：允许读写，排除同步命令
ACL SETUSER app on ><password> ~* +@read +@write +@connection -crdt.merge -crdt.gc
```

同步器以 `PSUBSCRIBE __keyevent@0__:crdt.*` 订阅键空间事件，订阅模式按字面与频道权限 `&__keyevent@0__:crdt.*` 匹配；同步其他库时相应替换库号。提供自定义分类的服务端上，同步器的命令授权可以简写为 `-@all +@crdt-sync +scan +ping +psubscribe +cluster|slots`，应用的命令授权可以写为 `+@read +@write +@connection -@crdt-sync`。`CRDT.LOADCHUNK` 只在加载 AOF 期间执行，不需要授权给任何用户。

**键空间通知**。状态改变时以 `REDISMODULE_NOTIFY_MODULE` 类型发出事件，事件名为小写命令名，例如 `crdt.set.add`、`crdt.merge`、`crdt.clear`、`crdt.gc`。同步器可订阅 `__keyevent@<db>__:crdt.*` 优先处理变化的键（需 `notify-keyspace-events` 包含 `d`）。

---

## 9. 配置与运行指标

### 9.1 配置项

| 配置项 | 类型 | 默认值 | 范围 | 说明 |
|---|---|---|---|---|
| `GeminiCRDT.site-id` | 字符串，启动时设定 | 空 | 1–64 字节，`[A-Za-z0-9._:-]` | 本站点标识。为空时拒绝本地写命令，合并、增量提取与读命令照常工作。注册为 `REDISMODULE_CONFIG_IMMUTABLE`，只能在启动参数或配置文件中设定。 |
| `GeminiCRDT.max-clock-drift-ms` | 整数 | `5000` | `0`–`86400000` | 假设的最大时钟偏差 `D`，只用于接收时钟截断（3.2 节）。 |
| `GeminiCRDT.auto-gc` | 布尔 | `yes` | | 合并后是否自动按因果稳定点回收墓碑。 |
| `GeminiCRDT.max-tombstones` | 整数 | `10000` | `0`–`10000000` | 单键墓碑水位上限；超过时主节点自动将最旧一半墓碑折入 `gc_floor` 并显式复制。`0` 表示不限制。 |

启动示例：

```text
redis-server --loadmodule ./build/gemini_crdt.so --GeminiCRDT.site-id dc1
valkey-server --loadmodule ./build/gemini_crdt.so --GeminiCRDT.site-id dc2 --GeminiCRDT.max-clock-drift-ms 10000
```

### 9.2 `INFO GeminiCRDT`

| 字段 | 含义 |
|---|---|
| `version` / `git_sha` / `type` / `rdb_version` | 与其他模块相同的版本信息 |
| `site_id` | 当前站点标识 |
| `hlc` / `hlc_physical_ms` | 当前 `node_hlc` 及其物理毫秒部分 |
| `epoch` | 当前主节点时期 |
| `writers_created` | 本进程生成的写入者总数 |
| `local_events` | 本地生成的事件数 |
| `merges` / `merges_changed` | 执行的合并次数与其中改变状态的次数 |
| `stale_base_rejections` | 因基准失效拒绝的增量数 |
| `invalid_delta_rejections` | 因载荷非法、冒用活跃本地写入者或墓碑移除集越界拒绝的增量数 |
| `key_binding_rejections` | 因键名绑定不一致拒绝的命令数 |
| `deltas_served` / `full_deltas_served` | 提供的增量数与其中全量回退的次数 |
| `tombstones_collected` / `tombstone_cap_compactions` | 回收的墓碑总数与触发墓碑水位压缩的次数 |
| `clock_drift_clamps` | 接收时间戳被截断的次数 |
| `dot_conflicts` | 同一点对应不同内容的次数 |
| `loadchunks_executed` / `loadchunk_incomplete_keys` | 分块加载的执行数与加载结束时未完成的键数 |
| `rdb_loads` / `rdb_saves` / `aof_rewrites` | 持久化相关计数 |

`full_deltas_served` 持续增长说明某些站点的上下文落后于回收下界，需检查同步链路或未配置站点标识的节点（5.5 节）；`writers_created` 与 `CRDT.INFO` 的 `writers` 反映写入者的增长（15 节）；`dot_conflicts` 非零说明收到了损坏或伪造的增量，需立即排查。

---

## 10. 跨机房同步器示例

### 10.1 架构

同步器位于 `examples/crdt_syncer/`，仅依赖 Python 标准库（内置最小 RESP 客户端），与 `ci/` 下测试脚本的连接方式一致，可在离线环境运行。每个站点部署一个同步代理，负责把本站点的变化推送给其他站点：

```mermaid
flowchart LR
    subgraph DC1["站点 dc1"]
        R1["Redis / Valkey 主节点<br/>gemini_crdt.so"]
        A1["同步代理 dc1"]
        H1["HTTP 接收端 /v1/merge"]
        A1 -->|"SCAN TYPE GmCRDT--- / 键空间事件"| R1
        A1 -->|"CRDT.CONTEXT / CRDT.DELTA"| R1
        H1 -->|"CRDT.MERGE"| R1
    end
    subgraph DC2["站点 dc2"]
        R2["Redis / Valkey 主节点<br/>gemini_crdt.so"]
        A2["同步代理 dc2"]
        H2["HTTP 接收端 /v1/merge"]
        A2 -->|"CRDT.CONTEXT / CRDT.DELTA"| R2
        H2 -->|"CRDT.MERGE"| R2
    end
    A1 -->|"POST 增量，回复中带 dc2 新上下文"| H2
    A2 -->|"POST 增量，回复中带 dc1 新上下文"| H1
```

| 组件 | 职责 |
|---|---|
| `ChangeScanner` | 以 `SCAN cursor TYPE GmCRDT--- COUNT n` 周期性遍历键；可选订阅模块键空间事件，把变化的键放入优先队列。 |
| `PeerLink` | 每个远端站点一个实例，按键缓存远端站点的上下文编码与本地上次推送时的上下文编码（容量有界的 LRU）。 |
| `Transport` | 接口 `send(site, key, delta) -> context | None`。`DirectTransport` 直连远端 Redis 执行 `CRDT.MERGE`；`HttpTransport` 向远端 HTTP 接收端 POST 增量。 |
| `HttpReceiver` | 基于 `http.server` 的接收端，收到增量后在本站点执行 `CRDT.MERGE`，把回复中的上下文编码返回给发送方；增量返回 `CRDTSTALE` 时以 HTTP 409 回复并附带本站点当前上下文。 |

### 10.2 单键同步步骤

```text
local_ctx  = 本站点 CRDT.CONTEXT key
若 local_ctx 与 PeerLink 中记录的“上次推送时的本地上下文”逐字节相同，且距上次推送不足刷新间隔：跳过
remote_ctx = PeerLink 缓存的远端上下文（无缓存时省略 CONTEXT 参数）
delta      = 本站点 CRDT.DELTA key [CONTEXT remote_ctx]
new_ctx    = Transport.send(site, key, delta)      // 远端执行 CRDT.MERGE
成功：缓存 new_ctx 与 local_ctx，清零该键的连续拒绝次数
CRDTSTALE：删除缓存的 remote_ctx，取远端当前上下文后重做本步骤；连续 3 次仍被拒绝时记录错误并按退避间隔推迟该键
CRDTKEY（本地或远端）：记录警告并计入跳过计数，在键名绑定恢复一致之前跳过该键，不重试
其他失败：按指数退避重试，缓存不变
```

本地上下文未变时跳过推送：本站点没有新数据，远端已经从上一轮得到本站点的上下文。刷新间隔（默认 60 s）到期时仍推送一次，用于转发站点上下文表的变化，使链式拓扑中的墓碑能够回收。取远端当前上下文的方式：直连传输执行远端 `CRDT.CONTEXT`，HTTP 接收端在 409 回复中附带当前上下文。合并幂等，传输层只需保证至少一次投递。

### 10.3 Kafka 与 NATS 适配

消息队列类传输没有同步回复，`send` 返回 `None`。按上下文逐站点计算增量的做法需要每个目标站点一个主题和一条确认通道：发送方按“远端最近确认的上下文”计算增量并发布到 `crdt.delta.<site>` 主题；接收方合并后把新上下文发布到 `crdt.ack.<site>` 主题，发送方消费确认并更新缓存；接收方拒绝增量时，在确认消息中附带拒绝标记与当前上下文，发送方据此重置缓存。

更简单的做法是广播本地事件增量：本地事件增量的基准为空，可以原样发布到所有站点共用的主题，再以较长的周期按上下文逐站点补齐。以后实现 Kafka 或 NATS 适配时优先采用这一做法。示例只给出接口与消息格式，不引入第三方客户端库。

### 10.4 部署拓扑与集群模式

- 全互联（每个站点向其他所有站点推送）延迟最低；星形或链式拓扑借助 5.1 节的上下文转发同样可以回收墓碑。
- 源站点或目标站点为 Redis Cluster 时，同步代理按键槽路由请求，遇到 `MOVED` 时刷新槽位表，与 `ci/*_cluster_test.py` 中的路由方式相同。
- 子命令 `gc-floor` 对指定键批量执行 `CRDT.GC key FLOOR`，用于 5.5 节的站点下线处理。

---

## 11. Redis 7 与 Valkey 9 兼容

| 主题 | 设计 |
|---|---|
| 入口 | `RedisModule_OnLoad` 与 `ValkeyModule_OnLoad` 均调用同一初始化函数，与现有模块一致。 |
| Redis 7.2 已有的接口 | `CreateDataType`（`mem_usage2`、`copy2`、`free_effort2`）、`SetCommandInfo`、`SetCommandACLCategories`、`Register{String,Numeric,Bool}Config` + `LoadConfigs`、`SubscribeToServerEvent`（`FlushDB`、`SwapDB`、`Loading`、`ReplicationRoleChanged`）、`Replicate`、`ReplicateVerbatim`、`NotifyKeyspaceEvent`、`ReplyWithMap`、`ReplyWithBigNumber`、`GetRandomBytes`、`GetSelectedDb`、`GetContextFlags`。以上已在 Redis 7.2.11 源码 `src/module.c` 中逐一核对。 |
| 自定义 ACL 分类 | `RedisModule_AddACLCategory` 不在 Redis 7.2.11 中，只存在于仓库的头文件里。Valkey 9.0.5 与 9.1.0 的服务端二进制包含该接口名，以加载时的运行时检测为准。模块检查函数指针后调用，失败时只使用内置分类（8.5 节），与 `gemini-timeseries` 的做法相同。 |
| 其他可选接口 | 调用前检查函数指针，缺失时退化：无 `ReplyWithMap` 时返回扁平数组，与现有模块的处理方式相同。 |
| RDB 跨引擎 | 类型名与 `encver` 在两个引擎上相同；`ci/cross_engine_migrate_test.py` 增加 CRDT 键，验证 Redis 7.2.11 生成的 RDB 由 Valkey 9.0.5 / 9.1.0 加载，以及跨引擎实时 `PSYNC` 后摘要一致。 |
| 集群 | 单键命令与 KeySpecs 保证集群路由；`MIGRATE` 经 RDB 回调保留完整状态，键名与库号不变，绑定一致，迁移前后 `DEBUG DIGEST-VALUE` 不变。Valkey 9 在线槽迁移（`CLUSTER MIGRATESLOTS`）由 `ValkeyModule_OnLoad` 声明支持并订阅导入中止/完成事件清理暂存，`ci/crdt_atomic_slot_migration_test.py` 已在 Valkey 9.0.5 与 9.1.1 上验证目标主从与 AOF 一致性。 |
| RESP3 | 映射类回复在 RESP3 下为 Map，RESP2 下为扁平数组；`CRDT.COUNTER.*` 超出 `int64` 的值在 RESP3 下为大数。 |

---

## 12. 源码结构与跨平台链接隔离

```text
modules/gemini-crdt/
├── CMakeLists.txt
├── README.md                      # 命令参考（英文，与其他模块一致）
├── DESIGN.md                      # 模块设计摘要（中文，指向本文档）
├── src/
│   ├── rm_alloc.h                 # RedisModule_Alloc / std::malloc 测试桩与 RmAllocator
│   ├── crdt_types.h               # 常量、错误码、Dot、WriterId、CrdtType
│   ├── crdt_hlc.h / .cc           # 混合逻辑时钟
│   ├── crdt_context.h / .cc       # 区间式因果上下文
│   ├── crdt_object.h / .cc        # 五种类型、写入者表、合并、增量提取、墓碑回收
│   ├── crdt_codec.h / .cc         # 编码、校验、规范摘要、AOF 分块
│   ├── crdt_type.h / .cc          # GmCRDT--- 类型回调
│   ├── crdt_commands.h / .cc      # CRDT.* 命令、写入者管理、键名绑定、分块暂存区
│   └── redis_crdt_module.cc       # 双入口、CONFIG、INFO、事件订阅
└── tests/
    ├── crdt_hlc_test.cc  crdt_context_test.cc  crdt_object_test.cc
    ├── crdt_codec_test.cc  crdt_property_test.cc  crdt_fuzz_test.cc
    ├── crdt_rdb_test.cc  crdt_bench.cc
    └── tcl/
        ├── crdt_test.tcl  crdt_repl_test.tcl  crdt_multisite_test.tcl
examples/crdt_syncer/
├── README.md
└── crdt_syncer.py
ci/
├── crdt_cluster_test.py
└── crdt_soak_test.py
```

| 文件 | 是否包含 `redismodule.h` | 是否编入测试二进制 |
|---|---|---|
| `crdt_types.h`、`crdt_hlc.*`、`crdt_context.*`、`crdt_object.*`、`crdt_codec.*` | 否 | 是（静态库 `crdt_core_test_lib`，定义 `REDIS_CRDT_TESTING`） |
| `rm_alloc.h` | 仅在未定义 `REDIS_CRDT_TESTING` 时 | 是（测试模式下使用 `std::malloc`） |
| `crdt_type.*` | 是 | 仅 `crdt_rdb_test`（与 `redis_module_api` 一起链接，沿用 `rl_rdb_test` 的方式） |
| `crdt_commands.*`、`redis_crdt_module.cc` | 是 | 否 |

核心层不读取墙上时钟、随机数与节点配置：当前时间、`site-id`、`D`、`epoch` 与新写入者的 `wid` 都由命令层作为参数传入，测试可以构造任意时钟与写入者场景，`Merge` 的确定性也由此得到保证。

---

## 13. 测试计划

### 13.1 单元测试（GTest）

| 目标 | 覆盖内容 |
|---|---|
| `crdt_hlc_test` | 单调递增、逻辑计数进位、接收推进、超前时间戳截断 |
| `crdt_context_test` | 区间规范化、包含判定、并集、交集、差集、包含关系、边界值（`t = 1`、`2^63 − 1`）、与朴素点集合实现的随机对照 |
| `crdt_object_test` | 五种类型的全部操作与 3.11 节并发语义表逐行用例；写入者的生成与失效（`own` 为空、`epoch` 变化、新实例）；新写入者的声明区间只含新事件；增量提取与全量回退；基准检查；回收后过时副本不能带回已删除条目；类型不符；计数溢出与大数 |
| `crdt_codec_test` | 各类型与各种类编码往返；编码规范唯一（再编码逐字节相同）；6.4 节每条校验规则的反例；`own` 不进入编码 |
| `crdt_rdb_test` | 借助 `include/mock_redismodule_io.h` 验证 `rdb_save` / `rdb_load`、`copy2` 隔离（沿用 `binding`、不复制 `own`）、`digest`、`mem_usage2`、`free_effort2`、`aof_rewrite` 单块与多块 |

### 13.2 属性测试

仓库未引入第三方属性测试库，属性测试以固定种子的随机生成器实现：种子与迭代次数可由环境变量 `CRDT_PROPERTY_SEED`、`CRDT_PROPERTY_ITERS` 覆盖，失败时打印种子与最小化前的操作序列，便于复现。模拟器以“站点 → 分片节点 → 对象实例”三层建模，每个节点有独立的物理时钟（偏差在 `±D` 内随机）、`node_hlc` 与 `epoch`，从节点按可配置的延迟复制。

**操作类型**。随机操作序列从以下操作中抽取：

| 类别 | 操作 |
|---|---|
| 数据写入 | 五种类型的全部本地写命令，含计数器增量与 `CRDT.CLEAR` 的组合 |
| 本地删除 | `DEL`、过期、淘汰后再写入；`FLUSHDB` 后由同步重建 |
| 键搬移 | `RENAME`、`COPY`、改名后改回 |
| 节点故障 | 进程重启并丢失末尾未落盘的写入；从节点复制落后时立即提升（无等待时间），旧主节点的未复制事件已到达其他站点；提升时两节点时钟偏差取 `±D` 的边界值 |
| 集群 | 同一站点两个分片之间迁移槽；在一个分片上本地删除键、迁移槽后由同步在另一个分片上重建 |
| 同步 | 全互联、星形、链式拓扑；消息丢失、重复、乱序；分区与恢复；自动回收开关 |

**性质**。

| 编号 | 性质 | 断言 |
|---|---|---|
| P1 | 交换律 | `a ⊔ b ≡ b ⊔ a` |
| P2 | 结合律 | `(a ⊔ b) ⊔ c ≡ a ⊔ (b ⊔ c)` |
| P3 | 幂等律 | `a ⊔ a ≡ a`；`(a ⊔ b) ⊔ b ≡ a ⊔ b` |
| P4 | 单调性 | `a ⊔ b` 的上下文包含 `a` 的上下文 |
| P5 | 增量等价 | `b ⊔ Delta(a, ctx_b) ≡ b ⊔ a`（定理 2），含 `gc_floor` 非空与全量回退分支 |
| P6 | 乱序与基准检查 | 以接收方上下文的任意子集计算的增量（模拟晚到的旧增量）合并结果与 P5 相同；基准不被包含的增量被拒绝且状态逐字节不变，改用当前上下文重新提取后结果与 P5 相同 |
| P7 | 编码往返 | `decode(encode(x)) ≡ x`，`encode(decode(encode(x))) == encode(x)` |
| P8 | 不变式与声明真实 | 每步操作与合并后 I1–I3 成立；每个写入者的已知范围是单个区间；任一节点为本写入者声明的区间内的事件都已应用到该节点的状态中（条目存活，或有对应的墓碑或回收下界） |
| P9 | 语义判定 | 记录全部事件及其因果过去，按定义独立计算期望值：集合成员存在当且仅当存在未被任何后继删除观察到的新增；MV 读取为因果极大写入集合；LWW 为其中按 LWW 全序最大者；计数器为全部增量减去被观察重置的部分；Map 逐字段同理。本地丢失、但已到达至少一个其他站点的事件计入期望值；在任何站点都不存在的事件不计入 |
| P10 | 随机分区收敛 | 按上述操作类型运行 3–5 个站点，分区恢复后进行若干轮全互联同步，断言各站点 `state_digest` 与全部读取结果相同，读取结果等于 P9 的期望值，`dot_conflicts` 为 0，且墓碑数在稳定后降为 0 |

`≡` 表示上下文、点存储、计数槽与偏移相同（即 `state_digest` 相同）；关闭自动回收的用例额外比较墓碑、`gc_floor` 与 `peers`。

### 13.3 Fuzz

- 对合法 STATE、DELTA、CONTEXT 编码做随机截断、逐字节翻转、计数字段替换为极大值、区间与站点、写入者下标篡改；断言解码器拒绝或成功，不崩溃、不越界、不产生超出输入规模的分配。
- 对解码成功的输入继续执行合并与再编码，断言不变式与编码往返成立。
- Fuzz 测试在 ASan + UBSan 构建下运行，与现有模块的 `*_fuzz_test` 相同。

### 13.4 Tcl 集成测试

| 脚本 | 覆盖内容 |
|---|---|
| `crdt_test.tcl` | 单服务端：全部 25 条命令的正常与错误路径；RESP2 与 RESP3 回复；`site-id` 未配置时的拒绝；`CONFIG GET/SET`；`INFO GeminiCRDT`；内置 ACL 分类与逐条命令授权，以及自定义分类在不支持时的退化；键空间通知；`COPY`、`RENAME`、`MOVE`、`SWAPDB`、以另一键名 `RESTORE` 后的 `CRDTKEY` 与读取，改名后改回恢复读写；以原键名 `DUMP` / `RESTORE`；`SAVE` 后重启摘要不变；`aof-use-rdb-preamble no` 下 AOF 重写（含超过 64 KiB 的多块键）重启摘要不变；加载之外执行 `CRDT.LOADCHUNK` 被拒绝；加载期间 `FLUSHDB` / `SWAPDB` 的暂存处理 |
| `crdt_repl_test.tcl` | 主从复制：本地写、合并、自动回收、`CRDT.GC FLOOR` 之后主从摘要一致；从节点配置不同的 `site-id` 与 `auto-gc` 时仍一致；可写从节点上客户端执行 CRDT 写命令返回 `READONLY`；主节点写入后在复制完成前暂停从节点并立即提升，旧主节点的事件经第三个站点送回后各站点收敛，计数器无丢失 |
| `crdt_multisite_test.tcl` | 三个独立服务端作为三个站点：随机操作与随机分区同步后收敛；站点长期离线后收到全量增量；墓碑在全员同步后回收为 0；一个站点 `DEL` 键并重新写入后，旧缓存增量返回 `CRDTSTALE`，重新同步后三站点收敛到删除前内容与新写入的合并；以 `appendfsync no` 重启丢失末尾写入后，其他站点补回数据；未配置 `site-id` 的只读站点反复收到全量增量，配置后不再出现 |

### 13.5 Python 测试

| 脚本 | 覆盖内容 |
|---|---|
| `ci/crdt_cluster_test.py` | 3 节点集群：键分布到 3 个分片、`MOVED` 路由、实时 `MIGRATE` 前后摘要一致、迁移后继续写入与跨键增量合并；在一个分片上 `DEL` 键、迁移槽后由同步重建并写入，与其他站点收敛 |
| `ci/crdt_atomic_slot_migration_test.py` | Valkey 9 在线槽迁移：两节点集群，一个槽内放入五种类型的 CRDT 键（含 AOF 重写时拆为多个 `CRDT.LOADCHUNK` 的大集合），执行 `CLUSTER MIGRATESLOTS`。服务端执行迁移时，断言目标端的值与 `DEBUG DIGEST-VALUE` 等于源端，且目标端下一次写入分配新的写入者；服务端拒绝时，断言错误明确、槽与键留在源节点、源端摘要不变且可继续写入、目标端没有该槽的键。Redis 7 上输出 SKIP |
| `ci/crdt_soak_test.py` | 2–3 个站点并发读写，以子进程运行 `examples/crdt_syncer` 进行同步，期间执行 `BGREWRITEAOF`、重启与故障切换；结束时断言零崩溃、`state_digest` 一致、墓碑回收；时长由 `CRDT_SOAK_DURATION_SEC` 控制 |
| `ci/sdk_compat_test.py` 等共享脚本 | 增加 `test_crdt_sdk`（redis-py RESP2 / RESP3，含 `CRDTSTALE`、`CRDTKEY` 错误码的识别）、`GeminiCRDT.*` 配置的 `CONFIG REWRITE`、跨引擎迁移数据集中的 CRDT 键 |

### 13.6 CI 接入与验收矩阵

| 环境 | 构建 | GTest（Normal / ASan+UBSan） | Tcl | 集群、Soak、SDK、跨引擎 |
|---|---|---|---|---|
| macOS arm64（本地，Redis 7.2.11 由 `deps/` 离线编译） | 是 | 是 | 是 | 部分 |
| Docker `Dockerfile.redis7`（Ubuntu 22.04，GNU ld） | 是 | 是 | 是 | 是 |
| Docker `Dockerfile.valkey9`（Valkey 9.0.5） | 是 | 是 | 是 | 是 |
| Docker `Dockerfile.valkey9` + `BASE_IMAGE=valkey/valkey:9.1.0` | 是 | 是 | 是 | 是 |

全部既有模块的测试在同一矩阵中回归，确认无退化。微基准 `crdt_bench` 测量本地写、合并、增量提取的吞吐，加入 `ci/run_benchmarks.sh`；文档中引用的数字须注明机器、构建类型与场景，并在独占的计时环境下测得。

---

## 14. 实施计划与提交划分

按仓库已有模块的提交组织方式（参照 `gemini-ratelimit` 的合入记录）分为以下提交，每个提交可独立构建、测试通过：

| 顺序 | 提交 | 内容 |
|---|---|---|
| 1 | `feat(gemini-crdt): add multi-active CRDT data types and delta-state sync` | 核心层、类型回调层、命令层、入口、基础 GTest 与 `crdt_test.tcl`、顶层 `CMakeLists.txt` 的 `add_subdirectory` |
| 2 | `test(gemini-crdt): add property-based, fuzz, replication and multi-site suites` | `crdt_property_test`、`crdt_fuzz_test`、`crdt_rdb_test`、`crdt_repl_test.tcl`、`crdt_multisite_test.tcl` 及测试中发现问题的修复 |
| 3 | `feat(gemini-crdt): add cross-datacenter syncer example` | `examples/crdt_syncer/` |
| 4 | `chore(gemini-crdt): wire CI, release, benchmarks, cluster and soak tests` | `ci/crdt_cluster_test.py`、`ci/crdt_soak_test.py`，以及 `ci/run_tests.sh`、`ci/run_benchmarks.sh`、`ci/sdk_compat_test.py`、`ci/config_tls_test.py`、`ci/cross_engine_migrate_test.py`、`.github/workflows/release.yml` 的接入 |
| 5 | `docs(gemini-crdt): add command reference, design notes and changelog` | 模块 `README.md` 与 `DESIGN.md`、顶层 `README.md`、`CHANGELOG.md` 的 `[Unreleased]`、`CLAUDE.md` 的测试命令与版本范围、`doc/README.md` 索引、`future.md` 状态 |

共享文件的改动只做接入所需的追加（构建目标、测试任务、发布产物列表），不修改其他模块的源码与测试。

---

## 15. 已知限制

首版尚未实现或尚未验证的事项，以及各项的验收方法，见 [crdt-followups.md](crdt-followups.md)。

1. **本地删除**：Redis 原生的 `DEL`、`UNLINK`、过期、内存淘汰、`FLUSHDB`、`FLUSHALL` 只作用于本站点，被删除的数据在下一轮同步时由其他站点送回；键级 TTL 不在站点间复制。跨站点删除内容应使用 `CRDT.CLEAR`；存放 CRDT 键的实例应使用不淘汰 CRDT 键的内存策略（7.5 节）。
2. **键搬移**：`RENAME`、`MOVE`、`COPY`、`SWAPDB` 与以另一键名或库号 `RESTORE` 之后，对象只读，需要按 3.4 节的方式重新写入目标键。
3. **写入者增长**：每次“重启、故障切换或本地删除之后再写入”都会为该键增加一个写入者，占用写入者表项与一个上下文区间；写入者条目不合并（D3）。周期性删除再重建同一个键、依靠过期后重建同一个键的用法会使写入者持续增长并最终达到 6.4 节的上限，不受支持；需要周期性清空内容时应使用 `CRDT.CLEAR`。
4. **计数器元数据**：计数器与 Map 计数字段为每个曾经增量的写入者保留一个槽和一个偏移，字段删除后不回收，因此 G3 的验收只针对墓碑。字段名基数高且频繁增删的 Map 会持续增长（D17）。
5. **LWW 裁决依赖时钟**：并发写入之间的 LWW 结果取决于各节点的时钟；因果上的先后不受影响。由于不再设置时钟下界，重启与故障切换后本站点的时间戳不会领先物理时间。
6. **站点标识**：两个站点使用相同的 `site-id` 时，墓碑回收可能早于其中一个站点的进度，该站点因此收到额外的全量增量（3.2 节）。
7. **写入者标识冲突**：两个写入者的 `wid` 相同的概率可以忽略（3.2 节）。若发生，一个写入者的声明区间会覆盖另一个写入者的事件，声明不再属实，可能造成条目被误删；`dot_conflicts` 只能发现其中同一点对应不同内容的部分。
8. **墓碑回收依赖全员同步**：任一曾写入该键的站点长期不同步，墓碑就不会自动回收，需按 5.5 节手动处理；未配置 `site-id` 的节点不参与成员集合，会反复收到全量增量。
9. **信任边界**：`CRDT.MERGE` 接受的增量可以声明任意上下文与事件，错误或恶意的增量会造成数据丢失。应按 8.5 节逐条命令授权，只允许同步器调用。
10. **Map 嵌套深度**：字段值只支持寄存器与计数器，不支持嵌套 Map 或集合。
11. **全量回退的代价**：上下文落后于回收下界的站点收到全量状态，大对象的回退增量与对象本身同量级。
12. **内存整理**：第一个版本的 `defrag` 回调不迁移内存。
13. **同步器示例**：示例不保证恰好一次投递，依靠合并幂等；Kafka 与 NATS 只有接口定义。
14. **Valkey 9 在线槽迁移**：已在 `ValkeyModule_OnLoad` 中声明 `VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION`，`CRDT.LOADCHUNK` 仅接受加载、槽导入（`VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT`）与复制链路，目标主从与 AOF 状态一致，首次本地写生成新写入者。
15. **未核对：Valkey 9 的 `AddACLCategory`**：11 节关于 Valkey 9.0.5 与 9.1.0 提供该接口的说法只来自服务端二进制的字符串检查，尚未对照 Valkey 源码核对；模块以加载时的运行时检测为准，接口缺失时只使用内置分类。

---

## 16. 待定取舍

以下取舍在实现前需要确认。每项列出本设计的默认选择（更保守的方案）与备选方案。

| 编号 | 议题 | 默认选择 | 备选方案与影响 |
|---|---|---|---|
| D1 | 站点标识来源 | 必须显式配置 `GeminiCRDT.site-id`，未配置时拒绝本地写入；启动时设定，运行期不可修改 | 自动生成并持久化在 RDB 辅助数据中：无需配置，但用同一 RDB 初始化另一站点时两站点共享标识，墓碑回收的成员集合出错 |
| D2 | 时钟偏差参数 | 单一参数 `max-clock-drift-ms`，默认 5000，只用于接收截断 | 截断点改为 `now`：本节点时钟永不超过本地物理时间，但正常的时钟偏差也会触发截断，时间戳不再总与事件的先后顺序一致；因果 LWW 的结果不受影响，只影响并发写入之间的裁决与诊断 |
| D3 | 写入者条目的合并 | 不合并，每次重启、切换或本地删除后再写入的键多一个写入者 | 在旧写入者的全部事件因果稳定、且没有存活条目与计数槽时，把它的上下文并入回收下界并删除表项；需要另行论证过时副本不会带回其条目 |
| D4 | 本地事件的复制形式 | 复制为 `CRDT.MERGE key δ`，与合并共用代码路径 | 复制为带显式点参数的原命令：AOF 可读，但每条命令都要多一套内部参数解析 |
| D5 | 自动回收 | 默认开启，回收结果以 `CRDT.GC key FLOOR` 显式复制 | 只允许手动回收：复制流更简单，墓碑需运维定期清理 |
| D6 | LWW 实现 | 因果 LWW（并发写入在被取代前保留） | 经典单值 LWW：内存更省，时钟落后的站点上后发生的写入可能输给先发生的写入 |
| D7 | 集合重复新增 | 生成新点并产生墓碑，保证新增优先 | 成员已存在时不生成事件：开销更小，但与其他站点的并发删除竞争时删除胜出 |
| D8 | 计数器重置 | 支持观察重置（`CRDT.CLEAR`），代价是每写入者保留偏移 | 顶层计数器不支持重置，Map 计数字段删除时保留旧值语义 |
| D9 | Map 字段类型冲突 | 寄存器与计数器并存，读取以寄存器为准，`INCRBY` 报错 | 计数器优先；或按 HLC 比较最近一次写入的种类 |
| D10 | 命令命名 | 按类型分层的 `CRDT.<TYPE>.<OP>` | Redis 风格的 `CRDT.SADD`、`CRDT.INCRBY` 等：更短，但寄存器与计数器的 `GET` 需要区分 |
| D11 | 同步命令的访问控制 | 全部版本登记内置分类并给出逐条命令的授权写法；提供 `AddACLCategory` 的服务端上另建 `crdt`、`crdt-sync` 分类 | 增加配置项，默认禁用 `CRDT.MERGE` 与 `CRDT.GC FLOOR`，需要显式开启 |
| D12 | 长度上限 | 成员与字段名 64 KiB，值 16 MiB，写命令、合并、加载三处执行同一上限 | 放宽到服务端 `proto-max-bulk-len`，三处的校验随之放宽 |
| D13 | 站点成员配置 | 不配置成员，成员由键上下文与站点上下文表推断 | 增加成员配置项，可排除已下线站点、加快回收，但成员变更需要所有站点同步修改配置 |
| D14 | 同步器传输 | 实现直连与 HTTP，Kafka 与 NATS 只给接口 | 实现 Kafka 或 NATS 适配，需要在 `deps/` 中引入客户端库以满足离线构建 |
| D15 | 基准不被包含的增量 | 返回 `CRDTSTALE`，要求以当前上下文重新提取（4.6 节） | 接受并合并：少一次往返；接收方可能删除条目而暂时缺少对应墓碑，在它再次与源站点同步之前，这一删除不能经由它转发；I3 在此期间不成立 |
| D16 | 键名绑定的范围与处理 | 绑定库号与键名，不一致时只读 | 只绑定键名：`MOVE` 与 `SWAPDB` 后可继续同步，但同步多个库时跨库搬移会混合两个库中同名键的内容；或在搬移时收缩上下文、允许继续同步，搬移后的内容会合并进其他站点的目标键 |
| D17 | 计数器元数据回收 | 不回收，G3 只针对墓碑 | 对所有槽与偏移因果稳定且贡献为零的 Map 字段删除其计数状态，并以回收下界阻止过时副本带回；仍存活的写入者之后再次增量时需要保留偏移，回收条件需另行论证 |
| D18 | 写入者数达到上限时的行为 | 实现前规定。初步方案：本地写入需要新写入者而对象已有 65536 个写入者时报错；合并结果会超过上限时拒绝，状态不变，使任何已写入的状态都能被重新加载 | 提高上限或改为可配置；需同时规定写命令、合并与加载三处一致的检查 |

---

## 17. 参考文献

1. M. Shapiro, N. Preguiça, C. Baquero, M. Zawirski. *Conflict-free Replicated Data Types*. SSS 2011.
2. P. S. Almeida, A. Shoker, C. Baquero. *Delta State Replicated Data Types*. Journal of Parallel and Distributed Computing, 2018.
3. N. Preguiça, C. Baquero, P. S. Almeida, V. Fonte, R. Gonçalves. *Dotted Version Vectors: Logical Clocks for Optimistic Replication*. arXiv:1011.5808, 2010.
4. S. Kulkarni, M. Demirbas, D. Madeppa, B. Avva, M. Leone. *Logical Physical Clocks*. OPODIS 2014.
5. C. Baquero, P. S. Almeida, A. Shoker. *Pure Operation-Based Replicated Data Types*. arXiv:1710.04469, 2017（因果稳定性的定义）。
6. A. Bieniusa, M. Zawirski, N. Preguiça, M. Shapiro, C. Baquero, V. Balegas, S. Duarte. *An Optimized Conflict-free Replicated Set*. arXiv:1210.3368, 2012.
