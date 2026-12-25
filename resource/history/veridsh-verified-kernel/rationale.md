# 理念、原理与预期效果

> 这份文件回答两组问题：
> - veriDSH 为什么这样做（理念）、靠什么做到（原理）、这样做能得到什么（预期效果）；
> - agentxx 要重构的模块现在为什么会出问题（缺陷原因），改完之后是什么样子（预期效果）。
>
> 事实与出处见 `veridsh-analysis.md` 与 `agentxx-analysis.md`；方案、步骤与验证清单见 `plan.md`。

## 1. veriDSH 的理念

### 1.1 要保证的是控制决定，不是模型回答

veriDSH 是 DeepSeek Harness（DSH）的一个分支，它在原版之上加了一个用 Verus 证明过的 Rust
微内核 vHarness（`veridsh-analysis.md` §1、§3）。它证明的不是模型会不会答错，也不是工具本身
做得对不对，而是 harness 自己的控制决定：

- 什么状态下允许什么操作（授权、认领、发布、取消、加入、重试、删除、替换）；
- 哪些事实必须一起变化（一次调用与一条结果、一次授权与一次执行、一次发布与一个写入方代次）；
- 谁当前有效（epoch / revision / generation / receipt 有一个不匹配就拒绝）；
- 什么时候必须拒绝（迟到的批准、越过取消的继续、损坏日志后继续、超时的清理）。

一句话：把"现在谁能做什么"从各处调用点里拿出来，放进一个纯的、无 I/O 的小内核，用证明器
机检它。

### 1.2 三条保证当作要证明的东西

README 把三条规则写成用户能看懂的话，架构文档把它们写成三条保证（`veridsh-analysis.md` §1）：

| 保证 | 对外说法 | 要成立的不变量 |
|---|---|---|
| G1 上下文 | 保持对话完整 | 每次工具调用都有结果或取消标记；新指令在本批结束后生效；恢复会话时隔离未完成的工作；日志写入达到所需序号后才发布检查点；恢复区分尾部撕裂与日志内损坏 |
| G2 动作 | 只执行你批准的操作 | 每次授权只用一次，只对当前轮次与已批准的参数有效；迟到的应答不能复活已取消的运行；受管文件工具检查工作区路径，写入前比对原文件 |
| G3 扩展 | 隔离重载前后的插件 | 内核拒绝循环依赖；跟踪资源清理进度；清理超时则资源继续隔离 |

三条保证既是文档里的承诺，也是证明义务（哪些不变量必须成立）和测试清单。每条都能对应到
具体的检查函数或状态机（`veridsh-analysis.md` §3.4 的适配器分类表）。

### 1.3 主程序可信但可能出错

内核不证明主程序（DSH 的 JS 代码）。内核接受的事实——aborted、started、isError、current、
live——都由主程序上报。内核的作用是：主程序在没出示有效授权时推不动关键状态。内核也不
阻止已经交给操作系统的操作（发出去的执行、写下去的文件）继续完成；`docs/SECURITY_DIFFERENCES.md`
明确承认这一点。这样分工是因为：错误代价高、状态空间小的部分是决策，证明预算花在那里。

### 1.4 把证明范围和可信基写清楚

`docs/sedsh/ARCHITECTURE.md` 写明：证明针对控制逻辑，没有项目自加的公理，九个 crate 共
discharged 1,995 条检查（Verus 0.2026.08.23、Rust 1.97.1）；可信的是编译器、求解器、标量 ABI、
wasm 运行时、主程序的观测。发布的是编译产物：清单里有 wasm 的字节数、sha256 与工具链版本，
运行时核对摘要、无 import 与导出名（`veridsh-analysis.md` §3.1、§4）。写清可信范围的作用是：
读的人知道哪些结论能依赖、哪些不能。

### 1.5 把约定变成可机检的东西

除证明之外，配套的工程做法与 DSH 的准则一致（`veridsh-analysis.md` §6）：

- G.3：能用脚本检查的新规则同时加检查；
- G.4：只存状态，派生值用函数算；
- G.8：让类型无法表示无效状态；
- 时序不承载正确性：正确性来自显式状态与显式调用点，不靠 microtask 或定时器的先后。

## 2. veriDSH 的原理

### 2.1 纯决策内核 + 主程序做效果

内核不碰 I/O、不读时钟、不做大块分配；它接收主程序报上来的事实，给出判定（枚举、布尔）、
新状态与凭据。效果（等模型、读文件、写磁盘、调插件）全部留在主程序。内核接口只有两类
（`veridsh-analysis.md` §3.3）：

