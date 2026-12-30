# 计划：agent 会话后续改造

## 1. 背景

上一轮（`resource/history/agent-run-tools/`）完成了 agent 会话、待处理中断表与持久化。
用户确认的后续项：

1. 主会话重启后恢复待处理中断并应答续跑
2. `agent_type` 扩展点：代码与插件注册，内置 `agentxx.xxx`，插件 `plugin.xxx.x`
3. `agentxx_agent_run` 接受附件
4. agent 会话存储重构：全局会话表、存储平级、放开任意 agent 拉起会话
5. 补充 agent 运行进度通知
6. 修正文档与注释
7. `kind=agent` 后台任务：待说明使用面后与用户确认（影响 `agentxx_chatbot` 与插件接口）

## 2. 现状调查

### 2.1 主会话重启恢复中断（项 1）

- 重启恢复的三块状态：会话库 meta 的 `pending_interrupts`（`PendingInterruptCenter::persistSession`）、
  图检查点（`SessionCheckpointStore` 写 meta `graph_checkpoint` / `graph_pending_writes`，含
  `channel_savedGraphData`）、展示历史里的 Tip。
- `PendingInterruptCenter::restoreSession` 唯一调用点是 `AgentHost::createAgentSession`（`agent_host.cpp:2454`），
  主会话装载时不调用：`SessionRuntime::run()`（`session_endpoint.cpp:2206`）只做
  `getSessionAsync` 预热、`recoverPendingInputs()`、登记 `Session::inputSink`。
- 恢复出的条目 `channel == nullptr`：`resolve()` 只写 `storedAnswers_[sessionId\nnode\nhandle]`
  并 `finish()`，没有任何东西驱动会话续跑。
- `restoreSession` 不给恢复条目挂截止时间定时器；`ask()` 复用恢复条目时才起定时器。
- 续跑入口：`BaseAgent::runSessionTurnAsync`（`base_agent.cpp:1656`）读引擎 checkpoint 的
  `channel_savedGraphData` 判 `resumeInterrupt`，用 `graphDataKey_interruptNode` /
  `interruptValue` 构造 `RunResult{interrupted=true}` 交给 `AgentRunner::run`；中断循环里 HIL 走
  `session->bus` 的 `ReqInterrupt` 到 `AgentIOBase::registerOnBus` 的服务端 → `SessionRuntime::handleInterrupt`
  → `PendingInterruptCenter::ask`，命中 `storedAnswers_` 直接返回答案、恢复图执行。
- 现有 `TurnRequest::InputMode` 只有 `UserText` / `Messages`，没有"不追加输入、只续跑中断"的模式。
- `SessionInputSink`（`session_input_sink.h`）实现方：`SessionRuntime`（根）与 `AgentSessionInputSink`
  （`agent_host.cpp:204`，委托 `AgentHost`）。

### 2.2 `agent_type` 扩展点（项 2）

- 模板目前只有 `SubAgentManagerMiddlewareHandle` 构造时注册的 `agent_task`
  （`subagent_manager.cpp:27-36`，`SubAgentNormalTask(name, depict)` 的 depict 仍是 `(need system prompt)`）。
- `AgentSessionToolBase::agentTypeNames()/agentTypeDepicts()` 从 `SubAgentManagerTool::subAgentList` 取 enum 与描述。
- `AgentRunTool::execute_async` 校验 `agent_type` 在 `subAgentList` 里；`AgentHost::runAgentSession` 里
  `agentType` 空则默认 `agent_task`，不校验模板；`createAgentSession` 不用模板的 `systemPrompt` / `depict`，
  新会话系统提示词取调用者 `callerSystemPrompt`。
- 插件侧接口表见 `docs/zh-cn/design/plugins.md`（实施时定新表/追加成员方案）。

### 2.3 `agentxx_agent_run` 附件（项 3）

- 工具 schema 只有 `agentSessionId` / `agent_type` / `message`。
- `events::ReqAgentRun` 无附件字段；`AgentHost::runAgentSession` 构造 `MessageQueueItem` 时未设 `attachments`；
  `driveAgentSession` 已把 `item.attachments` 传给 `TurnRequest::attachments`；`MessageQueueItem` 有
  `attachments` 字段（`conversation_types.h:393`）。
