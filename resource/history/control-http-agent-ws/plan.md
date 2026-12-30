# 计划：控制面 HTTP 服务提供 `/agent` WS 入口，删除 AgentServer

## 1. 背景

现在一个进程里的 HTTP 监听有两个所有者：

- `server` 形态由 `AgentServer` 建一个 `utilxx::HttpServer`，自己装 `/agent` WS 路由，控制面的路由经
  `ControlPlane::attachHttpServer` 挂到它上面；
- `tui` / `stdio` 形态由 `ControlHttp` 自建一个 `HttpServer`，只装控制面路由，没有 `/agent`；
- `jsonl` 与 `ffi` 不监听 HTTP（`ffi` 的控制面 `enableHttp=false`）。

结果是 `tui` 模式不能被远程 TUI / stdio 经 `/agent` 连接，而 `/agent` 的握手鉴权、WS 传输与
日志转发都只在 `AgentServer` 里。控制面本来就有一张命令表、一个 host 端点和一份会话运行时；
`/agent` 只是同一个 `HostEndpoint` 上的一条普通连接，不需要单独的服务对象。

本次要做的事：

- 删掉 `AgentServer`，控制面 HTTP 服务成为进程唯一的 HTTP 服务；
- `/agent` WS 路由随着控制面 HTTP 一起打开，`tui` / `stdio` 也支持远程连接；
- 同时修掉三处现有问题：两处各自生成密码、`AgentServer` 构造改端点配置、插件通道的运行壳改
  控制面默认会话；
- `jsonl` 保持现状：不创建控制面，`jsonl_mode.cpp` 不改。

## 2. 现状调查

### 2.1 服务端组件关系

**(1) `AgentHost`**（`agent/lib/include/agentxx/agent/agent_host.h`）

- 进程内的 agent 节点容器：根表 `roots_`、插件管理器、待处理中断表、会话占用登记等。
- `endpoint()` 首次访问时按 `endpointConfig_`（或默认 `EndpointConfig`）创建唯一的 `HostEndpoint`
  （`agent_host.cpp` `AgentHost::endpoint`）；`setEndpointConfig` 会更新已有端点与之后新建的端点。
- `setControlPlane` / `controlPlane()` 挂控制面。

**(2) `HostEndpoint`**（`host_endpoint.h` / `host_endpoint.cpp`）—— server 端连接端点

- 每个 `AgentHost` 一个，跑在 host io 线程，不加锁；它是 1:N 的，连接不是独立对象。
- 成员：
  - `connections_`（`ConnectionTable`：每条 transport 的角色 Ui/Control、capabilities、握手状态、
    interruptTimeout / deltaBufferCap 覆盖、host tool 名表）；
  - `focuses_`（`FocusTable`：每条连接关注了哪些 `(agentId, sessionId)` 与 `historyTail`）；
  - `broadcastWatch_`（`BroadcastWatchTable`）、`fanout_`（`SessionEventFanout`：应答只回发起连接，
    会话发布按关注集合分发，广播发布给全部已握手的存活连接，同时通知会话事件观察者）；
  - `agents_`（`agentId` → `AgentEndpoint`）。
- `serveTransport(transport, ServeOptions)`：登记连接 → 处理 `firstMessage`（如有）→ 循环
  `transport->recv()` 与 `dispatchMessage` → 连接断开后 `onDisconnect`（清关注、广播订阅与 host
  tool 登记；没有存活的界面连接时通知各根的会话运行时）。
- `handleHello` 按连接记 capabilities、做协议版本检查并回 `WireHelloAck`；握手之前只接受
  `WireHello`。握手是端点做的，入口层不做。
- `submitLocalMessage` 供没有连接的直接调用形态投递 wire 消息。

**(3) `AgentEndpoint`**（每个根 `agentId` 一个）

- 持有 `AgentSessionDirectory sessions_`（按 `sessionId` 取/建/停 `SessionRuntime`）、
  `AgentModelPermissions`、`AgentHostToolBridge`，订阅根总线事件；处理 agent 级消息（会话列表、
  重命名、模型增删、权限设置、组件清单、插件数据上行、host tool 注册等）。
- 会话级消息按 `(agentId, sessionId)` 交给 `SessionRuntime`。

**(4) `SessionRuntime`**（每个 `(agentId, sessionId)` 一个，按需创建）

- 持有一个会话的全部运行状态：`SessionInbox inbox_`（消息队列、队列状态、collect 合并窗口）、
  `DeltaReplayBuffer deltaBuffer_`、`InterruptBroker interruptBroker_`、`GraceTimer graceTimer_`、
  `InputLedger ledger_`、受检订阅模块 `SubscriberModule subscriberModule_`（每条关注连接一条
  记录），以及本机直接调用的等待表与轮次等待者。
