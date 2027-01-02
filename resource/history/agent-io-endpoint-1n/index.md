# agent-io 端点职责拆分：server-io 一对多与 SessionIO 独立

## 基准

- 日期：2026-12-31
- 提交：`232d2cbc`
- 难度：S
- 分类：重构

## 目标

- `AgentIOBase` 与它的继承类只表示端点之间的连接处理：连接、收发、线协议消息。
- server 端（`HostEndpoint`）同时连接并管理多个 client-io（1:N），并继承 `AgentIOBase`（类名不变）。
- client-io 保持只连接一个 server，client 基类为 `ClientAgentIOBase`。
- 删除 `SessionIOAdapter`：`SessionRuntime` 直接实现独立的会话输出口 `SessionIO`，同步修改所有引用它的参数类型。
- 趁这次未发布的破坏性改动，清掉 1:1 时代的死代码，合并重复的发送与连接状态（见 plan.md §2.7）。

## 状态

- 规划中：分析报告与重构规划见 [plan.md](plan.md)，尚未开始实施。
- 后续事项（不在本次范围）：所有 agent 会话（后台 agent 任务、子代理）一视同仁、外部可查看，
  见 [plan.md](plan.md) §7，待详细分析。

## 范围

- `agent/lib`：`io/agent_io.{h,cpp}`、新增 `io/client_io.cpp`、新增 `io/session_io.{h,cpp}`、`io/host_endpoint.h`、
  `io/host_endpoint.cpp`、`io/session_endpoint.cpp`、`io/embedded_client_agent_io.*`、
  `io/plugin_channel_agent_io.cpp`、`io/session_event_fanout.*`、`base_agent.{h,cpp}`、
  `context.h`、`stream/event_bridge.{h,cpp}`、`local_host_runtime.{h,cpp}`、`agent_runner.{h,cpp}`、
  `agent_host.cpp`、`session_store_hooks.cpp`、`middlewares/summarization.cpp`、
  `plugin/plugin_mount_session.cpp`、`nodes/session_context.cpp`、`ffi/ffi_client_io.cpp`、`ffi/ffi_runtime.*`
- `agent/client`：`io/tui/agent_tui.{h,cpp}`、`io/tui/agent_tui_endpoint.cpp`、`io/stdio/agent_stdio.{h,cpp}`、
  `mode_runners.cpp`
- `agent/test`：8 个文件里的 10 个测试用 IO 类（清单见 plan.md §2.5），以及 `test_session_persistence.cpp`
  里对 `ioAdapter()` 的调用
- `agent/benchmark`：类型跟随，`bench_resource.cpp`、`bench_resource_real.cpp`
- 文档：`docs/zh-cn/design/index.md`、`docs/en/design/index.md`、`AGENTS.md` §2
- 不做：线协议字段与版本（保持 v6）、会话运行时的队列/同步/中断逻辑、控制面命令、插件接口表；
  不改名 `HostEndpoint`；`AgentEndpoint` / `SessionRuntime` 仍是 server 端点内部按根、按会话分组的对象，
  不并入 `HostEndpoint`（`SessionRuntime` 直接实现 `SessionIO`，不再是「不合并」）。

## 关键决策

- `AgentIOBase` 只留连接处理（收包循环、按连接发送、请求序号）；client 专用的请求构造、被动回调、
  事件接收器与默认根 id 搬到 `ClientAgentIOBase`；`AgentIOBase` 不再持有单一 `transport_`。
- `HostEndpoint` 继承 `AgentIOBase`（不改名），连接状态仍由它自己的 `ConnectionTable` / `FocusTable` /
  `BroadcastWatchTable` 保存，基类不再存一份连接表。
- `SessionRuntime` 直接实现 `SessionIO`（删除 `SessionIOAdapter`）；`registerOnBus` 等中断/权限接线跟着搬到
  `SessionIO`，`getInput` / `onDelta` / `onSync` 不再出现在会话输出口上。`Session::io` 是对运行时的强引用，
  运行时停止时（`stopImpl`）清掉。
- `SessionIO` 方法名：`publish`（原 `sendToPeer`）、`requestInterrupt`（原 `handleInterrupt`）、
  `registerSessionBus` / `unregisterSessionBus`（原 `AgentIOBase::registerOnBus` / `unregisterFromBus`）、
  `hasConfirmedValues`（原 `confirmedValues`）；`interruptTimeout`、`onViewMessagesReplaced` 不变。
  `AgentIOBase` 不再保留总线注册方法（原 `registerOnBus` / `unregisterFromBus` 整对搬到 `SessionIO`）。
- client 端点去掉 `handleInterrupt`；`getInput` 只在 `StdIOClientAgentIO` 上；TUI 的 `getInput` 与
  `inputChannel_` 的遗留分支删除。StdIO 的中断应答改走 `pending_interrupts` 列表。
- 连接身份沿用 `std::shared_ptr<AgentIOTransportBase>`，不新造连接 id 类型。
- 除拆分类外，一起做：`SessionRuntime` 直接实现 `SessionIO`（第 1 步）、发送路径三份合一（第 3 步）、
  StdIO 中断应答（第 4 步）、连接状态三张表合一（第 5 步）、client 端重复逻辑上提（第 6 步）。

## 结论

- 分析结论（详见 plan.md §2.6、§2.7）：
  - `AgentIOBase` 现在混了四类内容：连接处理、client 请求构造、client 被动回调、
    server 侧中断/权限接线。只有第一类属于端点之间的连接处理。
  - server 端由 `HostEndpoint` 承担，它不继承 `AgentIOBase`，收包循环与发送各写了一份。
  - `SessionIOAdapter` 是 `AgentIOBase` 唯一的 server 侧继承者，但它没有 transport、没有对端；
    它从基类继承到的客户端请求方法会走错路径（把请求当会话推送发出去）。
  - 整体分层清楚（运行壳 / 端点 / 线协议 / 传输，三层寻址对应三个 server 对象），复杂度主要来自协议
    消息多与会话运行时职责多；可合并的是发送路径、连接状态表与 client 端重复逻辑，可删的是
    client 端的 `handleInterrupt`、TUI 的 `getInput` 与无 transport 分支。
- 重构规划见 plan.md §3、§3.7 的分步实施；实施后按 plan.md §5 验证。
- 后续事项：后台 agent 任务、子代理与根会话一视同仁、外部可查看，见 plan.md §7（待详细分析，
  不属于本次重构）。
