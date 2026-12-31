# 计划：agent-io 端点职责拆分（server-io 一对多 + SessionIO 独立）

## 1. 背景

`AgentIOBase` 是一对一时代的产物：一个端点只持有一条 `transport_`，client 与 server 各一个端点，
进程内连接与远程 WebSocket 都是 1:1。

连接上移到 `AgentHost` 之后（`resource/history/agent-level-connection`），一个 host 端点同时接入多个
client-io，连接不再绑定会话；会话地址是 `(agentId, sessionId)`，连接只决定收哪些会话的推送。
server 端由 `HostEndpoint` + `AgentEndpoint` + `SessionRuntime` 三个对象承担，`HostEndpoint` 自己写了一份
收包循环和发送函数，不继承 `AgentIOBase`。

结果是：`AgentIOBase` 名义上是 client/server 两端端点的公共基类（类注释里写的 server 端点是
`HostEndpoint` / `AgentEndpoint` / `SessionRuntime`，见 `agent_io.h:27-62`），实际只有 client 端点在用它；
server 侧唯一的继承者是 `SessionIOAdapter`，而它没有 transport、没有对端，只是把会话产出交给
`SessionRuntime`。名字与内容不符，继承关系还会把 client 的请求方法带给持有它的人。

本轮重构可以做破坏性改动：agentxx 最近的改动还没有发布，不需要兼容旧版本程序与旧插件。
所以除了拆分，同时清掉 1:1 时代留下的死代码，合并重复的发送与连接状态，见 §2.7。

不做的代价：

- 每加一个只有一端需要的方法，都要塞进 `AgentIOBase`，两端继续共用一份不合适的基类。
- server 端与 client 端没有共同的连接处理代码（收包循环两份、发送状态转换两份）。
- `SessionIOAdapter` 继续以 `AgentIOBase` 的类型出现在 `BaseAgent`、`Session`、`EventBridge` 的公开签名里，
  读代码的人会把它当成一个端点。

## 2. 现状调查

### 2.1 对象与调用关系

| 对象 | 位置 | 现在的职责 |
|---|---|---|
| `AgentIOBase` | `agent_io.h:64` | 名义上 client/server 端点基类，内容见 §2.2 |
| `TUIClientAgentIO` | `agent_tui.h:218` | client 端点（终端界面） |
| `StdIOClientAgentIO` | `agent_stdio.h:31` | client 端点（stdio） |
| `EmbeddedClientAgentIO` | `embedded_client_agent_io.h:40` | 嵌入式 client 端点基类（中断应答、文本合批、线程判定） |
| `FfiClientAgentIO` / `PluginChannelAgentIO` | `ffi_client_io.*` / `plugin_channel_agent_io.h:26` | 嵌入式 client 端点 |
| `SessionIOAdapter` | `host_endpoint.h:92` | 会话运行时交给 `BaseAgent` 的 io 口 |
| `SessionRuntime` | `host_endpoint.h:132` | 每会话运行时（队列、delta 缓冲、同步、中断、宽限期） |
| `AgentEndpoint` | `host_endpoint.h:565` | 每个根（会话目录、模型与权限状态、host tool 桥） |
| `HostEndpoint` | `host_endpoint.h:764` | 每个 `AgentHost` 的连接端点（server 端） |
| `LocalHostRuntime` | `local_host_runtime.h:37` | 本地启动壳：建 host、接 transport 对、启停协程 |
| `AgentIOTransportBase` | `transport.h` | 传输层：`send` / `recv` / `connect` / `close` / `alive` |

连接建立（进程内，`local_host_runtime.cpp:78`）：

```
ChannelAgentIOTransport::makePair(clientEx, agentEx)
  clientTrans -> clientIO_->setTransport(...)
  serverTrans -> 构造时留在 serverTransport_，runMain 里交给 endpoint->serveTransport(transport, options)
远程 WS：control::serveAgentWsConnection -> host->endpoint()->serveTransport(transport, options)
```

收消息：

```
client: io->runTransportLoop() -> transport->recv() -> onPeerMessage(msg) -> onDelta / onSync / onTurnResult / onContextStats
server: HostEndpoint::serveTransport -> transport->recv() -> dispatchMessage(transport, msg)
          -> 按地址分给 AgentEndpoint（agent 级）或 SessionRuntime（会话级）
```

发消息：

```
client: requestXXX() / sendUserInput() -> sendToPeer(msg) -> transport->send(msg)
server: SessionRuntime 产出 -> SessionIOAdapter::sendToPeer -> SessionRuntime::publishFromSession
          -> HostEndpoint::publishSession(agentId, sessionId, msg)
          -> SessionEventFanout::publishSession -> 各关注连接 transport->send(msg)
```

一轮对话（`session_endpoint.cpp:2505`）：

```
SessionRuntime::run() -> agent->runTurnAsync(sessionId, text, ioAdapter(), model, attachments, source)
  -> BaseAgent::runSessionTurnAsync(TurnRequest)
        request.io->registerOnBus(session->bus)      // 中断/权限请求服务挂到会话总线
        session->io = request.io                     // base_agent.cpp:1761
        EventBridge(..., ioPtr, ...)                 // 增量与统计经 io 发出
  -> EventBridge::emitDelta -> io_->sendToPeer(delta)
  -> AgentRunner::run 读 session->io->interruptTimeout()
```

### 2.2 AgentIOBase 里实际放着四类内容

**A. 连接与传输（4 个方法 + 1 个成员）**

| 成员 | 位置 |
|---|---|
| `setTransport` / `transport()` / `transport_` | `agent_io.h:216`、`219`、`292` |
| `runTransportLoop()` | `agent_io.h:233`，实现 `agent_io.cpp:34` |
| `sendToPeer(WireMessage)`（默认走 `transport_->send`） | `agent_io.h:77`，实现 `agent_io.cpp:52` |
| `onPeerMessage(WireMessage)`（默认分发到四个被动回调） | `agent_io.cpp:209` |

**B. client 请求构造（10 个方法 + 地址与序号）**

`requestCancel`（`agent_io.cpp:75`）、`requestSessionFocus`（`:81`）、`requestSessionUnfocus`（`:101`）、
`requestSelectModel`（`:111`）、`requestAppendComponentInfo`（`:122`）、`requestViewMessagesPage`（`:128`）、
`requestSessionListPage`（`:144`）、`requestRenameSession`（`:162`）、`requestPluginDataUp`（`:173`）、
`sendUserInput`（`:184`）；配套 `setAgentId` / `agentId()` / `nextReqId()`、`agentId_`、`reqIdSeq_`。

**C. client 被动回调与界面通知**