- **纯谓词**：输入事实，返回判定或计划，不保留状态。例如
  `checkPathPolicy(lexical, resolved, roots, locks, write) → deny | requires-explicit-approval | allow`、
  `dshApprovalDispatch(aborted, never, same)`、`dshSummaryTransaction`（cap / positions / pairing /
  locked / owner / stability / rejection）、`plansEvent(mode, name, hooks)`、
  `dshValueEnvelope`、`dshApplyFinalContent`。
- **状态机句柄**：内核保存状态，主程序拿句柄，句柄的方法就是受检的状态转移。例如
  `ToolControl`（begin / enter / ask / policy / guard / approveArguments / checkBody /
  prepareStorage / dispatch / canonical / resultEnvelope / cancellationRoute / checkOutput / finish）、
  `DshSessionPublication`（prepare 返回 commit / release 闭包）、`JournalFile`
  （reserve / settle / end / quarantine）、`FiberEffects`、`RunLane.Activity`、`DshStream`、
  `DshInboxClaims`、`DispatchPlan`、`DshStoreLanes`。

### 2.2 凭据：没有有效凭据就不能继续

状态转移发放一次性凭据，后面的转移必须出示它；不匹配就拒绝（`veridsh-analysis.md` §8.3）：

- **receipt**：`DshSessionPublication.prepareBatch(events)` 返回 `{commit, release}`；
  `receipt.commit(log.length)` 校验序号；中途失败在 `finally` 里 `release()`。
- **epoch 与 generation**：`JournalFile` 的 writer epoch 与 index（`settle(index, actual)` 校验）；
  `DshStoreLanes` 的 lane；`FiberEffects.generation()` 返回 Owner；
  `DshAgentRegistrations` 的 AgentLease 带 generation。
- **一次性闭包**：`DshInboxClaims.begin(nextTurn)` 得到 takeStep / takeTurn / finish；
  `DshPtcDrive.enter()` 的 join / leave。
- **一次性决定**：审批结果是 `allowed-once`，只对这一次调用有效；`claimAnnouncement` 只成功一次。

凭据是内核产出的值，主程序只能传递不能构造。这是"主程序可能出错"的前提下结论仍然可信的原因。

### 2.3 每次等待之后重新出示授权

内核调用之间主程序会 await 模型、回调、文件；回来之后必须先向内核出示仍有效的授权
（`veridsh-analysis.md` §1、§8.1）：

- 工具调用：`cancellationRoute(0, aborted)` 拒绝在已取消时启动；`checkBody` 在启动前复核参数
  身份；工具体返回后 `cancellationRoute(1, aborted, started, isError)` 决定保留结果还是改写成
  取消信封；`finish` 在发布时若凭据已过期（`StaleChildResult`）就拒绝。
- 轮次：`agent-loop` 在每个模型或回调步骤前后调 `activity.authorizeTurnInput(turn)`。
- 会话发布：`publication.validate()` 在可能重入的取值之后重新确认。
- 空闲唤醒：`latchDshIdleWake` / `claimDshIdleWake` 领取一次。

由此得到一条能检查的规则：取消、超时或换代都会推进 epoch；旧 epoch 的凭据全部无效；迟到的
批准、应答、结果都被拒。

### 2.4 取消与过期：统一一个判定

取消不是"每次读一下 cancelToken 检查"，而是内核状态的变化：取消推进 epoch，之后所有带旧
epoch 的转移都被拒绝。这样，取消与应答、超时与应答、卸载与调用的竞争，不需要每个调用点
自己猜谁先谁后——只有一个判定，结果是确定的。

### 2.5 G1 的做法：日志 + 提交前缀 + 分帧

- 会话日志是模型所见上下文的唯一来源，"模型可见即已记录"。
- 写入先申请（`prepare` / `reserve`），提交时校验序号（`commit(log.length)`、`settle(index, actual)`），
  失败释放（`release` / `end`）。
- 日志分帧带字节长度与 CRC32；恢复时区分"尾部不完整"（截断到最后完整帧）与"日志内损坏"（拒绝）；
  写方 generation 防止旧写方覆盖新内容。
- 检查点只在日志达到所需序号之后才发布（`DshCompletionDrain`、`DshDirectorySyncs` 同步目录）。
- 工具调用与结果配对有内核记录（`DshToolHistory`、`ToolControl` 的终态）；压缩用
  `dshSummaryTransaction` 校验位置、配对、锁、稳定与拒绝条件。
- 结果形状有内容约定：`dshValueEnvelope`、`checkOutput`、`finalizeContent`、`dshMaterialization`。

### 2.6 G3 的做法：效果有句柄，清理有期限与隔离

- 每个注册都通过内核句柄（`FiberEffects`），撤销也走句柄；`generation()` 标识一代。
- `drain(run, {timeoutMs})`：清理同步开始；期限到了还没清完的资源留在句柄里（隔离），不再
  分给新一代；清理的确认保护下一代。
