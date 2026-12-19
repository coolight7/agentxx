# 实施记录：AgentHost 级连接与 agent-io 协议重构

方案见 [plan.md](plan.md)（v4，2026-12-17）。按 plan §6 的 6 步实施。

> **当前状态（2026-12-19）：全部完成。**
> 已完成：协议 v6、服务端端点、`AgentHost`/`AgentServer`/`AgentSessionRuntime`、控制面上移 host、
> FFI、客户端（TUI / stdio / jsonl / 插件通道 / 模式入口）、测试与基准迁移、schema 与字段文档、
> 中英文设计文档。分支 `wip/agent-level-connection`，主分支不受影响。
> 引用环（`HostEndpoint` ↔ `AgentHost`）已修，见文末「引用环修复」。

## 进度总览

| 步骤 | 内容 | 状态 |
|---|---|---|
| 1 | 协议定稿：消息结构、`MsgType`、编解码 | **已写完**（`agent_io_transport.h`、`wire_protocol.{h,cpp}`、`conversation_types.h`）；schema 与字段文档未重新生成 |
| 2 | 拆会话运行时：`SessionRuntime` + `SessionIOAdapter` | **已写完**（`session_endpoint.cpp`，随第 3 步一起） |
| 3 | host 端点：`HostEndpoint` + `AgentEndpoint`、关注集合、路由 | **已完成**（`host_endpoint.{h,cpp}`、`session_endpoint.cpp`）；`AgentHost` / `AgentServer` / `AgentSessionRuntime` 已改接；旧 `session_server_agent_io.{h,cpp}` 已删除 |
| 4 | 客户端与运行形态：TUI、FFI、控制面、插件通道、jsonl | **已完成**（`agent/lib` 与 `agent/client` 均编译通过） |
| 5 | 控制面上移 host | **已完成**（`ControlPlane::create(host, cfg)`、一条控制连接、`CommandCall.agentId`、`agent.list`） |
| 6 | 清理与验证：测试、文档、生成物 | **已完成**（全量测试通过，中英文文档同步，schema 与字段文档已重新生成） |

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

### 第 4 步：客户端与运行形态（`agent/client`）

- `agent/lib/include/agentxx/agent/io/agent_io.h` + `agent_io.cpp`：请求方法改返回 `reqId`
  （`requestCancel` / `requestSelectModel` / `requestAppendComponentInfo` /
  `requestViewMessagesPage` / `requestSessionListPage` / `requestRenameSession` / `sendUserInput`），
  调用方用它把应答配对；新增 `requestSessionFocus(sessionId, historyTail, language)` /
  `requestSessionUnfocus(sessionId)`。
- `agent/client/src/io/tui/agent_tui.{h,cpp}`：
  - 等应答的请求表（`pendingReplies_`，按 `reqId` 存 `PendingReplyKind` + 会话/标题/模型名）；
    `onReply` 按种类分发（启动信息 / 历史分页 / 会话列表 / 改名 / 输入 / 新增模型 / 列目录）。
  - `onPeerMessage` 改成 v6：会话级推送按 `isCurrentSessionPush` 过滤；新增 `model_list` /
    `model_info` / `permission_state` / `async_works` / `session_title` / `agent_list` / `reply`
    处理；删掉 `WireInputAck` / `WireModelInfo.changed` / `WireContextMessages` 等旧分支。
  - `switchToSession` 改发 `session_unfocus`（旧）+ `session_focus`（新，尾窗 100 条 + 界面语言），
    不再重连、不换 transport；删 `followServerSession` 与重连换 sessionId 的逻辑。
  - 启动信息（MCP/Skill/Memory/插件）改在 `onServerReady` 里由 TUI 自己请求一次（记 reqId），
    这样本地与远程两条路径都能对上应答；`componentsRequested_` 防止重复请求。
  - `onHelloAck` 从 `hello_ack.agents` 取 primary 根设给 `setAgentId`；`serverWorkDir` 改由
    `session_focus` 的应答 `data.workDir` 写入。
  - 其余请求（清队列 / 删队列项 / 中断并运行下一条 / 取上下文 / 压缩上下文 / 权限设置 /
    列目录）都补上 `agentId` + `reqId`（`sendSessionRequest` 模板帮手）。
