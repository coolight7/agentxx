# 内容运行时接入：设计与步骤

## 1. 现状（调查到函数）

- 共享库 C++ `ContentRuntime`（`include/pluginxx/ui/runtime.h`、`src/runtime.cpp`）：
  - `applyChange` 收注册 / 注销 / 结果 / 插件卸载；`activate` / `deactivate` 管挂载与订阅；
  - `requestOne` 做“进行中只留最新 + 输入指纹去重”，`finishRequest` 补发；
  - `render` 按 `(rev, 输入值)` 记忆化；`contentsOf` 按位置形态取舍；
  - `ContentRegistration::minIntervalMs` 只有字段，`runtime.cpp` 不使用；
  - 不订阅文档 `broadcasts` 里的 `live` 值，只订阅注册的 `inputs`。
- Dart `ContentHub`（`dart/lib/src/content_hub.dart`）：
  - `_requestOne` / `_send` 已有“进行中只留最新”，`minIntervalMs` 只在一次请求结束后
    `await Future.delayed(minIntervalMs)`，不是“距上次发送的间隔”，且没有 `pump` 入口；
  - 同样只订阅 `inputs`。
- agentxx `ClientPluginManager`：
  - `uiContent_`（`pluginxx::host::UiRegistry`）+ `contentTopics_` + `uiGenerating_` +
    `uiRefreshPending_` + `uiRefreshTimers_` + `uiGeneratedAt_`（`client_plugin_manager.h:1534-1541`）；
  - `requestUiContent`（`client_plugin_manager.cpp`）做串行 + 待刷新 + `min_interval_ms` 定时器；
  - `onBroadcastChanged` 对内容按 `topics.input` / `topics.live` 分开处理；
  - 快照 `ClientUiSnapshot`（`client_ui_content.h`）给 TUI 与 FFI 读；浮层、工具装饰、工具行
    是另外几套状态（`uiOverlay_`、`decor`、`toolRenderCache_`）。

## 2. 阶段 0：共享库补齐两个通用能力

### 2.1 `minIntervalMs` 在运行时生效

API（C++）：

```cpp
struct Options {
    /// 单调毫秒时钟（默认 steady_clock）；测试可换成假时钟
    std::function<std::int64_t()> now;
    ...
};

/// 距离下一次待发请求还有多少毫秒（-1 = 没有）
std::int64_t nextDueInMs() const;

/// 把到期的待发请求发出去（宿主在定时器到点时调；测试推进假时钟后也调它）
void pump();
```

规则：

- 同一内容的两次请求**开始时刻**至少间隔 `minIntervalMs`；
- 间隔未到时只记待发（最新一份），到点由 `pump()` 发出；
- `force`（激活、显式刷新）绕过“同一份输入不发”，但不绕过最短间隔；
- 进行中的请求结束后有待发时，按“上次发送 + 间隔”决定立即发还是等 `pump()`；
- 注销 / 插件卸载清掉待发与到期时间；`dispose` 清空。

Dart 侧同形：`ContentHub({int Function()? now, bool autoPump = true})`、`pump()`、
`nextDueInMs`；`autoPump` 为真时用 `Timer` 到点自动 `pump`，测试与夹具传 `false`。

### 2.2 `watched`（订阅但不进生成 `context`）

- `ContentRegistration` 加 `std::vector<std::string> watched`；
- `subscribeSlot` 同时订阅 `inputs` 与 `watched`；
- `notifyVariableChanged` 命中 `watched` 时只 `notifySlot`（重画），不请求；
- 夹具加一例“文档引用但没写进 inputs 的值变化只重画”。

## 3. 阶段 1：agentxx 槽位内容接入

1. `ClientPluginManager` 持 `ContentRuntime runtime_`：
   - 注册 / 注销 / 生成结果 / 插件卸载 → `applyChange`；
   - `Options::send` → 现有插件线程投递（原 `requestUiContent` 的投递部分）；
   - `Options::variables` → 现有 `UiVariableReader`（`read` / `watch` / `unwatch`）；
   - `Options::slotOf` → `uiSlotCatalog_`；
   - 定时器：按 `nextDueInMs()` 起一个 `asio::steady_timer` 调 `pump()`。
2. `onBroadcastChanged`：槽位内容 → `notifyVariableChanged(id)`；浮层 / 工具行 / 装饰保持原路径。
3. `publishUiContentSnapshot`：`contents` 从 `runtime_.contentsOf(slot)` 生成；声明项与插槽仍从
   `uiContent_` 取；`ClientUiContentView` 保持现有字段（JSON 原文）。
4. 挂载点：
   - TUI：槽位与面板显示 / 收起 → `activate` / `deactivate`（带 `ids` / `args` / `values`）；
   - FFI：新增 attach / detach 导出（具名函数 + 同名 op + `ffi_symbols.map`），文档与 SDK 同步；
   - 兼容：提供“自动激活所有位置”开关，给未升级的 FFI 壳子留一个版本。
5. `watchDesired_` 合并运行时订阅（`watchCount`）+ 浮层 / 工具行需求。
6. 删除 `uiRefreshPending_` / `uiRefreshTimers_` / `uiGeneratedAt_` / `uiGenerating_` 中由运行时
   接管的部分；`uiContent_` 只保留声明项与插槽。

## 4. 阶段 2（可选）

- 浮层迁成 `overlay` 位置（打开时 `activate`，关闭时 `deactivate`）；动画标记留在宿主；
- 工具行不迁：按每次调用生成、按（调用, 折叠/展开）缓存，不是“位置上的内容”。

### 4.1 实施后的结论（两项不再做）

- **快照不改成读运行时缓存**：注册表 `uiContent_` 同时是插件可见的
  `<应用>.ui.contents` 数据源（`contentsJson`）与快照的元数据源（`title` / `depict` /
  `deps_json` / `seq`）；逐份内容去运行时再查一次只会多一份代码，没有少任何状态。
  生成结果先经运行时接受、再写注册表镜像，两者对同一份内容单调递增。
- **浮层不迁**：浮层是客户端自己重算的推送载荷（`open_overlay` 给的是文档，不是生成函数），
  运行时能提供的那一段（值订阅 + 通知）只占 `onBroadcastChanged` 里五行；迁过去还得为它造一个
  不给插件注册的位置与内容 id，并保留宿主的 `resolved` / 动画标记 / `rev`。收益小于多出的状态。
- 工具装饰与工具行按原设计留在各自路径。

## 5. 测试与退出标准

- 阶段 0：`cxx_pluginxx_ui_tests` 与 `dart test` 全绿；夹具新增“最短间隔”与“只重画不重生成”两例；
- 阶段 1：`agentxx_test client_plugins` 现有断言全过 + 新用例（挂载才请求、卸载退订、晚到丢弃、
  失败保留、间隔合并、远端订阅需求）；TUI 与 FFI 手工验收一次；
- 阶段 2：浮层行为与现在一致（开关、广播重算、动画）。
