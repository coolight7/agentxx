# 计划：key 命名空间与前缀统一

## 1. 背景

各类 key 的前缀现在不统一，后续再加名字时容易撞车，也不容易看出归属：

- 事件中心的保留子段散在 `agentxx.agent.event.` 下面（`turn.` / `tool.` / `subagent.` / `timer.` / `host.`），
  每加一种内建事件就要往表里补一条，而且表里的 `subagent.` / `host.` 并没有实际使用者
- 提示词附加段的内置键是 `core-*`；运行时提示词来源的归属是 `core:memory` / `core:skills`；
  功能埋点的归属是 `core:context:*`；事件中心的归属是 `core:turn` —— 同一个 "核心" 概念有三种写法
- 内置 id 的段内写法混用 camelCase 与 snake_case（`agentxx.agent.context.countTokens` 对
  `agentxx.agent.host.client_attached`）
- 有几条两段式的接口 / 广播 / 能力（`agentxx.session.id`、`agentxx.model.name`、`agentxx.ui.theme`、
  `agentxx.system_usage`、`agentxx.ui`），看不出属于 client 还是 agent
- 插件 key 的归属检查不一致：pluginxx 的能力 / 广播强制定全名必须落在 `plugin.<本插件 id>.`，
  agentxx 的事件与功能埋点只要求 `plugin.`
- `agentxx_mediaxx` 插件的工具名用另一套前缀 `mediaxx_*`
- MCP 命名空间是配置里写的裸名
- 示例与注释里有和正式名字对不上的写法

## 2. 现状调查

### 2.1 保留段与事件中心

| 位置 | 现状 |
|---|---|
| `agent/lib/include/agentxx/event/naming.h` | `kReservedEventSegments` = `turn.` / `tool.` / `subagent.` / `timer.` / `host.`；`isReservedEventSegment()` 只处理 `agentxx.agent.event.` 前缀下的名字；`validateEventName()` 允许 `agentxx.agent.event.*` / `agentxx.agent.async.*` / `plugin.*`；`validateAgentEventName()` 只允许 `agentxx.agent.event.*`；`isEventName()`、`validateReadableTopic()`、`validateBuiltinTopic()`、`validateFeaturePointId()` 互相引用这一组前缀 |
| `agent/lib/src/event/hub.cpp` `isFrameworkEventName()` | `agentxx.agent.event.*` 与 `agentxx.agent.async.*` 都算框架事件段，`mayPublish()` 与 `verifyDefineRecord()` 用它给内置源放行 |
| `hub.cpp` `mayCreateByPublish()` | 模型只能用 `agentxx.agent.event.*` 且不能用保留子段；插件只能用 `plugin.*`；内置源用 `agentxx.agent.event.*` 或 `agentxx.agent.async.*` |
| `hub.cpp` `kTimerEventPrefix` / `timerEventName()` / `timerShortName()` / `armTimer()` | 定时源事件名 `agentxx.agent.event.timer.<名字>`，入参写 `<名字>` 时会补前缀；`armTimer()` 用 `validateAgentEventName()` |
| `agent/lib/src/agent/base_agent.cpp:1822`、`:2295` | 发布 `agentxx.agent.event.turn.start` / `turn.end`，owner `core:turn` |
| `agent/lib/src/nodes/toolcall.cpp:112` | 拼 `agentxx.agent.event.tool.end.<工具名>` |
| `agent/lib/src/agent/async_work_delivery.cpp` | 用 `naming::kAgentAsyncDoneEvent`（`agentxx.agent.async.done`），owner `async_work` |
| `kAgentAsyncPrefix` 的其他使用点 | `agent/lib/src/agent/session_event_target.cpp:32`（判断后台任务结果事件）、`agent/lib/src/event/hub_text.cpp:56`（取 `content` 文本字段）、`agent/lib/src/agent/base_agent.cpp:165`（卷动下一轮输入时的判断） |
| `hub.cpp` 的 `isAsyncResultEvent` 一类判断 | 都以前缀 `agentxx.agent.async.` 识别 |
| `agent/lib/src/agent/prompt.cpp:386` | 给模型的事件说明写死了保留子段：`the turn. / tool. / subagent. / timer. / host. segments belong to built-in sources` |
| `agent/schema/ids.def.json` | 广播 id `agentxx.agent.async.done` 与事件同名，由 `plugin_manager_domain_services.cpp:131-133` 声明 |
| `agent/lib/src/tools/async_emit.cpp:165-178` | 模型建事件走事件中心的 `mayCreateByPublish()`，出错文本写着可以用 `agentxx.agent.event.<name>` |

