# 计划：AgentHost 级连接与 agent-io 协议重构

> 状态：方案分析 v4（2026-12-17 三次修订）。决定一步到位：连接与端点按 AgentHost 级（§3）、agent-io
> 控制协议按 §4 整体重设计（v6，不兼容旧端）、控制面上移 host 并支持多根寻址（§5）。行号以 2026-12-17 的
> 工作区为准。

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
- 线协议自己也是逐步追加出来的：作用域不分（没有 `agentId`）、应答形状不统一、一条消息兼多种角色、为兼容
  旧端留了很多“没给就不回 / 未提供就按默认值”的分支（详见 §4.1）。

agentxx 最近有破坏性重构窗口，不需要兼容旧客户端与旧服务端。本任务一次做完三件事：

1. 连接上移：连接属于 `AgentHost`（进程），会话只是连接关注的对象（§3）。
2. 线协议重设计：agent-io 控制协议 v6，作用域、地址、请求/应答/推送统一（§4）。
3. 控制面上移：`ControlPlane` 归 host，一条控制连接，命令按 `(agentId, sessionId)` 寻址（§5）。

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
| 控制面 | `ControlPlane`（`control_plane.cpp:413`） | 按 sid 缓存的 `sessions_`（`ControlClientAgentIO` + channel 对）；`controlIoFor` 先问 `resolver_`（`:421`）没有就 `createController`（`:424`）；`cmdUiSwitchSession`（`commands_session.cpp:572`）发 `WireSwitchSession`；详见 2.6 |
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

### 2.4 现有线协议盘点

`WireMessage` variant 共 50 个消息类型，全部字段见 `agent_io_transport.h`。按现在的用途归类：

- 握手与连接：`WireHello`、`WireHelloAck`、`WireLog`、`WireError`
- 会话同步与轮次输出：`WireDelta`、`WireSyncPayload`、`WireTurnResult`、`WireContextStats`、`WireMessageQueueUpdate`
- 输入与队列：`WireUserInput`、`WireInputAck`、`WireCancel`、`WireInterruptAndRunNext`、`WireClearMessageQueue`、`WireRemoveQueueItem`
- 中断与权限：`WireInterruptRequest`、`WireInterruptResponse`、`WireInterruptExpired`、`WireGetPermissionState`、`WireSetFullAuth`、`WirePermissionState`
- 会话管理：`WireListSessions`、`WireSessionList`、`WireSwitchSession`、`WireRenameSession`、`WireRenameSessionResult`、`WireGetViewMessages`、`WireViewMessagesPage`、`WireGetContext`、`WireContextMessages`、`WireCompactContext`、`WireListDir`、`WireListDirResult`
- 模型：`WireGetModel`、`WireModelInfo`、`WireAddModel`、`WireAddModelResult`、`WireRemoveModel`、`WireRemoveModelResult`
- 其他：`WireGetAppendComponentInfo`、`WireAppendComponentInfo`、`WireBroadcastWatch`、`WirePluginData`、`WirePluginDataUp`、`WireHostToolRegister`、`WireHostToolUnregister`、`WireHostToolCall`、`WireHostToolResult`、`WireAck`

对外的 JSON 约定：`{"type": "<msgType>", "id"?, "sessionId", ...payload}`，类型名常量在
`wire_protocol.h` 的 `MsgType`（`wire_protocol.h:18` 起），编解码在 `wire_protocol.cpp`。
`WireProtocol::kVersion = 5`、`kMinVersion = 5`（`agent_io_transport.h:117-125`）。全协议没有 `agentId`。

已有的请求/应答约定（`wire_protocol.h` 的 `reqId` 小节）：

- 请求带 `reqId`；`reqId == 0` 时不回（旧客户端不认识新消息类型）
- “命令类”请求回通用 `WireAck{reqId, ok, reason, error, data(Json)}`
- 部分请求回专用结果：`WireInputAck`、`WireSessionList`、`WireViewMessagesPage`、`WireContextMessages`、`WireListDirResult`、`WireAddModelResult`、`WireRemoveModelResult`、`WireRenameSessionResult`、`WireAppendComponentInfo`、`WireHostToolResult`、`WireModelInfo`、`WirePermissionState`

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

### 2.6 控制面现状

- 创建：`ControlPlane::create(agent, Config)`（`control_plane.cpp:127` 起）绑定一个 `BaseAgent`；存到
  `AgentContext::controlPlane`（`context.h:1139`）。`main.cpp` 的 server / tui / stdio 三种形态各调一次
  `setupControlPlane(agent, …)`（`main.cpp:223` 为函数本体，server 在 `:1317`）。FFI 也自建一份
  （`ffi_runtime.cpp:386-387`）。
- 会话接入：`controlIoFor(sessionId)`（`control_plane.cpp:413`）先问 `resolver_`
  （server 形态注入 `AgentServer::controllerFor`，`main.cpp:1350`），没有就 `createController(sessionId)`
  （`:382`，存入 `ownControllers_`）；然后为一对 channel 建 `ControlClientAgentIO`
  （`control_client_io.h`）与 `ControlSession{io, clientTransport, serverTransport}` 存进 `sessions_`，
  给会话控制器 `attachControlClient(serverTransport)` 并发 `WireHello{sessionId, historyTail=0,
  capabilities={queue.snapshot}}`。所以控制面是“每个会话一条控制连接”。
- 命令：`CommandCall.sessionId`（`command.h` 的 `CommandCall`）标识目标会话，空 = `defaultSessionId_`
  （`control_plane.cpp` `effectiveSessionId`）；`resolveSession(call, createIfEmpty)` 返回
  `SessionTarget{sessionId, io}`；命令经 `target->io->request(WireMessage, reqId, timeoutMs)` 发请求、等
  一条带同 `reqId` 的应答（`ControlClientAgentIO::request`）。
- 事件流：`ControlClientAgentIO` 的 `setEventHandler` 把 `WireDelta` / `WireContextStats` / `WireTurnResult` /
  `WireInterruptRequest` / `WireInterruptExpired` 转成 `/cli/stream` 的 SSE 事件。
- 命令出口：HTTP `/cli`、MCP、FFI、插件、深链接共用一份命令表（`CommandFace`）；插件经
  `agentxx_plugin_agent_*` 的 control 接口在 `mount.agentContext()->controlPlane` 上注册命令
  （`plugin_manager_vtable.cpp:3240`）。
- host 级的能力控制面现在拿不到：`host->roots()`、`host->asyncWorksJson(...)`、`host->registry()` 都经
  `AgentContext::host`（弱引用）或没有入口；`ui.switch`（`commands_session.cpp:572`）只是把
  `WireSwitchSession` 包了一层。

## 3. 连接与端点结构

### 3.1 复议：连接放在 AgentHost 级

v2 曾按 agent 根级设计，依据是：现在没有跨根对外需求；数据都在 `AgentContext`；会话定位是（存储根, sessionId），
host 级要处处带 `agentId`；host 级入口要新做。复议后改选 **AgentHost 级**：

