# 计划：agentxx_subagent 工具去掉三个参数

## 1. 背景

`agentxx_subagent` 工具定义里有 `system_prompt`、`tools`、`enable_summarization` 三个参数，
由模型自己填。子代理的系统提示词、工具范围和是否压缩不该由模型选：它们应当与调用它的会话
一致。工具定义里也不该留这三个字段占位置。

要求：只去掉工具这一侧（模型看到的参数与工具自己解析的参数）；插件与代码调用 subagent 时
（`agentxx::base::SubagentTask` 的字段、`service.subagent.execute` 总线服务、后台任务、
`AgentHost::spawnBatch`）继续按参数取值。

## 2. 现状调查

### 2.1 工具定义

`SubAgentManagerTool::get_definition`（`agent/lib/src/tools/subagent.cpp`）：

- 两份 schema：`taskItemSchema`（`tasks` 数组元素）与顶层 `params`；
- 两份都带 `system_prompt` / `tools` / `enable_summarization`；
- 参数说明文本来自 `AgentPrompt::toolPrompt["agentxx_subagent"].args`
  （`agent/lib/src/agent/prompt.cpp`，键 `system_prompt` / `tools` / `enable_summarization`）。

### 2.2 工具执行

`SubAgentManagerTool::execute_async` 被两条路共用：

1. 模型调用：`ToolcallWrapNode` 调 `execute_async(args)`，执行前注入 `sessionId`（调用会话 id）
   与 `tool_call_id`（toolcall.cpp:659）；
2. 代码调用：`registerOnBus` 里 `service.subagent.execute` 的处理函数调用同一个
   `execute_async(req.arguments)`；目前唯一的请求方是上下文压缩中间件
   （`agent/lib/src/middlewares/summarization.cpp:687` 起），它传
   `enable_summarization: false`、`keep_provided_system: true`、`inherit_request_tools: true`、
   `disable_tool_execution: true`。

`execute_async` 把参数解析成 `TaskArg`，再拼成中断参数 `{tasks:[...]}`，交给
`parseSubagentBatchFromInterrupt` → `AgentHost::spawnBatch` → `spawnOneTask`。

另一条模型侧路径：`agentxx_async_run {tool:"agentxx_subagent", args:{...}}`
（`agent/lib/src/tools/async_tools.cpp`），直接从 `args` 读这三项填进 `AsyncWorkSpec`。

### 2.3 spawnOneTask 里三件事的落地

`AgentHost::spawnOneTask`（`agent/lib/src/agent/agent_host.cpp`）：

- `systemPrompt`：非空直接作为子代理会话首条 system 消息；空且非同上下文时填占位文本
  「你是一个专门处理用户请求的辅助助手.」。之后 `ModelCallWrapNode::baseRun`
  （`agent/lib/src/nodes/modelcall.cpp:1237`）会按 `overrides.keepProvidedSystemMessage`
  决定是否重建 system 消息 —— 该开关目前只在 `sameContext`（任务带 `sessionId`）时赋值，
  所以独立运行的子代理那里的 system 文本会被子代理自己的配置覆盖；
- `tools`：`["*"]` = 用父 agent 的 `toolNames` 作白名单（继承父工具）；`[]` = 无工具；
- `enableSummarization`：写入 `subCfg->enableSummarization`，缺省沿用配置拷贝。

模型单任务调用会被注入 `sessionId`，所以走同上下文模式；`tasks` 批量里的任务没有 `sessionId`，
走独立会话。

## 3. 方案

1. `subagent.h` / `subagent.cpp`
   - 新增 `callerSystemPrompt(ctx, sessionId)`：取调用会话的 system 提示词（会话首条 system
     消息；还没有时按 agent 配置重建一份）。
   - `execute_async` 只给模型用：不读那三项参数，固定为调用会话的 system 提示词、`tools=["*"]`、
     `enable_summarization=true`，并让子代理保留这份 system 消息
     （`keep_provided_system`，文本非空时才置位）；三个内部开关
     （`keep_provided_system` / `inherit_request_tools` / `disable_tool_execution`）在模型侧
     也忽略。
   - 新增 `executeInternalAsync`：`service.subagent.execute` 用，解析逻辑与现在一致。
   - 两份 schema 去掉三个字段，`tasks` 说明文本同步。
2. `async_tools.cpp`：subagent 分支不再读那三项，固定值同上（`spec.systemPrompt` /
   `spec.tools` / `spec.enableSummarization` / `spec.keepProvidedSystemMessage`）。
3. `agent_host.cpp`：`keepProvidedSystemMessage` 移出 `sameContext` 判断，独立运行时在
   调用方给了非空 `system_prompt` 的情况下也保留 system 消息。
4. `prompt.cpp`：删掉三个参数说明，`depict` 里与 `system_prompt` 相关的句子换成固定行为说明。
5. 用例 `agent/test/core/test_subagent_tool.cpp`：
   - 工具定义里不再有这三个字段；
   - 模型调用即使带上这三项也按固定值进入中断参数；
   - `executeInternalAsync`（代码路径）仍按参数取值（原 S3-C 的三个开关用例搬到这里）。
6. 文档：`docs/zh-cn/design/events.md` §`kind=agent` 的参数列表与英文对应章节。

## 4. 边界与兼容

- `events::SubagentBatchItem` / `SubagentTask` / `AsyncWorkSpec` 字段不变；
- `parseSubagentBatchFromInterrupt` 不变，旧的单发格式与 `tasks` 格式都照旧解析；
- 上下文压缩、后台任务、插件提交的参数不受影响；
- 工具定义少了三个字段：模型若仍按旧习惯传，会被忽略（按固定值走），不报错。

## 5. 验证

- 编译：`agent/script/windows_debug_build.bat --quick`
- 测试：`agentxx_test --log-level warn subagent_tool subagent_bus async_tools agent_host
  summarization boundaries`

## 6. 风险

- `keepProvidedSystemMessage` 在独立运行生效后，给了 `system_prompt` 又要求保留的调用方
  会拿到调用的原文（原来会被子代理配置重建）。目前只有上下文压缩用它，且同时带 `sessionId`；
  新增的模型路径正是要这个效果。
- 模型侧强制 `tools=["*"]`：子代理会挂插件与 MCP（与之前缺省行为一致，之前缺省也是这样）。
