# 计划：以 libagentxx 整体为内核的形式化验证与架构重构

> 本计划在读完 `veridsh-analysis.md`、`agentxx-analysis.md` 与 `rationale.md` 后写。
> 2026-12-25 按用户多轮答复修订：不单独拆内核、纯 C++ 实现、Lean 证明、旧会话库丢弃、
> 插件同步改造、事件与订阅重放纳入范围、客户端可选复用；Lean 证明工程放 `agent/test/lean/`
> 并用独立脚本运行（不进 CI）、增加 ESBMC 检查、旧会话目录按现有失败路径处理（§8「已确认」）。
> 计划里的类比都来自两份记录里读过的代码与文档。

## 1. 背景

- agentxx 目前把「什么操作可以继续」的判断散在多个类与协程里：`ToolcallWrapNode` 的
  `PreparedToolCall`、`PermissionMiddlewareHandle` 的 `approvedTargets_`/`fullAuth`、`AgentRunner`
  的中断恢复循环、`Session`/`ViewHistory`/`LlmContext` 的序号与待写队列、`SessionInbox`/`InputLedger`、
  `AsyncWorkManager` 的状态标志、`PluginMount` 的一组布尔状态，以及 `SessionRuntime` 的重放缓冲。
  这些判断靠约定、`assertIoThread`、注释和测试维持；一次 `co_await` 之后能不能继续做，往往由
  调用点的检查顺序决定。
- veriDSH 的做法（`veridsh-analysis.md` §1、§3、§10）：把控制决策收进一个纯的、无 I/O 的、
  用 Verus 证明过的微内核（vHarness），宿主只做效果；每次从等待中回来都要再次出示仍有效的授权；
  授权、认领、发布、取消、清理都有一次性凭据（receipt/epoch/generation/owner）。
  三条保证 G1 上下文、G2 动作、G3 扩展覆盖了大部分状态机。
- **本次采用的规则（用户 2026-12-25 多轮确认）**：
  - 不单独拆出"验证内核"库；**把整个 libagentxx 视为内核**（即受验证系统本身）。
  - 只对其中**部分模块**做形式化证明设计；实现语言**纯 C++23**；证明部分用 **Lean 4** 写模型并机检。
  - 已有会话库**可以丢弃**，不做兼容与迁移。
  - 插件**同步改造**（内置插件与 `agent/plugins`）。
  - **事件与订阅重放**都在范围内。
  - 客户端暂不修改；能一并复用代码就复用。
  - Lean 证明代码放 `agent/test/lean/`，由独立脚本运行，暂时不接 CI。
  - 另外增加 ESBMC 对 C++ 转移函数的检查。
  - 旧会话目录：按现有逻辑，加载时记录日志并返回失败，客户端提示版本不兼容。
  - 阶段划分由实施者自行决定（§5 只是工作排序，不与用户约定分期）。
  - 审批按 `declare` 签发的 `CallToken`（槽位下标 + 代次）绑定一次，不按参数内容；
    状态机不记录参数，也不用 `tool_call_id` 建索引。
  - 等待的默认超时 0（不限）是预期设计，保留。
  - 完全授权（`fullAuth`）保留；权限模式做成可注册的接口，内置新增与插件自定义走同一入口。
- 收益：稳定性（状态机错用、迟到的批准或应答、半途崩溃后的状态被系统化拒绝，而不是靠运气）、
  安全性（批准只对一次执行生效、路径判定只有一个入口）、可维护性（判定集中、状态显式、
  行为可枚举可测试），并给"形式化验证严格证明"提供明确对象：选定的几个模块的 Lean 模型与不变量。

## 2. 现状调查

### 2.1 直接对照（详见 `agentxx-analysis.md` §8）

| veriDSH 机制 | agentxx 现状 | 结论 |
|---|---|---|
| 内核持有"谁现在能做什么"，宿主持句柄/凭据 | 判断分散在 ToolcallWrapNode + Permission + AgentRunner + Session + PluginMount | 需要抽出显式状态机与转移入口 |
| `SessionPublication`/`JournalFile` + epoch/receipt | `SessionStore` 单次事务 + `SessionWriterLease` + `ViewHistory` 待写队列 | 缺提交前缀、写入方 generation、帧校验 |
| `ToolControl` 全生命周期 + 一次性授权 | 三阶段 prepare/run/finalize + 复验 + `approvedTargets_` map | 缺一次性授权、统一取消判定、调用状态表 |
| `DshInboxClaims`、`RunLane.Activity` | `SessionInbox` + `pendingInputs_` + `CancelToken` + 各标志 | 缺认领凭据与 turn/step 状态机 |
| `FiberEffects`/`DshAgentRegistrations`（依赖、代次、清理回执/隔离） | `PluginMount` 的布尔 + `mount_seq` + lease | 缺依赖环检测、清理回执与隔离代次 |
| `DispatchPlan` 回调生命周期 + 异常隔离 | `EventBus` 直接分发 | 缺分发计划与订阅生命周期 |
| `DshStream` / `DshValueEnvelope` | `EventBridge` 流式定稿 + `ToolResult` 文本 | 流式发布与结果契约无受检状态机 |

### 2.2 这次方案要解决的关键问题（按重要性）

1. **工具调用/审批/取消/结果**（G2）：一次性授权（按调用身份）、取消围栏、结果只发布一次、
   调用与结果严格配对。
2. **会话单一真相**（G1）：把"展示历史 + LLM 上下文 + 元数据 + 输入收件箱"改成一份追加式会话日志 +
   派生投影（模型可见即已记录）；持久化带提交前缀与帧校验；恢复区分尾部撕裂与内部损坏。
3. **生命周期与凭据**（G1/G3）：turn/step 状态机、收件箱认领、异步任务投递一次、事件的发布/等待一次、
   插件挂载代次与清理回执、订阅重放与连接宽限。
4. **验证**：把选定模块的判定用 Lean 建模并机检证明不变量；明确"证明覆盖什么、什么仍是可信基"。

### 2.3 约束

- 实现语言：纯 C++23（MSVC/Clang/GCC、Android NDK、macOS），不引入新的运行库。
- Lean 4 与 ESBMC 只作为开发期的检查工具，不进运行时、不改变产品依赖；Lean 工程放
  `agent/test/lean/`，用 `agent/script/` 下的独立脚本运行，不进普通构建、不进 CI。
- 线程模型保持：agent 自己的 io 线程、host io 线程、插件线程；受检模块的状态只在拥有它的线程上访问。
- 性能不能倒退：转移逻辑是纯判断，不分配、不做 I/O；大对象不进状态机。
- 允许破坏性修改（用户已确认）：不抬兼容版本声明、不兼容旧程序、旧插件与旧会话库。
- 旧会话目录：加载时记录日志并返回失败，客户端据失败结果提示版本不兼容。

## 3. 方案总览

### 3.1 目标形态：libagentxx 整体作为内核，内部分出受检模块

```
    外部：模型 / 文件系统 / 插件代码 / 操作系统 / 客户端（可选复用）
    ┌────────────────────────────────────────────────────────────────────┐
    │ libagentxx（把整个库视为内核 = 受验证系统）                         │
    │  边界校验：配置、模型/工具 JSON、磁盘读取、线路包、插件参数          │
    │  ┌──────────────────────────────────────────────────────────────┐  │
    │  │ 受检模块（显式状态 + 纯转移 + 凭据 token，Lean 建模并证明）     │  │
    │  │ M1 Session   M2 Tool(+Policy)   M3 Task   M4 Event            │  │
    │  │ M5 Extension   M6 Subscriber                                  │  │
    │  └──────────────────────────────────────────────────────────────┘  │
    │  其余模块（不做形式证明，属于可信基）                               │
    │  模型调用、工具执行、I/O、插件加载、节点与协程调度、ASIO 等          │
    └────────────────────────────────────────────────────────────────────┘
```

