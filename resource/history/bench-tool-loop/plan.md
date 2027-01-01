# 计划：长上下文基准改为 assistant-tool 循环

## 1. 背景

现在的长上下文基准里，每个用户输入只走一次 LLM 请求就结束（user → assistant 纯文本），
不是真实 agent 的多步工具循环。用户要求：

- 一条 user 消息启动的 assistant-tool 循环最多 500 次；到 500 次（或测试完成）时 LLM 返回最终回复，
  下一条 user 消息进入下一段 500 次循环。
- 流式速度保持现在约 3,000 tps，不改慢（比普遍真实情况快，压力更大、跑得更快）。
- assistant 每步输出从 600 B 提高到 4 KB（包含工具调用 + 思考 + 正文）；扣掉工具调用后，
  剩余文本按 思考 : 正文 = 9 : 1 生成。

## 2. 现状调查

### 2.1 选项与驱动（`bench_resource_ctx.h` / `bench_resource_ctx.cpp`）

- `CtxOptions`（h:55-75）：`msgBytes=8192`、`compactAt=512000`、`chunks=48`、`chunkDelayMs=1`、
  `replyBytes=600`、`maxRounds=30000`、`roundTimeoutMs=180000`；环境变量前缀 `AGENTXX_CTX_`。
- `CtxDriver::drive()`（cpp:382 起）：每条 user 消息 `sendTurn` → `waitTurn`（等 `turnResults` 与
  `contextStatsSeq` 同时增加）→ `readStats` → 检查 ctx / cum 档位 → 采样 → 下一条。
- `CtxObservation`（h:99-116）与 `CtxObservingTransport::noteWireMessage`（cpp:274 起）：只记
  `contextStatsSeq` / `contextTokens` / `maxContextTokens` / `totalTokens` / `turnResults` /
  `deltaEvents` / `deltaBytes`，没有"步"的计数。
- `takeSample` / `printSummary` 的文字都用"轮"。

### 2.2 六个形态

- `bench_resource_ctx_local.cpp`：`ChannelCtxShape::waitTurn`（116 行附近起）等
  `turnResults` + `contextStatsSeq`；`sendTurn` 记 `turnBase_` / `statsBase_` / `deltaBase_`。
  `FfiCtxShape` 等 `FfiEvents::waitTurnAndStats`；`FfiEvents::onEvent` 解析
  `EVENT_TURN_END` / `EVENT_CONTEXT_STATISTICS` / `EVENT_DELTA`。
- `bench_resource_ctx_ws.cpp`：`WsCtxShape` / `OnlyServerShape` 共用 `waitCtxRound`（同条件）与
  `waitCtxWarmup`；`sendTurn` 同样记三个基线。
- `bench_resource_util.h`：`startMockLlmServer` 的 handler。`LongReply`：带压缩 marker 的 user →
  短摘要；普通 user → 600 B 重复文本，按 `streamChunks` 切片（每帧约 12 B），`chunkDelayMs`
  帧间隔；`prompt_tokens = body/4`、`completion_tokens = content/4`；从不返回 tool_calls。

### 2.3 相关约束（改法要照顾到）

- 图：llm 节点返回 `Command.goto_node`（有 tool_calls → tools 节点 → 回 llm），
  `max_steps = 1 << 30`（`base_agent.cpp:2113`），500 步没有上限问题。
- `WireContextStats` 在 LLM 节点完成时发布（`event_bridge.cpp:772`，`hasLLMOutput`），带
  `totalTokens`；流中 `pushTpsIfDue` 也会发（`totalTokens` 不变）；`WireTurnResult` 在轮次结束发。
  → "一步完成"可以按 `totalTokens` 变化判定。
- 压缩在 `SummarizationMiddlewareHandle::onModelcallRunFunc` 里做（tokenUsage ≥ 上限 75%），压缩写完的
  上下文是 `[system, user "[Please describe previous conversation]", assistant "[Previous conversation]: 摘要"]`
  （`summarization.cpp:1177-1195`）。压缩后下一次模型请求的最后一条消息 role 是 `assistant`，
  mock 不能把它当成新的 user 消息。
- token 估算走 `countTokensViaPoint(..., countThinking)`，`countThinking = modelConfig.sendThinking`；
  `ModelConfig::sendThinking` 默认 false（`config.h:119`）→ 思考文本既不进请求体也不计入
  `contextTokens`。要让 4 KB 里的思考进上下文，基准模型的配置要打开 `send_thinking`：
  进程内 `mc.sendThinking = true`、server yaml `send_thinking: true`、FFI `modelJson["sendThinking"] = true`
  （FFI 走 `readModelEntry(..., ConfigKeyStyle::Json)`，`ffi_runtime.cpp:272`）。

