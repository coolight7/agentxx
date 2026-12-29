# 计划：子代理工具拆分与中断处理改造

## 1. 现状调查

### 1.1 工具入口
- `agent/lib/include/agentxx/tools/subagent.h` + `agent/lib/src/tools/subagent.cpp`
  - `SubAgentManagerTool` 只有一个工具名 `agentxx_subagent`。`get_definition()` 生成两份 schema：
    `tasks[]` 数组与顶层单任务字段，参数为 `subagent`（枚举 `subAgentList`）、`message`、`messages`、`session_id`、`result_id`。
  - `executeImpl(arguments, modelCall)`：解析 `tasks` 或单任务 → 校验 → 模型调用时把 `system_prompt`
    固定为 `callerSystemPrompt()`、`tools=["*"]`、`enable_summarization=true`、`inherit` 全开，
    并清掉模型侧的 `sessionId`（那是执行层注入的调用方会话 id）。
  - 之后分两条路：
    - 参数带 `kAsyncWorkIdArg`（`async_work_id`，后台任务里执行）：直接
      `parseSubagentBatchFromInterrupt(buildInterruptArg(), ...)` + `ctx->bus->request(Topic::Subagent, ReqSubagentBatch, 0ms)`
      + `buildSubagentResumeValues()`。
    - 其他：`middlewareHandleContext->requestInterrupt(sessionId, buildInterruptArg)` 抛 `NodeInterrupt`，
      中断参数 `{tasks:[...]}` 落入 graphData；由 `AgentRunner` 在中断循环里请求 `Topic::Subagent`。
  - 结果 key：`makeSubagentResumeKey`，`(tool_call_id + "_") + (result_id | 序号)`。
  - `SubAgentManagerTool::registerOnBus(bus)` 在 `agentContext->bus` 上注册 `Topic::SubagentExecute`
    (`ReqSubagentExecute` / `RespSubagentExecute`)，供压缩等内部路径调用 `executeInternalAsync`。
- `agent/lib/src/middlewares/subagent_manager.cpp`
  - `SubagentManagerMiddlewareHandle` 构造时建 `SubAgentManagerTool`，插入默认子代理 `subagent_task`，
    按 `AgentConfig::enableSubagent` 往 `toolcalls` 注入一个委托包装 `SubAgentDelegatingTool`
    （工具名、定义、执行都转发到同一个 `SubAgentManagerTool`）。
  - `agent/lib/src/agent/base_agent.cpp` 的 `initMiddlewareTools` 等把这些 `toolcalls` 收进工具集。
- `agent/lib/src/agent/prompt.cpp` 里 `toolPrompt["agentxx_subagent"]` 给模型解释参数与行为
  （含 `session_id` 续跑、`[subagent session: <id>]` 结果尾行）；`toolPrompt["agentxx_async_run"]` 提到它按普通工具提交。
- 客户端渲染：`agent/lib/src/plugin/client/builtin_tool_renderers.cpp` 里有 `agentxx_subagent` 的
  工具行渲染（折叠文本、任务文本取 `message`/`messages`），`agent/client/src/mode_runners.cpp` 与
  `agent/lib/include/agentxx/plugin/api/client_plugin_api.h` 的注释也提到名字。
- `agent/test/core/test_subagent_tool.cpp` 覆盖 schema、参数校验、解析、footer 等；
  `test_prompt_stability.cpp` 等会比对提示词快照文本。

### 1.2 工具参数的自动修复与注入（决定参数命名）
- `agent/lib/src/nodes/toolcall.cpp` 执行前无条件写 `args["sessionId"] = 调用方会话 id`、
  `args["tool_call_id"] = tool_call_id`。
- `agent/lib/src/util/tool_args_fix.cpp` 的 `autoFixToolArgsTypes` → `autoFixArgKeyNames`：
  - 参数名比较去掉下划线并转小写（`delayMs` / `delay_ms` 视为同名），按 schema 声明的名字改正模型传入的键名；
  - 保留键 `sessionId` / `tool_call_id`（`isReservedArgKey`）不参与改名；
  - 声明本身有歧义（两个声明只差大小写或下划线）时都不改。
- 因此新工具的目标会话参数定为 `agentSessionId`：既不与执行层注入的 `sessionId` 冲突，也不因
  `session_id` 与 `sessionId` 比较时同名而被改名逻辑搅在一起。
- `agent/lib/include/agentxx/tools/tool.h`：`kAsyncWorkIdArg = "async_work_id"`、
  `getSessionCancelToken(ctx, args)` 取取消令牌（后台任务用自己的令牌）。

### 1.3 AgentHost 派生与回收
- `agent/lib/src/agent/agent_host.cpp`
  - 每个挂载根在 `registerSubagentService(rootAgent)` 时于根的 `ctx->bus` 上注册
    `Topic::Subagent` 服务器：收到 `ReqSubagentBatch` 调 `spawnBatch(req, rootCtx)`。
  - `spawnBatch`：`task.async` 的任务提交为 `AsyncWorkSpec`（`kind = Agent`，最终也是调 `spawnOneTask`）；
    其余任务 `asio::co_spawn` 后逐个 `spawnOneTask`，用 channel 收集结果。
  - `spawnOneTask(task, parentSessionId, cancelToken, parentAgentCtx, spec)`：
    - 解析创建者配置、继承项，`makeSubagentConfig` 派生子配置；
    - 上一任务加入：`subagentStoreRoot()` 决定子代理会话存储目录
      `{创建者存储根}/{父会话 id}/agent`（只在创建者 `enableSessionStore` 开着时）；
    - 会话 id：`sameContext ? task.sessionId : (resumeSessionId ? resumeSessionId : (spec->asyncId ?: "subagent_<name>_<agentId>_<seq>"))`；
    - `sessionClaims_.claimStoreRoot(*subCtx, agentId, subagentSessionId)` 占会话；
    - 建子 agent（`createAgentInstance(subCfg, ioCtx_, EventBus)`），`subagent->init()`，
      `subagent->runSessionTurnAsync(TurnRequest)` 跑一轮（同上下文模式 `appendUserViewMessages=false`、
      `publishTurnEvents=false`），结果装进 `RespSubagentBatchItem`；
    - 结束一定 `destroyAgentAsync(agentId)`：节点从 `registry_` 摘掉，agent 对象释放。
  - `registry_`（`AgentRegistry`，`agent_host.h` 中 `AgentNode{agentId,name,parentAgentId,sessionId,depth,agent}`）
    只记录活着的节点，没有“按会话 id 查 agent”的索引；一轮结束节点就没了。
  - `events::RespSubagentBatchItem` 字段：`resultId, content, hasError, Canceled, errorMessage, agentId,
    sessionId, started, asyncId, eventName, subagent`。

