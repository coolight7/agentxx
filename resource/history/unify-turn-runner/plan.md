# 计划：统一经过 AgentRunner 的会话轮次

## 1. 背景
- 现在有三条轮次执行路径：
  - 主轮次 `BaseAgent::runTurnAsync`：建立会话总线与 IO、指标、轮次事件、`EventBridge`、取消令牌、`AgentRunner`，轮末做统计提示、`turn.end`、持久化与指标。
  - 内部路径 `BaseAgent::runInternalAsync`（A2A、ACP、训练、一次性输入）：只建 `SessionTurnScope`，直接 `engine->run_stream_async`，没有 `EventBridge`、展示历史、总线、轮次事件、指标、中断处理。
  - 子代理 `AgentHost::spawnOneTask`：自己调 `AgentRunner`，没有 `EventBridge` 与展示历史，只做取消登记与模型固定。
- 差异导致内部路径与子代理没有展示历史，子代理中断依赖各自的复制代码，行为容易分叉。

## 2. 现状调查
- `agent/lib/src/agent/base_agent.cpp`
  - `runTurnAsync`（约 1623 行起）：`getSessionAsync` → `bindIoThread` → 插件轮次边界 → 会话总线与 `io->registerOnBus` → 指标 → `turn.start` → `EventBridge` → `selectModel` → 检查残留 `savedGraphData` 并重建恢复结果 → 处理用户输入（UTF-8 转换、超长写入 share store、附件能力检查与准备、用户展示行与上下文写入、`persistNow("user-input")`）→ `eventBridge->handleTurnStart()` → `emitDelta(TurnStart)` → 新建取消令牌并登记快照 → `RunConfig`（`max_steps = 1 << 30`、`EVENTS|TOKENS|UPDATES`）→ `catchErrorAsync` 包 `AgentRunner::run`，错误/取消写提示与 `TurnResult` → 清 `savedGraphData` → 时长、tps、`finishTurn`、统计提示、`turn.end`、`rolloverLeftoverNextStepInputs`、`persistNow("turn-end")`、`emitDelta(TurnEnd)`、插件 `onTurnEnd`、指标、出错时取消写入代次。
  - `runInternalAsync`（约 2359 行起）：`selectModel` → 同步取会话 → 自建 `SessionTurnScope` → `replaceMessages` → 如果有外部取消令牌就登记 → `wrappedCb` 收集 `LLM_TOKEN` 正文（跳过思考与生成阶段标记）并转发 callback → 直接 `engine->run_stream_async` → `turnScope.finish` → `cleanupAfter` 清理会话与中间件/提示词/会话表 → 返回 `SimpleRunResult{content, fullResult}`；异常与取消向外抛。
  - `runStreamTurnAsync` 用随机 sessionId + `cleanupAfter=true`；`runOverMsgsTurnAsync`、`runSingleInputAsync` 都走 `runInternalAsync`。
- `agent/lib/src/agent/agent_host.cpp` `spawnOneTask`（约 888 行起）：
  - 构造子代理、共享基础设施、事件中心、用量记账、共享存储、会话占用、注册节点。
  - `subagent->init()` → 继承权限运行状态 → 取子会话、`bindIoThread` → 登记取消令牌与快照 → 非同一上下文固定模型 → 处理 HIL 策略（共享父会话总线 / 固定应答器）→ 子代理总线注册 `service.subagent` → 组装初始消息并 `replaceMessages` → 自建 `RunConfig` 与 `progressCb`（收集正文、发布进度）→ `catchErrorAsync` 包 `AgentRunner::run` → 按取消/未处理中断/成功组装响应 → 发布 `turn_end` 进度与 `AgentDone` 事件 → 回收节点。
- `agent/lib/src/agent/agent_runner.cpp` `AgentRunner::run`：内部创建 `SessionTurnScope`，首跑后进入中断循环；`subagent` 中断经 `ctx->bus`，HIL 经 `session->bus`；异常向外抛；`Outcome{interrupted, unresolvedInterrupt, interruptNode}`。
- `agent/lib/src/agent/stream/event_bridge.cpp`：`io_` 为空时 `beginStream` 不建直播槽、`message_tip` 通道直接 return，但 `messages` 通道照常写 assistant/think/tool 展示行并持久化；`emitDelta` 无 io 时丢弃；tps 推送与上下文统计要求 io。
- `agent/lib/src/agent/context.cpp`：`Session::emitViewDelta` 在 `!io` 时直接返回；展示历史写入仍进内存窗口并在有会话库时持久化。

