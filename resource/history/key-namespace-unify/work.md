# 实施记录

## 进度

- [x] 3.1 保留段 `agentxx.protect.*`（提交 `3d11c534`）
- [x] 3.2 提示词附加段键 `agentxx.*` / `plugin.*`
- [x] 3.3 `core:` 归属改成 `agentxx.*`
- [ ] 3.4 两段式：三条广播改 `agentxx.client.*`，`agentxx.ui` 改名
- [ ] 3.5 MCP 命名空间加 `agentxx.` 前缀
- [ ] 3.6 内置 id 改 snake_case
- [ ] 3.7 mediaxx 工具名改 `agentxx_mediaxx_*`
- [ ] 3.8 放松插件 id 归属检查
- [ ] 3.9 文档、注释、示例
- [ ] 3.10 生成物、构建与测试

## 3.1 保留段 `agentxx.protect.*`（已完成）

改了这些位置：

- `agent/lib/include/agentxx/event/naming.h`：删 `kReservedEventSegments` / `isReservedEventSegment`；
  新增 `kProtectRoot`、`kProtectEventPrefix`、`kProtectAsyncPrefix`、`kProtectAsyncDoneEvent`、
  `isProtectedName()`；`isEventName` / `validateEventName` / `validateAgentEventName` 适配新段
- `agent/lib/src/event/hub.cpp`：定时事件前缀、`isFrameworkEventName`、`isAsyncResultEvent`、
  `mayCreateByPublish` 改按 `agentxx.protect.*` 判断
- `base_agent.cpp`、`nodes/toolcall.cpp`、`session_event_target.cpp`、`hub_text.cpp`、
  `async_work_delivery.cpp`：内建事件名换成 `agentxx.protect.event.*`
- `agent/schema/ids.def.json` 广播 id 改 `agentxx.protect.event.async.done`，跑 `gen_ids.ps1`
  重新生成 id 头
- 注释与文档：`async_work.h`、`events.h`、`hub.h`、`agent_plugin_kit.h`、`plugin_api.h`、`prompt.cpp`、
  `docs/zh-cn/design/{events,index,plugins,roadmap}.md`、`docs/en/design/index.md`
- 测试：`test_event_hub.cpp`、`test_event_hub_tools.cpp`、`test_async_tools.cpp`、`test_agent_host.cpp`、
  `test_event_delivery.cpp`、`test_event_subagent.cpp`、`test_event_naming.h`

验证：`windows_debug_build.bat --quick` 通过；`event_hub`、`event_tools`、`event_delivery`、
`event_subagent`、`async_work`、`async_tools`、`agent_host`、`events`、`boundaries` 全过。

## 3.2 提示词附加段键 `agentxx.*` / `plugin.*`（已完成）

改了这些位置：

- `agent/lib/include/agentxx/agent/prompt.h`：常量改 `kSectionRuntime = "agentxx.runtime"`、
  `kSectionWorkDir = "agentxx.workdir"`、`kSectionBehavior = "agentxx.behavior"`；新增
  `kBuiltinSectionPrefix = "agentxx."`、`kPluginSectionPrefix = "plugin."` 与 `isPluginSectionKey()`；
  `isBuiltinSectionKey()` 改为判 `agentxx.` 前缀且不在 `agentxx.protect.*`
- `agent/lib/src/agent/prompt.cpp`：默认附加段键改 `agentxx.runtime` / `agentxx.workdir` /
  `agentxx.behavior` / `agentxx.skill`；`orderedAppendSections` 排除键改 `agentxx.summarization`
- `code_agent.cpp`：worktree 段键改 `agentxx.git_worktree`；`summarization.cpp` 回退键改
  `agentxx.summarization`；`skill.cpp` 注释同步
- 写入入口检查（拒绝）：
  - `plugin_mount_prompt.cpp` `setPromptJson()` 在登记贡献前检查 `appendSystemPrompts` 的键，
    不是 `plugin.` 开头就记告警日志并返回 `AGENTXX_RESULT_ERROR_ARG`（整次调用不生效）
  - `plugin_manager_runtime_config.cpp` `applyPrompt()` 改为返回 bool 与 `err`：`prompt.append`
    的键不是 `plugin.` 开头时写 `err`（`prompt.append['<键>'] 必须以 plugin. 开头`），根创建失败
