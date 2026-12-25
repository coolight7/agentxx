# veriDSH 通读笔记（D:\0Acoolight\Program\cpp\veriDSH）

> 边读边记，按主题追加。文件路径都相对 veriDSH 根目录。

## 0. 读的版本与入口文档

- 分支：`veriDSH` 分支；README 标注基于 DeepSeek Harness（DSH）RC.4 之后的提交
  （`docs/UPSTREAM_SYNC.zh.md` 写的是 PR #10732 合并提交，比 RC.4 多 258 个提交）。
- 主要入口：`README.zh.md`、`AGENTS.md`、`docs/architecture.zh.md`、`docs/sedsh/ARCHITECTURE.md`、
  `docs/SECURITY_DIFFERENCES.md`、`docs/UPSTREAM_SYNC.zh.md`、`docs/core-guidelines/`、
  `docs/defensive-patterns/`、`docs/testing.zh.md`、`docs/glossary.zh.md`、`docs/agent-lifecycle.zh.md`、
  `docs/tool-execution-pipeline.zh.md`、`vendor/vharness-dist/`、`scripts/sedsh/`、`apps/cli/src/kernel.ts`。

## 1. 定位与核心主张

- README：「全球首个搭载形式化验证微内核的智能体框架」。vHarness 以 WebAssembly 形式与宿主
  同进程运行，执行三条规则（README.zh.md）：
  1. **保持对话完整**：每次工具调用都对应一条结果或取消标记；新指令等当前批次结束后生效；
     恢复会话时隔离未完成的工作。
  2. **只执行你批准的操作**：每次授权只能使用一次，且只适用于当前轮次与已批准参数；
     受管文件工具检查工作区路径，写入前比对原文件。
  3. **隔离重载前后的插件**：内核拒绝循环依赖，跟踪资源清理进度；清理超时则资源继续隔离。
- 架构文档 `docs/sedsh/ARCHITECTURE.md` 把能力写成三条保证：
  - **G1 · 上下文**：会话存储把历史映射到内核句柄，在取消与压缩中保持工具调用配对；
    写入方在日志达到所需序号后才发布检查点；带长度与 CRC32 的控制记录；恢复区分尾部撕裂与日志内损坏。
  - **G2 · 动作**：工具流水线校验请求、调用钩子、把批准内容绑定到一次性声明；迟到的应答不能复活已取消的
    运行；注册表身份把嵌套程序关联到父授权；文件系统适配器在选中的后端上解析路径再交给 PathJail 判定。
  - **G3 · 扩展**：Cordis 把所有权、依赖与有序钩子快照送进内核；dispose 同步开始；清理回执保护下一代；
    超过期限未清理的资源进入隔离；暂存的替换在发布前保持隐藏。
- 边界句："Between kernel calls the host can wait for a model, a hook or a file. Every continuation
  must present its live authority before the kernel accepts the next operation."
  （内核调用之间宿主可以等待模型、钩子或文件；每次继续都要出示仍然有效的授权。）
- 与 DSH 的关系：veriDSH 保留上游 harness 与界面/插件兼容，新增的是把安全与一致性决策交给内嵌
  的验证内核；上游的宿主机能执行内核的判定，但证明不覆盖宿主。

## 2. 上游 DSH 骨架（被验证内核挂上去的宿主）

### 2.1 Cordis 全插件与 profile

- 一切皆插件：模型适配器、工具注册表、会话日志、agent loop 本身都是插件；注册都是副作用，随插件卸载撤销
  （`docs/architecture.zh.md`）。
- profile 与组合包（bundle）：启动时按顺序叠加 patch；`dsh.profile` / `dsh.bundle` 在 package.json 声明。

### 2.2 核心包与事件域

- 核心包：`core/session`（`SessionEvent` 定义）、`core/session-store`、`core/session-data`、
  `core/system-prompt`、`core/tools`、`core/agent`、`core/agent-loop`、`core/scope`、`llm/llm`。
- 三类事件域：会话事件（持久、追加日志、`session/event` 广播）、Agent 事件（`agent/*`，实时）、
  能力事件（`fs/*`、`tools/*`、`telemetry/*`）。

### 2.3 轮次流程（turn / step）

- 一个 **步骤** = 一次模型请求 + 它调用的工具；一个 **轮次** = 零或多个步骤，在领取首条输入前打开，
  不再欠任何工作时关闭。
- 流程（`docs/architecture.zh.md#turn-flow` 与 `docs/agent-lifecycle.zh.md`）：
  `turn/start` → 领取 next-step 输入与一条排队消息 → 快照模型选择、捕获 `ToolStep`、组装系统段与工具 schema
  → `agent/pre-step`（waterfall，可 reject / enter(messages)）→ `step/start` → `agent/request`
  （已弃用的 hook）→ `prepareCall` → 同步提交系统消息与用户消息 → 记录 `request/header`、`request/context`
  → 从日志派生并冻结历史 → 流式调用（`llm/stream` → `agent/assistant-stream`）→
  `assistant/message` 或 `assistant/attempt` → `tool/call*` → `tools/pre-execute` → `tools/execute`
  → `tools/post-execute` → `tool/result*` → `step/end` → 还有欠的工具请求或 next-step 输入则下一步
  → `agent/turn-stopping`（serial）→ `turn/end`。
