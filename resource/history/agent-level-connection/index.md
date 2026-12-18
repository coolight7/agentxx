# AgentHost 级连接与会话解耦

## 目标

- 把 server-io / client-io 的连接从“会话控制器”上解出来：连接属于 `AgentHost`（进程），会话只是连接关注的
  对象；地址带 `agentId`，同一个进程里的多个根 agent 都在一个连接上可见可用。
- 解决 `AgentServer::controllers_` 的 key 与 `switchSession` 改绑定不一致、同一会话可能被多个控制器驱动的问题
  （上一任务 `agent-io-multi-client` 的遗留项）。
- 让 agent 级操作（会话列表、改名、模型配置、权限状态、host tool 注册、插件事件等）按 `agentId` 归到对应
  根；进程级操作（插件管理、后台任务、agent 清单、进程身份、日志）放在 host 级，以后加不用再改连接层与协议
  版本。

## 状态

- 方案分析 v3 完成（2026-12-17）：第 1 题复议后改选 **AgentHost 级**连接；第 2~5 题已定（见 plan.md §7）。
  尚未改代码。

## 范围

- `agent/lib`：`SessionServerAgentIO` 拆为 `HostEndpoint` + `AgentEndpoint`（每根）+ `SessionRuntime`（每会话）
  + `SessionIOAdapter`；`AgentHost` 持有 host 端点并通知根挂载/卸载；`AgentServer`、`AgentSessionRuntime`、
  `ControlPlane` 改接 host 端点；线协议消息与版本（v6）。
- `agent/client`：TUI 的 agent 列表、`switchToSession` / `followServerSession` / 重连逻辑；控制面 `ui.switch`；
  `main.cpp` server 启动顺序；`jsonl_mode.cpp`。
- FFI 与插件通道：`FfiClientAgentIO`、`PluginChannelAgentIO` 统一改走 host 端点连接。
- 测试与基准：直接构造 `SessionServerAgentIO` 的十几处夹具改走新入口（`test_agent`、`test_cancel`、
  `test_event_delivery`、`test_input_delivery`、`test_jsonl_mode`、`test_prompt_stability`、`test_remote_agent`、
  `test_session_admin`、`test_session_persistence`、`test_session_sync`、`test_shutdown_stages`、
  `benchmark/bench_resource*` 等）。
- 文档：`docs/zh-cn/design/index.md` 远程通信一节、`control-plane.md`、`plugins.md`、`ffi.md` 及英文对应章节；
  重新生成 `wire-schema.json`、`wire-protocol-fields.md`。
- 不做：插件安装/卸载/挂载的实现（只预留消息与位置）；后台任务清单与取消、进程生命周期（只预留）；
  子代理监控清单；`ControlPlane` 上移 host 与多根命令寻址；`agent/third_party`。

## 关键决策

- 连接粒度：**AgentHost 级**（v3 复议决定）。连接、连接表、路由归 `HostEndpoint`（每 host 一个，host io 线程
  单线程无锁）；per-agent 状态放在 host 端点内部的 `AgentEndpoint`（每根一份）；会话地址是
  `(agentId, sessionId)`，`agentId` 由客户端填写（内置根 `root`，插件根用其 `rootId`）。
- 新增 host 级 `WireListAgents` / `WireAgentList`；根挂载/卸载后广播；未知 `agentId` 回
  `WireAck{reason="agent_not_found"}`。
- 一条连接 **可以同时关注多个会话**（可跨根）；关注只决定收哪些会话广播，请求按地址路由与关注无关；应答只回
  发起连接。`WireSessionFocus` / `WireSessionUnfocus` 替代 `WireSwitchSession`。
- **放弃**“一端切会话、其它端跟着切”：每个连接各自决定关注哪些会话。
- 插件管理只预留消息与端点层位置，**不实现**。
- FFI 与插件通道 **统一走 host 端点连接**。
- 不做旧客户端 / 旧服务端兼容：协议版本升到 6、`kMinVersion` 设为 6；删除 `WireSwitchSession`、
  `WireHello.sessionId` 等会话绑定字段。

## 结论

- 方案分析 v3 完成，尚未改代码。分析报告见 plan.md（现状调查、连接粒度复议、host 端点结构、寻址与消息归属、
  关注集合设计、各运行形态、改动清单与实施顺序、边界与兼容、风险、决定）。
- 实施记录待开工后建 `work.md`。