### 1.4 会话存储、标题与消息队列
- 子代理会话在创建者开了会话存储时写到 `{创建者存储根}/{父会话 id}/agent/{子代理会话 id}/session.db`
  （上一任务实现，见 `resource/history/subagent-session-store/`）。关闭存储时子代理会话只在内存，
  agent 销毁后会话就没了。
- 会话标题：现在只在会话库 `meta.title` 里（`SessionCatalog::title(sessionId)` / `SessionStore::sessionTitle`），
  自动标题由 `sessionTitlePreview(msg.text, 60)` 从首条 user 消息生成（`session_journal_db.cpp` 载入时做）；
  界面取标题走 `SessionStore::sessionTitle`（`session_endpoint.cpp` 写 `contextStats->title`）。
  `Session`（`context.h`）自己没有标题字段。**决定：标题移到 `Session` 上下文，便于直接读取。**
- 消息队列：现在在端点侧。`SessionInbox`（`agent/lib/include/agentxx/agent/io/session_inbox.h`,
  `session_inbox.cpp`）挂在 `SessionRuntime`（`session_endpoint.cpp`）上，管着：
  - 消息队列（`MessageQueueItem`）与 `SessionQueueState`（`Idle / Running / Paused / Draining`，`wire_messages.h`）；
  - `collect` 静默合并窗口；`next-turn` 排队与中断后的“先跑队列再跑新输入”标记；
  - 待注入输入 id 分配（`i-N`）。
  `Session`（`context.h`）另有 `pendingInputs_`（next-step / inject 待注入输入）。
  **决定：消息队列迁到 `Session` 上下文**，端点只做跨进程、跨线程或模块间的数据交互
  （推送队列快照、接收输入应答、收件箱的界面侧合并等），程序内直接调用代码直接用 `Session` 的队列，
  不再依赖端点。
- `Session` 现有内容：展示历史（`viewMessages`）、LLM 上下文（`messages()`）、`meta`（模型名、取消令牌等）、
  `pendingInputs_`、`sessionModule_`。

### 1.5 中断与 HIL
- `agent/lib/src/agent/agent_runner.cpp` 的 `AgentRunner::run`：
  - 引擎返回 `interrupted` 后进入中断循环：把中断节点与值写进 graphData，读取 `graphDataKey_interruptArgs`
    （`InterruptHandleArg{name, arg, resultId, ui}` 列表）。
  - `name == "subagent"`：`ctx->bus->request(Topic::Subagent, ReqSubagentBatch, 0ms)`，结果写回 resume 值；
    子代理取消时抛 `CancelledException`。
  - 其他 `name`（HIL：权限询问 `permission`、普通中断如 `default`）：
    `session->bus->request(Topic::Interrupt, ReqInterrupt, interruptTimeout)`，等应答者
    (`RespInterrupt{handled, resultJson, reqId, epoch}`)；`resultJson` 是 `{"values": ...}` 或
    `{"__Canceled__": true}`（→ 抛取消）；无应答者且无限时不返回，超时或过期 → `unresolvedInterrupt`。
- 应答者：
  - `agent/lib/src/agent/io/agent_io.cpp` 的 `AgentIOBase::registerOnBus(sessionBus)`：在会话总线上注册
    `Topic::Interrupt` 与 `Topic::Permission` 的 server，经客户端界面
    (`WireInterruptRequest` / `interrupt_response`，`InterruptBroker`，`interrupt_broker.h`) 询问。
    这是主会话的 UI 应答路径。
  - 子代理默认 `AsyncInterruptPolicy::Bubble`：子代理会话把 `session->bus` 指向父会话的总线
    （`spawnOneTask` 里 `subSession->bus = parentSession->bus`），所以 HIL 会弹到父会话的界面；
    父会话没有界面时无人应答。
  - `agent/lib/src/agent/async_work.cpp` 的 `installAsyncInterruptResponders(bus, policy)`：
    后台任务用 `deny` / `allow` 时在会话总线上注册固定应答器（`Topic::Permission` 直接允许/拒绝，
    `Topic::Interrupt` 允许用空结果、拒绝用 `__Canceled__`）。
- 权限中间件：`agent/lib/src/middlewares/permission.cpp` 在 `INTERRUPT` 模式下
  `session->bus->request(Topic::Permission, ReqPermission, ...)`。
- 现在没有任何“某会话有未决中断”的对外标记：中断等应答只存在于 `AgentRunner` 的
  `co_await bus->request(...)` 调用栈和 `InterruptBroker::pending_`（端点侧）里。

### 1.6 中断的展示、应答与重启恢复现状
- `InterruptBroker`（`interrupt_broker.h`）：
  - `ask()` 为每个询问建一条应答 channel，先调用 `Port::onAsked(id, argJson)` 写展示历史，
    再经 `Port::publish` 发 `WireInterruptRequest{agentId, sessionId, id, node, value, argJson}`；
  - `resolve(id, result, canceled)` 由 `WireInterruptResponse` 触发；超时/取消/停止时 `failAllPending()`
    并给客户端发 `WireInterruptExpired`；
  - `pendingRequests()` 给关注同步用（`SessionRuntime::sendFocusState` 里补发未决中断）。
- 展示历史里的中断行（`session_endpoint.cpp`）：
  - `onInterruptAsked`：解析 `argJson` 的 `ui`，追加一条 `ViewMessage::Role::Interrupt`
    （`InterruptData{interruptId, ui, interruptStatus=Waiting}`），在 `interruptRows_` 记下 `{msgId, ui}`；
  - `onInterruptSettled`：把同一条消息改为 `Confirmed` / `Canceled` / `Expired`，`Confirmed` 时
    `interruptResultText(ui, result)` 生成结果文本，消息折叠；之后 `updateViewMessage` + `flushViewMessages`。
  - 客户端（TUI）在消息列表里渲染 `Role::Interrupt` 为可点击的表单，点开填写后发 `WireInterruptResponse`。
- 权限询问：`AgentIOBase::registerOnBus` 的 `Topic::Permission` 处理器用
  `preset::permissionCard(toolName, category, target)` 生成 `ui`，经同一 `handleInterrupt` 走中断询问；
  应答回 `RespPermission{face/allow, remember, fullAuth}`。