- 关键约定：
  - "**模型可见即已记录**"：每个模型请求都必须能从会话日志重建；新增模型可见输入需要会话事件。
  - 取消：在任一异步阶段取消都不会提交系统候选与已接纳用户消息；迟到/过期回调被围栏挡住。
  - 重试保留组装结果与 `ToolStep`；失败步骤会记录缺失的工具结果；在已记录压缩摘要后的首次尝试会
    清空保留的系统增量并替换初始系统节点。
  - `agent/pre-step`、`agent/request`、`llm/stream`、三个 `tools/*` 是 waterfall，监听器必须 `next()`；
    `agent/turn-stopping` 是 serial。

### 2.4 会话日志与投影

- 会话日志是模型所见上下文的唯一来源；`deriveMessages()` 投影模型历史。
- 每个 `assistant/message` 嵌入精确的紧凑带时间流；`assistant/attempt` 保留失败/重试/取消/stream error，
  不进入模型历史；fork、恢复、transcript、遥测、持久化都从持久 settlement 派生，实时 UI 增量来自
  `agent/assistant-stream`。
- 版本：JSONL v0/v1+，generation 路径只增不改；迁移只做 `vN -> vN+1`，不重命名/替换/删除已提交 generation；
  header-only 的 `stat`/`list` 选择最高 generation，不发布后继。
- 投影 seam（`ctx.sessionProjections`）：注册单元折叠已提交事件；客户端读投影值，服务端领域状态也经投影。
- 防御性规则（`docs/defensive-patterns/conversation-and-session.zh.md`）：
  - Projection 是唯一读取与计算路径；客户端读投影推送值，不自己拉日志。
  - 冷读是最后手段；缓存缺失必须成为显式状态，不允许 `else` 直接回退完整日志。
  - 持有与回收遵循同一判据：`refCount == 0 && inflight == 0`，不做业务状态枚举。
  - 保留的摘录必须先复制（V8 slice 会保留父字符串）。
  - 节点计算增量、流式发布合批。
  - 节点列表与席位、Markdown 管线、用户消息模型不承载业务分支。

### 2.5 工具执行流水线（`docs/tool-execution-pipeline.zh.md`）

- `ctx.tools.execute()` 负责原始批次解析、调度、取消、会话调用/结果日志。
- 顺序：`tools/pre-execute` waterfall → 单调守卫（deny/abstain，身份受保护）→ 询问（`ctx.approval` 一次性，
  缺席或无法回答=拒绝）→ `tools/execute` waterfall（超时、重试、指标）→ 工具体（文件工具走
  `fs/write-intent`/`fs/edit-intent`）→ 工具自有的会话事件 → `projectContent` → `tools/post-execute`
  waterfall（accept / block / replace / add context）→ 规范化（抛异常记为 isError）→ `finalizeContent`
  → `tools/result` 同步通知（冻结的权威结果）→ 活动批次的 `additionalContexts` FIFO 注入
  user/message → `tool/result` 会话事件 → 批次 settlement。
- 关键点：注册表对候选结果做无损快照；快照失败先规范化为错误；`finalizeContent` 是同步且仅限内容的最后不变式；
  `tools/result` 观察不可变、可 JSON 无损表示的结果。PTC 子调用携带父 token，记录 `tool/ptc-dispatch`，
  拒绝呈现为约束性驳回，省略 `additionalContexts` 以保持调用与结果相邻。

### 2.6 能力 seam

- seam = Service Definition + Service Provider + Consumer 三角色；一个包可承担多个角色，但单一角色不是 seam。
- "seam 是替换一个提供方就能改变整个产品的原因"：文件系统与进程指向远程沙箱时 Bash/PTY/LSP 一起搬走。

## 3. 验证内核 vHarness 的形态（`vendor/vharness-dist/`）

### 3.1 二进制与清单

- `sdk/dsh/vh_dsh_wasm.wasm`：240,571 字节，target `wasm32-unknown-unknown`，无任何 import
  （`scripts/sedsh/runtime.mjs` 用 `WebAssembly.Module.imports(module).length` 校验）。
- 导出的 ABI 只有 4 个函数：`vh_dsh_input_clear`、`vh_dsh_input_byte`、`vh_dsh_execute`、
  `vh_dsh_output_byte`（`runtime.mjs` 校验）。
- `sdk/dsh/wasm-manifest.json`：`format: 1`、`rust: 1.97.1`、`verus: 0.2026.08.23.fbbbbcf`、
  `sha256: 4103c792...ff41e`、`recipe: isolated-v1`、`endpoint: vh_dsh`、`bytes: 240571`。
