# 实施记录

## 进度

- [x] 现状调查与方案规划（2026-12-31）：读代码并写出 [plan.md](plan.md)，未改代码
- [x] 按用户意见重做方案（2026-12-31，第一轮）：一次性子代理纯内存、后台任务与各入口会话统一、
      kind 归类、工具启动方式
- [x] 按用户意见定稿方案（2026-12-31，第二轮）：一次性子代理复用统一创建入口、扩展 `ReqAgentRun`、
      运行超时改取消、插件工具用 flags 声明启动方式、旧数据不兼容；重写 [plan.md](plan.md) §3 与 §7
- [x] 整体核对整理任务文档（2026-12-31）：三份文件对读，补漏项与不一致的说法（第 3 步的会话
      工厂用统一创建实现、`AsyncWorkSpec` 的 `workDir` 改名、插件 `submit_async_work` 删字段列表、
      TUI 种类筛选、会话库格式版本 meta 写具体值、范围里的文件路径）
- [x] 第 1 步：`SessionRuntime` 支持自带 agent 与会话属性
- [x] 第 2 步：统一会话创建入口（扩展 `ReqAgentRun`）
- [x] 第 3 步：`agentxx_agent_run` 会话改由 `SessionRuntime` 驱动
- [x] 第 4 步：工具启动方式，`agentxx_agent_run` 改仅异步
- [ ] 第 5 步：后台任务只留工具任务，删 `AsyncWorkKind`，运行超时改为取消
- [ ] 第 6 步：会话列表、线协议、旧数据不兼容与回收
- [ ] 第 7 步：client 展示
- [ ] 第 8 步：插件接口
- [ ] 第 9 步：文档

## 第 1 步：`SessionRuntime` 支持自带 agent 与会话属性

- 改动：
  - `agent/lib/include/agentxx/agent/io/host_endpoint.h`：新增 `SessionKind`（`Agent` / `Subagent`）、
    `sessionKindText` / `parseSessionKind`、`SessionRuntimeOptions`；`SessionRuntime` 构造参数加
    `SessionRuntimeOptions`；新增 `sessionKind()` / `isRootSession()` / `agentType()` /
    `creatorAgentId()` / `creatorSessionId()` / `ownAgent()` / `idle()` / `lastActiveAt()` /
    `touchActive()`；`AgentEndpoint` 加 `getOrCreateSession(sessionId, options)`、
    `sessionBusy()`、`sessionLastActiveAt()`
  - `agent/lib/src/agent/io/session_endpoint.cpp`：构造时接住选项；`agent()` 优先返回自带 agent；
    宽限期（`onUiConnectionsLost`）只对根会话生效；`sendFocusState` 只在根会话首次关注时补发
    模型清单与权限状态；`requestInterrupt` 的 agentType 优先用会话的 agent 类型名；轮次开始/结束、
    输入受理时刷新最近活动时刻
  - `agent/lib/src/agent/io/host_endpoint.cpp`：带选项的 `getOrCreateSession` 重载；空闲与最近
    活动时间查询
  - `agent/test/core/test_remote_agent.cpp`：新增用例 `test_subagent_session_runtime`
- 验证：`windows_debug_build.bat --quick` 通过；`agentxx_test remote_agent agent_host
  agent_session local_host_runtime session_sync` 全部通过（1152 项）

## 第 2 步：统一会话创建入口（扩展 `ReqAgentRun`）

