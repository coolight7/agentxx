# veriDSH 形式化验证思路与 agentxx 验证化重构

## 基准

- 日期：2026-12-25
- 提交：`50221308`
- 难度：SS
- 分类：重构

## 目标

- 通读 `D:\0Acoolight\Program\cpp\veriDSH`（DeepSeek Harness 的验证版分支）的文档、微内核边界、
  适配器与宿主集成点，记录其核心理念、架构与证明范围。
- 对照通读 agentxx 的核心源码（agent 循环、会话存储、工具流水线、插件生命周期、事件中心、IO），
  找出决策散落、状态归属不清、缺少可证明不变量的位置。
- 产出可实施的 agentxx 重构设计：借鉴 veriDSH 的思路，**把整个 libagentxx 视为内核**，
  对选定模块做形式化验证设计（**纯 C++23 实现，Lean 4 模型证明**放在 `agent/test/lean/`，
  另有 **ESBMC** 检查），给出分模块的步骤与验证方式。
- 本轮只读代码、写分析与设计，不改产品代码。

## 状态

- 已完成（2026-12-25 开始，同日按用户两次答复修订后定稿）：veriDSH 通读、agentxx 对照、
  理念与缺陷说明（`rationale.md`）、重构设计与验证方案、核对整理。

## 范围

- veriDSH：`README.zh.md`、`AGENTS.md`、`docs/sedsh/ARCHITECTURE.md`、`docs/architecture.zh.md`、
  `docs/SECURITY_DIFFERENCES.md`、`docs/UPSTREAM_SYNC.zh.md`、`docs/core-guidelines/`、
  `docs/defensive-patterns/`、`docs/testing.zh.md`、`docs/glossary.zh.md`、`docs/subsystems/`（tools、
  approval 等）、`vendor/vharness-dist/`（适配器声明、清单、wasm 加载与校验）、`packages/` 与
  `vendor/cordis/` 的接入点、`scripts/sedsh/`、`scripts/verify-*.ts`。
- agentxx：`agent/lib`（include + src）的 agent / nodes / tools / middlewares / event / io /
  plugin / protocol / util。
- 明确不做：本任务不改 agentxx 产品代码、不改 veriDSH 仓库、不跑编译。

## 关键决策

- 记录分册：`veridsh-analysis.md`（veriDSH 通读笔记）、`agentxx-analysis.md`（agentxx 对照）、
  `rationale.md`（veriDSH 的理念、原理、预期效果；agentxx 各模块的缺陷原因与预期效果）、
  `plan.md`（重构设计与验证方案）、`work.md`（进度与验证）、`index.md`（本卡片）。
- 分析方式：先读 veriDSH 文档、微内核表面（适配器 `.d.ts` 与部分 `.js`）、接入点，再按
  G1/G2/G3 逐条对照 agentxx 的头文件与关键实现；边读边写分册（见 `work.md` 的通读记录）。
- **用户 2026-12-25 确认的规则**（已写入 `plan.md` §1、§8）：
  1. 不单独拆"验证内核"：**把整个 libagentxx 视为内核**，只对其中部分模块做形式化证明设计；
  2. 实现语言**纯 C++**；证明部分用 **Lean 4** 写模型并机检；
  3. 已有会话库**可以丢弃**，不做兼容与迁移；
  4. 插件**同步改造**；
  5. **事件与订阅重放**纳入范围；
  6. 客户端暂不修改；能方便同步重构、复用代码的也可做；
  7. Lean 证明代码放 `agent/test/lean/`，用独立脚本运行，暂不接 CI；
  8. 阶段划分由实施者自行决定；
  9. 增加 ESBMC 做检查；
  10. 旧会话目录：加载时记录日志并返回失败，客户端提示版本不兼容；
  11. M2 的审批按 `declare` 签发的 token（槽位下标 + 代次）绑定一次，不按参数内容；状态机不记录参数，
      也不按 `tool_call_id` 建索引；
  12. 等待的默认超时 0（不限）是预期设计，保留；
  13. 完全授权（`fullAuth`）保留；权限管理模式可自定义实现（后续内置新增或插件注册）；
  14. 权限判定放在参数修正、中间件改参数之后；批准后修改参数走显式接口，改动入审计；
  15. 状态机不做重复 id 检查；同会话同 id 按不同调用处理（各自一个 token）；消息层的重复 id
      由 `RepairMessages` 改名、缺失 id 由提供方补齐。
