# 计划：真实轮次长上下文基准改造

## 1. 背景

旧的资源基准有两类上下文测试，口径已经不适合现在的需求：

- `resource_tui_longctx` / `resource_server_longctx`：7 个采样点，token 档用真实轮次推活上下文，另外 5 档按**累计内容字节**计，靠注入展示历史（`seedHistory`）冲到 20M~2G 字节。注入的历史不进 LLM 上下文，只是内存里的展示记录，和"真实聊到 2G"不是一回事。
- 旧场景 `resource_stdio` / `resource_ffi` / `resource_real_tui` / `resource_server_only` / `resource_real_tui_child` 里的 `ctx100k` / `ctx200k` / `ctxScaled1` / `ctxScaled2` 采样点，也是直接往会话里注入消息。

这次统一换成"真实流程"的口径：

- 5 档**累计 token 消耗量**：20M / 100M / 200M / 1G / 2G，取 `Session::contextStats->usage.totalTokens`（模型调用回报的 prompt + completion 累计，随压缩一起累计，只增不减）。
- 3 档**活上下文长度**：100K / 200K / 400K，取 `contextStats->contextTokens`。
- 每一轮都走完整流程：用户输入 → LLM 流式请求（48 帧 SSE、1 ms 间隔）→ 流式渲染（TUI 渲染帧 / stdio 逐字输出）→ 消息写入会话库 → 事件回传 → 轮次终态。
- 统一标准沿用旧长上下文测试的默认值：压缩触发点 500K token（模型上限 682,666）、单条输入 8 KB、回复 600 B、一次一轮。

模块换成六个真实运行形态：

| 模块 | 形态 |
|---|---|
| `resource_tui_channel_server` | TUI 客户端 + 进程内 Channel + agent/server，同进程（本地 `agentxx tui`） |
| `resource_tui_ws_server` | TUI 客户端 + WebSocket + 真实 `agentxx server` 子进程（`agentxx tui --agent`） |
| `resource_only_server` | 只有真实 `agentxx server` 子进程，客户端只是协议端点 |
| `resource_stdio_channel_server` | stdio 客户端 + 进程内 Channel + agent/server，同进程（本地 `agentxx stdio`） |
| `resource_stdio_ws_server` | stdio 客户端 + WebSocket + 真实 `agentxx server` 子进程（`agentxx stdio --agent`） |
| `resource_ffi` | 嵌入 `libagentxx_shared`，C ABI 驱动 |

## 2. 现状调查

### 2.1 基准程序入口与注册

- `agent/benchmark/benchmark_main.cpp`：`modules` 表手工登记微基准与 `resource`；随后遍历
  `agentxx::bench::resourceScenes()` 把每个资源场景追加成子模块（`isSubResource = true`）。
  `resource` 聚合运行时跳过子模块，只跑非子模块（即 `benchResourceAll`）。
- `agent/benchmark/bench_resource.h`：声明各资源场景入口与 `ResourceSceneEntry` /
  `resourceScenes()`；`ResourceSceneEntry` 只有 `name/description/run/aggregate` 四个字段。
