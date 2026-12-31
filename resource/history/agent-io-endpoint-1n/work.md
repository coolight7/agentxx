# 实施记录

## 进度

- [x] 现状调查与重构规划（2026-12-31）：读代码并写出 [plan.md](plan.md)，未改代码
- [x] 按确认意见更新规划（2026-12-31）：`HostEndpoint` 不改名、`ClientAgentIOBase`、`SessionIO` 方法改名、
  `agentId_` 迁到 client、补 §2.7 复杂度复查；`SessionRuntime` 直接实现 `SessionIO`（删 `SessionIOAdapter`）
- [x] 追加后续事项（plan.md §7）：所有 agent 会话一视同仁、外部可查看，待详细分析（不属于本次重构）
- [x] 第 1 步：新增 `SessionIO`，`SessionRuntime` 直接实现它，改 lib 与测试里的引用
- [x] 第 2 步：拆 `AgentIOBase` 与 `ClientAgentIOBase`，清 client 端死代码
- [x] 第 3 步：`HostEndpoint` 继承 `AgentIOBase`，收包循环与发送合并
- [x] 第 4 步：StdIO 的中断应答改走 `pending_interrupts`
- [x] 第 5 步：连接状态三张表合并
- [x] 第 6 步：client 端重复逻辑上提
- [x] 第 7 步：更新设计文档与 `AGENTS.md`

## 现状调查与重构规划

- 阅读：`agent/lib/include/agentxx/agent/io/agent_io.h`、`host_endpoint.h`、`transport.h`、
  `embedded_client_agent_io.h`、`plugin_channel_agent_io.h`、`local_host_runtime.h`、`focus_table.h`、
  `broadcast_watch_table.h`、`connection_table.h`、`session_inbox.h`、`session_event_fanout.h`、
  `agent/lib/src/agent/io/agent_io.cpp`、`session_endpoint.cpp`、`host_endpoint.cpp`、
  `session_event_fanout.cpp`、`local_host_runtime.cpp`、`base_agent.cpp`、`agent_runner.cpp`、
  `stream/event_bridge.cpp`、`session_store_hooks.cpp`、`nodes/session_context.cpp`、
  `middlewares/summarization.cpp`、`plugin/plugin_mount_session.cpp`、`agent_host.cpp`、
  `agent/client/src/mode_runners.cpp`、`agent/client/src/io/stdio/agent_stdio.cpp`、
  `agent/client/src/io/tui/agent_tui_endpoint.cpp`、`docs/zh-cn/design/index.md`、
  测试里的 10 个测试用 IO 类
- 产出：分析结论写入 [index.md](index.md) 与 [plan.md](plan.md) §2；重构方案见 plan.md §3；
  复杂度复查见 plan.md §2.7
- 验证：未改代码，没有构建与测试

## 第 1 步：`SessionIO`（2026-12-31）

改动：
- 新增 `agent/lib/include/agentxx/agent/io/session_io.h`、`agent/lib/src/agent/io/session_io.cpp`：
  `SessionIO` 接口（`publish` / `requestInterrupt` / `interruptTimeout` / `onViewMessagesReplaced` /
  `registerSessionBus` / `unregisterSessionBus` / `hasConfirmedValues`），中断与权限的总线接线从
  `AgentIOBase` 搬到这里。
- `agent_io.h` / `agent_io.cpp`：删 `registerOnBus` / `unregisterFromBus` / `confirmedValues` 与
  `registeredBus_` / `interruptServerId_` / `permissionServerId_`，析构改为默认；类注释去掉
  `SessionIOAdapter` / `SessionRuntime` 的说法。
- `host_endpoint.h`：删 `SessionIOAdapter`；`SessionRuntime` 公开继承 `SessionIO`，删 `ioAdapter()` 与
  `ioAdapter_`；`handleInterrupt` 改名 `requestInterrupt`（带 `sessionId`）；原私有 `publish` 改名
  `publishToConnections`，新增 `publish(WireMessage)`（`SessionIO` 实现：补地址后交给 `publishFromSession`）；
  `interruptTimeout` / `onViewMessagesReplaced` 加 `override`。
