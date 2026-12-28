# 增量可维护性检查

每次修改先回答三个问题。规则由哪段代码维护？还有哪些路径要同步验证？漏改一条路径时，哪条测试会失败？协作约定见 [AGENTS.md](../AGENTS.md)。

## 告警和阻断条件

[Maintainability](../.github/workflows/ci.yml) 独立于编译、clang-format、clang-tidy 和运行时测试。PR 比较 GitHub 检出的合并结果与目标分支的 `base.sha`。推送 main 时比较推送前后的代码。标签和手动调用的 Release 只输出快照。基准提交无效或没有解析到任何函数时，检查失败。

| 检查 | 新代码 | 已有代码 |
| --- | --- | --- |
| 函数有效行数 NLOC | 超过 150 行仅告警 | 超过 150 行且比基线更长时仅告警 |
| 圈复杂度 CCN | 最多 25 | 已超限的函数不能增加圈复杂度 |
| 重复代码 | 禁止引入新的大段精确重复 | 同一片段的副本数不能增加。仅删除旧行拼出的重复窗口只告警 |
| 模块边界 | 禁止直接包含其他模块的内部头文件 | 禁止新增跨模块的私有头文件依赖 |

行数告警在 GitHub Actions 中标出文件和行号，并列入摘要。只有行数告警时检查通过。某函数从 180 行缩到 160 行，合并后再涨到 170 行只会触发行数告警。若圈复杂度同时从 25 增至 26，检查仍会失败。降低另一个函数的复杂度无法抵扣新增超限。**实际基线随目标分支自动收紧**，无需维护允许名单，也无需在功能 PR 中更新本页快照。要调整阈值或分析工具，请单独评审，提供同一提交下的新旧测量结果和正反例。

- 扫描 `modules/*/src/`、`tools/*/src/`、`include/` 下的 .cc、.cpp、.cxx、.h、.hpp 和 .rs，排除 `include/third_party/` 及 `include/` 下的测试/fuzz 辅助头（`mock_*`、`*fuzz*`）。Rust 源文件内纯粹的 `#[cfg(test)]` 项/测试模块按行号占位剥离，不计入生产指标；`#[cfg(not(test))]` 与 `#[cfg(any(test, ...))]` 仍计入生产指标。单独的 tests、ci、文档和依赖目录不计入生产指标。
- Lizard 按源码估算分支与有效行数，忽略空行和注释。宏、条件编译、模板及 Rust 语法可能影响解析。仅拦截注释中的 `GENERATED CODE` 与 `#lizard forgive` 抑制标记，避免误杀字符串字面量。先按路径、完整函数签名及同签名出现顺序匹配。纯文件改名可一对一继承。仅修改简单形参名时，去掉形参名后两侧签名都唯一才继承基线，复杂度增加仍按原值判断。修改形参类型或数量、拆文件或改文件名同时修改内容时按新函数检查（治理存量超限函数时，可先单独做纯文件移动，或在拆分时同步将圈复杂度降至 25 及以内）。
- 重复检查比较连续 15 个非空代码行、合计至少 60 个词法单元的窗口，忽略普通空白和注释，保留标识符、字面量和换行边界。同一窗口在单个文件中只计不重叠的出现次数。副本增加时按词法单元逐行对比，所有副本都没有新增或改写行时仅告警。只要有一份包含新增或改写行就阻断。改名或改写后的语义重复需要人工核对。
- 边界检查覆盖直接写出 `modules/…` 和相对路径可解析到该目录的 include。通过宏、搜索路径或运行时 API 传递的依赖仍需评审。
- GitHub Actions 摘要列出当前分布、复杂度最高的函数、改动文件和共同修改频率。对比基线往前两组各 100 次生产源码提交，排除合并提交，按当时路径统计。标题以 fix 开头只表示修复线索，不能直接认定为同一缺陷复发。热点数据仅供评审参考。

## 本地复现

在仓库根目录执行（CI 在 Linux 上运行；本检查为纯 Python + Lizard，开发者也可在任意 Python 3.10+ 宿主机快速预检，但所有 C++/Rust 构建与运行时测试仍仅在 Linux 或 Linux 容器中完成）。使用已有的 Python 3.10+、Git 和 pip。隔离环境可预先下载固定版本 wheel，在下面的安装命令中加上 `--no-index --find-links=/path/to/wheels`。现有离线 Docker 构建不依赖此检查。

```bash
python3 -m venv /tmp/gemini-metrics
source /tmp/gemini-metrics/bin/activate
python3 -m pip install --only-binary=:all: --require-hashes -r ci/maintainability-requirements.txt
python3 ci/maintainability_test.py
python3 ci/maintainability.py --base "$(git merge-base origin/main HEAD)"
python3 ci/maintainability.py --snapshot 9466b31a5c79fef2da01832e64152d4cb2b816a1
```

`--base` 包括本地已暂存、未暂存和未被忽略的新源码。需要与 CI 精确对照时使用相同的合并结果和基准 SHA。失败日志会列出源文件、行号、旧值、新值或重复位置。先复用现有实现、提取职责清晰的函数，再运行原有测试验证行为。

## 首次测量

基准为 2026-12-26 的 `9466b31`。下表记录 Lizard 1.17.10 的结果。两个超限列可能包含同一函数。

| Component | Functions | NLOC > 150 | CCN > 25 |
| --- | ---: | ---: | ---: |
| crdt-syncer | 185 | 3 | 3 |
| gemini-bitmap | 321 | 1 | 13 |
| gemini-bloom | 475 | 0 | 9 |
| gemini-crdt | 346 | 2 | 12 |
| gemini-graph | 167 | 0 | 9 |
| gemini-json | 321 | 1 | 35 |
| gemini-queue | 194 | 4 | 10 |
| gemini-ratelimit | 117 | 1 | 11 |
| gemini-search | 1174 | 42 | 96 |
| gemini-timeseries | 273 | 4 | 24 |
| include | 432 | 0 | 1 |
| Total | 4005 | 58 | 223 |

有 454 个重复窗口，长片段可能产生多个窗口。直接跨模块私有头文件依赖为 0。最近 100 次生产源码提交中，82 次只改一个组件，每次改动文件数中位数为 5。此前 100 次分别为 87 次和 3 个文件。

## 存量治理与测试有效性

优先处理频繁修改且有多份实现的规则。首批建议从 Search 普通数值过滤和迁槽事件开始。每次只收拢一条规则，保留调度、锁和结果编码的必要差异。

[Search Tcl 测试](../modules/gemini-search/tests/tcl/search_test.tcl) 用价格 10、50、100 验证四种开闭区间。把 `ASYNC_MIN_DOCS` 分别设为 0 和 1，比较命中数量和文档 ID。在临时副本中让异步 `RangeQuery` 忽略开区间下界，`(10, 100]` 应多出价格 10 的文档，测试必须报错。正常实现应通过。集群场景另参照 [单机与集群对照](../ci/cluster_test.py)。

CI 持续执行加强后的回归用例。变异实验按改动风险在临时副本中做，PR 记录结果。涉及缺陷修复时回查相同路径的历史修复，明确哪项测试能拦住复发。