- `agent/client/src/mode_runners.cpp`：本地统一入口多收一个 `host`；远程 stdio / TUI 在
  `connect` 后用 `session_focus` 关注会话（TUI 尾窗 100 条、stdio 完整同步），删掉 hello 里的
  sessionId / `WireGetModel`。
- `agent/client/main.cpp`：三种形态都先建 `AgentHost`，`setupControlPlane(host, …)`；
  server 形态先 `AgentServer(host, srvCfg)`，协程里 `loadPluginsAsync` → `init` → `attachRoot` →
  `server->start` → 控制面接入并 `start()`。
- `agent/client/src/io/jsonl/jsonl_mode.cpp`：直接建 `AgentHost` 并把 channel 交给
  `host->endpoint()->serveTransport`，收尾等 `hasActiveWork()` 后再 `shutdownSessions()`。
- `agent/client/src/io/stdio/agent_stdio.cpp`：启动信息的应答改从 `WireReply.data` 读
  （`replyDataAppendComponentsFromJson`），其余消息委托基类。
- `agent/client/src/io/tui/components/file_picker_overlay.cpp` + `tui_context.h`：列目录回调改用
  `ServerListDirResult{ok, error, currentDir, parentDir, entries}`。
- `agent/lib/src/agent/session_runtime.cpp`：`session_focus` / `get_append_component_info` 补真实
  `reqId`（不再发 0）。
- `agent/lib/include/agentxx/agent/io/host_endpoint.h` + `.cpp`：`AgentEndpoint::hasActiveWork()` /
  `HostEndpoint::hasActiveWork()`（收尾前判有没有在跑的轮次）。

## 停在哪里

**库与客户端都能编译通过**：`agent/script/windows_debug_build.bat --quick lib` 与 `--quick client`
退出码 0（最后一次改的是 `agent_tui.cpp` 的 `onSessionListPage` 调用与 `agent_stdio.cpp` 的头文件）。

接下来（按顺序）：

1. **测试**：`--quick test` 现在会因为测试仍 include `session_server_agent_io.h` 而报错。要改的夹具：
   `test_agent`、`test_cancel`、`test_event_delivery`、`test_input_delivery`、`test_jsonl_mode`、
   `test_prompt_stability`、`test_remote_agent`（61 处）、`test_session_admin`、
   `test_session_persistence`、`test_session_runtime`、`test_session_sync`、`test_shutdown_stages`、
   `test_wire_roundtrip`、`test_wire_schema`（示例按新协议重写）、`ffi_c_api`、`control_*`。
   - 夹具统一走 `AgentHost` + `HostEndpoint::serveTransport`（或 `AgentSessionRuntime`），
     不再 `std::make_shared<SessionServerAgentIO>(ex, agent, cfg)`。
2. **生成物**：`AGENTXX_UPDATE_WIRE_SCHEMA=1` 重新生成 `agent/schema/wire-schema.json` 与
   `docs/zh-cn/design/wire-protocol-fields.md`；`test_wire_schema` 的示例按新协议改写。
3. **文档**：`docs/zh-cn/design/index.md`（远程通信一节）、`control-plane.md`、`plugins.md`、
   `ffi.md`、`tui.md` 与英文对应章节；`AGENTS.md` 里提到的接口表数量等如有变化也要改。
4. `agent/benchmark/bench_resource*.cpp` 若仍直接 `new SessionServerAgentIO` 也要改走新入口。

### 已知坑

- 构建用**安装前缀**里的头文件（`agent/build/windows-debug/agentxx-project-install/include/...`）：
  改了 `agent/lib/include` 之后要 `cmake --install`（或走完整构建），否则内层工程仍看到旧头文件。
- `SessionRuntime` 的回复路径全部显式带 `sender`（发起连接）；`replyOk(sender, reqId, data)` /
  `replyFail(sender, reqId, reason, error, data)`。加新的请求处理时不要漏传 `sender`。
- `SessionIOAdapter::sendToPeer` 会给空地址补 `agentId` / `sessionId`，共享代码（`event_stream.cpp`、
  `summarization.cpp`）产出的 `context_stats` 不需要自己填地址。
- `agentxx::agent::io::makeWireContextStats` 仍保留原签名（不再填 `asyncWorks`），
  `async_works` 由 `SessionRuntime` 单独推。