- `AgentRunner` 对 HIL 的提示：主轮次 `onInterruptTip` 会再插一条 “Interrupted at: ... / Value: ... /
  Handle: ...” 的 Tip 消息（与 `Role::Interrupt` 行一起出现在消息列表）。
- 重启恢复（主会话）：`BaseAgent::runSessionTurnAsync` 开始时读引擎 checkpoint 的
  `savedGraphData`（`channel_savedGraphData`，`MiddlewareContext::getGraphDataToState` 写的序列化
  graphData，含 `graphDataKey_interruptArgs` / `interruptNode` / `interruptValue`）；存在时
  `setGraphDataFromState` 恢复，并在本轮开跑时用 `interruptNode`、`interruptValue` 构造一个
  `RunResult{interrupted=true}` 交给 `AgentRunner::run(initialResult)`，重新进入中断循环（重新向新
  `ReqInterrupt` 询问）。也就是说：重启后要等该会话再开一轮（用户发消息）才会重新提出中断，
  打开会话本身不会出现待处理中断。
- 补充（本次核对）：`base_agent.cpp:848` 给引擎配的是 `InMemorySingleCheckpointStore`，checkpoint 只在内存里，
  进程重启后没有；所以上面的恢复只在同一个进程内有效，真重启后 checkpoint 与 `savedGraphData` 都拿不到（§5.4 要补持久化）。

## 2. 会话状态归类（按反馈修订）

`agentxx_agent_query` 的 `info` 里 `state` 只保留四种：

| state | 含义 | 判定 |
|---|---|---|
| `not_found`（不存在） | 内存登记没有这个会话，会话库里也没有 | 查登记 + 会话库文件 |
| `idle`（空闲 / 已运行完成） | 会话存在且没在跑；包括会话库里有但未装载的冷会话 | 登记里没在跑，或登记没有但会话库里有 |
| `running`（正在运行） | 有一轮在跑（或驱动循环正在处理它的队列） | 登记里的运行标记 |
| `interrupted`（等待中断应答） | 轮次停在 HIL 中断处等应答 | 登记里的中断等待标记 |

其它情况分别记录，不占状态值：
- **上一轮结果**（`lastOutcome`）：`completed`（正常完成）、`canceled`（被取消）、
  `failed`（出错：模型错误、异常、**中断未解决**）。
- **队列长度**（`queueSize`）：有几条消息在等它处理。`排队中` 不是单独状态：
  - 队列未暂停时，会话没在跑但队列非空 → 驱动循环马上开始处理，归到 `running`；
  - 队列暂停时（取消、上一轮失败或中断后暂停），队列不自动开下一轮，会话算 `idle`，
    等下一次 `agentxx_agent_run`（新输入）解除暂停、队列恢复自动插入（与主会话一致）。
- **异步任务态**（`AsyncWorkState`：`Queued / Running / Finished / Failed / Canceled`，另有 `delayMs` 延时阶段）
  是后台任务表里的状态（`agentxx_async_run` 与插件 `submit_async_work` 提交的任务，`kind=agent` 也走它）。
  它属于任务表，不是 agent 会话的状态，`agentxx_agent_query` 不报它。

两个容易混的点：
- **等待中断应答 vs 中断未解决**：`等待中断应答` 是轮次正在进行中的一个状态（`AgentRunner` 正 `co_await`
  总线应答，可以由应答、取消或超时结束）；`中断未解决` 是这次等待结束且没有可用答案
  （没有应答者、超时、应答过期、`handled=false`）：`TurnOutcome.unresolvedInterrupt = true`，
  `AgentRunner` 退出循环，本轮按错误结束（现在的子代理返回 `Sub-agent interrupted at node ...`），
  它属于上一轮结果 `failed`，不是存活状态。
- **冷会话**：会话库里有、内存里还没装载的会话，按“已运行完成（空闲）”归类（`idle`）。
  查询只读会话库，不为查询装载会话；`agentxx_agent_run` 指定这个 `agentSessionId` 时会先装载它再运行（§3.2）。

## 3. 工具设计（提议）

### 3.1 工具清单与参数（模型侧）
- `agentxx_agent_run`
  - `message`：string，必填，作为 user 消息加入 agent 会话（`TurnRequest::UserText`）。
  - `agentSessionId`：string，可选。空 = 新建 agent 会话并运行；非空 = 在这个会话上继续运行
    （内存里没有则尝试从会话库装载，§3.2）。
  - `agent_type`：string 枚举，可选，默认 `agent_task`（原参数 `subagent`、原默认 `subagent_task`；保留多模板注册能力）。
  - 旧参数 `tasks`、`messages`、`session_id`、`result_id` 删掉。
- `agentxx_agent_cancel`
  - `agentSessionId`：string，必填；`reason`：string，可选（写进日志/结果）。
- `agentxx_agent_query`
  - `agentSessionId`：string，必填。
  - `opt`：string 枚举，可选，默认 `info`：
    - `info`：`{agentSessionId, agent_type, title, state, queueSize, lastOutcome, lastError}`
    - `interrupt`：该会话的待处理中断列表（只读；中断由用户处理，模型只看状态，见 §5）
    - `result`：最近一轮的结果 `{agentSessionId, state, lastOutcome, resultText, lastError}`；
      `resultText` 取最近一条 assistant 回复正文，失败/取消/中断时给对应说明
    - 后续可扩：`messages` / `history` 等
- 旧工具 `agentxx_subagent` 删除；命名调整（`agent_type` / `agent_task`、结果尾行等）见 §3.4。
- 三个工具都按 `enableSubagent` 注入；内部服务 `Topic::SubagentExecute`（压缩用，参数带 `messages`、
  `sessionId`、`tools`、`enable_summarization`、`keep_provided_system`、`inherit_request_tools`、
  `disable_tool_execution`）与 `ReqSubagentBatch` 的字段保留（内部 `resumeSessionId` 保留），模型工具的变化不改它们。

### 3.2 会话登记与生命周期
- `AgentHost` 增加按会话 id 的登记（仅 io 线程访问）：`agentSessionId → AgentSessionRecord`：
  - `agent`（`shared_ptr<BaseAgent>`）、`agentId`、`agentType`、`creatorAgentId`、`creatorSessionId`、
    `state`、`lastOutcome`、`lastError`、`cancelToken`、队列（用 `Session` 的队列）、
    等待者列表（`agentxx_agent_run` 等这次处理完的调用）、`lastActiveMs`（空闲计时与 LRU 用）。
    待处理中断统一在 `AgentHost` 的待处理表里（§5.3），登记里不重复存。
