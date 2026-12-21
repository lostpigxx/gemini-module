# gemini-crdt 写入者回收设计 RFC（`GMCD` v2）

> **文档状态**：已实现（`GMCD` v2，`kCodecVersion = 2`，`kCrdtRdbEncVer = 2`）  
> **关联文档**：[crdt-design.md](crdt-design.md)（架构设计）、[crdt-followups.md](crdt-followups.md)（第 3 项）

---

## 1. 背景与问题定义

在 `GMCD` v1 中，写入者标识为 `w = (site-id, random64)`，且与单个对象实例的一个主节点时期绑定（见 [crdt-design.md](crdt-design.md) 3.1 节）。每次进程重启、主从故障切换、槽迁移或本地 `DEL` 后重建，下一次本地写入都会为该键新增一个写入者。

v1 中写入者只增不减，会带来三类长期运行风险：

1. **元数据与同步流量按 `O(S × W)` 增长**：`ctx`、`gc_floor`、计数器槽/偏移以及 `peers` 中每个站点的上下文都随写入者数 `W` 线性增长（`peers` 总规模为 `O(S × W)`）。
2. **硬上限 `65536` 死锁悬崖**：单个键累计达到 `65536` 个写入者后，需要新写入者的本地写与合并均返回 `ERR CRDT writer limit reached for this key`；两个各自未超限但并集超限的站点无法收敛。
3. **周期性删除重建场景不可用**：依赖过期或定期 `DEL` 重建热键的业务会加速耗尽写入者配额。

---

## 2. 为什么简单回收方案不成立

在提出正式方案前，先排除两类常见但存在正确性漏洞的直觉做法：

### 2.1 单边直接删除写入者（错误）
若站点 A 在某写入者 `w` 没有存活条目且无墓碑时直接将其从 `A.ctx`、`A.gc_floor`、`A.tables` 删除：
- **回弹与无限全量同步**：尚未删除 `w` 的站点 B 仍持有 `w ∈ B.gc_floor`。下次 B → A 同步时因 `B.gc_floor ⊄ A.ctx` 触发 `FULL` 增量，直接把 `w` 重新插回 A。
- **僵尸数据复活**：任何延迟到达的旧增量若仍携带 `w` 的已删条目，A 因已忘记 `w` 的上下文而将其当作全新点重新写入。

### 2.2 按站点时间戳水位线淘汰写入者（错误）
由于 v1 的 `wid` 是无序 64 位随机数，且进程重启后 `node_hlc` 不持久化（[crdt-design.md](crdt-design.md) 3.2 节），如果站点发生 NTP 时钟回拨，重启后新生成的写入者 `w_new` 可能产生比旧写入者 `w_old` 更小的时间戳 `t`。因此无法用单一的 `retired_ts[site]` 水位安全区分新旧写入者。

---

## 3. 核心设计：两阶段代际折叠（Two-Phase Generation Folding）

本方案在不引入分布式锁、不阻塞写入、不依赖物理时钟单调性的前提下，通过引入单调递增的**写入代际（generation）**实现写入者回收与计数器折叠，保持合并运算的交换律、结合律与幂等律（P1–P3）。

### 3.1 新增状态字段（`GMCD` v2）

| 字段 | 类型 | 合并规则 | 含义 |
|---|---|---|---|
| `write_gen` | `uint64_t` | `max(a, b)` | 当前要求新写入者采用的最小代际（默认 `0`） |
| `folded_gen` | `uint64_t` | `max(a, b)` | 已完成确定性折叠的最高代际（使用 `optional<uint64_t>` 或 `folded_gen_plus_1`，`0` 表示尚未折叠任何代际） |
| `WriterId.gen` | `uint64_t` | 随写入者不可变 | 写入者诞生时的代际（`WriterId = (site, gen, wid)`） |
| `CounterState.folded`（`FoldedCounter`） | `{active, Int128 value, reset_gen, Dot rdot}` | 相同 `folded_gen` 下 `Reset` 胜 `Live`；跨代合并提取低代侧 `gen >= F_new + 1` 的重置点 | 已折叠代际（`gen < folded_gen`）的全部计数器净贡献（128 位有符号整数，不溢出且保留零值 OR-Map 计数字段可见性） |
| `peers[site].write_gen` | `uint64_t` | `max` | 已知该站点已达到的最高 `write_gen` |

