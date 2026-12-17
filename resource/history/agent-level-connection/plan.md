# 计划：agent 级连接与会话解耦

> 状态：方案分析，待确认后开工。行号以 2026-12-17 的工作区为准。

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

agentxx 最近有破坏性重构窗口，不需要兼容旧客户端与旧服务端。趁这次把连接粒度改成 agent 级：连接属于 agent，
会话只是连接上当前关注的会话。上面几类问题从结构上消失，以后客户端侧请求服务端安装/卸载/挂载插件这类动作
也有位置可放。

## 2. 现状调查

### 2.1 现在的分层与对象

| 层 | 类型 / 文件 | 持有内容 |
|---|---|---|
| 进程 | `AgentHost`（`agent_host.h`） | 共享 io 线程与线程池、事件总线、`PluginManager`（进程一份）、`ModelProviderRegistry`、`AsyncWorkManager`；`attachRoot(agent)`、`spawnBatch` 派生子代理 |
| agent | `BaseAgent` / `CodeAgent` + `AgentContext`（`context.h`） | `sessions`（`SessionManager`，按 sessionId 的 `Session`）、工具表、中间件栈、会话总线、`host` 弱引用、`controlPlane`、`initNotifier` |
| 会话 | `Session`（`context.h:209` 起） | LLM 上下文、展示历史、`deltaSeq`、`cancelToken`、`modelName`、`contextStats`、`inputSink`、`io`（`shared_ptr<AgentIOBase>`） |
| 会话端点 | `SessionServerAgentIO`（4135 行 + 775 行头文件） | 连接层与会话运行时混在一个类里，见 2.2 |
| 网络入口 | `AgentServer`（`agent_server.cpp:231` 起） | HttpServer + WS；每条连接 `serveTransport`：等 `WireHello` → 鉴权 → `getSessionAsync` → `getOrCreateController(hello.sessionId)` → `attachClient` → `handleHello` → `co_await ctrl->runTransportLoop(transport)` → `onDisconnect` |
| 本地运行壳 | `AgentSessionRuntime`（`session_runtime.cpp`） | 一个 `clientIO_` + 一对 channel + 一个 `serverIO_`（`cfg.sessionId`）；`runMain()` 做 `agent->init()`、`attachRoot`、设置控制面 resolver、`co_await serverIO_->run()` |
| 控制面 | `ControlPlane`（`control_plane.cpp:413`） | 按 sid 缓存的 `sessions_`（`ControlClientAgentIO` + channel 对）；`controlIoFor` 先问 `resolver_`（`:421`）没有就 `createController`（`:424`）；`cmdUiSwitchSession`（`commands_session.cpp:572`）发 `WireSwitchSession` |
| 客户端端点 | `TUIClientAgentIO`、`StdIOClientAgentIO`、`ControlClientAgentIO`、`FfiClientAgentIO` | 一个 `transport_`；TUI 的 `switchToSession`（`agent_tui.cpp:1914`）发 `WireSwitchSession`（`:1957`）；`followServerSession`（`:3050`）跟着服务端 Sync 里的 `sessionId` 切本地状态 |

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

## 3. 方案

### 3.1 目标结构

把“连接”和“会话运行时”拆成两层，连接归 agent，会话运行时按 sessionId 按需创建：