### 2.2 提示词附加段键

| 位置 | 现状 |
|---|---|
| `agentxx/agent/prompt.h:99-101` | 常量 `kSectionCoreRuntime "core-runtime"`、`kSectionCoreWorkDir "core-workdir"`、`kSectionCoreBehavior "core-behavior"`；`isBuiltinSectionKey()` 的说明是 `core-` 前缀；`:132` 注释写 `appendSystemPrompts["git-worktree"]` |
| `agent/lib/src/agent/prompt.cpp:165-171` | 默认表里有三个 `core-*` 段与一个 `skill` 段 |
| `prompt.cpp:544-546` `isBuiltinSectionKey()` | 实现就是 `key.starts_with("core-")` |
| `agent/lib/src/agent/code_agent.cpp:59` | `appendSystemPrompts["git-worktree"] = kGitWorktreePrompt` |
| `agent/lib/src/middlewares/summarization.cpp:533` | 用 `appendSystemPrompts["summarization"]` 作旧配置的回退 |
| `agent/plugins/agentxx_planning/planning_agent.cpp:187` | 注入 `appendSystemPrompts["planning"]` |
| `agent/plugins/agentxx_codegraph/agentxx_codegraph.cpp:172`、`:187`、`:190` | 注入 `appendSystemPrompts["codegraph"]` |
| `agent/plugins/agentxx_llm_uncensored/agentxx_llm_uncensored.cpp` | 键 `llm_uncensored`（`ctx.sectionKey`） |
| `agent/lib/src/plugin/plugin_mount_prompt.cpp` `readPromptKey()` / `writePromptKey()` | 键格式 `append:<名字>`，名字不做任何校验；同一个 `set_prompt` 还能写 `system` 与 `tool:<工具名>` |
| `agent/lib/src/plugin/plugin_manager_runtime_config.cpp` `applyPrompt()` | 配置 `prompt.append` 的键直接写进 `setAppendSection(key, ...)`，不校验 |
| `agent/lib/src/agent/training.cpp:236-257`、`:375`、`:895-902` | 补丁跳过内置段（按 `isBuiltinSectionKey`）；给模型的说明里列了 `planning` / `skill` / `codegraph` 三个键 |

### 2.3 运行时提示词来源与 `core:` 归属

| 位置 | 现状 |
|---|---|
| `agentxx/middlewares/memory_file.h:93-94` | `kSectionKey = "memory"`、`kSectionOwner = "core:memory"` |
| `agentxx/middlewares/skill.h:179-180` | `kSectionKey = "skills"`、`kSectionOwner = "core:skills"` |
| `agent/lib/src/agent/prompt_sources.cpp` | `PromptSourceRegistry::registerSource()`（同 key 覆盖，owner 相同则沿用文本）、`removeSource(key, owner)` |
| `agentxx/feature/points.h:66-67` | `kOwnerCountTokens = "core:context:tokenEstimate"`、`kOwnerSummarize = "core:context:summarize"` |
| `agent/lib/src/agent/base_agent.cpp:1823`、`:2296` | 事件中心记录 owner `core:turn` |
| `agent/lib/src/feature/feature.cpp:234` | 层为 Core 时的归属 `core:unknown` |
| `agentxx/agent/prompt_sources.h:84` | 注释示例 `core:memory` |
| 测试 | `test_feature_points.cpp`、`test_agent_host.cpp`、`test_event_hub_tools.cpp` 里用 `core:test:*` / `core:turn` 作 owner 串，属测试自己的数据 |

### 2.4 两段式：接口 / 广播 / 能力

