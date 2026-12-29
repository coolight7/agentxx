# 计划：子代理会话存储跟随主会话与续跑

## 1. 背景
- 同步 `agentxx_subagent` 子代理与压缩子代理目前不写会话库，子代理跑完上下文丢弃，无法回看或继续同一个子代理的会话。
- 后台任务会话是否写盘由单独的配置键 `async_work.session_store` 控制，与主会话的会话持久化开关无关。
- `agentxx_async_run` 对 `agentxx_subagent` 有专门分支（直接提交 `kind=agent` 任务），与直接调用是两套参数处理与运行入口，行为容易分叉。
- 本次要求：存储开关只看主会话是否启用会话存储；`agentxx_subagent` 支持按会话 id 续跑并在结果里返回会话 id；`agentxx_async_run` 不再特化子代理，按普通工具调用同一个工具。

## 2. 现状调查

### 配置与后台任务存储
- `agent/lib/include/agentxx/agent/config.h`：`AgentConfig::asyncWorkSessionStore`（默认 true，yaml `async_work.session_store`，584-587 行）。
- `agent/lib/include/agentxx/agent/config_map.h`：键常量 `kAsyncWorkSessionStore`（85 行）。
- `agent/client/src/config_loader_sections.cpp::parseAsyncWorkSection`：解析 `async_work.session_store` 写入 `YamlAsyncWorkConfig::sessionStore`（`agent/client/include/agentxx-client/config_loader.h` 185 行）；`agent/client/main.cpp` 436 行赋给 `AgentConfig::asyncWorkSessionStore`。
- `agent/lib/src/plugin/plugin_manager_runtime_config.cpp`：插件根配置 JSON 的 `asyncWork.sessionStore` 写入 `cfg->asyncWorkSessionStore`（360-362 行）。
- `agent/lib/src/agent/assembly_snapshot.cpp`：配置与运行快照含 `session_store`（550、957、962 行）。
- `agent/lib/include/agentxx/agent/async_work.h`：`AsyncWorkSpec` 有 `sessionStore`、`sessionStoreDir`、`sessionStoreRoot`（132-138 行）。
- `agent/lib/src/agent/async_work.cpp::AsyncWorkManager::submit`（680-810 行）：未显式指定时取 `baseConfig->asyncWorkSessionStore`；按 `spec.sessionStoreDir` 或 `{创建者存储根}/{creatorSessionId}/agent` 算 `sessionStoreRoot`；显式要求但无目录时拒绝提交，默认值无目录时告警并退回内存；随后 `sessionClaims().claim(root, asyncId, "async_work:<id>")` 占位。`finishEntry` 在 `releaseClaim` 时释放该占位（1462 行）。`runner` 结束传 `releaseClaim=true`，`cancel` 排队中与 `pump` 排队超时也传 `releaseClaim=true`。
- 插件接口：`agent/lib/include/agentxx/plugin/api/plugin_api.h` 的 `AgentxxPluginAsyncWorkSpec.session_store`（1383 行）；`agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h` 的 `AsyncWorkOptions::sessionStore` / `AsyncWorkSpecKeep::sessionStore` / `fillAsyncWorkSpec`（1903、1951、1987、2002 行）；`agent/lib/src/plugin/plugin_vtable_runtime.cpp` 把 `spec->session_store` 填进 `work.sessionStore`（697-698 行）；`agent/plugins/agentxx_javascript_engine/js_engine_agent_bridge.cpp` 把 JS 选项 `sessionStore` 填进 C 结构（1489 行）。

### 子代理派生与会话存储
- `agent/lib/src/agent/agent_host.cpp::makeSubagentConfig`（800-840 行）：复制父配置后强制 `enableSessionStore=false` 并清空 `sessionStoreDirectory`。
- `agent/lib/src/agent/agent_host.cpp::applyAsyncWorkOverrides`（54-140 行）：`spec.sessionStore.value_or(false) && !spec.sessionStoreRoot.empty()` 时写 `subCfg.enableSessionStore=true` 与 `sessionStoreDirectory=spec.sessionStoreRoot`。
- `agent/lib/src/agent/agent_host.cpp::spawnOneTask`（887 行起）：
  - `parentConfig` 取 `spec->baseConfig` 或创建者上下文配置；`subCfg = makeSubagentConfig(parentConfig, inherit)`。
  - `sameContext = !task.sessionId.empty()`。
  - `subagentSessionId = sameContext ? task.sessionId : (spec->asyncId 非空 ? spec->asyncId : fmt::format("subagent_{}_{}_{}", name, agentId, seq))`。
  - 创建子代理后 `sessionClaims_.claimStoreRoot(*subCtx, agentId, subagentSessionId)`：子代理有会话存储时按 `(存储根, 会话)` 占用，冲突返回错误。
  - 子代理会话 `subCtx->getSession(subagentSessionId)`（`SessionsManager::getOrCreate` 在有 `sessionStore` 时从磁盘 `loadSession` 恢复）→ `pinSubagentModelName`（非 sameContext）→ HIL 策略（`bubble` 共享父会话总线）。
  - 末尾组装 `inputMessages`（`task.messages` 原样，否则 `systemPrompt` + `message`），用 `BaseAgent::TurnRequest` 的 `Messages` 模式调用 `runSessionTurnAsync`（`appendUserViewMessages = !sameContext`、`publishTurnEvents = !sameContext`、`io=nullptr`、`modelName=""`、`callback=progressCb`）。
  - 结果填 `RespSubagentBatchItem`（`agentId`、`content`、`hasError`、`Canceled`），`sessionId` 目前没有字段。