- `runtime.json` 固化全部适配器路径 → 文件名、每个文件 sha256；`scripts/sedsh/prepare.mjs` 在安装/构建时
  把适配器的 `.min.js` / `.min.d.ts` 复制到 `vendor/cordis/src/verified/` 等目标位置，并生成
  `wasm.ts`（`kernelReceipt`、`kernelBytes()`（base64 内嵌）、`dshModule()` 惰性编译）。
- 校验链：`verifyRuntime()` 先核对 `runtime.json` 的摘要（pin 常量），再核对每个文件摘要与清单；
  `verifiedBytes()` 再核对 wasm 字节数、sha256、无 import、4 个导出名。
  `apps/cli/src/kernel.ts#checkKernel` 把内嵌字节摘要与 receipt 及本地清单比对，`--vh-verify` / `--vh-status`
  打印摘要与工具链版本。
- 适配器源码与 Rust 微内核源码不在本检出内（`docs/sedsh/ARCHITECTURE.md` 说 "private"），
  本检出只能复核二进制与适配器字节，不能重跑证明。

### 3.2 运行时与句柄协议（`adapters/runtime.min.d.ts`）

- `DshRuntime`：持有 `WebAssembly.Module`、输入/输出缓冲；对宿主值做 intern → 句柄
  （`HandleKind`: payload 0 / callback 1 / cleanup 2 / extension 3 / key 4 / toolToken 5 / imageList 6），
  并有 `value(handle)`、`release(handle, kind)`、`allocate(kind)`。
- `command(op, args?, data?)` 返回 `{ words: bigint[], data: Uint8Array }`，内部经 `input_clear` /
  `input_byte` / `execute` / `output_byte` 与内核交换数据。每个内核命令是一个数值 op + 若干字。
- `DshReplyError` 带 operation / status / words。
- 适配器里的状态机类（如 `ToolControl`、`RunLane.Activity`、`DshStream`、`JournalFile`）构造时拿
  `runtime` 或 `machine`，每个转移调用一个 op；多数判断是纯函数（同一 op 返回 0/1 或枚举）。

### 3.3 内核表面的两类导出（`adapters/surface.min.d.ts` 与其他适配器）

**A. 纯决策函数**（输入事实 → 判定/枚举/计划，不保留状态）例如：

- 审批：`dshApprovalQuestion(state)`、`dshApprovalDispatch(aborted, never, same)`、
  `dshApprovalAnswer(value)`（`allowed-once|rejected|cancelled|unavailable`）、
  `dshDelegatedPermissions`、`dshDelegatedWrites`、`dshPolicyTarget`、`dshPresetPublication`。
- 权限与路径：`dshEscalationArguments`、`planDshEscalation`、`selectDshPermissionPreset`、
  `planDshInitialPermission`、`planDshPermissionChange`、`checkPathPolicy(lexical, resolved, roots, locks, write)`
  → `deny|requires-explicit-approval|allow`、`selectWorkspace`。
- 轮次/请求：`dshCanCloseFailedTurn`、`dshNextRecordedTurn`、`dshContinueTurn`、`dshReplaceTurnOutcome`、
  `checkDshRequestRoute`、`planDshRequestProjection`、`planDshRequestHeader`、`planDshSystemNodes`、
  `trackDshContext`、`planDshContext`、`selectDshCompleteSection`、`projectDshPromptContexts`、
  `planDshRuntimeMessages`。
- 投影与重放：`dshProjectionRead`、`dshProjectionSeed`、`dshProjectionHydrate`、`dshProjectionNotice`、
  `dshProjectionLive`、`dshProjectionMin`、`publishDshProjectionView`、`dshProjectionCache`。
- 子 agent：`dshChildAdmission`、`dshDescriptorAdmission`、`dshChildImagePlan`、`dshMergeChildRoute`、
  `dshChildRouteMatches`、`dshChildFollowup`、`dshRepairSettles`、`dshRepairTail`、`dshForkCount`、
  `dshForkMetadata`、`dshSeedPlan`、`dshChildSettlement`、`dshChildCheckpointMatches`、`dshChildJoin`、
  `finishDshChildJoin`、`dshChildDelivery`（`selectDshChildDelivery`）、`dshParentNotice`、`dshClosingNotice`、
  `dshChildIdentity`、`dshProviderOutcome`、`dshChildDiagnostic`、`dshCatalogChild`、
  `dshOwnCatalogEvent`。
- 工具/批次：`canStartDshTool`、`canJoinDshPool`、`dshInboxBoundary`、`routeDshInbox`、
  `dshInboxLiveRange`、`dshInboxReplayEnd`、`dshInboxDiscardCount`、`dshInboxDuplicate`、
  `hasDshDeferredWake`、`dshPtcDriveAction`、`dshPtcFitsBytes`、`dshPtcStartsFrame`、`dshPtcCleanup`、
  `dshPtcBindingCapacity`、`dshPtcOutputRemainder`、`dshPtcLogCapacity`、`dshPtcRetains`、
  `dshPtcTerminalShape`、`dshPtcChannelOutcome`、`dshPtcCleanupOutcome`、`planDshPtcDeadline`、
  `resolveDshPtcDeadline`、`isDshPtcCallerCancellation`。