1. **协议这次本来就要破坏性改一次**（v6）。地址这次不带 `agentId`，以后为了多根就得再升 v7、把客户端、测试、
   文档再改一遍。这次一步到位，避免第二次不兼容变更。
2. **多根已经在进程里了**：`mountRoot` 起步，插件挂根（`maxRoots = 8`），只是没有对外入口。host 级连接一次
   接上，主根与插件根在同一个连接上可见、可用；agent 根级还得另做根的发现和每根的入口分配。
3. **进程级的事实有位置可放**：进程共享的插件管理器、共享 `ModelProviderRegistry`、`AsyncWorkManager` 的
   任务表、`AgentRegistry` 的根与子代理、hostBus 主题、进程身份与日志。放在 host 级连接上最直接。
4. **一个连接看所有根**：TUI / Web / FFI 一条连接；嵌入方程序一个 `AgentHost` 下多根时只用一套连接与回调。
5. **成本增加有限**：最贵的一步是把 `SessionServerAgentIO` 拆成连接层 + 会话运行时（两种粒度都要做）。
   所有根共用 host 的 io 线程（§2.5），host 端点单线程无锁。
6. **数据归属不变**：权限中间件、会话表、会话总线、事件中心仍留在 `AgentContext`；host 端点只是按 `agentId`
   找到每个根的分组对象（`AgentEndpoint`）再转发。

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
    │     └─ agent 级处理：会话列表 / 改名 / 模型 / 权限 / host tool / 组件清单
    ├─ host 级处理：hello、agent_list、日志、广播订阅、插件管理（预留）、任务清单（预留）、进程信息
    ├─ 路由：host 级直接处理；agent 级按 msg.agentId；会话级按 (msg.agentId, msg.sessionId)
    ├─ 出站：publish(agentId, sessionId, msg) → 只发给 watch 含该会话的连接
    │         publishAgent(agentId, msg)      → 发给所有连接（消息带 agentId）
    │         publishHost(msg)                → 发给所有连接
    └─ 根挂载/卸载：经 AgentHost 的通知入口更新 agents_，广播 agent_list，清掉该根的 watch 项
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

`AgentHost` 新增：持有 `HostEndpoint`（`host->endpoint()`），根挂载/卸载时通知端点（`setRootListener` 或等价
入口）。`AgentServer`、`AgentSessionRuntime`、插件通道不再各建会话端点，只把 transport 交给
`host->endpoint()->serveTransport(transport)`。

`SessionRuntime` 与 `SessionIOAdapter` 的具体拆分见 2.2 的两类状态；每会话运行时内容保持现有的队列、轮次、
同步、中断、输入记录、压缩、视图分页等逻辑。

### 3.3 寻址：`agentId` + `sessionId`

- 会话地址是二元组 **`(agentId, sessionId)`**；agent 级消息带 `agentId`；host 级消息不带。
- `agentId` 取 `AgentHost::roots()` 里的 `MountedRoot::agentId`（内置根固定 `root`，插件根是插件指定的
  `rootId` / `ext:<owner>:<n>`）。只有根可寻址；子代理（`AgentRegistry` 的 `AgentNode`，父节点非空）不对外。
- `agentId` 必须由客户端填写，不设“默认 agent”；客户端握手时从 `hello_ack.agents` 得到根清单，取
  `primary=true` 的作为默认根。
- 根挂载/卸载/改名后 host 端点向所有连接广播 `agent_list`；关注中的根被卸载时 watch 项一并清掉。
- 请求里 `agentId` 找不到根：`reply{ok=false, reason="agent_not_found"}`（见 §4.5）。

### 3.4 连接与会话：关注集合（focus）

按第 2 题：**一条连接可以同时关注多个会话**（跨根也可以，0 到 N 个）。连接不绑定会话，也没有会话切换：
`switchSession`、`stashWhileSwitching` 一整套删除，`acceptSessionScope`（sessionId 不匹配就拒绝）也不再需要。

- 连接状态里每个关注项：`FocusState{historyTail}`，键是 `SessionKey{agentId, sessionId}`。
- `session_focus{agentId, sessionId, lastSeq, afterViewSeq, historyTail, language}`：把该会话加入关注集合
  （已在集合里则刷新）。服务端按需 `getSessionAsync` 加载会话，先回 `reply`（`data: {workDir, title}`），随后
  只向这条连接推送该会话的状态：`sync`（完整 / 尾窗 / 增量补拉 / delta 重放，规则沿用现在的 `handleHello`）、
  `model_info`、`context_stats`、`async_works`、`queue_update`（能力允许时）、未解决的 `interrupt_request`；
  这是该根第一个被关注的会话时再补 `model_list` 与 `permission_state`。
- `session_unfocus{agentId, sessionId}`：从关注集合移除，不再收该会话的推送，也无应答之外的动作
  （`reply` 空 `data`）。
- **关注只决定收哪些会话消息；请求按 `(agentId, sessionId)` 路由，与是否关注无关**，应答只回发起连接。任何
  时刻都能按地址找到或建出会话运行时。
- 界面上的“切换会话” = 客户端发 `session_unfocus{旧}` + `session_focus{新}`。按第 3 题，**不再有“一端切换、
  其它端跟着切”**（上一任务的 `WireSyncPayload.sessionId` 与 TUI 的 `followServerSession` 一并删除）。
- 多个连接可关注同一个会话（1:N 转发保留在关注集合上：会话消息发给所有关注它的连接）。
- 推送范围：会话级推送只发关注该会话的连接；agent 级推送发给所有连接（带 `agentId`）；host 级推送发给所有
  连接。
- 连接断开时清掉它的全部关注项与每连接状态（沿用 `cleanupClientResources` 的思路）；根被卸载时清掉所有连接
  对它的关注项。
- 会话运行时按需创建：有 focus、有请求、或输入/后台任务需要时创建；没有连接关注也会照常运行。

### 3.5 轮次输出适配

`runTurnAsync` 的 `io` 参数改为每会话的适配器 `SessionIOAdapter : AgentIOBase`：

- `sendToPeer(msg)` → `endpoint->publish(agentId, sessionId, msg)`（`WireDelta` 同时写本会话 `deltaBuffer_`，
  由 `SessionRuntime` 负责）
- `registerOnBus(sessionBus)` 沿用 `AgentIOBase` 的实现：中断与权限的请求服务挂在会话总线上，回调转到
  `SessionRuntime::handleInterrupt`，它经端点向关注该会话的连接发 `interrupt_request`，并在本会话 `pending_`
  里等应答
- `getInput()` 服务端返回 `nullopt`
- `interruptTimeout()` 提为 `AgentIOBase` 的虚函数（默认 0），适配器覆写；`agent_runner.cpp:89` 与
  `agent_host.cpp:1459` 的 `dynamic_cast<SessionServerAgentIO*>` 改成调这个方法