- `agent/lib/src/agent/base_agent.cpp::runSessionTurnAsync`：`UserText` 模式向会话追加 user 消息并写展示历史、`persistNow("user-input")`；`Messages` 模式按 `appendUserViewMessages` 追加展示行后 `replaceMessages` 覆盖上下文；轮末 `persistNow("turn-end")`。

### 子代理工具与结果
- `agent/lib/src/tools/subagent.cpp::SubAgentManagerTool::get_definition`：schema 顶层与 `tasks[]` 元素已有 `session_id`，描述取 `prompt.getArg("session_id")`。
- `agent/lib/src/agent/prompt.cpp` 中的 `session_id` 参数描述写的是同上下文模式（子代理跑在给定线程上、用父会话模型）。
- `subagent.cpp::parseTask` 只读 `sessionId`（内部同上下文字段），模型传的 `session_id` 没有读取；`modelCall=true` 时 `tasks[].sessionId` 原样转发；单任务顶层会读到 toolcall 注入的父会话 `sessionId`。
- `SubAgentManagerTool::executeImpl`：经 `middlewareHandleContext->requestInterrupt` 把 `{tasks: [...]}` 存进 graphData 并抛 `NodeInterrupt`；`AgentRunner::run` 的中断循环解析 `subagent` 中断，经 `ctx->bus->request(Topic::Subagent)` 到 `AgentHost::spawnBatch`，再用 `buildSubagentResumeValues` 写回结果 map；工具按 `makeSubagentResumeKey` 从 map 提取输出（单任务纯文本、多任务 JSON 数组）。
- `agent/lib/include/agentxx/tools/subagent.h`：`buildSubagentResumeValues`（成功写 `Json(r.content)`、失败写 `{"error": ...}`、后台受理写 `renderSubagentStartedText`）；`parseSubagentBatchFromInterrupt` 解析 `tasks[]` 与旧单发格式。
- `agent/lib/include/agentxx/event/events.h`：`RespSubagentBatchItem` 字段（resultId/content/hasError/Canceled/errorMessage/agentId/started/asyncId/eventName/subagent）。
- `agent/lib/include/agentxx/base/subagent_task.h`：`SubagentTask` 字段（name/systemPrompt/message/messages/sessionId/tools/enableSummarization/keepProvidedSystemMessage/inheritRequestTools/toolExecutionDisabled/inherit/resultId/async/eventName）。

### 异步工具
- `agent/lib/src/tools/async_tools.cpp::AsyncRunTool::execute_async`：`toolName == "agentxx_subagent"` 分支把参数写进 `AsyncWorkSpec`（`kind=Agent`、`message`/`messages`、`systemPrompt=callerSystemPrompt`、`tools=["*"]`、`enableSummarization=true`、`keepProvidedSystemMessage`、`inherit=full()`）；其余工具写 `kind=Tool`、`toolName`、`toolArgs`，并由 `creatorHasTool` 检查创建者是否有该工具。
- `agent/lib/src/agent/async_work.cpp::runToolWork`：在创建者工具表里执行工具（`builtinToolIndex` 或 `toolRegistry`），注入 `sessionId`、`tool_call_id`、`async_work_id`（`kAsyncWorkIdArg`）参数；工具异常转失败结果；没有 AgentRunner 中断循环。
- `resolveCreatorTool` 从 `AgentContext::builtinToolIndex`（中间件工具也在其中，含 `agentxx_subagent` 的委托封装）或 `toolRegistry` 取工具。
- `agent/lib/src/middlewares/subagent_manager.cpp`：`SubagentManagerMiddlewareHandle` 按 `enableSubagent` 注入 `SubAgentDelegatingTool`（名字 `agentxx_subagent`，转发 `execute_async`）。
- 会话占用：`SessionClaims::claimStoreRoot` 记 `storeRoots_[rootDir][scope] = agentId`；`releaseStoreRoot(agentId)` 在 `destroyAgentAsync` / 关停时调用；`claim()`/`release()` 是另一张 `(存储根, 会话)` 表（插件通道用）。
- 目录：`session_db.h` 会话目录 `{root}/{sanitizedSessionId}/session.db`；`SessionStore::sessionDataDirExists` 可判断存在；`session_catalog.cpp` 只扫存储根顶层目录；代码里没有删除会话的入口。

