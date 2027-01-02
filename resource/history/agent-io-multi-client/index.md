# agent-io 多 client-io 收发与操作转发

## 基准

- 日期：2026-12-17
- 提交：`08024a3c`
- 难度：B
- 分类：新功能

## 目标

- agent-io (`SessionServerAgentIO`) 明确支持多个 client-io 同时收发。
- 明确大部分 client-io 操作由 agent-io 执行后转发给所有 client-io，保证多端界面同步。
- 修正当前只在发起方生效的操作：切换模型、增删模型、重命名、切换会话。

## 状态

- 已完成

## 范围

- `agent/lib/include/agentxx/agent/io/agent_io_transport.h`、`wire_protocol.h`、`wire_protocol.cpp`：线协议字段
- `agent/lib/src/agent/io/session_server_agent_io.cpp`、头文件：多客户端广播、每客户端状态、清理
- `agent/client/src/io/tui/agent_tui.cpp`：接收并应用服务端广播的模型变化与会话切换
- 测试：`test_remote_agent.cpp`、`test_tui_settings.cpp`、`test_wire_schema.cpp` 与生成物
- 文档：`docs/zh-cn/design/index.md`、`docs/en/design/index.md`、`wire-protocol-fields.md`

## 关键决策

- 线协议只追加可选字段：`WireModelInfo.changed`（服务端主动通告的变更）与
  `WireSyncPayload.sessionId`（本份同步属于哪个会话）。
- TUI 只在 `changed=true` 时采用服务端当前模型，保留“响应/切换推送不覆盖本地选择”的旧行为。
- 每个客户端声明的历史尾窗单独记录（按 transport），不再用一个全局值代表所有客户端。
- `sendToClient` 指定的 transport 已断开时丢弃，不再退化成广播。

## 结论

- 会话状态 (当前模型、会话绑定、消息队列、上下文统计) 只由 agent-io 持有与修改; client-io 的操作
  都发给 agent-io 执行, 应答只回发起方, 状态变更广播给所有 client-io (清单见
  `session_server_agent_io.h` 类注释与 `docs/zh-cn/design/index.md` 远程通信一节)。
- 线协议只追加两个可选字段: `WireModelInfo.changed` 与 `WireSyncPayload.sessionId`
  (`wire-protocol-fields.md` / `wire-schema.json` 已重新生成)。
- TUI 只在服务端通告变更 (`changed=true`) 或 Sync 带新会话 id 时改本地状态; 旧服务端 (无新字段)
  仍按原行为工作。
- 每个 client-io 的 `historyTail` 按连接记录, 广播 Sync 按各自窗口构建; 连接断开时其在端点上的
  记录 (广播订阅 / 历史尾窗 / host tool) 全部清理。
- 已知遗留: `AgentServer::controllers_` 的 key 与 `switchSession` 后的绑定可能不一致。
- 实施与验证细节见 [work.md](work.md)。
