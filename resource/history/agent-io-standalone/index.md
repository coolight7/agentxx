# agent-io 独立运行与断开行为调整

## 基准

- 日期：2026-12-17
- 提交：`eaec2237`
- 难度：B
- 分类：优化

## 目标

- agent-io (SessionServerAgentIO) 不再因为 client-io 连接断开而停止会话，全部客户端断开后轮次继续执行。
- 允许单独构造 agent-io 并在不接任何 client-io 的情况下运行。
- 增加参数指定是否在全部 client-io 断开后停止运行，默认关闭。
- 检查并修正插件通道构造 agent-io、运行 agent 会话的逻辑。

## 状态

- 已完成

## 范围

- `agent/lib` 的 SessionServerAgentIO、AgentServer、AgentSessionRuntime
- `agent/client` 的 jsonl 模式
- `agent/lib/src/plugin` 的运行时通道
- 相关测试与设计文档

## 关键决策

- 停止行为由 `SessionServerAgentIO::Config::stopWhenAllClientsDisconnected` 控制，默认 false；
  `gracePeriod`、`event.allow_headless_turn` 只在打开该开关时参与判断。
- `AgentServer::Config` 与 `AgentSessionRuntime::Config` 传递同一开关。
- `AgentSessionRuntime` 的 `clientIO` 改为可选，支持只构造 agent-io 驱动会话。
- 插件运行时通道不经过 `onDisconnect`（关通道走 `runtime->stop()`），不受默认行为变化影响，
  没有加开关；在 `plugins.md` §19.2 写明了这一点。

## 结论

- `SessionServerAgentIO` 默认不因客户端断开停止会话；打开 `Config::stopWhenAllClientsDisconnected`
  后仍按 `gracePeriod` 与 `event.allow_headless_turn` 判断是否取消轮次。
- `SessionServerAgentIO` 与 `AgentSessionRuntime` 都能不接 client-io 单独运行（无 transport 时
  输入经 `onPeerMessage` / `sendInput` 送入）。
- 验证：`windows_debug_build.bat --quick` 构建通过；`remote_agent`、`session_runtime`、`cancel`、
  `event_delivery`、`session_sync`、`plugin_agent_runtime`、`plugin_example_runtime`、
  `jsonl_mode`、`control_*`、`ffi_c_api`、`boundaries`、`config_keys` 全部通过。
- 遗留：未新增 yaml 配置键，需要时再给 server 形态加。