- 改动：
  - `agent/lib/include/agentxx/base/session_kind.h`（新增）：`SessionKind`（`Agent` / `Subagent`）、
    `sessionKindText` / `parseSessionKind`，从第 1 步的 `host_endpoint.h` 里挪出来供各处共用
  - `agent/lib/include/agentxx/base/subagent_task.h`：`name` → `agentType`、`sessionId` →
    `sameContextSessionId`；删 `resumeSessionId` / `async` / `eventName`
  - `agent/lib/include/agentxx/event/events.h`：`ReqAgentRun` 扩展成创建与运行请求（`sessionKind` /
    `enableSessionStore` / `acceptExternalInput` / `messages` / `sameContextSessionId` / `inherit` /
    `model` / `systemPrompt` / `tools` / `enableSummarization` / `keepProvidedSystemMessage` /
    `inheritRequestTools` / `toolExecutionDisabled` / `pluginMount` / `mcpServers` / `skills` /
    `memoryFiles` / `ragDocuments` / `workingDirectory` / `language` / `permissionAllowPaths` /
    `permissionDenyPaths`）；`RespSubagentBatchItem` 删 `started` / `asyncId` / `eventName` /
    `subagent`
  - `agent/lib/include/agentxx/agent/agent_host.h`、`agent/lib/src/agent/agent_host.cpp`：新增统一创建
    实现 `createAgentSessionFromRequest`（返回 `CreatedAgentSession`）与 `spawnOneTask` 的请求转换；
    `spawnOneTask` 去掉自己的存储、续跑与参数覆盖逻辑，结果不再带 `[agent session: <id>]`；
    `spawnBatch` 删 `task.async` 分支；`createAgentSession` 改走统一实现（仍保留记录与驱动，第 3 步
    再换）；删除 `applyAsyncWorkOverrides`；创建函数的字符串参数改为按值接收，避开协程参数悬空
  - `agent/lib/include/agentxx/agent/async_work.h`：`AsyncWorkSpec` 暂留对 `SubagentTask` 的继承，
    加独立 `name` 字段，`workDir` → `workingDirectory`、`ragDocs` → `ragDocuments`（第 5 步断开继承）
  - `agent/lib/src/agent/async_work.cpp`：删结果末尾追加 `[agent session: <id>]` 与读取 `eventName`
    的语句
  - `agent/lib/src/tools/subagent.cpp`、`agent/lib/include/agentxx/tools/subagent.h`：删 `session_id`
    续跑参数解析与校验、`renderSubagentStartedText`；`parseSubagentBatchFromInterrupt` 与批量参数
    解析改用 `agentType` / `sameContextSessionId`
  - `agent/lib/src/middlewares/summarization.cpp`：手动压缩的 `SubagentBatchItem` 改字段名
  - `agent/lib/src/plugin/plugin_vtable_runtime.cpp`、`agent/lib/src/tools/async_tools.cpp`：跟着改字段名
  - 测试：`test_agent_host.cpp`（新增 `test_host_subagent_permission_bubble`、
    `test_host_oneoff_subagent_not_stored`，删异步权限用例与续跑用例，其余改字段名）；
    `test_event_subagent.cpp`（删异步子代理用例，新增一次性子代理事件用例）；`test_subagent_tool.cpp`
    （改字段名、删续跑校验与续跑断言）；`test_async_work.cpp`（两个子代理存储用例改为验证一次性
    子代理不写库，待第 5 步处理）；`test_events.cpp`、`test_subagent_bus.cpp`、
    `test_prompt_cache_prefix.cpp` 改字段名
- 验证：`windows_debug_build.bat --quick` 通过；`agentxx_test --log-level warn events subagent_bus
  event_subagent subagent_tool prompt_cache_prefix agent_host agent_session persist_semantics
  async_work async_tools plugin_sdk plugin_agent_runtime control_commands local_host_runtime
  session_sync summarization remote_agent agent toolcall_parallel cancel permission boundaries
  config_keys session_persistence storage_consistency` 全部通过

## 第 4 步：工具启动方式，`agentxx_agent_run` 改仅异步

