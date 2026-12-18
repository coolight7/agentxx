# 计划：AgentHost 级连接与会话解耦

> 状态：方案分析 v3（2026-12-17 二次修订）。第 1 题复议后改选 **AgentHost 级**连接（理由见 §3.1）；
> 第 2~5 题已定（§7）。行号以 2026-12-17 的工作区为准。

## 1. 背景

上一轮修 `AgentServer::controllers_` 的 key 与 `switchSession` 改绑定不一致时，比较过两个做法：服务端把连接
移交给目标会话的控制器，或客户端断开后用新 sessionId 重连。两个做法都在给同一件事打补丁：现在的连接绑定在
一个“会话控制器”上，而会话控制器同时是会话的运行实例。

- `AgentServer::controllers_`（`agent_server.h:122`）以客户端 `WireHello.sessionId` 为 key。选会话时
  `SessionServerAgentIO::switchSession`（`session_server_agent_io.cpp:2658`）原地改 `config_.sessionId`
  （`:2692`），`AgentServer` 不知情，`controllers_` 的 key 就过期了；同一个 sessionId 再接入还能建出第二个
  控制器（`getOrCreateController`，`agent_server.cpp:170`），两个控制器驱动同一个会话、各自广播。
- 换会话必须换连接或移交连接。连接上保存的状态（广播订阅、client host tool、历史尾窗、控制面角色）要跟着
  搬，或者重建。搬的时候还得绕开“断开时清理每连接资源”的逻辑。
- 很多本来属于 agent 级或进程级的操作放在了会话控制器上：模型配置增删（`handleAddModel` / `handleRemoveModel`）、
  完全授权状态、插件事件订阅、客户端 host tool 注册、后台任务统计、会话列表。接 N 个会话就有 N 份订阅、
  N 份内容相同的广播。
- 本地模式也绑死一个会话：`AgentSessionRuntime`（`session_runtime.cpp:63-80`）建一个
  `SessionServerAgentIO`（`cfg.sessionId`），控制面的 resolver 只认 `requested == cfg.sessionId`
  （`session_runtime.cpp:206-210`）；切到别的会话，控制面 `controlIoFor` 拿不到控制器就自己 `createController`
  （`control_plane.cpp:413-424`，存入 `ownControllers_`），于是又造出一个控制器。

agentxx 最近有破坏性重构窗口，不需要兼容旧客户端与旧服务端。本任务把连接上移，连接与服务解耦：连接属于
`AgentHost`（进程），会话只是连接关注的对象；地址里带 `agentId` 以区分同一个进程里的多个根 agent。
（本任务的分析经过两版：v2 曾定在 agent 根级，v3 复议后改为 AgentHost 级，见 §3.1。）

## 2. 现状调查

### 2.1 现在的分层与对象

| 层 | 类型 / 文件 | 持有内容 |
|---|---|---|
| 进程 | `AgentHost`（`agent_host.h`） | 共享 io 线程与线程池、hostBus、`PluginManager`（进程一份）、`ModelProviderRegistry`、`AsyncWorkManager`、根表与节点表；`attachRoot(agent)`、`mountRoot`、`spawnBatch` 派生子代理 |
| agent | `BaseAgent` / `CodeAgent` + `AgentContext`（`context.h`） | `sessions`（`SessionManager`，按 sessionId 的 `Session`）、工具表、中间件栈、会话总线、`host` 弱引用、`controlPlane`、`initNotifier` |
| 会话 | `Session`（`context.h:209` 起） | LLM 上下文、展示历史、`deltaSeq`、`cancelToken`、`modelName`、`contextStats`、`inputSink`、`io`（`shared_ptr<AgentIOBase>`） |
| 会话端点 | `SessionServerAgentIO`（4135 行 + 775 行头文件） | 连接层与会话运行时混在一个类里，见 2.2 |
| 网络入口 | `AgentServer`（`agent_server.cpp:231` 起） | HttpServer + WS；每条连接 `serveTransport`：等 `WireHello` → 鉴权 → `getSessionAsync` → `getOrCreateController(hello.sessionId)` → `attachClient` → `handleHello` → `co_await ctrl->runTransportLoop(transport)` → `onDisconnect` |
| 本地运行壳 | `AgentSessionRuntime`（`session_runtime.cpp`） | 一个 `clientIO_` + 一对 channel + 一个 `serverIO_`（`cfg.sessionId`）；`runMain()` 做 `agent->init()`、`attachRoot`、设置控制面 resolver、`co_await serverIO_->run()` |
| 控制面 | `ControlPlane`（`control_plane.cpp:413`） | 按 sid 缓存的 `sessions_`（`ControlClientAgentIO` + channel 对）；`controlIoFor` 先问 `resolver_`（`:421`）没有就 `createController`（`:424`）；`cmdUiSwitchSession`（`commands_session.cpp:572`）发 `WireSwitchSession` |
| 客户端端点 | `TUIClientAgentIO`、`StdIOClientAgentIO`、`ControlClientAgentIO`、`FfiClientAgentIO`（子类同为 `EmbeddedClientAgentIO`）；插件通道 `PluginChannelAgentIO` | 一个 `transport_`；TUI 的 `switchToSession`（`agent_tui.cpp:1914`）发 `WireSwitchSession`（`:1957`）；`followServerSession`（`:3050`）跟着服务端 Sync 里的 `sessionId` 切本地状态 |

### 2.2 `SessionServerAgentIO` 里混在一起的两类状态