- 依赖关系送给内核，由内核拒绝循环依赖并给出卸载顺序。
- 事件分发由 `plansEvent` 与 `DispatchPlan` 先确定监听者快照，再按 waterfall / serial / parallel
  顺序执行；回调异常由 `publishDshObservers` 隔离。

### 2.7 从证明到运行：wasm、薄适配层、摘要链

- 证明对象是 Rust 微内核源码：Verus 把规范写在代码里，验证条件交给 SMT 求解器。
- 编成只有 4 个导出、没有任何 import 的 wasm（240,571 字节，sha256 `4103c792...ff41e`）；
  主程序经 op 与若干 words 调它。适配器是薄层：只把返回值解释成枚举、布尔、凭据、闭包，
  不自己保存判定依据。
- 发布前核对：`runtime.json` 与每个适配器文件的 sha256；wasm 的字节数、摘要、无 import、导出名
  （`scripts/sedsh/runtime.mjs` 的 `verifyRuntime`、`verify`、`vh:smoke`）。
- 主程序侧另有配套测试：单元测试、按文件 100% 覆盖率、e2e、快照回放、基准，以及一批脚本检查
  （`docs/testing.zh.md`）。

## 3. veriDSH 的预期效果

### 3.1 被系统性排除的错误

- **上下文失配**：有 tool_call 没有结果、结果重复、压缩切断配对、恢复后重跑已完成的调用。
- **授权误用**：一次批准用两次；批准的是路径而执行的是别的内容；取消之后批准才到。
- **越界继续**：轮次取消后继续写；超过期限的清理没完成就开始了下一代插件。
- **损坏日志后照常工作**：半个帧、字节翻转、旧写方覆盖新内容。
- **认领或投递重复**：同一条输入被两处认领；任务结果既写会话又发给等待者。

这些不是"测试没覆盖到"，而是写成不变量并由证明器机检。仍有可信基（编译器、求解器、运行时、
主程序观测），但范围写得清楚。

### 3.2 得不到的

- 不保证模型、工具实现、操作系统、主程序本身正确；
- 不保证已经交给操作系统的操作不完成；
- 不覆盖原生插件、shell 命令、主程序里的凭据（`SECURITY_DIFFERENCES.md` 列出了已知差异）。

### 3.3 代价

- 受检逻辑要改写成纯状态机（无 I/O、无分配、状态显式），这是主要工作量。
- 证明工具链与证明编写成本；改状态机就要改证明。
- 适配层必须严格按返回值走，不能"再试一次绕过"。
- 状态与接口重排带来破坏性变更（旧数据、旧插件、旧接口）。

### 3.4 对 agentxx 的取舍

agentxx 只取能实现的部分（`plan.md` §3.7）：三条保证当不变量清单；纯谓词 + 状态机句柄两种接口；
凭据 token 只能在模块内部签发；每次 await 后重新出示授权；日志 + 提交前缀 + 帧校验。证明用
Lean 4 写模型（`agent/test/lean/`），实现是纯 C++23，另用 ESBMC 检查 C++ 转移函数；不引入
wasm 与跨语言 ABI。

## 4. agentxx 的缺陷原因与预期效果

### 4.0 五个共同原因

1. **判断散在各调用点**。正确性靠"调用顺序 + 注释 + 单线程 + 测试"维持。同一个判断分在
   prepare、run、finalize、取消、错误回调几个位置，多一条路径就漏一处。
2. **检查与使用之间隔着 await**。`cancelToken->is_cancelled()`、`isTurnActive()`、`state_ ==`
   都是读一次值；等待回来之后这个值可能已经变了（取消、超时、另一个协程插入）。没有
   "授权在等待之后是否还有效"的制度。
3. **状态用若干布尔和可选字段拼出来**，语法允许无效组合：`PreparedToolCall` 的 `shortCircuit`、
   `parallelSafe`、`needRun()`；`PluginMount::Entry::MountState` 的四个布尔；`AsyncWorkEntry`
   的 enum 加若干 `internal` 字段。
4. **派生值存了多份**：`title`、`usage`、`contextTokens`、`pendingInputCount`，以及三个各自推进
   的计数器（`messagesVersion`、`viewSeqCounter`、`deltaSeq`）。读的一方不总能说清哪个是真值。
5. **没有针对这些约定的检查**：`agentxx_test boundaries` 查不出"绕过状态机改字段""伪造凭据"
   "在不是拥有者的线程上调用"，只能靠评审。

下面的小节按 `plan.md` 的六个受检模块说明：现在怎么做、为什么会错、会出什么错、改完是什么样。

### 4.1 M1 SessionModule：会话日志、投影、轮次、收件箱、压缩、流式

**现在的结构**（`agentxx-analysis.md` §3、§6）