- `run()`：订阅会话事件、预热会话，循环取队列条目，经
  `agent->runTurnAsync(sessionId, text, ioAdapter(), ...)`（或 `resumeInterruptedTurnAsync`）跑一轮，
  发布 `turn_result`。
- 连接发来的会话请求（`handleUserInput` / `handleCancel` / `handleSelectModel` /
  `handleGetViewMessages` 等）由 `AgentEndpoint` 转进来，应答按发起连接（`sender` transport）回。
- 发布走 `publish` → `AgentEndpoint` → `HostEndpoint::publishSession` → `SessionEventFanout` 发给
  所有关注者。
- 给控制面命令提供直接服务方法（`submitUserInput`、`waitTurnResult`、`compactContext`、
  `contextMessages`、`contextStatsSnapshot`、`queueUpdateSnapshot`、`cancelTurn`、
  `interruptAndRunNext`、`clearMessageQueue`、`removeQueueItem`、`lastAssistantText`、
  `pendingInterrupts`、`respondInterrupt`、`selectModel`），不建连接，也不走 wire 协议。

**(5) `SessionIOAdapter`**（`host_endpoint.h` / `session_endpoint.cpp`）

- `SessionRuntime::ioAdapter()` 持有，一对一属于 `SessionRuntime`，交给 `BaseAgent::runTurnAsync`
  当作这一轮的 io 口。
- `sendToPeer(WireMessage)`：补上 `(agentId, sessionId)` 后调 `SessionRuntime::publishFromSession`，
  写入 delta 重放缓冲并发布给所有关注连接，不是发给某一条连接。
- `handleInterrupt(...)` → `SessionRuntime::handleInterrupt(...)`，等待界面连接回
  `WireInterruptResponse`；`interruptTimeout()` 取会话运行时配置。
- `getInput()` 返回 nullopt（输入由 `SessionRuntime` 的队列驱动，不从 io 拉取）；
  `onViewMessagesReplaced()` 触发向所有关注者重推同步。
- 因为一对一会话，所有连接共用同一个 adapter。

**(6) `LocalHostRuntime`**（`local_host_runtime.h` / `local_host_runtime.cpp`）

- 同进程 client 端点与 agent 的启动、收尾壳，不持有连接表，也不处理 wire 协议。
- 构造：有 clientIO 时用 `ChannelAgentIOTransport::makePair` 建一对进程内 transport，client 侧
  注入 clientIO，server 侧暂存到 `serverTransport_`。
- `start()`：client 侧起接收循环并发出 `WireHello` 与
  `requestSessionFocus(cfg_.sessionId, cfg_.historyTail, cfg_.language, ...)`；agent 侧起 `runMain()`。
- `runMain()`：创建或复用 `AgentHost` → 加载插件 → `agent->init()` → `host->attachRoot(agent)` →
  设 `EndpointConfig` 并取 `endpoint_ = host->endpoint()` → 为 server 侧 transport 起
  `endpoint->serveTransport(transport, options)`（一条连接）→ `onServerReady` → 设控制面默认会话并
  `plane->start()` → 可选拉取组件清单 → `clientIO->onServerReady()`；随后等 `stopChannel_`，停控制面、
  `endpoint->shutdownSession(agentId_, sessionId)`、插件收尾、通知 client 并关闭 transport。
- 使用者：`tui` / `stdio`（`mode_runners.cpp` `setupLocalUnifiedDirect`）、`ffi`
  （`ffi_runtime.cpp`）、插件通道（`plugin_manager_runtime.cpp` `runtimeStartChannel`，传同一个
  host，`skipInit=true`）。

**(7) 传输与客户端端点**

- `ChannelAgentIOTransport`（进程内直接传 `WireMessage` 对象）、`WsAgentIOTransport`（WebSocket
  JSON 帧，服务端侧由 `utilxx::wrapAcceptedWs` 包装已 accept 的 WS 流）、
  `JsonlAgentIOTransport`（stdin/stdout 一行一条 JSON）。
- 客户端端点：`TUIClientAgentIO` / `StdIOClientAgentIO`（用 Channel 或 WS）、`FfiClientAgentIO`、
  `PluginChannelAgentIO`（都是 `EmbeddedClientAgentIO` 子类）。

**(8) 控制面**（`control_plane.*`、`control_http.*`、`control_routes.cpp`）

