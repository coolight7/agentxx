# agentxx_subagent 工具去掉三个参数

## 基准

- 日期：2026-12-26
- 提交：`815b0d3d`
- 难度：C
- 分类：重构

## 目标

- 从 `agentxx_subagent` 工具（模型看到的那一侧）去掉 `system_prompt`、`tools`、
  `enable_summarization` 三个参数。
- 模型派发子代理时这三项固定：系统提示词 = 调用会话的系统提示词，工具 = 继承调用会话的工具，
  上下文压缩 = 开。
- 插件与代码调用 subagent（`SubagentTask` 字段、`service.subagent.execute`、后台任务、
  调用 `AgentHost::spawnBatch`）继续支持这三项。

## 状态

- 已完成

## 范围

- `agent/lib/src/tools/subagent.cpp` / `agent/lib/include/agentxx/tools/subagent.h`：工具定义与执行
- `agent/lib/src/tools/async_tools.cpp`：`agentxx_async_run` 的 subagent 分支（同样是模型侧）
- `agent/lib/src/agent/prompt.cpp`：`agentxx_subagent` 的参数说明文本
- `agent/lib/src/agent/agent_host.cpp`：`keepProvidedSystemMessage` 在独立运行时也生效
- `agent/test/core/test_subagent_tool.cpp`：工具定义、固定值、代码路径的用例
- 文档：`docs/zh-cn/design/events.md` 与英文对应章节
- 不做：`events::SubagentBatchItem` / `SubagentTask` 字段、`parseSubagentBatchFromInterrupt`、
  上下文压缩中间件、插件 `submit_async_work` 的参数

## 关键决策

- 模型侧与代码侧共用一个 `execute_async`，无法区分调用方；改为 `execute_async`（模型侧，
  固定三项）与 `executeInternalAsync`（总线服务，仍按参数取值）两个入口，共用实现。
- "固定成调用会话的系统提示词"要真正生效，需要同时让子代理保留传进来的 system 消息
  （`keep_provided_system`）。该开关原先只在同上下文模式生效，现在独立运行的子代理也生效
  （调用方给了非空 `system_prompt` 时才保留，避免把占位文本当成系统提示词）。
- `agentxx_async_run {tool:"agentxx_subagent"}` 也是模型侧入口，一并固定，否则模型可以绕开
  工具定义继续指定这三项。

## 结论

- 工具定义、执行、提示词文本、文档、用例都已改；编译与相关测试模块通过。
- 遗留：`session_id` 参数（模型侧）本就与代码读取的 `sessionId` 不是同一个键，模型传它没有
  效果，本次未动。