- `agent/benchmark/bench_resource.cpp`：
  - `resourceScenes()`（约 1743 行起）列出 8 个场景：stdio、ffi、real_tui、server_only、
    real_tui_child、plugin_attrib、tui_longctx(false)、server_longctx(false)。
  - `benchResourceAll`：把 `aggregate == true` 的场景逐个放进子进程执行
    （`AGENTXX_BENCH_CHILD=1`、`AGENTXX_BENCH_OUTPUT_DIR=<场景目录>`、
    `AGENTXX_BENCH_CHILD_NAME=report_<场景名>`），父进程用
    `BenchReporter::mergeResourceResultsFromFile` 合并 `report_<场景名>.json`；
    子进程超时由 `AGENTXX_BENCH_CHILD_TIMEOUT_MS` 控制，默认 30 分钟；
    `AGENTXX_BENCH_NO_ISOLATE=1` 可退回同进程顺序跑。
  - `benchResourceStdio`（123 行起）：进程内 `StdIOClientAgentIO` + `LocalHostRuntime`
    （Channel）+ `CodeAgent`；采样点 `startup` / `ctx100k` / `ctx200k`（注入固定组消息）/
    `rounds<N>x<bytes>`（真实逐轮往返）。
  - `FfiBenchLib` / `FfiBenchEvents` / `FfiBenchHandle`（606~1168 行）：dlopen
    `libagentxx_shared`、解析导出符号、C 回调计数（READY / RESULT / SYNC / DELTA /
    TURN_END / STOPPED）、`callOp` / `waitTurnEnd`。
  - `benchResourceFfi`（1169 行起）：FFI 驱动 agent，采样 `startup` / `ctx100k` /
    `ctx200k`（真实轮次 60 轮递进）+ `call_throughput` + 事件合批 + 尾窗同步子场景。
- `agent/benchmark/bench_resource_real.cpp`（约 3056 行）：
  - 公共辅助：`ThreadExitGuard`、`StdoutCapture`（重定向 fd 1，TUI 绘制与 stdio 输出用）、
    `FrameMeasure` / `measureTuiFrames` / `waitTuiFramesSettled` / `waitTuiFrames`、
    `filterNoisyModules`、`HeadlessWsDriver` / `startHeadlessWsClient` /
    `stopHeadlessWsClient`（不启动 FTXUI 的 `TUIClientAgentIO` + `WsAgentIOTransport`）、
    `CountingTransport`（传输计数代理）、`trackerDumpAndAttach`。
  - 场景：`benchResourceRealTui`（同进程 TUI + Channel + server）、`benchResourceServerOnly`
    （真实 `agentxx` server 子进程 + bench 内 headless WS 客户端）、`benchResourceRealTuiChild`
    （PTY 驱动 TUI 子进程 + server 子进程）、`benchResourcePluginAttrib`（逐插件加载/卸载）。
  - 旧长上下文：`parseSizePoints` / `sizePointName` / `CtxPoint` / `ctxPointName` /
    `parseCtxPoints`（`tok` 前缀按活上下文 token，其余按累计内容字节）、
    `collectLogicalForLongCtx`、`LongCtxOptions` / `parseLongCtxOptions`（环境变量前缀
    `AGENTXX_TUI_CONTEXT_*` / `AGENTXX_SRV_CONTEXT_*`）、`fmtSize`、
    `LongCtxSession`（`initAgent` / `initClient` / `initRuntime` / `readSession` /
    `fillSessionDetail` / `readLiveTokens` / `waitTurnActive` / `waitBurstIdle` / `sendProbe` /
    `sendBurst` / `seedHistory` / `resyncClient` / `sendWarmupTurn` / `close`）、
    `LongCtxDriver`（`prepare` / `drive` / `driveTokenPoint` / `driveBytePoint` /
    `driveOneBurst` / `takeSample` / `compactHeapAtEnd` / `printSummary`）、
    `runLongCtxScenarioImpl` / `runLongCtxScenario`、`benchResourceTuiLongCtx` /
    `benchResourceServerLongCtx`。