- 附件结构 `MediaAttachment`（`agent/lib/include/agentxx/base/media_attachment.h`）：`fromJson` 认
  `path_or_url` / `path` 等别名；按后缀取类型 `mediaTypeFromExtension`、MIME `mimeTypeFromExtension`。
- 控制面 `input.send` 的附件写法：字符串当路径，对象走 `MediaAttachment::fromJson`（`commands_session.cpp:196`）。

### 2.4 agent 会话存储与全局会话表（项 4）

- 现状：`AgentHost::subagentStoreRoot()` = `{创建者存储根}/{父会话 id}/agent`，agent 会话目录 =
  `{该根}/{agentSessionId}/session.db`；根会话目录 = `{创建者存储根}/{sessionId}/session.db`。
- 待深入：`SessionCatalog`（列表扫描）、`SessionStore`、`SessionClaims`、`sessionStoreDirectory` 的语义。

### 2.5 agent 运行进度通知（项 5）

- `AgentHost::publishProgress`（`agent_host.cpp:974`）只在旧的一次性子代理路径发布
  `agent.progress` / `agent.done`；`driveAgentSession` 不发任何进度事件。

### 2.6 文档与注释（项 6）

- `docs/zh-cn/design/index.md:188` 与 `agent_host.h` 文件头仍写"强制子代理嵌套深度与并发预算"（`2dca9dc5` 已删）。
- `summarization.h:153` 注释仍写 `subagent="subagent_task"`；`SubAgentTaskBase` depict `(need system prompt)`。
- `docs/zh-cn/design/events.md` async 章节仍有 `kind=agent` 子代理的描述（等项 7 结论再改）。

## 3. 方案：主会话重启恢复中断（项 1）

1. `PendingInterruptCenter`：
   - `Entry` 加 `timer`（`std::shared_ptr<asio::steady_timer>`）；新增私有 `armTimeoutTimer(id, deadlineMs)`：
     取消旧定时器，有截止时间就按剩余时长等，到点 `finish(Timeout, Tip Timeout, ...)` 并唤醒 channel。
   - `ask()`：新条目与复用条目都走 `armTimeoutTimer`（删掉局部 `timer` 变量）。
   - `restoreSession()`：恢复条目后挂原 `deadlineMs` 定时器；已经过期的直接 `finish(Timeout)`。
   - `finish()`：取消并释放条目定时器。
   - `resolve()`：无 channel 的恢复条目在 `finish` 后经 `Session::inputSink` 调 `submitInterruptResume()`；
     没有 sink 时记一条警告（等下一次会话轮次重新询问）。
2. `SessionInputSink` 加 `submitInterruptResume()`（默认 `false`）。
3. `BaseAgent`：
   - `TurnRequest::InputMode` 加 `Resume`。
   - 新方法 `asio::awaitable<TurnOutcome> resumeInterruptedTurnAsync(sessionId, io)`：构造
     `InputMode::Resume` 的请求（`writeDisplayTips = io != nullptr`）。
   - `runSessionTurnAsync`：`Resume` 模式跳过 UserText/Messages 的输入写入；`resumeInterrupt` 为假时
     记日志并返回错误 outcome（`no interrupted turn to resume`）。
4. `SessionRuntime`：
   - `run()`：预热完成后调用 `host->interrupts().restoreSession(sess)`；空闲分支在等唤醒前检查
     `resumeRequested_`，有则跑 `runInterruptResumeTurn()`。
   - 实现 `submitInterruptResume()`：未停止时置标志并唤醒驱动循环。
   - `runInterruptResumeTurn()`：与正常轮次同样的 turnActive / 队列状态 / `WireTurnResult` /
     上下文统计 / `noteTurnOutcome` 处理。
5. `AgentHost`（agent 会话同样补上）：
   - `AgentSessionRecord` 加 `resumeRequested`；`AgentSessionInputSink::submitInterruptResume()` →
     `AgentHost::resumeAgentSessionInterrupt`；`driveAgentSession` 在队列空/暂停且有请求时跑
     `resumeInterruptedTurnAsync`。