- TUI 的应答配对：只有登记过 `notePendingReply` 的 `reqId` 才会进分发；`AgentIOBase` 的请求方法
  现在都返回 `reqId`，新的调用点要用返回值登记（否则应答被当成未登记，失败时只记日志）。
- 应答里不带会话 id（`WireReply` 只有 `reqId`），所以分页/改名这类请求要把 `sessionId` 记在
  `PendingReply` 里，回来后据此判断是不是当前会话。

## 测试转换进度 (本轮)

已完成并编译通过 (除 `test_remote_agent.cpp` 外全部编译通过):

- 新增 `agent/test/include/agentxx-test/core/test_endpoint_fixture.h`：`EndpointFixture`
  (`create(agent, deltaBufferCap, initialSyncTailCount)`、`addConnection(role)` 多连接、
  `hello()/focus(sessionId, historyTail, language, lastSeq, afterViewSeq)/unfocus()/sendInput()/cancel()`、
  收件箱 `waitFor<T>(pred, ms)` / `countOf<T>()` / `waitUntil(cond)` / `sleepFor(ms)`)。
- 已转换：`test_agent`、`test_cancel`、`test_event_delivery`、`test_input_delivery`、`test_jsonl_mode`、
  `test_prompt_stability`、`test_session_admin`、`test_session_persistence`、`test_session_runtime`、
  `test_session_sync`、`test_shutdown_stages`、`test_util_misc`、`test_wire_roundtrip`、
  `test_wire_schema`、`test_async_work`、`test_tui_widget`、`test_tui_settings`、`test_jsonl_runner`。
- `test_remote_agent.cpp` (进行中)：已删除 `test_remote_protocol_roundtrip`、
  `test_session_controller_switch_session`、`test_session_switch_defers_target_requests`；
  已按新协议改写 `test_session_controller_replay*`、`interrupt_timeout`、`grace`、
  `disconnect_keeps_running`、`model_info_before_init`、`model_switch_with_next_input`、
  `one_to_many`；加了 `twire::*` JSON 构造辅助与 `makeBareAgent()`。
  **仍未改**：`test_view_messages_pagination`、`test_view_paging_with_store`、
  `test_session_controller_message_queue`、`test_session_controller_queue_resume_after_abort`、
  `test_add_model_config_via_wire`、`test_session_controller_multi_client_sync`、
  `test_session_scope_validation`、4 个 `test_remote_user_input_attachment*`，
  以及若干仍用旧协议字段的客户端测试 (hello 后的 `session_focus`、`WireReply` 应答等)。

之后：`--quick test` 清零 -> `AGENTXX_UPDATE_WIRE_SCHEMA=1 agentxx_test wire_schema` 重新生成
schema 与字段文档 -> 全量测试 -> 文档同步。

## 测试转换进度 (第二轮)

- `test_remote_agent.cpp` 全部改写完成: 多连接同步、地址校验、AgentServer 多连接、
  分页、消息队列、附件用例都换成 host 端点 + 协议 v6。
- `EndpointFixture` 现在自己推进 agent 的 io_context: `registerEndpointIo` /
  `pumpEndpointIos` (用例线程跑 io_context, 所以会话绑定的 io 线程就是用例线程),
  `send()` 之后立刻推进一次, `awaitPumping()` 用来等跑在 io_context 上的异步方法。
  各测试文件的本地 `sleepFor` / `spin` / `testSleep` / `waitFor` 都改成等待时推进。
- 库侧修复:
  - `AgentSessionRuntime`: 进程内传输对在构造时建好 (客户端 hello/focus 才不会被丢);
    没给容器时自建容器 (跳过 init 的路径也要挂根, 否则端点里没有根)。
  - `ModelProviderRegistry::cachedProvider` / `takeProviderCacheFrom`:
    `AgentHost::injectShared` 换共享注册表时把已注入的 provider 实例一并搬过去
    (测试注入的假 provider 不再因换表失效)。
- 已通过: `event_delivery`、`session_runtime`、`session_admin`、`cancel`。
- 仍失败: `input_delivery` (5 项, 收件箱恢复相关; 另: 模块跑完后进程退出时卡住)、
  `remote_agent` (30 项: 消息队列调度、会话视图分页、一对多广播、AgentServer 多连接)。

## 测试与收尾（第三轮，2026-12-19）

