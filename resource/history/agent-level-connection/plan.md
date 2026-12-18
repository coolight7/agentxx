# 计划：agent 级连接与会话解耦

> 状态：方案分析 v2（2026-12-17 修订）。按答复确定第 2~5 题；第 1 题（连接粒度）在 §3.2 给出
> AgentHost 级需求的分析，等看完后最终确认。行号以 2026-12-17 的工作区为准。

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
- 很多本来属于 agent 级的操作放在了会话控制器上：模型配置增删（`handleAddModel` / `handleRemoveModel`）、
  完全授权状态、插件事件订阅、客户端 host tool 注册、后台任务统计、会话列表。接 N 个会话就有 N 份订阅、
  N 份内容相同的广播。
- 本地模式也绑死一个会话：`AgentSessionRuntime`（`session_runtime.cpp:63-80`）建一个
  `SessionServerAgentIO`（`cfg.sessionId`），控制面的 resolver 只认 `requested == cfg.sessionId`
  （`session_runtime.cpp:206-210`）；切到别的会话，控制面 `controlIoFor` 拿不到控制器就自己 `createController`
  （`control_plane.cpp:413-424`，存入 `ownControllers_`），于是又造出一个控制器。

agentxx 最近有破坏性重构窗口，不需要兼容旧客户端与旧服务端。趁这次把连接粒度改成 agent 根级：连接属于一个
根 agent，会话只是连接关注的对象（一条连接可以同时关注多个）。上面几类问题从结构上消失，以后客户端侧请求
服务端安装/卸载/挂载插件这类动作也有位置可放。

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

**连接层**（应上移到 agent 级端点）：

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
`kCapSessionSearch`、`kCapUiItems`、`kCapUiForm`、`kCapUiPanels`）。

`WireHello` 里与某个会话相关的字段：`sessionId`、`lastSeq`、`afterViewSeq`、`historyTail`、`language`（服务端用
它写会话语言，`session_server_agent_io.cpp:2392`）；`model` 全仓库都是空串，`handleHello` 也不读。
`WireHelloAck` 里的会话级字段：`sessionId`、`workDir`（`getSessionWorkDir`）。

### 2.5 AgentHost 上的进程级能力（§3.2 分析用）

| 能力 | 位置 | 说明 |
|---|---|---|
| 多根 | `AgentHost::mountRoot` / `unmountRoot` / `roots()`、`maxRoots = 8` | 插件可以挂自己的根（`plugin_manager_runtime.cpp:360`）；每个根独立 `AgentConfig` / `SessionStore` / 事件中心（`docs/zh-cn/design/events.md` §10：每个根一份 hub）；今天只有主根建了 `AgentServer`（`main.cpp:1312`）与控制面（`main.cpp:1317`），插件挂出的根没有对外连接入口 |
| 共享模型注册表 | `AgentHost::modelRegistry()`、`AgentContext::modelRegistry`（`context.h:995`） | 所有 agent 共用一份；`AddModel` / `RemoveModel` 改的就是它，所有根与子代理立即可见 |
| 插件管理器 | `AgentHost::pluginHost()`、`AgentContext::pluginManager`（`context.h:1044`） | 进程一份，构造即建；各根在 `init` 时从它挂载（`pluginManagerOwned=false` 表示共享） |
| 后台任务 | `AsyncWorkManager`：`asyncWorksJson(creatorAgentId, creatorSessionId, …)`、`cancelAsyncWork`、`cancelAsyncWorks`、`runningAsyncWork`、`queuedAsyncWork` | 按创建者 agent / 会话过滤；今天 TUI 后台任务段只看当前会话（`WireContextStats.asyncWorks`） |
| 节点表与进度 | `AgentRegistry`（根与子代理节点 `AgentNode{agentId, name, parentAgentId, sessionId, depth, agent}`）、`AgentHost::publishProgress` → hostBus `agentxx.agent.host.progress`（`event_host.h:25`） | 全进程的 agent 节点与运行进度 |
| 跨 agent 消息 | `AgentHost::sendMessage`（hostBus `agentxx.agent.host.message`）、`setMailbox`、`registerRemoteAgent`（A2A 客户端） | 按 agentId 在 agent 之间传消息 |
| 存储根 / 会话占用 | `claimSessionStoreRoot`、`claimSession(storeRoot, sessionId, owner)` | 同一存储根只给一个 agent；同一会话只有一个驱动者；会话定位是（存储根, sessionId） |
| 控制面与控制身份 | `AgentContext::controlPlane`（`context.h:1139`，按 agent）、`runtimeRegistry`（`context.h:1135`，进程注册文件）、`/cli` `/mcp` `/active` 路由挂在 `AgentServer` 的 HttpServer 上 | 控制面对象是每 agent 一个 |
| 日志 | `LogDispatcher`（进程级）、`TransportLogSink`（把日志推给连接） | 日志天然是进程级 |
| 进程信息 | `control/info.cpp:63-67` 的 `process{name, path, pid}`、`WireHelloAck.deviceId`（`utilxx::getDeviceId()`） | 进程级标识 |

