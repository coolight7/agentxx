# 计划：事件中心与 AgentContext 解耦（投递目标改为登记回调，每个根一份 hub）

- 难度: B
- 类型: 架构调整
- 时间: 2026-12-17（讨论定稿：投递目标改为回调、共享范围为每个根一份、`originSession` 改名 `groupKey`）
- 状态: 已实现（改动与验证见 [work.md](work.md)）

## 1. 背景

- 改动前 `EventHub` 持有创建者的 `weak_ptr<AgentContext>`（`hub.h` 的 `ctx_`）：`deliver` 用
  `ctx->sessions->get(sessionId)` 按 id 找会话，用 `ctx->isShuttingDown()` 判关停，用
  `ctx->metrics` 记指标；`initEventHub` 还把 `turnRunner_`、总线、广播、配置都绑在创建者 agent 上。
- 这带来两条不合适的约束：
  1. 一份 hub 不能给多个 agent 用：子代理会话在子代理自己的 `SessionsManager` 里，父 hub 的
     `ctx_->sessions` 查不到，投递会被丢弃（`no-session`）。
  2. `docs/zh-cn/design/events.md` 与 `spawnOneTask` 注释写的“子代理与父代理看同一张事件表”
     实际不成立：`subCtx->eventHub = parentAgentCtx->eventHub` 写在 `subagent->init()` 之前，
     `BaseAgent::init` 的 `event_hub` 步骤走 `initEventHub`，总是新建一个 hub 覆盖它。
- 目标：`EventHub` 不再保存 `AgentContext`，不再按 sessionId 查目标；投递目标就是登记方给的
  回调 `EventTarget`。共享范围为**每个根一份 hub**：根（内置根与各外部挂载根）与其子代理共用，
  不同根之间隔离；没有根的独立 `BaseAgent` 仍自建。
- 不做：跨进程事件、事件持久化、wire 协议改动、插件 C ABI 改动。

## 2. 调查结论

### 2.1 改动前 hub 里与创建者绑定的一切

| 项 | 改动前位置 | 现状处理 |
|---|---|---|
| `ctx_` | `hub.h` 成员、构造参数 `EventHub(ex, ctx, cfg)` | 删除，构造只收 executor 与配置 |
| 按 sessionId 找会话 | `hub.cpp` `EventHub::deliver` | 搬到 `makeSessionEventTarget`（agent 侧） |
| 会话投递规则 | `deliver` 里的关停判断、`isIoThread` 重投、`dropIfBusy`、`next-step/inject/next-turn`、待注入队列与背压上限、`unpausePaused`、无 sink 起轮、指标 | 逐行搬到 `session_event_target.cpp`，原因字符串保持原样 |
| 无驱动端起一轮 | `hub` 的 `turnRunner_` / `setTurnRunner`，由 `BaseAgent::initEventHub` 注入 | 改为 `AgentContext::eventHeadlessTurn` 回调（捕获 `BaseAgent` 弱引用），配置仍读 `AgentConfig::eventAllowHeadlessTurn` |
| 总线与广播 | `initEventHub` 对创建者 agent 的 bus/broadcasts 调用 `attachBus` / `attachBroadcasts` | 只在创建自有 hub 时挂接；借用的 hub 不重复挂接 |
| 指标 | `EventHub::drop` / `noteDelivered` / `sweepExpired` / `awaitOnce` 经 `ctx->metrics` | 会话目标的 `dropOut` / `okOut` 记到各自上下文；等待超时的 `onWaitTimeout` 记 `noteEventWaitTimeout`；hub 自己只记 `stats_` |
| 生命周期 | `BaseAgent::init` 建/回滚，`shutdownAsync` 调 `closeAll("shutdown")` | 新增 `AgentContext::eventHubOwned`：只有自有 hub 在回滚/关停时关闭，借用者不关闭共享 hub |

### 2.2 历史调查

- `3e2f6c9a`（2026-11-01，事件中心 P1）第一次出现即带 `weak_ptr<AgentContext>` 与 `ctx_`。
- 同时期设计稿 `resource/history/event-async/plan.md`（约 640 行）把“不另存会话索引，用
  `SessionsManager` 作唯一查表处”作为写法，因此 `ctx_` 不是遇到问题后加的防御。
- `c2b0a26c`（2026-11-01）加入 `subCtx->eventHub = parentAgentCtx->eventHub`；
  `265eda49` 把“子代理上下文继承父事件中心”写进 `events.md`。但 `initEventHub` 先后改过 8 次
  （`3e2f6c9a` → `ec9c70e1` → `00846f3f` → `8de6bc5d` → `30f8b473` → `1fd98ea0` → `d71928d2` →
  `7cc55c34`），从来没有“已有 hub 就复用”的分支，因此共享从引入起就没有生效，也没有用例覆盖。
