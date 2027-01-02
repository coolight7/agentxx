# AgentHost 级连接与 agent-io 协议重构

## 基准

- 日期：2026-12-17
- 提交：`4ee244b0`
- 难度：SS
- 分类：重构

## 目标

- 把 server-io / client-io 的连接从“会话控制器”上解出来：连接属于 `AgentHost`（进程），会话只是连接关注的
  对象；地址带 `agentId`，同一个进程里的多个根 agent 都在一个连接上可见可用。
- 解决 `AgentServer::controllers_` 的 key 与 `switchSession` 改绑定不一致、同一会话可能被多个控制器驱动的问题
  （上一任务 `agent-io-multi-client` 的遗留项）。
- 一步到位重设计 agent-io 控制协议（v6）：作用域、地址、请求/应答/推送统一，删掉为旧端保留的兼容分支。
- 控制面上移 host：`ControlPlane` 归 `AgentHost`，一条控制连接，命令按 `(agentId, sessionId)` 寻址。

## 状态

- 已完成（2026-12-19，分支 `wip/agent-level-connection`）：协议 v6、会话运行时拆分、host 端点与
  agent 分组、客户端（TUI / stdio / FFI / 控制面 / 插件通道 / jsonl）、控制面上移 host、测试与基准迁移、
  schema 与字段文档重新生成、中英文设计文档同步。
- 编译通过（`--quick lib` / `test` / `client` / `all`，基准单独编过），全量测试通过。
- 收尾修复（2026-12-19）：打断 `AgentHost::endpoint_` 与 `HostEndpoint::host_` 的引用环
  （反向引用改弱引用），端点自己持有 `io_context` 强引用，修正端点释放后驱动协程与会话运行时的
  存活关系；新增 `test_host_endpoint_ownership`。实施记录、验证结果与遗留见 [work.md](work.md)。

## 范围

- 协议：`agent_io_transport.h`、`wire_protocol.{h,cpp}`、`conversation_types.h`；`wire-schema.json` 与
  `wire-protocol-fields.md` 重新生成。
- `agent/lib`：`SessionServerAgentIO` 拆为 `HostEndpoint` + `AgentEndpoint`（每根）+ `SessionRuntime`（每会话）
  + `SessionIOAdapter`；`AgentHost` 持有 host 端点并通知根挂载/卸载；`AgentServer`、`AgentSessionRuntime` 改接
  host 端点；`ControlPlane` 上移 host（`control_plane.*`、`control_client_io.*`、`commands_*`）。
- `agent/client`：TUI 的新协议接入、`switchToSession` / `followServerSession` / 重连逻辑；`main.cpp` 启动顺序
  与控制面创建；`jsonl_mode.cpp`。
- FFI 与插件通道：`FfiClientAgentIO`、`PluginChannelAgentIO` 统一改走 host 端点连接。
- 测试与基准：直接构造 `SessionServerAgentIO` 的十几处夹具改走新入口；协议相关测试按新协议重写。
- 文档：`docs/zh-cn/design/index.md` 远程通信一节、`control-plane.md`、`plugins.md`、`ffi.md` 及英文对应章节。
- 不做：插件安装/卸载/挂载的实现（只预留消息与位置）；后台任务清单、进程生命周期（只预留）；子代理监控清单；
  `agent/third_party`。

## 关键决策

- 连接粒度：**AgentHost 级**。连接、连接表、路由归 `HostEndpoint`（每 host 一个，host io 线程单线程无锁）；
  per-agent 状态在 host 端点内部的 `AgentEndpoint`（每根一份）；会话地址是 `(agentId, sessionId)`。
- 协议 v6 整体重设计：请求必带 `reqId` 且必回一条 `WireReply{reqId, ok, reason, error, data}`；应答只有这一种；
  推送不带 `reqId`；一条消息只做一件事（`model_list` / `model_info` / `permission_state` / `session_title` /
  `async_works` / `broadcast_value` 等各自独立）。`kVersion = kMinVersion = 6`。
- 新增 `session_focus` / `session_unfocus`；删 `WireSwitchSession`、`WireGetModel`、`WireGetPermissionState`、
  `WireAck`、`WireInputAck`、各种 `*Result` 与 `*Page` / `*List` 专用应答；补 `agentId` / `sessionId`。
- 一条连接可以同时关注多个会话（可跨根）；关注只决定收哪些会话推送，请求按地址路由与关注无关。
- 放弃“一端切会话、其它端跟着切”。
- 插件管理只预留、不实现；FFI 与插件通道统一走 host 端点连接。
- 控制面上移 host：`ControlPlane::create(host, cfg)`，一条控制连接；`CommandCall.agentId`（缺省 `root`）；
  新增 `agent.list` 命令；删 `ui.switch`；插件命令注册到 host 控制面。

## 结论

- 按 plan v4 全部实施完成：
  - 连接上移 host：`AgentHost` 持有 `HostEndpoint`，每个根一个 `AgentEndpoint`，每个会话一个
    `SessionRuntime` + `SessionIOAdapter`；连接可跨根同时关注多个会话，地址 `(agentId, sessionId)`；
    删掉 `SessionServerAgentIO` 与 `AgentServer::controllers_`。
  - 协议 v6：`WireReply` 统一应答（`reqId`、`ok`、`reason`、`error`、`data`），推送独立；
    `session_focus` / `session_unfocus`、`model_list` / `model_info` / `permission_state` /
    `session_title` / `async_works` 等消息分工明确；`WireProtocol::kVersion = kMinVersion = 6`；
    schema 与字段文档由生成器重新产出。
  - 控制面上移 host：`ControlPlane::create(host, cfg)`、一条控制连接、`CommandCall.agentId`、
    `agent.list`、删除 `ui.switch`。
  - 客户端与运行形态：TUI / stdio / jsonl / FFI / 插件通道都改走 host 端点与 v6；断线重连后用
    `lastDeltaSeq` / `lastViewSeq` 重新 `session_focus`；自动标题变化推 `session_title`。
  - 测试夹具走 `EndpointFixture`（`HostEndpoint` 多连接）与 `AgentSessionRuntime`；全量测试通过；
    基准迁移到 `AgentSessionRuntime`（编过，未跑）。
- 存活关系（已修）：`AgentHost::endpoint_` 强持有 `HostEndpoint`，`HostEndpoint::agents_` 强持有
  `AgentEndpoint`；反向的 `HostEndpoint::host_`、`AgentEndpoint::endpoint_` 改为 `weak_ptr`，
  端点自己持有 `io_context` 强引用；容器释放后端点与根分组一起释放。
- 未做的遗留：代码注释里还有少量旧类名 / 旧协议描述；benchmark 只编过没跑（见 work.md）。
- 完整设计见 [plan.md](plan.md)，实施过程、测试结果与遗留见 [work.md](work.md)。
