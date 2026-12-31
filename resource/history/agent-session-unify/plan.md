# 计划：所有 agent 会话一视同仁，外部可查看

## 1. 背景

进程里由 agent 跑的会话有几类：根会话（主会话、插件 `mount_root` 建的根、代码建的根）、
`agentxx_agent_run` 建的 agent 会话、一次性子代理（上下文压缩等内部委派）、后台任务。
现在只有根会话有完整的会话运行时（`SessionRuntime`）：能按地址关注、收到同步与增量、
看上下文统计与队列、经待处理中断表问用户。其余几类各走各的路：

- `agentxx_agent_run` 的 agent 会话由 `AgentHost::driveAgentSession` 驱动，轮次请求里 `io = nullptr`，
  产出只有主程序总线上的 `agent.progress` / `agent.done` 和记录里的 `lastReplyText`；
  外部看不到它的对话过程，也不能关注它。
- 一次性子代理由 `spawnOneTask` 自己再实现一遍 agent 创建（派生配置、建实例、共享设施、
  登记节点、`init()`、权限继承、会话对象），与 `createAgentSession` 是两份并行的代码；独立模式
  （非同一上下文）现在还会写会话库、标 `session_kind=subagent`，并按 `session_id` 支持续跑。
- 后台任务分两种：把一次工具调用放到后台（`kind=tool`），或起一个子代理放到后台（`kind=agent`）。
  后者没有会话地址，只在 `async_works` 清单里有一个 id 和状态。
- 会话列表跳过 `kind` 非空的全部行（`agent` / `subagent`），client 只能看到根会话。
- 工具没有「启动方式」属性：`agentxx_agent_run` 直接调用是同步的，经 `agentxx_async_run` 放后台
  也行，靠模型自己选。

不做的代价：用户看不到后台 agent 做了什么，只能等最终回复；插件想展示任务进度只能自己订阅
`agent.progress` 再拼；每加一种会话都要重复实现一遍创建、输入、取消、中断、回收；后续加 client
展示还要再改一次端点。

## 2. 现状调查

### 2.1 会话种类对照

| 种类 | 入口 | 会话 id | 驱动 | 输出 | list.db kind | 会话库 |
|---|---|---|---|---|---|---|
| 根会话（主会话） | `session_focus` / `user_input` | 调用方给 | `SessionRuntime::run()`（`session_endpoint.cpp:2287`） | `SessionIO`：delta / sync / 上下文统计 / 队列 / 标题 / 中断 | 空 | 跟随配置 |
| 根会话（插件根） | 插件 `mount_root` + `open_channel` | 插件给 | `LocalHostRuntime` → 同一套端点与 `SessionRuntime` | 同上（插件自己的回调收事件） | 空 | 该根的会话存储 |
| agent 会话（`agentxx_agent_run`） | `events::ReqAgentRun` 服务（根与子 agent 的总线上都注册） | `agent_<type>_<agentId>_<n>` 或调用方指定 | `AgentHost::driveAgentSession`（`agent_host.cpp:2553`） | 主程序总线 `agent.progress` / `agent.done`；`lastReplyText` | `agent`（来自 `agent_type` meta） | 跟随创建者 |
| 一次性子代理 | `spawnBatch` → `spawnOneTask`（`agent_host.cpp:1035`） | 内部生成 | `spawnOneTask` 内跑一轮 | 无 io；HIL 冒泡到父会话总线 | `subagent`（meta `session_kind`） | 跟随创建者（同一上下文模式不写） |
| 后台任务 `kind=tool` | `agentxx_async_run`；插件 `submit_async_work` kind=1 | `async-<n>` | `AsyncWorkManager` → `runToolWork` | 结果事件 + 投递 | 无独立会话 | 无 |
| 后台任务 `kind=agent` | 插件 `submit_async_work` kind=0；`spawnBatch` 的 `task.async` 分支（无调用方） | `async-<n>` | `AsyncWorkManager` → `spawnOneTask` | 结果事件 + 投递 | `subagent` | 跟随创建者 |

同一上下文模式的子代理跑在父会话上，不单独存在（上下文压缩用它），不在此表单列。

### 2.2 根会话路径

- 地址与路由：`HostEndpoint::handleSessionFocus` → `findAgentEndpoint(agentId)` → `routeSessionMessage` →
  `AgentEndpoint::getOrCreateSession(sessionId)`；`agentId` 必须是 `HostEndpoint::agents_` 里已挂的根。
- `SessionRuntime`（`host_endpoint.h:91`）：`agent()` 取 `agentEndpoint_->agent()`（根 agent），
  `agentId_` 是根 id，`sessionId_` 是会话 id；`run()` 预热会话（`getSessionAsync`）、恢复中断
  （`host->interrupts().restoreSession(sess)`）、挂 `sess->inputSink`，然后循环取 `inbox_` →
  `agent->runSessionTurnAsync(..., io = shared_from_this())`。
- `publishFromSession`：delta 进 `DeltaReplayBuffer` 再 `HostEndpoint::publishSession`（只发关注的连接）。
- 中断：`requestInterrupt` 调 `PendingInterruptCenter::ask`，`agentId` 填根 id，`agentType` 取
  `agentConfig->agentName`。
- 停止：`stop()` / `stopImpl()`（`session_endpoint.cpp:2534`）、宽限期（`onUiConnectionsLost()` →
  `startGraceTimer()` → 到期取消轮次）。管理：`AgentSessionDirectory`。

### 2.3 `agentxx_agent_run` 的 agent 会话路径

- `AgentHost::runAgentSession`（`agent_host.cpp:2701`）：找登记或从库加载 `AgentSessionRecord`；
  空闲时把消息入 `session->queue()` 并 `ensureAgentSessionDriver`，忙时登记待注入输入；然后在
  `waiter` 上等本轮结束（`wakeAgentSessionWaiters`），按 `lastOutcome` / `lastReplyText` 回
  `RespAgentRun`。
