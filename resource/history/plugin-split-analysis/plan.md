# 计划：把可选模块拆成插件（插件拆分分析的实施计划）

> 依据：同目录 [report.md](report.md) 的 S1 ~ S16（候选）与 I1 ~ I16、C1 ~ C4（本体要补的能力）。
> 状态：本轮只做分析与规划，下面的步骤都没有动手。

## 1. 背景

### 1.1 为什么要做

项目已经把文件系统、命令执行、数学、网络搜索、RAG、字符串、系统时间、规划、系统监控、CodeGraph、媒体、屏幕捕获、聊天机器人、JS 引擎、本地推理这些功能拆成了插件（`agent/plugins/`）。剩下的可选功能仍在 `libagentxx` 里，带来三个看得见的代价：

1. **依赖跟着核心走**：`agent/lib` 只为 worktree 与 MCP 客户端（stdio）两处使用 `Boost::process`，并靠 `AGENTXX_ENABLE_BOOST_PROCESS` 开关把它带进 lib 的导出依赖（`agent/lib/CMakeLists.txt`）；lib 链接列表里还留着拆分后没人用的 `html2md` 与 `Glob`。
2. **插件替不了的能力**：提示词段落来源（技能 / 记忆）只有 C++ 入口；工具的输出摘要句柄只有内置工具能用；插件不能调用内置工具；没有流式 HTTP。第三方想改这些只能改核心。
3. **演进耦合**：技能目录格式、MCP 协议版本、worktree 的命名与清理策略，变更都要改核心并跟着 lib 发版。

### 1.2 怎么读这份计划

报告第 4 节逐项给了结论，报告第 5 节列了需要补的接口。本计划先做 0.0 的跨边界载荷结构体替换与 0.1 的接口表重置 / 配置键清理，再排五步：接口地基 → worktree 与上下文文档 → 网络与工具扩展 → MCP / A2A → 会话三工具。每一步都把"改哪些文件、怎么验证"写出来；可选项放在最后。

### 1.3 本轮已定的前提

用户已经确认下面五条，计划按它们写，不需要再确认：

1. **不保留旧版本、旧插件的兼容**：agentxx 此前已有破坏性重构未发布，接口表可以按需要改布局并重置四件套（`VERSION` / `MIN_VERSION` 写 1，`BASELINE_SIZE` 写 `sizeof`），读取方不用 `interfaceHas`；两张带数字后缀的 IID 改回不带后缀：`agentxx_agent_session3` → `agentxx_agent_session`、`agentxx_agent_runtime2` → `agentxx_agent_runtime`（见 0.1）。
2. **丢弃两个配置键**：`worktree.enable` 与 `subagent.enable` 删除，是否启用 / 注入改由 `plugin.list` 里是否挂插件决定；旧 yaml 残留键走现有的"未知顶层键，忽略并警告"，不写迁移提示。
3. **默认配置样例直接写插件条目**：`resource/release-src/agentxx-config.yaml` 与开发用 `agentxx-config.yaml` 的 `plugins.list` 可以加上拆出去的插件。
4. **I3 用表回调（方案 A）**：`agentxx_agent_prompt` 追加 `register_prompt_source` / `unregister_prompt_source` / `request_prompt_refresh` 与文本生成回调；取值点方案 B 不做。
5. **跨边界载荷统一成 `PluginxxPayloadView`（集中一次改完，工具结果一起并进来）**：原来那一段字符串（约定 JSON）换成载荷结构体——`meta` 一段 + `data[]` 多段原始字节；`meta` 不限定格式、不限大小（"简短信息放 `meta`"只是写接口时的建议）；`data` 每项带 `name`，不加 media type 字段；全是借用视图；错误文本（`error_out`、`FAILED`）仍是单段文本；能力链只合并 `meta`，`data` 默认由 impl 行给出（after 行只能整段替换）；广播不按 `cache` 限制 `data`；不设框架级大小限制；`decl_json` / `spec_json` 一类声明参数保持原样。详见报告 5.9 与 2.5。

另有几条读值型需求改为广播（报告 5.7 的取舍）：

- `agentxx_agent_resources.list_resources`（原 I16）→ 广播 `agentxx.agent.resources`（B11）
- `agentxx_agent_type.list`（原 I10）→ 广播 `agentxx.agent.types`（B10）
- 待处理中断（I6 的一半）→ 广播 `agentxx.agent.interrupt.pending`（B8）；I6 只留 `last_turn_result`
- `agentxx.agent.host.info`（原 5.2 的能力）→ 广播 `agentxx.agent.host.info`（B12）

## 2. 现状调查（文件与函数）

### 2.1 接口表的声明与检查