- 压缩：`dshInputBudget`、`dshSummaryReady`、`dshCheckpointReduces`、`dshSummaryTransaction`
  （cap/positions/pairing/locked/owner/stability/rejection）。
- 输出与内容：`dshValueEnvelope`、`dshOutputRoute`、`dshApplyFinalContent`、`dshContentRetention`
  （half/debit/advance/splitsSurrogate）、`dshMaterialization`、`dshToolRoute`、`projectDshToolRestrictions`、
  `projectDshToolAccess`、`sealDshToolInventory`、`dshJsonContainer`、`openDshStepTools`、
  `requireDshStepTools`、`dshDetachChildOutput`。
- 文件/编辑：`applyVerifiedEdit`（空/缺失/歧义/大小/重叠的拒绝原因）、`fuzzyComparison`、
  `findEditOccurrences`、`renderVerifiedPatch`、`reconstructVerifiedEdit`。
- 事件与观察者：`plansEvent`、`publishDshObservers`、`joinDshObservers`、`startDshObservers`。
- Cordis/生命周期：`dshRequiredStartup`、`dshInactiveEntry`、`dshLoaderFiber`、`dshFiberPublication`、
  `dshLoaderSettled`、`dshSaveFiberConfig`、`dshRetryLoaderEntry`、`dshPermissionReady`、
  `dshReleaseScopeEntry`、`dshCatalogReader`（类）。
- 驱动器/空闲唤醒：`dshIdleBarrier`、`dshInboxClaims`（类）、……

**B. 状态机句柄类**（内核持有状态，宿主拿句柄；方法即受检转移）例如：

- `DshSessionPublication`（`prepareBatch`/`prepare` 返回 `commit`/`release` 闭包）、`DshInboxClaims`、
  `DshSurface<S>`（append/replace 序号）、`DshProjectionOwners`、`DshBatchDrain`、`DshPtcDrive`、
  `DshChildRelay`、`DshChildEdges`、`DshCatalogReader`、`DshStartupBarrier`、`DshToolHistory`、
  `DshStream`（按 index 的 text/reasoning/tool-call 块，`start/delta/tool/close` 与冲突、终态、用法）、
  `DshStructuredOutput`、`ToolControl`（工具调用全生命周期：begin/enter/ask/policy/guard/approveArguments/
  checkBody/prepareStorage/dispatch/canonical/resultEnvelope/cancellationRoute/checkOutput/finish）、
  `FiberEffects`（`Cordis` 资源与清理：start/active/disable/enable/withdraw/push/claim/delete/clear/drain、
  `generation()` 返回 `Owner`）、`DshAgentRegistrations`、`RunLane` / `Activity`（reserve/start/commitTurn/
  authorizeTurnInput/authorizeQueuedWake/authorizeNavigation/cancel/append/retry/resume/refuseRetry/finish/
  settle/validate/observeLive/authorizeBinding/latchIdleWake/claimIdleWake/seal/openSubscriber/closeSubscriber/
  drainSubscribers/deferWake/recordSynced/acknowledgePublished/flush/flushSync）、`RunSubscribers`、`JoinLane`、
  `JournalFile`（`reserve`/`beginReserve`/`settle`/`end`/`quarantine`/`remaining`，含 epoch、receipt、段）、
  `DurableEffects`（model/tool 预算预留与结算）、`RetainedWorkerLane`、`DshPolicyReceipts`、`DshPtcAdmissions`、
  `DshPtcExecution`、`DshResidencyPool`、`DshMaterializations`、`ChildAccount`、`CompactionPolicy`、
  `DispatchPlan`（waterfall/serial/parallel 事件分发计划）、`PresetTransactions`/`PresetStore`。
- 共同特征：宿主对象上挂一个内核句柄；句柄方法带当前事实（aborted、generation、revision、current、
  live 等）返回判定或新凭据（receipt/epoch/owner）；**凭据被下一次转移校验**（如 `settle(receipt, ...)`、
  `authorize*`、`commit`），不匹配就拒绝。状态的"谁还能做什么"由内核决定，不是宿主自觉。

### 3.4 适配器按保证归类（摘自 `surface.min.d.ts` 与各 `*.min.d.ts`）

