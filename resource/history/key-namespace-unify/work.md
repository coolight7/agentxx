# 实施记录

## 进度

- [x] 3.1 保留段 `agentxx.protect.*`（提交 `3d11c534`）
- [x] 3.2 提示词附加段键 `agentxx.*` / `plugin.*`
- [x] 3.3 `core:` 归属改成 `agentxx.*`
- [x] 3.4 两段式：三条广播改 `agentxx.client.*`，`agentxx.ui` 改名
- [x] 3.5 MCP 命名空间加 `agentxx.` 前缀（提交 `e904b4d2`，**后来按要求回退：`80a0341f`**）
- [x] 3.6 内置 id 改 snake_case（提交 `b8f71dab`）
- [x] 3.7 mediaxx 工具名改 `agentxx_mediaxx_*`（提交 `4d6dfc15`）
- [x] 3.8 放松插件 id 归属检查（提交 `0f0aae0b`，子模块 `476bfb1`）
- [x] 3.9 文档、注释、示例（提交 `169b3c36`）
- [x] 3.10 生成物、构建与测试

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

## 3.4 两段式：三条广播与接口表改名（已完成）

改了这些位置：

- 三条 client 侧广播改名：`agentxx.session.id` → `agentxx.client.session.id`、
  `agentxx.model.name` → `agentxx.client.model.name`、`agentxx.ui.theme` → `agentxx.client.ui.theme`
  - `agent/schema/ids.def.json` 三条记录，跑 `gen_ids.ps1` 重新生成 `agentxx_broadcast_ids.h`
  - `agent/schema/wire-schema.json` 的 `broadcast_value` 示例 topic
  - `client_plugin_manager.cpp` 只用生成常量 `broadcasts::*`，没有硬编码；注释改在
    `client_plugin_manager.h` 三处、`agent_tui.h`、`agent_tui_ui_actions.cpp`
  - 测试：`test_wire_roundtrip.cpp`、`test_wire_schema.cpp`、`test_client_plugins.cpp`
- 声明式界面表 IID：`agentxx.ui` → `agentxx.client.ui_content`
  - 子模块 `cxx_pluginxx`（提交 `5f332fa`）：`pluginxx/api/ui.h` 的 `PLUGINXX_INTERFACE_UI`
    改成 `PLUGINXX_APP_ID("client.ui_content")`，同步 `host/ui_content.h` 注释与 `README.md`
  - 主程序：`client_plugin_api.h`、`client_plugin_kit.h`、`plugin_interface_meta.h`、
    `client_plugin_manager.h`、`plugin_interfaces.h`、`client_plugin_manager.cpp` 的注释；
    代码宏（`AGENTXX_INTERFACE_UI` / `PLUGINXX_INTERFACE_UI`）引用不变
  - 测试：`test_boundaries.cpp`、`test_plugin_sdk.cpp` 注释
- 文档：`docs/zh-cn/design/plugins.md`（§9 表、广播表、§9.6、新增 §21.5 接口表与能力的名字，
  并写明 `agentxx.system_usage` 与端无关不按侧拆）、`docs/zh-cn/design/index.md`、
  `docs/zh-cn/design/tui.md`、`docs/en/design/plugins.md`、`docs/en/design/index.md`

改子模块头文件后的做法：跑 `cmake --build agent/build/windows-debug --config Debug --target cxx_pluginxx_repo`
把新头装到安装前缀（`agentxx-project-install/include/pluginxx/api/ui.h`），再跑 `--quick`；
插件 DLL 随内层 lib 构建一起重链（`exec/plugins` 下 DLL 时间戳都在本次构建内）。

验证：`windows_debug_build.bat --quick` 通过；`boundaries`(26)、`config_keys`(208)、
`wire_roundtrip`(380)、`wire_schema`(1080)、`plugin_sdk`(166)、`client_plugins`(1437)、
`plugins`(764) 全过。

## 3.5 MCP 命名空间加 `agentxx.` 前缀（已完成）

改了这些位置：

- `config_fragments.h` / `config_fragments.cpp`：新增 `normalizeMcpNamespace(raw, err)`：
  已带 `agentxx.` 原样返回，其余补前缀；空名字、只写 `agentxx.`、落在 `agentxx.protect.*`
  的返回空串并写 `err`。`parseMcpServerEntry()` 结尾规范化 `ns`，失败记 `XX_LOGW` 返回 false
