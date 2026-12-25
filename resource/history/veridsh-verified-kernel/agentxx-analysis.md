# agentxx 对照分析（veriDSH 视角）

> 目标：把 veriDSH 的三条保证（G1 上下文 / G2 动作 / G3 扩展）当作检查表，逐条对照 agentxx
> 现在的实现，记下"已经有类似机制"与"决策分散、靠约定维持"的位置。
> 只记事实与判断，重构方案写在 `plan.md`。
> 落地口径（用户 2026-12-25 确认）：整个 libagentxx 视为内核；纯 C++ 实现；选定模块用 Lean
> 建模并证明；旧会话库丢弃；插件同步改造；事件与订阅重放纳入；客户端可选复用（见 `plan.md` §1、§8）。

## 1. 读的范围

- `agent/lib/include/agentxx/agent/{base_agent,context,session_store,writer_lease,llm_context,
  view_history,session_claims,agent_host,agent_runner,async_work,async_work_delivery}.h`
  与对应 `agent/lib/src/agent/*.cpp`（重点 `base_agent.cpp`、`context.cpp`、`agent_host.cpp`）。
- `agent/lib/include/agentxx/nodes/{toolcall,modelcall,wrap_handle}.h` 与 `src/nodes/toolcall.cpp`
  （prepare/run/finalize、取消占位、中断缓存）、`src/agent/agent_runner.cpp`（中断与恢复循环）。
- `agent/lib/include/agentxx/middlewares/{middleware,middleware_handle,permission,summarization}.h`
  与 `src/middlewares/permission.cpp`、`src/middlewares/summarization.cpp`。
- `agent/lib/include/agentxx/event/hub.h` 与 `src/event/hub.cpp`（事件中心、等待与投递）。
- `agent/lib/include/agentxx/plugin/{plugin_manager,plugin_mount}.h`、`src/plugin/*`（挂载/卸载、
  mount_seq、vtable 检查、lease）、`plugin_vtable_*.cpp`。
- `agent/lib/include/agentxx/agent/io/{host_endpoint,session_inbox,view_replica,delta_replay_buffer,
  input_ledger,focus_table,connection_table,grace_timer,interrupt_broker}.h` 与
  `src/agent/io/*.cpp`（重点 `host_endpoint.h` 的 `SessionRuntime` 方法表）。
- `agent/lib/include/agentxx/tools/tool.h` 与 `src/tools/tool.cpp`。
- 文档：`docs/zh-cn/design/index.md`、`AGENTS.md` 的分层与线程规则（对照用）。

## 2. 运行骨架与线程/所有权模型

- 进程级：`AgentHost` 持有 `PluginManager`（进程一份）、`AsyncWorkManager`、`SessionClaims`、
  `HostMessaging`、模型注册表、`roots_`（多个根 agent）、`HostEndpoint`（`HostEndpoint` 挂在
  `AgentHost` 上，经 `AgentEndpoint` 寻址 agent，经 `SessionRuntime` 寻址会话）。
- 每个 `BaseAgent`：自己的 `asio::io_context`、`GraphEngine`（neograph）、`AgentContext`、
  `GraphRegistry`。会话状态（`Session`、`ViewHistory`、`LlmContext`、`SessionMeta`）绑定 io 线程
  （`IoThreadBound::assertIoThread()`）。
- 会话执行：`BaseAgent::runTurnAsync(sessionId, userInput, io, ...)`（`base_agent.cpp:1639`）：
  1. 取会话、绑定 io 线程、插件 `flushPendingCleanup()` + `onTurnBegin()`；
  2. 建（或复用）会话 `EventBus`，设 `session->io`，建 `EventBridge`（delta 出口）；
  3. 用户输入 → 写入展示历史与 LLM 上下文，`persistNow("user-input")`，发 `InsertMessage`/`TurnStart`；
  4. 新建 `CancelToken` 并 `session->setCancelToken(token)`；
  5. `AgentRunner::run(...)`（含中断/恢复循环）；
  6. 收尾：`eventBridge->finishTurn()`、轮次统计提示、发布 `turn.end`、`rolloverLeftoverNextStepInputs`、
     `persistNow("turn-end")`、`TurnEnd`、插件 `onTurnEnd()`、指标。
- 节点与中间件：节点（`AgentStart` / `ModelCall` / `Toolcall` / `AgentEnd` 等）是 `neograph` 节点
  的包装（`WrapHandleBaseNode`），中间件 handle 按顺序在节点外调用
  `onAgentcall*/onModelcall*/onToolcall*Start/EndFunc`，参数是**可变**的
  `NodeInput&` / `NodeOutput&`。
- 线程/锁：
  - 会话与 hub：单 io 线程，无锁；跨线程入口 `EventHub::postValue/postEnd`；
  - `AsyncWorkManager`：`mutex_` 保护任务表，队列推进与运行在 host io 线程；
  - `SessionClaims`：`mutex_`；`PluginManager`：主程序 io 线程 + 插件执行线程 + lease；
  - `AgentHost::spawnOneTask` 子代理、async work 的 `runner` 是协程。

