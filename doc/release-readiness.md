# gemini-module 发布准备跟踪表

**当前状态为 unstable，九个模块和 CRDT Syncer 均未获准发布。** 本页跟踪 Valkey 9.1.5 产品线首次对外提供可维护二进制包的准备工作。各模块独立验收、独立发布。现阶段继续遵循[仓库兼容约定](../README.md)，节点使用同一提交的构建。

**建议先用 Bitmap 做一次独立打包和恢复演练，全程不上传。** 以可从明细重建的 ID 集合为场景，用普通集合核对结果。JSON 和 Bloom 可以并行准备单机候选版（RC）。Cluster 故障期间的读数差异仍待定位。Search 应先演练在新实例上重建索引。

[共用发布工程](#共用发布工程) · [分阶段验收](#分阶段验收) · [模块验收](#模块验收) · [基线实测](#基线实测) · [复核方法](#复核方法) · [进展记录](#进展记录)

## 总览

以下顺序按恢复失败的影响、数据能否重建、接口范围和现有证据建议。试点需求可以调整顺序。版本号、测试时长和支持范围均为建议，尚未排期。

| 对象 | 建议首发范围 | 当前进度与限制 | 下一步 |
|---|---|---|---|
| [Bitmap](#bitmap) | 首个独立 RC，64 位 ID 集合与留存分析 | 短时压力测试与四路摘要通过，未验实际发行包 | 固定两种格式，解包后验证大键、高位 ID 与恢复 |
| [JSON](#json) | 第一批，单机文档读写 | 双 RESP 回归通过，Cluster 原始测试 4 次中 2 次有差异 | 核对故障时的命令回复，验证混合格式导出回退 |
| [Bloom](#bloom) | 第一批，单机可重建 BF | BF 互迁已有测试，Cluster 诊断出现 BF 和 CMS 差异 | 确定写入是否成功，分开验收五类结构 |
| [TimeSeries](#timeseries) | 第二批，单机或主从指标序列 | 大对象通过，组合边界待验 | 独立重算迟到、删除和保留窗口叠加后的降采样 |
| [Graph](#graph) | 第二批，有界邻域与时态查询 | 大图通过，规模上限待定，整理内存的说明过时 | 校正文档，测热点扇出和旁路请求延迟 |
| [RateLimit](#ratelimit) | 第二批，容许短时偏差的网关 | 大规模回放通过，暂缓权威计费 | 对账超时重试、切主和租约结算 |
| [Queue](#queue) | 受控试点，可幂等重放的任务 | ACK/NACK 仍允许省略租约 | 确定所有权校验、重投窗口与级联预算 |
| [Search](#search) | 单机 ON HASH 预览 | 同构建恢复通过，跨提交 AUX 不兼容会阻止实例启动 | 验证源数据重建和切回，再验 JSON、向量与 Cluster |
| [CRDT](#crdt) | 多站点实验，非关键且有校验源的数据 | 有收敛测试，长分区与永久退役待验 | 演练折叠、删除重建、站点回归和退役 |
| [CRDT Syncer](#crdt-syncer) | 独立交付，先与 CRDT 配对验证直连 RESP | 已有 Rust CI，九模块归档不包含同步器 | 固定版本组合，验证检查点、重放和积压排空 |

### 如何更新

1. 先读总览和对应条目。只在本文件维护发布准备进度。模块设计、命令文档和 CI 报告作为证据链接，旧路线图与历史审计保留当时的结论。
2. 任务影响发布准备时，在同一 PR 修改对应行的进度、限制和下一步，勾选有证据的专项，在文末追加一条[进展记录](#进展记录)。保留原始失败和并行任务的记录。无关改动无需追加。
3. 共用工程只在下方清单中勾选。分阶段条件按**对象、候选构建和拓扑**分别记入进展记录，如 `Bitmap / 单机 / A3`。注明提交或包摘要、架构、结果和证据。换包或范围变化后，标出需重验的项。
4. 失败需写明影响范围和解除条件。复跑通过时保留未解释的失败。结论有变时更新总览，并在新记录中引用旧证据。通过验收后仍须单独获得发布授权。

## 共用发布工程

评估时的 [Release 工作流](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/.github/workflows/release.yml#L61)在 CI 成功后重新构建。每种架构固定打包九个库和三个根文件，缺少各模块的使用说明。演练只检查归档可读性和校验和。[CMake 版本](../CMakeLists.txt)与[模块版本宏](../include/gemini_version.h.in)共用一套数字。

- [ ] **按模块选包。** 建立发布清单，第一项只选 `gemini_bitmap.so`。记录架构、文件、测试入口、文档、依赖和格式。继续跑全仓 CI。
- [ ] **区分模块版本。** 可采用 `bitmap/v0.1.0-rc.1` 等独立标签。现有 `v*` 触发器和全局版本检查尚不支持。对齐标签、构建与运行时标识，显式设置预发布状态，隔离演练和上传步骤。
- [ ] **测试同一份归档。** 按架构各构建一次，封包后解压验证，发布步骤只接收已验证的原包。附安装、支持范围、回退、已知限制、变更、许可、依赖清单和校验和。将验证报告与不可变样本绑定到构建。
- [x] **区分旧产品线。** [旧路线图](roadmap.md)中的六模块版本已标为历史记录。评估时公开 [Releases](https://github.com/lostpigxx/gemini-module/releases) 与 [tags](https://github.com/lostpigxx/gemini-module/tags) 列表为空，[2026-12-10 的 v1.5.2 发布任务](https://github.com/lostpigxx/gemini-module/actions/runs/48532231768)有成功记录。后续避免复用旧标签，首页通过本表查询各模块进度。

## 分阶段验收

以下条件逐个模块验收。同步器按对应的传输、检查点、断点恢复和重放路径验收，跳过仅适用于动态库的检查。首个正式版可从小范围的 0.1.0 开始。建议从第一份公开 RC 保留兼容样本，0.1.x 维护补丁兼容性。无需追溯兼容所有 unstable 快照，也无需等待所有模块完成。

### A 公开 RC 前

- **A1 定义一个可支持的组合。** 写明模块、命令、配置默认值、RESP 类型、错误前缀、客户端、Valkey 精确版本和拓扑。第一版建议只列 Valkey 9.1.5、已验收的 Linux 架构及同一构建的节点。仅验证主从的模块先不承诺集群。明确数据可否从源重建。
- **A2 版本可识别。** 从模块名、版本、预发布状态、Git SHA、架构可唯一定位产物。记录 RDB 类型和 encver、内部格式、AOF 命令、跨模块接口或网络协议版本。`MODULE LIST` 的整数版本不含 RC 后缀，要能用 `INFO` 和清单唯一识别构建。
- **A3 验最终包。** 在全新环境从待上传的 tar 包解压，校验 SHA256、文件清单、依赖和导出符号。只装被选模块，测试加载、写入、双 RESP、RDB 和支持的 AOF 路径、重启后读写、备份还原。每种声明支持的架构都必须通过。集成测试可继续覆盖所有模块。
- **A4 从第一份 RC 起保存样本。** 保留原始 RDB、AOF 基文件和增量文件、命令序列及预期输出、配置、构建摘要。新包读取冻结样本后还要写入、重写、重启和验证。拒绝不支持的版本时要有可识别的原因。只用新构建重新生成样本不能验证历史兼容。
- **A5 做一次完整演练。** 在所承诺的架构上用候选包各跑至少 1 小时代表性混合负载，检查每类读写确实执行、内存变化、重启恢复和告警。在当前发布范围内，崩溃、卡死、错误地返回成功、静默数据偏差、超出约定的丢失和未解决的高严重性缺陷均为阻断项。

### B 首个正式版 0.1.0 前

- **B1 补丁升级和回退都实际走过。** 用 RC 数据做一次模拟补丁升级。优先支持停写、备份、统一版本重启、校验、恢复写入。新版本开始接受写入后，回退需有已验证的增量补偿或重建方案，否则明确可丢失的时间窗口及禁止直接降级的条件。没有验证混部前不承诺滚动升级。
- **B2 在正式支持的拓扑上测试。** 选一种代表性架构，按真实规模运行 24 小时，其余支持的架构至少完成候选版验收。覆盖持续负载下备份、故障和恢复。对支持复制的模块测主从全量/增量与切主，对支持 Cluster 的模块测路由、迁槽成功和取消、切主后继续写。单独部署路径和承诺的组合路径都留报告。
- **B3 发布可量化的上限。** 事先约定目标数据规模、并发、业务与旁路请求 p99、最大阻塞、RSS 峰值、清理后内存趋势、恢复耗时和允许丢失的写入范围。在同一机器和数据集上复跑。允许误差的算法分别验收误差或召回，不用单一 QPS 指标代替。
- **B4 试点有人能独立运维。** 至少让一位非作者在可回放数据上，单凭随包文档完成安装、迁移、验证、故障恢复和反馈。写清支持渠道、问题分级、修复版本和支持时限。0.1.x 内保持命令兼容，让新补丁版能读取旧数据。变更默认行为或格式时给出迁移说明。

### C 到 1.0 再扩大承诺

至少经过一次真实补丁升级，并有不同使用方的持续运行记录。明确跨版本读取、弃用周期、维护期限和依赖版本政策。对队列与多站点等长周期状态，增加跨完整业务周期的演练，可用仓库的 72 小时模式配合故障注入。分布式 Search 与 CRDT 还要验证部分失败后的人工恢复。其他模块不必等待这些能力。

## 模块验收

下列证据对应 [2026-12-29 的评估快照](#基线实测)。各项只在相应支持范围内验收。例如单机候选版可先验证单机路径，Cluster 项留待扩展范围时验收。已有测试可以复用，未勾选表示仍缺候选构建的完整证据。

### Bitmap

**已有证据。** 单键、同槽多键和导出路径明确。评估前，`RB.OP AND` 更改了目标内存复用路径，[Tcl 回归](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-bitmap/tests/tcl/bitmap_test.tcl#L339)已经覆盖写入时的 TTL 和事件通知。

基线单独运行了 [Bitmap 压力测试](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/bitmap_heavy_soak_test.py)。768 MiB 上限、6 个工作线程、75 秒，执行 578,365 次操作。3,968 次集合对照零差异，发生 70 次淘汰，主库、副本、RDB、纯 AOF 恢复后摘要一致。混合负载采样 p99 为 3.33 ms，仅用于基线诊断。

- [ ] 同时冻结 `GmBitmap-` RDB 和 [GMBM 导出格式](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-bitmap/src/bitmap_codec.h#L12)，明确导入、分块回放的边界。
- [ ] 用真实客户端核对 2⁶³ 前后的整数与十进制字符串、最大 uint64、分页终止和目标键与源键重合。保留一份稀疏、稠密、连续范围混合的老包样本。
- [ ] 正式版前补仓库的 2 GiB / 30 分钟专项及长稳，验证内存峰值、并发普通请求的尾延迟和恢复时间。

### JSON

**已有证据。** [321 条固定输入](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/fixtures/json_commands.jsonl)在 RESP2 和 RESP3 分别检查返回、报错和最终文档。这批样本覆盖 ARRINDEX、DEL、GET、MSET、NUMINCRBY、SET 六类命令，其他命令还有独立的 Tcl 和 SDK 测试。[混合快照用例](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-json/tests/tcl/json_test.tcl#L1623)已覆盖原生和 COMPAT 模式之间切换。

**集群差异。** 两次失败时三个分片的主从摘要校验和索引数量校验均已通过。I4 对比的是[客户端读数和测试模型](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/soak_full/verify/checkpoint.py#L538)。[集群写入负载](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/soak_full/workload/json_wl.py#L96)在多步更新时使用非事务流水线，操作完成后才更新模型。需记录故障窗口内各条命令的回复、服务端实际写入顺序、槽归属及复制确认点，区分部分执行、重试、测试模型偏差和数据回退。现有证据不足以认定已确认写入丢失，也不能靠重跑通过消除此项。

- [ ] 提供逐命令差异表，单独列出 JSONPath 正则子集、路径求值预算、回复上限、深度、数字精度和错误后的原子性。`GmJsonDo-`、`ReJSON-RL` 都须有实物样本。
- [ ] 演练混合快照逻辑导出、保留绝对过期时间、重新导入和逐文档核对。切换配置不会转换已有键。
- [ ] 单机转正式前排除上述问题对单机路径的影响。开放 Cluster 前定位差异并保存回归用例。
- [ ] 首发只保证列出的接口和本模块恢复路径，外部产品的二进制互迁要按目标版本专项验证。`ON JSON` 联动单独列出匹配的 Search 版本。[使用边界](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-json/README.md#L9)

### Bloom

**已有证据。** [命令对照](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/bloom_compat_test.py)和 [RDB 互迁](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/bloom_migrate_test.py)使用 BF，CI 参考版本为 RedisBloom 2.6.25。五类结构在同一动态库注册，不能只靠包名隐藏其他命令。CF、CMS、Top-K、T-Digest 各有内部回归，基线冷启动也读回了五类结构的代表值。

**集群差异。** 在仅给 JSON 测试增加回复记录的三次附加运行中，两次通过，一次在分片恢复后触发 I8。对仍存在的 `bf:evc:39`，`item@39:v99` 未命中。操作日志在中断开始后记录了这次 BF.ADD，但[原负载](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/soak_full/workload/bloom_wl.py#L97)没有保存返回值。另一次在增加 JSON 和 BF 回复记录后只安排重复分片暂停，未安排迁槽和淘汰阶段。执行到第三轮暂停后，CMS 校验发现 `cms:gold:0` 计数 262，模型预期至少 265。该轮没有重现同一 BF 差异，脚本也没记录 CMS.INCRBY 的实际返回。两项均是待查信号，不能直接判定算法缺陷。应核对命令回复、故障窗口、同一代键、槽所有者和复制位置。

- [ ] 发布页按五类分别写明命令、估算误差与持久化范围。BF 只对注明的 RDB 迁移组合承诺互通，排除跨实现 SCANDUMP、LOADCHUNK 和纯命令 AOF。
- [ ] 扩容、复制、迁移和重启后，对确定已插入的 BF 样本要求零漏判，并按样本规模给出误判率的统计区间。取得单机写入及恢复的独立证据。
- [ ] 集群上线前另须定位上述异常并留下能捕获同类错误的回归用例。
- [ ] 另四类明确标为预览，仍须通过同版备份恢复。列明 CF 累计插入语义、CMS 负增量和权重差异，以及 Top-K 与 T-Digest 的误差验收方法。同步清理设计文档中的历史 Redis 7 CI 描述。[五类结构的边界](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-bloom/README.md#L5) · [历史口径](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-bloom/DESIGN.md#L48)

### TimeSeries

**已有证据。** 有压缩和非压缩、开放桶、标签索引、全量复制、迁槽的测试。大对象测试含 100,001 个标签和 10,001 条规则。基线写 v2，文档声明可读 v1。[迁移约束](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-timeseries/README.md#L37)

- [ ] 以独立重算器对比乱序、重复更新、删除、保留窗口变化、TWA 邻桶与 LATEST 的组合。时间戳和成员精确匹配，浮点误差预先约定。保留期已经淘汰的源样本不能参与重算。
- [ ] 用旧包生成的 v1 样本验证文档声明的读取兼容性。
- [ ] Cluster 单独验收源和所有目的同槽迁移、拆分期间暂停写入、恢复写入后再次结桶，以及 [标签索引的节点范围](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/timeseries_cluster_test.py#L218)。

### Graph

**已有证据。** 超过 256 MiB 的图、稀疏边 ID、版本替代和路径均有验证。评估时的文档存在影响容量规划的矛盾。[README](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-graph/README.md#L76) 仍写 defrag 不移动图对象，[实现](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-graph/src/graph_type.cc#L122)和[单测](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-graph/tests/graph_rdb_test.cc#L75)已经支持搬移。

- [ ] 校正 defrag 说明，写清 `AT CURRENT` 表示无结束时间，按当前时间查询要传时间戳。重载和 ID 复用后，截断结果和等长路径选择允许变化。校验完整邻居集合、边身份、有效区间、最短距离与 PPR 误差。
- [ ] 用热点节点、大扇出、写入使缓存失效的场景，测旁路普通请求 p99、最大阻塞和 RSS。`MAX_NODES` 和 `MAX_EDGES` 可覆盖默认值，需给出可执行的规模限制或工作负载隔离方案。

### RateLimit

**已有证据。** 复合扣减、续期、结算、复制和大规模 AOF 回放均有测试。在 16,384 个租约的探测中，一次规则改型用时 13.155 ms，一次默认规则替换用时 10.102 ms。这是命令计时样本，不能当作 p99 或稳定上界。[探测方法](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/persistence_limits_test.py#L121)

- [ ] 用独立账本核对拒绝不扣费、预留、退款、债务和到期。
- [ ] 模拟服务端已执行但客户端超时、主从切换、迟到结算和重复结算。按请求生成唯一租约 ID。结算后仅凭 `not_found` 无法判断扣费结果，重试前要对账。
- [ ] 公布允许的超发窗口、无法联系服务时放行或拒绝的策略和单键活跃租约建议上限。强结算场景需要持久业务账本。[重试约定](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-ratelimit/README.md#L73)

### Queue

**已有证据。** 有 DAG、租约、阻塞消费、死信、复制和迁槽回归。评估时 [ACK 与 NACK 可省略 LEASE](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-queue/README.md#L48)，[引擎按参数决定是否校验租约 ID](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-queue/src/q_engine.cc#L969)。这会影响旧消费者晚到时的处理。高扇出 DAG 的一次原子级联还可能超过单轮预算。

- [ ] 确定正式消费接口的租约校验策略，优先考虑强制校验或默认严格模式。
- [ ] 定义消费者幂等键、重投、ACK 丢响应、保留期和可容忍的数据丢失窗口。
- [ ] 演练领到后崩溃、外部副作用已完成但 ACK 未知、旧租约迟到、新消费者接手、主库切换、死信重放。逐个核对任务终态及下游解锁。测量并限制单次高扇出级联的阻塞时间。只对有明确持久化和故障模型的场景承诺交付语义。

### Search

**已有证据。** [跨提交冷启动](#基线实测)发现 AUX v7 与 v8 无法互读。优先在独立实例验证重建和切回，保留旧实例直到完成数据核对。

- [ ] **单机 ON HASH。** 先支持可从业务源重建的自动索引。保留定义、别名、词典、同义词和配置。演练全新实例重建，待索引完成后核对数量、ID、精确过滤、稳定排序和聚合，再切流。手工文档、payload 和 SKIPINITIALSCAN 成员必须另存或排除在可重建范围外。
- [ ] **JSON 与向量。** 固定 JSON 模块与共享接口的版本组合。对相同输入强制切换同步、异步和分片路径，精确语义逐项比对，近似向量按真实语料与精确检索对照，分别约定召回、尾延迟和内存预算。训练中与训练完成的 PQ 各保留一份快照。
- [ ] **Cluster。** 单独验证 RPC 版本、部分节点不可用、DDL 提交确认丢失、迁槽、游标和故障切换。评估时 DDL 没有持久化事务日志，结构同步也不能补做 DD 删除。要能通过运维步骤辨别已提交范围并恢复一致。[设计约束](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-search/DESIGN.md#L148) · [恢复范围](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-search/README.md#L203)

### CRDT

**已有证据。** 有半格属性、三站点收敛、复制和迁槽测试。基线冷启动样本验证了五类本地读回，未覆盖长分区下代际折叠。基线的 [CRDT 运维约束](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-crdt/README.md#L125)涉及已知站点、ADVANCE 的持久性和删除键代际下界，永久退役仍有后续工作。

- [ ] 指定站点成员及唯一 ID。演练长分区期间双写、折叠前后崩溃、删除后重建、旧站点回归、永久退役、检查点丢失和重复投递。要求观察到所有站点的值和因果状态按预期收敛，删除项不复活、计数无重复、积压可排空。
- [ ] 在部署检查中核对 AOF 前导和强制折叠限制。

### CRDT Syncer

**已有证据。** Rust CI 包含直连、HTTP、消息队列及运维测试。现有九模块归档不含同步器。

- [ ] 独立说明版本、构建特性、配置和检查点格式。
- [ ] 在直连组合上演练检查点丢失、重复投递和积压排空，核对两端状态。HTTP、NATS 和 Kafka 分别做故障演练，给出超大单条记录和死信处理办法。[同步器说明](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/tools/crdt-syncer/README.md#L77) · [Rust 包元数据](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/tools/crdt-syncer/Cargo.toml#L1)。
- [ ] 根目录和子项目的许可标识不同，打包前分别核对随附材料。

## 基线实测

2026-12-29 评估快照为 [8e5f938](https://github.com/lostpigxx/gemini-module/commit/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f)。以下结果保留为历史对照。后续提交及复测见[进展记录](#进展记录)。

### 两次构建的模块版本号相同，Search 快照无法互读

选取[基准报告](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/doc/benchmarks/head_to_head_report.md)使用的 [148d352](https://github.com/lostpigxx/gemini-module/commit/148d352b65f3938b5ffa37a970c69ef0e3f9f174) 和评估快照，两者相隔 172 个 Git 提交。两边都使用 Valkey 9.1.5，CMake 版本同为 1.5.2。在 Linux ARM64 容器中逐个加载模块，写数据后关闭进程，换对应构建重新启动。AOF 路径先完成重写、核对活动基文件，再追加能改变查询结果的写入。

| 写入 → 恢复 | RDB | 带 RDB 前导的 AOF | 纯命令 AOF | 合计 |
|---|---:|---:|---:|---:|
| 148d352 → 148d352 | 9/9 | 9/9 | 8/8 | 26/26 |
| 8e5f938 → 8e5f938 | 9/9 | 9/9 | 8/8 | 26/26 |
| 148d352 → 8e5f938 | 8/9 | 8/9 | 8/8 | 24/26 |
| 8e5f938 → 148d352 | 8/9 | 8/9 | 8/8 | 24/26 |

四次失败都发生在载入 `GmSearch-` 的 AUX 元数据时，服务进程无法完成启动。样本为普通 `ON HASH` 索引，只有 TEXT、NUMERIC 和两条文档。即使业务不使用向量量化也会遇到这条界限。[格式常量](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-search/src/search_rdb.h#L19)在 [PQ 改动](https://github.com/lostpigxx/gemini-module/commit/fcbb1c3)中从 AUX v7 升至 v8，外层 encver 保持 15。[加载器](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-search/src/search_rdb.cc#L346)严格匹配版本。[Search 会要求打开 RDB 前导](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-search/src/search_commands.cc#L77)，故纯命令 AOF 每组按八个模块计。

这符合仓库目前允许破坏性变更的约定。**影响是实例级的**，只要快照中包含不兼容的 Search 元数据，整个实例的恢复就可能受阻。建议把不稳定模块与已承诺恢复的业务分实例运行。首发可以直接选当前格式为起点，提供旧环境保留、源数据逻辑迁移、索引重建、比对和切回流程。无需为所有旧提交补兼容层。

其余八个模块每个方向各三种方式都通过。每个模块在每种路径只验证一组代表性样本，不能据此推断任意历史数据可互读、跨架构迁移可靠或新旧版本能在集群中混跑。

### 其他证据

- [该提交的 GitHub CI](https://github.com/lostpigxx/gemini-module/actions/runs/52428379369) 七项全部成功，包含两种架构、静态检查、模糊测试、Rust 同步器和运行时测试。TSan 的覆盖范围只到两个 Search 测试目标。
- 在 Linux ARM64、GCC 14.2、Valkey 9.1.5 的隔离容器中重新构建 Release。九个动态库通过符号检查，在未加开发依赖的 `valkey/valkey:9.1.5` 镜像中分别成功加载。共享测试 27 例通过，[集成与短测](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/run_tests.sh#L248) 55 个任务通过，含 14 个约 30 秒的压力任务、双 RESP、复制、九模块原子迁槽和六节点故障切换。
- [大对象测试](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/persistence_limits_test.py#L74)覆盖 DUMP/RESTORE、RDB、全量复制、纯命令 AOF 重写和重启。五组全部通过，覆盖 10,000,001 个 Bitmap 分片和同等元素数的 JSON 数组，以及时序、图和限流的大对象。
- 在常规 CI 之外，用种子 20261229 跑了七个[全栈 smoke 场景](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/README.md)。默认、崩溃恢复、事务脚本、向量量化、极端 HNSW 与 RDB 重启六个场景首轮通过。集群故障切换场景在临时分片中断恢复后的 I4 检查失败，`json:vol:77` 的 `_v` 实读 11，测试模型为 12。用同一构建、同一种子复跑三次，两次通过，另一次在最终全量检查发现 `jidx:evc:109` 实读 4、预期 5。合计四次有两次出现同类差异。原始测试结论单独计数，不与添加诊断日志的运行合并。
- 评估时最近一次可查的[双架构一小时长测](https://github.com/lostpigxx/gemini-module/actions/runs/51280814809)在 2026-12-23 通过，对应 [c30b63b 的 Valkey 9.1.1 环境](https://github.com/lostpigxx/gemini-module/blob/c30b63b/.github/workflows/soak.yml)。基线的 [Soak 工作流](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/.github/workflows/soak.yml)仅手动运行。应为最终候选包补齐当前基线的持续负载证据。
- 基线没有验证真实客户数据、滚动升级、跨架构互读、正式下载包或 24/72 小时耐久性。x86_64 和 Rust 的结论取自上述 CI。本地压力测试使用普通 Release 构建。

## 复核方法

在隔离的 Linux 测试环境按 [CI 指南](../ci/README.md)准备 Valkey 9.1.5、Release 构建、Tcl、redis-py 和 RedisBloom 2.6.25。以下从评估快照根目录执行。集群测试会暂停和终止自建的测试进程。大对象测试需预留数 GiB 内存与磁盘。

```bash
CI_MODE=integration-and-soak SKIP_BUILD=1 REQUIRE_REDISBLOOM=1 \
  SOAK_DURATION_SEC=30 SEARCH_SOAK_DURATION_SEC=30 MAX_PARALLEL_JOBS=4 bash ci/run_tests.sh
python3 ci/persistence_limits_test.py json timeseries graph ratelimit bitmap
SOAK_DURATION_SEC=75 TARGET_MEM_MB=768 BG_INTERVAL_SEC=25 REPORT_INTERVAL_SEC=15 \
  python3 ci/bitmap_heavy_soak_test.py ./build/gemini_bitmap.so
bash ci/run_full_soak.sh smoke --profile cluster-failover --seed 20261229 --keep-on-fail
```

**集群差异。** 同一种子无法固定线程调度、重连和淘汰时机。保留检查点、操作日志与服务端日志。对照 [分片暂停](../ci/soak_full/chaos/engine.py)、[JSON 写入](../ci/soak_full/workload/json_wl.py)、[Bloom 写入](../ci/soak_full/workload/bloom_wl.py)和[校验逻辑](../ci/soak_full/verify/checkpoint.py)，记录每条命令的实际回复、键的代次、槽归属和复制位置。附加诊断可加 `--phases P_cluster_outage,P_cluster_outage,P_cluster_outage,P_cluster_outage,P_cluster_outage`，单独统计结果。

**Search 冷启动。** 只加载 Search，分别使用 148d352 和 8e5f938 写入，在相同 Valkey 版本下用原构建和另一构建各恢复一份独立副本。基线使用临时脚本，下面给出最小数据和检查步骤。

1. 执行 `FT.CREATE idx ON HASH PREFIX 1 doc: SCHEMA body TEXT price NUMERIC` 和 `HSET doc:1 body alpha price 12`。
2. AOF 场景启用 RDB 前导，执行 `BGREWRITEAOF` 并等到本次重写成功，确认 manifest 中的活动基文件为非空的 `.base.rdb`。独立 RDB 场景关闭 AOF。
3. 执行 `HSET doc:2 body alpha price 20`。独立 RDB 场景再执行 `SAVE`。在关停前和恢复后用 RESP2 执行 `FT.SEARCH idx alpha NOCONTENT SORTBY price ASC`，期望依次得到数量 2、`doc:1`、`doc:2`。
4. 同构建应正常启动。跨提交若在启动时拒绝 `GmSearch-`，保留日志并核对 AUX 版本。另用新实例验证逻辑迁移、索引重建和切回，单独记录结果。

## 进展记录

按发生顺序追加。只记录改变判断的结果、失败、范围变化和待办，详细日志优先链接到对应的提交、CI 或 PR。

| 日期 | 对象与范围 | 构建、环境与证据 | 结论与未验证项 | 下一步 |
|---|---|---|---|---|
| 2026-12-29 | 全部模块，首次评估 | [8e5f938 基线实测](#基线实测)，Linux ARM64，Valkey 9.1.5，另有[双架构 CI](https://github.com/lostpigxx/gemini-module/actions/runs/52428379369) | 已有源码构建测试，未验最终包、滚动升级和 24/72 小时长稳 | 先演练 Bitmap 独立包 |
| 2026-12-29 | Search，冷启动 | 148d352 ↔ 8e5f938，Linux ARM64，[复核方法](#复核方法) | 四次跨构建失败，当前格式策略允许该变化，尚无实际切回证据 | 演练 ON HASH 重建与切回 |
| 2026-12-29 | JSON、Bloom，Cluster | 8e5f938，Linux ARM64，种子 20261229，见 [JSON](#json) 和 [Bloom](#bloom) | 原始测试与附加诊断均出现差异，尚不能判定已确认写入丢失 | 补齐逐命令回复和复制证据 |
| 2026-12-29 | CRDT，评估后变更 | [68867b5 与评估快照的差异](https://github.com/lostpigxx/gemini-module/compare/8e5f938...68867b5) | 重构了 `Merge`、`ExtractDelta`、`CmdCompact` 并补充边界单测。仅核对变更，未在新提交重跑上述评估 | 在实际候选构建上复测收敛与恢复 |