- 不引入新的进程或动态库边界，也不做跨语言 ABI：受检模块和其余代码同在一个库里，
  靠"状态显式、转移集中、必须出示凭据"的接口约定区分。**整个 libagentxx 就是内核**，
  其余未形式化的部分是它的可信部分。
- 形式化证明的对象是选定模块的 **Lean 模型**（状态、转移、不变量）；
  C++ 实现与模型保持一致的办法见 §3.5。
- 凭据（token）仍是普通 C++ 类型（内部是槽位号 + 代次），只在 libagentxx 内部使用。

### 3.2 会话单一真相：事件日志 + 投影（G1 的彻底版）

现状：`ViewHistory`（展示）、`LlmContext`（模型上下文）、`SessionMeta`、`usage`、`SessionInput`
各自写入、各自持久化，`ViewHistory` 用待写队列保证 `absIndex = seq - 1`，`LlmContext` 用整表
覆盖写；持久化是两个独立写调用。

目标：**一份会话事件日志**，由受检模块授予的写入凭据提交：

- 事件种类（可判别联合，写入日志的每条事件都带 `seq`，单调递增）：
  `turn_started`、`step_started`、`user_message`、`system_snapshot`、`request_header`、
  `assistant_message`（含完整流式结算）、`assistant_attempt`（失败/重试/取消）、`tool_declared`、
  `tool_result`、`tool_canceled`（取消占位）、`approval_requested`、`approval_decided`（审计）、
  `input_admitted`、`input_claimed`、`input_dropped`、`usage_recorded`、`compaction_recorded`、
  `turn_ended`、`meta_changed` 等。
- **投影**（纯函数，读日志）：`deriveMessages(log)` → LLM 上下文；`deriveView(log)` → 展示历史
  （`ViewHistory` 的尾部窗口与分页改为投影的读取缓存）；`deriveTitle/Usage/ContextStats` →
  按需计算或缓存（缓存带版本号，失效条件明确）；`derivePairing(log)` → 工具调用/结果配对表。
  **模型可见即已记录**：任何进入模型请求的内容都能从日志重建。
- `ViewMessage`/`WireDelta` 仍是客户端接口，但由投影变化生成（流式期间是瞬态事件，不写日志，
  定稿后才有一条 `assistant_message` 事件，同 veriDSH 的 settlement）。
- 会话存储（SQLite，**新格式，不保留旧数据**）：
  - 新增 `journal` 表：`seq INTEGER PRIMARY KEY, frame_kind, frame_bytes BLOB, crc32, length`；
    写入在同一个事务内同时更新投影表（或先写日志、投影表可重建）；
    `meta` 记录 `committed_seq`（已提交前缀）、`generation`、写入方 `writer_epoch`。
  - 按用户决定：旧会话库**丢弃**，不写迁移代码；新程序用新的 schema 版本，不读旧库。
    加载旧会话目录沿用现有的失败路径：发现 schema 版本不是当前版本时记录日志并返回失败，
    失败经会话加载的结果交给客户端，客户端提示"版本不兼容"，旧目录由用户自行清理。
  - 恢复：先打开日志，校验帧长度与 CRC，区分"尾部不完整"（截断到最后完整帧，记一条恢复事件）
    与"中间损坏"（拒绝打开并进入只读/隔离）；投影表若落后则按日志重建缺失部分
    （或启动时校验 `committed_seq` 与投影行的 `last_applied_seq`）。
  - 跨进程写租约仍由 `SessionWriterLease` 承担；受检模块另存写入方 epoch（每次打开写会话领取一次），
    旧的 epoch 写请求被拒（防止同一进程里两个会话对象误用同一个库）。
- 序号：**日志 `seq` 成为唯一主序号**；`ViewHistory` 不再自己维护 `viewSeqCounter`，
  `absIndex` 由日志序号投影得到；`messagesVersion` 改名为日志版本（`log_seq` 投影值）；
  `deltaSeq` 是"已提交日志序号"在 wire 上的映射（仍然独立编号，但只由已提交日志派生）。
  重连增量补拉按日志序号/视图序号的关系计算（由 M6 判定可重放范围）。

> 这一步是重构量最大的部分（比状态机整理本身大）。它把 `Session`、`ViewHistory`、`LlmContext`、
> `SessionStore`、`EventBridge`、`HostEndpoint` 的同步逻辑都集中到"日志提交 + 投影"两个概念上，
> 同时消除了 G1 的多数缺口（配对、恢复、版本关系、派生状态陈旧）。

### 3.3 受检模块的契约

**受检模块里有什么**

- 显式状态：有限状态机的状态与少量计数器/槽位；标识符是整数或槽位句柄（`index + generation`）；
  不保存消息正文、工具参数、文件内容等大对象。
- 转移函数：`状态 + 事件 + 事实 → 判定 + 新状态 / 凭据`；不做 I/O、不抛异常、不分配内存
  （只用预分配槽位）、不加锁、不读系统时间/随机数（时间、随机由调用方当事实传入）。
- 两类接口并存（学 veriDSH）：
  - **纯谓词**：如 `check_path(roots, locks, lexical, resolved, write)`、
    `can_start_tool(active, limit, ...)`、对一组输入算判定或计划的 `plan_*`。
  - **状态机 + 凭据**：如 `prepare_publication(seq, count) -> Receipt`、`commit(receipt, seq)`、
    `grant_approval(call) -> Grant`、`dispatch(grant)`。

**受检模块外（= 其余 libagentxx 代码、未形式化的部分，属于可信基）**

- 所有 I/O、协程调度、定时器、网络、磁盘、模型请求、工具执行、插件代码；节点与中间件调度。
- 边界校验：配置、模型/工具 JSON、持久化读取、线路包、插件参数。
- 参数与规范化：参数正文、解析与规范化都留在调用方，受检模块**不保存参数**（正文或摘要都
  不进状态）；调用的身份由模块 `declare` 签发的 token 表示（`tool_call_id` 只留在调用方做
  消息配对）。审计记录可以带参数摘要，但不参与任何判定。
- 函数式投影（`deriveMessages` 等）不在证明范围内，但要有与旧行为对照的测试。

**每次 await 之后重新出示授权**

- 每一段等待（模型、工具、钩子、文件、总线应答）之后、继续之前，都要带当前代次/步号/凭据
  调一次受检模块的校验（`validate`/`authorize_*`）。取消会让 epoch 前进，旧凭据自然失效。
- 受检模块返回 `stale / wrong_epoch / canceled / not_allowed` 等判定码，调用方必须放弃操作并走收尾
  （写取消占位/结果等）。
- 凭据 token 用 C++ 类型约束：不可默认构造、只能移动、只能由模块签发的内部工厂创建；
  调用方只能传递不能伪造。

**错误与日志**：受检模块只返回枚举码（+ 少量数值），文案与日志由调用方映射。

### 3.4 受检模块（M1–M6）

> API 草图用伪代码给出；实现是纯 C++，Lean 模型见 §3.5。每个模块的不变量就是 §6 的证明义务。

#### M1 `SessionModule`（G1：会话日志/发布/轮次/收件箱/压缩/流式）

状态（每个 `Session` 对象一份，仅 io 线程访问）：

- `generation: u32`（会话对象代次）、`writer_epoch: u64`、`last_seq: u64`、`committed_seq: u64`
- `turn`: `Idle | Running { turn, step, epoch, phase } | Maintenance`
- `interrupts`: 有界槽位（`requestId, epoch, kind, payload_digest, state(open|resolved|expired)`）
- `inbox`: 条目 `id` 的 `queued/claimed/promoted/dropped` 与认领凭据
  （`claimId -> {target: next-turn|next-step, turn}`）