- 生命周期：
  - 一轮结束后 agent 留在登记里，状态 `idle`，不再立即 `destroyAgentAsync`；之后带同一
    `agentSessionId` 的调用直接复用它。
  - **空闲回收**：一轮结束（或最后一次调用）后空闲满 5 分钟没有新调用 → 销毁这个 agent
    （卸载插件、会话写入磁盘、释放 `SessionClaims`、移除登记与节点）。
    对同一会话的 `agentxx_agent_run`、`agentxx_agent_cancel`、`agentxx_agent_query` 都算活动，刷新计时。
  - **LRU 上限 5**：进程内由 agent 工具建立的会话最多保留 5 个（按最近使用排序）；新增一个超过上限时，
    立刻销毁最久未用的空闲会话腾位置。正在运行（或有排队消息与等待者）的会话不回收；若 5 个都在跑，
    新会话先创建并暂时超出，等出现空闲会话后立刻淘汰。
  - **父销毁级联**：创建者 agent 销毁（根卸载、宿主关闭、创建者自己被回收）时，它创建的 agent
    立即一并销毁，不等待空闲计时。
  - 根卸载 / 宿主关闭：销毁名下全部 agent 会话。
  - 会话存储：仍按旧规则写到 `{创建者存储根}/{父会话 id}/agent`（§1.4）；创建者没开会话存储时只在内存，
    回收即消失。
- **从磁盘加载会话（范围声明）**
  - 项目明确支持并允许从会话库加载会话继续运行：主 agent 重启时从会话库装载会话再运行，agent 工具建的
    会话同样可以，不要求会话一直留在内存。
  - `agentxx_agent_run` 带 `agentSessionId` 且内存登记里没有：按会话库规则尝试从磁盘装载。装载时用创建者
    当前配置重新派生 agent，恢复会话库里的内容（LLM 上下文、展示历史、标题、未投递输入等），再追加这次
    `message` 跑一轮。会话库里也没有 → 返回“会话不存在”（`not_found`）。
  - 只恢复会话库里有的内容；**不保证**下列内存态还在（预期设计）：事件中心里的事件记录、后台任务
    （`AsyncWorkManager` 的任务表）、权限“记住”的规则、图执行的内存状态（中断按 §5.4 持久化的部分除外）、
    会话当前模型/语言/worktree 绑定。加载后的会话按当前配置运行（插件、skill、MCP、工具定义可能已与旧会话不同）。
- `agentxx_agent_run`：
  - 无 `agentSessionId`：生成会话 id（原 `subagent_<name>_<agentId>_<seq>`，随改名改为
    `agent_<agent_type>_<agentId>_<seq>`），按 `spawnOneTask` 的配置派生与存储规则建 agent，跑第一轮。
  - 有 `agentSessionId` 且在内存登记里、空闲：复用同一个 agent，追加 user 消息，跑下一轮。
  - **消息投递方式与主会话一致，用 `next-step`**（不是等下一轮的队列）：
    - 目标空闲：进队列并启动一轮（与主会话“空闲时的 next-step 进队列开轮”相同）；
    - 目标正在运行：登记到 `Session` 的待注入输入（`Session::enqueuePendingInput`，delivery=`next-step`），
      在下一次 modelcall 开头由 `takePendingInputs` 取出，作为 user 消息加入上下文与展示历史；
      输入带附件时按主会话规则改为走队列作为下一轮输入；
    - 目标处于 `interrupted`（等待中断应答）：同样登记为 `next-step` 待注入输入，**不启动新的轮次**；
      中断被处理、轮次恢复后，在下一次 modelcall 注入；
    - 本轮在下次 modelcall 之前就结束时，残留的 next-step 输入按主会话同一路径处理
      （`rolloverLeftoverNextStepInputs`：宿主侧驱动接上 `Session::inputSink` 时提升为下一轮输入）；
  - `agentxx_agent_run` 等包含这条消息的轮次跑完（目标回到 `idle` 或 `interrupted`）后返回结果。
  - 有 `agentSessionId` 且内存登记里没有：尝试从会话库装载（见上）；装载不了返回错误。
  - 返回值：跑完 → 最终回复文本，附 `[agent session: <id>]` 行；等待中断应答 → 中断描述（§5）。
- `agentxx_agent_cancel`（与主会话 `cancelTurn()` 一致）：
  - 目标在内存且正在跑：触发该轮取消（`CancelToken::cancel()`），**只取消当前轮，不清空队列**；
    队列状态置为 `Paused`（主会话取消时同样这么做）；该轮以 `canceled` 结束（`lastOutcome=canceled`），
    回到 `idle`，进入空闲计时，按 5 分钟 / LRU 规则等待销毁（不立即销毁）。
  - 暂停的队列**不会自动触发下一轮**：等下一次 `agentxx_agent_run`（或其它新输入）到来时才解除暂停，
    队列恢复自动插入（与主会话一样：新输入明确要求开轮，积压消息随后按队列继续）。
    队列条目随会话库保存（`session_input` 表），重新装载后按主会话规则恢复为暂停态。
  - 目标在内存但当前没在跑（空闲）：返回“没有在运行”，不销毁、不清队列。
  - 目标不在内存（含只在会话库里）：返回“没有在运行”（不装载 agent）。
- `agentxx_agent_query`：查内存登记 → 不在则查会话库是否存在 → 都没有则 `not_found`。
  - `info`：内存里有读登记与 `Session`；冷会话（只在会话库）读标题，状态报 `idle`。
  - `interrupt`：内存会话读 `AgentHost` 待处理表里该会话的条目；冷会话只读会话库里的中断记录，不装载。
  - `result`：内存会话读最近一轮结果；冷会话从会话库的展示历史里取最近一条 assistant 回复作为 `resultText`，
    不装载 agent。
  标题实现见 §4。

### 3.3 实现要点
- 现在模型路径经 `requestInterrupt` + `AgentRunner` 的子代理分支；拆分后可直接在工具里等 bus 应答
  （与后台路径一样的 `ctx->bus->request(...)`）。内部压缩路径仍走原有中断分支，不改。
- 新工具与宿主的通信 topic：新增请求类型或新 topic（如 `agentxx.agent.service.agent.*`）；
  根与子代理的 bus 上都要注册（沿用 `registerSubagentService` 的写法）。
- 会话登记与 `registry_`、`sessionClaims_` 的关系：登记建立时占 claim、登记节点；回收/销毁时释放 claim、移除节点。
  父销毁级联沿 `creatorAgentId` 关系递归；登记里的 `parentAgentId` / `creatorAgentId` 沿用 `AgentNode` 已有字段。