## 3. 方案

### 3.1 目标结构

把“连接”和“会话运行时”拆成两层，连接归 agent 根，会话运行时按 sessionId 按需创建；一条连接维护一个
关注集合（可以同时关注多个会话）：

```
client-io (TUI / CLI / 控制面 / FFI / 插件驱动通道)
    │  一条 transport（WS 或进程内 channel），连接周期 = 进程周期
    ▼
AgentEndpoint（服务端，每个根 agent 一个，跑在 agent io 线程）
    ├─ 连接表：transport → ConnectionState{role(Ui/Control/...), capabilities, language,
    │           broadcastWatch, hostTools,
    │           focus: map<sessionId, FocusState{historyTail, ...}>}
    ├─ 路由 onPeerMessage(msg, sender)
    │    - 连接级：hello / 关注与取消关注
    │    - agent 级：会话列表 / 改名 / 模型列表与增删 / 权限状态 /
    │      目录 / 插件事件 / host tool 注册 / 后台任务 / 日志
    │    - 会话级：按 msg.sessionId 找或建 SessionRuntime 后转发（与是否关注无关）
    ├─ 出站：会话消息只发给关注该会话的连接；agent 级变化广播给所有连接
    └─ 每 agent 一份：权限中间件状态、插件事件订阅、host tool 表、模型配置
    ▲
    │  publish(sessionId, WireMessage) / 中断与权限询问
SessionRuntime（每会话一个，按需创建，agent io 线程）
    ├─ run() 循环：队列 → agent->runTurnAsync(sessionId, …, io=SessionIOAdapter)
    ├─ messageQueue_ / queueState_ / collectPending_ / pending_ / deltaBuffer_ / 输入记录
    ├─ SessionInputSink（submitTurnInput / turnActive / onAsyncWorksChanged）
    ├─ 历史同步（full / tail / incremental）、contextStats、压缩、视图分页
    └─ SessionIOAdapter（AgentIOBase 派生，endpoint 弱引用 + sessionId）：
         sendToPeer(msg) → endpoint.publish(sessionId, msg)；registerOnBus 沿用
```

### 3.2 连接粒度：agent 根级还是 AgentHost 级

| 比较项 | agent 根级：每个根 `AgentContext` 一个端点 | AgentHost 级：进程一个端点 |
|---|---|---|
| 现有数据归属 | 一致：会话表、会话总线、事件中心、中间件、权限中间件、`controlPlane` 都在 `AgentContext`（`context.h`） | 不一致：Host 上是插件管理器、模型注册表、后台任务、根表与节点表 |
| 会话地址 | `sessionId`（本根内） | 要 `(agentId, sessionId)`：会话定位是（存储根, sessionId），各根的存储根互相独立 |
| 现有入口 | `AgentServer(agent, cfg)` 本身就是每 agent 一个（`main.cpp:1312`） | 没有现成的 host 入口，要新做按根分发的入口 |
| 插件安装/卸载/挂载 | 经 `agentContext->host` 拿到共享 `PluginManager` 可以处理；挂载/卸载本来就是某个根的操作 | 安装/卸载最自然的位置；挂载/卸载仍要指到某个根 |
| 多根 | 每个根各有一个端点，客户端要有办法找到每个根的入口 | 一条连接列全所有根、按 agentId 访问 |