## 3. G1 · 上下文：会话状态与持久化

### 3.1 现在的结构

- `Session`（`context.h:163`）聚合三份数据：
  - `LlmContext`（`llm_context.h`）：typed `std::vector<neograph::ChatMessage>` + 每条消息的
    `id`（`llm_N`，只在进程内稳定，不写库）+ `messagesVersion`（每次变更 +1）+ Json/Json 文本
    镜像（惰性）+ 节流写盘（`ThrottledPersist`，首次立即写，窗口内合并）。
  - `ViewHistory`（`view_history.h`）：尾部窗口 `viewWindow_`（容量可配）、绝对下标
    `absIndex = viewSeqCounter_ - 1`、`msgIdCounter_`（`msg_000001` 递增）、`msgIndex_` 索引、
    待写盘操作队列 `pendingViewOps_`（只存 `{isAppend, absIndex, counter, seq}`，不存副本）、
    直播槽 `streamingView`（至多一条，定稿时才分配持久化序号）、节流刷盘
    `flushPendingWrites/flushThrottled`。
  - `SessionMeta` 与 `ContextStats`（`SessionUsageTotals` 由 `usage` 表聚合恢复；`contextTokens` 由
    summarization 在每次 modelcall 前更新）。
- 持久化：`SessionStore`（`session_store.h`）一个会话一个 SQLite 库
  （`{root}/{sanitizedSessionId}/session.db`，WAL）：
  - 表：`view_message`（append-only，每消息一行 JSON，seq 主键）、`llm_context`（单行整体替换）、
    `meta`（`msgIdCounter` / `schema_version` / 标题 / 活动时间等）、`store`（共享存储）、
    `usage`（每次模型调用一行）、`session_input`（输入收件箱条目）。
  - 写入入口：`appendViewMessage`（消息 + 计数器同事务）、`updateViewMessage`（按 msg id）、
    `rewriteViewMessages`（整段替换）、`saveLlmMessages`（写整段 Json 文本）。
  - 读：`loadSession(sessionId, tailCount)`（窗口 + 上下文 + 用量 + 标题）、
    `loadViewMessagesPage`、`loadViewMessagesAfter`、`listSessions*`、`searchSessions`。
  - 跨进程写互斥：`SessionWriterLease`（POSIX `flock` / Windows 不共享打开 `.writer.lock`；
    进程内可重入引用计数；被别的进程持有时写路径失败并记录 `lastWriteError`）。
  - schema 迁移：`kSchemaVersion = 4`，按相邻步骤迁移，库版本高于程序支持时拒绝打开。
  - 线程：`SessionStore` 内部互斥锁保护 DB 访问；写连接按会话；读用临时只读连接。
- 进程内占用：`SessionClaims`（`session_claims.h`）两张表：按 agentId 的存储根占用、按
  `(存储根, sessionId)` 的会话占用；`claimStoreRoot/releaseStoreRoot/claim/release`，加锁。
- 中断/恢复：
  - `AgentRunner::run`（`agent_runner.cpp`）在 `engine->run_stream_async` 被中断后，把
    `interruptNode`/`interruptValue`/`interruptArgs` 写进 graphData 并序列化到图 state 的
    `channel_savedGraphData`；对每个中断参数：`subagent` → 经 `ctx->bus` 的
    `ReqSubagentBatch/RespSubagentBatch`；其余 → 经 `session->bus` 的
    `ReqInterrupt/RespInterrupt`（HIL）。得到 `resumeValues` 后写 graphData 并
    `engine->resume_async`。取消时在请求前/response 后/resume 前都有 `cancelToken` 检查。
  - 工具调用中断缓存：`graphDataKey_interruptToolcallCache`（已完成结果 Json 数组），resume 后
    `prepareToolCall` 先查缓存按 `tool_call_id` 复用，不重新执行也不再确认。
  - 进程重启恢复：`BaseAgent::runTurnAsync` 开头检查 graphData 是否有 `channel_savedGraphData`
    （`resumeInterrupt`），据此重建 `RunResult{interrupted}` 进入中断循环（checkpoint 只是内存
    图 state：`InMemorySingleCheckpointStore`，随进程消失，恢复依赖 SQLite 与 graphData 重建）。
- 工具调用与结果配对：
  - 正常路径：`ToolcallWrapNode::baseRun`（`toolcall.cpp:1178`）从会话最后一条带 `tool_calls`
    的 assistant 消息取声明；`prepare` 串行、`run` 分批（仅 `supportsParallel`）、`finalize` 串行；
    结果按声明顺序写回；中断时已完成结果与 `[Interrupt]` 占位进 `interruptToolcallCache`；
    取消时已完成为准、未完成补 `[Canceled]` 占位（`typedResults` 追加 → `appendSessionMessages`）；
    中间件 `onHandleStartError` / `onHandleBaseRunError` 调 `insertAbortedToolResults` 扫描最后一条
    带 `tool_calls` 的 assistant 消息补失败占位。
  - debug 下会检查"最后一条 assistant 的 tool_calls 是否已全部有结果"，异常时只记警告日志。
