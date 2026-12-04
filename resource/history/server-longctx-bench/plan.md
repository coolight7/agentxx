# 计划：仅 server 形态的长上下文 5 档基准

## 1. 背景
- `resource_tui_longctx` 回答的是"带真实 TUI 时，会话累计内容 20MB~2GB 常驻内存多少"。
  它把界面线程、客户端插件、客户端消息副本都算进同一个进程。
- 部署上还有一类形态：只跑 server（无界面常驻），界面在别的机器上。此时要看的是
  服务端侧（agent + 会话 + 会话库 + 传输）在同样五档下的内存与时延，TUI 那部分不能混进去。
- 现有 `resource_server_only` 虽然是真实 server 子进程，但只驱动几十轮真实轮次
  （约 100K/200K token），量不到 GB 级累计内容，也没有五档采样点。

## 2. 现状调查
- `benchResourceTuiLongCtx()`（`agent/benchmark/bench_resource_real.cpp`，约 2063~2950 行）：
  - 装配：`startStreamingLlmSim()` 起流式 mock LLM → `CodeAgent` + `AgentHost` 加载 5 个
    agent 插件 → `ChannelAgentIOTransport` 双向通道 → `SessionServerAgentIO`
    (`initialSyncTailCount=100`) → `TUIClientAgentIO`（`start()` 启动 FTXUI）+ 客户端插件。
  - 累计内容：`history` 模式先用真实轮次累积 `AGENTXX_TUI_CTX_REAL_BYTES`，其余调
    `Session::appendViewMessage` 按条注入展示历史（每 1024 条 `flushViewMessages()`），
    注入后重新尾窗同步；每个采样点再跑一轮真实对话。
  - 采样：`readSession()` 读会话状态、`fillSessionDetail()` 取展示/LLM 上下文字节、
    `collectLogicalForTuiLongCtx()` 采逻辑内存、`fillResourceMemDetail()` 采进程内存、
    `tui->frameStats()` 取帧数/帧耗时，最后 `BenchReporter::addResource()`。
  - 与 TUI 绑定的只有几处：`setPluginManager` 之后的 `loadConfiguredClientPlugins`、
    `tui->start()` + 首帧等待、`requestAppendComponentInfo`、`StdoutCapture` 隔离、
    帧统计、`collectTuiLogicalMem` 与汇总表最后一列。
- `TUIClientAgentIO` 不调 `start()` 时可以只做协议端点（`bench_resource.cpp` 的
  `benchResourceTui` 就是这么用的），`sharedState()` / `frameStats()` 都能读。
- 真实 `agentxx server` 子进程无法做大累计内容：展示历史只能经 `Session` 写入，
  而会话库有跨进程写租约（`SessionWriterLease`），bench 侧不能边跑边写；
  线上也没有"注入展示历史"的 wire 消息。用真实轮次累积 2GB 要 20 万轮以上（几十小时），
  只能靠同进程装配 + 注入历史这条路径。

## 3. 方案
1. `collectLogicalForTuiLongCtx()` 增加"客户端可为空"的语义（改名
   `collectLogicalForLongCtx`），TUI 为空时只采 agent 与磁盘。
2. `benchResourceTuiLongCtx()` 的函数体改为 `static void runLongCtxScenario(bool withTui)`：
   - 新增 `scenario`（`tui_longctx` / `server_longctx`）、`tag`、`envPrefix` 三个局部量，
     所有提示文字与 `res.mode` 用它们。
   - `envSize` / `envText` 内部拼 `envPrefix`，环境变量名去掉前缀常量。
   - 客户端插件加载、`tui->start()`、首帧等待、`requestAppendComponentInfo`、
     帧统计只在 `withTui` 为真时执行；否则只记一个 `client_endpoint_ready` 阶段。
   - 采样点：`withTui` 时照旧取帧统计；否则帧数为 0、帧耗时 -1，并把区间平均每轮耗时
     记进 `SampleExtra::intervalAvgMs`。
   - 汇总表最后一列：TUI 是"帧ms"，server 是"每轮ms"。
3. 新增入口 `benchResourceTuiLongCtx()` / `benchResourceServerLongCtx()`，
   两个都调到 `runLongCtxScenario()`。
4. `bench_resource.h` 加声明；`benchmark_main.cpp` 注册 `resource_server_longctx`
   （`isSubResource = true`，与 `resource_tui_longctx` 一样不随 `resource` 聚合跑）。
5. 文档：`docs/zh-cn/design/benchmark.md` 场景矩阵加一行，补一段环境变量表与统计口径。

## 4. 边界与兼容
- `resource_tui_longctx` 的模块名、环境变量名、采样点名字、报告 `mode` 都不变；
  变化只有：报告 note 结尾加了传输计数，汇总表最后一列取值为格式化字符串。
- 新模块默认参数与 TUI 形态一致（20M/100M/200M/1G/2G、单条 8KB、会话库开、5 插件）。
- 新增的环境变量全部可选，不设置即用默认值。

## 5. 验证
- 构建：`agent/build/windows-release` 的 `agentxx_benchmark` 目标。
- 冒烟：
  - `agentxx_benchmark resource_server_longctx`，用
    `AGENTXX_SRV_CTX_POINTS=2M`、`AGENTXX_SRV_CTX_REAL_BYTES=1M`、
    `AGENTXX_SRV_CTX_MSG_BYTES=4096` 缩短到几十秒，检查五档逻辑与表格输出。
  - 同参数跑一次 `resource_tui_longctx`（`AGENTXX_TUI_CTX_*`），确认原形态没被改坏。
- 检查报告 JSON 里 `mode` / `point` / `note` 字段正确。

## 6. 风险
- 重构面较大（一个约 900 行的函数），可能把 TUI 形态的装配顺序改坏：
  靠"同参数跑一次 TUI 形态"覆盖；改动只在少数分支处，其余保持原顺序。
- server 形态共用进程内的客户端端点，其消息副本（尾窗 100 条）仍计入 RSS：
  在文档与 note 里写明，避免把 0.8MB 误认为服务端开销。