- `session_endpoint.cpp`：删 `SessionIOAdapter` 实现与 `ioAdapter()`；`publish` / `requestInterrupt` 按上面实现；
  轮次与恢复中断传 `shared_from_this()`；`stopImpl()` 里清掉指向自己的 `session->io`。
- 类型跟随：`base_agent.{h,cpp}`、`context.h`、`context.cpp`、`stream/event_bridge.{h,cpp}`、
  `session_store_hooks.cpp`、`summarization.cpp`、`nodes/session_context.cpp`、`agent_runner.{h,cpp}`、
  `plugin_mount_session.cpp`（补 `session_io.h` include）；`sendToPeer` → `publish`，`registerOnBus` →
  `registerSessionBus`。
- 测试：9 个会话输出口 mock 改继承 `SessionIO`（`test_agent.cpp`、`test_agent_host.cpp`、
  `test_event_bridge.cpp`、`test_interrupt_bus.cpp`、`test_message_supplement.cpp`、
  `test_persist_semantics.cpp`、`test_race_guards.cpp`），删 `onDelta` / `onSync` / `getInput`；
  `test_remote_agent.cpp` 的 `rt->handleInterrupt` → `rt->requestInterrupt(rt->sessionId(), ...)`、
  `sess->io = rt->ioAdapter()` → `sess->io = rt`；`test_session_persistence.cpp` 的
  `sessionIO->ioAdapter()` → `sessionIO`；`test_agent.cpp` / `test_agent_host.cpp` /
  `test_interrupt_bus.cpp` 的 `registerOnBus` → `registerSessionBus`。

验证：
- `agentxx_static` / `agentxx_shared` 编译通过。
- `agentxx_test` 链接通过（当时工作区另一处 UI 改造未完成，曾暂时编不过；那边修好后链上了）。
- 先用 nested 目录的 `agentxx_test.exe` 跑：`event_bridge` 263、`interrupt_bus` 217、
  `persist_semantics` 35、`agent_session` 243、`local_host_runtime` 95、`race_guards` 68、
  `message_supplement` 95、`agent_host` 289、`agent` 246、`remote_agent` 451，全部通过（0 失败）。

## 第 2 步：拆 `AgentIOBase` 与 `ClientAgentIOBase`（2026-12-31）

改动：
- `agent_io.h`：`AgentIOBase` 只留连接处理（`nextReqId` / `sendOnConnection` / `serveConnection` /
  `onConnectionMessage` / `onConnectionClosed` / `reqIdSeq_`）；新增 `ClientAgentIOBase : AgentIOBase`，
  搬入原 client 部分（`setTransport` / `transport` / `sendToPeer` / `runTransportLoop` / `setAgentId` /
  10 个请求方法 / `sendUserInput` / `onServerReady` / `onRuntimeStopping` / `onServerProgress` /
  `setEventSink` / `eventSink` / `onDelta` / `onSync` / `onTurnResult` / `onContextStats` /
  `onPeerMessage` / `emitEventSink`）。删除 `getInput`、`handleInterrupt`、`interruptTimeout`、
  `onViewMessagesReplaced`（后两个已在 `SessionIO`）。
- `agent_io.cpp`：只剩 `~AgentIOBase`、`sendOnConnection`（判空、判活、比较发送状态）、
  `serveConnection`（收包循环，含 `inputEnded()` 分支）；新建 `client_io.cpp`：`ClientAgentIOBase` 的实现
  （`runTransportLoop` 改走 `serveConnection`，`sendToPeer` 改走 `sendOnConnection`）。
- TUI：`TUIClientAgentIO` 基类改 `ClientAgentIOBase`；删 `getInput` / `handleInterrupt` 实现与声明、
  `inputChannel_` 成员与 `LineChannel` 别名、`sendUserInputLocked` 里无 transport 的 else 分支、
  `agent_tui.cpp` 里的创建与关闭；限定调用改 `ClientAgentIOBase::`。
- StdIO：基类改 `ClientAgentIOBase`；`getInput` 与 `handleInterrupt` 去掉 `override`（保留为本类方法，
  `handleInterrupt` 的问答代码等第 4 步搬）；限定调用改 `ClientAgentIOBase::`。
