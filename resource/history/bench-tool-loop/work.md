# 实施记录

## 进度
- [x] 1. 任务记录（index / plan / work）
- [x] 2. mock：tool 循环 + 4 KB 输出分配 + 流式
- [x] 3. 观测与驱动：按步采样（usageSteps / waitStep / CtxOptions）
- [x] 4. 三个形态文件：waitStep 与 sendThinking
- [x] 5. 文档 benchmark.md §1
- [x] 6. 构建 + smoke 验证
- [x] 7. 提交

## 1. 任务记录（2027-01-02）
- 新建 `resource/history/bench-tool-loop/{index,plan,work}.md`。

## 2. mock LLM（`agent/benchmark/bench_resource_util.h`）
- `MockLlmOptions` 加 `loopSteps`（0 = 旧行为）；`MockLlmServer` 加 `toolCalls` 计数
  （move 构造与赋值一起搬）。
- 新增 `fillMockText(bytes, unit)` 与 `kThinkUnit` / `kContentUnit`；删掉旧的 `longReply` 文本构造。
- `LongReply` handler 重写：
  - 压缩 marker 的 user → `compactReply`（不变，计入 `compact` 计数）。
  - `hello` → 短问候，不计入步序号。
  - 含 `CTX-PROBE-` 的 user → 步序号重置为 1；其它请求（tool 结果、压缩后的
    `[Please describe previous conversation]` / `[Please continue]`）→ 步序号继续加 1。
  - 步 1..`loopSteps` 返回工具调用，之后一步返回最终文本回复（`finish_reason = stop`）。
  - 每步 4 KB：扣掉工具调用（id + 名称 + arguments）后，思考 = 余量 × 9 / 10、正文 = 余数；
    思考写 `reasoning_content`、正文写 `content`；`completion_tokens` 按（思考 + 正文 + 工具调用）/ 4。
  - 流式：role 帧 → 思考/正文帧（有工具调用时文本帧 = `streamChunks - 1`，工具调用另占 1 帧）→
    finish 帧 → usage 帧 → `[DONE]`；非流式回复带 `reasoning_content` 与 `tool_calls`。
- **工具轮流调用**：`agentxx_get_current_datetime`（`{}`）与 `agentxx_filesystem_list`
  （`{"path":"."}`）按步序号奇偶轮换。原因：主程序对"同一工具 + 相同参数连续调用"达到
  `toolcallRepeatCheckThreshold`（默认 5 次）会发起询问（`NodeInterrupt`），基准里没人应答，
  第 6 步就停在那里（smoke 里实测到 tools 节点挂住 180 s 后超时）。

## 3. 观测与驱动（`bench_resource_ctx.h` / `.cpp`）
- `CtxOptions`：`chunkDelayMs=7`、`replyBytes=4096`、新 `loopSteps=500`；
  `maxRounds`→`maxSteps`（`MAX_STEPS`）、`roundTimeoutMs`→`stepTimeoutMs`（`STEP_TIMEOUT_MS`）。
  环境变量加 `LOOP_STEPS`，旧的两个名字不再读。
- `CtxObservationSnapshot` 加 `usageSteps`；`noteWireMessage` 在 `totalTokens` 变化时 `++usageSteps`。
- `CtxShape`：`waitTurn` → `CtxStepWait waitStep(opts)`（`{ok, stepDone, turnEnded}`），
  加 `mockToolCount()`。
- `CtxDriver`：`needUser` 控制发新 user 消息；每步 `waitStep` → `++step_` → 读统计 → 按档位采样；
  `userTurns_` 单独记 user 消息条数；`avgRoundMs` → `avgStepMs`；进度与汇总文字改"步"。

## 4. 三个形态文件
- `bench_resource_ctx_local.cpp`：
  - `ChannelCtxShape`：open 传 `.loopSteps`，`mc.sendThinking = true`；warmup 用 `stepTimeoutMs`；
    `sendTurn` 记 `stepBase_` / `turnBase_` / `deltaBase_`；`waitStep` 轮询（2 ms）等
    `usageSteps > stepBase_` 或 `turnResults > turnBase_`，命中时更新三个基线；`deltaBase_`
    没涨时打告警；加 `mockToolCount()`。
  - `FfiEvents`：加 `usageSteps` 与 `lastStepTotal`（都在 mutex 内）；`waitStep(stepBase, turnBase,
    timeout, stepDone, turnEnded)` 命中时直接更新引用基线；`Snapshot` 带 `usageSteps`。
  - `FfiCtxShape`：`.loopSteps` + `modelJson["sendThinking"] = true`；warmup 与 `waitStep` 同理。
- `bench_resource_ctx_ws.cpp`：
  - `waitCtxRound` → `waitCtxStep(..., stepBase, turnBase, deltaBase, timeoutMs)`。
  - `WsCtxShape` / `OnlyServerShape`：`.loopSteps`、open 记基线、`waitStep`、`mockToolCount()`。
  - `buildCtxServerYaml` 的模型条目加 `send_thinking: true`（yaml 键名见
    `config_map.h:116` 的 `kModelSendThinking`）。