- 空闲回收与 LRU：宿主 io 线程上的定时器或定时扫表；5 分钟与 5 个做成常量（可配置/测试可注入计时）。
- agent 会话也要接上 `Session::inputSink`（宿主侧驱动实现）：这样 `next-step` 待注入输入的取用、
  轮末残留输入的提升（`rolloverLeftoverNextStepInputs`）与主会话走同一条路径。
- `SubagentTask` / `RespSubagentBatchItem` 的字段调整（`resumeSessionId` 保留；`name` / `agent_type` 命名调整；
  新增状态/排队字段）。
- 提示词 `prompt.cpp` 与 `test_prompt_stability` 快照、`test_subagent_tool` / `test_agent_host` /
  `test_async_tools` / `test_subagent_bus` 要一起改；客户端 `builtin_tool_renderers.cpp` 的渲染分支
  要跟着改名并删掉 `messages` / `tasks` 相关逻辑。

### 3.4 命名调整与 wire 协议
- 模型可见命名：工具 `agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query`；参数 `agent_type`
  （默认 `agent_task`）与 `agentSessionId`；结果尾行 `[agent session: <id>]`；旧工具 `agentxx_subagent` 删除。
  提示词、工具行渲染、错误文案与相关代码注释一并改名。
- wire 协议可以按需要重构，不需要兼容旧版本与旧插件：中断相关的旧消息 `WireInterruptRequest` /
  `WireInterruptExpired` 删除，新增待处理中断全量列表消息 `WirePendingInterrupts`（§5.3），
  `WireInterruptResponse` 按新的定位方式调整；改完用生成物脚本更新
  `docs/zh-cn/design/wire-protocol-fields.md`。

## 4. 会话上下文改造：标题、消息队列与 agent-io 字段迁移

### 4.1 标题
- `Session` 增加标题字段与读写（`Session::title()` / `setTitle`），`SessionMeta` 或 `Session` 上放均可；
  `contextStats->title`（`session_endpoint.cpp`）、`agentxx_agent_query` 都读同一个地方。
- 标题来源不变：会话库 `meta.title`（用户改名或首条 user 消息预览）。载入会话时把标题带进 `Session`；
  自动标题在会话首条 user 消息写入后生成并更新 `Session`；改名仍走 `SessionStore::setSessionTitle` 并回写 `Session`。
- 内存会话（未开存储）也能算出标题：用 `sessionTitlePreview` 从首条 user 消息生成。
- 冷会话（未装载）查询标题：读 `SessionStore::sessionTitle(sessionId)`。

### 4.2 消息队列迁到 `Session`
- 目标：`Session` 直接持有消息队列（`std::deque<MessageQueueItem>` 或轻量条目）与队列状态；
  `Session::enqueueMessage(...)` / `popMessage()` / `queueSize()` 等接口。
  程序内调用（如 `agentxx_agent_run` 给运行中的 agent 加消息）直接写 `Session`，不经端点。
- 端点侧（`SessionInbox` / `SessionRuntime`）保留的职责：界面输入的受理与应答、`collect` 合并窗口、
  队列快照的推送（`wire_message_queue_update` / 同步载荷）、输入记录（`InputLedger`，是否一起迁见 §4.3），
  队列本身改为操作 `Session` 的队列。
- 要保留的行为：`SessionQueueState`（`Idle/Running/Paused/Draining`）现在用于界面状态与恢复，
  迁移后仍是会话队列的状态；agent 会话用同一队列对象与同一套状态：取消、上一轮失败或中断时置 `Paused`，
  暂停的队列不自动开下一轮，下次新输入解除暂停（与主会话一致）。
- 与 `Session::pendingInputs_`（next-step / inject 待注入）的关系保持现状：那是另一种待处理输入。
- 影响文件：`context.h` / `context.cpp`、`session_inbox.h` / `.cpp`、`session_endpoint.cpp`、
  `host_endpoint.cpp`、`sync_builder.*`，以及 `input_delivery`、`session_admin` 等测试。

### 4.3 agent-io 字段迁移分析

判据：端点（`AgentIOBase` / `SessionIOAdapter` / `SessionRuntime` / `AgentEndpoint` / `HostEndpoint` 及
其协作部件）只管连接、投递、重放、订阅与等待应答；凡是**会话或 agent 自身的业务状态**（程序内其它代码要直接读写、
重启要恢复、与有没有连接无关）都归 `Session` 或 `AgentContext`。按这个判据过一遍
`agent/lib/include/agentxx/agent/io/` 里的字段：

**建议迁到 `Session`（会话上下文）**

| 现在的位置 | 字段 | 说明 |
|---|---|---|
| `SessionRuntime::inbox_`（`SessionInbox`） | `items_`、`state_`、`pendingInsert_`、`nextQueueItemId_`、`nextInboxId_` | 消息队列本体、队列状态、中断后“先跑队列”标记、队列条目与待注入输入的编号。队列迁到 `Session`（§4.2），编号随队列走；`collectPending_` / `collectWindow_` 留在端点（界面输入合并是连接输入处理） |
| `SessionRuntime` | `interruptBroker_` 的待处理记录部分（`pending_` 里的 id / node / value / argJson，与 `nextReqId_`） | 中断“待处理表”归 `AgentHost` 的统一待处理中断表（按 agent/session 索引；查询、计数、列表推送、会话终止清理都从它读，§5.3）；等待用的 channel、`resolve`、端口回调留在 `InterruptBroker`（等待是运行时行为） |
| `SessionRuntime` | `interruptRows_`（中断 → 展示行 msgId 的映射） | 改为待处理中断记录里的 `tipMsgId`（§5.3），跟记录一起放 `AgentHost` |
| `SessionRuntime` | `turnActive_` | 会话“正在运行”的状态，`agentxx_agent_query`、队列驱动、中断判断都要读；`Session` 自己持有轮次活动状态，端点/运行时改为读它（运行时可以本地镜像一份用于热路径） |
| `SessionRuntime` | `lastTurnResult_` | 最近一轮结果（`WireTurnResult`）；会话级的“上一轮结果 / 错误”放 `Session`（`lastOutcome` / `lastError`，§2），运行时仍可缓存一份给等结果的调用用 |
| `SessionRuntime` | `ledger_`（`InputLedger`） | 写的是会话库 `session_input` 表（受理/投递/丢弃记录）与重启恢复的未投递输入，属于会话数据；建议随队列一起迁到会话侧（会话存储辅助），端点只在收到界面输入时调用 |
| `SessionRuntime` | 标题相关（尚无字段；`lastPublishedTitle_` 留在端点） | 标题本身进 `Session`（§4.1）；`lastPublishedTitle_` 只是“上次推给客户端什么”的去重记录，留端点 |