- `agent/benchmark/bench_resource_util.h`：
  - mock LLM：`MockLlmMode::{AgentToolScript,LongReply}`、`MockLlmOptions`（`streamChunks` /
    `replyBytes` / `chunkDelayMs`）、`startMockLlmServer`（HTTP SSE，长文模式按
    `req.body().size()/4` 回 `prompt_tokens`、`content.size()/4` 回 `completion_tokens`，
    `turnCount` / `compactCount` 计数；压缩请求按最后一条 user 消息里的固定标记识别）。
  - `RealRunConfigOptions` / `buildAgentYamlConfig` / `buildClientYamlConfig`（真实进程 yaml，
    列表段是新结构）、`getBench5PluginNames` / `bench5PluginConfigs` / `resolveBenchPluginDir`、
    `findAgentxxExePath` / `findSharedLibPath`、`spawnChildProcess` / `waitChildProcess` /
    `stopChildProcess` / `waitForTcpPort` / `findFreeTcpPort` / `createBenchTempDir`。
  - 旧场景专用（清理后应删除）：`FixedGroup` / `makeFixedGroup` / `getFixedToolResultPayload` /
    `CalibratedCounts` / `computeCalibratedCounts`。
  - `fillResourceMemDetail(res, pid, includeModules, includeTrim)`（支持别的进程 pid）、
    `countLlmTokens`（用 `SummarizationMiddlewareHandle::countTokens` 估算）。
- `agent/benchmark/bench_mem_logical.h`：`collectAgentLogicalMem`（要在 agent io 线程调用，
  `AgentLogicalOptions{includeToolSchema, sessionIds}`）、`collectTuiLogicalMem`（TUI 快照）、
  `collectStoreLogicalMem(dataDir, sessionId)`（扫描 `dataDir/sqlite/sessions/<sessionId>` 与
  `global.db`、codegraph）、`estimateViewMessageBytes`。
- `agent/benchmark/bench_resource_util.h` / `bench_mem_probe.h`：`MemPhaseTracker(pid, side)`
  （`mark` / `printTable` / `samples`）、`CpuWindowDetail`（`cpuBeginDetail(pid)` /
  `cpuEndDetailByWindow`）、`fillResourceMemDetail`。
- `agent/benchmark/bench_report.h/.cpp`：`ResourceResult` 以 `mode|side|point` 为键；
  `attachPhases(mode, side, phases)` 挂到同 mode+side 的第一条结果；JSON 写出与
  `parseResourceResultsFromJson` 解析要成对改；`buildMarkdown` 的总览表固定列含
  `tokens` / `view/llm` / 备注。

### 2.2 被测量的产品行为

- 上下文统计（`agent/lib/src/middlewares/summarization.cpp` `onModelcallRunFunc`）：
  - `apiTokenUsage = graphDataKey_LLMTokenUsage`（`nodes/modelcall.cpp:396` 每次模型回复后写入
    `completion.usage.total_tokens`）；`tokenUsage = apiTokenUsage > 0 ? apiTokenUsage :
    countTokensViaPoint(...)`；写 `contextStats->contextTokens = tokenUsage`、
    `maxContextTokens = modelContextMaxToken`。
  - 压缩条件 `tokenUsage >= modelContextMaxToken * 0.75`；`runCompaction` 完成后把
    `contextTokens` 改成压缩后的 `newTokens`。
  - 因为 `apiTokenUsage` 是"上一次模型回复的 total_tokens"，`contextTokens` 比当前实际上下文
    落后一条用户消息（约 2.2K token）；默认档位 100K/200K/400K 与 512K 触发点之间留有空隙。
- 累计用量（`nodes/modelcall.cpp` `recordUsage`，约 324~332 行）：每次模型调用成功即
  `contextStats->usage.totalTokens += rec.totalTokens`（子代理与压缩的用量经
  `usageAccountSessions` 记到父会话）。mock 回报的 prompt+completion 与它同源。
- 轮次终态（`agent/lib/src/agent/io/session_endpoint.cpp`）：`publishFromSession(WireTurnResult)`
  之后紧跟 `sendContextStats()`，客户端会先后收到 `WireTurnResult` 与 `WireContextStats`
  （`wire_protocol.cpp` `toJson(WireContextStats)`：`contextTokens` / `maxContextTokens` /
  `tps` / `promptTokens` / `completionTokens` / `totalTokens` / `cachedPromptTokens`）。