- 所有命名空间的入口都先规范化：
  - `config_map.cpp` `readAgentMcpServers()`：JSON 对象分支（FFI）与 yaml 列表分支都规范化，
    失败的记警告跳过，规范化后再查重
  - `plugin_manager_runtime_config.cpp` `applyMcpServers()`：键规范化后写入 `mcpServerUrls`
  - `resource_applier.cpp` `addMcpServer()` / `removeMcpServer()`：入口规范化，冲突提示、
    `toolNamespace`、`appendComponentInfo.mcpTools` 与所有权记录都用全名
  - `plugin_mount_resources.cpp` `registerMcpServer()` / `unregisterMcpServer()`：日志里的名字用全名
- 测试：`test_config_map.cpp` 改查 `agentxx.web` / `agentxx.local`，新增规范化与保留段跳过的用例；
  `test_config_keys.cpp` 的 `mcpProbe` 参数与 `mcp.list[].namespace` 探针改 `agentxx.tools`，
  类型说明写清自动补前缀；`test_config_loader.cpp` 改查 `agentxx.fs` / `agentxx.git` / `agentxx.ok` /
  `agentxx.ns1` / `agentxx.ns2`；`test_plugin_resources.cpp` 主配置里的 `yaml_ns` / `yaml_ns2`
  与快照断言改全名
- 文档：`docs/zh-cn/design/index.md` 与 `docs/en/design/index.md` 配置样例改 `agentxx.my_mcp` 并注明规则；
  `docs/zh-cn/design/plugins.md` §10 加 MCP 命名空间一条、§21.5 加一条；`agentxx-config.yaml` 注释
- 生成物：`AGENTXX_UPDATE_CONFIG_KEYS=1` 重跑 `config_keys`，`config-keys.json` 与
  `docs/zh-cn/design/config-keys.md` 的 `mcp.list[].namespace` 说明更新

验证：`windows_debug_build.bat --quick` 通过；`config_map`(119)、`config_loader`(471)、
`plugin_resources`(121)、`config_keys`(208)、`boundaries`(26)、`plugin_sdk`(166)、
`assembly_snapshot`(38)、`config_validation`(54)、`agent_host`(412)、`plugins`(764) 全过。

注意：`plugins` 模块第一次与 `agent_host` 连着跑时第 38 段并发用例超时（`completed` 只到 1/1000），
单独重跑 764 项全过，属偶发时序。

## 3.6 内置 id 改 snake_case（已完成）

改了这些位置：

- `agent/schema/ids.def.json`：`agentxx.agent.context.countTokens` → `count_tokens`，
  `agentxx.agent.tool.summarizeOutput` → `summarize_output`；跑 `gen_ids.ps1` 重新生成
  `agentxx_point_ids.h`（`gen_ids.ps1 -Check` 通过）
- `agent/lib/include/agentxx/feature/points.h`：两个常量与注释
- 引用与注释：`middlewares/summarization.h`、`base_agent.cpp`、`feature/points_context.cpp`、
  `example_feature`（`CMakeLists.txt` 注释与 cpp 头注释）、`example_js/plugin.js:567`
  （原来写的 `agentxx.agent.point.context.countTokens` 不是任何已声明的 id，改成真 id）
- 测试：`test_feature_points.cpp`、`test_observability.cpp`、`test_plugin_feature.cpp`
- 文档：`docs/zh-cn/design/plugins.md` 的取值点表（含 `.tool.summarize_output` 缩写）
- 插件：`example_feature` 的 DLL 随内层 lib 构建重链，已用新 id 注册（`plugin_feature` 断言 424242 为证）

验证：`windows_debug_build.bat --quick` 通过；`feature_points`(212)、`plugin_feature`(65)、
`observability`(119)、`event_bridge`(267)、`summarization`(490)、`agent_host`(412) 全过。
`plugins` 报第 38 段并发用例（`example_caller` 1000 并发，5s 窗口）不完：当时 CPU 87%、内存 75%：
跑到 1 或 68/1000；同一台机器上曾完整通过 764/764，该段与本次改动无关。

## 3.7 mediaxx 工具名改 `agentxx_mediaxx_*`（已完成）

改了这些位置：