## 5. 文档（`docs/zh-cn/design/benchmark.md`）
- §1 统一标准：加工具循环（500 次工具调用 + 第 501 步最终回复）、4 KB 输出与 9 : 1 分配、
  48 帧 × 7 ms（约 3,000 tps）；写明工具循环内活上下文从第 2 步起取 API `total_tokens`
  （比旧单步轮次高约 9~10K token）。
- 环境变量表：`CHUNK_DELAY_MS=7`、`REPLY_BYTES=4096`、加 `LOOP_STEPS=500`、
  `MAX_STEPS` / `STEP_TIMEOUT_MS`；快速验证示例补 `LOOP_STEPS=3`。
- 采样规则：区间耗时改"每步"；跑满 2G 的步数与耗时估算跟着改。
- mock LLM 说明：压缩 / warmup / 探针消息重置步序号 / 工具轮流 / 4 KB 分配 / `send_thinking`。
- `docs/en` 没有对应 benchmark 文档，只 `docs/en/README.md` 里的旧场景名（历史内容，未改）。

## 6. 验证（Windows Debug 构建：ASan + verify runtime checks 开）

构建与安装：

```
cmake --build agent/build/windows-debug/agentxx_benchmark_repo-prefix/src/agentxx_benchmark_repo-build --config Debug --parallel 12
cmake --install agent/build/windows-debug/agentxx_benchmark_repo-prefix/src/agentxx_benchmark_repo-build --config Debug
```

smoke 结果（日志在会话 temp 目录的 `smoke/` 下）：

| 形态 | 参数 | 结果 |
|---|---|---|
| `resource_stdio_channel_server` | `POINTS=ctx12K,cum250000 COMPACT_AT=32K LOOP_STEPS=3` | 27 s; 11 步 / 3 条 user 消息; mock 普通响应 13 / 工具调用 9; 每步均 1475~1560 ms |
| `resource_stdio_channel_server` | `POINTS=ctx12K,cum500000 COMPACT_AT=24K LOOP_STEPS=10` | 55 s; 23 步 / 2 条 user 消息; 压缩 2 次, 压缩后循环继续; 每步均 1549~2020 ms |
| `resource_only_server` | `ctx12K,cum250000 COMPACT_AT=32K LOOP_STEPS=3` | 28 s; 11 步 / 3 条 user 消息; 工具调用 9 |
| `resource_ffi` | 同上 | 29 s; 10 步 / 3 条 user 消息; 工具调用 9 |
| `resource_stdio_ws_server` | 同上 | 56 s; 11 步 / 3 条 user 消息; 工具调用 9 |
| `resource_tui_channel_server` | 同上 | 30 s; 11 步 / 3 条 user 消息; 工具调用 9 |

- 每步 token 增长：第 1 步活上下文 5,725（本地估算），第 2 步 16,402（API `total_tokens`，含
  system + 工具声明），之后每步 +1,104 左右（4 KB 输出 ≈ 1,029 token + 工具结果 + 参数）。
- 4 KB 分配验证：请求前缀里 assistant 消息是 `406+3649`（正文 + 思考），工具结果 121 / 124 字节
  （两个工具交替，两种结果都出现过）。
- 压缩路径：`COMPACT_AT=24K` 下压缩 2 次，压缩后上下文是 `[system, 摘要 user/assistant,
  [Please continue]]`，mock 继续按步序号推进，采样与循环都没中断。
- 压缩时上下文统计事件会让驱动多记 1 步（该次 23 步 vs mock 循环响应 22 次 + 1 次尾部在途请求）；
  默认 500K 压缩阈值约每 450 步一次，占比 < 1%，不改判据。
- `agentxx_test boundaries`：规则 15（用词）与规则 19 通过；唯一失败是规则 18
  （`lib/include/agentxx/middlewares/permission*.h` 引用 `base`），来自别人未提交的改动，与本次无关。

## 7. 提交
- 代码：`基准: 长上下文长文场景改为 assistant-tool 循环`（`agent/benchmark` 5 个文件）。
- 文档：`文档: 长上下文基准标准改为工具循环与 4 KB 输出`（`docs/zh-cn/design/benchmark.md`）。
- 任务记录：`记录: 长上下文基准工具循环任务`（`resource/history/bench-tool-loop/`）。
- 未纳入：工作区里别人未提交的 `docs/README.md`、`resource/history/*/index.md` 批量改动与
  `agent/third_party/*` 子模块状态。

## 8. 剩余事项
- 按新标准跑一次完整档位（8 档）的数据还没跑；由于每步都带 4 KB 思考且工具循环相连，
  与旧数据不可直接比较。