- Embedded：基类改 `ClientAgentIOBase`；删 `getInput` / `handleInterrupt` 声明与实现；
  `plugin_channel_agent_io.cpp` / `ffi_client_io.cpp` 的限定调用改 `ClientAgentIOBase::`。
- 类型跟随：`local_host_runtime.{h,cpp}`、`mode_runners.cpp` 的 `clientIO` 改为
  `std::shared_ptr<ClientAgentIOBase>`；测试的 `TestIO` 改继承 `ClientAgentIOBase` 并删
  `getInput` / `handleInterrupt`；相关注释里的 `AgentIOBase` 改为 `ClientAgentIOBase`。

验证：
- `agentxx_static` 编译通过；`cmake --install` 后 `agentxx_client` 编译链接通过（`agentxx.exe`）。
- 从 `agent/build/windows-debug/exec/agentxx_test.exe` 跑（nested Debug 目录没有 `plugins/`，
  插件类用例会因找不到插件目录失败）：`jsonl_mode` 78、`jsonl_runner` 18、`tui_settings` 2041、
  `ffi_c_api` 630、`plugin_agent_runtime` 218、`plugin_example_runtime` 50、`plugin_example_chatbot` 271，
  全部通过（0 失败）；`remote_agent` 在第 1 步已跑过 451 通过。

## 第 3 步：`HostEndpoint` 继承 `AgentIOBase`（2026-12-31）

改动：
- `host_endpoint.h`：`HostEndpoint : public AgentIOBase`；删 `sendToConnection` 声明（用基类的
  `sendOnConnection`）；`dispatchMessage` 改名 `onConnectionMessage`（override）并加 `onConnectionClosed`
  （override，调 `onDisconnect`）。
- `host_endpoint.cpp`：`serveTransport` 登记连接、处理 `firstMessage` 后改调 `serveConnection(transport)`
  （原来的收包 while 循环、`inputEnded()` 分支与 `onDisconnect` 调用删掉）；删 `HostEndpoint::sendToConnection`
  定义；`dispatchMessage` 定义改 `onConnectionMessage`；新增 `onConnectionClosed`。
- `agent_io.h`：`sendOnConnection` 改为 `static`（不依赖端点实例，供 `SessionEventFanout` 复用）。
- `session_event_fanout.h` / `.cpp`：删 `SessionEventFanout::sendToConnection`，`replyOk` / `replyFail` 改调
  `AgentIOBase::sendOnConnection`。
- 调用点跟随：`host_endpoint.cpp` 内多处、`session_endpoint.cpp`（`sendSyncTo` 等）、
  `agent_host_tool_bridge.cpp`、`agent_model_permissions.cpp`、`broadcast_watch_table.cpp` 的
  `sendToConnection` → `sendOnConnection`。

验证：
- `agentxx_static` 编译通过；`agentxx_client` 编译链接通过。
- `agent_host` 350、`agent_session` 243、`remote_agent` 451、`session_sync` 61、`control_commands` 446，
  全部通过。
- `boundaries` 仅剩 5 条规则 15 违规，均在 `agent/third_party/cxx_pluginxx_ui/`（另一处 UI 改造刚改的文件），
  与本次改动无关；其余规则全部通过。

## 第 4 步：StdIO 的中断应答改走 `pending_interrupts`（2026-12-31）

改动：
- `agent_stdio.h`：`StdIOClientAgentIO` 加 `enable_shared_from_this`；删 `handleInterrupt` 声明；
  新增输入分发成员（输入泵、普通输入 channel、问答 channel、待处理中间列表与问答队列、`askingInterruptId_`）
  及 `ensureInputPump` / `inputPump` / `updatePendingInterrupts` / `startNextInterruptQuestion` /
  `finishInterruptQuestion` / `askInterrupt` / `readQuestionLine`。
- `agent_stdio.cpp`：
  - `getInput` 改为从输入泵的普通输入 channel 取行（启动输入泵）；输入泵从 `StdinReader` 读行，
    问答进行中把行交给问答，否则交给普通输入；EOF 时关掉两个 channel。
  - `onPeerMessage` 处理 `WirePendingInterrupts`：新增的中断入队问答，消失的（正在问或排队的）取消。
  - 原 `handleInterrupt` 的问答流程搬进 `askInterrupt`（`item.node` / `item.argJson` 代入，
    读行改 `readQuestionLine`，返回空 = 中断已消失则不再问、不发应答）；问答完成后发
    `WireInterruptResponse`。