| 保证 | 适配器 | 作用 |
|---|---|---|
| G1 上下文 | `verified-journal`、`journal-admission`、`durable-effects`、`store-lanes`、`store-line-shared`、`recovery`、`replay`、`surface-replay`、`compaction`、`compaction-policy` | 会话日志分帧/CRC/尾部修复、写入方 generation 与发布、预算预留、存储线程序列、压缩与检查点、重放跨度 |
| G1 上下文 | `value-envelope`、`surface`、`stream`、`structured-output`、`tool-history`（在 surface 内）、`inbox`（在 surface 内） | 结果无损快照与保留、内容预算、流式发布、结构化输出占位、工具历史与收件箱认领 |
| G2 动作 | `tools`、`tool-frame`、`tool-schema`、`approval-boundary`、`permission-admission`、`path-policy`、`filesystem`、`verified-edit`、`diff-hunks`、`mcp-arguments`、`worker-lane`（PTC） | 工具控制、参数批准与绑定、权限/路径判定、文件根与写入前比对、编辑应用、PTC 子调用与保留工作车道 |
| G3 扩展 | `cordis`、`events`、`profile-scope`、`profile-notice`、`profile-scope`、`agent-registration`、`child-runs`、`child-account`、`child-scheduling`、`delegation-depth`、`worker-lane`、`verified-profile-tree`、`verified-profile-reload`、`verified-profile-handoff`、`verified-package-replacement`、`verified-reload-entries`、`hmr-lane`、`manifest-refresh`、`overlays`、`presets`、`provider-setups`、`runtime`、`driver-lane`、`run-lane` | 插件注册与清理、依赖与所有权、作用域/预设、子 agent 目录/预算/调度、热替换的暂存与发布、事件分发计划 |

## 4. 证明范围与可信基

- `docs/sedsh/ARCHITECTURE.md`「What the checks cover」：
  - Verus 证明针对**控制逻辑**（Rust 微内核）；证明无项目自加公理（no project-added axioms）。
  - 九 crate 的检查共 discharged **1,995 checks**，工具链 Verus `0.2026.08.23.fbbbbcf` + Rust `1.97.1`。
  - **trusted**：编译器、求解器、标量 ABI、WebAssembly 运行时、宿主观测（host observations）。
  - 证明证明内核的决策；依赖宿主、原生插件与操作系统正确执行内核的决策（README「验证范围」）。
  - 分发的是编译产物：本检出能校验字节一致但不能重跑证明。
- 二进制验证表：target `wasm32-unknown-unknown`、大小 240,571 字节、sha256 `4103c792...ff41e`
  （Linux x64 与 macOS x64 相同）。
- `docs/SECURITY_DIFFERENCES.md`：
  - 检查覆盖受管操作（managed operations）。已取消的轮次失去启动新工作的权限；已经交给操作系统的操作仍可能完成。
  - 原生插件、shell 命令、宿主凭据视为可信。
  - 工作区检查适用于受管文件工具（含 LiveShare owner）；私有 spill 回执只给发起的会话与那个文件身份，
    最多保留 4,096 条回执，Sibling 路径/被替换文件/不同会话不继承。
  - 本地/主机编辑：在目标目录写私有文件、sync、比较身份与 sha256、rename、POSIX 上 sync 父目录；
    最后一个比较到 rename 之间另一进程仍可能写入（TOCTOU 说明）。
  - 已知与上游测试的 9 个行为差异（生命周期、fs、claude-code-mods 等）。

## 5. 工程与发布实践

- `scripts/sedsh/`：
  - `runtime.mjs`：pin 整个 `runtime.json`、校验适配器清单与每个文件摘要、拒绝 source map、校验 wasm
    字节数/摘要/无 import/导出名。
  - `prepare.mjs`：从发行目录复制适配器并生成 `wasm.ts`（base64 内嵌内核 + receipt）。
  - `smoke.mjs`：验证摘要、CLI `--vh-verify`/`--vh-status` 输出、损坏 wasm 被拒绝、Cordis effect 拆卸顺序。
  - `check-session-lock.mjs`、`distribution.mjs`、`pack.mjs`、`install-macos.sh`。
- `verifyRuntime` / `verify` / `vh:smoke` 等命令在 `docs/UPSTREAM_SYNC.zh.md` 中列为合并上游版本后的必跑步骤。
- 上游同步流程：`git fetch upstream` 指定 REF → 合并 → 逐项核对 `docs/sedsh/ARCHITECTURE.md` 的
  Source map 集成点 → 重新生成目录 → build / check / test；运行时只接受摘要与适配器清单获批的编译发行包。
- `AGENTS.md` 的工程约定中与内核相关的：
  - 注册都是效果（`ctx.effect()` / `ctx.on()`），`register()` 返回 disposer。
  - 类型化事件用 declaration merging；`SessionEventMap` 成员默认必需；
    `SESSION_FORMAT_VERSION` 只在既有判别不能阻止不安全解释时递增。
  - `Model-visible ⟺ logged`。
  - 插件不改 loop；改 `agent-loop` 必须更新架构文档。
  - 边界处显式（`resolve(request): Spec`，不在 `run()` 里藏默认）；插件不得硬编码可调参数；
    配置错误要大声失败。
  - 跨边界不透明 id 用 branded 类型，不用裸 string。
  - 同进程类型化边界信任 TypeScript；只在 parser/config、排队、模型/工具 JSON、持久/文件、worker、进程、
    wire 边界做运行时校验。
  - 不允许新的 `as unknown`；空 catch 必须命名错误；注释保持局部。
  - 新行为走扩展点（插件不改 loop）。