- 表定义与成员在 `agent/lib/include/agentxx/plugin/api/plugin_api.h`（agent 侧）、`client_plugin_api.h`（client 侧）、`plugin_spec.h`（spec 结构）；主程序实现按表拆在 `agent/lib/src/plugin/plugin_vtable_<表名>.cpp`，分发表在 `plugin_manager_vtable.cpp`。
- 数量与四件套由 `agent/test/core/test_boundaries.cpp` 校验：`PluginManager::kInterfaceTableCount` = 20（9 通用 + 11 业务），`ClientPluginManager::kInterfaceTableCount` = 17（10 通用 + 7 业务）；规则检查每张表的 IID / `struct_size` / `VERSION` + `MIN_VERSION` / `BASELINE_SIZE` 与成员顺序。**新增接口表**要同时改 `kInterfaceTableCount`、`docs/zh-cn/design/plugins.md`（§8 / §9 的表格与数字）与 `AGENTS.md` 的接口表数字，`boundaries` 会校验。
- **本轮按重置处理**：`plugins.md` §17 的"只追加成员、版本加一、读取方用 `interfaceHas`"这一轮不用（未发布版本内允许重置）：新成员按需要放，`VERSION` 与 `MIN_VERSION` 写 1，`BASELINE_SIZE` 写 `sizeof(表)`；两张带数字后缀的 IID（`agentxx_agent_session3`、`agentxx_agent_runtime2`）改回不带后缀。同时要在 `plugins.md` §17 补一句"未发布版本内允许重置 IID 与四件套"，并改 `plugins.md` §8 / §9 的版本列与 `events.md` 里的 `runtime2` 字样。正式发布后恢复 §17 的只追加规则。
- 跨边界 spec 结构（如 `AgentxxPluginToolSpec`）直接改，`*_SPEC_BASELINE_SIZE` 跟着写 `sizeof`，不需要为旧插件保留短结构体。
- SDK 侧在 `agent_plugin_kit.h` / `client_plugin_kit.h` 提供成员函数的便捷层（`PluginBase::xxx` 与 `*Async` 参数），新成员要同步加一份；不需要"老主程序上没有这个成员"的降级判断（同一个版本配对）。
- 应用声明的 id（能力 / 功能埋点 / 广播）源文件是 `agent/schema/ids.def.json`，生成物是 `agentxx_{capability,point,broadcast}_ids.h`，脚本 `agent/script/gen_ids.ps1`（`-Check` 只校验）；`PluginManager` 的声明表与头文件一致性由 `boundaries` 校验。

### 2.2 涉及现有改动的关键函数

| 位置 | 函数 / 字段 | 现状 |
|---|---|---|
| `agent/lib/src/agent/context.cpp` | `AgentContext::setSessionWorkDir` / `clearSessionWorkDir` / `getSessionBaseWorkDir` / `getSessionWorkDir` | 会话级覆写只在内存（`sessionWorkDirs_`），只有 ACP 服务端调用；`getSessionWorkDir` 先看 `Session::getWorktreeBinding().path` |
| `agent/lib/include/agentxx/agent/session_meta.h` | `WorktreeBinding` / `setWorktreeBinding` / `clearWorktreeBinding` | 绑定只在内存，重启后丢失 |
| `agent/lib/src/middlewares/permission.cpp`、`permission_group.cpp` | `PermissionMiddlewareHandle::setSessionIsolation`、`PermissionGroupState::setSessionIsolation` / `sessionIsolation`、路径判定里的 `insideWorktree` 分支 | 隔离边界由核心经会话总线事件 `EventSetSessionIsolation` 写（`git_worktree.cpp` 的 `bindSession`） |
| `agent/lib/src/agent/prompt_sources.cpp` | `PromptSourceRegistry::registerSource` / `removeSource` / `markDirty` / `ensureFresh` / `stableSections` / `dynamicSections` | 只有 C++ 入口；`memory_file.cpp`（键 `memory`，order 100）与 `skill.cpp`（键 `skills`，order 200）注册来源 |
| `agent/lib/src/middlewares/prompt_source_refresh.cpp` | `PromptSourceRefreshHandle::onModelcallStartFunc` | 唯一刷新入口 |
| `agent/lib/src/agent/base_agent.cpp:1569` 附近 | `tool->createSummarizationToolHandle()` 收集进 `summarization->summarizationToolHandles` | 只遍历 `XXToolBase` 工具，插件工具没有句柄 |
| `agent/lib/src/plugin/plugin_manager_capability.cpp` | `PluginMount::callToolAsync` | `dynamic_pointer_cast<PluginTool>(toolRegistry()->find(name))`，只查插件工具 |
| `agent/lib/src/control/builtin_commands.cpp` | `reg.add(name, summary, safety, params, handler, faces)` | 45 条内置命令；`faces` 含 `CommandFace::Plugin`，`Local` 命令拒绝插件来源（`command_router.cpp`） |
| `agent/lib/src/plugin/plugin_manager_domain_services.cpp` | `PluginManager::configJson` | 只给 `dataDir` / `projectRoot` / `language` / 插件目录 / 平台，不含技能目录与记忆文件 |
| `agent/lib/src/agent/agent_host.cpp:929` 附近 | 子代理工作目录继承（`getSessionWorkDir` 写进子配置）与 `overrides.inheritedWorktreePath` | 拆分后继承仍靠 `getSessionWorkDir`；`inheritedWorktreePath` 只有 `git_worktree.cpp` 读 |
| `agent/lib/src/agent/code_agent.cpp` | 按 `config->enableWorktree` 注册 `GitWorktreeTool` 并注入提示词；按 `mcpServerUrls` 建 MCP 工具 | 拆分点：worktree 与 MCP 两段 |
| `agent/lib/src/agent/attachment_prepare.cpp` | 调用功能埋点 `media.prepare` / `media.detect` | "核心流程 + 插件给值"的样板 |