- 效果：`Session::io` 不再指向一个既管连接又管会话的对象，`SessionRuntime` 也不依赖 transport

### 3.6 各运行形态

| 形态 | 改造后 |
|---|---|
| server（WS） | `AgentServer` 持有 `AgentHost`（不再是 agent）；`serveTransport` 鉴权、挂日志 sink 后把 transport 交给 `host->endpoint()->serveTransport(transport)`；删 `controllers_` / `getOrCreateController` / `controllerFor`。`main.cpp` 的启动顺序调整：先建 host（`AgentHost::create` + `loadPluginsAsync`）再建控制面与 `AgentServer(host, cfg)`，`agent->init()`、`attachRoot` 后 `server->start` |
| 本地 TUI / stdio | `AgentSessionRuntime` 改为 host 运行壳：建 host（或复用传入的）、`init`、`attachRoot`、控制面接入，然后建一条进程内 channel 接到 host 端点（`cfg.sessionId` 作为启动后自动 focus 的会话）；不再 per-session 建 `serverIO_`；切会话 = unfocus + focus |
| TUI（本地与远端） | 握手后用 `hello_ack.agents` 取主根；会话列表/改名/模型等请求带 `agentId`；`switchToSession` 改为发 `session_unfocus` + `session_focus`，不重连、不重设 `transport`；删 `followServerSession` 与“重连时换 sessionId”的逻辑 |
| 控制面 | 上移 host，一条到 host 端点的控制连接；命令带 `agentId` + `sessionId`；详见 §5 |
| FFI（第 5 题：统一走端点连接） | `FfiClientAgentIO` 经一条进程内 channel 接 host 端点（agent 固定 `root`）；`opSessionSwitch` 只改本地默认会话绑定（`setSessionBinding`），请求按 `ctx.sessionId` 路由；可以同时关注多个会话；收尾等的 `serverIO()->running()` 改为运行壳/端点的运行状态 |
| 插件驱动通道（第 5 题：统一走端点连接） | 每个 channel 一条连接接已存在的 host 端点（`AgentSessionRuntime` 不再新建会话端点），`agentId` 用插件的 `rootId`，关注 `channel.sessionId` |
| JSONL / 基准测试 | 直接 `new SessionServerAgentIO` 的地方改走新的端点/会话运行时入口 |

**配置项归位**：原来按控制器传的参数，改为 host 端点配置（默认值）+ 每连接 / 每关注项参数。

- `deltaBufferCap`、`initialSyncTailCount`、`interruptTimeout`、`stopWhenAllClientsDisconnected`、`gracePeriod`、
  `collectWindow` → host 端点配置；`attachClient` / `serveTransport` 可带每连接覆盖（插件通道的
  `interruptTimeout`、`deltaBufferCap=0`）。
- `historyTail`、`lastSeq`、`afterViewSeq`、`language` → 每关注项（`session_focus`）。

### 3.7 收益与代价

- **换会话不换连接**：连接上的状态（广播订阅、host tool 注册、历史尾窗、关注项）一次建立一直有效；
  `controllers_` 的 key 过期、同一会话两个控制器、接收循环归属、每连接状态的搬移、切换暂存这一整类问题
  从结构上不再存在。
- **一个连接看所有根、多个会话**：TUI / Web / FFI 一条连接；1:N 转发保留。
- **进程级的事有位置**：插件管理（预留）、模型清单、后台任务、agent 清单、进程身份、日志。
- **代价**：一次大拆分（4135 行 → 4 个类）、协议 v6 不兼容、十几处测试夹具要改；根挂载/卸载要新增通知入口。

## 4. agent-io 控制协议 v6（整体重设计）

### 4.1 旧协议的问题

1. **地址不分作用域**：只有 `sessionId`，没有 `agentId`。进程级、agent 级、会话级操作全都挂在会话控制器上，
   多根时无法表达。
2. **连接绑定会话**：`hello.sessionId` 让连接一开始就绑死一个会话；换会话靠 `WireSwitchSession` 原地改绑定，
   于是要 `stashWhileSwitching` 暂存、`acceptSessionScope` 校验，控制器 key 与绑定会不一致（本任务起因）。
3. **应答不统一**：请求有的回通用 `WireAck`，有的回专用结果消息（`WireInputAck`、`WireAddModelResult`、
   `WireRenameSessionResult`、`WireListDirResult`、`WireHostToolResult` …），有的回大结构
   （`WireSessionList`、`WireViewMessagesPage`、`WireContextMessages`），还有大量“`reqId == 0` 就不回”的
   兼容分支。客户端要按请求类型分别写等待与解析逻辑。
4. **一条消息兼多种角色**：`WireModelInfo` 同时是查询应答、快照与变更广播（靠 `changed` 区分）；
   `WireContextStats` 顺带 `sessionTitle` 与 `asyncWorks`；`WireSyncPayload` 顺带 `messageQueue` / `queueState`；
   `WireHello` 顺带 `lastSeq` / `afterViewSeq` / `historyTail` / `language` 的同步请求；`WireHelloAck` 顺带
   `workDir` / `models`。结构互相牵连。
5. **为旧端保留的兼容分支**：`reqId==0 不回`、大量“旧服务端未提供 → 默认 0/空”的字段说明、能力表里有
   `input.ack` 之类只为旧端存在的开关。现在不需要兼容旧端，可以删。
6. **插件数据混用**：`WirePluginData` 既是根总线的插件事件，又是 `broadcast_watch` 订阅到的进程级广播值
   （`handleBroadcastWatch` / `sendBroadcastValue`，`session_server_agent_io.cpp:440` 起）。
7. **错误表达分散**：`WireErrorCode`（5 个码）+ `WireAck.reason`（若干字符串）+ 各 Result 的 `error` 文本。

### 4.2 设计原则

1. **一条连接属于 host**；地址字段显式：`agentId`、`sessionId`，由作用域决定哪些字段在。
2. **连接只持有“关注集合”**（可多会话、可跨根），不绑定会话。会话推送只给关注者；agent 级与 host 级推送发给
   所有连接并带 `agentId`。
3. **请求 / 应答 / 推送 三类，边界固定**：
   - 请求必带 `reqId`（非 0），**必回一条 `reply`**；不设“不回”。
   - 应答只有一种：`WireReply{reqId, ok, reason, error, data}`。带数据的应答把数据放 `data`。
   - 推送不带 `reqId`，只表达状态。
   - 服务端发起的请求（`host_tool_call`）用同一个 `WireReply` 机制；`reqId` 在请求方自己的序号空间内唯一，
     两个方向的序号互不相干。
4. **一条消息只做一件事**：状态用推送；同一来源的不同状态拆成各自的消息（`model_list` / `model_info` /
   `permission_state` / `session_title` / `async_works` / `broadcast_value`）。