- 压缩：`SummarizationMiddlewareHandle`（summarization.h）：`runCompaction` / `compactSessionContext` /
  `onModelcallRunFunc`（在模型调用前估算 token、超限则压缩）；内部 `cleanNoiseMessages`、
  `doSummarizeToolcall`、`foldExploratoryToolcalls`、`splitRecentByTokenBudget`、`hardTruncate`。
  压缩可派生子代理（NodeInterrupt → resume）。`graphDataKey_LLMTokenUsage` 用于避免压缩后仍判超限
  （见 AGENTS.md §5）。

### 3.2 已有近似保证

- 会话是 LLM 上下文的唯一权威（图状态不存 messages；节点只读写 `Session`）。
- `ViewHistory` 明确维护 `windowBase + size == viewSeqCounter` 的不变量（头文件注释写明）；
  `LlmContext` 有单调 `messagesVersion`；`LastViewSeq`/`deltaSeq`/`messagesVersion` 三个序号分开。
- `SessionStore` 用事务保证单次写入（消息 + 计数器）原子；写失败只记日志并记 `lastWriteError`；
  `meta.schema_version` 高于支持时拒绝打开（避免新数据被旧程序改坏）。
- 中断恢复不重复执行已完成工具（中断缓存），取消路径结构性补占位（注释声明"这条路径一旦被跳过，
  上下文就留下没有结果的 tool_calls"）。
- 节流写盘窗口（约 3 秒）是明确写出的已知丢失窗口（进程被杀最多丢一个窗口）。

### 3.3 缺口（对照 G1）

1. **发布无序**：view 行、llm 上下文、输入记录、用量分别写入，没有"一批变更到齐才算提交"的
   序号封口；`ViewHistory.pendingViewOps_` 刷盘与 `LlmContext.save` 是两次独立写，进程崩溃/Torn
   write 可能留下"展示历史有、LLM 上下文没有"或相反的状态。没有日志分帧（长度 + CRC）与
   "尾部撕裂 vs 日志内损坏"的区分。
2. **配对不归一个所有者**：保证"每条 tool_call 有且仅有一条结果"的逻辑分散在三处（prepare 失败、
   baseRun 取消分支、中间件错误回调）与两个辅助函数（`insertAbortedToolResults`、
   `runToolBatch` 调用方）；都靠扫描最后一条带 tool_calls 的 assistant 消息来定位，重复执行、
   resume、多轮交错（例如插件在别的线程往会话追加）没有统一状态机保证；debug 检查只警告。
3. **没有写方凭据与 generation**：`SessionWriterLease` 只保证跨进程互斥，不管"当前内存中的会话对象
   是否仍是磁盘上那份数据的合法写入者"；`SessionClaims` 只管进程内占用；没有 veriDSH 的
   `JournalFile` epoch / `DshStoreLanes` lane / `DshSessionPublication.prepare/commit` 这类
   "写之前拿凭据、提交时校验序号、失败释放"的机制。
4. **恢复没有完整性判据**：重启恢复依赖 SQLite 里的行与 `meta`，没有"已提交前缀"的概念；
   `channel_savedGraphData` 只是图 state；中断恢复的重建逻辑（`resumeInterrupt`）在
   `BaseAgent::runTurnAsync` 中手工拼 `RunResult`，依赖若干字符串键（`graphDataKey_*`）。
5. **派生状态混入存储**：`ContextStats` 的 `contextTokens`（每次 modelcall 前由中间件更新）、
   `title`（首条用户消息预览/改名）、`usage` 聚合（表聚合又缓存到 `contextStats->usage`）、
   `pendingInputCount`（扫描队列）与 `SessionMeta` 字段并行存在；读方不总能说清哪个是派生值
   （对照 G.4）。
6. **压缩/上下文预算的判定没有统一账本**：`SummarizationMiddlewareHandle` 内部有
   `splitRecentByTokenBudget`、`hardTruncate` 与 `graphDataKey_LLMTokenUsage`；与 veriDSH
   `CompactionPolicy` / `dshSummaryTransaction` 相比，阈值、位置、配对、锁、稳定性、拒绝都是
   命令式分支，没有可证明的"压缩前后配对平衡、cut 后用量重写、失败不改历史"不变量。
7. **窗口淘汰与持久化队列**：`ViewHistory` 的淘汰延迟到待写盘队列为空（避免下标失效），
   这是手工维护的一致性；没有内核判定"这条下标还能不能读/写"。
8. **输入收件箱**：`InputLedger` 写 `admitted/promoted/dropped`，启动时 `loadPending` 过滤已在
   队列的 id；没有"认领（claim）一次、只能投递一次"的机制（veriDSH `DshInboxClaims`）。

## 4. G2 · 动作：工具流水线、权限、取消与结果

### 4.1 现在的结构

- 工具定义：`XXToolBase`（`tool.h`）三阶段属性：`autoSummaryOutput`、`canDelayLoad`、`maxRetry`、
  `repeatCallCheck`、`supportsParallel`。执行体 `execute_async(const Json&)` 返回
  `ToolResult`（`status` + `text` + 结构化细节）；失败文本由执行层统一排版（`formatToolResultText`）。