### 2.3 现有测试与检查

- `boundaries`：接口表数量 / 名称集合 / 四件套 / 成员顺序、文档路径与数字、用词规则。
- `config_keys`：`config-keys.md` 与源码配置键一致，新增 / 删除配置键要更新归属列。
- `gen_ids.ps1 -Check`：能力 / 功能埋点 / 广播 id 头与 `ids.def.json` 一致。
- `agentxx_test` 模块（`agent/test/include/agentxx-test/test_module_list.h`）：`plugin_runtime`、`plugin_cleanup`、`plugin_resources`、`plugin_sdk`、`plugin_broadcast`、`plugin_agent_runtime`、`prompt_stability`、`prompt_stability_io`、`worktree`、`filesystem`、`command` 等。
- 插件实现的可测试写法：把逻辑放在插件的 `*_impl.h`，导出静态库 `agentxx_<插件名>_logic`（`agent/plugins/CMakeLists.txt` 与安装包 `agentxx_plugin_logic`），测试链接逻辑库（`agent/test/core/test_filesystem_tools.cpp` 即此写法）。`worktree` 现在的测试直接 `#include "agentxx/tools/worktree.h"`，拆分后要改成这一套。

### 2.4 不能破的约束（改动时要逐条对照）

1. 会话是 LLM 上下文的唯一权威；写入只经 `Session::appendMessages` / `replaceMessages` / `truncateMessages`。
2. `PromptSourceRegistry` 三条：不监听文件、不轮询、唯一刷新入口在 model call 开始；文本变了会让上游前缀缓存失效。
3. `getSessionWorkDir` 的优先级：worktree 绑定 > 会话工作目录覆写 > agent 级 `work_dir`。
4. 权限判定顺序：工作区隔离写拒绝（`allowPath` 子树例外）→ 配置拒绝 → 会话有效策略 `allow` → 规则表 → `noRuleOperator`。
5. 插件三条多实例规则（无全局 static、状态在实例堆块、回调经 user_data 恢复）与"插件不在 io 线程跑"的线程模型。
6. 接口表按 0.1 重置（IID 不带数字后缀、版本 1、基线 `sizeof`）；每张表的四件套与数量常量仍由 `boundaries` 校验。
7. 内置工具名与提示词文案在拆分前后保持一致（`agentxx_git_worktree`、`agentxx_share_store` 等），避免模型行为变化。
8. 两个配置键（`worktree.enable`、`subagent.enable`）删除后，`config-keys.md` 的归属列与 `config_keys` 模块同步；残留键只出未知顶层键警告。

### 2.5 跨边界载荷现状（本轮改造点）

| 位置 | 现状 |
|---|---|
| `pluginxx/api/abi.h` | `PluginxxOperatorNotify.done(host_ud, status, payload)` 与 `PluginxxOperatorCallback(ud, status, payload)` 的载荷是一段 `PluginxxStringView`；`PluginxxCapabilityStartFunction(ctx, caller_host, method, args_json, notify, error_out)` 的入参也是一段；`PLUGINXX_OPERATOR_OK` / `CANCELED` / `FAILED` 决定这一段是结果数据、空、还是错误文本 |
| `pluginxx/api/tables.h` | 通用表：`capabilities`（`invoke_capability` 的 `args_json`、`capability_info` / `list_capabilities` 的结果）、`broadcasts`（`publish_broadcast` / `subscribe_broadcast(_ex)` / `read_broadcast` 的 `payload_json`、`end_broadcast` 的 `reason_json`）；74 个头文件里 `PluginxxOperatorCallback` 260 处、`PluginxxOperatorNotify` 101 处 |
| `pluginxx/api/net.h` | `call` 的 `args_json` 与结果 JSON；二进制用 `bodyBase64` / `dataBase64`，大文件用 `http.download` 写文件 |
| `pluginxx/host/host_core.h` | 能力链按 JSON 合并：`onRowDone` 解析 payload、`mergeJsonPatch`、after 行的 `{args,result}` 包装、`patch` / `disable` / `cancel` / `stop` / `drop` 控制字段 |
| `pluginxx/host/broadcast_registry.h` | 频道当前值、发布与投递各存一份载荷字符串 |
| `agentxx/plugin/api/plugin_api.h` | 工具结果两段：`AgentxxPluginToolNotify.done(status, result, payload)`（正文原文 + 元数据 JSON）、`done_text` / `done_frame`、`AgentxxPluginToolCallback`；`call_tool` 与各业务表的 `args_json` / `payload_json` |
| `agentxx/plugin/tool_result_frame.h` | 只有一段可用处把两段拼成帧 |
| `agentxx/plugin/api/agent_plugin_kit.h`、`pluginxx/kit/kit.h` | `capabilityAsync`、`providePointAsync`、`pointAnswer`、`toolBodyResultTo`、`NetRequest.bodyBase64` 等适配层 |

改造后的结构与规则见报告 5.9，计划步骤是 0.0。

## 3. 方案（分步实施）

### 第 0 步：接口地基（只加接口与测试，不改现有行为）

**0.0 跨边界载荷结构体替换**（报告 5.9）