| key | 类别 | 哪一侧 | 结论 |
|---|---|---|---|
| `agentxx.session.id` | 广播（client 发布会话 id） | client | 改 `agentxx.client.session.id` |
| `agentxx.model.name` | 广播（client 发布模型名） | client | 改 `agentxx.client.model.name` |
| `agentxx.ui.theme` | 广播（client 发布主题） | client | 改 `agentxx.client.ui.theme` |
| `agentxx.system_usage` | 应用能力（agent 与 client 都声明、都用） | 共享 | 不改，文档写明这是有意不区分侧的共享能力 |
| `agentxx.ui` | 接口名 + 表 IID（声明式界面表） | client | 要改到 `agentxx.client.*`；`agentxx.client.ui` 已被展示接口表占用，需定新名字 |
| `agentxx.default` | 执行图名 | agent | 不改（不是接口 / 广播 / 能力） |
| `agentxx.agent_task` | 内置 agent 类型 | agent | 不改 |
| `agentxx.core` | 界面渲染器 owner | client | 不改 |
| `agentxx.info` / `agentxx.logs` | TUI tab id | client | 不改 |
| `agentxx.Diff` / `agentxx.Diagram` | 界面块 kind | client | 不改（PascalCase 是组件 kind 的写法） |

三条广播的落点：

- `agent/schema/ids.def.json:93/101/109` → 重新生成 `agentxx_broadcast_ids.h`
- `agent/schema/wire-schema.json:150` 的 `topic: "agentxx.ui.theme"`
- 常量用点：`client_plugin_manager.cpp:521/529/1389`（`publishClientChannel(broadcasts::ModelName / UiTheme / SessionId, ...)`）
- 注释：`client_plugin_manager.h:711/716/1097`、`agent_tui.h:374`、`agent_tui_ui_actions.cpp:217`
- 测试：`test_wire_roundtrip.cpp:270/278/279`、`test_wire_schema.cpp:218`、`test_client_plugins.cpp:8559`
- 文档：`docs/zh-cn/design/plugins.md:1124`、`:1618`；`docs/en/design/plugins.md:496`

`agentxx.ui` 同时是接口名（`plugin_interfaces::ClientDeclarativeUi`，见 `plugin_interfaces.h:115`）和表 IID
（`PLUGINXX_INTERFACE_UI = PLUGINXX_APP_ID("ui")`，见 `agent/third_party/cxx_pluginxx/include/pluginxx/api/ui.h:30`）。
引用点：`client_plugin_api.h:217`（`AGENTXX_INTERFACE_UI`）、`client_plugin_kit.h:67`（`queryInterface`）、
`client_plugin_manager.cpp:1703`（按 IID 分派）、`plugin_interfaces.h:115`（`kClientUiFullInterfaces`）、
`docs/zh-cn/design/plugins.md` 多处（`agentxx.ui` 作接口名）。

### 2.5 内置 id 的段内写法

`agent/schema/ids.def.json` 里只有两条带大写字母的 id：

- `agentxx.agent.context.countTokens`：`feature/points.h:40`、`agentxx_point_ids.h:55`，另在
  `stream/event_bridge.*`、`points_context.cpp`、`summarization.*`、`example_feature`、`example_js/plugin.js` 里被引用
- `agentxx.agent.tool.summarizeOutput`：`feature/points.h:49`、`agentxx_point_ids.h:62`，另在
  `summarization.*`、`test_summarization.cpp` 里被引用

其他内置 id（广播、通知型埋点、事件主题、命令名）都已是 snake_case 或单个小写词。

### 2.6 插件 key 的归属检查

| 位置 | 现状 |
|---|---|
| `agent/third_party/cxx_pluginxx/include/pluginxx/host/host_core.h:352-359` `registerCapability()` | 全名写 `plugin.<别的插件>.` 时返回 `ERROR_PERMISSION`，文本 `not in plugin.<id>.` |
| `host_core.h:957-966` `declareBroadcastJson()` | 同样拒绝，文本 `declare_broadcast: ... is not in plugin.<id>.` |
| `cxx_pluginxx/include/pluginxx/host/id_rules.h` | `isPluginScopedId()` / `isIdOfPlugin()` / `qualifyOwnedId()` / `unqualifyOwnedId()` 及规则说明 |
| `agent/lib/src/plugin/client/client_plugin_ui_content.cpp:99-110` `fullUiIdOf()` | 插槽 / 内容 id：带别人的前缀就返回空串（拒绝）；没前缀补 `plugin.<插件 id>.` |
| `agent/lib/src/agent/agent_type.cpp:18-38` `validateAgentTypeName()`、`agent/lib/src/plugin/plugin_manager_adapters.cpp:698` `registerAgentType()` | 插件注册 agent 类型要求 `plugin.<插件名>.<名字>` |
| `agentxx/event/naming.h` | 事件、功能埋点只要求 `plugin.` 根，不限定插件名 |
| `agent/lib/src/plugin/plugin_manager_domain_services.cpp:183` | 插件声明广播走 `validatePluginWriteTopic()`，只查 `plugin.` |