- `ToolcallWrapNode::baseRun` → `prepareToolCall`（`toolcall.cpp:599`）：
  1. 中断缓存命中 → `shortCircuit`；
  2. 找工具（静态表优先，插件动态注册表次之；忽略大小写仅唯一命中才用）；
  3. 解析参数 JSON、注入 `sessionId` / `tool_call_id`；
  4. `prepareToolInvocation`：`autoFixArgsType`（按 schema 自动修类型）→ 权限检查
     （`agentCtxPtr->bus->request(ReqToolPermissionCheck)`，**经总线请求权限中间件**，未配置时放行）
     → 连续重复调用确认（`requestInterrupt` → HIL，`NodeInterrupt` 暂停整轮，resume 后重新执行
     本函数）；
  5. 权限复验：`bus->request(ReqPermissionReverify)`，中间件 `reverifyApprovedTargets` 用当前
     `out.args` 重新解析声明目标并与批准时记录比较。
- `runToolCallBody`（含 `maxRetry` 重试：只重试异常，`ToolResult::fail` 不重试）→
  `finalizeToolCall`（超长结果经 share store 卸载）。
- 取消：会话 `CancelToken` 传入；`throw_if_cancelled("before tool execution")`、
  `"after tool execution"`；执行中取消由 asio 取消信号 + `cancelToken` 传播；
  `runToolBatch` 为每个并发子协程建独立 `cancellation_signal`，等待取消时逐个 emit；
  `catchErrorAsync` 统一把逃逸异常/取消转成取消路径并补占位。
- 权限：`PermissionMiddlewareHandle`（`permission.cpp`）：
  - 工具声明 `ToolPermissionSpec`（scope / category / targetArgs / targetKind=Path|Text）；
  - `checkToolPermission`：逐目标 `explainTarget` → `Allow|Deny|Ask`（路径归一化 + 规则表 +
    会话隔离 `SessionFsIsolation` + 配置拒绝路径 + `fullAuth`）；
  - `Ask` → `requestPermission` 经会话总线 `ReqPermission/RespPermission`（无超时，0=不限）；
    `remember` 时写入规则表（`setFilesystemPermission`），`fullAuth && allow` 时 `setFullAuthorized(true)`；
  - 批准时按 `(toolName, toolCallId)` 记 `approvedTargets_`（`resolveDeclaredTargets` 结果 +
    spec）供执行前复验；复验只比较声明目标列表，不比较其余参数；
  - 判定与执行之间若有改写 → `ReqPermissionReverify` 失败 → 工具调用返回失败。
- 结果与界面：`ToolResult` → 状态消息与 view 消息（`markToolStatus`）、`KeyMetrics` 统计；
  `Toolcall` 结果追加到 LLM 上下文并写 view 历史（`appendViewMessage`）、`EventBridge` 发 delta。
- HIL（非重复调用）来自 `middlewareHandleContext->requestInterrupt`（其他中间件：如压缩、询问），
  由 `AgentRunner` 经 `session->bus` 的 `ReqInterrupt/RespInterrupt` 应答，写回
  `graphDataKey_interruptResult` 后 resume。

### 4.2 已有近似保证

- 权限判定与执行前复验（`approvedTargets_` + `reverifyApprovedTargets`）已经实现了 veriDSH
  "批准目标 = 执行目标" 的一部分意图；注释明确写了原因。
- 判定与解释同源：`PermissionDecision` 带 `reason`/`rule`/`TARGET`，日志/卡片/结果共用。
- 取消路径结构性补占位（catchErrorAsync 包住整段执行）；已完成结果保留；中断缓存避免重复执行。
- 工具重复调用检测有明确阈值与回溯上界算法（`findConsecutiveRepeatCallKeys`）。
- 工具结果成败只看 `ToolResult::status`，失败排版统一（AGENTS.md 硬性规则）。
- `XXToolBase::supportsParallel` 显式声明并行安全；批内并发、批间屏障、结果按声明顺序写回。

### 4.3 缺口（对照 G2）

1. **批准没有一次性约束**：`approvedTargets_` 是按 `(toolName, toolCallId)` 的 map，条目
   没有清理/过期；"这一次批准只能用于这一次执行"的约束不存在，取消后也不作废；
   没有 veriDSH 的 `ToolControl` 的调用状态表（begin / dispatch / checkBody / finish）。
   按每次声明签发的 token 做调用身份、一次授权只认一次，是本仓库选定的做法（`plan.md` §3.4）；
   veriDSH 另用规范字节快照（`approveArguments` / `checkBody`）比对，取向不同。
2. **参数修改与权限判定的先后只写在调用链里**：实际顺序（中间件 `onToolcallStartFunc` →
   解析参数 → `autoFixArgsType` → 权限判定）符合"先修参数、再判权限"，但没有成文约定；
   批准之后没有"允许插件再改参数"的显式入口，也不留记录。
