# 实施记录

## 进度

- [x] 工具定义与执行（`subagent.h` / `subagent.cpp`）
- [x] `agentxx_async_run` 的 subagent 分支（`async_tools.cpp`）
- [x] `keepProvidedSystemMessage` 在独立运行生效（`agent_host.cpp`）
- [x] 提示词文本（`prompt.cpp`）
- [x] 用例（`test_subagent_tool.cpp`、`test_summarization.cpp`）
- [x] 文档（`docs/zh-cn/design/events.md`、`index.md`）

## 代码

- `agent/lib/include/agentxx/tools/subagent.h`
  - `execute_async` 注释写明只给模型用、三项固定；
  - 新增 `executeInternalAsync`（虚函数，总线服务用）与私有 `executeImpl(arguments, modelCall)`；
  - 新增 `callerSystemPrompt(ctx, sessionId)`。
- `agent/lib/src/tools/subagent.cpp`
  - `callerSystemPrompt`：取会话首条 system 消息，没有时用 `buildSystemPromptStable` 重建；
  - `get_definition`：两份 schema 去掉 `system_prompt` / `tools` / `enable_summarization`，
    `tasks` 说明文本同步；
  - `executeImpl` 在 `modelCall` 时把三项填成调用会话的系统提示词、`["*"]`、`true`，
    并置 `keep_provided_system`（文本非空时），三个内部开关不认模型参数；
  - `registerOnBus` 改调 `executeInternalAsync`。
- `agent/lib/src/tools/async_tools.cpp`：subagent 分支不再读那三项，按同一条固定规则填
  `spec.systemPrompt` / `spec.tools` / `spec.enableSummarization` /
  `spec.keepProvidedSystemMessage`。
- `agent/lib/src/agent/agent_host.cpp`：`keepProvidedSystemMessage` 移出 `sameContext`
  判断，独立运行时只有在调用方给了非空 `system_prompt` 时才保留。
- `agent/lib/src/agent/prompt.cpp`：`agentxx_subagent` 去掉三项参数说明，`depict` 写明
  三项固定。

## 测试

- `test_subagent_tool.cpp`
  - 工具定义：顶层与 `tasks` 元素都不再含三项，加了反向断言；
  - 模型路径：即使参数里带三项（含 `tools: [...]`、`enable_summarization: false`）也按
    固定值写进中断参数，并带 `keep_provided_system`；
  - 内部开关：模型路径不认 `inherit_request_tools` / `disable_tool_execution`；
  - 新增 `executeInternalAsync` 用例：三项与三个开关都按参数进入中断参数，且能被
    `parseSubagentBatchFromInterrupt` 解析回来。
- `test_summarization.cpp`：伪造的子代理管理器改为覆写 `executeInternalAsync`
  （压缩走总线服务，对应代码路径入口）。
- `test_agent_host.cpp`：新增 `test_host_spawn_keep_provided_system`：独立运行的子代理
  带 `keepProvidedSystemMessage` 时请求里的 system 就是调用方给的原文，不带时仍按配置重建。

## 验证

- `agent/script/windows_debug_build.bat --quick`：通过。
- `agentxx_test --log-level warn subagent_tool subagent_bus summarization agent_host
  async_tools event_subagent boundaries`：全部通过（subagent_tool 170、subagent_bus 19、
  summarization 485、agent_host 229、async_tools 194、event_subagent 68、boundaries 25）；
  `async_work` 146、`prompt_stability` 19、`assembly_snapshot` 38、`toolcall_args` 306 也都是通过。

## 遗留事项

- 模型侧的 `session_id` 参数与代码读的 `sessionId` 不是同一个键，模型传它没有效果；
  与本次改动无关，未动。
- 首次跑 `summarization` 时测试的伪造类还覆写着 `execute_async`，导致压缩请求走不到伪造
  实现（1 个用例失败并触发断言）；已改为覆写 `executeInternalAsync`。