## 3. 方案

按顺序实施：

### 3.1 mock LLM（`bench_resource_util.h`）

- `MockLlmOptions` 加 `loopSteps`（默认 0 = 旧行为）：一条 user 消息最多几次工具调用循环。
  `MockLlmServer` 加 `toolCalls` 计数。
- `LongReply` 的 handler：
  - 带压缩 marker 的 user → `compactReply`（原样）。
  - user 且内容不含 `CTX-PROBE-`（预热 `hello`）→ 短问候回复，无工具调用。
  - 探针 user → 步序号重置为 1；其它 role（tool 结果、压缩后的 assistant 摘要）→ 步序号 +1。
  - 步序号 ≤ `loopSteps` → 返回工具调用帧（`agentxx_get_current_datetime`，arguments `{}`）；
    否则返回最终文本回复（finish_reason `stop`，无工具调用）。
  - 每步 4 KB 输出的分配：`toolCallBytes` = 工具 id + 名称 + arguments 的字节数；
    `remaining = replyBytes - toolCallBytes`；思考 = `remaining × 9 / 10`（`thinking` 文本，
    走 `reasoning_content`），正文 = 余数（`content`）。最终回复没有工具调用，4 KB 全按 9 : 1。
  - 流式：文本帧（思考 + 正文）共 `streamChunks` 帧（有工具调用时工具调用另占 1 帧，文本帧
    = `streamChunks - 1`），按字节比例把文本帧分给思考与正文；每帧后停 `chunkDelayMs`；
    工具调用 1 帧（tool_calls 整条）；finish 帧 `finish_reason = tool_calls / stop`；
    usage 的 `completion_tokens` 按（思考 + 正文 + 工具调用）/4。
- `startMockLlmServer` 的 handler 状态加 `turnStep`（当前 user 段内的步序号，跨请求共享）。

### 3.2 观测与驱动（`bench_resource_ctx.h` / `.cpp`）

- `CtxObservationSnapshot` 加 `usageSteps`；`noteWireMessage` 里 `WireContextStats.totalTokens`
  变化时 `++usageSteps`。
- `CtxShape`：`waitTurn` 换成 `CtxStepWait waitStep(const CtxOptions&)`，返回
  `{ok, stepDone, turnEnded}`；加 `mockToolCount()`。
- `CtxOptions`：`replyBytes = 4096`、`chunkDelayMs = 7`、新 `loopSteps = 500`（env `LOOP_STEPS`）；
  `maxRounds` → `maxSteps`（env `MAX_STEPS`）、`roundTimeoutMs` → `stepTimeoutMs`（env `STEP_TIMEOUT_MS`）。
- `CtxDriver::drive()`：`needUser` 控制哪一步开始要发新的 user 消息；每步 `waitStep` → `step_++`
  → 采样检查；文字从"轮"改"步"，并单独记 user 消息条数 `userTurns_`。
- `prepare()` / `takeSample()` / `printSummary()` 的说明文字跟着改（4 KB 输出、500 次循环、
  48 帧 × 7 ms；汇总里加 mock 工具调用次数）。

### 3.3 六个形态

- `ChannelCtxShape` / `WsCtxShape` / `OnlyServerShape`：`sendTurn` 记 `stepBase_ =
  obs.usageSteps`、`turnBase_ = obs.turnResults`、`deltaBase_ = obs.deltaEvents`；`waitStep` 轮询
  （2 ms）等 `usageSteps` 或 `turnResults` 推进，返回 `CtxStepWait`；`deltaBase_` 没增加时打印告警。
- FFI：`FfiEvents` 加 `usageSteps` 计数（同样按 `totalTokens` 变化，mutex 内）+ `waitStep(Promise)`
  + `snapshot()` 带 `usageSteps`；`FfiCtxShape::waitStep` 用它；`sendTurn` 记基线。
- 四个 `startMockLlmServer` 调用传 `loopSteps = opts.loopSteps`。
- 打开基准模型的 `sendThinking`（进程内 `mc.sendThinking = true`；ws yaml 加 `send_thinking: true`；
  FFI 的 `modelJson["sendThinking"] = true`）。

### 3.4 文档