#### 3.2.1 会需要 Host 级连接的常见需求

逐条看“什么样的 agent 需求会要求从整个进程的角度连接”：

1. **一个进程对外服务多个根 agent**
   - 现状：`AgentHost::mountRoot`（`agent_host.h`）已支持多根，插件会挂自己的根（`plugin_manager_runtime.cpp:360`），
     `maxRoots = 8`；每个根有自己的 `AgentConfig`、`SessionStore`、事件中心。今天只有主根有 `AgentServer` 与
     控制面，插件挂出的根没有任何对外入口。
   - 需求形态：插件自带的根（例如“QQ 群助手”这一类）要在 TUI、Web 或 FFI 里显示会话时，客户端需要
     “进程里有哪些根 → 每个根有哪些会话”，并能驱动任意根的会话。一条 host 级连接一次列全、按
     `(agentId, sessionId)` 访问最直接。
   - 用 agent 根级也能做：客户端要能拿到每个根的端点（不同端口 / 路径），再加一条“列出本进程所有根”的查询。
     缺的是根的发现与入口分配，不是消息路由本身。

2. **进程共享的模型与供应商配置**
   - 现状：`ModelProviderRegistry` 在 Host 上（`agent_host.h`：所有 AgentNode 共用一份，运行时增删模型所有人
     立即看到），`AgentContext::modelRegistry` 指向它（`context.h:995`）。供应商凭据、可用模型清单是进程设置。
   - 需求形态：客户端改一条模型配置（比如加一个 provider 的 key）影响所有根、所有子代理。一个连接改了，别的
     根端点下的连接也要知道。
   - 用 agent 根级也能做：端点在处理时经 `agentContext->host` 改共享注册表，变更经 hostBus 通知其它根的端点
     广播出去。这里需要的是“跨根通知”，不是“host 级连接”。

3. **进程共享的插件管理（本次已定：只预留，不实现）**
   - 现状：`AgentHost::pluginHost()` 进程一份，构造即建；各根在 `init` 时从它挂载。
   - 需求形态：安装/卸载/启用/禁用插件是进程级动作，影响所有根；挂载/卸载是某个根的动作。
   - 以后实现时：安装/卸载放在 host 级最自然；当前（agent 根级）方案里端点在收到这类消息时经
     `agentContext->host` 访问管理器，并在协议里预留位置（见 §3.4）。

4. **进程级后台任务与子代理总览**
   - 现状：`AsyncWorkManager` 在 Host 上，`asyncWorksJson(creatorAgentId, creatorSessionId, …)` 支持按创建者
     过滤；`AgentRegistry` 登记所有根与子代理节点；`publishProgress` 在 hostBus 发
     `agentxx.agent.host.progress`（`event_host.h:25`）。
   - 需求形态：一个“这个进程在跑哪些子代理 / 后台任务”的查看窗口，或按 `asyncId` 取消任意任务；今天的
     TUI 后台任务段只看当前会话（`WireContextStats.asyncWorks`）。
   - 用 agent 根级也能做：先由端点经 `agentContext->host` 暴露本根的节点与任务；跨根总览才需要 host 级。

5. **跨 agent 消息与 A2A 桥接**
   - 现状：`AgentHost::sendMessage`（hostBus `agentxx.agent.host.message`）、`setMailbox`、
     `registerRemoteAgent`（A2A 客户端）。
   - 需求形态：外部的调度程序（或一个看板）按 agentId 给任意根的 agent 发消息，或查看/登记远程 agent。这是进程
     角度，但今天没有对外协议，只有进程内调用。

6. **进程身份、发现与生命周期**
   - 现状：进程注册文件（`startRuntimeIdentity`）、`/active`、`/cli`、`/mcp`（控制面路由挂在 `AgentServer`
     的 HttpServer 上）；`control/info.cpp:63-67` 的 `process{name, path, pid}`；`WireHelloAck.deviceId`。
   - 需求形态：“这个进程托管了哪些根”“重载配置 / 重启 / 升级”这类管理动作只能从进程角度发起。今天没有这类
     协议。