第二轮剩下的失败项全部清掉：会话调度（空闲时用户新输入解除暂停、宽限期满结束挂起询问、增量补拉前刷写
展示历史）、端点行为（客户端历史已是最新时回空增量、输入结束后保留连接、拒绝握手先回应答、JSONL 输入结束后保留连接、未握手连接不收推送）、FFI（调用请求号与连接共用、补齐 `model.list` 能力、`call_not_found`）、
端点夹具（补 io_context 重启与等待让出、关闭时推进 io_context）。相关提交：

- `3c8fcf2c 协议: agent-io 控制协议 v6 与服务端 host 端点改写（未编译通过）`
- `00d4fee2 协议: 控制面上移 host、FFI 与客户端端点改 v6（库编译通过）`
- `2806ecdc 客户端: TUI/stdio/jsonl 改走 host 端点与协议 v6（库与客户端编译通过）`
- `aaa8815b 测试: 会话端点测试改走 host 端点与协议 v6`
- 后续行为修复：`3b648f74`、`bf91d01e`、`1429347d`、`93dd0c6a`、`34945429`、`d3e73274`、`bd2b40f7`
- 测试夹具与字段：`8d5d6230`、`4cf796a3`、`cfc05e60`、`80fc2bf3`、`d67c31f6`
- 生成物：`03748f80 协议: 按 v6 重新生成 wire-schema 与字段文档`
- 收尾：`638c67c7 会话: 运行壳按根 id 寻址, 关闭只停本壳会话`（`AgentSessionRuntime::Config::agentId`，
  插件通道挂的根按 `root.rootId` 传；`HostEndpoint::shutdownSession` 只停本壳会话；
  `hasRunningSessions` 给收尾等待用）、`4be40b58 测试: 夹具销毁时停掉会话运行时并等驱动循环退出`、
  `4675b1ae 存储: 打开 sqlite 库先设 busy_timeout, 避免并发打开报锁`

### 收尾修复（上一轮未提交，本轮已提交）

- **重连后重新关注会话**：
  - `AgentIOTransportBase` 新增 `lastDeltaSeq()` / `lastViewSeq()`（默认 0：进程内 / JSONL 不重连）；
    `WsAgentIOTransport` 覆写，读自己记录的原子计数。
  - `TUIClientAgentIO::onHelloAck` 与 `StdIOClientAgentIO::onPeerMessage`：第一次收到成功的
    `WireHelloAck` 只记 `helloAckSeen_`（首次关注由运行壳或连接协程发）；再次收到（传输层自动重连后）
    用当前会话、`lastDeltaSeq()`、`lastViewSeq()` 发 `session_focus`（TUI 尾窗 100、带界面语言；
    stdio 尾窗 0、语言 `en`）。
- **自动标题变化推送**：`SessionRuntime::sendContextStats` 发现 `contextStats->title` 与
  `lastPublishedTitle_` 不同就 `publishTitle`；`publishTitle` 同步更新 `lastPublishedTitle_`
  （改名推新标题后，下一轮不会把旧标题再推一遍）。
  `test_session_sync.cpp` 新增 `test_auto_title_push`（首轮推自动标题、第二轮不重复、
  改名推一次、再跑一轮仍不重复）。
- **基准迁移**：`bench_resource.cpp`、`bench_resource_real.cpp` 改走 `AgentSessionRuntime`
  （`Config` + `start()`/`stop()` + `onStopped`）与 v6（`WireHello{token, protocolVersion, capabilities}`、
  `requestSessionFocus`、`requestViewMessagesPage`、`findSessionRuntime` 取队列与轮次状态）；
  已编过并链接，未实际运行基准。
- **文档**：`docs/zh-cn/design/{index,control-plane,events,ffi,tui,roadmap,benchmark,plugins,security}.md`、
  `docs/en/design/{index,ffi,plugins,security}.md`、`AGENTS.md` 同步到 v6 协议、host 级连接、控制面上移
  与 `session_focus`；`boundaries` 规则 15（用词检查）通过。

- **测试竞争修复**：全量首跑时 `ffi_c_api` 的 `testCallFromCallback` 偶发失败（`cancelRc` 仍为 -999）：
  `ready()` 只看事件是否已入记录表，此时事件线程还没执行 `onAnyEvent` 回调；改为等回调把两项结果都写完再断言
  （`fdd03654`）。`ffi_c_api` 单独重跑 3 次均 625/0。