**连接层**（应上移到 host 级端点）：

- `clients_`、`controlClients_`、`attachClient` / `detachClient` / `broadcastToClients` / `broadcastToClientsExcept` / `sendToClient`
- 每连接的状态与资源：`clientHistoryTail_`（按 transport）、`broadcastWatch_`（`BroadcastWatchState{tokens, pending}`，退订令牌登记在共享的广播注册表）、`clientHostTools_`（工具注册在共享 `toolRegistry`，此处存名字表）、`pendingCompactAcks_`（按发送方）、`pendingHostToolCalls_`、`callHostToolAsync`（选一个客户端执行）
- `cleanupClientResources`、断线等待定时器（`stopWhenAllClientsDisconnected` / `gracePeriod`）
- 权限状态事件、插件事件、后台任务统计的广播出口

**会话运行时**（应留在每会话对象里）：

- 队列与输入：`messageQueue_`、`queueState_`、`pendingInsert_`、`collectPending_` / `collectTimer_`、`locallyAdmittedInputs_`、`handleUserInput`、`pushMessageQueueItem`、`interruptAndRunNext`、`clearMessageQueue`、`removeQueueItem`、`sendMessageQueueUpdate`、输入记录的持久化 `persistInputAdmitted` / `persistInputStatus` / `recoverPendingInputs`
- 轮次驱动：`run()`（取队首 → `agent->runTurnAsync(config_.sessionId, …, io=this, …)`）、`turnActive_`、`SessionInputSink` 实现（`submitTurnInput` / `turnActive` / `onAsyncWorksChanged`）
- 同步与历史：`deltaBuffer_`、`buildFullSync` / `buildTailSync` / `buildIncrementalSync`、`handleGetViewMessages`、`onViewMessagesReplaced`、`sendContextStats`、`handleGetContext`、`WireCompactContext` 处理、压缩完成订阅
- 中断：`pending_`、`nextReqId_`、`handleInterrupt`、`resolveInterrupt`、`failAllPending`（依赖 `AgentIOBase::registerOnBus` 在会话总线上注册的中断/权限请求服务）
- 会话级查询与操作：`handleRenameSession`、`buildModelInfo` / `WireGetModel`、`WireSelectModel`、`WireListDir`
- 切换暂存：`switchSeq_`、`switchTargetId_`、`stashedWhileSwitching_`、`stashWhileSwitching`、`replayStashedWhileSwitching`，只为 `switchSession` 存在

### 2.3 轮次输出用的 io 口

`BaseAgent::runTurnAsync`（`base_agent.cpp:1616` 起）只用 `io` 三处：

- `io->registerOnBus(session->bus)`（`:1638`），在会话总线上注册中断与权限的请求服务，回调 `handleInterrupt`
- `session->io = std::move(io)`（`:1640`），EventBridge 通过 `session->io->sendToPeer(WireDelta)` 输出增量；
  `insertMessageTip`（`:1703`）用 `!session->io` 判断是否无界面
- `session->io` 是 `shared_ptr<AgentIOBase>`，跟着会话走

另有两处直接 `dynamic_cast<SessionServerAgentIO*>(session->io.get())` 取 `interruptTimeout()`
（`agent_runner.cpp:89`、`agent_host.cpp:1459` 子代理 HIL 超时），拆类后要改走接口方法。

### 2.4 线协议里有没有 sessionId（逐条核对 `agent_io_transport.h`）

带 `sessionId` 的消息：`WireHello`、`WireHelloAck`、`WireUserInput`、`WireInputAck`、`WireCancel`、
`WireSelectModel`、`WireInterruptRequest`、`WireInterruptExpired`、`WireTurnResult`、`WireAsyncWorkItem`、
`WireGetModel`、`WireGetAppendComponentInfo`、`WireGetContext`、`WireCompactContext`、`WireListSessions`、
`WireSwitchSession`、`WireMessageQueueUpdate`、`WireClearMessageQueue`、`WireRemoveQueueItem`、
`WireInterruptAndRunNext`、`WireGetViewMessages`、`WireViewMessagesPage`、`WireAddModel`、`WireRenameSession`、
`WireRenameSessionResult`、`WireRemoveModel`、`WireHostToolRegister`、`WireHostToolUnregister`、
`WireHostToolCall`。

不带 `sessionId` 的消息：`WireInterruptResponse`、`WireContextStats`、`WireError`、`WireLog`、`WireModelInfo`、
`WireAppendComponentInfo`、`WireContextMessages`、`WireSessionList`、`WirePluginData`、`WireBroadcastWatch`、
`WirePluginDataUp`、`WireListDir`、`WireListDirResult`、`WireGetPermissionState`、`WireSetFullAuth`、
`WirePermissionState`、`WireAddModelResult`、`WireRemoveModelResult`、`WireHostToolResult`、`WireAck`
（另有内嵌结构 `WireDirEntry`、`WireHostToolInfo`、`WireErrorCode`）。

协议版本当前是 `WireProtocol::kVersion = 5`、`kMinVersion = 5`（`agent_io_transport.h:117-125`）；能力协商常量
在 `:174` 起（`kCapInputDelivery`、`kCapInputAck`、`kCapQueueState`、`kCapQueueSnapshot`、`kCapViewAfterSeq`、
`kCapSessionSearch`、`kCapUiItems`、`kCapUiForm`、`kCapUiPanels`）。全协议没有 `agentId` 这个概念。

