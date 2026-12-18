# agent 级连接与会话解耦

## 目标

- 把 server-io / client-io 的连接从“会话控制器”上解出来：一条连接属于一个 agent 根，会话只是连接关注的对象。
- 解决 `AgentServer::controllers_` 的 key 与 `switchSession` 改绑定不一致、同一会话可能被多个控制器驱动的问题
  （上一任务 `agent-io-multi-client` 的遗留项）。
- 让 agent 级操作（模型配置、权限状态、插件事件、客户端 host tool 注册、后台任务，以及以后预留的插件安装/
  卸载/挂载）在 agent 级受理，不再随会话数重复订阅与广播。

## 状态

- 方案分析 v2 完成（2026-12-17）：第 2~5 题已按答复定下；第 1 题（连接粒度）在 plan.md §3.2 给出 AgentHost
  级需求分析，待看完后最终确认。尚未改代码。

## 范围

- `agent/lib`：`SessionServerAgentIO` 拆为 `AgentEndpoint` + `SessionRuntime` + `SessionIOAdapter`；
  `AgentServer`、`AgentSessionRuntime`、`ControlPlane` 改接端点；线协议消息与版本。
- `agent/client`：TUI 的 `switchToSession` / `followServerSession` / 重连逻辑；控制面 `ui.switch`。
- FFI 与插件通道：`FfiClientAgentIO`、`PluginChannelAgentIO` 统一改走端点连接。
- 测试：`remote_agent`、`session_admin`、`tui_settings`、`session_runtime`、`session_sync`、`control_*`、
  `wire_schema`、`wire_roundtrip`、`ffi_c_api`、`jsonl_mode`。
- 文档：`docs/zh-cn/design/index.md` 远程通信一节、`control-plane.md`、`plugins.md`、`ffi.md` 及英文对应章节。
- 不做：插件安装/卸载/挂载的实现（只在协议与端点层留位置）；`agent/third_party`。

## 关键决策

- 连接粒度：暂定 **agent 根级**（每个根 `AgentContext` 一个端点）；Host 级能力经 `agentContext->host` 访问。
  AgentHost 级连接的需求分析见 plan.md §3.2，最终确认是否不做 host 级。
- 一条连接 **可以同时关注多个会话**（关注集合）；请求按 `sessionId` 路由，与是否关注无关；应答只回发起连接。
- **放弃**“一端切会话、其它端跟着切”：每个连接各自决定关注哪些会话。
- 插件管理只预留消息与端点层位置，**不实现**。
- FFI 与插件通道都 **统一走端点连接**（进程内 channel 接 agent 端点）。
- 不做旧客户端 / 旧服务端兼容：协议版本升到 6、`kMinVersion` 设为 6；删除 `WireSwitchSession` 与
  `WireHello.sessionId`，改用新增的 `WireSessionFocus` / `WireSessionUnfocus`。

## 结论

- 方案分析 v2 完成，尚未改代码。分析报告见 plan.md（现状调查、连接粒度分析、关注集合设计、消息归属、
  实施顺序、边界与兼容、风险、已定事项）。
- 实施记录待开工后建 `work.md`。
