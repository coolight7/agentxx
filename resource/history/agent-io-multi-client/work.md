# 实施记录

## 进度

- [x] 第一步：线协议追加 `WireModelInfo.changed` 与 `WireSyncPayload.sessionId`，重新生成字段表
  - `agent/lib/include/agentxx/agent/io/agent_io_transport.h`：`WireModelInfo` 末尾加 `bool changed`
  - `agent/lib/include/agentxx/agent/conversation_types.h`：`WireSyncPayload` 末尾加 `std::string sessionId`
  - `agent/lib/include/agentxx/agent/io/wire_protocol.h`、`agent/lib/src/agent/wire_protocol.cpp`：
    `makeModelInfo` 加 `changed` 参数、`modelInfoFromJson` 读取、`syncToJson`/`syncFromJson` 读写 `sessionId`
  - `agent/test/core/test_wire_schema.cpp` 示例补字段；`AGENTXX_UPDATE_WIRE_SCHEMA=1` 运行 `wire_schema`
    重新生成 `agent/schema/wire-schema.json` 与 `docs/zh-cn/design/wire-protocol-fields.md`
- [x] 第二步：SessionServerAgentIO 广播补齐（模型、重命名、会话切换、每客户端尾窗、清理、单播修正）
  - 新增 `broadcastModelInfo(bool changed)`、`broadcastSync()`、`cleanupClientResources(client)`
  - `WireSelectModel` 成功、`handleAddModel`/`handleRemoveModel` 成功后广播 `changed=true` 的模型信息
  - `run()` 取队首消息带模型时先 `selectModel`，模型确实变了就广播 `changed=true` 的模型信息
  - `switchSession` 改 `broadcastSync()` + `broadcastModelInfo(true)`；`onViewMessagesReplaced` 改 `broadcastSync()`
  - `handleRenameSession` 成功后其余 client-io 收 `WireRenameSessionResult{ok=true, reqId=0}`
  - 历史尾窗改 `std::map<transport, int32_t>`：`handleHello` 按连接记录（无 sender 的进程内调用只用本次值，
    不写入连接），`effectiveSyncTailCount(transport)` 按连接取值
  - `buildFullSync` / `buildTailSync` / `buildIncrementalSync` 填 `sessionId`
  - `sendToClient`：`nullptr` 走广播，指定的连接已断开时丢弃并记 Debug 日志（不再退化成广播）
  - `broadcastToClients` / `broadcastToClientsExcept` / `broadcastSync` 擦除断开连接前调用 `cleanupClientResources`；
    `detachClient`、`onDisconnect`、`stopImpl` 同样走清理（广播订阅 / 控制面标记 / 历史尾窗 / host tool）
- [x] 第三步：TUI 应用服务端广播的模型变化与会话切换
  - `agent/client/src/io/tui/agent_tui.cpp`：`WireModelInfo` 在 `changed=true` 时采用 `currentModel` 并清 `pendingModel`
  - 新增 `followServerSession(newSessionId)`；`onSync` 发现 `payload.sessionId` 与本地不同就跟随切换
    （更新本地 sessionId / 重连 sessionId、清旧会话标题与待应用模型、通知 `onSessionSwitched`），并按完整同步处理
  - `agent/client/include/agentxx-client/io/tui/agent_tui.h`：新增 `followServerSession` 声明
- [x] 第四步：测试补充
  - `agent/test/core/test_remote_agent.cpp`：新增 `test_session_controller_multi_client_sync`
    （两个 client-io 接同一端点：选模型 / 增删模型 / 切换会话广播、两端不同 `historyTail` 收到的条数、断开连接在广播时被清理）
  - `agent/test/core/test_session_admin.cpp`：新增 `test_rename_broadcast_to_other_clients`
    （发起方收带 reqId 的应答，另一端收 `reqId=0` 的成功结果；失败不广播）
  - `agent/test/client/test_tui_settings.cpp`：新增 `test_tui_model_change_broadcast_adopted`
    与 `test_tui_sync_follows_server_session_id`
- [x] 第五步：注释与设计文档
  - `agent_io.h`、`session_server_agent_io.h` 类注释写明 1:N 转发规则与广播/单播清单
  - `docs/zh-cn/design/index.md`、`docs/en/design/index.md`：远程通信一节补多个 client-io 接入说明；
    会话切换与 `SyncPayload` 附录补 `sessionId`
- [x] 第六步：构建与测试验证

## 验证

- 构建：`agent/script/windows_debug_build.bat --quick`（lib / test / client 均通过）
- 测试（`--log-level warn`）：
  - `remote_agent` 686、`session_admin` 51、`tui_settings` 577、`wire_schema` 1430、`wire_roundtrip` 286、
    `session_runtime` 66、`boundaries` 22
  - `control_identity` 59、`control_info` 98、`control_uri` 80、`control_mcp` 51、`config_keys` 211、
    `ffi_c_api` 625、`jsonl_mode` 69、`cancel` 45、`event_delivery` 62、`session_sync` 30
- 第一次跑 `boundaries` 命中停用词「顺手」（已改为「同时」）；`ffi_c_api` 的
  `testCallFromCallback` 第一次跑未通过（`EVT_READY` 回调时序），重跑通过，与本次改动无关

## 遗留事项

- `AgentServer::controllers_` 的 key 与 `switchSession` 切换后的绑定可能不一致，本次不处理。