- 唯一同类问题是 `90d50c79`（2026-11-05，chatbot 后台任务）：插件自己开的会话不在创建者的
  `sessions` 里，`deliver` 找不到就丢弃；当时未改 hub 路由，只在 `events.md` 记了限制。

## 3. 最终方案

### 3.1 接口

`agent/lib/include/agentxx/event/hub.h`：

```cpp
/// 一条投递的结局（目标回调返回；reason 进事件中心的统计与日志）
struct EventDeliveryOutcome {
    DeliverResult result = DeliverResult::Dropped;
    std::string   reason;
};

/// 投递目标（登记方提供，只捕获弱引用）
struct EventTarget {
    /// 分组标签（查询 / 取消等待用；主程序约定 `session:<sessionId>`）
    std::string groupKey;
    /// 满足 / 流结束 / 超时提示的投递（delivery != "none" 的等待必填）
    std::function<EventDeliveryOutcome(const EventDelivery&)> deliver;
    /// 等待超时（原 ctx->metrics->noteEventWaitTimeout），可空
    std::function<void()> onWaitTimeout;
};
/// 主程序 agent 的分组标签：`session:<sessionId>`
std::string sessionGroupKey(std::string_view sessionId);
```

- `EventHub(asio::any_io_executor ex, Config cfg = defaultConfig())`；删 `ctx_`、`turnRunner_`、
  `setTurnRunner`、`EventHub::deliver`、`Config::allowHeadlessTurn`。
- `watch(EventWaitSpec spec, EventTarget target = {})`：`delivery != "none"` 时必须给 `deliver`
  回调（错误文本 `delivery target is empty`）；`spec.groupKey` 为空时用 `target.groupKey`；
  `WaitEntry` 保存 `EventTarget`。
- `flushWait` 用等待规格与值渲染 `EventDelivery`，调用 `target.deliver`，按返回的 outcome 更新
  `stats_` 的 `delivered` / `deferred` / `dropped` / `droppedByReason`；`delivery == "none"`
  或没有回调时记为 `Deferred("delivery-none")`。`sweepExpired` 调 `target.onWaitTimeout`。
- `originSession` 字段改名 `groupKey`（`EventDefineSpec` / `EventRecord` / `EventWaitSpec` /
  `EventDelivery`）：只作为查询与取消的分组标签，不参与投递路由。主程序约定
  `session:<sessionId>`（`sessionGroupKey(sessionId)`）；插件可用 `plugin:<插件名>:<子分组>`
  或沿用同一格式管理自己的等待。`makeSessionEventTarget` 把该标签写进 `EventTarget::groupKey`。
- `cancelWaitsOfSession` 改名 `cancelWaitsOfGroup(groupKey, reason)`；`listWaits(groupKey, event)`、
  `listWaitsJson(groupKey)` 按 `groupKey` 过滤。
- `EventDelivery.sessionId` 改名 `EventDelivery.groupKey`。

### 3.2 会话目标与共享

- 新文件 `agent/lib/include/agentxx/agent/session_event_target.h` +
  `agent/lib/src/agent/session_event_target.cpp`：
  `makeSessionEventTarget(std::weak_ptr<AgentContext> ctx, std::string sessionId)` 返回
  `EventTarget`。`deliver` 里依次处理：`no-context`、`closed`（`context->eventHub->closed()`）、
  `shutting-down`、`no-session`、`!session->isIoThread()`（post 到 `host->ioCtx()` 或
  `context->bus` 再投）、`delivery == "none"`、`dropIfBusy`、空闲/运行中的投递方式、待注入
  队列与 `deliveryBacklogPerSession` 上限、`unpausePaused`、后台任务结果事件解除暂停、
  `eventAllowHeadlessTurn` 起轮；返回 `{DeliverResult, reason}`。`onWaitTimeout` 记
  `context->metrics->noteEventWaitTimeout()`。`target.groupKey = sessionGroupKey(sessionId)`。
- `AgentContext` 新增 `bool eventHubOwned = false` 与
  `std::function<void(std::string sessionId, std::string text, std::string source)> eventHeadlessTurn`。
- `BaseAgent::initEventHub`：
  - 先把 `eventHeadlessTurn` 挂到本上下文（闭包捕获 `weak_from_this()`，调 `runTurnAsync`）；
  - `agentContext->eventHub` 已存在（由 `spawnOneTask` 注入的父/根 hub）时只标记
    `eventHubOwned = false` 并返回，不新建、不重复 `attachBus` / `attachBroadcasts`；
  - 否则新建 hub、挂总线与广播、`eventHubOwned = true`。
