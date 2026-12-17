# agent 级连接与会话解耦

## 目标

- 把 server-io / client-io 的连接从“会话控制器”上解出来：一条连接属于 agent，会话只是连接当前关注的会话。
- 解决 `AgentServer::controllers_` 的 key 与 `switchSession` 改绑定不一致、同一会话可能被多个控制器驱动的问题
  （上一任务 `agent-io-multi-client` 的遗留项）。
- 让 agent 级操作（模型配置、权限状态、插件事件、客户端 host tool 注册、后台任务，以及以后的插件安装/卸载/
  挂载）在 agent 级受理，不再随会话数重复订阅与广播。

## 状态

- 暂停：方案分析已完成，见 [plan.md](plan.md)；等回答 plan.md §7 的 5 个问题后开工。

## 范围

- `agent/lib`：`SessionServerAgentIO` 拆为 `AgentEndpoint` + `SessionRuntime` + `SessionIOAdapter`；
  `AgentServer`、`AgentSessionRuntime`、`ControlPlane` 改接端点；线协议消息与版本。
- `agent/client`：TUI 的 `switchToSession` / `followServerSession` / 重连逻辑；控制面 `ui.switch`。
- 测试：`remote_agent`、`session_admin`、`tui_settings`、`session_runtime`、`session_sync`、`control_*`、
  `wire_schema`、`wire_roundtrip`、`ffi_c_api`、`jsonl_mode`。
- 文档：`docs/zh-cn/design/index.md` 远程通信一节、`control-plane.md`、`plugins.md`、`ffi.md` 及英文对应章节。
- 不做：插件安装/卸载/挂载的实现（这次只在线协议与端点层留位置）；`agent/third_party`。

## 关键决策

（待确认，详见 plan.md）

- 连接粒度定在 agent 节点级（每个 `AgentContext` 一个端点），Host 级能力经 `agentContext->host` 访问。
- 不做旧客户端 / 旧服务端兼容：协议版本升到 6、`kMinVersion` 设为 6。
- 会话切换改为新增 `WireSessionFocus`，删 `WireSwitchSession` 与 `WireHello.sessionId`；不再有“一端切、
  全端跟着切”。

## 结论

- 分析与方案草案完成，尚未改代码。分析报告见 [plan.md](plan.md)（现状调查、目标结构、消息归属、实施顺序、
  边界与兼容、风险、待确认问题）。
- 实施记录待开工后建 `work.md`。