- 插件键改名：
  - `agentxx_planning`：`plugin.planning`（日志文本同步）
  - `agentxx_codegraph`：`plugin.codegraph`（日志文本同步）
  - `agentxx_llm_uncensored`：默认键 `plugin.llm_uncensored`；`args.key` 只写 `plugin.` 后面的名字，
    写了完整前缀也接受，空值回到默认名
  - `agentxx_chatbot`：`plugin.chatbot_input_guide` / `plugin.chatbot_silence`（注释、README 同步）
- `training.cpp`：给模型的说明改列 `plugin.planning` / `agentxx.skill` / `plugin.codegraph`，
  注释里的内置段前缀说明改 `agentxx.*`
- 测试：`test_agent.cpp`（内置段常量、`isPluginSectionKey` 断言、排序断言改为
  `agentxx.behavior,agentxx.runtime,agentxx.skill,agentxx.workdir,plugin.planning,`）、
  `test_summarization.cpp`、`test_training.cpp`（补丁键与内置段跳过断言）、`test_plugins.cpp`、
  `test_llm_uncensored.cpp`、`test_plugin_cleanup.cpp`、`test_plugin_runtime.cpp`（新增非 `plugin.`
  键被拒绝的用例）、`test_start_fail.cpp`
- 文档：`docs/zh-cn/design/index.md`、`docs/zh-cn/design/plugins.md`、`docs/en/design/index.md`

验证：`windows_debug_build.bat --quick` 通过；`prompt_stability`(19)、`training`(99)、
`plugin_runtime`(853)、`plugin_cleanup`(95)、`summarization`(490)、`agent`(263)、`plugins`(764)、
`plugin_llm_uncensored`(34)、`codegraph`(31)、`plugin_example_chatbot`(271)、`boundaries`(26) 全过。
插件 `build_plugins.ps1 agentxx_planning agentxx_codegraph agentxx_llm_uncensored agentxx_chatbot`
已重编（DLL 时间晚于源码）。

注意：测试要跑 `agent/build/windows-debug/exec/agentxx_test.exe`，它旁边才有 `plugins/`；
内层测试工程里的 `Debug/agentxx_test.exe` 找不到插件目录，`plugin_cleanup` 一类会因路径为空失败。

## 3.3 `core:` 归属改成 `agentxx.*`（已完成）

改了这些位置：

- `memory_file.h`：`kSectionKey` 与 `kSectionOwner` 都改成 `agentxx.memory`
- `skill.h`：`kSectionKey` 与 `kSectionOwner` 都改成 `agentxx.skills`
- `feature/points.h`：`kOwnerCountTokens` → `agentxx.context.token_estimate`，
  `kOwnerSummarize` → `agentxx.context.summarize`
- `base_agent.cpp`：轮次事件 owner 改 `agentxx.turn`（两处发布点与注释）
- `feature.cpp`：默认归属 `core:unknown` 改 `agentxx.unknown`
- 注释：`prompt_sources.h`（key/owner 示例）、`hub.h`（owner 取值）、`feature.h`、`value_cache.h`
  （`core:<域>:<实现>` → `agentxx.<域>.<实现>`）
- 测试：`test_plugin_resources.cpp` 改引用 `kSectionKey` / `kSectionOwner` 常量；
  `test_prompt_sources.cpp` 的示例 owner 改 `agentxx.memory`；`test_event_hub_tools.cpp` 的
  `core:turn` 改 `agentxx.turn`。其他 `core:test:*` / `core:alpha` 是测试自己的数据，不改

`plugin:` / `host:` 这类 owner 标记不在本次范围，保持原样。

验证：`windows_debug_build.bat --quick` 通过；`feature_points`(212)、`prompt_sources`(47)、
`plugin_feature`(65)、`plugin_resources`(121)、`event_tools`(97)、`prompt_stability`(19)、
`agent_host`(412)、`summarization`(490)、`plugin_cleanup`(95) 全过。

## 遗留事项

- 已确认（2027-01-02）：
  - `agentxx.ui` 改名 `agentxx.client.ui_content`
  - MCP 命名空间前缀写成 `agentxx.<名字>`
  - 提示词附加段键的前缀检查按拒绝处理
- `test_prompt_stability.cpp` 里的 `later` / `legacy-key` 是 JSON 往返用例（直写 `setAppendSection`
  与 `mergeFromJson`，不走插件入口），没有改