- 改动：
  - `agent/lib/include/agentxx/tools/tool.h`、`agent/lib/src/tools/tool.cpp`：新增 `LaunchMode`
    （`Both` / `SynchronousOnly` / `AsynchronousOnly`）与 `launchModeText` / `parseLaunchMode` /
    `launchModeOf`；`XXToolBase` 构造参数末尾加 `launchMode` 并写 `extra["launchMode"]`
    （`both` / `synchronous_only` / `asynchronous_only`）；`XXToolWrap` 同样传给基类
  - `agent/lib/include/agentxx/tools/subagent.h`、`agent/lib/src/tools/subagent.cpp`：
    `AgentSessionToolBase` 构造参数加 `launchMode`（默认 `Both`）；`AgentRunTool` 改为显式构造并取
    `AsynchronousOnly`（`agentxx_agent_cancel` / `agentxx_agent_query` 保持 `Both`）
  - `agent/lib/src/tools/async_tools.cpp`、`agent/lib/include/agentxx/tools/async_tools.h`：
    `AsyncRunTool` 取 `SynchronousOnly`；`execute_async` 用 `targetToolLaunchMode` 拒绝目标为
    `SynchronousOnly` 的工具（参数错误，写明不能放后台），取代原来自我嵌套的硬编码检查
  - `agent/lib/src/nodes/toolcall.cpp`：`prepareToolCall` 对 `AsynchronousOnly` 工具直接返回失败结果
    （提示改用 `agentxx_async_run`），不询问权限也不执行
  - `agent/lib/include/agentxx/plugin/api/plugin_api.h`：`AgentxxPluginToolSpec::flags` 追加
    `AGENTXX_PLUGIN_TOOL_FLAG_SYNCHRONOUS_ONLY (1 << 3)` 与
    `AGENTXX_PLUGIN_TOOL_FLAG_ASYNCHRONOUS_ONLY (1 << 4)`（两个位都未置位 = both；同时置位按
    synchronous 处理）
  - `agent/lib/src/plugin/plugin_manager_adapters.cpp`：`PluginTool` 构造按 flags 转成
    `XXToolBase` 的启动方式
  - `agent/plugins/agentxx_javascript_engine/js_engine_agent_bridge.cpp`：JS `registerTool` 识别
    `synchronousOnly` / `asynchronousOnly` 并置对应 flags（与 C++ kit 的启动方式声明同一份位）
  - `agent/plugins/example_js/plugin.js`：新增 `js_sync_only_probe` / `js_async_only_probe` 演示工具
  - `agent/lib/src/agent/prompt.cpp`：`agentxx_agent_run` 描述改为"只能经 `agentxx_async_run`
    启动，直接调用失败"；`agentxx_async_run` 描述说明 `synchronous_only` 的工具不能放后台并被参数
    错误拒绝
  - 测试：
    - `agent/test/core/test_async_tools.cpp`：更新 `test_start_errors` 对目标为 `agentxx_async_run`
      的期望（`synchronous_only` 拒绝）；新增 `test_start_sync_only_target`（自定义
      `SynchronousOnly` 工具：后台启动被拒、直接调用照常）
    - `agent/test/plugin/test_plugins.cpp`：`js_flag_probe` / `js_sync_only_probe` /
      `js_async_only_probe` 断言 `launchMode` 与 `extra["launchMode"]`
    - `agent/test/core/test_agent_host.cpp`：模型侧用例改为 `agentxx_async_run` 或直接
      `AgentHost::runAgentSession`：嵌套委派改为 `agentxx_async_run` + `agentxx_async_await`；
      前台权限用例改为异步启动后等任务结束并断言任务结果；继承授权/工作目录、子代理内后台任务、
      HIL 冒泡用例改为直接调 `runAgentSession`（子代理模型请求保持顺序确定）；新增
      `test_host_agent_run_direct_call_rejected`（模型直接调用 `agentxx_agent_run` 被拒、不建会话）
- 验证：`windows_debug_build.bat --quick` 通过；在 `agent/build/windows-debug/exec` 下运行
  `agentxx_test --log-level warn agent_host async_tools async_work agent agent_session subagent_tool
  event_subagent plugins plugin_runtime plugin_sdk plugin_bridge plugin_agent_runtime
  plugin_example_runtime boundaries config_keys toolcall_parallel prompt_stability prompt_sources
  prompt_stability_io assembly_snapshot assembly_snapshot_io tui_tool_header client_plugins
  message_supplement interrupt_bus event_bridge session_persistence persist_semantics remote_agent
  control_commands local_host_runtime session_sync jsonl_runner summarization` 全部通过
- 说明：`test_agent_session` 与 `test_host_oneoff_subagent_not_stored` 仍在 C++ 里直接调用
  `AgentRunTool::execute_async`（测工具本身的参数校验、结果与会话标识行，后台任务执行也是这条路径），
  模型直接调用被拒的路径由新用例覆盖

