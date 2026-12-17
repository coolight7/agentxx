# 计划：agent-io 多 client-io 收发与操作转发

## 1. 背景

`SessionServerAgentIO` 支持 1:N 连接（多个 client-io 同时接同一个会话端点），
但一部分"状态变更"类的 client-io 操作只回应发起方，没有转发给其余 client-io：

- 客户端 A 切换模型、增删模型、重命名会话、切换会话后，客户端 B 的界面还是旧状态；
- 服务端切换会话后，B 的本地会话 id 没变，下一次请求会被判为 `session_mismatch`；
- 端点内有按连接记录的状态（历史尾窗、广播订阅、host tool）在多客户端下处理不完整。

目标是让 agent-io 作为唯一的状态持有者与转发者：client-io 的读写请求都发给 agent-io，
状态变更类操作由 agent-io 执行后广播给所有 client-io；查询类请求只回发起方。

## 2. 现状调查

- `agent/lib/src/agent/io/session_server_agent_io.cpp`
  - `onPeerMessage(WireMessage, sender)`：所有 client -> server 消息的分发入口，
    带 `sender`（发起请求的 transport）。
  - `broadcastToClients` / `broadcastToClientsExcept` / `sendToClient` / `sendToPeer`
    （覆写为广播）：已有 1:N 发送能力。
  - `WireSelectModel` 分支：`agent->selectModel(...)` 后只回 `WireAck` 给 sender。
  - `handleAddModel` / `handleRemoveModel`：成功后只 `sendToClient(sender, buildModelInfo(...))`。
  - `run()` 取队首消息：`currentItem.model` 经 `runTurnAsync` 内的 `selectModel` 生效，
    没有广播。
  - `handleRenameSession`：结果只回 sender；当前会话标题靠 `sendContextStats()` 广播。
  - `switchSession`：广播 `Sync`、`WireModelInfo`、`WireContextStats`；
    但 `WireSyncPayload` 没有 `sessionId`，其它 client-io 无法得知绑定变了。
  - `clientHistoryTail_`（单个 `int32_t`）：任一客户端 hello 声明的 `historyTail`
    会影响所有客户端后续的同步窗口（handleHello、switchSession、onViewMessagesReplaced）。
  - `sendToClient(transport, msg)`：`transport` 非空但 `!alive()` 时退化为 `sendToPeer`
    （广播），单播应答会泄漏给全部客户端。
  - `broadcastToClients` / `broadcastToClientsExcept` 直接 `clients_.erase` 断开的客户端，
    没有清理 `broadcastWatch_`、`clientHostTools_`、`controlClients_`、历史尾窗记录；
    `stopImpl()` 也没有清理 `broadcastWatch_` 的订阅。
  - `handleHello`：按 `hello.historyTail` 记录全局 `clientHistoryTail_`。
- `agent/lib/include/agentxx/agent/io/agent_io_transport.h`
  - `WireModelInfo`：`currentModel` / `models` / `capabilities` / `reqId`。
  - `WireSyncPayload`：`fromIndex` / `messages` / `totalMessages` / `deltaQueue` 等，没有 `sessionId`。
- `agent/lib/include/agentxx/agent/io/wire_protocol.h`、`agent/lib/src/agent/wire_protocol.cpp`
  - `makeModelInfo` / `modelInfoFromJson` / `syncToJson` / `syncFromJson` 手写编解码；
    `wire_schema` 测试会校验 `agent/schema/wire-schema.json` 与
    `docs/zh-cn/design/wire-protocol-fields.md` 与示例一致。
- `agent/client/src/io/tui/agent_tui.cpp`
  - `WireModelInfo` 分支：只在 `cachedModelName` 为空时填入 `currentModel`，其它推送不覆盖
    本地选择（`test_tui_model_retention_on_wire_model_info_and_switch_session` 固定了这一行为）。
  - `onSync`：整体重建 `TUIRenderState`，用 `currentSessionId()` 作为历史窗口 session id，
    不读服务端会话 id。
  - `switchToSession`：本地切换会话（更新 `currentSessionId`/`ctx_.sessionId`/重连 id，清状态、发
    `WireSwitchSession` 与 `WireSelectModel`），并通知 client 事件接收器 `onSessionSwitched`。
  - `onSessionRenameResult`：成功后就地更新本地会话列表项与当前标题。
- 已有测试：`test_remote_agent.cpp` 的 `test_session_controller_one_to_many` 覆盖了
  delta 广播、队列广播、中断询问/过期广播；`test_tui_settings.cpp` 覆盖模型保留与附件能力保留。

## 3. 方案

1. **线协议追加可选字段**
   - `WireModelInfo` 追加 `bool changed = false`：服务端主动通告的模型变更（附到结构体末尾）；
     `makeModelInfo` 增加参数、`modelInfoFromJson` 读取、`toJson(WireModelInfo)` 传入。
   - `WireSyncPayload` 追加 `std::string sessionId`：本份同步属于哪个会话；
     `syncToJson` / `syncFromJson` 读写；`buildFullSync` / `buildTailSync` /
     `buildIncrementalSync` 填 `config_.sessionId`。
   - `test_wire_schema.cpp` 的示例补上新字段，重新生成 `wire-schema.json` 与
     `wire-protocol-fields.md`（`AGENTXX_UPDATE_WIRE_SCHEMA=1`）。

