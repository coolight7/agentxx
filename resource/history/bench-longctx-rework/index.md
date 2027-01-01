# 真实轮次长上下文基准改造

## 目标
- 清掉旧的上下文测试（`resource_tui_longctx` / `resource_server_longctx` 以及旧场景里的注入式上下文采样点）。
- 新做六个模块：`resource_tui_channel_server`、`resource_tui_ws_server`、`resource_only_server`、`resource_stdio_channel_server`、`resource_stdio_ws_server`、`resource_ffi`。
- 每个模块都用真实轮次走完整流程（流式响应、流式渲染），统一标准：500K 压缩、48 帧 SSE、1 ms 帧间隔、8 KB 单条输入、600 B 回复。
- 每个模块测 5 档累计 token 消耗（20M / 100M / 200M / 1G / 2G）与 3 档活上下文长度（100K / 200K / 400K）。

## 状态
- 进行中

## 范围
- 改：`agent/benchmark/` 下的资源基准场景与公共驱动、报告字段（增加 `contextTokens`）。
- 改：`docs/zh-cn/design/benchmark.md` 与英文对应章节。
- 不改：lib / client 的产品代码（只使用现有接口）。

## 关键决策
- 六个模块都用同一个驱动与同一套档位口径；不再做展示历史注入，累计消耗按 `contextStats.usage.totalTokens` 计。
- 通道形态（tui/stdio channel_server）与 ffi 在基准进程内跑完整运行时；ws 形态与 only_server 用真实的 `agentxx server` 子进程，客户端放在基准进程里。
- 旧的 8 个 resource 场景（stdio / ffi / real_tui / server_only / real_tui_child / plugin_attrib / tui_longctx / server_longctx）由新六个模块替代。

## 结论
- 待完成后补。
