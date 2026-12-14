# 内容运行时接入：工作记录

## 阶段 0（共享库）

### 2026-12-14：`minIntervalMs` 在运行时里生效

改了：

- `include/pluginxx/ui/runtime.h`：
  - `Options::now`（单调毫秒时钟，默认 `steady_clock`）；
  - `nextDueInMs()`、`pump()`；
  - 注册里 `minIntervalMs` 的说明改成“两次请求的开始时刻至少隔这么久，到点由宿主 `pump`”；
  - 类注释补“最短间隔”一段。
- `src/runtime.cpp`：
  - `InFlight` 加 `slot` / `lastSentAt` / `dueAt`；
  - `requestOne`：间隔未到时只记待发并记到期时刻（`force` 也不跳过间隔）；
  - `send`：记 `lastSentAt`、清 `dueAt`；
  - `finishRequest`：有待发时重新走 `requestOne`，由它决定立即发还是等 `pump`；
  - 新增 `pump()` / `nextDueInMs()`。
- Dart `dart/lib/src/content_hub.dart`：
  - `ContentHub` 加 `now` 与 `autoPump`（默认 true，用 `Timer` 到点 `pump`）；
  - `_InFlight` 加 `lastSentAt` / `dueAt`；
  - `_requestOne` 加间隔判断；`_send` 去掉“结束后无条件 `Future.delayed(minIntervalMs)`”，
    改成结束后交给 `_requestOne` 判断；
  - 新增 `pump()` / `nextDueInMs` / `_scheduleDue()`；`dispose` 取消定时器。
- `tests/test_runtime.cpp`：
  - `Fixture` 加假时钟（`now`）；
  - 新增用例 `最短刷新间隔到点前只留最新一份`；
  - 夹具运行器支持 `minIntervalMs` 与 `advance`（推进假时钟后 `pump`）。
- `fixtures/content-runtime-basic.json`：新增“最短刷新间隔：到点前只留最新一份”。
- Dart 夹具运行器：假时钟 + `autoPump: false` + `advance` 步骤。
- 文档：`docs/integration.md` 补“最短刷新间隔在运行时里生效”，`CHANGELOG.md` 记一条。

验证：

- `cxx_pluginxx_ui_tests`：130 个用例 0 失败（新增 1 个用例）；
- `dart test`：175 个用例全过（夹具新增 1 个用例）；`dart analyze` 干净；
- 提交：共享库 `1ca073f`（`内容运行时: minIntervalMs 在库内生效`）、
  musicxx 包 `a103d1f`（子模块指针）、musicxx 应用 `9f2f9e63`（子模块指针）；
- agentxx：`--quick all` 通过，`boundaries` 22 条全过（把新增注释里的“宿主”改成“调用方”），
  `client_plugins` 1142 条全过；
- musicxx 应用：内容相关的 6 个测试文件 274 条通过，另 1 条是本来就失败的
  `ExternPluginPlatform_c`。

### 2026-12-14：`watched`（只重画，不重新生成）

改了：

- `include/pluginxx/ui/runtime.h`：
  - `ContentRegistration.watched`；
  - `setWatchedInputs(slot, itemId, ids)`。
- `src/runtime.cpp`：
  - `watchedOf(slot)`；
  - `subscribeSlot` 同时订阅 `inputs` 与 `watched`（按 id 去重，`scope:` 跳过）；
  - `notifyVariableChanged`：两者都通知，只有 `inputs` 才请求；
  - `setWatched`：按差集订阅 / 退订（新集合里的、`inputs` 里有的不动）；
  - `applyRegistered`：重新注册时退掉不再需要的 `watched`；
  - `valuesFor`：渲染求值时把 `watched` 也给出来（文档里的绑定可能引用它）。
- Dart `dart/lib/src/content_hub.dart`：与 C++ 同形同名（`watched` 字段、`copyWith`、
  `setWatchedInputs`、`_watchedOf`、`_subscribeSlot` 去重、`_onVariableChanged` 区分、
  `_applyRegistered` 差集退订、`_valuesFor` 含 `watched`）。