6. 测试：`test_agent_session.cpp` 加"主会话重启恢复中断"用例：根会话进入 HIL 中断后把会话库复制到另一目录
   （模拟重启），新 agent + 端点装载会话：待处理列表恢复、Tip 保持等待；应答后从检查点续跑、收到后续 delta、
   Tip 变为已处理。

## 4. 方案：其余项

### 4.1 `agent_type` 注册扩展点（项 2）

1. 新增 `agentxx/agent/agent_type.h` / `src/agent/agent_type.cpp`：
   - `AgentTypeSpec { name, depict, systemPrompt, owner }`：`owner` 空 = 内置/代码注册，
     非空 = 插件名。
   - `AgentTypeRegistry`（每个 agent 一份）：`registerType` / `unregisterType` /
     `find` / `names` / `depicts` / `removeByOwner`；构造时登记内置 `agentxx.agent_task`
     （depict 改为说明“独立上下文的 agent 会话”，不再写 `(need system prompt)`）。
   - 命名校验：内置/代码注册必须 `agentxx.<名字>`；插件注册必须
     `plugin.<插件名>.<名字>`（与事件名同一套语法与族规则，框架不补前缀）。
2. `AgentContext` 加 `std::shared_ptr<AgentTypeRegistry> agentTypes`（默认构造即有一份）。
3. `SubAgentManagerTool` 去掉 `subAgentList` / `SubAgentNormalTask`，改读 `agentTypes`：
   - `get_definition` 的 enum 与描述、`executeImpl` 校验、`AgentSessionToolBase` 的
     `agentTypeNames` / `agentTypeDepicts` 都从注册表取；
   - `AgentSessionToolBase` 去掉 `manager_` 参数（工具不再需要 subagent 管理器）；
   - `SubagentManagerMiddlewareHandle` 不再手工插入默认模板；
   - `SummariationMiddlewareHandle` 的内部压缩子代理 `subagent` 改 `agentxx.agent_task`。
4. `AgentHost`：
   - `runAgentSession`：`agentType` 空默认 `agentxx.agent_task`；在调用者注册表里校验，
     不存在时报 `Arg \`agent_type\` is not one of [...]`；
   - `createAgentSession`：模板 `systemPrompt` 非空时作新会话的系统提示词，否则沿用调用会话的；
     模板从调用者 `agentTypes` 取。
5. 插件接口表 `agentxx.agent.agent_type`（新表，agent 业务表从 10 张变 11 张）：
   - `AgentxxPluginAgentTypeSpec { struct_size, _reserved, name, depict, system_prompt }`；
   - 成员 `register_agent_type` / `unregister_agent_type`（异步操作约定，与其它注册表一致）；
   - `PluginMount::registerAgentType / unregisterAgentType` 写本 agent 注册表，
     `Entry::AgentTypeRecords` 记账，`revokeEntry` 时按名字撒销；`registrationInventory` 计数；
   - `kInterfaceTableCount` 9 + 10 → 9 + 11，同步 `plugin_iface_meta.h`、
     `plugin_manager_vtable.cpp`、`agent_plugin_kit.h`（`AgentIfaces` 加字段与 kit 入口）、
     `docs`（zh/en）、`AGENTS.md`、`test_boundaries.cpp` 计数与 `test_plugin_host_mount.cpp` 的 IID 清单。
6. `prompt.cpp`：`agentxx_agent_run` 的 `agent_type` 说明改默认 `agentxx.agent_task` 并说明名字族。
7. 测试：
   - 注册表单元：内置项、命名校验（内置/插件/非法）、重名拒绝、按 owner 撒销；
   - `agentxx_agent_run`：默认模板、非法 `agent_type` 报错、插件模板的 `systemPrompt` 生效；
   - 插件表：用 `tableOpWait` 走真挂载登记一个 `plugin.test.host_mount` 类型（注册 / 重名 /
     非法名字 / 注销），拆挂载后注册表回到基线；
   - 既有用例：`agent_task` 改 `agentxx.agent_task`（`test_agent_session` / `test_agent_host` /
     `test_summarization` / `test_subagent_tool` / `test_async_tools` / `test_event_subagent`）。