`WireHello` 里与某个会话相关的字段：`sessionId`、`lastSeq`、`afterViewSeq`、`historyTail`、`language`（服务端
用它写会话语言，`session_server_agent_io.cpp:2392`）；`model` 全仓库都是空串，`handleHello` 也不读。
`WireHelloAck` 里的会话级字段：`sessionId`、`workDir`（`getSessionWorkDir`）。

### 2.5 AgentHost 的进程级能力

| 能力 | 位置 | 说明 |
|---|---|---|
| 多根 | `AgentHost::mountRoot` / `unmountRoot` / `roots()`、`maxRoots = 8` | 插件可以挂自己的根（`plugin_manager_runtime.cpp:360`，agent 由 `host->createAgent(cfg)` 建，`:274`）；运行中随时挂载/卸载 |
| 根的身份 | `MountSpec{agentId, owner, primary, registerSubagentService}`、`AgentContext::agentId` | 内置根固定 `root`；插件根默认 `ext:<owner>:<n>`，插件可显式指定（`rootId`）；`AgentNode{agentId, name, parentAgentId, sessionId, depth, agent}` |
| 每根独立的数据 | `AgentContext`：`AgentConfig`（含 `availableModels`、`dataDir`）、`sessions`（`SessionStore`，存储根独占 `claimSessionStoreRoot`）、会话总线、事件中心（`events.md` §10：每个根一份 hub）、权限中间件、`controlPlane`（只有主根建过） | 会话以（存储根, sessionId）定位 |
| 进程共享 | io 线程与线程池、`hostBus`（`agentxx.agent.host.progress` / `done` / `message` / `spawn`）、`ModelProviderRegistry`（`AgentContext::modelRegistry`，`context.h:995`）、`PluginManager`（`pluginHost()`，`context.h:1044`）、`AsyncWorkManager`（`asyncWorksJson(creatorAgentId, creatorSessionId, …)`、`cancelAsyncWork`、`runningAsyncWork`）、`LogDispatcher`、`utilxx::getDeviceId()` | `AddModel` / `RemoveModel` 写的是 agent 自己的 `availableModels` 并同时改共享 registry（`handleAddModel`，`session_server_agent_io.cpp:3689`） |
| 所有根共用一条 io 线程 | `AgentHost::createAgent` 把新根的 ioCtx 换成容器的并把总线重建到容器执行器上（`agent_host.cpp:761` 起）；主根就是 host 的 ioCtx 来源（`AgentSessionRuntime::runMain`、`main.cpp:1329`）。`mountRoot` 目前不校验外部自建根的 ioCtx | host 级端点在一条 io 线程上跑，单线程无锁 |
| 会话接口 | `AgentContext::getSession` / `getSessionAsync`（获取或创建，`context.h:1206`、`:1209`） | 任意 sessionId 都可按需建出会话 |
| 根变化的通知 | 目前没有：`mountRoot` / `unmountRoot` 不改动任何外部对象 | host 端点要知道根挂载/卸载，得新增监听入口 |
| 对外入口 | `AgentServer(agent, cfg)` 与 `ControlPlane::create(agent, cfg)` 都绑单个 agent；server 模式只给主根建（`main.cpp:1312`、`:1317`） | 插件挂出的根没有对外连接 |

## 3. 方案

### 3.1 连接放在 AgentHost 级（复议）

v2 曾按 agent 根级设计，依据是：现在没有跨根对外需求；数据都在 `AgentContext`；会话定位是（存储根, sessionId），
host 级要处处带 `agentId`；host 级入口要新做。复议后改选 **AgentHost 级**：

1. **协议这次本来就要破坏性改一次**（v6：hello 去掉会话绑定、新增 focus、多条消息补字段）。地址这次不带
   `agentId`，以后为了多根就得再升 v7、把客户端、测试、文档再改一遍。这次一起做，多出来的只是给本就要改的
   结构加一个字段，避免第二次不兼容变更。
2. **多根已经在进程里了**：`mountRoot` 起步，插件挂根（`maxRoots = 8`），只是没有对外入口。host 级连接一次
   接上，主根与插件根在同一个连接上可见、可用（`WireListAgents`）；agent 根级还得另做根的发现和每根的
   入口分配（多端口或多路径）。
3. **进程级的事实有位置可放**：进程共享的插件管理器（安装/卸载/启用/停用）、共享 `ModelProviderRegistry`、
   `AsyncWorkManager` 的跨 agent 任务表、`AgentRegistry` 的根与子代理、hostBus 主题、进程身份与日志。放在
   host 级连接上最直接；放在 agent 端点则每个根各做一份，还要经 hostBus 互相通知。
4. **一个连接看所有根**：TUI / Web / FFI 一条连接就能看到所有根；嵌入方程序一个 `AgentHost` 下多根时只用
   一套回调与连接。
5. **成本增加有限**：最贵的一步是把 `SessionServerAgentIO` 拆成连接层 + 会话运行时（第 2 步），两种粒度都要
   做。改 host 级多出来的是：地址多带 `agentId`；连接表从每会话端点挪到 host 端点；新增 `WireListAgents`；
   根挂载/卸载要通知端点和客户端。所有根共用 host 的 io 线程（§2.5），host 端点单线程无锁，不引入锁。
6. **数据归属不变**：权限中间件、会话表、会话总线、事件中心仍留在 `AgentContext`；host 端点只是按 `agentId`
   找到每个根的分组对象（`AgentEndpoint`）再转发，不把数据搬上 host。