- `createAgentSession`（`agent_host.cpp:2292`）：`makeSubagentConfig(..., SubagentInherit::full())`
  派生配置 → `createAgentInstance` → `injectShared` → 用量与存储跟随创建者 → `claimStoreRoot` →
  节点登记 → `registerAgentService`（子 agent 也能再建 agent 会话）→ `agent->init()` → 权限状态继承 →
  `subCtx->getSession(agentSessionId)`、写 meta `agent_type` → `bindIoThread` → 会话总线与
  `registerAgentSessionInterruptResponders` → 写 `AgentSessionRecord`、`session->inputSink = rec->sink`
  （`AgentSessionInputSink`，`agent_host.cpp:205`）。
- `driveAgentSession`：循环取队列 → `runSessionTurnAsync`（`io = nullptr`，`callback` 只把 `LLM_TOKEN`
  转成 `publishProgress`）→ `noteTurnOutcome` → 记 `lastReplyText` → 结束后 `publishDone` 与
  `sweepAgentSessions()`。
- 回收：`sweepAgentSessions()`（`agent_host.cpp:3213`）按 `agentSessionIdleTimeout`（默认 5 分钟）与
  `maxAgentSessions`（默认 5，LRU 用 `useSeq`）销毁；`detachAgentSessionRecord` 清 `inputSink`、
  失效中断、唤醒等待者。
- 中断：`registerAgentSessionInterruptResponders` 注册 `ReqInterrupt` / `ReqPermission`，经
  `PendingInterruptCenter::ask(PendingInterruptAsk{agentId = 派生节点 id, sessionId = agentSessionId, ...})`
  等用户回答；全量列表经 `pending_interrupts` 广播给所有连接。
- 工具侧：`AgentRunTool`（`tools/subagent.cpp`）参数只有 `agentSessionId` / `agent_type` / `message` /
  `attachments`，经总线 `ReqAgentRun` / `ReqAgentCancel` / `ReqAgentQuery` 三个同步请求；结果末尾附
  `[agent session: <id>]`（`renderAgentSessionFooter`）。
- 请求结构 `events::ReqAgentRun`：`agentSessionId` / `agentType` / `message` / `attachments` /
  `callerSessionId` / `callerAgentId`；`RespAgentRun` 返回 `agentSessionId` / `content` /
  `errorMessage` / `hasError` / `canceled` / `interrupted`。
- 进度事件：`HostTopic::AgentProgress` / `AgentDone` 只在 `agent_host.cpp` 发布，仓库里只有测试订阅。

### 2.4 一次性子代理：谁在用，怎么构造，会不会写会话库

- `service.subagent.execute`（`SubAgentManagerTool`，`tools/subagent.cpp:473` 注册）只注册总线服务，
  不是模型工具（没有注册工具名）。调用方是上下文压缩 `SummarizationMiddlewareHandle`：
  自动压缩走总线 `ReqSubagentExecute`，手动压缩（`direct`）直接 `host->spawnBatch`；两条路都是
  同一上下文模式（`sessionId` = 父会话），不写会话库。
- `agent.spawn`（`ReqHostSpawn`，`agent_host.cpp:337`）转 `spawnBatch` 单任务；全仓库没有调用方。
- `spawnBatch` 的 `task.async` 分支：`parseSubagentBatchFromInterrupt` 会读 `async` 参数，但
  `SubAgentManagerTool::buildInterruptArg` 不写它，工具路径没有生产者。
- `AsyncWorkManager` 的 `kind=agent` 任务：来自插件 `submit_async_work` kind=0 与测试；独立模式
  （非同一上下文），会写会话库。
- 构造路径与 `createAgentSession` 并行：`makeSubagentConfig` → `createAgentInstance` →
  `injectShared` → 事件中心 / 用量记账 / 共享存储继承 → `claimStoreRoot` → 节点登记 → `init()` →
  权限状态继承 → `getSession` → `bindIoThread` → 会话总线与 HIL 冒泡 → 跑一轮 → 回收节点。
  它自己的会话存储分支：
  `subStoreRoot = (sameContext || parentSessionId.empty()) ? "" : sessionStoreRootOf(*parentConfig)`；
  非空时 `enableSessionStore = true`、写 meta `session_kind = subagent`；`resumeSessionId`（参数
  `session_id`）在库里找到 `session.db` 后复用会话 id 续跑（只有测试在用）。
- 任务参数 `SubagentTask`（`base/subagent_task.h`）：`name` / `systemPrompt` / `message` / `messages` /
  `sessionId`（同一上下文模式）/ `resumeSessionId` / `tools` / `enableSummarization` /
  `keepProvidedSystemMessage` / `inheritRequestTools` / `toolExecutionDisabled` / `inherit` /
  `resultId` / `async` / `eventName`。

### 2.5 后台任务与 `kind`

- `agentxx_async_run` 恒 `spec.kind = AsyncWorkKind::Tool`（`tools/async_tools.cpp:524`），目标工具
  与参数原样交给后台（含 `agentxx_agent_run`）；只拒绝把 `agentxx_async_run` 自己当目标。
- `AsyncWorkKind::Agent` 的来源：`spawnBatch` 的 `task.async` 分支（`agent_host.cpp:1813`，无实际
  调用方）、插件 `submit_async_work` 且 `spec->kind == 0`（`plugin_vtable_runtime.cpp:657`；
  `AgentxxPluginAsyncWorkSpec::kind` 默认就是 0）、测试；`AsyncWorkSpec::kind` 默认也是 `Agent`
  （`async_work.h:99`）。
- `kind` 的用处：
  - `AsyncWorkManager::runner` 分岔：`kind=tool` 走 `runToolWork`，`kind=agent` 走 `spawnOneTask`
    （`async_work.cpp:1134`、`1160`）。
  - 运行超时：`kind=tool` 由 `runToolWork` 自己在等待循环里计时，到点按失败收尾（`hasError`，
    `canceled=false`）、不置取消令牌，工具执行体继续跑、结果丢弃；`kind=agent` 由 `runner` 挂
    定时器置取消令牌。
  - `entryJson` / `toString`、`WireAsyncWorkItem.kind`（`wire_messages.h:531`；TUI 收到后放在
    `TUIAsyncWorkItem.kind`，侧边栏没有显示）。
- 等待侧 `agentxx_async_await` 的 `timeoutMs` 只结束等待（`waitTerminal` 返回超时，不取消任务），
  与任务侧超时是两件事。