- `abi.h`：加 `PluginxxDataView`（`name` + `bytes`）与 `PluginxxPayloadView`（`struct_size` / `meta` / `data` / `data_count`）；`PluginxxOperatorNotify.done` 与 `PluginxxOperatorCallback` 的 `payload` 改成 `const PluginxxPayloadView*`；`PluginxxCapabilityStartFunction` 的 `args_json` 改成 `const PluginxxPayloadView* args`。
- 通用表逐表改：`capabilities`（`invoke_capability` 的入参与完成回调、`capability_info` / `list_capabilities` 的结果）、`broadcasts`（`publish_broadcast`、`subscribe_broadcast(_ex)` 的 handler、`read_broadcast`、`end_broadcast` 的 reason）、`scheduler` / `tasks` / `config` / `log` 等带完成回调的成员；`net.h` 的 `call` 入参与结果、去掉 `bodyBase64` / `dataBase64`；`error_out` 不动。
- `host_core.h` 的能力链只解析与合并 `meta`（仍按 JSON），`data` 默认由 impl 行给出、原样传给调用方；after 行不能按 `name` 合并 `data`（要么不给、要么整段替换）；`broadcast_registry.h` 的当前值缓存与投递改成载荷结构体的一份拷贝（含 `data`）。
- `plugin_api.h`：`AgentxxPluginToolNotify` / `AgentxxPluginToolCallback` 并进载荷结构体（`meta` = 元数据 JSON，`data[0]` = 正文原文），删 `done_text` / `done_frame` 与 `tool_result_frame.h`；20 张 agent 表与 17 张 client 表的调用载荷逐表改；声明类参数（`decl_json`、`spec_json`、`config_json`）保持原样。
- SDK：`pluginxx/kit/kit.h`（`capabilityAsync` 等）、`agent_plugin_kit.h`（`providePointAsync`、`pointAnswer`、`toolBodyResultTo`、`NetRequest`）、`client_plugin_kit.h` 给出载荷结构体的 C++ 封装（`meta` 串 + data 视图数组）。
- 文档：`docs/zh-cn/design/plugins.md` §8.0 操作约定、§8 各表说明、§22 网络表与 `docs/en` 对应章节；`plugins.md` 里"两段上报"的段落改成载荷结构体。
- 验证：`agentxx_test plugin_sdk plugin_broadcast plugin_net plugin_agent_runtime plugin_example_runtime plugin_example_chatbot boundaries`；补两条用例——能力实现返回 `meta` + 两段 `data`，调用方拿到的 `name`、顺序与字节一致；工具正文含非法 UTF-8 字节时不经过 JSON 序列化（原样到达模型侧）。

**0.1 接口表重置与配置键清理**

- IID 改回：`plugin_api.h` 的 `AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION` 从 `AGENTXX_TABLE_ID("agent_session3")` 改为 `AGENTXX_TABLE_ID("agent_session")`，`AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME` 从 `agent_runtime2` 改为 `agent_runtime`；同步 `plugin_interface_meta.h`、`plugin_manager_vtable.cpp`、`plugin_vtable_runtime.cpp`、`agent_plugin_kit.h`、测试（`test_plugin_agent_runtime.cpp`、`test_plugin_host_mount.cpp`、`test_plugin_sdk.cpp`、`test_boundaries.cpp`）与文档（`docs/zh-cn/design/plugins.md` §8 表格与 §8.1.3 的 IID 说明、`events.md`、`docs/en` 对应章节）。
- 四件套重置：本轮改动的表（session、permission、prompt、tools、resources、type 等）`VERSION` / `MIN_VERSION` 写 1，`BASELINE_SIZE` 写 `sizeof(表)`；`boundaries` 仍校验四件套齐全、`MIN_VERSION <= VERSION`、特化数 = 表数。
- 规则文档：`plugins.md` §17 补"未发布版本内允许重置 IID 与四件套"；§17.4 的追加策略保留（正式发布后用）。
- 配置键删除：去掉 `worktree.enable` 与 `subagent.enable` 的读取与登记——`agent/lib/src/agent/config_loader.cpp` 的 `isKnownTopLevelKey`、`config_loader_sections.cpp`、`agent/lib/include/agentxx/agent/config.h` 的 `enableWorktree` / `enableSubagent`、`config_map.h` 的 `kWorktreeEnable` / `kSubagentEnable`、`assembly_snapshot.cpp` 的 `features[...]`、`plugin_manager_runtime_config.cpp` 里 `mount_root` 配置的 `enableSubagent` 字段、`middlewares/subagent_manager.cpp`、客户端 `config_loader.h` / `config_loader_sections.cpp` / `main.cpp`；同步 `config-keys.md`（`AGENTXX_UPDATE_CONFIG_KEYS=1`）、`configuration.md` 与测试（`test_config_keys.cpp`、`test_config_loader.cpp`、`test_assembly_snapshot.cpp`、`test_plugin_agent_runtime.cpp`、`test_plugin_example_*`）。
- 验证：`agentxx_test boundaries plugin_sdk config_keys plugin_agent_runtime config_loader` 与 `assembly_snapshot` 模块通过；用一个带 `worktree.enable: true` 与 `subagent.enable: true` 的旧 yaml 启动，日志只有未知顶层键警告、程序正常启动。