- `Session` 聚合三份数据：`LlmContext`（类型化消息 + 每条的消息 id + `messagesVersion`，节流
  写入数据库）、`ViewHistory`（尾部窗口、`viewSeqCounter_`、`msgIdCounter_`、只记下标的待写
  队列 `pendingViewOps_`、直播项 `streamingView`）、`SessionMeta` 与 `ContextStats`。
- `SessionStore` 每个会话一个 SQLite 库，表为 `view_message`（追加写）、`llm_context`（单行
  整体替换）、`meta`、`store`、`usage`、`session_input`；写入入口是 `appendViewMessage`、
  `updateViewMessage`、`rewriteViewMessages`、`saveLlmMessages`；`kSchemaVersion = 4`。
- 轮次：`BaseAgent::runTurnAsync`（`base_agent.cpp:1639`）顺序做：取会话并绑定线程 → 建会话
  `EventBus` 与 `EventBridge` → 写输入与 `persistNow("user-input")` → 新建 `CancelToken` →
  `AgentRunner::run` → 收尾（`finishTurn`、`turn.end`、`rolloverLeftoverNextStepInputs`、
  `persistNow("turn-end")`、`TurnEnd`）。
- 中断：`AgentRunner::run` 把中断节点与参数写进 graphData 并序列化到
  `channel_savedGraphData`；子代理走 `ReqSubagentBatch`，其余走 `ReqInterrupt/RespInterrupt`；
  工具结果缓存在 `graphDataKey_interruptToolcallCache`，resume 后按 `tool_call_id` 直接复用。
- 压缩：`SummarizationMiddlewareHandle` 的 `runCompaction` / `compactSessionContext` /
  `onModelcallRunFunc`，内部有 `splitRecentByTokenBudget`、`hardTruncate`，靠
  `graphDataKey_LLMTokenUsage` 避免压缩后仍判超限。
- 收件箱：`SessionInbox`（`q-N` 队列、合并窗口、`i-N` 待处理输入）、`Session::pendingInputs_`、
  `InputLedger`（`session_input` 表）、`InputLedger::locallyAdmitted_`。

**缺陷原因**

1. **同一份历史分两处写，各自写入数据库**。展示历史由 `pendingViewOps_` 与节流刷新写入，
   LLM 上下文由 `saveLlmMessages` 整段替换；SQLite 事务只保证一次调用内的原子，两次调用之间
   崩溃就会出现"展示历史有、LLM 上下文没有"或相反。没有"一批变更到齐才算提交"的提交序号。
2. **没有帧格式与写入方代次**。`SessionWriterLease` 只做跨进程互斥（文件锁），不管同一进程里
   内存中的会话对象是否还是合法写入方（`SessionClaims` 只管占用）；库里没有帧长度与 CRC，
   恢复只能整行读，区分不了尾部撕裂与中间损坏。
3. **配对靠"扫描最后一条带 tool_calls 的 assistant 消息"**。补写占位的地方有三处：prepare 失败、
   取消分支、中间件错误回调（`insertAbortedToolResults`）；重复执行、resume、跨轮交错没有
   统一的记录；调试构建里的检查只打警告。
4. **轮次与中断没有受检状态机**。`CancelToken` + `AgentRunner` 中断循环 +
   `SessionRuntime::cancelTurn` + `phase` 标志一起表达"这轮还在不在、取消后能否继续"；
   `ReqInterrupt/RespInterrupt` 的总线 reqId 只做请求匹配，不表达"这个应答属于哪个轮次与代次、
   是否已作废"。等待默认不限时（超时 0）是预期设计，保留。
5. **收件箱有四份记录**：`SessionInbox::items_`、`Session::pendingInputs_`、`session_input` 表、
   `locallyAdmitted_`。`loadPending` 靠"跳过已在队列的 id"去重，没有认领凭据。
6. **压缩靠命令式分支与字符串键**：阈值、切点、是否重写用量都写在中间件里；"切点不落在未配对
   的调用中间""提交必须写入新用量""失败不改历史""同一时刻只有一个压缩事务"不是可检查的条件。
7. **派生值多处缓存**（见 §4.0 第 4 条）。

**会出什么错**

- 崩溃后展示历史与模型上下文不一致；恢复后模型看到的上下文缺一段。
- 取消、中断、重试路径漏补一条结果 → 上下文里有 tool_call 没有结果，下一次请求被服务商拒绝
  或模型接着猜。
- 迟到的中断应答或批准作用于已经取消的轮次。
- 压缩切断工具调用配对，或压缩后仍判超限（`AGENTS.md` §5 的已知问题）。
- 重启后同一条输入被注入两次，或一条待处理输入丢失。

**预期效果（重构后）**