- `ControlPlane::start()`：`http_.start(...)`（`enableHttp` 时）→ 写注册文件端口 → 开发现 →
  订阅会话事件观察者（`host_->endpoint()->addSessionEventObserver`）。
- 控制面命令直接调 host / agent / session 的服务方法，不建连接；`/cli/stream` 经上面的观察者收到
  所有会话推送。

**数据路径**（本地与远程相同）：

```
client 端点 → transport → HostEndpoint::serveTransport → dispatchMessage
  → AgentEndpoint::routeSessionMessage → SessionRuntime::handleUserInput → SessionInbox
  → 驱动循环 runTurnAsync(sessionId, text, SessionIOAdapter)
  → SessionIOAdapter::sendToPeer → SessionRuntime::publishFromSession
  → HostEndpoint::publishSession → SessionEventFanout → 每条关注连接的 transport → client 端点 onPeerMessage
```

### 2.2 各形态当前接线

| 形态 | HTTP 服务 | AgentServer | 连到 HostEndpoint 的方式 | ControlPlane |
|---|---|---|---|---|
| `tui` / `stdio` | `ControlHttp` 自建（随机端口，`--port` 可指定） | 无 | `LocalHostRuntime` 的 Channel 对，一条连接 | 有，`LocalHostRuntime::runMain` 里启动 |
| `server` | `AgentServer::http_`（默认 7007） | 有 | `/agent` WS → `AgentServer::serveTransport` | 有，`attachHttpServer` 挂到 AgentServer 的 server 上 |
| `jsonl` | 无 | 无 | `JsonlAgentIOTransport` 直接交 `endpoint->serveTransport` | 无 |
| `ffi` | 无（`enableHttp=false`） | 无 | `LocalHostRuntime` 的 Channel 对（`FfiClientAgentIO`） | 有，不监听 |
| 插件通道 | 跟随宿主 | 无 | 每个通道一个 `LocalHostRuntime`（同一个 host，`skipInit=true`）→ 同一 `HostEndpoint` 再加一条 Channel 连接 | 复用宿主 |
| 远程 TUI/stdio（`--agent`） | 客户端自身无 | — | `WsAgentIOTransport` 连对方 `/agent` | 无 |

插件通道（`plugin_manager_runtime.cpp` `PluginManager::runtimeStartChannel`）设置的 `LocalHostRuntime::Config`：
`host` 传宿主容器、`skipInit=true`、`loadPluginsInHost=false`、`forwardInitProgress=false`、
`deltaBufferCap=0`、`initialSyncTailCount=0`、`autoRequestComponents=false`。它同时会走到
`runMain()` 里的 `host_->setEndpointConfig(...)` 与 `plane->setDefaultSessionId(...)` + `plane->start()`。

### 2.3 AgentServer 现有职责（`agent/io/agent_server.h` / `agent_server.cpp`）

1. 构造：`host_->setEndpointConfig(EndpointConfig{...})`，字段取 `Config` 的 interruptTimeout /
   stopWhenAllClientsDisconnected / gracePeriod / deltaBufferCap / initialSyncTailCount，默认值与
   `EndpointConfig` 自己的默认值相同（0 / false / 30s / 4096 / 0）；`password` 为空且
   `autoGenerateToken` 时调用 `generateToken()` 生成并写日志。
2. `start(ex)`：按 `Config::http` 新建 `utilxx::HttpServer`，`enableWebSocket("/agent", handleWs)`，
   `startAsync(ex)`，`XX_OUT("[agent_server] ... password=..., public=...")`，`syncRuntimeEndpoint()`
   写注册文件端口。
3. `handleWs(ws)`：取 socket 对端地址作为 `peer`，`utilxx::wrapAcceptedWs(ex, ws)`，建
   `WsAgentIOTransport`，调 `serveTransport(transport, peer)`。
4. `serveTransport(transport, peer)`：`transport->connect(dummyHello)` → `recv()` 取第一帧，必须是
   `WireHello` 否则返回；`peer` 非空且 `!isLocalPeer(peer)` 时，`!agentServerPublic` 回
   `WireHelloAck{ok=false, error="not_public: /agent only accepts local connections (set
   server.agentServer.public: true to allow remote)"}` 并返回，密码非空且 token 不同回
   `WireHelloAck{ok=false, error="not_authorized: wrong password"}` 并返回；挂 `TransportLogSink`
   （把服务端日志作为 `WireLog` 发给这条连接）；用
   `HostEndpoint::ServeOptions{role=Ui, interruptTimeout, deltaBufferCap, firstMessage=*msg}` 调
   `host_->endpoint()->serveTransport(...)`；返回时移除日志 sink。