**0.2 I1 + I9 会话表追加**（`agentxx_agent_session`）

- `set_session_work_dir(agent, session_id, work_dir)`：写 `AgentContext::setSessionWorkDir`，同时把 `work_dir` 写进会话库 `meta` 表；会话加载时恢复；会话删除 / 回收时清掉。
- `get_session_meta(session_id, key)` / `set_session_meta(session_id, key, value)`：键必须带 `plugin.<插件名>.` 前缀，写进 `meta` 表。
- 改：`plugin_api.h`（成员与版本注释）、`plugin_vtable_session.cpp`、`plugin_manager_domain_services.cpp` / `plugin_mount_session.cpp`、`agent_plugin_kit.h`、`session_tables.cpp` / `session_store.cpp`（meta 读写入口）。
- 验证：新增用例（沿用现有会话表测试模块）——写入后 `get_session_work_dir` 返回新值；重开会话（重新加载）仍是新值；清除后回退到 agent 级 `work_dir`；删除会话后 meta 清掉。

**0.3 I2 权限表追加**（`agentxx_agent_permission`）

- `set_session_isolation(agent, session_id, isolation_json)` / `clear_session_isolation(agent, session_id)`，`isolation_json` = `{"allow_path","deny_write_path"}`。
- 改：`plugin_api.h`、`plugin_vtable_permission.cpp`、`plugin_mount.cpp` 的权限声明区（调 `PermissionMiddlewareHandle::setSessionIsolation`）、SDK。
- 验证：在权限模块加用例——主检出子树写被拒（`PermissionReason::WorktreeIsolation`）、`allowPath` 子树放行、隔离优先于白名单 / 授权策略、清除后规则恢复、会话移除后隔离项清掉。

**0.4 I3 提示词段落来源**（`agentxx_agent_prompt`，表回调）

- `register_prompt_source(agent, spec_json)` / `unregister_prompt_source(agent, key)` / `request_prompt_refresh(agent, session_id, reason)`；`spec_json` 带 `key / order / slot / per_session / refresh_on_compaction / timeout_ms` 与一个文本生成回调（与工具注册同构：宿主给 notify，插件交回载荷结构体，`data[0]` 是段落文本、`meta` 是段落属性；没有意见 = 空 `data`，失败 = `FAILED`，见报告 5.9）。
- 改：`plugin_api.h`、`plugin_vtable_prompt.cpp`、`plugin_mount_prompt.cpp`（按挂载记录来源归属，禁用 / 卸载撤销）、`PromptSourceRegistry`（可能需要加"外部归属"的注册入口，现在的 `PromptSource.owner` 已是字符串，可复用）；`request_prompt_refresh` 走 `markDirty(sessionId, Explicit)`。
- 核对：回调在插件执行线程跑，`ensureFresh` 在 io 线程用协程等它的完成通知，不能阻塞 io 线程；插件在回调里再调表成员走异步，不会互等（与工具执行同一条路径）。
- 方案 B（`set_session_section` / `remove_session_section` / `request_refresh` + 取值点 `agentxx.agent.prompt.section`）不做（用户已定方案 A）。
- 验证：`prompt_stability_io` 加用例——插件来源进入 system 消息；`per_session` 两份文本按会话分开；压缩后 / 资源变更后刷新；超时与失败保留旧文本并计数；卸载后段落消失；稳定段哈希只在文本变化时变。

**0.5 I4 工具摘要句柄**（`AgentxxPluginToolSpec` 尾部字段）

- 尾部追加 `summarize` 回调与 flag `AGENTXX_PLUGIN_TOOL_FLAG_SUMMARIZE_HANDLE`；`base_agent.cpp` 收集句柄时把插件工具也算进去（`PluginTool` 提供一个 `createSummarizationToolHandle()` 或直接由 `PluginMount` 返回句柄对象）。
- 验证：插件测试模块加用例——同一 `tool_calls` 链内重复调用被截断旧结果，非重复调用不受影响。

**0.6 广播频道声明**（报告 5.3 的 B1 ~ B13）

- 在 `agent/schema/ids.def.json` 加这 13 条频道，跑 `agent/script/gen_ids.ps1`，在 `PluginManager` 的声明表登记（`declare_broadcasts`）；发布点在各对应步骤里接（B12 与 B9 核心自己就能发，本轮可先接上）。
- 原 I16（资源清单）改为广播 B11，不再加表成员；原 I10（agent 类型清单）改为 B10。
- 改：`agent/schema/ids.def.json`（生成物 `agentxx_broadcast_ids.h`）、`plugin_manager_points.cpp` 的声明表、`docs/zh-cn/design/plugins.md` 的频道表。
- 验证：`gen_ids.ps1 -Check`、`boundaries`、`plugin_broadcast` 加一条"应用频道可订阅、latest 频道读缓存有值"的用例。

**每步都要做**：`agent_plugin_kit.h` 便捷层（不需要"老主程序上没有这个成员"的降级判断）；`plugins.md` §8 表格的版本号与成员说明（与文档数字校验）；`agent_plugin_kit` 相关测试；`boundaries`。