3. **询问等待没有内核围栏**：`bus->request` 默认 30s 超时、权限与中断都传 `0` 不限（不限时
   是预期设计，保留）；取消依赖 asio 取消传播与 await 后检查；迟到的应答是否还能生效、
   取消与应答竞态时哪个赢，由调用点的 `cancelToken->is_cancelled()` 检查顺序决定，
   而不是一个统一的"取消后一切授权失效"判定。
4. **"已开始执行"没有单一事实源**：`state.bodyInvoked` 在 veriDSH 里是内核保存的、决定取消
   信封的事实；agentxx 侧由 `PreparedToolCall` 与局部变量、`completedToolcallIds` 集合、
   `isCancel` 标志在四处维护；不同路径（正常/中断/取消/中间件错误）各自补结果。
5. **工具与结果的配对缺一个权威登记**：没有工具调用表记录"声明→准备→已批准→已开始→已发布"的
   单向状态；重复准备、结果重复写回、并发批次的交错没有内核判定。
6. **参数修改与判定的顺序没有成文约定**：中间件 `onToolcallStartFunc(NodeInput&)` 在节点的
   `baseRun` 之前运行，所以权限判定（节点内部）碰巧在它之后；`onToolcallEndFunc(..., NodeOutput&)`
   还能改结果；批准之后想再改参数没有显式入口。顺序是否始终如此，只能靠阅读调用链。
7. **权限规则状态**：`fullAuth`、`remember` 写规则表、会话隔离是会话/进程级可变状态；谁能改、
   什么时候失效没有一张受检的表；`setFullAuthorized` 可从应答直接置位。判定方式只有写死的
   规则表一种，没有可注册的权限模式概念（`fullAuth` 作为功能保留，见 `plan.md` §3.4）。
8. **压缩与 HIL 的交叉**：压缩子代理与中断恢复复用同一套 graphData 键，键的读写分散在
   `summarization.cpp` 与 `agent_runner.cpp`；一对"哪个节点的哪个值"只靠字符串键约定。
9. **结果形状**：`dshValueEnvelope`/`checkOutput`/`finalizeContent` 在 veriDSH 是一套可测的内容
   契约（无损 JSON、大小预算、字段保留）；agentxx 是 `ToolResult` + 字符串文本 + 各工具的
   自定义 `meta`，没有统一"无损快照 + 内容投影 + 最终化只改内容"的模型。

## 5. G3 · 扩展：插件生命周期、注册与分发

### 5.1 现在的结构

- `PluginManager`：进程一份。`PluginInstance` 持动态库/解释器实例、生命周期引用
  （`leaseCount`）、vtable；`PluginManager::mountOf(const PluginxxScopeRef*)` 把
  `{agentId, seq}` 解析为 `PluginMount`，`seq != mountSeq()` 时拒绝；注册/读写类 vtable 入口先过
  `mountOf`（`plugin_vtable_common.h`：`mountOfOrThrow`、`resolvedSession` 等），再执行。
- `PluginMount`：一个 agent 的挂载。`Entry` 记录 `MountState`（`mountUserData`、`pluginMounted`、
  `mountInFlight`、`unmountPending`、`resourcesFrozen`、`configJson`）与注册清单：
  工具、权限、提示词键、图节点类型/图定义、资源（skill/memory/mcp）、订阅（事件）、功能埋点。
  `mountOneAsync` 驱动插件 `mount` 回调、`unmountOneAsync` 先调 `unmount` 再按记录撤销
  （顺序写在注释里：事件订阅 → MCP → memory → skill → 图定义 → 图节点类型 → 提示词 → 功能埋点 →
  工具权限 → 工具）；`flushPendingCleanup` 在轮次开始前自愈残留。
- 凭据形态：`PluginxxScopeRef` = `agent_id + mount_seq`；`PluginManager` 分配 `nextMountSeq_` 递增；
  `retainCancelSnapshot` / `releaseCancelSnapshot` 按 `(agentId, mountSeq)` 管会话取消快照。
- 插件 vtable 调用全部带 `admission lease`：`plugin_vtable_common.h` 的解析函数持有实例/管理器的
  强引用与 lease（`allowClosing=true` 用于只读查询），保证卸载时等 inflight 归零再 `dlclose`。
- 事件/广播：`EventBus`（asio 上的发布/订阅 + request/response，带超时）；`EventHub`（值事件、
  等待、投递、定时器、预算）；`BroadcastRegistry`（插件广播频道 + 声明式界面绑定）。
- 中间件链：`middlewareHandleContext` 保存 per-session 的 handle 状态与 graphData；插件经
  `plugin_mount` 注册中间件 handle（功能埋点实现行等）。

### 5.2 已有近似保证

- `mount_seq` 凭据 + `mountOf` 拒绝过期引用（与 veriDSH 的 generation/owner 类似，但只在
  vtable 入口检查，不是每个状态转移都检查）。
- 注册清单按挂载记录、逆序撤销；`mountInFlight`/`unmountPending`/`flushPendingCleanup` 形成
  "禁用时先拆记录、unmount 回调稍后补"的流程。