- **一份追加式日志是唯一来源**：`deriveMessages(log)`、`deriveView(log)`、`deriveTitle`、
  `deriveUsage`、`deriveContextStats`、`derivePairing` 都是纯函数；模型可见即已记录。
- **写入受凭据约束**：`prepare_append(kind, first_seq, count) → Receipt`，
  `commit(receipt, last_seq)` 一次，`release(receipt)`；`committed_seq` 单调；只有 prepare 覆盖
  的区间能提交；未提交的日志对观察者不可见；`writer_epoch` 每次打开领取，旧 epoch 的写入被拒。
- **轮次与取消**：`begin_turn → TurnToken`、`authorize_turn_input`、`start_step`、`end_step`、
  `end_turn`；`cancel(cause)` 推进 epoch，旧 token 全部失效；取消后未出示新授权的继续一律被拒。
- **配对**：`end_step` 要求本步声明的每个工具调用有且仅有一个终态（结果或取消占位），
  否则返回缺失清单，由调用方补齐或走修复；不再依赖各路径自觉补占位。
- **流式**：`stream_begin / stream_chunk / stream_finalize / stream_abort`；块不占日志序号；
  定稿只能一次。
- **压缩**：`compaction_begin / compaction_commit / compaction_abort`；切点不能落在未配对的调用
  中间；提交必须带新的用量；提交后派生配对仍完整；同一时刻只有一个。
- **收件箱**：`claim_input` 给出 `InputClaim`，消费一次；条目终态一次；`promoted` 必须有已提交
  的日志事件支撑。
- **存储与恢复**：新 schema，`journal` 表存 `seq / frame_kind / frame_bytes / crc32 / length`，
  `meta` 记 `committed_seq / generation / writer_epoch`；恢复先校验长度与 CRC：尾部不完整就
  截断到最后完整帧并写一条恢复事件，中间损坏就拒绝打开并隔离；投影表落后按日志重建。
- **旧会话目录**：加载时记录日志并返回失败，客户端提示版本不兼容。

### 4.2 M2 ToolModule + PolicyModule：工具调用、审批、取消、结果

**现在的结构**（`agentxx-analysis.md` §4）

- 工具定义 `XXToolBase` 声明 `maxRetry`、`repeatCallCheck`、`supportsParallel` 等属性；
  `ToolcallWrapNode::baseRun` 先 `prepareToolCall`（`toolcall.cpp:599`），再 `runToolCallBody`
  与 `finalizeToolCall`。
- `prepareToolCall`：查中断缓存 → 找工具 → 解析参数并注入 `sessionId` 与 `tool_call_id` →
  `prepareToolInvocation`（`autoFixArgsType` → 经总线 `ReqToolPermissionCheck` 问权限 →
  连续重复调用检查走 `requestInterrupt`）→ `ReqPermissionReverify` 复验。
- `PermissionMiddlewareHandle`：`checkToolPermission` 对每个目标 `explainTarget` 得
  Allow / Deny / Ask；Ask 走 `ReqPermission/RespPermission`；批准后按 `(toolName, toolCallId)`
  把声明目标记进 `approvedTargets_`；`reverifyApprovedTargets` 重新解析声明目标并比较。
  `fullAuth` 在"全授权且允许"时由 `setFullAuthorized(true)` 直接置位。
- 取消：`CancelToken` 传入，执行前后各查一次；`runToolBatch` 给每个并发子协程一个
  `cancellation_signal`；`catchErrorAsync` 把异常与取消转到补占位路径。

**缺陷原因**

1. **批准没有一次性约束，也不按会话清理**。`approvedTargets_` 是按 `(toolName, toolCallId)`
   的 map，条目没有清理或过期；"这一次批准只能用于这一次执行"的规则不存在，取消之后也不会
   作废。同一个 `tool_call_id` 再次出现（重试、resume、复用 id）时旧批准还在；表里也没有
   分轮次、分步骤的信息，跨轮同名 id 会命中旧条目。
2. **参数修改与权限判定的先后只写在调用链里**。实际顺序（中间件 `onToolcallStartFunc` →
   解析参数 → `autoFixArgsType` → 权限判定）符合"先修参数、再判权限"，但没有成文约定；
   批准之后也没有"允许插件再改参数"的显式入口与记录，`onToolcallEndFunc` 还能改结果。
3. **等待没有围栏**。问与答只靠 reqId 配对；取消与否看 await 之后的 `cancelToken` 检查。
   取消与应答谁先到，取决于调用点的检查顺序。等待默认不限时（超时 0）是预期设计，保留；
   缺的是等待回来后的一次授权校验。
4. **"是否已开始执行"没有单一事实源**。veriDSH 里这个事实决定取消时保留结果还是改写为取消信封；
   agentxx 里它散在 `PreparedToolCall`、局部变量、`completedToolcallIds`、`isCancel` 四处，
   取消占位又由三处分别补写。
