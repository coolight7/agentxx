# 实施记录

## 进度

- [x] 现状调查与方案规划（2026-12-31）：读代码并写出 [plan.md](plan.md)，未改代码
- [ ] 第 1 步：`SessionRuntime` 支持外部指定的 agent 与会话属性
- [ ] 第 2 步：agent 会话改由 `SessionRuntime` 驱动
- [ ] 第 3 步：子代理与后台任务会话接入运行时
- [ ] 第 4 步：列表、线协议与回收规则
- [ ] 第 5 步：client 展示
- [ ] 第 6 步：插件接口
- [ ] 第 7 步：文档

## 现状调查与方案规划

- 阅读：`agent/lib/include/agentxx/agent/agent_host.h`、`agent/lib/src/agent/agent_host.cpp`
  （`runAgentSession`、`createAgentSession`、`loadAgentSession`、`driveAgentSession`、
  `AgentSessionInputSink`、`sweepAgentSessions`、`spawnOneTask`、`registerAgentService`、
  `registerAgentSessionInterruptResponders`）、`agent/lib/include/agentxx/agent/io/host_endpoint.h`、
  `agent/lib/src/agent/io/session_endpoint.cpp`、`agent/lib/include/agentxx/agent/io/agent_session_directory.h`、
  `agent/lib/include/agentxx/agent/session_input_sink.h`、`agent/lib/include/agentxx/agent/pending_interrupt.h`、
  `agent/lib/src/agent/pending_interrupt.cpp`、`agent/lib/include/agentxx/agent/async_work.h`、
  `agent/lib/src/agent/async_work.cpp`、`agent/lib/include/agentxx/agent/session_list_db.h`、
  `agent/lib/src/agent/session_catalog.cpp`、`agent/lib/include/agentxx/agent/io/wire_messages.h`、
  `agent/lib/include/agentxx/agent/io/wire_protocol.h`、`agent/lib/include/agentxx/plugin/api/plugin_api.h`、
  `agent/lib/src/control/commands_session.cpp`、`agent/lib/src/control/commands_app.cpp`
- 产出：分析写入 [index.md](index.md) 与 [plan.md](plan.md)（§2 现状调查、§3 方案、§4 边界、§6 风险、§7 待确认）
- 验证：未改代码，没有构建与测试

## 遗留事项

- plan.md §7 的 8 个决策项等用户确认后开工。
