# 计划：agent-io 独立运行与断开行为调整

## 1. 背景

`SessionServerAgentIO` 当前的运行状态与 client-io 的连接状态绑定：

- `onDisconnect` 在全部 UI 客户端断开且轮次活动时启动 `gracePeriod` 定时器，到期取消轮次并结束挂起中断；
- `Config::gracePeriod <= 0` 时断开即取消；
- 该行为只有 `event.allow_headless_turn` 能绕过，默认仍是"断开后停止会话"。

结果是 agent 端无法在没有客户端时继续执行，也不能不接客户端单独运行；插件通道等使用方也被迫依赖 client-io 连接。

## 2. 现状调查

- `agent/lib/include/agentxx/agent/io/session_server_agent_io.h`
  - `Config` 只有 `gracePeriod`，没有开关；类注释写明"仅当所有客户端均断开且轮次活动时才进入宽限期"。
  - `onDisconnect` / `startGraceTimer` / `cancelGraceTimer` / `failAllPending` / `agentConfigAllowsHeadlessTurn`。
  - `run()` 驱动循环本身不依赖客户端，但 `handleInterrupt` 经 `sendToPeer` 广播询问，无客户端时会等待到超时或取消。
- `agent/lib/src/agent/io/session_server_agent_io.cpp`
  - `onDisconnect` 末尾无条件在无存活客户端且轮次活动时调用 `startGraceTimer()`。
  - `startGraceTimer` 先看 `event.allow_headless_turn`，再看 `gracePeriod <= 0` 或定时器。
- `agent/lib/include/agentxx/agent/io/agent_server.h` / `agent_server.cpp`
  - `getOrCreateController` 把 `gracePeriod` 等配置转给 `SessionServerAgentIO::Config`。
  - `serveTransport` 在连接结束时调用 `ctrl->onDisconnect(transport)`。
- `agent/lib/include/agentxx/agent/session_runtime.h` / `session_runtime.cpp`
  - `AgentSessionRuntime::create` 要求 `clientIO` 非空；构造时固定建立 Channel 传输对并给两个端点设置 transport。
  - `start` / `runMain` / `finishMain` / `stop` 多处直接调用 `clientIO_`。
- `agent/client/src/io/jsonl/jsonl_mode.cpp`
  - 用 `kGracePeriod = 1h` 规避默认 30 秒断线取消。
- `agent/lib/src/plugin/plugin_manager_runtime.cpp`
  - `runtimeStartChannel` 用 `PluginChannelAgentIO` 作为 client-io，配合 `AgentSessionRuntime` 驱动根 agent 的会话；
    通道关闭由 `runtimeCloseChannelNow` 显式调用 `runtime->stop()`。
- `agent/lib/src/control/control_plane.cpp`
  - `createController` 单独构造 `SessionServerAgentIO` 并 `co_spawn(ctrl->run())`，是现有的无客户端运行路径。
- 测试：`agent/test/core/test_remote_agent.cpp` 的 grace 与 1:N 用例、`agent/test/core/test_session_runtime.cpp` 的创建参数断言。

## 3. 方案

1. `SessionServerAgentIO`
   - `Config` 增加 `bool stopWhenAllClientsDisconnected = false`。
   - `onDisconnect` 仅在该开关打开、无存活客户端且轮次活动时调用 `startGraceTimer()`。
   - `startGraceTimer` 顶部判断开关；保留 `event.allow_headless_turn` 的"允许无客户端跑完"覆盖与 `gracePeriod` 逻辑。
   - 更新类、字段、方法注释；无客户端时为 HIL 长时间等待补一条告警日志。
2. `AgentServer`：`Config` 增加同名开关并传给控制器。
3. `AgentSessionRuntime`
   - `Config` 增加同名开关并传给 `SessionServerAgentIO::Config`。
   - `clientIO` 允许为空：不建传输对、不起客户端接收循环/hello，`runMain` 跳过客户端回调；
     `sendInput` / `cancel` / `selectModel` / `requestContextMessages` 在无 client-io 时直接投递给服务端点的 `onPeerMessage`。
4. `jsonl_mode.cpp`：删除 1 小时宽限期规避代码。
5. 插件运行时通道：`runtimeStartChannel` 的通道用 `PluginChannelAgentIO`，关闭路径（`close_channel` / 摘根 / 插件回收）显式调用 `runtime->stop()`，不经过 `onDisconnect`，不受默认行为变化影响；不改代码，在 `plugins.md` §19.2 写明。
6. 测试
   - 旧 grace 用例改为显式打开开关；新增默认不取消、单独构造运行的用例。
   - `test_session_runtime` 更新创建参数断言，新增无 client-io 运行用例。
7. 文档：更新 `session_server_agent_io.h`、`agent_server.h`、`session_runtime.h`、`config.h`、`base_agent.h` 注释；
   `docs/zh-cn/design/index.md`、`events.md`、`control-plane.md`、`plugins.md` 与 `docs/en/design/index.md` 对应段落。

## 4. 边界与兼容

- 本次为未发布重构，允许破坏性调整：默认行为由"断开后取消轮次"改为"断开不影响会话"。
- 需要旧行为的使用方在 `SessionServerAgentIO::Config` / `AgentServer::Config` / `AgentSessionRuntime::Config` 打开开关。
- `event.allow_headless_turn` 语义保留：控制事件中心在无驱动端时是否自起一轮；开关打开时仍阻止断线取消。
- 不新增 yaml 配置键（可选项：后续给 `server.agentServer` 增加对应配置键）。

## 5. 验证

- 构建：`agent/script/windows_debug_build.bat --quick`
- 测试：`agentxx_test --log-level warn remote_agent session_runtime cancel event_delivery session_sync`，
  以及插件相关 `plugin_agent_runtime`、`plugin_example_runtime`、`plugins`、`boundaries`。

## 6. 风险

- 旧测试依赖断线取消：需同步改为显式打开开关。
- `AgentSessionRuntime` 放开 `clientIO == nullptr` 后，调用方需自行保证不访问空客户端端点（已在实现中判空）。
- 独立运行且无客户端时 HIL 中断可能一直等待：由 `interruptTimeout` 或取消/停止结束，并在日志提示。