纯虚 `onDelta`、`onSync`；默认空的 `onTurnResult`、`onContextStats`；`onServerReady`（`agent_io.cpp:198`）、
`onRuntimeStopping`（`agent_io.h:172`）、`onServerProgress`（`agent_io.h:188`）；事件接收器
`eventSink_` / `setEventSink` / `emitEventSink`（`agent_io.h:292-293`）。

**D. server 侧中断/权限接线**

- `registerOnBus`（`agent_io.cpp:256`）/ `unregisterFromBus`（`:239`）：在会话总线上注册 interrupt 与
  permission 两个请求服务，回调转到 `handleInterrupt`，处理 `{"__Canceled__":true}` 与 `confirmedValues`。
- 纯虚 `handleInterrupt`（`agent_io.h:204`）。
- `interruptTimeout()`（`agent_io.h:175`）。
- `onViewMessagesReplaced()`（`agent_io.h:183`）。
- 纯虚 `getInput()`（`agent_io.h:198`）：server 侧没有意义，`SessionIOAdapter` 直接返回 `nullopt`。

约 25 个方法里只有 A 类 4 个方法（加 `transport_` 一个成员）属于端点之间的连接处理；B、C 只属于 client
端点，D 只属于"被 `BaseAgent` 驱动的会话一侧"。

### 2.3 server 端：HostEndpoint 不是 AgentIOBase

- `class HostEndpoint : public std::enable_shared_from_this<HostEndpoint>`（`host_endpoint.h:764`），
  不继承 `AgentIOBase`。
- 收包循环自己写：`serveTransport(transport, options)`（`host_endpoint.cpp:1075`）登记连接 → 处理
  `options.firstMessage` → `while (transport->alive()) co_await transport->recv()` → `dispatchMessage` →
  断开时 `onDisconnect`。其中还处理 `transport->inputEnded()`（JSONL 的 stdin 结束但连接保留）的分支。
- 发送：`HostEndpoint::sendToConnection`（`host_endpoint.cpp:1155`）→ `SessionEventFanout::sendToConnection`
  （`session_event_fanout.cpp`）→ 判空、判 `alive()`、`transport->send` 与 `TransportSendStatus::Sent` 比较。
  这段状态转换与 `AgentIOBase::sendToPeer` 各写一份。
- 连接身份：直接用 `std::shared_ptr<AgentIOTransportBase>` 当 map key（`ConnectionTable::Map`、
  `FocusTable`、`BroadcastWatchTable`、`SessionRuntime::subscriberIds_`、host tool 桥）。
- 连接级状态：`ConnectionTable`（角色、能力、握手、超时、host tool 名表）、`FocusTable`（关注集合）、
  `BroadcastWatchTable`（广播订阅）。
- 1:N 在协议与路由层已经实现（一条连接可关注多个会话、可跨根）。缺的只是类型关系：它不叫端点、
  不继承端点基类，收包循环与 `AgentIOBase::runTransportLoop` 是两份代码。
- `HostEndpoint` 在 30 个文件里被引用 171 次。

### 2.4 SessionIOAdapter：现在是什么、被谁用

声明 `host_endpoint.h:92-123`，实现 `session_endpoint.cpp:73-114`，创建于
`SessionRuntime::ioAdapter()`（`session_endpoint.cpp:157`）；调用点：`session_endpoint.cpp:1028`（恢复中断轮次）、
`:2505`（驱动循环）、`test_remote_agent.cpp:856`、`test_session_persistence.cpp:1384`。

它覆写的全部方法：

| 方法 | 行为 |
|---|---|
| `sendToPeer(WireMessage)` | 补 `agentId` / `sessionId` 地址后调 `SessionRuntime::publishFromSession` |
| `getInput()` | 返回 `nullopt` |
| `handleInterrupt(...)` | 调 `SessionRuntime::handleInterrupt`（转给 `PendingInterruptCenter::ask`） |
| `onViewMessagesReplaced()` | 调 `SessionRuntime::onViewMessagesReplaced` |
| `interruptTimeout()` | 返回 `SessionRuntime::interruptTimeout()` |
| `onDelta` / `onSync` | 空实现，只为满足纯虚 |

它从 `AgentIOBase` 继承到、并且真的在用的只有 `registerOnBus` / `unregisterFromBus`：
`BaseAgent::runSessionTurnAsync` 调 `request.io->registerOnBus(session->bus)`，`AgentIOBase` 析构时注销。

它没有 transport、没有对端、没有连接；`sendToPeer` 的语义是"交给会话运行时发布"，与"经 transport
发给对端"不是一回事。继承带来的具体问题：

- 客户端请求方法在它身上可用，而且会走错路径：`adapter->requestCancel(sid)` →
  `AgentIOBase::requestCancel` → `nextReqId` + `sendToPeer(WireCancel)` →
  `SessionRuntime::publishFromSession(WireCancel)` → `HostEndpoint::publishSession`，
  把一条客户端请求当成会话推送发给所有关注者。目前没有调用点，但类型允许。
- `getInput()` 在它身上没有意义。
- 构造函数收一个 `asio::any_io_executor ex`，只存进成员 `ex_`，没有使用。

### 2.5 引用链：AgentIOBase 作为参数或成员出现在哪些地方

| 位置 | 用法 |
|---|---|
| `base_agent.h:100` `TurnRequest::io` | `std::shared_ptr<AgentIOBase> io` |
| `base_agent.h:161` `runTurnAsync(...)` | 参数 `io`（注释写 `// server-io`） |
| `base_agent.h:173` `resumeInterruptedTurnAsync(...)` | 参数 `io` |
| `context.h:185` `Session::io` | 成员 |
| `stream/event_bridge.h:60`、`:199` | 构造函数参数与成员 `io_` |
| `agent_runner.h:41` | 注释里提到 `SessionIOAdapter::interruptTimeout` |
| `local_host_runtime.h:113`、`:162`、`:189`、`:203` | `clientIO` 参数、访问器、成员 |
| `mode_runners.cpp:186` | `setupLocalUnifiedDirect` 的 `clientIO` 参数 |
| `base_agent.cpp:1636`、`:1696`、`:1761` | io 参数与 `session->io = std::move(request.io)` |
| `agent_runner.cpp:232` | `session->io->interruptTimeout()` |
| `agent_host.cpp:1516-1517` | `parentSession->io->interruptTimeout()` |
| `session_store_hooks.cpp:53`、`:70` | `session->io` 空检查 + `sendToPeer(delta)` |
| `stream/event_bridge.cpp:140`、`:758`、`:833`、`:899` | `io_->sendToPeer(...)` |
| `middlewares/summarization.cpp:1396-1397` | `session->io->sendToPeer(...)` |
| `plugin/plugin_mount_session.cpp:217-218` | `session->io->onViewMessagesReplaced()` |
| `nodes/session_context.cpp:244` | `session->io` 空检查 |
| `ffi/ffi_runtime.cpp` | `FfiClientAgentIO` 作为 `clientIO` |
| `plugin/plugin_manager_runtime.cpp:599` | `PluginChannelAgentIO` 作为 `clientIO` |