结论：**连接、连接表、路由都在 `AgentHost` 级（`HostEndpoint`，每 host 一个）**，per-agent 状态放在 host 端点
内部的 `AgentEndpoint` 里。

### 3.2 目标结构

```
client-io (TUI / CLI / 控制面 / FFI / 插件驱动通道)
    │  一条 transport（WS 或进程内 channel），连接周期 = 进程周期
    ▼
HostEndpoint（每个 AgentHost 一个，host io 线程，单线程无锁）
    ├─ connections_：transport → ConnectionState{
    │     role, capabilities, language, broadcastWatch,
    │     watch: map<SessionKey{agentId, sessionId}, FocusState{historyTail}>,
    │     hostTools: map<agentId, set<名字>>
    │  }
    ├─ agents_：agentId → AgentEndpoint（每个根一份，host 内部对象，不持有连接）
    │     ├─ sessions_：sessionId → SessionRuntime（按需创建）
    │     ├─ 订阅：根总线上的 plugin. 事件、PermissionFullAuth、压缩完成
    │     └─ agent 级处理：会话列表 / 改名 / 模型 / 权限 / host tool / 目录 / 组件清单
    ├─ host 级处理：hello、列出根（WireListAgents）、日志、广播订阅、插件管理（预留）、
    │               后台任务清单（预留）、进程信息
    ├─ 路由：host 级直接处理；agent 级按 msg.agentId；会话级按 (msg.agentId, msg.sessionId)
    ├─ 出站：publish(agentId, sessionId, msg) → 只发给 watch 含该会话的连接
    │         publishAgent(agentId, msg)      → 发给所有连接（消息带 agentId）
    │         publishHost(msg)                → 发给所有连接
    └─ 根挂载/卸载：经 AgentHost 的通知入口更新 agents_，广播 WireAgentList，清掉该根的 watch 项
    ▲
    │  SessionIOAdapter.sendToPeer(msg) → HostEndpoint.publish(agentId, sessionId, msg)
SessionRuntime（每会话一个，按需创建，agent io 线程）
    ├─ run() 循环：队列 → agent->runTurnAsync(sessionId, …, io=SessionIOAdapter)
    ├─ messageQueue_ / queueState_ / collectPending_ / pending_ / deltaBuffer_ / 输入记录
    ├─ SessionInputSink（submitTurnInput / turnActive / onAsyncWorksChanged）
    ├─ 历史同步（full / tail / incremental）、contextStats、压缩、视图分页
    └─ SessionIOAdapter（AgentIOBase 派生，host 端点弱引用 + agentId + sessionId）：
         sendToPeer(msg) → publish(agentId, sessionId, msg)；registerOnBus 沿用
```

`AgentHost` 新增：持有 `HostEndpoint`（`host->endpoint()`），root 挂载/卸载时通知端点
（`AgentHost::setRootListener` 或等价入口）。`AgentServer`、`AgentSessionRuntime`、插件通道不再各建会话端点，
只把 transport 交给 `host->endpoint()->serveTransport(transport)`。

### 3.3 寻址：`agentId` + `sessionId`

- 会话地址是二元组 **`(agentId, sessionId)`**；agent 级消息带 `agentId`；host 级消息不带。
- `agentId` 取 `AgentHost::roots()` 里的 `MountedRoot::agentId`（内置根固定 `root`，插件根是插件指定的
  `rootId` / `ext:<owner>:<n>`）。只有根可寻址；子代理（`AgentRegistry` 里的 `AgentNode`，父节点非空）不对外，
  将来要监控时另加 host 级清单。
- 新增 host 级消息：
  - `WireListAgents{reqId}` → `WireAgentList{agents: [WireAgentInfo{agentId, name, primary, owner}], reqId}`。
  - 根挂载/卸载（插件 `mount_root` / `unmount_root` 时常发生）后，host 端点向所有连接广播
    `WireAgentList{reqId=0}`；客户端据此刷新 agent 列表。连接关注中的根被卸载时，watch 项一并清掉。
  - 客户端连上后先发 `WireListAgents`，默认使用 `primary=true` 的根（TUI、FFI 等单根场景仍是它）。
- 请求里的 `agentId` 找不到对应根时，`WireAck{ok=false, reason="agent_not_found", ...}`（`WireAck` 的
  `reason` 注释里补上这个取值）。
- `agentId` 必须由客户端填写，不设“默认 agent”。本轮客户端都是先 `WireListAgents` 再取 `primary` 填进去。

### 3.4 消息归属与字段变化

**host 级（HostEndpoint 处理，不带 `agentId`）**

`WireHello`、`WireHelloAck`、`WireListAgents` / `WireAgentList`（新）、`WireBroadcastWatch`、`WireLog`；
预留（只定义位置，不实现）：`WirePluginList` / `WirePluginInstall` / `WirePluginUninstall` / `WirePluginMount` /
`WirePluginUnmount`、后台任务清单与取消类消息、进程生命周期类消息。

**agent 级（带 `agentId`，`AgentEndpoint` 处理）**