## 6. 与 agentxx 有关的设计原则摘录

### 6.1 DSH 核心准则（节选）

- **G.3**：能用脚本检查的新规则同时加门禁，存量违规进列表。
- **G.4**：只存状态，派生值用函数/方法计算（防止存储派生值陈旧、两个答案）。
- **G.6**：基础设施不实现业务诉求（注册面 + 事件）。
- **G.7**：在集成处把外部数据转成领域类型。
- **G.8**：让类型无法表示无效状态（可辨识联合、解析出新类型）。
- **G.9**：变更输入按旧值的效果分级处理。

### 6.2 防御性模式（与内核相关的几条）

- 正交结果独立上报（超时/退出码/信号各自成事实，不互相嵌套）。
- 公共约定两侧都要遵守（在公共 API 一侧规范化故障来源）。
- 异步状态不是同步状态（不把 `running` 标志当某条消息的结果）。
- **时序不承载正确性**（正确性来自显式调用点与显式状态，不靠 microtask/setTimeout 次序）。
- 可选输入写明两种行为；一个值只表达一个事实（未知/空/无值分开）。
- 禁止新增 active/current 单例；共享状态只有一个所有者。
- 插件不读根上下文；业务能力自己拥有自己。
- 改动附性能证据；迁移保持行为。
- **dispose 必须达到完全停稳**（等待真正退出，不只是发信号）。
- 在分发器中隔离回调异常。
- 不把环境变量/可预测路径暴露给不可信输出；用 unlink 删除链接形态路径。

## 7. 观察：veriDSH 的"验证化"到底验证了什么

- 不是验证模型输出，也不是验证工具（工具体）正确，而是验证 **harness 的控制决策**：
  - 什么状态允许什么操作（授权、认领、发布、取消、加入、重试、删除、替换）；
  - 哪些事实必须一起变化（一次调用与一条结果；一次授权与一次执行；一次发布与一个写入方 generation）；
  - 谁当前有效（epoch/revision/generation/receipt 的不匹配即拒绝）；
  - 何时必须拒绝（迟到的批准、越过取消的继续、损坏日志的继续、超期的清理）。
- 证明对象是纯决策 + 小状态机；所有 I/O、模型、钩子、文件系统都在内核之外。
- 宿主是"可信但可能出错"：内核不防止宿主做坏事，内核只让宿主在没出示有效授权时不能推进关键状态；
  宿主执行的物理效果（已发给操作系统的操作）可能仍会完成，文档明确承认。
- 内核 ABI 极窄（4 个 ABI 导出 + 一组 op/words + 句柄），适配器是薄的调用层；这与"证明一个小核心、
  不带 I/O 进入证明范围"一致。

## 8. 宿主集成点：内核如何被接入

### 8.1 总模式

- 适配器类是薄层：创建时拿 `DshRuntime`（或 `machine`），每个方法把一个 op 与若干 `words` 送进内核，
  把返回的 words 解释成枚举/布尔/凭据/闭包。JS 侧不自己保存"哪些操作被允许"的判断依据，只持有
  内核返回的 handle / receipt / epoch。
- 转移分三类：
  1. **准入**（进入效果前问一次，如 `control.dispatch(exec)`、`publication.validate()`、
     `activity.authorizeTurnInput(turn)`、`activity.commitTurn(turn)`、`pathPolicy` 判定）；
  2. **提交**（做完效果后用凭据封口，如 `receipt.commit(log.length)`、`journal.settle(index, actual)`、
     `control.finish(exec, result)`、`control.canonical(exec, result, mark)`）；
  3. **释放**（`finally` 里 `receipt.release()`、`journal.end()`、`releaseDshNativeWriter(...)`、
     `activity.settle()`/`seal()`）。
- **每次 `await` 之后重新出示授权**：宿主在模型/钩子/文件等待后回到代码，先问内核：
  - `if (this.callerCancelled(exec)) ...`（`ToolControl.cancellationRoute(0, aborted) === 1n`）
  - `signal.throwIfAborted()` + `activity.authorizeTurnInput(position.turn)`（agent-loop 的 pre-step）
  - `this.origin?.publication.validate()`（session-store 在 payload getter 可能重入之后）
  - `activity.claimIdleWake(...)` / `claimDshIdleWake`（唤醒领取）
  - `control.cancellationRoute(1, aborted, started, isError)` 在工具体返回后判断是保留结果还是
    改写成取消信封；`control.finish` 抛 `StaleChildResult` 表示父取消已撤销发布权。
- **过期凭据被拒**：generation / epoch / revision / receipt 不匹配就抛错（例如
  `DSH tool policy caller changed during capture`、`StaleChildResult`、journal 的 settle 拒绝）。
  宿主无法"再试一次"绕过，只能回到合法转移。

### 8.2 各接缝