### 2.7 MCP 命名空间

| 位置 | 现状 |
|---|---|
| `agentxx/agent/config_map.h` `kMcpNamespace` | 配置键 `mcp.list[].namespace`，必填 |
| `agent/lib/src/agent/resource_applier.cpp:283` `addMcpServer(owner, nameSpace, ...)` | 用原串做冲突与归属判断；`:346` 赋给 `McpClientOptions.toolNamespace` |
| `agentxx/protocol/mcp_client.h:64` `toolNamespace` | 注释写「namespace 非空时为 namespace_toolName」 |
| `agent/lib/src/protocol/mcp_client.cpp:52` `makeNamespacedName()` | `fmt::format("{}_{}", toolNamespace, name)` |
| `mcp_client.cpp:2536` `McpClientTool::namespacedName()` | 返回 `makeNamespacedName(toolNamespace_, def_.name)` |
| 插件 `register_mcp_server` | 走 `AgentResourceApplier::addMcpServer()` 同一入口 |
| 文档 | `docs/zh-cn/design/index.md:1242` 示例 `namespace: "my_mcp"`；`config-keys.md` 的 `mcp.list[].namespace` 行 |

### 2.8 工具名（mediaxx）

`agent/plugins/agentxx_mediaxx/agentxx_mediaxx.cpp:46-51` 定义 6 个工具名常量：
`mediaxx_execute_ffmpeg`、`mediaxx_execute_ffprobe`、`mediaxx_cancel_ffmpeg`、
`mediaxx_audio_visualization`、`mediaxx_analyse_audio_chorus`、`mediaxx_analyse_picture_color`。
同名字符串还出现在 `mediaxx_library.cpp:175-181`、`mediaxx_library.h`、`mediaxx_ops.h`、
`mediaxx_worker.h`，以及 `docs/zh-cn/design/plugins.md`（11 处）和 `docs/en/design/plugins.md`（6 处）。
libmediaxx 自己的 C 函数也叫 `mediaxx_*`，改的只是工具名常量与文档。

### 2.9 文档与示例漂移

| 位置 | 现在 | 应该是 |
|---|---|---|
| `agent/plugins/example_js/plugin.js:567` | `agentxx.agent.point.context.countTokens`（不是任何已声明的 id，还是驼峰） | `agentxx.agent.context.count_tokens` |
| `agentxx/plugin/api/client_plugin_kit.h:673` 注释示例 | `agentxx_fs_read` | `agentxx_filesystem_read` |
| `agent/plugins/example_js_execute_command/plugin.js:281`、`:290` | `agentxx_execute_javascript` 与 `agentxx_execute_js` 并存 | 统一成一个 |

## 3. 方案

按顺序实施，每步能单独编译。

### 3.1 保留段 `agentxx.protect.*`

1. `agent/lib/include/agentxx/event/naming.h`
   - 新增 `kProtectRoot = "agentxx.protect."`、`kProtectEventPrefix = "agentxx.protect.event."`、
     `isProtectedName(name)`（前缀匹配，长度要大于前缀）
   - 删掉 `kReservedEventSegments` 与 `isReservedEventSegment()`
   - `isEventName()`：允许 `agentxx.agent.event.*`、`agentxx.protect.event.*`、`plugin.*`；去掉 `agentxx.agent.async.*`
   - `validateEventName()`、`validateAgentEventName()` 同步；`kAgentAsyncPrefix` 改成
     `kProtectAsyncPrefix = "agentxx.protect.event.async."`，`kAgentAsyncDoneEvent` 的值改成
     `agentxx.protect.event.async.done`（常量名一起改，读起来更清楚）
   - 注释里写清一条规则：`agentxx.protect.*` 是框架保留段，模型、插件、配置都不能用