- `stream`: `None | Open { slot, reserved_id }`
- `compaction`: `None | InFlight { cut, span_end, receipt }`
- `pending_turn_close` / `idle_wake` 等

转移（摘）：

```
open(writer_epoch, last_seq, committed_seq) -> OpenAck | WrongEpoch
prepare_append(kind, first_seq, count) -> Receipt          // 只能 prepare 在 committed_seq+1 起的连续区间
commit(receipt, last_seq) -> Committed | StaleReceipt       // 只有 prepare 过的 receipt 能 commit 一次
release(receipt)                                             // prepare 后未 commit → 释放
validate_writer(writer_epoch) -> bool

begin_turn(input_claim) -> TurnToken
authorize_turn_input(token, turn) -> Ok | Stale
start_step(token, step) / end_step(token, step, tool_pairing_ok)
end_turn(token, outcome)
cancel(cause) -> new_epoch                                   // 取消推进 epoch，旧 token 全部过期

request_interrupt(kind, payload_digest) -> InterruptToken
resolve_interrupt(token, outcome) -> ResumeReceipt | Stale
expire_interrupt(token)

claim_input(target, ids[]) -> InputClaim                     // 一次认领；被认领的条目不可再认领
commit_claim(claim, accepted) / drop_items(ids[])
clear_inbox()

stream_begin(slot, reserved_id) -> StreamToken
stream_chunk(token, index, kind, len)                        // 只累计，不改历史
stream_finalize(token, final_digest) -> LogReceipt
stream_abort(token)

compaction_begin(cut, span_end) -> CompactionReceipt
compaction_commit(receipt, summary_seq, new_usage_fact) -> Ok | PairingBroken | Stale
compaction_abort(receipt)
```

不变量（节选，必须被证明）：

- `last_seq` 单调；`committed_seq <= last_seq`；只有 `prepare` 覆盖的区间能被 `commit`；
  `commit` 一次且区间一致；未提交的日志对观察者不可见。
- 同一时刻只有一个 `writer_epoch` 有效；`cancel` 之后 `authorize_*`/`grant`/`dispatch` 用旧 epoch 全部拒绝。
- 工具配对：`end_step` 成功要求本步声明的每个工具调用有且仅有一个终态结果（或取消占位）；
  否则返回缺失列表（调用方必须补齐后再试，或走 `repair` 写入终止事件）。
- `compaction_commit` 不允许 `cut` 落在未配对的 tool_call 中间；提交后投影派生的配对仍然完整；
  同一时刻只有一个压缩事务。
- `stream_finalize` 只能一次；定稿后才分配日志 `seq`；直播槽不占 `last_seq`。
- 输入条目终态一次；`claim_input` 给出的 `InputClaim` 消费一次；`promoted` 必须有已提交的日志事件
  支撑（日志先提交，投影再更新；或同一事务）。

#### M2 `ToolModule`（G2：工具调用、批准、取消、结果）+ `PolicyModule`

状态（每个步骤的批一份：步骤开始时由调用方打开、结束时关闭）：

- 声明槽位（有界，容量 = `toolParallelMaxConcurrency` 向上取整或配置上限）：
  `slot -> { generation, state, tool_hash, decision, grant }`（只有定长字段）
- 状态：
  `Declared → Decided{deny|ask|allow} → (ask: Asked → Resolved{allowed-once|rejected|cancelled|unavailable}) → Granted → Started → Settled{ok|error|aborted} → Published`
  （`CanceledBefore` / `CanceledAfter` 由 `cancel` 从中间状态转入。）
- 策略事实由调用方提供：`policy_decision(allow/deny/ask, reason_code)`；
  受检模块不读规则表，但**批准结果**（`allowed-once`）由模块作为一次性授权保存。

**调用身份由模块签发**：`declare` 每次分配一个槽位并返回 `CallToken`（槽位下标 + 代次），
此后的转移都出示这个 token。`tool_call_id` 不进模块，也不做任何唯一性检查：它只留在调用方的
调用记录里，用于消息配对与日志定位。同一会话里 `tool_call_id` 相同（例如每轮都从 `call_0`
开始，或压缩后重新编号）不影响状态机：每次声明都是新的槽位与新的 token；槽位回收后复用时
代次加一，旧 token 一律拒绝。一条 assistant 消息里出现重复 id 是消息格式问题，由模型调用前的
消息修复改名（`RepairMessages` 的体检正好查单条消息内的重复 id），缺失 id 由提供方补齐。
授权只认「这次调用被批准过」：`Grant` 一次性，绑定轮次、步骤与 epoch；不绑定参数内容。
参数在这之后被插件或中间件修改是预期行为，模块不因此作废授权。

转移（摘）：

```
declare(step, tool_hash) -> CallToken
decide(call_token, decision, reason_code) -> Ok             // 权限判定在参数修正之后给出
ask(call_token) -> AskToken                                 // 绑定 turn/step/epoch/call
resolve_ask(ask_token, outcome) -> Ok | Stale               // 一次；取消后过期
grant(call_token) -> Grant                                  // 仅 allow 或 allowed-once；一次性
dispatch(grant) -> DispatchToken | StaleGrant
settle(dispatch_token, result_status, result_digest) -> SettleToken
publish(settle_token) -> Ok | Once                          // 结果只能发布一次
cancel_all(epoch) -> CanceledCalls[]                        // 返回需要写占位结果的 token
cancellation_route(call_token, phase, started, is_error) -> keep|aborted|aborted_before_dispatch
step_end(step) -> Ok | MissingTokens[]
```

不变量：

- `CallToken` 只在对应槽位的代次有效时被接受；槽位回收后再次 `declare` 复用时，代次加一，
  旧 token 一律拒绝。
- `grant` 一次性；`dispatch` 只接受有效的 `grant`，`dispatch` 之后 `grant` 作废；`settle`/`publish`
  各一次。
- 取消（epoch 前进）后：未 `dispatch` 的调用直接 `CanceledBefore`（不发工具体）；
  `dispatch` 之后的调用按 `cancellation_route` 归类（已完成保留结果，未完成写取消信封）。
- 迟到的 `resolve_ask`（取消/过期之后）返回 `Stale`，不改变状态。
- 同一步的所有声明最终有终态，`step_end` 才能通过；返回的缺失项是 token，调用方用自己的
  调用记录对应到 `tool_call_id` 补占位。
- 槽位满时 `declare` 拒绝（fail-closed）。
- 记录到终态后回收；槽位复用时旧 token 失效。

**参数修改与权限判定的先后**（调用方遵守，状态机只给时点）：

1. 解析参数、`autoFixArgsType`、各中间件在 `onToolcallStart` 里改参数；
2. 然后才做权限判定（`decide` / `ask` / `resolve_ask`）并 `grant`；
3. 插件若要在批准之后改参数，走专门的接口（如 `onToolcallArgsAfterApproval`，在 `grant` 之后、
   `dispatch` 之前调用）；改动记入审计（插件、改前改后的参数摘要），不重新判定、不作废授权。

参数内容不进模块：`dispatch` 不再比较参数。

权限/路径策略（`PolicyModule`，随会话/agent）：

- **权限模式**是一等概念：每个模式有 `mode_id`、来源（内置 / 插件注册）与一个判定函数。
  内置模式保留现有的两种行为：按规则表逐目标判定（允许 / 拒绝 / 询问，含会话路径隔离与
  配置拒绝路径）与**完全授权**（`fullAuth`，置位后到关闭前都允许）。后续新增的内置模式
  与插件注册的自定义模式走同一接口。
- 模式实现（判定函数）在受检模块之外：调用方或插件提供"事实 → 判定"，
  模块只保存当前 `mode_id`、模式代次与判定记录。谁提供、是哪一版，都随判定记录写进日志。