### 第 1 步：拆 S1 worktree、S2 技能、S3 记忆

**1.1 新插件 `agentxx_worktree`（工具名保持 `agentxx_git_worktree`）**

- 搬：`agent/lib/src/tools/git_worktree.cpp`、`agent/lib/include/agentxx/tools/git_worktree.h`、`agent/lib/include/agentxx/tools/worktree.h` → `agent/plugins/agentxx_worktree/`（git 封装与工具逻辑分开成 `worktree_impl.h` 与插件入口，导出 `agentxx_worktree_logic` 静态库供测试）。
- 插件行为：
  - `mount` 里注册工具 `agentxx_git_worktree` 与它的参数权限声明（路径目标 = 会话工作目录 / 绑定目录）；
  - 经 `set_prompt {"appendSystemPrompts":{"git-worktree": …}}` 注入提示词（文案从 `prompt.cpp` 原样搬走）；
  - `create` 成功后：`set_session_work_dir(workdir)` + `set_session_isolation({allow_path: workdir, deny_write_path: repoRoot})`，把绑定记在插件自己的数据目录（按会话 id 存），提示词与工具 `info` 读它；
  - `remove` 时清隔离、清工作目录、删绑定记录；
  - 子代理：`get_session_work_dir` 已是继承来源（`agent_host.cpp` 把父会话生效工作目录写进子配置），插件不需要额外处理；"继承来的工作目录"由插件按路径是否位于 `.agentxx/agent/worktrees/` 下判断（替代 `overrides.inheritedWorktreePath`）。
- 核心删除：`code_agent.cpp` 的 worktree 分支与提示词注入、`prompt.cpp` 的 `kGitWorktreePrompt` 与工具提示词、`session_meta.h` 的 `WorktreeBinding` 与读写方法、`context.cpp` 的绑定优先分支、`permission_group.cpp` 里按绑定写隔离的部分（判定分支保留）、`agent_host.cpp` 的 `inheritedWorktreePath`、`config.h` 的 `enableWorktree`、`assembly_snapshot.cpp` 的 `features["worktree"]`、`plugin_manager_domain_services.cpp` 里读绑定的分支。
- 配置：`worktree.enable` 已在 0.1 从核心配置键里删掉（残留键走未知键警告），启用改为在 `plugin.list` 里挂 `agentxx_worktree`；默认配置样例（`resource/release-src/agentxx-config.yaml` 与根 `agentxx-config.yaml`）在这一步加上插件条目；`docs/zh-cn/design/index.md` 的 "Git Worktree 模式" 一节改写为插件说明。
- 测试：`worktree` 模块从"直测 lib 头"改为"链接 `agentxx_worktree_logic`"，并加集成用例（经插件挂载调用工具：`create` 改工作目录、写主检出被拒、`remove` 后恢复）；`boundaries` 要保证 `agent/lib` 不再引用 `boost/process.hpp`。

**1.2 新插件 `agentxx_skill` 与 `agentxx_memory`（或合成一个 `agentxx_context_docs`）**

- 搬：`middlewares/skill.cpp`（约 439 行）与 `middlewares/memory_file.cpp`（约 303 行）的加载逻辑、同名裁决、`SKILL.md` 解析、`<MemoryFile>` 段落拼接、超长警告。
- 插件行为：
  - `mount` 里经 I3 登记段落来源（键仍为 `skills` / `memory`，order 200 / 100，slot 稳定段，`memory` 为 `per_session`、压缩后刷新），文本生成走插件自己的加载代码；
  - 目录清单订阅广播 `agentxx.agent.resources`（B11，含配置与其它插件登记的）；`memory` 的相对路径按会话工作目录解析（回调里拿 `PromptRefreshContext` 的会话 id，再用 `get_session_work_dir` 或来源上下文里的 `workDir`）；
  - 可选：经 I8 上报技能 / 记忆清单给 Append 组件弹窗，或保持核心按配置路径统计。
- 核心删除：两个中间件文件与 `code_agent.cpp` 里创建中间件的代码、`AgentConfig` 的两个路径列表若插件清单已经覆盖则改成由插件参数给（**先保留** `skill_dir_paths` / `memory_files` 两个配置键，由广播 B11 的清单带给插件，避免一次改两处）；`appendComponentInfo` 的填充保留或改由 I8 上报。
- 测试：`prompt_stability_io` 加插件来源用例；`plugin_resources` 覆盖"另一个插件 `register_skill_dir` 后技能插件下一次刷新读到"。

### 第 2 步：网络与工具扩展（为 MCP 与协议网关铺路）

- **I7 流式 HTTP**：`utilxx::NetHub` 加流式响应入队；`agentxx_plugin_net` 加 `http.stream`（或 `http.fetch` 的 `stream` 参数）与 `http.chunk` / `http.end` 事件；`plugin_net` 测试模块加 SSE 用例。
- **I5 `update_tool`**（`agentxx_agent_tools`）；**I12 `call_agent_tool`**（可调内置 / 中间件 / 插件 / MCP 工具，走统一参数自愈与权限询问）；**I8 组件信息上报**（新表 `agentxx_agent_components`，要同步 `kInterfaceTableCount`、`plugins.md` 表格与 `AGENTS.md` 的接口表数字）。
- 验证：`plugin_test` 系列加"更新定义后下一次模型请求看到新 schema""调内置工具（如 filesystem 读）拿到两段结果""MCP 式批量注册后清单变化"；`boundaries` 校验新表四件套与数量。