client 端点上对基类方法的限定调用（改基类名时要跟着改）：

- `agent_stdio.cpp:273`、`:307`（`AgentIOBase::onPeerMessage`）、`:316`（`sendUserInput`）、`:325`（`requestAppendComponentInfo`）
- `agent_tui_endpoint.cpp:131`（`onServerReady`）、`:182`（`requestCancel`）、`:671`（`requestSessionFocus`）
- `plugin_channel_agent_io.cpp:352`、`ffi/ffi_client_io.cpp:357`（`AgentIOBase::onPeerMessage`）

测试里的 IO 类（8 个文件，10 个类）：

| 文件 | 类 | 用途 |
|---|---|---|
| `test_agent.cpp:59`、`:107` | `TestAgentIO`、`PermissionTestIO` | 会话输出口 mock |
| `test_agent_host.cpp:1871` | `HostMockIO` | 会话输出口 mock |
| `test_event_bridge.cpp:43` | `TestEbIO` | 会话输出口 mock |
| `test_interrupt_bus.cpp:58` | `MockIO` | 会话输出口 mock |
| `test_message_supplement.cpp:64`、`:1092` | `InterruptMockIO`、`RepeatCheckMockIO` | 会话输出口 mock |
| `test_persist_semantics.cpp:73` | `RecordingIO` | 会话输出口 mock |
| `test_race_guards.cpp:257` | `DelayedInterruptIO` | 会话输出口 mock |
| `test_remote_agent.cpp:64` | `TestIO` | client 端点 mock（调用 `setTransport`、`runTransportLoop`） |

### 2.6 问题清单

1. `AgentIOBase` 的名字是端点，内容四类混杂，其中三类只属于一端。
2. server 端（`HostEndpoint`）不继承 `AgentIOBase`，收包循环与发送各写一份；"server-io" 这个名字在代码里
   没有对应的类。
3. `SessionIOAdapter` 是 `AgentIOBase` 唯一的 server 侧继承者，但它不是端点：没有 transport、没有对端，
   `sendToPeer` 实际是"交给会话运行时发布"。
4. 继承把 client 的请求方法带给了会话输出口，而且这些方法会走错路径（`publishFromSession`）。
5. `BaseAgent::runTurnAsync(io)`、`Session::io`、`EventBridge(io)` 的类型是 `AgentIOBase`，能接受客户端端点，
   类型没有表达"这里只放会话输出口"。
6. client 端点上的 `handleInterrupt` 是历史遗留：TUI 版本是空实现（注释写明"只满足基类约定"），
   `EmbeddedClientAgentIO` 版本也是空实现，`StdIOClientAgentIO::handleInterrupt`（`agent_stdio.cpp:353-597`）
   是一整套交互问答实现但没有任何调用点。client 端的中断应答走的是 `pending_interrupts` 列表与
   `interrupt_response` 消息，不再经过 `handleInterrupt`。
7. StdIO 现在不处理 `WirePendingInterrupts`：它没有中断应答路径，权限询问在 stdio 模式下没有人回答。
   原来的 `handleInterrupt` 交互代码正好可以搬到这条路径上。
8. TUI 的 `getInput()`（`agent_tui_endpoint.cpp:1637`）没有人调用；与它配套的 `inputChannel_` 只剩
   `submitUserInput` 里"无 transport（遗留直连模式）"的分支在用，而 transport 现在是强制的。
9. 客户端两处逻辑各写了多份：
   - hello_ack 重连后重新关注会话：StdIO（`agent_stdio.cpp:253-268`）与 TUI（`agent_tui_endpoint.cpp:699-717`）
     逻辑相同；
   - 待处理中断的跟踪与应答：TUI（`agent_tui_endpoint.cpp:1599-1625`）、`PluginChannelAgentIO`
     （`plugin_channel_agent_io.cpp:278`）、`FfiClientAgentIO`（`ffi_client_io.cpp:260-303`）各一份。
10. 连接状态分在三张表里（`ConnectionTable` / `FocusTable` / `BroadcastWatchTable`），都用
    `shared_ptr<AgentIOTransportBase>` 当 key，断线时 `HostEndpoint::onDisconnect`（`host_endpoint.cpp:1111`）
    要依次清 4 处。

### 2.7 整体复杂度复查

**分层是清楚的，不建议改**：

```
运行壳   LocalHostRuntime / ControlPlane / FFI runtime / 插件通道 / jsonl
端点     client 端点 ←transport→ HostEndpoint → AgentEndpoint → SessionRuntime
线协议   wire_messages.h / wire_protocol.{h,cpp}
传输     Channel / WS / JSONL
```

- 三层寻址（host / agent / session）与 `HostEndpoint` / `AgentEndpoint` / `SessionRuntime` 一一对应，
  划分合理，不合并。
- 传输层接口小且稳定（`send` / `recv` / `connect` / `close` / `alive`），4 个实现，不动。

**复杂度的两个主要来源是需求本身，不建议这次动**：

- 协议消息多（v6 有 40 多种消息，`reply.data` 各有结构）：`wire_protocol.h` 976 行、`wire_messages.h` 781 行。
- 会话运行时职责多（队列、delta 重放、同步、中断、输入记录、宽限期）：`session_endpoint.cpp` 2519 行。

**可以合并或删掉的（按实施步骤排序）**：

| # | 内容 | 收益 | 风险 | 步骤 |
|---|---|---|---|---|
| 1 | `SessionRuntime` 直接实现 `SessionIO`，删掉 `SessionIOAdapter` | 少一个类与一层 `weak_ptr` 转发 | 低（要加 `Session::io` 的生命周期规则，见 §3.5） | 第 1 步 |
| 2 | client 端死代码：`handleInterrupt`（3 个端点）、TUI 的 `getInput` 与 `inputChannel_` 遗留分支、`SessionIOAdapter::getInput` 与 `ex_` | 少一批没人调用的方法与分支 | 低 | 第 2 步 |
| 3 | 发送路径三份合成一份（`AgentIOBase::sendToPeer`、`SessionEventFanout::sendToConnection`、`HostEndpoint::sendToConnection` 转发） | 一处判空/判活/状态转换 | 低 | 第 3 步 |
| 4 | StdIO 的中断应答：把旧 `handleInterrupt` 的问答代码搬到 `pending_interrupts` 路径 | 补上 stdio 模式回答不了权限询问的缺口 | 低 | 第 4 步 |
| 5 | 连接状态三张表合成一张：`ConnectionState` 带上关注集合与广播订阅，断线只删一条记录 | 一处清理，少两张表 | 中 | 第 5 步 |
| 6 | client 端重复逻辑上提：hello_ack 重连重新关注、待处理中断的跟踪与 `WireInterruptResponse` 发送 | 三份变一份，重连只修一处 | 中 | 第 6 步 |