`WireListSessions` / `WireSessionList`、`WireRenameSession` / `WireRenameSessionResult`（另带 `sessionId`）、
模型配置：`WireAddModel` / `WireRemoveModel` / `WireAddModelResult` / `WireRemoveModelResult`、新拆出的
`WireModelList`（`models` + `capabilities`）、`WireGetPermissionState` / `WireSetFullAuth` / `WirePermissionState`、
`WireHostToolRegister` / `WireHostToolUnregister` / `WireHostToolResult`、`WirePluginData` / `WirePluginDataUp`、
`WireGetAppendComponentInfo` / `WireAppendComponentInfo`（组件清单是 agent 级，请求里的 sessionId 去掉）。

**会话级（带 `agentId` + `sessionId`，`SessionRuntime` 处理）**

`WireUserInput` / `WireInputAck`、`WireCancel`、`WireSelectModel`、`WireInterruptRequest` /
`WireInterruptResponse` / `WireInterruptExpired`、`WireDelta`、`WireSyncPayload`、`WireTurnResult`、
`WireContextStats`、`WireGetContext` / `WireContextMessages`、`WireCompactContext`、`WireGetViewMessages` /
`WireViewMessagesPage`、`WireMessageQueueUpdate`、`WireClearMessageQueue`、`WireRemoveQueueItem`、
`WireInterruptAndRunNext`、`WireGetModel`（当前模型）/ `WireModelInfo`、`WireListDir`（默认目录取会话的
workDir）、`WireHostToolCall` / `WireHostToolResult`。

**连接与关注（带 `agentId` + `sessionId`）**

`WireSessionFocus`（新）、`WireSessionUnfocus`（新）。

**字段变化清单**

- 删除 `WireSwitchSession`。
- `WireHello`：删 `sessionId`、`lastSeq`、`afterViewSeq`、`historyTail`（挪到 `WireSessionFocus`）、删没人读的
  `model`、`language` 挪到 `WireSessionFocus`；保留 `token`、`protocolVersion`、`capabilities`。
- `WireHelloAck`：删 `sessionId`、`workDir`（随 focus 的同步给）、`models`（改用 `WireModelList`）；保留 `ok`、
  `error`、`protocolVersion`、`capabilities`、`plugins`、`deviceId`。
- 补 `sessionId`（原来没有的）：`WireDelta`、`WireContextStats`、`WireModelInfo`、`WireContextMessages`、
  `WireAppendComponentInfo`、`WireInterruptResponse`（客户端从 `WireInterruptRequest.sessionId` 已知道是哪个
  会话）。
- 补 `agentId`：上面列出的全部 agent 级、会话级、关注类消息。
- 模型消息拆开（一条连接可关注多个会话，不能把一份清单塞进每条 `WireModelInfo`）：
  - `WireModelList{agentId, models, capabilities, reqId?}`：agent 级清单，客户端开始关注该根的会话时发一次，
    模型增删后广播（`reqId=0`）。
  - `WireModelInfo{agentId, sessionId, currentModel, changed, reqId}`：会话级当前模型。
- `WireConnectionStage::Unbound`（“握手完成但尚未绑定会话”）的含义改成“已握手、未关注任何会话”，或者直接
  去掉这一阶段：握手完成即可收发业务消息，关注与否不影响请求路由。
- 协议版本 `kVersion` 与 `kMinVersion` 升到 6。

### 3.5 连接与会话：关注集合（focus）

按第 2 题：**一条连接可以同时关注多个会话**（跨根也可以，0 到 N 个）。连接不绑定会话，也没有会话切换：
`switchSession`、`stashWhileSwitching` 一整套删除，`acceptSessionScope`（sessionId 不匹配就拒绝）也不再需要。

- 连接状态里每个关注项：
  `FocusState{historyTail}`，键是 `SessionKey{agentId, sessionId}`。尾窗偏好按连接、按会话记。
- 两条新消息（替代 `WireSwitchSession`，也替代现在用 hello 做首次同步的流程）：
  - `WireSessionFocus{agentId, sessionId, lastSeq, afterViewSeq, historyTail, language}`：把该会话加入关注集合
    （已在集合里则按本次声明刷新）。服务端先按需 `getSessionAsync` 加载会话，然后只向这条连接回该会话的
    状态：`WireSyncPayload{agentId, sessionId}`（完整 / 尾窗 / 增量补拉 / delta 重放，规则沿用现在的
    `handleHello`）、`WireModelInfo{agentId, sessionId}`（当前模型）、`WireModelList{agentId}`（还没发过时）、
    `WireContextStats{agentId, sessionId}`、队列快照（对端声明 `kCapQueueSnapshot` 时）、该会话未解决的
    `WireInterruptRequest{agentId, sessionId, …}`、以及原来放在 `WireHelloAck` 里的会话级信息（`workDir`）。
  - `WireSessionUnfocus{agentId, sessionId}`：从关注集合移除，不再收该会话的广播；无应答。
- **关注只决定收哪些会话消息；请求按 `(agentId, sessionId)` 路由，与是否关注无关**，应答（`WireAck` 等）只回
  发起连接。任何时刻都能按 `(agentId, sessionId)` 找到或建出会话运行时。
- 界面上的“切换会话” = 客户端发 `WireSessionUnfocus{旧}` + `WireSessionFocus{新}`。按第 3 题，
  **不再有“一端切换、其它端跟着切”**（上一任务的 `WireSyncPayload.sessionId` 与 TUI 的 `followServerSession`
  一并删除）。
- 多个连接可以关注同一个会话（上一任务的 1:N 转发保留在关注集合上：会话消息发给所有关注它的连接）。
- agent 级广播（插件事件、权限状态、模型清单等）发给所有连接，消息里带 `agentId`，客户端按自己关心的根取用；
  会话级广播只发关注该会话的连接；host 级广播发给所有连接。
