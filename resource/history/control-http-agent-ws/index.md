# control-http-agent-ws

## 目标
- 控制面 HTTP 服务成为进程唯一的 HTTP 服务，`/agent` WebSocket 路由挂在它上面
- 删除 `AgentServer`：握手由 `HostEndpoint` 做，WS 传输由 `WsAgentIOTransport` 做，连接服务由
  `HostEndpoint::serveTransport` 做
- `tui` / `stdio` 模式下 `/agent` WS 默认随控制面 HTTP 打开；与本地 Channel 连接共用同一个
  `HostEndpoint` 与 `SessionRuntime`
- 同时修掉三处现有问题：密码两处各自生成、`AgentServer` 构造改端点配置、插件通道的运行壳改
  控制面默认会话并在关闭时停掉宿主的控制面

## 状态
- 进行中（计划已写完，尚未开始改代码）

## 范围
- `agent/lib`：`control/control_http.*`、`control/control_plane.*`、`control/control_routes.cpp`、
  `control/info.*`、新增 `control/agent_ws.*`；`agent/local_host_runtime.*`、
  `plugin/plugin_manager_runtime.cpp`、`agent/io/ws_io_transport.*`、`agent/io/agent_io.cpp` 的注释
- `agent/lib/include/agentxx/agent/io/agent_server.h` 与 `agent/lib/src/agent/io/agent_server.cpp`：删除
- `agent/client/main.cpp`、`agent/client/src/mode_runners.cpp`
- `agent/test`：`test_remote_agent.cpp`、`test_control_info.cpp` 与新增用例
- `docs/zh-cn`、`docs/en` 里提到 `AgentServer` 与 `/agent` 入口的段落
- 不做：`jsonl` 模式（不建控制面，`jsonl_mode.cpp` 不改）；不新增配置键；会话 io 接口拆分
  （`SessionIO` / `AgentIOBase` 的职责划分）另开任务分析，不在本次范围

## 关键决策
- 不保留 `AgentServer`。它原有的三件事分别归位：`HttpServer` 归 `ControlPlane`（经
  `ControlHttp`），`/agent` WS 路由归控制面 HTTP 路由（`control/agent_ws.*`），连接的握手与
  服务由 `HostEndpoint::serveTransport` 负责
- `/agent` WS 路由装在 `installControlRoutes` 里：只要控制面开了 HTTP（`enableHttp=true`）就有
  `/agent`，tui / stdio / server 一致；`ffi` 与测试里的无 HTTP 控制面不受影响
- `/agent` 鉴权沿用原规则：本机来源免密；非本机要求 `server.agentServer.public=true` 且令牌
  等于控制面密码；密码统一由 `resolveServerPassword` 解析一次，不再由两处各自生成
- `LocalHostRuntime::Config` 增加 `primaryRuntime`：只有主运行壳设置 host 端点配置、设置控制面
  默认会话、启动与停止控制面；插件通道传 `false`，并显式声明 `historyTail = 0` 保持与原先一致
  的完整同步

## 结论
- 待实施