5. **状态是可选字段与布尔的组合**：`shortCircuit`、`interrupt`、`repeatHit`、`parallelSafe`、
   `startMs` 放在一个结构里，`needRun()` 等各自解释，可以出现语义上不成立的组合。
6. **权限状态没有版本**：规则表、`fullAuth`、会话路径隔离是可变状态；哪一条规则、哪一版规则
   做出了某个决定，只有日志；`fullAuth` 可以从应答直接置位。判定方式只有写死的规则表一种，
   没有"权限模式"这个可替换的概念，新增做法只能改中间件。
7. **路径判定分散**：权限中间件的 `explainTarget`、`SessionFsIsolation`、配置的拒绝路径、
   工具自己的路径检查各管一段，没有"先在选定的后端解析路径再统一判定"的顺序。

**预期效果**

- **一条单向状态序列**：`Declared → Decided →（Asked → Resolved）→ Granted → Started
  → Settled → Published`，取消从中间状态转出；所有转移经 `ToolModule`，状态字段不对外可写。
- **一次性授权，按调用 token**：`declare` 签发的 `CallToken`（槽位下标 + 代次）是调用身份；
  `resolve_ask` 产出 `Grant`，绑定轮次、步骤、epoch 与这个 token；`dispatch(grant)` 只认这一个
  grant；用过即作废；`settle`、`publish` 各一次。
- **调用身份**：`tool_call_id` 不进状态机，也不按它查重，它只在调用方的调用记录里用于消息配对。
  同一会话里 `tool_call_id` 相同（如每轮都有的 `call_0`）按不同的调用处理：每次 `declare` 一个
  新槽位、一个新 token；槽位回收后复用时代次加一，旧 token 被拒，旧授权不能再用。一条消息内的
  重复 id 由 `RepairMessages` 改名、缺失 id 由提供方补齐（消息层的事）。
- **参数与判定的先后**：解析修正 → 中间件改参数 → 权限判定 → 批准 →（可选）批准后修改入口
  （记审计）→ 派发。状态机不保存参数；批准后的参数修改是预期行为，不作废授权。
- **取消围栏**：`cancel` 推进 epoch 后，未 `dispatch` 的调用直接转 `CanceledBefore`（不执行工具）；
  已 `dispatch` 的按 `cancellation_route` 归类（保留结果、改写为取消，或标为派发前取消）；
  迟到的 `resolve_ask` 返回 `Stale`。
- **配对**：`step_end` 只有本步声明全部有终态才通过，否则给出缺失清单。
- **策略模块**：`decide_target` 的结论与 `policy_generation` 绑定；规则变更（`remember` /
  `forget`）推进代次，未派发的旧授权需要重新判定；路径判定统一为
  `check_path(roots, locks, lexical, resolved, write)`。**权限模式**成为显式概念：保留的内置
  模式有按规则表判定与完全授权（`fullAuth`）两种；模式可注册，插件经挂载凭据登记自己的
  模式，卸载时撤销；切换模式或移除模式推进代次，仍指着已移除模式的会话在下一次判定时得到
  `StaleMode`。`fullAuth` 保留，置位要一次已 resolve 的询问结果，随时可关闭。
- **等待与超时**：等待默认超时 0（不限）保持不变；受检模块不读时钟，等待结束后只按 epoch
  与凭据判 Stale。
- **槽位满时拒绝声明**（fail-closed），不再扩大表或忽略。

### 4.3 M3 TaskModule：后台任务与投递

**现在的结构**（`agentxx-analysis.md` §6.2）

`AsyncWorkManager` 的任务表 `entries_`（展示字段 + `internal`：规格、取消令牌、队列键、计时、
回调、lease），每队列 FIFO 的 `queues_`、`runningPerQueue_`、`queueQuota_`、`seq_`；
`submit`（任意线程加锁）、`pump`、`armDeadlineTimer`、`startNow/setDelay`、`start`、
`finishEntry`（唯一终态入口）、`cancel`、`cancelByOwner`、`pruneFinishedEntriesLocked`、
`waitTerminal`、`deliverAsyncWorkResult`。

**缺陷原因**

1. **状态迁移散在多个函数里**：`state` 枚举加 `internal` 里的若干字段（是否请求取消、是否已
   领取结果等），"终态只到一次""终态后不能改结果或再取消"是 `finishEntry` 与 `cancel` 在锁内
   的检查顺序，不是状态机保证。
2. **投递一次靠函数内的分支**：`deliverAsyncWorkResult` 按"叫醒等待方 → 写创建者会话 → 发结果
   事件"的顺序，且"有等待者或结果已被领取就不写会话"；`waitTerminal` 登记等待者与自动通知的
   竞争靠加锁顺序保证。