7. **一个连接同时看多个根（看板 / FFI 嵌入方程序）**
   - 需求形态：嵌入方程序在一个 `AgentHost` 下挂多个根，希望一条连接收到所有根的界面事件；或者一个看板在
     一页里显示多个根的会话。
   - 注意：第 2 题已定“一条连接可以同时关注多个会话”，只看**同一个根**的多个会话现在就能满足；跨根才需要
     host 级。

8. **进程级日志与广播订阅**
   - 现状：`LogDispatcher` 是进程级的，`TransportLogSink` 把日志推给每条连接；`WireLog` 本来就不带会话。
   - 需求形态：一个连接看全部日志不需要 host 级（现在就是全量）；多根时日志仍归每条连接。广播值
     （`WireBroadcastWatch`）属于 agent 级，不是进程级。

#### 3.2.2 现状下为什么可以先不做 Host 级

- **一个进程只有一个对外根**：server 模式只给主根建 `AgentServer`（`main.cpp:1312`）和控制面（`:1317`）；
  FFI 每个 `FfiAgentRuntime` 只建一个 agent（`ffi_runtime.cpp:370`）；`AgentSessionRuntime` 也只接一个
  agent。多根只在进程内由插件挂载，还没有任何外部入口，也就没有外部需求。
- **数据归属都在 `AgentContext`**：会话表、会话总线、事件中心（每个根一份 hub）、中间件栈、权限中间件、
  `controlPlane`、`runtimeRegistry` 都是每 agent 一份。做到 host 级，每条带 `sessionId` 的消息都要再带
  `agentId`（或每条连接先选定 agent，那就退化成 agent 根级加一层分发）。
- **会话定位不是全局唯一的**：会话以（存储根, sessionId）定位，存储根由 agent 独占
  （`claimSessionStoreRoot`）；sessionId 虽是时间戳 + PID + 随机数生成，跨根仍不保证不重复。
- **host 级入口要新做**：`AgentServer(agent, cfg)` 绑 agent，`ControlPlane` 绑 `agentContext->controlPlane`，
  没有现成的“进程入口”可以复用。
- **成本**：host 级要新增根发现、agent 选择、跨根广播与多根测试，工作量明显大于 agent 根级；而现在一个
  这种需求都没有。

#### 3.2.3 留出的对接点（以后要加 Host 级时怎么接）

1. **连接入口与端点分离**：`AgentEndpoint::serveTransport(transport)` 是独立入口，谁都能把一条 transport
   交给某个根的端点（`AgentServer`、本地运行壳、以后的 host 前置分发）。以后要做 host 级连接，可以由一个
   前置层按 URL / hello 里的 `agentId` 选端点再交给 `serveTransport`，`SessionRuntime` 与消息处理不用改。
2. **跨根事实走 hostBus**：模型注册表、插件集合、后台任务的变化是 host 级事实，端点经 hostBus 事件通知其它
   端点，再由端点广播给自己的连接（现在控制器直接广播给自己那批连接的做法要改）。
3. **会话地址集中处理**：`WireSessionFocus` 是一个结构体，将来需要 host 级寻址时加可选 `agentId` 字段
   （或由前置层分发保持单根地址不变）。
4. **进程级操作先放在端点**：插件安装/任务清单这类消息先由端点经 `agentContext->host` 处理，将来有 host 端点
   时直接复用同一批处理函数。

#### 3.2.4 决定

- **暂定 agent 根级**（用户倾向；看完本节后最终确认是否不做 host 级）。
- 依据：§3.2.1 列出的需求（多根对外、进程设置、插件安装、任务总览、A2A、进程生命周期、跨根看板）目前一个
  都没有进入排期，其中多数用 agent 根级 + hostBus 跨根通知就能满足；host 级要处处带 `agentId`，成本与
  收益不成比例。§3.2.3 的对接点保证以后要加时不推翻现在的结构。

### 3.3 连接与会话：关注集合（focus）

按第 2 题：**一条连接可以同时关注多个会话**（0 到 N 个）。连接不再绑定某一个会话，也没有会话切换：
`switchSession`、`stashWhileSwitching` 一整套删除。