- 插件注册模式经 `ExtensionModule` 的挂载凭据登记；卸载时随挂载一起撤销；重名拒绝。

```
list_modes() -> ModeInfo[]                       // mode_id、来源、是否需要询问
register_mode(mode_id, source, token) -> ModeToken | Duplicate   // 插件经挂载凭据注册
unregister_mode(mode_token)                      // 卸载时撤销，推进 mode_generation
set_mode(session, mode_id) -> Ok | UnknownMode   // 切换推进 policy_generation
decide_target(session, tool_hash, target) -> Decision{allow, deny(reason), ask, target_kind}
remember(rule) / forget(...)                     // 规则变更推进 policy_generation
set_full_auth(true, AskToken) -> Ok | Stale      // 完全授权保留；置位要来源
disable_full_auth() -> Ok                        // 随时可关；推进 policy_generation
check_path(roots, locks, lexical, resolved, write) -> allow|requires-approval|deny
```

- 不在模块里保存规则表本体（调用方提供快照 + 版本）；模块保存 `policy_generation`、
  当前模式与 `mode_generation`、`full_auth` 及其凭据来源（一次已 resolve 的询问结果）、
  审批一次性记录。`decide` 的结果与 `policy_generation` 绑定；规则或模式变更后旧 `grant`
  如果还没 `dispatch`，要重新判定（`dispatch` 校验代次）。
- 模式被移除（卸载）后，仍指着它的会话在下一次判定时得到 `StaleMode`，先 `set_mode`
  切到可用模式再判定；未切换前按拒绝处理。

#### M3 `TaskModule`（G1/G2：异步任务/投递/收件箱认领）

状态：`task_id -> { state: Submitted|Queued|Running|Finished|Canceled|Failed,
queue_key, deadline, claimed_result, waiter_count, delivery_state }`（`AsyncWorkManager` 持锁调用；
锁仍然有效，模块只管状态迁移与判定，不负责加锁）。

转移：`submit`, `admit(queue)`, `start`, `finish(terminal, result_digest)`, `cancel(claim_result)`,
`claim_result(token)`, `register_waiter`, `resolve_waiter(token, outcome)`, `deliver(token)`,
`expire`, `prune(token)`。

不变量：终态一次；终态后不可再改结果/再取消；`deliver` 只成功一次；等待者存在或有
`claim_result` 时投递只给等待方/只发事件，不同时写会话；取消与完成的先后决定结果（单判定）。
任务表有界，回收只回收终态。

收件箱（与 M1 共用或独立）：`claim` 一次、`commit` 一次、`rollover` 只在轮次结束时发生。

#### M4 `EventModule`（G2/G3：事件中心、等待、定时器）

状态：`event_name_hash -> { state: open|ended|removed, owner, publish_mask, seq }`、
等待 `wait_id -> { state: pending|fulfilled|expired|canceled, group }`、定时器 `timer_id -> { armed, due }`。

转移：`define`, `publish(owner, value_len)`（校验发布权限与状态）、`end(owner)`, `remove(owner)`,
`watch(...) -> WaitToken`, `fulfill(wait_token)`, `expire(wait_token)`, `cancel_wait(token)`,
`arm_timer(owner)`, `fire_timer(token)`（过期/取消后返回 stale）, `cancel_timer`。

不变量：结束/移除后不能再发布；一个等待最多完成一次；只有有效 owner 能发布/结束/移除；
`end`/`remove` 对已终态事件只生效一次；定时器在取消后触发无效。

#### M5 `ExtensionModule`（G3：插件/挂载/注册/分发）

状态：`instance(id) -> { state: Loading|Running|Stopping|Stopped|Destroyed, lease_count, generation }`；
`mount(agent_id, seq) -> { state: Mounting|Active|Unmounting|Released|Quarantined, generation,
sealed, registrations[] }`；依赖图边集；分发计划 `plan_id -> { mode, listener_ids[], cursor }`。

转移（摘）：

```
load_instance(id) -> InstanceToken
begin_mount(agent_id, instance_id, generation) -> MountToken
register(mount_token, kind, item_id) -> RegistrationToken   // sealed 之后拒绝
seal(mount_token)                                            // 冻结注册；返回快照
unmount_begin(mount_token) -> RevokeToken                    // 立刻吊销：所有旧 token 的后续调用拒绝
cleanup_complete(revoke_token) -> Released | NotDrained      // lease 归零才 Released
cleanup_timeout(revoke_token) -> Quarantined                 // 资源保持隔离，不重用代号
begin_generation(agent_id, instance_id) -> MountToken         // 上一代 Released/Quarantined 才允许
check_dependencies(new_edges) -> Ok | Cycle
lease_acquire(instance_token) -> LeaseToken / lease_release(lease_token)
plan_dispatch(mode, event_hash, listener_ids) -> PlanToken
next_listener(plan_token) -> ListenerToken | Done
leave_listener(listener_token)
dispose_callback(token)                                       // 分发中释放按约定处理
```

不变量：

- 注册必须带当前 `MountToken` 且未 `seal`；`unmount_begin` 后任何使用旧 token 的注册/执行/删除都被拒；
- 清理完成要求 `lease_count == 0`；超时进入 `Quarantined`，在收到清理回执前该实例的新代号/新挂载
  被拒（"资源保持隔离"）；依赖边无环，卸载按依赖逆序；
- 分发计划的监听者集合快照在计划时固定；`next_listener` 每步一次；`leave_listener` 只对已取出的
  listener 有效；计划关闭后不再派发。

#### M6 `SubscriberModule`（IO：关注、重放、连接宽限）

状态（`SessionRuntime` 一份）：`subscribers(conn_id) -> { focus, watermark, attached }`；
`published_seq`、`retained_from_seq`（由调用方告知缓冲窗口）、`grace` 状态。

转移：`attach(conn, focus) -> SubToken`、`detach`、`publish(seq)`、`ack(sub, seq)`、
`replay_request(sub, after_seq) -> Range{from,to} | FullSync | Stale`、`begin_grace(conn_set)`、
`expire_grace() -> CancelToken`（一次）、`reconnected(conn)`。

不变量：重放范围只能落在已发布且仍在缓冲窗口内的区间；`detach` 后不再发布；`expire_grace`
只能取消一次且只有全部连接断开时；`ack` 不倒退。

### 3.5 形式化验证：Lean 4 模型 + 纯 C++ 实现

#### 3.5.1 Lean 模型与证明

- 在 `agent/test/lean/` 建 Lean 4 工程（Lake）。每个受检模块一个文件（`M1Session.lean`、
  `M2Tool.lean`、`M3Task.lean`、`M4Event.lean`、`M5Extension.lean`、`M6Subscriber.lean`），
  定义：
  - 状态的归纳类型/结构（与 C++ 的状态字段同名、同语义）；
  - 转移函数（`step : State → Event → Option (State × Outcome)` 或等价形式，用纯函数写）；
  - 不变量谓词 `Inv : State → Prop`，以及安全性质（例如"已用过的 grant 不再被接受"、
    "取消后旧 epoch 转移一律返回 stale"）；
  - 证明：初始状态满足不变量；每一步保持不变量；由此推出安全性质
    （Lean 的归纳证明，`lake build` 机检）。
- 证明不引入项目自加公理；确有必要的假设写进"可信基"（§3.5.4）。
- 版本固定在仓库里（Lean 工具链版本、依赖版本）；由 `agent/script/` 下的独立脚本跑
  `lake build` 与测试向量生成，不进普通构建、不进 CI。

#### 3.5.2 C++ 实现与模型对齐

- C++ 侧把受检模块写成"状态结构体 + 转移函数"，转移逻辑与 Lean 的定义一一对应
  （函数名、状态名、判定码有映射表，放在 `agent/test/lean/README.md` 或各模块文件头）。