**写入者生成规则更新**：
- 当对象当前活跃写入者 `own` 的 `own.gen < obj.write_gen` 时，下一次本地写入自动使 `own` 失效并分配一个 `gen = obj.write_gen` 的新写入者。
- 由此保证：一旦某站点观察到 `write_gen >= g + 1`，该站点此后**永远不会**再以任何 `gen <= g` 的写入者产生新事件。

### 3.2 回收条件与两阶段流程

写入者回收针对某个目标代际 `g`（满足 `g > folded_gen`）分两阶段推进，全程无写停顿：

#### 阶段一：推进代际（Quiesce `gen <= g`）
- **触发时机**：主节点发现 `gen <= g` 的已退休写入者数超过阈值（如 `GeminiCRDT.writer-compact-threshold`，默认 `256`），或运维执行 `CRDT.COMPACT key`。
- **动作**：主节点将 `obj.write_gen = max(obj.write_gen, g + 1)`，并以确定性命令 `CRDT.COMPACT key ADVANCE <g+1>` 写入复制流与 AOF；随后通过正常增量同步传播到所有站点。
- **效果**：所有站点收到 `write_gen = g + 1` 后，新写入全部迁移至 `gen >= g + 1` 的写入者，旧代际 `gen <= g` 彻底冻结，不再产生任何新点、新墓碑或新计数增量。

#### 阶段二：因果稳定后确定性折叠（Fold `gen <= g`）
- **前置条件**（全部满足方可折叠代际 `g`）：
  1. **全员已静默旧代际**：对所有成员站点 `m ∈ members`（定义同 5.2 节），均有 `known_write_gen(m) >= g + 1`。
  2. **旧代际事件全部因果稳定**：对本对象中所有 `w.gen <= g` 的写入者 `w`，均有 `ctx[w] ⊆ stable` 且 `ctx[w] ⊆ gc_floor`（所有涉及 `gen <= g` 的墓碑均已回收完毕）。
  3. **无未完成的跨站点存活引用**：对于点存储（`SET`/`LWW`/`MVREG`/`MAP` 寄存器字段），仅回收**当前点存储中没有任何存活点**的 `gen <= g` 写入者；若某个 `gen <= g` 写入者仍有存活条目（如集合中一直未被删除的老成员），该写入者可保留在 `writers` 中，或由阶段二将旧代际的 `CounterState` 折叠并仅剔除“零存活点 + 零墓碑”的死亡写入者。
     - **推论**：对高频重启/故障切换/覆盖的热键，99%+ 的历史写入者均已无存活点，均可被彻底删除；极少数仍持有永不删除老成员的写入者保留其单条记录，完全不改变点存储语义（无需重签点 ID）。
- **确定性折叠动作**：
  1. **计数器折叠**（顶层 `COUNTER` 与 `MAP` 计数字段）：
     对每个满足 `w.gen <= g` 的写入者 `w`，将其在 `CounterState` 中的当前净贡献（按 3.7 节规则：若 `base.obs_t >= slot.t` 则贡献为 0，否则 `dp = slot.p - base.bp, dn = slot.n - base.bn, dk = slot.k - base.bk`）累加进 `(folded_p, folded_n, folded_k)`，随后删除该 `w` 的 `slot` 与 `base`（若 `rdot.writer.gen <= g`）。
     - 若某 `base` 对应的 `w.gen <= g` 但 `rdot.writer.gen > g`（新代际的 `CLEAR` 重置了旧代际的槽），因 `w` 已冻结且被重置，`w` 的净贡献已永久为 0，直接删除 `slot` 与 `base` 即可，不影响 `CounterValue()`。
  2. **清理死亡写入者**：
     对所有满足 `w.gen <= g` 且在 `store`、`tombstones`、剩余 `slots`/`bases` 中引用计数为 0 的写入者 `w`，将其从 `ctx`、`gc_floor`、`peers[*]`、`tables` 中删除。
  3. **推进 `folded_gen = g`**，并以 `CRDT.COMPACT key FOLD <g>` 复制到从节点与 AOF。

### 3.3 合并规则与半格三律证明（P1–P3）

设两副本状态为 `A` 和 `B`，合并 `A ⊔ B` 时：