## 3. 方案
1. 在 `BaseAgent` 增加统一轮次核心：
   - `TurnRequest`：`sessionId`、输入模式（`UserText` / `Messages`）、用户输入字段（文本、附件、来源）、消息列表字段（`messages`、`appendUserViewMessages`）、`modelName`、`io`、`cancelToken`、额外事件 `callback`、`hilTimeout`、`captureFullResult`、`writeDisplayTips`、`publishTurnEvents`。
   - `TurnOutcome`：`TurnResult result`、`unresolvedInterrupt`、`interruptNode`、可选 `fullResult`、实际使用的取消令牌。
   - `runSessionTurnAsync(TurnRequest)`：按 `runTurnAsync` 的现有顺序执行公共流程；输入按模式分流；`callback` 交给 `EventBridge` 作为 `origCb`；核心统一调用 `AgentRunner`、写提示、做轮末收尾。
2. `runTurnAsync` 只组装 `TurnRequest` 并返回 `outcome.result`；`runInternalAsync` 组装 `Messages` 模式请求，保留 token 收集与 callback 转发，核心返回后执行 `cleanupAfter`，再按结果抛异常或返回 `SimpleRunResult`。
3. `spawnOneTask` 去掉自建 `RunConfig`/`AgentRunner` 与重复的取消登记，改用 `subagent->runSessionTurnAsync(...)`：
   - `callback` 传原 `progressCb`（正文累计 + 进度发布）。
   - `appendUserViewMessages = !sameContext`；`publishTurnEvents = !sameContext`。
   - 响应映射：取消（令牌取消或 `result.canceled`）→ `Canceled=true`；`unresolvedInterrupt` → 中断未处理错误；`result.hasError` → `Sub-agent failed: ...`；否则返回 `oss` 正文。
4. `EventBridge` 的 `message_tip` 在无 io 时也写入展示历史（仍不发增量）。
5. 测试：
   - `test_agent.cpp` 新增内部路径验证：会话总线存在、取消令牌登记到会话与快照、展示历史有用户行/助手行/统计提示、`session->io` 为空。
   - `test_agent_host.cpp` 扩展子代理运行时接线测试：检查子代理会话展示历史包含用户行、助手行与轮次提示。
6. 文档：更新中文与英文设计文档里轮次流程、`AgentRunner` 与子代理/内部路径章节。

## 4. 边界与兼容
- 对外接口：`runTurnAsync`、`runOverMsgsTurnAsync`、`runSingleInputAsync`、`runStreamTurnAsync` 签名不变；`BaseAgent` 新增公开结构与方法。
- 行为变化：
  - 内部路径现在会写展示历史、发轮次事件、记录指标，并经 `AgentRunner` 处理中断与恢复；出错/取消/未处理中断在 `runInternalAsync` 仍以异常对外。
  - 子代理现在写自己的展示历史（独立会话，无 io 不推父会话）；同上下文模式不重复追加用户块也不发轮次事件。
  - headless 会话的轮次提示与 `message_tip` 也会写入展示历史。
- 旧数据：无格式变化；展示历史写入沿用既有会话库表。

## 5. 验证
- 构建：`agent\script\windows_debug_build.bat --quick lib test`。
- 测试模块：`agent`、`agent_host`、`a2a`、`acp`、`training`、`summarization`、`event_subagent`、`async_work`、`subagent_tool`、`prompt_cache_prefix`、`prompt_stability`、`prompt_stability_io`、`plugin_agent_runtime`、`event_stream`、`state_machine`、`boundaries`、`memgrowth`。
- 行尾检查：改动文件 `git ls-files --eol` 为 `w/lf`。

## 6. 风险
- 内部路径改走 `AgentRunner` 后，中断处理行为变化（未处理中断报错）；A2A/ACP 测试无中断场景，需要回归现有模块。
- 子代理共享父会话总线的 HIL 冒泡、同上下文前缀缓存与取消传播需回归 `agent_host`、`summarization`、`prompt_cache_prefix`。
- 展示历史新增行可能影响依赖展示行数量的测试，需跑相关模块确认。