**留在端点（连接 / 运行时行为）**

- `AgentIOBase`：`transport_`、`eventSink_`、`reqIdSeq_`、`registeredBus_`、`interruptServerId_`、
  `permissionServerId_`、`agentId_`（客户端侧是目标 agent；服务端侧虽与 `AgentContext::agentId` 同名，
  但它是出站消息的填值来源，留在端点）。
- `SessionIOAdapter`：`ex_`、`runtime_`。
- `SessionRuntime`：`ex_`、`agentEndpoint_`、`agentId_`、`sessionId_`、`config_`、`ioAdapter_`、
  `deltaBuffer_`（断线重连重放）、`graceTimer_`、`collectTimer_`、`collect` 窗口、`wakeChannel_`、
  `asyncWorksStatsTimer_` / `asyncWorksStatsPending_`、`localReplies_` / `nextLocalReplyId_` /
  `turnWaiters_` / `sessionLoadedWaiters_` / `sessionLoadedSignaled_`（直接调用与等待）、
  `subscriberModule_` / `subscriberIds_` / `nextSubscriberId_`（受检订阅）、`sessionSubscribed_` /
  `compactDoneSubId_`（总线订阅）、`running_`、`stopped_`（端点运行时生命周期）。
- `AgentEndpoint` 及协作件：`endpoint_`、`agent_`（弱引用根）、`modelPermissions_`（读权限中间件的
  完全授权状态与订阅，本身不存业务状态）、`hostTools_`（客户端工具注册与调用号，连接侧数据）、
  `sessions_`（`AgentSessionDirectory`，会话运行时目录）、`busSubscribed_` / `pluginSubId_` / `hostSubId_` /
  `uplinkWarnAt_`。
- `HostEndpoint`：连接表、关注表、广播订阅、事件观察者等连接与路由状态。
- `AgentContext` 已有的内容（模型注册表、权限中间件状态、事件中心、事件总线等）不重复搬：
  端点的 `AgentModelPermissions` / `AgentSessionDirectory` 只是读它或管理运行时对象。

**暂不改、但要记下**
- `AgentIOBase::agentId_` 与服务端 `AgentContext::agentId` 重复，属于历史写法；本次不改。
- 迁移会影响测试对 `SessionRuntime` 的访问（`queueState()` / `queueSizeForTest()` / `setTurnActiveForTest()`
  等），改读 `Session` 的接口。

## 5. 中断处理改造：直接上报给用户

### 5.1 目标（用户要求）
- 中断不再在消息列表里放可点击的表单，改为直接上报给用户处理。
- 源 agent 会话的展示历史（viewMessage）增加一条“等待中断处理”的 Tip 提示消息：**不能点击**，只提示。
- 输入框上方增加一行 `· 待处理中断 (n个)   处理`；点击“处理”弹窗，列出服务端所有会话产生的待处理中断。
- 中断处理完（用户提交、取消、超时、失效）都更新源会话 viewMessage 里那条 Tip 的状态。
- 中断超时或源 agent 会话已终止 → 自动移除该中断处理并更新 Tip 状态。
- 重启程序恢复会话后，还能重新处理中断；超时按原截止时间计算。
- 之前讨论的“模型逐层应答中断”暂不做（等 toolcall 支持流式响应、强制异步之后再议）。

### 5.2 展示与交互
- **等待提示消息**：中断建立时往源 agent 会话的展示历史追加一条不可点击的提示消息，用
  `ViewMessage::Role::Tip`；`TipData` 增加一个中断专用结构体（字段见 §5.3，命名见 §6）存中断状态，
  客户端看到这个结构体有值时特化渲染（等待中、已处理、已取消、已超时、已失效分别显示）。
  - 正文写明“等待中断处理”与中断来源（节点名 / handle 名）；同一次中断一条 Tip，消息 id 记在
    待处理中断记录里，后续状态变化都改这一条。
  - 删除 `ViewMessage::Role::Interrupt`、`InterruptData`、`InterruptStatus`；原来的 `onInterruptAsked` /
    `onInterruptSettled` 写/更新 `Role::Interrupt` 行的逻辑改为写/更新这条 Tip。
  - `AgentRunner` 的 `Hooks::onInterruptTip`（“Interrupted at: …” Tip）删除，不再单独插 Tip。
- **输入框上方一行**：有中断时显示 `· 待处理中断 (n个)   处理`，`n` = 服务端全部会话的待处理中断数；
  没有中断时不显示。数据来源是服务端推送给所有已连接客户端的全量待处理中断列表。
- **中断列表弹窗**：点“处理”后弹出（TUI overlay），列出服务端全部会话的待处理中断：
  - 每条显示：源会话标识（agent 名 / 会话标题或 id）/ 节点 / handle 名 / 中断描述的简短概要（来自 `ui`）/
    等待时间（可选）；
  - 选中一条进入原来的中断表单渲染（复用 `interrupt_view` 组件的 `InterruptUi` 表单），填写后提交，
    客户端把答案发给服务端（定位用 agentId + sessionId + interruptId）；也可以取消（`canceled`）。
  - 列表弹窗用现有的 overlay 机制（`overlays.cpp` 等），新的弹窗组件放 `components/`。
- **多客户端**：多个客户端同时连接时看到同一份列表；服务端处理某个中断（任一客户端提交、取消、超时、
  源会话终止）后，更新源会话的 Tip 状态，并重新向所有连接推送全量列表，各端据此刷新计数与弹窗。

### 5.3 待处理中断的数据归属与清理
- **待处理中断表放 `AgentHost`**（进程级一张表，io 线程访问，按 `(agentId, sessionId)` 索引）：每条包含
  `id`、`agentId`、`sessionId`、`agentType`、节点名、handle 名、`argJson`（含 `ui` 描述）、`createdAtMs`、
  绝对截止时间 `deadlineMs`（0 = 不限）、对应 Tip 的消息 id `tipMsgId`、状态
  （pending / handled / canceled / timeout / invalid）。`Session` 不单独存这张表。
