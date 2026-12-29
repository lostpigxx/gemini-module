# Documentation Index (`doc/`)

本目录存放 `gemini-module` 的架构设计、运维指南、基准报告以及历史演进计划。为了方便查阅，文档按**现行有效参考**与**历史归档记录**两类组织。

---

## 一、现行架构、运维与基准文档（Active）

| 文档 | 适用对象 | 说明 |
|---|---|---|
| [release-readiness.md](release-readiness.md) | 开发者 / 测试 / 发布维护者 | 当前产品线统一的发布准备跟踪表，按模块记录范围、阻塞项、验证证据和下一步 |
| [roadmap.md](roadmap.md) | 贡献者 / 架构师 | 全项目演进路线图（`v1.0` → `v1.5` 已落地能力与后续规划） |
| [valkey9-only-plan.md](valkey9-only-plan.md) | 核心开发者 / CI 维护者 | Valkey 9.1.5 基线与历史迁移计划（Phase 0–4，含原子槽迁移与 9.1 API 接入） |
| [github_actions.md](github_actions.md) | CI/CD / 发版维护者 | GitHub Actions 的 7 个 Linux CI 任务，以及 x86_64 和 ARM64 的 9 模块发布流程 |
| [cross_platform_linking.md](cross_platform_linking.md) | C++ 开发者 | macOS `ld64` 与 Linux `GNU ld` 符号链接差异及测试隔离规范 |
| [benchmarks/head_to_head_report.md](benchmarks/head_to_head_report.md) | 选型 / 性能评估 | `gemini-module`（Valkey 9.1.5）vs Valkey Bundle 9.0.5 / RedisBloom / Redis Native 容器实测对比与 SVG 图表 |
| [soak/full-stack-soak-design.md](soak/full-stack-soak-design.md) | QA / 稳定性测试 | 全栈多模块长稳压测框架设计（现已扩展至 9 模块，最新运行命令见 [ci/README.md](../ci/README.md)） |
| [gemini-search/cluster-scatter-gather-design.md](gemini-search/cluster-scatter-gather-design.md) | Search 开发者 | `gemini-search` Redis Cluster 分布式 Scatter-Gather / Map-Reduce / 容错架构 RFC（Phases 66–72） |
| [gemini-crdt/crdt-design.md](gemini-crdt/crdt-design.md) | CRDT 开发者 / 架构师 | `gemini-crdt` 多活无冲突复制数据类型模块设计 RFC（数据类型、增量同步协议、墓碑回收、编码与复制、测试计划） |
| [gemini-crdt/crdt-writer-reclamation-rfc.md](gemini-crdt/crdt-writer-reclamation-rfc.md) | CRDT 开发者 / 架构师 | `gemini-crdt` `GMCD` v2 写入者回收设计 RFC（两阶段代际折叠协议、半格论证与编码/运维约束） |

### 各模块命令与设计文档

| 模块 | 命令参考 | 设计文档 |
|---|---|---|
| `gemini-bloom` (`gemini_bloom.so`) | [README](../modules/gemini-bloom/README.md) | [DESIGN](../modules/gemini-bloom/DESIGN.md) |
| `gemini-json` (`gemini_json.so`) | [README](../modules/gemini-json/README.md) | [DESIGN](../modules/gemini-json/DESIGN.md) |
| `gemini-search` (`gemini_search.so`) | [README](../modules/gemini-search/README.md) | [DESIGN](../modules/gemini-search/DESIGN.md) |
| `gemini-bitmap` (`gemini_bitmap.so`) | [README](../modules/gemini-bitmap/README.md) | [DESIGN](../modules/gemini-bitmap/DESIGN.md) |
| `gemini-timeseries` (`gemini_timeseries.so`) | [README](../modules/gemini-timeseries/README.md) | [DESIGN](../modules/gemini-timeseries/DESIGN.md) |
| `gemini-graph` (`gemini_graph.so`) | [README](../modules/gemini-graph/README.md) | [DESIGN](../modules/gemini-graph/DESIGN.md) |
| `gemini-ratelimit` (`gemini_ratelimit.so`) | [README](../modules/gemini-ratelimit/README.md) | [DESIGN](../modules/gemini-ratelimit/DESIGN.md) |
| `gemini-queue` (`gemini_queue.so`) | [README](../modules/gemini-queue/README.md) | [DESIGN](../modules/gemini-queue/DESIGN.md) |
| `gemini-crdt` (`gemini_crdt.so`) | [README](../modules/gemini-crdt/README.md) | [DESIGN](../modules/gemini-crdt/DESIGN.md) · [设计 RFC](gemini-crdt/crdt-design.md) |

### 配套工具文档

| 工具 | 文档 | 说明 |
|---|---|---|
| `gemini-crdt-syncer` (`tools/crdt-syncer`) | [README](../tools/crdt-syncer/README.md) | 生产级 Rust 跨机房 CRDT 增量同步守护进程（Direct RESP / HTTP/2+zstd / NATS & Kafka MQ / `redb` 断点续传 / TLS/mTLS / `SIGHUP` 热重载 / Prometheus & OTel） |

---

## 二、历史审查、调研与阶段开发计划（Historical / Completed）

以下文档记录了项目早期调研、分阶段开发计划与历史审计快照，所涉改造项均已合入 `main` 并通过 CI 回归，保留用于背景追溯：

- **生产就绪度审查快照（已全部清零）**：
  - [PRODUCTION_READINESS_AUDIT.md](PRODUCTION_READINESS_AUDIT.md)（`v1.2.0` 红队审计报告，P0–P2 已在 `v1.3.0` 清零，P3 已在 Phase 80 清零）
- **版本与优化历史计划**：
  - [v1.1-development-plan.md](v1.1-development-plan.md)（`v1.1.0` 开发计划，已全部交付）
  - [redis_bloom_survey.md](redis_bloom_survey.md)（`gemini-bloom` 立项调研与 RedisBloom RDB 格式分析）
  - [gemini-bloom/audit-and-optimization-plan.md](gemini-bloom/audit-and-optimization-plan.md)（`gemini-bloom` Phases 1–5 优化记录）
  - [gemini-json/audit-and-optimization-plan.md](gemini-json/audit-and-optimization-plan.md) · [gemini-json/optimization-plan-v2.md](gemini-json/optimization-plan-v2.md)（`gemini-json` DOM / SIMD / Typed Numeric Arrays 优化记录）
  - [gemini-search/audit-and-optimization-plan.md](gemini-search/audit-and-optimization-plan.md)（`gemini-search` 审计优化摘要）
  - `gemini-search/development-plan.md` ～ `development-plan-v10.md`（`gemini-search` Phases 0–65 分阶段开发记录）