## 第 3 步：`agentxx_agent_run` 会话改由 `SessionRuntime` 驱动

- 改动：
  - `agent/lib/include/agentxx/agent/io/host_endpoint.h`、`agent/lib/src/agent/io/session_endpoint.cpp`：
    `SessionRuntime` 新增 `turnInProgress` / `queueSize` / `queueHalted` / `currentSession` /
    `turnResultSeq` / `lastTurnText` / `waitNextTurnResult` / `waitDriverExit`，记录每轮流式正文与
    序号，驱动循环退出时唤醒等待者；`run()` 在预热后写会话库 meta `session_kind`（已有值不覆盖）；
    `HostEndpoint::hasSessionFocus`
  - `agent/lib/include/agentxx/agent/agent_host.h`、`agent/lib/src/agent/agent_host.cpp`：
    `AgentSessionRecord` 只留登记字段（加 `rootAgentId` / `sessionKind`）；`runAgentSession` 改为
    解析目标根 → 找/建会话运行时 → `submitUserInput`（运行中且无附件按 next-step）→ 等本轮结束
    （含后续排队轮次）→ 按最近一轮结果组装应答；`cancelAgentSession` 调 `cancelTurn()`；
    `queryAgentSession` 读运行时状态与最近一轮结果（冷会话仍读库）；`sweepAgentSessions` 跳过
    有轮次/排队/有关注的会话，回收走 `AgentEndpoint::stopSession` 并等驱动循环退出后销毁节点；
    删除 `driveAgentSession`、`ensureAgentSessionDriver`、`AgentSessionInputSink`、
    `submitAgentSessionInput`、`resumeAgentSessionInterrupt`、`agentSessionTurnActive`、
    `publishProgress` / `publishDone`、`registerAgentSessionInterruptResponders`、
    `createAgentSession` / `loadAgentSession`；`createAgentSessionFromRequest` 补会话库存在性
    检查、解析 `sessionKind`、不再注册会话中断应答（由运行时的会话总线注册负责）
  - `agent/lib/include/agentxx/event/event_host.h`：删 `HostTopic::AgentProgress` / `AgentDone` 与
    `EventHostProgress` / `EventHostDone`
  - `agent/lib/src/agent/session_catalog.cpp`：列表与检索只跳过 `subagent` 行，根会话（`agent`）
    照常列出
  - 测试：`test_agent_session.cpp` 改接运行时（`submitTurnInput`、节点查找、`pendingInputCount`）、
    重写进度事件用例为关注/同步/delta/轮次结果 + 线协议取消 + 线协议中断应答，平级存储用例改
    `kind=subagent`；`test_agent_host.cpp` 删进度/结束事件订阅与断言；
    `test_session_persistence.cpp` 列表索引用例改按根会话/派生会话区分
- 验证：`windows_debug_build.bat --quick` 通过；`agentxx_test --log-level warn agent_host
  agent_session plugin_agent_runtime control_commands session_persistence` 通过；后续回归
  `events subagent_bus event_subagent subagent_tool prompt_cache_prefix persist_semantics async_work
  async_tools plugin_sdk local_host_runtime session_sync remote_agent boundaries config_keys` 通过；
  `agent event_bridge interrupt_bus message_supplement race_guards jsonl_mode jsonl_runner
  session_admin` 通过

## 现状调查与方案规划