不做的：协议结构重排、`SessionRuntime` 拆类、`AgentEndpoint` 合并进 `HostEndpoint`。
`session_endpoint.cpp` / `host_endpoint.cpp` 行数偏大，可以按职责拆文件，但不改类结构，留作整理。

## 3. 方案

### 3.1 目标结构

```
端点之间的连接处理（AgentIOBase 及继承类）
  AgentIOBase            连接处理：收包循环、按连接发送、请求序号
    ├─ ClientAgentIOBase  client 端点（只连一个 server）：sendToPeer / runTransportLoop /
    │                    请求构造 / 被动回调 / 事件接收器 / 默认根 id
    │    ├─ TUIClientAgentIO
    │    ├─ StdIOClientAgentIO      （getInput 只在这里）
    │    └─ EmbeddedClientAgentIO
    │         ├─ FfiClientAgentIO
    │         └─ PluginChannelAgentIO
    └─ HostEndpoint       server 端点（1:N）：连接表 / 关注集合 / 路由 / 发布（不改名）
         ├─ AgentEndpoint       每个根（不是端点，没有 transport）
         └─ SessionRuntime      每个会话（不是端点，没有 transport）

会话输出口（与连接无关）
  SessionIO              会话产出与中断/权限应答通道
    └─ SessionRuntime    直接实现 SessionIO（不再有 SessionIOAdapter）
```

### 3.2 AgentIOBase：只保留端点连接处理

只放"一个端点与它的对端之间的连接处理"，不放任何一端的业务。

保留与新增：

- 状态：`reqIdSeq_`（请求序号）。
- `nextReqId()`。
- `bool sendOnConnection(const std::shared_ptr<AgentIOTransportBase>& transport, WireMessage msg)`：
  判空、判 `alive()`、`transport->send` 与 `TransportSendStatus::Sent` 比较、失败记日志。
  把 `AgentIOBase::sendToPeer`（`agent_io.cpp:52`）、`SessionEventFanout::sendToConnection`
  （`session_event_fanout.cpp`）与 `HostEndpoint::sendToConnection` 的转发合成一份。
- `asio::awaitable<void> serveConnection(std::shared_ptr<AgentIOTransportBase> transport)`：
  收包循环，`recv` 到消息调 `onConnectionMessage(transport, msg)`；保留 `inputEnded()` 分支
  （今天在 `HostEndpoint::serveTransport` 里）；循环结束后调 `onConnectionClosed(transport)`。
- 受保护的回调：
  - `virtual void onConnectionMessage(const std::shared_ptr<AgentIOTransportBase>& from, WireMessage msg)`
  - `virtual void onConnectionClosed(const std::shared_ptr<AgentIOTransportBase>& from) {}`

移出：

- 搬到 `ClientAgentIOBase`（§3.3）：单一 `transport_` 成员与 `setTransport` / `transport()`、`sendToPeer`、
  `runTransportLoop`、`agentId_` / `setAgentId` / `agentId()`、十个 `requestXXX` / `sendUserInput`、
  被动回调（`onDelta` / `onSync` / `onTurnResult` / `onContextStats` / `onPeerMessage`）、
  `onServerReady` / `onRuntimeStopping` / `onServerProgress`、`eventSink_` 与 `setEventSink` / `emitEventSink`。
- 搬到 `SessionIO`（§3.5）：`handleInterrupt`（改名 `requestInterrupt`）、`interruptTimeout`、
  `onViewMessagesReplaced`、`registerOnBus` / `unregisterFromBus`（改名 `registerSessionBus` /
  `unregisterSessionBus`）、`confirmedValues`（改名 `hasConfirmedValues`）。
- 删除：`getInput`（只在 `StdIOClientAgentIO` 上保留，§3.3）。

约束：

- `AgentIOBase` 不存连接表。连接状态仍归各自子类（`HostEndpoint` 的 `ConnectionTable`、`ClientAgentIOBase`
  的 `transport_`），避免两份连接表。
- 连接身份沿用 `std::shared_ptr<AgentIOTransportBase>`（与现有 `ConnectionTable` 等一致），本次不新造
  连接 id 类型。
- `AgentIOBase` 不再保留总线注册方法：原 `registerOnBus` / `unregisterFromBus` 只有会话输出口在用，
  随 §3.5 整对搬到 `SessionIO` 并改名；析构函数也不再注销总线。

### 3.3 ClientAgentIOBase：client 端点（单 server）

`class ClientAgentIOBase : public AgentIOBase`。从现 `AgentIOBase` 原样搬过来，名字与语义不变：

- `setTransport` / `transport()` / `transport_`；`runTransportLoop()` 改走基类 `serveConnection(transport_)`；
  `sendToPeer(msg)` 改走基类 `sendOnConnection(transport_, msg)`（未设 transport 时保持现在的错误日志）。
- `agentId_` / `setAgentId` / `agentId()`（默认根 id，请求消息的地址缺省值）。
- 十个请求构造方法与 `sendUserInput`。
- 被动回调：纯虚 `onDelta`、`onSync`；`onTurnResult`、`onContextStats`；`onPeerMessage(WireMessage)`
  （实现基类的 `onConnectionMessage`，调用 `onPeerMessage`）。
- 界面通知：`onServerReady`、`onRuntimeStopping`、`onServerProgress`。
- 事件接收器：`setEventSink` / `eventSink()` / `emitEventSink`。

不再有：

- `handleInterrupt`：client 端点不再需要。TUI 与 `EmbeddedClientAgentIO` 的空实现删除。
- `getInput`：只有 `StdIOClientAgentIO` 的输入循环在调用（`mode_runners.cpp:348`、`:538`），
  移成 `StdIOClientAgentIO` 自己的方法。TUI 的 `getInput()` 与 `inputChannel_` 的"无 transport"分支删除。

派生类改基类名：`TUIClientAgentIO`、`StdIOClientAgentIO`、`EmbeddedClientAgentIO`（`FfiClientAgentIO`、
`PluginChannelAgentIO` 不变）；TUI 与 StdIO 还要按上面删掉 `handleInterrupt` / `getInput` 等。

### 3.4 HostEndpoint：server 端点（1:N，不改名）