- 手动取消 `AsyncWorkManager::cancel`：置取消令牌并叫醒等待方，`finishEntry` 按 `canceled` 收尾，
  发 `agentxx.agent.async.done`（`canceled=true`）、`on_event` 的 `Canceled` 阶段，并按
  `notify_delivery` 投递通知。
- 插件 `submit_async_work` 的 kind=0 字段都是子代理参数：`system_prompt` / `message` / `model` /
  `tools_json` / `plugins_json` / `mcp_servers_json` / `skills_json` / `memory_files_json` /
  `rag_docs_json` / `work_dir` / `language` / `permission_allow_json` / `permission_deny_json` /
  `interrupt_policy` / `interrupt_timeout_ms`，另有 `notify_delivery` 与事件回调。

### 2.6 插件与代码怎么构造 agent

- 插件 `mount_root`：`AgentxxPluginMountRootSpec`（`name` / `config_json` / `mount_plugins` /
  `include_creator`）→ `PluginManager::runtimeMountRoot` → `AgentHost::createAgent(config)`（与主根
  同一工厂，默认 `CodeAgent`）→ `agent->init()` → `mountRoot`，根 id `ext:<owner>:<n>`。
  这是新建一个根，与主会话的根同类，只是配置来自插件。
- 插件 `open_channel`：`AgentxxPluginChannelSpec`（`root_id` / `session_id` / `title` / `model` /
  `max_queue` / `interrupt_timeout_ms` / `on_event`）→ `sessionClaims().claim(root->sessionKey(),
  sessionId, ownerTag)` + `PluginChannelAgentIO`（客户端端点，delta 按 60ms 合批）+
  `LocalHostRuntime::create(root.agent, clientIO, ...)` → 该根的 `HostEndpoint` / `AgentEndpoint` /
  `SessionRuntime`。与主会话同一条路径，只是客户端端点是插件自己的回调。
- 插件另一条路：`submit_async_work` kind=0 → `spawnOneTask` 起一个独立子代理，可带模型 / 工具 /
  插件 / MCP / Skill / Memory / RAG / 工作目录 / 语言 / 权限覆盖，但不在会话运行时里跑，也不能查看。
- 代码：`AgentHost::create`（挂根）、`createAgent(config)`、`createAgentInstance`
  （`cfg_.agentFactory` 可换 agent 实现）、`mountRoot`、`attachRoot`；agent 会话经
  `events::ReqAgentRun`（`registerAgentService`）或直接调 `runAgentSession`；`createAgentSession`
  用 `makeSubagentConfig(..., SubagentInherit::full())` 复制父配置（插件 / MCP / Skill / Memory /
  RAG 全部继承）。

### 2.7 工具的启动方式（核对结果）

- `XXToolBase`（`tools/tool.h`）现有构造参数与字段：`autoSummaryOutput` / `canDelayLoad` /
  `maxRetry` / `repeatCallCheck` / `supportsParallel`，构造时写进 `neograph::Tool::extra`（
  `tools/tool.cpp:59` 起）；`ToolcallWrapNode` 读 `tool.extra["supportsParallel"]` /
  `repeatCallCheck` / `maxRetry` / `autoSummaryOutput`。**没有与异步启动相关的参数**。
- 「不允许 `agentxx_async_run` 自己当异步目标（避免嵌套）」现在是 `AsyncRunTool::execute_async`
  里的一条硬编码检查（`tools/async_tools.cpp:434`：`toolName == get_name()` → 参数错误），
  prompt 里也有一句（`prompt.cpp:411`）。没有通用的「某工具不能经 `agentxx_async_run` 启动」机制。
- 插件工具的声明走 `AgentxxPluginToolSpec::flags` 位（`plugin_api.h:227`）：
  `AUTO_SUMMARY`、`PARALLEL_SAFE`、`REPEAT_CALL_CHECK`，注册时由 `PluginTool` 构造参数转给
  `XXToolBase`（`plugin_manager_adapters.cpp:75`）；没有启动方式的位。
- `agentxx_async_run` 提交时只按「目标工具在创建者身上可用」和权限检查决定；`agentxx_agent_run`
  是同步工具，直接调用会阻塞本轮到 agent 会话同一轮结束；`prompt.cpp:323` 有一句提示：要放后台
  就改用 `agentxx_async_run`。

### 2.8 地址、列表与中断

- 地址：线协议会话级消息都带 `(agentId, sessionId)`；`HostEndpoint::handleSessionFocus` 要求
  `agentId` 是已挂的根；`SessionRuntime::agentId()` 用于回包地址、模型与权限状态、host tool 调用。
- 列表：`SessionListDb` 的 `kind` 取 meta `session_kind`，为空且 `agent_type` 非空时算 `agent`
  （`session_list_db.cpp:108` 的 `syncSessionListRow`）；`SessionCatalog::listSessions` /
  `listSessionsPage` / `searchSessions` 跳过 `kind` 非空的行；`list_sessions` 应答每项只有
  `sessionId` / `title` / `lastActiveMs` / `storeBytes`；索引缺失时扫描会话目录重建
  （`scanListRows`）。
- 会话库 meta（`session_db.cpp` / `session_store.cpp`）：`session_id` / `title` / `title_source` /
  `last_active_ms` / `agent_type` / `session_kind` 等，没有格式版本字段。
- 中断：`PendingInterruptCenter` 进程一份，`resolve` 只按 `interruptId` 定位；
  `WirePendingInterrupt` 带 `agentId` / `sessionId` / `agentType` / `sessionTitle`；agent 会话的
  `agentId` 现在是派生节点 id（不在根表里），根会话的是根 id。
- 后台任务清单：`WireAsyncWorkItem.id` 就是 `asyncId`（`kind=agent` 时同时是任务会话 id），清单里
  没有会话地址。

### 2.9 约束

- **单驱动者**：`Session::inputSink` 同一时刻只能有一个驱动者（`session_input_sink.h` 的不变式）；
  `SessionRuntime::run` 与 `AgentSessionInputSink` 现在各占一边。