5. **不为旧端留分支**：字段直接改到位；能力表只表达“是否支持某功能”，不用于字段降级。
6. **版本**：`protocolVersion` 6，`kMinVersion = 6`，旧端握手被明确拒绝。

### 4.3 消息外框

- JSON 帧（WS）：

```json
{"type":"list_sessions","reqId":7,"agentId":"root","beforeMs":0,"limit":50}
{"type":"reply","reqId":7,"ok":true,"data":{"sessions":[],"totalCount":0,"hasMore":false,"totalBytes":0}}
{"type":"reply","reqId":8,"ok":false,"reason":"agent_not_found","error":"agent 'x' is not mounted"}
{"type":"context_stats","agentId":"root","sessionId":"sess-1","contextTokens":1234,"maxContextTokens":128000}
```

- 进程内 channel 传同一结构的 C++ 对象（`WireMessage` variant），不经过 JSON。
- 字段约定：`type`（string，snake_case，唯一决定负载结构）、`reqId`（uint64，请求必带）、`agentId`、`sessionId`、
  其余为各消息字段。地址字段含义：`agentId` = 根 id（`root` 或插件根）；`sessionId` = 该根下的会话 id。
- 处理顺序：同一连接按发送顺序处理；请求引发的推送排在它的 `reply` 之后（例如 `session_focus` 先回 `reply`，
  再推该会话的状态）。
- 握手完成前只接受 `hello`，其它消息回 `error{code:"not_handshaken"}`；未知 `type` 回
  `error{code:"unknown_type"}`（不带 `reqId`，因为解码不出请求）。

### 4.4 请求、应答、推送

- **请求**（C→S，另有 S→C 的 `host_tool_call`）：带 `reqId`，处理完成后回一条 `reply`；同一个连接可以同时有
  任意多条未完成请求，应答在处理完成后回，按 `reqId` 配对。
- **应答** `WireReply`：

| 字段 | 说明 |
|---|---|
| `reqId` | 原样回显请求的 `reqId` |
| `ok` | 是否成功 |
| `reason` | 仅失败时：机器可读原因（§4.5） |
| `error` | 仅失败时：给人看的说明 |
| `data` | 成功时的数据（按请求约定，见 §4.7；没有数据时不写） |

- **推送**：不带 `reqId`；只由服务端发。会话级推送带 `agentId` + `sessionId`；agent 级推送带 `agentId`；
  host 级推送不带地址。
- 兼容旧端的“无 `reqId` 的请求”“无应答的请求”全部取消：客户端有事要问就带 `reqId` 等 `reply`。

### 4.5 错误模型

- `reply.reason` 固定取值：

| reason | 含义 |
|---|---|
| `invalid_args` | 参数缺失/越界/格式不对 |
| `agent_not_found` | `agentId` 找不到对应的根 |
| `model_not_found` | 模型名不存在 |
| `model_in_use` | 模型正被删除方以外的当前会话/默认使用 |
| `interrupt_not_found` | 中断 id 不存在（已结束/已过期） |
| `item_not_found` | 队列条目不存在 |
| `call_not_found` | host tool 调用 id 不存在 |
| `tool_failed` | 客户端执行 host tool 失败（`error` 为原因） |
| `no_permission_middleware` | 该根没有权限中间件 |
| `unsupported` | 该根不支持此操作（如没有对应中间件） |
| `io_error` | 写盘/读盘失败（模型配置、会话库） |
| `invalid_state` | 当前状态不允许（如握手前） |
| `unknown_type` | 解码不出的消息类型 |
| `internal` | 其他内部错误 |

- `WireError{code, message}` 仅用于**连接级**错误（握手前/未知类型/帧格式错误），不针对某条请求；请求失败
  一律走 `reply`。

### 4.6 消息目录

**连接级（不带地址）**

| type | C++ 结构 | 方向 | 字段与说明 |
|---|---|---|---|
| `hello` | `WireHello` | C→S 请求（回 `hello_ack`） | `protocolVersion`、`token`、`capabilities`。删 `sessionId`、`lastSeq`、`afterViewSeq`、`historyTail`、`model`、`language`（都移到 `session_focus`） |
| `hello_ack` | `WireHelloAck` | S→C | `ok`、`error`、`protocolVersion`、`capabilities`、`deviceId`、`plugins[WirePluginInfo]`、`agents[WireAgentInfo]`。删 `sessionId`、`workDir`、`models` |
| `reply` | `WireReply` | 双向 | 统一应答，见 §4.4 |
| `error` | `WireError` | S→C 推送 | `code`、`message`（连接级错误） |
| `log` | `WireLog` | S→C 推送 | `level`、`message` |
| `broadcast_watch` | `WireBroadcastWatch` | C→S 请求 | `watch[]`、`unwatch[]`；进程级广播订阅（`pluginManager->broadcasts()`）。回 `reply`（空 data）；订阅到的值用 `broadcast_value` 推送 |
| `broadcast_value` | `WireBroadcastValue`（新） | S→C 推送 | `topic`、`data`（广播 id 与当前值）；替换原先借用 `plugin_data` 的做法 |
| `agent_list` | `WireAgentList`（新） | S→C 推送 | `agents[WireAgentInfo{agentId, name, primary, owner}]`；根挂载/卸载/改名后广播 |

**关注（地址 `agentId` + `sessionId`）**

| type | C++ 结构 | 方向 | 字段与说明 |
|---|---|---|---|
| `session_focus` | `WireSessionFocus`（新） | C→S 请求 | `lastSeq`、`afterViewSeq`、`historyTail`、`language`。回 `reply`（`data:{workDir, title}`），随后推该会话状态（§3.4） |
| `session_unfocus` | `WireSessionUnfocus`（新） | C→S 请求 | 无其他字段；回 `reply`（空 data） |

**agent 级（地址 `agentId`）**

| type | C++ 结构 | 方向 | 字段与说明 |
|---|---|---|---|
| `list_sessions` | `WireListSessions` | C→S 请求 | `beforeMs`、`beforeId`、`limit`、`keyword`；`reply.data`：`{sessions[SessionInfo], totalCount, hasMore, totalBytes}` |
| `rename_session` | `WireRenameSession` | C→S 请求 | 另带 `sessionId`、`title`；`reply.data`：`{title}`；成功后向关注该会话的连接推 `session_title` |
| `model_add` | `WireModelAdd`（原 `WireAddModel`） | C→S 请求 | `sessionId?`（给出时注册成功后该会话切到新模型）+ 原模型配置字段；`reply.data`：`{name}` |
| `model_remove` | `WireModelRemove`（原 `WireRemoveModel`） | C→S 请求 | `sessionId?`、`name`；`reply.data`：`{name}` |
| `permission_set` | `WirePermissionSet`（原 `WireSetFullAuth`） | C→S 请求 | `fullAuth`；`reply.data`：`{fullAuth}`；随后向所有连接推 `permission_state` |
| `host_tool_register` | `WireHostToolRegister` | C→S 请求 | `tools[WireHostToolInfo]`；`reply.data`：`{registered[], failed[{name, error}]}` |
| `host_tool_unregister` | `WireHostToolUnregister` | C→S 请求 | `names[]`；`reply.data`：`{removed[]}` |
| `plugin_data_up` | `WirePluginDataUp` | C→S 请求 | `topic`、`data`；发布到该根的总线；`reply.data`：`{}` |
| `get_append_component_info` | `WireGetAppendComponentInfo` | C→S 请求 | 无其他字段；`reply.data`：`{notifications[]}` |
| `model_list` | `WireModelList`（新） | S→C 推送 | `models[]`、`capabilities[ModelCapabilityInfo]`；关注该根第一个会话时发一次，模型增删后广播所有连接 |
| `permission_state` | `WirePermissionState` | S→C 推送 | `fullAuth`；关注某根第一个会话时补一次，变更时广播所有连接 |
| `plugin_data` | `WirePluginData` | S→C 推送 | `topic`、`data`；该根总线上的 `plugin.` 与 `agentxx.agent.host.` 事件 |