验证：
- `agentxx_client` 编译链接通过。
- `jsonl_mode` 78、`jsonl_runner` 18、`remote_agent` 451，全部通过。
- 未新增 stdio 问答用例（要模拟 stdin 行与捕获 stdout）；人工不验证。

## 第 5 步：连接状态三张表合并（2026-12-31）

改动：
- `connection_table.h`：`SessionKey` / `FocusState` / `BroadcastWatchState` 搬进来（原在 `focus_table.h`
  与 `broadcast_watch_table.h`）；`ConnectionState` 加 `focuses`（会话地址 -> 历史尾窗）与 `broadcasts`
  （订阅号表 + 等声明的订阅）；`ConnectionTable` 新增 `setFocus` / `eraseFocus` / `isFocused` /
  `focusesAnyOf` / `eraseFocusAgent` / `forEachFocused` / `findBroadcasts`，`all()` 加可改重载，
  新增私有 `stateFor()`（兼供 `hostToolsOf` 用）。
- `connection_table.cpp`：实现上述关注集合方法与 `findBroadcasts`。
- `session_event_fanout.h` / `.cpp`：构造只收 `ConnectionTable&`，`publishSession` 改调
  `connections_.forEachFocused(...)`；删 `focuses_` 成员。
- `host_endpoint.h`：删 `focus_table.h` / `broadcast_watch_table.h` 的 include 与 `friend class
  BroadcastWatchTable`；删 `focuses_` 与 `broadcastWatch_` 成员，`fanout_{connections_}`；
  新增私有 `handleBroadcastWatch` / `onBroadcastDeclared` / `unsubscribeBroadcasts` /
  `sendBroadcastValue`。
- `host_endpoint.cpp`：`onDisconnect` 改为先取记录，卸 host tool 注册、退订广播、记下关注过的
  会话地址，再 `connections_.remove()` 一次删记录，最后逐会话 `onFocusDetached`；
  `onRootUnmounted` / `focusSession` / `unfocusSession` / `isFocused` / `focusesAnySessionOf` /
  `publishSessionSyncAll` / 消息路由改调 `connections_` 的同名方法与 `onBroadcastDeclared` /
  `handleBroadcastWatch`。
- 新增 `agent/lib/src/agent/io/host_endpoint_broadcast.cpp`：原 `BroadcastWatchTable` 的三段处理
  搬成 `HostEndpoint` 的成员（订阅/退订与应答、频道声明后补订阅、断开时退订）。
- 删掉 `focus_table.h` / `focus_table.cpp` / `broadcast_watch_table.h` / `broadcast_watch_table.cpp`。

验证：
- `agentxx_static` 编译通过；`cmake --install` 后 `agentxx_client` 编译链接通过。新增
  `host_endpoint_broadcast.cpp` 被 CMake 的 `src/*.cpp` 扫描自动纳入，不用改构建脚本。
- `agent_host` 350、`agent_session` 243、`local_host_runtime` 95、`remote_agent` 451、
  `session_sync` 61、`agent` 246，共 1446 通过 0 失败；`event_bridge` 263、`interrupt_bus` 217、
  `race_guards` 68、`message_supplement` 95、`persist_semantics` 35、`control_commands` 446、
  `jsonl_mode` 78，共 1202 通过 0 失败。
- 编译时 `agent_io.h` 的 `onConnectionClosed` 未命名参数报警告 C4100（第 2 步引入），留到第 6 步
  改 `agent_io.h` 时一并消掉。

## 第 6 步：client 端重复逻辑上提（2026-12-31）

改动：
- `agent_io.h`：`ClientAgentIOBase` 新增 `handleHelloAck`（首次只记下；重连后再收到时按上次关注的参数
  给每个会话重发关注，带 `transport_->lastDeltaSeq()` / `lastViewSeq()`）、
  `handlePendingInterrupts`（对比新旧全量列表，新出现的先调 `onInterruptAppeared`，消失的再调
  `onInterruptDisappeared`），两个虚回调默认空实现；新增成员 `focusRequests_`（会话 id ->
  `historyTail` / `language`）、`helloAckSeen_`、`pendingInterrupts_`；`onConnectionClosed` 的未命名参数
  顺带消掉 C4100 警告。