5. `stop()` 停 HTTP、`port()`、`httpServer()`、`syncRuntimeEndpoint()`、线程 id 校验
   （`bindIoThread` / `assertIoThread`）。

除自身外的引用点：

- `agent/client/main.cpp`：include、`runServerMode` 的 `srvCfg` / `server` / `attachHttpServer` /
  信号处理里的 `server->stop()`；
- `agent/client/src/mode_runners.cpp`：仅 include，未使用；
- `agent/test/core/test_remote_agent.cpp`：include、`test_agent_server_multi_client`、几处注释；
- 注释提到 AgentServer：`agent/io/ws_io_transport.h`、`ws_io_transport.cpp`、`agent_io.cpp`；
- 文档：`docs/zh-cn/design/index.md`、`control-plane.md`、`events.md`，`docs/en/design/index.md`。

### 2.4 相关文件与函数（改动入口）

| 文件 | 函数 / 位置 | 现状与本次改动 |
|---|---|---|
| `agent/client/main.cpp` | `resolveServerPassword` | 解析控制面密码，配置为空时随机生成并写日志 |
| | `setupControlPlane` | 建 `ControlPlane::Config`；本次多传 `agentServerPublic` |
| | `setupLocalRuntimeShell` | tui/stdio 公共创建；本次传 `yamlCfg.server.agentPublic` |
| | `runServerMode` | 现由 `AgentServer` 建监听并 `attachHttpServer`；本次改为 `controlPlane->start()` / `stop()` |
| `agent/lib/src/control/control_plane.cpp` | `attachHttpServer`（删除）、`start`、`stop` | 统一由控制面拥有 HTTP 监听 |
| `agent/lib/include/agentxx/control/control_plane.h` | `Config`、`attachHttpServer` | `Config` 增加 `agentServerPublic`，去掉 `attachHttpServer` |
| `agent/lib/src/control/control_http.cpp` | `attach`（删除）、`start`、`port` | 只保留自建 `HttpServer` 路径 |
| `agent/lib/src/control/control_routes.cpp` | `installControlRoutes` | 同时安装控制面路由与 `/agent` WS 路由 |
| `agent/lib/src/control/info.cpp` | `makeInfoInputs` | `/agent` 不再只在 `mode == "server"` 时列入 `endpoints` |
| `agent/lib/src/agent/local_host_runtime.cpp` | `runMain` | 只有 `primaryRuntime` 设端点配置、默认会话、启动并停止控制面 |
| `agent/lib/include/agentxx/agent/local_host_runtime.h` | `Config` | 增加 `primaryRuntime = true` |
| `agent/lib/src/plugin/plugin_manager_runtime.cpp` | `PluginManager::runtimeStartChannel` | 通道运行壳设 `primaryRuntime=false`、`historyTail=0` |
| `agent/lib/include/agentxx/agent/io/agent_server.h`、`src/agent/io/agent_server.cpp` | 全部 | 删除，职责按 §3.1 迁移 |
| `agent/client/src/mode_runners.cpp` | include | 删除未使用的 `agent_server.h` |
| `agent/test/core/test_remote_agent.cpp` | `test_agent_server_multi_client` 等 | 改为直接调 `HostEndpoint::serveTransport`，补 `/agent` WS 与鉴权用例 |
| `agent/test/core/test_control_info.cpp` | `makeInfoInputs` 用例 | tui 也含 `/agent` |

### 2.5 本次同时修的现有问题

1. **密码两处各自生成**：`runServerMode` 给 `AgentServer` 传 `in.agentPassword`（为空时 AgentServer
   自己生成一枚并打印），控制面又经 `resolveServerPassword(in.agentPassword, in.yaml())`（为空时
   再生成一枚并打印）。同一个进程出现两枚密码。
2. **`AgentServer` 构造改端点配置**：它和 `LocalHostRuntime::runMain` 都会调
   `host_->setEndpointConfig(...)`；插件通道每次建通道又把 host 端点配置改回
   `initialSyncTailCount=0`，会覆盖 TUI 主运行壳设置的 `initialSyncTailCount=100`（影响之后新建
   `SessionRuntime` 的默认尾窗）。删掉 AgentServer 后 server 形态改用 `EndpointConfig` 默认值，数值
   与原来显式设置的完全相同。