**会话级（地址 `agentId` + `sessionId`）**

| type | C++ 结构 | 方向 | 字段与说明 |
|---|---|---|---|
| `user_input` | `WireUserInput` | C→S 请求 | `text`、`model`、`attachments`、`delivery`；`reply.data`：`{status, delivery, itemId, detail?}`（原 `WireInputAck` 的字段） |
| `cancel` | `WireCancel` | C→S 请求 | 回 `reply`（空 data） |
| `select_model` | `WireSelectModel` | C→S 请求 | `model`；`reply.data`：`{model}`；变更后推 `model_info` |
| `interrupt_response` | `WireInterruptResponse` | C→S 请求 | `id`、`result`；回 `reply`（空 data） |
| `interrupt_and_run_next` | `WireInterruptAndRunNext` | C→S 请求 | 回 `reply`（空 data） |
| `clear_message_queue` | `WireClearMessageQueue` | C→S 请求 | 回 `reply`（空 data） |
| `remove_queue_item` | `WireRemoveQueueItem` | C→S 请求 | `itemId`；回 `reply`（空 data） |
| `get_context` | `WireGetContext` | C→S 请求 | `tail`；`reply.data`：`{messages}` |
| `compact_context` | `WireCompactContext` | C→S 请求 | 在压缩完成后回 `reply`（空 data） |
| `get_view_messages` | `WireGetViewMessages` | C→S 请求 | `beforeIndex`、`count`；`reply.data`：`{startIndex, totalCount, messages[ViewMessage]}` |
| `list_dir` | `WireListDir` | C→S 请求 | `path`（空则用会话 workDir）、`allowedExtensions[]`；`reply.data`：`{currentDir, parentDir, entries[WireDirEntry]}` |
| `delta` | `WireDelta` | S→C 推送 | 增量（补 `agentId`、`sessionId`） |
| `sync` | `WireSyncPayload` | S→C 推送 | 展示历史快照/增量（补 `agentId`；`sessionId` 已有） |
| `turn_result` | `WireTurnResult` | S→C 推送 | 补 `agentId` |
| `context_stats` | `WireContextStats` | S→C 推送 | 补 `agentId`、`sessionId`，去掉 `sessionTitle`、`asyncWorks`（拆成下面两条） |
| `model_info` | `WireModelInfo` | S→C 推送 | `{agentId, sessionId, currentModel}`；去掉 `reqId`、`changed`、`models`、`capabilities` |
| `queue_update` | `WireMessageQueueUpdate` | S→C 推送 | 补 `agentId`（`sessionId`、`items`、`state` 已有） |
| `interrupt_request` | `WireInterruptRequest` | S→C 推送 | 补 `agentId` |
| `interrupt_expired` | `WireInterruptExpired` | S→C 推送 | 补 `agentId` |
| `session_title` | `WireSessionTitle`（新） | S→C 推送 | `{agentId, sessionId, title}`；改名或自动标题变化时发 |
| `async_works` | `WireAsyncWorks`（新） | S→C 推送 | `{agentId, sessionId, items[WireAsyncWorkItem]}`；会话任务列表变化时发 |

**服务端发起的请求（S→C）**

| type | C++ 结构 | 字段与说明 |
|---|---|---|
| `host_tool_call` | `WireHostToolCall` | `reqId`（服务端分配）、`agentId`、`sessionId`、`name`、`argsJson`、`timeoutSec`；客户端回 `reply`：成功 `data:{result}`（工具结果，任意 JSON），失败 `ok=false, reason="tool_failed", error=<原因>` |

（原 `WireHostToolResult` 取消。）

**预留（只定义位置，本次不实现）**

- 插件管理（host 级）：`plugin_list`、`plugin_install`、`plugin_uninstall`、`plugin_mount`、`plugin_unmount`。
  安装/卸载作用于进程共享的 `PluginManager`，挂载/卸载带 `agentId`。
- 后台任务（host 级）：`task_list`、`task_cancel` 等，带可选 `agentId` / `sessionId` 过滤。
- 进程生命周期（host 级）：关闭、重载配置等。

### 4.7 带数据应答的 `data` 结构

| 请求 | `data` |
|---|---|
| `session_focus` | `{workDir, title}` |
| `user_input` | `{status, delivery, itemId, detail?}` |
| `select_model` | `{model}` |
| `list_sessions` | `{sessions[SessionInfo], totalCount, hasMore, totalBytes}` |
| `rename_session` | `{title}` |
| `model_add` / `model_remove` | `{name}` |
| `permission_set` | `{fullAuth}` |
| `host_tool_register` | `{registered[], failed[{name, error}]}` |
| `host_tool_unregister` | `{removed[]}` |
| `get_append_component_info` | `{notifications[]}` |
| `get_context` | `{messages}` |
| `get_view_messages` | `{startIndex, totalCount, messages[ViewMessage]}` |
| `list_dir` | `{currentDir, parentDir, entries[WireDirEntry]}` |
| 其余请求（`cancel`、`session_unfocus`、`broadcast_watch`、`interrupt_*`、`clear_message_queue`、`remove_queue_item`、`compact_context`、`plugin_data_up`、`host_tool_call` 等） | 空（不写 `data`）或 `{}` |

`data` 的结构在 C++ 里各有对应的 struct 与 `toJson` / `fromJson`（e.g. `WireReplyDataFocus`、
`WireReplyDataSessionList`…，名字在实现时定），`wire_protocol.cpp` 负责装进 `WireReply.data`；schema 生成物
按请求列出 `data` 结构。

### 4.8 旧消息 → 新消息