- 连接状态里为每个被关注的会话记一条：
  `FocusState{sessionId, historyTail}`（尾窗偏好按连接、按会话记，不再按 transport 只记一个）。
- 两条新消息（替代 `WireSwitchSession`，也替代现在用 hello 做首次同步的流程）：
  - `WireSessionFocus{sessionId, lastSeq, afterViewSeq, historyTail, language}`：把该会话加入关注集合
    （已在集合里则按本次声明刷新）。服务端只向这条连接回该会话的状态：`WireSyncPayload{sessionId}`
    （完整 / 尾窗 / 增量补拉 / delta 重放，规则沿用现在的 `handleHello`）、`WireModelInfo{sessionId}`
    （当前模型）、`WireContextStats`（带 sessionId）、队列快照（对端声明 `kCapQueueSnapshot` 时）、该会话
    未解决的中断 `WireInterruptRequest`、以及原来放在 `WireHelloAck` 里的会话级信息（`workDir` 等）。
  - `WireSessionUnfocus{sessionId}`：从关注集合移除，不再收该会话的广播；无应答。
- **关注只决定收哪些会话消息；请求按 `msg.sessionId` 路由，与是否关注无关**，应答（`WireAck` 等）只回
  发起连接。因此服务端不再需要 `acceptSessionScope`（sessionId 不匹配就拒绝）、`stashWhileSwitching`，
  任何时刻都能按 sessionId 找到或建出会话运行时。
- 界面上的“切换会话” = 客户端发 `WireSessionUnfocus{旧}` + `WireSessionFocus{新}`。按第 3 题，
  **不再有“一端切换、其它端跟着切”**：别的连接关注什么不受影响（上一任务的 `WireSyncPayload.sessionId`
  与 TUI 的 `followServerSession` 一并删除）。
- 多个连接可以关注同一个会话（上一任务的 1:N 转发保留在关注集合上：会话消息发给所有关注它的连接）；
  同一个会话的多个关注者各自有自己的 `historyTail`。
- TUI 同一时间只关注当前显示的会话；FFI、看板一类客户端可以同时关注多个。
- 连接断开时清掉它的全部关注项与每连接状态（沿用 `cleanupClientResources` 的思路）。
- 会话运行时按需创建：有 focus、有请求、或输入/后台任务需要时创建；没有连接关注也会照常运行。

### 3.4 消息归属

**连接级（端点处理）**

`WireHello`（只剩 `token`、`protocolVersion`、`capabilities`）、`WireSessionFocus`、
`WireSessionUnfocus`、`WireBroadcastWatch`、`WireHostToolRegister` / `WireHostToolUnregister` /
`WireHostToolResult`、`WirePluginData` / `WirePluginDataUp`、`WireLog`。

**agent 级（端点处理）**

`WireListSessions`、`WireRenameSession`、`WireListDir`、模型清单（`WireGetModel` 的清单部分、`WireAddModel` /
`WireRemoveModel`、新拆出的 `WireModelList`）、`WireGetPermissionState` / `WireSetFullAuth` /
`WirePermissionState`、`WireGetAppendComponentInfo`（MCP / Skill / Memory 清单；如果确认它随会话变化，改为
会话级）。

**会话级（`SessionRuntime` 处理）**

`WireUserInput`、`WireCancel`、`WireInterruptAndRunNext`、`WireClearMessageQueue`、`WireRemoveQueueItem`、
`WireSelectModel`、`WireGetModel` 的当前模型部分、`WireGetViewMessages`、`WireGetContext`、
`WireCompactContext`、`WireInterruptResponse`（补 `sessionId`：客户端从 `WireInterruptRequest.sessionId`
已能知道是哪个会话，端点按 `sessionId` 路由回对应运行时）、`WireMessageQueueUpdate`、`WireSyncPayload`、
`WireDelta`、`WireTurnResult`、`WireContextStats`、`WireModelInfo`（会话当前模型）。

**出站消息补 `sessionId`**：`WireDelta`、`WireContextStats`、`WireModelInfo`、`WireContextMessages`、
`WireAppendComponentInfo`（后两条是应答，按 reqId 已能配对，补上便于统一）；上行补 `WireInterruptResponse`。