- **线程**：`AgentHost` 与 `HostEndpoint` 共用同一个 io_context（`HostEndpoint::create` 取
  `host->ioCtx()`），`SessionRuntime` 与 agent 会话都在这个执行器上，不需要跨线程投递。
- **会话存储**：`SessionClaims::claimStoreRoot` 保证同一会话库不被两个 agent 同时打开；会话目录
  `{存储根}/{会话 id}/session.db` 与根会话同层。
- **会话 id 空间**：agent 会话 id 可以来自调用方（`agentxx_agent_run` 的 `agentSessionId`），与根
  会话 id 在同一个存储根下共用目录名，没有冲突检查。
- **破坏性改动允许**：未发布，不保留旧程序、旧插件、旧数据的兼容。重构前的旧会话数据（旧
  `list.db`、没有新标记的会话库）不迁移：加载直接报不兼容错误。线协议版本号与插件接口表版本号
  仍按规则改（接口表删改成员换 IID，追加成员 `VERSION` +1）。
- **受检模块**：`SessionRuntime` 里有多处 `verify::kRuntimeChecks` 接入点（`SubscriberModule` /
  `SessionModule`）；非根会话接入时这些检查同样生效。
- **文档**：`docs/zh-cn/design/index.md` 远程通信一节写着"只有根可寻址，子代理不对外"，要改。

## 3. 方案

### 3.1 目标形态

| 会话 | 种类 kind | 会话库 | 会话列表 | 可关注 / 收外部输入 | 驱动 |
|---|---|---|---|---|---|
| 主会话、插件根会话、代码建的根会话 | `agent` | 跟随配置 | 默认列出 | 是 | `SessionRuntime` |
| `agentxx_agent_run` 的会话、代码/插件建的派生会话 | `subagent` | 跟随创建者（可自定义） | 加 kinds 参数列出 | 是 | `SessionRuntime` |
| 一次性子代理（上下文压缩等内部委派） | `subagent` 的一次性预设 | 不写 | 不列 | 否 | 创建后直接跑一轮，跑完释放 |
| 后台任务 | 不是会话（它跑的工具可以是 `agentxx_agent_run`） | — | 不列 | — | `AsyncWorkManager` → `runToolWork` |

1. **一个创建入口**：会话创建与运行请求统一为扩展后的 `events::ReqAgentRun`，`AgentHost` 里
   只有一份创建实现（agent 派生配置、实例、共享设施、登记、`init()`、权限继承、会话对象、
   会话总线），下面三种入口只差填哪些字段：
   - 模型工具 `agentxx_agent_run`：只填现有四个参数（`agentSessionId` / `agent_type` / `message` /
     `attachments`）；预设 `sessionKind = subagent`、`inherit` 全继承、上下文压缩跟随配置、会话
     存储跟随创建者、接受外部输入。不开放 kind、存储、模型、工具等自定义项。
   - 代码与插件：填同一份请求的完整字段，可指定 `sessionKind`（`agent` / `subagent`）、
     `enableSessionStore`、`acceptExternalInput`、继承、模型、系统提示词、工具、插件 / MCP /
     Skill / Memory / RAG 挂载、工作目录、语言、权限。
   - 一次性子代理：同一实现加一次性预设 `enableSessionStore = false`、
     `acceptExternalInput = false`（不写会话库、不登记、不对外可寻址），由 `spawnBatch` 直接跑
     一轮后释放；不再有自己的构造代码、存储分支与续跑。
2. **运行时统一**：所有可寻址的会话由 `SessionRuntime` 驱动，`SessionRuntime` 带「本会话用的
   agent」与种类属性；删 `AgentHost::driveAgentSession` 与 `AgentSessionInputSink`。
3. **进度与完成走会话事件**：删 `HostTopic::AgentProgress` / `AgentDone`，agent 会话的进度与
   结果由会话运行时的同步与增量推给关注它的连接（与根会话一致）。
4. **后台任务只有一种**：把一次工具调用放到后台跑。删 `AsyncWorkKind`、`WireAsyncWorkItem.kind`；
   `agentxx_agent_run` 改为仅异步（模型只能经 `agentxx_async_run` 启动它）；插件要起带自定义
   配置的后台 agent 会话，用统一会话入口建 `subagent` 会话并发输入。
5. **运行超时改为取消**：任务设了 `runTimeout` 时，到点置取消令牌并叫醒等待方，任务按取消收尾
   （状态 `canceled`，错误写明运行超时），结果事件、`on_event` 回调与 `notify_delivery` 都按取消
   路径通知订阅者；`agentxx_async_await` 的 `timeoutMs` 只结束等待，不影响任务；默认
   `runTimeout = 0` 不限制。
6. **工具带启动方式属性**：`both`（默认）/ `synchronousOnly` / `asynchronousOnly`。放在
   `XXToolBase` 的构造参数并写 `extra["launchMode"]`；插件工具用 `AgentxxPluginToolSpec::flags`
   的两个新位声明，未声明 = `both`（插件不用改）。`agentxx_agent_run` = `asynchronousOnly`；
   `agentxx_async_run` = `synchronousOnly`（取代现在对自身的硬编码检查）；
   `agentxx_agent_query` / `agentxx_agent_cancel` 保持 `both`。
7. **列表与可见性**：`list.db` 的 kind：根会话写 `agent`，派生会话写 `subagent`；默认列表只列
   `agent`，可按 kinds 参数列出 `subagent`；列表项带 `kind` / `agentType` / `creatorSessionId`；
   `WirePendingInterrupt.agentId` 改为所属根 id。重构前的旧数据不兼容，加载报错。
8. **回收**：派生会话保留空闲超时（5 分钟）与 LRU 上限（5 个），有关注时不回收、LRU 优先淘汰
   无人关注的；根会话规则不变。

命名约定（本次新加的标识符与字段）：用完整单词，不用缩写。例如 `SessionRuntimeOptions`、
`sessionKind`、`enableSessionStore`、`acceptExternalInput`、`sameContextSessionId`、
`workingDirectory`、`ragDocuments`、`synchronousOnly` / `asynchronousOnly`；事件结构沿用项目
既有的 `ReqAgentRun` / `RespAgentRun` 前缀。