- 阅读：`agent/lib/include/agentxx/agent/agent_host.h`、`agent/lib/src/agent/agent_host.cpp`
  （`runAgentSession`、`createAgentSession`、`loadAgentSession`、`driveAgentSession`、
  `AgentSessionInputSink`、`sweepAgentSessions`、`spawnOneTask`、`spawnBatch`、`registerAgentService`、
  `registerAgentSessionInterruptResponders`）、`agent/lib/include/agentxx/agent/io/host_endpoint.h`、
  `agent/lib/src/agent/io/session_endpoint.cpp`、`agent/lib/include/agentxx/agent/io/agent_session_directory.h`、
  `agent/lib/include/agentxx/agent/session_input_sink.h`、`agent/lib/include/agentxx/agent/pending_interrupt.h`、
  `agent/lib/src/agent/pending_interrupt.cpp`、`agent/lib/include/agentxx/agent/async_work.h`、
  `agent/lib/src/agent/async_work.cpp`、`agent/lib/include/agentxx/agent/session_list_db.h`、
  `agent/lib/src/agent/session_catalog.cpp`、`agent/lib/include/agentxx/agent/io/wire_messages.h`、
  `agent/lib/include/agentxx/agent/io/wire_protocol.h`、`agent/lib/include/agentxx/plugin/api/plugin_api.h`、
  `agent/lib/src/control/commands_session.cpp`、`agent/lib/src/control/commands_app.cpp`
- 产出：分析写入 [index.md](index.md) 与 [plan.md](plan.md)（§2 现状调查、§3 方案、§4 边界、§6 风险、§7 待确认）
- 验证：未改代码，没有构建与测试

## 按用户意见重做方案（第一轮）

- 用户意见：一次性子代理不存储、只在内存跑一次（如压缩上下文）；后台任务 `kind=agent` 与
  `agentxx_agent_run`、主会话、插件构造 agent、代码构造 agent 全部统一，仅入口不同、预设参数可能
  不同，模型工具不开放更多自定义，代码和插件可自定义 kind、存储等；`agentxx_agent_run` 归类
  `subagent`，主会话归类 `agent`，不再置空；工具加启动方式参数（同步 / 异步 / 仅同步 / 仅异步），
  `agentxx_agent_run` 改为仅异步；破坏性改动允许，不保留旧程序、旧插件兼容
- 这一轮核对的事实：
  - 一次性子代理谁在用：`service.subagent.execute`（上下文压缩 `summarization.cpp` 自动与手动两条
    路，同一上下文，不写库）、`agent.spawn`（`ReqHostSpawn`，无调用方）、`spawnBatch` 的 `task.async`
    分支（工具路径无生产者）、插件 `submit_async_work` kind=0（独立会话，写库）、测试
  - `spawnOneTask` 现在会写库：`subStoreRoot` 跟随创建者会话存储开关，写 meta `session_kind=subagent`；
    `resumeSessionId`（`session_id`）现在只有测试用
  - `AsyncWorkKind::Agent` 的来源：`spawnBatch` 的 `task.async` 分支（无调用方）、插件
    `submit_async_work` kind=0（`AgentxxPluginAsyncWorkSpec::kind` 默认 0）、测试；
    `agentxx_async_run` 恒 `kind=Tool`；`kind` 只用来分岔 `runToolWork` / `spawnOneTask`、区分运行
    超时语义与显示文本，TUI 没有显示 `kind`
  - 插件构造 agent：`mount_root` 建一个新根（与主会话的根同一工厂），`open_channel` 在该根上开
    会话（`PluginChannelAgentIO` + `LocalHostRuntime`，与主会话同一套 `SessionRuntime`）；
    `submit_async_work` kind=0 是唯一不在会话运行时里跑的路径
  - 代码构造 agent：`AgentHost::create` / `createAgent(config)` / `createAgentInstance` /
    `mountRoot` / `attachRoot`，agent 会话经 `events::ReqAgentRun` 或 `runAgentSession`
  - 列表现状：`SessionListDb` / `SessionCatalog` 跳过 `kind` 非空行；`list.db` 可在缺失时扫描会话
    目录重建
- 产出：重写 [plan.md](plan.md) 的 §3（9 步）与 §7（11 项决策），更新 [index.md](index.md) 与本文
- 验证：未改代码，没有构建与测试

## 按用户意见定稿方案（第二轮）

