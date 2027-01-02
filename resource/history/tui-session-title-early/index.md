# TUI 会话标题在首轮结束前显示

## 基准
- 日期：2026-12-26
- 提交：`bd9df750`
- 难度：C
- 分类：新功能

## 目标
- 新会话发出首条消息后，TUI 信息侧边栏的会话标题立即显示，不必等第一轮 turn 结束

## 状态
- 已完成

## 范围
- `agent/lib/include/agentxx/agent/io/host_endpoint.h`：`SessionRuntime` 增加标题检查方法的声明
- `agent/lib/src/agent/io/session_endpoint.cpp`：标题推送时机与去重
- `agent/test/core/test_session_sync.cpp`：标题早于轮次结果到达、恢复的标题不重复推
- `docs/zh-cn/design/tui.md`：补充标题推送时机；客户端注释同步修正
- 不改线协议与消息结构

## 关键决策
- 标题检查放在 `SessionRuntime::publishFromSession`：会话的所有产出都经过这里，
  首条用户消息写入后紧跟的插入消息增量之前就会推送标题
- `sendContextStats` 保留同样的检查作为轮末兜底（标题从会话库补进统计时也能推）
- 关注会话时把应答里已带的标题记入 `lastPublishedTitle_`，之后的增量推送不重复发同一标题

## 结论
- 自动标题在首条用户消息写入时立即推 `session_title`（先于插入消息增量），不等轮次结束
- `session_sync` 新增两个用例覆盖推送顺序与恢复标题去重；相关测试全部通过（见 work.md）
- 遗留：未在真实 TUI 界面手工确认（服务端推送顺序已由测试覆盖）