### 3.2 第 1 步：`SessionRuntime` 支持自带 agent 与会话属性

改动：
- `SessionRuntime` 加成员：`std::shared_ptr<BaseAgent> agent_`（空 = 用 `AgentEndpoint` 的根 agent，
  `agent()` 优先返回它）、`sessionKind_`、`agentType_`、`creatorAgentId_` / `creatorSessionId_`；
  构造参数换成 `SessionRuntimeOptions` 结构。
- 按种类区分的规则：
  - 宽限期（`onUiConnectionsLost`）：只对 `agent` 生效；`subagent` 不因没有界面连接而取消轮次。
  - 模型与权限状态：`AgentEndpoint` 的模型清单与权限状态是根级的；非根会话的模型读它自己的
    agent，不进 `model_list` / `permission_state` 推送（这两项只在根会话首次关注时补发）。
- `AgentEndpoint::getOrCreateSession` 增加带 `SessionRuntimeOptions` 的重载，并加
  `stopSession(sessionId)` 与「是否空闲 / 最后一次活动时间」查询（回收用）。

验证：`agent_host`、`agent_session`、`local_host_runtime`、`remote_agent`、`session_sync` 行为
不变；新增一条用例：手工建一个 `subagent` 种类的运行时，能关注、能收到同步与 delta、断开连接
不触发宽限期取消。

### 3.3 第 2 步：统一会话创建入口（扩展 `ReqAgentRun`）

改动：
- `events::ReqAgentRun` 扩展为创建与运行请求（所有入口共用）：
  - 原有：`agentSessionId`、`agentType`、`message`、`attachments`、`callerSessionId`、`callerAgentId`。
  - 新增：`sessionKind`；`enableSessionStore`（`std::optional<bool>`，空 = 跟随创建者）；
    `acceptExternalInput`（`std::optional<bool>`，空 = true；false 为一次性预设）；
    `messages`（结构化初始上下文）；`sameContextSessionId`（同一上下文模式运行的会话 id）；
    `inherit`（`SubagentInherit`）；`model`、`systemPrompt`、`tools`、`enableSummarization`、
    `keepProvidedSystemMessage`、`inheritRequestTools`、`toolExecutionDisabled`；
    `pluginMount`、`mcpServers`、`skills`、`memoryFiles`、`ragDocuments`、`workingDirectory`、
    `language`、`permissionAllowPaths`、`permissionDenyPaths`。
  - 改名：`SubagentTask::sessionId`（同一上下文模式的会话 id）→ `sameContextSessionId`（`ReqAgentRun`
    与 `SubagentTask` 同一叫法）；`SubagentTask::name`（目标 agent 模板名）→ `agentType`，与
    `ReqAgentRun` 一致；`workDir` → `workingDirectory`、`ragDocs` → `ragDocuments`。
- `AgentHost` 出一份创建实现（现在的 `createAgentSession` 与 `spawnOneTask` 的构造部分合并）：
  派生配置（`makeSubagentConfig` 加 `inherit` 与上面各项覆盖）、`createAgentInstance`、
  `injectShared`、事件中心 / 用量记账 / 共享存储 / 工作目录继承、`claimStoreRoot`、节点登记、
  `init()`、权限状态继承、会话对象与会话总线；`acceptExternalInput = false` 时不建运行时、不登记、
  不进 `AgentSessionRecord`。
- 入口包装：
  - `agentxx_agent_run` 仍只发原有字段（服务端按预设补 `sessionKind = subagent` 等）。
  - 代码与插件构造同一份请求（插件见第 8 步）。
  - `spawnBatch` 把每个 `SubagentTask` 转成请求并加一次性预设（`enableSessionStore = false`、
    `acceptExternalInput = false`），调同一实现跑一轮后释放。
- `spawnOneTask` 删掉自己的存储与续跑：`subStoreRoot` / `enableSessionStore` /
  `sessionStoreDirectory` / 写 meta `session_kind` / `resumeSessionId` 的 `session.db` 检查与恢复；
  `SubagentTask` 删 `resumeSessionId`、`async`、`eventName`，`parseSubagentBatchFromInterrupt` 与
  `SubAgentManagerTool` 的参数解析跟着删；`RespSubagentBatchItem` 删只有异步委派才用的
  `started` / `asyncId` / `eventName` / `subagent` 与 `spawnBatch` 的 `task.async` 分支。
- `spawnOneTask` 的结果不再带 `[agent session: <id>]`（没有会话存储、不能续跑）；`agentxx_agent_run`
  的结果仍带。

验证：`agent_host`、`agent_session`、`subagent_tool`、`prompt_cache_prefix`、`persist_semantics`；
新增用例：一次性子代理不写会话库、不出现在列表里；同一上下文压缩仍走原路径。

### 3.4 第 3 步：`agentxx_agent_run` 会话改由 `SessionRuntime` 驱动

改动：
- `AgentHost::runAgentSession` 改为：解析目标根（创建者所属根）→ `HostEndpoint::findAgentEndpoint`
  → 取/建会话运行时（工厂里新建会话用第 2 步的创建实现，冷会话用现在 `loadAgentSession` 的
  加载逻辑）→ `submitUserInput` / 入队 → 等本轮结束 → 用最近一轮结果组装 `RespAgentRun`。
- `cancelAgentSession` → `SessionRuntime::cancelTurn()`（保留"只取消当前轮、队列置暂停"的语义）；
  `queryAgentSession` → 读运行时的状态（运行中 / 排队 / 中断 / 最近一轮结果），冷会话仍读库。
- 写 meta：根会话与派生会话都写 `session_kind`（`agent` / `subagent`）。
- 删除：`driveAgentSession`、`ensureAgentSessionDriver`、`AgentSessionInputSink`、
  `submitAgentSessionInput`、`resumeAgentSessionInterrupt`，以及 `AgentSessionRecord` 里只服务于
  驱动循环的字段（`running` / `cancelToken` / `cancelRequested` / `resumeRequested` / `waiters` /
  `sink` / `lastOutcome` / `lastError` / `lastReplyText`）。`AgentSessionRecord` 只留登记部分：
  会话 id、派生节点 id、agent 类型、创建者、`lastActive`、`useSeq`。