| 旧 | 新 |
|---|---|
| `WireAck` | `WireReply`（唯一的应答类型） |
| `WireInputAck` | 去掉，`user_input` 的 `reply.data` |
| `WireSwitchSession` | 去掉：`session_unfocus` + `session_focus` |
| `WireGetModel`、`WireGetPermissionState` | 去掉：关注后由服务端推送 `model_info` / `model_list` / `permission_state`，变更时也推 |
| `WireModelInfo`（应答/`changed`） | 只作推送 `model_info`（去掉 `reqId`、`changed`、`models`、`capabilities`） |
| `WireModelInfo.models/capabilities` | `model_list` 推送（agent 级） |
| `WireAddModel` / `WireAddModelResult` | `model_add` + `reply` |
| `WireRemoveModel` / `WireRemoveModelResult` | `model_remove` + `reply` |
| `WireSetFullAuth` | `permission_set` |
| `WireRenameSession` / `WireRenameSessionResult` | `rename_session` + `reply`；另推 `session_title` |
| `WireListSessions` / `WireSessionList` | `list_sessions` + `reply.data` |
| `WireGetContext` / `WireContextMessages` | `get_context` + `reply.data` |
| `WireGetViewMessages` / `WireViewMessagesPage` | `get_view_messages` + `reply.data` |
| `WireListDir` / `WireListDirResult` | `list_dir` + `reply.data` |
| `WireGetAppendComponentInfo` / `WireAppendComponentInfo` | `get_append_component_info` + `reply.data` |
| `WireHostToolCall`（`callId`）/ `WireHostToolResult` | `host_tool_call`（`reqId`）+ `reply` |
| `WirePluginData` 兼作广播值 | 广播值改用 `broadcast_value`；`plugin_data` 只转发根总线事件（带 `agentId`） |
| `WireContextStats.sessionTitle` | `session_title` 推送（`session_focus` 的 reply data 也带 `title`）；`WireContextStats` 去掉该字段 |
| `WireContextStats.asyncWorks` | `async_works` 推送；`WireContextStats` 去掉该字段 |
| `WireUserInput.requestId` | 统一用 `reqId` |
| `WireHello.sessionId/lastSeq/afterViewSeq/historyTail/model/language` | 去掉（在 `session_focus`） |
| `WireHelloAck.sessionId/workDir/models` | 去掉（`workDir` 在 `session_focus` 的 reply data，`models` 改用 `model_list`，根清单在 `agents`） |
| `WireConnectionStage::Unbound` | 去掉（连接不再绑定会话，握手完成即可用） |

字段补齐：所有 agent 级、会话级、关注类消息加 `agentId`；`delta`、`context_stats`、`model_info`、
`interrupt_response` 等补 `sessionId`。`WireInterruptRequest` 已有 `sessionId`；`WireSyncPayload`、
`WireTurnResult`、`WireMessageQueueUpdate`、`WireInterruptExpired`、`WireUserInput` 等原已有 `sessionId`。

### 4.9 版本与能力

- `WireProtocol::kVersion = 6`、`kMinVersion = 6`；`checkVersion` 不变（版本不在范围内时握手被拒，原因写进
  `hello_ack.error`）。
- 能力常量保留：`input.delivery`、`queue.snapshot`、`view.after_seq`、`session.search`、`ui.items`、`ui.form`、
  `ui.panels`；`host_tools` 从 hello 里的临时字符串改成常量 `kCapHostTools`。
- 删掉：`input.ack`（输入一律有 `reply`）、`queue.state`（`queue_update.state` 一直有）。
- 能力只表达“支持某功能”，不再用于字段降级。

### 4.10 对代码的影响

- `agent_io_transport.h`：删去上表所有被合并/删除的结构，新增 `WireReply`、`WireAgentInfo`、`WirePluginInfo`、
  `WireAgentList`、`WireBroadcastValue`、`WireModelList`、`WireSessionFocus`、`WireSessionUnfocus`、
  `WireSessionTitle`、`WireAsyncWorks`、`WireReplyData*`；所有相关结构补 `agentId` / `sessionId`。
- `wire_protocol.h/.cpp`：`MsgType` 常量、JSON 编解码、`WireMessage` variant、`makeAck` → `makeReply`；
  `WireHelloAck` 的 `PluginInfo` 移到 `WirePluginInfo`。
- 客户端基类 `AgentIOBase` / `EmbeddedClientAgentIO`：统一 `reply` 分发（按 `reqId`），按
  `(agentId, sessionId)` 过滤/缓存会话消息；子类（TUI、FFI、控制面、插件通道）改各自的等待逻辑。
- 生成物：`AGENTXX_UPDATE_WIRE_SCHEMA=1` 重新生成 `agent/schema/wire-schema.json` 与
  `docs/zh-cn/design/wire-protocol-fields.md`；`test_wire_schema` 的示例全部按新协议改写。
- 文档：`docs/zh-cn/design/index.md` 远程通信一节、`wire-protocol-fields.md` 与英文对应章节。

## 5. 控制面上移 host

### 5.1 对象与创建

- `ControlPlane::create(std::shared_ptr<AgentHost> host, Config cfg)`：`agent_` 换成 `host_`；`executor()` 用
  `host->ioCtx()->get_executor()`；需要主根上下文时（`dataDir`、`runtimeRegistry`、主根 id）经
  `host->rootAgent()` 或 `host->primaryAgentId()` 取。`Config` 增加 `dataDir`（构造时主根可能还没
  `attachRoot`，server 形态由 `main` 传进来）。
- 控制面对象挂到 host：新增 `AgentHost::setControlPlane` / `controlPlane()`；删 `AgentContext::controlPlane`
  （`context.h:1139`）。引用处：`session_runtime.cpp:205-232`、`ffi_runtime.cpp:386-387`、
  `plugin_manager_vtable.cpp:3240 / 3283 / 3391`、`main.cpp` 的 `setupControlPlane`。
- `main.cpp`：三种形态都先建 host，再 `setupControlPlane(host, …)`；server 形态把 `AgentServer(host, cfg)`
  放其后；`AgentSessionRuntime::runMain` 里对 `host->controlPlane()->start()/stop()`（`setDefaultSessionId`
  保留）。
- FFI：`FfiAgentRuntime` 先建 host（`AgentHost::create`）并放进 `AgentSessionRuntime::Config::host`，再建
  控制面；`ffi_ops.cpp:705` 的 `rt.controlPlane()` 改为取 host 上的那一个。

### 5.2 一条控制连接

- `ControlPlane::start()` 时建一条进程内 channel 接到 `host->endpoint()`：一个 `ControlClientAgentIO` +
  `hello`（`capabilities` 带 `queue.snapshot`）→ 收 `hello_ack`（含 `agents`）。
- 删掉：`ControlSession`、`sessions_`、`controlIoFor`、`createController`、`ownControllers_`、`resolver_`、
  `setControllerResolver`、`ControllerResolver`（`control_plane.h` 与 `main.cpp:1350` 的注入）。