2. 内建名字搬家
   - `base_agent.cpp:1822`、`:2295` → `agentxx.protect.event.turn.start` / `turn.end`
   - `nodes/toolcall.cpp:112` → `agentxx.protect.event.tool.end.<工具名>`
   - `hub.cpp:127` `kTimerEventPrefix` → `agentxx.protect.event.timer.`
   - `kAgentAsyncDoneEvent` → `agentxx.protect.event.async.done`
3. 判定跟着改
   - `hub.cpp` `isFrameworkEventName()` → `name.starts_with(naming::kProtectEventPrefix)`
   - `hub.cpp` `mayCreateByPublish()`：模型 → `starts_with(kAgentEventPrefix) && !isProtectedName(name)`；
     内置源 → `starts_with(kAgentEventPrefix) || isProtectedName(name)`；插件分支不变
   - `session_event_target.cpp:32`、`hub_text.cpp:56`、`base_agent.cpp:165` 改用 `kProtectAsyncPrefix`
   - `prompt.cpp:386` 给模型的说明改成「只能建 `agentxx.agent.event.<name>`；`agentxx.protect.*` 归框架」
4. `agent/schema/ids.def.json`：广播 id `agentxx.agent.async.done` 改成 `agentxx.protect.event.async.done`
5. 防误用检查（对"外部写进来的名字"，统一用 `isProtectedName()`）
   - 事件：模型侧在 `mayCreateByPublish()` 的模型分支拒绝 `isProtectedName(name)`；插件侧只收 `plugin.*`，本来就写不进去
   - 功能埋点：`validateFeaturePointId()` 的内置分支只收 `agentxx.agent.` 前缀，protect 不被接受
   - 广播 / 能力：pluginxx `isOfficialId()` 把它当官方 id，应用没声明就拒绝
   - MCP 命名空间（3.5）与提示词附加段键（3.2）里各加一条 `isProtectedName()` 拒绝
6. 文档：`docs/zh-cn/design/events.md`（命名规则一节、内建事件表）、`docs/en/design/events.md`
7. 测试：`test_event_hub.cpp`（918 行、1039-1070 行的断言）、`test_event_hub_tools.cpp`、`test_async_tools.cpp`、
   `test_event_delivery.cpp`、`test_event_subagent.cpp`、`test_agent_host.cpp`

### 3.2 提示词附加段键

1. `agentxx/agent/prompt.h`：常量改成 `kSectionRuntime = "agentxx.runtime"`、
   `kSectionWorkDir = "agentxx.workdir"`、`kSectionBehavior = "agentxx.behavior"`；
   `isBuiltinSectionKey()` 改成判 `agentxx.` 前缀；注释同步
2. `prompt.cpp`：默认表的键改成 `agentxx.runtime` / `agentxx.workdir` / `agentxx.behavior` /
   `agentxx.skill`（原 `skill`）
3. `code_agent.cpp:59`：`agentxx.git_worktree`；`summarization.cpp:533`：`agentxx.summarization`
4. 插件注入的键：`planning` → `plugin.planning`、`codegraph` → `plugin.codegraph`、
   `llm_uncensored` → `plugin.llm_uncensored`（`args.key` 只写前缀后面的名字）、
   chatbot 的 `chatbot-input-guide` / `chatbot-silence` → `plugin.chatbot_input_guide` /
   `plugin.chatbot_silence`
5. 写入入口加前缀检查（防写错）：`prompt.h` 新增 `kBuiltinSectionPrefix` / `kPluginSectionPrefix`
   与 `isPluginSectionKey()`；`plugin_mount_prompt.cpp` 的 `setPromptJson()` 在登记贡献前检查
   `appendSystemPrompts` 的键，不是 `plugin.` 开头返回 `AGENTXX_RESULT_ERROR_ARG` 并记日志；
   `plugin_manager_runtime_config.cpp` 的 `applyPrompt()` 检查 `prompt.append` 的键，不是
   `plugin.` 开头写 `err` 让根创建失败；`agentxx.` 的内置段不允许插件改
   （已确认按拒绝处理：检查不过就拒绝，不跳过）