- `client_io.cpp`：`requestSessionFocus` 记下参数（`language` 为空归一成 `en`）、`requestSessionUnfocus`
  删掉记录；新增 `handleHelloAck` / `handlePendingInterrupts` 的实现。
- TUI：`onHelloAck` 删掉手写的重关注与 `helloAckSeen_`，改调 `ClientAgentIOBase::handleHelloAck`；
  `agent_tui.h` 删 `helloAckSeen_`。
- StdIO：`WireHelloAck` 分支改调基类 `handleHelloAck`，删 `helloAckSeen_`；`WirePendingInterrupts` 分支改调
  `handlePendingInterrupts` 后 `startNextInterruptQuestion`；`updatePendingInterrupts` 拆成
  `onInterruptAppeared`（入队）/ `onInterruptDisappeared`（关掉正在问的 channel、从队列去掉），
  删 `pendingInterrupts_`。
- `PluginChannelAgentIO` / `FfiClientAgentIO`：`WirePendingInterrupts` 分支改调 `handlePendingInterrupts`，
  原来的新增 / 过期处理搬进 `onInterruptAppeared` / `onInterruptDisappeared`（前者仍只关心本通道会话），
  删 `seenPendingInterrupts_`。
- `tui_context.h`：补上第 2 步漏提交的一行注释（`AgentIOBase::requestRenameSession` →
  `ClientAgentIOBase::requestRenameSession`）。

验证：
- `agentxx_static` / `agentxx_client` / `agentxx_test` 均编译链接通过。
- `ffi_c_api` 630、`tui_settings` 2041、`tui_interrupt` 155、`jsonl_runner` 18、`agent_host` 350、
  `local_host_runtime` 95、`control_commands` 446、`remote_agent` 451、`session_sync` 61、
  `plugin_agent_runtime` 218、`jsonl_mode` 78，共 4543 通过 0 失败。
- `boundaries` 26 通过 0 失败。

## 第 7 步：设计文档与 `AGENTS.md`（2026-12-31）

改动：
- `docs/zh-cn/design/index.md`：远程通信一节（连接表、`ConnectionTable` 含关注集合与广播订阅）；
  整体架构图与两节数据流（`ClientAgentIOBase`、`onConnectionMessage`、`SessionIO::publish`）；
  第 3 节重写为 `AgentIOBase`（只做连接处理）/ `ClientAgentIOBase`（client 端点操作与被动回调，含
  `handleHelloAck` / `handlePendingInterrupts`）/ `SessionRuntime` 实现 `SessionIO` / `HostEndpoint`
  （连接表带关注集合与广播订阅）；事件产出路径改成 `SessionIO`；`Session::io` 类型、
  `sendToPeer` 返回 false 的说明、源码目录树（删 `focus_table.h` / `broadcast_watch_table.h`，加
  `session_io.h`）与文末类图。
- `docs/en/design/index.md`：同步上述各节。
- `docs/zh-cn/design/ffi.md` 与 `docs/en/design/ffi.md`：端点框名改成 `ClientAgentIOBase`。
- `docs/zh-cn/design/verification.md` 与 `docs/en/design/verification.md`：`AgentIOBase::registerOnBus`
  改为 `SessionIO::registerSessionBus`。
- `AGENTS.md` §2：`HostEndpoint` / `SessionRuntime` 一条补连接表位置与 `SessionIO`；`AgentIOBase` 一条
  拆成 `AgentIOBase` / `ClientAgentIOBase`，另加 `SessionIO` 一条。

验证：
- `boundaries`（含用词规则 15 扫 docs）跑一次全过。
- 未新增或改动链接，没有链接检查项；协议字段未变，生成物不用重生成。

## 遗留事项

- 所有步骤（第 1~7 步）已确认，无待确认项。
- 后续事项（不属于本次重构，待详细分析）：后台 agent 任务、子代理等所有创建的 agent 会话
  一视同仁、走同一条寻址与运行时路径、允许外部查看（client 展示、插件接口管理），见 plan.md §7。