- `tests/test_runtime.cpp`：
  - `TestVariables` 加 `liveWatchCount`（订阅数减退订数）；
  - 新增用例 `只重画的订阅值变了只通知不请求`；
  - 夹具运行器支持 `watched`、`watch`、`render` 三个步骤与 `watchCount` / `renderCalls` 断言。
- `fixtures/content-runtime-basic.json`：新增“只重画的订阅值变了不重新生成”。
- Dart 夹具运行器：`watched` / `watch` / `render` 步骤、`watchCount` / `renderCalls` 断言、
  数解析次数的渲染管线。
- 文档：`docs/integration.md` 补“只重画的订阅 `watched`”，`CHANGELOG.md` 记一条。

验证：

- `cxx_pluginxx_ui_tests`：131 个用例 0 失败；
- `dart test`：176 个用例全过；`dart analyze` 干净；
- 提交：共享库 `a8bc821`（`内容运行时: 只重画订阅`）、musicxx 包 `879b8fe`、
  musicxx 应用 `97a80006`、agentxx 子模块 `cbb5cfd0`。

### 2026-12-14：阶段 1 —— agentxx 槽位内容接入运行时

改了：

- `agent/lib/include/agentxx/plugin/client_plugin_manager.h`：
  - 删 `uiGenerating_` / `uiRefreshPending_` / `uiRefreshTimers_` / `uiGeneratedAt_`；
  - 新增 `uiRuntime_`（`pluginxx::ui::ContentRuntime`）、`uiRuntimeSlots_`（位置 → 句柄）、
    `uiPumpTimer_`、`uiContentGenRev_`、`uiContentVariables_`；
  - 新增 `uiRuntime()` / `ensureUiRuntimeSlot()` / `scheduleUiPump()` /
    `dispatchUiGeneration()` / `appendRuntimeWatchDemand()` 与内嵌的 `UiContentVariables`。
- `agent/lib/src/plugin/client_plugin_ui_content.cpp`：
  - 注册：可生成的内容（工具行除外）在第一次注册时自动激活位置，注册交给运行时；
  - `send`：没投递出去时回一个“生成函数不可用”的失败把这次请求结束掉；
  - `finishUiGeneration`：先把结果交给运行时（版本、串行状态），再写注册表镜像、推快照；
  - `requestUiContent` 改为运行时的显式刷新；
  - 注销 / 撤销插槽 / 停用卸载同步撤掉运行时注册；
  - `refreshContentTopics` 把 live 集合交给 `setWatchedInputs`；
  - `rebuildWatchDemand` 并入运行时订阅的值；
  - `slotOf` 一律按 `insert`（本端没有“同一时刻只画一份”的取舍）。
- `agent/lib/src/plugin/client_plugin_manager.cpp`：`onBroadcastChanged` 的内容部分改为
  `runtime_.notifyVariableChanged(id)`，界面侧仍按 live 集合重算快照并只通知真变了的。
- `agent/test/plugin/test_client_plugins.cpp`：新增“最短刷新间隔：窗口内只留最新一份”一段。
- 文档：`docs/zh-cn/design/ui-layer.md` §8.5 与 `docs/en/design/ui-layer.md` 同步。
- 顺手修一个既有死锁：`TUIClientAgentIO::publishModelNameValue` 在已持有
  `sharedState_.mutex()` 时又调 `readSnapshot()`（自己再加一次锁），全套测试跑到
  `tui_form` 直接抛 `system_error`；改为只调 `readSnapshot()`。

验证：

- `agentxx_test` 全套：45323 通过 0 失败（含 `client_plugins` 1148、`tui_form` 83）；
- 共享库侧无改动；`boundaries` 22 条全过。

### 2026-12-14：收尾（阶段 1 之后）

- 删掉 `uiContentGenRev_`：生成结果的版本直接用注册表里刚更新过的 `content->rev`
  （两者对同一份内容单调递增，注销后两边一起从 0 开始），少一份要同步清理的状态；
- `detachUiContent` 不再为了发 `pluginDetached` 而新建运行时（没内容就不建）。

验证：`client_plugins` 1148、`tui_form` 83 全过。

### 待做

- 无。两项可选任务（快照改读运行时缓存、浮层迁 `overlay` 位置）评估后不做，
  原因记在 `plan.md` §4.1；工具行与工具装饰按原设计留在各自路径。