- `class HostEndpoint : public AgentIOBase`。类名保持不变。
- `serveTransport(transport, options)` 保留签名与调用方（`control/agent_ws.cpp:137`、`local_host_runtime.cpp:230`、
  `jsonl_mode.cpp:129`、测试夹具），内部改成：
  `connections_.add(...)` → 处理 `options.firstMessage` → `co_await AgentIOBase::serveConnection(transport)`
  → `onDisconnect(transport)`（也可以放进 `onConnectionClosed`，二选一，实施时定）。
- `dispatchMessage(transport, msg)` 作为 `onConnectionMessage` 的实现。
- `HostEndpoint::sendToConnection` 与 `SessionEventFanout::sendToConnection` 合并到基类 `sendOnConnection`。
- 1:N 的连接状态（角色、能力、关注集合、广播订阅、host tool 名表）不动，仍归 `ConnectionTable` /
  `FocusTable` / `BroadcastWatchTable`（第 5 步合并成一张表）。
- `AgentEndpoint`、`SessionRuntime` 不继承 `AgentIOBase`：它们是 server 端点内部按根、按会话分组的对象，
  没有 transport，也不是对端。
- 结果：server 端点与 client 端点共用一份收包循环与发送代码，`AgentIOBase` 重新成为两端共同的基类。

### 3.5 SessionIO：会话输出口（由 SessionRuntime 直接实现）

新增 `agent/lib/include/agentxx/agent/io/session_io.h` 与 `agent/lib/src/agent/io/session_io.cpp`：

```cpp
/// 会话输出口：会话运行时交给 BaseAgent 的 io 口
/// - 与连接、transport 无关：会话产出交给所属的 SessionRuntime 发布
class SessionIO {
public:
    virtual ~SessionIO();

    /// 会话产出的一条消息（增量 / 上下文统计 / 轮次结果 ...）
    /// - 返回 false = 至少一条关注连接未受理
    virtual bool publish(WireMessage msg) = 0;

    /// 把中断与权限的应答服务挂到会话总线上（轮次开始时由 BaseAgent 调用）
    void registerSessionBus(std::shared_ptr<agentxx::events::EventBus> sessionBus);
    void unregisterSessionBus();

    /// 问用户要一次中断询问的应答（挂起等用户回答）
    virtual asio::awaitable<utilxx_base::Json> requestInterrupt(
        std::string_view sessionId,
        std::string_view interruptNode,
        std::string_view interruptValue,
        std::string_view interruptArgJson
    ) = 0;

    /// 等用户应答的超时（<= 0 不限）
    virtual std::chrono::milliseconds interruptTimeout() const {
        return std::chrono::milliseconds{0};
    }

    /// 展示历史被整段替换后通知（重推一次同步）
    virtual void onViewMessagesReplaced() {}

    /// 结果里是否带了已确认的输入值（空对象 = 取消/过期）
    static bool hasConfirmedValues(const utilxx_base::Json& values);

protected:
    std::weak_ptr<agentxx::events::EventBus> registeredBus_;
    size_t                                   interruptServerId_  = 0;
    size_t                                   permissionServerId_ = 0;
};
```

改名对照：

| 原 `AgentIOBase` | 新 |
|---|---|
| `SessionIOAdapter::sendToPeer` | `SessionIO::publish` |
| `handleInterrupt` | `SessionIO::requestInterrupt` |
| `AgentIOBase::registerOnBus` / `unregisterFromBus` | `SessionIO::registerSessionBus` / `unregisterSessionBus` |
| `confirmedValues` | `SessionIO::hasConfirmedValues` |
| `interruptTimeout` | 不变 |
| `onViewMessagesReplaced` | 不变 |

- `registerSessionBus` / `unregisterSessionBus` / `hasConfirmedValues` 从 `agent_io.cpp:239-430` 搬过来，
  逻辑不变（interrupt 与 permission 两个请求服务、`__Canceled__` 处理、`hasConfirmedValues` 判定）。
- `SessionRuntime` 直接实现 `SessionIO`：`class SessionRuntime : public SessionInputSink, public SessionIO`
  （输入侧与输出侧是同一个对象的两面）。
  - `publish(WireMessage)`：补地址后调 `publishFromSession`（原 `SessionIOAdapter::sendToPeer` 的两行）；
  - `requestInterrupt`：`SessionRuntime::handleInterrupt` 改名，逻辑不变；
  - `interruptTimeout`、`onViewMessagesReplaced`：已经是 `SessionRuntime` 的方法，直接 `override`；
  - `run()` / `resumeInterruptedTurnAsync` 里传 `shared_from_this()`（转成 `shared_ptr<SessionIO>`）。
- 删除 `SessionIOAdapter`（`host_endpoint.h:85-123`、`session_endpoint.cpp:73-114`）、
  `SessionRuntime::ioAdapter()` 与 `ioAdapter_` 成员；`publishFromSession` 保留（轮次结果与测试还在用）。
- 生命周期规则：`Session::io` 是对运行时的强引用。轮次内驱动协程（`[runtime]` 捕获）本来就持有运行时；
  运行时停止时在 `stopImpl()` 里把指向自己的 `session->io` 清掉：

  ```cpp
  if (auto s = session(); s && s->io.get() == static_cast<SessionIO*>(this)) {
      s->io.reset();
  }
  ```

  `AgentSessionDirectory::stopSession` / `stopAll`（端点析构的 `shutdownSessionsAndDrain` 会走到）都会调
  `stop()`，停止后不会再有 `Session` 持有运行时，运行时持有的 `wakeChannel_` / 定时器不会晚于
  `io_context` 析构。不在轮次结束时清 `session->io`：`PluginMount::setViewMessages`
  （`plugin_mount_session.cpp:217`）在轮次外也要用它发 `onViewMessagesReplaced()`。

### 3.6 引用点改造清单

