# gemini-module 发布准备跟踪表

**已确定的目标**　当前产品线中，Bitmap、Bloom、JSON 各自的首个公开版本为 **1.0.0**。三个模块分别维护版本、验收和发布，均须覆盖单机、主从和 Cluster。Bloom 的 BF、CF、CMS、Top-K、T-Digest 五类结构全部纳入生产承诺。**不发布 RC 或其他预发布版本。**

**当前产品线还没有正式包。** 目标版本不代表已达标。所有模块目前仍为 unstable。其余六个模块和 CRDT Syncer 继续保持 unstable，保留常规 CI，不进入这三个正式包。本轮仅做准备与验证，创建正式标签、上传和发布均须另行授权。

[任务分派](#任务分派) · [共用工程](#共用工程) · [Bitmap](#bitmap) · [Bloom](#bloom) · [JSON](#json) · [生产验收](#生产验收) · [其他模块](#其他模块) · [基线实测](#基线实测) · [复核方法](#复核方法) · [进展记录](#进展记录)

## 总览

| 模块 | 独立版本目标 | 当前证据与阻塞项 | 先派发 |
|---|---|---|---|
| [Bitmap](#bitmap) | `bitmap/v1.0.0` | M1 源码单机双协议对照通过。短时压力测试与主库、副本、RDB、AOF 摘要对照通过。缺独立包、冻结样本和三拓扑长测 | M2 制作编码、导入和分块回放样本 |
| [Bloom](#bloom) | `bloom/v1.0.0` | Cluster 诊断出现 BF 未命中、CMS 低于模型预期，原因未明。五类均缺成品验收 | C1 取证，B1–B5 分结构验证 |
| [JSON](#json) | `json/v1.0.0` | 双 RESP 固定用例通过。Cluster 原始测试 4 次中 2 次版本不符 | C1 取证，J1 验证命令与失败语义 |

标签拼写为实施建议。三个版本号互不绑定，例如后续只修 JSON 可仅递增 JSON 的补丁版本。一个模块达到全部要求后可独立提请发布，未达标的模块继续开发。共用缺陷按实际影响范围阻塞，未排除共因前不能放行受影响项。

**B2 精度已达参考门槛**　[16 位指纹复测](#b2-16-位指纹复测)通过原 Q1 样本和固定反例。CF 改为私有 v2 格式，旧数据须从源多重集离线重建。**禁止直接挂载旧目录。** 旧命令 AOF 可启动成功却丢键或改变内容。三拓扑正式验收仍待完成。

### 逐模块验收进度

**Cluster 共用阻塞（C1、C2）**　Bitmap、Bloom、JSON 均阻塞，下表 Bitmap 的 Cluster 待验也受此限制。[C1 复现](soak/outage-evidence.md)和 [C2 回归](#c2-分片恢复回归)均观察到旧主返回成功的写入与同槽原生计数一起回退。副本追平、主从读数相同或恢复到原端口均不足以放行。

每格只记录对应模块的结果。`待验` 表示缺少正式验收证据，`阻塞` 表示已知问题尚未闭环，`通过` 必须能追溯到下方记录。历史源码测试不直接填为通过。

| 模块 | 版本与独立包 | 专项 | 单机 | 主从 | Cluster | 升级与回退 | 运维与结论 |
|---|---|---|---|---|---|---|---|
| Bitmap | 待验 | M1 源码已测，成品及 M2–M3 待验 | 待验 | 待验 | 待验 | 待验 | 未放行 |
| Bloom | 待验 | B2 精度已测，B1、B3–B5 待验 | 待验 | 待验 | C2 阻塞 | 待验 | 未放行 |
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

**V1 源码验证完成，已接入 V2。** [版本清单](../ci/module-versions.csv) 是九库产品版本、稳定状态、库名和验收资格的唯一来源。[CMake](../cmake/GeminiVersions.cmake) 按目标生成私有[版本头](../include/gemini_version.h.in)。Bitmap、Bloom、JSON 分别以 `1.0.0` 参加验收，另外六库保留 `1.5.2`。九库均为 `unstable`、`development`，包括 CMake 的 `Release` 构建。Syncer 保留 Cargo 版本，数据编码仍由模块维护。三个目标模块在 `MODULE LIST` 中从旧值 `10502` 变为 `10000`，不得凭数字大小判断升级兼容性或稳定性。

**2026-12-29，`codex/v1-module-versions`。** 从 `72c508c` 开始。旧镜像在 Bitmap 注册整数处失败（得到 `10502`）。本地临时验证提交 `b1298de71ca41696fbe37bfe1f27545720ab4cc3` 在 Linux ARM64、Valkey 9.1.5、GCC 14.2、CMake 3.31.6 下用 [Dockerfile](../Dockerfile.valkey9) 禁网无缓存构建。九库 `sha256sum build/gemini_*.so | sha256sum` 为 `f167b762e238c7e6d7fa7f8cf197b14484d7a703279223ee3e2c6176aa6b432b`。这些摘要只标识本地验证构建。

- [九库回归](../ci/module_versions_test.py) 核对了 `MODULE LIST`、模块 `INFO`、加载日志、构建清单和动态库 SHA256。导出符号、smoke（含 RESP2/3 SDK 和 Tcl 重启）及临时 JSON 兼容模式验证通过。临时篡改 JSON 的清单摘要后测试失败。
- [干净和增量构建](../ci/README.md#module-build-identity) 在同一目录只改 JSON，依次验证 `1.99.99`、`2.0.0`、`214748.36.47`。其余八库的版本、状态、修改时间和摘要不变，九库的编码版本不变。14 个无效输入均被拒绝，含分量溢出、整数冲突和预发布后缀。
- 2026-12-29，[#215 复审回归](https://github.com/lostpigxx/gemini-module/pull/215#issuecomment-8180930613)。在上述 Linux ARM64 环境用 Git 2.47.3、Ninja 1.12.1 运行 `--git-head`，`7aa81c8` 在普通仓库第二次提交后仍报告上次 SHA。修复后，临时仓库从 `f1faafd` 经 `d6cb62c` 到 `dcacaa0` 的两次增量构建中，九库版本头、构建清单、`INFO` 和日志均与各次 HEAD 一致。另核对了从构建目录配置和独立工作树的 HEAD 依赖。
- V2 读取与库同目录的 `gemini_<模块>.so.json`，复核动态库 SHA256、完整提交 SHA 和模块身份，再补归档所需的平台、工具和格式证据。`acceptance_eligible` 仅允许参加验收，不能授权发布。`unknown` SHA 仅适用开发诊断。V1 当时未验 x86_64 或最终归档，发布工作流在 V2 调整。

### V2 单模块归档和发布保护

**已接入 V1，待双架构 CI。** [只读演练](../.github/workflows/release.yml)已移除标签触发及发布任务。[验包工具](../ci/module_package.py)复核单库身份、库和归档的 SHA256、清单、编码、平台与随包文档。常规 CI 复用两个原生构建，按模块执行[正反例](../ci/module_package_test.py)。按[工作流说明](github_actions.md)取得同一提交的归档和独立摘要后交 T1。批准列表为空，开发包不能转为正式包。

- 分开内部构建和正式发布。内部演练按模块及提交生成本地验收包，无发布写权限。正式发布仅接受明确选中的模块和完整正式版本，拒绝全局标签、任何预发布后缀、未获准模块、清单不符、未知 SHA、缺失报告和重复覆盖。所有正反例用本地输入或只读演练验证，禁止推送测试标签。
- 在 Linux x86_64、ARM64 分别构建。每个归档只含一个目标动态库及其说明、支持矩阵、依赖、许可、升级回退和已知限制。清单记录模块、版本、目标平台、提交、格式、构建工具和 SHA256。保留全仓 CI。
- **验收**　分别演练三个模块共六个归档。错模块、篡改、缺件、意外夹带不稳定库、标签与构建不符都必须被拦截。将验证结果绑定到归档摘要。将来获准发布时只转交已验证的相同字节，不能在上传前重编或重新封包。

### T1 独立成品测试入口

**可先设计接口，接入 V2 后验收。** [全栈脚本](../ci/run_full_soak.sh)会补编缺失的九库，[常规 CI](../ci/run_tests.sh)也包含跨模块场景。保留这些回归，新增隔离入口或为已有测试增加显式模块选择。

- 只读接收归档、摘要、架构和拓扑。在干净的 Valkey 环境解压，核对依赖、导出符号和已加载的外部模块，仅运行所选库。缺库、找错构建目录、加载多余模块、连接其他实例、测试为空或任何必测结构没有实际读写都应失败。
- 复用 [SDK](../ci/sdk_compat_test.py)、[大对象](../ci/persistence_limits_test.py)、[迁槽](../ci/all_modules_atomic_slot_migration_test.py)、[故障测试](../ci/linux_combined_chaos_test.py)中的适用行为，保留原有多模块覆盖。单模块运行不得要求 Search 或回退到本地源码构建。
- **验收**　输出模块、包摘要、原生架构、Valkey 版本、拓扑、协议、每类操作计数、种子和失败日志。做一次缺库及一次跳过必测结构的反例，确认两次都失败。可另做三库共载测试，只有实际验证过的版本组合才写入共载支持范围。

### C1 分片故障期间的写入取证

**已交付复现，尚未放行。** [取证报告](soak/outage-evidence.md)包含三库单独加载、同槽原生 `INCR`、同连接 `WAIT` 对照和混合负载的 CMS 操作时间线。暂停主从并恢复可能触发切主，`cluster_state:ok` 和恢复后的主从一致不能证明旧主上的每次成功都留存。历史日志缺逐命令回复，三条原始信号继续保留，新增 Bitmap 风险交给 C2。

复核 [JSON](#json) 的 I4、[Bloom](#bloom) 的 I8 和 CMS 三条独立信号。先按[复核方法](#复核方法)保留种子 `20261229` 的原始场景，另做仅重复分片暂停的对照。九库环境用于重现，单库环境用于隔离。

- 在 [JSON 负载](../ci/soak_full/workload/json_wl.py)、[Bloom 负载](../ci/soak_full/workload/bloom_wl.py)、[故障注入](../ci/soak_full/chaos/engine.py)及[检查点](../ci/soak_full/verify/checkpoint.py)关联同一操作。记录请求序号、每条命令的回复或异常、重试、槽和主节点、复制位置、键代次、过期与淘汰、模型更新及恢复后直连读数。固定并记录 redis-py 版本。
- 分别判定成功、明确失败和结果未知。Cluster 中 JSON 多步流水线允许部分执行，核对每条回复以及 Lua、MERGE 分支。BF.ADD 的 0 与 1 含义不同。CMS 只按适用的非负输入判断下界。请求超时不得假定成功或未写，不能对非幂等写盲目重试。
- **交付**　对每个信号给出从最后一次已知状态到读回的时间线和最小复现。逐一排查测试模型、客户端重连、部分执行、键重建、复制窗口与模块逻辑。证据不足时保留阻塞，不能直接认定丢写或忽略异常。

### C2 按根因修复并证明能捕获回归

**逐项依赖 C1，单库复验可接入 T1。** JSON、BF、CMS 分开提交结论。若共用问题也会影响 Bitmap，立即标记其受影响格。

- 在旧实现上固定失败，再修复相应模块、客户端适配或测试模型。临时注入少应用一次写入、遗漏流水线子命令或错误确认，证明修复后的断言仍能抓住真实偏差。不得删除检查、放宽精确条件或全局跳过故障窗口。
- **验收**　固定回归、原故障场景和仅分片暂停的对照均通过。建议原种子重复 10 轮，再跑 10 个记录在案的新种子，每轮确认实际进入故障并恢复。补对应模块单库对照。重跑次数不能代替归因。三条信号分别关闭，未解释项继续阻塞对应模块。

#### C2 分片恢复回归

**三库继续阻塞。** 2026-12-30，基线 `823c405`，Linux ARM64 禁网容器，2 CPU、3 GiB，Release、Valkey 9.1.5、redis-py 6.1.0、RESP2、三主三从。九库 `sha256sum build/gemini_*.so | sha256sum` 为 `850c6ae8c14a99ce327f0a4b4c8255359d95dbff3ee1f87964971cda4ca13f38`。本轮修复检查和证据采集，未改模块或 Valkey 的复制行为。

**旧版漏检和反例。** [固定回归](../ci/soak_full/test_outage_regression.py)先在旧实现验证失败。JSON 的五步流水线和 MERGE 曾直接采用已回退的文档或同版本的部分修改，MERGE 还可能删除失踪的 gold 键的模型记录。现在写前校验键、版本和摘要，拒绝以异常读数更新模型。分片恢复若等待副本追平超时也会失败。单写者探针逐笔检查原生 INCR、单一元素 CMS 的固定增量和 Bitmap 成员，保留末尾断连前已收到的 WAIT。误把 WAIT 返回 0 当作确认的临时反例使确认边界从 2 变成 3，测试失败，恢复后通过。

**九库复核。** [原始和仅暂停命令](soak/outage-evidence.md#环境和复现)均保留原时长。下表括号为实际观察到失效、恢复并返回的暂停次数。迁槽中断后直接向扫描到键的节点执行 EXISTS 遇到重定向，保留检查点失败，尚未确认槽归属异常原因。未给缺少逐笔证据的历史事件补推结论。

| 种子与执行方式 | 原始混合 | 仅重复分片暂停 |
|---|---|---|
| `20261229` 旧版 | 通过（1） | CMS `cms:vol:3` 读 166，预期至少 168（4） |
| `20261229` 第一次 | 迁槽检查 `hidx:gold:0` 槽 9437 重定向（0） | CMS `cms:gold:0` 读 139，预期至少 141（4） |
| `20261229` 第二次 | 通过（1） | 通过（5） |
| `20261230` | 迁槽检查 `hidx:gold:12` 槽 7366 重定向（1） | I8 在仍存在的 `bf:vol:23` 上未命中 `item@23:v41`（2） |
| `20261231` | 通过（1） | 通过（5） |
| `20261229` 另加 `--trace-outage` | 通过（1） | JSON I4 失败（1），另采到 29 条 HSET |

**JSON I4 新样本。** 仅暂停诊断中，槽 9384 的 `jidx:gold:6` 没有 TTL，原主 27004 与副本 22943 起始均读 7。UTC 00:59:06.004，22943 日志记录当选。线程 2 在 27004 连接 44 上读 7，摘要与模型一致。06.004752 起收到五条成功回复，依次为价格 2069、写版本 8 的 OK、标志 0、追加后长度 3、裁剪后长度 3。整批只发送一次，未请求 WAIT。紧接的 INFO 位置为 2362858，模型更新到 8。06.048 新主拒绝旧主在同一旧复制 ID 上请求的位置 2362966，上限 2362622。全量同步后两端读回 7。日志只有毫秒精度，INFO 也可能包含其他写入，不能据此推断逐笔副本确认。

**单库与原生对照。** [探针](../ci/soak_full/outage_probe.py)每组使用新集群、一个写者和一代无 TTL 的键。各组均先确认第 1 批，以下为未追加 WAIT 的样本。相同槽位的 INCR 与模块命令分别判定。成功尾部缺失时两端均报错。

| 信号 | 成功回复与双端读回 | 同槽 INCR |
|---|---|---|
| JSON | 版本 70 → 3。日志显示 28964 与 21363 交替当选四次，最终端口仍为 21363，复制 ID 已变化 | 70 → 3 |
| BF | 22114 → 23491，第 4–30 项返回 1 后未命中。BF.ADD 的 0 也要求命中，单独记录为已有阳性 | 30 → 3 |
| CMS | 同一 Bloom 实验，唯一元素每次 +3，90 → 9。混合负载继续只检查非负增量下界 | 30 → 3 |
| Bitmap | 24935 → 24010，基数 19 → 3，缺 ID 4–19 | 19 → 3 |
| 原生 HASH | 不加载模块，29944 → 23261，`hidx:gold:12` 版本 21 → 4。HSET 覆盖字段返回 0 仍为成功 | 21 → 4 |

- 加 `--wait` 后，JSON 一次确认至第 3 批，版本 4 → 3。Bitmap 和 HASH 各一次确认至第 2 批，3 → 2。Bloom 一次确认至第 2 批，第 3 项未命中、CMS 9 → 6。以上最后一批均先成功再收到 WAIT 返回 0。所有已确认前缀均符合读回条件。另一次 Bloom 无切主，401 批全部收到 1 且保留。不能把返回 0 的写入预先判为失败，也不能推断已落盘。
- 单独加 `--no-promotion` 只用于排查选主影响。三库和原生 HASH 各一次均观察到失效并恢复，未切主，种子后 400 批全部保留。此对照不能替代正常选主验收。
- `probe.json` 的 `recovery` 对照端口和复制 ID，`confirmation` 区分未请求、未确认、收到副本确认、断连及 WAIT 后断连。仅信任同一连接、同一原主复制 ID 和唯一目标副本下的确认。分别检查两个节点的 `strict_errors` 和 `wait_prefix_errors`。已知成功仍须保留，未知结果不得重试或记为通过。
- `wait_prefix` 只推进到连续、逐条成功且确认完整的批次。收到 WAIT 返回 1 时，仍逐条验证模块和同槽计数器回复。意外拒绝（`unexpected_rejection`）直接判本轮失败。只有明确的 CLUSTERDOWN 和正常选主下指向本分片原副本、槽号匹配的 MOVED 可作为故障终止（`outage_rejection`）。它们不推进整批前缀，尾批其余成功写入仍须在两端保留。故障窗口至少要有一批完整成功，使用 `--wait` 时还须获得副本确认。

```bash
python3 -m unittest ci.soak_full.test_outage_regression ci.soak_full.test_outage_trace \
  ci.soak_full.test_diagnostics ci.soak_full.test_state_workloads
# 各用新目录，分别运行 json、bloom、bitmap、hash。出现回退时返回非零。
lib=json
python3 -m ci.soak_full.outage_probe "$lib" --report-dir "soak_reports/$lib-raw"
python3 -m ci.soak_full.outage_probe "$lib" --wait --report-dir "soak_reports/$lib-wait"
python3 -m ci.soak_full.outage_probe "$lib" --no-promotion --report-dir "soak_reports/$lib-control"
```

**后续。** 仍需验证怎样阻止旧主在换主窗口返回无法保留的成功写入，复核迁槽中断后的槽和键归属，分别补齐 BF、CMS 与原始 JSON 事件的逐笔证据。修复后重新执行原种子 10 轮和 10 个新种子。当前未达到该轮次，未验 x86_64、RESP3、成品、落盘和长期故障。

### Q1 先确定负载和可接受的损失窗口

**2026-12-29 开始，`codex/q1-production-budgets`，基线 `72c508c`。** 本节固定一组可复算的工程建议，供 T1、B1–B5 和 E1–E4 复用。[单机抽查](#q1-单机抽查)发现 **B2 阻塞**。尚无客户数据或试点确认，正式测量前须记录试点硬件、流量分布和可接受的损失及恢复预算。保留参考组与试点组的参数版本和各自结果，不得根据测量结果下调门槛。

#### Q1 参考负载

[历史报告](benchmarks/head_to_head_report.md)和[脚本](../ci/head_to_head_bench.py)提供稠密集合、BF 与商品文档的输入形状。`148d352` 的 ARM64 回环短测只测了 Bloom 中的 BF，无法推算五类混合负载的吞吐。以 `72c508c` Release 为源码对照，与候选包在相同机器、配置和输入下分别跑完整矩阵。保留两者的 SHA256、配置、CPU 型号、内核、文件系统、分配器和客户端版本。

- 按[测试矩阵](#测试矩阵)逐组合只加载一个外部模块。建议 Valkey 9.1.5，每节点独占 2 核、8 GiB 内存、本地 SSD，`maxmemory 4gb`、`noeviction`、`appendonly yes`、`appendfsync everysec`。独立负载机、空载 PING p99 ≤ 1 ms，CPython 3.13.5、redis-py 6.1.0，关闭自动重试。全拓扑 8 个并发请求，无流水线，写和读均发往主节点。Cluster 三主三从，主节点依次负责槽 0–5460、5461–10922、10923–16383，目标速率按三主合计。
- [输入生成器](../ci/fixtures/q1_workload.py)的 `requests(module, seed, block)` 每次产生 100 条已洗牌的命令，模块名用小写。各键群前 20%（向上取整）获 80% 选取概率，组内均匀抽取。每协议分三轮，用 `SEEDS` 中的 20261229、20261230、20261231。每轮从初始数据和第 0 块开始，按 `RATES` 等间隔发送，预热 60 秒后连续测量 600 秒，块号不中断。长测按 E3，同一持续运行中两协议各占一半请求块，按块交替，分别统计。
- 下表数字均为建议上限或目标。键名中的 `{i}` 保留花括号，用十进制组号替换 i，编号从 0 起。初始化可批量写入。对照和候选按相同计划重放，逐键以实际执行顺序核对结果。

| 模块 | 每轮初始数据 | 每 100 请求的构成 | 目标 ops/s | 每类 p99，普通 / 重操作 |
|---|---|---|---:|---|
| Bitmap | 64 组 `rb:{i}:A/B/D/H`，A 为 [0,10⁶) 偶数，B 为 [0,10⁶) 内所有非 3 倍数，D 为 A∩B，H 为 2⁶³ + i×2³² + j，0 ≤ j < 10,000 | 30 GET、20 CARD、20 OPCARD AND、20 FLIP、10 OP AND 覆盖 D。GET/FLIP 各半访问 A 和 H，两种 AND 为重操作 | 8,000 | 3 / 10 ms |
| Bloom | 16 组，每组 BF、CF、CMS、TOPK、TDIGEST 各一键，参数见下 | 每类 12 读 8 写。依次读 EXISTS、EXISTS、QUERY、LIST WITHCOUNT、QUANTILE，写 ADD、ADD、INCRBY、ADD、ADD。LIST、QUANTILE 为重操作 | 5,000 | 3 / 10 ms |
| JSON | `j:i` 10 万份 `document(i)`，每份 1 KiB，`large:i` 100 份 `document(i,65536)`，`j:intarr` 为整数 0–99,999 的数组。原生和 COMPAT 分轮 | 40 GET views、20 GET 过滤、20 NUMINCRBY、15 SET 根替换、4 GET 大文档、1 GET 整数数组。过滤和两类大回复为重操作 | 5,000 | 4 / 15 ms |

Bloom 初始键 `BF:{i}:0` 和 `CF:{i}:0` 的容量分别为 100,000 和 131,072，依次输入 50,000 和 65,536 项 `p:j`。BF 错误率 0.01，CF 桶大小 4、最多踢出 20 次，均用 EXPANSION 2。每 300 秒切到下一代，事先按初始分布准备，回查旧代全部写入后再清理。后台建键与核对不计入目标吞吐，其延迟和资源影响保留。其余键为 `CMS:{i}`（2048×5）、`TOPK:{i}`（20、2048、5、0.9）、`TDIGEST:{i}`（压缩 100），依次输入生成器 `samples(case, seed)` 的 `uniform`、`hot`、`linear` 各 10 万项。

**采样和判定。** 从计划发出到收齐回复计时，含排队及重定向。每类操作、每轮、每协议分别取升序第 `ceil(0.99 × n)` 项，报告最差轮，任一稳态请求最长等待 ≤ 100 ms。稳态窗口内完成吞吐 ≥ 目标的 99%，所有计划请求均须发出并最终收到正确回复，意外错误率、未知结果、意外淘汰均为零。每节点独立探针每 10 ms 发 PING，p99 ≤ 3 ms，最长连续无响应 ≤ 100 ms。每秒采样节点 RSS，稳态峰值 ≤ 6 GiB，含 fork 的容器峰值 ≤ 8 GiB，禁止 OOM。长测在相同数据规模、轮换阶段且后台释放完成后每小时采一点，至少 6 点用最小二乘法拟合 `used_memory`，斜率 ≤ 5 MiB/h。短测不能判定泄漏。压力、淘汰、故障注入另列窗口，保留全部异常。

#### Q1 五类精度预算

独立于混合负载，每个场景按上述三个种子各跑一轮，新键起步。按顺序每批 1,000 项，末批取余数，逐项检查回复，报告每轮和最差值。整数 ID 以十进制文本输入，CMS 每次加 1，Top-K 每项一次 ADD。B1、B2 正样本为 `p:种子:序号`，依次使用 BF.MADD 和 CF.INSERT。两者每个检查点用 `negatives(seed, case)` 的 200,000 个独立负查询，报告命中数和双侧 95% Wilson 区间（z=1.96），按各区间上限判定，不合并轮次。精确语义、复制和持久化一致性单独验收。

| 对象 | 输入和检查点 | 首轮建议门槛 |
|---|---|---|
| B1 BF | 容量 10 万、错误率 0.01。NONSCALING 和 EXPANSION 2 都在累计输入 5 万、10 万个不同项时检查，后者续到 20 万并确认两层。负样本 case 为 `bf:模式:累计输入数`，模式取 `fixed` 或 `scale` | 每次回查全部已获 0 或 1 的输入，漏判为零。只有回复 1 计为新增，分别记录请求填充率、实际计数和层数。误判率区间上限 ≤ 1.15% |
| B2 CF | 容量 16,384，其他参数同参考组。依次插入前 8,192 项，再重复前 1,024 项并续入序号 8,192–19,455，删前 1,024 项各一次，再删最后 1,024 项各一次。四个 case 为 `cf:half`、`cf:grow`、`cf:delete`、`cf:late` | 层数依次 1/2/2/2，累计插入 8,192/20,480/20,480/20,480。逐个尚存项查 EXISTS 和 COUNT，零漏判、零低估，高估 p99 ≤ 1、最大 ≤ 3。单层和两层误判率区间上限分别 ≤ 2.5%、5% |
| B3 CMS | 参考组尺寸，分别回放 `uniform` 和 `hot`，各 10 万次。对编号 0–9,999 全量查 QUERY，含零频项 | INFO 总数恰为 10 万。估计减精确计数的最小值 ≥ 0，p99 ≤ 133、最大 ≤ 500。负增量与带权合并另测 |
| B4 Top-K | 参考组参数，输入 `hot` 后追加 `shift`，另起一键输入 `tie`。每段 10 万项，按累计精确频表在段末核对 LIST WITHCOUNT | 恰有 20 个不同项。真实频数高于第 20 名者全中，等频者可互换。达到该频数的返回项数除以 20 ≥ 95%。每个返回项的绝对计数误差除以真实频数 ≤ 5%，未出现过的项直接失败 |
| B5 T-Digest | 压缩 100。分别输入 `linear`、`repeat`、`tail` 各 10 万个值，独立排序。对估计值 y 用区间 [小于 y 的比例, 不大于 y 的比例] 表示合法秩 | 数量、最小值、最大值精确。分位 q 到合法秩区间的距离在 p50/p95/p99 分别 ≤ 0.010/0.005/0.002，非有限回复失败 |

#### Q1 故障与恢复预算

**1 秒仅是待确认的故障目标。** 异步复制与 `everysec` 均不保证此窗口。按 C1 留存逐命令时序、同代键、复制流 ID、偏移、节点及角色。客户端成功、目标副本已接收、目标磁盘已同步分开记录。用原写连接上的 `WAIT` 配合接管副本身份和偏移核对复制，返回 0 只说明未等到确认，无法判断写入失败或丢失。以同连接 `WAITAOF 1 0 2000` 返回的本地确认等证据界定落盘。原生 INCR 也可能在成功回复后失去未复制后缀，仍须逐笔对账。超时、断连、流水线缺回复逐条列为未知，禁止盲重试非幂等写。

用同一单调时钟标记故障注入时刻 t。仅表中允许的场景可丢失对应恢复点之后、成功回复落在 [t−1 秒,t) 的连续写入后缀，按原节点写入顺序判定，报告最早缺失的回复时间、缺失条数及受影响键。更早写入、故障期间获成功的写入和中间缺口均不得丢失。RTO 终点取所有受影响路由开始连续 30 秒读写成功且校验键正确的时刻，另计完整对账耗时。

| 场景 | RPO 目标 | RTO 起点与上限 |
|---|---|---|
| 正常运行、计划停写切换 | 成功写入零缺失 | 正常无中断，计划停写起 ≤ 60 秒 |
| 进程崩溃，原盘 AOF 恢复 | 已确认本地落盘零缺失，其余仅允许上述 1 秒后缀 | 进程中断起 ≤ 120 秒 |
| 主从或 Cluster 异步切主 | 已确认到接管副本零缺失，其余仅允许超出接管位置的上述 1 秒后缀 | 故障注入起 ≤ 30 秒 |
| 单分片暂停 5 秒，未换主 | 同代有效成功写入零缺失。若换主则按上行从注入起算 | 解除暂停起 ≤ 30 秒，同时报告含暂停的总中断 |

仅 RDB 恢复时另以最后已验证快照的逻辑截点逐项核对，报告快照年龄和增量补偿，未确认预算前标为待验。任何超预算、未解释差异或无法对账的未知结果均阻塞对应验收，重跑不得覆盖原记录。

#### Q1 单机抽查

2026-12-29，`72c508c` Release，Linux ARM64，Valkey 9.1.5，CPython 3.13.5，redis-py 6.1.0，离线容器内单库加载。Bitmap、Bloom、JSON 动态库 SHA256 前缀依次为 `7e334714baa0`、`30bee6a4b03a`、`be85e8f74879`。通过 Unix 套接字初始化 256、80、100,101 个键，同组初值用 COPY 复用。RESP2 和 RESP3 下分别执行种子 20261229 第 0 块，JSON 原生和 COMPAT 分开，共 800 条请求均获预期类型的回复。

**B2 阻塞。** 单机 RESP3 三个种子按 SEEDS 顺序，在最后一批合法删除后，剩余 18,432 个不同项中各有 **9、12、15 个漏判**，COUNT 最小误差 −1。扩层后最大高估分别为 3、4、3，第二轮也超过建议上限。最小复现逐条在空库执行如下命令。

```text
CF.RESERVE f 1 BUCKETSIZE 1 MAXITERATIONS 20 EXPANSION 2
CF.ADD f 0
CF.ADD f 775
CF.DEL f 775
CF.EXISTS f 0
```

两个协议均返回 `OK, 1, 1, 1, 0`，末项应为 1。删除前 INFO 显示两层，`CF.MEXISTS f 0 775` 从 [1,1] 变为 [0,1]。交换两个值仍漏判。把容量与桶大小都改为 2 保持单层，未删除项仍命中。交 B2 固定回归并检查[跨层删除顺序](../modules/gemini-bloom/src/cf_chain.cc)与指纹碰撞。此项独立于 Cluster 的 C2。

同批 RESP3 其余读数按每轮最差值列出，误判率上限向上取整到 0.001 个百分点。B1 零漏判，误判率区间上限分别为 1.066%、1.048%、1.046%。B2 对应上限为 3.088%、3.094%、3.222%。B3 各轮无低估，高估 p99 均为 50，最大均为 70。B4 召回均为 100%，最大相对误差分别为 0.025%、0.15%、0.10%。B5 最大秩误差分别为 0.00007、0.00011、0.00011。抽查未验成品、x86_64、主从、Cluster、重启、持续速率、长稳或故障预算。正式 B1–B5、T1 和 E1–E4 仍待执行。

## 模块专项

每项从相应目录的 README、DESIGN、GTest、Tcl 及现有 CI 入口开始，先复用现有输入和预期。专项中的编码版本来自[规划基线](https://github.com/lostpigxx/gemini-module/commit/957e531a40bc1528b0b55a365db24cd83db013e0)，V1 和 E2 须从最终构建再核对。已有测试结果来自[历史评估](#基线实测)，与新成品验收分别记录。

### Bitmap

[命令约定](../modules/gemini-bitmap/README.md) · [设计](../modules/gemini-bitmap/DESIGN.md) · [测试](../modules/gemini-bitmap/tests/) · [集群](../ci/bitmap_cluster_test.py)

**已有证据。** 单键、同槽多键和导出路径明确。评估前，`RB.OP AND` 更改了目标内存复用路径，[Tcl 回归](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-bitmap/tests/tcl/bitmap_test.tcl#L339)已经覆盖写入时的 TTL 和事件通知。

基线单独运行了 [Bitmap 压力测试](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/bitmap_heavy_soak_test.py)。768 MiB 上限、6 个工作线程、75 秒，执行 578,365 次操作。3,968 次集合对照零差异，发生 70 次淘汰，主库、副本、RDB、纯 AOF 恢复后摘要一致。混合负载采样 p99 为 3.33 ms，仅用于基线诊断。

**M1 源码验证。** [SDK 双协议入口](../ci/sdk_compat_test.py)调用[独立集合对照](../ci/bitmap_commands.py)，按元素和类型核对结果。开关 `auto-optimize-on-op` 后分别验证覆盖写，检查源键、目标键、绝对到期时间及 `del` 事件数。在临时副本中把下一游标改成末值加一、删掉原地 AND 的 `del` 通知、让 2⁶³−1 提前转成字符串，三个反例均被拦截。成品仍需重验。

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
| B2 | CF · `MBcuckoo-` v2 | **[16 位源码和 ARM64 试包专项通过](#b2-16-位指纹复测)**。独立多重集对照已成功插入的重复项与合法删除。验证指纹碰撞、桶满、扩层、计数误差、累计插入数不随删除递减。覆盖分层导入中断后 COPY、RDB、AOF 续传，头部与最终层冲突时清理未完成目标。 |
| B3 | CMS · `MBcms----` v1 | 非负、无溢出的整数流逐项对照精确计数，无低估，测高估分布。负增量另测下溢和共享计数器，不能沿用非负下界。核对带权合并的求和取整、排列顺序、别名、总量溢出拒绝和多键路由。 |
| B4 | Top-K · `MBtopk---` v2 | 固定种子与频数分布，用精确频表测召回与估计偏差，预先规定并列项处理。覆盖热点更替、淘汰、衰减和大项。比较复制与重启后继续输入相同序列的状态和输出，不能用近似误差掩盖重放分歧。 |
| B5 | T-Digest · `MBtdigest` v1 | 用排序原始样本核对数量、最小值、最大值和 p50/p95/p99 的秩误差。覆盖重复值、重尾、极端有限值、异常数、压缩、合并顺序和重启后追加。验证降精度边界不丢观测值。 |

**统计验收**　B1–B5 的负责人按[Q1 建议](#q1-五类精度预算)在正式测量前确认样本量、种子、填充率、分布、误差上限与重复次数。给出每轮读数和最差值。误判率须有足够独立样本，Top-K 同时包含临界并列和明显分离的热点，T-Digest 对重复值使用合法秩区间。精确计数、持久化状态、错误返回和近似质量分开判断。B1/B3 的算法测试通过后仍须关闭各自的 C2。

#### B2 CF 源码复测

以下为 v1 历史对照。最新结果见 [B2 16 位指纹复测](#b2-16-位指纹复测)。

2026-12-30，`codex/b2-cf-deletion` 基于 `823c405`，Linux ARM64 Release，Valkey 9.1.5、CPython 3.13.5、redis-py 6.1.0。运行 [`python3 ci/bloom_cf_accuracy.py build/gemini_bloom.so`](../ci/bloom_cf_accuracy.py)，按原 [Q1 预算](#q1-五类精度预算)逐项核对成功插入和合法删除。RESP2 与 RESP3 的读数相同。下表各格为独立 200,000 次负查询中的命中数和双侧 95% Wilson 区间（%），未合并种子。

| 种子 | cf:half | cf:grow | cf:delete | cf:late | 各阶段 COUNT 最大高估 |
|---|---|---|---|---|---|
| 20261229 | 3163 [1.52774, 1.63712] | 6024 [2.93799, 3.08782] | 5880 [2.86686, 3.01494] | 5897 [2.87526, 3.02355] | 1 / 3 / 2 / 2 |
| 20261230 | 3085 [1.48941, 1.59745] | 5866 [2.85995, 3.00786] | 6035 [2.94342, 3.09338] | 5814 [2.83427, 2.98154] | 1 / **4** / 2 / 2 |
| 20261231 | 3086 [1.48990, 1.59796] | 6002 [2.92712, 3.07668] | 6288 [3.06842, 3.22138] | 5779 [2.81698, 2.96382] | 1 / 3 / 2 / 2 |

24 个检查点层数和累计插入、删除数均符合预期。每轮逐项查 EXISTS 和 COUNT，零漏判、零低估，高估 p99 均为 1。误判率区间上限最差为单层 1.63712%、双层 3.22138%。[旧实现](#q1-单机抽查)的两种插入顺序都曾丢失尚存项。改为按桶数选择匹配层后，两个删除方向和单层对照均通过。临时副本改为只按倒序删除后，[异序 v1 恢复回归](../modules/gemini-bloom/tests/cf_rdb_test.cc)捕获漏判。

**未通过项**　两种协议在 `cf:grow` 均有 `p:20261230:9824` 返回 5，精确值为 1。该项和同种子的序号 490、815（各插入两次）均在首层，指纹 196，候选桶同为 193 和 2677。碰撞发生在首次删除之前。专项脚本返回 1。后续需单独评估计数精度、内存和格式成本，保留原样本与门槛。

##### B2 计数碰撞对照

**保持零漏判、零低估和原 Q1 上限。** [#220 合入后](https://github.com/lostpigxx/gemini-module/commit/fe560efc2281e116dbcaec97a17f107353f10e4f)重跑上文脚本，双协议各 12 个检查点中仅 `20261230 cf:grow` 超标，均为 5 对 1。删除前已有差异。以下为两对独立反例，在空键上沿用 Q1 参数，每键一次 `CF.INSERT key ITEMS …`。用序号 `i` 代表字符串 `p:20261230:i`。

| 查询序号 | 真实 1 次的插入序列 | 真实 5 次的插入序列 | 两键的 CF.COUNT |
|---|---|---|---|
| 490 | 490, 815, 815, 815, 815 | 490 × 5 | 均为 5 |
| 9824 | 490, 815, 490, 815, 8874, 8874, 8874, 9824 | 8874 × 3, 9824 × 5 | 均为 5 |

RESP2、RESP3 下每对键的 `DUMP` 和全部 `CF.SCANDUMP` 分块逐字节相等。490 和 815 的主桶都是 2677，9824 的主桶为 193。8874 在桶 193 占三个槽，指纹 84。相同的 v1 状态无法同时给真实 1 次的项返回 ≤4、给真实 5 次的项返回 ≥5。截断 COUNT 或调整删除顺序都不能解决。

**只测扩层后的正样本。** 用 `fe560ef` 的 v1 C++ 链另跑 100 个整数种子 `20261232…20261331`，6 个种子最大高估 4。用真实 RESP2 逐一回放这 6 组，均复现 5 对 1。超标项的种子和序号为 `20261250/7297`、`20261271/17905`、`20261310/9324`、`20261319/7932`、`20261321/16785`、`20261330/10755`。

保持实际插入层、候选桶及 8 位指纹不变，按每层无序桶对和指纹统计插入次数，逐项核对总和与源码 COUNT 相同。再按 [v1 的 hFp](https://github.com/lostpigxx/gemini-module/blob/fe560efc2281e116dbcaec97a17f107353f10e4f/modules/gemini-bloom/src/cuckoo_filter.cc) 的第 8 至 11 位或第 8 至 15 位细分（最低位为 0）。额外 4 位的模拟仍有 1 组超标（`20261250`），额外 8 位的 100 组最大高估为 2。模拟未实现存储、搬移或删除，不能证明任意输入的误差上界。

**对照后的决定**　改用 16 位指纹，固定上述反例和新种子。相同槽数下指纹区从每槽 1 字节增至 2 字节。实测峰值内存、吞吐和误判率，复核踢出、合法删除和扩层，同步检查容量上限、RDB、AOF、COPY、复制、迁槽和分块恢复。旧 v1 无法补出丢失的位，需明确格式识别与从原始数据重建的边界。

#### B2 16 位指纹复测

2026-12-30，`codex/b2-cf-16bit` 基于 `fe560ef`，本地源码提交 `6cf78a0dc2d8cd25607bbb5b797117d1aba075f9`，Bloom 子树 `38a7df7be748bf392fa68e4fcaabd871ce5d34db`。Linux ARM64、2 CPU、3 GiB、GCC 14.2 Release、Valkey 9.1.5、CPython 3.13.5、redis-py 6.1.0。首轮工作树构建的 Git 字段为基线，库 SHA256 为 `c31784e209e3a65abc24dbd36461600dd3af1be64568a741b05a824e02331c2b`，用于下述版本互操作、迁槽和性能对照。

**本地试包**　用本地源码提交重新构建。运行 `ci/module_package.py` 的 Bloom `pack` 和 `verify`，linux-arm64 归档 SHA256 为 `521fd61bb1088edfe6fd81daf0f71d60f5c95fe631b07bc9462aa7fabfd0a5dc`，解包后动态库 SHA256 为 `d5144c2367300ec17015b12f020f48f647b29ce877aaba5e6caa26cba64f6357`。清单与运行时均为 `cf_rdb_version=2`，模块仍为 unstable。用解包库重跑 [Q1 脚本](../ci/bloom_cf_accuracy.py) 和 [CF Tcl](../modules/gemini-bloom/tests/tcl/cf_test.tcl)。下表为各检查点负查询命中数和双侧 95% Wilson 区间（%），每格每协议各 200,000 项，RESP2 和 RESP3 读数相同。

| 种子 | cf:half | cf:grow | cf:delete | cf:late | 各阶段 COUNT 最大高估 |
|---|---|---|---|---|---|
| 20261229 | 8 [0.00203, 0.00789] | 19 [0.00608, 0.01484] | 20 [0.00647, 0.01545] | 22 [0.00726, 0.01666] | 0 / 1 / 1 / 0 |
| 20261230 | 13 [0.00380, 0.01112] | 22 [0.00726, 0.01666] | 29 [0.01010, 0.02082] | 22 [0.00726, 0.01666] | 0 / 0 / 0 / 0 |
| 20261231 | 13 [0.00380, 0.01112] | 16 [0.00492, 0.01300] | 26 [0.00887, 0.01905] | 22 [0.00726, 0.01666] | 0 / 1 / 1 / 1 |

- 两对旧反例分别返回真实次数 1 和 5。24 个检查点无漏判、无低估，高估 p99 均为 0，最大 1。单层与双层最差区间上限为 0.01112% 和 0.02082%。层数及累计插入、删除数符合原预算。
- 新增的 100 个种子在 [C++ 回归](../modules/gemini-bloom/tests/cf_chain_test.cc) 中按原顺序检查 `cf:grow` 正样本，最大高估为 0、1、2 的轮次分别为 20、68、12。另用 C++ 对四阶段合计 6,553,600 次存活项查询复核，层数符合，零漏判、零低估，最坏 p99 均为 0，各阶段最大高估 1 / 2 / 1 / 1。扩展种子未测负样本。以上观测不保证任意输入的误差上限。
- CF 及 Bloom 编解码相关 90 项 C++ 测试在普通构建和 ASan+UBSan 下均通过。临时副本分别移除分块版本检查、将踢出指纹截为 8 位，新回归均捕获。95 项 Tcl 通过，含新碰撞对 `57` 和 `141`、中断导入、COPY、RDB、纯命令 AOF 重写加增量删除与插入。重启后逐项核对 COUNT 和 DUMP 字节。另用同一 SHA256 的试包构建库运行 `ci/bloom_soak_test.py`，RESP2、RESP3 各 30 秒均通过。

**同版与跨版恢复**

- RESP2、RESP3 单层与六层分别核对。同版本 RESTORE、COPY、SCANDUMP 分块还原、MIGRATE 后 DUMP 一致。v1 与 v2 双向 RESTORE、首块 LOADCHUNK、MIGRATE 均拒绝，迁移失败保留源键，目标无残键。旧 RDB 冷启动记录版本告警，服务退出。
- 三主三从 Cluster 仅加载 Bloom，分别以 RESP2 和 RESP3 建容量 64、桶大小 4、扩层系数 2 的 CF。3,008 项含 NUL、空串、重复项，共六层。`WAIT 1` 后用 SETSLOT 和 MIGRATE 迁槽，再执行计划内 CLUSTER FAILOVER。逐步核对主从 DUMP 和 MEXISTS。切主后合法删除前 1,200 项并新增 1 项，主从 DUMP 一致，余项均可查。C2 的暂停后故障选主仍需独立验收。
- **旧纯命令 AOF 能启动但数据可能缺失。** 旧版重写后的 CF.LOADCHUNK 头被新版拒绝，Valkey 9.1.5 记录 CRITICAL 并继续启动，原键不存在。模块在恢复时额外提示重建，普通客户端误发旧头只返回错误。
- **未重写的 AOF 也不能跨版本使用。** 开启 appendonly、禁用 RDB 前导、appendfsync always。以 Q1 参数创建 `f`，执行 `CF.INSERTNX f ITEMS p:20261230:490 p:20261230:815`，再删 490。v1 插入回复 [1,0]，删除后 MEXISTS 为 [0,0]。v2 分别是 [1,1] 和 [0,1]。同版本回放 DUMP 一致，旧 AOF 用新版启动变为 [0,1]，新 AOF 用旧版启动变为 [0,0]。无标记命令流无法自动识别原指纹宽度。跨版本增量复制和迁槽同样不受支持，须按[离线重建步骤](../modules/gemini-bloom/README.md#rebuilding-cuckoo-filters)准备新环境。

**资源对照**　与上节 `fe560ef` 的 8 位库交错运行 5 轮，以下为中位数。[bloom_bench](../modules/gemini-bloom/tests/bloom_bench.cc) 的 CF 容量 262,144，桶大小 4，插入、命中、负查各 200,000 项，合法删除 100,000 项。独立 Valkey 进程以 Q1 初值（容量 131,072，插入 65,536 个 `p:j`）建一键，COPY 127 次放大内存差距，读取 INFO memory 和进程 VmHWM。

| 读数 | 8 位 | 16 位 |
|---|---:|---:|
| 插入 / 命中 / 负查 / 删除，百万次每秒 | 85.78 / 97.95 / 123.44 / 90.69 | 80.64 / 90.22 / 111.51 / 83.07 |
| 微基准负查命中数 | 4,735 | 15 |
| 单键 CF.INFO Size，字节 | 131,272 | 262,344 |
| 128 键进程 used_memory_peak，字节 | 18,014,184 | 34,791,784 |
| 128 键进程 VmHWM，KiB | 31,912 | 48,292 |

指纹区占用翻倍，算法微基准吞吐下降约 6%–10%。保留单层 1 GiB、整链 2 GiB 的字节上限，初始容量输入不超过 2^29，实际创建时按向上取整后的桶布局复核。未验 x86_64、接近内存上限的实际驻留、跨架构、全矩阵故障和长稳。试包与微基准不替代 E1–E4。

### JSON

[命令与模式](../modules/gemini-json/README.md) · [设计](../modules/gemini-json/DESIGN.md) · [测试](../modules/gemini-json/tests/) · [集群](../ci/json_cluster_test.py)

**已有证据。** [321 条固定输入](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/fixtures/json_commands.jsonl)在 RESP2 和 RESP3 分别检查返回、报错和最终文档。这批样本覆盖 ARRINDEX、DEL、GET、MSET、NUMINCRBY、SET 六类命令，其他命令还有独立的 Tcl 和 SDK 测试。[混合快照用例](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/modules/gemini-json/tests/tcl/json_test.tcl#L1623)已覆盖原生和 COMPAT 模式之间切换。

**集群差异。** 两次失败时三个分片的主从摘要校验和索引数量校验均已通过。I4 对比的是[客户端读数和测试模型](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/soak_full/verify/checkpoint.py#L538)。[集群写入负载](https://github.com/lostpigxx/gemini-module/blob/8e5f938b2a1f8bfd088a0799f02befaeb06efd9f/ci/soak_full/workload/json_wl.py#L96)在多步更新时使用非事务流水线，操作完成后才更新模型。需记录故障窗口内各条命令的回复、服务端实际写入顺序、槽归属及复制确认点，区分部分执行、重试、测试模型偏差和数据回退。现有证据不足以认定已确认写入丢失，也不能靠重跑通过消除此项。

| 编号 | 执行范围 | 交付与通过条件 |
|---|---|---|
| J1 | 公开命令与协议 | **源码单机双协议通过，成品待验。** 运行 [SDK](../ci/README.md#json-command-regression-cases)，按注册清单输出 [420 条固定输入](../ci/fixtures/json_commands.jsonl) 和客户端调用的覆盖表。24 条命令逐项核对成功、未匹配、错误和最终状态。检查新旧路径、正则子集、重复匹配、负索引、整数精度、浮点类型及[资源限制](../ci/json_limits.py)。 |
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

**Q1 阶段结果**　[参考负载](#q1-参考负载) · [五类精度预算](#q1-五类精度预算) · [故障与恢复预算](#q1-故障与恢复预算) · [单机抽查和 B2 复现](#q1-单机抽查)

## 进展记录

**2026-12-30 · J1 · `codex/j1-json-contract`**　基于 `823c405` 的九库 Release 构建，Linux ARM64、Valkey 9.1.5、redis-py 6.1.0。RESP2 和 RESP3 各通过 420 条固定输入（原 321 条及新增 99 条），24 条注册命令均覆盖，另记录各 19 次高层 SDK 调用。未匹配按命令约定检查，MERGE 缺失父路径应报错。深度 128、正则开销 512、求值 200 万步、50 万次匹配及回复字节边界通过。临时副本把正则数量上限由 4 降至 3 或把求值步数增加 1，测试均失败。另通过 206 项 Tcl 与 3 项 Cluster 路由和迁槽回归。未验独立成品、x86_64 或完整三拓扑矩阵，C2 仍阻塞，J2、J3 待执行。

**2026-12-29 · C1 · `codex/c1-outage-evidence`**　从 `72c508c` 开始复核 JSON I4、BF I8 与 CMS 下界，追加 Bitmap 同槽对照。Linux ARM64、Valkey 9.1.5、redis-py 6.1.0、RESP2，种子 `20261229`。九库原始场景本次通过，仅暂停对照第二次恢复出现 JSON 5/6。附加诊断捕获 CMS 216/219 和 HASH 13/14。三库单独加载都观测到换主前后状态差异，详见[复现及构建摘要](soak/outage-evidence.md)。未核验 x86_64、成品、落盘或历史逐笔归因。C2 须分别验证写入确认边界和回归。

**2026-12-29 · C1 · [#216](https://github.com/lostpigxx/gemini-module/pull/216) 复审**　同一 Linux ARM64 构建下，在实际 Valkey 连接上分别注入批末 `INFO` 超时与 `CLIENT ID` 断连。修复后两次 `json:gold:0` 根写各执行一次，服务端和模型版本均从 1 更新到 2，后续批次换连接读回，摘要一致。本次只验证可选诊断路径。单库对照中的换主回退仍由 C2 跟进。

**2026-12-30 · C2 · `codex/c2-failover-regression`**　从 `823c405` 验证分片恢复后的 JSON、BF、CMS、Bitmap 和原生 HASH。[Linux ARM64 结果、摘要和未验证项](#c2-分片恢复回归)。固定回归及误确认反例已验证，真实故障仍复现回退，三库 Cluster 继续阻塞。

**2026-12-30 · C2 · [#220 复审修复](https://github.com/lostpigxx/gemini-module/pull/220#issuecomment-8207474696)**　Linux ARM64、Valkey 9.1.5、redis-py 6.1.0，复用上文九库构建中的单库。基于 `77d4c4d` 的临时副本在三主三从 `json --no-promotion --wait` 的第 3 批只把 JSON.SET 值改为 `[`。旧版收到解析错误、INCR 3、WAIT 1，双端 JSON 2、计数 3，却确认到 3 并退出 0。修复后相同回复只确认到 2，保留拒绝原因并退出 1。反向让 INCR 参数错误时，JSON 3、计数 2。Bloom 同批返回 BF 新增、其 INCR 报错、CMS 9、其 INCR 3。这两组也停在前缀 2 并退出 1。正常对照 401 批全部确认。实测副本明确拒绝 WAIT，发生 CLUSTERDOWN 时主节点仍可返回 WAIT 1，均不能确认已被拒绝的写。合法重定向也不能掩盖非法 WAIT 值或其他 WAIT 错误。真实换主复验仍触发 JSON、BF、CMS、Bitmap 和原生 HASH 回退，三库 Cluster 继续阻塞。此阶段尚未重跑九库混合。

**2026-12-30 · C2 · #220 合并前复验**　临时合并主线 `4d7b6e2` 和 `fa6ec78`（树 `e67583b2da9d3951830276a6e0c871cef6a45b85`），复用 `4d7b6e2` 全新构建的九库 Release。Linux ARM64、2 CPU、3 GiB、Valkey 9.1.5、redis-py 6.1.0、RESP2，种子 `20261229`。[原始混合场景](soak/outage-evidence.md#环境和复现)通过一次（暂停 1 次）。仅暂停对照计划 5 次，第 3 次恢复后工作线程在仍存活的 `bf:vol:19` 上未命中 `item@19:v42`，测试失败。缺少逐命令确认证据，不能归因于 BF 算法。单库反例在第 3 批分别让 JSON.SET、INCR、CMS.INCRBY、BF.ADD 被拒，四次 WAIT 均返回 1，确认前缀均停在 2，探针均正确判为失败。三库 Cluster 继续阻塞，未验其他架构及成品。

按发生顺序追加。每行填入日期、任务编号与模块、PR 或提交、环境与产物摘要、结果、未验证项及下一步。验收报告按架构、拓扑、协议及数据结构给出明细。后续决策以最新记录为准。

2026-12-29，`codex/v1-module-versions` 的九库构建和运行时证据见 [V1 记录](#v1-独立版本与运行时身份)。

2026-12-30，V2，`codex/v2-module-packaging` 基于 `823c405`，在 Linux ARM64、Valkey 9.1.5、GNU 14.2.0、CMake 3.31.6 离线容器用基线 SHA 构建。库文件缺少执行位时 Valkey 拒绝加载，固定为 `0755` 后，三库分别从归档提取并单独加载通过。Bitmap、Bloom、JSON 归档 SHA256 前缀依次为 `54cbd5c57d75`、`fd12e9856a25`、`76f7c367a629`。错模块、错架构、篡改、夹带其他库、缺件、报告不符、非法标签及重复覆盖都被拒绝。只选 JSON 生成相同字节。临时移除归档摘要核验后，反例按预期失败。九库导出和 smoke 通过。尚未实测 x86_64、手动演练或成品生产矩阵。等待本 PR 原生双架构 CI，换提交后按新摘要重验。

| 日期 | 对象与范围 | 构建、环境与证据 | 结论与未验证项 | 下一步 |
|---|---|---|---|---|
| 2026-12-29 | 全部模块，首次评估 | [8e5f938 基线实测](#基线实测)，Linux ARM64，Valkey 9.1.5，另有[双架构 CI](https://github.com/lostpigxx/gemini-module/actions/runs/52428379369) | 已有源码构建测试，未验最终包、滚动升级和 24/72 小时长稳 | 先演练 Bitmap 独立包 |
| 2026-12-29 | Search，冷启动 | 148d352 ↔ 8e5f938，Linux ARM64，[复核方法](#复核方法) | 四次跨构建失败，当前格式策略允许该变化，尚无实际切回证据 | 演练 ON HASH 重建与切回 |
| 2026-12-29 | JSON、Bloom，Cluster | 8e5f938，Linux ARM64，种子 20261229，见 [JSON](#json) 和 [Bloom](#bloom) | 原始测试与附加诊断均出现差异，尚不能判定已确认写入丢失 | 补齐逐命令回复和复制证据 |
| 2026-12-29 | CRDT，评估后变更 | [68867b5 与评估快照的差异](https://github.com/lostpigxx/gemini-module/compare/8e5f938...68867b5) | 重构了 `Merge`、`ExtractDelta`、`CmdCompact` 并补充边界单测。仅核对变更，未在新提交重跑上述评估 | 在实际候选构建上复测收敛与恢复 |
| 2026-12-29 | 规划决策，取代原分阶段发布建议 | [规划基线 957e531](https://github.com/lostpigxx/gemini-module/commit/957e531a40bc1528b0b55a365db24cd83db013e0)，仅更新计划 | 三个模块独立直发 1.0.0，不发 RC。三种拓扑必验，Bloom 五类全部纳入。其他对象维持 unstable。尚未执行成品验收 | 启动 V1、C1、Q1 与模块专项，按任务编号追加记录 |
| 2026-12-29 | M1 Bitmap，命令、游标和覆盖写 | `codex/m1-bitmap-oracle`，基线 `72c508c` | 开始核对现有 SDK 和 Tcl 用例。尚未验证源码或成品 | 用独立集合在 RESP2 和 RESP3 下对照 ID 边界、分页和目标键副作用 |
| 2026-12-29 | M1 Bitmap，单机源码验证 | `72c508c`，Linux ARM64 Release，Valkey 9.1.5，redis-py 6.1.0，`gemini_bitmap.so` SHA-256 `7e334714baa0994dcde8e6745af5e8a74b314197f83d36cac39d029c1cb1a383` | 仅加载 Bitmap 及配合镜像内其余八库的 SDK 双协议均通过，Tcl 339 项通过。[三个反例](#bitmap)均被拦截。未验 x86_64、正式包、主从或 Cluster | 推进 M2，T1 就绪后对独立包重跑 M1 |
| 2026-12-30 | B2 Bloom CF，合法删除和导入续传 | [源码复测](#b2-cf-源码复测)，`gemini_bloom.so` SHA-256 `02cbff2d33a0fab873d0030f0499fd543d22707e8724a7caa6a3efe3738dc1f2` | 82 项 CTest、92 项 Tcl 通过，含 COPY、RDB、纯命令 AOF 和主从续传、最终层计数冲突清理。双协议 Q1 消除漏判，最大高估仍超标。未验 x86_64、成品和三拓扑完整矩阵 | 处理 COUNT 碰撞高估并按原预算复测，B2 保持阻塞 |
| 2026-12-30 | B2，`codex/b2-c2-analysis-fe560ef` | [计数碰撞对照](#b2-计数碰撞对照)，`fe560ef`，Linux ARM64 Release，Valkey 9.1.5，redis-py 6.1.0，Bloom SHA256 `a39d1c84467bbbfa3ae853044fcf7c1399191fcfb6293cb76c5e22a4bd599eab` | 双协议复现，v1 对不同输入可产生相同状态。新增 100 个种子中 6 个超标。未验新格式、成品和 x86_64 | 评估 16 位原型和资源成本，保留原门槛 |
| 2026-12-30 | B2，CF 16 位指纹及私有 v2 编码 | `codex/b2-cf-16bit`，本地源码 `6cf78a0`，[ARM64 复测与资源对照](#b2-16-位指纹复测) | 原 Q1 门槛和两对反例通过，最大高估 1。旧格式必须从源数据离线重建。指纹区占用翻倍。未做全部架构、三拓扑与长稳验收 | 复核业务内存和延迟预算，演练重建、回退，继续 B1、B3–B5 与 C2 |