3. **插件通道的运行壳改控制面默认会话、关通道会停控制面**：`LocalHostRuntime::runMain` 无条件
   执行 `plane->setDefaultSessionId(cfg_.sessionId)` 与 `plane->start()`；插件通道走同一段代码，会把
   控制面的默认会话改成通道的（`app.info` 的 `defaultSession` 以及不带 sessionId 的命令目标跟着变）。
   同一个 `runMain` 在等关闭之后还会调 `plane->stop()`，关闭任意一个插件通道都会把宿主的控制面
   HTTP 服务停掉。
4. **路由安装位置**：`ControlPlane::attachHttpServer` 注释要求"服务开始接受请求之前调用"，
   `runServerMode` 实际在 `server->start()`（已经 `startAsync`）之后才挂控制面路由。同一 io 线程
   尚未让出执行权所以没出问题，合并后改为先装路由再 `startAsync`。
5. **`/info.endpoints` 的 `/agent`**：`info.cpp` `makeInfoInputs` 只在 `mode == "server"` 时把
   `/agent` 放进 `endpoints`；合并后 tui/stdio 也提供 `/agent`，需要一并改。

### 2.6 多连接与共享会话（本次改动的依据）

- **server 侧没有“每条连接一个 server-io 对象”**。进程里只有一个 `HostEndpoint`（`host->endpoint()`），
  每条连接只是 `ConnectionTable` 里的一条 `ConnectionState` 加 `transport`；会话侧的 server io 是按
  `(agentId, sessionId)` 共享的 `SessionRuntime` 与它的 `SessionIOAdapter`。
- 因此 TUI 的进程内 Channel 连接和 `/agent` WS 连接都会调同一个 `HostEndpoint::serveTransport`，
  各自一条连接，可以同时 `session_focus` 同一个 `sessionId`；`handleSessionFocus` 的
  `ep->getOrCreateSession(req.sessionId)` 返回同一个 `SessionRuntime`，新连接按自己的
  `historyTail` 收到一份 `sendFocusState`（同步、模型、上下文统计、队列、待处理中断），之后所有
  delta / turn_result / context_stats 经 `HostEndpoint::publishSession` 发给全部关注连接；带 `reqId`
  的应答只回发起连接。
- 已有先例：插件通道每个通道建一个 `LocalHostRuntime`（`cfg.host` 传宿主容器、`skipInit=true`），
  各自在同一个 `HostEndpoint` 上多挂一条 Channel 连接，和主界面的连接并存。
- 与多连接相关的判断：
  - 角色都是 `ClientRole::Ui`，`hasAliveUiConnection` 因 TUI 本地连接一直在而为 true，
    `stopWhenAllClientsDisconnected`（TUI 默认关闭）不会因远端断开触发；
  - 慢连接只让 `publishSession` 返回 false（发送队列满返回 `QueueFull`），不阻塞其它连接；
  - 远端连接会收到全部广播（`publishAll`：模型列表、权限状态等），与 server 形态的多客户端行为相同；
  - 远程客户端要加入 TUI 主会话需要知道它的 `sessionId`：`app.info` 的 `defaultSession`
    （`LocalHostRuntime` 把控制面默认会话设成它）或 `session.list` 的 `current` 标记。

## 3. 方案

### 3.1 第一步：新增 `/agent` WS 路由（`control/agent_ws.*`）

新建 `agent/lib/include/agentxx/control/agent_ws.h` 与 `agent/lib/src/control/agent_ws.cpp`：

```cpp
namespace agentxx {
namespace control {

/// 在 HTTP 服务上安装 `/agent` WebSocket 路由
void installAgentWsRoute(ControlPlane& plane, utilxx::HttpServer& server);

/// 在一条已建立的 WS 传输上服务一个 `/agent` 连接
/// - 先读第一帧 `WireHello`；非本机来源检查 `agentServerPublic` 与 `password`
/// - `peer` 为空表示进程内来源，不做密码检查
/// - 返回给测试使用
asio::awaitable<void> serveAgentWsConnection(
    ControlPlane&                                plane,
    std::shared_ptr<agent::AgentIOTransportBase> transport,
    std::string_view                             peer
);

} // namespace control
} // namespace agentxx
```

- `installAgentWsRoute`：`server.enableWebSocket(std::string{kRouteAgent}, handler)`。handler 与旧的
  `AgentServer::handleWs` 相同：取 socket 对端地址作 `peer`，`utilxx::wrapAcceptedWs(ex, ...)`，
  新建 `WsAgentIOTransport(ex, client, WsAgentIOTransport::Config{})`，然后
  `co_await serveAgentWsConnection(plane, transport, peer)`。handler 持 `ControlPlane` 的弱引用，
  锁不到就返回。