### 4.2 agent 运行进度通知（项 5）

1. `AgentHost::publishDone(agentId, parentAgentId, hasError, errorMessage)`：仿 `publishProgress`，
   经 `hostBus_` 的 executor 投一个协程发布 `HostTopic::AgentDone`（`EventHostDone`）。
2. `spawnOneTask` 里内联的 `EventHostDone` co_spawn 块改调 `publishDone`（行为不变）。
3. `driveAgentSession`：
   - `progressCb` 除累加 `turnText` 外，把流式片段按 `kind = "token"` / `"thinking"` 经
     `publishProgress` 发到主程序总线（捕获 `weak_from_this()`，容器已销毁时不发）；
   - 每轮结束后发 `publishProgress(rec->agentId, rec->creatorAgentId, "turn_end", "")`；
   - 记 `ranAnyTurn`，驱动循环退出后发 `publishDone(..., lastOutcome == Failed, lastError)`，
     空驱动（没跑过轮次）不发。
4. `event/event_host.h` 注释：`AgentProgress` / `AgentDone` 说明派生子代理与 agent 会话都发布，
   `parentAgentId` 为创建者 agent。
5. 测试 `test_agent_session.cpp` 新用例 12「运行进度事件」：订阅容器总线的 `agent.progress` 与
   `agent.done`，断言 token 片段拼起来是正文、`turn_end` 1 条、`agent.done` 1 条且
   `agentId` 为会话节点、`parentAgentId` 为 `root`、`hasError` 为 false。
6. 文档：zh/en `design/index.md` 的 agent 会话流程图加进度发布行，hostBus 主题表两行补说明。

### 4.3 `agentxx_agent_run` 附件（项 3）

1. `ReqAgentRun` 加 `attachments` 字段（`std::vector<agent::MediaAttachment>`）。
2. 工具参数 `attachments` 是数组：字符串按路径/URL 解析（后缀定类型与 MIME，未知后缀按图片），
   对象走 `MediaAttachment::fromJson`；数量上限沿用单条消息的 5 个，超出由参数校验拒绝。
   `tools` 子模块不能直接引用 `agentxx/base/`，类型经 `event/events.h` 取得。
3. `AgentHost::runAgentSession`：目标空闲时附件随队列项进入本轮；目标正在跑且带附件时按主会话规则
   进队列作为下一轮（不解除暂停）；不带附件仍走 next-step 待注入输入。
4. `prompt.cpp` 的 depict 与中英文设计文档同步。

### 4.4 agent 会话存储重构（项 4）

用户确认的方向：全局会话表 = 在会话存储根下增加 `list.db` 简单存会话列表基本信息；
`kind=agent` 后台任务不改。

1. 平级存储：
   - `subagentStoreRoot(parentConfig, parentSessionId)` 换成 `sessionStoreRootOf(config)`：
     只看创建者的 `enableSessionStore` 与存储根（`sessionStoreDirectory`，为空时
     `getSessionsDir(dataDir)`），不再拼父会话 id 与 `agent/` 子目录。
   - agent 会话、一次性子代理的 `sessionStoreDirectory` 都设成这个共享根，
     各自 `session.db` 落在 `{会话存储根}/{清洗后的会话 id}/session.db`，与主会话同层；
     agent 会话里的 agent 再创建会话也写在同一层，不再逐层嵌套。
   - 调用点：`createAgentSession`、`loadAgentSession`、`queryAgentSession` 冷会话分支、
     `spawnOneTask`。