## 3. 方案
1. **删除配置键与后台任务存储字段**
   - `config.h` 删 `asyncWorkSessionStore`；`config_map.h` 删 `kAsyncWorkSessionStore`；client 配置加载删 `YamlAsyncWorkConfig::sessionStore` 与解析、赋值；`plugin_manager_runtime_config.cpp` 删 `asyncWork.sessionStore` 解析；`assembly_snapshot.cpp` 删相关字段与渲染；`test_config_keys.cpp` 删条目并用 `AGENTXX_UPDATE_CONFIG_KEYS=1` 重新生成 `config-keys.md` 与 `config-keys.json`。
   - `async_work.h` 删 `AsyncWorkSpec::sessionStore/sessionStoreDir/sessionStoreRoot`；`async_work.cpp` 删提交时的存储根计算、提交时 `claim`、`finishEntry` 的 `releaseClaim` 参数与释放逻辑（3 个调用点同步改）。
   - 插件 C 结构保留 `session_store` 字段位置（注释标为忽略）；kit 删 `AsyncWorkOptions::sessionStore` 与拷贝/填充；`plugin_vtable_runtime.cpp` 不再读取该字段；`js_engine_agent_bridge.cpp` 不再写该字段。
2. **子代理会话存储跟随主会话**
   - `agent_host.cpp` 加辅助函数：`subStoreRoot = {parentConfig 的存储根}/{parentSessionId}/agent`；仅当 `parentConfig->enableSessionStore`、`parentSessionId` 非空、存储根能算出（`sessionStoreDirectory` 或 `{dataDir}/sqlite/sessions`）且 `!sameContext` 时有效。
   - `spawnOneTask` 在 `applyAsyncWorkOverrides` 之后按上面的结果设置 `subCfg->enableSessionStore` 与 `sessionStoreDirectory`；同一上下文（压缩）保持关闭。`makeSubagentConfig` 仍先关掉，避免子代理误用父存储根。
3. **续跑参数、结果返回会话 id**
   - `SubagentTask` 增加 `resumeSessionId`；`RespSubagentBatchItem` 增加 `sessionId`。
   - `parseSubagentBatchFromInterrupt` 从 `session_id` 读 `resumeSessionId`（`tasks[]` 与单发格式）。
   - `SubAgentManagerTool`：`TaskArg`/`parseTask` 读 `session_id`；`modelCall=true` 时清空 `task.sessionId`（不把注入的父会话 id 或模型给的 `sessionId` 当同上下文）；校验 `session_id` 与 `messages` 互斥、且必须有 `message`；转发中断参数写 `session_id`；`sessionId` 仅内部同上下文路径写。
   - `buildSubagentResumeValues`：`r.sessionId` 非空时成功结果末尾附 `\n\n[subagent session: <id>]`，失败结果对象加 `sessionId` 键。
   - `prompt.cpp` 更新 `session_id` 参数说明为续跑用途；更新 `agentxx_subagent` 的说明。
4. **spawnOneTask 支持续跑**
   - `sameContext` 与 `resumeSessionId` 同时给出时返回错误。
   - 续跑时：要求会话存储可用；用 `SessionDb::sanitizeSessionId` 拼出会话目录检查 `session.db` 存在，否则返回错误结果（`hasError=true`，错误信息写明找不到会话）；`subagentSessionId = resumeSessionId`；`claimStoreRoot` 冲突时照旧拒绝。
   - 续跑输入改 `TurnRequest::InputMode::UserText`、`userInput = task.message`；新建仍为 `Messages` + `inputMessages`。
   - 结果（成功/失败/取消/未处理中断）在子代理有会话存储时填 `sessionId = subagentSessionId`，供工具结果和事件使用。