- `serveAgentWsConnection` 照搬旧 `AgentServer::serveTransport` 的步骤与错误文案：
  1. `transport->connect(dummyHello)` 失败返回；`recv()` 取第一帧，非 `WireHello` 返回；
  2. `peer` 非空且 `!isLocalPeer(peer)` 时：
     - `!plane.config().agentServerPublic` → 回 `WireHelloAck{ok=false, error="not_public: ..."}` 返回；
     - `plane.config().password.empty() || hello->token != plane.config().password` → 回
       `WireHelloAck{ok=false, error="not_authorized: wrong password"}` 返回。密码为空时也拒绝，避免
       打开 `public` 又没有密码时放行任意连接；
  3. 挂 `TransportLogSink`（从 `agent_server.cpp` 迁来，只对 WS 连接挂，进程内 Channel 不挂）；
  4. `auto host = plane.host();` 为空返回；`HostEndpoint::ServeOptions options; options.role =
     ClientRole::Ui; options.firstMessage = std::move(*msg);` 调
     `host->endpoint()->serveTransport(transport, options)`；返回前移除日志 sink。
- 不显式设置 `interruptTimeout` / `deltaBufferCap`：`ServeOptions` 默认用端点配置，端点默认值与旧
  AgentServer 显式传入的值相同。
- HTTP 服务用 `startAsync(ControlPlane::executor())`，处理器就在 agent io 线程上，与
  `HostEndpoint::serveTransport` 要求的线程一致，不需要旧 AgentServer 的线程 id 校验。

验证：编译通过；行为在 3.5 的测试里覆盖。

### 3.2 第二步：控制面 HTTP 服务成为唯一 HTTP 服务

- `control/control_routes.cpp` 的 `installControlRoutes`：除 SSE 路由与兜底处理器之外，调用
  `installAgentWsRoute(plane, server)`。这样 `enableHttp=true` 的控制面（tui/stdio/server）都带
  `/agent` WS 路由；`enableHttp=false`（ffi、测试里的无 HTTP 控制面）不监听、也没有路由。
- `control/control_http.h` / `.cpp`：
  - 删除 `attach(utilxx::HttpServer&)` 与成员 `externalHttp_`；
  - `start` 保持：建 `HttpServer`（沿用现有设置 `ioThreads=1`、`accessLogEnabled=false`）→
    `installControlRoutes` → `startAsync`；
  - `port()` 只查 `http_`；
  - 注释改成"控制面 HTTP 服务同时提供控制面路由与 `/agent` WS 路由"。
- `control/control_plane.h` / `.cpp`：
  - `Config` 增加 `bool agentServerPublic = false;`：`/agent` 是否允许非本机连接，取配置
    `server.agentServer.public`；`/agent` 的密码就是 `Config::password`；
  - 删除 `attachHttpServer` 与其实现；
  - `ControlPlane::start()` 顺序不变（`http_.start` → `setHttpEndpoint` → 日志 → 发现 → 限流清理 →
    订阅会话事件）；
  - 头文件顶部说明更新。
- HTTP 访问日志：`ControlHttp` 一直设 `accessLogEnabled=false`，旧 `AgentServer::Config::http`
  默认是 `true`，合并后一切 HTTP 形态统一为关闭；在 work.md 里记一条行为差异。

### 3.3 第三步：`server` 形态改由控制面监听，`tui` / `stdio` 传 `agentPublic`

`agent/client/main.cpp`：

- 删除 `#include "agentxx/agent/io/agent_server.h"`。
- `setupControlPlane(...)` 增加参数 `bool agentServerPublic`，赋给 `cfg.agentServerPublic`：
  - `setupLocalRuntimeShell` 传 `yamlCfg.server.agentPublic`；
  - `runServerMode` 传 `in.yaml().server.agentPublic`。
- `runServerMode`：
  - 删除 `AgentServer::Config srvCfg` 与 `server` 对象；`listenHost` / `listenPort` 照旧（host 取
    `--host` 或 `server.host`，端口取 `--port` 或 `kServerDefaultPort` 7007）；
  - `setupControlPlane(host, agent, "server", listenHost, listenPort,
    resolveServerPassword(in.agentPassword, in.yaml()), in.yaml().server.agentPublic)`；
  - 启动协程：`loadPluginsAsync` → `init` → `host->attachRoot(agent)` →
    `if (controlPlane) controlPlane->start();`；
  - 信号协程：`server->stop()` 换成 `if (controlPlane) controlPlane->stop();`，仍在插件
    `shutdownAsync` 与 `ioCtx->stop()` 之前；捕获 `controlPlane` 保持对象存活；
  - `ControlPlane::start` 里注册会话事件观察者时会调 `host_->endpoint()` 建出端点，
    `attachRoot` 已在它之前完成，端点会补登记已挂载的根。