### 第 3 步：拆 S8 MCP 客户端、S9 MCP 服务端、S10 A2A 服务端

- **MCP 客户端插件**（`agentxx_mcp`）：用 I7 流式 HTTP 做 SSE 传输，stdio 传输自带子进程（插件自带依赖）；工具经插件工具表批量注册（用 I5 更新定义）；初始化失败经 I8 上报；`resource_applier` 的 `register_mcp_server` / `unregister_mcp_server` 保留为核心资源登记，插件订阅广播 `agentxx.agent.resources`（B11）知道有哪些 MCP 服务；核心 `code_agent.cpp` 的 MCP 加载段与 `protocol/mcp_client.*` 删除。
- **MCP 服务端插件**：用 `http.serve` + `call_command` + I12 `call_agent_tool` 重写 `protocol/mcp_server.cpp` 的 HTTP 面（工具来自命令表与 agent 工具），stdio 面不做或以独立程序提供；lib 删除 `mcp_server.{h,cpp}`（当前无产品入口，只有测试，测试随实现搬到插件）。
- **A2A 服务端插件**：`a2a_server.cpp` 迁为插件（JSON-RPC over HTTP + 会话表 `run_agent_session` / `submit_input` / `query_session` + 5.3 的会话状态频道），`a2a_client.cpp` 留在核心（`HostMessaging` 在用）。
- lib 清理：删除 `Boost::process` 的使用与 `AGENTXX_ENABLE_BOOST_PROCESS` 开关（改 CMake、导出依赖与 `agent/lib/CMakeLists.txt` 的 `agentxx_DEPENDENCIES`），同时去掉没人用的 `html2md` / `Glob` 链接依赖；`docs/zh-cn/design/index.md` 的目录表与 `AGENTS.md` 同步。
- 验证：现有 `mcp`、`a2a` 测试模块按"测实现"迁到插件；`boundaries`；`config_keys`（`mcp.list` 等键归属不变）。

### 第 4 步：拆 S5 会话三工具（需要第 0 步的 I6 与广播 B8、B10）

- 前置：会话表补 `last_turn_result`（I6，与 0.2 同一次）；待处理中断读广播 B8，类型清单读广播 B10。
- 新插件 `agentxx_agent_session`：注册 `agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query` 三个工具（flag `asynchronous_only`、`both`、`both`），参数与提示词从 `prompt.cpp` 搬走；实现走会话表（`run_agent_session` / `cancel_session` / `query_session` + `last_turn_result`）。核心保留 `SubAgentManagerTool` 的 `service.subagent.execute`（压缩等内部路径用）。
- 配置：`subagent.enable` 已在 0.1 删除，是否注入模型由插件是否挂载决定，默认配置样例里加上 `agentxx_agent_session`；插件自己的工具开关由插件参数定义。
- 验证：`subagent_tool`、`agent_host`、`plugin_agent_runtime` 回归；`agentxx_agent_run` 只能经 `agentxx_async_run` 启动；`query` 的中断 / 结果两项。

### 第 5 步（可选，按需排）

- S15 更新检查：先补 C1（客户端设置项注册）与 C4（`agentxx.client.version` 广播），再做客户端插件。
- S4 `agentxx_share_store` 工具迁移（前置 I4 已在第 0 步）。
- S7 provider 扩展位：`agentxx_agent_model` 追加 provider 注册与模型增删；内置 provider 不拆。
- 诊断包插件段：取值型功能埋点 `agentxx.agent.diagnostics.section`。
- 其它功能埋点（report 5.4）按需分批加：每次改 `ids.def.json`、跑 `gen_ids.ps1`、在 `PluginManager` 的声明表里登记、写文档。

## 4. 边界与兼容