- `BaseAgent::init` 回滚只在 `eventHubOwned` 时 `closeAll("init-rollback")`；`shutdownAsync` 在
  自有 hub 时 `closeAll("shutdown")`，借用共享 hub 时遍历本上下文 `sessions->all()`，按
  `sessionGroupKey(sessionId)` 调 `cancelWaitsOfGroup(..., "shutdown")` 只取消自己的等待。
- `AgentHost::spawnOneTask` 原有的 `subCtx->eventHub = parentAgentCtx->eventHub` 在子代理
  `init()` 之前执行，现在由 `initEventHub` 的复用分支真正生效：根与其子代理（含嵌套）共用
  根的一份 hub；不同根各自一份。
- `AsyncWorkManager::finishEntry`：不再调 `hub->deliver`，改为
  `makeSessionEventTarget(creator, sessionId)` 的 `deliver` 直接投递；结果丢弃时记一条 WARN
  （与原来 `EventHub::drop` 的日志对应）。`agentxx_async_emit` 里 `spec.groupKey = sessionGroupKey(sessionId)`，
  `AsyncWorkManager::finishEntry` 的 `delivery.groupKey` 同样用约定格式。

## 4. 线程、生命周期与边界

- hub 状态仍只在自身 executor 线程读写（无锁）；跨线程入口 `callSync` 不变。
- 共享后同一份 hub 的等待表混着多个会话/根的条目，`groupKey` 只用于查询与取消过滤。
- 回调只捕获 `weak_ptr<AgentContext>`（`eventHeadlessTurn` 捕获 `weak_ptr<BaseAgent>`），不延长
  agent 与会话寿命。
- 借用 hub 的根/子代理关停或回滚时不关闭共享 hub；关停时按本上下文各会话的
  `session:<sessionId>` 分组取消自己登记的等待；若这些等待未命中（如未持有会话记录），
  等值或超时时仍由目标回调返回 `no-context` / `shutting-down` / `closed`；根关停时由自有 hub 的
  `closeAll("shutdown")` 统一取消。
- 事件名记录按根隔离（每个根自己的 `records_`）；不再存在“主程序一张表、跨根同名合并”的语义。
- 不做：跨进程事件、事件持久化、wire 协议与插件 C ABI 改动；hub 不加锁。

## 5. 验证

- 构建：`agent/script/windows_debug_build.bat --quick` 通过；提交前跑完整构建。
- 回归模块：`event_hub event_delivery event_hub_tools event_subagent async_work async_tools
  plugin_event observability agent_host subagent_bus subagent_tool boundaries config_keys`
  与 `plugin_net`（直接构造 `EventHub` 的测试）。
- 新增用例：
  1. `test_event_hub.cpp`：一份 hub 挂两个 `AgentContext`，两个等待的 `groupKey` 与目标会话
     故意不同，发布一次后两边各自回调收到文本、指标各记一次，hub `stats_.delivered` 加 2；
     `listWaits(groupKey)` 只列本组，`cancelWaitsOfGroup` 只取消本组；等待超时经
     `onWaitTimeout` 记 `eventWaitTimeouts`；
  2. `test_event_subagent.cpp`：子代理模型调用 `agentxx_async_emit`，父会话等待收到值；同时
     检查运行中的子代理上下文用的是根的同一个 hub 且 `eventHubOwned=false`；
  3. `test_agent_host.cpp`：同一 `AgentHost` 上的两个根各有自己的 hub 且都是自有；
     借用共享 hub 的子代理关停时只取消自己 `session:<sessionId>` 分组的等待，根的等待仍挂起；
  4. `test_event_hub.cpp`：`watch` 未给 `spec.groupKey` 时自动填入目标的 `session:<sessionId>` 标签。
- 文档同步：`docs/zh-cn/design/events.md`、`docs/zh-cn/design/index.md`。

## 6. 风险与已知差异

- 会话投递决策整段搬迁容易漏分支；已保留原 `deliver` 的每条分支与原因字符串，并用原
  `test_event_hub` 的投递表用例覆盖。
- `EventHub::awaitOnce` 没有登记方回调，也没有 `AgentContext` 可记指标，等待超时不再写
  `KeyMetrics::noteEventWaitTimeout`（该入口目前只在测试中使用）；通过 `watch(spec, target)`
  登记的会话等待仍由 `target.onWaitTimeout` 记指标。
- 直接投递（`AsyncWorkManager::finishEntry`）不再经过 hub 的内部 `deliver`，相应统计只记到
  会话上下文的 `metrics`，不写 hub 的 `stats_.droppedByReason`；等待投递的统计仍由 hub 记录。
- 分组标签约定为 `session:<sessionId>`；同一 sessionId 的父子上下文（同上下文模式）落在同一组，
  关停其中一方会取消该组等待；插件使用自己的 `plugin:<插件名>:<子分组>` 或同一格式。