- 客户端：
  - `TUIClientAgentIO`（`agent/client/include/agentxx-client/io/tui/agent_tui.h`）：`start()` /
    `stop()` 启动 FTXUI 界面线程；`frameStats()` / `resetFrameStats()`；`sharedState().
    readSnapshot()` 里有 `contextTokens`、`sessionTotalTokens`、`messages()`；`onHelloAck` /
    `onServerReady` / `setConnState` / `sendUserInput` 继承自 `ClientAgentIOBase`。
  - `StdIOClientAgentIO`：`sendUserInput` 走基类发 `WireUserInput`；`onDelta` 把流式文本写到
    `std::cout`（长跑必须重定向 fd 1）；`hasPendingTurns()` 等 `TurnEnd`。
  - `LocalHostRuntime`（`agent/lib/src/agent/local_host_runtime.cpp`）：`create(agent, clientIO,
    cfg)` 时建 Channel 传输对并 `clientIO->setTransport(client)`；`start()` 起接收循环、发
    hello + session_focus、`runMain` 里加载插件、init agent、attachRoot、把服务端传输交给
    `HostEndpoint::serveTransport`、就绪回调后启动控制面。构造后、`start()` 前包一层
    `CountingTransport` 已被旧长上下文验证可行。
  - `WsAgentIOTransport` 客户端模式：`connect(WireHello{token, protocolVersion, ...})`，
    之后 `io->runTransportLoop()` 从 transport 收包分发。
  - `agentxx server`（`agent/client/main.cpp` `runServerMode`）：`CodeAgent` → `AgentHost::create`
    → `host->loadPluginsAsync()` → `agent->init()` → `host->attachRoot(agent)` →
    `ControlPlane::create(host, cfg{host, port, password, mode="server"})` → `start()`；
    `/agent` WS 路由由控制面的 HTTP 服务提供（`agentxx/control/agent_ws.h`），
    地址 `ws://127.0.0.1:<port>/agent`；`--password`（旧名 `--token`）给握手口令。
- FFI（`agent/lib/src/ffi/`）：
  - `agentxx_ffi_create(cfgJson, modelJson, callbacks, log)`：`cfgJson` 支持 `dataDir` /
    `workDir` / `permissionMode` / `enableSessionStore` / `enableSubagent` / `enableWorktree` /
    `plugins[]`；`modelJson` 支持 `modelContextMaxToken`。
  - 事件：READY（带 `sessionId`）、RESULT、DELTA / DELTA_TEXT_BATCH、SYNC、TURN_END、
    CONTEXT_STATISTICS（wire context_stats JSON，`contextTokens/maxContextTokens/tps/
    promptTokens/completionTokens/totalTokens/cachedPromptTokens`）、STOPPED。
  - op：`input.send {text}`、`context.get`（返回当前 LLM 上下文消息 JSON）、`model.list` 等。

## 3. 方案

### 3.1 统一的档位与选项（新公共文件）

新增 `agent/benchmark/bench_resource_ctx.h`（声明）与 `bench_resource_ctx.cpp`（实现）：

- `CtxPointKind { Context, Cumulative }`，`CtxPoint { name, kind, value }`。
- 环境变量统一用前缀 `AGENTXX_CTX_`（六个模块共用一套）：
  - `POINTS`：默认 `ctx100K,ctx200K,ctx400K,cum20M,cum100M,cum200M,cum1G,cum2G`；
    `ctx` 前缀 = 活上下文 token 目标，`cum` 前缀 = 累计 token 消耗目标，K/M/G 按 1024 进制。
    报告里的名字小写：`ctx100k`、`ctx200k`、`ctx400k`、`cum20m`、`cum100m`、`cum200m`、
    `cum1g`、`cum2g`。
  - `MSG_BYTES` 8192、`INPUTS_PER_TURN` 1、`REPLY_BYTES` 600、`STREAM_CHUNKS` 48、
    `CHUNK_DELAY_MS` 1、`COMPACT_AT` 500K（模型上限 = ×4/3 = 682,666，`MODEL_MAX` 可覆盖）、
    `PLUGINS` 1、`SESSION_STORE` 1、`MAX_ROUNDS` 30000、`ROUND_TIMEOUT_MS` 180000、
    `HEAP_BLOCKS` 0、`HEAP_COMPACT` 0。
  - 去掉旧的 `MODE` / `REAL_BYTES` / `RESYNC`（没有注入历史了）。