- **接口 ABI**：这一轮不保留旧兼容（未发布版本内允许重置，见 1.3 与 0.1）：接口表按需要改布局，`VERSION` / `MIN_VERSION` 写 1、`BASELINE_SIZE` 写 `sizeof(表)`，读取方不用 `interfaceHas`；IID 去掉数字后缀（`agentxx_agent_session3` → `agentxx_agent_session`、`agentxx_agent_runtime2` → `agentxx_agent_runtime`）。新增接口表会改变 `kInterfaceTableCount`，要同步 `boundaries` 的期望值、`plugins.md` §8 / §9 的表格与 `AGENTS.md` 的接口表数字。`plugins.md` §17 补一句"未发布版本内允许重置 IID 与四件套"，正式发布后再按只追加规则走。
- **旧插件**：不保留兼容，全部按新头文件重编；`agent/plugins/` 下的内置插件与 `agent/test` 里的示例插件同步改（`runtime2` / `session3` 的替换在 0.1 一起做）。
- **旧配置**：`worktree.enable` 与 `subagent.enable` 删除，旧 yaml 里的残留键走现有的"未知顶层键，忽略并警告"（`config_loader.cpp`），不写迁移提示；`skill_dir_paths`、`memory_files`、`mcp.list` 保留原键，清单经广播 `agentxx.agent.resources`（B11）交给插件。所有改动同步 `config-keys.md` 的归属列（`config_keys` 模块会校验）。
- **工具名与提示词**：`agentxx_git_worktree`、`agentxx_share_store`、`agentxx_agent_*` 等工具名与 `depict` / 参数说明保持原样；提示词段落键与 order 保持（`skills` 200、`memory` 100、`git-worktree`）。
- **数据位置**：worktree 仍放在 `{repo}/.agentxx/agent/worktrees/{name}`、分支仍为 `agentxx/wt-{name}`；插件私有的绑定记录放 `{data_dir}/plugins/data/agentxx_worktree/`；会话库 `meta` 表新增的 `work_dir` 与插件键带前缀，会话删除时一起清。
- **默认体验**：拆走的插件直接写进自带配置样例（`resource/release-src/agentxx-config.yaml` 与根 `agentxx-config.yaml` 的 `plugins.list`），默认体验与现在一致；自己写配置且没列这些插件的环境没有 worktree / 技能 / 记忆 / 子代理工具（按插件清单决定）。
- **平台**：`Boost::process` 移出 lib 后，`find_package(agentxx)` 的依赖列表变化要在 release 说明里写清；worktree 仍要求 `git` 命令存在（与现在一致）。

## 5. 验证

每个步骤的验证按"单模块 → 相关模块 → 全量"三级：

- 单模块：`agentxx_test <新模块>`（如 `plugin_session`、`permission`、`prompt_stability_io`、`worktree`、`mcp`、`a2a`、`plugin_net`）。
- 相关模块：`agentxx_test boundaries config_keys plugin_cleanup plugin_runtime plugin_resources plugin_sdk plugin_broadcast plugin_agent_runtime prompt_stability prompt_stability_io worktree`。
- 全量：`agentxx_test -f --log-level warn`；构建分别跑 Windows debug 与 Linux debug（`agent/script/windows_debug_build.bat --quick` 用于过程中，提交前跑完整构建）；插件单独构建 `agent/script/build_plugins.ps1`（Linux 为 `build_plugins.sh`）。
- 生成物与检查：`agent/script/gen_ids.ps1 -Check`；`AGENTXX_UPDATE_CONFIG_KEYS=1` 更新 `config-keys.md`；`boundaries` 会校验文档里的接口表数量与名称集合。
- 手工检查（每步做完各一次）：
  - worktree：在 git 仓库里跑一轮带 `opt=create` 的会话，确认文件工具相对路径落在 worktree、主检出写入被拒、重启后工作目录仍生效（I1 meta）；
  - 技能 / 记忆：TUI 的 Append 组件弹窗看到技能目录与记忆文件，system 提示词里段落与拆分前一致；压缩后刷新一次；
  - MCP：连一个本地 MCP 服务，工具出现在 `tool.list`，失败时 Failed 组件弹窗有记录；
  - A2A / MCP 服务端插件：`curl` 调两次请求，工具与结果往返。

## 6. 风险

| 风险 | 影响 | 应对 / 回滚 |
|---|---|---|
| worktree 权限隔离行为变化 | 安全边界变松或变紧（主检出可写 / 自身工作区被拒） | 判定留在核心，插件只写边界；把现有 `worktree` 用例逐条搬成集成用例；回滚即恢复核心分支（改动按接口 / 拆分两个提交，便于单独回退） |
| 提示词文本变化让上游前缀缓存失效 | 成本上升、行为不稳 | 键、order、文本原样保留；`prompt_stability` 断言稳定段哈希只在文本真变时变 |
| I3 的回调 ABI 设计过大 | 接口表改动返工 | 先只做一个来源（记忆或技能之一）的最小回调版本，用例通过后再拆两个中间件 |
| 插件回调里再调表成员互相等待 | io 线程卡住 | 回调一律走异步操作约定；测试覆盖"插件在 build 回调里调 `get_session_work_dir`"；沿用 `plugin_manager_capability.cpp` 的互调路径做参照 |
| 接口重置后旧插件不再加载 | 外部插件要按新头文件重编（本轮不保留兼容，已确认） | 同一批提交改 IID / 四件套 / 文档 / 测试；`plugins.md` §17 写明；内置插件同步（0.1） |
| 载荷结构体替换波及全部表与 SDK | 漏改一处就跑不通，改动量大 | 改造点清单固定在报告 5.9 与 2.5；顺序是 `abi.h` → kit → 通用表 → 业务表 → 测试；同一批提交；`boundaries` 校验四件套与表数量 |
| 拆走后默认配置少工具 | 自己写配置且没列插件的环境，`agentxx_git_worktree` 等工具不见了 | 自带配置样例里直接写插件条目；`config-keys.md` 与 `configuration.md` 同步；文档说明；旧键残留有未知键警告 |
| lib 依赖变更影响下游 `find_package` | 下游构建失败 | 在第 3 步（`Boost::process` 去掉）单独提交并在 release 说明列出依赖变化；保留一版开关兼容 |
| 测试搬迁遗漏 | 覆盖率下降 | 每搬一个模块，按"实现头 + 逻辑静态库 + 测试改链接"同一次提交完成；`test_modules` 清单与文档同步 |