- Tip 的中断结构体定名：`TipData` 加 `std::optional<TipInterrupt> interrupt`；`TipInterrupt` 字段：
  `interruptId`、`status`（`TipInterruptStatus`：pending / handled / canceled / timeout / invalid，取代原
  `InterruptStatus`）、`node`、`handle`、`resultText`（终态时的结果摘要，用 `interruptResultText` 或取消/
  超时/失效文案）；只有 `status == pending` 的条目算待处理中断。
- **持久化**：会话存储开启时，待处理中断记录随会话写入会话库（新表或 meta，实现时定）；装载会话或
  进程装载时按会话库重建到 `AgentHost` 表。`deadlineMs` 是绝对时间，重启不重置。
- **推送与多客户端**：`AgentHost` 维护全量待处理列表（pending 条目 + 修订号），任何增删改都经
  `HostEndpoint` 向所有已连接客户端推送 `WirePendingInterrupts`。wire 协议可以按需要重构，不要求兼容旧版
  与旧插件（§3.4）：删除 `WireInterruptRequest` / `WireInterruptExpired`，`WireInterruptResponse` 改成按
  `(agentId, sessionId, interruptId)` 定位应答。
- **应答**：客户端提交 → 服务端在 `AgentHost` 表里定位 → 交给对应会话 `resolve`。
  多客户端同时提交同一中断：先到先得，后到的回“已处理 / 已失效”应答并附最新全量列表。
- `InterruptBroker` 保留：每个询问的应答 channel、`resolve` / `failAllPending`、端口回调。
  `pendingRequests()` 与 `sendFocusState` 里的未决中断列表去掉，改由全量列表消息。
- **超时**：中断建立就算出绝对截止时间 `deadlineMs`（来源仍是 `EndpointConfig::interruptTimeout` 或该次请求
  带的 `interruptTimeout`，默认 `0` = 不限），到点后从 pending 移除、Tip 状态改为“已超时”、推送列表更新。
  `AgentRunner` 侧等不到应答按原来的 `unresolvedInterrupt` 处理（错误结束本轮）。
- **源 agent 会话终止 / 回收 / 父销毁**：该会话名下全部 pending 标为失效：从列表移除、Tip 状态改为
  “已失效”、推送列表更新。
- **状态更新到 viewMessage**：中断无论已处理、取消、超时还是失效，都更新源会话 viewMessage 里那条 Tip
  （经现有的整条 upsert 发给关注该会话的客户端，同时写入会话库）。
- **列表项显示**：源会话标题（空则显示 sessionId），必要时附 agent 名 / `agent_type`。

### 5.4 重启后的恢复与处理
- 先更正现状（本次核对）：图引擎 checkpoint 用的是内存实现（`InMemorySingleCheckpointStore`，
  `base_agent.cpp:848`），`channel_savedGraphData`（含 `graphDataKey_interruptArgs` / `interruptNode` /
  `interruptValue`）只在这份内存 checkpoint 里，进程重启后没有；现有 `runSessionTurnAsync` 的
  `resumeInterrupt` 只在同一个进程、同一个 agent 实例内有效。
- 要做到重启（或从磁盘装载会话）后还能处理中断并继续执行，补两处持久化：
  - 图状态 checkpoint：会话存储开启时，把每个会话最新的 checkpoint 与 pending writes 存进会话库
    （`SessionStore` 新增读写；引擎用一个走会话库的 `SingleCheckpointStore` 实现，无会话存储时仍用内存实现）。
    `savedGraphData` 随 checkpoint 一起存。
  - 待处理中断记录（§5.3）随会话写入会话库，`deadlineMs` 是绝对时间；Tip 消息已在展示历史里。
- 装载会话（`agentxx_agent_run` 从磁盘装载，或主会话打开 / 收到消息）并进入中断恢复：
  - `runSessionTurnAsync` 从引擎读回 checkpoint 与 `savedGraphData`（`setGraphDataFromState`），
    `resumeInterrupt = true`，用 `interruptNode` / `interruptValue` 构造 `RunResult{interrupted=true}` 交给
    `AgentRunner::run(initialResult)` 重进中断循环；
  - `AgentRunner` 读 `graphDataKey_interruptArgs` 逐项处理：每项先查 `AgentHost` 表里该中断是否已有已答结果，
    有就直接用，不再问用户；没有就把记录放回待处理列表（Tip 恢复为等待状态，按原 `deadlineMs` 计时），
    等用户回答。
- 用户提交答案时：写回该中断结果 → 启动一次恢复轮次（同上）→ 写回 `interruptResult` 后 `resume_async`
  恢复图执行，中断节点重新执行时由 `requestInterrupt` 取出结果；原有展示消息照旧写入，Tip 状态更新按 §5.3 做。
- 没有会话存储（内存模式）的会话、以及事件中心记录 / 后台任务 / 权限记忆等内存态：重启后不恢复，属于预期设计（§3.2）。
- 子代理 / agent 工具会话的中断与重启：同一条路径；父销毁级联时不再恢复（§3.2）。

### 5.5 测试用例
- **中断的 agent 会话收到消息（next-step）时不触发会话执行**：
  agent 会话处于 `interrupted` 状态时，经 `agentxx_agent_run` 发消息：断言没有开始新的轮次
  （模型请求计数不变、状态仍是 `interrupted`、`Session` 的待注入输入数增加）；用户提交中断答案、
  轮次恢复后，下一次 modelcall 把这条消息作为 user 消息加入上下文（出现在展示历史）。
- **运行中的 agent 收到消息在下次 modelcall 注入**：目标正在跑一轮时调用 `agentxx_agent_run`：
  断言消息进入 `Session` 的 next-step 待注入输入，在该轮的下一次 modelcall 请求里作为 user 消息出现，
  不另开一轮；本轮在下次 modelcall 前结束时按主会话同一路径处理残留输入。
- **重启程序恢复会话后还能重新处理中断**：
  构造一个进入 HIL 中断的会话（如提问节点或权限询问），丢弃 agent / host / 端点（模拟重启，保留会话库，
  含持久 checkpoint 与待处理中断记录）；重新建立会话运行时并装载会话：待处理中断列表与输入框计数恢复
  （提示消息仍在展示历史里，超时按原 `deadlineMs`）；提交答案后会话从中断处继续执行（产生后续展示消息），
  对应 Tip 的状态更新为已处理。
- **取消只取消当前轮、队列暂停**：队列里有等待消息时取消当前轮：断言该轮以 `canceled` 结束、队列没清空、
  队列状态为 `Paused` 且不自动触发下一轮；再调用一次 `agentxx_agent_run` 后解除暂停，积压消息按队列继续；
  agent 回到 `idle` 按 5 分钟 / LRU 等待回收。