1. `write_gen = max(A.write_gen, B.write_gen)`，`folded_gen = max(A.folded_gen, B.folded_gen)`。
2. **计数器合并**：
   - 若 `A.folded_gen == B.folded_gen`：双方对所有 `gen <= folded_gen` 的折叠结果完全一致（因为阶段二仅在全员静默且因果稳定后基于同一份冻结历史计算），直接沿用该 `(folded_p, folded_n, folded_k)`；对 `gen > folded_gen` 的槽与偏移按 v1 规则逐写入者取较大者。
   - 若 `A.folded_gen > B.folded_gen`：采用 `A` 的 `(folded_p, folded_n, folded_k)`；忽略 `B` 中所有 `w.gen <= A.folded_gen` 的计数槽与偏移（它们已被确定性吸收进 `A` 的折叠基线），只合并 `gen > A.folded_gen` 的槽与偏移。
   - 对称地处理 `B.folded_gen > A.folded_gen`。
3. **点存储与上下文合并**：
   - 对任意 `w.gen <= merged_folded_gen` 的写入者：若其已被高代际方判定为死亡写入者（不在高代际方的 `store` 中），合并时丢弃低代际方携带的该 `w` 的 `ctx`/`gc_floor`/`peers` 记录及任何迟到的死亡条目（防止僵尸复活与写入者回弹）。
   - 对 `w.gen > merged_folded_gen` 的所有写入者：完全沿用 v1 点存储与因果上下文合并规则。
4. **增量提取与全量回退**：
   - 当请求方上下文的 `folded_gen < S.folded_gen` 时，`CRDT.DELTA` 强制返回 `FULL` 增量（与 `gc_floor` 回退机制一致），使未折叠站点一步追平到 `S.folded_gen` 并同步释放本地旧写入者。

**半格性质论证**：
- **交换律**：`max(a, b) == max(b, a)`；同一 `folded_gen` 下折叠结果是冻结历史的确定性函数，`A` 与 `B` 完全对称；`gen > folded_gen` 部分沿用 v1 定理 1。
- **结合律**：对 `A, B, C`，最终 `merged_folded_gen = max(f_A, f_B, f_C)`，所有 `gen <= merged_folded_gen` 的历史均由达到该最高折叠代际的同一确定性基线表示，与合并顺序无关。
- **幂等律**：`A ⊔ A` 的 `write_gen`、`folded_gen`、折叠基线与活跃写入者均不变。

---

## 4. 编码演进、旧数据兼容与混合部署策略

| 维度 | 方案 |
|---|---|
| 编码版本 | 头部版本字节升级为 `2`（`GMCD` v2）；`RDB` 类型名保持 `GmCRDT---`，`encver = 2`。由于 `gemini-crdt` 尚未正式发布，采用干净的纯 v2 编码格式，拒绝 `version != 2` 并返回 `ERR unsupported CRDT encoding version`。 |
| 混合版本站点 | 不允许 v1 与 v2 站点混合同步（解码器严格校验 `version == 2`）。 |
| 站点永久下线 | `CRDT.COMPACT key FORCE` 跳过 `GenerationStable` 等待，收集旧代墓碑并**强制折叠一代**（`folded_gen -> folded_gen + 1`），但不会从 `peers` 中永久移除该站点；因此后续普通 `CRDT.COMPACT` 与自动压缩仍会等待该下线站点，需再次显式执行 `FORCE`（可持久化且防回弹的成员退役机制列为后续增强项）。 |
| 运维前置约束 | `GenerationStable` 基于当前 `peers` 中已知成员集合判定：在开启较低的 `writer-compact-threshold` 自动折叠前，应确保参与同一键多活的全部站点已完成首轮同步；`ADVANCE` 应持久化/复制到从节点，且开启 AOF 重写时保持默认 `aof-use-rdb-preamble yes`，以确保 RDB `aux_save2` 持久化已删除键的代际下界与基线恢复标记。 |

---

## 5. 实施前验收计划

正式实现 v2 时，必须满足以下全部验收项：

1. **属性测试扩展**：在 `crdt_property_test` 中加入“高频重启 + 故障切换 + `DEL` 重建 + 并发 `ADVANCE`/`FOLD`”长循环，验证：
   - 半格三律（P1–P3）、增量等价（P5）、随机分区收敛（P10）全部通过；
   - 写入者总数长期保持有界（远低于 `65536`）；
   - 计数器值与所有未重置增量的真实总和逐一相等。
2. **编码与持久化一致性测试**：验证当前版本（`GMCD` v2、`RDB encver = 2`、AUX v4）生成的 RDB 与 AOF 可完整加载回放且摘要与读取结果一致；验证收到不支持的编码版本或 AUX 版本时明确拒绝并返回错误且不破坏状态。
3. **主从与集群测试**：验证 `ADVANCE` 与 `FOLD` 命令经复制流同步到从节点与 AOF 后，`DEBUG DIGEST-VALUE` 逐字节一致。