- `agent/client/src/mode_runners.cpp`：删除未使用的 `agent_server.h` include。
- 注释提到 AgentServer 的位置（`ws_io_transport.h`、`ws_io_transport.cpp`、`agent_io.cpp`）改成
  控制面 `/agent` WS 路由的说法。

### 3.4 第四步：`LocalHostRuntime` 与插件通道

- `LocalHostRuntime::Config` 增加 `bool primaryRuntime = true;`：是否主运行壳。注释写明：主运行壳
  设置 host 端点配置、设置控制面默认会话并启动控制面；插件通道这类附加运行壳传 `false`，不改宿主
  已有的端点配置与默认会话。
- `LocalHostRuntime::runMain()`：
  - `host_->setEndpointConfig(ep)` 只在 `primaryRuntime` 时执行；
  - `plane->setDefaultSessionId(cfg_.sessionId); plane->start();` 只在 `primaryRuntime` 时执行；
  - 等关闭之后 `plane->stop()` 也只在 `primaryRuntime` 时执行（关闭插件通道不能停宿主的控制面）。
- `plugin/plugin_manager_runtime.cpp` `PluginManager::runtimeStartChannel`：
  - `cfg.primaryRuntime = false;`
  - `cfg.historyTail = 0;`：原先通道依赖 `host_->setEndpointConfig` 把 `initialSyncTailCount` 设为 0，
    拿到完整同步；不再改端点配置后，在通道自己的 `session_focus` 里声明 0，同步内容与原先一致。
- 其他调用方（tui/stdio/ffi/benchmark/测试）保持默认值 `true`。

### 3.5 第五步：`/info` 与测试

- `control/info.cpp`：`makeInfoInputs` 的 `endpoints` 一律包含 `kRouteAgent`，删掉
  `mode == "server"` 判断（`/info` 只在控制面 HTTP 服务上提供，而它一定装了 `/agent` 路由）；
  更新 `info.h` 注释。
- `agent/test/core/test_control_info.cpp`：`makeInfoInputs` 的用例改为 `server` 与 `tui` 都包含
  `/agent`；更新文件头覆盖点。
- `agent/test/core/test_remote_agent.cpp`：
  - `test_agent_server_multi_client`：去掉 `AgentServer`，把 `server->serveTransport(x)` 换成
    `host->endpoint()->serveTransport(x)`；端点自己处理 `WireHello` 与版本拒绝（token 在进程内通道
    上不参与校验）；保留两条连接并存、版本过高只拒绝该连接的断言；用例改名或更新注释；
  - 第 11、18 节里提到 AgentServer 的注释改说法；
  - 新增鉴权用例：建一个 `enableHttp=false` 的 `ControlPlane`（`enableDiscovery=false`、
    `enableScheme=false`、`password` 与 `agentServerPublic` 按用例设置），用
    `serveAgentWsConnection(plane, channelServerTransport, "203.0.113.5:5555")` 验证三条分支：
    `public=false` 回 `not_public`；`public=true` + 错误密码回 `not_authorized`；`public=true` + 正确
    密码成功握手（`hello_ack.ok == true`），以及 `peer` 为空时直接成功；
  - 新增集成用例：`ControlPlane` 配 `enableHttp=true`、`host="127.0.0.1"`、`port=0`、
    `enableDiscovery=false`、`enableScheme=false`、`mode="tui"`，启动后用 `WsAgentIOTransport` 连
    `ws://127.0.0.1:<port>/agent`，`WireHello` + `WireSessionFocus` 关注与一条
    `ChannelAgentIOTransport` 连接相同的会话；验证两条连接都收到同一会话的推送、应答只回发起连接。
    用例同时验证 TUI 配置下 `/agent` 可用。
- 视情况给 `test_local_host_runtime` 补一条：`primaryRuntime=false` 不改 host 端点配置与控制面默认
  会话。

### 3.6 第六步：文档与清理

- `docs/zh-cn/design/control-plane.md`：
  - §8 表：tui / stdio / server 都由控制面 HTTP 服务监听；`/agent` WS 随 HTTP 打开（tui/stdio 默认
    随机端口，server 默认 7007）；去掉 `attachHttpServer` 的来源说明；
  - §9：两者共用同一个 HTTP 服务（所有开 HTTP 的形态），`/agent` 路由装在控制面 HTTP 服务上，
    `/agent` 的连接同样落到同一个 `HostEndpoint` 与 `SessionRuntime`；
  - §11 配置表：`server.agentServer.public` 与 `password` 的说明补充：所有开 HTTP 的形态都适用。
