# 实施记录

## 进度

- [x] 第一步：SessionServerAgentIO 增加断开停止开关并改为默认不停止（2026-12-17）
- [x] 第二步：AgentServer / AgentSessionRuntime 传递开关，AgentSessionRuntime 支持无 client-io 运行（2026-12-17）
- [x] 第三步：jsonl 模式清理宽限期规避代码（2026-12-17）
- [x] 第四步：检查插件运行时通道与其他构造点（2026-12-17）
- [x] 第五步：更新测试与设计文档（2026-12-17）
- [x] 第六步：构建与测试验证（2026-12-17）

## 第一步：SessionServerAgentIO 断开行为

- `agent/lib/include/agentxx/agent/io/session_server_agent_io.h`
  - `Config` 新增 `stopWhenAllClientsDisconnected`（默认 false），放在 `interruptTimeout` 之后；
    `gracePeriod` 注释写明只在该开关打开时生效。
  - 类注释、`ClientOptions` 角色注释、`run()`、`onDisconnect()` 注释按新行为改写。
- `agent/lib/src/agent/io/session_server_agent_io.cpp`
  - `onDisconnect`：仅当开关打开、无存活客户端且轮次活动时调用 `startGraceTimer()`。
  - `startGraceTimer`：顶部防御未打开开关时直接返回；保留 `event.allow_headless_turn` 的覆盖。
  - `handleInterrupt`：没有客户端且 `interruptTimeout <= 0` 时打一条告警，说明会等到重连、停止或取消。
  - `failAllPending`、`stopImpl`、`hasAliveClient` 注释补充默认不断线停止的说明。

## 第二步：AgentServer / AgentSessionRuntime

- `agent/lib/include/agentxx/agent/io/agent_server.h`、`agent/lib/src/agent/io/agent_server.cpp`
  - `AgentServer::Config` 新增同名开关，`getOrCreateController` 传给 `SessionServerAgentIO::Config`。
- `agent/lib/include/agentxx/agent/session_runtime.h`、`agent/lib/src/agent/session_runtime.cpp`
  - `Config` 新增同名开关；`clientIO` 可以为空，`clientExecutor` 只在有客户端端点时必填。
  - 构造函数：`clientIO_` 为空时不建 Channel 传输对，只建服务端点。
  - `start` / `runMain` / `finishMain` / `stop`：客户端相关调用都用 `if (clientIO_)` 保护。
  - `sendInput` / `cancel` / `selectModel` / `requestContextMessages`：没有客户端端点时直接 post 到
    agent io 线程调用 `serverIO_->onPeerMessage(...)`。
- `agent/lib/include/agentxx/agent/base_agent.h`、`agent/lib/include/agentxx/agent/config.h`
  - `eventAllowHeadlessTurn` / `initEventHub` 注释：该开关只管事件中心在没有驱动端时是否自起一轮；
    端点默认断线不停止，打开断线停止后该开关仍阻止取消轮次。
- `agent/client/src/config_loader.cpp`：`event.allow_headless_turn` 的解析注释改成
  "没有驱动端时事件中心自己起一轮"。

## 第三步：jsonl 模式

- `agent/client/src/io/jsonl/jsonl_mode.cpp`：删除 `kGracePeriod` 常量与赋值，保持默认
  "断线不停止会话"，由收尾流程显式 `serverIO->stop()`。

## 第四步：检查插件与其他构造点

- `agent/lib/src/plugin/plugin_manager_runtime.cpp`（`runtimeStartChannel`）：
  通道用 `PluginChannelAgentIO` 作 client 端点；关通道（`close_channel`）、摘根或插件回收时
  `runtimeCloseChannelNow` 先交 `CLOSED` 事件再调用 `runtime->stop()`，不经过 `onDisconnect`，
  因此不受本次默认行为变化影响，没有改代码。
- `agent/lib/src/control/control_plane.cpp`（`createController`）：单独构造 `SessionServerAgentIO`
  并 `co_spawn(run())`，本来就不接 transport；Control 角色不参与存活客户端判断，没有改。
- `agent/lib/src/ffi/ffi_runtime.cpp`、`agent/client/src/mode_runners.cpp`：使用
  `AgentSessionRuntime` 且都给了 client-io，没有设置宽限期，没有改。
- `docs/zh-cn/design/plugins.md` §19.2 补充：通道由管理器显式停掉驱动壳，不依赖端点断线停止。

## 第五步：测试与文档

- `agent/test/core/test_remote_agent.cpp`
  - 第 7 个 grace 用例与 1:N 用例显式打开 `stopWhenAllClientsDisconnected`。
  - 新增 7b `test_session_controller_disconnect_keeps_running`：开关关闭时，断线并超过 gracePeriod
    后挂起的中断不结束；迟到的应答仍能结束等待。
  - 新用例里断线要关闭服务端 transport 再 `onDisconnect()`：客户端的 transport close 不会改变
    服务端 transport 的 `alive()`。
- `agent/test/core/test_session_runtime.cpp`
  - 参数校验断言改为 `clientIO == nullptr` 也能创建。
  - 新增 `testRuntimeStandalone`（没有 client-io 跑一轮）与 `testStandaloneSessionServerIO`
    （直接构造 `SessionServerAgentIO` 不设 transport，经 `onPeerMessage` 送入输入）。
- 文档：`docs/zh-cn/design/index.md`、`events.md`、`control-plane.md`、`plugins.md`，
  `docs/en/design/index.md` 对应段落。

## 第六步：验证

- `agent/script/windows_debug_build.bat --quick`：构建通过。
- `agentxx_test --log-level warn remote_agent session_runtime`：修复新用例的断线模拟后，
  remote_agent 609 通过、session_runtime 66 通过。
- `session_runtime cancel event_delivery session_sync`：203 通过。
- `plugin_agent_runtime plugin_example_runtime config_keys`：全部通过。
- `boundaries`：用词检查发现新加注释里的 `透传`，改成 `原样传给` 后 22 通过。
- `jsonl_mode control_identity control_info control_uri control_mcp`：357 通过。
- `ffi_c_api`：625 通过。
- 完整构建与提交前检查未跑（收尾时按需要补）。

## 遗留事项

- 没有新增 yaml 配置键：server 形态要打开断线停止得改代码里的 `AgentServer::Config`；
  需要时可以给 `server.agentServer` 加配置键并更新 `config-keys.md`。
