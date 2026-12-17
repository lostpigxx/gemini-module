# GitHub Actions 稳定性审查与修复 · 2026-12-16

基线为 [main 3843bbc](https://github.com/lostpigxx/gemini-module/commit/3843bbcb870e746ff6a7f9bf0bef9e1506870eb7)，
工作分支为 `codex/ci-stability`。范围包括两个工作流、公共运行器、八个模块的自动测试、三种引擎及跨引擎迁移。
提交后的 Actions 结果按 SHA 记录在 PR 讨论中。发版、合并均需单独操作。

## 结论与优先级

| 等级 | 问题与类别 | 证据及处理 |
| --- | --- | --- |
| P1 | Search 在集群提升后过早报告索引完成，产品缺陷 | Redis 强制提升 3 次均出现 0/70 且进度 100%。让 FT.INFO 覆盖排队和执行中的 JSON 恢复，核对每个分片及完整 ID 集合 |
| P1 | Queue 全量复制等待条件有误，测试缺陷 | 5 秒批处理延迟占用 6 秒预算，主库 online 可早于副本完成。单副本取消聚批，校验两端状态、复制历史、全同步次数和已应用偏移 |
| P1 | AOF 重写竞争及假成功，测试缺陷 | 开启 AOF 隐式重写与手动重写冲突。核对运行、排队与最终状态，验证活动文件、重启及摘要 |
| P1 | 测试未执行仍可能绿色，环境及运行器缺陷 | 旧 9.1 镜像实际跳过 mTLS。补齐依赖、强制执行，空 CTest、关闭 Python 断言、错误引擎或缺对照模块均失败 |
| P2 | 槽迁移未覆盖有效数据、后台异常被忽略 | 保留原 30 槽并增加带数据的槽，验证目标持有迁移键。检查负载实际执行、线程结束与持久化状态 |
| P2 | 端口竞态、孤儿进程、缓存争写 | 进程级端口锁、Linux 子进程回收和取消传播，Redis 模块缓存仅保留一个写入者 |
| P2 | Valkey 9.1 未纳入日常矩阵，发布构建并发无上限 | 新增 9.1.1 独立作业，保留 9.0.5。按 CPU 数编译，检查八个非空模块与三份归档 |

不能从历史日志推断永久丢失了 33 个文档，也不能据此判定 Queue 存在数据损坏。
两项历史失败都有可重现的机制及独立回归，原始执行的精确时序仍不可还原。

## 历史样本

按最近 12 个主线合并点及各自 PR 末次提交取 24 条 Actions 运行记录，另从近期非合并提交中找到
16 条 PR 运行（8 失败、2 取消、6 成功）。两组有交集，仅按 run ID 对照，不累加计算失败率。
作业列表可能只反映最近一次 attempt。单独检查了以下作业日志和既有讨论。

| 现象 | 样本与判断 |
| --- | --- |
| JSON 实键 300，索引命中不足 | [#97 的 230](https://github.com/lostpigxx/gemini-module/actions/runs/49274175334/job/151599883103)、[后续再现 230](https://github.com/lostpigxx/gemini-module/actions/runs/49524019938/job/152470740986)、[#111 的 267](https://github.com/lostpigxx/gemini-module/actions/runs/49753734841/job/153271263336)。既往偏移检查已合入，仍有失败 |
| Valkey 9.0.5 Queue PSYNC | [9670937](https://github.com/lostpigxx/gemini-module/actions/runs/49494801728/job/152370005185)、[06ab9a7](https://github.com/lostpigxx/gemini-module/actions/runs/49506926207/job/152411338734)、[#111](https://github.com/lostpigxx/gemini-module/actions/runs/49753734841/job/153271263226)。小批量 Tick 与短 TTL 去重在全量同步期间超时 |
| Queue AOF | [affb9fa](https://github.com/lostpigxx/gemini-module/actions/runs/49520400556/job/152458080362) 报重写已在运行。固定等待 200 ms 缺乏完成依据 |
| 确定性回归 | [Bitmap sanitizer](https://github.com/lostpigxx/gemini-module/actions/runs/49744563291/job/153240963979) 涉及栈地址的分配大小查询，[JSON 统计](https://github.com/lostpigxx/gemini-module/actions/runs/49691705292/job/153066799251) 涉及缺少 JSON 失败计数。分别已由 b40ba2b 和 997ca7a 处理，保留原检查 |
| 其他历史失败 | [旧 ASan 编译超时](https://github.com/lostpigxx/gemini-module/actions/runs/49225804246/job/151443600681) 已有构建优化。[CF 复制 EOF](https://github.com/lostpigxx/gemini-module/actions/runs/48542397242/job/149137596679) 日志不足以判定根因，现版有进程身份与 ACK 检查 |
| 取消与环境 | [main 3843bbc](https://github.com/lostpigxx/gemini-module/actions/runs/49758814557) 的 Redis 和 Valkey 运行时均通过，8 项成功，macOS Release 取消且无可用测试日志。[另一轮](https://github.com/lostpigxx/gemini-module/actions/runs/49278259586) macOS ASan 取消。不能据此归因于代码或确定 runner 短缺 |

## 故障切换与索引恢复

原脚本切换前只断言 HASH 300 条。30 个哈希标签对应的 JSON 键在三主分布为 160、70、70。
缺 70 与整个分片相符，缺 33 不能用同一解释直接推出。原始 SIGKILL 场景在本机未稳定复现缺失。

Redis Cluster 上副本通过模块调用读取 JSON 时可能受槽归属限制。角色变更事件可能早于槽归属生效。
现有逻辑延迟 50 ms 检查集群状态并重扫，期间单键处理也可能推进。旧 FT.INFO 只查看初始后台扫描。
在一次管线内执行 TAKEOVER、关闭该节点的分布式查询、读取本地 FT.INFO 和 FT.SEARCH，
旧版三次初值均为 0/70、indexing=0、percent_indexed=1.00。间隔采样曾见 60、58、63，
随后各自恢复到 70。这个实验隔离了本地索引状态，不依赖跨节点汇总。

- `search_keyspace.cc` 用弱引用关联实际索引对象，避免删除并重建同名索引继承旧定时器。
  在索引锁下更新恢复标记和扫描进度，完成或加载失败时清理。`search_index_cmds.cc` 通过原有
  FT.INFO 统计返回恢复状态，未更改持久化格式、查询路径或 RPC 编码。
- 标记仅覆盖集群恢复扫描。首版把独立实例的所有待处理键也视为扫描，三个引擎的
  `test_deferred_json_snapshot` 均发现语义退化。已收窄范围并补充 65 键回归，保留原断言。
- `linux_combined_chaos_test.py` 核对初始数据已复制到相同历史的副本。原 30 槽在此数据集上为空，
  再迁移一个非空槽，目标节点为 170 键。保留三主 BGSAVE、并发读写、SIGKILL、自动选主、
  HASH/JSON/Bloom 校验，追加独立强制提升。按节点 ID 对照槽、实键、局部文档、汇总与搜索结果。
- 只有明确报告 indexing=1 时才等待状态转换，上限 2 秒。首次空闲若不一致立即失败。
  同时检查通配查询、文本查询和全部文档 ID，防止缺失与重复互相抵消。
  恢复中 FT.SEARCH 仍可能读到部分结果，要求完整性的调用者应检查 FT.INFO。

## 主从同步和持久化

旧 Queue 脚本只检查主库 online，60 次间隔 100 ms。Valkey 9.0.5 默认无盘复制为聚批等待 5 秒。
本机旧脚本隔离 4/4 通过，一次请求在 09:09:14.139 到达，19.144 才启动快照，19.246 主库报上线。
另一次在第 4.4 秒暂停副本约 1.9 秒，旧断言通过，但从请求到副本完成超过 6 秒。
历史日志中副本 link=down、syncing=1，已收到 3537 和 3822 字节。无法从这些字段确认当时的调度压力。

- Queue、RateLimit 共用 `replication.tcl`。单副本显式启用无盘同步并将聚批延时设为 0。
  保留 6000/5000 ms 上限，要求主库 online、副本 link=up、同步结束、复制 ID 一致。
  Queue 四次全量同步逐次断言 sync_full，记录已读字节和阶段耗时，出错打印两端日志。
- 复测出现 +51 ms 主库已 online、副本仍在同步，约 +930 ms 才完成。比较摘要前检查 WAIT 的 ACK；
  Queue 还检查定时器与阻塞客户端写入的实际应用偏移，断言租约获得、到期及重新就绪。
  Search 过期删除后写入复制标记，检查副本收到标记。跨引擎测试增加 Queue 增量写入。
- `assert_aof.tcl` 和 `persistence.py` 核实重写已退出、未排队且最后状态成功，RDB 检查最后保存状态。
  Queue 先等待自动重写结束再发起显式重写，保留活动 manifest、分块数量、无旧 dump 重放和摘要比较。
  JSON、Search 的 BGSAVE 失败会中断测试。Graph、TimeSeries 不再吞掉重写错误。Search HA 将服务日志落盘，避免未读取的管道阻塞。

## 工作流与隔离

- `ci.yml` 在 main push、目标为 main 的 PR 及发版复用时运行。相同工作流和 ref 取消过期运行。
  最终共 9 项，包括 Linux x86 普通与 sanitizer、Linux arm64、AVX2、Redis 集成和 Soak、
  GCC 14 测试、Valkey 双版本运行时以及 macOS 一个作业中的两组测试。矩阵关闭 fail-fast，保留两个版本的失败证据。
- Redis 任务使用仓库内 7.2.11 和 RedisBloom 2.6.25，Actions 固定 redis-py 8.1.0。
  测试明确选择协议。Valkey 使用发行版客户端。各版本隔离 ccache，Redis 两任务共用的模块
  ccache 曾报占位冲突，现由集成任务写、Soak 只读。冷启动时依赖缓存仍可能重复构建。
- 子任务上限仍为 720 秒，Ubuntu x86 GTest 为 1200 秒。CTest 依可用内存及 CPU 限制在 1–4 路。
  运行时默认最多 6 路，集成完成后再执行 Soak。Actions 独立分配编译和运行时作业。
  本机 all 模式可能重叠编译与运行时，资源紧张时可分别使用 gtest 和 integration-and-soak。
- `cluster_helpers.py` 对客户端、总线与 RPC 端口成组探测，按进程持有文件区间锁。
  只协调使用该工具的同用户脚本。外部进程及普通单机临时端口仍有探测至绑定的窗口。
  `run_isolated.py` 在 Linux 以子进程收割器接管脱离会话的后代。取消时逐层传递信号，
  只处理本任务派生的进程。泄漏会使任务失败。失败日志输出到 Actions 并保留本地目录。
- `release.yml` 保留 tag 版本校验、完整 CI、三平台打包及仅标签可发布的权限边界。
  约束编译并发、检查每个模块非空，缺归档报错。发布与演练都要求三个可读归档并核验 SHA256。

## 验证记录

以下为 Apple Silicon 本机与隔离的 Linux arm64 容器结果。各套件分别计数，定向循环与全套运行分开统计。

| 验证 | 结果 |
| --- | --- |
| macOS arm64 普通、ASan+UBSan | 各 1228/1228。沿用 Homebrew GTest 的 detect_container_overflow=0 |
| Linux arm64 两套编译环境 | 各自普通、ASan+UBSan 均 1228/1228，Search executor、cluster_rpc 的 TSan 均通过 |
| 4 路并发，集成及轻量 Soak | Redis 46/46（204 秒），Valkey 9.0.5 为 42/42（182 秒），9.1.1 为 42/42（186 秒） |
| 6 路并发，集成及轻量 Soak | Redis 46/46（135 秒），Valkey 9.0.5 为 42/42（131 秒），9.1.1 为 42/42（136 秒）。每种引擎限制 4 个逻辑 CPU，使用 Actions 的 20–30 秒 Soak 配置 |
| 持久化错误处理收紧后另跑的 Soak | 3 种引擎各 13/13，共 39/39。最后一次修改只影响 Soak 脚本 |
| 六节点专项 | 三引擎各 3 轮，共 9/9。Redis 强制提升三次均捕获 0/170 且 indexing=1，两个 Valkey 初值均为 170/170 且仍报告恢复。全部完成后 ID 一致 |
| 同机资源竞争 | 每引擎限制 4 个逻辑 CPU，同时运行 3 组六节点 Chaos 和 1 组 Queue PSYNC。9/9 个集群、3/3 组复制通过。Valkey 9.1.1 一次已命中 300 条时仍有分片在恢复，21 ms 后观察到空闲 |
| Redis 两核压力 | 每轮同时运行 4 组六节点 Chaos，连续 3 轮共 12/12 通过。12 次强制提升均捕获 0/170 且 indexing=1，自动选主后均为 300/300 |
| 并发复制 | 每引擎每轮启动 3 组 Queue 和 1 组 RateLimit，4 轮。Queue 36/36、RateLimit 12/12 |
| 跨引擎 | Redis 7.2.11 到 Valkey 9.0.5 和 9.1.1 的八模块原地 RDB 升级、DEBUG DIGEST、全量及增量复制均通过 |
| Redis 大对象 | JSON 1000 万以上元素、Bitmap 1000 万以上值、TimeSeries 大量标签与规则、Graph 大 AOF 均通过 DUMP/RESTORE、RDB、PSYNC 和 AOF 回放 |
| 反向验证 | 临时将聚批延时设为 7 秒，第 6000 ms 正确失败并输出两端状态。禁用 Python 断言、无匹配 CTest、错误版本、缺依赖、非法并发与超时均失败 |
| 任务隔离 | 两进程共 54 个端口无重叠。泄漏独立会话子进程导致失败并回收。强制超时返回 124，取消主运行器返回 143，容器中无测试进程残留 |
| 工作流 | 两份 YAML 可解析，内嵌 shell 和 ci/*.sh 语法通过。macOS 和 Linux arm64 分别用八个实际模块执行打包步骤，两份归档各含八个 .so 并通过 SHA256 |

### GitHub Actions 首轮

[提交 950f20c 的第 114 次 CI](https://github.com/lostpigxx/gemini-module/actions/runs/49767319715)
10/10 通过。回读四个运行时作业的子任务输出，共 130/130，三种引擎都实际执行了集群 mTLS。

| 作业 | 日志证据 |
| --- | --- |
| [Redis 集成](https://github.com/lostpigxx/gemini-module/actions/runs/49767319715/job/153316921525) | 33/33。迁移 31 个槽后自动切换，三分片实键与文档均为 170、60、70，汇总与命中各 300。强制提升捕获 0/170、indexing=1，随后 ID 完整 |
| [Redis Soak](https://github.com/lostpigxx/gemini-module/actions/runs/49767319715/job/153316922237) | 13/13。与集成任务并行，本次未再出现共享模块缓存写入冲突 |
| [Valkey 9.0.5](https://github.com/lostpigxx/gemini-module/actions/runs/49767319715/job/153316922306) | 42/42。Queue 第 4 次全量同步 +101 ms 时主库 online，副本 link=down、syncing=1、收到 3825 字节，+1010 ms 才观察到 link=up、syncing=0 |
| [Valkey 9.1.1](https://github.com/lostpigxx/gemini-module/actions/runs/49767319715/job/153316922437) | 42/42。同一阶段 +102 ms 时主库 online，副本仍在同步，+1011 ms 观察到完成 |

Linux x86 两套普通及 ASan+UBSan、Linux arm64 Release、macOS arm64 普通及 ASan+UBSan 各 1228 项通过。
Linux 两组 TSan 通过，AVX2 选集 74/74。后续报告提交的独立运行结果见
[PR #112 讨论](https://github.com/lostpigxx/gemini-module/pull/112)，按提交分别核对。

### 第二轮与 macOS 调度

[报告提交 f0d7157 的第 115 次 CI](https://github.com/lostpigxx/gemini-module/actions/runs/49768484137)
再次 10/10 通过。运行时 130/130，Redis 仍观察到强制提升 0/170、indexing=1。
两个 Valkey 版本第四次同步均在 +101 ms 观察到主库 online、副本仍在同步，分别在 +1009 和 +1011 ms 观察到完成。

第二轮 macOS 普通构建排队数分钟。回查
[main 的 Release 作业](https://github.com/lostpigxx/gemini-module/actions/runs/49758814557/job/153288298082)
和[早先的 sanitizer 作业](https://github.com/lostpigxx/gemini-module/actions/runs/49278259586/job/151614038982)，
两次均在 15 分 1 秒后取消，runner 名称为空。GitHub 检查注释明确报告 macOS arm64 容量受限，托管节点未接单。
第 114 次 CI 两个 macOS 作业实际占用约 80 和 132 秒。

因此将两个 macOS 作业合并到一个 `macos-15` 节点，保留 15 分钟上限、两个构建目录、两次完整 CTest
和总计 1 GB 的缓存预算。普通构建或测试失败后仍执行 sanitizer，失败不会被覆盖。
这减少一次节点申请，仍受 GitHub 容量影响。核对时 main 没有按名称指定的必需检查。
最终工作流展开为 9 项，按两组 CTest 各自的用例计数复核，后续结果见 PR。

[提交 5c431a5 的第 116 次 CI](https://github.com/lostpigxx/gemini-module/actions/runs/49769871923)
9/9 通过，覆盖合并后的 macOS 作业。下列复审仍在该版本验证出可以绕过检查的故障。

## PR #112 独立复审后的修复

[复审记录和原始定位](https://github.com/lostpigxx/gemini-module/pull/112#issuecomment-7769865432)
以 `5c431a5` 为基线。本轮改动限于测试、运行器自检和文档。前文的产品修复沿用原有实现。

| 等级 | 旧版行为与复现 | 修复与反向验证 |
| --- | --- | --- |
| P1 | Bitmap 四个工作线程握手出错，主线程仍报告 0 次操作并通过 | 从连接创建开始捕获异常，检查每个线程的操作数。仅给工作线程返回错误协议，四个错误均带线程编号传回，进程退出 1 |
| P1 | Chaos 在三次读取成功后吞掉 225 次非暂态错误 | 只在注入故障至选举结束的流量窗口按读写角色识别预期异常。读请求的分片 RPC 错误还要匹配受影响节点。相同注入在第一个异常即停止流量，保留原始异常，退出 1 |
| P1 | Search 两个重写用例在移走整个 AOF 目录后仍能从独立 RDB 启动并通过 | 校验活动清单、非空且已更新的基文件及增量标记。关闭时禁用保存，隔离独立 RDB，显式启用 AOF。移走 AOF 后两例均报告缺失标记。宽文档确认 Search 强制使用 RDB 前导 |
| P2 | Queue 的 5 秒追平检查曾接受耗时 5062 ms 的有效偏移 | Queue、RateLimit 的 INFO、WAIT、半帧接收及成功判断共享截止时间。真实套接字停在不完整批量回复时，6 秒全同步检查在 6005 ms 报错。替身迟到的有效偏移在 5068 ms 被拒绝并输出双端状态 |
| P2 | JSON 大文档在自动重写未结束时再次触发重写 | 分别核对自动和显式重写的运行、排队及退出状态。400 个背景键、每键保存延迟 3000 微秒时，快照、两次重写及重启共 5399 ms。显式使用命令式 AOF，逐字比较恢复后的完整文档 |
| P2 | JSON Soak 指定 RESP3，RDB 重启后又使用 RESP2 | 初次连接及重启后都执行 HELLO 并校验结果。30 秒真实测试在两次首次 JSON.GET 前读取 CLIENT INFO，均为 resp=3。仅自动选择协议时允许对 NOPROTO 降级 |

### 重启与快照验证

- P1，Search 八处及 JSON 一处在 BGSAVE 后执行 SHUTDOWN SAVE，第二次快照可能覆盖待测文件。
  现在等待后台保存成功，删除内存中的当次标记，再用 NOSAVE 关闭。重启后必须找回标记及原业务数据。
  单独保留两模块 SHUTDOWN SAVE 覆盖。隔离 669 字节的 Search RDB 后，测试报告缺失 BGSAVE 标记。
  JSON 的万条记录用例原先只等待就删键，现在重启后完整比对。两千条记录用例补齐过滤及快照检查。
- P2，初次四并发验证中 Redis 7 的 Search 在 AOF 重启后收到 LOADING，后续检查连续失败。
  改为在原有 10 秒启动窗口内核对实际子进程 PID 和 INFO 的 loading 字段。
  Redis 7 慢加载试验设置 400 个背景键、`key-load-delay=4000`、`loading-process-events-interval-bytes=1024`，
  记录到 7 次 loading=1，完成后业务断言通过。运行器自检覆盖错误 PID、未加载完毕和半帧超时。
- 在改进探针的中间版本上，Valkey 9.0 的一次 Search 重启读取到异常 RESP 头，旧诊断只保留了载荷
  `2`。在 PID 校验加入前后各做 100 次保存、重启、读回，未复现该响应，来源未确定。
  目前遇到异常帧仍直接失败，并记录探针地址、预期 PID、前 64 字节的十六进制值和服务日志。
  在 Valkey 9.0 容器用回环套接字注入意外的 RESP 数组，确认报错中包含地址、预期 PID 和原始帧。

### 本轮验证范围

- 三个离线容器使用各自引擎及重新构建的八个模块。每个引擎的 Search Tcl 438/438、
  JSON Tcl 185/185、运行器自检 7/7。六项复审的注入实验在 Redis 7.2.11 上完成。
- 另在真实六节点选举窗口内，仅在 SIGKILL 发出后向后台读取注入一次 WRONGTYPE。
  此时已完成 465 次读、197 次写。脚本报告原始错误、暂态计数为 0，以状态 1 退出。
- 复审修复期间进行两组额外并发压力测试。每组每种引擎限制到两个核心，连续三轮同时执行两份
  Chaos、两份 Queue 和一份 RateLimit。合计 Chaos 36/36，JSON 均为 300/300，Queue 36/36，
  RateLimit 18/18。未延长复制时限，未对失败用例自动重跑。两次中间版本的启动失败单独记录在上节。
- 最终脚本每种引擎固定四个 CPU 核心，分别运行四并发和六并发。逐项比对两轮任务名，
  均为 130/130，无重复、跳过或泄漏。Redis 两轮强制提升均捕获 0/170、indexing=1，恢复后 ID 完整。

| 引擎 | 四并发 | 六并发 | Queue 第四次全量同步完成时间（毫秒） |
| --- | --- | --- | --- |
| Redis 7.2.11 | 46/46，192 秒 | 46/46，132 秒 | 51、54 |
| Valkey 9.0.5 | 42/42，179 秒 | 42/42，129 秒 | 1036、1036 |
| Valkey 9.1.1 | 42/42，179 秒 | 42/42，135 秒 | 992、1034 |

## 2026-12-17 第二次独立复审后的修复

[第二次复审](https://github.com/lostpigxx/gemini-module/pull/112#issuecomment-7790769078)
针对 `af0e7ff`。该提交的 [Actions #117](https://github.com/lostpigxx/gemini-module/actions/runs/49801432908)
九项均通过，但故障注入显示四条路径仍能误报成功。本轮修改限于测试和文档。

| 等级 | 原因 | 修复和反向验证 |
| --- | --- | --- |
| P1 | Chaos 写入按异常类型放行，切换前有成功写入即可通过 | 记下请求前的目标端口，核对选举窗口、原槽归属、受影响节点和异常。MOVED 还需匹配槽和新端口。三个引擎分别在真实 SIGKILL 后向存活主分片的 HSET 注入超时和 READONLY，六次均在首次错误退出 1，保留键、槽、目标和异常 |
| P2 | Search 和 JSON 核验 IPv4 后另连 localhost，可能落在同端口 IPv6 监听器上 | 初次启动、重启和辅助客户端都复用核验 PID 和 loading 的 IPv4 连接。三引擎各在初始、RDB、AOF 阶段保留同端口 IPv6 监听，九次均连接到预期 PID |
| P2 | 仅靠连接 EOF 无法区分关机和崩溃 | 用阻塞管道持有前台子进程，SHUTDOWN 检查空 EOF，再等待退出状态。三个引擎都拒绝 SIGKILL 和退出码 13，启动失败后未残留子进程 |
| P2 | Tcl 和 Python 持久化检查能在截止后接受成功回复 | Tcl 用同一截止时间读取完整 RESP 帧、等待和判定。Python 用单调时钟，定时中断阻塞读取，返回前回收定时线程并复核时间。真实 CLIENT PAUSE 3400 ALL 下原 3000 毫秒预算在 3409 毫秒误通过，修复后三个引擎分别在 3000、3001、3000 毫秒报超时 |

原有故障切换后 HASH 和 JSON 一致性检查仍先执行。随后使用原集群客户端向三个主节点各写一条新数据，
并分别经集群和槽所有者读回。每个引擎限制两个核心，三轮各并行两套六节点 Chaos，18/18 通过，
每次 JSON 均为 300/300，选举后 54 次新写入均读回。注入在客户端执行，未观察到真实产品丢写。

### 首轮四并发发现的另外两处竞争

- P2，Redis 7 的 DDL 超时用例预期 prepare 失败，却收到本地提交后缺少确认的错误。
  发送 SIGSTOP 后立刻发请求，不能保证目标进程已经暂停。人为延迟信号 0.3 毫秒复现了提交超时，
  三节点字典都出现了新词。现用 waitpid 确认停止信号，再开始请求和恢复计时，异常时仍恢复进程。
  三种引擎分别延迟 0、0.3、1、5、10、50 毫秒，保留原 100 毫秒配置，18 次均触发预期的 prepare 超时，
  字典和 schema epoch 保持不变。受控实验可重现相同现象，首次失败时的信号投递时间未知。
- P2，Valkey 9.1.1 Bitmap RESP2 最终 SAVE 后的 BGREWRITEAOF 与自动重写冲突。
  在三引擎的 RESP2、RESP3 下调低自动重写的最小文件大小，六组均重现旧命令报重写已在运行。
  现在只在等待已有任务结束及提交显式任务期间暂停按大小触发的重写，提交后立即恢复原百分比。
  六组均完成交接并恢复配置。保留负载期间的自动重写、手动保存、重写、重启和摘要校验。

### 最终三引擎验证

- 离线 Linux arm64 环境重新构建八个模块。Valkey 9.1.1 在临时容器中从 9.0 环境补齐匹配的
  OpenSSL 库、头文件、命令和配置，实际执行 mTLS。三种引擎的普通、ASan/UBSan 各 1228/1228，
  Search 并发 TSan 均通过。最初在执行期间修改了挂载的脚本，Redis 的汇总步骤发生 shell 解析错误，
  该轮未计入结果。固定脚本副本并核对内容后，重新运行了三个引擎的完整 GTest 阶段。
- 每个引擎的运行器自检 13/13，包含半帧、迟到的成功回复、存活分片错误、错误读回、延迟暂停及自动重写交接。
  新增真实子进程测试 `ci/restart_test.tcl`，也在 macOS Redis 7.2.11 下通过。
- 每个引擎固定四个 CPU 核心，完整集成与 Soak 两轮分别通过 133/133。逐项核对两轮任务名一致，
  各引擎含 13 个 Soak，未见跳过、重复或进程泄漏。六次选举后均核对 JSON 300/300 和三个主分片的新写入。

| 引擎 | 四并发 | 六并发 | Queue 第四次全量同步完成时间（毫秒） |
| --- | --- | --- | --- |
| Redis 7.2.11 | 47/47，191 秒 | 47/47，136 秒 | 50、50 |
| Valkey 9.0.5 | 43/43，184 秒 | 43/43，129 秒 | 1034、1028 |
| Valkey 9.1.1 | 43/43，178 秒 | 43/43，134 秒 | 1036、1034 |

## 2026-12-17 第三次独立复审后的修复

基线 `a865d5c` 的 [Actions #118](https://github.com/lostpigxx/gemini-module/actions/runs/49947116733)
最终 9/9。首次 macOS 作业因托管容量不足未接单，只重新调度了未执行的作业。
[第三次复审](https://github.com/lostpigxx/gemini-module/pull/112#issuecomment-7791761215)
用反向实验发现五个测试缺口。本次修复限于测试及文档，保留业务数据、回放来源和时间限制的检查。

| 等级 | 复审证据 | 本次修复与自动回归 |
| --- | --- | --- |
| P1 | JSON 两次 AOF 重启仍为同一 PID。Search Phase 62 新进程绑定失败，仍在旧进程上比较 KNN | Search 和 JSON 的主实例、独立实例与副本都按端口管理进程句柄和已核验连接。先等旧进程正常退出，再按原参数启动，核对新 PID 和加载状态。生命周期测试覆盖端口占用、多实例并存、独立 RDB 和 AOF 重启、连接丢失 |
| P2 | Chaos 在槽 6010 或 7535 持续写失败时，只验证其他种子槽 | 写线程记录每个放行过异常的槽和首个键。保留每个主节点的新写入，再逐槽使用同一哈希标签的新键，经原客户端和实际所有者读回。自检覆盖重复错误、多个槽和仅最后一个槽仍不可用 |
| P2 | 关机连接收到空 EOF 后阻塞在管道关闭，另一个客户端在 11 秒后关机仍被判成功 | 套接字与进程退出共享 10 秒。Linux 读取自有子进程状态，macOS 使用 ps。正常退出后通过管道回收并检查退出码，超时终止自有子进程并报告 PID、端口和日志。测试断开关机连接，验证短预算下回收且主实例仍可用 |
| P2 | JSON 独立 AOF 只数轮询次数，阻塞的 INFO 在 6656 毫秒后仍被接受 | 读取初始计数、显式 BGREWRITEAOF、完整回复及最终检查共享截止时间。验证重写次数增长、无排队、已结束、状态成功和活动命令式基文件。回归分别拒绝计数不变、超时才返回的有效计数 |
| P3 | Search Soak 对缓冲读的长度和结尾未做检查，截断的 INFO 可被判成功 | 严格核对 RESP 行、正文长度和 CRLF。套接字回归覆盖头部截断、正文不足、尾部缺失或损坏及完整回复 |

### 故障注入与对照

- 在 Redis 7.2.11、Valkey 9.0.5、9.1.1 的临时 Tcl 副本中，分别在 JSON 增量 AOF、
  重写 AOF 和 Search HNSW RDB 关机前断开目标客户端。另在 JSON 显式重写后执行
  `CLIENT PAUSE 6600 ALL`。每轮共 12 组，各自仅目标测试失败，退出码均为 1，无遗留进程。
  第一轮超时后清理尝试复用已关闭的连接，产生额外日志。改为通过进程句柄直接回收，第二轮不再出现该日志。
  最终三个引擎分别在 6001、6002、6003 毫秒拒绝迟到的 INFO。正常对照每个引擎 JSON 185/185、Search 438/438。
- 三个引擎在真实六节点选举期间，仅对发生切换的某个槽注入客户端 HSET 超时或 READONLY。
  六轮持续故障中，每主种子探针均通过，新增同槽检查均报错退出。三轮单次错误均在原槽写入和读回后通过。
  对照组另向存活主分片注入同样两类错误，共六轮，均在首次异常退出。
  客户端注入验证了判定逻辑，不能推断服务端发生了丢写。
- 声明 999 字节、实际只发 53 字节有效状态再关闭写端，Search 缓冲客户端立即报告 EOF。
  保持连接但不发剩余数据时，150 毫秒预算到期报错。错误终止符被拒绝，完整帧正常通过。
- 三个离线 Linux arm64 容器从源码构建八个模块，9.1 按下节所述补齐本地 OpenSSL。
  普通和 ASan/UBSan 每个引擎各 1228/1228，并发 TSan 全部通过。每种环境运行器自检 15/15。
  每个引擎另连续三次通过生命周期测试，macOS Redis 7.2.11 也通过了 Tcl 截止时间与生命周期测试。

### 完整运行时矩阵

每个引擎固定四个 CPU 核心，四并发与六并发各 133/133，两轮逐项比对任务名一致，均含 39 项 Soak，
无跳过、重复或进程泄漏。六次切换均验证 JSON 300/300、每主新写入和双路读回。
其中五次自然观察到暂态写错误，受影响槽的额外验证均通过。下表的两组数值依次对应四并发和六并发。

| 引擎 | 四并发 | 六并发 | Queue 第四次全量同步完成时间（毫秒） | 额外验证的写入槽 |
| --- | --- | --- | --- | --- |
| Redis 7.2.11 | 47/47，191 秒 | 47/47，138 秒 | 52、51 | 无、6142 |
| Valkey 9.0.5 | 43/43，182 秒 | 43/43，127 秒 | 1032、1029 | 6142、6010 |
| Valkey 9.1.1 | 43/43，184 秒 | 43/43，127 秒 | 987、1032 | 7271、6010 |

## 2026-12-17 第四次独立复审后的修复

[复审记录](https://github.com/lostpigxx/gemini-module/pull/112#issuecomment-7792599344)对应 `e25dbb9`。
六项都涉及测试的隔离、判定或时序。本轮修改测试和运行器，未改模块的 C++ 实现。

| 等级 | 原因和影响 | 修改与回归 |
| --- | --- | --- |
| P1 | 选端口后另一进程可先绑定。TCP 或 PING 成功会把别的服务当成新实例，导致误写、误关机或虚假的恢复成功。 | 七个自建客户端共用 `SoakServer`，在主连接、工作线程及重启连接核对进程存活、PID、加载状态和 PING，复用该连接。Bloom 在 redis-py 的单连接上检查 PID 和就绪状态，并禁止透明重连。 |
| P2 | SAVE 成功后丢弃进程退出码，SIGKILL 也能进入重载验证。 | 启动下一代实例和报告成功前检查进程存活及正常退出。SHUTDOWN 要求空 EOF，超时或异常时回收自有进程并输出诊断。 |
| P2 | 两处 Chaos 只在忙碌分支检查耗时，迟到的空闲结果仍能通过。 | 强制提升和集群汇总分别执行两秒上限，覆盖首个请求和阻塞读取。每次 FT.INFO 返回及离开检查前核对单调时钟，保留空闲时的精确计数和 ID 校验。 |
| P2 | Bloom 在命令返回后才开始计时，增量 AOF 足以让回放通过。原有 CMS 和 Top-K 大对象也未越过 32 MiB。 | 共用 `RewriteAof`，计数、命令、完成状态共用原预算。按 manifest 解析活动基文件中的真实 RESP 记录，跳过二进制正文。三个用例均验证单块，CMS 和 Top-K 使用约 34 MB 的对象，另验元数据与至少两个数据块及连续偏移，然后执行原回放断言。 |
| P3 | 断连注入和 EOF 读取争用 150 ms，调度延迟会改变失败阶段。 | 先断开真实连接并读实际 EOF。仅在等待退出时控制时钟，核对 PID、同一截止时间、实际超时阶段和进程清理，保留两秒外层检查。 |
| P3 | Python 的整数转换接受空白、符号和下划线，部分解析器未核对尾部或 RESP3 格式标记。 | 七个客户端共用长度和正文校验。用 socketpair 向每个客户端各发送两种正常帧及八种非法帧，检查持久化等待的最终判定。 |

### 故障注入和正常对照

- 三引擎分别通过运行器 19/19、真实进程回归 5/5。JSON、Search 均在端口被抢占时拒绝继续，
  原进程存活且仅有未经改写的哨兵键。对 SAVE 成功的进程注入 SIGKILL，确认退出码为 -9 且没有启动第二个实例。
  另在关机阶段注入异常退出和 SIGSTOP，核对异常及回收。macOS Redis 7.2.11 也通过五项进程回归。
- 补充的端口替换实验发现，redis-py 6.1.0 和 8.2.0 的单连接配置仍会重建套接字。
  旧进程正常退出后在同一端口启动自有替代实例，三个引擎都收到了原客户端的写入。
  加入重连回调，在发送业务命令前断开并报错。复测三个替代实例均保持空库，常规 RESP2、RESP3 写入仍通过。
- 六节点强制提升后对新主、自动切换后对协调节点分别执行 `CLIENT PAUSE 2100 ALL`。
  三个引擎各两条路径，连续两轮共 12 次均因超时退出，耗时 2.000 至 2.005 秒。另用可控时钟验证先忙后闲的迟到回复，
  验证阻塞读取能被中断。暂停影响回复时间，不能据此推断真实建索引耗时。
- 每个引擎对 CMS、Top-K、T-Digest 的临时测试副本分别用 PING 替换重写、改错预期 LOADCHUNK 名称，
  再在 CMS 重写前执行 `CLIENT PAUSE 5400 ALL`。首次超时暴露出连接关闭后遗留进程，改为持有并回收子进程。
  最终 21/21 在目标断言处失败，外层未再发现泄漏。正常对照在三引擎和 macOS 分别通过 43/43、38/38、60/60。
- 在断连与 EOF 读取之间分别插入 0、100、175、300 毫秒延迟。三引擎共 12/12 均命中等待退出阶段，
  原主服务可用，故障实例已回收。macOS 也通过 Tcl 生命周期测试。

### 六并发额外发现的 Bloom 启动竞争（P2）

在上述修复的中间版本，四并发通过后，六并发的 Redis 7.2.11 BF 用例出现 190 通过、1 失败。
启用 RDB 前导的 AOF 重启后，检查未完成导入的命令收到了 `LOADING Redis is loading the dataset in memory`。
当时两个启动入口只核对 `INFO server` 中的进程号，而服务在加载期间已可以回复 INFO。

向独立快照写入 500 个普通键和一个 Bloom 键，使用 `--key-load-delay 1000` 和
`--loading-process-events-interval-bytes 1024` 在装载过程中处理请求。命令行与配置文件两种方式在三个引擎上
共六次都提前返回，第一次 BF.EXISTS 均报 LOADING，等到空闲后均返回 1。两个入口现共用
`WaitForServer`，沿用十秒预算，核对同一进程和 `loading=0`。六次注入的首次读取均成功。
新增回归直接断言第一次 BF.EXISTS 及 DBSIZE=501，BF 的显式 AOF 重写还核对计数和实际基文件格式。
三个引擎的 BF 独立套件各连续两次通过 192/192，macOS 通过 192/192。

### 三引擎验证

本机 Linux arm64 从源码编译八个模块，普通和 ASan+UBSan 各引擎均为 1228/1228，
Search 两组 TSan 测试均通过。Valkey 9.1 临时容器内离线补齐 OpenSSL 3.5.10 后验证 mTLS。
每个引擎固定四核，按 CI 时长分别运行四并发和六并发。两轮逐项对照上一版 133 个任务，
每个引擎新增一项进程回归，每轮 136/136，含 39 项 Soak。无跳过、重复任务或遗留进程。
六次切换均通过 JSON 300/300、三主写入及双路读回。两组数字依次对应四并发和六并发。

| 引擎 | 四并发 | 六并发 | Queue 第四次全量同步完成时间（毫秒） | 额外验证的写入槽 |
| --- | --- | --- | --- | --- |
| Redis 7.2.11 | 48/48，195 秒 | 48/48，135 秒 | 51、51 | 无、无 |
| Valkey 9.0.5 | 44/44，178 秒 | 44/44，129 秒 | 983、980 | 7535、7271 |
| Valkey 9.1.1 | 44/44，179 秒 | 44/44，130 秒 | 1037、1031 | 6010、6142 |

## 2026-12-17 第五次独立复审后的修复

[复审记录](https://github.com/lostpigxx/gemini-module/pull/112#issuecomment-7793681149)对应 `c409ad6`。
本轮修复一项 P1、五项 P2、两项 P3，涉及测试隔离、结果判定和错误处理。模块 C++ 代码未变。
原来的两秒索引恢复检查、复制条件、AOF 预算和各模块压力时长均保留。

### 根因与修复

| 等级 | 复审项 | 根因及处理 |
| --- | --- | --- |
| P1 | 1. 集群写到占用端口的实例 | 端口锁只约束合作脚本，PING 无法证明进程归属。分槽前在实际连接上检查 PID、加载状态和子进程存活。连接池每次重连都要验证。意外退出或清理失败使任务失败 |
| P2 | 2. BF 重写超时引发级联失败 | 超时会关闭全局连接。两种 preamble 各在独立目录和受管进程中重写、重启并验证部分导入，异常时回收子进程，主连接可继续使用 |
| P2 | 3. Bloom 慢加载遗留进程 | 直接启动和配置文件启动都先保留前台子进程管道。探测失败时按句柄终止、等待退出，禁止通过未验证的端口关机 |
| P2 | 4. Queue、RateLimit 吞错 | 限定租约操作、精确错误和最早到期时间。续期更新到期时间。检查 Queue 入队、出队、ACK、NACK、续期和 DAG 均有成功记录，RateLimit 必须成功续期 |
| P2 | 5. AOF 旧成功状态掩盖空操作 | Queue、Graph、TimeSeries、RateLimit、Bitmap 在同一预算内等待空闲、记录基线、检查启动回复、确认重写次数恰加一且状态正常。显式重写期间短暂禁止自动重写，成功恢复设置，失败销毁实例 |
| P2 | 6. 内存原值掩盖未回放 | CMS、Top-K、T-Digest 保留活动基文件和分块检查，检查 DEBUG LOADAOF 返回 OK，再由新 PID 加载同一目录并核对数据 |
| P3 | 7. 分段回复不断重置超时 | 主线程启动使用独立总期限，覆盖建立连接、Bitmap HELLO、INFO 和 PING。超时后释放计时器、回收进程 |
| P3 | 8. Tcl 接受非法 INFO 长度 | 按 ASCII 十进制格式解析。拒绝符号、空白、十六进制、前导零、下划线和负长度，保留合法帧对照 |

`ci/cluster_servers.py` 用于 Search 集群 Soak、综合集群、mTLS 三节点及六节点 Chaos 的 redis-py 连接。
受限 ACL 用户在校验之后再认证，显式重启更换登记的子进程。其余六个模块的三节点脚本由
`ci/soak_server.py` 保留已经校验的原连接。第五轮六节点建群仍执行 `redis-cli --cluster create`，
该命令及服务器间的 MIGRATE 不经过 Python 连接池。这两处间隙已在第六轮处理。
PID 校验用于防止测试误连，不提供对恶意伪造 INFO 回复的防护。

### 故障注入与对照

每个 Linux 引擎运行 21 项运行器检查和 8 项真实进程回归。另在临时脚本副本重放复审中的故障。
所有端口冲突、替代实例和信号均针对本次测试创建的进程。

- 自建空集群节点抢占第一个端口。Search 集群 Soak 在分槽前失败，原节点仍为 0 键、0 槽、1 个已知节点。
  杀掉原进程并在同一端口启动新实例后，直连池和集群池均拒绝写入，清理报告原 PID 被杀，另一个子进程正常退出。
- 505 键 RDB，`--key-load-delay 21000 --loading-process-events-interval-bytes 1024`。
  每个引擎两个入口共六次，10002 至 10006 毫秒超时，返回时旧 PID 均已消失。
  在 BF 无 RDB 前导的重写前注入 `CLIENT PAUSE 15400 ALL`，保留 15 秒预算。
  三个引擎各 193 项通过、1 项目标失败、0 跳过，无后续失效连接或进程泄漏。正常 BF 为 194/194。
- 将五个 Python 客户端发出的 BGREWRITEAOF 换成 PING，15/15 检出 PONG。
  另验证不变、跳增、非法计数和子进程错误。分别用 PING 替换三个 Bloom 套件的显式重写、
  DEBUG LOADAOF 和进程重启，27/27 各仅对应测试失败。正常 CMS、Top-K、T-Digest 为 43、38、60 项全过。
- 各引擎分别对 Q.ACK、Q.NACK、Q.RENEW、RL.RENEW 替换为不存在的命令，或在到期前注入
  对应模块的租约失效错误。24/24 均报告目标错误。正常压力测试仍允许到期后出现的已知竞争。
- 在 200 毫秒预算下每 75 毫秒发 5 字节 INFO，或延迟 HELLO 700 毫秒。
  JSON、Search 和 Bitmap 共 9 次在 201 至 205 毫秒内终止并回收。向 Tcl 注入有合法内容和递增计数、
  长度带加号、空格或十六进制的帧，均在长度检查处失败。合法帧正常完成。
- macOS Redis 7.2.11、redis-py 7.0.1 独立构建五个相关模块。8 项进程回归、Tcl 复制协议、
  Bloom 五套共 427 项、10 秒 Search 集群压力测试均通过，执行 81017 次操作，确有带数据迁移。

### 完整验证与环境差异

三个 Linux arm64 环境从源码编译八个模块。普通和 ASan+UBSan 分别为每引擎 1228/1228，
Search 执行器和 RPC 的 TSan 通过。Redis 初始镜像的 GCC 11 TSan 在初始化时调用
`personality(ADDR_NO_RANDOMIZE)` 失败，尚未执行测试。保留该失败，在相同隔离策略的另一离线镜像
用 `TSAN_CXX=g++-13` 完成验证。两个 Valkey 环境使用 GCC 14。
Valkey 9.1 本地镜像缺 OpenSSL，在临时容器离线补齐匹配的 3.5.10 后运行 mTLS。

每个引擎固定四个逻辑 CPU。以 `c409ad6` 运行时任务名逐一对照，两轮各 136/136，含 39 项 Soak，
没有重复、跳过或运行器报告的遗留进程。每轮每引擎验证 JSON 300/300、三个主节点的写入和双路读回。
表中两组数据按四并发、六并发顺序排列。

| 引擎 | 四并发 | 六并发 | Queue 第四次全量同步完成时间（毫秒） | 额外验证的写入槽 |
| --- | --- | --- | --- | --- |
| Redis 7.2.11 | 48/48，200 秒 | 48/48，136 秒 | 51、51 | 无、无 |
| Valkey 9.0.5 | 44/44，185 秒 | 44/44，131 秒 | 1033、1035 | 7659、10009 |
| Valkey 9.1.1 | 44/44，181 秒 | 44/44，129 秒 | 984、986 | 7659、7659 |

Redis 本地两轮使用 redis-py 8.2.0，Valkey 使用 6.1.0。另在 Redis 初始镜像用 Actions 固定的
redis-py 8.1.0 补跑六并发全套运行时测试，138 秒 48/48，第四次同步 51 毫秒，额外验证槽 10141。
本轮数据不能估算长期失败率，也不覆盖 #108 提到的队列键重建后旧租约误确认、交错分块导入等产品问题。

## 2026-12-17 第六次独立复审后的修复

对照 [6331881 的八项发现](https://github.com/lostpigxx/gemini-module/pull/112#issuecomment-7798341743)。
本轮修改 CI 夹具、断言、回归用例和文档，未修改八个模块的产品实现。P1 影响其他实例的隔离，
P2 可导致错误通过，P3 会拖长失败反馈。保持工作负载、启动与故障切换预算和既有数据断言。

### 进程归属与集群通信

1. **P1，六节点建群。** `redis-cli --cluster create` 按端口重连，绕过已验证的连接。
   改为通过受检连接先读六个不同的 MYID，再分配全部槽、MEET、核对每个节点所见的成员集合并配置三个副本。
   保留复制偏移、自动选主、并发写入、强制接管与索引恢复检查。
   复测中在 MEET 前替换目标，还发现服务器会主动连接默认总线。只改管理连接时，替代节点在约 900 毫秒内
   从 0 槽、1 个已知节点变为 5461 槽、2 个节点。现在按客户端端口 p 加锁，成组探测 p、p+10000、
   p+15000、p+20000，节点与 MEET 显式使用 p+15000 测试总线。
2. **P1，原生迁移。** MIGRATE 在源端自行打开到目标的连接。新增 `ci/cluster_migration.py`，
   先在目标套接字上读取 INFO 核验子进程存活、PID 和 loading。源端仍执行原生 MIGRATE，
   单次本机中继将引擎间的二进制流转发至该套接字。命令结束前保留监听地址，连接断开后拒绝内部重连。
   三节点、六节点和 Search 集群 Soak 共用该路径。回归覆盖二进制迁移、验证后替换目标、
   替代节点无写入、源键原值仍可读和清理阶段报告异常退出。

### 测试结果与截止时间

| 等级 | 复审项 | 修复与回归 |
| --- | --- | --- |
| P2 | 3. 新进程重载掩盖同进程回放错误 | CMS、Top-K、T-Digest 在 DEBUG LOADAOF 后立即核对数据，新 PID 从同一目录启动后再核对一遍。另补 BF 两种 preamble 的 manifest 活动基文件换代检查 |
| P2 | 4. 任意正数被认作续期成功 | Queue 和 RateLimit 要求整数毫秒时间位于请求发出至收到回复的时间区间加 TTL 之内，再更新租约。覆盖布尔值、相对值、区间内外和两个端点 |
| P2 | 5. DAG、结算和释放接受无关回复 | 核对子任务 ID、去重和状态，校验 settled 和 status。只有过了最早到期时间才允许过期或找不到租约，分别要求每种操作确有成功 |
| P2 | 6. 旧快照状态替代本次保存结果 | JSON、Search、Bitmap、TimeSeries 核对 BGSAVE 启动回复、子进程成功和 rdb_saves 恰好增加一次。异步路径在下一次维护或最终 SAVE 前收尾，保留写入并发。覆盖计数不变、多增、非法格式和子进程失败 |
| P2 | 7. 单次跨节点 DEL 失败被忽略 | FT.CURSOR DEL 必须返回 OK，再从原节点 READ 并确认 cursor not found。其余异常、仍可读取和零次有效删除都失败 |
| P3 | 8. 启动超时被客户端当作传输故障重试 | 在信号处理器抛出独立异常，退出客户端调用后才转换为 TimeoutError。保留单调时钟复核和原预算，回归检查传输层无法拦截该异常 |

### 故障注入与压力复测

所有故障仅作用于本轮创建的临时进程、套接字和脚本副本。下列次数是独立实验，未计入完整矩阵。
仓库内由 `ci/runner_test.py`、`ci/soak_server_test.py` 和 Bloom Tcl 套件持续检查关键路径。

- 三个引擎和另一组 Redis 客户端环境分两轮验证。在取得节点连接后、发送 MEET 前分别替换节点。16/16 次替代节点保持
  0 槽、1 个已知节点、0 键。原生 MIGRATE 发送前替换目标，8/8 次替代实例为空且源键值不变。
  每组只把第一次 FT.CURSOR DEL 改为不存在的命令，8/8 次当场报告错误。
- 慢握手下，redis-py 8.1.0 的 4 秒启动预算原耗时 21.704 秒。修复后两轮八次为 4.001 至 4.006 秒。
  真节点 CLIENT PAUSE 1300 毫秒，250 毫秒预算下十六次耗时 252 至 258 毫秒。
  四个环境最终均通过运行器自检 26/26、真实进程回归 10/10。
- 三引擎分别在三种结构的同进程回放后和重启后装载空快照，18/18 次被检出。BF 的 preamble=yes
  整段重写调用替换为 PING，3/3 次由活动基文件检查发现。正常五套 Bloom Tcl 每个引擎共 427 项。
- 两种 RENEW 改用 EXISTS 返回 1，DAG 子任务入队、SETTLE 和 RELEASE 各改用 PING，15/15 次被检出。
  四种 BGSAVE 各注入 PONG 或伪造启动成功且不执行保存，24/24 次分别因回复错误或计数未增加而失败。
- 每个引擎固定四个逻辑 CPU，同时运行三套六节点 Chaos 和一套 Queue PSYNC。九次故障切换后
  JSON 搜索和 Bloom 均为 300/300，三个引擎第四次全量同步分别为 52、992、990 毫秒。
- macOS Redis 7.2.11、redis-py 7.0.1 通过 10 项真实进程回归、Tcl 复制检查、427 项 Bloom、
  六节点 Chaos 和 10 秒 Search 集群 Soak。该次共核实 4642 次跨节点游标删除。

### 完整矩阵

三套独立 Linux arm64 容器从源码构建八个模块。普通与 ASan+UBSan 每引擎各 1228/1228，
Search 两项并发 TSan 通过。Redis 使用 GCC 11 和 TSan GCC 13，Valkey 使用 GCC 14。
本地 Valkey 9.1 镜像缺 OpenSSL CLI，从 9.0 容器离线补齐匹配的 3.5.10 工具、头文件和运行库后验证 mTLS。

每个引擎固定四个逻辑 CPU，按 `6331881` 的运行时任务名逐一对照。四并发和六并发各 136/136，
每轮均含 39 项 Soak，无重复、跳过或运行器报告的进程泄漏。每个引擎每轮都验证了故障切换后
JSON 键、FT.INFO 与 FT.SEARCH 均为 300，三个主节点的写入和双路读回均成功。后两列按并发度顺序排列。

| 引擎 | 四并发 | 六并发 | Queue 第四次全量同步（毫秒） | 额外验证的写入槽 |
| --- | --- | --- | --- | --- |
| Redis 7.2.11 | 48/48，194 秒 | 48/48，140 秒 | 53、52 | 7271、无 |
| Valkey 9.0.5 | 44/44，180 秒 | 44/44，128 秒 | 990、1032 | 6010、10009 |
| Valkey 9.1.1 | 44/44，186 秒 | 44/44，131 秒 | 1033、984 | 7271、6010 |

Redis 本地两轮使用 redis-py 8.2.0，Valkey 使用 6.1.0。另以 Actions 的 redis-py 8.1.0
对 Redis 运行六并发全套，134 秒 48/48，第四次同步 52 毫秒，额外核验槽 6142。

**边界。** 端口锁只协调遵循相同协议的本机任务。显式总线防止默认配置的替代节点加入，
无法防范同时复用指定总线或伪造身份的进程。迁移验证覆盖发送前替换，无法保证目标在确认接收后
发生故障时的跨节点原子性。租约时间校验依赖本机共享时钟。独立长跑套件 `ci/soak_full` 未改动。
本轮复现的是测试中的误连接和错误通过，无法据此断言最初两项 CI 故障的唯一根因或推算长期失败率。

## 复现方式

在对应引擎的独立 Linux 测试容器中，从仓库根目录执行。Redis 集成另设置
`REQUIRE_REDISBLOOM=1`。每轮另存标准输出和错误，任一失败都保留原始结果。

```bash
CI_MODE=gtest bash ci/run_tests.sh
export SOAK_DURATION_SEC=30 JSON_SOAK_DURATION_SEC=30 SEARCH_SOAK_DURATION_SEC=30 CLUSTER_SOAK_DURATION_SEC=30
export BITMAP_SOAK_DURATION_SEC=20 TS_SOAK_DURATION_SEC=20 GRAPH_SOAK_DURATION_SEC=20
export QUEUE_SOAK_DURATION_SEC=30 RL_SOAK_DURATION_SEC=30
MAX_PARALLEL_JOBS=4 CI_MODE=integration-and-soak bash ci/run_tests.sh
MAX_PARALLEL_JOBS=6 CI_MODE=integration-and-soak bash ci/run_tests.sh
python3 ci/runner_test.py -v
python3 ci/soak_server_test.py build
for suite in bloom cms topk tdigest cf; do
  tclsh "modules/gemini-bloom/tests/tcl/${suite}_test.tcl" build/gemini_bloom.so || exit 1
done
tclsh ci/restart_test.tcl build/gemini_json.so
tclsh modules/gemini-search/tests/tcl/search_test.tcl build/gemini_search.so
tclsh modules/gemini-json/tests/tcl/json_test.tcl build/gemini_json.so
python3 ci/linux_combined_chaos_test.py build/gemini_{bloom,json,search}.so
tclsh modules/gemini-queue/tests/tcl/queue_repl_test.tcl build/gemini_queue.so
python3 ci/persistence_limits_test.py
```

## 边界和后续观察

- 本机 Redis 的 redis-py 为 8.2.0，Valkey 为 6.1.0。本机 Ubuntu 的 TSan 使用 GCC 13。
  x86、AVX2、Actions 的精确镜像和托管调度以远端检查为准。
- 本机原有 9.1 镜像缺 OpenSSL CLI、配置和开发头文件，首次结果存在 mTLS 跳过，补齐期间的失败保留。
  从已有 Valkey 9.0 容器离线补齐，重编并核对 TLS 开启，三种引擎分别验证 mTLS 的 PING、DDL、搜索和聚合。
  只有实际执行 mTLS 的通过轮才计入完整结果。
- 没有推送标签、执行发布或完整长时基准。多轮短测无法量化长期失败率。独立的
  [Queue 产品审查](https://github.com/lostpigxx/gemini-module/issues/108) 仍需单独跟踪。
- 若复现空闲状态下的缺失，保留各节点角色、复制历史、槽映射、键与 ID 差集、索引进度和首次失败时间。
  分片完整但汇总缺失时检查 RPC 和协调器。若副本仍卡在全量同步，按双端日志区分快照生成、传输和装载。
