# agent-session-followup

## 基准
- 日期：2026-12-30
- 提交：`cd58eed6`
- 难度：S
- 分类：新功能

## 目标
- 修复主会话重启后待处理中断的恢复与应答续跑（§5.4 遗留）
- `agent_type` 增加代码与插件注册扩展点，内置类型 `agentxx.xxx`、插件类型 `plugin.xxx.x`
- `agentxx_agent_run` 接受附件
- 重构 agent 会话存储：全局会话表 + 会话存储平级，放开任意 agent 拉起会话
- 补充 agent 运行进度通知
- 修正文档与注释里残留的旧说法（子代理深度/并发预算、`subagent_task` 等）

## 状态
- 进行中

## 范围
- `agent/lib` 的 agent 会话、待处理中断、会话存储、会话目录、工具与提示词
- `agent/test` 对应模块与新增用例
- `docs` 中文与英文对应页
- 不做：配置接入（`agentSessionIdleTimeout` 等）、agent 会话在客户端与控制面的可见性、
  `kind=agent` 后台任务的删除（先与用户确认影响范围）

## 关键决策
- 主会话恢复中断：`SessionRuntime` 预热会话后调用 `PendingInterruptCenter::restoreSession`，
  恢复条目挂原截止时间定时器；无 channel 的恢复条目被应答后经 `SessionInputSink::submitInterruptResume`
  驱动一轮"恢复轮次"（`TurnRequest::InputMode::Resume`，不追加 user 消息，从检查点续跑）
- agent 模板注册：见 plan.md §4（实施时补）
- 会话存储：见 plan.md §5（实施时补）

## 结论
- 待实施