- `ControlClientAgentIO` 改成“一条控制连接”：
  - 去掉 `setSessionId`；按 `(agentId, sessionId)` 分开保存最近一次 `context_stats` / `queue_update` /
    `turn_result` / 挂起的中断 id（`lastContextStats(agentId, sessionId)`、`hasPendingInterrupt(agentId,
    sessionId, id)`、`respondInterrupt(agentId, sessionId, id, values)`、`currentPendingInterrupt(agentId,
    sessionId)`）。
  - `request(WireMessage, reqId, timeoutMs)` 等 `WireReply`（`reply.reqId == reqId`）。
  - `ensureFocus(agentId, sessionId)`：发 `session_focus`，记在本连接的已关注集合里（断线重连后重发）。
  - 事件回调仍把 `delta` / `context_stats` / `turn_result` / `interrupt_request` / `interrupt_expired`
    转成 `/cli/stream` 事件（事件里带 `agentId` + `sessionId`）。

### 5.3 命令寻址

- `CommandCall` 加 `agentId`（空 = `host->primaryAgentId()`，即 `root`）；`resolveSession(call)` 返回
  `SessionTarget{agentId, sessionId}`（不再带 `io`）；`effectiveSessionId` 逻辑保留。
- 命令里所有 wire 请求按新协议带 `(agentId, sessionId)`，等 `reply`；`SessionTarget` 相关的
  `target->io->request(...)` 改成 `control_->request(...)`。
- 新命令：`agent.list`（host 级，列根：`agentId`、`name`、`primary`、`owner`）；`session.list` 等接受可选
  `agentId`。
- 删除 `ui.switch`（`cmdUiSwitchSession`，`commands_session.cpp:572`）及其测试与文档段落。
- HTTP `/cli` 的参数里允许 `agentId`（可选）；MCP 工具与 `/cli/list` 的自描述里随命令参数声明；
  `app.info` / `session.*` 等多根后语义按“缺省主根”保持向后兼容的行为（命令层）。

### 5.4 各出入口

| 出入口 | 改造 |
|---|---|
| HTTP `/cli`、`/cli/stream` | 命令参数加可选 `agentId`；事件流事件带 `agentId` + `sessionId` |
| MCP | 命令参数声明里的 `agentId` 自动进 inputSchema（走现有 `CommandParam` 机制） |
| FFI | 命令调用缺省 `agentId = root`；`session.switch` 等 op 对应新协议 |
| 插件命令 | 注册目标从 `ctx->controlPlane` 改为 `host->controlPlane()`（`plugin_manager_vtable.cpp`）；`agentId` 作为命令参数，缺省为挂载时那个根（同名命令同一插件只注册一份） |
| 深链接 | 沿用命令参数机制 |

## 6. 实施顺序与改动清单

| 文件 | 改动 |
|---|---|
| `agent/lib/include/agentxx/agent/io/agent_io_transport.h`、`wire_protocol.{h,cpp}`、`conversation_types.h` | 按 §4 重写消息结构、`MsgType`、`WireMessage`、编解码、`WireReply`/`WireReplyData*`；版本 6 |
| `session_server_agent_io.{h,cpp}`（4135 行） | 拆成 `HostEndpoint`（连接表、路由、host 级 handler、关注集合）、`AgentEndpoint`（每根：agent 级 handler、订阅、`sessions_`）、`SessionRuntime`（会话运行时）、`SessionIOAdapter`；删 `switchSession` / `stashWhileSwitching` / `acceptSessionScope` / `clients_` 等连接层成员 |
| `agent_server.{h,cpp}` | 持有 `AgentHost`；`serveTransport` 交给 host 端点；删 `controllers_` / `getOrCreateController` / `controllerFor` |
| `agent_host.{h,cpp}` | 持有 `HostEndpoint`（`endpoint()`）；根挂载/卸载通知（监听入口）；`setControlPlane` / `controlPlane()`；`mountRoot` 校验根与 host 同 ioCtx |
| `session_runtime.{h,cpp}`（AgentSessionRuntime） | 改为 host 运行壳（host + 端点 + 一条连接）；`Config` 去掉会话专属项、保留启动 focus 的 `sessionId` 与 `host` |
| `agent/lib/src/control/*`（`control_plane.{h,cpp}`、`control_client_io.{h,cpp}`、`commands_app.cpp`、`commands_session.cpp`、`control_routes.cpp`、`command.h`） | 按 §5：host 级控制面、一条控制连接、`CommandCall.agentId`、新/删命令 |
| `agent/client/src/io/tui/agent_tui.{h,cpp}`、`mode_runners.cpp`、`main.cpp` | 新协议（`hello_ack.agents`、`session_focus`、`reply` 等）；删 `followServerSession`；server 启动顺序；`setupControlPlane(host)` |
| `agent/lib/src/ffi/ffi_runtime.{h,cpp}`、`ffi_ops.cpp`、`ffi_runtime.h` | 连接接 host 端点；`session.switch` 只改本地绑定；host 上的控制面；收尾判据 |
| `agent/lib/src/plugin/plugin_channel_agent_io.*`、`plugin_manager_runtime.cpp`、`plugin_manager_vtable.cpp` | 通道接 host 端点；插件命令注册到 host 控制面 |
| `agent/lib/src/agent/agent_runner.cpp`、`agent_host.cpp`、`base_agent.h`、`session_input_sink.h`、`async_work.cpp`、`context.h` | `interruptTimeout()` 走接口；删 `AgentContext::controlPlane`；类名与注释里的 `SessionServerAgentIO` |
| `agent/client/src/io/jsonl/jsonl_mode.cpp`、`agent/benchmark/bench_resource*.cpp` | 直接 `new SessionServerAgentIO` 改走新入口 |
| 测试（`test_agent`、`test_cancel`、`test_event_delivery`、`test_input_delivery`、`test_jsonl_mode`、`test_prompt_stability`、`test_remote_agent`、`test_session_admin`、`test_session_persistence`、`test_session_sync`、`test_shutdown_stages`、`test_session_runtime`、`test_tui_settings`、`test_wire_schema`、`test_wire_roundtrip`、`ffi_c_api`、`control_*`） | 直接用 `SessionServerAgentIO` 的夹具改走新入口；协议断言按新协议重写；新增多根/多会话/新协议用例（§8） |
| 文档与生成物 | `docs/zh-cn/design/index.md`（远程通信一节）、`control-plane.md`、`plugins.md`、`ffi.md` 与英文对应章节；`AGENTXX_UPDATE_WIRE_SCHEMA=1` 重新生成 `wire-schema.json`、`wire-protocol-fields.md` |

实施顺序（每步单独提交、可单独回退）：

1. **协议定稿**：新增/重写消息结构、`MsgType`、编解码；重新生成 schema 与字段文档；按新协议重写
   `test_wire_schema` 示例。
2. **拆会话运行时**：从 `SessionServerAgentIO` 拆出 `SessionRuntime` 与 `SessionIOAdapter`；这一步只改内部结构，
   行为不变，用现有测试确认。