- 设计取舍（详见 `plan.md` §3.7）：
  - 保留 veriDSH 的「G1/G2/G3」「每次 await 后重新出示授权」「凭据/代次/一次性」思路和
    「明确证明范围与可信基」的做法；
  - 不引入 wasm、跨语言 ABI、独立内核库；受检模块（M1–M6）是 libagentxx 内的显式状态机 +
    纯转移函数 + move-only 凭据 token；
  - 会话改为「一份追加式事件日志 + 纯函数投影」，SQLite 新增 `journal` 表与提交前缀（新 schema，
    旧库丢弃）；
  - M2 的审批按调用 token（`declare` 签发：槽位下标 + 代次）一次，不记录参数，不用
    `tool_call_id` 建索引（同会话同 id 各自独立）；权限判定在参数修正之后，批准后修改走显式
    接口（记审计）；等待默认超时 0（不限）保留；完全授权（`fullAuth`）保留为内置权限模式，
    权限模式做成可注册接口（插件可登记自定义模式）；
  - 证明对象是 Lean 模型（状态、转移、不变量）；C++ 实现与模型靠一一映射、Lean 生成的测试向量、
    属性/回放测试和边界检查绑定，另用 ESBMC 对 C++ 转移函数做有界检查；C++ 本身、编译器等
    仍列可信基；
  - 实施分 6 个阶段：0 地基与 Lean 设施 → 1 M2 工具/审批（+M1 turn/中断）→ 2 M1 会话日志/投影 →
    3 M3/M4/M6 任务/事件/重放 → 4 M5 插件 → 5 收尾（阶段的划分与顺序由实施者自定）。
- 破坏性修改已被用户许可：不抬兼容版本声明、不兼容旧程序、旧插件与旧会话库。

## 结论

- veriDSH 的内核是**控制逻辑的决策内核**：Verus 证明 Rust 微内核（九 crate、1,995 条检查，
  无项目自加公理），编译成无 import 的 wasm，4 个 ABI 导出、op/words 命令、宿主句柄表；证明范围
  不包含编译器、求解器、wasm 运行时、宿主观测。宿主在每次等待回来后必须重新出示仍有效的授权；
  授权、发布、认领、清理都用 receipt/epoch/generation/owner 校验，过期即拒。文档明确写出
  可信基与已知差异（`veridsh-analysis.md` §3–§4、§8）。
- agentxx 的主要缺口：工具调用/批准没有一次性凭据，批准后参数只复核声明目标
  （`agentxx-analysis.md` §4.3）；会话的展示历史、LLM 上下文、元数据、输入台账各自写入，
  持久化没有提交前缀、帧校验与写入方代次（§3.3）；turn/step/收件箱没有受检状态机（§3.3、§6.4）；
  插件挂载有 `mount_seq` 但没有依赖环检测、清理回执与隔离代次（§5.3）；事件与异步任务
  "只投一次""终态一次"靠函数内条件保证（§6.4）。`agentxx-analysis.md` §8 给出逐项对照。
- 方案（`plan.md`）：**整个 libagentxx 视为内核**，其中六个受检模块
  `SessionModule`、`ToolModule`（含 `PolicyModule`）、`TaskModule`、`EventModule`、
  `ExtensionModule`、`SubscriberModule` 用显式状态与转移函数组织，用 Lean 4 建模并证明不变量
  （清单见 `plan.md` §3.4 与 §6.1）；C++ 实现与 Lean 模型的对齐、测试向量、回放/注入测试、
  边界门禁与基准门槛见 §3.5、§6.2；分阶段步骤见 §5；风险见 §7，已确认事项见 §8。
- veriDSH 的理念、原理、预期效果，以及 agentxx 六个受检模块的缺陷原因与预期效果，
  见 `rationale.md`。
- 本次没有修改任何 agentxx 产品代码、插件、构建或 veriDSH 文件；只在
  `resource/history/veridsh-verified-kernel/` 下写了 6 个文档文件。