2. **`SessionServerAgentIO` 广播补齐**
   - 新增私有 `broadcastModelInfo(bool changed)`：构建当前模型信息并广播给所有客户端。
   - `WireSelectModel` 成功后广播 `changed=true` 的模型信息。
   - `handleAddModel` / `handleRemoveModel` 成功后广播 `changed=true` 的模型信息（替换只发 sender）。
   - `run()` 取队首消息时：`currentItem.model` 非空先 `selectModel`，若会话模型确实变了就广播
     `changed=true` 的模型信息（`runTurnAsync` 里再调一次 `selectModel` 无副作用）。
   - `switchSession` 的模型信息改为 `changed=true` 广播；同会话重复切换分支的 Sync 也带 sessionId。
   - `handleRenameSession` 成功后，除发起方应答外，向其余客户端广播
     `WireRenameSessionResult{ok=true, sessionId, title}`（`reqId=0`）。
   - 广播同步：新增私有 `broadcastSync()`，按每个客户端自己声明的历史尾窗分别构建并发送；
     `switchSession` 与 `onViewMessagesReplaced` 改用它。
   - 历史尾窗改为按 transport 记录：`std::map<transport, int32_t>`；
     `effectiveSyncTailCount(transport)` 取该客户端的值，未声明时用 `config_.initialSyncTailCount`；
     `handleHello` 只记录发起连接的客户端。
   - `sendToClient`：`transport == nullptr` 仍走 `sendToPeer`（兼容旧调用）；指定的 transport
     已断开时丢弃并记 Debug 日志，不再广播。
   - 客户端清理：抽出 `cleanupClientResources(transport)`（退订广播、移除 control 标记、
     清历史尾窗、注销该客户端的 host tool）；`detachClient`、`onDisconnect` 与广播循环里
     清理断开的客户端都走它；`stopImpl` 清理全部 `broadcastWatch_` 与按客户端记录。

3. **TUI 应用服务端广播**
   - `WireModelInfo`：`changed=true` 时采用 `currentModel`（写 `cachedModelName`、清
     `pendingModel`）；`changed=false` 保持现有逻辑。
   - `onSync`：`payload.sessionId` 非空且与本地 `currentSessionId()` 不同时（别的 client-io 切换了
     会话），采用新会话 id：更新 `currentSessionId`、排队设置 `ctx_.sessionId`、更新重连
     session id、清会话级本地状态（标题、上下文弹窗、中断等待），并通知事件接收器
     `onSessionSwitched`；随后按正常 Sync 重建状态。

4. **注释与文档**
   - `agent_io.h` / `session_server_agent_io.h` 类注释写明 1:N 转发规则与广播/单播清单。
   - `docs/zh-cn/design/index.md` 增加多 client-io 操作转发说明；`docs/en/design/index.md`
     对应段落同步；重新生成线协议字段表。

## 4. 边界与兼容

- 只追加可选字段，缺字段按旧语义处理；不抬协议版本。
- TUI 仅在 `changed=true` 或 Sync 带新 sessionId 时改变本地状态，原有模型保留行为与相关测试不变。
- 服务端只广播状态变化，不改变请求/应答的 `reqId` 语义（应答仍只回发起方）。
- `AgentServer::controllers_` 与 `switchSession` 的映射问题不在本次范围（已单列遗留）。

## 5. 验证

- 构建：`agent/script/windows_debug_build.bat --quick`
- 测试：`agentxx_test --log-level warn remote_agent tui_settings wire_schema session_runtime
  control_identity control_info control_uri control_mcp boundaries config_keys`
- 新增用例：
  - `test_remote_agent.cpp`：两个 client-io 接入同一个 `SessionServerAgentIO`，验证
    切换模型/增删模型 → 两端都收到 `WireModelInfo{changed=true}`；重命名 → 发起方收到应答、
    另一端收到广播结果；切换会话 → 两端收到的 Sync 都带新 `sessionId`；不同 `historyTail`
    的两端同步条数按各自声明。
  - `test_tui_settings.cpp`：`WireModelInfo{changed=true}` 覆盖本地选择并清 `pendingModel`；
    `onSync` 带新 `sessionId` 时本地会话 id 跟随切换。

## 6. 风险

- 模型信息广播可能在 TUI 弹出模型选择器时改变 `cachedModelName`：仅 `changed=true` 才改，
  非变更推送不影响。
- 广播 Sync 改按客户端逐个构建，客户端较多时会多构建几份快照（仅在切换会话/整段替换历史时发生）。
- `sendToClient` 去掉广播回退后，若某处依赖"发送方断开就广播"会被发现为少收消息：
  已逐个核对调用点，只有 `onPeerMessage(msg)`（`sender == nullptr`）走广播。