- 回收：`sweepAgentSessions` 改成调 `AgentEndpoint::stopSession`，规则保持（空闲超时 + LRU 上限，
  有关注时不回收）。
- 中断：`PendingInterruptAsk.agentId` 改为所属根 id（现在传的是派生节点 id），`agentType` 不变；
  `WirePendingInterrupt` 的地址与 `session_focus` 一致。
- 删除 `HostTopic::AgentProgress` / `AgentDone` 与 `publishProgress` / `publishDone`：agent 会话的
  进度与结果改由会话运行时推给关注它的连接（与根会话一样走 `SessionIO` 的同步 / delta）；订阅这
  两个事件的测试改断言会话事件。

验证：`agent_host`、`agent_session`、`plugin_agent_runtime`、`control_commands`；新增用例：
agent 会话能被关注并收到 delta / sync、能在运行中被取消、能收到并回答中断。

### 3.5 第 4 步：工具启动方式，`agentxx_agent_run` 改仅异步

改动：
- `XXToolBase` 构造参数末尾加 `LaunchMode launchMode = LaunchMode::Both`（枚举 `Both` /
  `SynchronousOnly` / `AsynchronousOnly`），`extra["launchMode"]` 写 `"both"` /
  `"synchronous_only"` / `"asynchronous_only"`；`XXToolWrap` 同样传下去。
- `AgentRunTool` 取 `AsynchronousOnly`；`AsyncRunTool`（`agentxx_async_run`）取 `SynchronousOnly`。
- `ToolcallWrapNode`：模型直接调用 `asynchronousOnly` 工具时返回失败结果（说明只能经
  `agentxx_async_run` 启动），不执行工具。
- `agentxx_async_run`：目标工具的启动方式为 `SynchronousOnly` 时以参数错误拒绝并写明原因（现在
  对 `agentxx_async_run` 自己的硬编码检查由这条取代）；`asynchronousOnly` / `both` 照常提交。
- 插件工具：`AgentxxPluginToolSpec::flags` 追加两个位（`AGENTXX_PLUGIN_TOOL_FLAG_SYNCHRONOUS_ONLY`
  = `1 << 3`、`AGENTXX_PLUGIN_TOOL_FLAG_ASYNCHRONOUS_ONLY` = `1 << 4`），两个都未置位 = `both`，
  `PluginTool` 构造时转成 `XXToolBase` 的启动方式；插件不改代码即为 `both`。
- prompt：`agentxx_agent_run` 描述改成"必须经 `agentxx_async_run` 启动"；`agentxx_async_run` 描述
  说明 `synchronousOnly` 的工具不能放后台（`prompt.cpp` 两处）。
- 代码与测试里直接调 `agentxx_agent_run` 的地方：代码改调 `ReqAgentRun`，模型侧用例改成
  `agentxx_async_run(tool="agentxx_agent_run", ...)`。

验证：`subagent_tool`、`async_tools`、`async_work`、`agent`、`agent_host`、`agent_session`；
新增用例：`asynchronousOnly` 工具直接调用被拒、`synchronousOnly` 工具经 `agentxx_async_run` 被拒、
插件工具声明两个位后生效。

### 3.6 第 5 步：后台任务只留工具任务，删 `AsyncWorkKind`，运行超时改为取消

改动：
- `AsyncWorkSpec` 不再继承 `SubagentTask`，只留 `name`、`asyncId`、`creatorAgentId` /
  `creatorSessionId` / `queueKey` / `owner`、`baseConfig`、`workingDirectory`（原 `workDir` 改名）、
  `toolName`、`toolArgs`、`queueTimeout`、`runTimeout`、`delay`、`notifyDelivery`、`onEvent`、
  `resultId`；删 `model` / `plugins` / `mcpServers` / `skills` / `memoryFiles` / `ragDocuments` /
  `language` / `permission*` / `interruptPolicy` / `interruptTimeout`。
- `AsyncWorkManager::runner` 只走 `runToolWork`；删 `AsyncWorkKind`、`toString(AsyncWorkKind)`、
  `entryJson` / 事件 payload / `on_event` 回调里的 `kind`，删 `WireAsyncWorkItem.kind` 与
  `TUIAsyncWorkItem.kind`。
- 运行超时改取消：
  - `runner` 挂运行超时定时器（只有一种任务）；到点记 `timedOut`，对运行中的任务置取消令牌并
    `wake->signal()`（与 `cancel()` 相同动作）；`runToolWork` 的等待只看完成与取消令牌，不再自己
    算运行超时。
  - 收尾按取消：`canceled = true`，`error = "run timeout: canceled after <N> ms (async_work run
    limit)"`；`agentxx.agent.async.done` 事件（`canceled=true` 带错误）、`on_event` 的 `Canceled`
    阶段与 `notify_delivery` 通知照常发出。
  - 工具不认识取消时执行体可能继续跑到自己结束，结果丢弃（与手动取消一致）；默认
    `runTimeout = 0` 不限制；排队超时不变；`agentxx_async_await` 的 `timeoutMs` 只结束等待、
    不影响任务。
- 插件 `submit_async_work`：删 `kind` 与只给 agent 任务的字段（`system_prompt` / `message` /
  `model` / `tools_json` / `plugins_json` / `mcp_servers_json` / `skills_json` /
  `memory_files_json` / `rag_docs_json` / `work_dir` / `language` / `permission_allow_json` /
  `permission_deny_json` / `interrupt_policy` / `interrupt_timeout_ms`），保留 `tool_name` /
  `tool_args_json` 与通用字段（`session_id` / `queue_key` / `name` / `notify_delivery` /
  `delay_ms` / `queue_timeout_ms` / `run_timeout_ms` / 回调）。插件要起带自定义配置的后台 agent
  会话，改用第 8 步的会话入口（建 `subagent` 会话并发输入）。
- 清理：`spawnOneTask` 与 `AsyncWorkSpec` 之间的参数传递（`applyAsyncWorkOverrides` 等）删除；
  `async_work.cpp` 的 `finishEntry` 里给子代理结果追加 `[agent session: <id>]` 的那段删除。