- `CtxObservation` + `CtxObservingTransport`：包装 `AgentIOTransportBase`，在 `recv()` 里看
  `WireMessage`：统计 `WireTurnResult` 次数、最近一条 `WireContextStats`（contextTokens /
  maxContextTokens / totalTokens）与序号、`WireDelta` 次数与文本字节；同时统计 send/recv 次数。
- `CtxStats`：活上下文、累计消耗、展示窗口与 LLM 上下文字节（有则填）、TUI 帧数/渲染耗时、
  压缩计数等。
- `CtxShape` 接口：`mode()`、`open(opts)`、`warmup(opts)`、`sendTurn(opts, index)`、
  `waitTurn(opts, index)`、`readStats()`、`sides()`（side + pid 列表）、
  `logicalRows(side)`、`storeDataDir()` / `storeSessionId()`、`agentPluginCount()` /
  `clientPluginCount()` / `hasTui()`、`phaseTracker(side)`、`extraNote()`、`close()`。
- `CtxDriver`：`prepare()`（预热轮 + 每轮 token 估算与配置打印）、`drive()`（逐轮驱动 +
  两类阈值各自按到达顺序采样）、`printSummary()`（分阶段表 + 采样汇总表，挂 phases）。
  - 采样点到达规则：每轮结束后同时检查 `ctxPoints[next]` 与 `cumPoints[next]`，达标就采样，
    先到先采；允许同轮采多个（阈值接近时）。
  - 采样时对每个被测量的 side 各产出一条 `ResourceResult`：`fillResourceMemDetail(pid)`、
    该 side 的 CPU 窗口（`cpuBeginDetail(pid)` 起，采样时 `cpuEndDetailByWindow` 取差值并重置）、
    `logicalRows(side)`、`tokens = 累计消耗`、`contextTokens = 活上下文`、TUI 侧填 `frames` /
    `frameAvgMs`、`note` 里写轮数、累计、活上下文、压缩、展示窗口、会话库磁盘、区间每轮均耗时等。
- 新增 `ResourceResult::contextTokens` 字段：`bench_util.h`、`bench_report.cpp` 的 JSON 写出与
  解析、Markdown 总览表都要成对更新。
- 公共辅助从 `bench_resource_real.cpp` 搬过来：`ThreadExitGuard`、`StdoutCapture`、
  `waitTuiFrames` / `waitTuiFramesSettled`、`fmtSize`、`fmtTokens`、`collectLogicalForCtx`。

### 3.2 六个模块

新增 `agent/benchmark/bench_resource_ctx_local.cpp`（进程内三形态）与
`bench_resource_ctx_ws.cpp`（跨进程三形态）。

1. `resource_tui_channel_server`（mode `tui_channel_server`，side `self`）
   - `CodeAgent` + `AgentHost` + `LocalHostRuntime`（Channel）+ 已 `start()` 的
     `TUIClientAgentIO`（FTXUI 界面线程，`StdoutCapture` 丢弃绘制输出）+ 客户端插件管理器。
   - 用 `agentConfig` 把 `modelContextMaxToken = modelMax`、5 个代理侧插件、会话库打开、
     `userInputSummaryLimitLength = 0`（避免单条超长被卸载）。
   - 包一层 `CtxObservingTransport` 在 `tui_->transport()` 上，再 `runtime_->start()`。
   - 驱动：`tui_->sendUserInput(sessionId, probe)`；等待用 agent 会话状态
     （`readSession` / `waitBurstIdle` 的判断：idle、轮次终态增加、队列与待注入为空）。
   - 采样：会话 `contextTokens` / `usage.totalTokens` / 展示窗口 / LLM 上下文文本字节；
     TUI 快照（客户端消息数、字节、帧统计）；`collectAgentLogicalMem` + `collectTuiLogicalMem`
     + `collectStoreLogicalMem`。
