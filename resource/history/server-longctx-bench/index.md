# 仅 server 形态的长上下文 5 档基准

## 基准
- 日期：2026-12-05
- 提交：`12d23a9f`
- 难度：B
- 分类：基准

## 目标
- `resource_tui_longctx`（真实 TUI，累计内容 20M/100M/200M/1G/2G 五档）之外，
  补一个**只有服务端**的同规格基准：同样五档采样点、同样注入展示历史与流式回复，
  但不启动 FTXUI、不加载客户端插件。
- 两个形态共用同一份驱动/采样实现，参数各自一套环境变量前缀，便于并排比较。
- 整理现有基准模块清单，供决定哪些可以删除。

## 状态
- 已完成（真实 server 子进程变体未做，原因见 work.md 遗留事项）

## 范围
- `agent/benchmark/bench_resource_real.cpp`：把 `benchResourceTuiLongCtx()` 改成
  `runLongCtxScenario(bool withTui)`，新增 `benchResourceServerLongCtx()` 入口。
- `agent/benchmark/bench_resource.h`、`agent/benchmark/benchmark_main.cpp`：声明与注册新模块。
- `docs/zh-cn/design/benchmark.md`：场景矩阵、环境变量与说明。
- 不做：真 `agentxx server` 子进程（无法从外部把展示历史注入到它的会话库，
  详见 plan.md 第 2 节的调查结论）。

## 关键决策
- 复用同进程创建方式（AgentHost + CodeAgent + 5 个 agent 插件 + Channel + 会话库），
  只把"真实 TUI 界面线程 + 客户端插件"拿掉；两形态的 RSS 差值就是 TUI 侧的代价。
- 环境变量前缀分开：`AGENTXX_TUI_CTX_*` / `AGENTXX_SRV_CTX_*`，默认值一致。
- 报告用 `mode=server_longctx` 区分采样行，汇总表最后一列由"帧ms"换成"每轮ms"。

## 结论
- 新增模块 `resource_server_longctx`，Windows Release 构建通过；
  `AGENTXX_SRV_CTX_POINTS=1M,2M` 快速验证跑通两档（plugins=5/0、frames=0、每轮ms 有值），
  同参数下 TUI 形态仍正常（plugins=5/4、帧ms 有值）。
- `agentxx_test boundaries` 通过（22/22）。
- 数值结论需要按默认五档各跑一次（含 2 GB 会话库），本次未跑。