| 文件 | 改动 |
|---|---|
| `agent/lib/include/agentxx/agent/io/agent_io.h` | 拆出 `AgentIOBase`（连接处理）与 `ClientAgentIOBase`（client 端点），重写类注释 |
| `agent/lib/src/agent/io/agent_io.cpp` | 拆成 `agent_io.cpp`（连接处理）与 `client_io.cpp`（client 部分）；中断/权限接线移到 `session_io.cpp` |
| `agent/lib/src/agent/io/client_io.cpp`（新增） | `ClientAgentIOBase` 的实现（从 `agent_io.cpp` 拆出） |
| `agent/lib/include/agentxx/agent/io/session_io.h`（新增） | `SessionIO` 接口 |
| `agent/lib/src/agent/io/session_io.cpp`（新增） | `SessionIO` 的实现（`registerSessionBus` 等） |
| `agent/lib/include/agentxx/agent/io/host_endpoint.h` | 删除 `SessionIOAdapter`；`HostEndpoint : AgentIOBase`；`SessionRuntime : SessionIO`（不再有 `ioAdapter()`） |
| `agent/lib/src/agent/io/session_endpoint.cpp` | 删 `SessionIOAdapter` 实现；`SessionRuntime::publish` / `requestInterrupt`；`stopImpl` 清 `session->io` |
| `agent/lib/src/agent/io/host_endpoint.cpp` | `HostEndpoint` 继承 `AgentIOBase`；`serveTransport` 改用基类收包循环；`dispatchMessage` 作为 `onConnectionMessage`；发送合并到基类辅助 |
| `agent/lib/include/agentxx/agent/io/session_event_fanout.h` / `.cpp` | `sendToConnection` 删除，调用方改走 `AgentIOBase::sendOnConnection` |
| `agent/lib/include/agentxx/agent/base_agent.h` | `TurnRequest::io`、`runTurnAsync`、`resumeInterruptedTurnAsync` 的类型改为 `std::shared_ptr<SessionIO>` |
| `agent/lib/src/agent/base_agent.cpp` | 同上；`request.io->registerSessionBus(session->bus)` |
| `agent/lib/include/agentxx/agent/context.h` | `Session::io` 改为 `std::shared_ptr<SessionIO>` |
| `agent/lib/include/agentxx/agent/stream/event_bridge.h` / `.cpp` | 构造参数与成员 `io_` 改为 `std::shared_ptr<SessionIO>`；4 处 `io_->sendToPeer` 改为 `io_->publish` |
| `agent/lib/src/agent/agent_runner.cpp` | 仅类型跟随（`session->io->interruptTimeout()`） |
| `agent/lib/src/agent/agent_host.cpp` | 仅类型跟随（`parentSession->io->interruptTimeout()`） |
| `agent/lib/src/agent/session_store_hooks.cpp` | `session->io->sendToPeer` → `publish` |
| `agent/lib/src/middlewares/summarization.cpp` | `session->io->sendToPeer` → `publish` |
| `agent/lib/src/plugin/plugin_mount_session.cpp` | 仅类型跟随（`onViewMessagesReplaced()`） |
| `agent/lib/src/nodes/session_context.cpp` | 仅类型跟随（空检查） |
| `agent/lib/include/agentxx/agent/local_host_runtime.h` / `.cpp` | `clientIO` 类型改为 `std::shared_ptr<ClientAgentIOBase>` |
| `agent/lib/src/agent/io/embedded_client_agent_io.{h,cpp}` | 基类名改为 `ClientAgentIOBase`；删 `getInput`；`AgentIOBase::onPeerMessage` 限定调用改基类名 |
| `agent/lib/src/agent/io/plugin_channel_agent_io.cpp` | 限定调用改基类名（`:352`） |
| `agent/lib/src/ffi/ffi_client_io.cpp` | 限定调用改基类名（`:357`） |
| `agent/lib/src/ffi/ffi_runtime.{h,cpp}` | `clientIO_` 类型跟随 |
| `agent/lib/src/plugin/plugin_manager_runtime.cpp` | `clientIO` 类型跟随 |
| `agent/client/include/agentxx-client/io/tui/agent_tui.h` | 基类改为 `ClientAgentIOBase`；删 `handleInterrupt`、`getInput`、`inputChannel_` |
| `agent/client/src/io/tui/agent_tui_endpoint.cpp` | 限定调用改 `ClientAgentIOBase::`；删空的 `handleInterrupt`、`getInput` 与 `submitUserInput` 里的无 transport 分支 |
| `agent/client/src/io/tui/agent_tui.cpp` | 删 `inputChannel_` 的创建与关闭 |
| `agent/client/include/agentxx-client/io/stdio/agent_stdio.h` / `.cpp` | 基类改为 `ClientAgentIOBase`；`getInput` 留作本类方法；`handleInterrupt` 的问答代码搬到 `WirePendingInterrupts` 处理（第 4 步） |
| `agent/client/src/mode_runners.cpp` | `setupLocalUnifiedDirect` 的 `clientIO` 参数改为 `std::shared_ptr<ClientAgentIOBase>` |
| `agent/test/core/test_agent.cpp` | `TestAgentIO`、`PermissionTestIO` 改继承 `SessionIO`（实现 `publish`、`requestInterrupt`） |
| `agent/test/core/test_agent_host.cpp` | `HostMockIO` 同上 |
| `agent/test/core/test_event_bridge.cpp` | `TestEbIO` 同上 |
| `agent/test/core/test_interrupt_bus.cpp` | `MockIO` 同上 |
| `agent/test/core/test_message_supplement.cpp` | `InterruptMockIO`、`RepeatCheckMockIO` 同上 |
| `agent/test/core/test_persist_semantics.cpp` | `RecordingIO` 同上 |
| `agent/test/core/test_race_guards.cpp` | `DelayedInterruptIO` 同上 |
| `agent/test/core/test_session_persistence.cpp` | `sessionIO->ioAdapter()` 改为直接传 `sessionIO`（`:1384`） |
| `agent/test/core/test_remote_agent.cpp` | `TestIO` 改继承 `ClientAgentIOBase`（它是 client 端点 mock）；`sess->io = rt->ioAdapter()` 改 `sess->io = rt` |
| `agent/benchmark/bench_resource.cpp`、`bench_resource_real.cpp` | 类型跟随 |
| `docs/zh-cn/design/index.md`、`docs/en/design/index.md` | 远程通信与数据流两节的类型名与调用顺序；`AgentIOBase` 结构图 |
| `AGENTS.md` §2 | 关键类型一节的描述（`HostEndpoint` 名字不变，补 `ClientAgentIOBase` 与 `SessionIO`） |

### 3.7 分步实施

每一步单独提交，单独构建与测试。

**第 1 步：会话输出口 `SessionIO`**

- 新增 `session_io.h` / `session_io.cpp`（接口 + `registerSessionBus` / `unregisterSessionBus` / `hasConfirmedValues`）。
- `SessionRuntime` 直接实现 `SessionIO`（`publish` / `requestInterrupt` / `interruptTimeout` /
  `onViewMessagesReplaced`）；删除 `SessionIOAdapter`、`ioAdapter()`、`ioAdapter_`；`stopImpl()` 里清掉
  指向自己的 `session->io`。
- 改 `BaseAgent`、`Session::io`、`EventBridge`、`AgentRunner`、`agent_host`、`session_store_hooks`、
  `summarization`、`plugin_mount_session`、`nodes/session_context`；测试里 9 个会话输出口 mock 改继承
  `SessionIO`，`test_session_persistence.cpp` 的 `ioAdapter()` 改为直接传运行时。
- 验证：`windows_debug_build.bat --quick` 构建 lib 与 test；跑 `agent`、`event_bridge`、`interrupt_bus`、
  `message_supplement`、`persist_semantics`、`race_guards`、`agent_host`、`remote_agent`、`agent_session`、
  `local_host_runtime`。