- 只允许通过转移函数改状态：状态结构体的字段私有或放在模块类里，外部拿不到可写引用；
  调用方拿到的只有判定码和 token。
- 模块的其余能力（真正的 I/O、日志、字符串、存储）留在同文件/同模块的"效果"函数里，
  不属于 Lean 模型，但必须调用相应的转移函数作为前置条件才能执行。
- 代码评审约定：改动受检模块的状态或转移，必须同一变更里更新 Lean 模型与证明。
- `agentxx_test boundaries` 增加检查：不允许绕过模块 API 改状态字段、不允许伪造 token 等。

#### 3.5.3 一致性验证（模型与实现之间）

- **Lean 可执行规格 → 测试向量**：Lean 里的转移函数是可求值的，用 Lean 生成
  （穷举小状态空间 + 随机采样长序列）的"事件序列 → 判定结果"向量，提交到 `agent/test`
  （或作为生成物随证明工程提交）；C++ 测试回放这些向量，逐条比对判定。这样 C++ 与模型
  出现漂移时会被测试抓住。
- **C++ 侧属性测试与模型测试**：用同一套事件生成规则写随机测试；调试构建里断言不变量；
  确定性 trace 回放（产品运行录制的事件序列作为回归资产）。
- **ESBMC 有界检查**（用户已确认要做）：对 C++ 的转移函数写一个入口与断言（不变量、数组与
  位置不越界、无溢出与未定义行为），由 ESBMC 按步数展开状态空间检查；需要无界结论时可试
  k-归纳选项。范围限定在受检模块的纯转移函数（不含 I/O、线程、动态分配）。它和 Lean 证明
  互相补充：Lean 证明覆盖完整状态机与任意步数，ESBMC 检查的是真实的 C++ 代码本身。
  用 `agent/script/` 下的独立脚本运行，展开步数与结论一并记录。
- **注入测试**：日志损坏（尾部撕裂/中间翻转）、重复提交、迟到应答、并发取消/拒绝、
  插件卸载超时、事件重复发布等，都用定向测试覆盖。

#### 3.5.4 证明覆盖与可信基（如实写明）

- **被证明的**：Lean 模型里的状态机与不变量（数学上机检）。
- **未被证明的**：C++ 实现代码本身、编译器/工具链、libagentxx 的其余模块、插件、操作系统、
  模型。C++ 实现与模型的一致性靠 §3.5.2 的结构约定与 §3.5.3 的测试绑定；文档不把 C++ 实现
  说成"已证明"。
- 这与 veriDSH 的取舍相似（它也把编译器、求解器、wasm 运行时、宿主观测列为可信），
  只是我们的证明对象是 Lean 模型，而实现是同一仓库里的 C++ 代码。
- 如果以后要更强，可以再考虑 Lean 的可执行规格与代码生成/提取，但本轮不做。

#### 3.5.5 落地顺序

1. 先写 M2（工具/审批/取消）与 M1 的 turn/中断部分 Lean 模型与证明；同时把 C++ 的对应状态机
   整理出来（§5 阶段 0–1）。
2. 再加 M1 的日志/投影/压缩/流式（阶段 2）。
3. 再加 M3/M4/M6（阶段 3）、M5（阶段 4）。每块按"Lean 模型与证明 → C++ 实现与接入 →
   测试向量与回放 → 独立脚本检查（Lean + ESBMC）"推进。

### 3.6 C++ 侧 API 形态示意

```cpp
namespace agentxx::agent {

// 凭据：不可伪造，只能由受检模块的内部工厂签发；只可移动。
template <class Tag>
class Token {
public:
    Token(Token&&) noexcept = default;
    Token& operator=(Token&&) noexcept = default;
    Token(const Token&) = delete;
    Token& operator=(const Token&) = delete;
private:
    friend class ToolModule;  // 各模块自己的签发入口
    uint32_t slot_{0};
    uint32_t generation_{0};
};

using ToolGrant      = Token<struct ToolGrantTag>;
using InputClaim     = Token<struct InputClaimTag>;
using PublicationId  = Token<struct PublicationTag>;
...

// 状态显式、转移集中；只在所属线程/锁内调用；不做 I/O，不抛异常。
class ToolModule {
public:
    Result declare(CallId, ToolId) noexcept;
    Result decide(CallId, Decision) noexcept;
    Result ask(CallId, AskToken*) noexcept;
    Result resolve_ask(AskToken, ApprovalOutcome, ToolGrant*) noexcept;
    Result dispatch(ToolGrant, DispatchToken*) noexcept;
    Result settle(DispatchToken, ResultStatus, Digest, SettleToken*) noexcept;
    ...
private:
    State state_{}; // 纯数据；字段不对外可写
};
}
```

- 受检模块是普通 C++ 类型，挂在原来就该持有它的对象上：
  `Session` 持 `SessionModule`、`ToolcallWrapNode` 的批持 `ToolModule`、
  `AsyncWorkManager` 在锁内持 `TaskModule`、`EventHub` 持 `EventModule`、
  `PluginManager`/`PluginMount` 持 `ExtensionModule`、`SessionRuntime` 持 `SubscriberModule`。
- 所有调用 `noexcept`、`[[nodiscard]]`、结果用枚举值表示，不用异常做控制流。
- 跨线程：事件投递到拥有线程后再调用模块（字段仍由原线程/锁保护），调试构建里断言线程。

### 3.7 与 veriDSH 的取舍

**照搬的（精华）**

- 三条保证 G1/G2/G3 当作不变量清单的主干：配对与发布（G1）、一次性授权与取消围栏（G2）、
  挂载代次与清理隔离（G3）。
- "每次 await 后重新出示仍有效的授权"；receipt / epoch / generation / owner 凭据；
  过期或重复使用一律拒绝。
- 证明范围与可信基明确写出；证明不引入项目自加公理；证明工程与文档可复核。

**改掉的（因地制宜）**

| veriDSH 做法 | agentxx 做法 | 原因 |
|---|---|---|
| 独立验证微内核 + WebAssembly + JS 适配器 | **整个 libagentxx 视为内核**，其中部分模块做形式化证明 | 用户要求不区分内核；C++ 代码同库内直接调用，无解释层 |
| Rust + Verus 证明可执行内核 | 纯 C++ 实现 + **Lean 4 模型证明** + ESBMC 检查 | 实现语言要求纯 C++；Lean 用于证明模块级状态机，ESBMC 检查 C++ 转移函数 |
| 内核运行时持有句柄表 | 状态嵌在所属对象里，凭据是 C++ token | 沿用 agentxx 的所有权与线程模型，没有进程级单例 |
| JSONL 会话日志 | SQLite 里追加 `journal` 表 + 投影表 | 复用现有 SQLite 存储与查询；事务天然覆盖帧与提交前缀 |
| Cordis 全插件与服务 | agentxx 的插件管理器/挂载/中间件链 | 保留现有扩展模型，改的是生命周期与注册授权 |
| 审批 seam、路径 jail 等独立包 | 合并进 `PolicyModule` + `check_path` 谓词 | agentxx 的权限模型是工具权限声明 + 中间件，收拢到一个判定入口 |
| 批准绑定参数的字节快照（`approveArguments`）与 `checkBody` 参数复核 | 批准绑定调用 token（槽位下标 + 代次）与意图（工具、声明目标），不比对参数内容 | 参数在批准后被插件或中间件修改是预期行为；意图授权一次即可 |
| 固定的审批服务（`ApprovalService`） | 权限模式可注册：内置按规则判定与完全授权，插件可新增自定义模式 | 保留完全授权，同时给后续内置模式与插件模式留接口 |
| 客户端按 op 维护副本 | 本轮不做；能复用的代码顺手复用 | 用户暂不考虑修改客户端 |

