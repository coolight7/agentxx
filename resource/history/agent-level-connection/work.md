# 实施记录：AgentHost 级连接与 agent-io 协议重构

方案见 [plan.md](plan.md)（v4，2026-12-17）。按 plan §6 的 6 步实施。

> **当前状态：第 1～3 步的骨架已写完，但整树尚未编译通过（见文末"停在哪里"）。**
> 已完成的部分在分支 `wip/agent-level-connection` 上，主分支不受影响。

## 进度总览

| 步骤 | 内容 | 状态 |
|---|---|---|
| 1 | 协议定稿：消息结构、`MsgType`、编解码 | **已写完**（`agent_io_transport.h`、`wire_protocol.{h,cpp}`、`conversation_types.h`）；schema 与字段文档未重新生成 |
| 2 | 拆会话运行时：`SessionRuntime` + `SessionIOAdapter` | **已写完**（`session_endpoint.cpp`，随第 3 步一起） |
| 3 | host 端点：`HostEndpoint` + `AgentEndpoint`、关注集合、路由 | **服务端已写完**（`host_endpoint.{h,cpp}`、`session_endpoint.cpp`）；`AgentHost` / `AgentServer` / `AgentSessionRuntime` 已改接；旧 `session_server_agent_io.{h,cpp}` 已删除 |
| 4 | 客户端与运行形态：TUI、FFI、控制面、插件通道、jsonl | **未开始** |
| 5 | 控制面上移 host | **未开始** |
| 6 | 清理与验证：测试、文档、生成物 | **未开始** |

## 已完成的内容（文件一级）

### 协议 v6（plan §4）

- `agent/lib/include/agentxx/agent/io/agent_io_transport.h`：整体重写。
  - 新增 `WireAgentInfo`、`WirePluginInfo`、`WireReply`、`WireReplyReason`、`WireBroadcastValue`、
    `WireAgentList`、`WireSessionFocus`、`WireSessionUnfocus`、`WireModelList`、`WireData*`（应答 data）；
    `WireAddModel` → `WireModelAdd`、`WireRemoveModel` → `WireModelRemove`、`WireSetFullAuth` →
    `WirePermissionSet`；`WireContextStats` 去掉 `sessionTitle` / `asyncWorks`；所有会话级消息补
    `agentId` / `sessionId`；`WireHostToolCall` 改用 `reqId`。
  - 删除 `WireAck`、`WireInputAck`、`WireSwitchSession`、`WireGetModel`、`WireGetPermissionState`、
    各种 `*Result` / `*Page` / `*List` 专用应答、`WireHostToolResult`。
  - `WireProtocol::kVersion = kMinVersion = 6`；能力表去掉 `input.ack` / `queue.state`，新增
    `kCapHostTools`；`WireConnectionStage::Unbound` 删除；`WireErrorCode` 改为字符串码
    （`not_handshaken` / `unknown_type` / `bad_frame` / `internal`）。
- `agent/lib/include/agentxx/agent/conversation_types.h`：`WireDelta` 增加 `agentId` + `sessionId`；
  `WireSyncPayload` 增加 `agentId`。
- `agent/lib/include/agentxx/agent/io/wire_protocol.h` + `agent/lib/src/agent/wire_protocol.cpp`：
  `MsgType` 常量按 v6 消息目录重写；所有消息的 `toJson` / `fromJson`、`serialize` / `deserialize`
  与反序列化表按新目录重写；`delta` 信封仍用 `kind` 携带 op（与旧协议相同）。
  - 新增 `replyData*ToJson` / `replyData*FromJson`（`WireDataFocus` / `UserInput` / `Model` /
    `Title` / `Name` / `Permission` / `SessionList` / `HostToolRegister` / `HostToolUnregister` /
    `AppendComponents` / `ContextMessages` / `ViewMessages` / `ListDir` / `HostToolResult`）。
  - 新增 `modelAddOfConfig` / `modelConfigOfModelAdd`（原 `addModelOfConfig` / `addModelToConfig`）。
- `agent/lib/include/agentxx/agent/io/context_stats_wire.h` + `.cpp`：
  `toWireContextStats` 去掉 `sessionTitle`；`makeWireContextStats` 不再填 `asyncWorks`；
  新增 `makeWireAsyncWorks(ctx, sessionId)`。

### 服务端端点（plan §3）

新文件（替代 `session_server_agent_io.{h,cpp}`，后者已删除）：