2. 全局会话表 `{会话存储根}/list.db`（新 `session_list_db.h/.cpp` 的 `SessionListDb`）：
   - 一张 `sessions` 表：`session_id` 主键、`title`、`title_source`、`last_active_ms`、
     `kind`、`agent_type`；索引 `(last_active_ms DESC, session_id ASC)`。
   - `kind` 空 = 普通会话（进会话列表）；`agent` = agent 会话；`subagent` = 一次性子代理。
     后两种只登记不显示：列表、分页、检索都只看 `kind` 为空的行（可见性不变）。
   - 写入：`SessionStore` 改列表字段的写路径同步更新该行（`appendViewMessage`、
     `rewriteViewMessages`、`setSessionTitle`、`setMetaText` 写 `agent_type` /
     `session_kind` 时）。同步时从会话库 meta 读回四个字段，与 meta 一致；失败只记日志。
   - 会话种类来自会话库 meta：新键 `session_kind`（一次性子代理在 `spawnOneTask` 里写
     `subagent`，只在有自己的会话库、非同一上下文模式时写）；agent 会话沿用已有的
     `agent_type`（非空即 `agent`）。
   - 读取：`SessionCatalog::listSessions` / `listSessionsPage` / `searchSessions` 改查
     `list.db`（分页与排序在内存里做，逻辑与旧实现一致）；`list.db` 不存在（旧数据）或
     读不了时，按旧的目录扫描重建行并尽量写回 `list.db`（重建失败仍按扫描结果回答）。
     根目录不存在时不建文件、返回空。`title` / `titleSource` 仍直接读会话库 meta。
   - `storeBytes` 仍在组装结果时按会话目录统计。
3. 任意 agent 创建会话：平级存储后不再依赖创建者会话目录；补用例覆盖 agent 会话里的
   agent 再创建 agent 会话（同层写入）。
4. 测试：
   - 改嵌套目录断言：`test_agent_host.cpp`、`test_agent_session.cpp`、`test_async_work.cpp`；
   - 新用例：agent 会话落 `{根}/{会话 id}/session.db`、不进 `listSessions`、`list.db` 有
     `kind=agent` 行；删除 `list.db` 后 `listSessions` 能重建；agent 会话里的 agent 再创建
     agent 会话。
5. 文档：zh/en `design/index.md` 的 agent 会话存储路径、会话 SQLite 持久化一节的
   `list.db` 与列表实现说明。

旧数据：旧嵌套目录（`{根}/{父会话 id}/agent/...`）不再读取，也不迁移（与会话库旧版本
直接丢弃的约定一致）。

### 4.5 文档与注释修正（项 6）

- 删掉"子代理嵌套深度/并发预算"的旧说法：`docs/zh-cn/design/index.md` 的 AgentHost 表行、
  hostBus `agent.spawn` 行、测试文件清单注释，`docs/en/design/index.md` 对应两处，
  `event/event_host.h` 的 `AgentSpawn` 注释，`agent_host.cpp` 子代理委派总线注释，
  `tools/subagent.h` 的 `parseSubagentBatchFromInterrupt` 参数说明。
- 旧名字 `subagent_task` 改 `agentxx.agent_task`：`middlewares/summarization.h` 的
  `doSummarizeWithLLM` 参数说明，`test_summarization.cpp` 的 T17 注释。
- hostBus 主题表补上表头缺的"方向"列（中英文）。
- `docs/zh-cn/design/events.md` 里 `kind=agent` 后台任务的描述：用户确认该项不改，描述保持原样。

## 5. 验证

- `agent/script/windows_debug_build.bat --quick test`
- `agentxx_test --log-level warn` 跑：`agent_session`、`agent_host`、`remote_agent`、`session_persistence`、
  `subagent_tool`、`async_tools`、`async_work`、`event_subagent`、`prompt_stability`、`boundaries`、
  `test_modules`、`client_plugins`、`tui_interrupt`、`input_delivery`、`session_sync`、`control_commands`
- `git diff --check`，改动文件为 UTF-8 无 BOM + LF

## 6. 风险

- `runSessionTurnAsync` 增加 Resume 模式：只影响新入口，不改变 UserText/Messages 行为。
- `PendingInterruptCenter` 定时器改由条目持有：注意在 `finish` 里取消，避免已结束条目再被唤醒。
- `SessionRuntime::run()` 结构调整要保持原来的队列/唤醒语义不变。