**加大力度的（更彻底）**

- 把"展示历史 + LLM 上下文 + 元数据 + 输入台账"合成一份会话事件日志 + 纯函数投影，
  消除双写与派生状态陈旧（`agentxx-analysis.md` §3 的多数缺口随之消失）。
- 凭据在 C++ 类型层面不可伪造（move-only token + 私有构造），把"必须出示有效授权"从约定变成
  类型约束。
- 事件中心、订阅重放、连接宽限也纳入受检模块（M4/M6），不再只覆盖工具调用。
- 把模块边界规则纳入 `agentxx_test boundaries` 的脚本检查，防止改造后重新长回旧写法。
- 除 Lean 模型证明外，还用 ESBMC 直接检查 C++ 转移函数，覆盖一部分"模型对了、实现写错"的风险。

## 4. 边界与兼容

- 内部 API、中间件接口、插件 ABI、wire 协议、FFI 均可破坏性变更（用户已确认）；每次破坏性变更
  照旧在 `docs/zh-cn/design/` 记录并更新测试。
- **会话数据**：旧会话库**丢弃**，不写迁移代码。新格式按新 schema 直接发布；加载旧会话目录
  沿用现有的失败路径：记录日志并返回失败，错误经会话加载结果交给客户端，客户端提示
  "版本不兼容"；旧目录由用户自行清理。
- **插件**：同步改造，内置插件与 `agent/plugins` 一起改；旧插件 ABI 不保留兼容。
- **客户端**：不在本轮范围；若受检模块的类型/投影逻辑便于客户端复用，可顺手复用，不做强制要求。
- **等待超时**：权限询问、中断等待、后台任务等默认超时 0（不限）是预期设计，保留不改；
  受检模块不读时钟，不按时间判失效，只按 epoch 与凭据判 Stale。
- **权限模式**：完全授权（`fullAuth`）保留为内置模式，按规则表判定保留；权限模式可注册，
  后续新增内置模式与插件自定义模式用同一接口。
- **调用身份**：状态机里的调用身份是 `declare` 签发的 `CallToken`（槽位下标 + 代次），
  不用 `tool_call_id`，也不查它。一条消息内的重复 id 由 `RepairMessages` 改名，缺失 id 由
  提供方补齐；同一会话里出现相同 id 按不同的调用处理（各自一个 token，互不共享授权）。
- 配置：模块容量/限制（槽位上限、并发上限、缓冲窗口）属于可调部署参数，走现有配置键体系并
  写进 `config-keys.md`；语义常量（状态机规则）不进配置。
- 模块边界检查：`agentxx_test boundaries` 新增规则（不得绕过模块转移函数改状态、不得伪造 token、
  不得在非拥有线程调用），可由 grep/编译期检查执行。

## 5. 分阶段实施

> 阶段划分与顺序由实施者自行决定（用户不关心中间阶段分配，只要求把事做完）；下面只是工作排序，
> 可按实际情况调整。每一阶段都可单独提交与回退；按依赖排序：M2 最独立，先做；M1 依赖面最大，
> 第二阶段；之后是任务/事件/重放；插件 ABI 最后动。每个阶段都带 Lean 模型与证明、ESBMC 检查。

### 阶段 0：地基与 Lean 证明设施

- 新增 `agent/test/lean/`：Lean 4 工程（Lake）与第一个最小模型（M2 的
  `Declared → Decided → Granted → Started → Settled → Published` 的状态结构），
  带不变量与证明；固定工具链版本。
- 新增独立脚本（`agent/script/`，Windows 与 Linux 各一份）：跑 `lake build`、生成测试向量、
  跑 ESBMC 检查；不进普通构建、不进 CI，失败时退出码非 0。确认 Windows 与 Linux 上都能跑。
- C++ 侧：在 `ToolcallWrapNode`/工具调用路径抽出显式状态结构与转移函数（先保持现有行为），
  凭据 token 类型落地；新增 `agentxx_test` 测试模块（如 `state_machine`）用于回放 Lean 生成的
  测试向量。
- `boundaries` 加模块边界规则；`docs/zh-cn/design/verification.md` 写骨架：受检模块、
  不变量表、可信基、如何跑 Lean。
- ESBMC 接入：对一个 C++ 转移函数写入入口与断言，定下调用参数（`--function`、`--unwind`、
  属性开关）与结果记录方式，并脚本化。
- 验证：构建能编出 libagentxx；`agentxx_test` 相应模块过；独立脚本跑 `lake build` 与
  ESBMC 都通过；测试向量能回放。

### 阶段 1：工具调用与审批（M2 + M1 的 turn/中断子集）

**改什么**

- `ToolcallWrapNode`（`toolcall.cpp`）：`PreparedToolCall` 的散字段换成 `ToolModule` 槽位 +
  token（`declare` 返回的 `CallToken`；`PreparedToolCall` 同时记下 `tool_call_id` 与 token，消息
  配对用 id，状态转移用 token）；`prepareToolCall` 改为：解析参数 → `autoFixArgsType` → 中间件在 `onToolcallStart` 里
  改参数 → 权限判定（调用方给事实）→ `decide` →（ask 时）中断/审批 → `grant` →（可选）
  批准后修改接口 → `dispatch(grant)` → 执行 → `settle` → `publish`。参数正文一直留在调用方，
  状态机里不记参数。`step_end` 检查配对，取消路径由 `cancel_all` 给出应补占位的 token 列表
  （调用方用自己的记录对应到 `tool_call_id`；替代散落的补占位逻辑）。
- `PermissionMiddlewareHandle`（`permission.cpp`）：`approvedTargets_` map 删除，改为
  `ToolModule`/`PolicyModule` 的一次性 grant 与决策记录（决策记录只用于展示与审计）；
  `fullAuth` 保留为 `PolicyModule` 的内置权限模式，置位要一次已 resolve 的询问结果，可随时关闭；
  `remember` 规则变更走 `PolicyModule` 并推进 policy generation；`checkToolPermission` 的
  允许 / 拒绝 / 询问结果改由当前权限模式的判定函数给出（内置两种：按规则表判定、完全授权；
  插件可经 `register_mode` 注册自定义模式）；路径判定统一归 `check_path`（调用方在选定后端
  解析路径，传入 lexical/resolved）。
- 中间件接口（`middleware_handle.h`）：把参数修改的时点写清楚——`onToolcallStartFunc` 的修改
  在权限判定之前生效；新增一个批准后的修改入口（如 `onToolcallArgsAfterApproval`），在
  `grant` 之后、`dispatch` 之前调用，改动记入审计（插件、改前改后的参数摘要）；
  `onToolcallEndFunc` 只做结果呈现/内容改写且需满足模块给出的结果契约。
- `AgentRunner`（`agent_runner.cpp`）：中断循环改为 `SessionModule` 的 interrupt 槽位；
  `ReqInterrupt/RespInterrupt` 的应答必须带请求 id 与 epoch 校验，取消后迟到应答被
  `resolve_interrupt` 判 Stale（等待默认超时 0 不限，保留）。
- 重复调用检测（`findConsecutiveRepeatCallKeys`）：保留为纯函数，判定事实喂给模块
  （或模块单独维护每链哈希计数）；触发后走 `ask` 流程，结果是一次性 grant。
- `PermissionMiddlewareHandle::reverifyApprovedTargets` 删除（由 `dispatch(grant)` 与
  一次性 grant 替代）。

**验证**

- M2 + 中断的 Lean 模型与证明（不变量：grant 一次性、token 代次（槽位回收后旧 token 拒绝）、
  取消围栏、配对、终态一次）。