**模型消息拆开**（因一条连接可关注多个会话）：`WireModelList{models, capabilities}` 是 agent 级清单，接入时和
模型增删后广播；`WireModelInfo{sessionId, currentModel, changed, reqId}` 是会话级当前模型。这样多会话下不用
每条 `WireModelInfo` 重复大清单。

**`WireHello` / `WireHelloAck` 的字段变化**：

- `WireHello` 删 `sessionId`、`lastSeq`、`afterViewSeq`、`historyTail`（都挪到 `WireSessionFocus`）、删没有
  人读的 `model`；`language` 也挪到 `WireSessionFocus`（会话语言本来按会话存，
  `AgentContext::setLanguage(language, sessionId)`，配置显式指定时不覆盖的规则不变）。
- `WireHelloAck` 删 `sessionId`、`workDir`（改为随 focus 的同步下发）、`models`（改用 `WireModelList` 的
  首条或仍在 ack 里带一份，二选一；建议挪到 `WireModelList`）；保留 `ok`、`error`、`protocolVersion`、
  `capabilities`、`plugins`、`deviceId`。
- 删 `WireSwitchSession`。
- `WireConnectionStage::Unbound`（“握手完成但尚未绑定会话”）的含义改成“已握手、未关注任何会话”，或者
  直接去掉这一阶段：握手完成即可收发业务消息，关注与否不影响请求路由。

**以后插件动作的位置**（本次只预留，不实现）：`WirePluginList` / `WirePluginInstall` /
`WirePluginUninstall` / `WirePluginMount` / `WirePluginUnmount` 一类消息，由端点经 `agentContext->host`
访问共享 `PluginManager`（第 4 题）；如果以后是多根，安装/卸载要经 hostBus 通知各根端点，广播给所有连接的
客户端（见 §3.2.3 第 2 条）。

### 3.5 轮次输出适配

`runTurnAsync` 的 `io` 参数改为每会话的适配器 `SessionIOAdapter : AgentIOBase`：

- `sendToPeer(msg)` → `endpoint.publish(sessionId, msg)`（`WireDelta` 同时写本会话 `deltaBuffer_`，由
  `SessionRuntime` 负责）
- `registerOnBus(sessionBus)` 沿用 `AgentIOBase` 的实现：中断与权限的请求服务挂在会话总线上，回调转到
  `SessionRuntime::handleInterrupt`，它经端点向关注该会话的连接发 `WireInterruptRequest`，并在本会话 `pending_`
  里等应答
- `getInput()` 服务端返回 `nullopt`
- 效果：`Session::io` 不再指向一个既管连接又管会话的对象，`SessionRuntime` 也不再依赖 transport

### 3.6 各运行形态

| 形态 | 改造后 |
|---|---|
| server（WS） | `AgentServer` 建 agent 端点；`serveTransport` 不再查 `controllers_`：鉴权后 `endpoint.attachClient(transport)`、握手、`endpoint.runTransportLoop(transport)`；删 `controllers_` / `getOrCreateController` / `controllerFor` |
| 本地 TUI / stdio | `AgentSessionRuntime` 改为“建 agent 端点 + 一条进程内 channel 连接 + 客户端端点”；不再 per-session 建 `serverIO_`；切会话 = unfocus + focus；控制面 resolver 删除，控制面直接连端点的控制连接 |
| TUI（本地与远端） | `switchToSession` 改为发 `WireSessionUnfocus` + `WireSessionFocus`，不重连、不重设 `transport`；删 `followServerSession` 与“重连时换 sessionId”的逻辑；重连的 hello 不带会话 |
| 控制面 | `ControlPlane` 去掉按 sid 建 `ControlClientAgentIO` + channel 对 + `createController` / `ownControllers_` / resolver；改为一条到端点的控制连接，命令用 `sessionId` 参数寻址；`ui.switch` 改为对该连接的关注会话操作或删除 |
| FFI（第 5 题：统一走端点连接） | `FfiClientAgentIO` 经一条进程内 channel 接 agent 端点；不再用 `WireSwitchSession` 切会话，`opSessionSwitch` 改为只改本地默认会话绑定（`setSessionBinding`），调用请求按 `ctx.sessionId` 路由；一个 FFI runtime 可以同时关注多个会话，连接管理不再随会话切换重做 |
| 插件驱动通道（第 5 题：统一走端点连接） | `PluginChannelAgentIO` 也接端点的一条连接（同一套 wire 协议与关注集合），插件通道按需关注自己的会话 |