2. `resource_stdio_channel_server`（mode `stdio_channel_server`，side `self`）
   - `StdIOClientAgentIO` + `LocalHostRuntime` + `CodeAgent`（与旧 `resource_stdio` 相同的装配，
     去掉注入采样点）。长跑期间 `StdoutCapture` 丢弃 stdio 的逐字输出。
   - 驱动、等待与采样同 1（无 TUI 快照与帧）。
3. `resource_ffi`（mode `ffi`，side `self`）
   - 复用旧 FFI 辅助（`FfiBenchLib` / `FfiBenchEvents` / `FfiBenchHandle`）并扩事件记录：
     READY 里的 `sessionId`、CONTEXT_STATISTICS 的字段与序号、DELTA 计数。
   - mock 用 `LongReply` + 统一的 chunks/delay/reply；`modelContextMaxToken = modelMax`；
     `enableSessionStore = opts.useStore`、`dataDir` 指向临时目录。
   - 驱动：`input.send {text}` → 等 TURN_END 超过基线且 CONTEXT_STATISTICS 序号增加。
   - 采样：自身进程内存 + `collectStoreLogicalMem(dataDir, sessionId)`；
     `context.get` 取 LLM 上下文 JSON 大小填 `llmCount` / `llmBytes`（内存采样之后调用）。
4. `resource_tui_ws_server`（mode `tui_ws_server`，sides `client` + `server`）
   - 基准进程：mock LLM + `TUIClientAgentIO`（`start()`，界面线程渲染，stdout 捕获）+ 客户端
     插件 + `CtxObservingTransport` + `WsAgentIOTransport`（`connect(hello)` 后
     `requestSessionFocus(sessionId, 100, "en")`、`onServerReady()`、`runTransportLoop()`）。
   - 子进程：`agentxx server --config server.yaml --host 127.0.0.1 --port <空闲端口> --password <token>`，
     `server.yaml` 由 `buildAgentYamlConfig` 生成（model 上限 = modelMax、5 插件、会话库随
     `data_dir` 打开），输出重定向到临时日志；等 TCP 端口监听后连接。
   - 驱动：`io->sendUserInput(sessionId, probe)`；等 observer 的 `turnResults` 增加且
     contextStats 序号增加。
   - 采样：client 侧 = 本进程（内存 + TUI 快照/帧 + TUI 逻辑内存 + CPU）；server 侧 =
     子进程 pid（内存/模块分解/CPU）+ 会话库磁盘行（`collectStoreLogicalMem(serverDataDir, sessionId)`）。
5. `resource_stdio_ws_server`（mode `stdio_ws_server`，sides `client` + `server`）
   - 同 4，客户端换成 `StdIOClientAgentIO`（`StdoutCapture` 丢弃逐字输出），无 TUI 帧与快照。
6. `resource_only_server`（mode `only_server`，side `server`）
   - 同 4 的子进程部分；驱动端是 bench 进程内的 headless `TUIClientAgentIO`（不 `start()`、
     不加载客户端插件）+ `CtxObservingTransport` + `WsAgentIOTransport`。只采 server 侧。

### 3.3 清理

- 删除 `bench_resource_real.cpp`（旧场景、旧长上下文、搬走的辅助）。
- `bench_resource.cpp` 只留 `resourceScenes()`（新六项）与 `benchResourceAll`（子进程聚合，
  每个场景按条目给更长的默认超时）；旧 `benchResourceStdio` / `benchResourceFfi` 与
  `prepare5Plugins` 删掉，FFI 辅助搬到 `bench_resource_ctx_local.cpp`。