- **空闲回收与 LRU**：用可注入的计时/配置（默认 5 分钟、5 个）验证：空闲到期销毁；新增超过 5 个时最久未用
  的空闲会话被销毁；正在运行的不被回收；`run` / `cancel` / `query` 刷新计时。
- **父销毁级联**：销毁创建者 agent 时，它创建的 agent 立即销毁（不等空闲计时）。
- **从磁盘加载会话继续运行**：agent 会话被回收后保留会话库，再带 `agentSessionId` 调用 `agentxx_agent_run`：
  装载后恢复上下文与展示历史并跑出新结果；`agentxx_agent_query` 的 `info` / `result` 对冷会话也能读到。
- 其它补充（可选）：超时自动移除并把 Tip 状态改为已超时；源会话终止自动移除并标为已失效；
  多连接中任一客户端提交后其它客户端列表同步刷新；中断列表弹窗与输入栏计数（客户端，若可测）。

## 6. 已确认的问题（原待确认清单）
1. `agentxx_agent_run` 发的消息按主会话的 `next-step` 投递（运行中 / 中断中进待注入输入，下次 modelcall
   注入；空闲时进队列并开轮）；等包含这条消息的轮次跑完再返回。
2. `agentxx_agent_cancel`：与主会话一致——只取消当前轮，不清空队列，队列置 `Paused`、不自动触发下一轮，
   等下一次调用开轮时解除暂停、队列恢复自动插入；目标空闲时返回“没有在运行”，不销毁；取消后回到
   `idle`，按 5 分钟 / LRU 规则等待销毁。`reason` 可选。
3. `agentxx_agent_query` 的 `opt`：`info`（默认）、`interrupt`、`result`（最近一轮结果与回复正文）。
4. agent 空闲回收：空闲 5 分钟 + LRU 上限 5；父 agent 销毁则子 agent 立即销毁；根卸载 / 宿主关闭全部销毁。
5. 模型工具里的 `session_id` 删除；内部 `resumeSessionId` 保留。
6. 参数 `subagent` → `agent_type`，默认 `agent_task`；相关代码与注释名称同步改；旧工具 `agentxx_subagent` 直接删除。
7. 会话标题：自动标题在首条 user 消息写入会话时生成（`titleSource=auto`），用户改名立即写（`user`），
   两处都同步到 `Session::title`；持久化照旧走会话库 `meta.title`。
8. `SessionQueueState::Paused` 对 agent 会话同样保留（与主会话同一套队列状态：取消、上一轮失败或中断时暂停，
   不自动开轮，新输入解除暂停）；端点会话的暂停语义不变。
9. 结果尾行 `[subagent session: <id>]` 改名为 `[agent session: <id>]`。
10. Tip 结构体与状态枚举定名 `TipInterrupt` / `TipInterruptStatus`（§5.3）。
11. wire 协议可以按需要重构，不保留旧版本与旧插件兼容：删 `WireInterruptRequest` / `WireInterruptExpired`，
    新增 `WirePendingInterrupts`，调整 `WireInterruptResponse`（§3.4）。
12. 多客户端同时提交同一中断：先到先得，后到方收到“已处理/已失效”应答与最新列表。
13. Tip 正文与各状态文案走 i18n；列表项显示会话标题（空则 sessionId）。
14. 待处理中断列表（汇总表）放 `AgentHost`（§5.3）。

另外确认的声明（不在原 14 条里）：支持、允许从磁盘加载会话恢复运行，不保证原有事件、后台任务等内存态还在（§3.2）。

## 7. 实施步骤（确认后）
1. 会话上下文：`Session` 增加标题、消息队列、轮次状态/上一轮结果（§4.1、§4.2、§4.3）；
   标题的自动生成（首条 user 消息）与改名两处都同步 `Session::title`；端点侧改为读写这些字段，
   保留连接、重放、等待者等运行时数据；跑会话队列相关测试。
2. 中断处理改造：`TipData` 加 `TipInterrupt` / `TipInterruptStatus`，删除 `Role::Interrupt` / `InterruptData` /
   `InterruptStatus` 与 `Hooks::onInterruptTip`；`onInterruptAsked` / `onInterruptSettled` 改为写/更新 Tip；
   `AgentHost` 的待处理中断表与超时 / 会话终止失效；待处理中断记录与图 checkpoint 写入会话库（§5.4）；
   wire 重构：删 `WireInterruptRequest` / `WireInterruptExpired`，新增 `WirePendingInterrupts`，调整
   `WireInterruptResponse`；重启 / 装载后的恢复入口（从 checkpoint 与 `savedGraphData` 重建并用中断结果继续轮次）。
3. 客户端 TUI：Tip 的中断特化渲染、输入框上方提示行与“处理”按钮（`input_bar` / 输入区布局）、
   中断列表弹窗（overlay，列出全部会话的中断，每条带源会话标题）与表单（复用 `interrupt_view`）、
   去掉消息列表里可点击的中断表单、全量列表接收与提交应答、相关 i18n；`agent_tui` 中断状态适配。
4. 工具层：`agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query` 的 schema 与执行
   （参数 `agentSessionId`、`agent_type` 默认 `agent_task`、`opt` 含 `result`，去掉 `tasks` / `messages` /
   `session_id` / `result_id`）；中间件注入三个工具、删除旧工具 `agentxx_subagent`；提示词、错误文案、
   客户端工具行渲染与注释改名（含 `[agent session: <id>]`）；旧模板名 `subagent_task` → `agent_task`。
5. 宿主：`AgentSessionRecord` 登记表、按会话驱动轮次与队列（接上 `Session::inputSink` 驱动）、
   取消（与主会话一致：只取消当前轮、队列置 `Paused` 不自动开轮，下次调用解除暂停）；
   消息按 `next-step` 投递（运行中 / 中断中进待注入输入，下次 modelcall 注入）；
   状态查询（`info` / `interrupt` / `result`）、标题读取；空闲 5 分钟回收、LRU 上限 5、父销毁级联；
   `agentxx_agent_run` 等完成返回；内存里没有时从会话库装载并恢复运行（§3.2）。
6. 测试与文档：`test_subagent_tool`、`test_agent_host`、`test_async_tools`、`test_subagent_bus`、
   `test_prompt_stability`、会话队列与中断恢复相关测试（§5.5）；`docs/zh-cn/design/index.md`、`events.md`、
   `plugins.md`、`wire-protocol-fields.md` 生成物与英文对应页。