3. **队列只在内存**：进程重启即丢；任务结果靠事件投递，"只投一次"没有可检查的依据。

**预期效果**

- `TaskModule`：`submit → admit → start → finish(terminal) → deliver`；`cancel`、`claim_result`、
  `register_waiter`、`resolve_waiter`、`expire`、`prune` 全是受检转移。
- 不变量：终态一次；终态后不能改结果、不能再取消；`deliver` 只成功一次；等待者与写会话二选一；
  取消与完成竞争只有一个判定；`prune` 只回收终态。
- 可观察的变化：同一结果不会既写会话又发事件；取消与完成交错时结果由唯一判定决定。

### 4.4 M4 EventModule：事件中心、等待、定时器

**现在的结构**（`agentxx-analysis.md` §6.1）

`EventHub` 管事件定义（single / stream、publishMask、上限）、记录与历史、等待、投递
（`EventDelivery` 经 `EventTarget`）、定时器、过期清理与保留字节淘汰。发布权限按名字前缀
（`ownerOfName`：`plugin:<名>`、`tool`、`core:*`）与 publishMask 判断；`publishValueEx` 与
`endEventEx` 里检查名字、上限、创建者；`removeEventsOfOwner` 与 `cancelWaitsOfOwner` 按 owner
批量清理；全部状态只在 executor 线程读写，没有锁。

**缺陷原因**

1. **状态与判定分散**：事件状态（open / ended / removed）、等待（pending / fulfilled / expired /
   canceled）、定时器（armed / due）用若干 map 与字段表达，检查散在 `publishValueEx`、
   `endEventEx`、等待登记、`sweepExpired` 里。
2. **所有权靠名字前缀推断**，不是凭据：谁都能用带某前缀的名字声明，前缀相同的清理就会波及。
3. **"只完成一次"靠从表里删除**：等待被叫醒时从表里移除；定时器取消看标记。单线程顺序下
   目前正确，但改代码容易破坏。
4. **按 owner 批量清理之后不会再投递**，这一条没有判定。

**预期效果**

- `EventModule`：`define / publish / end / remove / watch / fulfill / expire / cancel_wait /
  arm_timer / fire_timer / cancel_timer`；等待返回 `WaitToken`，定时器触发带凭据。
- 不变量：结束或移除之后不能再发布；一个等待最多完成一次；只有有效 owner 的凭据能发布、结束、
  移除；定时器在取消或过期后触发无效。
- 可观察的变化：结束后再发布、重复唤醒、过期后触发都得到明确的拒绝码。

### 4.5 M5 ExtensionModule：插件挂载、注册、卸载、分发

**现在的结构**（`agentxx-analysis.md` §5）

`PluginManager` 进程一份；`PluginInstance` 持动态库、lease 计数与 vtable；挂载凭据是
`PluginxxScopeRef{agent_id, mount_seq}`（`nextMountSeq_` 递增），`mountOf` 在 `seq != mountSeq()`
时拒绝；`PluginMount::Entry` 用 `MountState`（`pluginMounted`、`mountInFlight`、
`unmountPending`、`resourcesFrozen`、`configJson`）加注册清单（工具、权限、提示词键、图节点与
图定义、资源、订阅、功能埋点）；`mountOneAsync` 驱动插件挂载回调，`unmountOneAsync` 按固定
顺序撤销；`flushPendingCleanup` 在轮次开始前清理残留；vtable 调用持 lease。

**缺陷原因**

1. **生命周期是四个布尔的组合**：`MountState` 的四个布尔可以出现没有定义行为的组合；
   `mount_seq` 只在 vtable 入口检查（`mountOf`），不是每次状态转移都检查。
2. **没有依赖图**：依赖只由加载顺序与 `mountOf` 解析，没有循环依赖检测，卸载顺序写在注释里。
3. **清理没有确认与隔离**：`unmountOneAsync` 等插件回调完成或等 lease 归零，失败或超时只记日志
   与标志；`flushPendingCleanup` 是每轮开始前的自愈；没有"清理完成前新一代不得开始"的状态。
4. **分发没有计划**：`EventBus` 分发时读当前监听者列表；回调异常是否被隔离、回调里注册或
   退订会发生什么，只能读实现。
5. **注册清单分散在多处**：图节点、提示词键、权限工具、订阅、资源各不相同，"这个挂载现在占有
   什么"没有单独一份记录；冻结只有一个 `resourcesFrozen` 布尔。

**预期效果**