- 连接断开时清掉它的全部关注项与每连接状态（沿用 `cleanupClientResources` 的思路）；根被卸载时清掉所有连接
  对它的关注项。
- 会话运行时按需创建：有 focus、有请求、或输入/后台任务需要时创建；没有连接关注也会照常运行。

### 3.6 轮次输出适配

`runTurnAsync` 的 `io` 参数改为每会话的适配器 `SessionIOAdapter : AgentIOBase`：

- `sendToPeer(msg)` → `endpoint->publish(agentId, sessionId, msg)`（`WireDelta` 同时写本会话 `deltaBuffer_`，
  由 `SessionRuntime` 负责）
- `registerOnBus(sessionBus)` 沿用 `AgentIOBase` 的实现：中断与权限的请求服务挂在会话总线上，回调转到
  `SessionRuntime::handleInterrupt`，它经端点向关注该会话的连接发 `WireInterruptRequest`，并在本会话 `pending_`
  里等应答
- `getInput()` 服务端返回 `nullopt`
- `interruptTimeout()` 提为 `AgentIOBase` 的虚函数（默认 0），适配器覆写；`agent_runner.cpp:89` 与
  `agent_host.cpp:1459` 的 `dynamic_cast<SessionServerAgentIO*>` 改成调这个方法
- 效果：`Session::io` 不再指向一个既管连接又管会话的对象，`SessionRuntime` 也不依赖 transport

### 3.7 各运行形态

| 形态 | 改造后 |
|---|---|
| server（WS） | `AgentServer` 持有 `AgentHost`（不再是 agent）；`serveTransport` 鉴权、挂日志 sink 后把 transport 交给 `host->endpoint()->serveTransport(transport)`；删 `controllers_` / `getOrCreateController` / `controllerFor`。`main.cpp` 的启动顺序调整：先建 host（`AgentHost::create` + `loadPluginsAsync`）再建 `AgentServer(host, cfg)`，`agent->init()`、`attachRoot` 后 `server->start` |
| 本地 TUI / stdio | `AgentSessionRuntime` 改为 host 运行壳：建 host（或复用传入的）、`init`、`attachRoot`、控制面接入，然后建一条进程内 channel 接到 host 端点（`cfg.sessionId` 作为启动后自动 focus 的会话）；不再 per-session 建 `serverIO_`；切会话 = unfocus + focus |
| TUI（本地与远端） | 握手后 `WireListAgents` 取主根；会话列表/改名/模型等请求带 `agentId`；`switchToSession` 改为发 `WireSessionUnfocus` + `WireSessionFocus`，不重连、不重设 `transport`；删 `followServerSession` 与“重连时换 sessionId”的逻辑 |
| 控制面 | 去掉按 sid 的 `ControlClientAgentIO` + channel 对、`createController` / `ownControllers_` / `setControllerResolver` / `controlIoFor`；改成一条到 host 端点的控制连接（进程内 channel），命令带 `agentId`（单根时是 `root`）+ `sessionId`；`ui.switch` 改为 focus 操作或删除。`ControlPlane` 对象仍由主根创建（`ControlPlane::create(agent, cfg)` 不变），命令层对多个根的寻址留作后续 |
| FFI（第 5 题：统一走端点连接） | `FfiClientAgentIO` 经一条进程内 channel 接 host 端点（agent 固定 `root`）；`opSessionSwitch` 只改本地默认会话绑定（`setSessionBinding`），请求按 `ctx.sessionId` 路由；可以同时关注多个会话；收尾等的 `serverIO()->running()` 改为运行壳/端点的运行状态 |
| 插件驱动通道（第 5 题：统一走端点连接） | 每个 channel 一条连接接已存在的 host 端点（`AgentSessionRuntime` 不再新建会话端点），`agentId` 用插件的 `rootId`，关注 `channel.sessionId` |
| JSONL / 基准测试 | 直接 `new SessionServerAgentIO` 的地方改走新的端点/会话运行时入口 |

**配置项归位**：原来按控制器传的参数，改为 host 端点配置（默认值）+ 每连接 / 每关注项参数。

- `deltaBufferCap`、`initialSyncTailCount`、`interruptTimeout`、`stopWhenAllClientsDisconnected`、`gracePeriod`、
  `collectWindow` → host 端点配置；`attachClient` / `serveTransport` 可带每连接覆盖（插件通道的
  `interruptTimeout`、`deltaBufferCap=0`）。
- `historyTail`、`lastSeq`、`afterViewSeq`、`language` → 每关注项（`WireSessionFocus`）。

### 3.8 改动清单与实施顺序

