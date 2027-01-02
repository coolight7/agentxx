# t/s 显示与后台任务取消

## 基准
- 日期：2026-12-08
- 提交：`46352030`
- 难度：C
- 分类：新功能

## 目标
- 状态栏的生成速度 (t/s) 在模型调用期间一直显示, 不再每秒闪一下
- 取消 `agentxx_async_await` 的等待 (即打断当前轮次) 不再连带取消后台任务
- 用 `agentxx_async_manager` 取消后台任务后, 不再向会话插入结果事件消息

## 状态
- 已完成

## 范围
- agent 侧: `event_stream` (t/s 统计)、`context_stats_wire`、`tools/tool.cpp`、
  `agent/async_work`、`agent_host`、`tools/async_tools.cpp`、`agent/prompt.cpp`
- client 侧: 不改 (`status_bar` 的显示条件保持原样, 数据来源修好即可)
- 文档: `design/index.md` (t/s 统计)、`design/events.md` (后台任务结果投递与取消)、
  `design/tui.md` (状态栏速度来源)、`en/design/index.md`
- 不做: 不改 wire 协议字段, 不改插件接口表, 不改 TUI 布局, 不改 `neograph` 工具接口

## 关键决策
- t/s 的唯一来源放在 `ContextStats::tps`: `EventBridge` 写入/清零, 所有统计推送都读它,
  去掉 `makeWireContextStats` 的临时 `tps` 参数。这样任何一次推送 (后台任务每秒刷新、
  工具结果、压缩完成、改名) 都带得上速度, 不会把界面清成 0
- 窗口内没有新 token 时保留上一次的速度; 模型调用流结束 (节点结束/出错/换轮) 才清零,
  并在节点结束时补推一次带 0 速度的统计 —— 界面"模型调用期间一直显示, 工具执行期间不显示"
- 后台工具任务的取消范围改为任务自己的令牌: 执行体注入 `async_work_id`,
  `getSessionCancelToken` 见到它就返回任务令牌 (限定创建者会话), 不再用会话轮次令牌
- 管理工具取消任务时接管结果 (`claimResult`): 收尾仍发广播事件, 但不再投递到会话,
  与 `agentxx_async_await` 的等待登记同一效果

## 结论
- 三个问题都已修复, 构建通过, 全量测试 `passed=44969 failed=0` (最后一次改动后重跑了
  受影响的模块)
- 行为变化: 打断轮次不再停后台任务; `agentxx_async_manager cancel` 会真正通知工具体停止,
  且不再插事件消息
- 详细改动与验证见 [work.md](work.md)