- lease/inflight 计数保证动态库代码在调用期间有效。
- `resourcesFrozen` 在挂载收尾冻结资源登记。

### 5.3 缺口（对照 G3）

1. **没有依赖图/循环检测**：插件与挂载之间的依赖只由加载顺序与 `mountOf` 解析，没有内核维护的
   依赖关系与"拒绝循环依赖"的判定（veriDSH `Cordis` 的依赖与有序钩子快照送内核）。
2. **清理没有回执与隔离**：`unmountOneAsync` 等插件回调完成（或等 lease 归零），没有"清理回执
   保护下一代"与"超过期限未清理 → 资源保持隔离"的显式状态；失败/超时多半靠日志 + 标志位。
3. **部分状态是分散的 map**：`PluginManager` 的 mounts/instances/owners、`PluginMount::Entry` 的
   多个记录、`GraphTypeSlot`、prompt keys、permission tools 等共同表达"这个挂载现在占有什么"；
   "当前这一代挂载还能注册什么"（`resourcesFrozen`）只有一处布尔。
4. **钩子分发快照**：事件监听与中间件链在分发时读取当前列表，没有"分发计划 + 回调生命周期
   围栏"（veriDSH `DispatchPlan` + `plansEvent` + `publishDshObservers` 的回调异常隔离）。
   agentxx 的 `EventBus` 分发如何处理回调异常、在回调中注册/退订的行为，只能读实现。
5. **事件订阅与异步任务的归属**：`AsyncWorkManager::cancelByOwner` 取消 owner 的任务；
   EventHub 的 `removeEventsOfOwner`/`cancelWaitsOfOwner` 清理 owner 的事件；这些清理是
   分发生命周期的一部分，但没有内核保证"卸载后不会再投递"。

## 6. 异步、事件与 IO

### 6.1 事件中心（`event/hub.h` + `hub.cpp`）

- `EventHub`：事件定义（`EventDefineSpec`：kind single/stream、publishMask、limits）、记录、
  历史值、等待（`EventWaitSpec`）、投递（`EventDelivery` 经 `EventTarget` 回调）、定时器、
  过期清理（`sweepExpired`）、保留字节预算（`maxRetainedBytes` 淘汰最旧已结束记录）。
- 发布权限：`ownerOfName` 按名字前缀推断归属（`plugin:<名>` / `tool` / `core:*`）；`publishValueEx`
  检查名字、值硬上限、是否创建者/是否放开对应发布者、事件不存在时能否创建；`endEventEx` 同理。
- 投递：值渲染成 `EventDelivery`（正文、`source`、目标 groupKey 等），由目标回调决定
  （主程序 `makeSessionEventTarget` 把投递写进会话待注入输入或开新一轮）；投递结果统计
  （`Queued`/`Deferred`/`Dropped` + 原因）。
- 状态：只在 executor 线程读写、不加锁；跨线程 `postValue/postEnd`。

### 6.2 后台任务（`async_work.h` + `async_work.cpp` + `async_work_delivery.h`）

- `AsyncWorkManager`：任务表 `entries_`（`AsyncWorkEntry`：展示字段 + `internal`（spec、取消令牌、
  队列键、计时、回调、lease 等））、每队列 FIFO `queues_`、`runningPerQueue_`、`queueQuota_`、
  `seq_`。
- 提交：`submit` 任意线程（加锁）；校验 kind/参数；分配 asyncId；入 `entries_` + `queues_`；
  通知宿主；不因额度拒绝（按设计）。
- 推进：`pump(queueKey)` 取名额、跳过延时未到的；`armDeadlineTimer` 处理延时到期与排队超时；
  `startNow/setDelay` 改变排队态；`start` 生成 `runner(host, entryId)`（子代理或工具）。
- 收尾：`finishEntry` 是唯一终态入口（任务表 + 结果事件 + 界面通知 + 提交方回调 + 队列补位 +
  lease 释放）；取消 `cancel(asyncId, claimResult)`、按创建者/会话/owner 批量取消；`pruneFinishedEntriesLocked`
  按提交序清理过旧终态；`waitTerminal` 登记 waiter（终态时优先叫醒、不再给会话重复投递）。
- 投递：`deliverAsyncWorkResult` 按"叫醒等待方 / 写创建者会话 / 发结果事件"顺序；有 waiter 或
  `resultClaimed` 时不再写会话。
- 队列只在内存（进程重启即丢），任务结果通过 `agentxx.agent.async.done` 等事件投递。

### 6.3 会话 IO 与连接（`host_endpoint.h`）

- `HostEndpoint` / `AgentEndpoint` / `SessionRuntime`：连接按 `(agentId, sessionId)` 寻址；
  `SessionRuntime` 持有消息队列与输入投递、轮次驱动、delta 重放缓冲（`deltaBufferCap` 环形）、
  展示历史同步、中断等待、输入记录持久化、压缩应答、后台任务快照；不持有连接，产出交给端点按
  关注集合分发（`FocusTable` / `ConnectionTable`）。
- `SessionIOAdapter`：`sendToPeer` → `SessionRuntime` 发布；`handleInterrupt` → `SessionRuntime`
  等待应答（`interruptTimeout` 可配 0=不限）；`onViewMessagesReplaced` 重推同步。
