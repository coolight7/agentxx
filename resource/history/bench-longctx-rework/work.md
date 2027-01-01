# 实施记录

## 进度
- [x] 调研现有 benchmark / 旧长上下文 / 相关产品代码，写计划文档
- [x] 公共驱动与报告字段
- [x] 进程内三个形态
- [x] 跨进程三个形态
- [x] 注册表切换与旧场景清理
- [x] 构建与快速验证
- [x] 文档更新

## 第一步：调研与计划
- 读了 `agent/benchmark/*`（benchmark_main / bench_resource / bench_resource_real / bench_resource_util / bench_mem_logical / bench_report / bench_util）与 `docs/zh-cn/design/benchmark.md` 及历史实测。
- 读了产品侧：`agent/lib/src/middlewares/summarization.cpp`、`nodes/modelcall.cpp`、`agent/io/session_endpoint.cpp`、`local_host_runtime.cpp`、`client/main.cpp`（server 模式）、`client/src/mode_runners.cpp`（远程 tui/stdio）、`lib/src/ffi/*`。
- 结论与方案写到 `plan.md`。

## 第二步：公共驱动与报告字段
- `agent/benchmark/bench_util.h`：`ResourceResult` 增 `contextTokens`（活上下文 token）。
- `agent/benchmark/bench_report.cpp`：JSON 读/写与 Markdown 总览表加 "上下文tok" 列。
- 新增 `agent/benchmark/bench_resource_ctx.h` / `.cpp`：
  - 选项与档位：`CtxOptions` / `CtxPoint`（`Context` / `Cumulative`），`parseCtxOptions` 解析 `AGENTXX_CTX_*`
    （`POINTS` 默认 `ctx100K,ctx200K,ctx400K,cum20M,cum100M,cum200M,cum1G,cum2G`，`COMPACT_AT` 默认 512000，
    `MODEL_MAX` 默认 4/3 倍，`STREAM_CHUNKS=48`，`CHUNK_DELAY_MS=1`，`MSG_BYTES=8192`，`REPLY_BYTES=600`，
    另有 `PLUGINS` / `SESSION_STORE` / `HEAP_BLOCKS` / `HEAP_COMPACT` / `MAX_ROUNDS` / `ROUND_TIMEOUT_MS`）。
  - 客户端观测：`CtxObservation` / `CtxObservingTransport`（包在客户端 transport 外，统计 `WireTurnResult`、
    `WireContextStats`、`WireDelta` 条数与字节）。
  - `CtxShape` 形态接口 + `CtxDriver`（预热一轮 → 逐轮 send/wait → 按两类档位升序采样 → 汇总表 + 阶段表挂报告）。
  - `runCtxScene`、`fmtSize`、`fmtTokens`、`ThreadExitGuard`、`StdoutCapture`（fd 1 重定向到 NUL / /dev/null）、
    `waitTuiFrames` / `waitTuiFramesSettled`。

## 第三步：进程内三个形态
- `agent/benchmark/bench_resource_ctx_local.cpp`：
  - `ChannelCtxShape`（`tui_channel_server` / `stdio_channel_server`）：mock LLM（LongReply）→ `CodeAgent` +
    `AgentHost` → `TUIClientAgentIO::start()` 或 `StdIOClientAgentIO` → `LocalHostRuntime::create` (Channel) 后
    客户端一侧再包 `CtxObservingTransport`。`initialSyncTailCount` / `historyTail` TUI 为 100，stdio 为 0。
  - `FfiCtxShape`（`ffi`）：`dlopen` 共享库 + 33 个导出符号白名单，cfg JSON（dataDir/workDir/permissionMode/
    enableSessionStore/plugins）+ model JSON（`modelContextMaxToken`），`input.send` 驱动，事件回调统计
    `TURN_END` / `CONTEXT_STATISTICS` / `DELTA`。
- 场景入口 `benchResourceTuiChannelServer` / `benchResourceStdioChannelServer` / `benchResourceFfi`。

## 第四步：跨进程三个形态
- `agent/benchmark/bench_resource_ctx_ws.cpp`：
  - `buildCtxServerYaml` + `startCtxServer`：生成 yaml（data_dir/work_dir/permission pass/subagent/worktree 关/
    模型 bench-sim 指向本进程 mock LLM/插件列表），`agentxx server --config --host 127.0.0.1 --port --password`
    起子进程，等端口可连；子进程输出写临时目录 `server_stdout.log`。
  - `WsClient` + `startWsClient`：Tui / Stdio / Headless 三种客户端形态；插件管理器（Tui/Stdio 加载
    `bench5PluginConfigs`，Headless 不加载）→ `WsAgentIOTransport`（`maxReconnectAttempts=2`，recvTimeout 60s）→
    包 `CtxObservingTransport` → 握手（能力列表与 `mode_runners.cpp::makeClientHello` 一致）→
    TUI: `onHelloAck` + `onServerReady`，focus(100, "en")，`requestAppendComponentInfo`；
    stdio/Headless: focus(0, "en") 或 (100, "en")，`requestAppendComponentInfo` → `runTransportLoop`。
    从 `WireHelloAck.plugins` 取服务端已加载插件数。
  - `WsCtxShape`（`tui_ws_server` / `stdio_ws_server`，side `client` + `server`）、`OnlyServerShape`
    （`only_server`，side `server`）。TUI / stdio 形态的 stdout 在客户端建立时捕获为丢弃；server 子进程先起后捕获。
  - 跨进程形态下服务端会话对象读不到：`view/llm` 字段保持 0 并在 note 说明；会话库磁盘取 server 数据目录扫描。