### 3.7 这样做得到什么

- **换会话不换连接**：连接上的状态（广播订阅、host tool 注册、控制面角色、每连接的关注项）一次建立一直
  有效。`controllers_` 的 key 过期、同一会话两个控制器、接收循环归属、每连接状态的搬移、切换暂存这一整类
  问题从结构上不再存在。
- **一条连接看多个会话**：FFI 与需要监视多个会话的客户端不用为每个会话建一条连接；1:N 转发（多个连接
  看同一会话）保留在关注集合上。
- **agent 级动作有合适的位置**：模型增删、权限状态、插件事件、客户端工具注册、后台任务、会话列表，以及
  以后预留的插件安装/卸载/挂载，都挂在端点；不会随会话数翻倍。
- **本地模式与控制面用同一套**：`AgentSessionRuntime` 不再绑死一个会话，控制面不再为每个会话造一个客户端
  端点和可能重复的控制器。
- **多端语义清楚**：每个连接自己选关注哪些会话；不再有“一端切、全端跟着切”。

### 3.8 实施顺序（草案）

1. **协议定稿**：新增 `WireSessionFocus` / `WireSessionUnfocus`、`WireModelList`；给 `WireDelta`、
   `WireContextStats`、`WireModelInfo`、`WireInterruptResponse` 等补 `sessionId`；`WireHello` 与
   `WireHelloAck` 去掉会话级字段；删 `WireSwitchSession`；`WireProtocol::kVersion` 与 `kMinVersion` 升到 6；
   重新生成 `agent/schema/wire-schema.json` 与 `docs/zh-cn/design/wire-protocol-fields.md`；改 `test_wire_schema`
   示例。
2. **拆会话运行时**：从 `SessionServerAgentIO` 拆出 `SessionRuntime` 与 `SessionIOAdapter`；这一步只改内部结构，
   行为不变，用现有测试确认。
3. **agent 端点**：`AgentEndpoint`（连接表、关注集合、路由、广播、host tool / broadcast watch / 权限 / 插件
   事件 / 模型配置）；`AgentServer::serveTransport` 改接端点；删 `controllers_` / `getOrCreateController`；
   删 `acceptSessionScope` / `stashWhileSwitching` / `switchSession`。
4. **客户端与运行形态**：TUI 改用 `WireSessionFocus` / `WireSessionUnfocus`、删 `followServerSession`；
   `AgentSessionRuntime` 改为端点 + 单连接；`ControlPlane` 改单连接；FFI 与插件通道改用端点连接。
5. **清理与验证**：删 `WireSwitchSession` 的剩余引用，重写受影响的测试与文档（`docs/zh-cn/design/index.md`
   远程通信一节、`control-plane.md`、`plugins.md`、`ffi.md` 与英文对应章节）。

## 4. 边界与兼容

- **不做向后兼容**：协议版本升到 6 并把 `kMinVersion` 设为 6，旧客户端/旧服务端在握手时被明确拒绝
  （`WireProtocol::checkVersion`）。不保留 hello 带 sessionId 的旧路径，避免同时维护两条。
- **持久化的数据不受影响**：会话输入记录（`SessionStore::addSessionInput`、`listSessionInputs` 等）本来就按
  `sessionId` 存；改的是 `SessionRuntime` 用自己持有的 `sessionId`，不涉及表结构。会话历史、展示历史同样不变。
- **FFI**：`FfiClientAgentIO` 改走端点连接；`session.switch` 这类 op 只改本地默认绑定，不再向服务端发
  `WireSwitchSession`。对外导出的 33 个符号不变。`agent/ffi/dart/ffigen.yaml`、示例与
  `docs/zh-cn/design/ffi.md` 里描述“按会话来连接/切会话”的地方同步改。
