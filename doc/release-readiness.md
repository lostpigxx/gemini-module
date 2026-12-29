# gemini-module 发布准备跟踪表

**已确定的目标**　当前产品线中，Bitmap、Bloom、JSON 各自的首个公开版本为 **1.0.0**。三个模块分别维护版本、验收和发布，均须覆盖单机、主从和 Cluster。Bloom 的 BF、CF、CMS、Top-K、T-Digest 五类结构全部纳入生产承诺。**不发布 RC 或其他预发布版本。**

**当前产品线还没有正式包。** 目标版本不代表已达标。所有模块目前仍为 unstable。其余六个模块和 CRDT Syncer 继续保持 unstable，保留常规 CI，不进入这三个正式包。本轮仅做准备与验证，创建正式标签、上传和发布均须另行授权。

[任务分派](#任务分派) · [共用工程](#共用工程) · [Bitmap](#bitmap) · [Bloom](#bloom) · [JSON](#json) · [生产验收](#生产验收) · [其他模块](#其他模块) · [基线实测](#基线实测) · [复核方法](#复核方法) · [进展记录](#进展记录)

## 总览

| 模块 | 独立版本目标 | 当前证据与阻塞项 | 先派发 |
|---|---|---|---|
| [Bitmap](#bitmap) | `bitmap/v1.0.0` | 短时压力测试与主库、副本、RDB、AOF 摘要对照通过。缺独立包、冻结样本和三拓扑长测 | M1 验证 ID、游标、目标键覆盖 |
| [Bloom](#bloom) | `bloom/v1.0.0` | Cluster 诊断出现 BF 未命中、CMS 低于模型预期，原因未明。五类均缺成品验收 | C1 取证，B1–B5 分结构验证 |
| [JSON](#json) | `json/v1.0.0` | 双 RESP 固定用例通过。Cluster 原始测试 4 次中 2 次版本不符 | C1 取证，J1 验证命令与失败语义 |

标签拼写为实施建议。三个版本号互不绑定，例如后续只修 JSON 可仅递增 JSON 的补丁版本。一个模块达到全部要求后可独立提请发布，未达标的模块继续开发。共用缺陷按实际影响范围阻塞，未排除共因前不能放行受影响项。

### 逐模块验收进度

每格只记录对应模块的结果。`待验` 表示缺少正式验收证据，`阻塞` 表示已知问题尚未闭环，`通过` 必须能追溯到下方记录。历史源码测试不直接填为通过。

| 模块 | 版本与独立包 | 专项 | 单机 | 主从 | Cluster | 升级与回退 | 运维与结论 |
|---|---|---|---|---|---|---|---|
| Bitmap | 待验 | M1–M3 待验 | 待验 | 待验 | 待验 | 待验 | 未放行 |
| Bloom | 待验 | B1–B5 待验 | 待验 | 待验 | C2 阻塞 | 待验 | 未放行 |
| JSON | 待验 | J1–J3 待验 | 待验 | 待验 | C2 阻塞 | 待验 | 未放行 |

## 任务分派

本页是唯一进度记录。下文的编号是可单独分派的任务。先交付可复用测试，再用最终归档执行验收。下文的标签方案、环境基线、负载阈值和时长是执行建议，须在正式测量前确定并记录，不能看到结果后再降低标准。

| 批次 | 可分派的工作 | 开始条件 | 交付到下一批的内容 |
|---|---|---|---|
| 1 | 版本 V1、故障定位 C1、负载与容量 Q1、模块 M1 / B1–B5 / J1 | 现在即可并行 | 版本清单、故障日志、固定负载、独立判定用例 |
| 2 | 打包 V2、成品测试入口 T1、故障回归 C2、专项 M2–M3 / J2–J3 | 分别按下文依赖推进 | 可用的单模块归档、可重复测试、历史差异归因和修复 |
| 3 | 对每个模块分别派发 E1–E4 | 对应模块的实现、回归和验证工具已合入，Q1 参数已确定 | 最终包的三拓扑结果、恢复样本、负载报告和运维演练 |
| 4 | 每个模块各一份 D1 验收结论 | 该模块证据齐全，受影响的阻塞项已关闭 | 建议放行或列明缺口，停在发布授权前 |

**若先分派四项任务**，建议从 V1、C1、Q1 和 M1 开始。前两项决定后续包和故障证据是否可信，M1 可为第一份单模块归档准备对照数据。后续按依赖接手 Bloom、JSON 和验收工作。可并行的任务无需等待整个批次结束。

### 可直接交给 agent 的指令

> 阅读 `AGENTS.md` 和 `doc/release-readiness.md`，本次只负责「填入任务编号和模块或结构」。从最新主线建立独立工作树，检查依赖和已有证据。先说明要保持的行为和受影响路径，再实现最小可验证改动。修复缺陷前先在旧实现上复现并保留失败证据，高风险规则在临时副本做反例验证。按仓库要求在 Linux 验证。交付时列明改动、测试、失败和未验证项，在同一 PR 更新本表对应状态及文末记录。不要创建发布标签、发布 RC 或正式包，不要扩大稳定范围。

- 每个任务由一名负责人维护。开始时在进展记录中写明任务编号、范围和分支或 PR。跨多个独立行为时拆成小 PR，沿用任务编号并标明子项。V1/V2 管理构建与发布工作流，C1/C2 管理故障模型，T1 管理共用运行器，模块任务只提交本模块规则和测试数据。
- 若依赖未完成，先提交独立测试或复现，不提前标为通过。模块或架构结果只更新对应格。换包后按摘要重验，保留原始失败和并行任务的记录。合并前对照最新主线，不能用整份旧表覆盖并发更新。
- 统一使用文末[进展记录](#进展记录)。详细结果可链接到提交、PR、CI 或留存的原始报告。长期兼容样本不能只放在会过期的 CI 附件里。无关任务无需改表。

## 共用工程

### V1 独立版本与运行时身份

**V1 源码验证完成，待 V2 接入。** [版本清单](../ci/module-versions.csv) 是九库产品版本、稳定状态、库名和验收资格的唯一来源。[CMake](../cmake/GeminiVersions.cmake) 按目标生成私有[版本头](../include/gemini_version.h.in)。Bitmap、Bloom、JSON 分别以 `1.0.0` 参加验收，另外六库保留 `1.5.2`。九库均为 `unstable`、`development`，包括 CMake 的 `Release` 构建。Syncer 保留 Cargo 版本，数据编码仍由模块维护。三个目标模块在 `MODULE LIST` 中从旧值 `10502` 变为 `10000`，不得凭数字大小判断升级兼容性或稳定性。

**2026-12-29，`codex/v1-module-versions`。** 从 `72c508c` 开始。旧镜像在 Bitmap 注册整数处失败（得到 `10502`）。本地临时验证提交 `b1298de71ca41696fbe37bfe1f27545720ab4cc3` 在 Linux ARM64、Valkey 9.1.5、GCC 14.2、CMake 3.31.6 下用 [Dockerfile](../Dockerfile.valkey9) 禁网无缓存构建。九库 `sha256sum build/gemini_*.so | sha256sum` 为 `f167b762e238c7e6d7fa7f8cf197b14484d7a703279223ee3e2c6176aa6b432b`。这些摘要只标识本地验证构建。

- [九库回归](../ci/module_versions_test.py) 核对了 `MODULE LIST`、模块 `INFO`、加载日志、构建清单和动态库 SHA256。导出符号、smoke（含 RESP2/3 SDK 和 Tcl 重启）及临时 JSON 兼容模式验证通过。临时篡改 JSON 的清单摘要后测试失败。
- [干净和增量构建](../ci/README.md#module-build-identity) 在同一目录只改 JSON，依次验证 `1.99.99`、`2.0.0`、`214748.36.47`。其余八库的版本、状态、修改时间和摘要不变，九库的编码版本不变。14 个无效输入均被拒绝，含分量溢出、整数冲突和预发布后缀。
- 2026-12-29，[#215 复审回归](https://github.com/lostpigxx/gemini-module/pull/215#issuecomment-8180930613)。在上述 Linux ARM64 环境用 Git 2.47.3、Ninja 1.12.1 运行 `--git-head`，`7aa81c8` 在普通仓库第二次提交后仍报告上次 SHA。修复后，临时仓库从 `f1faafd` 经 `d6cb62c` 到 `dcacaa0` 的两次增量构建中，九库版本头、构建清单、`INFO` 和日志均与各次 HEAD 一致。另核对了从构建目录配置和独立工作树的 HEAD 依赖。
- V2 读取与库同目录的 `gemini_<模块>.so.json`，复核动态库 SHA256、完整提交 SHA 和模块身份，再补归档所需的平台、工具和格式证据。`acceptance_eligible` 仅允许参加验收，不能授权发布。`unknown` SHA 仅适用开发诊断。未验 x86_64 或最终归档，发布工作流未改。

### V2 单模块归档和发布保护

**依赖 V1。** [现有工作流](../.github/workflows/release.yml)接受全局 `v*`，剥离版本后缀，重新构建后固定打包九个库。演练只列目录和校验和。先使演练安全，再实现按模块选择与验证。同步更新[工作流说明](github_actions.md)。

- 分开内部构建和正式发布。内部演练按模块及提交生成本地验收包，无发布写权限。正式发布仅接受明确选中的模块和完整正式版本，拒绝全局标签、任何预发布后缀、未获准模块、清单不符、未知 SHA、缺失报告和重复覆盖。所有正反例用本地输入或只读演练验证，禁止推送测试标签。
- 在 Linux x86_64、ARM64 分别构建。每个归档只含一个目标动态库及其说明、支持矩阵、依赖、许可、升级回退和已知限制。清单记录模块、版本、目标平台、提交、格式、构建工具和 SHA256。保留全仓 CI。
- **验收**　分别演练三个模块共六个归档。错模块、篡改、缺件、意外夹带不稳定库、标签与构建不符都必须被拦截。将验证结果绑定到归档摘要。将来获准发布时只转交已验证的相同字节，不能在上传前重编或重新封包。

### T1 独立成品测试入口

**可先设计接口，接入 V2 后验收。** [全栈脚本](../ci/run_full_soak.sh)会补编缺失的九库，[常规 CI](../ci/run_tests.sh)也包含跨模块场景。保留这些回归，新增隔离入口或为已有测试增加显式模块选择。

- 只读接收归档、摘要、架构和拓扑。在干净的 Valkey 环境解压，核对依赖、导出符号和已加载的外部模块，仅运行所选库。缺库、找错构建目录、加载多余模块、连接其他实例、测试为空或任何必测结构没有实际读写都应失败。
- 复用 [SDK](../ci/sdk_compat_test.py)、[大对象](../ci/persistence_limits_test.py)、[迁槽](../ci/all_modules_atomic_slot_migration_test.py)、[故障测试](../ci/linux_combined_chaos_test.py)中的适用行为，保留原有多模块覆盖。单模块运行不得要求 Search 或回退到本地源码构建。
- **验收**　输出模块、包摘要、原生架构、Valkey 版本、拓扑、协议、每类操作计数、种子和失败日志。做一次缺库及一次跳过必测结构的反例，确认两次都失败。可另做三库共载测试，只有实际验证过的版本组合才写入共载支持范围。

### C1 分片故障期间的写入取证

**最高优先级，可立即开始。** 复核 [JSON](#json) 的 I4、[Bloom](#bloom) 的 I8 和 CMS 三条独立信号。先按[复核方法](#复核方法)保留种子 `20261229` 的原始场景，另做仅重复分片暂停的对照。九库环境用于重现，单库环境用于隔离。

- 在 [JSON 负载](../ci/soak_full/workload/json_wl.py)、[Bloom 负载](../ci/soak_full/workload/bloom_wl.py)、[故障注入](../ci/soak_full/chaos/engine.py)及[检查点](../ci/soak_full/verify/checkpoint.py)关联同一操作。记录请求序号、每条命令的回复或异常、重试、槽和主节点、复制位置、键代次、过期与淘汰、模型更新及恢复后直连读数。固定并记录 redis-py 版本。
- 分别判定成功、明确失败和结果未知。Cluster 中 JSON 多步流水线允许部分执行，核对每条回复以及 Lua、MERGE 分支。BF.ADD 的 0 与 1 含义不同。CMS 只按适用的非负输入判断下界。请求超时不得假定成功或未写，不能对非幂等写盲目重试。
- **交付**　对每个信号给出从最后一次已知状态到读回的时间线和最小复现。逐一排查测试模型、客户端重连、部分执行、键重建、复制窗口与模块逻辑。证据不足时保留阻塞，不能直接认定丢写或忽略异常。

### C2 按根因修复并证明能捕获回归

**逐项依赖 C1，单库复验可接入 T1。** JSON、BF、CMS 分开提交结论。若共用问题也会影响 Bitmap，立即标记其受影响格。

- 在旧实现上固定失败，再修复相应模块、客户端适配或测试模型。临时注入少应用一次写入、遗漏流水线子命令或错误确认，证明修复后的断言仍能抓住真实偏差。不得删除检查、放宽精确条件或全局跳过故障窗口。
- **验收**　固定回归、原故障场景和仅分片暂停的对照均通过。建议原种子重复 10 轮，再跑 10 个记录在案的新种子，每轮确认实际进入故障并恢复。补对应模块单库对照。重跑次数不能代替归因。三条信号分别关闭，未解释项继续阻塞对应模块。

### Q1 先确定负载和可接受的损失窗口

**可立即开始，每模块各一组参数。** 从[基准报告](benchmarks/head_to_head_report.md)和实际试点选定固定环境。记录机器与内存上限、客户端与并发、数据分布、键数、热点、大键、读写比、每秒请求量和持续时间。为各类操作及旁路普通请求预先填定 p99、最大阻塞、RSS 峰值、清理后内存趋势、错误率、恢复时间上限和容许丢失范围。

**验收**　交付可复用的数据生成参数、对照构建、采样方法和数值预算。分别定义正常运行、进程崩溃、异步复制切主、分片短暂不可用时的确认边界、最多可丢失的数据范围（RPO）和最长恢复时间（RTO）。区分客户端收到成功、已复制和已落盘三个时点，单列未收到回复的写入。精确语义不允许未解释差异。未设定上限的性能或恢复指标标为待验，历史单次计时不能作为服务承诺。

## 模块专项

每项从相应目录的 README、DESIGN、GTest、Tcl 及现有 CI 入口开始，先复用现有输入和预期。专项中的编码版本来自[规划基线](https://github.com/lostpigxx/gemini-module/commit/957e531a40bc1528b0b55a365db24cd83db013e0)，V1 和 E2 须从最终构建再核对。已有测试结果来自[历史评估](#基线实测)，与新成品验收分别记录。

### Bitmap

[命令约定](../modules/gemini-bitmap/README.md) · [设计](../modules/gemini-bitmap/DESIGN.md) · [测试](../modules/gemini-bitmap/tests/) · [集群](../ci/bitmap_cluster_test.py)

**已有证据。** 单键、同槽多键和导出路径明确。评估前，`RB.OP AND` 更改了目标内存复用路径，[Tcl 回归](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-bitmap/tests/tcl/bitmap_test.tcl#L339)已经覆盖写入时的 TTL 和事件通知。

基线单独运行了 [Bitmap 压力测试](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/bitmap_heavy_soak_test.py)。768 MiB 上限、6 个工作线程、75 秒，执行 578,365 次操作。3,968 次集合对照零差异，发生 70 次淘汰，主库、副本、RDB、纯 AOF 恢复后摘要一致。混合负载采样 p99 为 3.33 ms，仅用于基线诊断。

| 编号 | 执行范围 | 交付与通过条件 |
|---|---|---|
| M1 | 命令、游标和覆盖写 | 用独立集合验证增删、范围、排名、集合代数和正反分页。覆盖 0、2³² 和 2⁶³ 两侧及 2⁶⁴−1，核对 RESP 整数与十进制字符串的分界。验证游标归零、无重漏，`RB.OP` 源目标重合、重复源、异型目标、空结果、TTL 和事件通知符合约定。保留 [AND 别名修复](https://github.com/lostpigxx/gemini-module/commit/022280d)的回归。 |
| M2 | 编码、导入与分块回放 | 对 `GmBitmap-` v1、GMBM v1/v2 和 `RB.LOADCHUNK` 分开制作样本。区分完整导出与分块协议的适用版本。覆盖稀疏、稠密、连续区间、容器转换、截断、错序和导入中断。重放后内容一致，错误时原键与暂存符合约定。`RB.OPTIMIZE` 只改变本地表示，按逻辑结果比较。 |
| M3 | M1、M2 后做大键与内存专项 | 复用 [heavy soak](../ci/bitmap_heavy_soak_test.py) 做 2 GiB、30 分钟专项及 [持久化大对象](../ci/persistence_limits_test.py)测试。核对主库、副本、RDB、纯命令 AOF 恢复结果，补前导 AOF、主从切换和迁槽后的集合对照。报告内存峰值、旁路延迟和恢复耗时，满足 Q1。 |

### Bloom

[五类结构的命令与限制](../modules/gemini-bloom/README.md) · [设计](../modules/gemini-bloom/DESIGN.md) · [测试](../modules/gemini-bloom/tests/) · [压力测试](../ci/bloom_soak_test.py) · [集群](../ci/cluster_test.py)

**已有证据。** [命令对照](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/bloom_compat_test.py)和 [RDB 互迁](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/bloom_migrate_test.py)使用 BF，CI 参考版本为 RedisBloom 2.6.25。五类结构在同一动态库注册，不能只靠包名隐藏其他命令。CF、CMS、Top-K、T-Digest 各有内部回归，基线冷启动也读回了五类结构的代表值。

**集群差异。** 在仅给 JSON 测试增加回复记录的三次附加运行中，两次通过，一次在分片恢复后触发 I8。对仍存在的 `bf:evc:39`，`item@39:v99` 未命中。操作日志在中断开始后记录了这次 BF.ADD，但[原负载](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/soak_full/workload/bloom_wl.py#L97)没有保存返回值。另一次在增加 JSON 和 BF 回复记录后只安排重复分片暂停，未安排迁槽和淘汰阶段。执行到第三轮暂停后，CMS 校验发现 `cms:gold:0` 计数 262，模型预期至少 265。该轮没有重现同一 BF 差异，脚本也没记录 CMS.INCRBY 的实际返回。两项均是待查信号，不能直接判定算法缺陷。应核对命令回复、故障窗口、同一代键、槽所有者和复制位置。

**五项可分别交付，必须全部通过。** 各专项先验证空结构、扩容或容量上限、错误写、默认配置变化和重放后续写，随后在 E1–E4 对五类逐项复验。共用一个 `gemini_bloom.so`。1.0 的生产目标覆盖五类结构，跨实现的格式承诺仅限经过验证的 BF 组合。修正 [历史 CI 描述](../modules/gemini-bloom/DESIGN.md)与当前基线的差异。

| 编号 | 对象与基线编码 | 独立验证方法与通过条件 |
|---|---|---|
| B1 | BF · `MBbloom--` v4 | 用精确集合记录同代确认插入项，扩容、复制、迁槽和恢复后零漏判。分层与固定容量分别测试，独立负样本估算误判率并报告 95% 置信区间。复用[命令对照](../ci/bloom_compat_test.py)和[双向迁移](../ci/bloom_migrate_test.py)验证 RedisBloom 2.6.25。排除跨实现 SCANDUMP、LOADCHUNK、纯命令 AOF。 |
| B2 | CF · `MBcuckoo-` v1 | 独立多重集对照已成功插入的重复项与合法删除。验证指纹碰撞、桶满、扩层、计数误差、累计插入数不随删除递减。覆盖分层导入中断后 COPY、RDB、AOF 续传，头部与最终层冲突时清理未完成目标。 |
| B3 | CMS · `MBcms----` v1 | 非负、无溢出的整数流逐项对照精确计数，无低估，测高估分布。负增量另测下溢和共享计数器，不能沿用非负下界。核对带权合并的求和取整、排列顺序、别名、总量溢出拒绝和多键路由。 |
| B4 | Top-K · `MBtopk---` v2 | 固定种子与频数分布，用精确频表测召回与估计偏差，预先规定并列项处理。覆盖热点更替、淘汰、衰减和大项。比较复制与重启后继续输入相同序列的状态和输出，不能用近似误差掩盖重放分歧。 |
| B5 | T-Digest · `MBtdigest` v1 | 用排序原始样本核对数量、最小值、最大值和 p50/p95/p99 的秩误差。覆盖重复值、重尾、极端有限值、异常数、压缩、合并顺序和重启后追加。验证降精度边界不丢观测值。 |

**统计验收**　B1–B5 的负责人在 Q1 中固定样本量、种子、填充率、分布、误差上限与重复次数。给出每轮读数和最差值。误判率须有足够独立样本，Top-K 同时包含临界并列和明显分离的热点，T-Digest 对重复值使用合法秩区间。精确计数、持久化状态、错误返回和近似质量分开判断。B1/B3 的算法测试通过后仍须关闭各自的 C2。

### JSON

[命令与模式](../modules/gemini-json/README.md) · [设计](../modules/gemini-json/DESIGN.md) · [测试](../modules/gemini-json/tests/) · [集群](../ci/json_cluster_test.py)

**已有证据。** [321 条固定输入](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/fixtures/json_commands.jsonl)在 RESP2 和 RESP3 分别检查返回、报错和最终文档。这批样本覆盖 ARRINDEX、DEL、GET、MSET、NUMINCRBY、SET 六类命令，其他命令还有独立的 Tcl 和 SDK 测试。[混合快照用例](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-json/tests/tcl/json_test.tcl#L1623)已覆盖原生和 COMPAT 模式之间切换。

**集群差异。** 两次失败时三个分片的主从摘要校验和索引数量校验均已通过。I4 对比的是[客户端读数和测试模型](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/soak_full/verify/checkpoint.py#L538)。[集群写入负载](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/soak_full/workload/json_wl.py#L96)在多步更新时使用非事务流水线，操作完成后才更新模型。需记录故障窗口内各条命令的回复、服务端实际写入顺序、槽归属及复制确认点，区分部分执行、重试、测试模型偏差和数据回退。现有证据不足以认定已确认写入丢失，也不能靠重跑通过消除此项。

| 编号 | 执行范围 | 交付与通过条件 |
|---|---|---|
| J1 | 公开命令与协议 | 从 [固定输入](../ci/fixtures/json_commands.jsonl) 和 [SDK](../ci/sdk_compat_test.py) 生成命令覆盖表，补齐其他公开命令的成功、空结果、错误和最终状态。覆盖新旧路径、正则子集、重复匹配、负索引、整数精度、浮点类型、深度、求值与回复预算。双 RESP 分别检查类型、内容及错误。 |
| J2 | 写原子性与路由 | 覆盖同键多路径、重叠路径、MSET 中途失败、同槽多键、CROSSSLOT、权限拒绝、内存与预算耗尽。按命令约定对照失败前后文档、TTL、通知和副本。明确单命令、事务、脚本与非事务流水线的区别。与 C2 共用回归输入，单测不能代替故障复验。 |
| J3 | 双格式和迁移 | 覆盖 `GmJsonDo-` v2、`ReJSON-RL` v3、混合快照和两种启动配置的双向读取。区分新键、根替换和子路径修改。检查数值类型、绝对过期时间、逻辑导出导入、AOF 增量和重启后继续写。逐文档核对。跨产品二进制互迁只列实测组合。 |

JSON 必须能独立加载和恢复。保留现有 Search 联动回归，`ON JSON` 索引和 Search 的 AUX 兼容性仍属 unstable 范围。

## 生产验收

### 测试矩阵

建议初始环境为 **Valkey 9.1.5、Linux x86_64 和 ARM64 原生运行、RESP2 与 RESP3**。每个模块各有 2 架构 × 3 拓扑 × 2 协议，共 12 个验证组合，三个模块共 36 个。Bloom 每个组合分别报告五类结果。JSON 逐项标出原生和 COMPAT 覆盖。每个拓扑内保持同版本同构建。测试两个架构不自动承诺跨架构混部。

| 拓扑 | 必须实际触发的场景 | 核对方法 |
|---|---|---|
| 单机 | 单库加载、并发读写、过期、淘汰、内存压力、主动整理、备份期间写入、进程中断与重启 | 独立模型逐键核对，记录失败写是否生效、拒绝语义、绝对过期时间、恢复时间和内存趋势 |
| 主从 | 至少一主一从，全量复制、断连增量追赶、积压不足重新全量、提升副本、旧主回归、切换后续写 | 记录确认点、复制偏移和角色变化，确认全量与增量都发生。静止后主从核对，按 Q1 承诺逐笔解释故障窗口 |
| Cluster | 三主三从，同槽与跨槽、重定向、在线迁槽完成与取消、切主、分片暂停与恢复、客户端重连及恢复后续写 | 对照客户端和实际槽主节点，核实槽所有权与副本、键代次、每次已确认的写和未知结果。迁槽期间保持读写并在结束后全量检查 |

### 逐模块派发的验收任务

**E1 成品安装与行为验证。** 依赖 V2、T1、Q1 和本模块专项。对实际归档逐项执行矩阵。核对加载与卸载限制、客户端、配置默认值和重写、KeySpecs、命令标志、最小权限、拒绝路径、日志和告警。验证缺件、错误的模块或版本不会被判成功。要求该提交的常规 CI、专项及相关反例有可核对结果。Bloom 和 JSON 的正式结论须有 C2 证据。

**E2 持久化、升级和回退。** 可与 E1 并行准备。每个数据类型保存原始样本、命令与期望值、配置和摘要。核对 COPY、DUMP/RESTORE、RDB、带前导和纯命令 AOF。AOF 场景先确认重写成功且活动基文件正确，再写入可改变读数的增量，换新进程检查后续写、重写、二次重启。测试错序、缺失、截断和不支持的格式，按约定拒绝并保留可诊断原因。

- 首发前用两份有区别的内部构建模拟补丁升级。保留旧环境，停写、备份、统一升级、恢复、核对、重新开放写入。分别演练重新开放写入前切回，以及开放后从备份和增量恢复。明确不能直接降级的条件。未验证混部前只承诺协调停写升级。
- 首个正式包冻结不可变样本和格式清单。建议同一 1.x 产品线保持公开命令兼容，新版能读取已支持的旧数据。每次补丁读取保留样本并写回重启，不用新包重造“旧数据”。历史 unstable 快照不作普遍互读承诺，给出已验证起点和逻辑迁移方案。
- x86_64 与 ARM64 相互恢复另做交叉验证，未验证通过前不承诺跨架构迁移。共享头、编解码或发布流程发生变化时，列出受影响模块和重验范围。

**E3 长稳与故障注入。** E1、E2 通过且适用的 C2 已闭环后，用同一组归档执行。建议每模块每架构每拓扑至少 1 小时，选定一种原生架构把单机、主从延长到各 24 小时，Cluster 延长到 72 小时。长测可包含首小时。两种协议均有实际流量，每类结构均达到预定读写量。报告分段延迟、吞吐、最大阻塞、内存、恢复、故障次数及最坏窗口。

若采用上述建议，每模块最低为 **123 个拓扑运行小时**（24 + 24 + 72 + 3），三模块共 369 小时，独立资源可并行。这里统计每组拓扑的运行时间，六节点集群需单独估算机器资源。[现有 Soak 工作流](../.github/workflows/soak.yml)只支持九库的一小时任务，长测需另备能连续运行的 Linux 环境。不能用短测相加替代连续运行。

**E4 运维演练。** E1、E2 通过后可和 E3 并行。由未参与实现的执行者仅按随包说明完成安装、容量配置、备份校验、故障定位、恢复、升级和切回。记录实际 RPO、RTO、性能和处置时间。明确支持版本、客户端、拓扑、监控指标、告警阈值、支持周期、故障分级、回报渠道和补丁维护人。文档缺失导致无法独立完成时补齐后重验。

**D1 最终判断。** 每模块单独汇总版本清单、两份归档摘要、12 个组合、专项结果、C2 适用结论、长测与运维证据。标明已验证范围、限制、尚存问题和责任人。以下任一情形均保留 unstable 状态。

- 缺少必测拓扑、协议、结构、样本或实际流量，包与被测摘要不同，或者尚有未解释的失败。
- 出现崩溃、卡死、越权、错误成功、静默偏差、错误恢复、超出约定的丢写、近似质量越界、性能或恢复预算未达标，或影响范围内仍有未关闭的严重缺陷。
- Bloom 任意一类未达标，或试图通过删掉 Cluster、降低承诺或关闭断言来通过验收。

通过时仅把该模块结论改为 **已验收，待授权**。明确获得发布授权后，另行执行该模块的正式发布并回填正式标签、包摘要和下载验证。其他对象的版本和进度保持不变。

## 其他模块

以下六个模块和同步器维持 **unstable**。下方仅保留原评估的观察和未来可能需要的验证，不属于本轮任务或三个模块的前置条件。持续运行全仓回归，避免共用改动破坏已有能力。生产实例如另行加载这些模块，不能沿用三个模块单独部署的恢复结论。

[TimeSeries](#timeseries) · [Graph](#graph) · [RateLimit](#ratelimit) · [Queue](#queue) · [Search](#search) · [CRDT](#crdt) · [CRDT Syncer](#crdt-syncer)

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

**历史版本。** [旧路线图](roadmap.md)中的六模块版本已标为历史记录。评估时公开 [Releases](https://github.com/lostpigxx/gemini-module/releases) 与 [tags](https://github.com/lostpigxx/gemini-module/tags) 列表为空，[2026-12-10 的 v1.5.2 发布任务](https://github.com/lostpigxx/gemini-module/actions/runs/48532231768)有成功记录。后续避免复用旧标签，首页通过本表查询各模块进度。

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

按发生顺序追加。每行填入日期、任务编号与模块、PR 或提交、环境与产物摘要、结果、未验证项及下一步。验收报告按架构、拓扑、协议及数据结构给出明细。后续决策以最新记录为准。

2026-12-29，`codex/v1-module-versions` 的九库构建和运行时证据见 [V1 记录](#v1-独立版本与运行时身份)。

| 日期 | 对象与范围 | 构建、环境与证据 | 结论与未验证项 | 下一步 |
|---|---|---|---|---|
| 2026-12-29 | 全部模块，首次评估 | [8e5f938 基线实测](#基线实测)，Linux ARM64，Valkey 9.1.5，另有[双架构 CI](https://github.com/lostpigxx/gemini-module/actions/runs/52428379369) | 已有源码构建测试，未验最终包、滚动升级和 24/72 小时长稳 | 先演练 Bitmap 独立包 |
| 2026-12-29 | Search，冷启动 | 148d352 ↔ 8e5f938，Linux ARM64，[复核方法](#复核方法) | 四次跨构建失败，当前格式策略允许该变化，尚无实际切回证据 | 演练 ON HASH 重建与切回 |
| 2026-12-29 | JSON、Bloom，Cluster | 8e5f938，Linux ARM64，种子 20261229，见 [JSON](#json) 和 [Bloom](#bloom) | 原始测试与附加诊断均出现差异，尚不能判定已确认写入丢失 | 补齐逐命令回复和复制证据 |
| 2026-12-29 | CRDT，评估后变更 | [68867b5 与评估快照的差异](https://github.com/lostpigxx/gemini-module/compare/8e5f938...68867b5) | 重构了 `Merge`、`ExtractDelta`、`CmdCompact` 并补充边界单测。仅核对变更，未在新提交重跑上述评估 | 在实际候选构建上复测收敛与恢复 |
| 2026-12-29 | 规划决策，取代原分阶段发布建议 | [规划基线 957e531](https://github.com/lostpigxx/gemini-module/commit/957e531a40bc1528b0b55a365db24cd83db013e0)，仅更新计划 | 三个模块独立直发 1.0.0，不发 RC。三种拓扑必验，Bloom 五类全部纳入。其他对象维持 unstable。尚未执行成品验收 | 启动 V1、C1、Q1 与模块专项，按任务编号追加记录 |