```
client-io (TUI / CLI / 控制面 / FFI / 插件驱动通道)
    │  一条 transport（WS 或进程内 channel），连接周期 = 进程周期
    ▼
AgentEndpoint（服务端，每 agent 一个，跑在 agent io 线程）
    ├─ 连接表：transport → ConnectionState{role(Ui/Control), capabilities, language,
    │           historyTail, broadcastWatch, hostTools, focusSessions}
    ├─ 路由 onPeerMessage(msg, sender)
    │    - agent 级：hello / 会话列表 / 改名 / 模型列表与增删 / 权限状态 /
    │      目录 / 插件事件 / host tool 注册 / 后台任务 / 关注会话切换
    │    - 会话级：按 msg.sessionId 找或建 SessionRuntime 后转发
    ├─ 出站：只发给关注该会话的连接，或指定连接；agent 级变化广播给所有连接
    └─ 每 agent 一份：权限中间件状态、模型注册表、插件事件订阅、host tool 表、后台任务统计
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

### 3.2 连接粒度：agent 级还是 AgentHost 级

| 比较项 | agent 级：每个 `AgentContext` 一个端点 | AgentHost 级：进程一个端点 |
|---|---|---|
| 现有数据归属 | 一致：会话表、会话总线、中间件、权限中间件、`controlPlane` 都在 `AgentContext` | 不一致：Host 只有插件管理器、模型注册表、后台任务管理器 |
| 客户端看到的会话列表 | 就是本 agent 的会话存储 | 要区分多个根 agent，线消息要加 agent 标识 |
| 子代理（AgentNode） | 有独立 `AgentContext`，不需要外部连接（跑完回收） | Host 能列出所有 agent，但对客户端是多余的 |
| 插件安装/卸载/挂载（进程级动作） | 端点用 `agentContext->host` 拿到共享 `PluginManager`，可以处理；挂载到某个 agent 本来就是 agent 级操作 | 这是这类动作最自然的位置，但要先解决 agent 寻址 |
| 现有入口 | `AgentServer(agent, cfg)` 本来就是每 agent 一个 | 现在没有“一个进程对外服务多个根 agent”的需求 |

结论：**连接建在 agent 级**（每个 `AgentContext` 一个端点）。Host 级的能力（插件管理器、模型注册表、后台任务）
通过 `agentContext->host` 访问，动作由该 agent 的端点受理。以后真需要一个进程服务多个根 agent，在 hello 里加
agent 标识、把连接分给对应端点即可，端点内部结构不变。

### 3.3 连接怎么选会话：关注（focus）

- `WireHello` 不再带 `sessionId`（保留 token、协议版本、能力、语言）。握手完成后连接没有会话，仍可收 agent 级
  消息与会话列表。`WireHelloAck.sessionId` 同时取消。
- 新增 `WireSessionFocus{sessionId, lastSeq, afterViewSeq, historyTail}`，同时替代 `WireSwitchSession` 与现在
  “靠 hello 做首次同步”的流程：服务端把这条连接记进该会话的关注集合，给这条连接回一份
  `WireSyncPayload{sessionId}`（尾窗按该连接声明值，或按服务端默认值）+ `WireModelInfo` + `WireContextStats`
  + 队列快照（对端声明 `kCapQueueSnapshot` 时），会话上尚未解决的中断询问也补发。
- 服务端把会话产生的消息只发给关注它的连接；agent 级消息（插件数据、权限状态、后台任务、模型列表）发给所有
  连接。多个客户端可以各自看不同会话，也可以同时看同一个会话，上一轮做的 1:N 转发保留在这套关注集合上。
- 取消关注：连接断开时清掉；客户端换会话时再发一次新的 focus，服务端把旧会话从关注集合里去掉。
- `switchSession` 式的“切换暂存”（`stashWhileSwitching` 等）整套删除：focus 之后，请求照常按 `sessionId`
  路由到对应的 `SessionRuntime`，不需要等“绑定提交”。

### 3.4 消息归属

**agent 级（端点处理）**

`WireHello`、`WireListSessions`、`WireRenameSession`、`WireListDir`、`WireGetModel` 里的模型列表部分、
`WireAddModel` / `WireRemoveModel`（模型配置在 agent 层；请求带 `sessionId` 时再让该会话切到新模型）、
`WireGetPermissionState` / `WireSetFullAuth` / `WirePermissionState`、`WireBroadcastWatch`、
`WireHostToolRegister` / `WireHostToolUnregister` / `WireHostToolResult`、`WirePluginData` / `WirePluginDataUp`、
`WireLog`、`WireGetAppendComponentInfo`（MCP / Skill / Memory 清单；如果确认它随会话变化，改为会话级）。

**会话级（`SessionRuntime` 处理）**

`WireUserInput`、`WireCancel`、`WireInterruptAndRunNext`、`WireClearMessageQueue`、`WireRemoveQueueItem`、
`WireSelectModel`、`WireGetModel` 的当前模型部分、`WireGetViewMessages`、`WireGetContext`、
`WireCompactContext`、`WireInterruptResponse`（补 `sessionId`，或由端点按中断 id 反查会话）、
`WireMessageQueueUpdate`、`WireSyncPayload`、`WireDelta`、`WireTurnResult`、`WireContextStats`。

**出站消息要补 `sessionId`**：`WireDelta`、`WireContextStats`、`WireModelInfo`、`WireContextMessages`、
`WireAppendComponentInfo`（若归会话）；上行补 `WireInterruptResponse`。删 `WireSwitchSession`，删
`WireHello.sessionId`。

**以后插件动作的位置**（这次只设计位置，不实现）：`WirePluginList` / `WirePluginInstall` /
`WirePluginUninstall` / `WirePluginMount` / `WirePluginUnmount` 一类消息在端点层处理，动作作用于
`agentContext->host` 上的 `PluginManager`；插件集合变化广播给所有连接；挂载/卸载作用于本 agent。连接本身已经是
agent 级的，不需要再考虑“挂到哪个会话控制器上”。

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
| 本地 TUI / stdio | `AgentSessionRuntime` 改为“建 agent 端点 + 一条进程内 channel 连接 + 客户端端点”；不再 per-session 建 `serverIO_`；切会话只发 focus；控制面 resolver 删除，控制面直接连端点的控制连接 |
| TUI（本地与远端） | `switchToSession` 只发 `WireSessionFocus`，不重连、不重设 `transport`；`followServerSession` 与“重连时换 sessionId”的逻辑删除；重连的 hello 不带会话 |
| 控制面 | `ControlPlane` 去掉按 sid 建 `ControlClientAgentIO` + channel 对 + `createController` / `ownControllers_` / resolver；改为一条到端点的控制连接，命令用 `sessionId` 参数寻址；`ui.switch` 重写或删除 |
| FFI | `FfiClientAgentIO` 经一条进程内连接接端点（或直接持会话句柄，二选一，见 §7） |
| 插件驱动通道 | `PluginChannelAgentIO` 同样接端点的一条连接 |

### 3.7 这样做得到什么

- **换会话不换连接**：连接上的状态（广播订阅、host tool 注册、控制面角色、历史尾窗）一次建立一直有效。
  `controllers_` 的 key 过期、同一会话两个控制器、接收循环归属、每连接状态迁移、切换暂存这一整类问题从结构上
  不再存在。
- **agent 级动作有合适的位置**：模型增删、权限状态、插件事件、客户端工具注册、后台任务、会话列表，以及以后
  的插件安装/卸载/挂载，都挂在端点；不会随会话数翻倍。
- **本地模式与控制面用同一套**：`AgentSessionRuntime` 不再绑死一个会话，控制面不再为每个会话造一个客户端
  端点和可能重复的控制器。
- **多端语义清楚**：每个连接自己选会话，也可以有多个连接看同一个会话。旧的“一端切换、其它端跟着切”是
  “按控制器切换”带来的行为，重构后不再出现。

### 3.8 实施顺序（草案）

1. **协议定稿**：线消息结构（新增 `WireSessionFocus`、补 `sessionId` 的消息、删 `WireSwitchSession` 与
   `WireHello.sessionId`）、`WireProtocol::kVersion` 与 `kMinVersion` 升到 6、能力常量增删；重新生成
   `agent/schema/wire-schema.json` 与 `docs/zh-cn/design/wire-protocol-fields.md`；改 `test_wire_schema` 示例。
2. **拆会话运行时**：从 `SessionServerAgentIO` 拆出 `SessionRuntime` 与 `SessionIOAdapter`；这一步只改内部结构，
   行为不变，用现有测试确认。
3. **agent 端点**：`AgentEndpoint`（连接表、路由、广播、host tool / broadcast watch / 权限 / 插件事件 / 模型
   配置）；`AgentServer::serveTransport` 改接端点；删 `controllers_` / `getOrCreateController`。
4. **客户端与运行形态**：TUI 改 `WireSessionFocus`、删 `followServerSession`；`AgentSessionRuntime` 改为
   端点 + 单连接；`ControlPlane` 改单连接；FFI / 插件通道适配。
5. **清理与验证**：删 `switchSession` / `stashWhileSwitching` / `WireSwitchSession`，重写受影响的测试与文档
   （`docs/zh-cn/design/index.md` 远程通信一节、`control-plane.md`、`plugins.md`、`ffi.md` 与英文对应章节）。

## 4. 边界与兼容

- **不做向后兼容**：协议版本升到 6 并把 `kMinVersion` 设为 6，旧客户端/旧服务端在握手时被明确拒绝
  （`WireProtocol::checkVersion`）。不保留 hello 带 sessionId 的旧路径，避免同时维护两条。
- **持久化的数据不受影响**：会话输入记录（`SessionStore::addSessionInput`、`listSessionInputs` 等）本来就按
  `sessionId` 存；改的是 `SessionRuntime` 用自己持有的 `sessionId`，不涉及表结构。会话历史、展示历史同样不变。
- **FFI 与 Dart 绑定**：`agent/ffi/dart/ffigen.yaml` 与示例、`docs/zh-cn/design/ffi.md` 若有按会话建连接的
  描述需要同步；对外导出的 33 个符号不因此增减，除非 §7 第 5 题选择“FFI 直连会话句柄”。
- **控制面 HTTP 接口**：`ui.switch` 若删除或改语义，要同步 `docs/zh-cn/design/control-plane.md` 与测试。
- **不做**：插件安装/卸载/挂载的实现（只在协议与端点层留位置）；`agent/third_party` 内不改。

## 5. 验证

- 构建：`agent/script/windows_debug_build.bat --quick`（开发中）、提交前完整构建；插件不涉及可跳过插件构建。
- 测试（先 `--log-level warn`）：`remote_agent`、`session_admin`、`tui_settings`、`session_runtime`、
  `session_sync`、控制面的 `control_identity` / `control_info` / `control_uri` / `control_mcp`、
  `wire_schema`、`wire_roundtrip`、`ffi_c_api`、`jsonl_mode`、`boundaries`、`config_keys`，最后全量
  `agentxx_test`。
- 需要新写的用例：一个连接先后关注两个会话（不重连）、两个连接看不同会话互不干扰、两个连接看同一会话都
  收到广播、连接断开后会话运行不受影响、focus 后请求正常路由（不再需要暂存）、`WireHello` 不带 sessionId 的
  握手与拒绝旧版本。
- 生成物：`AGENTXX_UPDATE_WIRE_SCHEMA=1` 重新生成 `wire-schema.json` 与 `wire-protocol-fields.md`，确认
  `wire_schema` 通过。

## 6. 风险

1. **改动范围大**：`SessionServerAgentIO` 4135 行要按 2.2 拆开，握手、同步、中断、队列、模型、改名、权限、
   插件事件、host tool 都要重新归类。
2. **并发与所有权**：端点与各 `SessionRuntime` 同在 agent io 线程，不需要锁；但要理清
   `shared_ptr` 的持有关系与析构顺序（asio 对象须在 io_context 之前析构，见
   `docs/zh-cn/design/implementation-notes.md` §5）。
3. **广播范围**：只给关注该会话的连接推会话消息时，后台任务完成、其它会话标题变化这类不属于当前会话的通知
   走 agent 级事件。同一连接是否允许同时关注多个会话要先定（§7 第 2 题）。
4. **Host 能力经弱引用**：插件管理器在 Host 上，端点通过 `agentContext->host.lock()` 拿；要覆盖 Host 为空
   （纯 agent 单测）时的降级行为。
5. **测试与文档面积大**：`remote_agent`、`session_admin`、`tui_settings`、`session_runtime`、`control_*`、
   `ffi_c_api`、`jsonl_mode` 都要改；设计文档要同步中英文两份。
6. **回滚**：建议每步单独提交；第 5 步删除旧代码之后回滚成本最高，之前都可以回退到“老路径还在”的状态。

## 7. 待确认问题

1. 连接粒度定 **agent 级**（推荐）还是坚持 **AgentHost 级**？
2. 一个连接是否允许同时关注多个会话？还是只允许一个焦点会话，非焦点通知走 agent 级事件？
3. “一端切会话、其它端跟着切”的旧语义是否明确放弃（各端各自选会话）？
4. 插件安装/卸载/挂载是这次一起设计消息，还是只在端点层留位置、留给后续任务？
5. FFI 和插件通道：走端点连接（统一）还是保留直连 `SessionRuntime` 的路径（少一层 wire）？