- `SessionInbox`（`session_inbox.h`）：消息队列（`q-N`）、`SessionQueueState`、待合并 collect 窗口
  （`collectWindow` 默认 400ms，`CollectEntry` 保存发送者/reqId/文本/模型/附件）、pending input
  (`i-N`)；`pushMessageQueueItem` / `popFront` / `removeItem` / `clearAll` / `flushCollectWindow`。
- `InputLedger`：`persistAdmitted/persistStatus/loadPending`（`session_input` 表；
  重启恢复 `admitted` 条目，跳过本进程刚受理与已在队列的 id）。
- 断线：`EndpointConfig::stopWhenAllClientsDisconnected` + `gracePeriod`（默认 30s）；
  `SessionRuntime::onUiConnectionsLost` / `onGraceExpired`（取消轮次）。
- 增量与重放：`EventBridge` 给每个会话产出分配 `deltaSeq`（`Session::nextDeltaSeq`），
  `SessionRuntime` 的 ring buffer 缓存最近 delta，客户端重连带 `afterSeq` 补拉 / 整段同步；
  `ViewHistory::collectRange` 支持窗口外的页从库读。

### 6.4 缺口（对照 veriDSH 的传送与等待模型）

1. **等待/应答无一次性凭据**：`ReqInterrupt/RespInterrupt`、`ReqPermission/RespPermission` 是
   总线请求-应答（超时=0 不限），应答靠 `reqId`（总线内部）关联；没有"这个应答属于哪个
   turn/epoch、是否已被取消作废"的内核判定；迟到或重复应答的行为由各调用点处理。
2. **投递去重与"只投一次"**：`deliverAsyncWorkResult` 的规则（有 waiter 不写会话）写在函数里，
   不是受检的不变量；`waitTerminal` 与自动通知的竞态只能靠锁内检查顺序保证。
3. **状态机是一组函数与标志**：任务状态 `Queued/Running/Finished/Canceled` 的迁移分布在
   `submit/pump/startNow/cancel/finishEntry/shutdown` 里；没有一张由内核持有、每次迁移校验前置
   条件的表（例如"终态只能到达一次"、"终态后不能再取消并篡改结果"）。
4. **事件中心的所有权与清理**：`ownerOfName` 是字符串前缀推断；事件与等待按 owner 批量清理是
   `removeOwned` / `cancelWaitsOfOwner`；没有"每个事件带创建者凭据，只有有效凭据的持有者能
   发布/结束/移除"的检查（现在只有名字前缀与 mask 检查）。
5. **重放进度**：`deltaSeq` / `viewSeq` / `messagesVersion` 各自独立，没有内核判定的"客户端
   已确认到哪个位置，服务端可以丢弃哪些 delta"。ring buffer 满了就丢（有机制但无证明）。
6. **连接关注表与同步**：`FocusTable`、`ConnectionTable`、`ViewReplica` 的状态迁移分散在端点层；
   `initialSyncTailCount`、`historyTail`、`afterViewSeq` 的边界条件靠实现与测试。

## 7. 状态归属与派生状态（G.4 / G.8 视角）

- 单线程 + `IoThreadBound` 断言是主要保护；但以下位置存在"多个存储副本或跨所有者状态"：
  - `ContextStats::contextTokens` 与 `ContextStats::usage`（一份由中间件更新，一份由用量表聚合
    后缓存到内存）；`title` 在 `SessionMeta`/`SessionStore meta`/`SessionInfo` 多处出现。
  - `Session::pendingInputs_` 与 `SessionInbox::items_` 是两套队列（next-step 待注入 vs next-turn
    排队）；两者与 `SessionStore session_input`、`InputLedger::locallyAdmitted_` 的记录并不总同步。
  - `Session` 的 `messagesVersion` / `viewSeqCounter` / `deltaSeq` 三个计数由不同类各自推进。
  - `PreparedToolCall` 把 shortCircuit、interrupt、repeatHit、parallelSafe、startMs 等组合状态
    放在一个结构里，用 `optional` 与布尔表达（G.8 的"类型无法表示无效状态"部分不满足：
    `shortCircuit` 有值且 `needRun()` 为假，但 `parallelSafe` 等字段仍可能是任何值）。
  - `PluginMount::Entry::MountState` 用四个布尔（`pluginMounted` / `mountInFlight` /
    `unmountPending` / `resourcesFrozen`）表达生命周期，可能出现未定义的组合。
  - `AsyncWorkEntry::state` 是 enum + `internal` 多个字段（cancelRequested、claimed 等，见
    `AsyncWorkInternal`），不同函数各自解释。
- 多处"先检查再执行"没有凭据：`cancelToken->is_cancelled()`、`isTurnActive()`、`state_ ==`
  等都是读取式检查，检查与随后动作之间可以被别的协程插入（虽然单线程协程只在 await 点切换，
  但 await 前后就是竞态窗口）。

## 8. 对照总表