- 用户意见：一次性子代理是不是也能复用其他会话的构造路径（只是参数预设为不存储、无需外部输入）；
  权限冒泡可行；查一下 `XXToolBase` 是否已有相关参数（记得 `agentxx_async_run` 已有不允许作为
  异步目标的设计）；插件工具也要能声明启动方式，默认 `both` 不用改；`async_only` 错误提示改用
  `agentxx_async_run` 可行；运行超时现在是不是继续执行，为什么不直接取消——预期
  `agentxx_async_await` 的等待超时不影响任务，但任务自己设了超时后到点应当取消并通知订阅者，
  默认 0 不限制；创建入口统一用扩展后的 `ReqAgentRun`，命名尽量不用缩写、完整写；重构前的旧会话
  数据不用管，加载报错不兼容；`agent.progress` / `agent.done` 改由会话事件；其他按推荐
- 这一轮核对的事实：
  - `XXToolBase` 现有参数：`autoSummaryOutput` / `canDelayLoad` / `maxRetry` / `repeatCallCheck` /
    `supportsParallel`（写进 `neograph::Tool::extra`），没有异步启动相关参数；「`agentxx_async_run`
    不能当异步目标」只是 `AsyncRunTool::execute_async` 里的硬编码检查（`tools/async_tools.cpp:434`）
    与 prompt 里的一句话（`prompt.cpp:411`）
  - 插件工具的声明方式：`AgentxxPluginToolSpec::flags` 位（`AUTO_SUMMARY` / `PARALLEL_SAFE` /
    `REPEAT_CALL_CHECK`，`plugin_api.h:227`），在 `PluginTool` 构造时转给 `XXToolBase`
  - 运行超时现状：`kind=tool` 由 `runToolWork` 自己在等待循环里计时，到点按失败收尾
    （`canceled=false`）、不置取消令牌，工具执行体继续跑、结果丢弃；`kind=agent` 由 `runner` 挂
    定时器置取消令牌；`agentxx_async_await` 的 `timeoutMs` 只结束等待，不影响任务；手动取消
    （`AsyncWorkManager::cancel`）置取消令牌并叫醒等待方，`finishEntry` 按取消收尾并发事件、回调与
    通知
  - 旧数据现状：会话库 meta 没有格式版本字段；`list.db` 的 kind 由 meta `session_kind` 或
    `agent_type` 推出，索引缺失时扫描会话目录重建
  - `ReqAgentRun` 现有字段：`agentSessionId` / `agentType` / `message` / `attachments` /
    `callerSessionId` / `callerAgentId`
- 定稿后的方案要点：
  - 一次性子代理复用统一创建实现（扩展后的 `ReqAgentRun` 字段），预设 `enableSessionStore=false`、
    `acceptExternalInput=false`，跑一轮后释放；删 `session_id` 续跑与它自己的构造分支
  - 代码、插件、模型工具、一次性子代理都用扩展后的 `ReqAgentRun`；新增字段用完整单词
    （`sessionKind` / `enableSessionStore` / `acceptExternalInput` / `sameContextSessionId` /
    `workingDirectory` / `ragDocuments` 等），`SubagentTask::sessionId` 改名 `sameContextSessionId`、
    `SubagentTask::name` 改名 `agentType`
  - 启动方式：`XXToolBase` 构造参数 `launchMode`（`Both` / `SynchronousOnly` / `AsynchronousOnly`）
    + `extra["launchMode"]`；插件用 `AgentxxPluginToolSpec::flags` 两个新位（未置位 = `both`）；
    `agentxx_agent_run` = `AsynchronousOnly`；`agentxx_async_run` = `SynchronousOnly`（取代硬编码
    检查）
  - 运行超时改取消：`runner` 到点置取消令牌并叫醒，收尾按取消（`canceled`，错误写运行超时），
    结果事件、回调与通知照发；`agentxx_async_await` 等待超时不变
  - 旧数据不兼容：会话库加格式版本 meta、`list.db` 用 `PRAGMA user_version`，不符直接报错，
    不迁移、不重建旧索引
  - 删除 `HostTopic::AgentProgress` / `AgentDone`，进度与完成走会话事件
- 产出：重写 [plan.md](plan.md)（§2.7 核对结果、§3 九步、§4、§5、§6、§7 已确认决策），更新
  [index.md](index.md) 与本文
- 验证：未改代码，没有构建与测试

## 遗留事项

- 方案已确认，无待确认项；下一步按 plan.md 第 1 步开工。