- `ExtensionModule`：`begin_mount → MountToken`、`register(mount_token) → RegistrationToken`
  （`seal` 之后拒绝）、`seal`、`unmount_begin → RevokeToken`（立刻吊销，旧 token 的注册、执行、
  删除全部被拒）、`cleanup_complete`（lease 归零才 Released）、`cleanup_timeout → Quarantined`
  （在收到清理完成的消息前，新代次与新挂载都被拒）、`check_dependencies`（有环就拒绝）、
  `lease_acquire / lease_release`、`plan_dispatch / next_listener / leave_listener`。
- 不变量：注册必须带当前挂载凭据且未冻结；卸载开始后旧 token 一律无效；清理完成要求 lease
  归零；超时进入隔离；依赖无环，卸载按依赖逆序；分发计划的监听者集合在计划时固定，每步一个
  listener，计划关闭后不再派发。
- 可观察的变化：卸载开始后插件无法再注册或使用；清理超时的实例不会被下一代悄悄覆盖；
  依赖环在挂载时报错；回调里增删监听者不影响正在进行的这次分发。
- 插件 ABI 同步修改，内置插件与 `agent/plugins` 一起改，旧插件不兼容。

### 4.6 M6 SubscriberModule：订阅、重放、断线宽限

**现在的结构**（`agentxx-analysis.md` §6.3）

`SessionRuntime` 持有消息队列、输入投递、轮次驱动、delta 重放缓冲（`deltaBufferCap`）、展示
历史同步、中断等待、输入记录、压缩应答、后台任务快照；不持有连接，产出经 `FocusTable` 与
`ConnectionTable` 分发给关注者。`EventBridge` 给每个会话分配 `deltaSeq`；客户端重连带
`afterSeq` 补拉或整段同步；`ViewHistory::collectRange` 支持读窗口外的页；断线宽限
`stopWhenAllClientsDisconnected` + `gracePeriod`（默认 30 秒），到期 `onGraceExpired` 取消轮次。

**缺陷原因**

1. **三套序号各自推进**：`deltaSeq`、`viewSeq`、`messagesVersion` 由不同类维护，没有"已发布到
   哪里、可重放窗口从哪里开始"的单一事实。
2. **可重放范围靠端点层的边界判断**：`afterSeq`、`afterViewSeq`、`initialSyncTailCount`、
   `historyTail` 各自计算；缓冲满了就丢旧的，没有判定"这个区间还能不能重放"。
3. **关注与连接的迁移分散在端点层**：`FocusTable`、`ConnectionTable`、`ViewReplica` 各自更新；
   宽限到期取消轮次只有一次，但依赖标志与执行顺序。

**预期效果**

- `SubscriberModule`：`attach(conn, focus) → SubToken`、`detach`、`publish(seq)`、`ack(sub, seq)`、
  `replay_request(sub, after) → Range | FullSync | Stale`、`begin_grace`、`expire_grace`、
  `reconnected(conn)`。
- 不变量：重放范围只能落在已发布且仍在缓冲窗口内的区间，否则给整段同步或明确的 Stale；
  `detach` 后不再发布；`expire_grace` 只在全部连接断开时发生且只取消一次；`ack` 不倒退。
- 可观察的变化：重连补拉要么给合法区间，要么整段同步，不会给出已被覆盖的区间；宽限到点只
  取消一次。

### 4.7 整体预期效果

**行为上的变化**

- 失败方式从"偶发的状态错乱"变成"明确的拒绝加判定码"：迟到的批准、迟到的应答、重复的提交、
  损坏的日志、超时的清理，都有一条可读的拒绝原因。
- 崩溃与重启后的状态可判断：日志提交到哪一条、投影落后多少、是否需要重建，都有依据。
- 每一步一定收尾：轮次结束、步骤结束时，声明过的工具调用都有结果或取消占位。

**结构上的变化**

- 状态显式、转移集中：受检模块之外拿不到可写字段；绕过转移函数改状态会被编译错误或
  `boundaries` 检查挡住。
- 凭据是类型：只能由模块签发、只能移动、不能默认构造；伪造在编译期就不成立。
- 派生值只有一个来源：从日志经纯函数算出，缓存带版本号。

**验证资产**

- Lean 4 模型与证明（`agent/test/lean/`），列出每条不变量（`plan.md` §6.1）；
- ESBMC 对 C++ 转移函数的有界检查，由独立脚本运行（不进 CI）；
- Lean 生成的测试向量、属性测试、确定性 trace 回放、注入与竞态测试；
- `boundaries` 的模块边界规则、基准门槛。

**代价与不做的事**

- 破坏性变更：旧会话库丢弃（加载时记日志并返回失败，客户端提示版本不兼容），插件 ABI、
  中间件接口、线路协议均可变。
- 证明对象是 Lean 模型与 ESBMC 覆盖到的 C++ 转移函数，不是整个 C++ 实现；其余模块、插件代码、
  编译器、操作系统、模型仍在可信基内（`plan.md` §3.5.4）。