- `agentxx_mediaxx.cpp`：6 个工具名常量加 `agentxx_` 前缀；文件头注释与描述文本里提到的
  上游工具名一并改
- `mediaxx_library.h`（FftoolsStatus 注释）、`mediaxx_worker.h`（任务类别注释）里的工具名
- 文档：`docs/zh-cn/design/plugins.md` §13.3 的 6 条工具与限制一条；`docs/en/design/plugins.md`
  插件表里的工具名

没改的（有意保留）：`mediaxx_library.cpp` 的 `take("mediaxx_*", ...)` 是 libmediaxx 的导出符号，
`mediaxx_ops.h:29`、`mediaxx_worker.h:29/162` 与文档里“调 `mediaxx_*`”指的是库函数，
不是工具名。

验证：`build_plugins.ps1 agentxx_mediaxx` 重编通过（30s）；`client_plugins`(1437) 全过。

## 3.8 放松插件 id 归属检查（已完成）

改了这些位置：

- 子模块 `cxx_pluginxx`（提交 `476bfb1`）：
  - `host_core.h` `registerCapability()`：删掉 `plugin.<别的插件>.` 的拒绝分支（`ERROR_PERMISSION`）
  - `host_core.h` `declareBroadcastJson()`：同样删掉；已带 `plugin.` 的全名原样保留
  - `id_rules.h`：规则说明改成“只要求 `plugin.` 根，不限定第二段是本插件 id”；
    `isIdOfPlugin()` 保留，只用于“去前缀”一类判断，注释写明不作为写入口的拒绝依据
  - 改完跑了 `cmake --build agent/build/windows-debug --config Debug --target cxx_pluginxx_repo`
    把新头装到安装前缀（已核对安装侧头里没有旧的拒绝文本）
- 主程序：
  - `client_plugin_ui_content.cpp` `fullUiIdOf()`：`plugin.` 开头原样返回；
    `defineUiSlot()` 改成只要求 `plugin.` 开头而且后面有名字（原先要求 `plugin.<自己>.ui.`）
  - `agent_type.cpp` `validateAgentTypeName()` 本来就只要求 `plugin.` 根（`isPluginTopic`），
    只改注释与错误文本；`plugin_manager_adapters.cpp` 的日志文本同步
  - 注释：`agent_type.h`、`context.h`、`agent_plugin_kit.h`（两处 agent 类型说明）
- 测试：`test_client_plugins.cpp` 第 35 段，`plugin.other.ui.card` 的插槽声明由
  `ERROR_PERMISSION` 改成 `OK`
- 文档：`docs/zh-cn/design/plugins.md`（`define_slot` 的 id 规则、§21.1 新增一条：
  能力 / 广播 / 界面内容 / 插槽 / agent 类型名写全名时以 `plugin.` 开头就接受）

没改的：命令短名的 `plugin.<本插件>.` 前缀（`plugin_control_port.cpp` 的注册与注销）——
命令短名不允许带 `plugin.` 前缀，不是自选全名，不属本次范围。

验证：`windows_debug_build.bat --quick` 通过；`client_plugins`(1437)、`plugin_runtime`(853)、
`plugin_sdk`(166)、`plugin_host_mount`(172)、`boundaries`(26)、`plugins`(765) 全过。

## 3.9 文档、注释、示例（已完成）

改了这些位置：

- `example_js_execute_command/plugin.js`：只保留一个别名 `agentxx_execute_javascript`，
  删掉重复的 `agentxx_execute_js`；`test_plugins.cpp` 第 4.6 段同步
- `client_plugin_kit.h` 工具行例子里的旧工具名 `agentxx_fs_read` → `agentxx_filesystem_read`
- `test_event_hub.cpp:405` 的注释 `agentxx.agent.async.*` → `agentxx.protect.event.async.*`
- `AGENTS.md` 接口表一段的旧表名 `agentxx.ui` → `agentxx.client.ui_content`

查过无残留（排除 build / third_party / history）：`kReservedEventSegments`、
`agentxx.agent.event.{turn,tool.end,timer}`、`agentxx.agent.async.`、`core-runtime` /
`core-workdir` / `core-behavior` / `core:memory` / `core:skills` / `core:turn`、
`agentxx.session.id` / `agentxx.model.name` / `agentxx.ui.theme`、`agentxx.agent.point.`、
`agentxx_fs_read`。测试自己的 `core:test:*` / `core:alpha` 数据保留。