- 测试：权限/工具/取消/中断现有模块（`agent/test` 相应模块）更新；新增状态机模型测试
  （回放 Lean 生成的向量）、竞态测试（取消 vs 批准、取消 vs 结果）、槽位复用（旧 token 失效）、
  槽位满、重复 resolve/publish；批准后修改接口的审计记录测试。
- 性能：新增/更新 benchmark 场景（每次工具调用的决策开销），要求相对现状没有可测退化。

**退出条件**：上述测试全绿；`approvedTargets_` 与复验路径删除；没有绕过模块的"直接放行"路径；
独立脚本能复跑 Lean 证明与 ESBMC 检查；C++ 转移与 Lean 模型的对齐映射已写进文档。

### 阶段 2：会话事件日志 + 投影 + 轮次/收件箱/压缩/流式（M1）

**改什么**

- `Session` / `LlmContext` / `ViewHistory`：数据源改为事件日志；`LlmContext` 变成
  `deriveMessages(log)` 的缓存视图；`ViewHistory` 变成 `deriveView(log)` 的窗口缓存；
  写入入口从"直接 append/replace/truncate"改成 `SessionModule.prepare_append` → 日志提交 →
  投影失效；`messagesVersion` → 日志版本；`msgId` 由日志序号派生；`streamingView` 改为
  M1 的流式槽位（chunk 不写日志，定稿写入 `assistant_message`）。
- `BaseAgent::runTurnAsync` / `AgentRunner`：turn/step 走 `SessionModule` 的 TurnToken；
  每个 await 之后 `authorize_turn_input`；取消只走 `cancel(cause)`（epoch 前进）；
  `rolloverLeftoverNextStepInputs` 改为 M1 的 `end_turn` 内转移；`channel_savedGraphData` 等
  字符串图数据键改为模块的有界 interrupt 槽（或类型化记录）。
- `SessionInbox` / `InputLedger` / `Session::pendingInputs_`：统一到 M1 的 inbox 认领状态机；
  `input_admitted/claimed/promoted/dropped` 作为日志事件写入（投影出输入台账）。
- `SummarizationMiddlewareHandle`：压缩开始/提交/中止分别调
  `compaction_begin`/`compaction_commit`/`compaction_abort`；压缩摘要写成日志事件；
  `graphDataKey_LLMTokenUsage` 变成提交事件里的 usage 事实（`compaction_commit` 要求重写用量，
  防止"压缩后仍判超限"）；压缩子代理的中断也走 M1 interrupt 槽。
- `SessionStore`：新 schema（旧库丢弃，不写迁移）；新增 `journal` 表与 `committed_seq`/
  `generation`/`writer_epoch`；写入：一帧 = 一条事件（或一批）；调用方算帧字节 + CRC32 + 长度；
  提交成功后才更新投影表/内存投影；恢复按 §3.2 的规则；`SessionWriterLease` 保留，`epoch`
  进模块。
- `EventBridge` / `HostEndpoint` / `SessionRuntime`：delta 从"写入时直接发"改为"投影变化 /
  已提交日志事件派生"（流式 chunk 仍可即时发但必须带 stream 槽位 id）；重连补拉按日志序号
  计算；`SubscriberModule`（阶段 3）接管重放范围；`ViewHistory::collectRange` 由投影读取替代。
- 会话标题/用量/上下文统计：由日志投影，带版本；去掉重复缓存（或缓存带源版本号，满足 G.4）。

**验证**

- M1 的 Lean 模型与证明（序号/提交前缀/单一写入 epoch/配对/压缩 cut/流式一次/认领一次）。
- 测试：日志恢复（截断尾部、翻转中间字节、重复提交）、投影与旧行为对照（同一交互序列的
  `ViewMessage`/LLM messages 与旧实现等价，作为迁移期对比测试）、压缩不破坏配对、
  崩溃注入、`agentxx_test` 全量回归；快照/序列化格式变化更新。
- 性能：日志帧编码/CRC 与投影刷新的基准；确认每轮写入路径没有明显退化（批处理 + 提交时刷盘）。

**退出条件**：旧的双写路径删除；恢复测试全绿；Lean 证明可复跑；文档更新。

### 阶段 3：异步任务、事件中心、订阅与重放（M3/M4/M6）

- `AsyncWorkManager`：`TaskModule` 接管状态迁移；`finishEntry` 拆成 `finish` + 凭据化
  `deliver`；一次性投递、等待者优先、`cancel` 与 `finish` 的单判定；任务表的 prune 只删终态。
- `EventHub`：`EventModule` 接管事件状态/等待/定时器；`publishValueEx`/`endEventEx` 的权限
  判定与 owner 能力；等待完成一次；定时器触发带凭据（取消/过期后 stale）。
- `SessionRuntime` / `HostEndpoint`：`SubscriberModule` 的关注、进度、重放与宽限期；
  `FocusTable`/`ConnectionTable` 的变更只经模块；断线宽限到点只取消一次；重放范围由模块判定。
- `SessionInbox` 认领部分若阶段 2 未完成则在此收尾。
- 验证：M3/M4/M6 的 Lean 模型与证明 + 模型测试（随机 submit/cancel/finish/wait/deliver 序列、
  事件发布/结束/等待交错、重连/宽限交错）；现有 async/event/io 测试模块更新。
- 退出条件：旧标志位路径删除；证明通过；测试全绿。

### 阶段 4：插件与扩展（M5）

- `PluginManager` / `PluginMount`：
  - 挂载生命周期换成 `ExtensionModule` 的 `MountToken`/`RevokeToken`/`RegistrationToken`；
    `PluginxxScopeRef` 的 `mount_seq` 换成模块签发的 token（旧字段直接替换，不保留兼容）；
  - 注册（工具/权限/提示词/图节点/事件订阅/资源）全部带 token 并受 `seal` 约束；
  - 卸载：`unmount_begin` 立即吊销 → 调插件 unmount → lease 归零 → `cleanup_complete` →
    `Released`；超时 → `Quarantined`（资源隔离，新代号/新挂载被拒直到回执）；
  - 依赖：插件依赖声明进模块，`check_dependencies` 拒绝环；加载/卸载顺序按依赖拓扑；
  - 分发：`EventBus`/中间件/广播的监听者分发改走 `plan_dispatch`；回调异常隔离与"分发中释放"
    按计划语义处理。
- 插件 ABI（`plugin_api.h` 及各 vtable）变化：vtable 调用带模块 token；旧插件不兼容。
- 内置插件与 `agent/plugins` 同步改；测试插件同步。
- 验证：M5 的 Lean 模型与证明 + HMR 安全测试（fiber dispose 后注册清理）按新语义重写 +
  插件测试更新 + 故障注入（unmount 超时、清理失败、依赖环）。
- 退出条件：旧路径删除；全部插件编过并测试；证明通过。

### 阶段 5：收尾与发布

- 全量不变量清单对照（§6）；用独立脚本跑一遍全量检查（Lean 证明、ESBMC、测试向量回放）；
  文档：`docs/zh-cn/design/verification.md`
  （模块、不变量、可信基、如何跑 Lean）、`docs/zh-cn/design/index.md` 结构说明、
  `docs/zh-cn/design/plugins.md`（新 ABI）、`docs/zh-cn/develop.md`（如何跑证明与复核）、
  `AGENTS.md` 加模块纪律；
- 清理：删除废弃的中间实现、旧标志、旧测试替身；`agentxx_test` 全量与 benchmark 复测；
- 风险回顾与遗留事项写入 `work.md`。

## 6. 验证清单（证明与测试）

### 6.1 形式化（按模块，Lean 模型）