3. **host 端点**：`HostEndpoint` + `AgentEndpoint`（连接表、关注集合、路由、host 级 handler、根挂载/卸载通知）；
   `AgentHost` 持有端点；`AgentServer::serveTransport` 改接端点；删 `controllers_` / `getOrCreateController` /
   `acceptSessionScope` / `stashWhileSwitching` / `switchSession`。
4. **客户端与运行形态**：TUI、`AgentSessionRuntime`、FFI、插件通道、jsonl 改走 host 端点与新协议。
5. **控制面上移 host**：`ControlPlane::create(host)`、一条控制连接、`CommandCall.agentId`、新/删命令、各出入口、
   插件命令注册、FFI 控制面。
6. **清理与验证**：删旧类与旧消息的剩余引用；重写受影响的测试与文档；跑全量测试与生成物校验。

## 7. 边界与兼容

- **不做向后兼容**：`kVersion = 6`、`kMinVersion = 6`，旧客户端/旧服务端在握手时被明确拒绝
  （`WireProtocol::checkVersion`）。不保留 hello 带 sessionId 的旧路径、不保留 `reqId==0 不回` 的旧约定。
- **持久化的数据不受影响**：会话输入记录（`SessionStore::addSessionInput`、`listSessionInputs` 等）本来就按
  `sessionId` 存；改的是 `SessionRuntime` 用自己持有的 `sessionId`，不涉及表结构。会话历史、展示历史同样不变。
- **FFI**：`FfiClientAgentIO` 走 host 端点连接；`session.switch` 只改本地默认绑定；对外导出的 33 个符号不变；
  `agent/ffi/dart/ffigen.yaml`、示例与 `docs/zh-cn/design/ffi.md` 里按旧协议描述的地方同步改。
- **控制面 HTTP 接口**：`/cli` 增加可选 `agentId` 参数；`/cli/list` 与 `/cli/stream` 的说明同步；
  `ui.switch` 删除。
- **插件通道**：`PluginChannelAgentIO` 改走 host 端点连接；插件侧通道事件结构不变，内部改标准 wire 协议。
- **本轮实现 / 预留 / 不做**：
  - 实现：host 端点与 agent 分组、`agentId` 寻址、关注集合（可跨根）、新协议全部消息、控制面上移 host。
  - 预留（只定消息与位置，不实现）：插件安装/卸载/挂载、后台任务清单与取消、进程生命周期。
  - 不做：子代理监控清单；`agent/third_party` 内不改。

## 8. 验证

- 构建：`agent/script/windows_debug_build.bat --quick`（开发中）、提交前完整构建；插件不涉及可跳过插件构建。
- 测试（先 `--log-level warn`）：`remote_agent`、`session_admin`、`tui_settings`、`session_runtime`、
  `session_sync`、控制面的 `control_identity` / `control_info` / `control_uri` / `control_mcp`、
  `wire_schema`、`wire_roundtrip`、`ffi_c_api`、`jsonl_mode`、`agent_host`、`boundaries`、`config_keys`，最后
  全量 `agentxx_test`。
- 需要新写的用例：一条连接同时关注两个会话（同根、跨根各一组）；取消关注后不再收到该会话消息；对没关注的
  会话发请求照常路由；两个连接看不同会话互不干扰；两个连接看同一会话都收到广播；连接断开后会话运行不受
  影响；`reply` 统一应答（每个请求都收到一条、`reqId` 配对、`agent_not_found`）；`hello` 不带 sessionId 的
  握手与拒绝 v5；`hello_ack.agents` 列出主根与插件根；根挂载/卸载广播 `agent_list` 并清掉 watch；FFI 一条
  连接关注多个会话；控制面一条连接操作多个根（`agent.list`、`agentId` 参数、事件流）。
- 生成物：`AGENTXX_UPDATE_WIRE_SCHEMA=1` 重新生成 `wire-schema.json` 与 `wire-protocol-fields.md`，确认
  `wire_schema` 通过。

## 9. 风险

1. **改动范围大**：`SessionServerAgentIO` 4135 行要按 2.2 拆开；协议 50 个消息类型合并/重写为约 40 个；
   `ControlPlane` 与命令层（`commands_app.cpp` 54 KB、`commands_session.cpp` 26 KB）一起改。按 §6 分 6 步提交，
   每步可单独回退（第 6 步删旧代码后回滚成本最高）。
2. **根挂载/卸载**：插件可以在运行中挂载/卸载根（`mount_root` / `unmount_root`）。`AgentHost` 目前没有通知
   入口，要新增；端点要处理根消失时的会话停止、watch 清理与客户端广播，不能留下指向已销毁 agent 的引用。
3. **线程约定**：host 端点与各根共用 host io 线程才有“单线程无锁”的前提（§2.5）。`mountRoot` 不校验外部
   自建根的 ioCtx，要加校验（或拒绝），否则跨线程访问端点状态会出问题。
4. **多会话关注下客户端要分辨消息**：同一连接会混着收到多个根、多个会话的 `delta` / `context_stats` 等，
   所有会话级下行必须带 `agentId` + `sessionId`，客户端按它分流；TUI 只保持一个焦点会话，但客户端通用层
   （`AgentIOBase` 与 `EmbeddedClientAgentIO`）要处理“多个会话的消息同时到达”。
5. **配置项归位**：原来按控制器传的 `deltaBufferCap`、`initialSyncTailCount`、`interruptTimeout` 等要改成
   host 端点配置 + 每连接/每关注项参数；FFI、插件通道、基准测试里对这些值的预期要逐个核对。
6. **控制面改动的连带**：`CommandCall.agentId` 贯穿所有命令与三个出入口（HTTP / MCP / FFI / 插件）；插件命令
   注册从每根一份变成 host 一份，同名命令多根挂载时的缺省 `agentId` 要定。
7. **测试与文档面积大**：十几处测试夹具直接构造 `SessionServerAgentIO`；协议相关测试（`wire_schema`、
   `wire_roundtrip`、`remote_agent`、`tui_settings`、`session_admin`、`control_*`、`ffi_c_api`、`jsonl_mode`）
   要按新协议重写；设计文档要同步中英文两份。

## 10. 决定

已确定（2026-12-17）：

1. 连接粒度：**AgentHost 级**。连接、连接表、路由归 `HostEndpoint`；per-agent 状态放在 host 端点内部的
   `AgentEndpoint`；会话地址是 `(agentId, sessionId)`。
2. 一条连接**可以同时关注多个会话**（跨根也可以）；请求按地址路由，与是否关注无关。
3. **放弃**“一端切会话、其它端跟着切”：各连接各自决定关注哪些会话。
4. 插件管理**只预留不实现**（消息与位置见 §4.6）。
5. FFI 与插件通道**都统一走 host 端点连接**。
6. **一步到位**：agent-io 控制协议整体重设计为 v6（§4），控制面上移 host 并支持多根寻址（§5）。