## 第五步：注册表切换与旧场景清理
- `agent/benchmark/bench_resource.h` / `.cpp`：只留 `resourceScenes()`（六个新模块，均 `aggregate=true`，
  新字段 `ResourceSceneEntry::timeoutMs` = 8 小时）与 `benchResourceAll`（超时优先级：环境变量 > 场景 > 30 分钟）。
- 删除 `agent/benchmark/bench_resource_real.cpp`（旧真实场景与旧长上下文注入实现）。
- `agent/benchmark/bench_resource.cpp` 删除旧 `benchResourceStdio` / `benchResourceFfi` 及全套 FFI 辅助、`prepare5Plugins`。
- `agent/benchmark/bench_resource_util.h` 删除旧注入辅助：`RealRunConfigOptions` / `resolvePluginPathForYaml` /
  `buildAgentYamlConfig` / `buildClientYamlConfig` / `getFixedToolResultPayload` / `FixedGroup` / `makeFixedGroup` /
  `CalibratedCounts` / `computeCalibratedCounts` / `estimateLlmMessagesBytes` / `benchLoadScale`；
  `createBenchTempDir` 不再写 README.md；小节重新编号（Token 计算 / 内存细项填充 / 插件配置 / 会话 id）。
- `agent/benchmark/bench_mem_logical.h`：`estimateViewMessageBytes` 改为按当前 `ViewMessage::tip->interrupt`
  统计（原来引用的 `ViewMessage::interrupt` 已不存在，旧文件编不过）。
- `agent/benchmark/benchmark_main.cpp`：更新 `resource` 模块描述与 help 里的环境变量说明。

## 第六步：构建与快速验证
- 构建：`cmake --build agent/build/windows-debug/agentxx_benchmark_repo-prefix/src/agentxx_benchmark_repo-build --config Debug --parallel 12`
  + `cmake --install` 到 `agent/build/windows-debug/exec`；`agentxx_benchmark --list` 列出六个新模块。
- 快速验证（Windows Debug，小档位 `AGENTXX_CTX_POINTS=ctx4K,cum20000`、`COMPACT_AT=8K`、`MSG_BYTES=2048`、
  `REPLY_BYTES=200`、`STREAM_CHUNKS=8`）：六个模块都退出码 0，各产出采样行、阶段表、报告；TUI 两形态有真实帧数
  （channel 313 帧 / 平均 12.5 ms 帧，ws 平均 5 ms 帧）；ws 形态两条 side（`client` 与 `server` 子进程），
  `plugins=5/4`（服务端插件数取自握手应答）。
- 压缩路径验证（`resource_only_server`，`COMPACT_AT=16K`、`POINTS=cum1000000`、`MAX_ROUNDS=120`）：
  48 轮达到累计 1,004,714 token，中间压缩 2 次（mock 压缩请求 2 次），压缩后活上下文回到 ~4.8K 后继续采样。
- 长一点的两形态验证（`ctx12K,cum250000` + `COMPACT_AT=16K`）：`tui_channel_server` 与 `only_server` 各 16 轮
  正常采到点并输出汇总。
- 收尾检查：运行后无残留 `agentxx` server 子进程，无残留 `bench_*` 临时目录。

## 与计划的差异
- 新增 `ResourceSceneEntry::timeoutMs`（计划里写"计划 8h，需扩展"）；`AGENTXX_BENCH_CHILD_TIMEOUT_MS` 仍可覆盖。
- 删除了旧注入相关环境变量与 `AGENTXX_BENCH_SCALE` 转发（计划里已列）。
- 修正 `bench_mem_logical.h` 里对已不存在的 `ViewMessage::interrupt` 的引用（计划外，但旧文件已无法编译）。
- WS 形态的服务端 view/llm 计数不采（跨进程），note 里说明。

## 剩余事项
- 六档默认参数下跑满 2G 的实测数据还没有采集（单次数小时，按需在空闲机器上跑）。
- 文档 §23 里的旧实测为历史记录，未改动数值。