- `bench_resource_util.h` 删除旧注入专用辅助：`FixedGroup` / `makeFixedGroup` /
  `getFixedToolResultPayload` / `CalibratedCounts` / `computeCalibratedCounts`。
- `benchmark_main.cpp`：`resource` 模块描述更新；其余不动（子模块仍由 `resourceScenes()` 生成）。
- `docs/zh-cn/design/benchmark.md` §1 场景清单与模块说明更新；英文对应文档同步。

### 3.4 实施顺序

1. 建任务记录（index / plan / work）。
2. 公共驱动：`bench_resource_ctx.h/.cpp` + 报告 `contextTokens` 字段。
3. 进程内三个形态：`bench_resource_ctx_local.cpp`。
4. 跨进程三个形态：`bench_resource_ctx_ws.cpp`（含子进程 server 的启动/停止封装）。
5. 注册表切换 + 删除旧场景与旧长上下文 + 清理 util。
6. 编译、快速验证（小档位 + 小压缩点跑到每个模块）、`agentxx_test boundaries`。
7. 文档更新（benchmark.md 中英文）+ 回填 work.md / index.md。

## 4. 边界与兼容

- 删除模块：`resource_stdio`、`resource_ffi`、`resource_real_tui`、`resource_server_only`、
  `resource_real_tui_child`、`resource_plugin_attrib`、`resource_tui_longctx`、
  `resource_server_longctx`；新模块名见上。
- 环境变量：旧的 `AGENTXX_TUI_CONTEXT_*` / `AGENTXX_SRV_CONTEXT_*` 不再读取，统一 `AGENTXX_CTX_*`。
- 报告：新的 `cum*` 点按 token 计；`ctx*` 点仍是活上下文 token；`tokens` 字段改为累计消耗
  token，新增 `contextTokens` 字段。旧 baseline 里字节档的 key（`ctx20mb` 等）不会命中新点。
- `resource` 聚合仍把六个场景放子进程跑（每个场景超时放宽到 8 小时，`AGENTXX_BENCH_CHILD_TIMEOUT_MS`
  仍可覆盖）；完整跑六个模块耗时很长，文档要写明按需用 `AGENTXX_CTX_POINTS` 选档。

## 5. 验证

- 构建：`cmake --build agent/build/windows-debug/agentxx_benchmark_repo-prefix/src/agentxx_benchmark_repo-build --config Debug`
  后 `cmake --install ... --config Debug`（Windows debug，配置已存在）。
- 快速验证：每个模块用 `AGENTXX_CTX_POINTS=ctx6K,cum100000`（或更小）与
  `AGENTXX_CTX_COMPACT_AT=16K`（触发一次压缩）跑通：确认流式 delta 数 > 0、轮次终态到达、
  采样点产出、内存/逻辑行写入报告、退出码 0、无残留子进程与临时目录。
- 回归：`agentxx_test boundaries`（用词与分层检查）；`agentxx_benchmark --list` 清单正确。
- 文档：benchmark.md 中文与英文同步。

## 6. 风险

- 单模块默认 8 档全跑耗时约数小时（约 7~8 千轮），主要在真实轮次本身；快验只跑小档位。
- TUI 形态的 `StdoutCapture` 不能跨越子进程启动：ws 形态先 spawn server 子进程、连接成功后再
  对本地 TUI 起捕获；stdio 形态捕获期间不启动子进程。
- 子进程 server 的清理：退出码、端口、会话库目录都在 `close()` 里清理；异常路径也要走 close。
- `contextTokens` 比实际上下文落后一条消息，属产品现有行为；档位 < 触发点 512K，留有 100K 余量。
- 报告结构改动（新增字段）要同步 JSON 写出、解析与 Markdown，漏一处会导致 baseline 对比缺字段。