- **控制面 HTTP 接口**：`ui.switch` 若删除或改语义，要同步 `docs/zh-cn/design/control-plane.md` 与测试。
- **插件通道**：`PluginChannelAgentIO` 改走端点连接；插件侧通道事件的结构不变，只是内部改成标准 wire 协议。
- **不做**：插件安装/卸载/挂载的实现（只在协议与端点层留位置）；`agent/third_party` 内不改。

## 5. 验证

- 构建：`agent/script/windows_debug_build.bat --quick`（开发中）、提交前完整构建；插件不涉及可跳过插件构建。
- 测试（先 `--log-level warn`）：`remote_agent`、`session_admin`、`tui_settings`、`session_runtime`、
  `session_sync`、控制面的 `control_identity` / `control_info` / `control_uri` / `control_mcp`、
  `wire_schema`、`wire_roundtrip`、`ffi_c_api`、`jsonl_mode`、`boundaries`、`config_keys`，最后全量
  `agentxx_test`。
- 需要新写的用例：一条连接同时关注两个会话（两边的增量都收到，不带混）、取消关注后不再收到该会话消息、
  对一个没关注的会话发请求照常路由、两个连接看不同会话互不干扰、两个连接看同一会话都收到广播、连接断开后
  会话运行不受影响、focus 后请求正常路由（不再需要暂存）、`WireHello` 不带 sessionId 的握手与拒绝旧版本、
  FFI 一条连接关注多个会话。
- 生成物：`AGENTXX_UPDATE_WIRE_SCHEMA=1` 重新生成 `wire-schema.json` 与 `wire-protocol-fields.md`，确认
  `wire_schema` 通过。

## 6. 风险

1. **改动范围大**：`SessionServerAgentIO` 4135 行要按 2.2 拆开，握手、同步、中断、队列、模型、改名、权限、
   插件事件、host tool 都要重新归类。
2. **并发与所有权**：端点与各 `SessionRuntime` 同在 agent io 线程，不需要锁；但要理清 `shared_ptr` 的持有
   关系与析构顺序（asio 对象须在 io_context 之前析构，见
   `docs/zh-cn/design/implementation-notes.md` §5）。
3. **多会话关注下客户端要分辨消息**：同一连接会混着收到多个会话的 `WireDelta` / `WireContextStats` 等，
   所有会话级下行必须带 `sessionId`，客户端按它分流；TUI 只保持一个焦点会话，但客户端通用层（`AgentIOBase`
   与 `EmbeddedClientAgentIO`）要处理“多条会话的消息同时到达”。
4. **跨连接广播**：会话消息按关注集合分发，agent 级消息广播所有连接；后台任务完成、其它会话标题变化这类
   不属于当前会话的通知走 agent 级事件（`WireContextStats` 只发关注该会话的连接）。
5. **Host 能力经弱引用**：插件管理器在 Host 上，端点通过 `agentContext->host.lock()` 拿；要覆盖 Host 为空
   （纯 agent 单测）时的降级行为；模型/插件等 host 级事实变化要经 hostBus 通知各端点（§3.2.3 第 2 条）。
6. **测试与文档面积大**：`remote_agent`、`session_admin`、`tui_settings`、`session_runtime`、`control_*`、
   `ffi_c_api`、`jsonl_mode` 都要改；设计文档要同步中英文两份。
7. **回滚**：按 §3.8 分 5 步提交，每步可单独回退；第 5 步删除旧代码之后回滚成本最高，之前都可以回退到
   “老路径还在”的状态。

## 7. 决定与剩余问题

已确定（2026-12-17 答复）：

1. 连接粒度：**暂定 agent 根级**（用户倾向）；host 级需求分析见 §3.2，看完后最终确认是否不做 host 级。
2. 一条连接**可以同时关注多个会话**（FFI 连接管理更合理）。
3. **放弃**“一端切会话、其它端跟着切”：各连接各自决定关注哪些会话。
4. 插件管理**只预留不实现**。
5. FFI 与插件通道**都统一走端点连接**。

剩余待确认：

- 看完 §3.2 之后，是否仍按 agent 根级做、不做 AgentHost 级连接。