### 验证结果

- 构建：`--quick lib` / `--quick test` / `--quick client` / `--quick all` 退出码 0；
  基准用 `-DAGENTXX_BUILD_BENCHMARK=ON` 单独编过（配置随后改回 OFF）。
- 测试（`agentxx_test --log-level warn`）：`boundaries` 22、`wire_schema` 1127、`ffi_c_api` 625、
  `tui_widget` 217、`jsonl_runner` 18、`event_delivery` 65、`session_runtime` 66、`input_delivery` 145、
  `session_admin` 55、`session_sync` 38、`jsonl_mode` 78、`remote_agent` 368，均 failed=0（关键模块
  合计 2802 项）。
- 全量 `agentxx_test`：首跑 45439 通过 / 1 失败（即上述 `testCallFromCallback` 竞争）；修复后复跑
  `Total: passed=45440 failed=0`（退出码 0）。

## 引用环修复（2026-12-19 收尾）

`AgentHost::endpoint_`（`shared_ptr<HostEndpoint>`）与 `HostEndpoint::host_`（`shared_ptr<AgentHost>`）
互相强持有，`AgentHost` 释放后端点不析构，端点里的事件订阅也留在总线上。改动：

- `HostEndpoint::host_`、`AgentEndpoint::endpoint_` 改为 `weak_ptr`，`host()` / `endpoint()` 返回
  `lock()` 的结果；用到它们的地方都改成先 `lock()` 再判空（创建会话、列出/改名会话、模型增删、
  权限设置、host tool 注册/注销、路由失败回错、断开清理、hello 里的主程序事件、广播订阅等）。
- `AgentEndpoint::subscribeAgentEvents` 的转发回调改为弱引用 `HostEndpoint`：订阅留在总线上时
  不再保活端点。
- `HostEndpoint` 新增 `ioCtx_`（`shared_ptr<asio::io_context>`，在 `create` 里取自容器），`ex_` 由
  它取执行器：端点可能被连接协程持有到容器释放之后，执行器所在的 io_context 必须比端点活得久。
- `AgentEndpoint::getOrCreateSession` 的驱动协程改为强持有 `SessionRuntime`（`[runtime]` 包一层
  `co_await runtime->run()`）：端点释放后协程收尾期间运行时对象仍然有效。
- 新增 `AgentEndpoint::~AgentEndpoint()`：析构时对本根所有会话运行时调 `stop()`。
- `SessionRuntime::run()` 空闲等待处发现所属 `AgentEndpoint` 已释放就退出循环（`break`），不再
  一直等 `wakeChannel_`。
- `agent/test/core/test_agent_host.cpp` 新增 `test_host_endpoint_ownership`：`host.reset()` 后
  `weakHost` 立即过期而端点、根分组仍在；离开作用域后三者全部过期。

环打破后，原来被环掩盖的两处释放错误也一起修掉（测试里偶发 ASan 用后释放）：

- 端点释放时驱动协程仍持有 `SessionRuntime` 强引用（上面的包装协程 + 析构里 `stop()`）。
- `HostEndpoint` 释放后 `ex_` 指向的 io_context 已销毁（上面的 `ioCtx_` 强引用）。

### 验证

- 构建：`--quick lib` / `--quick test` / `--quick client` / `--quick all` 均退出码 0。
- 循环复跑：`input_delivery` 8 次（每次 145/0，修复前约 1/4 次 ASan 用后释放）、`jsonl_mode`
  8 次（每次 78/0，修复前偶发 `io_context::basic_executor_type::execute` 用后释放）。
- 模块组合：`boundaries` 22、`ffi_c_api` 625、`event_delivery` 65、`agent_host` 271、
  `session_runtime` 66、`remote_agent` 368、`input_delivery` 145、`session_admin` 55、
  `session_sync` 38、`jsonl_mode` 78，合计 1733 项，failed=0。
- 全量：`agentxx_test --log-level warn` 通过 `Total: passed=45448 failed=0`（退出码 0；改动前
  45440，多出的 8 项是 `test_host_endpoint_ownership` 的断言）。

## 遗留事项

- 代码注释里还有少量旧类名 / 旧协议描述（`SessionServerAgentIO` 等），不影响构建与测试，后续修改时一并改。
- benchmark 只验证了编译链接，没有运行。