验证：`async_work`、`async_tools`、`plugin_agent_runtime`、`plugin_sdk`、`control_commands`、
`boundaries`；新增用例：设了 `runTimeoutMs` 的任务到点状态为 `canceled`、事件与回调收到取消与
超时原因、`agentxx_async_await` 等待超时不影响任务。

### 3.7 第 6 步：会话列表、线协议、旧数据不兼容与回收

改动：
- `SessionListDb` / `SessionCatalog`：`kind` 只读 meta `session_kind`（不再按 `agent_type` 猜）；
  创建会话时写入：根会话 `agent`，派生会话 `subagent`。列表查询加 kinds 过滤：默认只列 `agent`，
  可按 kinds 列出 `subagent`；返回项加 `kind` / `agentType` / `creatorSessionId`。
- 旧数据不兼容：不做迁移、不重建旧索引。
  - 会话库写入格式版本 meta `session_format_version`（当前 1）；加载会话时缺失或版本不符 →
    返回不兼容错误（`loadAgentSession` / `SessionRuntime` 加载 / 查询都按这一条）。
  - `list.db` 以 SQLite `PRAGMA user_version` 记索引版本（当前 1）；旧索引（版本不符）时列表查询
    返回不兼容错误，不再走「扫描会话目录重建」。
- 线协议：`WireListSessions` 加 `kinds`；`list_sessions` 每项加 `kind` / `agentType` /
  `creatorSessionId`；`WirePendingInterrupt.agentId` 改为所属根 id；删 `WireAsyncWorkItem.kind`；
  `kVersion` / `kMinVersion` +1，重新生成 `wire-protocol-fields.md` 与 `wire-schema.json`。
- 回收：关注中的会话不回收，LRU 优先淘汰无人关注的；派生会话空闲超时后停止运行时，历史留在
  会话库；一次性子代理不写库、不登记，没有可回收的运行时。

验证：`session_sync`、`remote_agent`、`session_persistence`、`persist_semantics`、`tui_settings`、
`boundaries`（协议字段文档一致）、`config_keys`；新增用例：旧格式索引与旧会话加载报不兼容错误。

### 3.8 第 7 步：client 展示

改动（TUI 为主）：
- 会话列表加种类筛选：默认只列 `agent`，切到 `subagent` 时列出派生会话；列表项显示 `agentType`
  与最近活动时间。
- 关注 `subagent` 会话与根会话走同一套：`session_focus` → 同步与增量 → 消息列表渲染。
- 中断弹窗：`pending_interrupts` 里非根会话的中断照常弹出（`agentId` 已是所属根 id）。
- 后台任务段：清单里没有 `kind` 了，条目点进它跑的会话（`agentxx_agent_run` 的后台任务会显示
  对应 agent 会话）。

验证：`tui_settings`、`tui_interrupt`、`tui_lazy_view`、`tui_input`。

### 3.9 第 8 步：插件接口

改动（在表尾追加，`VERSION` +1，读取用 `ifaceHas`；删改按 §2.9 换 IID）：
- `agentxx.agent.session` 表追加：
  - `list_sessions`（带 kinds 过滤与分页，异步回调返回 JSON 数组）；
  - `focus_session` / `unfocus_session`；
  - `submit_input` / `cancel_session` / `query_session`；
  - `run_agent_session`：参数与 `ReqAgentRun` 的字段一一对应（`session_kind`、
    `enable_session_store`、`accept_external_input`、`agent_type`、`model`、`system_prompt`、
    `tools_json`、`plugin_mount_json`、`mcp_servers_json`、`skills_json`、`memory_files_json`、
    `rag_documents_json`、`working_directory`、`language`、`permission_allow_json`、
    `permission_deny_json` 等），走同一份创建实现。
- `agentxx.agent.runtime` 表：`submit_async_work` 的 spec 删 `kind` 与子代理字段。
- `AgentxxPluginToolSpec::flags` 加两个启动方式位（见第 4 步）。
- 表数量不变（只追加成员），`boundaries` 的接口表校验跟着更新版本号宏。

验证：`boundaries`、`plugin_agent_runtime`、`plugin_example_runtime`、`plugin_sdk`；新增插件会话
表用例。

### 3.10 第 9 步：文档

- `docs/zh-cn/design/index.md` 远程通信一节：把"只有根可寻址，子代理不对外"改为"每个会话都属于
  某个根"；补会话种类、一次性子代理不写库不列表、可见性与回收规则。
- `docs/en/design/index.md` 同步。
- `docs/zh-cn/design/plugins.md`（`agentxx.agent.session` / `agentxx.agent.runtime` 的改动、
  工具 flags 的两个启动方式位）。
- `docs/zh-cn/design/events.md`（`agentxx.agent.async.*` 删 `kind`、运行超时改为取消、
  `agent.progress` / `agent.done` 删除）。
- `docs/zh-cn/design/configuration.md`（如 `subagent.*` / `async_work.*` 说明变化；`config-keys.md`
  是生成物，改源再重新生成）。
- `AGENTS.md` §2 关键类型（`SessionRuntime` 支持指定 agent；`AgentSessionRecord` 只剩登记；
  `AsyncWorkSpec` 只有工具任务；会话启动方式属性）。

## 4. 边界与兼容

- 未发布，破坏性改动允许：不保留旧程序、旧插件、旧数据格式的兼容。
- 旧数据：重构前的会话与索引不兼容，加载 / 列表直接报错，不迁移、不重建（会话库加格式版本
  meta，`list.db` 加 `user_version`）。
- 线协议：`WireListSessions` 加 `kinds`、列表项加 `kind` / `agentType` / `creatorSessionId`、
  `WirePendingInterrupt.agentId` 语义变化（派生节点 id 改为所属根 id）、删 `WireAsyncWorkItem.kind`；
  `kVersion` / `kMinVersion` +1，生成物重新生成。
- 插件接口表：`agentxx.agent.session` 表尾追加成员（`VERSION` +1，`MIN_VERSION` 不变，读取用
  `ifaceHas`）；`AgentxxPluginAsyncWorkSpec` 删 `kind` 与子代理字段；`AgentxxPluginToolSpec::flags`
  追加两个位（插件不改即为 `both`）；插件全局 API 代次按需 +1。