6. 测试：`test_agent.cpp:1754`、`:1906-1966`（顺序断言 `core-behavior,core-runtime,core-workdir` 要改）、
   `test_summarization.cpp:151`、`test_training.cpp:144-178`、`test_plugins.cpp:4495-4550`、
   `test_llm_uncensored.cpp`、`test_plugin_cleanup.cpp`、`test_plugin_runtime.cpp:1896-1924`、
   `test_prompt_stability.cpp:240-290`、`dso_plugins/test_start_fail/test_start_fail.cpp:302`
7. 文档：搜 `core-runtime` / `core-workdir` / `core-behavior` / `git-worktree` / `appendSystemPrompts` 改说法

### 3.3 `core:` 归属改成 `agentxx.*`

| 位置 | 改成 |
|---|---|
| `memory_file.h:93-94` | 键 `agentxx.memory`，归属 `agentxx.memory` |
| `skill.h:179-180` | 键 `agentxx.skills`，归属 `agentxx.skills` |
| `feature/points.h:66-67` | `agentxx.context.token_estimate`、`agentxx.context.summarize` |
| `base_agent.cpp:1823`、`:2296` | `agentxx.turn` |
| `feature.cpp:234` | `agentxx.unknown` |
| `prompt_sources.h:84` 注释 | `core:memory` 改示例 |

测试里的 `core:test:*` 是测试自己写的 owner 串，不改。

### 3.4 两段式：广播与接口

1. 三条广播改成 `agentxx.client.session.id` / `agentxx.client.model.name` / `agentxx.client.ui.theme`
   - `ids.def.json` 三条记录（注释里提到的界面绑定短名不受影响，短名来自文档自己的 `broadcasts` 表）
   - `wire-schema.json:150` 的 `topic`
   - 注释与测试点见 2.4
2. `agentxx.ui` 改名为 `agentxx.client.ui_content`：与 `agentxx.client.ui` 冲突已确认用这个名字。
   要一起改：`cxx_pluginxx/include/pluginxx/api/ui.h:30` 的 `PLUGINXX_INTERFACE_UI`（目前用
   `PLUGINXX_APP_ID("ui")` 拼出来）、`client_plugin_api.h:217`、`client_plugin_kit.h:67`、
   `client_plugin_manager.cpp:1703`、`plugin_interfaces.h:115`，以及文档
3. 不改的写进文档：`agentxx.system_usage` 是两端共用的应用能力，不按侧区分

### 3.5 MCP 命名空间加前缀

1. 在 `AgentResourceApplier::addMcpServer()` 入口把命名空间规范化成 `agentxx.<名字>`：
   已带 `agentxx.` 不重复加；`agentxx.protect.` 开头的拒绝并写原因
2. `McpClientOptions.toolNamespace` 存全名；工具名仍是 `<namespace>_<tool>`
3. 冲突提示、`appendComponentInfo` 里的命名空间用全名
4. 文档：`index.md` 配置示例改 `namespace: "agentxx.my_mcp"`；`config-keys.md` 是生成物，看生成脚本是否需要补说明
5. 测试：搜 `toolNamespace` / `namespace_` 断言的地方

### 3.6 内置 id 改 snake_case

- `ids.def.json`：`agentxx.agent.context.countTokens` → `agentxx.agent.context.count_tokens`；
  `agentxx.agent.tool.summarizeOutput` → `agentxx.agent.tool.summarize_output`
- 代码常量：`feature/points.h:40`、`:49`
- 生成物：跑 `pwsh -NoProfile -File agent/script/gen_ids.ps1`
- 其他引用：`stream/event_bridge.*`、`points_context.cpp`、`summarization.*`、`example_feature`、
  `example_js/plugin.js`
- 测试：`test_feature_points.cpp`（16 处）、`test_summarization.cpp`、`test_event_bridge.cpp`、
  `test_agent_host.cpp`、`test_observability.cpp`、`test_plugin_feature.cpp`
- 文档：`docs/zh-cn/design/index.md`、`plugins.md`、`benchmark/2026-10-17_prefix-cache.md`、
  `docs/en/design/index.md`

### 3.7 mediaxx 工具名

- `agentxx_mediaxx.cpp:46-51` 6 个常量加 `agentxx_` 前缀
- `mediaxx_library.cpp:175-181`、`mediaxx_library.h`、`mediaxx_ops.h`、`mediaxx_worker.h` 里的同名字符串
- `plugin.yaml` 的 description（如果写了工具名）
- 文档 `docs/zh-cn/design/plugins.md`、`docs/en/design/plugins.md`
- 构建插件（`build_plugins.ps1 agentxx_mediaxx`）并跑相关测试