| 编号 | 模块 | 不变量（必须机检） | Lean 文件 |
|---|---|---|---|
| M1-a | SessionModule | 日志序号单调；提交前缀只增；receipt 一次且范围一致；单一 writer epoch | `agent/test/lean/M1Session.lean` |
| M1-b | SessionModule | turn/step 单活动车道；旧 epoch 授权一律拒绝；取消优先 | 同上 |
| M1-c | SessionModule | 工具调用/结果配对；压缩 cut 不切配对；压缩提交改写用量；流式定稿一次 | 同上 |
| M1-d | SessionModule | 收件箱认领一次/终态一次/待确认语义 | 同上 |
| M2-a | ToolModule | 声明→决策→授予→派发→结算→发布 顺序；每步一次 | `agent/test/lean/M2Tool.lean` |
| M2-b | ToolModule | grant 一次性；token 代次（槽位回收后旧 token 拒绝）；授权不绑定参数内容；取消后未派发拒派发、已派发按 route | 同上 |
| M2-c | PolicyModule | 决策与 policy generation 绑定；模式切换与移除推进代次；fullAuth 保留、须有 AskToken 来源且可关闭；路径判定规则 | 同上 |
| M3-a | TaskModule | 任务终态一次；终态不可改；投递一次；等待者/会话二选一 | `agent/test/lean/M3Task.lean` |
| M4-a | EventModule | 结束/移除后不可发布；等待完成一次；owner 权限；定时器 stale | `agent/test/lean/M4Event.lean` |
| M5-a | ExtensionModule | 挂载 token/注册 seal/卸载吊销/清理回执/隔离代次 | `agent/test/lean/M5Extension.lean` |
| M5-b | ExtensionModule | 依赖图无环；lease 归零才能释放；分步计划一次 | 同上 |
| M6-a | SubscriberModule | 重放范围合法；detach 后不发布；宽限过期取消一次 | `agent/test/lean/M6Subscriber.lean` |

### 6.2 一致性、测试与门禁

- **Lean → C++ 测试向量**：Lean 生成（穷举小状态空间 + 随机采样）的"事件序列 → 判定"向量
  提交为黄金文件；C++ 测试逐条回放比对。
- **C++ 属性测试与模型测试**：随机事件序列、调试断言状态不变量。
- **ESBMC 有界检查**：每个受检模块的转移函数写入口与断言（不变量、位置不越界、无溢出），
  由独立脚本跑 ESBMC；展开步数与结论写进 `verification.md`。
- **确定性 trace 回放**：产品运行录制的事件序列作为回归资产。
- **边界校验测试**：配置/工具 JSON/线路包/磁盘损坏；日志恢复注入；插件清理超时注入。
- **并发/竞态测试**：取消 vs 批准、取消 vs 结算、超时 vs 应答、断线 vs 宽限、卸载 vs 调用、
  事件发布 vs 取消等待。
- `agentxx_test` 全量 + 新增模块 + 现有模块回归；`agentxx_test boundaries` 加入模块边界规则
  （不得绕过转移函数改状态、不得伪造 token、不得在非拥有线程调用）；`config_keys` 更新。
- 性能：`agent/benchmark` 增加场景（工具调用决策路径、日志提交/投影、任务投递、事件发布），
  记录基线；门槛：转移开销相对现状无可测退化（目标 O(1)、无分配）。
- 文档：`verification.md`、`index.md`、`plugins.md`、`AGENTS.md` 同步（中文基准，英文同步）。

## 7. 风险与应对

| 风险 | 影响 | 应对 |
|---|---|---|
| Lean 模型与 C++ 实现漂移 | 证明覆盖不到真实行为 | 状态/转移一一映射表；Lean 生成测试向量回放；每次改状态机必须同步改模型；review 清单 |
| Lean/ESBMC 工具链成本高 | 开发与合并变慢 | 证明工程独立目录（`agent/test/lean/`）、独立脚本运行、可缓存；不进普通构建与 CI；版本固定；阶段 0 先小范围验证 |
| 只证明了模型，C++ 仍是可信 | 对"严格证明"的期待落差 | 文档明确证明覆盖与可信基；ESBMC 直接检查 C++ 转移函数；后续可评估 Lean 提取 |
| ESBMC 只覆盖有界步数、需要手写入口 | 结论被误读成"全部已证明" | 只对纯转移函数写入口；记录展开步数与前提；结论里写明它不替代 Lean 证明 |
| 旧会话目录/旧插件不兼容 | 用户升级后旧数据打不开、旧插件加载失败 | 已确认丢弃与同步改造；加载旧会话记日志并返回失败、客户端提示版本不兼容；插件与示例一起改 |
| 受检模块范围膨胀 | 证明与维护成本失控 | 只对"权限与顺序"类状态机建模；不把 I/O、大对象拉进模型；按模块分期、可单独停下 |
| 其余 libagentxx 代码仍可能写错 | 证明不能防所有错误 | 模块边界 token 类型 + 断言 + 边界测试 + 评审；不可证明部分如实列为可信基 |
| 日志 + 投影改造破坏现有测试 | 大量回归 | 旧会话库直接丢弃，新 schema 从零；等价性对比测试；阶段内独立提交可回退 |
| 性能退化（CRC、投影、提交刷盘） | 体验下降 | 批处理、增量投影、CRC 只对新增帧、提交边界选在轮次/批而非每条消息；基准门槛 |
| 中间件/插件 ABI 破坏引起生态断裂 | 用户需适配（已接受） | 版本声明、文档、内置插件与示例插件同步更新；不留双轨 |
| 线程/所有权错误（模块被跨线程调用） | 状态损坏 | 状态按拥有者内嵌；`assertIoThread` 等价断言；调试构建 trap；评审与测试 |
| 阶段过大导致半成品 | 长期不可用 | 阶段按"可编译、可测试、可回退"切分；每阶段结束更新 `work.md` 并全量回归 |

## 8. 已确认

### 用户确认（2026-12-25，第一轮）

1. 不单独拆内核：**整个 libagentxx 视为内核**，只对部分模块做形式化证明设计。
2. 实现语言**纯 C++**；证明部分搭配 **Lean**。
3. 已有会话库**可以丢弃**，无需兼容与迁移。
4. 插件**同步改造**。
5. **事件与订阅重放**要做。
6. 客户端暂不修改；能方便同步重构、复用代码的也可以做。

### 用户确认（2026-12-25，第二轮）

7. Lean 证明代码放 `agent/test/lean/`，用独立脚本执行；CI 暂不管。
8. 阶段由实施者自行决定，只要求完成任务，不关心中间阶段分配。
9. 可以增加 ESBMC 做检查。
10. 旧会话目录：按现有逻辑，加载时记录日志并返回失败，客户端提示版本不兼容。

### 用户确认（2026-12-25，第三轮）

11. M2 不保存参数正文（第三轮）；第四、五轮改为按调用签发的 token 绑定，参数与摘要都
    不进状态机（见 14、18）。
12. 等待的默认超时 0（不限）是预期设计，保留。
13. 完全授权（`fullAuth`）保留；权限管理模式可以自定义实现，供后续新增内置模式或插件注册。

### 用户确认（2026-12-25，第四轮）

14. 审批按调用绑定一次，不按参数内容；状态机不记录参数（也不记参数摘要）。
15. 权限判定放在参数修正、其他模块改参数之后；批准后参数被插件或中间件修改是预期行为。
16. 批准后提供接口让插件改参数，改动入审计。

### 用户确认（2026-12-25，第五轮）

17. 状态机不做重复 id 检查（不要又变成散落各处的重复检查），先定下同会话同 id 的处理。
18. 调用身份改为模块 `declare` 签发的 token（槽位下标 + 代次）：`tool_call_id` 不进状态机，
    也不以它建索引；同会话同 id 按不同调用处理（各自一个 token，互不共享授权）。
19. 消息层：一条消息内的重复 id 由 `RepairMessages` 改名，缺失 id 由提供方补齐。

没有待确认的问题，可以直接进入阶段 0。