| 文件 | 改动 |
|---|---|
| `agent/lib/include/agentxx/agent/io/agent_io_transport.h`、`wire_protocol.{h,cpp}`、`conversation_types.h` | 消息结构（新消息、`agentId` / `sessionId` 字段、删 `WireSwitchSession`）、版本 6、JSON 编解码、`WireAck.reason` 取值 |
| `session_server_agent_io.{h,cpp}`（4135 行） | 拆成 `HostEndpoint`（连接表、路由、host 级 handler）、`AgentEndpoint`（每根：agent 级 handler、订阅、`sessions_`）、`SessionRuntime`（会话运行时）、`SessionIOAdapter`；删 `switchSession` / `stashWhileSwitching` / `acceptSessionScope` / `clientHistoryTail_` / `clients_` 等连接层成员 |
| `agent_server.{h,cpp}` | 持有 `AgentHost`；`serveTransport` 交给 host 端点；删 `controllers_` / `getOrCreateController` / `controllerFor` |
| `agent_host.{h,cpp}` | 持有 `HostEndpoint`（对外 `endpoint()`）；根挂载/卸载通知（监听入口）；`mountRoot` 校验根与 host 同 ioCtx |
| `session_runtime.{h,cpp}`（AgentSessionRuntime） | 改为 host 运行壳（host + 端点 + 一条连接）；`Config` 去掉会话专属项、保留启动 focus 的 `sessionId` |
| `agent/lib/src/control/*`（`control_plane.cpp`、`commands_*.cpp`） | 一条控制连接；删 `controlIoFor` / `createController` / `ownControllers_` / `setControllerResolver`；命令带 `agentId`；`ui.switch` 调整 |
| `agent/client/src/io/tui/agent_tui.{h,cpp}`、`mode_runners.cpp`、`main.cpp` | agent 列表与 focus；删 `followServerSession`；server 启动顺序 |
| `agent/lib/src/ffi/ffi_runtime.{h,cpp}`、`ffi_ops.cpp` | 连接接 host 端点；`session.switch` 只改本地绑定；`serverIO()` 相关收尾逻辑 |
| `agent/lib/src/plugin/plugin_channel_agent_io.*`、`plugin_manager_runtime.cpp` | 通道接到已存在的 host 端点；`runtimeOpenChannel` 的 `AgentSessionRuntime` 用法 |
| `agent/lib/src/agent/agent_runner.cpp`、`agent_host.cpp`、`base_agent.h`、`session_input_sink.h`、`async_work.cpp` | `interruptTimeout()` 走接口；类名与注释里的 `SessionServerAgentIO` |
| `agent/client/src/io/jsonl/jsonl_mode.cpp`、`agent/benchmark/bench_resource*.cpp` | 直接 `new SessionServerAgentIO` 改走新入口 |
| 测试（`test_agent`、`test_cancel`、`test_event_delivery`、`test_input_delivery`、`test_jsonl_mode`、`test_prompt_stability`、`test_remote_agent`、`test_session_admin`、`test_session_persistence`、`test_session_sync`、`test_shutdown_stages`、`test_session_runtime`、`test_tui_settings`、`test_wire_schema`、`test_wire_roundtrip`、`ffi_c_api`、`control_*`） | 直接用 `SessionServerAgentIO` 的夹具改走新入口；断言的协议字段补 `agentId`；新增多根与多会话用例（§5） |
| 文档与生成物 | `docs/zh-cn/design/index.md`（远程通信一节）、`control-plane.md`、`plugins.md`、`ffi.md` 与英文对应章节；`AGENTXX_UPDATE_WIRE_SCHEMA=1` 重新生成 `agent/schema/wire-schema.json`、`docs/zh-cn/design/wire-protocol-fields.md` |

实施顺序（每步单独提交、可单独回退）：

1. **协议定稿**：新增 / 修改的消息结构与版本号；重新生成 schema 与字段文档；改 `test_wire_schema` 示例。
2. **拆会话运行时**：从 `SessionServerAgentIO` 拆出 `SessionRuntime` 与 `SessionIOAdapter`；这一步只改内部结构，
   行为不变，用现有测试确认。
3. **host 端点**：`HostEndpoint` + `AgentEndpoint`（连接表、关注集合、路由、host 级 handler、根挂载/卸载通知）；
   `AgentHost` 持有端点；`AgentServer::serveTransport` 改接端点；删 `controllers_` / `getOrCreateController` /
   `acceptSessionScope` / `stashWhileSwitching` / `switchSession`。
4. **客户端与运行形态**：TUI、`AgentSessionRuntime`、`ControlPlane`、FFI、插件通道、jsonl 改走 host 端点。
5. **清理与验证**：删旧类与旧消息的剩余引用；重写受影响的测试与文档；跑全量测试与生成物校验。

### 3.9 收益与代价

- **换会话不换连接**：连接上的状态（广播订阅、host tool 注册、历史尾窗、关注项）一次建立一直有效。
  `controllers_` 的 key 过期、同一会话两个控制器、接收循环归属、每连接状态的搬移、切换暂存这一整类问题
  从结构上不再存在。
- **一个连接看所有根、多个会话**：TUI / Web / FFI 一条连接；1:N 转发（多个连接看同一会话）保留在关注
  集合上。
- **进程级的事有位置**：插件管理（预留）、模型清单、后台任务、agent 清单、进程身份、日志；以后加不用再改
  连接层与协议版本。
- **代价**：一次大拆分（4135 行 → 4 个类）、协议 v6 不兼容、十几处测试夹具要改；根挂载/卸载要新增通知入口。

## 4. 边界与兼容

- **不做向后兼容**：协议版本升到 6 并把 `kMinVersion` 设为 6，旧客户端/旧服务端在握手时被明确拒绝
  （`WireProtocol::checkVersion`）。不保留 hello 带 sessionId 的旧路径，避免同时维护两条。
- **持久化的数据不受影响**：会话输入记录（`SessionStore::addSessionInput`、`listSessionInputs` 等）本来就按
  `sessionId` 存；改的是 `SessionRuntime` 用自己持有的 `sessionId`，不涉及表结构。会话历史、展示历史同样不变。