- **工具流水线**（`packages/core/tools/src/pipeline.ts`）：
  - `prepare`：`verified.begin(exec, workerParent, definition)` → pre-execute waterfall → `ask`/`policy` →
    guards → `approveArguments(exec, tool, parameters, input, ownershipFor(tool), snapshot => validateJsonSchemaValue(...))`
    （批准的就是快照后的字节）→ 返回 dispatch。
  - `dispatch`：`prepareStorage(exec)`（可 await）→ 再次 `callerCancelled` → `dispatch(exec)` →
    `tools/execute` waterfall → 工具体。
  - 工具体执行：`cancellationRoute(0, aborted)` 拒绝启动；`checkBody(...)` 在启动前复核参数身份；
    返回/抛错后 `cancellationRoute(1, aborted, started, isError)` 决定保留还是取消信封。
  - `complete`/`finish`：`dshApplyFinalContent` → post-execute → `dshMaterialization`
    （`finalStage` 与 `fallback`）→ `ToolControl.finish(exec, finalResult)`（`StaleChildResult` 时改成
    取消诊断）；`resultEnvelope(...)` 计算内容形状；`checkOutput(schema, detached, hostViolations)`
    校验规范输出。
  - `ToolControl.configure(session, {maxToolCalls, maxConcurrentCalls})` 限制调用数与并发；`dshToolRoute` /
    `sealDshToolInventory` / `projectDshToolRestrictions` 决定模型能看见哪些工具。
- **会话发布**（`packages/core/session-store/src/index.ts`）：
  - `#appendEvents`：构造 candidate → `surfaceManager.prepareBatch(events)` → `commitLane.prepareBatch(startSeq, events.length)`
    获取 receipt → 推入 `log` 与 `data` → `acceptSurface()` → `receipt.commit(this.log.length)` →
    逐个 `session/event` 观察者（带 containment）→ `finally: receipt?.release()`。
  - 单条 `commit`：`surfaceManager.validateNext(event)` → `commitLane.prepare(event.seq)` →
    `log.push` → `receipt?.commit(this.log.length)`。
  - 观察者经 `publishDshObservers` / `settleDshSessionCheckpoint`（回调隔离）。
- **轮次驱动**（`packages/core/agent-loop/src/agent.ts`）：
  - `beginDshDriver(session, this)` 得到 `Activity`；`authorizeTurnInput(turn)` 在每个模型/钩子步骤前后
    检查；`latchDshIdleWake` / `claimDshIdleWake` 处理空闲唤醒的领取；`dshIdleBarrier(activity, flush, idle)`
    把"停稳后再发布 idle"包成一个屏障；`finishDshMaintenance(activity)`；`dshDriverCancellation(owner)`
    记录取消原因（user/parent/disposed/hook）。
  - inbox：`DshInboxClaims.prepareClaim` 得到 `takeStep/takeTurn/finish` 闭包；`dshInboxReplayEnd`、
    `dshInboxLiveRange`、`dshInboxDuplicate`、`hasDshDeferredWake`、`dshInboxDiscardCount` 都是纯判定。
- **会话持久化**（`packages/session/session-persistence-jsonl`）：
  - `JournalFile`（`reserve`/`beginReserve`/`settle`/`end`/`quarantine`/`remaining`）+ `DurableEffects`
    （`model(maxTokens, maxCost)`、`tool()` 预留、`settle(receipt, actual)` 结算）与 `DshStoreLanes`
    （按会话/写入方的 lane，`reserve/attach/checkpoint/release`）、`DshCompletionDrain`、
    `DshInitialWriterOrder`、`DshDirectorySyncs`。
  - `frames` 带字节长度与 CRC32；恢复区分尾部撕裂与日志内损坏；发布前比较 generation 与写入方身份。
- **投影**（`packages/session/session-projection`）：`DshProjectionOwners` 持有按 key 的版本 /
  summary / joined 编制；`dshProjectionRead`/`seed`/`hydrate`/`cache`/`notice`/`live` 决定读与缓存是否可用。
- **文件系统**（`packages/fs/tool-fs`）：写入前 `resolveMutationTarget(runtime, backend, path, ..., callId, approve)`，
  在选定后端解析路径后交给内核 `checkPathPolicy`；受保护文件需要显式批准；`DshPathRefusal` 拒绝。
- **Cordis**（`vendor/cordis/src/{fiber,events,reflect,service,context}.ts`）：
  - `FiberEffects`（`dshX` 实例）：每个 effect 的注册/撤销都有内核句柄；`generation()` 返回 owner；
    `drain(run, {timeoutMs})` 清理；`drainTimeoutMs` 超时后资源留在句柄里。
  - `events.ts`：`plansEvent(mode, name, hooks)` 与 `DispatchPlan`（waterfall/serial/parallel）由内核
    计划分发顺序与回调生命周期；`joinDshObservers` / `publishDshObservers` 隔离回调异常。
  - `fiber.ts`：`dshFiberPublication`、`dshLoaderFiber`、`dshSaveFiberConfig`；`profile-scope.ts` 的
    `stagedRoot`/`registerRealm`/`visibleRealm` 等做作用域可见性与分阶段替换。
  - `verified-profile-tree`/`verified-profile-reload`/`verified-package-replacement` 负责树/重载的
    暂存、发布与失败隔离；`hmr-lane`、`manifest-refresh`、`overlays` 等类似。