- `docs/zh-cn/design/benchmark.md` §1：统一标准改成 "user 8 KB + 每步 4 KB 输出（工具调用 + 思考
  90% + 正文 10%）、每条 user 消息最多 500 次工具调用、48 帧 × 7 ms（约 3,000 tps）"；环境变量表
  加 `LOOP_STEPS`、改 `REPLY_BYTES` / `CHUNK_DELAY_MS` 默认值、`MAX_ROUNDS`→`MAX_STEPS`、
  `ROUND_TIMEOUT_MS`→`STEP_TIMEOUT_MS`；mock LLM 的说明（工具循环、4 KB 分配、warmup）。
- 检查英文文档对应处（`docs/en`）。

## 4. 边界与兼容

- 标准改过之后，旧实测数据与新数据不可直接比较；`benchmark.md` 历史章节保留原样。
- 环境变量改名：`MAX_ROUNDS` → `MAX_STEPS`，`ROUND_TIMEOUT_MS` → `STEP_TIMEOUT_MS`（旧名不再读）。
- 默认 `PLUGINS=1` 时 `agentxx_get_current_datetime` 可用；`PLUGINS=0` 时没有该工具，工具结果是
  错误文本（循环仍然继续，不做特判）。
- 预热 `hello` 仍是一条短回复，无工具调用，不计入步数。
- 500 步上限的实现：步 1..500 是工具调用，第 500 次工具结果回来后的一步（501）是最终文本回复。

## 5. 验证

- 构建（Windows Debug）：
  `cmake --build agent/build/windows-debug/agentxx_benchmark_repo-prefix/src/agentxx_benchmark_repo-build --config Debug --parallel 12`
  再 `cmake --install ... --config Debug`。
- smoke（Debug，`AGENTXX_CTX_POINTS=ctx12K,cum250000`、`COMPACT_AT=16K`、`LOOP_STEPS=3`）：
  - 每条 user 消息 3 次工具调用 + 1 次最终回复；
  - 步数、user 消息数、mock 工具调用数对得上；每步 4 KB 输出；
  - 步后 token 增长 ~1,050（4 KB/4 + 工具结果 + 估算器开销）；
  - 压缩后再跑仍正常（压缩后最后一条是 assistant）。
  - 至少跑 `stdio_channel_server`、`only_server`、`ffi` 三种形态。
- `agentxx_test boundaries`（用词规则 15、BENCH_FFI_RESOLVE 规则 19）。
- 更新任务记录，按块提交（基准代码与文档分开）。

## 6. 风险

- "步"的判据是 `totalTokens` 变化：若压缩/子代理也改 `totalTokens` 会多计步；已确认压缩路径不改它，
  实测时再看。
- 压缩后的最后一条是 assistant：mock 只在探针 user 消息上重置步计数，其它 role 都当继续。
- 一步的时长（4 KB / 48 帧 × 7 ms + 处理）在 Debug 下约 1.5~3 s（随上下文涨），单步超时
  `STEP_TIMEOUT_MS=180000` 足够。
- 打开 `send_thinking` 后请求体会带 `reasoning_content`，`prompt_tokens`（body/4）与估算器都会
  包含思考；若 provider 对 chat completions 加 `include` 参数只影响 Responses API（`openai_provider.cpp:841`），
  不影响 mock。

## 7. 实施中发现的偏差

- **工具不能每次都相同**：主程序对"同一工具 + 相同参数连续调用"达到
  `toolcallRepeatCheckThreshold`（默认 5 次）会在 ToolcallWrapNode 里 `requestInterrupt`
  发起询问（`toolcall.cpp:519` 起），基准里没人应答，第 6 次调用就停住（实测 tools 节点挂到
  单步超时 180 s）。改为两个无副作用的工具按步序号奇偶轮流：`agentxx_get_current_datetime`
  （`{}`）与 `agentxx_filesystem_list`（`{"path":"."}`）。
- **压缩后紧接着的请求**：压缩写完的上下文末条是 assistant，`ModelCallWrapNode::repairMessages`
  会在其后补一条 user `[Please continue]`（`modelcall.cpp:846` 附近）。mock 只按"含 `CTX-PROBE-`
  的 user 消息"重置步序号，`[Please continue]` 走继续分支。
- **预热问候**：`hello` 精确匹配才算预热（原先按"不含 RES-BENCH"判断，会把 `[Please continue]`
  当成问候）。
- **压缩会被算作一步**：压缩请求更新累计用量后也会带来一次 `totalTokens` 变化，驱动多记 1 步。
  默认 500K 阈值下约每 450 步一次，不改判据，已记在 work.md。
- **smoke 参数**：`COMPACT_AT=16K` 太小（prompt 含 system 14.5K 字符 + 工具声明 24.4K 字符
  ≈ 15~16K token），每步都会压缩；smoke 用 24K / 32K。