- **FFI**：`FfiClientAgentIO` 改走 host 端点连接；`session.switch` 只改本地默认绑定，不再向服务端发
  `WireSwitchSession`。对外导出的 33 个符号不变。`agent/ffi/dart/ffigen.yaml`、示例与
  `docs/zh-cn/design/ffi.md` 里描述“按会话连接 / 切会话”的地方同步改。
- **控制面 HTTP 接口**：命令仍只有 `sessionId` 参数；本轮只服务主根（命令里的 `agentId` 先固定 `root`）。
  多根命令寻址与 `ControlPlane` 对象上移 host 不在本轮。
- **插件通道**：`PluginChannelAgentIO` 改走 host 端点连接；插件侧通道事件的结构不变，只是内部改成标准 wire 协议。
- **本轮实现 / 本轮预留 / 本轮不做**：
  - 实现：host 端点与 agent 分组、`agentId` 寻址、关注集合（可跨根）、`WireListAgents` 与根变化广播、
    各运行形态接入。
  - 预留（只定消息与位置，不实现）：插件安装/卸载/挂载、后台任务清单与取消、进程生命周期。
  - 不做：子代理监控清单；`ControlPlane` 上移 host 与多根命令寻址；`agent/third_party` 内不改。

## 5. 验证

- 构建：`agent/script/windows_debug_build.bat --quick`（开发中）、提交前完整构建；插件不涉及可跳过插件构建。
- 测试（先 `--log-level warn`）：`remote_agent`、`session_admin`、`tui_settings`、`session_runtime`、
  `session_sync`、控制面的 `control_identity` / `control_info` / `control_uri` / `control_mcp`、
  `wire_schema`、`wire_roundtrip`、`ffi_c_api`、`jsonl_mode`、`agent_host`、`boundaries`、`config_keys`，最后全量
  `agentxx_test`。
- 需要新写的用例：一条连接同时关注两个会话（同根、跨根各一组）；取消关注后不再收到该会话消息；对没关注的
  会话发请求照常路由；两个连接看不同会话互不干扰；两个连接看同一会话都收到广播；连接断开后会话运行不受
  影响；focus 后请求正常路由（不再需要暂存）；`WireHello` 不带 sessionId 的握手与拒绝旧版本；未知 `agentId`
  回 `agent_not_found`；`WireListAgents` 列出主根与插件根；根挂载/卸载广播 `WireAgentList` 并清掉 watch；
  FFI 一条连接关注多个会话。
- 生成物：`AGENTXX_UPDATE_WIRE_SCHEMA=1` 重新生成 `wire-schema.json` 与 `wire-protocol-fields.md`，确认
  `wire_schema` 通过。

## 6. 风险

1. **改动范围大**：`SessionServerAgentIO` 4135 行要按 2.2 拆开，握手、同步、中断、队列、模型、改名、权限、
   插件事件、host tool 都要重新归类；按 §3.8 分 5 步提交，每步可单独回退（第 5 步删旧代码后回滚成本最高）。
2. **根挂载/卸载**：插件可以在运行中挂载/卸载根（`mount_root` / `unmount_root`）。`AgentHost` 目前没有通知
   入口，要新增；端点要处理根消失时的会话停止、watch 清理与客户端广播，不能留下指向已销毁 agent 的引用。
3. **线程约定**：host 端点与各根共用 host io 线程才有“单线程无锁”的前提（§2.5）。`mountRoot` 不校验外部
   自建根的 ioCtx，要加校验（或拒绝），否则跨线程访问端点状态会出问题。
4. **多会话关注下客户端要分辨消息**：同一连接会混着收到多个根、多个会话的 `WireDelta` / `WireContextStats`
   等，所有会话级下行必须带 `agentId` + `sessionId`，客户端按它分流；TUI 只保持一个焦点会话，但客户端通用层
   （`AgentIOBase` 与 `EmbeddedClientAgentIO`）要处理“多个会话的消息同时到达”。
5. **配置项归位**：原来按控制器传的 `deltaBufferCap`、`initialSyncTailCount`、`interruptTimeout` 等要改成
   host 端点配置 + 每连接/每关注项参数；FFI、插件通道、基准测试里对这些值的预期要逐个核对。
6. **Host 能力经弱引用**：插件管理器在 Host 上，端点通过 `agentContext->host.lock()` 拿；要覆盖 Host 为空
   （纯 agent 单测）时的降级行为。
7. **测试与文档面积大**：十几处测试夹具直接构造 `SessionServerAgentIO`；`remote_agent`、`session_admin`、
   `tui_settings`、`session_runtime`、`control_*`、`ffi_c_api`、`jsonl_mode` 都要改；设计文档要同步中英文两份。

## 7. 决定

已确定（2026-12-17 答复）：

1. 连接粒度：**AgentHost 级**（v3 复议后决定，理由见 §3.1）。连接、连接表、路由归 `HostEndpoint`；
   per-agent 状态放在 host 端点内部的 `AgentEndpoint`；会话地址是 `(agentId, sessionId)`。
2. 一条连接**可以同时关注多个会话**（跨根也可以）；请求按地址路由，与是否关注无关。
3. **放弃**“一端切会话、其它端跟着切”：各连接各自决定关注哪些会话。
4. 插件管理**只预留不实现**（消息与位置定义在 §3.4）。
5. FFI 与插件通道**都统一走端点连接**（host 端点）。