5. **去掉 `agentxx_async_run` 的子代理特化**
   - `async_tools.cpp::AsyncRunTool::execute_async` 删 `if (toolName == "agentxx_subagent")` 分支，统一走 `kind=Tool` 的校验与提交；`prompt.cpp` 里异步工具说明改成普通工具口径（含 `agentxx_subagent`）。
   - `SubAgentManagerTool::executeImpl`：检测到 `arguments` 带 `kAsyncWorkIdArg`（后台任务执行）时，不进 `requestInterrupt`；用同样的中断参数构造 `ReqSubagentBatch`（取消令牌取 `getSessionCancelToken`），经 `agentCtxPtr->bus` 请求 `Topic::Subagent`（超时 0），用 `buildSubagentResumeValues` 写结果 map；总线无响应时给每个任务写错误对象。正常轮次内调用保持 `requestInterrupt` 不变。
6. **测试**
   - `test_subagent_tool`：`session_id` 转发与 `modelCall` 清空 `sessionId`、续跑参数校验、`buildSubagentResumeValues` 附带 `session_id` 的文本与错误对象。
   - `test_agent_host`：开启会话存储后同步子代理写库并返回 `sessionId`；同上下文不写库；续跑从库恢复历史（第二次请求带上一轮消息）并追加新 user 消息；续跑不存在的会话返回错误；未开启会话存储时续跑返回错误。
   - `test_async_tools`：`agentxx_async_run` 调 `agentxx_subagent` 走 `kind=tool` 成功返回子代理结果；参数错误在任务里报错。
   - `test_async_work`：改写会话存储用例，按创建者配置 `enableSessionStore` + 存储目录验证写库与并发任务；去掉旧的 `sessionStore` 字段用法。
   - 其它：`test_plugin_agent_runtime` 去掉 `asyncWorkSessionStore` 断言与 `sessionStore` 配置；`test_assembly_snapshot`、`test_config_keys` 随字段清理调整。
7. **文档**
   - 中文与英文 `design/index.md`（子代理流程、会话存储说明、工具说明）、`events.md`（后台任务会话写入与异步工具章节）、`plugins.md`（asyncWork 配置与插件字段说明）、`configuration.md`（表项说明）。
   - `config-keys.md` 与 `config-keys.json` 由生成方式更新。

## 4. 边界与兼容
- 配置键 `async_work.session_store` 删除后旧 yaml 里的该键不再生效（未识别的键不参与解析）。
- 插件 C 结构 `AgentxxPluginAsyncWorkSpec.session_store` 保留偏移，运行时忽略；kit 的 `AsyncWorkOptions::sessionStore` 删除。
- `agentxx_subagent` 结果在开启会话存储时多一行 `[subagent session: <id>]`（失败对象多 `sessionId` 键）；关闭存储时与旧文本一致。
- 模型侧的 `session_id` 从原来的无效参数变为续跑参数；模型调用不再转发 `sessionId`；内部同上下文（压缩）仍用 `sessionId`，行为不变。
- `agentxx_async_run` 调 `agentxx_subagent` 的任务种类从 `agent` 变成 `tool`，任务名仍取 `label`（空则工具名），受理文本的提示行从 `subagent=...` 变成 `tool=agentxx_subagent`。
- 续跑只有创建者开启会话存储时可用；会话目录在 `{创建者存储根}/{父会话 id}/agent/` 下，父会话目录删除时一并删掉。当前代码没有删除会话的入口。

## 5. 验证
- 构建：`agent\script\windows_debug_build.bat --quick lib test`。
- 测试：`subagent_tool`、`agent_host`、`async_tools`、`async_work`、`event_subagent`、`agent`、`summarization`、`prompt_cache_prefix`、`prompt_stability`、`prompt_stability_io`、`config_keys`、`config_validation`、`assembly_snapshot`、`plugin_agent_runtime`、`plugin_runtime`、`session_persistence`、`boundaries`、`state_machine` 等（以模块清单为准）。
- 生成物：跑 `config_keys` 时带 `AGENTXX_UPDATE_CONFIG_KEYS=1` 更新 `config-keys.md` 与 `config-keys.json`。
- 行尾：改动文件 `git ls-files --eol` 为 `w/lf`。

## 6. 风险
- `SubAgentManagerTool` 的后台直派路径是新分支，取消（异步任务令牌）、总线无响应、错误结果都要覆盖测试。
- 模型调用不再转发 `tasks[].sessionId` 需确认不影响现有子代理与压缩路径（压缩走 `executeInternalAsync`）。
- 子代理开启存储后，测试里开启 `enableSessionStore` 的用例结果文本会多会话行，需检查相关断言。
- 会话存储占用：续跑与运行中的同一会话并发应被 `claimStoreRoot` 拒绝；验证关闭后释放。
