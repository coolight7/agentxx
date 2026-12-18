# 实施记录

## 进度
- [x] 现状调查（文件与函数级）与 git 历史调查（2026-12-17）
- [x] 方案文档 `plan.md`、`index.md` 初版，并按讨论修订为“登记时注册回调”“每个根一份 hub”“`groupKey` 命名”
- [x] 第 1 步：会话侧投递搬出 hub，`watch` / 直接投递走 `EventTarget` 回调
- [x] 第 2 步：每根一份 hub（根与子代理共用）、关停/回滚归属、测试与文档
- [x] 补充：`groupKey` 约定 `session:<sessionId>`（插件 `plugin:<插件名>:<子分组>`）、借用 hub 关停时按会话分组取消自己的等待；修正 `awaitOnce` 旁过时注释

## 改动文件
- `agent/lib/include/agentxx/event/hub.h` / `agent/lib/src/event/hub.cpp`
  - 新增 `EventDeliveryOutcome`、`EventTarget`（含 `groupKey` 与 `sessionGroupKey()`）；`watch(spec, target)` 校验投递目标、`spec.groupKey` 为空时采用目标的分组；`flushWait` 调回调并按 outcome 记 `stats_`；`sweepExpired` 调 `onWaitTimeout`
  - 删除 `ctx_`、`turnRunner_`、`setTurnRunner`、`deliver`、`Config::allowHeadlessTurn`；构造改为 `EventHub(ex, cfg)`
  - `originSession` → `groupKey`；`cancelWaitsOfSession` → `cancelWaitsOfGroup`；`listWaits` / `listWaitsJson` 按 `groupKey` 过滤
- `agent/lib/include/agentxx/agent/session_event_target.h` / `agent/lib/src/agent/session_event_target.cpp`（新增）
  - `makeSessionEventTarget(weak_ptr<AgentContext>, sessionId)`：原 `EventHub::deliver` 的会话规则（`no-context` / `closed` / `shutting-down` / `no-session` / 跨线程重投 / `delivery-none` / `dropIfBusy` / 忙闲投递 / 背压 / 暂停态解除 / headless 起轮）与指标；`target.groupKey = sessionGroupKey(sessionId)`；`onWaitTimeout` 记等待超时指标
- `agent/lib/include/agentxx/agent/context.h`：新增 `eventHubOwned`、`eventHeadlessTurn`
- `agent/lib/src/agent/base_agent.cpp`：`initEventHub` 挂 `eventHeadlessTurn` 后遇到已有 hub 只标记借用并返回；新建时挂总线/广播并置 `eventHubOwned=true`；init 回滚与 `shutdownAsync` 对自有 hub `closeAll`，借用共享 hub 时按本上下文会话的 `sessionGroupKey` 调 `cancelWaitsOfGroup(..., "shutdown")`
- `agent/lib/src/agent/async_work.cpp`：`finishEntry` 用 `makeSessionEventTarget(creator, sessionId).deliver` 直接投递，`delivery.groupKey = sessionGroupKey(sessionId)`，丢弃时记 WARN
- `agent/lib/src/tools/async_emit.cpp`：`spec.groupKey = sessionGroupKey(sessionId)`
- 测试：
  - `agent/test/core/test_event_hub.cpp`：夹具构造与 `watch` 改回调目标；新增共享 hub 多上下文用例（路由只看回调、`groupKey` 过滤/取消、指标与超时指标）
  - `agent/test/core/test_event_hub_tools.cpp`、`test_event_delivery.cpp`、`test_event_subagent.cpp`：`watch` 带目标、字段改名；`test_event_subagent.cpp` 新增子代理 `agentxx_async_emit` → 父会话等待的用例
  - `agent/test/core/test_agent_host.cpp`：新增同一 `AgentHost` 两个根各自 hub 的用例；新增借用 hub 关停按会话分组取消自己等待、保留根等待的用例
  - `agent/test/core/test_event_hub.cpp`：新增 `watch` 未给 `spec.groupKey` 时自动采用目标 `session:<sessionId>` 的断言，共享 hub 用例改用 `plugin:demo:*` 标签演示插件分组
  - `agent/test/plugin/test_plugin_net.cpp`：构造去掉 `ctx` 参数
- 文档：`docs/zh-cn/design/events.md`、`docs/zh-cn/design/index.md`

## 验证
- `agent/script/windows_debug_build.bat --quick`：通过（lib + test）；单独运行 `event_subagent` 67 passed / 0 failed
- 完整构建 `agent/script/windows_debug_build.bat`：EXIT=0（末尾复制 `windows-debug-output` 失败按脚本提示忽略，原因是当前运行的 Agentxx 占用文件）
- 回归 1（`boundaries config_keys observability event_hub event_delivery event_subagent async_work async_tools subagent_bus subagent_tool agent_host plugin_net`）：1569 passed / 0 failed
- 回归 2（`event_tools event_stream event_bridge plugin_broadcast plugin_dispatch shutdown_stages assembly_snapshot misc_fixes startup_check`）：783 passed / 0 failed
- 分组约定补充后回归（`boundaries config_keys observability event_hub event_delivery event_subagent event_tools async_work async_tools plugin_net plugin_broadcast subagent_bus subagent_tool agent_host`）：1789 passed / 0 failed
- 文件编码与换行：改动文件均为 UTF-8 无 BOM + LF（逐文件检查 `crlf=0`、`bom=False`）

## 已知差异
- `awaitOnce` 不再记 `noteEventWaitTimeout`（无上下文来源）
- 直接投递不写 hub `stats_` 的 `droppedByReason`
- `session:<sessionId>` 分组下，同上下文模式的父子共享同一 sessionId 时会落在同一组，关停一方会取消该组等待