**第 2 步：拆 `AgentIOBase` 与 `ClientAgentIOBase`，清掉 client 端死代码**

- `AgentIOBase` 只留连接处理（`serveConnection`、`onConnectionMessage`、`onConnectionClosed`、
  `sendOnConnection`、`reqIdSeq_`）；client 部分与 `agentId_` 搬到 `ClientAgentIOBase`。
- 删 client 端 `handleInterrupt`；`getInput` 只在 `StdIOClientAgentIO` 上；删 TUI 的 `getInput` 与
  `inputChannel_` 的遗留分支。
- 改 client 端点基类名与限定调用，改 `LocalHostRuntime`、`mode_runners`、FFI、插件通道、
  `test_remote_agent.cpp` 的 `TestIO`。
- 验证：构建 lib / test / client；跑 `remote_agent`、`jsonl_mode`、`jsonl_runner`、`tui_settings`、
  `ffi_c_api`、`plugin_agent_runtime`、`plugin_example_runtime`。

**第 3 步：`HostEndpoint` 继承 `AgentIOBase`**

- `HostEndpoint` 继承 `AgentIOBase`，`serveTransport` 改用基类收包循环，`dispatchMessage` 作为
  `onConnectionMessage`，`sendToConnection` 与 `SessionEventFanout::sendToConnection` 合并到
  `AgentIOBase::sendOnConnection`。
- 验证：跑 `agent_host`、`remote_agent`、`agent_session`、`session_sync`、`control_commands`、`boundaries`。

**第 4 步：StdIO 的中断应答**

- `StdIOClientAgentIO` 处理 `WirePendingInterrupts`：对比上一份列表，新出现的中断按原 `handleInterrupt`
  的问答流程（`InterruptHandleArg` 解析、`interruptUiPlainText`、逐控件读输入）问用户，再用
  `WireInterruptResponse` 回送；消失的条目结束问答。
- 验证：`jsonl_mode`、`remote_agent` 与新增的 stdio 中断用例。

**第 5 步：连接状态三张表合并**

- 把 `FocusTable` 与 `BroadcastWatchTable` 的状态并入 `ConnectionState`，`ConnectionTable` 成为唯一的
  连接表；`onDisconnect` 只删一条记录。
- 不动 `SessionRuntime` 里的 `sender` 参数（仍是 transport 指针）。
- 验证：`agent_host`、`remote_agent`、`agent_session`、`session_sync`。

**第 6 步：client 端重复逻辑上提**

- hello_ack 重连后重新关注：`ClientAgentIOBase` 在 `requestSessionFocus` 里记下每个会话的参数，
  第二次收到 hello_ack 时统一重发（带 `lastDeltaSeq` / `lastViewSeq`）；StdIO 与 TUI 删掉各自的副本。
- 待处理中断的跟踪：`ClientAgentIOBase` 保存最新列表并对比新旧，子类实现"怎么问用户"；
  TUI、`PluginChannelAgentIO`、`FfiClientAgentIO` 删掉各自的对比与发送代码。
- 验证：`remote_agent`、`tui_settings`、`tui_interrupt`、`ffi_c_api`、`plugin_agent_runtime`。

**第 7 步：文档**

- 更新 `docs/zh-cn/design/index.md` 远程通信一节与数据流两节、`docs/en/design/index.md` 对应章节。
- 无协议字段变化，`wire-protocol-fields.md` 与 `wire-schema.json` 不用重新生成。

## 4. 边界与兼容

- 线协议保持 v6，不新增、不修改消息字段；`wire-protocol-fields.md` 不用重新生成。
- 对外 C ABI、插件接口表、配置键不变。
- 本轮允许破坏性改动（改动尚未发布，不需要兼容旧程序与旧插件），公开头文件的类型变化：
  - `BaseAgent::runTurnAsync`、`resumeInterruptedTurnAsync`、`TurnRequest::io`、`Session::io`、
    `EventBridge` 构造参数：`std::shared_ptr<AgentIOBase>` → `std::shared_ptr<SessionIO>`；
  - `LocalHostRuntime::create` 与 `clientIO()`：`std::shared_ptr<AgentIOBase>` → `std::shared_ptr<ClientAgentIOBase>`；
  - `AgentIOBase` 上的 client 专用方法搬到 `ClientAgentIOBase`；`SessionIO` 上的方法按 §3.5 改名；
  - 删掉 `TUIClientAgentIO::handleInterrupt` / `getInput`、`StdIOClientAgentIO::handleInterrupt`、
    `EmbeddedClientAgentIO::getInput`、`SessionIOAdapter::getInput`。
- 已确认的决策：
  1. `HostEndpoint` 不改名。
  2. client 基类叫 `ClientAgentIOBase`，继承 `AgentIOBase`。
  3. `SessionIO` 方法名：`publish`、`requestInterrupt`、`registerSessionBus`、`unregisterSessionBus`、
     `hasConfirmedValues`；`interruptTimeout`、`onViewMessagesReplaced` 不变。原 `AgentIOBase` 上的
     `registerOnBus` / `unregisterFromBus` 整对搬到 `SessionIO` 并改名，`AgentIOBase` 不再保留总线注册方法。
  4. `agentId_` / `setAgentId` / `agentId()` 迁到 `ClientAgentIOBase`。
  5. client 端 `handleInterrupt` 删除；StdIO 的中断应答改走 `pending_interrupts` 列表（第 4 步）。
  6. `SessionRuntime` 直接实现 `SessionIO`，删除 `SessionIOAdapter`；`Session::io` 是强引用，运行时停止时
     （`stopImpl`）清掉。
- 所有步骤（第 1~7 步）都已确认，没有待确认项。

## 5. 验证

- 构建：每一步跑 `agent/script/windows_debug_build.bat --quick`（lib、test、client），收尾跑一次完整构建。
- 测试模块：`agent`、`agent_host`、`agent_session`、`local_host_runtime`、`remote_agent`、`session_sync`、
  `session_persistence`、`event_bridge`、`interrupt_bus`、`message_supplement`、`persist_semantics`、
  `race_guards`、`jsonl_mode`、`jsonl_runner`、`plugin_agent_runtime`、`plugin_example_runtime`、`ffi_c_api`、
  `control_commands`、`tui_settings`、`tui_interrupt`、`boundaries`、`config_keys`。
- 文档：相对链接检查；`boundaries` 的用词与分层规则检查。
- 行尾：`git ls-files --eol` 确认改过的文件是 `w/lf`。

## 6. 风险

- 测试 mock 分散在 8 个文件 10 个类，漏改一个就编译失败；编译期能发现，但要注意 `test_remote_agent.cpp`
  的 `TestIO` 是 client 端点而不是会话输出口。
