# 事件中心与 AgentContext 解耦

## 基准
- 日期：2026-12-17
- 提交：`ef27281b`
- 难度：B
- 分类：重构

## 目标
- `EventHub` 不再保存创建者 `AgentContext`（`ctx_`），不再按 sessionId 查目标；投递目标改为登记方注册的回调 `EventTarget`
- 每个根一份 hub：根与其子代理共用，不同根隔离；独立 `BaseAgent` 自建
- 修正 `docs/zh-cn/design/events.md` 与代码注释里“子代理继承父事件中心”的不实描述
- 查清 git 历史：`ctx_` 绑定是否是以前遇到问题后的防御性设计

## 状态
- 已实现并通过回归（改动与验证见 [work.md](work.md)，方案见 [plan.md](plan.md)）

## 范围
- `agent/lib/include/agentxx/event/hub.h`、`agent/lib/src/event/hub.cpp`：删除 `ctx_` / `turnRunner_` / `deliver`；`watch` 带 `EventTarget`；统计只看回调返回结果；`originSession` 改名 `groupKey`、`cancelWaitsOfSession` 改名 `cancelWaitsOfGroup`
- 新增 `EventTarget` / `EventDeliveryOutcome`（`hub.h`）与 agent 侧 `session_event_target.{h,cpp}`（原 `EventHub::deliver` 的会话部分）
- `agent/lib/include/agentxx/agent/context.h`：`eventHeadlessTurn` 回调字段与 `eventHubOwned` 标记
- `agent/lib/src/agent/base_agent.cpp`：`initEventHub` 复用已有 hub 时只标记借用；关停/回滚只关闭自有 hub；无驱动端起轮改挂上下文
- `agent/lib/src/agent/async_work.cpp`：`finishEntry` 用 `makeSessionEventTarget(creator, sessionId)` 直接投递
- `agent/lib/src/tools/async_emit.cpp`：`spec.groupKey = sessionGroupKey(sessionId)`
- 测试：`test_event_hub.cpp`、`test_event_hub_tools.cpp`、`test_event_delivery.cpp`、`test_event_subagent.cpp`、`test_agent_host.cpp`
- 文档：`docs/zh-cn/design/events.md`、`docs/zh-cn/design/index.md`
- 不做：跨进程事件、事件持久化、wire 协议与插件 C ABI 改动

## 关键决定
- hub 不再认识 `AgentContext` / `BaseAgent` / `Session`，也不再按 `sessionId` 查目标：投递目标由登记方在 `watch(spec, target)` 或提交任务时以回调给出（只捕获弱引用）
- 会话侧规则（找会话、关停、busy/`dropIfBusy`、`next-step|inject|next-turn`、待注入与积压上限、`unpausePaused`、无驱动端起轮、会话指标）在 `makeSessionEventTarget`，返回 `{DeliverResult, reason}` 给 hub 记 `stats_`
- `originSession` 改名 `groupKey`，只作查询/取消的分组标签，不参与路由；`cancelWaitsOfSession` → `cancelWaitsOfGroup`
- 共享按根：根 `BaseAgent::initEventHub` 建自己的 hub（`eventHubOwned=true`）；`spawnOneTask` 在子代理 `init` 前注入父/根的 `eventHub`，子代理只标记借用（`eventHubOwned=false`），关停/回滚不关闭共享 hub
- 分组约定：主程序 agent 创建的 `EventTarget` 与等待用 `groupKey = session:<sessionId>`（`sessionGroupKey`，`makeSessionEventTarget` 自动填，`watch` 对空 `spec.groupKey` 自动采用）；插件可用 `plugin:<插件名>:<子分组>` 或同格式自行归档
- 借用共享 hub 的 agent 关停时遍历本上下文会话，按 `session:<sessionId>` 调 `cancelWaitsOfGroup(..., "shutdown")` 取消自己的等待，不动根或其他根的等待
- 历史结论：`ctx_` 自 `3e2f6c9a`（事件中心 P1 首版）就有，是把 `SessionsManager` 当唯一会话查表处的写法；子代理共享从 `c2b0a26c` 起被 `initEventHub` 覆盖，从未生效，也没有用例覆盖

## 已知取舍
- `awaitOnce` 没有上下文来源，等待超时不再记 `KeyMetrics::noteEventWaitTimeout`；会话等待经 `EventTarget::onWaitTimeout` 仍记
- 直接投递（`finishEntry`）只记会话上下文 `metrics`，不再写 hub 的 `stats_`
- `session:<sessionId>` 分组下，同上下文模式的父子共享同一 sessionId 就会落在同一组，关停一方会取消该组等待；实际生产路径目前没有 watch 调用
