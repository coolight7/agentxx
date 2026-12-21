# 分析：最新代码分模块通读与结构评估

## 0. 方法与覆盖度

- 代码规模（整理时复核，排除 `agent/third_party` 与 `agent/build`，代码扩展名
  `.h/.hpp/.cpp/.cc/.c/.cxx`）：`agent/lib`、`agent/client`、`agent/plugins`、`agent/benchmark`、
  `agent/test` 共 981 个代码文件、421,073 行，其中产品代码（lib + client + plugins）249,746 行
  （约 25 万行）；另含 `agent/script`、`agent/schema`、`agent/js`、`agent/tool` 与 `agent/ffi` 的
  脚本与描述文件。
- 分析方式三路并行：
  1. 机械统计：模块行数、include 依赖统计、最长函数（启发式括号匹配）、重复代码窗口
     （14 行规范化后的相同窗口）、静态/全局状态、`std::cout` 使用点、TODO / 兼容类措辞计数、头文件重量。
     统计脚本在会话临时目录（不随仓库提交），结果摘录在 §1。
  2. 逐文件通读：按 25 个模块组（T01–T25，见 §0.1）读源码并写分模块报告（结构与问题清单，附
     `file:line`）；其中 T01–T23、T25 共 24 组逐文件读完（组内规模 7.7k–19.4k 行），T24 为
     结构级抽看。
  3. 主代理复核：核心头文件（`context.h`、`agent_host.h`、`base_agent.h`、`async_work.h`、
     `plugin_manager.h`、`host_endpoint.h` 等）与关键实现片段亲自阅读，并核对分模块报告里的
     关键结论。
- 覆盖度：见 §0.1 与文末覆盖表（每组的文件数、行数与完成状态）；未逐行读到的文件在表中如实
  标注。机械统计覆盖全部文件。测试目录里 161 个声明头、`test.cpp`、`test_boundaries.cpp` 属 T24；
  160 个测试用例 `.cpp`（154,197 行）不在任何分组清单内，只做结构盘点（§1.7、§25 X-1）与
  各模块报告里的关联测试核对。

### 0.1 通读分组与完成情况

- 分组的文件数、行数与完成状态见文末“覆盖表”。各组对应的章节（按写作顺序，不按 T 编号）：
  §2 = T01 + T02、§3 = T04、§4 = T05、§5 = T03、§6 = T06、§7 = T08、§8 = T09、§9 = T10、
  §10 = T11、§11 = T12、§12 = T13、§13 = T14、§14 = T15、§15 = T16、§16 = T17、§17 = T18、
  §18 = T19、§19 = T20、§20 = T21、§21 = T22、§22 = T23、§23 = T07、§24 = T25、§25 = T24。
- 测试用例源码（`agent/test/{core,plugin,client}/*.cpp` 等 160 个文件、154,197 行）不在任何分组
  清单内，只做了统计与抽看，见 §25 X-1。

## 1. 全代码盘点

### 1.1 规模分布

计数范围：代码扩展名 `.h/.hpp/.cpp/.cc/.c/.cxx`，不含 `third_party`、`build`；行数按换行符计
（末行无换行补 1）。下面数字在整理时重新统计过一遍。

| 范围 | 文件数 | 行数 | 说明 |
|---|---:|---:|---|
| `agent/lib/include/agentxx/agent` | 62 | 13,178 | 含 `io/` 5,326、`stream/` 261 |
| `agent/lib/src/agent` | 51 | 28,954 | 含 `io/` 7,773、`stream/` 1,059 |
| `agent/lib/include/agentxx/plugin` | 33 | 15,605 | 含 `api/` 10,171、`client/` 2,406 |
| `agent/lib/src/plugin` | 47 | 21,132 | 含 `client/` 9,009 |
| `agent/lib/include/agentxx/protocol` + `src/protocol` | 9 + 7 | 2,933 + 9,703 | 两份 provider（openai / anthropic）、MCP client/server、A2A、ACP |
| `agent/lib/include/agentxx/control` + `src/control` | 20 + 27 | 1,841 + 8,218 | 控制面命令、HTTP 路由、发现、鉴权、深链接 |
| `agent/lib/src/ffi` + `ffi_api.h` + `agent/ffi` | 11 + 1 + 13 | 6,497 + 776 + ~2,600 | 33 个 FFI 符号、Dart 绑定与协议包（`.dart_tool` 缓存不计） |
| `agent/lib` 其余（event / feature / ui_desc / util / store / middlewares / nodes / tools / base 等） | 101 | ~29,000 | 支撑与执行层 |
| `agent/client` | 106 | 37,455 | `include/agentxx-client` 8.9k、`src/io/tui` 20.4k（含 components 9.4k） |
| `agent/plugins` | 170 | 74,458 | chatbot 16.8k、javascript_engine 11.5k、paddle_ocr 6.3k、ggml 7.9k、filesystem 4.3k、codegraph 4.1k、mediaxx 3.6k |
| `agent/benchmark` | 14 | 11,567 | 5 组基准 + 内存探针 |
| `agent/test` | 322 | 159,760 | 160 个用例 cpp（154,197 行）+ 161 个声明头 + 1 个 C17 翻译单元；断言 46000+ 条（最近一次全量 passed=45590） |

（后续章节按模块展开。）

### 1.2 模块间 include 依赖

`agentxx/<模块>/...` 形式的 include 计数（来自全部 lib / client / plugins 源码）：

- `lib/agent` → `util`(43) / `event`(28) / `middlewares`(18) / `plugin`(16) / `tools`(11) /
  `protocol`(9) / `store`(8) / `base`(7) / `nodes`(6) / `control`(5) / `feature`(4) / `ui_desc`(1)
  —— agent 几乎依赖所有同级模块，是“什么都看得到”的中心。
- 反向边（子模块 → `agent`，仍在 `kLibModuleRules` 允许表里）：
  `plugin`(36) / `control`(21) / `ffi`(17) / `middlewares`(15) / `nodes`(14) / `tools`(8) /
  `protocol`(4)。规则 18 只挡“未登记的方向”，这些边是登记过的合法回指。
- `client` 对 lib 头文件的直接 include：`io/tui` → agent(26)、plugin(5)、util(11)；
  `include/agentxx-client` 聚合头 → agent(19)、plugin(6)；`mode_runners.cpp` → agent(8)。
  S12 已把客户端 include 收窄过一轮，仍有 50+ 处直接引用 `agent` 模块头。

### 1.3 最长函数与巨型文件（启发式括号匹配，函数体 >= 200 行 69 个）

| 函数 | 位置 | 行数 |
|---|---|---:|
| `JsEngine::bridgeCall` | `agent/plugins/agentxx_javascript_engine/agentxx_javascript_engine.cpp:5455-8189` | 2735 |
| `JsEngine::clientBridgeCall` | 同文件 `:8436-9952` | 1517 |
| `renderItemRows` | `agent/client/src/io/tui/ui_components.cpp:666-1473` | 808 |
| `main` | `agent/client/main.cpp:702-1481` | 780 |
| `AgentHost::spawnOneTask` | `agent/lib/src/agent/agent_host.cpp:939-1565` | 627 |
| `BaseAgent::init` | `agent/lib/src/agent/base_agent.cpp:364-984` | 621 |
| `BaseAgent::runTurnAsync` | 同文件 `:1633-2205` | 573 |
| `fsSetupAsync` | `agent/plugins/agentxx_filesystem/agentxx_filesystem.cpp:355-925` | 571 |
| `MessageListComponent::buildMessageBlock` | `agent/client/src/io/tui/components/message_list.cpp:1921-2457` | 537 |
| `GitWorktreeTool::get_definition` | `agent/lib/src/tools/git_worktree.cpp:118-650` | 533 |
| `fileGrepExecuteImpl` | `agent/plugins/agentxx_filesystem/filesystem_impl.h:1610-2118` | 509 |
| `TUIClientAgentIO::start` | `agent/client/src/io/tui/agent_tui.cpp:140-648` | 509 |
| `evaluateFunction` | `agent/plugins/agentxx_math/math_impl.h:929-1419` | 491 |
| `GitWorktreeTool::execute_async` | `agent/lib/src/tools/git_worktree.cpp:183-648` | 466 |
| `mountSetupAsync` | `agent/plugins/agentxx_ggml/agentxx_ggml.cpp:675-1136` | 462 |
| `ToolcallWrapNode::baseRun` | `agent/lib/src/nodes/toolcall.cpp:1182-1612` | 431 |
| `ControlPlane::registerBuiltinCommands` | `agent/lib/src/control/builtin_commands.cpp:21-442` | 422 |
| `renderAssemblySnapshot` | `agent/lib/src/agent/assembly_snapshot.cpp:578-988` | 411 |
| `ModelCallWrapNode::repairMessages` | `agent/lib/src/nodes/modelcall.cpp:810-1209` | 400 |
| `SummarizationMiddlewareHandle::onModelcallRunFunc` | `agent/lib/src/middlewares/summarization.cpp:817-1193` | 377 |
| `ControlPlane::handleFallback` | `agent/lib/src/control/control_routes.cpp:232-584` | 353 |
| `EventBridge::handleChannelWrite` | `agent/lib/src/agent/stream/event_bridge.cpp:435-785` | 351 |
| `EvolutionTrainingAgent::runEvolutionLoop` | `agent/lib/src/agent/training.cpp:1320-1658` | 339 |
| `ClientPluginManager::loadNativeAsync` | `agent/lib/src/plugin/client/client_plugin_manager.cpp:558-892` | 335 |
| `fileListExecuteImpl` | `agent/plugins/agentxx_filesystem/filesystem_impl.h:509-829` | 321 |
| `OpenAIProvider::processResponsesSseLine` | `agent/lib/src/protocol/openai_provider.cpp:2123-2432` | 310 |
| `chatbotStartBody` | `agent/plugins/agentxx_chatbot/agentxx_chatbot.cpp:1455-1761` | 307 |
| `renderListBlock` | `agent/client/src/io/tui/ui_components.cpp:369-664` | 296 |
| `validateAgentConfig` | `agent/lib/src/agent/config_validation.cpp:138-427` | 290 |
| `ModelCallWrapNode::build_params` | `agent/lib/src/nodes/modelcall.cpp:389-677` | 289 |
| `TUIClientAgentIO::renderInfoSidebar` | `agent/client/src/io/tui/tui_sidebar_content.cpp:111-386` | 276 |
| `OpenAIProvider::extractToolCalls` | `agent/lib/src/protocol/openai_provider.cpp:2437-2707` | 271 |
| `AsyncWorkManager::finishEntry` | `agent/lib/src/agent/async_work.cpp:1076-1335` | 260 |
| `AgentRunner::run` | `agent/lib/src/agent/agent_runner.cpp:49-305` | 257 |
| `StdIOClientAgentIO::handleInterrupt` | `agent/client/src/io/stdio/agent_stdio.cpp:348-588` | 241 |

集中在四处：JavaScript 引擎（两个巨型函数 4252 行）、TUI 渲染（`ui_components.cpp`、
`message_list.cpp`、`agent_tui.cpp`）、agent 运行核心（`spawnOneTask`、`init`、`runTurnAsync`）、
工具定义/参数修复（`git_worktree`、`filesystem`、`modelcall::repairMessages`）。

### 1.4 重复代码（14 行规范化后的相同窗口，跨文件同现）

- `lib/src/plugin/client/client_plugin_kind.cpp` ↔ `lib/src/plugin/plugin_manager_kind.cpp`：
  **61** 个窗口完全一致 —— “kind” 分发逻辑（按插件种类加载）两份实现。
- `lib/src/protocol/anthropic_provider.cpp` ↔ `openai_provider.cpp`：**29** 个窗口一致（流式
  SSE / tool call 解析的复制）。
- `plugins/{agentxx_chatbot/chatbot_net.cpp, agentxx_rag_search/rag_search_impl.h,
  agentxx_websearch/agentxx_websearch.cpp, agentxx_text_selection_monitor/...}`：**30+9**
  个窗口一致 —— 四个插件各写一份“同步等异步网络结果”的等待器（`WaitState` + mutex + cv + 回调）。
- `lib/src/plugin/client/client_plugin_manager.cpp` ↔ `lib/src/plugin/plugin_vtable_net.cpp`：
  19 个窗口一致。
- `client/src/io/tui/components/overlays_panels.cpp` ↔ `overlays_settings.cpp`：15 个窗口一致。
- `lib/src/control/control_routes.cpp` ↔ `control_stream.cpp`：9 个窗口一致。

### 1.5 全局与静态状态、标准输出

- 非 `constexpr` 的 `static` / `thread_local` 声明（文件内函数级 `static` 居多，属正常；下面
  只列类级或跨函数可见的可疑项）：
  - `lib/include/agentxx/agent/config_static.h`：`inline static std::atomic<bool> enableBenchmark`、
    `inline static bool& devMode = base::devMode` 等进程级全局开关。
  - `client/src/mode_runners.cpp:78`：`static std::atomic<uint32_t> seq{0}`。
  - `lib/src/agent/session_store.cpp:45` 起有 `defaultRootDir()` 等文件级辅助。
  - 其余大部分 `static` 是 .cpp 内的辅助函数；头文件里的 `static` 成员函数居多
    （`openai_provider.h`、`mcp_client.h`、`a2a_server.h` 等）。
- `std::cout` / `std::cerr` 命中（CLI 与测试为主）：`client/src/control/cli_runner.cpp` 120、
  `test_mcp.cpp` 87、`paddle_ocr/selftest.cpp` 71、`bench_resource.cpp` 38、
  `client/src/io/stdio/agent_stdio.cpp` 35、`test_remote_agent.cpp` 35、benchmark 若干；
  产品代码（lib / 插件运行路径 / TUI）基本无直接标准输出，少量位于 `jsonl_io_transport.cpp`(2)、
  `agent_tui.cpp`(3) 等。
- TODO / FIXME / HACK / XXX 仅 5 处（`tool_skill_search.h`、`permission.cpp`、`summarization.cpp`、
  `ui_control.cpp` 等）。

### 1.6 头文件重量与 include 负担

- 最多 include 的头：`plugin/api/plugin_kit.h`（45 条，677 行）、`client/.../agent_tui.h`（44 条，
  970 行）、`benchmark/bench_resource_util.h`（41 条）、`plugins/agentxx_execute_command/execute_command_impl.h`
  （40 条，1346 行）、`plugins/agentxx_filesystem/filesystem_impl.h`（38 条，2853 行）、
  `plugin/client/client_plugin_manager.h`（37 条，2036 行）、`event/event_bus.h`（29 条，576 行）、
  `plugin/plugin_manager.h`（28 条，1064 行）、`agent/io/host_endpoint.h`（27 条，1045 行）、
  `agent/context.h`（25 条，1111 行）。
- `agentxx/agent/context.h` 被 **128** 个文件直接 include（含 60+ 测试与 benchmark 文件）；
  产品代码里仍有 ~35 个 lib 源文件直接包含它。

### 1.7 测试与构建

- 测试模块注册表在 `agent/test/test.cpp`（677 行）；测试辅助框架在 `agent/test/include/agentxx-test/`
  （`test_framework.h` 385 行、`core/test_endpoint_fixture.h` 508 行、`core/http_recorder.h` 648 行、
  `core/fake_provider.h` 361 行、`plugin/plugin_thread_fixture.h` 103 行等）。
- 最大的测试文件：`plugin/test_client_plugins.cpp` 8288、`core/test_openai_provider.cpp` 5776、
  `core/test_filesystem_tools.cpp` 5017、`plugin/test_plugins.cpp` 4397、`core/test_mcp.cpp` 4135、
  `core/test_remote_agent.cpp` 4074、`client/test_tui_scroll.cpp` 3919。
- 边界规则在 `agent/test/core/test_boundaries.cpp`（2046 行，规则 1–18）：规则 1–3 是 client / 插件 /
  lib 方向，规则 18 新增 `kLibModuleRules`（15 个 lib 子模块的允许方向表），规则 15 是用词检查。
- `agent/lib/CMakeLists.txt`：`file(GLOB_RECURSE agentxx_SOURCES "src/*.cpp" ...)` 仍是一个 GLOB；
  源文件经 `agentxx_split_object_sources` 切成每块 8 个文件的 OBJECT 目标（MSVC 并行）。
- `agent/plugins/CMakeLists.txt` 内置插件默认合并进 `libagentxx`；单独构建插件用 `build_plugins.*`。
- `agent/benchmark`：14 个代码文件（`bench_resource_real.cpp` 130KB、`bench_resource.cpp` 71KB、`bench_util.h` 62KB、`bench_mem_probe.h` 60KB 等）。

（§2 起按模块给出“现状 → 问题 → 建议”，按模块分组编号，汇总见文末。）

## 2. 核心 agent 层（T01 头文件 / T02 实现）

本节只有 2.1 现状与 2.2 问题清单：T01 / T02 的“重构建议”与“疑似缺陷与风险”写在每条问题里
（每条含建议与级别），没有单列 2.3–2.5 子节。

### 2.1 现状

- T01 组（47 文件 / 8519 行）与 T02 组（16 文件 / 11426 行）逐行通读完成（报告在临时目录 `review/T01_agent_headers.md`、`review/T02_agent_runtime.md`），本节合写。
- 结构：`BaseAgent`（`init` / `runTurnAsync` / 若干 run 助手）→ `AgentRunner` → 图引擎；
  `AgentContext` 是每个 agent 一份的共享上下文；`AgentHost` 是进程级容器（`roots_`、`registry_`、
  `asyncWork_`、`sessionClaims_`、`messaging_`、`pluginHost_`、`endpoint_`、`controlPlane_`）。
- 后台任务：`AsyncWorkManager`（任务表、每队列 FIFO 与并发额度、延时 / 排队超时 / 运行超时、
  结果事件）挂在 `AsyncWorkService`；子代理经 `AgentHost::spawnOneTask` 派生独立 agent。
- 存储：`SessionStore` 一个类管会话 sqlite 库（每会话一个 `session.db`），`SessionStoreHooks` 做节流
  写盘，`SessionWriterLease` 做跨进程写租约，另有 `SingleCheckpointStore`。
- 机械统计：本层 >= 200 行的函数 9 个（`spawnOneTask` 627、`BaseAgent::init` 621、
  `runTurnAsync` 573、`finishEntry` 260、`AgentRunner::run` 257、`config_validation` 290、
  `assembly_snapshot::renderAssemblySnapshot` 411 等，见 §1.3）。

### 2.2 问题清单

**A-1（高）`SessionStore` 一个类承担七类职责** —— 见 T01-1。
`session_store.h:68` 起把展示历史读写、LLM 上下文保存、输入收件箱（`SessionInputRecord`）、
用量记录与聚合（`UsageSummary`）、标题与检索（`searchSessions` / `listSessionsPage`）、
share store 表、schema 迁移、连接 LRU（`kMaxOpenSessionDbs`）全放在一起（2174 行实现）。
建议拆成 `SessionDb`（连接、租约、迁移、事务）+ 每张表一个小读写对象 + `SessionCatalog`
（列举 / 检索 / 标题），`ShareStoreBackend` 只留薄适配。

**A-2（高）`AgentContext` 是 30+ 公开字段的集中对象，所有权只写在注释里** —— 见 T01-2。
`context.h:779` 起全部 public：事件总线 / 事件中心 / store / 模型注册表 / 会话表 / 工具注册表 /
`builtinToolIndex`（裸指针 map）/ `engine`（weak）/ 插件管理器 + `pluginManagerOwned` /
`metrics` / `features` / `graphRegistry` / `host` / `controlPlane` / `threadPool` 等；
`SessionsManager` 已有 `getOrCreate/get`（`context.h:553`），`AgentContext::getSession`（`:1007`）
又包一层。`context.h` 被 128 个文件直接 include、1111 行。建议：分“只读依赖”与“可写状态”两组
（或按会话 / 插件 / 提示词 / 观察分几个子对象），去掉与 `SessionsManager` 重复的转手函数，
`builtinToolIndex` 改由工具注册表自己持有并给弱引用接口。

**A-3（中）同一份 yaml 被“按行改文本”的服务端实现与“解析”的客户端实现各写一次** —— 见 T01-3。
`config_writer.h:41` / `:78`（`appendModelConfigToYamlFile` / `removeModelConfigFromYamlFile`，
实现 963 行 `config_writer.cpp`，内含 `isBlankChar` / `indentOf` / `yamlScalarOf` 等自写扫描）
与 `client/src/config_loader*.cpp` 各自假设同一套 yaml 结构，只共享了文件名常量。
建议把“模型条目的 yaml 文本编辑”与“取值校验（`validateNewModelConfig`）”分开，
前者抽成与加载器共用的一个小模块。

**A-4（中）提示词正文与元数据是两张必须手工对齐的 public map，视图类型重复两份** —— 见 T01-4。
`prompt.h:95`（`appendSystemPrompts`）与 `:112`（`appendSystemPromptMeta`）靠 `setAppendSection`
（`:133`）同步；`prompt.h:49` 的 `AppendSectionView` 与 `prompt_sources.h:114` 的
`PromptSectionView` 几乎相同（但 `prompt_sources.h:4` 说两者共用后者）。
建议合成一张 `map<key, Section{text, order, source, scope}>`，视图只留一份；
训练相关的 `toJson/fromJson/mergeFromJson/promptHash` 跟着训练模块一起移出去。

**A-5（中）`SessionStoreHooks` 与 `ViewHistory::ViewHooks` 两份持久化回调定义** —— 见 T01-5。
`session_store_hooks.h:19-44` 的五个回调与 `view_history.h:200-208` 的四个同签名成员互相抄写，
`ViewHistory::setStoreHooks` 还要逐个转接（多出来的 `onSaveLlmMessages` 被丢掉）。
建议 `ViewHistory` 直接持有 `SessionStoreHooks`（或一个只含它自己那几个回调的窄结构，
由 `SessionStoreHooks` 组合它）。

**A-6（中）`LlmContext` 与 `ViewHistory` 各自的节流写盘逻辑** —— 见 T01-6。
`persist_throttle.h:13`（`kPersistThrottleMs`）被 `llm_context.h:154` 与 `view_history.h:167`
各实现一遍（各自的时间戳与合并规则）。建议提一个几十行的 `ThrottledPersist`，
两个类各持一个。

**A-7（中）整套进化训练程序放在 agent 核心头里** —— 见 T01-7。
`training.h:104` 的 `EvolutionTrainingConfig` 35+ 公开字段、`:229` 的 `EvolutionTrainingAgent`
（三个 `BaseAgent`、population、rng、20 余个受保护方法、三份静态提示词正文、`PromptVariant`），
实现 `training.cpp` 1688 行、`runEvolutionLoop` 339 行。
建议把训练搬到独立目录 / 独立库（`agent/lib` 核心只保留 `AgentPrompt` 的通用序列化）。

**A-8（中）`SubagentTask` 一个结构服务三种调用方，累积内部开关** —— 见 T01-8。
`subagent_task.h:15` 共 12 个字段，`:60-78` 的 `keepProvidedSystemMessage` /
`inheritRequestTools` / `toolExecutionDisabled` / `async` / `eventName` 只对某一条内部路径有意义，
且它同时是 `AsyncWorkSpec` 的基类（`async_work.h`）。建议公开面只留真实参数，内部开关收进
一个 `SubagentRunOptions` 子结构。

**A-9（中）`deps/injector.h` 是无引用死代码且实现与注释不符** —— 见 T01-9。
全仓库只有它自己提到 `DependencyContainer`；`registerSingleton` 每次都重新调工厂，
`registerNamedSingleton` 无条件覆盖默认注册（`:64`），宏调用的是 snake_case 名字（`:154-161`）
与成员函数名不一致，一用就编不过。建议删除该头与 `deps/`。

**A-10（中）`SessionMeta` 混装六件事，`deltaSeq` 公开可写** —— 见 T01-10。
`session_meta.h:36` 的 `deltaSeq` 是 public 字段（`nextDeltaSeq()` 只是习惯用法），
`:44` 取消令牌、`:62` 模型名、`:90` worktree 绑定、`:104` 语言、`:131` 前缀指纹放在同一类。
建议拆成几个小的会话内对象，`deltaSeq` 收成私有。

**A-11（中）三个头放在 `agent/` 下却声明在 `util` / `events` 命名空间并反向依赖 `AgentContext`** ——
见 T01-11。`diagnostics.h:11`（`util::buildDiagnosticsText(AgentContext&, ...)`）、
`share_store_offload.h:16` / `:57`、`session_event_target.h:24`；`share_store_offload.h:18` 的
`kOffloadHintPrefix = "[Store: "` 让界面按文本前缀判断某行不是正文。
建议搬到 agent 侧或换成只读窄接口；卸载提示改成结构化标记。

**A-12（低）批次取消入口重叠、`AgentRunner::Outcome` 两个字段各闲置一半** —— 见 T01-12。
`async_work_service.h:32-47` 的 `cancel` / `cancelByCreator` / `cancelBySession` / `cancelByOwner`
只是筛选条件不同；`agent_runner.h:53-64` 的 `interrupted` 只被根 agent 读、
`unresolvedInterrupt` 只被子代理读。建议合成带筛选条件的单一入口，结果类型按调用方收窄。

**A-13（低）`base/` 头文件尾部的“兼容旧引用位置”using** —— 见 T01-13。
`base/input_types.h:60-66`、`subagent_inherit.h:59-64`、`subagent_task.h:77-83` 三个
`using base::X;`。建议把引用点改成 `base::` 后删除。

**A-14（高）多个巨型函数集中在运行核心**（主代理 + §1.3）。
`AgentHost::spawnOneTask` 627 行（`agent_host.cpp:939-1565`：继承配置、工具白名单、同上下文开关、
异步覆盖、插件挂载、HIL 策略、权限继承、模型固定、会话存储根占用、收尾清理全在一个函数）、
`BaseAgent::init` 621 行（`base_agent.cpp:364-984`，`InitStep` 清单内联在函数体里）、
`BaseAgent::runTurnAsync` 573 行（`base_agent.cpp:1633-2205`）、
`AsyncWorkManager::finishEntry` 260 行（`async_work.cpp:1076-1335`）、
`AgentRunner::run` 257 行（`agent_runner.cpp:49-305`）、
`renderAssemblySnapshot` 411 行（`assembly_snapshot.cpp:578-988`）、
`buildRuntimeSnapshot` 236 行（`:323-558`）。
建议：`spawnOneTask` 按“配置派生 → 资源绑定 → 模型固定 → HIL 策略 → 运行 → 清理”拆小步骤；
`BaseAgent::init` 的每步做成独立成员函数（`InitStep` 只留名字）；
`finishEntry` 分“写任务表 / 发结果事件 / 通知界面 / 队列补位”；
`assembly_snapshot` 按段落拆渲染函数。

**A-15（中）`BaseAgent` 有 5 个重叠的 run 入口**（主代理读 `base_agent.h:80-160`）。
`runTurnAsync`（会话 + io + 附件）、`runOverMsgsTurnAsync`（消息列表 + 回调）、
`runSingleInputAsync`（单输入 + systemPrompt）、`runStreamTurnAsync`（消息 + 收集浅结果）、
`runInternalAsync`（合并 RunConfig + cleanupAfter）。建议合并成一个内核（`runTurn(RunRequest)`）
加 2–3 个薄包装，参数结构显式列出差异（会话 / io / 消息来源 / 回调 / cleanup）。

**A-16（中）`AgentHost` 双登记同一个根**（主代理读 `agent_host.h:60-115, 430-470`）。
`roots_`（`MountedRoot` 含 `shared_ptr<BaseAgent>`）与 `registry_`（`AgentNode` 也含
`shared_ptr<BaseAgent>`）两处强引用同一个对象，`unmountRoot` / `detachNodeForClose` 需要两边同步；
`agent_host.h:239` 附近还留着“已删除同步版本”的大段注释。建议只保留 `registry_` 一处所有权，
`roots_` 只记归属信息（id / owner / primary / subagentServerId），或反过来。

**A-17（高）同一创建者会话的后台任务共用固定存储根，并发时第二个被拒**（主代理读代码 + 实测）。
`async_work.cpp:563-600` 把 `spec.sessionStoreRoot` 定为 `{创建者会话目录}/agent`；
`agent_host.cpp:1202` 每次派生子代理都 `SessionClaims::claimStoreRoot`（`session_claims.cpp:50`），
而该登记按“存储根”为键独占。结果：同一会话同时提交两个 `async_run` 子代理任务时，第二个
在派生阶段被拒，报 `AgentHost: session store root already opened by another agent, refusing to spawn`
（本次分析中并发启动子代理时实际出现）。建议存储根按任务分开（`{creatorSession}/agent/{asyncId}`，
本来就是每任务一个 `session.db` 子目录），或占用判定改成“会话 id 级”而不是存储根级。

**A-18（中）`AsyncWorkEntry::internal` 是公开字段，展示代码与调度状态没有类型隔离**（T01 发现）。
`async_work.h` 的 `AsyncWorkEntry : AsyncWorkView` 带 `AsyncWorkInternal internal`（含 `spec`、
`onEvent` 回调、`waker` 等），`AsyncWorkManager::entryJson` / `listJson` 还会整条拷贝。
建议把内部条目只留在管理器内部表里，对外只发 `AsyncWorkView` 拷贝。

**A-19（中，待核实）头文件注释里已经写明的六处风险**（T01 §4）。
1. `config_static.h:95` 的 `getResultPath` 用目录名常量 `.agentxx` 拼相对路径，
   `training.h:129` 默认 `saveFilePath` 因此是相对路径且忽略 `dataDir`。
2. `AsyncWake`（`async_wake.h:31`）一个实例只有一只定时器和一对计数，两个等待方共用会互相取消。
3. `base/runtime_flags.h:16` 的 `devMode` 是非原子全局，启动后被多线程读写。
4. `IoThreadBound::assertIoThread`（`io_thread_bound.h:47`）在 Release 只记日志后继续运行；
   `LlmContext::messagesCount`（`llm_context.h:66`）明确允许任意线程读 `vector::size()`。
5. `SessionClaims` 只为 `sessionOccupancy_` 配锁（`session_claims.h:62-66`），`storeRoots_` 无锁。
6. `HostMessaging::mailboxes_` / `remoteAgents_`（`host_messaging.h:57-60`）无线程约定说明。
另：`share_store_offload.h` 的 `offloadShareStoreIfOversized` 在“没到阈值”和“存储写失败”都返回原文
且 `offloaded=false`，后者会让超长文本原样进上下文。

**A-20（中）头文件依赖面**：`context.h` 128 个包含者；`agent_host.h` 含 `plugin_manager.h` 与
`base_agent.h`（`event_bus`、`value_store`、`asio` 等），`agent_host.h` 426 行但只前向声明
`ControlPlane`。建议 `agent_host.h` 对 `PluginManager` 也改成前向声明 + 访问器（可用 PImpl 或
把 `pluginHost()` 定义放 cpp），把 `AgentHost` 的公开面压到容器职责。

**A-21（中）`SessionStore` 的写失败标记是整个库一份，不是每会话一份**（T02）。
`lastWriteError_` 只在 `dbs()` 成功打开连接时清空：会话 A 写失败后，会话 B 下一次成功写入还会
走到 `reportPersistFailure`，弹出“持久化降级”的提示。建议按会话记录最近写错误。

**A-22（中）`SessionStore` 每方法 `lock_guard + catchError` 样板约 30 处，只读路径每次新开连接**（T02）。
`loadSession` / `loadViewMessagesAfter` / `loadViewMessagesPage` / `readMetaValue` / `readSessionDirMeta` /
`searchSessions` 每次都新开一个 `SqliteDb`；`listSessions` / `listSessionsPage` / `searchSessions`
对每个会话目录各开一次连接，并在整个扫描期间持有 `mutex_`（其它线程的所有写操作被挡住）。
建议统一一个“打开 + 错误处理”包装；列表 / 搜索先在锁外拷目录快照、逐目录读取后再汇总。

**A-23（中）`ViewHistory` 析构时若不在 io 线程会直接丢弃待写项**（T02）。
`view_history.cpp` 析构里不在 io 线程时丢掉 `pendingViewOps_`（只打一条警告），退出时可能丢最后
几条展示历史；另外 `update()` 命中窗口外时直接同步调 hook，不走节流。建议析构前把待写项写入数据库
（随生命周期改造一起处理），并统一走同一个写入入口。

**A-24（中，待核实）`Session::persistNow` 与 `persistThrottled` 的触发条件不一致**（T02）。
`context.cpp` 里 `persistNow` 判“两个 hook 都没有才返回”，`persistThrottled` 只看 `hasSaveHook()`；
没有 llm 保存回调但挂了 view hooks 时，节流路径永远不刷历史。建议两处共用同一个“是否有待写内容”判断。

**A-25（中）`LlmContext` 兼做消息存储、id 映射、JSON 缓存与节流写盘**（T02）。
`llm_context.cpp:289` 的 `updateByIds` 对每个 id 线性查找（O(n·m)）；`jsonWithIds()` 每次重建、
没有缓存，与 `json()` / `jsonText()` 的缓存策略不一致；`replace()` 会重新分配全部 id，插件持有的
旧 id 失效。建议把 id 索引与 JSON 缓存拆成独立的小对象。

**A-26（中）`AgentRunner::run` 约 250 行把五件事放在一个函数**（T02）。
图执行、中断循环、子代理委派解析、HIL 请求、resume 都在 `agent_runner.cpp:49-305`；
`AGENTXX_NOINLINE` 的非协程包装（`agent_runner.h:19`）是为规避 MSVC+LTO 协程帧膨胀，
建议把这类编译器规避集中到 neograph 或独立小文件。

**A-27（低）`AsyncWorkService` 是 `AsyncWorkManager` 的 20 个一行转发**（T02）。
`async_work_service.cpp` 89 行，每个方法都是一行 `manager_->xxx(...)`。
建议确认调用方是否只需要一个入口；若没有独立语义，就删掉这层转发或让它只做生命周期（创建 / 停止）。

**A-28（中，待核实）`HostMessaging` 两个 map 无锁，A2A 轮询时间硬编码**（T02）。
`host_messaging.cpp:122` 的 `mailboxes_` / `remoteAgents_` 没有锁；A2A 轮询 60s 超时、500ms 间隔
写死在循环里，不受调用方超时控制，只在循环内查 cancelToken。建议把轮询参数收进配置，
并明确线程约定（或加锁 / 断言只在 io 线程访问）。

**A-29（低）写租约是进程级全局表，同进程重入靠引用计数**（T02）。
`writer_lease.cpp:201` 的匿名命名空间里有 `g_leaseMutex` + `g_leases`；同进程重入只加引用计数，
因此“一个会话目录一个写者”只在跨进程成立，进程内还要靠 `SessionClaims` 另兜一层；
每次 acquire/release 都走 `weakly_canonical`（io 线程上的文件系统调用）。

**A-30（低）`LocalHostRuntime` 四段重复的投递分支，`runMain` 约 150 行**（T02）。
`sendInput` / `cancel` / `selectModel` / `requestContextMessages` 都写了一遍“有 clientIO 就 post 到
clientExecutor 发 WireX，否则 post 到 agent io 走 submitLocalMessage”；可收成一个模板函数。

**A-31（低）`context.cpp` 一个文件实现三个类，两处提示词拼接重复**（T02）。
`context.cpp:505` 同时实现 `AgentContext` / `Session` / `SessionsManager`；
`buildSystemPromptStable` 与 `buildSystemPrompt` 的前半段循环重复（只差动态段）；
`AgentContext::getSession` 不判 `sessions` 是否为空，`getSessionAsync` 判了。

**A-32（低）`session_store_hooks.cpp` 在写库回调里顺带算自动标题并改展示状态**（T02）。
五个回调各自 `store->xxx(); reportPersistFailure(...)`，还在写入回调里算自动标题并改
`session->contextStats->title`。建议标题计算回到会话侧，回调只管写库与错误上报。

**A-33（低）`CodeAgent` 的两个 init 偏长，日志中间件顺带改会话状态**（T02）。
`code_agent.cpp:362` 的 `initMiddleware` 约 180 行、`initTools` 约 190 行；
`LogPrint` 中间件顺带改 `session->activity`；MCP 加载用 `concurrent_channel` 收齐完成信号，
lambda 捕获 `&tools` 依赖父协程帧存活。

**A-34（高）三个超长函数承担启动、轮次与子代理派生的整条流程**（T02-1）。
- `BaseAgent::init`（`base_agent.cpp:364-984`，约 620 行）用 `std::vector<InitStep>` 装 20 个 lambda，
  全部捕 `this` / `&tools` / `&config`，正向步骤与回滚逻辑分处两个列表；
- `BaseAgent::runTurnAsync`（`:1626-2218`，约 590 行）把会话绑定、总线与 `EventBridge`、
  附件准备、超长输入转存、轮末事件、指标统计放在一起；
- `AgentHost::spawnOneTask`（`agent_host.cpp:933-1565`，约 630 行）从配置派生写到子会话消息、
  HIL 应答器注册、运行与进度发布。
建议：`init` 按阶段拆成返回 `InitStep` 的私有方法（每步自带回滚）；`runTurnAsync` 拆
`prepareTurnMedia()` / `finishTurn()`；`spawnOneTask` 拆 `buildSubagentConfig()` /
`setupSubagentBusAndHil()` / `runSubagentOnce()`。另 `BaseAgent::initMiddleware`
（`base_agent.cpp:1361`，约 120 行）里权限策略 switch 与规则注册混写，可提成
`buildPermissionHandle(config)`。

**A-35（高）取消判定靠错误文案的子串匹配**（T02-2）。
`base_agent.cpp:2134`、`:2195` 用 `turnResult.errorMessage.find("Canceled") != npos` 决定
`turn.end` 的 reason 与 `KeyMetrics::TurnOutcome`；取消分支在 `base_agent.cpp:2061` 把错误信息写成
`"Canceled by user"`，错误与取消共用同一字段。任何含 "Canceled" 的真实错误（工具输出、provider
报错）都会被记成用户取消，改一句文案就会破坏统计。建议 `TurnResult` 加 `canceled` 字段，由取消
分支直接置位；`AgentRunner` 与 `spawnOneTask` 的取消结果同样用布尔位。

**A-36（中）`finishEntry` 约 270 行同时做调度收尾与结果投递**（T02-4）。
`async_work.cpp:1066-1336`：终态写入、唤醒等待者、投递事件中心值事件、按
`woken == 0 && !resultClaimed && !notifyDelivery.empty() && creator->eventHub` 四个条件决定是否
写进创建者会话、记指标、释放存储占用、触发 `onEvent`、`post` 回队列 `pump`、`pruneFinishedEntries`
都在一次调用里，且两次取锁。建议拆出 `AsyncWorkDelivery`（只回答“交等待方 / 写会话 / 只广播”）
与 `AsyncWorkScheduler::finish`（终态、名额归还、下一趟 `pump`、清理），锁只取一次。

**A-37（中）队列并发额度取的是候选条目自己的上限**（T02-5）。
`async_work.cpp:754` 的 `pump` 里 `quota = max(1, entry.internal.maxConcurrent)`，与
`runningPerQueue_[queueKey]` 比较；而 `queueKey` 默认是 `creatorAgentId`（`:538`），同一队列可以
混入上限不同的任务，准入结果取决于遍历顺序。建议把额度记在队列上（提交时确定，冲突则拒绝或
取所有上限的最小值），`pump` 只读队列自己的额度。

**A-38（中）共享基础设施注入分散在四处，`createAgent` 还会重建事件总线**（T02-7）。
`agent_host.cpp:285`（`create`）、`:474`（`injectShared`）、`:636`（`createAgent`）、`:1146`
（`spawnOneTask`）分别给 `threadPool/host/modelRegistry/pluginManager/store/eventHub` 赋值；
`createAgent` 在 `:649-652` 把 `agentContext->bus` 整个换掉，依据只有注释里的“此刻还没有任何订阅”，
会丢掉旧总线上的服务与订阅。建议集中成一个 `attachHost(host)` 入口，`ioCtx` 与总线在构造时传给
`BaseAgent`，不允许事后替换；`AgentHost` 的工厂部分（`createAgentInstance` / `makeSubagentConfig` /
`nextAgentId`）拆成 `SubagentFactory`，容器只留登记、端点与控制面。

**A-39（中）子代理配置派生另写一套字符串解析**（T02-8）。
`agent_host.cpp:39` 的 `applyAsyncWorkOverrides`（约 120 行）与 `:88-148` 的 MCP 命名空间推导，
重新实现 `plugin.mount` 的 `mode: all|listed|none` 与 `mcp` 的 `namespace=url` 语义；同一套规则
在 yaml 加载侧还有一份，且 `spec.plugins` / `spec.mcpServers` 没有 schema 校验。建议把
“配置片段 → `AgentConfig`”抽成公共函数，yaml 与任务派生都调它，任务侧只做追加/合并。

**A-40（中）父子关系与事件名用字面量硬编码**（T02-11）。
`agent_host.cpp:1226-1228` 的 `parentAgentId` 在 `spec` 或 `creatorAgentId` 为空时填死值 `"root"`，
而 `mountRoot` 给自动 id 的根是 `ext:<owner>:<n>`（`:566`），这类根派生的子代理会挂到不存在的父上，
`destroyAgentAsync`（`:1727`）与 `unmountRoot` 的递归都扫不到；`:1637` 又把默认事件名
`"agentxx.agent.async.done"` 写成字面量（`async_work.cpp:82` 已有
`events::naming::kAgentAsyncDoneEvent`）。建议拿不到父 id 就不登记父子关系或退回容器根 id；
事件名引用同一常量。

**A-41（低）同一件事发两套事件，字段还不一致**（T02-12）。
轮次开始/结束各发一份值事件（`agentxx.agent.event.turn.start` / `turn.end`，
`base_agent.cpp:1680-1705`、`:2128-2160`）和一份总线类型化事件（`Topic::AgentTurnStart` /
`AgentTurnEnd`），判断条件分别是 `eventHub->wants()` 与 `bus->hasListeners<>()`；值事件带
`durationMs` / `reason`，总线事件只有 `hasError` / `errorMessage`。建议字段由同一函数生成，
并在文档写清两类事件的分工，或只保留一条。

**A-42（中）后台任务的结果投递依赖创建者上下文仍然活着**（T02-13）。
`async_work.cpp:1212`、`:1245` 的广播与会话投递都要求 `creatorCtx.lock()` 成功；创建者销毁后
结果既广播不出去也进不了会话（只留一条警告），而 `submit` 已经保存了 `baseConfig` 快照，
“创建者销毁也能跑”是既定目标。建议把结果广播挂到容器级（`hostBus` 或容器持有的事件中心），
只有“进会话”这一步依赖创建者。

**A-43（中）协程函数的存活靠调用方隐式持有强引用**（T02-14）。
`async_work.cpp:1653` 的 `WaiterGuard{this, ...}` 存裸 `this`；`agent_host.cpp:1655` 起
`spawnBatch` 的 detached 子协程捕 `this`；`async_work.cpp:331` 的 `runToolWork` 把工具协程
detached 后自己可能先退出。建议等待/运行接口改为接收 `std::shared_ptr` 自身
（`shared_from_this()`），`WaiterGuard` 存 `shared_ptr`。

**A-44（中）`runInternalAsync` 用空 `catch (...)` 吞掉全部异常**（T02-15）。
`base_agent.cpp:2395` 的 `wrappedCb` 里流式回调的解析代码被 `catch (...) {}` 包住，取消与中断
异常也一并被吞，违反“协程里不要用 `catch (...)` 忽略取消与中断”的约定，出错时既无日志也无传播，
模型输出被静默截断。建议改用 `util::catchError` 并记日志，只吞解析类异常。

**A-45（中，待核实）`SessionEventTarget` 的投递重试可能反复自我投递**（T02 §4）。
`session_event_target.cpp:77-96`：不在 `session->isIoThread()` 时 `asio::post` 回 `host->ioCtx()`
再重试，重试仍不在该线程就继续 post，且每次都返回 `DeliverResult::Queued`；子代理会话的 io 线程
绑定为调用方线程（`base_agent.cpp:1636`），与容器 io 线程不同。建议记录重试次数，或直接投到
该会话绑定的执行器。

**A-46（中，待核实）`spawnBatch` 的 detached 协程并发写同一个 `results` 向量**（T02 §4）。
`agent_host.cpp:1655` 起多个 detached 协程按下标写 `results`；若执行器来自线程池，按 C++ 内存模型
这是数据竞争。建议由 `spawnBatch` 所在线程汇总各协程结果，或加互斥。

**A-47（低）`SpawnCleanup` 是空壳，注释还写着“统一处理回收”**（T02 §4）。
`agent_host.cpp:1235-1245` 的结构体析构只有 `(void)`，实际回收在函数末尾调 `destroyAgentAsync`；
`:1537` 的注释与代码不符。建议删掉空壳与过时注释。

**A-48（低）会话 id 命名有两处独立生成，其中一处用函数级 static 计数器**（T02 §3、§4）。
`agent_host.cpp:1220` 生成 `subagent_{name}_{agentId}_{seq}`，`base_agent.cpp:2463` 生成
`subagent_{ts}_{seq}`（用函数级 `static std::atomic<uint64_t> runStreamSeq`，只在进程内唯一）；
两者混入同一存储根会撞名。建议收进一个 `makeSessionId(kind)`。

**A-49（中）`AsyncWorkManager` 一个类兼五种职责**（T02 §3）。
队列调度、超时与取消控制、等待登记、结果投递、JSON 视图（`entryJson` / `listJson`）都在一类；
JSON 视图只有查询工具用。建议 JSON 视图挪到工具层，投递挪到单独对象。

**A-50（低）其他待核实项**（T02 §4）：
- `base_agent.cpp:1085` 的 `verifyStartupAssembly` 在会话根目录真实创建并删除 `.write_probe`，
  同一目录有别的进程时可能互相干扰；
- `base_agent.cpp:2331` 的 `shutdownAsync` 第 ④ 步把会话写盘投到 `pluginManager->ioExecutor()`，
  与“会话状态只在 agent io 线程访问”的约定在子代理跨线程时不能同时成立；
- `async_work.cpp:511` 的 `submit` 先自增 `seq_` 再取锁，`claim` 失败提前返回时序号已消耗
  （无害，但 `async-<n>` 序号不再连续）。

## 3. 会话端点与 IO 层（T04 / T05 的一部分）

### 3.1 现状

- 头文件与实现：`agent/lib/include/agentxx/agent/io/`（25 文件 5326 行，实为 24 + wire）、
  `src/agent/io/`（18 文件 7773 行）；最大的两个文件是 `host_endpoint.cpp` 2217 行、
  `session_endpoint.cpp` 2012 行；类型中心是 `host_endpoint.h` 1045 行。
- 三层责任：`HostEndpoint`（连接表、关注集合、广播订阅、路由、出站分发、会话事件观察者）→
  `AgentEndpoint`（每个根：会话运行时表、模型清单、权限状态、host tool）→ `SessionRuntime`
  （每会话：收件箱、驱动循环、增量重放、历史同步、中断、输入记录、直接服务）。
- S6 已把 `SessionInbox`、`DeltaReplayBuffer`、`InterruptBroker`、`InputLedger`、`GraceTimer`、
  `SyncBuilder`、`ViewReplica` 拆成独立类（各 40–280 行实现），`SessionRuntime` 只保留流程组织。
- T04 组（25 文件 / 9555 行）逐行通读完成：传输四种实现（进程内 channel / WS / server 侧 WsClient /
  stdio JSONL）；协议 v6 共 44 种消息（`wire_messages.h` 910 行，`wire_protocol.h` 1134 行），
  JSON 互转实现在 `agent/lib/src/agent/wire_protocol.cpp`（不在本组清单内，由 T09 组读）。
  子代理报告在临时目录 `review/T04_agent_io_core.md`。
- 主代理已读 `host_endpoint.h`（第 40–940 行类声明）与 `session_endpoint.cpp` 的
  `handleUserInput` / `submitUserInput` / `selectModel` / `handleSelectModel` /
  `respondInterrupt` / `contextMessages` 段。

### 3.2 问题清单

**B-1（中）`SessionRuntime::Config` 与 `EndpointConfig` 六个字段逐项重复**（主代理读头文件）。
`host_endpoint.h:81` 的 `EndpointConfig` 定义了 `interruptTimeout` / `stopWhenAllClientsDisconnected` /
`gracePeriod` / `deltaBufferCap` / `initialSyncTailCount` / `collectWindow`，
`host_endpoint.h:148-157` 的 `SessionRuntime::Config` 又把同样六项抄一遍（构造时由端点值填充）。
建议 `SessionRuntime` 直接持有 `EndpointConfig`（或共享一个小结构），少一份对齐工作。

**B-2（中）直接服务 API 借“空 sender”复用线协议处理函数**（主代理读 `session_endpoint.cpp:1011`；T04-4 补充：本地号 `(1<<62) | n` 塞进 `WireUserInput::reqId`）。
`submitUserInput` 构造一个 `WireUserInput` 后调用 `handleUserInput(nullptr, input, ticket.id)`，
应答经 `LocalReplyTicket` 通道（`openLocalReply` / `waitLocalReply`）返回；`replyUserInput` 等
多处要辨认 sender 是否为空（本地等待项与远端 `WireReply` 两条出口）。
这样“控制面直调”和“远程连接调用”的语义揉在同一个函数里，读一个 handle 函数要同时考虑两种应答路径。
建议引入显式的 `Requester`（本地 / 远端两种实现，提供 `reply(ServiceResult)`），把“sender 可为空”
从所有 handler 签名里拿掉。

**B-3（中）`AgentEndpoint` 一身兼五职**（主代理读 `host_endpoint.h:544-740`）。
它同时做：会话运行时表（`getOrCreateSession` / `findSession` / `shutdown`）、模型清单与模型配置
（`modelListSnapshot` / `addModel` / `removeModel` / `handleModelAdd` / `handleModelRemove`）、
权限状态（`permissionStateSnapshot` / `hasPermissionMiddleware` / `handlePermissionSet`）、
host tool（`callHostToolAsync` / `addHostTools` / `removeHostTools` / `handleHostToolReply` /
`pendingHostToolCalls_`）、以及 agent 级协议请求（9 个 `handle*`）。字段里还带
`uplinkWarnAt_` 冷却表。建议按“会话目录 / 模型与权限状态 / host tool 桥”拆成三个协作对象，
`AgentEndpoint` 只留会话表与路由；`handle*` 统一走 B-2 的 Requester。

**B-4（中）`HostEndpoint` 把连接表、关注集合、广播订阅、观察者、出站分发混在一起**
（主代理读 `host_endpoint.h:744-940`）。`ConnectionState` 同时放 transport / role / capabilities /
handshaken / interruptTimeout / deltaBufferCap / `focus` / `broadcastWatch` / `hostTools`；
`HostEndpoint` 还实现 `publishSession` / `publishAgent` / `publishHost`、`focusSession` /
`unfocusSession`、`addSessionEventObserver`。建议拆：`ConnectionTable`（连接 + 能力 + 参数）、
`FocusTable`（关注集合）、`BroadcastRegistry`（订阅状态）、`SessionEventFanout`（观察者与推送），
`HostEndpoint` 只做生命周期与路由。

**B-5（中）协议字段三处并存：struct、手写 JSON 编解码、schema 生成物**（机械统计）。
`wire_messages.h`（910 行，几十个 `Wire*` 结构）描述内存形态，`wire_protocol.h`（1134 行）描述
消息类型常量与 `WireMessage` 变体，`wire_protocol.cpp`（1175 行）手写各类型的 `toJson` / `fromJson`；
另有 `agent/schema/wire-schema.json`（1032 行）与 `docs/zh-cn/design/wire-protocol-fields.md` 生成物
（`wire_schema` 测试校验新鲜度）。加一个字段要改四处（结构、两处编解码、schema 定义）且靠测试兜。
建议把字段表抽成一份可读的定义（如宏表或小型 schema 描述），用同一份生成 struct 字段映射、
JSON 编解码与 schema 输出，或者至少生成 `toJson`/`fromJson` 的样板。

**B-6（低）会话入站校验与转发函数偏长**（§1.3 与 summary；T04-8）。
`SessionRuntime::handleUserInput` 223 行（`session_endpoint.cpp:779` 起：状态检查、投递模式校验、
附件数量 / 大小 / 类型检查、collect 合并、队列写入、应答），`sendFocusState` 174 行、
`SessionRuntime::run` 163 行、`HostEndpoint::dispatchMessage` 111 行。建议按“校验 → 受理 → 入队 →
应答”拆小函数（校验器可按附件单列）。

**B-7（低）`InterruptBroker` / `GraceTimer` / `InputLedger` 等的接口约定**：
`interrupt_broker.h:128` 的 `InterruptBroker` 以 `Port`（4 个函数对象）回调外部；
`session_inbox.h:221` 的 `SessionInboxHost` 由 `SessionRuntime` 实现（8 个回调）。
这层已比原先清晰；可继续把 `SessionRuntime` 中转发给这些子对象的 20 多个成员按子对象分组，
或在 `SessionRuntime` 内用 `SessionInbox inbox_; DeltaReplayBuffer replay_; InterruptBroker interrupts_;`
显式分区（`host_endpoint.h` 私有段目前是平铺成员）。

**B-8（高）host tool 调用号在每个 agent 各自分配，回话却转给所有 agent**（T04-1）。
`host_endpoint.cpp:1095` 的 `AgentEndpoint::callHostToolAsync` 用各自的 `nextHostToolCallId_`
（`host_endpoint.h:733`）从 1 开始编号、挂起表 `pendingHostToolCalls_` 也是每个 agent 一张；
客户端的 `WireReply` 只带 reqId，`HostEndpoint::handleHostToolReply`（`host_endpoint.cpp:1914`）
把回话逐个转给所有 agent 的 `handleHostToolReply`，各自按 reqId 查表。两个根同时在等同一序号时，
先到的回话会同时满足两边（错根、错名字、错数据）。
建议：调用号由 `HostEndpoint` 统一分配，或回话里带 agentId/名字并在查表前比对挂起项记录的名字；
“发给所有 agent”的转发改成按连接或按 agent 定位。

**B-9（高，待核实授权链）`handleListDir` 可以列举服务端任意目录**（T04-2）。
`session_endpoint.cpp:1402` 的 `SessionRuntime::handleListDir` 直接对 `req.path` 做
`std::filesystem::canonical` 与 `directory_iterator`，只跳过点开头的项、按扩展名过滤媒体类型，
没有任何根目录限制或授权检查；入口 `host_endpoint.cpp:987` 的 `routeSessionMessage` 对任何
已握手连接开放。远程连接可浏览 agent 进程所在机器的目录结构（含路径与大小）。
建议：限制在会话 workDir 或配置给出的白名单根之下，越界拒绝；或接入权限中间件的路径复核。

**B-10（中）会话运行时停止后仍留在 `sessions_` 表里**（T04-3）。
`sessions_` 只在 `AgentEndpoint::shutdown()` 整体清空（`host_endpoint.cpp:278`）；单会话停止
（`shutdownSession` `:2152` / `stopSessions` `:2160`）只调 `rt->stop()`，条目不删，
`getOrCreateSession`（`:219`）之后还会返回这个已停止的运行时；再次关注同一 sessionId，
`handleUserInput` 一律回 `ServerStopped`。另外被关注过的会话运行时会一直留到端点销毁。
建议：运行时加“已停止”标记，`getOrCreateSession` 遇到已停止条目就删掉重建；会话关闭/删除时
主动移除条目。

**B-11（中）压缩应答按队列顺序配对，发布失败路径却按 reqId 查**（T04-5）。
`session_endpoint.cpp:1254` 的 `publishCompactRequest` 在 `EventCompactContextDone` 里只带
`sessionId` 与 `ok`，应答靠 `interruptBroker_.popCompactAck()` 从队首取；`stopImpl` 里
`takeAllCompactAcks`；而发布失败路径（`:1296` 附近）按 reqId 调 `takeCompactAck(reqId)`。
两套配对方式并存：同一会话两次压缩并发时完成事件可能配给另一条请求。
建议：完成事件带上请求号，挂起项改成按号的 map，去掉队首取项。

**B-12（中）展示历史增量有两个生成点，出错提示绕过正常发布**（T04-6）。
`session_endpoint.cpp:1809` 的 `run()` 在出错时直接 `appendViewMessage` 造一条 Tip、
手工组 `WireDelta`（`Type::InsertMessage`）并自己 `nextDeltaSeq()`，再 `publishFromSession` +
`flushViewMessages`；正常增量由 BaseAgent 侧生成，与“会话是 LLM 上下文的唯一权威”约定冲突。
建议：把“追加提示消息并广播”提成 BaseAgent（或会话）上的方法，运行时只调用。

**B-13（低）未完成的分支与空实现**（T04-7）。
`host_endpoint.cpp:197` 的 `setAgent(nullptr)` 卸载分支算出 bus 后立刻 `(void)bus;`，只把
`busSubscribed_ = false`，`pluginSubId_` / `hostSubId_` / `fullAuthSubId_` 都没退订；
`host_endpoint.cpp:772` 有体为空的 `if`（同名重复注册的 `handleHostToolRegister` 分支）；
`:1071` 的 `addHostTools` / `removeHostTools` 只有注释；`session_endpoint.cpp:87` 的
`SessionIOAdapter::getInput` 恒返回 `std::nullopt`。建议卸载路径在清空 `agent_` 之前真正退订
（或删除该分支并收窄接口），空函数与空 `if` 删掉。

**B-14（中）消息分发靠三处按类型分支，新增消息类型不会编译报错**（T04-8）。
`host_endpoint.cpp:1659` 的 `dispatchMessage` 用两条长 `if constexpr` 链分到 agent 级或会话级，
`routeSessionMessage`（`:987`）再分一次，最后到各 `handleXxx`；漏改只走“忽略意外消息”日志。
建议：给消息类型加“消息 → 级别 → 处理函数”的表（或给类型加 trait），配 `static_assert` 检查
覆盖全部 variant 成员；`handleUserInput`（约 230 行）/ `sendFocusState`（约 170 行）按校验、
策略选择、发送拆开。

**B-15（低）输入校验写了两份**（T04-9）。
`session_endpoint.cpp:779` 的 `handleUserInput` 与 `user_input_json.h` 的 `parseUserInputJson`
系列各自判内容非空、`kMaxAttachmentsPerMessage`、`maxBytesForMediaType`，拒绝原因分类与文案
已不完全一样。建议上限与判定收进同一个函数/常量组，两条入口都调它。

**B-16（低）后台任务状态靠每秒轮询推送**（T04-10）。
`session_endpoint.cpp:1576` 的 `scheduleAsyncWorksStatsPush` 先等 100 ms 合并、只要还有 running
任务就每秒重推（`:1599` 的 `hasActiveAsyncWorks` 每次 `host->asyncWork().listJson(...)`
全量序列化）。建议改为订阅后台任务状态变化事件（有变化才推），判断有没有任务改成查询计数。

**B-17（低）agent 级广播不做连接筛选**（T04-11）。
`host_endpoint.cpp:1541` 的 `publishAgent` 里 `(void)agentId;` 直接把带 agentId 的 agent 级消息
（模型表、权限状态、会话标题）统一走 `publishHost` 发给所有已握手连接，客户端自己按 agentId
过滤。建议按关注关系筛选（`focusesAnySessionOf` 已有现成判断），或把“agent 级广播”与
“全局广播”分成两个函数。

**B-18（低）连接表用 `operator[]` 访问会插入默认状态**（T04-12）。
`host_endpoint.cpp:795` 的 `ep->connections_[sender].hostTools[agentId_]` 用 `operator[]` 取
`std::map`；键不在表里时插入一条默认 `ConnectionState`（`role = ClientRole::Ui`、未握手、
transport 为空）。当前 `dispatchMessage` 先查表所以触发不了。建议改 `find` 加判空。

### 3.3 重构建议（T04 §3）

- `host_endpoint.h` 一个头里放了 `SessionIOAdapter` / `SessionRuntime` / `AgentEndpoint` /
  `HostEndpoint` 四套类型：拆成三个头，`SessionRuntime` 只留声明，内部协作件（`inbox_`、
  `interruptBroker_`、`deltaBuffer_`、`graceTimer_`、`ledger_`）改成成员对象而非散落字段。
- `SessionRuntime` 约 40 个私有方法和十几项状态，可按块分成：输入受理（校验 + 队列 + 持久化）、
  同步与推送（`sendFocusState` / `sendContextStats` / 模型 / 后台任务）、直接调用面
  （`localReplies_` / `turnWaiters_` / `lastTurnResult_`）；运行时本身只保留驱动循环。
- 消息分发改成表驱动（B-14），两条 `if constexpr` 链合成一条，agent 级与会话级各一张函数表。
- `HostEndpoint::create` 通过 `registry->setDeclareCallback` 往广播注册表里装回调，注册表只有
  一个回调位；同进程出现第二个 `HostEndpoint` 会静默顶掉前一个。建议改成可注册多个监听者。
- `AgentEndpoint::permissionMiddleware()` 每次都遍历中间件列并 `dynamic_cast`，而它被
  `hasPermissionMiddleware` / `permissionStateSnapshot` / `sendAgentState` 反复调用；
  可在 `setAgent` 时缓存一次。
- `makeWireContextStats` 的 `ctx` 与 `sessionId` 参数已被忽略，只是转调 `toWireContextStats`，
  删掉这层包装，少一个误导性签名。
- `queueUpdateSnapshot` / `sendMessageQueueUpdate` / `queueSnapshot` 三处都在拼同一份队列快照，
  合成一处生成、外层只决定发还是放进同步载荷。
- `HostEndpoint::dispatchMessage` 里用 `std::forward<T>(m)` 把消息移走后又包成 `WireMessage`，
  改成明确 `std::move` 到局部变量再转交。

### 3.4 疑似缺陷与风险（T04 §4）

- `handleSessionFocus`（`host_endpoint.cpp:1865`）先 `focusSession` 再 `getOrCreateSession`；
  后者返回空时只回失败，关注记录留在连接 `focus` 集合里（触发条件窄，待核实）。
- `handleHello` 不检查连接是否已经握手；重复 `hello` 会重发 ack 并再次发布 `server_plugins` /
  `client_attached` 事件。
- `serveTransport`（`host_endpoint.cpp:1400`）在“输入结束但传输还能发送”时每 50 ms 轮询一次
  `recv()`；只写不读的客户端会长期占一个协程与定时器、留在连接表里。
- `~HostEndpoint` 调 `shutdownSessionsAndDrain`（`host_endpoint.cpp:2123`），在自己的线程
  `poll_one()` 自己的 io_context，再靠 `hasRunningSessions()`（读 `running_` 原子量）判断能否退出；
  析构不在 io 线程执行时与 io 线程并发操作同一个 io_context（待核实）。
- `SessionRuntime::waitTurnResult`（`session_endpoint.cpp:1039`）把 `startTimeMs == 0` 当成任何
  等待者都能拿，后来的等待者会立刻返回上一轮的结果。
- `SessionRuntime::stop()` 用 `asio::dispatch` 并强引用自身；io_context 不再推进时任务只是入队，
  `~SessionRuntime` 里的 `assert(!running_)` 会命中（Release 只打错误日志）。
- `handleBroadcastWatch`（`host_endpoint.cpp:1943`）与 `handleBroadcastDeclared` 把 `transport`
  强引用存进插件侧的广播注册表；退订只靠断开连接时的 `dropBroadcastWatch`，订阅 token 失效时
  这个强引用会把传输对象留住（待核实）。
- 按名字增长的 map 都没有上限清理：`AgentEndpoint::uplinkWarnAt_`（`host_endpoint.h:723`）、
  `SessionRuntime::localReplies_`（靠 `failAllLocalReplies` 兜底）。
- `handleUserInput` 的 collect 路径把 sender/reqId 存进合并项，`stopImpl` 只
  `clearCollectEntries()`；停在合并窗口里的输入被丢弃时不会给发起方应答（待核实）。
- `publishSession` 对每条消息、每个关注该会话的连接各 `send` 一次，`WireMessage` 按值拷贝。

### 3.5 与其他模块的耦合（T04 §5）

- `SessionRuntime::run()` 调 `agent->runTurnAsync(...)`、`selectModel`、`getCurrentModelName`、
  `buildSystemPrompt`；`SessionIOAdapter` 是交给 `BaseAgent` 的 io 口。
- `HostEndpoint::create` 取 `host->ioCtx()`、`host->pluginHost()`（广播注册表 + `setDeclareCallback`）、
  `host->hostBus()`、`host->findRoot`；`onRootMounted` / `onRootUnmounted` 由 `AgentHost` 调用。
- 控制面：`local_host_runtime.cpp:260` 调 `endpoint_->shutdownSession`；控制命令经直接调用接口与
  `addSessionEventObserver`（`host_endpoint.cpp:1368`）拿会话推送。
- 权限与工具：`AgentEndpoint` 用 `dynamic_cast` 找 `PermissionMiddlewareHandle`；`tools::HostTool`
  反向调 `callHostToolAsync`；注册与注销动 `agentContext->toolRegistry`。
- 事件中心：订阅 `Topic::PermissionFullAuth`、`Topic::SummarizationCompactDone`，发布
  `Topic::HostClientAttached`、`HostServerPlugins`、`SummarizationCompact`，并按 `plugin.` 与
  `agentxx.agent.host.` 两个前缀订阅后转成 `WirePluginData`。
- `WireListDir` 还被 `agent/lib/src/ffi/ffi_ops.cpp:501` 使用，改结构会影响 FFI 侧。
- `wire_messages.h` / `wire_protocol.h`（合计 2044 行）被 `embedded_client_agent_io.h`、
  `plugin_channel_agent_io.h`、`agent_server.h` 直接包含，客户端每个编译单元都会编到。

## 4. 流事件桥与中间件（T05）

### 4.1 现状

- T05 组（35 文件 / 10332 行）逐行通读完成（报告在临时目录 `review/T05_io_rest_middlewares.md`）。
- 三块内容：`stream/event_bridge.{h,cpp}`（展示事件翻译，展示历史唯一写者）；`middlewares/`
  框架（`middleware.h` 的类型化图数据键与 `MiddlewareContext`、`middleware_handle.h`、
  `middleware_chain.h`）与 5 个具体中间件（permission、memory_file、skill、subagent_manager、
  summarization）；`agent/io/` 剩余实现（`AgentIOBase`、`AgentServer`、WS / JSONL / 进程内 /
  插件通道传输、`SessionInbox`、`InputLedger`、`InterruptBroker`、`ViewReplica`、
  `DeltaReplayBuffer`、`sync_builder`、`context_stats_wire`、`user_input_json`）。
- 数据流：客户端命令 → transport → `AgentIOBase` 分发 → 会话执行 → `EventBridge` 写展示
  历史并发布 delta → `DeltaReplayBuffer` 保存供重连重放 → 客户端 `ViewReplica` 按 op 更新；
  中间件挂在 model call 开始/结束回调上。

### 4.2 问题清单

**C-1（高）自动与手动压缩各写一套流程，规则已经开始分叉**（T05-1）。
`summarization.cpp:817` 的 `onModelcallRunFunc` 与 `:1196` 的 `compactSessionContext` 都做
确定性压缩、`summarizeViaPoint`、拼提示消息、`hardTruncate` 回退、写回会话、改 token 图数据、
`markDirty`、记埋点、更新提示消息，约 150 行重复；自动路径用 `countTokensViaPoint` 判压缩后是否
仍超 95%，手动路径（`:1315`）直接用 `countTokens`；冷却计数与 `compacted` 只在自动路径存在。
建议：抽一个 `runCompaction(sessionId, mode)`，两条路径只保留触发条件与提示消息的差别。

**C-2（中）Summarization 文件 1432 行，单分支超 300 行，截断循环 O(n²)**（T05-2）。
`summarization.cpp` 一个类同时做 token 估算、噪音清理、工具调用去重与折叠、按预算切分、
LLM 子代理调用（直派与总线两条路径）、会话写回、提示消息、埋点；`hardTruncate`（`:752`）
在循环里反复对 `out` 做全量 `countTokens`（每次重建消息向量）。建议：拆出无状态策略函数
（清理 / 折叠 / 切分 / 截断）与一个负责写回、提示消息、埋点的 runner；循环前缓存每条消息
的 token 数。

**C-3（高）`SessionInbox` 合并输入写数据库时丢字段，两套待处理输入结构并存**（T05-3）。
`session_inbox.cpp:176` 的 `flushCollectWindow` 合并多条输入时先 move 出 pending 再逐条应答，
`:208` 的 `persistInputAdmitted` 传入手写的 `MessageQueueItem`，只填 id/text/delivery，
model 与 attachments 为空；同时 `PendingInputQueue` 与 `SessionInbox` 是两套待处理输入表示。
重启经 `InputLedger` 恢复后，合并输入的模型选择与附件会丢。建议统一为一个待处理输入类型，
写数据库直接复制队列项完整字段，删掉 `PendingInputQueue`。

**C-4（高）传输发送满时静默丢消息，超大 delta 不进重放缓冲**（T05-4）。
`ws_io_transport.cpp:60` 的 `writeQueue_->try_send` 失败分支为空；`channel_io_transport.cpp:41`
的 `try_send` 返回值未用；`delta_replay_buffer.cpp:11` 的 `push` 对超过 64KiB 的消息
（`kDeltaBufferMaxMsgBytes`）不写入缓冲。网络慢时 delta 丢失没有日志或重试；重连按 since 重放时
可能缺那条大消息，而客户端未必会触发全量同步（待核实 `lastViewSeq` 用法）。建议：发送失败
向上层返错或形成背压；重放缓冲对超大项单独记 seq，让 `since()` 返回空以触发全量同步。

**C-5（中）界面统计固定多取再挑，任务表缺少排序和过滤**（T05-5）。
`context_stats_wire.cpp:50` 的 `asyncWorkItemsOf` 先取 100 条再挑 10 条（`:121` 的 `listJson`
只按 asyncId 字典序），后台任务超过 100 个时会漏掉最近任务；`event_bridge.cpp:951` 的
`pushTpsIfDue` 每个流式会话每秒发送一次整份统计，每次走一遍这个查询。建议任务表提供按时间倒序、
按会话过滤和分页；TPS 推送不要每秒重建整份上下文统计。

**C-6（中）`EventBridge` 一个类兼展示历史写入与发布，状态机过大**（T05-6）。
`event_bridge.cpp:435` 的 `handleChannelWrite` 处理 messages / message_tip 两个通道、
assistant / tool 两种角色、三种对账分支，内含 `mergeMetaInto`、`reconcileSegment` 两个 lambda；
`publishModelToken`（`:989`）与 `publishError`（`:1025`）结构相同仅 topic 不同，每个 token 都可能
起一个协程；`countTokens` 自己分三步估算，与 Summarization 各写一份；头文件约 15 个状态成员、
20 个私有方法。建议拆出步骤行跟踪、工具行映射、TPS 统计、发布器四个小对象；TPS 推送改为定时器
加有界队列，批量发 token；token 估算统一走 `TokenEstimator`。

**C-7（中）中间件图数据值类型分派手写三处，状态保存没有实现**（T05-7）。
支持的类型在 `middleware.h` 的 `jsonToValue`、`middleware.cpp` 的 `anyToJson`、`ensureAnyType`
三处各列一遍（含 `neograph::ChatMessage` 向量经 dump/parse 的来回转换）；`middleware_handle.h:197`
的 `saveStateItem` 为空实现且无调用者，`:217` 的 `loadStateItem` 也没有存储，offload 时直接
erase 数据（`:214` 注释自认没有磁盘存储）。新增一种图数据值类型要改三处且编译器不报遗漏。
建议：用按 typeid 注册的转换表统一三处；状态保存要么实现持久化，要么删掉接口并注明只存在内存。

**C-8（中）权限中间件职责集中，已批准目标集合无上限**（T05-8）。
`permission.h:198` / `:219` / `:282` 与 `permission.cpp:385` / `:457`：`PermissionMiddlewareHandle`
同时做规则判定、配置拒绝、工具权限声明、已批准目标复验（`approvedTargets_` 键为
toolName + `\x1f` + toolCallId，只写入与查询，没有删除或容量限制）、完全授权状态、每会话隔离、
权限询问；`noRuleOperator` 三态判定在 `checkTargetPermission` 与 `explainTarget` 各写一遍；
`setFullAuthorized` 每次变化起 detached 协程发事件；查询路径用 `const_cast` 调非 const 方法。
建议：拆成规则策略、批准记录（带容量与过期）、权限询问三个对象；判定与解释共用返回
`{action, matchedRule}` 的函数；授权事件由会话/agent 的 taskScope 管理。

**C-9（中）总线订阅与服务的清理依赖弱引用仍有效**（T05-9）。
`summarization.cpp:1396` / `:1419` 与 `subagent_manager.cpp` 把 `weak_ptr<EventBus>` 存到
`registeredBus_`，析构时只有 `lock()` 成功才退订；总线先销毁时不会调用 `unregisterFromBus()`；
多处订阅回调直接捕获裸 `this`。建议注册时保存可主动取消的句柄（订阅 id、服务名），析构按句柄
取消；回调改捕 `weak_ptr` 或经代理转发。

**C-10（中）权限与中断的返回结构、取消语义不统一**（T05-10）。
`agent_io.cpp:196` / `:243` 与 `interrupt_broker.cpp:137`（`failAllPending`）：权限结果约定
`{"values":{...}}` 并解析 decision / remember / fullAuth；中断用魔术键 `"__Canceled__"`；
`failAllPending` 给等待方送 `Json::array()`；权限处理器抛 `CancelledException`，中断处理器返回
`handled=false`。同一类取消在三条路径有三种表示。建议定义一组共用应答结构
（status = ok / canceled / failed + values），`agent_io.cpp` 与客户端共用一套解析函数。

**C-11（中）Skill 中间件在 io 协程里同步读盘与解析，目录扫描无早停**（T05-11）。
`skill.cpp:61` 的 `readSkillFile` 用 `std::ifstream` 同步读文件并同步 `YAML::Load`；
`:139` 的 `scanSkillsAsync` 对每个目录全量比较 mtime / size，不利用目录级 mtime 提前结束；
`:323` 的 `buildSectionAsync` 把 name / description 直接拼进系统提示词。建议：扫描与解析移到
后台执行，先比较目录 mtime；合并 changed 判定；对名字和描述做 Markdown 转义或长度限制。

**C-12（中）`InputLedger` 恢复路径提前返回，已准入集合不清空**（T05-12）。
`input_ledger.cpp:83` 的 `loadPending` 在存储为空或没有记录时提前返回，跳过 `:139` 的
`locallyAdmitted_.clear()`，多次恢复后集合只增不减。建议用作用域清理或调整顺序。

**C-13（低）刷新统计是全局计数，埋点归属会落到错误的会话**（T05-13）。
`prompt_source_refresh.cpp:34` / `:37`：每次模型调用开始都 `ensureFresh`，然后
`takeRefreshStats()` 取走全注册表的累计统计并记到当前会话埋点；两个会话并发时后者可能取到零或
取走前一个会话的统计。建议 `ensureFresh` 返回本次调用的统计，或按 sessionId 分开存放。

### 4.3 重构建议（T05 §3）

- 压缩：清理、去重、折叠、切分、硬截断做成无状态纯函数（单独文件与单测），会话写回、提示消息和
  埋点集中到一个 runner，自动与手动只决定模式和触发条件。
- `EventBridge`：拆出步骤行跟踪、工具行映射、TPS 统计、发布器；合并 `publishModelToken` /
  `publishError`；每 token 起协程改为批量或有界队列。
- 中间件图数据：类型转换改为一张表注册，删掉 `ensureAnyType` 的旧类型迁移分支（或在加载点做一次）。
- 权限：拆 `PermissionPolicy` / `ApprovalStore` / `PermissionPrompt`；`checkTargetPermission` 与
  `explainTarget` 共用判定函数；批准记录设容量与过期时间。
- IO 写入：通道满时不再静默丢消息，给上层返回错误或使用有界等待；`DeltaReplayBuffer` 对超大项
  记录“需要全量”标记。
- 输入：合并 `SessionInbox` 与 `PendingInputQueue`，写数据库直接使用队列项结构。
- 技能：目录扫描与 SKILL.md 解析移到后台线程，目录级 mtime 早停。
- 应答结构：权限和中断共用一套结构和一个解析函数，`failAllPending`、`agent_io.cpp`、嵌入式与
  插件通道统一使用。

### 4.4 疑似缺陷与风险（T05 §4）

- `view_replica.cpp:48` 的 `appendToken` 在 `:84` 直接 `stream_.text->append`；`:277` 的
  `seedStream` 在传入文本为空时可能让 `stream_.text` 保持空（待核实）。
- `view_replica.cpp`：`rowById` / `upsertRow` / `setRowCollapsed` / `applyDelta` 多处重复
  “索引为空就重建索引”；`prependRows` 写 0 占位再整表重建，`trimHead` 每次 erase 后重建索引。
- `sync_builder.cpp:104` 的 `buildIncrementalSync`：`fromIndex = rows.front().seq - 1`，seq 为 0 时
  下溢（待核实）；增量分支没有设置 `p.streaming`，全量与尾部路径（`:44`、`:75`）都设置了。
- `interrupt_broker.cpp`：`pendingCompactAcks_` 与中断等待混在同一类，`popCompactAck` 与
  `takeCompactAck` / `takeAllCompactAcks` 两种取法并存（待核实调用方是否重复取）。
- `agent_io.cpp:196` 的 `onPeerMessage`：`std::visit` 没写 else 分支，未知或反向消息被静默丢弃。
- `agent_server.cpp:230` / `:240`：`serveTransport` 加日志 sink 后在返回时 removeSink；协程取消
  或异常时不会执行，sink 留在列表里（待核实是否有 RAII 包装）。
- `jsonl_io_transport.cpp:168`：stdin 读线程 `detach`，析构时无法 join 阻塞在 `std::getline`
  的线程；`:73` / `:74` 在 Windows 上改的是进程级 stdin / stdout 模式。
- `grace_timer.cpp:22`：`async_wait` 的 lambda 捕获裸 `this`，析构 cancel 后回调仍可能在已销毁
  对象上执行（只读 ec，未解引用成员）。
- `subagent_manager.cpp:55`：构造函数里 `agentContext.lock()` 结果没判空就访问
  `agentCtx->agentConfig`（`:69`）与 `agentCtx->bus`。
- `summarization.cpp:1175`：`agentCtxPtr->agentConfig->logPrintSummarizationResultTokenCount` 未
  判空；`:663` / `:711` 用“结果以 `{` 开头且含 `"error"` 子串”判断子代理返回错误，正常摘要恰好
  这样开头会被误判为失败。
- `middleware_handle.h:214` 的注释与行为（offload 时 erase）一致，但基类默认实现让所有中间件
  看起来有状态保存能力，容易被新中间件误用。

### 4.5 与其他模块的耦合（T05 §5）

- `SummarizationMiddlewareHandle` 依赖 `AgentHost::spawnBatch`、EventBus 的
  `SummarizationCompact` / `SummarizationCompactDone`（`SessionRuntime` 订阅完成事件回答
  `compact_context`）、`featurePoints`（插件替换估算与摘要）、`PromptSourceRegistry`、
  `AgentContext::sessions` 与 metrics。
- `EventBridge` 与 `Session`（`appendViewMessage` / `updateViewMessage` / `nextDeltaSeq` /
  `sendToPeer`）、`AsyncWorkManager`（经 `context_stats_wire`）、metrics 与总线订阅耦合；
  改 `WireDelta` 或展示消息结构要同时看 `ViewReplica`、`sync_builder`、
  `embedded_client_agent_io`、`plugin_channel_agent_io`。
- 权限与中断的请求/应答结构同时被 `agent_io.cpp`、`interrupt_broker.cpp`、嵌入式客户端、
  插件通道和 FFI 客户端使用，是改动风险最高的共用约定。
- 中间件图数据键（`graphDataKey_LLMTokenUsage` 等）由 modelcall 节点与 Summarization 两边读写。
- 工具调用去重依赖 `summarizationToolHandles` 里的 `truncateResponse` / `truncateRequest` /
  `generateDeduplicationKey` 回调，由工具注册方填写，改工具注册结构要同步检查压缩折叠规则。

## 5. 配置、提示词与协议编解码（T03）

### 5.1 现状

- T03 组（16 文件 / 8696 行）逐行通读完成（报告在临时目录 `review/T03_agent_config_data.md`）。
- 这组不构成单一内聚模块：AgentConfig 定义与校验（`config.cpp` / `config_validation.cpp`）、
  YAML 写回（`config_writer.cpp`）、模型注册表（`model_registry.cpp`）、提示词与来源刷新
  （`prompt.cpp` / `prompt_sources.cpp`）、资源应用（`resource_applier.cpp`）、assembly 快照
  （`assembly_snapshot.cpp`）、诊断包（`diagnostics.cpp`）、检查点（`checkpoint_store.cpp`）、
  附件准备（`attachment_prepare.cpp`）、共享存储转存（`share_store_offload.cpp`）、提示词进化
  训练（`training.cpp`）、工具注册表转发（`tool_access.cpp`）、空编译单元
  （`conversation_types.cpp`）与 wire 编解码（`wire_protocol.cpp`）。
- `wire_protocol.cpp` 是 client 与 server 之间 JSON 消息的唯一编解码入口：约 50 种消息在这里
  手写 `toJson` / `fromJson`，并用一张静态函数表反序列化。

### 5.2 问题清单

**D-1（高）训练直接改共享 agent 配置，评估后不恢复**（T03-1）。
`training.cpp:417` 的 `runLLMAgent` 直接写 `agent->getContext()->agentConfig->prompt.systemPrompt`，
`:428` 的 `applyVariantToTrainAgent` 直接 `cfg->prompt = variant.prompt`，评估结束不恢复；
早终（`:1136`）或取消（`:1009`）跳出时 `:1160` 的 `variant.testCount = nCases` 仍写总用例数，
而 `cumulativeScore` 只累加已评用例，平均分被稀释。建议评估在配置副本上跑或把变体 prompt
作为参数传进构建逻辑；`evaluateVariant` 返回 `(score, evaluatedCount)` 并用已评数做分母。

**D-2（高）`PromptSourceRegistry` 刷新失败后不重试，busy 时直接给旧文本**（T03-2）。
`prompt_sources.cpp:243` / `:392` / `:442-444`：单个来源 `build` 失败只 `continue` 保留旧文本，
循环结束仍无条件 `session.initialized = true; session.pendingReasons = 0; sharedDirty_ = false;`；
`session.busy` 为真时直接 `co_return`。失败来源要等下一次资源变更才重试；调用方拿到旧文本且
没有提示。建议记录失败来源与 dirty 位，只有全部成功才清标记；busy 时明确返回未就绪或排队。

**D-3（中）`wire_protocol.cpp` 1175 行全是手写序列化，字段与默认值分散多处**（T03-3）。
约 50 种消息各有一对 `toJson` / `fromJson`，静态分派表（`:948-1132`）的 50 个 lambda 全是
`return WireMessage{xxxFromJson(j)};`；字段省略规则（`:105` 空 reason 填 Internal）、`fromJson`
默认值（`:353` `maxConcurrentConnections=5`、`:354-360` 超时与 `requestReasoningSummary`）、
结构体定义、`wire-protocol-fields.md` 生成物各写一遍。加改一个字段要同步 4 处。建议把字段定义
收敛成一张声明表（字段名、类型、默认值、是否省略），`toJson` / `fromJson` / 文档从同一份生成；
文件按连接级、agent 级、会话级拆成多个编译单元。

**D-4（中）`deserialize` 高频路径做多余工作**（T03-4）。
`wire_protocol.cpp:1134-1172`：`getDeserializerMap()` 查两次（`:1150` 预检、`:1160` 再查）；
`:1146` 先把 `msgTypeView` 结果拷贝成 `std::string` 再查表；JSON 先 `JsonView::parse` 再
`to_json()` 完整物化；`deltaMsgFromJson`（`:673-681`）为把 `kind` 覆盖到 `type` 整份拷贝
`auto patched = j;`，而增量消息是最高频的消息。建议一次查表取函数指针并用 `string_view` 作键；
 delta 解析把 `kind` 直接传给 `deltaFromJson`。

**D-5（中）反序列化对数字和枚举不做范围与取值检查**（T03-5）。
`wire_protocol.cpp:358` / `:278` / `:846` / `:908` / `:455` / `:116`：`sslVerify` 用
`static_cast<int8_t>`，`limit` / `tail` / `count` / `timeoutSec` 用 `static_cast<uint32_t>`
直接截断；`WireReply.reason` 是字符串，`toJson` 空值填 `WireReplyReason::Internal`（`:105`），
`fromJson`（`:116`）原样接收任何字符串。对端发来越界数值会被截成另一个合法值（如超大 `count`
变 0）。建议数字字段反序列化时校区间，越界按缺省处理或拒绝整条消息；reason 按枚举白名单解析。

**D-6（中）诊断包“最近 50 条”实际取到最早 50 条，且重复加载会话**（T03-6）。
`diagnostics.cpp:283` 注释写 recent view messages，实际调
`store->loadViewMessagesAfter(sessionId, 0, 50)` 从 seq 0 往后取；`sessionSection` 内
`ctx.sessions->get(sessionId)` 查两次且 `loadSession` 只为取两个计数（`:295`、`:254` / `:322`）；
`recentLogLines`（`:167`）持 `gCaptureMutex` 调 `flush()`。建议取最后 50 条（先取总数再取尾部）；
会话只查一次；日志缓冲复制到局部后在锁外 flush。

**D-7（中）assembly 快照单个拼接函数约 420 行，两个计数恒为 0，一处空指针解引用**（T03-7）。
`assembly_snapshot.cpp:578-1000` 的 `renderAssemblySnapshot` 的 20 多个段全是“判 key 存在 → 取字段
→ fmt::format”；`:791-792` 读的 `feature_point_count` / `feature_impl_count` 在
`appendMountPluginEntries`（`:139-162`）里没有写入；`:532` 直接解引用 `*ctx.agentConfig`，
同函数 `:404` / `:520` 都先判空。建议每段拆独立小函数按列表调用；补齐计数或删字段；统一判空。

**D-8（中）YAML 模型段扫描有两套实现，改名在 Windows 上先删目标再改名**（T03-8）。
`config_writer.cpp:441` 的 `scanModelListEntries` 与 `:706-780` 各实现一遍“找 model 段 / 找 list 行 /
按缩进认条目”；`writeTextAtomically`（`:537`）在 Windows 下 `rename` 失败会先 `remove(targetPath)`
再 `rename(tmp, target)`（`:556-566`），中间目标文件不存在。建议抽 `ModelListLayout` 一次解析出
段落范围与条目索引，append / remove / verifyNewText 共用；Windows 改用 `MoveFileExW(...,
MOVEFILE_REPLACE_EXISTING)` 一次替换。

**D-9（中）`resource_applier` 两组重复实现、全表路径规范化、共享状态无锁**（T03-9）。
`resource_applier.cpp:76`（`addSkillDirImpl`）与 `:190`（`addMemoryFileImpl`）逐句同构；
`:552`（`removeAllOwned`）与 `:578`（`setOwnerEnabled(false)`）拆除循环重复；每加一个目录都对
所有插件声明的 yaml 路径 `normalizePath`（含 `weakly_canonical`）；`mcpEntries_` / `owned_`
（`:273`、`:430-570`）被同步调用与连接协程共同读写、类内无锁；`:346-348` 把
`cfg.toolTimeout` 当 `initTimeout`；`deactivateMcp` 里 `co_spawn` 一次 `close()`（`:409`）与
“不主动 close”的注释不一致。建议把 skill 目录与 memory 文件合并成统一“声明条目”模型共用
增删流程；缓存规范化结果；条目状态集中并只在 io 线程操作；`initTimeout` 给独立默认值。

**D-10（中）训练去重两份实现且比较范围与哈希范围不一致**（T03-10）。
`training.cpp:48` 的 `agentPromptEquals` 只比 systemPrompt / appendSystemPrompts / toolPrompt，
不比参与 `promptHash` 的 `summarizePrompt` 与 `kGitWorktreePrompt`；`:1191` 的
`deduplicatePopulation` 与 `:1223` 的 `filterDuplicateCandidates` 各写一遍“hash 相同再比”，
内层每次重算 `promptHash()`，O(n²)。建议合并为一个去重函数并缓存 (hash, prompt) 对；
`agentPromptEquals` 与 `promptHash` 共用同一组字段。

**D-11（中）按会话来源的统计字段被最后一个会话覆盖，会话条目只增不减**（T03-11）。
`prompt_sources.cpp:420`：`chars` / `total_chars` 是 `SourceState` 上的单字段，`perSession` 来源
刷新时按当前会话重写；`:456` 的 `stableSections` 与 `:487` 的 `dynamicSections` 各写一遍
“过滤条目 → 取文本 → 跳过空 → 拼 view → 按 order,key 排序”；`:165` 的 `markDirty` 用
`sessions_[...]` 按需建槽，只增不减，靠调用方记着 `dropSession`（`:531`）。建议统计按会话存 map
或改来源级合计；两段拼接逻辑合成一个带过滤参数的函数；会话条目随会话关闭自动清理。

**D-12（中）模型连通性判据在两处写法相反**（T03-12）。
`config.cpp:14` 的 `isValid()` 写 `!baseUrl.empty() || apiKey != "EMPTY"`，`apiKey` 为空串也为真；
`config_writer.cpp:615` 判 `mc.apiKey.empty() || mc.apiKey == "EMPTY"`。同一条配置在校验与写回
校验中得到相反结论。建议抽一个 `hasUsableCredential(const ModelConfig&)` 唯一实现并明确空串规则。

**D-13（低）`prompt.cpp` 未引用的提示词常量、空串默认返回、旧格式兼容残留**（T03-13）。
`:105` 的 `kSkillUsagePrompt` 定义后未被引用，构造函数又内联抄同一文本（`:269` 的 “skill” 段）；
`:470` 的 `ToolPrompt::getArg` 缺参数只 `XX_LOGW` 后返回静态空串；`:612` 的 `mergeFromJson`
兼容字符串段落与 `kGitWorktreePrompt` 旧键名；`:553` 的 `orderedAppendSections` 硬编码跳过
`"summarization"`。建议删重复常量；`getArg` 返回 `std::optional<std::string_view>`；旧格式
兼容挪到明确转换函数；内置段键集中到一张表。

**D-14（低）`model_registry` 候选模型名选择重复三遍，未注册名字也能塞 provider**（T03-14）。
`model_registry.cpp:45` / `:52` / `:67` / `:74` / `:94`：
`(false == name.empty() && models_.contains(name)) ? name : defaultName_` 在 `resolveModelName` /
`getModelConfig` / `getProvider` 各写一遍；`createProvider` 的 `"openai-responses"` 分支与默认
分支返回同一表达式；`setProvider` 允许给未注册名字塞 provider，此后 `getProvider` 命中缓存而
`getModelConfig` 返回默认配置；类内无锁。建议抽 `pickName(name)`；删多余分支；`setProvider`
拒绝未注册名字或同时写入 `models_`；注明只在 io 线程使用。

**D-15（低）配置校验会真的建目录写探针文件**（T03-15）。
`config_validation.cpp:47` 的 `ensureDirUsable` 在目录不存在时 `create_directory` 并写探针文件
再删除；校验分纯内存（`:138`）与碰文件系统（`:409`）两个入口（`:545` 合并）。只读校验也会
改动磁盘。建议把可写检查与配置校验拆成显式两步，只在保存前调用。

### 5.3 重构建议（T03 §3）

- wire 协议收敛为一份字段声明，`toJson` / `fromJson` / 字段文档由同一份定义生成，并按连接级、
  agent 级、会话级拆文件。
- 训练评估不改共享配置：prompt 作为参数传进构建逻辑或复制 agent 配置，评估结果带已评用例数。
- `resource_applier.cpp` 把 skill / memory / MCP 统一成“插件声明条目”，注册与拆除只有一份流程，
  条目状态单线程集中管理。
- `config_writer.cpp` 抽 `ModelListLayout` 一次解析；文件替换用系统原子替换调用。
- `diagnostics.cpp` 与 `assembly_snapshot.cpp` 每段拆独立小函数；`prompt_sources.cpp` 统计改成
  按会话或来源级，刷新失败保留 dirty 状态。
- 删空编译单元 `conversation_types.cpp`；`tool_access.cpp` 两个转发函数只为隔离头文件依赖，可保留。
- `attachment_prepare.cpp` 与 `share_store_offload.cpp` 的提示文案与判据抽小函数，开关用布尔字段
  代替字符串 `"true"`。

### 5.4 疑似缺陷与风险（T03 §4）

- `resource_applier.cpp:409` 的 `deactivateMcp` 额外 `co_spawn` 关闭连接，与“不主动 close”
  注释矛盾，是否重复关闭待核实；`mcpEntries_` / `owned_` 无锁，若不在同一 io 线程有竞争风险。
- `share_store_offload.cpp:47` 用字节下标 `lastLineIndex` 与字符下标 `targetIndex / 3` 比较，
  多字节文本判据不准，倍数 3 没有依据。
- `attachment_prepare.cpp:60-105` 的 `TempMediaFile` 只在析构时删文件，进程崩溃会留临时文件；
  插件 `replace` 给 path 时再读一遍本地文件。
- `checkpoint_store.cpp:78` 的 `InMemorySingleCheckpointStore::load_by_id` 线性遍历所有会话
  且全表一把 `mutex_`，会话多时是热点。
- `wire_protocol.cpp:353-360` 的 `WireModelAdd` fromJson 默认值（连接数 5、超时 16 / 60、
  `requestReasoningSummary` true）与 `ModelConfig` 默认值分开定义（待核实是否一致）。
- `wire_protocol.cpp:673-681` 的 `deltaMsgFromJson` 用 `kind` 覆盖 `type`：两字段同时出现时
  以 `kind` 为准，缺 `kind` 时整条消息被丢弃。
- `training.cpp:527-580` 的 `savePopulationToFile` 先 `fs::remove` 再 `fs::rename`，
  `rotateSaveFile` 用 `copy_file`，存档写入中断会丢档。
- `diagnostics.cpp:239-322` 的 `sessionSection` 两次 `get` 分别用 `sessionId` 字符串与
  `string_view` 重载，查法不一致（待核实是否指向同一会话）。

### 5.5 与其他模块的耦合（T03 §5）

- `wire_protocol.cpp` 依赖其它文件提供的 `wireAgentInfo*` / `wirePluginInfo*` / `hostToolInfo*` /
  `modelCapabilityInfo*` / `messageQueueItem*` / `asyncWorkItem*` / `MediaAttachment` /
  `deltaToJson` / `syncToJson`。
- `config_writer.cpp` / `config_validation.cpp` / `config.cpp` 共用 `AgentConfig` / `ModelConfig`，
  与控制面（`agentxx cli` / `/cli`）和客户端配置加载都有关。
- `assembly_snapshot.cpp` 被控制面与诊断复用（`resolveToolSource` 在别处也有调用）。
- `diagnostics.cpp` 读取事件中心、HTTP 连接池、会话、后台任务、插件管理器与日志缓冲。
- `training.cpp` 直接读写 agent 的 `prompt` 配置结构，与 `prompt.cpp` 字段定义耦合。
- `resource_applier.cpp` 通过 `SkillMiddlewareHandle` / `MemoryFileMiddlewareHandle` /
  `ToolRegistry` / MCP 客户端与中间件、插件系统相连；`prompt_sources.cpp` 的来源表由中间件和
  插件注册，资源变更经 `markDirty` 驱动刷新。
- `tool_access.cpp` 只是让节点代码不直接包含 `ToolRegistry` 头；`checkpoint_store.cpp` 由会话
  执行路径调用。

## 6. 插件对外接口头文件与 SDK（T06）

### 6.1 现状

- T06 组（15 文件 / 10171 行）逐行通读完成（报告在临时目录 `review/T06_plugin_api.md`）。
- 四层：跨边界 ABI 与常量（`plugin_api.h` 9 张 agent 业务表、`client_plugin_api.h` 6 张 client
  业务表、`agentxx_result.h`、`plugin_spec.h`、`plugin_iface_meta.h`、`client_handle.h`）；
  生成的 id 与界面块（`agentxx_*_ids.h`、`agentxx_ui_blocks.g.h`、`agentxx_ui_kit.g.h`）；
  两端共用 SDK（`plugin_kit.h`）；端侧 SDK（`agent_plugin_kit.h` 4242 行、
  `client_plugin_kit.h` 1743 行）。
- 数据流：插件在 `mount`/`start` 拿到 `PluginxxHost*`，用 `query_interface` 把接口表填进
  `AgentIfaces` / `ClientIfaces`；表成员都是异步约定（返回 `PluginxxOperatorHandle*`，结果
  走完成回调），kit 用 `pluginxx::asyncTableOp` 包成 `asio::awaitable`；只有
  `agentxx.agent.session.is_canceled`、`pluginxx.scheduler.is_io_thread`、`pluginxx.log`
  等少数同步成员。

### 6.2 问题清单

**E-1（中）client 同步便捷入口每次重查 17 张表，返回值约定不统一**（T06-1）。
`client_plugin_kit.h:170` 的 `clientTableCall`、`:417` / `:443` / `:680` / `:700` / `:1252` /
`:1502`：拿到 `host` 后先 `ClientIfaces::query(host)`（17 次 `query_interface`）再用
`clientTableCall` 提交，而 `clientTableCall` 的 `const ClientIfaces&` 形参并未使用；
`clientUpdateToolDecor` / `clientOpenOverlay` / `showOverlay` / `clientPushContent` /
`clientRefreshContent` 参数非空时恒返 OK，`setToolDecor` / `clearToolDecor` 会返 `ERR_FAILED`，
`clientBindAction` 返 bool。建议：`ClientIfaces` 由插件实例保存一次（`ClientPluginBase` 提供），
同步入口直接复用；统一“提交失败”的返回码约定。

**E-2（中）异步入口的 lambda 按引用捕协程帧里的局部对象**（T06-2）。
`client_plugin_kit.h:1042` / `:1088` / `:1445` 与 `agent_plugin_kit.h:1440` / `:2075` / `:3070` /
`:2480` 等多处 `tableOpAwaitAsync` 包装：`co_await detail::clientTableAwaitAsync(*this,
[&](cb, ud, err){ ... })` 用 `&` 捕获局部 `PluginxxStringView`、spec 结构体和 `ctx` 引用，
并把地址交给表成员。现在能工作是因为入口在 `co_await` 表达式内同步调用 `start`，属于未写明的约定。
建议：按注释里“按值捕字符串、捕获后重新构造视图”的写法改掉所有 `&` 捕获；或在
`tableOpAwaitAsyncSlot` 处加断言说明 `start` 必须同步调用。

**E-3（中）路径权限查询失败与“超限”都退化为空数组，调用方会跳过过滤**（T06-3）。
`agent_plugin_kit.h:3960` 的 `checkPathDecisionsAsync` 在 `paths.size() > 16384`、`!r.ok()`、
JSON 解析失败、返回条数不等时都 `co_return {}`；`:4087` 的 `filterPathPermissionsAsync` 把
“返回条数不符”当查询失败返回空数组，注释写“调用方应跳过过滤”。`batchSize` 由调用方传入，
传大于 16384 时单个批次必然超限，于是整次过滤退化为空数组。建议：把失败与空结果分开表达
（`optional<vector<PathDecision>>` 或错误码），超限直接报错；或在 filter 内部把 `batchSize`
限制到上限内，并让失败按 fail-closed 处理。

**E-4（低）插件互调失败时丢掉工具结果元数据**（T06-4）。
`agent_plugin_kit.h:2500` 的 `callToolResultAsync` 只在 `r.status == PLUGINXX_OPERATOR_OK`
分支 `ToolResult::fromParts(text, Ok, std::move(*meta))`，其它状态返回
`ToolResult::fromParts(text, Failed, {})`，元数据被丢弃。建议失败与服务端取消分支同样把
`*meta` 传进 `fromParts`；若确实不需要，注释写明。

**E-5（中）广播声明用字符串拼 JSON，网络参数组装重复且吞掉解析错误**（T06-5）。
`agent_plugin_kit.h:2830` 的 `declarePluginBroadcastAsync` 用 `"{\"id\":\"" + text + ...`
直接拼接，id 未做转义；`publishPluginBroadcastAsync` 每次发布都先声明一次且丢弃声明结果。
`:255` 的 `NetHttpOptions::toArgsJson`、`:370` / `:460` / `:485` / `:497` 的 `netWs*` /
`netHttpRespond` 在 headers JSON 解析失败时 `catch (...) {}` 静默丢弃请求头。建议：统一用
`utilxx_base::Json::object()` 构建参数并 `dump()`；解析失败时返回错误或记日志；发布前声明
只在创建时做一次。

**E-6（中）巨型 header-only 套件：重复的包装函数与逐类型复制的方法**（T06-6）。
`agent_plugin_kit.h:1450` 的 `detail::runtimeTableOpAwaitAsync` 与 `:2480` 的
`detail::tableOpAwaitAsync` 内容相同；约四十个 `...Async` 入口各自写一遍“判 iface 成员空 →
组 spec → `asyncTableOp`”；`ToolSchemaBuilder`（`:660`）的 `string` / `integer` / `number` /
`boolean` / `object` / `array` / `enumString` 每个方法都复制“建 prop → 写 description → 追加
required_”；`NetResult`（`:236`）的访问器每次重新 `Json::parse`。建议：把“判空 → 组 spec →
等待 → 解析”收进一两个模板 helper（传成员指针与字段赋值 lambda）；`ToolSchemaBuilder` 用公共
`addProp`；`NetResult` 保存解析后的 Json。

**E-7（中）`ToolRow` / `Content` 的 `user_data` 是裸指针且没有注销入口**（T06-7）。
`client_plugin_kit.h:540` 的 `ToolRow::generate`、`:610` 的 `clientRegisterToolRowAsync`、
`:735` 的 `Content`、`:820` / `:860`：注册函数把 `row.get()` / `content.get()` 作为
`user_data` 交给声明式界面表，注释要求插件实例持 `shared_ptr` 到卸载，但本文件没有成对的
注销/释放函数。建议：提供 `clientUnregisterContentAsync` / `clientUnregisterToolRowAsync`
一类入口，并说明析构前必须先注销；或改用主程序侧持有的句柄对象。

**E-8（中）`PointImplOptions::ownerTag` 是视图成员，易悬空**（T06-8）。
`agent_plugin_kit.h:3195` 的 `PointImplOptions` 里 `priority` / `timeoutMs` 是值，`ownerTag`
却是 `std::string_view`；`:3245` 的 `providePointAsync` 把它原样写进
`pluginxx::CapabilityOptions`。调用方传临时字符串时视图在登记完成前失效。建议改成
`std::string ownerTag`，或在注释里写明必须比调用活得久。

**E-9（低）`TimerHandle` / `KeybindHandle` 析构时按字符串 IID 重新查表**（T06-9）。
`client_plugin_kit.h:1310` / `:1252` / `:1390` / `:1420`：句柄保存 `const PluginxxHost*` 与裸
`AgentxxTimer*` / `AgentxxKeybind*`，析构里用 `AGENTXX_IFACE_CLIENT_TIMER` /
`AGENTXX_IFACE_CLIENT_KEYBIND` 再走一次 `host->vtable->query_interface`，而不是用
`iface.timer` / `iface.keybind`；句柄禁止拷贝与移动。建议句柄构造时直接传入表指针，不再
保存 `host`。

**E-10（低）导出宏把函数指针参数经 `static_cast` 还原，类型错误只能运行期暴露**（T06-10）。
`agent_plugin_kit.h:4150` 的 `AGENTXX_AGENT_PLUGIN_MOUNT_EXPORT` 与 `plugin_api.h` 入口符号段：
宏接收 `MountFn` / `UnmountFn` 后 `static_cast` 回固定签名再调用；`mount` 没有入口时仍调用
`notify->done(OK, nullptr)` 并返回空；`ctx ? ctx->host : nullptr` 允许 `plugin_ctx` 为空时继续。
建议：宏里用 `requires` / `static_assert` 检查可赋值性；`plugin_ctx` 为空时直接上报失败。

**E-11（低）同一张“名字 → 广播 id”表有两个转换函数，去重规则不同**（T06-11）。
`client_plugin_kit.h:104` 的 `depsJsonOfTable` 只取对象里的非空字符串值、不去重；`:135` 的
`inputIdsOfTable` 按表顺序去重（`:216` 的 `clientSubmitContentAsync` 用 `depsJsonOf`）。注释
要求两处一致但实现不同。建议只保留一个转换函数（带去重），`depsJsonOfTable` 改调它。

### 6.3 重构建议（T06 §3）

- 把 `ClientIfaces` / `AgentIfaces` 保存到插件基类实例上，同步入口一律复用（E-1）。
- 抽统一模板 `tableCallAsync(ctx, memberPtr, fillSpec)`，合并两份重复的 `tableOpAwaitAsync`（E-6）。
- `agent_plugin_kit.h` 按主题拆内部头（网络、运行时、后台任务、权限、工具注册、图节点、导出宏），
  对外仍由本头一次性包含。
- 网络与广播参数改用 Json 对象构建（E-5）；路径权限查询改为可区分失败的结果并 fail-closed（E-3）。
- 给声明式界面内容（ToolRow / Content）补上注销入口（E-7）。

### 6.4 疑似缺陷与风险（T06 §4）

- `filterPathPermissionsAsync` 传 `batchSize > 16384` 时整次过滤退化为空数组（待核实调用方
  是否 fail-closed）。
- 异步入口 lambda 按引用捕局部对象，依赖表入口同步调用 `start`（待核实 `pluginxx::asyncTableOp`
  实现）。
- `TimerHandle` / `KeybindHandle` 析构向 `host_` 的表发取消请求；插件实例在 host 之后销毁会访问
  已释放对象（待核实销毁顺序）。
- `Content::publish` 返回 `clientPushContent` 的结果，而后者恒返 OK，无法分辨未提交。
- `MountStore::create` 在 id 已存在时返回旧项且不改 `ref`；同一 id 重新挂载后旧项的 seq 与
  新引用不匹配，后续 `find(newRef)` 返回空（需确认 `erase` 一定先于重新 `create`）。
- `ToolSchemaBuilder::build()` 无必填参数时仍写 `"required":[]`。
- `clientRegisterToolRowAsync` 的 `ToolRowSpec::summary` / `body` 两个 `std::function` 在生成
  异常时被 `catch (...)` 吞掉并回落 `{"json":{}}`。
- `logClientCreateFailure` 的日志级别写死 `4`，与 `PluginxxLogIface` 的级别常量未见对应。

### 6.5 与其他模块的耦合（T06 §5）

- `plugin_api.h` / `client_plugin_api.h` 的结构体与接口表由主程序 `plugin_vtable_*.cpp` 实现；
  `plugin_spec.h` 的 `AGENTXX_*_BASELINE_SIZE` 与 `plugin_iface_meta.h` 的 `min_version` /
  `baseline_size` 必须与实现同步，由 `test_boundaries` 校验。
- `plugin_kit.h` 与两端 kit 强依赖 `agent/third_party/cxx_pluginxx*` 的 `PluginBaseT`、
  `asyncTableOp`、`capabilityAsync`、`startProviderRoot`、`PollOneBridge`、`CancelRegistry`、
  `ifaceHas`、`pluginxx::ui` 与 `agentxx_ui_kit.g.h`（`kKitVersion = 2`）。
- 受控轮询路径（`buildToolSpecWithAwaitableBody` 的 `PolledRoot` / `PollOneBridge::wake` /
  `kickPumpWait` / `cancelSignal`）与主程序桥实现共享一份隐含约定。
- `ToolResult` 与 `tool_result_frame.h` 的帧编码同时被主程序工具层与插件侧使用；
  `agentxx/util/tool_result.h` 的 `ToolStatus` 需与插件面三态保持映射（`toolStatusOfOperator`）。
- id 头文件由 `agent/schema` 生成，与事件中心命名规则绑定；`agentxx_ui_blocks.g.h` /
  `agentxx_ui_kit.g.h` 由界面 schema 生成，改界面描述层要重新生成。
- 声明式界面的 `Content` / `ToolRow` / `ActionController::makeButton` 产出交给客户端
  `ui_components.cpp` 与 `adapt` 渲染；后台任务与触发器、通道与 `AsyncWorkManager`、事件中心、
  会话运行时强耦合。

## 7. 插件实现层（T08）

### 7.1 现状

- T08 组（36 文件 / 12123 行）逐行通读完成（报告在临时目录 `review/T08_plugin_impl.md`）。
- `PluginManager`（`plugin_manager_lifecycle.cpp` 等）持有插件实例、挂载表、工作线程池、事件桥与广播；
  每个 agent 对应一个 `PluginMount`（`plugin_mount*.cpp`），记录本挂载的工具、权限、图定义/节点、
  提示词贡献、资源声明，并按固定顺序 `revokeEntry` 撤销；`plugin_vtable_*` 11 个文件实现
  `agentxx.agent.*` 各张接口表（control / graph / resources / runtime / session / tools / permission /
  prompt / mount / model / net），都经 `plugin_vtable_common.h` 的 `guardVtableCall` →
  `asyncTableCall` / `asyncScopedTableCall` / `asyncQueryCall` 把入参拷成自有字符串，再投到
  agent 的 IO 线程执行。`plugin_manager_runtime*.cpp` 提供容器级运行时（根、通道、触发器、定时器、
  后台任务）；`plugin_manager_broadcast_bridge.cpp` / `plugin_manager_domain_services.cpp` /
  `plugin_manager_points.cpp` 提供广播、事件点与数据服务；`tool_registry.cpp` /
  `tool_result_frame.cpp` 被本目录与 agent 侧共用。

### 7.2 问题清单

**F-1（高）挂载失败路径从已删除的记录指针写字段**（T08-1）。
`plugin_mount.cpp:308` / `:320` 的 `PluginMount::mountOneAsync`：`entry` 在函数前段由
`entryOf()` 取得；失败分支先 `std::erase_if(entries_, ...)` 删掉这条记录，再执行
`entry->mount.mountInFlight = false`（`:320`）。向已释放（或已移位）的 vector 元素写内存，属未定义
行为，且该字段已随记录删除。建议删记录后直接 `co_return false`，或把清零移到删除之前。

**F-2（高）`mountOneAsync` 把裸 `Entry*` 指针带过 `co_await`**（T08-2）。
`plugin_mount.cpp:234` / `:279` / `:285` / `:323-326`：`auto* entry = &entryOf(inst.get());` 之后
跨越 `co_await pluginxx::awaitPluginLifecycle`（`:285`），恢复后继续写 `entry->mount.*`；
同时 `spec.config_json` 指向 `entry->mount.configJson` 内部缓冲区。等待期间同一 IO 线程上别的
挂载可能 `entryOf()` 追加记录使 `entries_` 扩容，指针与字符串视图都失效。建议 `entries_` 改
`std::deque` 或按实例指针索引的稳定容器；或在每个 `co_await` 之后重新 `findEntry` 并重新填 `spec`。

**F-3（中）提示词贡献只保留最后一次，与注释的“按顺序合并”不一致**（T08-3）。
`plugin_mount_prompt.cpp:4` / `:200` / `:271`：文件头写“基础值 ⊕ 按 sequence 顺序的全部存活贡献”，
但 `recomposePromptKey` 循环里只是 `effective = *value`，后一条覆盖前一条；`setPromptJson` 记录
 toolPrompt 时用 `mergeToolPromptValue(readPromptKey(...), spec)`（`:271`），把当时其他插件的
有效值一起记进自己的贡献。建议明确每种键的合并规则并在 recompose 时从基础值出发逐条应用；
记录时不再读取当前有效值。

**F-4（中）共享存储空字符串与“不存在”无法区分**（T08-4）。
`plugin_mount_session.cpp:119` 的 `getShareStore` 与 `plugin_vtable_session.cpp:51` 的
`xx_get_share_store`：记录不存在返回空指针，存的值为 `""` 时 `hostMemoryCreateString("")` 也返回
空内容；vtable 侧只看 `out.empty()` 就报 `not found`。写入空字符串后再读会报找不到。建议写入侧
拒绝空内容，或让取回结果带“是否存在”标志。

**F-5（中）`submit_async_work` 缺 `guardVtableCall`，超时字段未夹紧**（T08-5）。
`plugin_vtable_runtime.cpp:643` / `:700` / `:702`：本文件其余 20 个入口都用 `guardVtableCall` 包住，
只有 `xx_runtime_submit_async_work` 直接执行；`delay_ms` / `queue_timeout_ms` 用 `std::max(0)`
夹紧，`interrupt_timeout_ms` / `run_timeout_ms` 原样转成毫秒。`svToStr`、vector 分配抛异常时会越过
 C ABI 边界；负的超时值含义未定义。建议补上 `guardVtableCall`，超时字段统一按 0 下限处理。

**F-6（中）`call_command` 先受理 `OpCore` 再检查执行器**（T08-6）。
`plugin_vtable_control.cpp:166` / `:183`：`core = OpCore::createDetached(...)`、`core->accept()`、
`setCompletionHandler` 之后才取 `mgr->ioExecutor()`，为空时直接 `setTableOpError` 返回 NULL；
已受理的 `OpCore` 没有任何完成路径。建议把取执行器的检查移到创建 `OpCore` 之前。

**F-7（中）资源注销不检查实例状态**（T08-7）。
`plugin_mount_resources.cpp:74` / `:129` / `:204` 的三个 `unregister*`：三个 `register*` 都先调
`acceptsRegistration(inst)`，注销只检查 `resourcesFrozen`。已禁用或正在关闭的实例仍能改动本挂载
上的资源，错误码也会落到 `ERR_NOT_FOUND` 而非 `ERR_STATE`。建议注销入口补 `acceptsRegistration`。

**F-8（中）模块多处用函数内静态空对象作默认返回值**（T08-8）。
`plugin_mount.cpp:60-64` 的 `PluginMount::toolRegistry` 与 `plugin_manager_lifecycle.cpp` 的
`PluginManager::registry`：`agent_.lock()` 失败时返回函数内 `static std::shared_ptr<ToolRegistry>
kEmpty`，注释自称“空”但它是可变共享对象，所有实例共用一份全局可变注册表；撤销时
`unregisterTool` 会写它。建议返回 `nullptr` 由调用方判断，或每次返回局部空对象。

**F-9（低）`ToolRegistry::size` 不计名称过滤器**（T08-9）。
`tool_registry.cpp:102`：`names()`、`appendDefinitions()`、`find()`、`contains()` 都按
`nameFilter_` 过滤，`size()` 直接返回 `tools_.size()`，设置过滤后计数与实际可见数量不一致。
建议 `size()` 按过滤后数量计算，或另给可见数量接口。

**F-10（低）插件数据目录名在大小写不敏感文件系统上会撞车**（T08-10）。
`plugin_paths.cpp:69-90` 的 `sanitizePluginId`：只把非 `[A-Za-z0-9._-]` 字符换成 `_` 并追加短哈希，
保留大小写，也允许结尾的点。Windows / macOS 上 `Foo` 与 `foo`、`foo` 与 `foo.` 会落到同一目录，
两个插件共用一份数据。建议统一转小写并去掉结尾点/空格，规范化后与原串不同时一律追加短哈希。

**F-11（低）`get_graph_name` 每次解析整份图 JSON**（T08-11）。
`plugin_vtable_graph.cpp:95-123`：每次调用先取 `mount->getGraphJson()` 再 `Json::parse` 读 `name`，
解析失败或没有挂载都回 `"agentxx.default"`；与 `get_graph_json` 返回空串的行为不一致。建议
`PluginMount` 在 `setGraphJson` 时记下名字（或提供 `graphName()`），找不到挂载按失败交回。

**F-12（低）触发器/定时器注册丢失错误详情**（T08-12）。
`plugin_vtable_runtime.cpp:474` / `:564`：`register_trigger` / `register_timer` 已把失败原因写进 `err`
并打日志，但调用 `throwRuntimeFailure` 时没有传 `err`；其他入口都传了。建议与其他入口一致。

**F-13（低）`set_llm_messages` 不检查轮次状态**（T08-13）。
`plugin_mount_session.cpp:319` 的 `setLlmMessages`：`setViewMessages` 先检查 `streamingView` 是否打开
（`:199`），而三个 LLM 上下文写入口（set / append / update）不检查是否有进行中的轮次，直接改
`LlmContext`；中间件缓存的 `graphDataKey_LLMTokenUsage` 也不会因替换而失效（待核实）。建议写
入口检查会话是否在跑轮次（或交给 agent 统一入口排队），替换后同步处理 token 缓存。

### 7.3 重构建议（T08 §3）

- 挂载记录的存储（`PluginMount::entries_`）改成指针稳定的容器，避免所有拿 `Entry*` 跨 `co_await`
  的地方都要手工重查。
- `PluginMount` 现在横跨 4 个源文件，承担注册表记账、撤销、提示词合并、会话访问、资源应用；
  建议把提示词贡献（`promptKeys_` 与合成逻辑）和会话读写拆成独立对象，`PluginMount` 只留实例
  记录与撤销顺序。
- 11 张接口表的入口模式高度重复；把“结果码转文本”的 `throwRuntimeFailure` 一类工具收进
  `plugin_vtable_common.h`，各表只留参数形状检查和一行转发。
- `plugin_mount_resources.cpp` 的 MCP 配置解析与 `plugin_mount.cpp:515`（`applyManifestResourcesNow`）
  各写一份 `{namespace, url, timeout}` 解析，默认值与容错不同，应合并成一个解析函数。
- `plugin_mount_prompt.cpp` 的 `promptKeys_` 只增不删，撤销贡献后可在键恢复为基础值后删除该条目。
- `plugin_vtable_session.cpp` 的 10 个消息入口里，get / count 四个仍是近似复制的函数体，可模板化。

### 7.4 疑似缺陷与风险（T08 §4）

- `addShareStore` / `getShareStore`（`plugin_mount_session.cpp:100` / `:126`）直接用 `ctx->store`
  按 session id 读写，不校验会话是否存在，也不校验调用方会话归属；写错 id 会产生孤立条目。
- `plugin_manager_domain_services.cpp` 的 `publishBroadcastFrom` 对 `mounts()` 与 `primaryAgent_`
  分别投递、未去重，主 agent 同时在挂载表里时会收到两份。
- `runtimeSubmitAsyncWork` 的 `onEvent` 回调（`plugin_vtable_runtime.cpp` 约 795 行）直接调用插件
  函数指针，没有切回插件线程（待核实 `AsyncWorkManager` 的线程约定）。
- `tool_result_frame.cpp` 把栈上 `frame` 的视图交给 `OpCore::onEndpointDone`，依赖框架在 `done` 内
  同步复制（待核实 pluginxx 实现）。
- `unmountOneAsync` 在补做欠下的 unmount 回调时不检查 `inst->lifetime` 状态（`plugin_mount.cpp:359`
  附近，待核实）。
- `runtimeRegisterTrigger` 非法策略报错、`runtimeRegisterTimer` 非法策略静默退回 `DROP_IF_BUSY`。

### 7.5 与其他模块的耦合（T08 §5）

- `PluginMount` 直接改 `AgentContext` 的 `agentConfig->prompt`、`pluginMountArgs`，读取
  `toolRegistry`、`resourceApplier`、`store`、`sessions`、`middlewareHandleContext`，并直接调用
  `PermissionMiddlewareHandle::unregisterToolPermission`；会话消息写入走 `session->io->sendToPeer`
  与 `onViewMessagesReplaced()`，经 `SessionIOAdapter` 进 `SessionRuntime`。
- 控制面命令表经 `PluginCommandPort` 转发，插件模块不直接依赖控制面实现。
- 运行时入口依赖 `AsyncWorkManager` 与 `pluginxx::OpCore`、`awaitPluginLifecycle`；任务规格字段在
  vtable 解析、`AsyncWorkSpec`、yaml 加载三处各列一份，新增字段要同步三处。
- `plugin_vtable_common.h` 是全部 11 张表与 `plugin_manager_vtable.cpp` 分发的公共前置。
- `plugin_paths.cpp` 的目录布局被插件通过 `ctx.dataDirAsync()` 使用；`tool_registry.cpp` 被 agent
  的 `ToolRegistry` 使用，名称忽略大小写与 `staticToolNames_` 冲突检查与插件工具注册约定相关。

## 8. 协议与模型 provider（T09）

### 8.1 现状

- T09 组（16 文件 / 12636 行）逐行通读完成（报告在临时目录 `review/T09_protocol.md`）。
- 三类内容：模型 provider（`OpenAIProvider` 的 Chat Completions 与 Responses 两条 API、
  `AnthropicProvider`）；三个协议服务端与两个客户端（`A2aServer` / `A2aClient`、
  `AcpProtocolHandler` + `HttpAcpServer` + `StdioAcpServer`、`McpServer` / `McpClient`）；
  共用工具 `protocol_base.h`（只有 4 个 JSON-RPC 错误码常量与 4 个组装 helper）与 639 行的
  `provider_common.h`（OpenAI 序列化两套、用量补充字段、`StreamProgress` /
  `StreamOutputWatchdog`、超时推导、空响应判定）。
- 三套 JSON-RPC 封装、三套订阅/通知、三套请求追踪各自实现，没有统一的服务端抽象。

### 8.2 问题清单

**G-1（高）A2A 与 ACP 对同一个 `BaseAgent` 的线程安全假设相反**（T09-1）。
`a2a_server.cpp:82` / `:528` 的注释写明 BaseAgent 是单线程多协程交错执行，用 `agentRunMutex_`
把 `engine->run` 串行；`acp_server.cpp:424-437` 的 `workerRunPrompt` 在 detached 线程里直接调
`agent_->engine->run(cfg)`，最多 `maxInflightPrompts=32` 个并发，没有任何互斥。建议先在
`BaseAgent` 上定死线程约定（只允许在所属 io 线程执行），服务端统一改为向 io 线程投递任务并用
协程等待，删掉 `agentRunMutex_` 这类补丁。

**G-2（高）取消指令不能打断正在运行的轮次**（T09-2）。
`a2a_server.cpp:560-590` / `:648`：`CancelTask` 只置 `cancelFlag` 并改状态，
`runOverMsgsTurnAsync` 没有传取消令牌；`acp_server.cpp:427` / `:439`：worker 自己新建
`CancelToken` 与 `session/cancel` 无关，`cancelFlag` 只在 `engine->run` 返回后检查。之后 A2A 的
worker 仍会把任务写成 Completed。建议给会话执行入口加上可从外部触发的取消令牌，取消时同时
标记终态，worker 以取消结束且不再覆写状态。

**G-3（高）A2A 任务记录的跨线程读写没有同步**（T09-3）。
`a2a_server.cpp:396-420` / `:507-521` 的 `handleGetTask` / `handleCancelTask` 拿到
`shared_ptr<TaskRecord>` 后在 `tasksMutex_` 之外读 `state` / `artifacts` / `history`，worker 线程
同时在锁内改这几个 json 字段（`:718-731` 附近）。建议让 `TaskRecord` 自带锁，或更新时复制一份
不可变快照、读取方只拿快照。

**G-4（高）`McpClient` 有循环引用，且 stdio 写路径阻塞 io 线程**（T09-4）。
`mcp_client.cpp:497` / `:606`：`startStdioSubprocess` 把 `shared_from_this()` 交给
`StdioTransport`，reader 线程的 lambda 持有 `shared_ptr<McpClient>`；线程只在 `running=false`
（仅 `closeInternal()` 设置）时退出。stdio 写路径（`:1902`、`:2131`）在 io 线程上同步调
`::write` / `WriteFile`。不显式 `close()` 就析构不到；管道写满时整个 io 线程停住。建议线程改持
`weak_ptr` 或由 `stop()` 显式 join；stdio 写改为异步写队列或独立线程。

**G-5（中）JSON-RPC 与响应封装在本模块内重复四份，`protocol_base.h` 没起统一作用**（T09-5）。
`protocol_base.h:1-64` 与 `a2a_server.h:147-156` + `a2a_server.cpp:752-768`、
`acp_server.cpp:190-206` / `:855-866`、`mcp_server.h:328` + `mcp_server.cpp:1695`：各自一套
`jsonRpcError` / `jsonRpcResponse` / `jsonRpcErrorResponse` / `writeJsonResponse`，语义相同、
参数顺序不同；`protocol_base.h` 注释说统一路由与 HTTP 逻辑，实际只有四个函数。MCP 的成员
`writeJsonResponse` 与命名空间级函数在同一编译单元同名。建议把请求解析、响应组装、错误码映射
收到一个 `JsonRpcSession` 类型；注释按实际内容改写。

**G-6（中）`McpServer` 只有测试在用，旧版通知路径不工作**（T09-6）。
`mcp_server.cpp:1053-1096` / `:1678-1685` / `:1592` 附近 / `:1618`：全仓只有 `test_mcp.cpp` 与
`test_concurrency.cpp` 构造 `protocol::McpServer`（控制面另有 `control/mcp_bridge.h` 且注明
不复用）；`handleToolsCall` 在 io 线程同步调 `ToolHandler`，`Config::toolTimeout{60}` 无使用点；
`broadcastSSE` 只打日志不写响应，`subscribedResources_` 只写不读；旧版 GET SSE 路由
`handleSseStream` 没有 Origin 校验。建议明确它是测试替身并删掉死路径，或补齐超时与通知后接回控制面。

**G-7（中）两个 provider 的 HTTP 请求与流式收尾逻辑整体复制**（T09-7）。
`openai_provider.cpp:1022-1147` 与 `:1152-1327`（`completeAsync` / `completeAsyncResponses` 逐段
重复 POST、429 与 Retry-After、状态码判断、JSON 解析失败报错，各约 60 行）；`:1329-1556` 与
`:1558-1760`（`doStream` / `doStreamResponses` 重复构造、`doneReceived`、看门狗、错误后缀、行
缓冲收尾，各约 100 行）；`anthropic_provider.cpp:614-810` 又是同构的一整段。建议抽出
`LlmHttpCall`（发 JSON 请求并分类 429、状态码、解析失败）与 `SseStreamRunner`（读流、行缓冲、
看门狗、收尾宽限、结束判定、错误包装），provider 只传“构造请求体”与“解析一行增量”两个回调。

**G-8（中）DOM 版与 JsonView 版解析器成对重复，等价性靠注释维持**（T09-8）。
`openai_provider.cpp:124` / `:137` / `:149` / `:180` / `:236`（DOM 版）与 `:368` / `:388` /
`:412` / `:442`（View 版）；`provider_common.h:290-320`：`jsonStrField` / `jsonIntField` /
`parseCachedUsage` / `parseUsage` / `safeOutputIndex` 与 `viewStrField` / `viewIntField` /
`parseCachedUsageView` / `parseUsageView` / `viewOutputIndex` 各写一份；`safeOutputIndex` 已标
`[[maybe_unused]]` 无人调用；`appendOpenAIMessagesJson` 与 `chatMessagesToOpenAIJson` 也是两套
序列化。建议非流式路径直接 `JsonView::parse` 后复用 View 解析；消息序列化只保留逐条追加版，
整段 DOM 版作为测试对照。

**G-9（中）Responses 路径忽略输出截断，两路 `stop_reason` 语义不一致**（T09-9）。
`openai_provider.cpp:2191-2193` / `:1313` / `:1731` / `:1882`：流式把 `response.incomplete`
当正常结束；非流式只把 `status=="failed"` 或有 error 对象当失败，`status=="incomplete"` 放过；
两条路径 `stop_reason` 都写死为 `tool_use` / `end_turn`，`mapStopReason` 的 `length → max_tokens`
在 Responses 路径走不到；chat 流式只在 finish_reason 分片里赋 `stop_reason`，收到 `[DONE]` 但
上游没发 finish_reason 时返回空串。建议 `response.incomplete` 与 `status=="incomplete"` 都映射
到 `max_tokens`；两条流式路径收尾处统一推导 `stop_reason`。

**G-10（中）ACP 的 HTTP 传输：通知发不出去，字符串 id 的异步响应永远匹配不上**（T09-10）。
`acp_server.cpp:838-846` 的 `handleSseRequest` 只回一条 `event: endpoint` 就结束，`broadcastSSE`
只在开 access log 时打印一行、`stopSSE` 空实现，`session/update` 在 HTTP 模式下无从送达；
`:566` 的 `setupHandlerSink` 对非整数 id 取 `-1`，而 `:727-731` 的 `handleAcpRequest` 对字符串 id
用 `std::hash` 折算，两边对不上，只能等 `asyncTimeout`（默认 120 s）；`:749-757` 握手等异步响应
是 20 ms 轮询 `future.wait_for`，且 `pendingResponses_` 与 handler 自己的 `pending_` 是两套请求
追踪表。建议用一条长连接通道发通知，请求 id 统一以原始字符串作键，异步等待改为事件唤醒。

**G-11（中）A2A 的接口表面完成、多处实际不生效**（T09-11）。
`a2a_server.cpp:441-480`：`handleListTasks` 算了 `pageSize` 上下界却没截断，`nextPageToken`
恒为 `""`；`:718-731` 的 `updateTaskState()` 构造的 `json status` 从不写回（死代码），失败原因既不进
`TaskRecord` 也不进 `GetTask` 结果；`SendStreamingMessage` 与 `SendMessage` 走同一条同步路径；
`a2a_server.h:124` 的 `Config::taskTimeout` 无使用点；`agentCard()`（`:88`）url 硬编码
`http://localhost:{port}`。建议分页真正截断并返回游标，失败原因写进 `TaskRecord`，超时接到执行
路径，card url 从配置读取。

**G-12（中）`McpClient` 的 HTTP 请求流程复制两份，SSE 解析过于严格**（T09-12）。
`mcp_client.cpp:1638-1770` 与 `:1773-1859` 各自整段复制“识别 event-stream → 遍历事件 → 匹配 id
→ 取 body”约 60 行；`:1276` 的 `parseSseEvents` 只认带空格的 `event: ` / `data: `，规范允许的
`data:{...}` 会被丢弃；`:1391` 的 `discoverSseEndpoint` 用 `catch (...)` 把异常压成
`httpMessageUrl_ = serverUrl`，且 `readChunkTimeout` 取 `min(initTimeout, 800ms)`；
`sendRawNotification` 的 HTTP 响应被丢弃。建议两份请求流程合并，SSE 解析同时接受有无空格，
端点发现去掉 `catch (...)` 并显式处理失败分支。

**G-13（中）非流式 LLM 请求没有取消入口**（T09-13）。
`openai_provider.cpp:1037` / `:1163`：`HttpClient::postAsync` 的 `RequestConfig` 没有取消令牌字段，
只有流式路径把 `params.cancel_token` 交给 `catchErrorAsync`（Anthropic 非流式同样，待核实）。
用户取消后连接仍要读到结束或超时。建议 `postAsync` 增加取消令牌，两条路径都传。

**G-14（低）`McpClient` 的 stdio 握手少发 `notifications/initialized`**（T09-14）。
`mcp_client.cpp:819`：`initialize()` 对 stdio 传输显式跳过该通知（只有 HTTP 会补发，
`rebuildHttpSession` 里也补发）。严格按规范等待握手完成通知的 stdio 服务端会一直等（待核实）。
建议两种传输都发送，去掉 `isStdio()` 分支。

### 8.3 重构建议（T09 §3）

- 用一个 `JsonRpcSession` 统一请求解析、响应组装与错误码映射，三个服务端只保留方法分发与路由。
- 服务端执行方式统一为“投递到 agent 的 io 线程 + 协程等待 + 可取消”，与 `BaseAgent` 线程约定一致。
- 抽出 `SseStreamRunner` 与 `LlmHttpCall`，集中超时推导、看门狗、收尾宽限、结束判定、错误后缀、
  429 处理；OpenAI 两条 API 与 Anthropic 只提供请求体构造与增量解析。
- JSON 取值与用量解析只保留 View 版；删掉无调用的 `safeOutputIndex` 等对偶实现。
- `extractToolCalls`（约 280 行，生产无调用）与 `extractThinkTags` 移到单独的兼容解析文件；
  其中 Phase 1/2 需要先清空 `cleaned`，否则代码块与裸 JSON 分支会把正文拼两遍（现有测试只覆盖
  XML 分支）。
- `mcp_client.h` 只为取数据结构就 include `mcp_server.h`（连带 `http_server.h`），应把数据结构拆到
  `mcp_types.h`；协议版本常量与 `SubscriptionFilter` 两处定义合并；`provider_common.h` 按主题拆成
  三个头。
- 内部记账字段不要写进 `ChatMessage.extra`（`_agentxx_usage_detail`、`kReasoningTokensKey`、
  `kResponsesReasoningItemsKey`），改成 `ChatCompletion` 上的显式字段。

### 8.4 疑似缺陷与风险（T09 §4）

- `openai_provider.cpp:2610-2700`：`extractToolCalls` 在 XML 阶段没找到时 `cleaned` 已是 content 的
  整份拷贝（`:2630`），Phase 1 又往同一 `cleaned` 追加，代码块与裸 JSON 分支会把正文写成两份
  （待核实：现有测试只走 XML 分支）。
- `openai_provider.cpp` 的 `processSseLine` tool_calls 分支：`tcMap[idx].id = viewToString(idView)`
  只要字段存在且非 null 就覆盖，后续分片带 `"id":""` 会清掉先前的好 id，随后被
  `fillMissingToolCallIds` 改写成 `call_N`；`tcMap[idx].name += piece` 只追加不判重，网关每片重发
  完整函数名时会拼成重复名（待核实）。
- 成员函数 `writeJsonResponse`（`acp_server.cpp:190-206`、`a2a_server.cpp:752-768`、
  `mcp_server.cpp:1695`）与 `protocol_base.h` 命名空间级函数同名，同编译单元里靠类作用域区分。
- `mcp_server.cpp:107-142`：`runStdio()` 用 `std::getline(std::cin)` 同步读、`std::cout` 写，
  同文件的 `XX_LOGI/XX_LOGE` 若也写 stdout 会打乱协议流（待核实日志输出目标）。
- `mcp_server.cpp:1478-1499`：`waitSubscriptionsDrained` 用 `std::this_thread::sleep_for(2ms)`
  忙等 1 s；从 io 线程调用时标志永远等不到。
- `mcp_client.cpp:1929-1952`：stdio 请求用 5 ms 轮询 `future.wait_for(0)`，每个等待中的请求
  每 5 ms 唤醒一次 io 线程。
- `mcp_client.cpp:2394`：`McpClientTool::execute_async` 用 `throw std::runtime_error` 表示失败，
  与“工具结果成败只看 `ToolResult::status`”的约定不一致。
- `a2a_server.cpp:82` 与 `acp_server.cpp:424`：服务端每来一个任务就新建线程与私有 `io_context`，
  asio 对象析构顺序的约定需要单独核对。
- `mcp_server.cpp:982-1015`：版本协商只按年份前缀比较，未知 2025 版本（如 `2025-01-01`）会匹配
  到 `2025-11-25`，协商出比客户端更新的版本。

### 8.5 与其他模块的耦合（T09 §5）

- `ModelConfig`（`agentxx/agent/config.h`）：provider 的开关全从这里读（`type`、`baseUrl`、
  `apiPath`、`apiKey`、`extraHeaders`、`extraConfig`、`sendThinking`、`requestReasoningSummary`、
  超时与连接数字段、`sslVerify`）；`OpenAIProvider::get_name()` 又用 `type ==
  "openai-responses"` 字面量重复判了一次 `isOpenaiResponseApi()`。
- `model_registry.cpp:68-71`：`openai` 与 `openai-responses` 都走 `OpenAIProvider::create_shared`；
  `code_agent.cpp:13` 直接 include 本模块头。
- `control/mcp_bridge.h`：控制面另有一套 MCP 桥接且不复用 `protocol::McpServer`。
- `provider_common.h`：`isEmptyResponse`、`StreamProgress`、`StreamOutputWatchdog`、
  `llmSendTimeout`、`streamFinishGraceTimeout`、`setUsageDetail/takeUsageDetail` 同时被 OpenAI
  与 Anthropic 依赖；用量字段经 `ChatMessage.extra["_agentxx_usage_detail"]` 与 agent 侧耦合。
- 服务端与 `BaseAgent` 的耦合：A2A 与 ACP 都需要一个“同步跑一轮并拿到结果”的入口，其线程约定
  与取消语义不清，是本模块最大的未定项。

## 9. 控制面（T10）

### 9.1 现状

- T10 组（47 文件 / 10059 行）逐行通读完成（报告在临时目录 `review/T10_control.md`）。
- 一组命令表（`CommandRegistry` + `CommandSpec` / `CommandCall`）被 HTTP `/cli`（`control_routes.cpp`）、
  MCP `/mcp`（`mcp_bridge.cpp`）、FFI 与插件接口表（`plugin_control_port.cpp`）四个出口共用，由
  `ControlPlane::runCommand`（`control_plane.cpp:424`）统一做嵌套深度、来源限制、参数校验、审计，
  再交给 `ControlCommands` 的 45 个 `cmdXxx`（5 个实现文件）。
- 同一模块还负责进程级对外信息与身份（`RuntimeIdentity` + `RuntimeRegistry`、`/info`、`/cli` 自描述、
  帮助文本）、局域网设备发现（`Discovery` + `mdns.*` + `net_peer.*` + `peer_store.*`）、
  鉴权（`control_auth.*`）、深链接（`deeplink.*`、`uri_scheme.*`）与会话事件流
  （`ControlEventStream` 推给 `/cli/stream`）。

### 9.2 问题清单

**H-1（高）插件发起的命令按本机来源执行，嵌套深度写死为 1**（T10-1）。
`plugin_control_port.cpp:376-386` 的 run 闭包构造 `CommandCall` 时固定 `face=Plugin`、
`fromLocal=true`、`nested=1`、`source=plugin.<插件名>`；`runCommand`（`control_plane.cpp:426`）因此
跳过鉴权与频率限制，`auditCommand`（`:394`）也把“本地且非 deeplink”排除在审计外。任何加载进来
的插件都能调 `CommandSafety::Local` 的命令；插件命令再调插件命令时 `nested` 回到 1，8 层上限失效。
建议 `CommandCall` 增加插件来源字段，把“本机用户”与“插件”分开判；嵌套深度取当前调用深度加一，
`CommandSafety::Local` 是否对插件开放由每条命令显式声明。

**H-2（高，待核实）命令表没有线程约定，插件注册可能和 io 线程并发改表**（T10-2）。
`command_registry.h` 的无锁 `std::map` 与 `plugin_control_port.cpp:280-300`（mount 回调里调
`registerPluginCommand`）：同一模块里 `control_stream.h` 却注释“HTTP 工作线程与 agent io 线程同时
访问，读写都加互斥量”，两张表对线程的说法互相矛盾。`mount` 不在 io 线程时，并发访问 map 是未定义
行为。建议规定命令表只在 io 线程读写，插件注册请求投递到 io 线程；或给注册表加读写互斥。

**H-3（中）`ControlPlane` 职责过载**（T10-3）。
`control_plane.h`（8 项 `Config`、7 个 `shared_ptr` 成员、20 多个对外方法）与 `control_plane.cpp`
（538 行）：一个类同时管 HTTP 服务器、路由安装、命令表、鉴权、发现、MCP、深链接、身份注册表、
插件端口注册；`create()` 里向 `ctx->controlPlane`、`host_`、`pluginHost` 三处回写自己（`:99-110`），
`stop()` 与析构再逐处清（`:286-288`）。建议拆出 `CommandRouter`（表、来源检查、参数校验、审计）与
`ControlHttp`（服务器、路由、事件流），`ControlPlane` 只留配置、生命周期与成员对象；三处回写合成
`attach` / `detach` 成对调用。

**H-4（中）错误码与参数检查各有三份手写清单**（T10-4）。
`command.h:46` 的 `CommandError::*`、`cli_description.cpp:9` / `:61` 的 `kErrorCodes`、
`help_text.cpp:88-89` 的文本清单三处各写一遍 11 个错误码；参数检查在 `command.cpp`
（`validateCommandArgs`）、`command_util.h`（`argString/argInt/argBool`）、`plugin_control_port.cpp:62-100`
（`parseCommandParams`）三套。插件命令的 `enum`、默认值、范围不参与检查；内置命令用 fallback 取值
时类型不对静默走默认值。建议错误码改成单张常量表，自描述与帮助文本遍历它；参数统一先
`validateCommandArgs` 再按参数表取值。

**H-5（中）解析与 HTTP 小工具四处重复，SSE 用另一套凭据读取**（T10-5）。
`plugin_control_port.cpp:31-61`（`parseJsonLoose` / `jsonOrString`）、`json_util.h`、
`control_stream.cpp:22`（`queryParamOf` / `headerOf`）、`control_routes.cpp:66` / `:193`
（`queryParam` / `headerOf` / `parsePeerAuth`）：事件流 `serve`（`control_stream.cpp:118`）自己从查询串
取 `password` / `token`、从两个头取凭据，不走 `parsePeerAuth`，因此少认 `X-Agentxx-Token` 与 `Token`。
建议只留一份 JSON 小工具和一份 HTTP 读取函数，`serve` 改用 `parsePeerAuth` 与 `authorize`。

**H-6（中）插件命令的等待没有超时，异常被报成取消**（T10-6）。
`plugin_control_port.cpp:234-258`：等待点用裸指针交给插件回调释放，`chan->async_receive` 没有超时；
`catchErrorAsync` 的错误回调一律返回 `std::nullopt` 后报 `CommandError::Canceled`；能力分支
`mgr->emitPoint` 也没有超时（`:196`、`:208`）。插件受理后不回调，等待的协程永久挂起。建议等待加
超时，等待点改用 `shared_ptr` 持有；异常、超时、取消分别映射到 `Internal` / `Timeout` / `Canceled`。

**H-7（中）`RemoteConfirm` 档的本地确认恒为 false，这一档实际不可用**（T10-7）。
`control_plane.cpp:387` 的 `askLocalUser` 恒返回 false（调用点 `:470`），`CommandSafety::RemoteConfirm`
的命令从 HTTP、MCP、FFI 进来必定报错。建议要么接上事件中心向有界面的实例发确认（可选目标可参考
`chooseTarget` 里“最近有输入”的选法），要么删掉这一档并把命令改成 `RemoteSafe` 或 `Local`。

**H-8（中）会话 id 有两个来源、三个名字**（T10-8）。
`commands_common.cpp:42` 的 `resolveSession`、`commands_session.cpp:111-149`、`builtin_commands.cpp`
里 `input.send` / `model.select` 等的参数表仍声明 `sessionId`：`CommandCall::sessionId` 与参数里的
`id` / `sessionId` 都能指定会话且可以不同；`session.rename` 按 `call.sessionId` 找端点、按
`args["id"]` 改名；`resolveSession` 在没选中会话时新建 `sess-<hex>` 并写回默认会话 id，导致进程级
命令也先要有会话。建议会话只由 `CommandCall` 一个字段给出，`resolveSession` 拆成“必须已有会话”与
“有就用”两个入口。

**H-9（中）`Discovery` 一个类混做报文、调度与设备表，查询每次都重算**（T10-9）。
`discovery.h`（11 个私有方法）、`discovery.cpp:98` 的 `devices()` 每次调用都遍历 `devices_`、对
`manual_` 逐个 `any_of` 去重并排序；`start()` 起 `recvLoop` / `tickLoop` 两条自持协程，`tickLoop`
每秒用取模触发查询、广播、清理，另有一次性 burst。建议拆出 `DeviceTable`（写时置脏、读时缓存
去重排序结果）与调度部分；`mdns.*` 单独搬出（无网络依赖、便于测试）。

**H-10（中）两个存储类同构，写盘方式与 identity 不一致**（T10-10）。
`peer_store.cpp:110` 的 `std::ofstream` + `trunc` 与 `control_auth.cpp:54` / `:58` / `:88` 的
`RemoteTokenStore::ensureLoaded` / `persist` 都是“mutable 成员 + `ensureLoaded` 标记 + `persist`”，
`ensureLoaded` 先把 `loaded_` 置 true 再读库，读失败也当已加载；`peers.json` 直接截断覆写，写一半
崩掉会留下截断的 JSON。建议提一个共用的小存储类（先写临时文件再改名、读失败返回错误），两个
store 只写字段转换。

**H-11（中）`uri_scheme`：Linux 状态判断不读文件内容，启动时自动注册**（T10-11）。
`uri_scheme.cpp` 的 Linux 分支：`schemeStatus` 只看 desktop 文件是否存在，不读内容就把
`registeredCommand` 当成期望值；`installScheme` 不看 `create_directories` 的错误码，用
`std::system("xdg-mime default ...")` 同步执行外部命令；`Exec=` 里的路径没有引号；卸载只删文件、
不撤默认关联；`ensureSchemeRegistered` 在启动时自动执行。建议启动只检测，“注册 / 注销”留给显式
命令；Linux 状态改为读文件内容比对 `Exec`；路径加引号；外部命令改成可等待、可取消的子进程调用。

**H-12（中）公开路由与限流响应头**（T10-12）。
`control_routes.cpp:152` 的 `/active`、`/info`、`/help` 不鉴权即可读；`:252` 返回的 `/active` JSON
写死 `uid=-1`、`lanServerType=2`、`acceptRemoteCtrl=2` 等外部协议字段；`:371` 的 `Retry-After` 固定
 1 秒，与限流窗口（60 秒 / 10 秒）无关；`/help` 不要凭据而信息重叠的 `/cli/list` 与无参数 GET `/cli`
却要凭据。建议 `/info` 拆公开部分与需凭据部分；外部协议字段集中生成；`Retry-After` 按实际窗口算；
`/help` 与 `/cli/list` 的鉴权要求统一。

**H-13（中，待核实）插件命令的处理函数捕获裸指针**（T10-13）。
`plugin_control_port.cpp:181` 的 `spec.handler` 直接持有 `PluginInstance*` 与插件回调指针，只在
`unregisterCommand` 时移除条目；广播分支还用 `inst->name` 当发布者。插件实例先于命令条目销毁时
handler 里的指针失效。建议改捕 `weak_ptr<PluginInstance>` 或“插件名 + 实例令牌”，调用时校验实例仍在；
插件 `stop` 时批量注销它注册过的全部命令。

**H-14（低）`registerBuiltinCommands` 是一个 430 行的函数**（T10-14）。
`builtin_commands.cpp:21`：45 条 `add(name, summary, safety, params, handler, faces)` 全在函数内，
一部分 handler 绑定用 `weak_from_this()`，一部分直接解引用 `commandHandlers_`。建议按业务域拆成
几个注册函数，参数表挪到常量数组，handler 的绑定方式统一成一种。

### 9.3 重构建议（T10 §3）

- 命令定义数据化：45 条命令写成表（名字、摘要、安全级、出口位、参数表、handler），注册函数只遍历表。
- 出口层合并：HTTP、MCP、FFI、插件四个出口都在重复“拼 `CommandCall` → `runCommandEnvelope` → 包
  响应”，可收成一个 `CommandInvoker`；`mcp_bridge.cpp` 的 `checkGenericTarget` 与 `runCommand` 里
  重复的来源检查只留一处。
- 常量拆分：`constants.h` 的约 45 个常量按用途分文件；删掉 `deeplink.h:23` / `:26` 与
  `constants.h:104` / `:107` 同值各写一份的四个常量。
- 可测性：`mdns.*`、`DeviceTable`、`parseCommandParams` 与结果包装都是纯逻辑，不需要建真实控制面
  就能测；现在没有用例。
- 文件规模：`discovery.cpp`(765)、`identity.cpp`(596)、`control_routes.cpp`(589)、
  `control_plane.cpp`(538) 接近上限，拆分时以“是否依赖网络与定时器”为界。

### 9.4 疑似缺陷与风险（T10 §4）

- `command.cpp:117`：`validateCommandArgs` 对 `integer` 用 `is_number()`，浮点数也能通过（待核实）。
- `mdns.cpp:47` / `:226`：名字标签超 63 字节直接截断，TXT 条目超 255 字节按字节截断，可能切断
  UTF-8 或键值对。
- `deeplink.cpp`：`percentDecode` 不处理 `+`，查询串同名参数后者覆盖前者。
- `identity.cpp:42`：`static std::atomic<uint64_t> counter` 是模块内唯一可变静态量；
  `std::random_device` 抛异常时的后备只用时钟与计数器并按 `(i % 8)` 复用，令牌随机性下降。
- `identity.cpp:304` / `:321`：写注册文件失败时退回直接覆盖，中途失败会留下部分文件。
- `commands_session.cpp:27` / `:248`：`kInputWaitTimeoutMs = 0`，`input.send` 默认 `wait=true` 时不限时
  等待本轮结束，HTTP 请求只能靠客户端断开收场。
- `control_stream.cpp`：队列容量 1024，满时 `try_send` 静默丢事件。
- `discovery.cpp`：`applyTxt` 先清空 `address` 再从 TXT 填，随后又用报文来源地址覆盖，迟到的 TXT 会
  改掉探测到的地址（待核实）；`~Discovery` 只关 socket 不发 goodbye。
- `control_auth.cpp:231`：`scopeAllows` 把 `read` 与 `chat` 都只允许 remote_safe，只读命令白名单另放
  在 `control_plane.cpp:39` 的静态集合里。
- `plugin_control_port.cpp:283`：`registerCommand` 与 `unregisterCommand` 的错误串一半是 `ERR_NOT_OWNER`
  这类代码，一半是中文句子。

### 9.5 与其他模块的耦合（T10 §5）

- 插件模块：控制面经 `PluginCommandPort` 反向依赖 `plugin_framework.h` / `plugin_manager.h` /
  `plugin_mount.h`；插件 C ABI 结构体（`AgentxxPluginCommandSpec`）一改，
  `plugin_control_port.cpp` 的转换要跟着改。
- 会话与工具层：`AgentContext` 持有 `ctx->controlPlane`；`commands_app.cpp` 的 `tool.call` 里复刻了
  `ToolcallWrapNode` 取工具的流程；`cmdModelAdd` 手写 20 多个模型字段默认值，与 yaml `model.list`
  的默认值各写一份。
- 事件中心与后台任务：控制面直接用 `addSessionEventObserver`、`host->asyncWork()`；事件流一侧在 io
  线程发布、另一侧在 HTTP 线程订阅，是模块内唯一的跨线程共享状态。
- `/cli` 信封（`makeCliEnvelope`）字段改动会同时影响 TUI / CLI 客户端、FFI 与插件调用方。
- `uri_scheme.cpp` 与 `identity.cpp` 是主程序里唯一会写用户注册表、用户主目录的代码。
- 测试：`control_commands`、`control_identity`、`control_info`、`control_uri`（只测深链接解析）、
  `control_mcp`；`plugin_control_port`、`mdns`、`discovery`、`uri_scheme`、`peer_store`、
  `control_auth` 的令牌存储没有对应用例。

## 10. FFI 与 Dart 绑定（T11）

### 10.1 现状

- T11 组（21 文件 / 9855 行）逐行通读完成（报告在临时目录 `review/T11_ffi.md`）。
- C ABI 由 `agentxx/ffi_api.h`（776 行，33 个导出符号）定义；实现分在 `agent/lib/src/ffi/`：
  `ffi_api.cpp`（导出函数薄层与参数校验）、`ffi_runtime.*`（`FfiAgentRuntime`：线程模型、
  状态机与收尾）、`ffi_call.*`（调用登记与超时）、`ffi_ops.*`（34 条 op 的处理函数表）、
  `ffi_client_io.*`（`FfiClientAgentIO`：事件与 wire 消息互转）、`ffi_client_plugin.*`
  （`FfiClientPluginService`：客户端插件与声明式界面的门面）。
- `agent/ffi/dart/` 是 ffigen 配置与生成的 Dart 绑定（1377 行，`AGENTXX_FFI_API_VERSION = 7`）；
  `agent/ffi/dart_wire/` 是不依赖 FFI 的纯 Dart 线协议库（消息模型 + WebSocket 客户端）。
- 调用流转：`agentxx_ffi_call` 或三个具名入口 → `FfiAgentRuntime` 解析信封 →
  `CallRegistry::begin` 发 reqId → `ffi_ops` 处理函数在 client io 线程发 wire 消息（或本地快照
  完成）→ 服务端 `WireReply` 到 `FfiClientAgentIO::dispatchReply` → `onCallReply` →
  `CallRegistry::settle` → `emitOwnedEvent` 经回调交给嵌入方。

### 10.2 问题清单

**I-1（中）FFI 侧配置读取与 YAML 配置是两套键名映射**（T11-1）。
`ffi_runtime.cpp:159` 的 `buildConfigs`（约 450 行）、`:282-286`、`:538-554` 与
`ffi_client_plugin.h:42-70` 的 `FfiClientPluginOptions`：`config_json` 由 `buildConfigs` 手工逐键
读入 `AgentConfig`，`clientPlugins` / `clientUi.*` 又单独存成成员再拼成 `FfiClientPluginOptions`，
与 YAML / schema 的配置读取是两份独立映射。新增或改名一个配置键要同时改 FFI 解析、YAML 解析
和文档。建议做一份 JSON 与 YAML 共用的配置映射层，FFI 只保留格式差异处理。

**I-2（高）`manager_` 的跨线程拷贝与重置没有同步**（T11-2）。
`ffi_client_plugin.cpp:357` 的 `stop()` 里 `manager_.reset()`，而 `:421` / `:531` / `:569` /
`:582` / `:847` 等入口的 `auto mgr = manager_;` 在任意 FFI 调用线程拷贝同一个
`std::shared_ptr<ClientPluginManager>` 对象。一边重置一边拷贝属数据竞争，可能损坏引用计数或访问
已释放对象（待核实运行时是否保证 stop 时不再有并发调用）。建议 `manager_` 只由 client io 线程写，
其他线程用 `std::atomic<std::shared_ptr<...>>` 或服务层互斥锁读取。

**I-3（中）客户端插件收尾固定等待，管理器释放依赖投递空函数**（T11-3）。
`ffi_client_plugin.cpp:332-358` 的 `stop()` 用 `co_spawn(... shutdownAsync(20s), use_future)`
后在收尾线程 `wait_for(25s)`；超时分支不走 `fut.get()`，随后仍 `asio::post(ex_, [mgr]() {})`
并 `manager_.reset()`（`ffi_runtime.cpp:645-648`）。最坏固定多等 25 秒；超时后卸载协程仍在别处运行，
运行时接着去停 client io，协程回调可能落空。建议把 shutdown 的 future 交回上层，由运行时在停
client io 之前统一等待；用明确的所有权转移代替投递空函数决定析构线程。

**I-4（中）客户端插件“禁用”和“创建失败”无法区分**（T11-4）。
`ffi_client_plugin.cpp:227-245`（构造里的 try/catch）、`:421-430`（`snapshotJson`）、`:531-540`
（`contentJson`）：`options_.enabled=false` 和 `ClientPluginManager` 构造抛异常都会让 `manager_`
为空，所有门面入口都返回成功空结果，`snapshotJson` 只给 `enabled:true, loaded:false`，没有失败
原因。建议给服务加显式状态（disabled / loading / loadFailed / loaded）和失败原因，补发错误事件。

**I-5（中）客户端界面快照每次全量重建**（T11-5）。
`ffi_client_plugin.cpp:421-529` 的 `snapshotJson`、`:531-567` 的 `contentJson`、`:714-808` 的
`toolRowJson`：每次同步查询都重新遍历管理器的 plugins / entries / contents / slots / commands /
keybinds 并 `dump()` 整份 JSON；`contentJson` 与 `fullIdOf` 每次各取一次 `uiContentSnapshot()`
并线性查找。建议利用管理器已有的 COW 快照加版本号，在服务层按版本缓存 JSON；`contentJson` 复用
一次快照查询。

**I-6（中）缺少客户端上下文时 op 静默返回成功空对象**（T11-6）。
`ffi_ops.cpp:236-240` 的 `opModelList`、`:1088-1093` 的 `emitHostToolResult`：`ctx.clientIO` 或
`ctx.clientIoCtx` 为空时直接 `complete(Json::object())` / 返回 0，`emitHostToolResult` 此时没有
消费 pending callId。调用方收到 `ok=true` 与空对象，以为模型列表已取到、工具结果已发出。
建议这两处改为 `completeFailure(..., "state", ...)` 或对应错误码。

**I-7（中）Dart 线协议客户端断线处理与握手检查**（T11-7）。
`agent/ffi/dart_wire/lib/src/wire_client.dart:33-84`（`connect`）、`:100-104`
（`_handleDisconnect`）、`:159-162`（`respondInterrupt`）：`_handleDisconnect` 无条件把 `_ws`
置空、`_isConnected=false`，不关闭旧 `WebSocket`；重连成功后旧连接的 `onDone` / `onError` 会清掉
新连接状态。`connect` 等到任意 `hello_ack` 就返回，不检查 `WireHelloAck.ok`。建议回调捕获本连接
的 `ws` 实例，仅 `identical(_ws, ws)` 时改状态；`connect` 检查 `ack.ok`；`respondInterrupt` 补成
正式消息类。

**I-8（中）`ffi_api.cpp` 导出函数样板重复且文件过大**（T11-8）。
`ffi_api.cpp:190` 的 `clientUiUsable`、`:754-1329`（9 个同步查询 + 6 个插槽激活导出）：每个导出
重复“检查 out 非空 → 清空 out → 检查句柄 → 检查状态/服务”；`clientUiUsable` 直接读 `a->impl`，
要求调用方先判空；内存、生命周期、调用、客户端界面四类接口在一个文件。建议抽出 out 参数包装模板
与统一的状态检查入口；客户端界面的 15 个导出移到单独源文件。

**I-9（低）动作/命令/快捷键派发只报告“已投递”**（T11-9）。
`ffi_client_plugin.cpp:582-673`（`dispatchAction`）、`:675-700`（`invokeCommand`）、`:702-712`
（`dispatchKeybind`）：三者都是投递后立即返回 `handled=true` 或布尔值，插件执行失败、无响应
仅写日志。`dispatchAction` 对 `ROUTE` / `NONE` 以及无法解析出插件名的动作也返回 OK + `handled=false`。
建议返回统一结果结构（如 `{accepted, plugin, pending}`），或为动作/命令提供可选的结果事件。

**I-10（低）头文件注释与实现不一致，存在未使用的重复实现**（T11-10）。
`ffi_client_io.h:33-36` 与 `ffi_client_io.cpp:265-278` 的 `dispatchReply`：头文件说 `reqId == 0` 的
应答按类型发 `EVT_MODEL_INFO` / `EVT_PERMISSION_STATE` 等事件，实际只打 debug 日志就丢弃；
`ffi_client_io.cpp:150-182` 的 `submitHostToolResponse` 在仓库里只有声明和定义、没有调用者，逻辑与
`ffi_ops.cpp:1062` 的 `emitHostToolResult` 重复。建议修正注释；删除 `submitHostToolResponse`。

**I-11（低）FFI 适配器硬编码支持的客户端接口列表**（T11-11）。
`ffi_client_plugin.cpp:84-98` 的 `supportedInterfaces`、`:108-112` 的 `uiCapabilitiesJson`：
适配器硬编码 11 个客户端接口名，与 TUI 侧同类列表、`plugin_interfaces` 声明分开维护；能力段
为空时按“全支持”处理。建议接口名集中为 `plugin_interfaces` 的一份常量或由 schema 生成，供
TUI 与 FFI 共用。

**I-12（低）Dart wire 消息模型部分字段没有类型化**（T11-12）。
`agent/ffi/dart_wire/lib/src/messages.dart:340`（`WireSync.messages`）、`:467`（`WireHelloAck.plugins`）、
`:503`（`WireAddModel.extraConfig`）、`:613`（`WireHostToolInfo.inputSchema`）、`:310`
（`WireDelta.fromJson` 兼容两套键名）：多数字段已类型化，嵌套结构仍用 `List<dynamic>` /
`Map<String, dynamic>`；`WireDelta.fromJson` 同时接受 snake_case 与 camelCase。建议收窄为具体
类型，键名兼容逻辑集中到一处并注明原因。

**I-13（低）ffigen 配置写死本机路径，生成物与头文件缺一致性检查**（T11-13）。
`agent/ffi/dart/ffigen.yaml:22-23` 的 `llvm-path` 固定为 `D:/0Acoolight/App/LLVM`；Dart 绑定
（`agentxx_ffi_bindings.dart:987` 的 `AGENTXX_FFI_API_VERSION = 7`）与 `ffi_api.h` 需人工同步
重新生成，没有校验两者一致的检查。建议路径改为环境变量或自动探测；在 `boundaries` 或构建脚本里
比对导出符号清单与 `AGENTXX_FFI_API_VERSION`。

### 10.3 重构建议（T11 §3）

- 按职责拆三个千行文件：`ffi_api.cpp` 只留导出与参数校验，`ffi_runtime.cpp` 拆成配置读取、
  状态机/收尾、日志搬运三块，`ffi_ops.cpp` 按 op 域拆多个源文件后由一张表引用。
- 配置键只保留一处定义：JSON 与 YAML 共用一个把键映射到 `AgentConfig` 的层，
  `FfiClientPluginOptions` 从解析结果构造。
- 合并 `FfiClientPluginService` 里的两条事件构造路径（`emitEvent(kind, payloadJson)` 要 parse 再
  emit，`emitClientUiEvent(kind, Json)` 直接 emit），统一接收 `Json`。
- 为 `dart_wire` 补最小测试（本地假 WebSocket 服务），覆盖重连、握手被拒、消息 JSON 往返。

### 10.4 疑似缺陷与风险（T11 §4）

- `ffi_client_plugin.cpp:53-56` 约定插件回调都在 client io 线程，`emitClientUiEvent` 直接调
  `endpoint->emitEvent` 不做投递；但管理器内部有 `workerPool_`（`client_plugin_manager.h:1642`），
  若有回调从工作池线程进来就是跨线程调用 FFI 回调（待核实）。
- `CallRegistry` 的 `steady_timer` 与 `~CallRegistry` 只置标记和 cancel，实际 timer 对象由
  `io_context` 生命周期约束，收尾顺序不对会拖住析构（待核实与 `ffi_runtime.cpp` 收尾顺序的关系）。
- `~FfiClientPluginService` 只做 `manager_.reset()`；若 `start()` 从未调用或 client io 未运行，
  `loadAsync` 不会执行，`loaded_` 一直为 false，snapshot 无错误提示。
- `ffi_client_plugin.cpp:389-419` 的 `fullIdOf` 把任何含 `.` 的 id 当全名，插件短名含 `.` 时无法
  按短名找到；歧义与未找到都返回空串，`requestContent` 只写 debug 日志。
- `toolRowJson` 折叠分支用 `matched = !result.text.empty()`，只渲染装饰（`isDecor`）而无文本的
  条目会被报成未匹配（待核实）。
- 收尾等待时间分散：`ffi_runtime.cpp:638` / `:674` 与 `ffi_client_plugin.cpp:344` 的
  5s/25s/25s 固定值叠加后最坏耗时不可控，且除日志外没有进度反馈。
- `FfiPluginUiAdapter::onContentUpdated`（`ffi_client_plugin.cpp:125-147`）在事件回调里调
  `uiContentSnapshot()` 并遍历全部内容找一条；内容多时每次更新都有额外拷贝。

### 10.5 与其他模块的耦合（T11 §5）

- 依赖 `plugin/client/client_plugin_manager.h` 的 `ClientPluginManager`、`PluginUiAdapter`、
  `uiContentSnapshot` / `uiRegistrySnapshot` / `toolRenderCache`；管理器接口变化直接影响 FFI 与
  Dart 绑定。
- 依赖 `plugin::plugin_interfaces` 的接口名和 `plugin::registerBuiltinToolRows`，与 TUI 客户端
  共用同一套内置工具行与接口声明。
- `ffi_api.cpp` 的 `agentxx_ffi_client_ui_*` 与 `agentxx_ffi_call` 是 `agentxx_ffi_bindings.dart`、
  `ffigen.yaml`、`ffi_symbols.map` 的源；`AGENTXX_FFI_API_VERSION`（7）、导出符号数（33）要三处一致。
- wire 侧依赖 `agent/io` 的消息类型（`WireReply`、`WireModelList`、`WirePermissionState`、
  `WireHostToolCall` 等）：新增 wire 消息要同时改 `FfiClientAgentIO::onPeerMessage`
  （`ffi_client_io.cpp:280` 起约 150 行分派）和 `dart_wire/lib/src/messages.dart` 的
  `parseWireMessage`。
- `ffi_ops.cpp` 的 `cli.exec` 走 `ControlPlane::runCommandEnvelope`；`buildConfigs` 与 YAML 配置
  层（`config-keys.md`）是两份映射。
- 测试 `agent/test/test_ffi_c_api.cpp` 覆盖 33 个导出、取消与事件回调内调用，新增导出或改结构体时
  是主要验证点。

## 11. 支撑模块（T12：event / feature / store / ui_desc / util）

### 11.1 现状

- T12 组（43 文件 / 13203 行）逐行通读完成（报告在临时目录 `review/T12_support_modules.md`）。
- 五组：event（9）提供 EventBus 的三类流（单向 / 请求响应 / 定时）与 EventHub 的有状态事件表
  （记录、历史值、等待者、定时源、广播镜像与 `Topic::HubValue` 发布）；feature（9）实现功能埋点
  三层结构（`PointBase`、`ProvidePoint<TReq,TValue>`、`JsonProvidePoint`、`Registry`、值缓存）；
  store（5）提供 `StoreRef`、`ShareStoreBackend` 抽象与 `ValueStore`；ui_desc（4）是中断表单描述
  `InterruptUi` / `InterruptUiBlock` 的 JSON 双向映射、与 `pluginxx::ui` 组件互转、纯文本降级与
  预设；util（16）放取消令牌适配、异常分类与 `catchError`、视觉空白判断、名称查找、`Json` 与
  `neograph::json` 桥、`KeyMetrics`、`SettingsDb` + `SqliteDb`、`TaskScope`、
  `autoFixToolArgsTypes` 与 `ToolResult`。

### 11.2 问题清单

**J-1（高）插件层结果的产出方标记缺失或过粗，按插件清缓存与清置空都不生效**（T12-1）。
`feature.cpp:545`（置空分支不写 `out.by`）、`:556` / `:566`（`out.by = "plugin"`）、`:281` /
`:632`、`value_cache.h:147`：走 `runPluginLayer` 得到的值归属一律写 `"plugin"`，置空时 `out.by`
为空；`removeImpls(owner)` 用 `invalidateCacheOf(owner)` 按 `by == owner` 精确清除，置空标记只记
非空 `outcome.by`。插件卸载/禁用后旧值仍会命中。建议插件层回答带真实归属（`plugin:<名>` 或实现行
id），置空分支同样写 `out.by`；`removePointsOwnedBy` / `removeImplsByOwner` 目前在本模块无调用点，
插件卸载路径要一并复查。

**J-2（中）`ImplSpec::CancelFn` 从未被调用**（T12-2）。
`feature.h:155` 说明“到点超时或调用方放弃时由主程序调用”，但 `feature.cpp:251` / `:265` / `:415`
起只把 `cancel` move 进 `ImplEntry`，全文件没有调用点；`runOneImpl` 超时分支只记日志并返回
`nullopt`。实现方拿不到取消通知，异步工作可能继续跑。建议超时与调用方放弃路径补调
`entry.cancel()`；若不需要，删除字段并改文档。

**J-3（中）`countTokens` 的身份串漏掉 `tool.id` 与多媒体附件，按身份缓存会命中旧值**（T12-3）。
`points_context.cpp:50` 的 `estimateMessages` 计入 `tool.id`、`image_urls`、`audio_urls`、
`video_urls`，但 `:72` 的 `identityOf` 增量哈希只喂 role / content / tool.name / tool.arguments
（`countThinking` 另加标记）。该点用 `CacheMode::ByIdentity` 并带 in-flight 合并；同文本只多一张图
时身份串不变，直接返回旧 token 数，影响压缩阈值判断。建议估算与身份共用一份字段遍历（或对规范化
请求 JSON 做哈希），并补测试。

**J-4（中）in-flight 等待方在 `resetState` / `clearImpls` 时收不到唤醒，定时器留在表里**（T12-4）。
`feature.cpp:192-196` 的 `resetState` 直接 `inFlight_.clear()`，不发结果也不取消 `waiters` 里的
定时器（`:296`、`:717` 起）；等待方超时退出后 timer 仍挂在 `slot->waiters`。无 timeout 的等待
协程会挂住；并发等待会累积 timer 对象。建议清表前对每个 slot 用失败/取消结果走
`publishInFlight` 唤醒；等待方超时时把自己从 `waiters` 摘掉。

**J-5（中，待核实）后台任务完成处理会把控制流异常重新抛出**（T12-5）。
`task_scope.cpp:26` 起 `spawn` 的完成处理调 `agentxx::util::catchError(..., onError)` 只给
`onError`，没给 `onRethrow`；`exception.h:160` 的 `catchErrorImpl` 对 `isControlFlow` 且无
`onRethrow` 会 `std::rethrow_exception`。任务以取消/中断结束（`cancelAll` 正是主动路径）时异常会
从 co_spawn 完成处理抛出，进入 io_context 的 run 循环。建议完成处理直接用
`classifyCurrentException` 分支记日志，或传 `onRethrow`。

**J-6（中）`SettingsDb::ensureOpen` 失败后保留半开连接，下一次直接当已打开**（T12-6）。
`settings_db.cpp:34-66`：`db_.open(dbPath_)` 成功后，`exec(kSettingsSchema)` / `ALTER TABLE` /
PRAGMA 抛异常被 `catchError` 吞掉并返回 false，但 `db_` 没关；下次 `ensureOpen` 第一行
`db_.isOpen()` 为真直接返回 true，表结构可能根本没建出来，后续读写持续报 SQL 错误。建议失败分支
先 `db_.close()` 再返回 false，或单独记“已初始化完成”标志位；`SqliteDb::open` 里 PRAGMA 失败也
应关闭后再抛。

**J-7（低）Store 后端把“读写失败”与“条目不存在”合并，内存分支 `lastId` 与注释不符**（T12-7）。
`share_store_backend.h:25-43`、`value_store.h:80` / `:86`、`value_store.cpp:117` 起：
`getShareStoreItem` / `updateShareStoreItem` 返回 `nullopt` 同时表示打开/写库失败与条目不存在，
`ValueStore::replace` 两种失败都返回 `false`；`lastId` 内存分支返回 `namespaceData.lastId`，
条目全被容量淘汰后仍是历史最大值，而注释写“没有条目返回 0”。建议后端返回值改带状态的
`expected`（至少拆出 NotFound / Failed），统一两分支 `lastId` 语义并修正注释。

**J-8（低）`KeyMetrics` 导出 JSON 的取消计数键大小写不一致**（T12-8）。
`observability.cpp:228` / `:257` / `:296` / `:324`：`turns["Canceled"]` 与 `tools["Canceled"]`
首字母大写，同层其它字段与 `async_work["canceled"]` 都是小写；`base_agent.cpp:2267` 的局部变量
也叫 `Canceled`。按统一小写键解析诊断 JSON 的脚本会取到空值。建议统一改成 `canceled`，并检查
引用这些键的测试与文档。

**J-9（低）中断块 JSON 读写不对称，组件互转反复解析 JSON 且未捕获异常**（T12-9）。
`interrupt_ui.cpp:331` / `:844` / `:855`（`blockOf`）、`:175` 起（`fromJson` / `toJson`）：
`fromJson` 兼容 `data_url` / `max_height` / `mode` 旧键，`toJson` 只写驼峰键；`toJson` 的条件
`kind == "progress" || progressValue > 0 || progressTotal > 0` 会让非 progress 块也带上
`value` / `total`；`blockOf` 对 `item.valueJson`、`opt.valueJson` 的 `Json::parse` 没有
`catchError`。建议读写共用一张字段表，互转传结构化 JSON，解析处包 `catchError`。

**J-10（低）重入保护只覆盖 `call`，与注释说法不符**（T12-10）。
`feature.cpp:762-776` 的 `guardBusy = req.viaCall`：只有 `viaCall` 才往 `activeCallers_` 登记，
`ask`（以及实现内部再 `ask` 同一点）不登记，而注释写“它把任何环路变成一次有边界的失败”。建议把
`ask` 也纳入重入登记，或限定递归深度并同步修正注释。

**J-11（低）布尔文本的取值规则两处不一致**（T12-11）。
`interrupt_presets.cpp:18` 的 `boolFromString` 把任何非空且不在 `false/no/n/0/off` 的文本当真；
`interrupt_ui.cpp:476` 的 `interruptValueBool` 只认 `true/yes/y/1` 为真；`tool_args_fix.cpp` 的
`parseBoolText` 第三套集合（含 `on/enable/disabled`）。建议布尔文本解析收敛到一个公共函数。

**J-12（低）重复 id 声明 JSON 点时返回一个点表里查不到的新点**（T12-12）。
`registry.cpp:43-53` 与 `registry.h:57-70`：`provideJson` 遇到已存在 id 记错误日志后仍新建
`JsonProvidePoint`，`addPoint` 把它放进 `storage_` 并返回引用，而 `byId_.try_emplace` 保留旧点；
`provide` 模板同样。调用方拿返回引用再 `addImpl`，实现清单看不到、`ask` 也不走。建议冲突时返回
已有对象或明确的失败，不要返回未注册对象。

**J-13（低）`SqliteDb::close` 忽略 `sqlite3_close` 返回值**（T12-13）。
`sqlite.cpp:67-75`：直接 `sqlite3_close` 后把 `db_` 置空；仍有未 finalize 的语句时返回
`SQLITE_BUSY`，连接不释放、句柄丢失。建议改用 `sqlite3_close_v2` 或检查返回值并记日志。

### 11.3 重构建议（T12 §3）

- `PointBase` 把运行状态（`ValueCache`、`disabledBy_`、`inFlight_`、统计）拆成独立成员对象，点位只留
  id、选项与实现表；`feature.h` 796 行里模板与长注释占多数。
- 排序规则（层 → 优先级 → 登记顺序）写成一份比较函数，`effectiveBy`、`orderedPluginImpls`、
  `listJson` 共用；`effectiveBy` 直接用排序结果首项。
- 插件层入参（`runPluginLayer` 的 `payload`）与本地实现的 `buildCallJson` 用同一个构造函数。
- `TokenEstimator` 的估算字段与身份字段改为同一份字段表驱动；`summarizeIdentity` 照此办理。
- `InterruptUiBlock` 的约 40 个字段与 JSON 映射按 kind 分表或拆子结构；`preset` 的块构造 helper 与
  三个模板分成两个头文件。
- store 层返回值拆出“不存在 / 写失败”，`MemoryStore` 与持久化分支的 `lastId` 行为对齐。
- `TaskScope` 改用共享状态对象，完成处理只持 `shared_ptr` 与 id，不再捕 `this`；`awaitIdle` 用
  事件通知代替 2ms 轮询。
- `SettingsDb` 打开失败后清理连接；`feature.cpp` 的 `runResolve` 约 200 行，可拆参数校验、等待方
  路径、发起方路径三个函数。

### 11.4 疑似缺陷与风险（T12 §4）

- feature：实现抛取消/中断异常时 `invokeImpl` 的 `catchErrorAsync` 没有 `onRethrow`，控制流异常
  会原样重抛（`exception.h:160`），与 `feature.h:150` 的说明不符（待核实）。
- feature：`finalize` 写缓存的条件是 `mode == Latest || !identity.empty()`（`feature.cpp:600` 附近），
  `ByIdentity` 且身份为空时既不写也查不到。
- ui_desc：`InterruptUiSegment::fromJson` 等直接 `j.value<T>`，没有先判 `j.is_object()`。
- ui_desc：`interrupt_ui.cpp` 包含 `utilxx/diff_util.h` 但差异文本由本地 `diffPlainText` 生成，
  疑似残留 include。
- store：`ValueStore` 只在内存分支加锁，持久化分支的线程安全取决于 `ShareStoreBackend` 实现。
- util：`TaskScope::spawn` 的完成处理捕 `this`；`base_agent.cpp:2265` 走 `cancelAll` + `awaitIdle`，
  若 `awaitIdle` 超时后对象被销毁，仍在运行的任务完成时会访问已释放的 `entries_`（待核实）。
- util：`KeyMetrics::noteFirstToken` 先 `exchange(true)` 再判 `turnStartSteadyMs_ <= 0`，若调用顺序
  变成“先 token 后 start”则这一轮 TTFT 漏记（待核实调用顺序）。
- feature：`PointBase::addImpl` 不设条数上限，插件频繁注册不同 owner 时清单持续变大。

### 11.5 与其他模块的耦合（T12 §5）

- feature ↔ plugin：`base_agent.cpp:443-452` 把 `PluginManager::emitPoint` 接到
  `Registry::setPluginEmitter`，`setPluginImplProbe` 依赖能力表的 `has`；插件实现行的归属、注销
  路径与 J-1 直接相关。
- feature ↔ event / middleware：`warnIfCorePointMisnamed` 调 `validateFeaturePointId`；点 id 与能力
  id、事件命名共用同一套前缀约定；`registerContextPoints` / `registerMediaPoints` 由压缩中间件与
  BaseAgent 在加载期调用。
- store ↔ agent：`ShareStoreBackend` 由会话库实现（`session.db` 的 `store` 表）；share store 工具、
  事件结果与后台任务写入都经 `ValueStore`，写失败返回 0 的语义需要调用方一致处理。
- ui_desc ↔ pluginxx::ui：`itemOf` / `blockOf` 依赖 `parseBlock` / `parseBlocks` / `plainText` 与
  生成的 kit；`agent/schema` 的 `ui.def.json` 字段变化要同步这里的映射与 `interrupt_presets.h`。
- util ↔ neograph / pluginxx：`exception.h` 在首次 `classifyCurrentException` 时向 `utilxx_base`
  注册进程级追加分类器并转换 `utilxx::CanceledException`；`cancel_adapter.h` 在图节点、工具与插件
  操作边界互换两套取消令牌。
- util ↔ toolcall / 展示层：`autoFixToolArgsTypes` 被执行节点与展示行同时使用；`ToolResult` 的
  `metadataPayloadJson` / `fromParts` 是跨 C ABI 两段传输的分界。
- util ↔ 诊断：`KeyMetrics` 由 `base_agent`、事件中心、后台任务、展示窗口调用，
  `observability.cpp` 的 JSON 键名（J-8）被诊断输出与相关文档引用。

## 12. 图节点包装与工具层（T13）

### 12.1 现状

- T13 组（31 文件 / 9396 行）逐行通读完成（报告在临时目录 `review/T13_nodes_tools.md`）。
- 两半：`agent/lib/src/nodes/` 把 neograph 节点包成 agent 节点（`wrap_handle.h` 的
  `WrapHandleBaseNode<T>::run` 统一 start → baseRun → end；`modelcall.cpp` 1428 行；
  `toolcall.cpp` 1686 行；`agentcall.cpp` 仅中间件回调分派；`graph_conditions.cpp`；
  `session_context.cpp`；`llm_error.cpp` 错误分类表）；`agent/lib/src/tools/` 是工具层
  （`XXToolBase`，参数与结果都是 `utilxx_base::Json`，`execute_async` 为异步入口，
  开关经 `neograph::Tool::extra` 的字符串传给 `toolcall` 节点）。
- 数据流：模型参数 → `toolcall.cpp:659` 注入 `sessionId` / `tool_call_id` →
  `execute_async` → `ToolResult`；子代理走事件总线请求-响应主题。

### 12.2 问题清单

**K-1（高）`git worktree remove` 用的仓库根与会话绑定时不一致，必然报错**（T13-1）。
`git_worktree.cpp:544` 的 `remove` 拿 `effectiveDir`（已绑定时就是 worktree 自己的目录）调
`fw::repoRoot`（`worktree.h:307` 的 `git rev-parse --show-toplevel` 在链接工作树里返回该 worktree
自己的顶层），期望路径变成 `{worktree}/.agentxx/agent/worktrees/{name}`，与 `listWorktrees` 给出的
 `{主仓库}/...` 对不上；同文件 `status` 分支已改用 `knownRepoRoot`。会话一旦绑定 worktree，`remove`
一律失败。建议 `remove` 与 `status` 共用同一个仓库根来源，函数签名里把“仓库根”与“worktree 目录”
分开传。

**K-2（高）subagent 的目标会话参数 schema 写 `session_id`、代码读 `sessionId`，两个方向都出错**（T13-2）。
`subagent.cpp:220` / `:320`（schema）、`:380`（`parseTask`）、`:470`（转发）、`:79` / `:111`：
`get_definition` 对外声明 `session_id`，解析侧只读 `sessionId`；而 `toolcall.cpp:659` 给每次工具调用
注入顶层 `sessionId`（父会话 id），单任务模式下 `parseTask(arguments)` 直接读顶层，把注入的父会话
id 当子代理目标会话转发。模型按 schema 传 `session_id` 静默无效；单任务调用可能让子代理跑进
父会话上下文。建议把“父会话 id（注入）”与“子代理目标会话（模型参数）”分成两个键，schema 与解析
共用同一常量。

**K-3（高）`ToolcallWrapNode::execTool` 是无人调用的第二套 prepare→run→finalize 入口**（T13-3）。
`toolcall.cpp:1143` 的 `execTool` 在全仓库无调用方，但 `config.h:514` 与 `tools/tool.h:79` 的注释
仍指向它；它不做中断缓存命中、动态插件工具查找、`sessionId` / `tool_call_id` 注入、`parallelSafe`
判定与权限复验，且带 `assert(false == session_id.empty())`。建议删掉 `execTool` 与指向它的注释；
确有需要就改成调 `prepareToolCall` 的薄包装。

**K-4（中）`runToolBatch` 的取消分支丢状态，子协程仍持有 `this`**（T13-4）。
`toolcall.cpp` 的 `runToolBatch`：子协程以 `asio::detached` 绑定各自的取消信号，父协程等不到时先
返回再 `emit` 取消，子协程继续推进并访问节点成员；取消路径没有把 `state->interrupted` 写回
`outInterrupted`（正常路径有）。建议子协程用 `co_spawn` 完成令牌跟踪，父协程 `co_await` 全部结束
再返回；取消分支补齐状态回传。

**K-5（中）后台任务工具的权限检查在没有应答方时直接放行**（T13-5）。
`async_tools.cpp` 的 `AsyncRunTool` 提交前发 `ReqToolPermissionCheck`（超时 0ms），只在
`resp.has_value() && !resp->allow` 时拒绝，超时或无订阅方时放行。客户端未连接、权限插件未加载时
权限检查形同不存在。建议把“无应答”按拒绝处理并给出错误文本，或按配置默认值决定。

**K-6（中）`modelcall.cpp` 单函数过长，统计逻辑重复**（T13-6）。
`modelcall.cpp:1-1430`：`onReceiveToken` ≈250 行、`build_params` ≈250 行、`repairMessages` ≈330 行、
`baseRun` ≈250 行；`repairMessages` 里 `message_length` / `system_prompt_hash` 的统计段落与匿名
命名空间的 `updateMessageCheckInfo` 几乎逐字重复；`build_params` 里稳定段与 debug 前缀两段各算
一遍 system + 工具定义的 FNV 哈希。建议请求参数拼接拆成独立对象，诊断统计收进一个函数，两段
哈希合并成一次。

**K-7（中）`agentContext.lock()` 判空不统一**（T13-7）。
`modelcall.cpp`（`onReceiveToken`、`baseRun` 直接 `agentContext.lock()->…`）、`tools/async_tools.cpp`
四个 `get_definition`、`tools/async_emit.cpp`、`tools/share_store.cpp`、`tools/subagent.cpp:161`：
同一文件里有的先看 `expired()` / `!ptr` 再解引用，有的直接 `->`；`agentContext` 是 `weak_ptr`。
agent 销毁后 `get_definition` 会直接崩溃。建议在 `XXToolBase` 提供 `lockAgentContext()`。

**K-8（中）工具开关以字符串形式挂在 `neograph::Tool::extra` 上**（T13-8）。
写入侧 `tools/tool.cpp:59-63`（`autoSummaryOutput` / `maxRetry` / `repeatCallCheck` /
`supportsParallel` 写成 `"true"` / `"false"`），读取侧 `nodes/toolcall.cpp` 的
`isParallelSafeTool` / `runToolCallBody` / `finalizeToolCall` / `prepareToolInvocation`：键名与取值
都是字面量，没有共享常量；`XXToolBase` 的 5 个位置参数（`XXToolBase(name, ctx, false, false, 0,
false, false)`）随处可见。建议定义键常量与 `toolFlag(tool, key)` 读取函数放 `tools/tool.h`；
`XXToolBase` 构造改具名选项结构体。

**K-9（中）参数名大小写兼容写了多套实现**（T13-9）。
`tools/async_tools.cpp`（`delayMs/delay_ms`、`queueTimeoutMs/queue_timeout_ms`、
`runTimeoutMs/run_timeout_ms` 手写三遍，`AsyncAwaitTool` 一遍，`AsyncManagerTool` 又抽了 `intArg`）、
`tools/subagent.cpp:380`、`tools/share_store.cpp`（去重 key 只认字符串 id，`shareStoreIdText` 还认数字）：
每个工具各自处理 snake_case 与 camelCase 两种写法，容忍度也不同。建议抽一个按别名列表取值的公共
帮助函数。

**K-10（中）subagent 结果一律按成功返回，失败只能靠文本判断**（T13-10）。
`subagent.cpp:537-555` 所有出口都是 `ToolResult::ok`，`registerOnBus` 的 `res.status != Ok` 分支
永远走不到；多任务按 key 取结果，某个任务没有对应 key 就不放进数组，只剩一个结果时又被当成单任务
纯文本返回。上层无法用 `ToolResult::status` 区分成败，多任务位置对应关系会丢。建议按任务顺序补齐
占位，多任务始终返回数组，失败任务在结果里带标记。

**K-11（中）会话上下文读写里留着旧图引擎形状**（T13-11）。
`nodes/session_context.cpp` 的 `appendSessionMessages` 追加后发 `CHANNEL_WRITE`，channel 仍写
`"messages"`（图状态里已无 `messages` 通道，这条事件不再有接收方）；`appendUserViewMessage` 直接
`session->io->sendToPeer(delta)`，绕过 `SessionRuntime` 的缓冲、关注状态与重连重放。建议删掉
`CHANNEL_WRITE` 那段，改为走会话统一的 delta 出口。

**K-12（中）`XXToolBase::execute` 的同步桥接自建 `io_context`**（T13-12）。
`tools/tool.cpp` 的 `execute` 在调用线程上新建 `io_context` + `co_spawn` + `io.run()` 并阻塞运行，
而 `execute_async` 内部 await 的对象多半绑在别的 executor（会话 io、线程池、定时器）上；若调用
线程正是对方 io 线程则直接卡死（待核实调用方）。建议图引擎侧只保留 `execute_async`，去掉同步入口。

**K-13（低）死代码与兼容残留集中**（T13-13）。
`nodes/toolcall.cpp` 的 `defStdoutLogOnToolcallEnd` 仍读 `result.writes`（该字段已不产生内容，只打
“Empty Result List”，由 `code_agent.cpp:174` 调用）；`prepareToolInvocation` 的 `cancelToken` 形参
只剩 `(void)cancelToken;`；`tools/tool.cpp` 的 `createSummarizationToolHandle` 里 20 行注释掉的
示例；`tools/share_store.cpp` 继续显式拒绝旧参数 `line_offset` / `line_limit`；`tools/worktree.h`
的 `statusSummary` 里 `for (auto* sep : {" [", " ["})` 两个字符串相同。建议一次清理掉。

**K-14（低）跨模块共用的解析函数内联在工具头文件里**（T13-14）。
`tools/subagent.h:85-150`（`parseSubagentBatchFromInterrupt`、`makeSubagentResumeKey`、
`renderSubagentStartedText`、`buildSubagentResumeValues`），使用方
`agent_runner.cpp:146-186`：agent 运行时反向依赖工具层头文件（还带 `events.h`、`middleware.h`、
`fmt/format.h`、`neograph/graph/cancel.h`）。字段清单在 `parseSubagentBatchFromInterrupt` 两个分支、
`subagent.cpp:375` 的 `parseTask`、`requestInterrupt` 的序列化里各写一遍，`get_definition` 里
同一份 8 属性 schema 也拼了两遍（顶层还少了 `result_id`）。建议子代理任务参数收成一处
（`SubagentTaskSpec` 结构 + `fromJson` / `toJson` + 由它生成 schema），放 agent 层。

### 12.3 重构建议（T13 §3）

- nodes 目录按职责拆文件：`modelcall.cpp` 拆出请求参数拼接、消息修复、重试循环；`toolcall.cpp`
  拆出调用准备、批量执行、结果定稿。
- 工具 schema 与参数解析由同一份描述生成（`subagent.cpp`、`async_tools.cpp` 都受影响）。
- `XXToolBase` 的开关改具名结构体 + 共享键常量，读取侧不再比较字符串字面量。
- 工具层统一提供 `lockAgentContext()`、参数别名读取、错误结果构造三个帮助函数。
- `llm_error.cpp` 是纯函数且已有 `test_llm_error` 覆盖，保持现状；关键词表可按类别拆成多张短表。
- `worktree.h` 706 行 header-only 同步 git 封装，建议头里只留声明、实现移到 .cpp。
- `subagent.h` 的四个自由函数移出工具头，改由 agent 层提供，反转 agent → tools 的依赖方向。
- 工具名与节点名（`agentxx_subagent`、`agentxx_async_*`、`"agent_end"` / `"llm"` / `"tools"`）
  散在多处以字面量出现，各留一处常量。

### 12.4 疑似缺陷与风险（T13 §4）

- `modelcall.cpp` 的 `repairMessages`：重复 `tool_call_id` 重命名后按 `k + 1` 偏移改结果 id，只有 1 条
  结果却有 2 次重复声明时不写回任何结果。
- `modelcall.cpp` 的 `baseRun`：重试退避的 `timer.async_wait` 没挂取消令牌，取消要等退避睡完（最长 60 s）。
- `modelcall.cpp` 的 `build_params`：注释说“保证只有一条 system 消息”，实际只在首条不是 system 时
  插入，中间位置的多余 system 不会清掉；动态段存在时每次请求都打一条 `XXLOGW`。
- `git_worktree.cpp`：`bindSession` 在 `sessions->get` 取不到会话时静默返回，`create` 仍按已绑定报
  成功；`create` 在 `sessionId` 为空时是 worktree 建好后才抛错；`remove` 结果里的 `name`（`:639`）
  取的是 `XXToolBase::name`（工具名），不是被删的 worktree 名；`bindSession` / `unbindSession` 用
  `asio::detached` 发权限隔离事件不等完成。
- `git_worktree.cpp`：取消只在步骤之间检查，单次 git 子进程（30 s 超时）打断不了。
- `async_tools.cpp` 的 `renderTaskList`：计数在 group 过滤前对所有条目累加，而明细有 50 条上限、
  `listJson` 只取 200 条，任务多时汇总与明细对不上。
- `share_store.cpp` 的 `sliceByLine`：`offset` 恰好等于总行数时报 out of range，空文本且 `offset=0`
  返回空串。
- `async_emit.cpp`：`public_publish` / `label` 只在新建事件时被读，事件已存在时传了也静默忽略。
- `subagent.cpp` 的 `registerOnBus`：服务 lambda 捕 `this`，析构里才 `unregisterFromBus`（待核实
  `unregisterServer` 是否等待进行中请求）；`get_definition` 无注册项时 `enum` 是空数组。
- `toolcall.cpp` 的 `finalizeToolCall`：`assert(false == session_id.empty())`，不带 sessionId 的调用
  在 debug 构建直接断言。
- `graph_conditions.cpp`：同一个求值 lambda 写了两遍（按 registry 注册与进程级 `once_flag` 注册）。
- `worktree.h`：`runGitImpl` 在 Windows 走 `proc.terminate`、其它平台 `::kill(-pid, SIGKILL)`。

### 12.5 与其他模块的耦合（T13 §5）

- `agent_runner.cpp:146-186` 直接调 `tools::parseSubagentBatchFromInterrupt` /
  `buildSubagentResumeValues`：agent 运行时依赖工具层。
- `middlewares/summarization.cpp:693` 经 `Topic::SubagentExecute` 请求，服务方是
  `SubAgentManagerTool::registerOnBus`（每个 agent 一条自己的 `EventBus`）；同文件 `:604` 起的
  手动压缩直派路径已改为 `host->spawnBatch`，两条路径并存。
- `toolcall.cpp:659` 给每次工具调用注入 `sessionId` / `tool_call_id`，所有工具的参数解析都依赖
  这两个键（K-2 就是被它影响的）。
- `neograph::Tool::extra` 上的字符串开关是工具层与 `toolcall` 节点之间的隐式约定
  （`tools/tool.cpp:59-63` 写，`nodes/toolcall.cpp` 四处读）。
- 节点名 `"agent_end"` / `"llm"` / `"tools"` 在 `modelcall.cpp` 的自动路由里写死。
- `toolcall.cpp` 的 `defStdoutLogOnToolcallEnd` 由 `code_agent.cpp:174` 调用。
- `nodes/session_context.cpp` 直接调 `session->io->sendToPeer`，绕开 `SessionRuntime` 的 delta 缓冲。
- 工具名 `agentxx_subagent`、`agentxx_async_query/await/manager` 以字面量出现在结果文本里。
- `nodes/llm_error.cpp` 的分类与 `config.h` 的 `llm.max_retry` 一起决定重试退避；`modelcall.cpp`
  把失败文本当 `errorKind` 写用量记录，而 `noteModelError` 用的是
  `llmErrorKindText(classifyLlmError(...))`，同一处两种写法。

## 13. 客户端核心（T14）

### 13.1 现状

- T14 组（32 文件 / 9245 行）逐行通读完成（报告在临时目录 `review/T14_client_core.md`）。
- 内容：`main.cpp`（启动与模式分派）、配置加载 4 个文件、控制面命令行 2 个文件、stdio / jsonl
  输入输出 4 个文件、运行模式衔接 `mode_runners.cpp`，以及训练、更新检查、剪贴板、控制台状态、
  打开链接等工具。
- 主流程：`main.cpp` 手写参数解析 → `loadLayeredConfig`（`config_loader.cpp:833`）读 base /
  overlay 两层 YAML 与 `.env`，在 YAML 节点层做列表段合并，再由 `config_loader_sections.cpp`
  的 11 个 `parse*Section` 填 `YamlAppConfig` → main 写进 `agent::AgentConfig`，然后按模式分支
  （本地 / 远端 × stdio / TUI、jsonl、`agentxx cli`、train）。

### 13.2 问题清单

**L-1（中）`main()` 约 700 行，各运行模式的配置组装与启动代码大量重复**（T14-1）。
`main.cpp:1260-1480`（模式分支）、`:1124-1167`（训练配置）、`:472` / `:575`（`dump*` 分支）：
本地 tui、本地 stdio、server、remote tui、remote stdio、train 各自重复 `logPrint*` 开关、
 dataDir / workDir 解析、`applyModelToConfig` / `applyPluginListConfig` / `applyServerRuntimeConfig`
调用；`dumpConfigAndExit` 与 `dumpDiagnosticsAndExit` 各自重复“new CodeAgent + co_spawn init +
 ioCtx->run()”。已看到漏点：`jsonl_mode.cpp:97` 自建 `AgentHost::create` 没传
`pluginWorkerThreads`。建议抽 `prepareRuntimeConfig(yamlCfg, mode)` 与公共启动壳；
`validateStartupConfig` 不要用渲染文本前缀 `line.starts_with("[fatal]")` 判级别。

**L-2（中）YAML 段的布尔 / 数字解析在各 parse 函数里各写一份，规则不一致**（T14-2）。
`config_loader_sections.cpp` 的 `parseModelSection`（`:18` 起，约 230 行）、`parseBasicOptions`、
`parseServerSection`、`parseEventSection`、`parseAsyncWorkSection`、`parsePermissionSection` 与
`config_loader_yaml.cpp` 的 `parseFullNumber`：`send_thinking` / `ssl_verify` 只认精确
`"true"` / `"false"`，`image_input` / `cache_control` 用 `toLower`，`subagent` / `worktree` 又手写
一套 5 种取值判断；`resolveEnvVars` 告警文案固定写 “model.key”。建议提供统一的 `readBool`、
`readNumber<T>`、`readDurationMs`，各段只列字段表；告警带上字段名。

**L-3（中）配置合并放在 YAML 节点层，默认值分散三处，两个加载的入口无生产调用**（T14-3）。
`config_loader.cpp:417`（`mergeKeyedSequence`）、`:705`（`loadYamlConfig`）、`:718`
（`loadYamlConfigLayered`）、`:833`（`loadLayeredConfig`）；`util/util.cpp:8`
（`buildDefaultConfig`）：列表段合并只在 YAML 节点层实现，“没有配置时用什么值”分散在
`AgentConfig` 构造函数、`parse*Section` 局部默认值与 main 的 `apply*` 三处；全仓库只有
`test_config_loader.cpp` 调 `loadYamlConfig` / `loadYamlConfigLayered`，生产只用
`loadLayeredConfig`；`buildDefaultConfig` 只设 `enableSessionStore = true`。建议删掉两个无生产
调用的入口，把默认值放到一处；`YamlAppConfig` 按段拆成小结构体。

**L-4（中）语言取值有多个来源，显式配置的 `language` 在 TUI 模式可能被覆盖**（T14-4）。
`main.cpp:430-436`（置 `languageExplicit = true`）、`:1277`（`config->language =
TUISettings::instance().languageCode()`）；`mode_runners.cpp:204` / `:438`（远端 stdio focus
`language = "en"`）、`:602`；`agent_stdio.cpp:269`（重发 focus 也写死 `"en"`）。yaml 显式
配 `language` 时 `languageExplicit = true`，但 `mode == "tui"` 分支无条件覆盖 `config->language`
（待核实 `TUISettings::languageCode()` 是否也来自该配置）。建议覆盖前判 `!config->languageExplicit`；
远端 stdio 带上实际语言参数。

**L-5（中）本地 / 远端 stdio 收到 EOF 后立即停止，不等进行中的轮次**（T14-5）。
`mode_runners.cpp:276-282`（`runLocalStdioUnifiedAsync` 输入循环结束后直接 `runtime->stop()`）、
`:460`（`runRemoteStdioAsync` 收到 EOF 直接 `transport->close()`）；对照 `jsonl_mode.cpp:34` /
`:145`，jsonl 模式会等 `hasActiveWork()` 变 false（最长 300 秒）再收尾。用户提交后按 Ctrl+D，
回答可能被截断且无提示。建议与 jsonl 一致，EOF 后等待当前轮次结束（设上限）。

**L-6（中）顶层协程用 `asio::detached` 启动且没包 `catchErrorAsync`，异常被静默丢弃**（T14-6）。
`mode_runners.cpp:219`（`runLocalUnifiedMain` 的 `co_spawn(clientCtx, coro, asio::detached)`）、
`:392` 与 `:470` 附近（`runRemoteStdio` / `runRemoteTui` 的 `co_spawn`）；对比 `train.cpp:178`
用了 `catchErrorAsync`。`asio::detached` 的完成处理丢弃参数，协程异常不打印也不影响退出码。
建议所有顶层协程入口统一套 `agentxx::util::catchErrorAsync`（记录并返回失败），再决定退出码。

**L-7（低）控制面 CLI：解析与错误码映射不一致，HTTP 客户端每个请求新建 `io_context`**（T14-7）。
`control/cli_runner.cpp:150`（`parseInvocation`）、`:266`（`exitCodeForReply`）；
`control/cli_client.cpp:61`（`doRequest`）、`:167`、`:258`、`:451`（`streamEvents`）：未知 `-` 开头
参数都收进 flags，`--json=true` 落进 `options` 而 `inv.json` 保持 false；`Invocation` 的选项既存
专用字段又存 `options` map；`CliExitCode::Protocol(5)` 在 `exitCodeForReply` 里没有分支；
`doRequest` 每个请求新建 `io_context` 并同步 `run()`，`streamEvents` 读超时 120 秒（待核实心跳）。
建议解析器只产出一种表示，给 `Protocol` 一个来源，抽 `enumerateRuntimeFiles()` 复用。

**L-8（低）运行模式的关闭等待与握手代码重复**（T14-8）。
`mode_runners.cpp:279` / `:335` / `:347` / `:612`（4 处 `while (x->running()) { steady_timer
20/200ms; co_await }`）、`:407` 与 `:528`（两份 `WireHello` capability 列表）、`:384-400` 与
`:484-493`（`runRemoteStdio` / `runRemoteTui` 相同的 io_context + co_spawn + run）：轮询间隔 20/200ms
硬编码；`WireHello` 的 capability 数组各写一份（stdio 少 UI 相关三项）；`kTuiInitialSyncTailCount`
（`:176`）与 `TUIClientAgentIO::kHistoryPageSize` 是两个独立常量。建议抽 `waitUntil` 辅助；
`WireHello` / `WireSessionFocus` 各用一个工厂函数。

**L-9（低）stdio 客户端使用进程级全局状态，多实例或测试互相影响**（T14-9）。
`io/stdio/agent_stdio.cpp:26-27`（`g_firstSessionDone`、`g_mcpCount` 等，永不重置）、`:216-230` /
`:280-310`（`onPeerMessage` 用字段是否存在区分 `WireHelloAck` 与 `WireReply`）；
`io/stdio/stdin_reader.cpp:39` 故意泄漏的单例（channel 绑定首个 io_context）；`mode_runners.cpp:71`
附近的 `static std::atomic<uint32_t> seq`。建议计数和首次标志收进 `StdIOClientAgentIO` 成员；
报文识别改看 type 字段；删除无用的 `StdinReader::available()`。

**L-10（低）更新检查的版本解析不处理 `+` 构建元数据，两个分支重复**（T14-10）。
`update_check.cpp:69`（`parseVersionTag`）、`:123`（`checkLatestRelease`）：`parseVersionTag` 只截断
`-` 后的预发布后缀，`v1.2.3+build` 会让 `from_chars` 解析 "3+build" 失败返回 `nullopt`；302
分支与 JSON 分支各自重复赋值、解析、`fillHasUpdate`；`cfg.sslVerify = std::nullopt` 依赖默认值。
建议解析前同时截断 `+`；两分支收尾合成一个 `finishResult(tag, url)`。

**L-11（低）`makeSubAgentConfig` 无任何调用方，且只复制 4 个字段**（T14-11）。
`util/util.cpp:18-33`、`util/util.h:12`：全仓库 grep 只有声明和定义；函数新建 `AgentConfig`，
只设 `model`、`agentName`、`agentNameView`、`systemPrompt` 和三个 logPrint 开关，权限模式、
白黑名单、`enableSessionStore` 等全部回默认值，`base` 为空时直接解引用。建议删除；若保留则
从 `base` 复制权限与常用字段并判空。

**L-12（低）Windows 控制台修复只记录输出代码页，失败也报 `repaired`**（T14-12）。
`util/console_state.cpp:39-75`（`ConsoleStateGuard::check`）：`outCp != CP_UTF8` 时先置
`fix.repaired = true` 再尝试 `SetConsoleOutputCP`，失败时 `needResync` 为 false 但 `repaired` 仍为
 true；`SetConsoleCP(CP_UTF8)` 改过输入代码页，但 `ConsoleStateFix` 没有输入代码页可恢复；
`consoleRealignSequence` 返回清屏 `\x1b[0m\x1b[2J\x1b[H`。建议 `repaired` 只在对应 API 成功时
置 true；记录并恢复输入代码页；清屏序列改为只定位光标重绘。

**L-13（低）`openUrlInBrowser` 用 detached 线程且不报告失败；剪贴板不判断终端**（T14-13）。
`util/open_url.cpp:23`（`isOpenableUrl`）、`:90` 附近（`openUrlInBrowser`）；`util/clipboard.cpp:10`
（Windows）、`:57`（OSC 52）：`openUrlInBrowser` 每次 `std::thread(...).detach()`，失败只
`XX_LOGW`，函数立即返回 true；`isOpenableUrl` 只认小写 `http://` / `https://`；非 Windows 的
剪贴板直接 `std::cout << "\x1b]52;c;..."`，不判断 stdout 是否为终端；Windows 的
`OpenClipboard(nullptr)` 失败一次就返回 false。建议返回动作结果，scheme 转小写，OSC 52 前判
 `isatty(stdout)`，Windows 做几次短间隔重试。

**L-14（低）训练模式从当前目录找项目根，超参硬编码，结束不关闭 agent**（T14-14）。
`train/train.cpp:25`（`findProjectRoot`）、`:55-75`（`runTrainingMode` 与固定超参）、`:108-125`
（`./training_testcases.json`）、`:171-203`（结束未调 `shutdownAsync`）：`findProjectRoot` 变量
叫 `exeDir` 但取 `current_path()`；`topK = 100`、`mutateCount = 5` 等全写死；先按目录加载
`resource/train/data` 再读相对路径 `./training_testcases.json`，读到就整份替换而不是追加；
`replacePlaceholders` 每个字段只替换第一次出现的 `{agentxx_root}`。建议项目根由参数指定或从
可执行文件位置推导；超参进配置或命令行；结尾统一 `shutdownAsync()`；占位符循环替换。

### 13.3 重构建议（T14 §3）

- 把 `main.cpp` 拆成参数解析 / 配置组装 / 各模式运行壳三部分；启动校验返回结构化结果，不再从
  输出文本判级别。
- 配置层三个入口合并为一个；`YamlAppConfig` 按段拆开；`config_loader_sections.cpp` 与
  `config_loader_yaml.cpp` 共享一套 `readBool` / `readNumber` / `mapChild` 辅助。
- `mode_runners.cpp` 的 4 个入口整理成“本地 / 远端 × stdio / TUI”的参数表加两个公共函数，
  去掉重复的轮询循环与协议构造。
- 客户端工具 `util/` 可单独成小目标：`console_state.cpp`、`open_url.cpp` 都有按平台编译的分支。
- 删除确定无用的代码：`makeSubAgentConfig`、`setupLocalUnifiedDirect` 里的空 `dynamic_cast` 分支
  （`mode_runners.cpp:206-209`）、`StdinReader::available()`。

### 13.4 疑似缺陷与风险（T14 §4）

- `main.cpp:1277` 覆盖 `config->language` 时未看 `languageExplicit`（见 L-4）。
- `mode_runners.cpp:219-235`：`runLocalUnifiedMain` 把 `agent` 按引用捕到线程；若
  `clientCtx.run()` 抛异常，仍可 join 的 `std::thread` 析构会调 `std::terminate`（待核实）。
- `runRemoteStdioAsync` 里 `io->runTransportLoop()` 是 detached 协程，会话结束只
  `transport->close()`，不等待接收循环退出（待核实）。
- `jsonl_mode.cpp:97` 自建 `AgentHost::create` 没传 `pluginWorkerThreads`。
- `cli_client.cpp:61`：`doRequest` 在 `timeoutSeconds <= 0` 时连接超时 10 秒、读超时 1 小时；
  `streamEvents` 的 120 秒读超时是否会被服务端心跳打断，待核实。
- `update_check.cpp` 的 `sslVerify = std::nullopt` 依赖 `RequestConfig` 默认值（待核实）。
- `console_state.cpp:49` 修改输入代码页后没有恢复路径（待核实）。
- `open_url.cpp` 的 detached 线程在进程收尾期间仍可能写日志（待核实）。

### 13.5 与其他模块的耦合（T14 §5）

- 配置类型直接复用 agent 侧结构：`YamlAppConfig` 存 `agent::PluginConfig`、`ModelConfig`、
  `McpServerConfig`、`PermissionMode`；`config_loader_sections.cpp` 调 `agent::parsePluginSides`。
- 本地模式控制面由 `agent::LocalHostRuntime` 启动：`local_host_runtime.cpp:235` 取
  `host_->controlPlane()` 并 `start()`；`main.cpp:1441` / `:1469` 丢弃 `setupControlPlane` 返回值
  是因为 `AgentHost` 自己持有 `controlPlane_`（`agent_host.cpp:840`）。
- `mode_runners.cpp` 依赖 `plugin::ClientPluginManager`、`registerBuiltinToolRows` 与两个 UI
  adapter（`CliPluginAdapter`、`TuiPluginAdapter`）；`agent_stdio.cpp` 拦截 `WireHelloAck` /
  `WireReply` 依赖 Wire 消息字段结构。
- `jsonl_mode.cpp` 与 server 模式共用 Wire 协议，它重复了 AgentHost 创建、插件加载、端点配置
  流程，与 `LocalHostRuntime::runMain` 部分重叠。
- `control/cli_client.cpp` 依赖 control 模块的 `listRuntimeFiles`、`isRuntimeFileStale`、
  `isLocalPeer`、`parse` / `chooseTarget`、`schemeStatus` 等。
- `agent_stdio.cpp` 用 `ConsoleStateGuard`（`util/console_state.cpp`），TUI 侧 `agent_tui.cpp:382`
  读取 `ConsoleStateFix::previousOutputCodePage`；`copyTextToSystemClipboard` 被 `agent_tui.cpp:127`
  与 `agent_tui_ui_actions.cpp:386` / `:405` 调用。
- `update_check.cpp` 依赖 `utilxx::HttpClient::getAsync`，由 TUI 启动时调用；`isOpenableUrl` 由
  TUI 打开链接前调用。

## 14. TUI 组件层（T15）

### 14.1 现状

- T15 组（21 文件 / 12027 行）逐行通读完成（报告在临时目录 `review/T15_tui_components.md`）。
- 组件层是 client TUI 的 ftxui `ComponentBase` 子类集合，分三类：常驻界面组件
  （`InputComponent`、`MessageListComponent`、`SidebarComponent`、`StatusBarComponent`、
  `SpinnerComponent`、`BannerArtComponent`）；弹窗（`overlays.h` 里 17 个类 +
  `FilePickerOverlay`，实现在 `overlays.cpp` / `overlays_model.cpp` / `overlays_panels.cpp` /
  `overlays_settings.cpp` / `file_picker_overlay.cpp`）；表单交互视图（`InterruptView`）。
- 数据与调用方向：组件读 `TUICtx`（`TUIRenderState`、`theme`、`frameState`、`sessionId`、
  `pluginManager`、`requestXxx` 回调）与 `TUISettings::instance()` 单例，动作经 `TUICtx` 上的
  `std::function` 回调或 `pluginManager->dispatchAction(...)` 上报。命中检测两套并存：多数弹窗
  `hits_.beginFrame()` + `hits_.add(...)` + `findClick`；滚动类弹窗走 `Scrollable::hitTestItem`
  + `matchUiHitRegion`；`InterruptView` 自己维护 `hits_` 向量。
- 文件规模：`message_list.cpp` 2764 行（`buildMessageBlock` 500+ 行、`itemKey` 近 200 行）、
  `interrupt_view.cpp` 1184、`overlays_model.cpp` 1121、`overlays_settings.cpp` 1021、
  `overlays.h` 1108、`overlays.cpp` 752、`file_picker_overlay.cpp` 638、`message_list.h` 554。

### 14.2 问题清单

**M-1（中）巨型文件与职责过载**（T15-1）。
`overlays.h`（17 个弹窗类 + `createUniversalOverlay`）、`overlays_settings.cpp:70`（6 个弹窗
塞一个文件）、`overlays_model.cpp:377`、`interrupt_view.cpp:300`、`message_list.cpp`：
`ModelConfigOverlay::buildItems` 约 250 行，`configOfValues` 约 140 行；`InterruptView` 同时是表单
状态库（`states_`）、布局引擎（`layoutForm`）、渲染（`build` / `buildProcessed` / `buildSummaryLine`）、
交互（`handleClick` / `handleKey`）和提交通道（`channels_`）。建议抽出 `overlay_popup.h` 与
每弹窗一对文件；`InterruptView` 拆成表单状态存储、布局、交互三块。

**M-2（中）弹窗几何与滚动按键多处复制且行为漂移**（T15-2）。
`overlays.cpp:163` 的 `overlayPopupSize` 只被 `overlays.cpp` 的 4 个类使用，其余 6 个弹窗各自重算
popupW / popupH；`ArrowUp/ArrowDown` 滚动块在 6 个类里手写，按键集不一致（About / Failed 无
PageUp / PageDown，ContextOverlay 有 PageUp / PageDown 无 Home / End）；`overlays_internal.h:14`
的 `overlayScrollByKey` 只被 4 个类调用。建议做一个 `OverlayScrollPanel`（Scrollable + 全部滚动键
+ 尺寸计算 + 外框），弹窗只提供标题、内容元素、`OverlayOptions`。

**M-3（中）中断描述每次调用都重新解析 JSON**（T15-3）。
`interrupt_view.cpp:300` 的 `resolveUi` 每次 `InterruptUi::fromJson(msg.interrupt->ui)`，`formItems(ui)`
再整份拷贝 blocks、逐个 `resolveLabel` 拼 `pluginxx::ui::Item`；`layoutForm`（`:355`）、
`handleKey`、`handleClick`（`:853`）、`confirm`（`:1075`）都调它，`estimate` 与 `build` 每帧各跑
一遍。建议按 `interruptId`（加描述文本哈希）缓存 `InterruptUi` 与控件项。

**M-4（中）`InterruptView` 的可写静态返回值与状态回收不对称**（T15-4）。
`interrupt_view.cpp:248` 的 `uiStateFor` 返回函数级 `static FormState fallback` 的可写引用；
`cancel` 里 `states_.erase(wireId)`，`confirm` 里不删，要等 `releaseChannel` 清理。建议返回指针或
`std::optional`，找不到就断言 / 返回 nullptr；`confirm` 后同样回收表单状态。

**M-5（中）渲染回调里塞副作用与每帧重建数据**（T15-5）。
`overlays_model.cpp:57` / `:888`、`overlays_settings.cpp:70` / `:494`、`overlays.cpp:529`：
`OnRender` 每帧 `hits_.beginFrame()` + `buildItems()` 逐条重建 `UiActionItem` 与 lambda；
`SessionSelectorOverlay` 每帧为每个会话 `formatDateTimeMilliseconds`；`SettingsOverlay` 每帧取插件
快照算 `keybindCount()`；`KeybindListOverlay` 每帧整份拷贝 `keybinds/keybindConflicts` 并两次
`sort`；`AboutOverlay` 每帧调 `get_builtin_plugins` + `pluginManager->list()`；`CustomOverlay` 每次
重建都 `parseBlocks(items_)` + `initFormState` + 写 `ownerGeneration_`。建议给数据加版本（会话
列表、插件代次、items 哈希），变化才重建；渲染只读。

**M-6（高）UI 线程同步做目录遍历与整文件 Base64**（T15-6）。
`file_picker_overlay.cpp:55` 的 `navigateToLocal`（构造时就调）同步做 `canonical`、
`directory_iterator`、每个文件 `entry.status()` / `file_size`、两次 `sort`；失败只写 `XX_LOGW`，
列表清空但 `currentDir` 已改成失败路径。`:243` 的 `confirmSelection` 在本地分支同步
`ifstream` 读整个媒体文件再 `base64Encode` 拼 data URL。建议目录与文件读取放后台任务（或改用
 agent 侧接口），UI 只接收结果；失败用一行错误文本显示。

**M-7（高）异步回调捕获裸 `this`**（T15-7）。
`file_picker_overlay.cpp:137` 的 `navigateToServer`：`requestServerListDir(..., [this](const
ServerListDirResult& res){ ... })`，弹窗在响应返回前被关闭（Escape 或上层替换弹窗）后回调写
已析构对象；`message_list.cpp:2661` 每次点击用 detached 线程调 `system` / `_wsystem`。建议回调用
`std::weak_ptr` 守卫，或按请求 id + 代次校验；线程任务改为受管理对象。

**M-8（中）弹窗关闭时机与状态写入不统一**（T15-8）。
`file_picker_overlay.cpp:243` 的 `confirmSelection` 末尾直接 `onClose_()`（`:546` 的 Escape 无
`postRedraw`）；`overlays_panels.cpp:438` 的 `ContextOverlay::OnEvent` Escape 同时写
`st.showContextOverlay = false` 又调 `onClose_()`；而 `SessionSelectorOverlay::requestClose` /
`flushActivation` 与 `UpdateNoticeOverlay::activateDownload` 都注释说明“必须在事件处理返回后再
关闭”。建议统一“请求关闭”约定（组件只置标志 + `postRedraw`，由 `TUIClientAgentIO` 在事件返回后
关闭并清状态）。

**M-9（中）提交失败只记日志，表单错误重复提示**（T15-9）。
`interrupt_view.cpp:1075` 的 `confirm` 先在状态快照里置 `Confirmed`、设 `interruptResult`、折叠
消息，再 `sendSubmit`（`:843`）；`channels_` 里没有对应项时 `XX_LOGD` 丢弃，界面仍显示“已确认”。
`overlays_model.cpp:660` 的 `submitForm` 先 `validateForm`，再手动对空名称调
`setControlTip(kNameId, errName)`，紧接着 `:734` 的 `configOfValues` 又返回同一 `errName` 作为
`errorText_` 并滚到底部。建议 `sendSubmit` 返回是否送达，失败时回滚状态或显示提示；名称校验只留
一条路径。

**M-10（中）折叠 / 命中状态按消息下标保存**（T15-10）。
`overlays_panels.cpp:259` 的 `expandedSet_.contains(i)`、`:519` 的 `toggleExpanded`；
`interrupt_view.cpp` 的 `onMessagesTrimmedHead`、`message_list.cpp` 的 `collapsibleBoxes_`：
`ContextOverlay::expandedSet_` 以 `contextMessages` 下标为键；消息裁剪时
`InterruptView::onMessagesTrimmedHead` 手工平移 `hits_` 与 `activeMsg_`。消息被压缩或整份替换后，
展开状态会套到别的消息上。建议折叠状态改用消息 id 或内容哈希作键；命中表的平移只留一个入口。

**M-11（低）异常被吞与 JSON 重复解析**（T15-11）。
`overlays.cpp:203` 的 `OverlayOptions::fromJson` 遇字段类型不符直接 `catch (...)` 返回默认值，整份
选项静默丢；`:330` 的 `createUniversalOverlay` 对 `extraJson` 解析两遍（TEXT 分支再 parse 取
`markdown`），CUSTOM 分支还要第三次；`overlays_panels.cpp` 的 `buildMessageBody` 在 `dump(2)` 外
包 `catch (...)`；`ctxMsgToolNames` 的 `tc.value("name", std::string{})` 未做类型保护。建议统一的
`tryParseJson` 返回 `expected` 并记日志，`extraJson` 只解析一次。

**M-12（低）测试辅助留在正式接口，死代码与重复的扩展名表**（T15-12）。
`overlays_model.cpp:719` 的 `submitByTest`（还留 `(void)closedBefore;`）、`cancelByTest`、
`setControlText`，`overlays_panels.cpp` 的 `boxOf`，`overlays_settings.cpp` 的 `downloadButtonBox`，
`file_picker_overlay.cpp` 的 `hitBox/itemBox/tabButtonBox`，`message_list.h` 约 20 个 public 测试
方法；`:229` 的 `guessMediaType` 未见调用，扩展名表在 `isMediaFile`（`:202`）、`guessMediaType`
与 agent 侧 `mediaTypeFromExtension` 三处各写一份；`capability_` 只用于标题文字。建议测试辅助
集中到 friend 测试类或 `#ifdef` 开关下；删掉 `guessMediaType`，统一用 agent 的
`mediaTypeFromExtension` / `mimeTypeFromExtension`。

### 14.3 重构建议（T15 §3）

- 弹窗公共层：外框、尺寸、滚动键、命中表统一成一个可复用对象（如 `OverlayScrollPanel`），弹窗只
  保留“数据 → 条目/元素”的转换与动作分发。
- 弹窗按文件拆分：`overlays.h` 按弹窗拆头，配一个共用 `overlays_common.h`；顺带删掉每个
  `overlays*.cpp` 顶部几乎相同的 20 多行 include（含 `windows.h`、`mach-o/dyld.h`、markdown 头）。
- 渲染只读：`OnRender` / `buildItems` 不重建数据、不写成员（`keybindCount_`、`ownerGeneration_`、
  `formItems_`），改为数据版本变化时构建。
- `InterruptView` 拆分：表单状态存储（按 `interruptId`）、布局（估算与渲染共用）、交互（点击 /
  键盘）三块；去掉可写静态返回值。
- 统一表单控件：`SessionSelectorOverlay` 的改名编辑是手写单行输入（无光标移动，提交不 trim），
  可共用 `handleFormKeyInput`。
- 界面文本：`overlays_model.cpp` 每个字段同时写 i18n key 和中文 fallback，建议 fallback 只留一份；
  `overlays_settings.cpp` 的条目 id 用裸字符串 `"theme"`，与其余弹窗的 `kXxxId` 常量风格不一。
- 测试入口：`*ByTest`、`boxOf`、`itemBox`、`hits_` 的暴露较多，可换成 friend 测试类 + 少量只读
  查询接口。

### 14.4 疑似缺陷与风险（T15 §4）

- `sidebar.cpp:49` 的 `removeTab`：删除 `activeTab_` 之前的 tab 时不调整 `activeTab_`，活跃页会
  指到别的 tab（待核实）。
- `message_list.cpp` 的 `handleAttachmentClick`：直接取 `msgs[h.msgIndex]->attachments`，同文件
  别处都有 `if (!m) continue`，这里没有判空（待核实）。
- `status_bar.cpp:127`：每个插件状态栏项每帧 `Json::parse(entry->dataJson)` 后再排序；同函数开头
  无条件解引用 `ctx_.frameState` / `ctx_.theme`，后段又判空。
- 多个函数对 `ctx_.theme` 的策略不一：`message_list.cpp` 的 `buildNavStrip` 用 `ctx_.theme ? ...`，
  同文件 `itemCount/itemKey/quickHeight/buildItem` 和其他组件无条件 `*ctx_.theme`；`input_bar.cpp`
  混用 `ctx_.frameState &&` 与 `*ctx_.theme`。渲染早期若 theme 为空会直接崩。
- `overlays_model.cpp:734` 的 `numberOf`：数值按 `int64_t` 截断，小数值会静默丢小数。
- `file_picker_overlay.cpp` 的 `itemIndexOfHitId`：`std::from_chars` 不检查尾部剩余字符，
  `"item/local/3junk"` 也会解析成 3（待核实）。
- `overlays_model.cpp` 的 `SessionSelectorOverlay::submitRename`：只判 `title.empty()`，不 trim。
- `overlays_panels.cpp` 的 `buildMessageBody`：每次重建都 `m.dump(2)` 整条消息 JSON。
- `message_list.cpp` 的 `reportDecorVisibility`：每帧扫全部消息并线性查
  `pluginRegistry->toolDecors`（`findToolDecor`）。
- `overlays.cpp` 的 `CustomOverlay::buildItems`：点击后 `ownerGeneration_` 才在重建时刷新，若重建与
  点击之间插件重载，`dispatchAction` 用的是上一帧代次（待核实）。
- `banner_art.cpp`：帧生成算法（距离场 + 两阶段变形）全在匿名命名空间，只暴露 `frameIndex()`，
  只能靠整帧文本比对验证；`spinner.cpp` 的 `config_` 与 `frames_` 两次 move 已核对安全。

### 14.5 与其他模块的耦合（T15 §5）

- 共享渲染与表单层：`ui_components.*`（`renderItems` / `renderItem` / `UiRenderCtx` /
  `UiRenderResult`）、`ui_hit.h`（`UiHitRegion` / `matchUiHitRegion`）、`plugin_ui_items.h`
  （`parseBlocks` / `initFormState` / `handleFormControlHit` / `handleFormKeyInput` /
  `validateForm` / `formValues` / `collectControlIds`）、`surface.h`。这些接口改动会同时影响
  17 个弹窗、消息列表和中断视图。
- 插件相关：`ctx_.pluginManager->uiRegistrySnapshot()`（多个弹窗每次重建都取快照）、
  `reportRegionSize(AGENTXX_CLIENT_OVERLAY_OWNER, ...)`、
  `dispatchAction(ownerPlugin_, owner, id, payload, ownerGeneration_)`。
- agent 侧数据形状：`middleware::InterruptUi` 与 `TUIMessage::interrupt`（`interruptId` /
  `interruptStatus` / `interruptResult` / `ui` / `collapsed`）由 agent 生产、client 解析，改字段要
  同时改两端并把 `ui` 当作版本化格式处理。
- 上层回调：`TUICtx` 上的 `requestServerListDir`、`requestMoreSessions`、`showToast`、
  `onAddModelWorker` 由 `TUIClientAgentIO` 提供；`TUISettings::instance()` 是全局单例，
  `SettingsOverlay` 直接写它并就地改 `*ctx_.theme`，`TUITheme` 的实际所有者分散在 `TUICtx` 与单例
  两处。
- 测试耦合：`agent/test/client/test_tui_*.cpp` 直接依赖 `submitByTest`、`cancelByTest`、
  `setControlText`、`boxOf`、`itemBox`、`tabButtonBox`、`downloadButtonBox` 等内部接口。

## 15. TUI 渲染与界面组件（T16）

### 15.1 现状

- T16 组（34 文件 / 8842 行）逐行通读完成（报告在临时目录 `review/T16_tui_render_ui.md`）。
- 对外只有 `ui_components.h` 一个入口：能力段（`tuiUiCapabilities` / `tuiHardwareCursorSupported`）、
  上下文 `UiRenderCtx`、产物 `UiRow` / `UiRenderResult`，以及渲染（`renderItems` / `renderItem` /
  `renderItemJson`）、测量（`measureItem` / `measureItems`）、表单交互（`handleForm*` /
  `validateForm` / `formValues` / `initFormState`）三组函数。实现分在四个 cpp：
  `ui_components.cpp`（能力段与按 kind 分发）、`ui_components_blocks.cpp`（表格、键值、层级列表、
  图表、按钮与列宽）、`ui_components_form.cpp`（控件读值与表单状态机）、`ui_components_base.cpp`
  （`spaces` / `colsOf` / `textOf` / `stackRows`），共享 `ui_components_internal.h` 的 40 多个
  `ui_detail` 自由函数。
- 一次渲染：描述 JSON → `pluginxx::ui::parseBlocks` → `adaptItems`（按能力段降级）→
  `uiValueRuntime().applyFrame` → `renderItemRows` 按 kind 分发 → 行模型；有命中区域的行再由
  `renderItem` 包一层 `OwnedReflect`。支撑件：`framework/` 下的 `TUICtx`、`TUIRenderState`、
  `TUISettings`、`UiHitRegistry`、`OwnedReflect`、`ModalContainer`；`lazy_scrollable.*` /
  `scrollable.*` 两个滚动容器；`markdown_block.*` / `text_layout.*`；`content_cache.*`；`model/`。

### 15.2 问题清单

**N-1（中）`renderItemRows` 单函数 620 行，`ui_components.cpp` 1630 行**（T16-1）。
`ui_components.cpp:664` 的 `renderItemRows`（约到 1470 行）与 `:383` 的 `renderListBlock`（约 280 行）：
20 多个 kind 用一条 if 链串在同一函数，各分支的缩进、命中区域、行数计算都在里面，只共用
`padRow` / `pushPlain` / `actionRegion` / `pushControl` 四个局部 lambda；容器类（Row / Column /
SizedBox / Padding / Block）各自重算 innerW 与缩进。建议拆成一组 `renderXxxBlock(item, ctx, out)`，
`renderItemRows` 退化成查表分发；把“算 innerW + 缩进 + 区域偏移”收成共用 helper。

**N-2（中）行数（高度）有两个来源，`measureItem` 的承诺对 Markdown / Diff 不成立**（T16-2）。
`ui_components.cpp:791`（Markdown 传 `estimateMarkdownLines`）、`:806`（Diff 传 `diffBlockLines`）、
`ui_components.h:13` 与 `:200` 的注释：除这两个块外 `row.lines` 都来自真实渲染的分支计数；
Markdown 走 cmark 语义的手写估算，Diff 自己数行，两者都不看渲染结果；头注释写“高度估算 =
各行行数之和；由 measureItem 走同一条渲染路径得出”。`row.lines` 被 `tui_plugin_ui_adapter.cpp:160`
当作 `ScrollItem` 高度，滚动锚点与“已到底”判定都吃它。建议行数统一成“渲染后实测”，或把估算
函数改为由 DomBuilder 生成的行数反推；至少把注释改成“Markdown / Diff 为估算”。

**N-3（中）表单控件状态的初始化抄成四份，字段集合不一致**（T16-3）。
`ui_components_form.cpp:206`（`initFormState`）、`:238`（`handleFormControlHit` 的 `tmp`）、
`:400`（`handleFormKeyInput` Tab 分支的 `tmp`）、`:495`（`validateForm` 的内联块）、`:530`
（`formValues` 的 `initFormState(form, {item})`）：五处各写一遍填 `selected` / `checked` /
`editText` / `edited`，其中 `validateForm` 那份少了 `edited = false`；三处为了初始化单个控件，
构造一个临时 `UiFormState` 递归初始化整棵树再取出一个。建议抽出
`void initControlState(const Item&, UiFormControlState&)` 一处实现，五处全改调它。

**N-4（中）数值校验接受 `inf` / `nan`**（T16-4）。
`ui_components_form.cpp:171` 的 `parseNumber`、`:178` 的 `validateNumber`、`ui_components_base.cpp:47`
的 `numText`：前两者用 `strtod` 加 `*end == '\0'` 判断，没有 `std::isfinite`；`nan` 与上下限的比较
全为假，因此通过范围校验；`numText` 对非有限值返回 "0"，界面值与提交值（`:545` 一带写
`Json(v)`）不一致。建议两处统一调一个 `parseFiniteNumber(text, ok)`，非有限值按非法输入
处理并给 tip。

**N-5（中）`renderTree` 的折叠键用已翻译的显示文本拼接**（T16-5）。
`ui_components_blocks.cpp:456`（`nodePath = path + label + "/"`）、`:461`（喂 `ctx.collapseExpanded`）、
`:479`（同一字符串当 `UiHitRegion.id`）：折叠键由“父路径 + 已翻译的 `label`”递归拼出，而同文件
`Collapse` 分支用的是描述层的 `item.id`。切换界面语言后所有折叠键变化，展开状态全部丢失；
同级同名节点键相同，折叠会互相影响。建议折叠键改用稳定标识（父节点的索引序列，或描述层给的
节点 id），显示文本只用于渲染；`Collapse` 与 `Tree` 共用同一个键构造函数。

**N-6（低）`validateForm` 无条件推进 `form.version`，每次校验让内容缓存整份失效**（T16-6）。
`ui_components_form.cpp:512` 的 `++form.version`：不管有没有控件被初始化或改动都递增；
`content_cache.h` 的 `UiContentKey` 含 `formVersion`。建议只在确实写了状态时递增，`validateForm`
只写 `state.tip` 时单独计数或直接在 key 里带 tip 数量。

**N-7（中）渲染路径上每帧按 warn 级别打印适配报告**（T16-7）。
`ui_components.cpp:1543` 的 `adaptItems`、`:1552` 的 `adaptItem`，调用点在 `renderItems`、
`measureItem`、`renderListBlock`（`:389`）：两个函数每次调用都把 `AdaptReport::notes` 逐条
`XX_LOGW("[tui] ui adapt: ...")`；`renderItems` 每帧对整棵树调用，`renderListBlock` 对 header /
footer / toolbar 再调一次，`measureItems` 每项调 `adaptItem`。描述里只要有一个需要降级的块，
就会按帧无限刷 warn 日志。建议按“描述来源 + note”去重只打一次（或改为 debug 级），`adaptItems`
不负责记日志。

**N-8（低）`renderListBlock` 自己再调一次 `adaptItems`，适配边界不完整**（T16-8）。
`ui_components.cpp:389` 的 `adaptedBlocks`，调用点 `:395` / `:404` / `:620`：注释写“库的 adapt
只下探 children，列表的 header/footer/toolbar 在这里补一次”。适配边界散在两侧：描述层以后把
`menu` / `itemMenu` / `toolbar` 也纳入 adapt，这次补适配就冗余；新增“非 children 子块字段”也
得记得在这里补一行。建议让描述层库的 adapt 走 `forEachChildVector(item)` 的统一下探，渲染层
删掉这次补适配。

**N-9（低）数字控件的 `sub` 语义用裸数字，且其余取值一律当成减**（T16-9）。
`ui_components.cpp:1372` 的 `addControlRegion`（登记 0=减 / 1=加 / 2=输入区）、
`ui_components_form.cpp:300`（`if (sub == 2)` 聚焦，`sub == 1` 加，其他按减）：渲染侧与事件侧
各写一份 0/1/2，事件侧用 `sub == 1 ? +step : -step` 收尾，`sub` 为 0、3、-1 时都会减一步。
建议在内部头里定义 `kControlSubDec` / `kControlSubInc` / `kControlSubEdit` 三个常量，事件侧改
`switch` 并对未知值返回 `None`。

**N-10（低）合并行的按钮命中区域假设文本左对齐**（T16-10）。
`ui_components.cpp:185` 的 `prefixCols = ctx.indent + displayWidth(textOf(textItem.text, ctx))`：
合并 Text + Button 时按钮侧区域按“文本显示宽度”右移，而 Text 分支在 `align == center / end` 时
会再补 `leftPad` 空白（`:727`）。按钮可点区域落在文本上、真实按钮位置没有命中。建议
`renderTextWithButton` 里向 Text 分支取回实际的 `leftPad`，或在 align 非 start 时直接放弃合并。

**N-11（低）每键入一个字符都重新收集整棵树的控件 id**（T16-11）。
`ui_components_form.cpp:343` 的 `handleFormKeyInput` 开头 `collectControlIds(items)`：只为
Tab / Shift+Tab 分支用到，却在每次按键时递归分配一个 `vector<string>`；同一函数里
`findControl` 又走一遍递归。建议把 id 列表与焦点下标交给 `UiFormState` 维护（状态变化时失效
重建），或把 Tab 处理拆成独立函数。

**N-12（低）小段重复与死代码**（T16-12）。
`ui_components.cpp:1160` 的 `blockPad.top = border ? 0 : 0;`、`ui_components_blocks.cpp:398` 的
`keyWidth` 两个分支都是同一个 `colsOf` 调用、`ui_components_base.cpp:96` 的 `tuiSpinnerFrame`
帧表是 `components/spinner.h` `kDefaultFrames` 的第二份拷贝、`ui_components_base.cpp:163` 的
`textOf` 与对外 `resolveText` 两条文案解析路径。建议删掉空语句与等值三元，`tuiSpinnerFrame` 改成
引用共享帧表，文案解析只留 `textOf` 一份并让 `resolveText` 直接转调。

### 15.3 重构建议（T16 §3）

- `ui_components.cpp` 拆文件（文本类 / 容器类 / 交互类 / 列表块），能力段与 `adapt*` 单独一个文件；
  `renderItemRows` 变成一次查表。目标是每个 cpp 回到 400–600 行。
- 行数来源统一（N-2）后，`measureItem` 的测算才有意义；现在它会为一份没人用的完整渲染付一次 cmark
  解析与 diff 计算。
- 表单状态机收成一个 `FormStateMachine`（含 Tab 焦点顺序缓存、`sub` 常量、数值解析），
  `ui_components_form.cpp` 只留渲染用的读值函数；并可把“适配 + 求值”的结果也按内容键缓存。
- 命中区域坐标计算在 8 处各自加偏移（`pushPlain` 的 `padCols`、`stackRows` 的 `dy`、
  `offsetBy(dx, dy)`、`offsetX + padTop`），建议把“容器内相对偏移”做成 Row 上的统一变换入口。
- 高度估算与折行实现是两套（cmark 语义手写估算 + `FlowText` 按词折行 + `wrapTextToLines` 按列
  硬拆），建议以 DomBuilder 的行数为唯一来源。
- `UiRenderCtx`（11 个字段，含 3 个 `std::function`）按值拷贝传进每个子项渲染点；建议拆成只读
  样式与可变回调两部分。
- `TUIRenderState` 三十多个字段整份 COW，建议把“点击引起的界面琐碎状态”从会话数据里分出去。
- `content_cache` 的 `get` 会就地清空上一次返回的 `UiContentRender` 引用，`registry` 用
  `const void*` 保存快照；建议返回 `shared_ptr<const UiContentRender>`、注册表指针换成带类型的句柄。

### 15.4 疑似缺陷与风险（T16 §4）

- `scrollable.cpp` 的 `ListView` Pass 1 对 `heights[i] < 0` 的子项全部测量，与类注释不符：首帧和
  宽度变化时仍会构建整个列表（待核实是否被上层限流）。
- `content_cache.cpp` 的 `get` 命中后原地 `entry.render = UiContentRender{}` 再重建，上次返回的引用
  在同一时刻被清空（待核实是否有跨帧持有）。
- `lazy_scrollable.cpp` 的 `ensureElement` 里 `itemCache_[index]` 未做越界保护，而下一行
  `hasCache_[index]` 有保护，两者不一致。
- `model/history_window.cpp:29` 的 `applyPage` 一开始就置 `loading_ = false`，`PageOutcome::NotLoading`
  永不返回；`sessionId_` 为空时任何会话的响应都被放行。
- `model/queue_mirror.cpp` 的 `clear()` 只清 `entries_` / `state_`，不清 `acks_` / `ackIndex_`。
- `ui_components_base.cpp:139` 的 `SpinnerGlyphNode::Render` 只写 `CellAt(box_.x_min, box_.y_min).character`，
  不检查框宽、也不自己着色；框宽为 0 但坐标仍在屏内时会多写一格（待核实）。
- `diffBlockLines` 在 `ctx.width <= 0` 时退回 `Terminal::Size().dimx` 读真实终端宽度，而
  `renderPluginDiff` 拿到的是 0：离屏渲染与真机的并排判定与行数可能不同。
- `renderTextWithButton` 只看“各自产出一行”就合并，没有校验文本行的实际起始列（N-10）。
- `layoutColumnWidths` 在最后一列不是弹性列时，按权重分配产生的除法余数不会分出去，总宽比预算
  少 1~2 列。
- `framework/tui_settings.h` 的 `db_` 是裸 `shared_ptr`，各 setter 在任意线程读写它，与“设置项都是
  atomic、读写无锁”的声明不一致；`setLanguageByCode` 又写了一遍 zh / en 匹配，与同文件的
  `matchSupportedLanguage` 规则不同。
- `framework/tui_state.h` 的注释“成员按对齐/尺寸从大到小排列”与现在的字段顺序不符；
  `framework/tui_settings.h` 的“默认动画等级: Ultra”注释与 `kDefaultAnimationLevel = High` 不符。
- `handleFormControlHit` 在 `sub` 越界时会先改掉 `form.focusedId` 再返回 `None`（待核实）。
- `renderProgress` 的 `showValue` 打的是 `ratio * 100` 加 `unit`：`unit` 不是百分号时数字与单位
  含义不符（例如 `unit="MB"` 会显示“50MB”）。

### 15.5 与其他模块的耦合（T16 §5）

- 与描述层库 `pluginxx::ui`：本模块消费 `Item` / `Capabilities` / `adaptBlocks` / `parseBlocks`，
  但 `renderListBlock` 自己补一次适配（N-8）；`kTuiBlockNames` 与 `gen::kControlKinds` 是能力声明
  的唯一来源。
- 与中间件：`itemFromInterruptBlock` 直接转调 `middleware::itemOf`，`kFormSubmitActionId` /
  `kFormCancelActionId` 等于 `middleware::kInterruptSubmitActionId` 一族，中断表单的“点击即提交”
  由 `UiRenderCtx::commitOnPick` 从 `components/interrupt_view.cpp:956` 注入。
- 与消息列表：`message_list.cpp:2520` 用行模型的行数求和做高度判断，`message_list.h:350` 有一条
  路径刻意不 measureItems；两条路径的行数算法需要一起改（N-2）。
- 与插件面板：`tui_plugin_ui_adapter.cpp:160` 把 `UiRow` 直接变成 `ScrollItem`（高度取 `row.lines`），
  `collapseExpanded` 由 `tui_plugin_ui_adapter.h:118` 的实现提供（折叠键的含义见 N-5）。
- 与滚动容器：`UiHitRegion` 的 `w <= 0` 表示延伸到右边界、`kNoBox` 提示默认 Box 会把 (0,0) 当
  命中，两条约定同时被 `lazy_scrollable.*` 与 `scrollable.*` 依赖。
- 与 markdown / 文本布局：`renderMarkdown` 返回的 `DomBuilder` 生命周期由 `UiRenderResult::builders`
  持有；`estimateMarkdownLines` / `estimateLines` / `wrapTextToLines` 三套行数规则同时被本模块与
  `components/` 使用。
- 与主题和 i18n：`tr()` / `trf()` 与 `TUISettings::instance()` 是进程级全局，一个进程内多个界面
  实例共享同一份语言与设置；`TuiSurfaceStyle::fromTheme`、`UiActionStyle::fromTheme` 与 `itemColor`
  三处都在把主题映射成颜色。
- 与事件中心 / 后台任务：`framework/tui_state.h` 里 `InterruptFormSubmit` 带进了
  `asio::experimental::concurrent_channel`。
- 与测试：`ui_capabilities` / `ui_snapshot` 覆盖能力段与快照，`tui_ui_items` / `tui_form` 覆盖渲染与
  表单，`test_boundaries.cpp` 校验能力段与描述层一致。

## 16. TUI 客户端 agent 侧（T17）

### 16.1 现状

- T17 组（19 文件 / 7341 行）逐行通读完成（报告在临时目录 `review/T17_tui_agent.md`）。
- `TUIClientAgentIO`（`agent_tui.h` 970 行；`agent_tui.cpp`）继承 `AgentIOBase`，持有 FTXUI
  screen/loop、`io_context ex_`、组件树、`TUIRenderState` 快照 `sharedState_` 与协议收发状态；
  实现按函数拆在 `agent_tui.cpp`（线程、组件树、帧循环）、`agent_tui_endpoint.cpp`（协议与应答）、
  `agent_tui_ui_actions.cpp`（弹窗与界面动作）、`agent_tui_update.cpp`（更新检查）、
  `tui_sidebar_content.cpp`（Info/日志侧边栏），共用工具放 `agent_tui_internal.h`。
- 插件界面由 `TuiPluginUiHost`（6 个 `std::function`）、`TuiPluginUiState`（10 个成员）、
  `TuiPluginUiAdapter`（内容缓存、侧边栏点击与表单、动画定时器）组成；`TuiPluginAdapter` 实现
  `PluginUiAdapter`。外围：`TUITheme`（26 字段 + `dim()`）、`tui_settings.cpp`（语言探测）、
  `tui_log_sink.cpp`、`tui_i18n.cpp`（约 230 条 key）、`tui_keybind.h`、`plugin_ui_items.*`。

### 16.2 问题清单

**O-1（高）界面主类职责过多，单函数近 480 行**（T17-1）。
`agent_tui.cpp:123` 的 `start()`、`agent_tui.h:218` 起：一个类同时承担线程管理、协议处理、请求表、
历史分页、本地清理、弹窗、剪贴板、更新检查、插件面板与 10+ 个原子标志；`start()` 在一个函数里
挂日志、起线程、建组件、拼约 20 个 lambda 的输入配置、写约 150 行全局键鼠策略并跑帧循环。
建议拆出帧循环与键鼠策略、弹窗控制、请求应答表（带超时）、分页与本地清理几个独立对象。

**O-2（高）`onSync` 手工保留字段清单，`onReply` 存在猜测式分支**（T17-2）。
`agent_tui_endpoint.cpp:1080` 的 `onSync` 逐项把 `cachedModelName` / `modelNames` /
`appendComponents` / `contextMessages` / `modelCapabilities` / `modelInfoLoaded` / `connState` /
`startupProgress` 共 8 项从旧快照抄到新对象；`:1360` 起 `onReply` 对未登记 reqId 靠
`data.contains("workDir")` 猜成 focus 应答。建议把跨同步保留字段收进单独子结构整体拷贝，删掉
猜测分支，所有应答都按 reqId 登记表分发。

**O-3（中）弹窗回调执行中 `popModal()` 析构自身**（T17-3）。
`agent_tui_ui_actions.cpp:233`（`openSettings` 的 `onThemeChange` 注释）、
`agent_tui_update.cpp:202`（`openUpdateNotice` 的 `onDownload`）：各弹窗都写
`onClose([this]{ modal_->popModal(); })`；`popModal()` 会释放 overlay（闭包存在 overlay 里），
正在执行的闭包对象随之析构。建议让 `ModalContainer` 弹出时把 overlay 移到延迟释放列表（本帧
事件处理完或下一 UI 动作之后再释放）。

**O-4（中）插件内容缓存键含裸指针，失效靠手动递增版本，读缓存会写状态**（T17-4）。
`tui_plugin_ui_adapter.cpp:107` 的 `pluginContentRender`、`:95`（`removePluginPanelTab`）、`:315`
（`handleSidebarRegionClick`）：`UiContentKey` 把 `registry` 裸指针、`content.rev`、
`documentVersion`、`width`、`state_.contentVersion`、表单版本、`frameSerial` 拼在一起；缓存重建的
 builder 里写 `state_.frameValues`、建 `state_.forms[ownerId]` 并调 `reportRegionSize`；折叠点击
`++contentVersion` 让全部内容缓存失效；`slot + "|" + id` 键字符串两处手拼。建议键里的注册表改
代次号；缓存键生成、失效与清理收成 state 上的两三个方法；尺寸上报移到渲染结束后统一做。

**O-5（中）请求应答表没有超时与断线清理**（T17-5）。
`agent_tui_endpoint.cpp:1360` 的 `onReply`、`agent_tui_ui_actions.cpp:697` 附近的 `onRename` 登记：
`pendingReplies_` 与 `pendingListDirCallbacks_` 只在收到应答时删除，不设超时；断线或服务端丢弃
请求时表项留到进程结束。建议登记时挂 `steady_timer` 超时清理并通知界面失败；连接离开
`Connected` 时清空整张表。

**O-6（中）日志缓存失效规则分散，清空日志漏重置计数**（T17-6）。
`tui_sidebar_content.cpp:75` 的 `renderLogWindow`、`agent_tui_ui_actions.cpp:318` 的
`openLogsMenu` `onClearLogs`、`:454` 的 `refreshLanguage`、`:233` 的 `openSettings`
`onThemeChange`：缓存只在 `(lineCount, poppedCount)` 变化时重建；`onThemeChange` 与
`refreshLanguage` 都归零两个计数并清缓存，`onClearLogs` 只清 `logSink_` 与 `logLineCache_` 不归零；
`TUILogSink::clear()` 也不重置 `poppedCount_`。清空后行数涨回原值时会判定无需重建而显示 “( 空 )”。
建议把三处重置收成一个私有函数；`clear()` 同步重置 `poppedCount_`；缓存比较改用日志写入代次号。

**O-7（中）`showToast` 在 UI 线程操作 `ex_` 上的定时器**（T17-7）。
`agent_tui_ui_actions.cpp:124` 的 `showToast` 注释写“UI 线程独占状态”，却直接对构造在 `ex_` 上的
`toastTimer_` 调 `cancel` / `expires_after` / `async_wait`；若 `ex_` 有独立线程在跑，是并发访问
同一 asio 定时器（待核实 `ex_` 线程模型）。建议定时器操作统一 post 到 `ex_`，或删掉定时器按
`toastShownAt_` 在帧里判断。

**O-8（中）会话与模型状态多份拷贝，切换靠手工同步**（T17-8）。
`agent_tui_ui_actions.cpp:697` 的 `switchToSession` 同时写 `setCurrentSessionId` 与
`ctx_.sessionId` 两处，把当前模型以 `pendingModel` 带到新会话，再发 unfocus / focus /
select_model 三条请求；模型选择另有 `pendingNewModel_`。建议把“当前会话 id + 当前模型”收成单个
结构并只通过一个 setter 更新。

**O-9（低）头文件互相包含，拆出的源文件复制同一段 include**（T17-9）。
`agent_tui.h`、`tui_plugin_adapter.h`、`tui_plugin_ui_adapter.h` 互相包含；
`agent_tui_ui_actions.cpp:1` 与 `agent_tui_update.cpp:1` 各自复制 40 余行相同 include。建议
`agent_tui.h` 前向声明适配器类型并隐藏 `TuiPluginUiHost`；每个 .cpp 只留实际依赖。

**O-10（低）文本裁剪按字符数而非显示列宽，头注释与实现不一致**（T17-10）。
`plugin_ui_items.cpp:96` 的 `renderPluginDiff` `trunc`、`agent_tui.h:60` 的 `oneLinePreview` /
`tailLinePreview`：`trunc` 用 `findIndexByUtf8Length(s, maxChars)` 再拼 `"..."`，未预留省略号
3 列；中文按 1 字符计但占 2 列；头注释说 `renderPluginButton` “左右补空格”，实现是
`[ label ]`；`PluginButtonDesc::clickable` 算出来但渲染没用。建议统一按显示列宽裁剪并预留省略号。

**O-11（低）翻译表没有校验，存在重复条目，`TuiI18n` 只是薄包装**（T17-11）。
`tui_i18n.cpp:29` 的 `kTable`、`:424` 的 `TuiI18n::t`：key 拼错或漏配时返回 key 字符串；
`map.emplace` 遇重复 key 静默忽略；表里已有多对译文完全相同的条目；每次 `t()` 查表并读全局
`TUISettings::instance()`。建议启动或测试里断言 key 唯一、两种译文非空、占位符一致；
`TuiI18n` 去掉单例，改为常量表加普通函数。

**O-12（低）主题两套配色逐字段手写，注释与取值不一致**（T17-12）。
`tui_theme.h:1`、`tui_theme.cpp:1`（`darkTheme` / `lightTheme` / `dim`）：26 个字段两套主题逐行赋值；
浅色主题 `buttonTextColor` 注释写 "#fff" 而值是 RGB(0,0,0)；`dim()` 浅色分支用自写
`SubduedNode`（`SetBox` 手动转发子盒子）。建议用一张“字段 → 深色值 / 浅色值”常量表统一生成。

### 16.3 重构建议（T17 §3）

- 拆 `TUIClientAgentIO`：帧循环与键鼠策略、弹窗控制（含延迟释放）、应答表（带超时）、分页与
  本地清理各自成类；UI 独占字段集中到一个结构。
- `TUIRenderState` 的跨同步保留字段显式化（单独子结构或合并函数里的清单）。
- 应答登记全走统一入口：登记即设超时、断线统一清空，删除 `onReply` 的猜测分支。
- 插件界面缓存收成独立的 `ContentCache`：键生成、失效、删 tab 清理、每帧值判定集中在一处；
  渲染函数不再写状态或回调管理器。
- 日志缓存改用写入代次判断重建，所有清空点共用一个重置函数。
- 主题用常量表生成深浅两套；`SubduedNode` / `dim` 移到独立文件并补宽字符与越界测试。
- 键位规范化 `tui_keybind.h` 与主程序 `normalizeKeybindSpec` 规则两份，可抽成共享纯函数。
- 整理 `agent_tui.h`：前向声明适配器、精简 include；四个 .cpp 只留实际依赖。

### 16.4 疑似缺陷与风险（T17 §4）

- `renderInfoSidebar` 与 `renderLogSidebarFooter` 直接解引用 `*ctx_.frameState`
  （`tui_sidebar_content.cpp:112`、`:440` 附近），同文件 `renderInfoSidebarFooter` 却做了判空；
  首帧快照到达前调用会崩溃（待核实调用时机）。
- `openOverlay` 替换已有弹窗时直接 `modal_->popModal()`（`agent_tui_ui_actions.cpp:514`），不走旧
  overlay 的 `onClose`，旧 owner 的 `notifyOverlayDismissed` 与 `reportOverlayVisible(false)`
  不触发（待核实 `ModalContainer::popModal` 是否调关闭回调）。
- `TUILogSink::clear()` 不重置 `poppedCount_`（`tui_log_sink.cpp`）。
- `detectSystemLocale`（`tui_settings.cpp`）在非 Windows 调 `std::setlocale(LC_ALL, "")` 再恢复
  "C"，会改进程全局 locale（待核实影响）；Windows 分支把 `wchar_t` 逐字符 `static_cast<char>`。
- `SubduedNode::Render` 遍历 `screen.CellAt` 全表并手写 `SetBox` 转发（`tui_theme.cpp`）。
- `interruptWireId_` 是成员而不是协程参数，两个中断请求交错会互相覆盖；`awaitingInterruptInput_`
  是单个 bool 无计数，重叠中断先结束的一方会清掉标志（`agent_tui_endpoint.cpp`，待核实）。
- `renderInfoSidebarFooter` 用函数内 static 存 `kCwd`（`tui_sidebar_content.cpp:388`），失败路径
  的译文在首次调用时固定，之后切换语言不会更新。
- `renderInfoSidebar` 与 `TuiPluginUiAdapter::renderPluginPanel` 各自写了一份相同的侧边栏可用宽度计算。
- `applyUpdateCheckResult` 注释写“须在 UI 线程”，实际在 `ex_` 协程里执行（`agent_tui_update.cpp:84`
  附近），目前靠加锁与 `uiToast` 投递才安全。
- `stop()` 直接 `uiThread_.join()`（`agent_tui.cpp:665` 附近），没有判断是否在 UI 线程执行，若从
  UI 线程调用会自锁（待核实调用点）。

### 16.5 与其他模块的耦合（T17 §5）

- agent 库：`AgentIOBase`、`wire_protocol`、`model_wire`、`ModelRegistry`（`validateNewModelConfig`）、
  `config_writer`、`view_replica`（`foldLongUserMessages` 依赖副本独占约定）、
  `ClientEventSink::onSessionSwitched`、权限相关 `WirePermissionSet` 与 `permission_state`。
- client 内部：`framework/tui_state.h` 的 `TUIRenderState` 与 `ViewReplica`、`components/*`、
  `ui_components.h` 渲染层、`scrollable.h`、`surface.h`、`update_check`、`clipboard` /
  `console_state` / `open_url`。
- 全局单例：`TUISettings::instance()` 在渲染、定时器协程和弹窗回调里被直接读取；
  `TuiI18n::instance()` 同样。
- 插件面：`ClientPluginManager`（`uiRegistrySnapshot` / `uiContentSnapshot` / `dispatchAction` /
  `reportRegionVisible` / `reportRegionSize` / `attachUiSlot` / `detachUiSlot` /
  `notifyOverlayDismissed` / `setUiTheme` / `setAnimationEnabled`）与 `pluginxx::ui` 描述层。
- 头文件耦合：`agent_tui.h` 与 `tui_plugin_adapter.h` / `tui_plugin_ui_adapter.h` 互相包含；
  `plugin_ui_items.h` 被 message decor 与 DiffOverlay 共用；`agent_tui_internal.h` 的
  `foldLongUserMessage(s)` 依赖 `tui_state.h` 的 `shouldCollapseUserMessage` 规则。

## 17. chatbot 插件（T18）

### 17.1 现状

- T18 组（42 文件 / 16779 行）逐行通读完成（报告在临时目录 `review/T18_chatbot.md`）。
- 四层：平台层 `platform/`（`IPlatform` 抽象 + `qq/` 网关与开放接口 + `fake/` 内存假平台）；
  调度层（`chatbot_engine`、`chatbot_router`、`chatbot_outbound`、`chatbot_task`、`chatbot_panel` /
  `chatbot_panel_ui`）；纯函数层（`chatbot_core`、`chatbot_time`、`chatbot_config`）；展示层
  `chatbot_client.cpp`。
- 线程：插件自带一个 io_context 加一个线程；工具入口在主程序工作线程，工作体排到插件 io 线程
  执行后取结果；与主程序往来只经 `agentxx.agent.runtime`、`agentxx.agent.tools`（7 个
  `chatbot_*` + 3 个调试工具）、`.net` 表与 `plugin.<id>.net` 频道、`pluginxx.log` 和两个事件主题。

### 17.2 问题清单

**P-1（高）工具协程超时返回后仍可能访问已失效的调用方局部量**（T18-1）。
`agentxx_chatbot.cpp` 的 `runToolOnIo` / `runOnIoBlocking`：`runToolOnIo` 把 args / threadId 拷到
堆上（注释记录了旧问题），内层 `runOnIoBlocking` 仍用 `[&]` 捕获 `mountOk` / `closed` /
`runtime` / `accountId` 等调用方局部量。等待超时后工具已返回，排到插件 io 线程的那段稍后执行，
被捕获的局部量已失效。建议投递参数全部改值捕获或放进引用计数的小结构，并给“等待方已返回”加
显式取消标记。

**P-2（高）QQ 网关把裸 `this` 排进主程序 io 线程**（T18-2）。
`platform/qq/qq_gateway.cpp` 的 `onNetEvent` / 析构：网络事件在主程序 io 线程到达，回调把裸
`this` 拷进 `asio::post` 的 lambda；对象销毁时只置 `stopped_`，不撤销已排队任务。建议 lambda
持有 `weak_ptr`（网关由 `shared_ptr` 管理），析构先撒销网络订阅再释放。

**P-3（高）附件下载在插件 io 线程上阻塞等待，且无等待上限**（T18-3）。
`chatbot_net.cpp` 的 `download` / `netCallWait`：用条件变量等主程序回调，默认 `timeoutMs
300000`，但 `cv.wait` 本身不带上限；成功后 rename 或 copy 到目标路径；订阅事件处手写依赖
“主程序按指针读 8 字节”的 `Pending` 结构。一次下载期间插件 io 线程被占住，所有账号心跳、定时器、
出站队列、面板刷新一起停。建议改成协程等待（与 `fetch` 一致），至少加 deadline 与取消。

**P-4（高）工具注释承诺的跨人设保护没有实现**（T18-4）。
`chatbot_tools.cpp` 的 `resolveChat`：注释写“工具挂在人设 root 上，只能操作同一个人设下的会话”，
代码只检查目标 chat 能路由到某人设、该人设 rootId 非空，没有比较调用方会话与目标会话的人设。
模型只要给出 `chat` 参数，就能读别人设的会话历史、改模式、替它发消息。建议比对调用方 threadId
所属人设与目标会话人设，不一致直接失败。

**P-5（中）出站名额回收会关掉别的人设的通道**（T18-5）。
`chatbot_router.cpp:230` 附近的 `evictLru`：通道数达到 `maxChatsPerPersona` 时回收最久未用的
通道，但备用循环不按 `personaName` 过滤，第一轮的 `entries_.size() > 1` 用的也是全部通道数。
建议按人设分组统计与回收，该人设没有可回收项时让 `acquire` 明确失败；把每条都 `parseChatKey`
加 `route()` 的线性扫改成按人设建索引。

**P-6（中）面板快照经 driver 裸指针跨线程发布**（T18-6）。
`agentxx_chatbot.cpp` 的 `PanelOutbox` / `driver`：工具工作线程直接 publish 会与主程序 IO 线程
互等（实测 25 秒超时后崩溃），所以改成插件 io 线程生成快照 JSON，再经 `PluginxxDriver*`（裸指针
加 atomic）请求主程序回调发布。指针有效性、“已取消但已排队”全靠代码约定。建议把 driver 生命
周期交给带取消能力的回调句柄，或改成主程序定时来取（拉取式）。

**P-7（中）出站失败分支不通知等待方，`recentMessageIds(0)` 与注释相反**（T18-7）。
`chatbot_outbound.cpp:490-520` 附近（`pump` 的 truncate / fail 分支、`dropOldest`）与
`recentMessageIds`：被动序号用尽走 truncate / fail、以及 `dropOldest` 丢弃任务时都没有对
`job.wait` 调 `resolveFailure`；`recentMessageIds(limit=0)` 头注释写“全部”，实现算出空列表。
建议所有丢弃路径统一先 `resolveFailure` 再出队；`limit <= 0` 明确当成“全部”。

**P-8（中）会话状态只增不删**（T18-8）。
`chatbot_engine.cpp` 的 `stateOf` / `sessions_`：一查就在 map 里建条目，通道关闭或被回收后条目不删，
历史缓冲、计数与 turn 记录一直留在内存里。建议给 `SessionState` 记最后活动时间并按空闲清理，
或于 `releaseAll`、通道关闭处显式删除对应会话。

**P-9（中）配置读取在三个位置各写一遍，还留了死代码**（T18-9）。
`chatbot_config.h`（`BehaviorConfig` 默认值）、`chatbot_config.cpp`（`parseBehavior`、`validateConfig`）：
约 35 个 behavior 字段逐个手写默认值、解析一行、范围与允许值校验；`chatbot_config.cpp:571` 的
`jsonStringOf(j, "attachments.fetch", ...)` 用带点的键做扁平查表，永远不会命中；
`validateConfig` 里还复制了命令允许值 `cancel/clear/task`。建议改成字段表驱动（名字、类型、
默认值、上下界、允许值），默认值、解析、校验都从同一张表生成。

**P-10（中）引擎文件与几个超长函数**（T18-10）。
`chatbot_engine.cpp`（共 1799 行；`assembleInput` 约 230 行、`flush` 约 150 行、`onInbound` 约 150 行、
`statusJson` 约 120 行、`panelSnapshot` 约 110 行）：入站处理、输入块组装、命令分派、工具侧查询
入口、面板快照、JSON 输出都在同一个类，头文件 403 行。建议拆出 `TurnAssembler`、
`CommandHandler`、`EngineViews`；计数收到一个对象里。

**P-11（中）插件自带一套与主程序重复的基础工具**（T18-11）。
`chatbot_config.cpp` 的 `jsonStringOf` / `jsonIntOf` / `jsonBoolOf`、`expandEnv`、`yamlNodeToJson`、
`readKeyFromEnvText`；`chatbot_core.cpp` 的 `splitSentences` / `compactForMarker` / `chatIdTail` 里的
UTF-8 与全角标点常量表：JSON 转结构、`${VAR}` 展开、yaml 转 JSON、.env 读取、全角标点判定全是
手写。建议需要的部分提到公共头；短期至少把标点判定收成一个文件内函数并补用例。

**P-12（低）平台抽象上仍写着 QQ，几处头注释与实现不符**（T18-12）。
`chatbot_engine.cpp` 的 `assembleInput`（`blockOpt.platformLabel = "QQ"`）与 `commandVars`
（`vars["platform"] = "QQ"`）；`chatbot_client.cpp`、`chatbot_panel.h`、
`platform/fake/fake_platform.h` 的头注释：主题名、推送方式、“6 个工具”等都过期。建议文案从
`IPlatform` 取（如 `displayName` 字段），注释按现状改。

**P-13（低）常量与类型清单重复维护，没有编译期校验**（T18-13）。
`chatbot_tools.h` 的 `kRecallLookback = 8` 与 `chatbot_outbound.cpp` 的 `kMaxRecentIds = 8`；
`chatbot_types.h` 与 `platform/platform.h` 各一份 `SendResultFn`；`chatbot_task.cpp:20-24` 手抄
事件名常量；`chatbot_config.cpp` 的 `validateConfig(config, 8)` 对 `maxRoots` 的硬编码副本。
建议能共享的提到公共头用同一个常量，跨模块的改成运行时传入或编译期断言。

**P-14（低）假平台在 `send` 里同步回调，队列长时递归**（T18-14）。
`platform/fake/fake_platform.cpp` 的 `send` 与 `chatbot_outbound.cpp` 的 `pump` 回调：
`delay <= 0` 时 `send` 直接调 `done`，`done` 里又调 `pump`；`sendIntervalMs = 0` 且队列有 n 段时
形成 n 层同步递归。建议假平台一律把回调排进执行队列再触发，保证不重入 `pump`。

### 17.3 重构建议（T18 §3）

- `agentxx_chatbot.cpp`（2040 行）开头约 300 行是 9 段 JSON schema 常量字符串、提示词常量和注册
  代码，拆成 `chatbot_schema.cpp` / `chatbot_prompt.cpp`，启动主体只留流程。
- engine 按 P-10 拆开后，把 `sessions_` 交给一个小的会话表对象，空闲清理与历史上限由它负责。
- `ChatKey` 现在是 `account|type|chatId` 文本键，engine / router / panel 到处 `parseChatKey`；
  改成轻量结构体（带 hash 与比较），只在日志与展示时转字符串。
- 出站入口 `submit` 同步返回 `OutboundWait`（mutex + condvar）；改成协程接口后工具侧的阻塞等待
  可以全部去掉，P-1、P-3、P-7 会一起消失。
- 配置层按 P-9 改表驱动；权限询问（`onChannelInterrupt` 里的 `behavior.humanInLoop`）做成显式策略
  配置项并带原因；调试工具与假平台解耦（`toolDebugPlatform` 在生产文件里 include
  `fake_platform.h` 并 `dynamic_cast`）；`personaRoots` 在 start 主体里未加锁写入、读取处加锁，
  应统一。
- 一并要删的死代码：`engine.cpp:640` 的 `state.items.empty() ? std::string{} : std::string{}`、
  带点键的 `jsonStringOf`、`SessionState.stale`、网关的 `identifying_` / `lastHeartbeatMs_`、
  `appSecretFile` 的 `QQBOT_APPSERCRET` 兼容分支。

### 17.4 疑似缺陷与风险（T18 §4）

- `SessionState.stale` 只在 `flush` 里置位与复位，没有读取处；头注释提到的 `flushStaleOnNextMessage`
  未见实现。
- `handleCommand` 的 model 分支重写 turn 时把 `sentCount` 清零，但命令已让 `counters.routed` 加过一次，
  命令分支又加一次。
- `Action=cancel` 的回复没有填 `replyToRef`（Local 与 task 分支都填了）；三条命令分支各写一遍
  `OutboundMessage` 组装。
- `flush` 里 `sendInput` 返回非 0 且带附件时会去掉附件重投一次，再失败写 `pendingNotice`，重投没有
  次数上限。
- `fallbackSend` 成功时把 `turn.modelSent` 置 true，名字是“模型发过”，实际兼作“本轮已发”。
- QQ 网关 `ws.open` 只改 `connected_` / `online_`，不动 `PlatformState`；`start()` 不重置
  `missedAcks_` / `identifying_` / `heartbeatMs_` / `lastError_` / `connId_`。
- QQ 的 accessToken 刷新没有单飞，多协程交错可能各发一次 `getAppAccessToken`；`cachedToken()` 返回
  副本且不加锁；`gatewayUrl()` 不走 401 重试分支。
- `qq_media` 把整份文件读进内存（硬上限 200MB）再 base64（再涨 1/3）；`cacheKeyOf` 的 `mtimeMs`
  写死为 0，同一路径文件改动 5 分钟内仍复用旧 `file_info`；`cache_` 只增不删且无上限。
- `outbound` 的 `looksLikeExpiredPassive` 关键词表很宽（“超时”“invalid”“不存在”“被动”等），
  普通发送失败也可能被当成窗口过期而按 `overflowPolicy` 重发。
- 挂根失败的回滚路径会调 `ctx.engine.shutdown()`，此时 `engine.init` 还没跑过。
- `defaultPersonaPrompt(chatTypeText, chatName)` 始终只传常量，两个参数形同虚设。
- `chatbot_time` 的 `formatTimeAt` 用 64 字节栈缓冲 + `strftime`，格式串过长会返回空串；
  `parseRfc3339Time` 遇到尾部带 `[Asia/Shanghai]` 的写法直接判失败。
- `chatbot_panel` 依赖 `chatbot_task` 的 `formatTaskElapsed`，展示层反向依赖任务层。
- `toolRecallMessage` 里 `std::stoll(ordinal)` 没有捕异常；`toolDebugOutbox` 空吞 `std::exception`。
- `chatbot_task` 的 `records_` 是 vector，`recordOf` / `pendingCount` / `listOf` 都线性扫；`submit`
  里 `pendingCount` 调了两次。
- `ChannelEntry.mode` 只在 `setModeOverride` / `acquire` 写入，读取处只见 `RouteResult::mode`；
  `sessionIdOf` 用 FNV-1a 取 16 位十六进制，注释说设计文档写的是 md5 前 16 位。

### 17.5 与其他模块的耦合（T18 §5）

- 主程序表：`agentxx.agent.runtime`（engine 的 Runtime 注入接口 7 个回调）、`agentxx.agent.tools`
  （注册 7 个 `chatbot_*` 与 3 个调试工具）、`agentxx.agent.permission`（带模式的工具还要逐路径
  复核）、`pluginxx.log`（HostLogSink 转发，因为插件静态链接自带一份 cxx_utilxx_base，本地
  LogDispatcher 没有 sink，XX_LOG 会被丢掉）。
- 网络：`.net` 表加 `plugin.<id>.net` 频道；`chatbot_net` 的 `subscribeEvents` 手写
  `Pending{uint64_t magic, NetSubCallback done}`，依赖“主程序会按指针读 8 字节”的同步桥约定。
- 事件主题：`plugin.agentxx_chatbot.panel`（插件 io 线程发布面板快照）、
  `agentxx.client.plugin.agentxx_chatbot.refresh`（客户端请求刷新）、
  `agentxx.agent.host.client_attached`（客户端接入后触发刷新）；主题名在插件与客户端各写一份。
- 客户端：`chatbot_client.cpp` 只订阅面板主题、`parsePanelSnapshot`、`panelItemsOf`、
  `Content::publish`，比较 `renderedJson` 后按变化提交；快照版本 `kPanelSnapshotVersion` 的两端
  校验在 `chatbot_panel.cpp`。
- 命名约定：插件用 agentName 前缀 `chatbot-`（`chatbotForAgent`）判断哪些 root 是自己的人设根，
  与主程序配置里的 root 名绑定。
- 依赖 OpenSSL（`qq_media` 的 `sha1Hex` 走 EVP）。
- 测试工程直接编插件的 `chatbot_core` / `chatbot_time` / `chatbot_types` / `chatbot_config` /
  `chatbot_router` / `chatbot_outbound` / `chatbot_panel` / `chatbot_panel_ui` / `chatbot_task` /
  `chatbot_net` 源文件。

## 18. 本地推理与 JavaScript 引擎插件（T19）

### 18.1 现状

- T19 组（27 文件 / 19375 行）逐行通读完成（报告在临时目录 `review/T19_js_ggml.md`）。
- 两个插件。`agentxx_ggml`（15 个文件）：`TavPluginCtx`（`agentxx_ggml.cpp`）注册 6 个工具，
  请求经单线程 `runtime::TaskQueue`，`runtime::ModelPool` 按内存预算管理 llama / stable-diffusion /
  audiocpp 三类模型是否驻留；`runtime/engine.h` 用纯虚类隔离引擎细节，`engines/` 三份实现；
  `tav_config`、`tav_panel` / `tav_panel_source`、`tav_client.cpp`、`selftest.cpp`。
- `agentxx_javascript_engine` 只有一个 11462 行的 `agentxx_javascript_engine.cpp`：`JsEngine` 同时
  支撑 agent 侧（能力 `interpreter.js` 与插件形态 `js`，每个已挂载 agent 一份脚本实例）与
  client 侧；自建 8MB 栈的专用 JS 线程与任务队列；约 140 个桥方法统一进 `bridgeCall` /
  `clientBridgeCall` / `netBridgeCall` 三个巨型 switch；反方向由 `toolExecuteStart` / `eventFire` /
  `capImplStart` / `tableOpPromise` 一族投回 JS 线程。

### 18.2 问题清单

**Q-1（高）JavaScript 引擎全部逻辑集中在 11462 行的单文件、单类**（T19-1）。
`agentxx_javascript_engine.cpp:5540`（`bridgeCall`）、`:8320`（`netBridgeCall`）、`:8640`
（`clientBridgeCall`），类声明约 1990–3990 行：`JsEngine` 一个类持 8 把 mutex、20 多张表，
三个 switch 共约 140 个 `BridgeMagic` 分支，每支 10–60 行且大多同形。建议按工具 / 会话 / 广播 /
异步任务 / 能力与图 / 界面 / 网络 / 资源拆成多个 `JsBridgeGroup`，各自带注册函数与
`magic → handler` 表，线程状态搬进各子对象。

**Q-2（高）异步 start lambda 捕获指向 case 块局部变量的视图与指针**（T19-2）。
`:5586`、`:9789`（`optPtr = &optSv` 指向栈上视图）、`:9500` 前后（`[iface, host, &spec]`）、
`:4760-4800`：几十处把指向 case 块内 `std::string` 的 `PluginStringView`、甚至 `&optSv` 捕进
`tableOpPromise` / `submitTableOpNoWait` 的 start lambda；整份代码没有类型或断言约束 start 必须在
返回前同步使用。一旦主程序推迟到别的线程或队列再调 start，视图全部悬空。建议
`tableOpPromise` / `submitTableOpNoWait` 收 `std::string` 并按值持有，start lambda 内部再构视图。

**Q-3（高）JS 值引用泄漏与能力调用 Promise 引用未释放**（T19-3）。
`:5741` / `:5742` / `:6368` / `:6370` / `:6372`（`jsToCppString(ctx, JS_GetPropertyStr(...))`
共约 12 处）、`:4906`（`capInvokeDone`）、`:4925`（`settleCapInvoke`）、`:2111`：
`JS_GetPropertyStr` 返回的 `JSValue` 未 `JS_FreeValue` 就作为入参；`capInvokeDone` 的 post 失败
路径、`settleCapInvoke` 已结算或 `!keep->ctx` 的早退路径都不释放 `resolve` / `reject`。
建议加 `propStringOf(ctx, obj, key)` 统一取值并释放；`settleCapInvoke` 的所有出口统一走释放函数。

**Q-4（高）`ModelPool` 的线程约定与实现不一致**（T19-4）。
`model_pool.h` 首部注释写“改状态的方法只在队列工作线程调用”，实际 `addModels` /
`unloadIfIdle` 被 IO 线程与挂载线程直接调用（`agentxx_ggml.cpp:399`、`:1159`）；`acquire` 在加载
期间放锁，同一 entry 并发 `acquire` 会各加载一份并互相覆盖；`loadEntry` 结束无锁读
`estimatedBytes`。建议把 `addModels` / `unloadIfIdle` 改为向队列投递，或让所有 entry 字段都在
`mtx` 下读写、加载完成时按 id 重查并做版本比对。

**Q-5（中）`checkPaths` / `filterPaths` 的自引用闭包每次调用泄漏**（T19-5）。
`:8023` 的 `auto step = std::make_shared<std::function<JSValue(size_t)>>();` 随后 `*step =
[... step ...]`：分批提交靠 shared_ptr 自引用递归，引用计数永不归零。每次调用都漏一份 `paths` /
`decisions` 向量。建议改用可显式置空的容器（末批后 `*step = nullptr`），或改持有弱引用。

**Q-6（中）`JsReply` 指针放进 JS number 且 thenable 可重复结算**（T19-6）。
`:10160`（`finishJsReply`）、`:10198`（`jsReplySettled`）：把 `JsReply*` 经 `JS_NewInt64` 放进
`JS_NewCFunctionData`，`then(onOk, onErr)` 两个回调都指向同一个结算函数；若 thenable 同时调
resolve 与 reject，`deliverReply` / `failReply` 把同一个 `JsReply` 投递两次并 `delete` 两次；
不结算则泄漏（无超时）。建议把 reply 放进引擎的 token 表，结算时 CAS 移除保证恰好一次。

**Q-7（中）ggml 日志回调是进程级全局，多实例互相覆盖**（T19-7）。
`runtime/ggml_log.cpp`、`ggml_env.cpp`、`engines/llama_engine.cpp` 构造/析构、`engines/sd_engine.cpp`
的 `g_logMutex` / `g_logSink`：`installGgmlLogSink` 设的是进程级回调，回调捕实例上下文；
`LlamaEngine` 构造/析构里再 install/clear 一次，sd 引擎又维护一份并行全局 sink；`stopEntry` 只
`env.reset()`。同一进程两个实例时会互相覆盖，先析构的清掉 sink。建议进程级只留一份 sink，加锁
维护“实例 → 日志函数”表，安装/移除集中到一处。

**Q-8（中）队列等待超时与音频调用的取消语义不完整**（T19-8）。
`runtime/task_queue.cpp` 的 `wait()` 超时后只置取消位并返回 canceled，任务仍在队列排队或继续参与；
`engines/audio_engine.cpp` 的 `transcribe` / `speak`：`audiocpp_session_run` 是阻塞调用，`cancel`
只在开始前检查一次。建议为任务加“已取消”状态并在工作线程消费前跳过；音频路径在可行处改成带
轮询取消的调用，或至少把取消请求转成中止标记并在结束时回调。

**Q-9（中）模型内存预算对相对路径失效且不更新**（T19-9）。
`tav_config.cpp` 的 `estimateModelBytes(spec)`、`runtime/model_pool.cpp`、`tav_panel_source.cpp`：
`spec.path` 为相对路径时拿未解析路径统计得到 0，预算判断 `needBytes <= 0` 直接放行；预算只在
构造时算一次。建议解析配置时把路径转绝对并缓存大小，预算判断区分“未知大小”与“确认为 0”，
并支持按配置重新计算。

**Q-10（中）同形代码模板大量重复**（T19-10）。
`:2518` / `:2609` / `:2681` / `:4273`（`InflightGuard`），以及 `runContentCallOnJsThread` /
`runCommandReplyOnJsThread`（`:10348`）/ `runCallbackOnJsThread`（`:10407`）里各再写一遍；
`agentxx_ggml.cpp:483` 起的 6 个工具注册块：7 份完全一致的 `InflightGuard`；
`runCommandReplyOnJsThread` 与 `runCallbackOnJsThread` 约 60 行几乎逐行相同；五个跨线程完成桥同形。
建议抽出 `InflightScope` 类、`settleClientCallback(cb, args, reply)` 与统一完成桥模板。

**Q-11（中）配置解析与模型声明过宽、键严格度不一致**（T19-11）。
`tav_config.cpp:753` 的 sd 未知键静默进 `options`；`applyLlamaArg` / `applyAudioArg`（同为 200 行 /
140 行 if 链）；`mergeTavConfig`（约 1050 行）重复 `parseTavConfig` 的模型循环。建议三个引擎统一
改成“键表 + 类型/范围校验”的表驱动解析，未知键统一告警或拒绝；模型列表合并逻辑提成一个函数。

**Q-12（中）手写 JSON 与脚本字符串缺少转义**（T19-12）。
`:1210` 附近（`loadedToolsJsonOnJsThread` 用 `fmt::format("\"{}\"", 工具名)`）、`:10788` 起的
`jsKindStart`（错误回答里直接捕 `action`）；`engines/sd_engine.cpp` 的 `saveVideoViaDgl` 只转义
`\` 与 `"`；`tav_panel.cpp` 两端手写字段名。建议统一走已有的 `jsonEscape` / `valueToJsonString`；
DGL 脚本改用参数文件或完整转义，面板序列化用同一份 schema 生成两边字段。

**Q-13（中）音频引擎依赖日志识别设备，字段与默认值有误**（T19-13）。
`engines/audio_engine.cpp` 的 `rememberDeviceLine` / `setDefaultDevice`、`runtime/engine.h` 的
`AsrResult::seconds` / `spec.task`：设备列表靠解析上游 INFO 日志里的 `Vulkan devices` /
`Metal devices` 字样攒出；`setDefaultDevice` 在 IO 线程写 `backend_` / `device_` 两个 `std::string`，
队列线程在 `load()` 里读它，无同步；`spec.task` 缺省 `"asr"`，TTS 模型忘写 task 会按 asr 跑
`speak`；`AsrResult::seconds` 从未赋值。建议优先改为查询上游设备接口；设备字段在队列线程写或
加锁；`task` 缺省按引擎类型推断；删掉未用字段。

**Q-14（低）边界检查缺失、残留代码与过期注释**（T19-14）。
`:5857`（`pctx->toolBindings.push_back(nullptr)`）、`:2002` / `:1236`（`postSync` 仍在用，与
文件头“旧版 postSync 阻塞桥已移除”相反）、`:9280` 前后（`B_CLIENT_UNBIND_ACTION` 未判
`argc < 1` 就取 `argv[0]`）、`:4790`、`:10410`（`clientCbs_` 只标 `dead` 不删）：`toolBindings`
多余的 `nullptr` 项；client 侧反复注册命令/快捷键让 `clientCbs_` 一直增长；多处调用前没有判空
`iface.tools->register_tool`、`iface.broadcasts->subscribe_broadcast` 等（只有 `iface.session` 判了）。
建议删掉多余项、补齐 `argc` 与接口判空、`clientCbs_` 在回调注销时移除、修正过期注释。

**Q-15（低）自检程序没有断言，也不在测试框架里**（T19-15）。
`selftest.cpp:178` 的 `runDevices` 先 `sleep_for(800ms)`；`runPanel`（空 `EngineSet` 建池）；
`runAudio` / `runVideo`（约 50 行重复的 getenv + atoi）：11 个子命令全用 `std::printf` 输出，
无断言；等待设备注册靠固定 800ms；没有注册为 `agentxx_test` 模块。建议把可离线验证的部分（配置
解析、面板 JSON、路径归并、队列取消）搬进 `agentxx_test` 并加断言，设备检查改为带超时的轮询。

### 18.3 重构建议（T19 §3）

- JS 引擎按桥分组拆分（Q-1），每组的线程状态、表与分支一起搬走；桥方法注册与分支处理放在
  同一个文件，避免枚举与 switch 分处两地。
- 所有需要跨线程传递的字符串参数改成值语义（Q-2），由 `tableOpPromise` 统一持有。
- 完成桥与客户端回调走统一模板（Q-6、Q-10），reply 用 token 表管理生命周期。
- ggml 侧三个引擎统一“键表驱动解析 + 统一日志 sink + 全字段加锁的 ModelPool”（Q-4、Q-7、Q-11）。
- 面板 JSON 用同一份字段定义生成两端（Q-12）。

### 18.4 疑似缺陷与风险（T19 §4）

- 待核实：`tableOpPromise` / `submitTableOpNoWait` 的 start 是否总在调用线程同步执行；若否，
  Q-2 涉及的视图都会悬空。
- 待核实：`jsEngineStart` 的 catch 分支直接调 `notify->done`，若此前 `jsStartAdvance` 已同步推进到
  登记完成，可能对同一通知回调两次 done。
- 待核实：`commandExecute` 先 `reply.release()` 再调 `postCommandReply`，若该函数抛异常，catch 里
  release 的是空指针，`raw` 泄漏。
- 待核实：`retireContext` 在 JS 线程读 `rt_`，而 `start()` 在 io 线程写，非原子跨线程读写。
- 待核实：`timerSeq_` 是 `uint64_t`，`setTimeout` 返回 `int32`，`clearTimeout` 按 `int32` 转换，
  长时间运行后回调回转撞号。
- 待核实：sd 引擎的取消观察线程可能在 `finished` 置位后再调一次 `sd_cancel_generation`。
- `B_SUBSCRIBE`（agent 侧）与 client 侧同名分支先登记 `JsHookBinding` 再提交订阅，失败时 binding
  仍留在 `hookBindings` 直到实例销毁。

### 18.5 与其他模块的耦合（T19 §5）

- `agentxx_javascript_engine` 是使用主程序接口表最多的插件：`AgentIfaces::query` 覆盖工具、权限、
  提示词、图、广播、异步任务、会话消息、能力、json、资源、日志；接口表变化时要同步检查这里
  几十处 `iface.xxx->yyy`（多处未判空，Q-14）。
- 插件直接使用库的 `detail` 命名空间（`tav_panel` 用 `pluginxx::ui::detail::iequals`、多处
  `agentxx::plugin::detail::*`），属于跨模块使用内部接口。
- `tav_panel.h/.cpp` 的字段名与 client 端的解析成对出现（Q-12）。
- llama 引擎用到改过的 llama.cpp 私有接口（`llama_batch_ext_*`、`llama_process`、
  `LLAMA_LOAD_MODE_*`）。
- `runtime/engine.h` 是 ggml 插件内部唯一稳定接口，后续若把推理抽成独立进程或库，这里是切分点。

## 19. 媒体与输入类插件（T20）

### 19.1 现状

- T20 组（59 文件 / 14327 行）逐行通读完成（报告在临时目录 `review/T20_media_input.md`）。
- 六个插件：`agentxx_audio_stream`（麦克风采集，因 `#if XX_IS_WIN_D && false` 与 CMake 平台条件整套实现当前不进入构建）、`agentxx_computer_use`（桌面操作）、`agentxx_mediaxx`（ffmpeg 音视频处理、副歌 / 取色 / 可视化，主文件 1128 行）、`agentxx_paddle_ocr`（版面分析与 OCR，31 个文件）、`agentxx_screen_capture`（截屏与流式广播，实现文件 911 行）、`agentxx_websearch`（网页抓取与搜索，实现放在 `websearch_impl.h` 供测试直接包含）。
- 各插件一个 `PluginBase` / `ClientPluginBase` 上下文保存实例状态，`mount` / client `start` 用协程注册工具、权限、埋点和工具行；工具体跑在插件工作线程（`onWorkerAsync` / `offloadAsync`），经接口表（`agentxx.net` 等）访问外部能力。mediaxx、paddle_ocr 在 client 进程里也各起一份完整后端。

### 19.2 问题清单

**R-1（高）computer_use 的 schema 与执行体参数名、命令枚举完全不匹配**（T20-1）。
`agent/plugins/agentxx_computer_use/agentxx_computer_use.cpp:22-90` 声明必填 `actions[]`（move_cursor / click / drag_and_drop / press_key / shortcut 等），`ui_control.cpp:1066-1071` 要求 `commands[]`，`uiControlExecuteOne`（:934）只认 mouse_move / key_combo / get_cursor_pos 等，两边没有交集；`commands` 缺省抛 `std::invalid_argument`。建议以 `uiControlExecuteOne` 为准重写 schema，并加一条枚举与分支对表的测试。

**R-2（高）OrtModel::load 持锁再调 unload，加载失败即死锁**（T20-2）。
`agent/plugins/agentxx_paddle_ocr/onnx_runtime.cpp:256` 持有 `impl_->mutex`（`std::mutex`），失败分支 `:287` / `:338` 调 `unload()`（`:228` 再次加锁）。建议拆出不加锁的 `unloadLocked()` 给 load 内部调用。

**R-3（中）mediaxx 工具路径与能力路径两份参数构造，能力侧不可取消**（T20-3）。
`agent/plugins/agentxx_mediaxx/agentxx_mediaxx.cpp:358`、`:496-638`：`resolveAgainst` 的基准目录不同（会话目录对进程当前目录），`:536` / `:562` / `:585` / `:600` 传 `nullptr` cancel token，`output_dir` 默认值两处取法不同（`:377-386` 对 `:601-604`）。建议合并成带取消参数的单一入口。

**R-4（中）媒体库取消是进程级，多实例互相打断**（T20-4）。
`mediaxx_library.h:66`、`mediaxx_ops.cpp:129` 的 `fftoolsCancel` 无参数，而 `MediaxxWorker` 是实例级（`agentxx_mediaxx.cpp:141-142`），agent 与 client 各建一份（`:717` / `:661`）。建议取消按实例或任务句柄定位。

**R-5（中）screen_capture 截屏工具与流式线程无互斥共用 GDI / DXGI 对象**（T20-5）。
`screen_capture.cpp:479-576`（`captureScreenDxgi`）、`:691-711`（`streamLoop`）、`:756-762`（`gdiCache_`）：两个线程共用 `gdiCache_`、`dxgiMonitors_` 的 staging 纹理与 `d3dContext_`，全程无锁；`getMonitorByIndex` 每次重新 `EnumDisplayMonitors`。建议截图入口串行并缓存监视器列表。

**R-6（中）paddle_ocr 工作线程停止要跑完队列，等待没有超时**（T20-6）。
`ocr_worker.cpp:35-56`（stop）、`:110`；`agentxx_paddle_ocr.cpp:140-152` 的 `runOnWorker` 取消分支与下一行等价，`future.get()` 没有超时。建议 stop 清空队列并给未执行任务直接回失败，等待加超时。

**R-7（中）mediaxx_worker 的 waitFor 没有总超时，dropped job 在 join 之后才 finish**（T20-7）。
`mediaxx_worker.cpp:70-84`（stop）、`:172-200`（waitFor）。建议 waitFor 加总超时，stop 先 finish dropped job 再等线程退出。

**R-8（中）websearch 网络等待无超时、不响应取消、句柄未回收**（T20-8）。
`agentxx_websearch.cpp:58-127`（`netCallWait` 的 `cv.wait` 没有 `wait_for`）、`:101`（handle 拿到后未再使用）。建议改为轮询取消标志，取消时按接口取消并释放 handle。

**R-9（中）websearch 模型搜索的读块超时配置被默认值覆盖**（T20-9）。
`websearch_impl.h:306` / `:315` / `:349`、`agentxx_websearch.cpp:202-203` / `:252`：`parseTimeoutArg(arguments, 60)` 恒大于 0，`cfg.readChunkTimeoutSeconds` 不起作用；schema 写 20 秒，api_url 路径 20 秒、模型路径 60 秒。

**R-10（中）websearch 模型响应按非 const 下标访问，错误体导致越界**（T20-10）。
`websearch_impl.h:365-372`：非 const json 上的 `operator[]`，缺 choices 或 choices 为空数组会越界。建议先判 `contains` / `is_array` / `empty` 再取值。

**R-11（中）mediaxx 只登记读权限，visualization 的 output_dir 可写任意目录**（T20-11）。
`agentxx_mediaxx.cpp:889-895`（权限登记）、`:879-881`（注释自述）、`:377-386` / `:601-604`。建议为该工具声明写权限并在执行前按路径复查。

**R-12（中）插件多实例规则被可变全局与函数级 static 破坏**（T20-12）。
`mediaxx_attachment.cpp:13`（`std::atomic<uint64_t> g_convertSeq`）、`onnx_runtime.cpp:30-56`（`ortApi()` / `sharedEnv()` 的 static 指针、once_flag、OrtEnv）。建议移到实例上下文，OrtEnv 随实例释放。

**R-13（中）表格与版面输出分支丢文字、绕过选项**（T20-13）。
`ocr_service.cpp:300-330`（表格分支直接 `out.text = renderTableHtml(structure)` 返回，绕过 keepStructure / markdown）、`:270-288`（未命中区域的行既不进 region 也不进段落）。建议统一走渲染选项，未命中行归入单独的段落区。

**R-14（中）插件入口未判空 spec 就解引用**（T20-14）。
`agentxx_paddle_ocr.cpp:543`、`agentxx_websearch.cpp:329` 直接写 `const AgentRef agentRef(*spec);`。建议与 notify 一样先判空并回错误。

**R-15（低）疑似缺陷、重复实现与过期注释**（T20 §4）。
- `screen_capture.cpp:479-500` / `:544-547` / `:566-576` 像素宽高取自监视器矩形、纹理尺寸取自 texDesc，旋转屏时可能越界（待核实）；`:472` `AcquireNextFrame(100)` 在无变化时固定阻塞 100 ms，30 fps 请求被压到个位数并回退 GDI 再截一次。
- `screen_capture.cpp:143-165` / `:171-181` 与 `audio_stream.cpp` 同型：start 构造线程抛异常不回滚 `running_` / `listener_`；stop 在 `running_` 为 false 时直接返回不 join（线程对象未 join 就析构会 terminate）。
- `agentxx_screen_capture.cpp:118-141` 保存 PNG 失败仍 `ok=true`；`:246-250` 无条件回 `"streaming":true`；`agentxx_audio_stream.cpp:196-206` 同型写死 `"running":true`。
- `mediaxx_ops.cpp:206-213` 波形长度按 spectrum 推算可能越界读（待核实）；`:150` `stderrText` 未按 maxOutputChars 截断。`mediaxx_attachment.cpp:264` / `:371` 两个埋点字段名不一致（待核实）；`:334` `get<uint64_t>()` 异常越过 `offloadAsync` 回调边界（`agentxx_mediaxx.cpp:918`）。
- `ocr_config.cpp:40-55`（与 `mediaxx_config.cpp:78-88` 同型）吞异常静默用默认值，`parseConfig` 双重 parse，`readBool` 无调用点。
- `ppocr_engine.cpp:501-505` 输出形状只校验 3 维；`:546-556` 类别数不匹配往共用 `keys_` 补空格；`ppocr_engine.h:46-49` 注释与无锁的 `loaded()` / `ensureModels` 矛盾。
- `onnx_runtime.cpp:388-401` `run()` 失败分支不清空 `[error]`，`ocr_service.cpp:194` 一个字符串贯穿四次调用，可能把成功判失败（待核实）；`:372-379` 返回内部 vector 引用。
- `layout_engine.cpp:203-397` 约 195 行，两种导出布局解析近乎复制（`:322-364` 对 `:366-395`）；`:283-306` 调试用 `std::printf` 打 stdout；`:120-145` 多个版面标签归为 Text 丢分类；`model_yaml.cpp:26` / `:113` 每次启动把 inference.yml 解析两遍。
- `ocr_service.cpp:167-345` `OcrPipeline::run` 约 180 行，取消只在开头查一次；`ocr_layout.cpp:215` / `:338` 的 `joinParagraphLines` 与 `joinLines` 逐行相同，`kBullets` 表两份（`:88-104` / `:130-146`）；`image_ops.cpp:169-212` 两段 toNchw 循环近乎相同。
- `table_codec.cpp:18-32` / `:142-157` / `:177-235` 手写解析与拼接；`table_engine.cpp:80-86`、`unwarp_engine.cpp:22-36` 先 load 模型再校验 yml；`unwarp_engine.cpp:56-61` 缩图后坐标是否映回原图（待核实）。
- `agentxx_websearch.cpp:354-362` 卸载不等注册协程；`:191-205` 任一字段类型错整份配置失效，同时配 api_url 与 model 时模型路径静默胜出；`:385-390` 客户端无条件登记两个工具行；`websearch_impl.h:263` / `:82` / `:345` `fmt::runtime` 对配置字符串无校验、`parseTimeoutArg` 原样返回 <=0、baseUrl 末尾带 `/` 出双斜杠；`websearch_impl.h:1-16` 注释仍写配置来自 `agentxx.agent.model`。
- 重复实现：base64 至少三份（`image_io.cpp`、`agentxx_audio_stream.cpp:37` 等）；`agentxx_audio_stream.cpp:102-137`、`agentxx_screen_capture.cpp:63-88` 用 `fmt::format` 手工拼接 JSON；`mediaxx_worker.h:88-104` 的 `running()` / `done()` 无调用点；`screen_capture_plugin.h`、`agentxx_websearch_plugin.h` 只剩别名与注释。

### 19.3 重构建议（T20 §3）

- base64、同步等待回调、容错读配置三样公共小工具收进 cxx_utilxx 或 plugin kit。
- 手拼 JSON 统一走 `utilxx_base::Json`（`audio_stream`、`screen_capture`）。
- mediaxx 两套入口合并（R-3、R-4），取消按任务或实例定位。
- paddle_ocr 拆阶段对象：`OcrPipeline::run` 拆成转正 / 去扭曲 / 版面 / 识别 / 表格 / 渲染并可单测、逐段查取消；`LayoutEngine::detect` 两种布局解析合成一套下标表。
- screen_capture 拆文件：DXGI 截屏、GDI 截屏、WIC 编码、流式循环各自成对象，`Impl` 只做选择与调度；监视器列表缓存进实例。
- 两个 `selftest.cpp`（mediaxx、paddle_ocr）改成共享用例并接入 `agentxx_test`；删掉重复与死代码（`joinLines`、`kBullets`、toNchw 两段、mediaxx_worker 死方法）。

### 19.4 疑似缺陷与风险（T20 §4）

- 待核实：`screen_capture.cpp` 旋转屏时 RowPitch 与矩形不一致导致越界读；`AcquireNextFrame(100)` 的帧率与 GDI 回退。
- 待核实：`mediaxx_ops.cpp:206-213` 波形缓冲区长度；`mediaxx_attachment.cpp:264` / `:371` 埋点字段名；`agentxx_mediaxx.cpp:918` 异常越过回调边界。
- 待核实：`onnx_runtime.cpp:388-401` 复用 error 字符串；`unwarp_engine.cpp:56-61` 缩图坐标未映回。
- 待核实：`agentxx_websearch.cpp:354-362` 卸载不等协程是否由管理端先停 tasks。
- 待核实：`screen_capture` 流式广播只有元数据、帧数据无出口是否是有意设计。

### 19.5 与其他模块的耦合（T20 §5）

- 接口表：`agentxx.net` 的 `http.fetch`（websearch、mediaxx 下载）、`agentxx.agent.permission`、`agentxx.agent.model`、`pluginxx.tasks` / `pluginxx.scheduler`（websearch 的 `is_io_thread` 判定）；改表同步 `kInterfaceTableCount` 与文档。
- 主程序 attachment 埋点（`mediaxx_attachment.cpp:264` / `:371`）的字段名要和主程序调用点对照。
- libmediaxx 的取消签名改动同时影响 mediaxx 插件入口、`selftest.cpp` 与媒体库。
- 测试耦合：`agent/test/core/test_web_search_tools.cpp` 直接 `#include "agentxx_websearch/websearch_impl.h"`（模块 `web_search`，`test.cpp:575`）；`test_plugins.cpp:3713`、`test_client_plugins.cpp:3291` 依赖 `findPluginDir("agentxx_websearch")`。
- client 侧实例：paddle_ocr（`agentxx_paddle_ocr.cpp:437-505`）与 mediaxx（`:661` / `:717`）在 client 进程各起一份完整后端。
- 构建条件：audio_stream 在 CMake 与 `#if XX_IS_WIN_D && false` 两处被排除，重新启用要同时看平台条件和桩分支。

## 20. 文件系统 / 命令 / codegraph 插件（T21）

### 20.1 现状

- T21 组（11 文件 / 10813 行）逐行通读完成（报告在临时目录 `review/T21_fs_cmd_codegraph.md`）。
- 三个插件：`agentxx_filesystem`（10 个文件工具，实现全写在 2853 行头文件 `filesystem_impl.h`，插件入口与测试共同包含；入口文件 `agentxx_filesystem.cpp` 负责权限声明、按 `isAsyncFileIoSupported()` 选协程或 offload 线程版本、client 侧 9 个工具行，写/编辑互斥靠 `detail::PathLockTable`）、`agentxx_execute_command`（跨平台 shell 执行；`execute_command_env.h` 做环境探测与四套内嵌提示词，`execute_command_impl.h` 起子进程、取消监控、截断输出并写入 share_store，按协程 / popen × bash / windows 4 条分支注册）、`agentxx_codegraph`（代码索引与查询；`codegraph_manager.{h,cpp}` 持 sqlite 库、遍历与 ignore 规则、符号提取和查询缓存，`agentxx_codegraph.cpp` 注册 5 个查询工具并提供 `updateIndex` 入口）。

### 20.2 问题清单

**S-1（高）路径锁只覆盖 write/edit，move/copy/remove 完全绕开**（T21-1）。
`filesystem_impl.h:2276-2341` 的 move/copy/remove 直接调 `std::filesystem`，不取 `PathLockTable` 锁（对照 `:1082`、`:1354`、`:2645`、`:2716`）。edit 持锁读-改-写期间，别的会话能删掉或挪走同一文件，随后 edit 用临时文件 rename 把它复活；两个会话并发 move/remove 也没保护。建议三类操作一并纳入锁表（src、dst 规范化后排序加锁）。

**S-2（中）overwrite 先删目标再执行，失败丢数据**（T21-2）。
`filesystem_impl.h:2172-2190`（`prepareDestination`）、`:2283` / `:2308`：`overwrite=true` 先 `remove_all(dst)` 再 rename / copy，copy 中途失败时原目标已删且留下半份 dst。建议 move 靠 rename 直接覆盖，copy 先写临时名成功后再替换。

**S-3（中）edit 用临时文件 rename 整份替换，丢权限位与硬链接**（T21-3）。
`filesystem_impl.h:1377-1410`、`:2741-2770`：临时文件用默认属性创建再 rename 覆盖，POSIX 上可执行位、属主、ACL 被重置，硬链接断开；`s_editTmpSeq` 在同步体与协程体各定义一份。建议 rename 前把原文件权限复制到临时文件；计数或后缀生成收成一处。

**S-4（中）取消语义不统一：list 返回 canceled，glob / grep 返回 failed**（T21-4）。
`filesystem_impl.h:681-686`（list 用 `ToolResult::canceled`）对 `:1469`、`:1511`、`:1595`、`:1675`、`:1992`（`failText("canceled or timed out")`）。建议统一按 `StopReason` 记录：取消回 canceled，超时回 failed。

**S-5（中）路径锁 1ms 轮询、无超时也不接取消**（T21-5）。
`filesystem_impl.h:231-244`（`lockPathBlocking` 用 `sleep_for(1ms)` 死等并占住工作线程）、`:247-265`（协程版每 1ms 重建 timer）、`:179`（函数内 `static PathLockTable table`）。建议改条件变量或信号量加 deadline 与取消轮询；锁表实例随插件共享状态统一管理（与多实例规则冲突）。

**S-6（中）grep 与 edit 没有结果量与输入量上限**（T21-6）。
`filesystem_impl.h:1854-1900`（`loadSearchableText` 读整文件）、`:1970-1990`（content 模式逐行累加 `std::ostringstream`）、`:1605`（`fileGrepExecuteImpl` 约 470 行）、`:1372-1375` / `:2731`（edit 读整文件无体量检查）；read 有 2000 行 / 256 KiB 上限（`:852-853`）。建议 grep 接上与 `execute_command` 相同的截断 + share_store 并设总字节上限；edit 加与 read 一致的预检。

**S-7（中低）逐行读没有单行上限**（T21-7）。
`filesystem_impl.h:2569`（协程 `async_read_until`）、`:943-946`（同步 `std::getline`）：无换行的超大文件请求 `limit=10` 也会先把整行读进内存才报 too large。建议给 `dynamic_buffer` 设上限或按固定块读。

**S-8（中）同步 / 协程执行体整段重复，巨型函数与同形包装**（T21-8）。
`filesystem_impl.h:900-1000` 对 `:2523-2630`（read）、`:1060-1112` 对 `:2634-2685`（write）、`:1325-1414` 对 `:2691-2780`（edit）；`:2354-2470` 的 10 个 `*Execute` 包装；`fileGrepExecuteImpl:1605` 约 470 行、`fileListExecuteImpl:504` 约 300 行。建议抽最小字节流接口让同步与协程只写一份主体；包装用模板或描述表生成。

**S-9（低）timeout 按 double 读再截断成整数秒**（T21-9）。
`filesystem_impl.h:520`、`:1429`、`:1610` 附近 `static_cast<int64_t>(arguments.value<double>("timeout", 60.0))`：`0.5` 变 0，而 `Deadline::after(0)` 表示不限时（`:67-76`）。建议在 `Deadline` 里提供统一解析。

**S-10（低）exclude_patterns 编译两遍，walk_limit_exceeded 捕获分支不可达**（T21-10）。
`filesystem_impl.h:383-384`、`:1522`、`:1733` 对同一列表再编一次 `std::regex`；`:1491-1493` 的 catch 分支不可达（`:377` 设了 `stopOnLimit = true`，注释也承认走不到）；两处判定 `path` 与 `path + "/"` 的规则还不一致。建议复用遍历层已编译的正则并删掉死分支。

**S-11（中）codegraph 结果文本引用的 `agentxx_codegraph_index` 不存在，注册数与日志不符**（T21-11）。
`agentxx_codegraph.cpp:375,391`（尾注让模型去跑不存在的工具）、`:465-720`（只注册 search / context / callers / callees / path 5 个）、`:1009`（日志写 "6 tools"）、插件 yaml 描述含 impact / index / status。建议补注册或改尾注与 yaml；日志数量用注册表长度生成。

**S-12（高，潜在）codegraph 文件监视路径未接通，接通后会 terminate，shutdown 无锁释放查询对象**（T21-12）。
`codegraph_manager.cpp:2025` / `:2099`（start / stopFileWatcher 无调用点）、`:2074`（给仍 joinable 的 `worker_thread_` 赋值会 `std::terminate`）、`:1078`（shutdown 无锁 reset `db_` / `traverser_` / `context_builder_` / `fts_search_`，与持 shared_lock 的查询并发会悬空）。建议整块删掉（连同 `indexFile`、`GitIgnoreCache`），或补齐 join 与独占锁关停并加测试。

**S-13（中）execute_command 截断文本给假 store ID、复制环境跳过 SECRET、Windows 协程版缺取消早退**（T21-13）。
`execute_command_impl.h:131-192`（`truncateWithStoreFormat` 无条件带 `ID \`{}\``，而 `storeId` 默认 -1，`:1328` 等调用点传 -1）、`:1084,1168`（硬编码跳过 `SECRET` 变量，两处重复）、`:1131-1215`（`windowsExecuteAsync` 缺 `:1066-1074` 的启动前取消判断）。建议只在确实写入 share_store 时拼 ID 段；删掉 SECRET 特判；三条启动路径抽出公共前置。

**S-14（中）execute_command_env：Windows 探测忽略超时且在 start 里同步跑，提示词写在 C++ 源码里**（T21-14）。
`execute_command_env.h:145-158`（`runProbeCommand` 直接 `_popen` 阻塞读）、`:430-620`（四套约 200 行提示词内嵌原始字符串）、`:342-350`（代码页变量名只在提示词里出现）；`agentxx_execute_command.cpp:347`（`detectExecEnv` 在 `execStart` 同步调用）。建议补超时与杀进程、探测改异步或延迟到首次调用；提示词移到资源文件；代码页常量与设置代码放同一头。

**S-15（中）权限复核的降级路径与两遍执行**（T21-15）。
`agentxx_filesystem.cpp:283-302`（`decisions.size() != 1` 时放行写目标）、`:311-327`（`runWithPathPermissions` 先收集路径再执行，参数错或无匹配时工具体跑两遍）、`filesystem_impl.h:469-482` / `:636-652`（list 自己实现一份批量过滤）。建议降级策略集中一处并把未过滤结果显式返回给调用方；list 复用 `detail::filterByPermission`；先校验参数再进两遍流程。

### 20.3 重构建议（T21 §3）

- 拆文件：`filesystem_impl.h`（2853 行）按 detail / 路径锁 / read-write-edit / list / glob-grep / transfer 拆成 .cpp，头文件只留声明；`codegraph_manager.cpp`（2496 行）按索引写入、查询、遍历规则拆开。
- 同步与协程执行体合并（S-8）；三个插件入口（`agentxx_filesystem.cpp:347-990`、`agentxx_codegraph.cpp:465-720`、`agentxx_execute_command.cpp:95-265`）改成描述表加注册助手，client 工具行由同一张表生成（避免 `agentxx_execute_command.cpp:414-436` 把 Windows 工具行标题也写成 "Bash" 这类漏改）。
- 超时解析、取消状态位、截断 + share_store 文案、权限过滤各留一处实现。
- codegraph 清理：删未接通的 watch / indexFile 或补齐 join 与锁；两套 ignore 规则合一（`:922-1000` 的 `GitIgnoreMatcher` 与 `:466-590` 的 `GitIgnoreCache`）；`get_all_files().size()` 换 count 查询（`:1937,2005`）；`should_skip` 里被 `find("/.")` 覆盖的 `kSkipAgentxx` 条件（`:590-602`）删掉；`resolveReferences`（`:2310`）补 `invalidateCaches`；`if (logSink_)` 恒假（`:2406`）与重复的 `public:`（`:1009-1010`）清掉。
- 提示词资源化（S-14）。

### 20.4 疑似缺陷与风险（T21 §4）

- list 的 `[Note]` 行占用 `limit` 名额（`filesystem_impl.h:770`、`:600`），`limit=1` 且匹配数超 `max_files` 时只剩提示、没有条目（待核实）。
- edit 临时文件 `{filepath}.agentxx_edit_tmp_N` 进程崩溃时残留，也没有清理旧临时文件的逻辑（`:1379` / `:2743`）。
- 同步 write 不检查 close 后的流状态（`:1108-1111`），磁盘满可能只报 success（协程版检查了 `errCode`）。
- 协程版 write/edit 在插件 reactor 线程里直接调 `std::filesystem` 的 exists / create_directories / rename（`:2643-2656`、`:2720-2730`、`:2771`），大目录或慢盘会阻塞同线程其它协程。
- `rejectNestedDestination`（`:2193`）只做字符串前缀比较，`..`、大小写、短路径写法会漏判。
- grep 的 `catch (...)`（`:1862`）把 `bad_alloc` 也当成跳过该文件。
- codegraph `processFile` 读 `progress_callback_` 未加锁，而 `setProgressCallback`（`:2105`）持 unique_lock 写；`agentxx_codegraph.cpp:846,851` 的日志与进度回调捕获 `&ctx` 裸指针（待核实卸载顺序）。
- execute_command：`procCancelWatchLoop`（`:700-716`）回调捕获 `&proc`、`winJob`，回调由取消请求方线程调用，工作协程可能已析构它们（待核实 `CancelRegistry` 是否在锁内调回调）；popen 回退分支（`agentxx_execute_command.cpp:263-341`）把取消查询移到工作线程，与主分支共享 registry。
- codegraph `writeExtractionResult`（`:2128`）用负数 `source_node_id` 反算下标，是与提取器的隐式约定，头文件未说明。

### 20.5 与其他模块的耦合（T21 §5）

- `filesystem_impl.h` 依赖 `ToolResult` / `ToolStatus` 与 lib 的 `mediaTypeFromExtension` / `maxBytesForMediaType` / `mimeTypeFromExtension`（增删扩展名要两边同步）；`agentxx_fs_plugin.h:10` include `utilxx/diff_util.h` 把 diff 实现带给所有包含它的翻译单元。
- 路径权限：`PathFilterFn` 对应 `agentxx.agent.permission` 表；client 侧 9 个工具行要与 agent 侧 10 个工具同步（`read_media` 无声明项）。
- 命令：截断文案 `[Store: ...]` 与 `toolcall.cpp` 各写一份；`execute_command_env.h:342-350` 的代码页变量名与 `execute_command_impl.h` 的 `kEnvPresets` 要对齐；client 工具行标题见 `agentxx_execute_command.cpp:414-436`（Windows 工具也写 "Bash"）。
- codegraph：`should_skip`（`:590-602`）把 `.github` 一类点目录整体排除，影响索引范围。
- 测试：`test_filesystem_tools.cpp`、`test_command_tools.cpp` 直接 include 实现头，改实现签名会连带测试；codegraph 测试在 `agent/test/plugin/test_codegraph_tools.h`。

## 21. 其他插件（T22）

### 21.1 现状

- T22 组（32 文件 / 13241 行）逐行通读完成（报告在临时目录 `review/T22_other_plugins.md`；子代理被占用，由主代理自行通读）。
- 11 个业务插件：`agentxx_llm_uncensored`（附加系统提示词注入）、`agentxx_math`（表达式求值，`math_impl.h` 1500 行）、`agentxx_planning`（规划工具 + client 侧 Plan 渲染，单文件 1365 行）、`agentxx_rag_search`（向量检索，`rag_search_impl.h` 796 行）、`agentxx_string`、`agentxx_system`、`agentxx_system_monitor`（CPU/内存/GPU 采样 + Info 段落，`cpu_gpu_monitor.cpp` 1500 行分 Win/Linux/macOS 三段）、`agentxx_text_selection_monitor`（系统选区监听，Win32 实现 1345 行）；再加 8 个 example_* 示例插件与 `builtin_plugins.cpp.in` 模板。
- 结构：`PluginBase` 实例上下文 + `createCtxEntry` / `AGENTXX_AGENT_PLUGIN_EXPORT` 生命周期，mount 用 `ctx.spawn` + `finishLater` 协程提交并 co_await 注册；工具回调走 `onWorkerAsync`/`toolAsync`，能力回调走 `capabilityAsync`；planning / system_monitor / example_plugin 还有 `ClientPluginBase` 侧的内容段落 / 工具行 / 命令注册。

### 21.2 问题清单

**T-1（高）选区监听的函数级 static 破坏多实例规则**（T22-1）。
`agent/plugins/agentxx_text_selection_monitor/text_selection_monitor.cpp:1255-1258`（`instancePtr()` 内的 `static Impl* ptr`）、`agentxx_text_selection_monitor.cpp:355`（`cdpWsRoundTrip` 内 `static std::atomic<uint64_t> seq{0}`）：Win32 事件回调靠单例指针找回 Impl，两个实例同时 start 时后者覆盖前者，回调事件打到错误实例。建议把 Impl 指针放实例上下文，序号放实例成员。

**T-2（中）netCallWait 副本第三次出现，无超时无取消也不释放 handle**（T22-2）。
`rag_search_impl.h:409-480`、`agentxx_text_selection_monitor.cpp:56-127`（与 `agentxx_websearch.cpp:58-127` 逐行相同）；`text_selection_monitor.cpp:337-343` 的订阅完成等待也是无超时 `cv.wait`。建议合入 SDK 一份带超时、取消与 handle 释放的实现。

**T-3（中）五份共享插件头几乎逐行相同，且某类 `PluginCtx` 没人用**（T22-3）。
`agentxx_math_plugin.h` / `agentxx_planning_plugin.h` / `rag_plugin.h` / `agentxx_string_plugin.h` / `agentxx_system_plugin.h` 各带相同的 include + `using` 别名 + 一个空的 `PluginCtx`（rag 还多一个无引用的 `store_opaque`），而各 .cpp 又各自定义 `MathPluginCtx` / `StringPluginCtx` / `SysPluginCtx` / `RagPluginCtx`。

**T-4（中）math_impl.h 1500 行：两个巨型 if-else 链，三元两分支都求值**（T22-4）。
`math_impl.h:167-354`（`Lexer::tokenize` 逐字符 if-else）、`:1040-1470`（`evaluateFunction` 约 430 行、70+ 个 `if (lower == …)`）；`:915-925` `parseTernary` 对两个分支都完整求值（`0 ? 1/0 : 5` 会抛 Division by zero）；单词 `=` 也被当作 `==`（`:300-305`）。建议改“名字 → 元数 + 处理函数”表驱动，三元只求值被选分支。

**T-5（中）planning 单文件双端 1365 行，含死字段与死分支**（T22-5）。
`agentxx_planning.cpp`（agent 侧 1-600 行 + client 侧 600-1365 行）；`:367` `ClientCtx::pending_args` 只写不读；`:880-895` `on_client_delta` 先对整条 JSON 做 `find("insert_message")` / `find("agentxx_planning")` 子串预过滤；`:1160` `planningClientSetup` 恒返回 0（create 里的 `!= 0` 是死分支）；`:530-537` `savePlanningFile` 失败只 warn、工具仍回 "success"。建议拆三份 + JSON parse 后按字段判断 + 写盘失败回 `ToolResult::fail`。

**T-6（中）rag：取消/超时缺失、URL 拼接与响应未校验、卸载直接 delete 状态**（T22-6）。
`rag_search_impl.h:452-584`（`fmt::format("{}/embeddings", baseUrl)` 尾斜杠出双斜杠、`respBody["data"]` / `item["embedding"]` 不校验）、`:145-215`（`scanDocument` 不逐次查 `ec`）、`:260-300`（空 chunk 文档丢弃）、`agentxx_rag_search.cpp:108-126`（配置解析 `catch (...)` 静默）、`:155-210`（工具 lambda 捕 `[&st]`）、`:260-275`（`ragUnmount` 直接 `delete st`）。建议 `st` 改 `shared_ptr`（与 `example_multi_mount` 一致）、合并 URL 拼接与响应校验。

**T-7（中）system_monitor：Win GPU 枚举可能空指针、停止不判空、JSON 往返**（T22-7）。
`cpu_gpu_monitor.cpp:198-235`（`EnumAdapters1(...) != DXGI_ERROR_NOT_FOUND` 未判 SUCCEEDED 就 `adapter->GetDesc1` / `Release`）、`agentxx_system_monitor.cpp:490-510`（client 侧 `UsageStat` 从 `usageToJson` 串再 `parseUsage`）、`:625-640` / `:380-385`（stop 不判空 `notify`）、`:147-160`（`queryUsageSync` 局部 `io_context` + `asio::detached`，异常从 `io.run()` 抛出）。

**T-8（中）选区监听：剪贴板/键盘副作用、每次选区新建线程、工具结果自相矛盾**（T22-8）。
`text_selection_monitor.cpp:904-1010`（剪贴板回退 `EmptyClipboard` + `keybd_event` Ctrl+C）、`:1100-1160`（每次选区 `join` 旧线程再 `std::thread`）、`:860-897`（多 range 只保留最后一条，与 `HandleAutomationEvent` 的 `+=` 不一致）、`agentxx_text_selection_monitor.cpp:470-480`（`start` 失败也回 `"running":true`）。建议复用处理线程 + 队列、多 range `+=`、剪贴板保存/恢复。

**T-9（中）插件入口对 `spec` / `notify` 判空不一致**（T22-9）。
多数插件 mount 直接 `AgentRef(*spec)`（`agentxx_math.cpp:96`、`agentxx_string.cpp:143`、`agentxx_system.cpp:76`、`agentxx_system_monitor.cpp:400`、`agentxx_text_selection_monitor.cpp:400`、`agentxx_rag_search.cpp:242`、`agentxx_llm_uncensored.cpp:243`、`example_graph_node.cpp:365`、`example_plugin.cpp:430`），而 `example_event.cpp:200-206`、`example_multi_mount.cpp:168-172`、`example_runtime.cpp:500-505`、`agentxx_planning.cpp:490-500` 判了；unmount / stop 里不少直接 `notify->done(...)` 不判空。建议把校验收进 SDK / 导出宏。

**T-10（中低）libexample_js_execute_command：手工状态机与调试残留**（T22-10）。
`libexample_js_execute_command.cpp:104-360`（每个回调 `new std::pair<ShellCtx*, PluginxxOperatorNotify>` 再手写 delete）、`:395-450`（`resolveOwnInfo` 有相对路径开发回退 `agent/plugins/example_js_execute_command/plugin.js`）；`:33` `opToken` 未用。建议用 `finishLater` + 协程替掉三步回调机。

**T-11（低）system_impl.h：本地时间降级分支重复两份，UTC 格式跨平台不一致**（T22-11）。
`system_impl.h:26-47` 与 `:50-69` 的 `localtime_s` / `localtime_r` + `fmt::format` 各一份；`:77` UTC 行一律 `std::format("{:%Y-%m-%d %H:%M:%S}", now)`，与同一函数里注释的“Android/llvm libc++ 无 chrono tzdb”不一致。

**T-12（低）示例插件的零碎问题**（T22-12）。
`example_graph_node.cpp:150-170` 节点里 `Json::parse` 无 try/catch；`:370` mount 不判 `spec`；`example_runtime.cpp:263` `listRuntimeJsonAsync` 的 `parse` 不校验；`example_plugin.cpp:345-360` 提示词比对用 `find("\"example_echo\"")` 子串；`example_event.cpp:260-280` unmount 直接 `delete state`（依赖“失败不调 unmount”约定）。

### 21.3 重构建议（T22 §3）

- 把 `netCallWait`（三份）等常用同步桥收进 SDK：带超时、取消、handle 释放；`subscribe_broadcast` 的同步等待同。
- 共享插件头合一份（T-3）；`spec` / `notify` 校验放 SDK（T-9）。
- `cpu_gpu_monitor.cpp` 三段平台实现按平台拆独立 .cpp（现在每段都重复类壳三行）；`agentxx_text_selection_monitor` 同理。
- `math_impl.h` 改表驱动（T-4）；`agentxx_planning.cpp` 拆三份（T-5）；rag 的 `st` 改 `shared_ptr`（T-6）。
- 示例插件里的手工回调状态机改协程（T-10），与其它 `ctx.spawn` 示例统一。

### 21.4 疑似缺陷与风险（T22 §4）

- `text_selection_monitor.cpp:1255` `instancePtr()` static：与 T-1 同源；挂/卸瞬间 `WinEventProc` / `MouseProc` 可能看到旧 `Impl*`。
- `text_selection_monitor.cpp:860-880` 多 range 只保留最后一条（待核实）。
- `cpu_gpu_monitor.cpp` Windows `buildGpuCache` 的 `EnumAdapters1` 返回值未判 SUCCEEDED 就解引用 `adapter`（待核实 DXGI 行为）。
- `agentxx_rag_search.cpp:260-275` `ragUnmount` 直接 `delete st`：若卸载时仍有工具回调在网络等待（无超时），`st` 悬垂（待核实 host 是否等待进行中的工具结束才 unmount）。
- 已核对 `agent/lib/src/plugin/plugin_mount.cpp:297-320`：挂载失败不调 unmount，所以 `rag` catch 里 `delete st`、`example_event` 的 `delete state`、`example_multi_mount` 的 `delete handle` 不存在二次释放（主程序侧那个 `entry->mount.mountInFlight = false` 在 `entries_` erase 之后写 `entry` 属 T08 F-1 已知问题）。
- `agentxx_system_monitor.cpp:125` `usageToJson` 写 `gpu_count`，client `parseUsage` 却数 `gpus` 数组长度；两处统计方式不同（待核实）。
- `example_runtime.cpp:378` `ChannelEvent` 的 `text` / `payloadJson` 直接构造 `std::string`（data 可能 null → `std::string{nullptr, 0}` 是 UB，待核实框架是否保证非空）。
- `libexample_js_execute_command.cpp:410-425` 开发回退路径会在生产机器上打开相对路径 `agent/plugins/...`。

### 21.5 与其他模块的耦合（T22 §5）

- 生命周期约定：全部插件依赖 `plugin_mount.cpp` 的“挂载失败不调 unmount”与“stop 后按挂载记录统一撤销”；改这两条会波及本组全部插件。
- 接口表：`agentxx.agent.prompt`（llm_uncensored、planning、example_plugin）、`agentxx.agent.capabilities`、`agentxx.agent.broadcasts`、`agentxx.agent.control`（`register_command`）、`agentxx.agent.session`（`get_llm_messages`）、`agentxx.agent.graph`（`get_graph_json` / `set_graph_json` / `graphNodeAsync`）、`agentxx.agent.runtime`（`mountRoot` / `openChannel` / `addTrigger` / `addRuntimeTimer`）、`agentxx.net`（`http.fetch` / `ws.connect` / `ws.send` / `ws.close`）、`agentxx.agent.resources`、`agentxx.json`（`json_get_string` / `jsonEscape`）。
- 广播频道名：`agentxx.client.plugin.agentxx_system_monitor.usage_enabled`、`plugin.agentxx_system_monitor.usage`、`plugin.agentxx_planning.planning`、`plugin.example_event.build/ready`、`plugin.example_plugin.progress`、`agentxx.agent.host.client_attached`、`agentxx.client.delta`、`agentxx.client.session_switch`、`agentxx.agent.notify.turn.start`、`agentxx.agent.round.start`、`agentxx.client.plugin.example_plugin.hello`。
- 构建：`builtin_plugins.cpp.in` 由 `plugins/CMakeLists.txt` configure 生成；内置插件入口符号靠 per-source 改名 + `pluginxx::setBuiltinPluginProvider` 静态注册。
- `agentxx_planning` 客户端依赖 `deltaToJson` 字段序与字段名（`message.role` / `message.tool.tool_name` / `tool_finished` / `tool_result`）。
- 测试：`test_math_tools.cpp` / `test_rag_search_tools.cpp` / `test_string_tools.cpp` 直接 include 插件实现头；`test_llm_uncensored.cpp`、`test_text_selection_monitor.cpp`、`test_plugin_example_runtime.cpp` 走插件模块。

## 22. benchmark（T23）

### 22.1 现状

- T23 组（14 文件 / 11567 行）逐行通读完成（报告在临时目录 `review/T23_benchmark.md`；子代理被占用，由主代理自行通读）。
- 独立可执行 `agentxx_benchmark`：`benchmark_main.cpp` 注册模块表；`bench_util.h` 放结果结构、`BenchReporter` 单例（JSON 与 Markdown 报告、基线对比、合并结果）和 `runBench`；`bench_resource_util.h` 放 5 插件配置、mock LLM、逻辑内存估算、token 校准；`bench_mem_probe.h` 做跨平台内存与模块分解；`bench_resource.cpp` 覆盖 stdio 客户端、FFI 共享库对照（P0–P5）与子进程隔离聚合；`bench_resource_real.cpp` 覆盖真实 TUI、仅 server、两进程、逐插件归属与 7 档长上下文；其余是字符串 / Aho-Corasick / 正则 / 渲染 / 路由 / CodeAgent 初始化微基准。
- 结果流：mock LLM 驱动 `CodeAgent` + `AgentHost` / `LocalHostRuntime`，各场景采集 `ResourceResult` 交给 `BenchReporter`；进程内存由 OS 接口采样。

### 22.2 问题清单

**U-1（中）长上下文场景单函数约 1030 行**（T23-1）。
`bench_resource_real.cpp:2159-3190`（`runLongCtxScenario`）：环境变量解析、mock LLM、两形态创建、驱动循环、采样、汇总、清理都在这一个函数里，`withTui` 布尔分散在十余处。建议拆 `LongCtxOptions` / `LongCtxSession` / `LongCtxDriver` / 汇总输出，形态差异用策略对象。

**U-2（高）提前返回时仍有可 join 线程**（T23-2）。
`bench_resource.cpp:207`、`bench_resource_real.cpp:558`、`:2368`（`LocalHostRuntime::create` 失败直接 `return`，`agentThread` 已启动）与 `:2680`（`userTokensPerRound == 0` 只停 TUI 后 `return`）：局部 `std::thread` 析构时 joinable → `std::terminate`。建议线程 / runtime / host / 临时目录收进 RAII 场景对象统一清理。

**U-3（中）FFI 符号表手写 17 个，与 map 的 33 个不对齐**（T23-3）。
`bench_resource.cpp:572-700`（`FfiBenchLib`）注释称与 `ffi_symbols.map` 一一对应，实际只解析用到的 17 个符号；缺符号仅运行期打印并跳过场景。建议由 map 生成名单或加测试核对，缺符号按失败处理。

**U-4（中）插件 / 可执行路径写死 Linux 构建目录**（T23-4）。
`bench_resource_util.h:664-680`、`:712-760` 只在 `cwd/agent/build/linux-release|linux-debug/...` 探测；Windows/macOS 构建找不到插件仍继续，数字不可比。建议 CMake 注入目录或读环境变量，找不到即失败。

**U-5（中）函数级 static 缓存与单例**（T23-5）。
`bench_util.h:572`（reporter 单例）、`bench_resource_util.h:634`、`:954`（`getCalibratedCounts` 校准消息表）、`:1130`、`:1142`、`bench_render.h:36`、`bench_mem_probe.h:762`；同进程连跑场景时共享状态。建议校准结果显式传参、用完释放，reporter 由场景持有并可 reset。

**U-6（中）两份 mock LLM，判定靠请求体子串**（T23-6）。
`bench_resource_util.h:1216` 与 `bench_resource_real.cpp:1749` 各自匹配 `"stream":true` / 整句压缩提示词 / `RES-BENCH`，两份实现已分叉。建议合并为一份并按 `utilxx_base::Json` 字段判定。

**U-7（中）`BenchReporter` 手写 JSON 串，与 Markdown / 基线比较混在一个类**（T23-7）。
`bench_util.h:569-1400`，`buildJson` 960-1140 手拼 + `escapeJson` 1349，读回却用 `Json::parse`（397）。新增字段要改四处，NaN/inf 可能写出非法 JSON。建议写入改 `utilxx_base::Json`，报告渲染拆独立文件。

**U-8（中）Windows 堆探针：自写 `HeapSummaryRaw` 与逐块 `HeapWalk`**（T23-8）。
`bench_mem_probe.h:759-805` 动态取 `HeapSummary` 并手写结构布局；`:526-612` `HeapWalk` 循环内分配/排序，`GetLastError` 在分配之后读取。建议用 `<heapapi.h>` 的 `HEAP_SUMMARY`、`HeapWalk` 前 `SetLastError(ERROR_SUCCESS)` 且循环内不分配。

**U-9（低）采样点重复扫描会话库与逐条估算**（T23-9）。
`bench_resource_real.cpp:2510-2545`（`readStoreBytes`）与 `collectStoreLogicalMem` 在一个采样点各遍历一次目录；`extra.clientBytes` 逐条估字节，`fillSessionDetail` 生成整段 LLM JSON 取长度。建议合成一次遍历复用。

**U-10（低）`StdoutCapture` 进程级重定向 fd 1**（T23-10）。
`bench_resource_real.cpp:78-150` 用 `dup2` 替换整进程 stdout 截获 FTXUI 绘制；其它线程/子进程写 fd 1 会被一并吞掉，失败静默改 `/dev/null`。建议限制范围或给 TUI 输出注入 sink。

**U-11（中）子进程聚合失败只打印不算失败**（T23-11）。
`bench_resource.cpp:1707-1815`：6 场景失败 / 超时 / 无报告只累积 `failNotes` 文本，退出码仍为 0；合并靠目录里最新 `bench_*.json`（残留旧文件会合错）；超时硬编码 30 分钟（`:1748`）。建议固定输出文件名、返回失败计数、超时可配。

**U-12（低）资源场景清单在三处手工维护**（T23-12）。
`benchmark_main.cpp:128-160` 注册表、`bench_resource.cpp:1676-1705` 的 `resourceSceneModules` 与 `runResourceSceneInProcess` if 链、帮助文本；新增场景易漏改。建议一张表驱动列出、分发与聚合。

**U-13（低）`runBench` 未处理 `iterations == 0`，微基准模板重复**（T23-13）。
`bench_util.h:1412-1460`：0 迭代时直接访问 `durations[0]`；无预热轮；各 `bench_*.h` 的输入准备与打印模板相同。建议 0 迭代返回空结果、增加预热参数、收进统一 fixture。

### 22.3 重构建议（T23 §3）

- 公共层拆三块：结果结构与统计（`bench_util`）、报告读写与基线对比（`report`，JSON 用 `utilxx_base::Json`）、平台探针（`probe_*.cpp`，头文件只留声明；现在 `bench_mem_probe.h` 1667 行会被每个基准翻译单元展开）。
- 资源场景统一接口 + 一张清单表；线程 / runtime 用 RAII 对象持有，所有退出路径共用清理。
- mock LLM 合并一份，按 JSON 字段判定；`StreamingLlmSim` 与 `startResourceLlmSimServer` 的流式分片复用。
- 长上下文场景按 U-1 拆分；采样点先取一次快照、再算派生指标，避免重复扫盘。
- 去掉 `bench_render.h:36`、`queryHeapStat` 等静态缓存；`getCalibratedCounts` 改名并显式返回、用完释放。

### 22.4 疑似缺陷与风险（T23 §4）

- `std::promise` + `future.get()` 在主线程无超时等待 io 线程：`bench_resource_real.cpp:1585`、`:1630`、`:2601` 及 `readSession` / `collectLogicalForLongCtx`，io 线程卡死则基准挂起（待核实）。
- `getCalibratedCounts` 的 `while (tok < 98000)` / `while (tok2 < 198000)` 每轮都对整个消息列表重新数 token，耗时随组数增长近平方；若 `countLlmTokens` 恒小于阈值会死循环（待核实）。
- `sampleHeapBlocks` 的 `GetLastError` 在循环内分配之后读取，可能不是 `HeapWalk` 留下的值（待核实）。
- `parseResourceResultsFromJson` 不校验数值范围，缺失字段读成 0；`cpuIdlePct` 默认 `-1.0` 是否参与基线差值需核实 `printComparisonSummary`。
- `bench_util.h:948` 附近输出目录创建失败会返回，但 JSON 文件打开失败只打印，子进程聚合侧会记为"无报告"。
- 流式 mock 的 UTF-8 边界让步逻辑在 `pos + len == reply.size()` 时停止，不会越界，但最后一个分片可能比 `step` 多若干字节，属预期。

### 22.5 与其他模块的耦合（T23 §5）

- 直接依赖 `AgentHost`、`LocalHostRuntime`、`CodeAgent`、`AgentConfig`、`Session::viewWindow()` / `pendingInputCount()` / `contextStats` / `metrics`、`SessionRuntime::queueSizeForTest()` / `turnActive()`；内部改名会破坏基准。
- 依赖 `TUIClientAgentIO`、`TUITheme`、`ClientPluginManager`、`TuiPluginAdapter`、`TUIClientAgentIO::frameStats()`；`AGENTXX_BUILD_CLIENT` 关闭时多个场景跳过。
- 依赖 `SummarizationMiddlewareHandle::countTokens`（以空 `AgentContext` 弱指针调用）做 token 校准，中间件计数实现变化会直接改基准数字。
- 依赖 FFI 共享库导出：`agent/lib/ffi_symbols.map`（33 个中用到 17 个）与 `agentxx/ffi_api.h` 结构体；FFI 结构体字段变化需同步 `bench_resource.cpp` 的 P0–P5 参数。
- 依赖构建目录命名与 `exec/plugins/<name>` 位置；`docs/zh-cn/design/benchmark.md` 被注释多次引用，输出字段变化需同步该文档。

## 23. 插件头文件与客户端插件管理器（T07）

### 23.1 现状

- T07 组（29 文件 / 14443 行）逐行通读完成（报告在临时目录 `review/T07_plugin_headers_client.md`；子代理被占用，由主代理自行通读）。
- agent 侧公开头：`plugin_framework.h`（pluginxx 类型 using 列表）、`plugin_mount.h`（挂载记录 Entry 与撤销记录）、`plugin_manager.h`（`PluginInstance` / `PluginTool` / `PluginManager`）、`plugin_interfaces.h`、`runtime_state.h`、`tool_registry.h`、`tool_result_frame.h`、`plugin_command_port.h`、`plugin_paths.h`、`plugin_sides.h`、`builtin_plugins.h`、`net_service.h`、`session_cancel_snapshot.h`、`plugin_graph_node.h`。
- 客户端运行时：`ClientPluginManager`（头 2036 行 / 实现 5058 行）拆出 `client_plugin_ui_content.cpp`（2162 行，声明式内容注册/快照/激活/生成收尾）、`client_plugin_ui_binding`、`client_ui_surface`、`ui_variables`、`builtin_tool_renderers`、`client_plugin_kind`（脚本形态运行器调用）、`client_plugin_manager_domain_services`、`client_plugin_manager_net`。

### 23.2 问题清单

**V-1（中）`ClientPluginManager` 承担七块职责，实现分散在 7500 余行**（T07-1）。
头 2036、`client_plugin_manager.cpp` 5058、`client_plugin_ui_content.cpp` 2162；加载/生命周期、UI 注册表、命令、快捷键、定时器、overlay、内容运行时、远端广播需求、工具渲染缓存、网络、会话状态都在一个类。建议拆内容控制器、工具渲染服务、overlay/定时器/快捷键服务。

**V-2（高）三套回调句柄用裸 new/delete，存在二次收尾竞态与泄漏**（T07-2）。
`client_plugin_manager.cpp:1271-1335`（`ReplySlot`）、`:1673-1681`、`:1776-1782`（插件已 `done` 后返回非 OK 时再次 `ReplySlot::onDone(raw, …)`，io 线程可能已 `delete raw`）；`client_plugin_ui_content.cpp:2106-2136`、`client_plugin_kind.cpp:99-105`。建议统一一份 `shared_ptr` 自持有的一次性回调句柄。

**V-3（高）`runLoaderTask` 无线程池任务异常保护，异常时加载协程永不返回**（T07-3）。
`client_plugin_manager_domain_services.cpp:34-59`：工作体 `*result = fn(); asio::post(ex, ...cancel)`，`fn()` 抛异常则线程池任务终止进程且 `timer->cancel()` 不执行；`*result` 跨线程无同步。建议 try/catch + 完成通知必发 + promise/channel，并核对 agent 侧同名实现。

**V-4（中）`invokeKindCapability` 跨线程写状态、跨线程取消定时器、超时后仍写**（T07-4）。
`client_plugin_kind.cpp:35-45`、`:88-160`：普通 `bool` / `std::string` 字段被运行器线程写、io 线程读；`state->wake->cancel()` 从回调线程调用；运行器不回调时 `KindCallBridge` 泄漏。建议回调只投递回 io 执行器处理。

**V-5（中）`parseKindAnswer` 把非 JSON / 无 `ok` 字段回答当成功；卸载失败也清 `kindLoaded`**（T07-5）。
`client_plugin_kind.cpp:59-83` 空文本、解析失败、非对象、无布尔 `ok` 一律 `ok=true`；`:216-240` 卸载前就置 `kindLoaded=false`，失败只记日志，之后不再重试。建议严格校验应答，卸载成功后才清标记。

**V-6（中）`loadNativeAsync` 约 470 行、失败出口重复 8 次清理**（T07-6）。
`client_plugin_manager.cpp:554-1027` 各检查分支复制 `releasePluginName` + `NativeLoader::close(handle)`；`:905-1027` 的 `loadConfiguredClientPlugins` 又做一遍接口协商预检。建议 RAII guard + 准备结果对象。

**V-7（中）`publishUiContentSnapshot` 手工维护 5 份缓存并比较 15 个字段**（T07-7）。
`client_plugin_ui_content.cpp:474-640`：entries/contents/slots 各自对比缓存，长串 `&&`，之后三段删缓存 + 三次排序。新增字段易漏；撤销路径分散在 `unregisterUiContent`、`undefineUiSlot`、`detachUiContent` 与本函数。建议拆小函数、按版本戳重建，去掉与 `ContentHost::rendered` 重复的文档缓存。

**V-8（中）高频事件路径解析登记表 JSON 并全量扫描**（T07-8）。
`client_plugin_manager.cpp:1933-1935`（`onDelta` 逐条转 JSON 发布）、`:1961-2030`（`onPluginData` 在 `:2008` 对每条 `plugin.<名>.*` 调 `listJson` + `Json::parse` 判断订阅数）、`:4572-4610`（`onBroadcastChanged` 无条件扫装饰/渲染缓存/内容运行时）。建议登记表提供订阅计数，`onBroadcastChanged` 先按需求集合判断。

**V-9（低）定时器、快捷键句柄、工具行绑定只增不减**（T07-9）。
`client_plugin_manager.cpp:3889-3945`、`:4083`、`client_plugin_ui_content.cpp:2003`：结束的定时器保留、每次注册新 `AgentxxKeybind` 追加、工具行绑定不回收。建议句柄改整数 id + 表内查找，绑定按进行中的引用回收。

**V-10（低）死三元与未定义声明**（T07-10）。
`client_plugin_ui_content.cpp:679` 的 `entry.id = shortId.empty() ? fullId : fullId;` 两分支相同；`client_plugin_manager.h:1402` 的 `resolveUiContentJson` 仅声明无定义。建议直接赋值并删声明。

**V-11（低）`plugin_interfaces.h` 说明重复 35 行；`plugin_manager.h` 间接包含 agent 运行时头**（T07-11）。
`plugin_interfaces.h:1-33` 与 `:47-80` 是同段说明两份；`plugin_manager.h:1-30` 经 `runtime_state.h` 引入 `local_host_runtime.h`、`config.h`、`asio/steady_timer.hpp`。建议删重复说明，`runtime_state.h` 改前向声明，拆 `PluginInstance` / `PluginTool` 头。

**V-12（中）`sendUserInputToPeer` 丢弃 `sessionId`**（T07-12）。
`client_plugin_manager.cpp:4207-4218`：`(void)sessionId` 后直接 `uiAdapter_->sendPluginMessage(text)`；多会话下插件指定其它会话时会发到当前会话。建议适配器接口带会话 id 或显式拒绝不匹配。

**V-13（低）内置工具行渲染器硬编码 7 个 lib 工具的参数/结果字段**（T07-13）。
`builtin_tool_renderers.cpp:40-70`、`:130-430`：`opt` / `offset` / `limit` / `id` / `tasks` / `message` / `messages` / `delayMs` / `timeoutMs` / `event` / `end` 等字段名与 lib 工具 schema 无编译期联系，字段改名只会让折叠内容退化为空。建议共享声明或加测试对照。

### 23.3 重构建议（T07 §3）

- 按控制器拆 `ClientPluginManager`；`client_plugin_ui_content.cpp` 快照构建按集合拆分。
- 统一一次性回调/通知工具替换 `ReplySlot`、`ToolContentDoneState`、`KindCallBridge` 与 `xx_cnet_call` 的 `new shared_ptr<OpCore>`。
- 加载路径引入 RAII guard 与准备结果对象；`loadConfiguredClientPlugins` 与 `loadNativeAsync` 共用接口协商。
- 定时器/快捷键改整数句柄；工具行绑定按引用回收；运行器应答严格按 JSON 校验。
- `runLoaderTask` 与 agent 侧同名实现合成一份带异常保护的线程池转发工具。

### 23.4 疑似缺陷与风险（T07 §4）

- `publishClientChannel`（`client_plugin_manager_domain_services.cpp:342-346`）在 `registry->publish` 失败后仍调 `onBroadcastChanged(channel)`。
- `performToolRender` 的收尾（`client_plugin_manager.cpp:1543-1600`）不复查实例状态/租约/绑定 `active`，停用或卸载后晚到结果仍写缓存（待核实生命周期是否等已投递任务）。
- `toolContentRender`（`client_plugin_ui_content.cpp:2078-2136`）在异步回调与返回非空 `error_out` 并存时，读取 `called` / `delete state` 与 `toolContentDone` 释放 `state` 存在竞态（待核实）。
- `onPluginData` 解析 `HostServerPlugins` 失败时静默保留旧列表（`client_plugin_manager.cpp:1967-2000`）。
- 渲染回调的 `Json::value<int64_t>` 遇类型不符参数可能抛异常，被 `ReplySlot::finish` 吞掉后退回默认渲染（待核实）。
- `setTimer` 把 `ClientTimerImpl*` 经 `reinterpret_cast` 当 `AgentxxTimer*` 返回与取消（跨类型指针转换写法风险）。
- `onBroadcastChanged` 的快照对比只比 `view->json`，`hasAnimation` / `hasError` 单独变化时不通知（待核实是否总伴随 `json` 变化）。

### 23.5 与其他模块的耦合（T07 §5）

- 依赖 `pluginxx::PluginHostLifecycle` / `PluginHostCore` / `DomainServices` / `OpCore` / `PluginExecutorThread` / `pluginxx::ui::ContentHost` / `pluginxx::host::UiRegistry`；共享库的回复与生命周期协议变化直接影响客户端回调生命周期。
- `plugin_mount.h` 与 `plugin_mount.cpp`、权限中间件、`prompt`、图节点、资源应用器互相引用；`RuntimeChannel` 持有 `LocalHostRuntime`。
- 客户端 UI 适配器接口（`PluginUiAdapter` 的 `onContentRegistered` / `onContentUpdated` / `onToolDecorUpdated` / `onToolRenderUpdated` / `onSlotChanged` / `watchBroadcasts` / `onOverlayOpen` 等）由 TUI 与 FFI 嵌入方实现，改接口需同步两端。
- 频道/协议：`agentxx_broadcast_ids.h`、`Topic::ClientInterfaces`、`agentxx.agent.host.server_plugins`、`WireDelta` / `WireTurnResult` / `WirePluginData`。
- 测试与校验：`agent/test/plugin/` 下测试直接依赖这些头；`boundaries` 校验接口表数量（agent `9 + 10`、client `10 + 7`）与文档一致。
- `plugin_framework.h` 的 using 列表是 `pluginxx` 类型进入 `agentxx::plugin` 的唯一入口，增删共享类型需同步。

## 24. 构建 / schema / 脚本（T25）

### 24.1 现状

- T25 组（30 文件 / 7753 行）逐行通读完成（报告在临时目录 `review/T25_build_schema.md`；子代理被占用，由主代理自行通读）。另读 `agent/lib/CMakeLists.txt`（497 行，不在本组清单）。
- schema 与生成物：`ids.def.json`（能力 1、通知点 7、取值点 5、广播 13、前缀 1）、`config-keys.json`（67 键：server 57 / both 7 / none 3，none 为废弃旧键）、`wire-schema.json`（protocolVersion 6，44 条消息）、`agentxx-ui-kit.def.json`（9 个组件）、`agentxx-ui-blocks.def.json`（2 个块 + color 枚举 5 个会话角色色）、`agent/js/agentxx_ui_kit.js`（生成物，模板 JSON 单行）。
- 生成入口：`gen_ids.ps1` → `agent/tool/gen_ids.dart`（写 3 份 id 头）；`gen_ui_kit.ps1` → 子模块 `cxx_pluginxx_ui/tools/gen_ui_kit.ps1`（写 kit 头、JS、两份设计文档）。
- 构建：11 个平台脚本加 `deps/libbuild.sh` / `deps/prepare_windows_deps.ps1`；每个脚本自己准备 Boost/OpenSSL/ragel、拼 `cmake -D...`、build/install、strip 或复制运行库、打包。
- 检查与辅助：`gate.sh` / `gate.ps1`、`check_plugin_exports.sh`、`check_sdk_negative_compile.sh`、`build_plugins.sh` / `.ps1`、`bump_version.sh`、`linux_temp_test_run.sh`。`agent/script/` 共 22 个脚本文件。

### 24.2 问题清单

**W-1（高）构建脚本逐段复制同一套流程，平台开关分散在 11 个脚本**（T25-1）。
`-DAGENTXX_BUILD_TEST` / `-DAGENTXX_BUILD_CLIENT` / `-DAGENTXX_ENABLE_HYPERSCAN` / `-DXX_IS_RELEASE_D` 各出现在 11 个脚本，`-DAGENTXX_ENABLE_MIMALLOC` 8 个；读 `agent/VERSION` 的块 8 份（`linux_debug_build.sh:127-135`、`macos_debug_build.sh:144`、`cross_android_release_build.sh:126`）、ccache 6 份、环境检查 4 份、`_strip_resign` 2 份（`macos_release_build.sh:184-203`、`macos_x64_release_build.sh:171`）。建议把平台→开关的推导收进 CMake / Presets，脚本只留平台特有步骤。

**W-2（中）`linux_temp_test_run.sh` 使用未定义变量、配置残缺且目标不存在**（T25-2）。
`:7-8` 的 `$abi` 从未赋值；算出的 `BOOST_ROOT` / `OPENSSL_ROOT_DIR` 也没传给 `:10-13` 的 `cmake`；`:20` `--config debug` 小写；`:36` 运行 `./test_temp`，实际测试程序叫 `agentxx_test`；全仓库 grep 只有它自己。建议删除。

**W-3（中）依赖与工具链下载没有校验，版本与来源各写一份**（T25-3）。
`libbuild.sh:132`、`:213`、`:297-300`、`:430` 的 `agxxdeps_download` 都不传 sha256（函数在 `:66-110` 已支持）；Boost-for-Android `git clone --depth 1` 个人仓库（`:369`）无固定提交；`cross_windows_release_build.sh:71-76`、`:115` llvm-mingw 下载无校验且落在固定 `/tmp` 路径；Windows OpenSSL 取最新 4.x / 回退 4.0.2（`prepare_windows_deps.ps1:221-243`），其它平台固定 4.0.1；Windows 下载 ragel 6.10 却放进 `tools/ragel-7.0.4`（`:300-302` 对 `:314`）。建议一份依赖清单（版本 + URL + sha256 + 可选提交号）供 sh/ps1 共读。

**W-4（中）`AGENTXX_DEPS_FORCE=1` 对 Boost / OpenSSL 实际不生效**（T25-4）。
`libbuild.sh:119-121`、`:202-204`、`:357-360`、`:418-420` 的 FORCE 分支只删标记文件；`agxxdeps_done`（`:54-64`）只看产物文件是否存在，不看标记，产物在就仍打印“已构建, 跳过”。只有 ragel 自建分支判断了 FORCE（`:283`）。建议 FORCE 直接跳过复用分支，或让 `agxxdeps_done` 以标记为准。

**W-5（中）`prepare_windows_deps.ps1` 提权安装拿不到退出码，异常路径不释放 WebClient**（T25-5）。
`:282-287` `Start-Process -Verb RunAs -PassThru -Wait` 后的 `$p.ExitCode` 提权进程常为空，`$null -ne 0` 为真会误报失败，后面的产物检查（`:288`）走不到（待核实）；`Get-OpenSSL-Meta`（`:183-197`）吞掉所有异常返回 `$null`；`Download-File` 的 `$wc.Dispose()` 只在成功路径（`:66`）。建议以产物文件为准判定安装结果，`Download-File` 用 try/finally。

**W-6（中）`check_plugin_exports.sh` 只做单向白名单，缺必需入口符号也通过**（T25-6）。
`:29`、`:33-46` 只比较“导出的符号是否都在白名单内”，不检查 5 个入口符号（agent / client 各自）是否齐全；`nm` 两次都失败时 `symbols` 为空，`unexpected` 也为空且 `checked` 加 1，结论为 OK；默认目录 `:20` 相对 cwd。建议补必需符号检查，`nm` 失败算错误，默认目录按脚本位置推导。

**W-7（中）`gate.sh` 与 `gate.ps1` 检查项不一致，`--build` 不安装、不构建插件**（T25-7）。
`gate.sh:77` 只编内层测试工程的 `agentxx_test`，没有 `cmake --install`，而测试程序与测试支持插件都装在 `${build_dir}/exec`（`windows_debug_build.bat:374-376`），跑的是旧安装产物；头部 `:5` 却写“只构建检查需要的目标 (agentxx_test / 插件)”；`gate.ps1:52` 固定 `--parallel 8` 且同样不 install；`gate.ps1:68-73` 额外跑 `gen_ids.dart --check`，`gate.sh` 没有这项，Linux 侧发现不了 id 头漂移。建议补 install、插件目标与该检查，并行数读环境变量。

**W-8（中）Windows 的环境判断与 VS 发现写了三份**（T25-8）。
关 vcpkg 的变量在两份 bat 与 `build_plugins.ps1:56-64` 各一份；VS 探测在 `windows_debug_build.bat:205-221`、`windows_release_build.bat:85-99`、`prepare_windows_deps.ps1:62-86` 三份；依赖产物判断在 `windows_debug_build.bat:222-228` 与 `windows_release_build.bat:102-108` 各一份；并行数兜底两份。建议收进一个 PowerShell 模块，bat 只做入口。

**W-9（中）`build_plugins.sh` / `.ps1` 两套实现，目标探测、锁与统计方式不同**（T25-9）。
sh 解析 `cmake --build --target help`（`:105-116`），ps1 找 `agentxx_plugins_builtin\<name>\<name>.vcxproj`（`:89-94`）；锁一边是 mkdir 目录 + pid/started 文件（sh `:151-176`），一边是 JSON 锁文件（ps1 `:131-162`）；未重新链接判断 sh 用秒级 `date +%s` 与 mtime（`:251`），ps1 用 `LastWriteTime`（`:248`）；逐目标遇错即停时两者都按 `total - failed` 统计，把未执行目标算作成功（sh `:266`、ps1 `:263-266`）。建议目标清单由 CMake 导出、锁与统计只留一份实现。

**W-10（中）`deps/libbuild.sh` 内部重复、输出协议脆弱、Android 路径写死**（T25-10）。
OpenSSL 源码“下载 + 解压 + 改名”约 30 行在 `:208-240` 与 `:425-447` 各写一遍；`agxxdeps_done` 的 `_tag` 参数未使用（`:54-55`）；`agxxdeps_ensure_ragel` 靠 stdout 最后一行返回 bin 目录（`:279`、`:332`），调用方 `$(... | tail -n1)`（`linux_debug_build.sh:99`、`macos_release_build.sh:52`），日志也在 stdout；NDK 的 `prebuilt/linux-x86_64/bin` 写死在 `:457` 与 `cross_android_release_build.sh:211`、`:218`；Boost-for-Android 的 `--target-version=21` 固定（`:389`）与可覆盖的 `ANDROID_PLATFORM`（`cross_android_release_build.sh:68`、`:144`）不一致。建议抽公共函数、改用变量传结果、NDK 主机目录按 `uname` 推导、API 级别统一传参。

**W-11（中）多数 `.sh` 构建脚本没有 `set -e`，中途失败会被后续成功步骤掩盖**（T25-11）。
`linux_debug_build.sh`、`linux_release_build.sh`、`macos_debug_build.sh`、`macos_release_build.sh`、`macos_x64_release_build.sh`、`ios_release_build.sh`、`cross_android_release_build.sh`、`linux_temp_test_run.sh` 都没有 `set`；典型 `linux_release_build.sh:216-219`：strip 失败不检查，后面的 `find ... -exec strip` 退出码覆盖前面，脚本最终退出码 0。Windows 侧同类步骤多为只警告（`windows_release_build.bat:242-246`）。建议统一 `set -euo pipefail`，可容忍失败的命令显式 `|| true` 并打印警告。

**W-12（低）生成脚本的前置条件与路径约定分散**（T25-12）。
`gen_ids.ps1:16-20` 直接调 `dart` 不检查是否存在；`gen_ids.dart:22-33`、`:337-345` 的输入输出都是相对仓库根的常量路径，必须从根目录运行；`gen_ui_kit.ps1:31-35` 依赖子模块生成器，一次写 lib 头、JS 与两份设计文档；`agent/js/README.md:36-48` 说明 JS kit 要拼接到插件脚本前、不能单独加载。建议合并为一个生成入口并检查 dart/子模块；为界面 kit 生成物加一致性测试。

**W-13（低）生成的 JS kit 把协议版本写成裸常量，展开器有两处限制**（T25-13）。
`agent/js/agentxx_ui_kit.js:11-14` 的 `kitVersion = 2`、`apiVersion = 6` 与 `wire-schema.json` 的 `protocolVersion` 6 各自独立；`:17` 的 `TEMPLATES` 是单行约 10 KB；`expandMap`（`:66-83`）复制 `values` 不含 `item`，嵌套 `$map` 看不到外层 `item`；`expandNode`（`:87-90`）把任何 `$` 开头且无 `{` 的字符串当变量名。改动在生成器侧（子模块）。

**W-14（低）`bump_version.sh` 提示的提交信息不符合仓库约定，且总是写根目录 VERSION**（T25-14）。
`bump_version.sh:44-49`、`:56`、`:59`：提示 `chore: bump version to ...` 与 `范围: 做了什么` 不一致；`root_dir` 恒存在，根 `VERSION` 无条件写出；格式校验只要求 `数字.数字` 前缀。

### 24.3 重构建议（T25 §3）

- 统一构建入口：公共函数按平台/配置生成 CMake 参数（或 CMakePresets），11 个构建脚本只保留依赖、strip、运行库、打包步骤；删掉 `linux_temp_test_run.sh`。
- 依赖清单单一来源：版本、URL、sha256、可选提交号写一份 JSON，sh 与 ps1 共读；修正 `AGENTXX_DEPS_FORCE` 语义。
- `gate.sh` / `gate.ps1` 共用检查清单；`--build` 补 `cmake --install` 与插件目标；两侧都校验 `gen_ids --check`。
- `build_plugins.*` 只留一份目标发现与锁实现，统计区分失败 / 未执行。
- Windows 环境探测收进一个 PowerShell 模块，bat 只做入口。
- 生成器入口合并（检查 dart 与子模块、固定目录），为界面 kit 生成物加一致性测试。

### 24.4 疑似缺陷与风险（T25 §4）

- `AGENTXX_DEPS_FORCE=1` 对 Boost / OpenSSL 不生效（只删标记，复用判定不看标记）（`libbuild.sh:119-121`、`:54-64`）。
- `prepare_windows_deps.ps1:282-287` 提权安装拿不到 `ExitCode` 时误报失败（待核实）。
- Windows 下载 ragel 6.10 却放进 `tools/ragel-7.0.4`（`prepare_windows_deps.ps1:300-302` 对 `:314`）。
- `libbuild.sh:185-192` Boost 构建失败提前返回，未 `unset CXXFLAGS CFLAGS`。
- `cross_android_release_build.sh:203` 运行库复制 `|| true`；`ANDROID_PLATFORM` 可覆盖但 Boost/OpenSSL 的 API 21 固定（`libbuild.sh:389`、`:474`）。
- `linux_release_build.sh:216-219` strip 失败不检查（无 `set -e`，T25-11）。
- `check_plugin_exports.sh:40-43` `nm` 失败静默继续。
- `gate.sh --bench` 按基准程序退出码判定（`:141-145`），基准失败场景仍返回 0（§22 U-11）。
- `agent/lib/CMakeLists.txt:103` `find_package(PkgConfig REQUIRED)` 无条件执行；`:484` `CPMAddPackage` 配置期联网（待核实是否有本地缓存）。

### 24.5 与其他模块的耦合（T25 §5）

- `config-keys.json` / `wire-schema.json` 由 `agent/test/core/test_config_keys.cpp` 与 `wire_schema` 测试模块生成并逐字节校验；改 `config_loader` 或 wire 结构会同时影响这两处。
- `ids.def.json` 生成的三份头被 `PluginManager`、广播声明与 `boundaries` 校验；改定义后必须跑 `gen_ids.ps1`。
- 界面 kit 由子模块 `cxx_pluginxx_ui` 生成 C++ 头与 JS 文件，客户端能力表 / `ui_components.cpp` 与插件 kit 都依赖。
- 构建脚本读 `agent/VERSION`、`agent/CMakeLists.txt` 开关与 `agent/cmake/*.cmake`；`build_plugins.*` 目标名与 `agent/plugins/*/CMakeLists.txt` 目录名对应。
- `agent/lib/CMakeLists.txt` 与 `agent/plugins/CMakeLists.txt` 共用 `AGENTXX_BUILTIN_PLUGIN_*` 变量；`ffi_symbols.map` 是导出面白名单（33 个 `agentxx_ffi_*`）。
- `gate.sh` 依赖 `exec/agentxx_test` 与 `exec/plugins` 的安装布局；`check_sdk_negative_compile.sh` 依赖 `compile_commands.json` 的 `plugin/test_plugin_sdk.cpp` 条目与 `agent/test/plugin/negative_compile/*.cpp`。

## 25. 测试基础设施与模块（T24）

### 25.1 现状

- T24 组（163 文件 / 8015 行）结构级抽看完成（不逐文件通读；报告在临时目录 `review/T24_test_infra.md`）。抽看：`test.cpp`、`test_framework.h`、`test_boundaries.cpp`（前 220 行 + 规则索引 + 入口/尾部）、`schema_artifact.h`、`fake_provider.h`、`http_recorder.h`（1-130 行 + 索引）、`test_endpoint_fixture.h`（1-120 行 + 索引）、`test_agent.h`（1-90 行 + 索引）、`test_table_op.h`、`plugin_thread_fixture.h`、`coroutine_runner.h`、`ui_snapshot.h`、`test_coro_util.h`、`test_writer_lease.h`、`agent/test/AGENTS.md`、`agent/test/CMakeLists.txt`（前 220 行）、`test_test_modules.cpp`（前 60 行）。
- 结构：`agentxx_test` 单可执行程序，`test.cpp` 注册 152 个模块（同步 `runSync` 76、异步 `run` 65、`runCtx` 11）；`include/agentxx-test/` 161 个头（root 4、core 101、plugin 28、client 28）；实现 160 个 cpp 共 154,197 行（core 99 / 82,234，client 27 / 23,446，plugin 25 + dso 2 + 负例 4，根 3）；`XX_TEST_EXPECT_` 约 20,187 处；18 个 UI 快照 `.snap`（9 组画面 + 命中区）；1 个 C17 ABI 翻译单元；2 个 dso 插件（启动失败用例）；4 个 `negative_compile` 片段；`test_modules` 从 `test.cpp` 生成 `docs/zh-cn/design/test-modules.md`。
- 覆盖缺口：160 个测试用例 cpp（约 154k 行，约占全仓库三分之一）不在任何 T 分组清单内，本次只做统计与抽看，未通读。
- 夹具头（约 5 个、合计约 1800 行）：`fake_provider.h`（脚本化模型响应）、`http_recorder.h`（HTTP 录制/回放，648 行全 inline）、`test_agent.h`（实为本地 OpenAI 兼容模拟 HTTP 服务，312 行）、`test_endpoint_fixture.h`（508 行）、`schema_artifact.h`（生成物比对框架，156 行）；另有 `test_table_op.h`、`plugin_thread_fixture.h`、`coroutine_runner.h`、`ui_snapshot.h`、`test_coro_util.h`。

### 25.2 问题清单

**X-1（高，覆盖缺口）约 154k 行测试用例 `.cpp` 不在任何通读分组内**（T24-1）。
`agent/test/core/*.cpp` 99 文件 / 82,234 行、`client/*.cpp` 27 / 23,446、`plugin/*.cpp` 25 + dso 2 + 负例 4、根 `test_ffi_c_api.cpp` 2805 与 `test_toolcall_args.cpp` 1804；T24 清单只含 161 个头 + `test_boundaries.cpp` + `test.cpp`。建议补 3~4 个只读通读组，优先最大文件（`test_client_plugins.cpp` 8288、`test_openai_provider.cpp` 5776、`test_filesystem_tools.cpp` 5017 等）。

**X-2（中）模块注册表是 677 行线性代码，名字、函数、文件三处手写**（T24-2）。
`test.cpp:366-413`（同步）、`:538-658`（异步 + runCtx；调度 lambda 在 `:457`、`:497`）三段几乎相同的统计/fail-fast 逻辑；client 模块用 `#ifdef AGENTXX_BUILD_CLIENT` 夹在列表中间（`:415`）；`test_test_modules.cpp:45-100` 用文本正则解析 `test.cpp` 生成模块文档。建议模块表写成单一数据清单，由它生成注册代码与文档，删除文本解析。

**X-3（中）测试目标直接编译 20 余个产品源文件（含整个 `client/src`）并用 `../plugins/` 作 include 根**（T24-3）。
`agent/test/CMakeLists.txt:142-166`（chatbot 14 个）、`:170-176`（paddle ocr 5 个）、`:184-190`（`client/src/*.cpp` 全部）、`:134-135`（`../plugins/` include 根）。影响：改一行 client 或插件逻辑会大量重编测试；插件内部 `*_impl.h` 成为事实接口。建议纯逻辑库化或链接插件产物。

**X-4（中）命名与内容不符：`test_agent.h` 实为本地 LLM 模拟器，夹具与模块声明头混放**（T24-4）。
`test_agent.h:26-312` 里 `daSimMutex`、`DaSimValue`、`daSim*`、`DaSimServer`、`startDaSimServer` 占约 90%，末尾才声明 `run_agent_tests`；`http_recorder.h` 648 行全 inline；`include/` 下夹具与声明头混放。建议夹具移到 `include/agentxx-test/fixtures/`，长夹具拆 .cpp，`test_agent.h` 拆出 `llm_simulator.h`。

**X-5（中）夹具大量依赖进程级全局状态，用例间存在隐式影响**（T24-5）。
`test.cpp:206` 全局 `ioCtx`、`:254` `g_testExecutablePath`、`test_framework.h:212`、`:219` 的 `g_failFast` / `g_logLevel`；`test_endpoint_fixture.h:39-86` 函数级 static 登记表 + `pumpEndpointIos` 推进所有已登记的 io_context；`test_agent.h:29-45` 全局模拟器状态。建议夹具 RAII 作用域化，模块增加 setup/teardown。

**X-6（中）`test_boundaries.cpp` 单文件 2046 行、18 条规则；四条接口表规则共用一份违规列表**（T24-6）。
`:156-1930` 18 条检查函数；`:1976-1979` `checkInterfaceTableCount/Names/Quadruple/Layout` 共用 `ifaceViolations`，`:2027-2030` 对它按规则 7/8/9/10 各报告一次，任一违规都会重复打印四遍并记四次失败。建议规则表驱动（每条规则自己的违规列表）。

**X-7（中）源码根解析失败时 `boundaries` 整体跳过并报通过**（T24-7）。
`test_boundaries.cpp:1944-1951`：`root.empty()` 时 `TEST_SKIP` 并 `return TestResult{0, 0}`（失败数为 0）；`test_framework.h:94-150` 的 `sourceRootDir` 依赖 `AGENTXX_TEST_SOURCE_ROOT` 或源码树内运行。影响：独立构建/非源码目录运行时全部 18 条规则未执行但测试显示通过。建议 skip 计入单独计数并把 boundaries 的跳过视为失败。

**X-8（低）停用词规则与扫描量下限写死在测试源码里**（T24-8）。
`test_boundaries.cpp:1128-1455`（规则 15 词表与扫描）、`:1449-1452`（`scanned < 500` 失败）、`:2009-2018`（其它规则下限）。建议词表与豁免路径移到 `agent/schema/` 配置，下限改相对值。

**X-9（低）环境不完整时多个模块静默跳过，结束时无汇总**（T24-9）。
`test_framework.h:297-303`（`TEST_SKIP`）、`plugin_thread_fixture.h:52-66`（线程起不来返回 false）、`test_table_op.h:55-79`（15 s 超时）、`test.cpp:242`（`--mcp-stdio-server` 子进程）、`coroutine_runner.h:29-45`（1ms 轮询）。全量结束只打印 passed / failed，没有跳过清单。建议 `TestResult` 增加 skipped 并输出列表，`gate` 可要求 skipped 为 0。

**X-10（低）测试侧手写序列化与产品结构耦合**（T24-10）。
`http_recorder.h:82-103` `HttpFixture::toJson/fromJson` 手写每字段与 `version = 1`；`schema_artifact.h:66-99` 自写按行 diff。字段名改动不会在编译期报错，读到默认值。建议固定装置格式做版本迁移或字段常量共享。

**X-11（低）测试夹具超时与工具约束只写在注释里**（T24-11）。
`test_table_op.h:55-79` 默认 15 s；`coroutine_runner.h:36` 轮询 1 ms；`test_table_op.h` 头注释写“不能在插件执行线程上调用”，但误用只表现为 15 s 超时；`plugin_thread_fixture.h:71-92` 要求管理器先析构再停线程。建议误用时立即失败（线程身份检查），超时参数集中。

### 25.3 重构建议（T24 §3）

- 模块表单一数据来源（名称、调度方式、函数、是否仅 client），生成注册代码与 `test-modules.md`，去掉对 `test.cpp` 文本的解析。
- 夹具从声明头拆出并按作用域创建/销毁，去掉全局登记表、共享 `ioCtx` 与模拟器全局；长夹具改 .cpp。
- `test_boundaries.cpp` 改表驱动规则，每条规则独立违规列表与报告；源码根缺失、扫描量异常在汇总中可见。
- 收紧测试目标的编译边界：纯逻辑库化或链接插件产物；`plugins/` 内部头区分公开与内部。
- 结果结构补 skipped 统计与原因；`gate` 支持“skipped 必须为 0”或白名单。

### 25.4 疑似缺陷与风险（T24 §4）

- `test_boundaries.cpp:1976-1979`、`:2027-2030` 四条接口表规则共用列表，报错重复（X-6）。
- `test_boundaries.cpp:1946-1951` 源码根缺失时 boundaries 跳过但计 0 失败（X-7）。
- `agent/test/CMakeLists.txt:98-107` C17 ABI 翻译单元用 `-pedantic-errors`，新增头内容可能触发误报（待核实）。
- `test.cpp:457-536` 两个调度 lambda 共捕获 `failFastTriggered`/`total`；`ioCtx.stop()` 之后遗留协程不再统计（待核实）。
- `test.cpp:183-186` `TestWarnErrorLogSink` 析构调 `shutdownThread()`，在 `LogDispatcher` 单例销毁顺序不同的平台上可能晚于日志线程（待核实）。
- `plugin_thread_fixture.h:71-92` 先停池再停线程仅靠注释约束顺序。
- `agent/test/CMakeLists.txt:83-97` 仅非 MSVC 非 Release 给 6 个插件测试 TU 追加 UBSan（与 lib 侧选择不同）。
- 160 个测试用例 cpp 未通读（X-1），其中的弱断言、过期路径与重复夹具未核实。

### 25.5 与其他模块的耦合（T24 §5）

- `test.cpp` 注册表同时是 `docs/zh-cn/design/test-modules.md` 的生成源（`test_test_modules.cpp`）。
- `test_boundaries.cpp` 直接读取 `agent/client`、`agent/lib`、`agent/plugins` 源码、`docs/`、`AGENTS.md` 与 `agent/third_party/cxx_*` 注释，并包含生成的 `agentxx_ui_blocks.g.h`；规则数量与 `plugins.md` 文档一致。
- `schema_artifact.h` 被 `test_config_keys.cpp`、`test_wire_schema.cpp`、`test_test_modules.cpp` 共用；对应生成物 `agent/schema/config-keys.json`、`wire-schema.json`、`docs/zh-cn/design/test-modules.md`。
- `ui_snapshot.h` 的基线目录由 `agent/test/CMakeLists.txt:203` 注入 `AGENTXX_UI_SNAPSHOT_DIR`（18 个 `.snap` 在 `agent/test/snapshots/ui/`）。
- `plugin_thread_fixture.h`、`test_table_op.h`、`coroutine_runner.h` 依赖 `pluginxx` 的 `PluginExecutorThread`、`tableOpCallback`、`PluginxxHost`；线程模型变化直接影响这些夹具。
- `fake_provider.h` 依赖 `neograph::Provider` 与 `agentxx::protocol::setUsageDetail`；`http_recorder.h` 依赖 `utilxx::HttpServer/HttpClient` 与 `diagnostics.h` 的 `redactSecrets`。
- 测试目标链接已安装的 `libagentxx` 静态库与 `exec/plugins` 下的插件动态库，构建/安装布局变化会影响测试运行。

## 覆盖表

分组来自机械分组（全部源码 / 头文件 / 脚本，不含 `agent/third_party` 与构建目录）。
「逐行」= 该组每个文件全文读完并写了报告（报告在会话临时目录 `review/<组名>.md`，由子代理或
主代理完成，见说明列）；「结构级」= 抽看关键文件与统计，不逐文件通读。

| 组 | 范围 | 文件 / 行数 | 状态 | 说明 |
|---|---|---|---|---|
| T01_agent_headers | `agent/lib/include/agentxx/agent/**` 头文件 | 47 / 8519 | 逐行 | 完成；要点见 §2 A-1…A-20 |
| T02_agent_runtime | agent 运行核心实现（`agent_host` / `async_work` / `session_store` / `base_agent` 等） | 16 / 11426 | 逐行 | 完成；要点见 §2 A-21…A-50 |
| T03_agent_config_data | agent 配置与数据 | 16 / 8696 | 逐行 | 完成；要点见 §5 D-1…D-15 |
| T04_agent_io_core | `agent/lib/src/agent/io` 核心 | 25 / 9555 | 逐行 | 完成；要点见 §3 B-1…B-18 |
| T05_io_rest_middlewares | io 其余与中间件 | 35 / 10332 | 逐行 | 完成；要点见 §4 C-1…C-13 |
| T06_plugin_api | 插件接口头文件 | 15 / 10171 | 逐行 | 完成；要点见 §6 E-1…E-11 |
| T07_plugin_headers_client | 插件客户端头文件 | 29 / 14443 | 逐行 | 完成；要点见 §23 V-1…V-13 |
| T08_plugin_impl | 插件实现（管理器 / 加载器） | 36 / 12123 | 逐行 | 完成；要点见 §7 F-1…F-13 |
| T09_protocol | 协议 / wire | 16 / 12636 | 逐行 | 完成；要点见 §8 G-1…G-14 |
| T10_control | 控制面 | 47 / 10059 | 逐行 | 完成；要点见 §9 H-1…H-14 |
| T11_ffi | FFI | 21 / 9855 | 逐行 | 完成；要点见 §10 I-1…I-13 |
| T12_support_modules | 通用支持模块 | 43 / 13203 | 逐行 | 完成；要点见 §11 J-1…J-13 |
| T13_nodes_tools | 图节点与工具 | 31 / 9396 | 逐行 | 完成；要点见 §12 K-1…K-14 |
| T14_client_core | 客户端核心 | 32 / 9245 | 逐行 | 完成；要点见 §13 L-1…L-14 |
| T15_tui_components | TUI 组件 | 21 / 12027 | 逐行 | 完成；要点见 §14 M-1…M-12 |
| T16_tui_render_ui | TUI 渲染与 UI 适配 | 34 / 8842 | 逐行 | 完成；要点见 §15 N-1…N-12 |
| T17_tui_agent | TUI agent 侧 | 19 / 7341 | 逐行 | 完成；要点见 §16 O-1…O-12 |
| T18_chatbot | chatbot 插件 | 42 / 16779 | 逐行 | 完成；要点见 §17 P-1…P-14 |
| T19_js_ggml | JS 引擎 / ggml 插件 | 27 / 19375 | 逐行 | 完成；要点见 §18 Q-1…Q-15 |
| T20_media_input | 媒体与输入插件 | 59 / 14327 | 逐行 | 完成；要点见 §19 R-1…R-15 |
| T21_fs_cmd_codegraph | 文件系统 / 命令 / codegraph | 11 / 10813 | 逐行 | 完成；要点见 §20 S-1…S-15 |
| T22_other_plugins | 其他插件 | 32 / 13241 | 逐行 | 完成；要点见 §21 T-1…T-12 |
| T23_benchmark | benchmark | 14 / 11567 | 逐行 | 完成；要点见 §22 U-1…U-13 |
| T24_test_infra | 测试基础设施与模块（163 文件） | 163 / 8015 | 结构级 | 完成；要点见 §25 X-1…X-11（160 个测试用例 cpp 约 154k 行未分组，见 X-1） |
| T25_build_schema | 构建 / schema / 脚本 | 30 / 7753 | 逐行 | 完成；要点见 §24 W-1…W-14（另读 `agent/lib/CMakeLists.txt`） |

补充：

- T24 的 160 个测试用例 `.cpp`（154,197 行）不在任何分组清单内，只做统计与抽看，见 §25 X-1。
- 构建与说明文件（`agent/lib/CMakeLists.txt`、`agent/test/CMakeLists.txt`、`agent/test/AGENTS.md`）
  不在分组清单内，由主代理补读，相关结论见 §1.7 与 §24.4。