- `docs/zh-cn/design/index.md`：把 `AgentServer` 的引用改为控制面 HTTP 服务的 `/agent` WS 路由；
  `EndpointConfig` 来源说明去掉 `AgentServer::Config`；目录与组件图里删掉 `agent_server.h`。
- `docs/zh-cn/design/events.md`：`stopWhenAllClientsDisconnected` 的传入来源去掉
  `AgentServer::Config`。
- `docs/en/design/index.md`：同步对应段落（WebSocket Service、grace period、目录树、数据流图、
  远程模式说明等）。
- 全仓 `grep AgentServer|agent_server|attachHttpServer`，除新任务记录与旧的历史记录外不再有命中。

## 4. 边界与兼容

- 不新增配置键；`server.agentServer.public` 原先只在 `server` 形态被读取，现在 tui/stdio 也读；
  `server.agentServer.password` 早已被控制面读取，现在同时作为 `/agent` 的密码。
- `/agent` 的握手、鉴权顺序与拒绝文案不变。
- `/agent` 路由只装在启用了 HTTP 的控制面上：`ffi` 与 `enableHttp=false` 的控制面保持无监听。
- `jsonl` 不改：不创建 `ControlPlane`，`jsonl_mode.cpp` 的 `JsonlAgentIOTransport` 直接交给
  `endpoint->serveTransport`。
- `/info` 与 `/active` 的 `endpoints` 对所有 HTTP 形态都含 `/agent`。
- `server` 形态启动日志变化：不再有 `[agent_server] ... password=...`（原先即使配置了密码也会用
  `XX_OUT` 打印）；随机密码仍由 `resolveServerPassword` 打印；HTTP 访问日志默认关闭（旧
  `AgentServer` 默认开）。
- 传输、wire 协议、`HostEndpoint` / `SessionRuntime` 的数据归属不变。

## 5. 验证

- 构建：`agent/script/windows_debug_build.bat`（有文件新增与删除，走完整构建；之后可用 `--quick`）。
- 测试：
  - `agentxx_test control_commands control_info control_identity control_mcp control_uri remote_agent
    local_host_runtime jsonl_mode`；
  - 插件通道相关模块（看 `test_module_list.h` 的模块名，如 plugin runtime / plugin channel 相关）；
  - `agentxx_test boundaries`（注释与文档用词）；
  - 全量 `agentxx_test`。
- 手工检查：起 `agentxx server`（不配 public）看日志与 `/info` 的 `endpoints` 含 `/agent`；本机
  `agentxx cli ping` 正常；起 `agentxx tui` 后 `agentxx cli info` 能看到 port 与 `endpoints` 里的
  `/agent`。
- `git ls-files --eol` 确认新增/修改文件是 `w/lf`。

## 6. 风险

- **停止顺序**：控制面 `stop()` 会关掉唯一的 `HttpServer`，同时关闭所有 `/agent` WS 连接。server
  形态信号处理必须调 `controlPlane->stop()`；TUI 里 `LocalHostRuntime::runMain` 已在
  `shutdownSession` 之前调 `plane->stop()`。需要用集成测试确认关闭时 `serveTransport` 会正常退出。
- **同一端点上多连接**：TUI 本地 Channel 连接与 `/agent` WS 连接共用同一个 `HostEndpoint` 与
  `SessionRuntime`，都会收到广播；`stopWhenAllClientsDisconnected` 在 TUI 下默认关闭且本地连接一直
  在，不会触发宽限。集成测试覆盖同一会话两条连接。
- **`primaryRuntime` 默认值**：默认 `true`，只有插件通道传 `false`。若漏改某个附加运行壳，它会改
  默认会话或端点配置；实施时用 `grep LocalHostRuntime::create` 核对全部调用点。
- **网关鉴权**：`agentServerPublic=true` 且密码为空时新代码直接拒绝非本机连接（旧 AgentServer 会
  生成随机密码，外来的猜测同样连不上）。`resolveServerPassword` 在所有入口都会给出非空密码，正常
  路径不受影响。
- **测试与文档**：删除头文件后可能还有未列出的引用，用全仓 `grep` 与构建发现。
- **回滚**：改动集中在控制面 HTTP 与启动接线；回滚时恢复 `agent_server.h/.cpp` 与 main 的 server
  分支即可。