### 3.8 放松插件 id 归属检查

1. `cxx_pluginxx/include/pluginxx/host/host_core.h`
   - `registerCapability()`：删掉 `isPluginScopedId(rawId) && !isIdOfPlugin(rawId, pluginId)` 的拒绝分支
   - `declareBroadcastJson()`：删掉 `isPluginScopedId(decl.id) && !isIdOfPlugin(decl.id, pluginId)` 的拒绝分支
2. `id_rules.h` 的注释改成「`plugin.` 开头就是插件命名空间，不要求第二段是本插件 id」
3. `client_plugin_ui_content.cpp:104` `fullUiIdOf()`：`plugin.` 开头就原样返回
4. `agent_type.cpp:18-38` `validateAgentTypeName()`：插件分支只要求 `plugin.` 根，不再要求 `plugin.<插件名>.`；
   同步 `plugin_manager_adapters.cpp:698` 的日志文本、`agent_type.h:16/27` 与 `context.h:986` 的注释
5. 文档：`plugins.md` 关于插件 key 归属的说明
6. 改的是 `agent/third_party/` 里的头文件：改完要删掉 build 里对应目录，让 CMake 重新编译
7. 测试：搜断言 `not in plugin.` / `ERROR_PERMISSION` 的用例并调整

### 3.9 文档、注释、示例

- 2.9 的三处例子
- `docs/zh-cn/design/events.md`、`plugins.md`、`index.md`、`ui-layer.md`、`docs/en` 对应章节
- 注释：`naming.h`、`hub.h`、`prompt.h`、`prompt_sources.h`、`client_plugin_manager.h` 等

### 3.10 生成物与验证

- `pwsh -NoProfile -File agent/script/gen_ids.ps1`（改 `ids.def.json` 后必须跑）
- 改了 `wire-schema.json` 时按 `AGENTXX_UPDATE_WIRE_SCHEMA=1` 重新生成 `wire-protocol-fields.md`
- 构建：`agent/script/windows_debug_build.bat --quick`，提交前跑完整构建
- 测试：`agentxx_test`（全量），重点 `event_hub`、`feature_points`、`plugin_sdk`、`plugins`、
  `client_plugins`、`prompt_stability`、`summarization`、`training`、`boundaries`、`config_keys`

## 4. 边界与兼容

- 破坏性重构尚未发布：旧名字不做兼容映射，不保留两套
- 框架对插件是信任态度：这里的检查只挡误用（把内部名字写进插件、写错命名空间一类）
- `plugin.*` 段内不限制第二段；命令短名不做隔离；跨插件工具注册不改
- 两段式的 `agentxx.default`、`agentxx.agent_task`、`agentxx.core`、`agentxx.info`、`agentxx.logs`、
  `agentxx.Diff`、`agentxx.Diagram` 保持原样

## 5. 验证

- 构建通过（windows-debug）
- `agentxx_test` 全量通过
- 手工 grep 旧名字应无残留：`kReservedEventSegments`、`agentxx.agent.event.turn`、
  `agentxx.agent.event.tool.end`、`agentxx.agent.event.timer`、`agentxx.agent.async.`、
  `core-runtime`、`core-workdir`、`core-behavior`、`core:memory`、`core:skills`、`core:turn`、
  `countTokens`、`summarizeOutput`、`mediaxx_execute_ffmpeg`、`agentxx.session.id`、
  `agentxx.model.name`、`agentxx.ui.theme`、`agentxx.agent.point.`
- `agentxx_test boundaries` 与 `config_keys` 通过
- 插件单独编译（`build_plugins.ps1 agentxx_mediaxx` 等改到的）

## 6. 风险

- 名字是字符串：漏改一处就会在运行时找不到事件 / 广播。每类名字都给出改名表，并列出全仓库的引用点
- 测试里断言旧名字的地方多，需要一次改完
- 改 `agent/third_party/cxx_pluginxx` 要清 build 里对应目录，否则编译用旧头
- `agentxx.ui` 改名牵涉 pluginxx 的宏、主程序表分派与文档，改动面最大
- 英文文档要跟着中文改，遗漏会在链接与措辞检查里暴露