- 客户端端点上的限定调用（`AgentIOBase::onPeerMessage` 等 5 处）改基类名时容易漏。
- 第 5 步改连接表的内部结构，`onDisconnect` 的顺序（先通知会话取消关注，再删连接）要保留。
- 第 6 步上提 client 公共逻辑时，TUI 的界面状态（待处理中断列表、中断弹窗）与基类列表要保持一致；
  做不动就只做 hello_ack 重连关注那一半。
- 生命周期：`SessionIO::registeredBus_` 是弱引用，析构时注销；`HostEndpoint` 仍自己持有 `io_context`
  强引用。`Session::io` 现在强引用 `SessionRuntime`，`stopImpl()` 必须把它清掉，否则运行时可能晚于
  `io_context` 析构；要加一条测试覆盖“停止后 `session->io` 为空”。
- 回滚：每一步单独提交，可单独回退；线协议与数据格式没有变化，不需要数据迁移。

## 7. 后续事项（待详细分析）：所有 agent 会话一视同仁，外部可查看

用户提出的方向：后台 agent 任务、子代理，或者说所有创建的 agent 一视同仁，都复用相同的路径，
允许外部查看，方便后续增加 client 展示、插件接口管理等。这一节只记录目标与现状事实，
详细分析留到本轮重构（第 1~7 步）之后单独做。

### 7.1 现状：三类会话各走各的路

| 类别 | 入口 | 运行时 | io / 输出 | 对外寻址 | 会话列表 |
|---|---|---|---|---|---|
| 根会话 | `session_focus` / `user_input` | `SessionRuntime` | 有（`SessionRuntime` 实现 `SessionIO`） | `(agentId, sessionId)` | `list_sessions` 列出（`kind` 空） |
| agent 会话 | `agentxx_agent_run` → `AgentHost::runAgentSession` | `AgentSessionRecord` + `driveAgentSession`（`agent_host.cpp:2553`） | 无：`request.io = nullptr`，输出走 `publishProgress` / `publishDone` 与 `lastReplyText` | 不在 `HostEndpoint` 地址表 | 不列（`SessionCatalog::listSessions()` 跳过 `kind` 非空行，`session_catalog.cpp:282`） |
| 一次性子代理 | `agentxx_subagent` / `spawnBatch` → `spawnOneTask` | 派生独立 agent，跑完即回收 | 无：`session->io` 空，HIL 冒泡到父会话总线 | 无 | 不列（`kKindSubagent`） |
| 同上下文子代理 | 同上，`sameContext` | 跑在指定 session（父会话）上 | 用父会话 | 同父会话 | 不单独存在 |

关键事实：

- `AgentSessionRecord`（`agent_host.h:126`）字段：`agentSessionId`、`agentId`（派生节点 id）、`agentType`、
  `creatorAgentId`、`creatorSessionId`、`agent`、`session`、`running`、`cancelToken`、`storeRoot`、`useSeq`、
  `lastActive`、`lastOutcome`、`lastError`、`lastReplyText`、`sink`、`waiters`。
- 输入入口 `AgentSessionInputSink`（`agent_host.h`）挂在 `Session::inputSink` 上，经
  `submitAgentSessionInput` / `resumeAgentSessionInterrupt` 走 `driveAgentSession`。
- 回收规则：`agentSessionIdleTimeout`（默认 5 分钟）、`maxAgentSessions`（默认 5），`sweepAgentSessions()`。
- 会话存储根共用：`{会话存储根}/{会话 id}/session.db`，`SessionCatalog` 按 `kind` 区分
  （`kKindSubagent` 等），`listSessions()` 跳过 `kind` 非空的行。
- `HostEndpoint::handleSessionFocus` 只认 `findAgentEndpoint(agentId)`；`AgentEndpoint::getOrCreateSession`
  会在该根下新建普通 `SessionRuntime`，与 `driveAgentSession` 是两条互斥的驱动路径。
- `async_works` 清单（`WireAsyncWorkItem`）有 `id`（= `asyncId` = 任务 agent 的 sessionId）、`kind`、
  `name`、`state`、`elapsedMs`、`queueAhead`，只推给关注所属会话的连接，只是清单。
- `AgentHost::broadcastToClients` 已有：把推送发给所有已连接客户端。
- `PendingInterruptCenter` 是进程一份（所有会话的中断询问都登记在这），`pending_interrupts` 按会话推送。
- 文档规则：`docs/zh-cn/design/index.md` 624~628 行"只有根可寻址，子代理不对外"。

### 7.2 待详细分析的问题

1. **寻址**：地址是否从 `(agentId, sessionId)` 扩成带会话类别的三元组，还是新加一对
   `agent_session_focus` / `agent_session_unfocus`。agent 会话的 `agentId` 是派生节点 id，
   与根 id 不在同一命名空间，要定怎么对外表示。
2. **运行时统一**：agent 会话 / 子代理会话是否也由 `SessionRuntime` 承载（关注表、delta 缓冲、
   重连重放、同步、中断），还是做一个只实现 `SessionIO` 的轻量包装。`driveAgentSession` 与
   `SessionRuntime::run` 能否合成一条驱动路径（队列、取消、暂停、恢复中断、轮次结果）。
3. **输入 / 中断**：`submitAgentSessionInput` / `cancelAgentSession` / `resumeAgentSessionInterrupt` 与
   `user_input` / `cancel` / `interrupt_response` 是否统一；agent 会话要有自己的 `SessionIO` 才能
   经 `PendingInterruptCenter` 问用户。
4. **生命周期**：agent 会话的空闲超时、LRU 上限、销毁规则与 `SessionRuntime` 的宽限期 / 停止规则怎么
   对齐；外部关注是否阻止回收；一次性子代理跑完即回收，外部怎么看到（要不要保留一段时间）。
5. **列表**：`list_sessions` 要不要列出 agent 会话 / 子代理会话，还是单独的列表消息或分组字段。
6. **可见性 / 权限**：对外可见是否只读、要不要鉴权（远程连接 `agentServerPublic` 已要求密码）。
7. **插件接口**：插件如何查看 / 管理这些会话（目前插件面没有会话寻址表，只有
   `agentxx_agent_*` 工具与 `events::ReqAgentRun` 等）。
8. **client 展示**：client 要展示某个任务的对话，需要订阅它的 delta / 同步 / 上下文统计；
   一次性子代理是否也要展示。

### 7.3 与本次重构的关系

不属于本次重构（第 1~7 步）。第 1 步把会话输出口 `SessionIO` 从 `AgentIOBase` 拆出来之后，
agent 会话将来实现 `SessionIO` 就能接入同一条发布路径，不用再动端点。