### 8.3 内核"携带授权"的具体形态

- **Owner（[(generation, revision)]）**：`FiberEffects.generation()` 返回 owner；`DshAgentRegistrations`
  发 `AgentLease{id, index, generation}`，`announce` 后 `claimAnnouncement` 只可成功一次，
  `detach`/`finish` 返回 `DetachIntent`（keep/drop/notify）。
- **Receipt**：`DshSessionPublication.prepare(...)` 返回 {commit, release}；`JournalFile.reserve` 返回
  `index: bigint`，`settle(index, actual)` 校验 index 与当前 epoch；`DshPolicyReceipts.register(mode)`
  返回 `invalidate/pending/begin/confirm/forget` 一组单次凭据。
- **Epoch/Generation**：`JournalFile` 的 writer epoch 与 receipt；`DshStoreLanes` 的 lane；
  `DshChildRelay.capture()/publish(receipt)`；`DshSurface<S>` 的 append/replace 序号；
  `DshToolHistory.header(sequence, ...)`/`update(...)`。
- **闭包（一次性）**：`DshInboxClaims.begin(nextTurn)` 的 `takeStep/takeTurn/finish`、
  `DshSessionPublication.prepareBatch` 的 `commit/release`、`DshPtcDrive.enter()` 的
  `join`/`leave`、`DshBatchDrain.hold()/finish()`、`DshStartupBarrier.advance(...)`。

## 9. 测试与门禁（简要）

- 测试分层见 `docs/testing.zh.md`：单元测试（vitest，包内 `tests/` 和 `scripts/**/*.spec.ts`）、
  覆盖率门禁（`packages/*/*/src` 按文件 100%）、真实 API e2e、预期输出（`*.expected.e2e.ts`）、
  基准（`benchmarks/`，Linux PR gate 两阶段）、快照（`snapshots/`，录制会话回放，`snapshot.yml`）、
  Web 浏览器快照（`snapshots/web/`）。
- 规则强调：
  - 每个注册表都有 HMR 安全测试（对贡献 fiber 执行 dispose 并断言清理完成）。
  - 恢复测试按步骤区分失败分片前/后，证明失败分片不派生消息或副作用。
  - "验证外部世界，而非自我报告"；"测试真实入口路径"（构建后的 `lib/` 产物，普通 node 运行）。
  - snapshot 变更必须同 PR；`SessionEventMap` 与 `agent-loop` 变更要更新 TypeScript 与 Python SDK 投影。
- 脚本门禁（`scripts/verify-*.ts` 由 `run-gates.ts` 注册）包括：`verify-concrete-terms`、
  `verify-cordis-root`、`verify-empty-catch`、`verify-no-nested-ternary`、`verify-no-unknown-casts`、
  `verify-typed-errors`、`verify-export-jsdoc`、`verify-application-entrypoints`、
  `verify-translation-pairing`、`verify-doc-budgets`、`verify-agent-note-*`、包/依赖/宏检查等。
  与内核相关的是 `scripts/sedsh/prepare.mjs`、`runtime.mjs`、`smoke.mjs`、`check-session-lock.mjs`、
  `distribution.mjs`、`pack.mjs`。
- 每个 externally perceptible breaking change 立即记录 upgrade guide；源码/产物两个平面不混用。

## 10. 对 agentxx 的启示（先列要点，方案见 plan.md）

> 2026-12-25 用户确认的口径：**把整个 libagentxx 视为内核**，只对其中部分模块做形式化证明设计；
> 实现语言纯 C++，证明用 Lean 4 写模型；旧会话库丢弃；插件同步改造；事件与订阅重放纳入；
> 客户端暂不修改。下面的要点在 `plan.md` 里按这个口径展开。

- 把关心"谁当前能做什么"的部分写成**显式状态 + 纯、同步、无分配/无 I/O 的转移函数**；
  效果留在其余代码里；受检模块持有"谁当前可做什么"。
- 模块的 API 有两种：纯谓词（输入当前事实 → 判定）和带凭据的状态转移（每次转移后发新凭据/要求旧凭据）。
- 证明对象是控制逻辑：调用/结果配对、授权/单次绑定、取消围栏、日志发布、插件清理、收件箱认领、
  预算与压缩、事件与重放；不证明工具体、I/O、模型。
- 证明之外还要有：过程边界校验（配置/JSON/磁盘/线路）、属性与差分测试（模型 ↔ 实现的判定对照）、
  门禁与快照、明确的 trust base 声明与复核方法。
- 承载语言的现实约束（纯 C++23、无新依赖、性能）决定证明手段是"Lean 模型 + C++ 对齐 +
  生成测试向量与回放"，并把 C++ 实现本身、工具链与其余模块列入可信基（见 `plan.md` §3.5）。