- 不做：跨进程查看别的进程的会话；子代理会话的独立权限模型；会话分叉与复制；给一次性子代理
  注入外部输入。

## 5. 验证

- 构建：`agent/script/windows_debug_build.bat --quick all`。
- 测试：`agent`、`agent_host`、`agent_session`、`local_host_runtime`、`remote_agent`、`session_sync`、
  `session_persistence`、`persist_semantics`、`event_bridge`、`interrupt_bus`、`message_supplement`、
  `race_guards`、`jsonl_mode`、`jsonl_runner`、`subagent_tool`、`async_tools`、`async_work`、
  `plugin_agent_runtime`、`plugin_example_runtime`、`plugin_example_chatbot`、`plugin_sdk`、
  `ffi_c_api`、`control_commands`、`tui_settings`、`tui_interrupt`、`tui_input`、`boundaries`、
  `config_keys`。
- 新增用例（按步）：非根会话的关注 / 同步 / 增量 / 取消 / 中断 / 列表 / 回收；一次性子代理不写
  会话库、不在列表；`asynchronousOnly` 工具直接调用被拒、`synchronousOnly` 工具经
  `agentxx_async_run` 被拒、插件工具启动方式位生效；后台任务跑 `agentxx_agent_run` 时能关注它的
  会话；`runTimeoutMs` 到点取消并通知订阅者；`agentxx_async_await` 等待超时不取消任务；旧数据
  不兼容报错；插件表新成员。
- 手工检查：TUI 会话列表分组与后台任务查看。

## 6. 风险

- `SessionRuntime` 里 `agent()` 的语义从"根 agent"变成"本会话的 agent"：用 `agent()` 的地方
  （模型、权限、host tool、`getSessionAsync`、`AgentContext`）要逐个核对；根会话路径不能变。
- 单驱动者不变式：`Session::inputSink` 只能有一个；第 3 步要把 `AgentSessionInputSink` 删干净，
  否则事件中心投递会进错驱动者。
- 把 `spawnOneTask` 并进统一创建实现时，上下文压缩的请求前缀一致性（`messages` /
  `inheritRequestTools` / `toolExecutionDisabled` / 模型固定为父会话模型）要逐项保留，否则压缩
  命中不了上游缓存或行为变化（`prompt_cache_prefix` 用例要盯住）。
- `agentxx_agent_run` 改仅异步后，原先同步调用的模型行为与测试全要改；prompt 与工具说明要写清楚
  "只能经 `agentxx_async_run` 启动"，否则模型会反复直接调用。
- 删 `AsyncWorkKind` 与运行超时改取消改动面大：`async_work` 的队列、超时、事件、线协议、TUI、
  插件表与 FFI 都要跟着改，漏一处会有编译错或空字段。
- 回收与关注冲突：外部关注中的会话被 LRU 回收会让客户端停在旧状态；要有关注优先规则与测试。
- 会话 id 冲突：`agentSessionId` 与根会话 id 共用同一根下的会话 id 空间，创建时要检查 `list.db`
  的 `kind` 与现有运行时，避免把根会话当派生会话加载。
- 命名调整会改到 `SubagentTask` / `ReqAgentRun` / `AsyncWorkSpec` 的字段与测试里的聚合初始化，
  要一次性搜全。
- 受检模块：`SessionRuntime` 的 verify 接入点对非根会话同样生效，要补对应模型或说明。
- 回滚：按步提交，每步可单独回退；第 2、5、6 步是破坏性改动，回退要连带恢复旧结构。

## 7. 已确认的决策（2026-12-31 与用户确认）

1. 一次性子代理复用统一的会话创建入口，加一次性预设（`enableSessionStore = false`、
   `acceptExternalInput = false`：不写会话库、不登记、不对外可寻址，跑一轮后释放）；去掉
   `session_id` 续跑与它自己的存储分支。
2. 一次性子代理的权限询问仍冒泡到父会话（默认冒泡；创建者不在时按拒绝）。
3. 工具启动方式落在工具属性上（`XXToolBase` 构造参数 + `extra["launchMode"]`）；插件工具用
   `AgentxxPluginToolSpec::flags` 新位声明，默认 `both`，插件不改代码；`agentxx_async_run` 取
   `synchronousOnly`（取代对自身的硬编码检查，保留明确错误提示）；`agentxx_agent_run` 取
   `asynchronousOnly`；`agentxx_agent_query` / `agentxx_agent_cancel` 保持 `both`。
4. 模型直接调用 `asynchronousOnly` 工具时返回失败结果，提示改用 `agentxx_async_run`。
5. 删 `AsyncWorkKind`、`WireAsyncWorkItem.kind`、`TUIAsyncWorkItem.kind` 与 `AsyncWorkSpec` 里
   只为 agent 任务存在的字段（`AsyncWorkSpec` 不再继承 `SubagentTask`）；运行超时改为取消任务
   并通知订阅者；`agentxx_async_await` 的等待超时只结束等待；默认 `runTimeout = 0` 不限制。
6. 插件 `submit_async_work` 删 `kind` 与子代理字段，只留工具任务；插件要起带自定义配置的后台
   agent 会话，改用 `agentxx.agent.session` 表尾追加的统一会话入口（建 `subagent` 会话并发输入）。
7. 会话创建与运行请求统一为扩展后的 `events::ReqAgentRun`，代码、插件、工具、一次性子代理都
   用这一份参数；新加的标识符与字段用完整单词，不用缩写。
8. 会话种类：根会话写 `agent`，`agentxx_agent_run` 与代码 / 插件建的派生会话写 `subagent`；
   默认列表只列 `agent`，加 kinds 参数才列 `subagent`。重构前的旧会话数据不兼容：加载报错，
   不迁移、不重建旧索引。
9. `HostTopic::AgentProgress` / `AgentDone` 删除，进度与完成改由会话事件通知。
10. 回收：派生会话保留空闲超时 5 分钟与 LRU 上限 5，有关注时不回收、优先淘汰无人关注的；根
    会话规则不变。
11. 远程 WS 客户端与本地一样能看到全部会话（与现有鉴权相同，不另分权限）。