| 文件 | 内容 |
|---|---|
| `agent/lib/include/agentxx/agent/io/host_endpoint.h` | `SessionKey`、`ClientRole`、`EndpointConfig`、`SessionIOAdapter`、`SessionRuntime`、`AgentEndpoint`、`HostEndpoint` 声明 |
| `agent/lib/src/agent/io/session_endpoint.cpp` | `SessionIOAdapter` + `SessionRuntime`（队列/轮次/同步/中断/输入记录/压缩/后台任务/宽限） |
| `agent/lib/src/agent/io/host_endpoint.cpp` | `HostEndpoint`（连接表、关注集合、路由、hello、广播订阅、根挂载通知）+ `AgentEndpoint`（每根分组：会话表、模型/权限/host tool/组件清单、插件事件订阅） |

要点：

- 连接状态在 `HostEndpoint::connections_`（`transport → ConnectionState`），含角色、能力、
  关注集合 `SessionKey → FocusState{historyTail}`、进程级广播订阅、按 agentId 分组的 host tool 名表。
- 路由：host 级（hello / broadcast_watch / reply）直接处理；agent 级按 `msg.agentId`；
  会话级按 `(agentId, sessionId)` 经 `AgentEndpoint::routeSessionMessage` 转到 `SessionRuntime`。
- 应答统一走 `HostEndpoint::replyOk/replyFail(sender, reqId, ...)`（`sender` 显式传进来，不按 reqId 反查连接）。
- 出站：`publishSession`（只发关注该会话的连接）、`publishAgent` / `publishHost`（所有连接）。
- `SessionRuntime::sendFocusState(transport, focus, firstOfAgent)` 承接原 `handleHello` 的同步策略
  （delta 重放 → 增量补拉 → 尾窗/完整），并随后推 `model_info` / `context_stats` / `async_works` /
  `queue_update`（能力允许时）/ 该根首个关注会话时补 `model_list` + `permission_state` / 未解决的中断询问。
- `SessionIOAdapter::sendToPeer` 给会话级消息补 `agentId` + `sessionId` 后交给 `SessionRuntime::publishFromSession`
  （delta 重放缓冲与 seq 判据沿用原实现）。
- 删除：`switchSession`、`stashWhileSwitching`、`replayStashedWhileSwitching`、`acceptSessionScope`。
- `HostEndpoint::ServeOptions::firstMessage`：接入方（`AgentServer` 为鉴权）先读走的 hello 原样交给端点。
- `HostEndpoint::submitLocalMessage(msg, reqId)`：无客户端连接时本地投递（给 `AgentSessionRuntime` 用）。

### AgentHost / AgentServer / AgentSessionRuntime

- `AgentHost`（`agent_host.{h,cpp}`）：新增 `endpoint()`（按需创建并补登记已挂载根）、
  `setEndpointConfig`、`primaryAgentId()`、`setControlPlane` / `controlPlane()`；
  `mountRoot` / `unmountRoot` 通知端点（`onRootMounted` / `onRootUnmounted`）。
- `AgentServer`（`agent_server.{h,cpp}`）：改为持有 `AgentHost`；`serveTransport` 鉴权后把连接交给
  `host->endpoint()->serveTransport(transport, options)`（`firstMessage` 带上已读的 hello）；
  删除 `controllers_` / `getOrCreateController` / `controllerFor`；构造时把 `Config` 里的连接默认值写进端点配置。
- `AgentSessionRuntime`（`session_runtime.{h,cpp}`）：改为 host 运行壳 —— 建/复用 host、加载插件、
  `init()`、`attachRoot`、把进程内 channel 接到 `host->endpoint()`，客户端发 `hello` + `session_focus`；
  控制面改取 `host->controlPlane()`；关闭走 `stopChannel_`，收尾调 `endpoint->shutdownSessions()`。
  `serverIO()` 已删除（改 `endpoint()`）。

## 停在哪里

**整树当前编译不通过。** 最后一次 `agent/script/windows_debug_build.bat --quick`：588 条编译错误，
全部在**还没改的消费方文件**里（新协议把它们用的消息类型删掉/改了名），按错误数排序：

| 文件 | 错误数 | 要做的改动 |
|---|---|---|
| `agent/lib/src/ffi/ffi_runtime.cpp` | 97 | 控制面/端点上移后的 FFI 运行时接入 |
| `agent/lib/src/control/commands_session.cpp` | 85 | 命令按 `(agentId, sessionId)` 寻址、`reply` 解析 |
| `agent/lib/src/ffi/ffi_client_io.cpp` | 82 | 客户端端点改 v6（关注集合、`reply` 分发） |
| `agent/lib/src/control/commands_app.cpp` | 70 | 同上（app/session 命令） |
| `agent/lib/src/ffi/ffi_ops.cpp` | 51 | `session.switch` 只改本地绑定、取 host 控制面 |
| `agent/lib/src/control/control_client_io.cpp` | 43 | 一条控制连接（按 `(agentId, sessionId)` 存状态） |
| `agent/lib/src/agent/io/ws_io_transport.cpp` | 36 | 客户端 hello 去掉 sessionId；去掉 `updateReconnectSessionId` |
| `agent/lib/src/plugin/plugin_channel_agent_io.cpp` | 9 | 通道接 host 端点 |
| `agent/lib/src/control/control_plane.cpp` | 3 | 上移 host、删 `sessions_` / `controlIoFor` / `resolver_` |
| `agent/lib/src/agent/io/jsonl_io_transport.cpp` | 2 | 去掉 `WireErrorCode` 整数码 |
| `agent/lib/src/agent/io/agent_io.cpp` | 2 | 客户端请求方法改 v6 构造 |
| `agent/lib/include/agentxx/agent/io/ws_io_transport.h` | 2 | 去掉 `updateReconnectSessionId` |