验证：`windows_debug_build.bat --quick` 通过；`plugins`(761，比之前少 4 条：删了重复别名的断言)
全过。

## 3.10 生成物、构建与测试（已完成）

- 生成物：`ids.def.json` 改过两次（3.4 与 3.6），两次都跑了 `gen_ids.ps1`，
  `gen_ids.ps1 -Check` 通过；`config-keys.json` 与 `docs/zh-cn/design/config-keys.md` 用
  `AGENTXX_UPDATE_CONFIG_KEYS=1` 重生成过
- 构建：`windows_debug_build.bat --quick` 通过；`build_plugins.ps1 agentxx_mediaxx` 通过
- 全量测试：`agentxx_test --log-level warn` 跑了 14 分 23 秒，56857 条通过、0 失败、0 跳过，161 个模块
- 无参数的完整构建（`windows_debug_build.bat`）跑了 40 分钟后失败在 `agentxx_ggml.cpp` 的 SD 分支，
  那段是后来合入的 `3fdf9cef`（工具权限改为运行时自查）引入的，不在本次改动范围（后来
  按要求单独修了，见下面“收尾后的两件事”）
- 跑全量测试时机器较忙的那次 `plugins` 第 38 段并发用例没过（见 3.6）；重跑与全量跑都通过

## 收尾后的两件事

### MCP 命名空间前缀回退（`80a0341f`）

老大要求回退：命名空间里的点会进工具名（`agentxx.my_mcp_<tool>`），上游对工具名字符集有要求时
可能被拒。用 `git revert e904b4d2` 整体回退，无冲突：`normalizeMcpNamespace()`、各入口的规范化、
测试与文档一并去掉；`config-keys.json` 与 `docs/zh-cn/design/config-keys.md` 回到
`string (必填; 命名空间)`。`work.md` 里的 3.5 段落保留作为历史记录。

验证：`windows_debug_build.bat --quick` 通过；`config_map`(105)、`config_loader`(471)、
`plugin_resources`(121)、`config_keys`(208)、`boundaries`(26) 全过。

### `agentxx_ggml` 编译错误修正（`a9ae69fb`）

`3fdf9cef` 把 SD / 语音工具从 `onWorkerAsync(...)` 改成协程处理函数时留了两处问题（图片 / 视频 /
ASR / TTS 四处同样）：

- `offloadAsync(c, [...]() -> ToolResult { ... })` 的工作体里用了 `c` 却没捕获：补上 `&c`
- 去掉 `onWorkerAsync(` 后末尾多留一个右括号（`})` + `);`）：改成 `}` + `);`

验证：`--target agentxx_ggml` 编过；内层 lib 工程（含全部内置插件）整体编过；
`config_map` / `config_loader` / `plugin_resources` / `config_keys` / `boundaries` 全过。
无参数的 `windows_debug_build.bat` 未重跑（顶层的依赖工程安装要 35 分钟）

## 遗留事项

- 已确认（2027-01-02）：
  - `agentxx.ui` 改名 `agentxx.client.ui_content`
  - MCP 命名空间前缀写成 `agentxx.<名字>`（后按老大要求回退，见上面一节）
  - 提示词附加段键的前缀检查按拒绝处理
- MCP 命名空间维持裸名（3.5 已回退），不再加 `agentxx.` 前缀；若以后还要加，先想好工具名里
  的点要换成什么字符
- `agentxx_test plugins` 第 38 段并发压力用例在机器忙时可能不过（5s 窗口内 1000 并发没完成）
- `resource/release-src/agentxx-config*.yaml` 注释里的插件路径还写着 `plugins/agentxx_execute_javascript`
  （实际目录是 `example_js_execute_command`），不是本次范围，未改
- `agentxx.ui.item` / `agentxx.client.components` 两条能力名未在本次确认名单里，未改
- 完整构建卡在 `agentxx_ggml.cpp` 的 SD 分支（`3fdf9cef` 引入的两处错误），已修（`a9ae69fb`）；
  无参数的 `windows_debug_build.bat` 还没重跑，需要时跑一次确认顶层流程
- `test_prompt_stability.cpp` 里的 `later` / `legacy-key` 是 JSON 往返用例（直写 `setAppendSection`
  与 `mergeFromJson`，不走插件入口），没有改