| veriDSH 的机制 | agentxx 的近似 | 差距 |
|---|---|---|
| `DshSessionPublication.prepare/commit/release` + `JournalFile` epochs | `SessionStore` 事务、`SessionWriterLease`、`ViewHistory` 待写队列、`messagesVersion` | 无序号封口凭据、无分帧/CRC、无写入方 generation、无"提交前缀"判定 |
| `DshSurface` append/replace 序号 + `DshToolHistory` | `ViewHistory` 的 `viewSeqCounter` + 窗口不变量；`messagesVersion` | 序号由宿主自觉维护；窗口淘汰靠队列清空；无内核判定 |
| `ToolControl`（begin/ask/policy/guard/approveArguments/checkBody/dispatch/canonical/resultEnvelope/cancellationRoute/checkOutput/finish） | `ToolcallWrapNode` 的 prepare/run/finalize + `PreparedToolCall` + `PermissionMiddlewareHandle` + `Reverify` | 批准不是一次性字节快照；状态留存在多个局部变量；取消/结果形状没有单一判定者 |
| `dshApprovalQuestion/Answer/Dispatch` + `ApprovalService`（allowed-once） | `ReqPermission/RespPermission`（`allow`/`remember`/`fullAuth`）+ `approvedTargets_` map | 无一次性批准、无审计配对、无策略前置、无迟到应答作废 |
| `checkPathPolicy` / `resolveMutationTarget` | `PermissionMiddlewareHandle::explainTarget` + `SessionFsIsolation` + 工具侧路径判断 | 判定入口分散（权限中间件 + 工具自身），内核不持有根集合；无"先解析再判定"的统一顺序 |
| `DshInboxClaims`（takeStep/takeTurn/finish） | `SessionInbox` 队列 + `Session::pendingInputs_` + `InputLedger` | 无认领凭据；多条队列与追踪记录并存 |
| `RunLane.Activity`（authorizeTurnInput/cancel/commitTurn/settle/seal…） | `CancelToken` + `AgentRunner` 循环 + `SessionRuntime::cancelTurn` + `phase` 标志 | 取消/重启/继续的判定分散；无 owner/generation 凭据 |
| `FiberEffects` / `DshAgentRegistrations` / `DshProfileScope` | `PluginMount` + `PluginManager::mountOf(mount_seq)` + lease | 有 seq 凭据但无依赖图、清理回执、隔离代次；状态机是多标志组合 |
| `DispatchPlan` / `publishDshObservers` / `joinDshObservers` | `EventBus` 发布订阅 / request-response；`EventHub` 等待投递 | 无分发计划与回调生命周期围栏；事件归属靠名字前缀 |
| `DshStream`（块下标、终态、冲突、用法） | `EventBridge` + `ViewHistory::streamingView` | 流式发布/定稿的状态分散（EventBridge/ViewHistory/节点），无内核句柄 |
| `DshStoreLanes` / `DshCompletionDrain` / `DshDirectorySyncs` | `AsyncWorkManager`（mutex）+ `SessionStore` 写连接 | 线程/所有权有锁但无状态机证明；无 completion drain/同步屏障 |
| `CompactionPolicy` / `dshSummaryTransaction` | `SummarizationMiddlewareHandle`（估算/压缩/截断） | 无预算账本、无配对/位置/锁/稳定性的受检判定 |
| `WorkerLane` / PTC `DshPtcExecution` | `subagent` / `AgentHost::spawnOneTask` / `AsyncWorkManager` | 无保留内存/进程的 lane、无绑定凭据、额度在配置里 |
| `DshValueEnvelope` / `checkOutput` / `finalizeContent` | `ToolResult` + `formatToolResultText` + share store 卸载 | 无无损快照/内容最终化的统一契约 |
| 摘要清单与 `vh:smoke` / `verify-*` 门禁 | `agentxx_test boundaries/config_keys`、测试模块体系 | 无"内核字节摘要链 + 产物校验"；门禁种类少（但体系可扩展） |

## 9. 可借鉴的机制（汇总）

1. 单一权威、纯同步、无 I/O 的决策内核 + 极窄 ABI（命令 op + words / 或 C++ 结构体接口）。
2. "状态句柄 + 凭据（receipt/epoch/generation/owner）"：每次继续必须出示仍有效的凭据；
   过期凭据一律拒绝；一次性闭包（commit/release、take/finish）。
3. 纯谓词（输入事实 → 判定）+ 小状态机（宿主持句柄）两种 API 形态并存。
4. 每次 await 之后重新出示授权（authorize* / validate / cancellationRoute）。
5. 写路径先取凭据、提交校验序号、失败释放；日志分帧带长度与 CRC，区分尾部撕裂与内部损坏。
6. 认领一次、投递一次；等待者优先，结果只交付一处。
7. 取消后所有未出示新授权的动作一律拒绝（迟到批准、迟到应答、迟到结果）。
8. 无项目自加公理的证明目标 + 明确列出 trusted base；构建产物摘要链与可复核发布。
9. 用小而完整的不变量清单（G1/G2/G3）与脚本门禁维持结构；文档写清每条的验收条件。