此外还没动但一定会报错的文件（本次构建尚未编到）：`agent/client/src/io/tui/agent_tui.{h,cpp}`、
`agent/client/main.cpp`、`agent/client/src/mode_runners.cpp`、`agent/client/src/io/jsonl/jsonl_mode.cpp`、
`agent/benchmark/bench_resource*.cpp`、`agent/lib/src/agent/{base_agent,agent_runner,async_work}.cpp`、
`agent/lib/src/event/event_stream.cpp`、`agent/lib/src/middlewares/{permission,summarization}.cpp`、
`agent/lib/include/agentxx/agent/context.h`（`controlPlane` 成员）、`plugin_manager_runtime.cpp` /
`plugin_manager_vtable.cpp`，以及全部直接构造 `SessionServerAgentIO` 的测试模块（见下）。

### 接续实施顺序（建议）

1. 先把库（libagentxx）编过：`ws_io_transport`、`agent_io`、`plugin_channel_agent_io`、
   `control_*`/`commands_*`、`ffi_*`、`event_stream`/`summarization`/`permission`/`base_agent`/
   `agent_runner`/`async_work`/`context.h`。
   - `context.h` 的 `AgentContext::controlPlane` 删除，改用 `host->controlPlane()`。
   - `agent_runner.cpp:89`、`agent_host.cpp` 里取 `interruptTimeout()` 的 `dynamic_cast<SessionServerAgentIO*>`
     改成调 `AgentIOBase::interruptTimeout()`（本次已加该虚函数）。
2. 再编客户端：`agent_tui.{h,cpp}`（`onPeerMessage` 的 visit、`switchToSession` → `session_unfocus` +
   `session_focus`、删 `followServerSession`）、`mode_runners.cpp`、`main.cpp`（启动顺序：先建 host、
   `AgentServer(host, cfg)`、`setupControlPlane(host)`）、`jsonl_mode.cpp`、`benchmark`。
3. 控制面上移 host（plan §5）：`ControlPlane::create(host, cfg)`、一条控制连接、`CommandCall.agentId`、
   `agent.list` 新命令、删 `ui.switch`、插件命令注册到 host 控制面。
4. 测试夹具改走新入口（原先直接 `std::make_shared<SessionServerAgentIO>(ex, agent, cfg)`）：
   `test_remote_agent`（61 处）、`test_session_sync`、`test_input_delivery`、`test_session_admin`、
   `test_session_persistence`、`test_session_runtime`、`test_shutdown_stages`、`test_agent`、`test_cancel`、
   `test_event_delivery`、`test_jsonl_mode`、`test_prompt_stability`、`test_async_work`、
   `test_wire_roundtrip`、`test_wire_schema`（示例按新协议重写）、`ffi_c_api`、`control_*`。
5. 生成物与文档：`AGENTXX_UPDATE_WIRE_SCHEMA=1` 重新生成 `agent/schema/wire-schema.json` 与
   `docs/zh-cn/design/wire-protocol-fields.md`；更新 `docs/zh-cn/design/index.md`（远程通信一节）、
   `control-plane.md`、`plugins.md`、`ffi.md`、`tui.md` 及英文对应章节。

### 已知坑

- 构建用**安装前缀**里的头文件（`agent/build/windows-debug/agentxx-project-install/include/...`）：
  改了 `agent/lib/include` 之后要 `cmake --install`（或走完整构建），否则内层工程仍看到旧头文件
  （这次日志里还出现了 `session_server_agent_io.h` 的旧安装副本）。
- `SessionRuntime` 的回复路径全部显式带 `sender`（发起连接）；`replyOk(sender, reqId, data)` /
  `replyFail(sender, reqId, reason, error)`。加新的请求处理时不要漏传 `sender`。
- `SessionIOAdapter::sendToPeer` 会给空地址补 `agentId` / `sessionId`，共享代码（`event_stream.cpp`、
  `summarization.cpp`）产出的 `context_stats` 不需要自己填地址。
- `agentxx::agent::io::makeWireContextStats` 仍保留原签名（不再填 `asyncWorks`），
  `async_works` 由 `SessionRuntime` 单独推。
