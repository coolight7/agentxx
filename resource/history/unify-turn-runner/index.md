# 统一经过 AgentRunner 的会话轮次

## 基准
- 日期：2026-12-29
- 提交：`9a58e8e3`
- 难度：S
- 分类：重构

## 目标
- 所有会话轮次的执行（主轮次 `runTurnAsync`、内部消息轮次 `runInternalAsync`、子代理 `AgentHost::spawnOneTask`）走同一套流程，由 `AgentRunner` 处理中断与恢复。
- 每条路径都配齐基础组件：`EventBridge`、展示历史（viewMessage）、会话总线、取消令牌与跨线程快照、轮次起止事件、指标统计、持久化、插件轮次边界、轮末清理。
- 减少路径之间的差异，为后续查看子代理与内部会话内容（可视化、展示历史读取）打好基础。

## 状态
- 已完成

## 范围
- `agent/lib/include/agentxx/agent/base_agent.h`、`agent/lib/src/agent/base_agent.cpp`：新增统一轮次核心 `runSessionTurnAsync`，改造 `runTurnAsync` 与 `runInternalAsync`。
- `agent/lib/include/agentxx/agent/agent_runner.h`：更新统一核心与 hook 的注释。
- `agent/lib/src/agent/agent_host.cpp`：`spawnOneTask` 改为调用统一核心，保留进度回调与中断策略，补展示历史与取消登记。
- `agent/lib/src/agent/stream/event_bridge.cpp`：headless 时 `message_tip` 也写入展示历史（只写会话，不发增量）。
- 测试：`agent/test/core/test_agent.cpp`、`agent/test/core/test_agent_host.cpp`。
- 文档：`docs/zh-cn/design/index.md`、`docs/en/design/index.md`。
- 不包含：为子代理或内部会话新增 IO 端点、实时直播推送；子代理会话持久化的默认开关不打开。

## 关键决策
- `BaseAgent::runSessionTurnAsync(TurnRequest)` 作为唯一轮次入口，输入分两种模式：用户输入文本（主轮次，含附件/超长压缩/来源标记）与现成消息列表（内部路径与子代理）。
- 错误与取消仍由核心映射成 `TurnResult`；`runInternalAsync` 保持原语义：取消抛 `CancelledException`，出错抛 `std::runtime_error`，内存中断未处理也抛错，便于 A2A/ACP/训练外层按原逻辑处理。
- 子代理与内部路径的 `session->io` 为空：`EventBridge` 仍写展示历史与持久化，但不建直播流式段、不推实时增量和 tps 统计；内部路径与子代理的提示行（错误/取消/中断/轮次统计）与 `message_tip` 也写入展示历史；主轮次 `runTurnAsync(io=nullptr)` 保持原行为不写提示行。
- 同上下文子代理与父会话共用 sessionId，不往展示历史重复追加父会话的用户消息，也不重复发布轮次事件。
- `runInternalAsync` 的 `cleanupAfter` 在核心返回后执行（成功、出错都清理）。

## 结论
- 三条轮次入口现在都经 `runSessionTurnAsync`：会话总线、取消令牌与快照、指标、轮次事件、`EventBridge` 展示历史、`AgentRunner` 中断处理与恢复、轮末持久化统一在一处。
- 验证通过：`windows_debug_build.bat --quick lib test` ExitCode 0；`agent`、`agent_host`、`session_persistence`、`boundaries`、`state_machine`、`event_bridge`、`event_hub`、`event_stream`、`event_subagent`、`async_work`、`subagent_tool`、`acp`、`a2a`、`training`、`summarization`、`prompt_stability`、`prompt_stability_io`、`prompt_cache_prefix`、`plugin_agent_runtime`、`memgrowth`、`persist_semantics`、`view_replica`、`interrupt_bus`、`local_host_runtime`、`permission`、`input_delivery`、`session_admin`、`session_sync`、`shutdown_stages`、`cancel` 均为 0 失败。
- 说明：子代理没有 IO 端点时没有实时增量与 tps 推送，但展示历史（viewMessage）与持久化已由 `EventBridge` 写入；后续做查看可直接读会话展示历史（开启会话存储时已写入磁盘）。改动已提交（a7383382）。
