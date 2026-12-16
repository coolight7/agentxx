# 计划：插件界面渲染检查后的修复

## 1. 背景

上一轮对 agentxx、musicxx 的插件界面渲染做了一次检查（按插槽的内容通道与内容来源），
发现三个会影响功能的 bug、一个嵌套激活的边界问题，以及若干可优化点。问题 4（同一槽位
多个挂载点、不同作用域只有一份文档）已约定暂缓，本次不动。

## 2. 现状调查

### 2.1 槽位版本号归零（要修）

- agentxx `client_plugin_ui_content.cpp`
  - `activateUiSlotOnIo`（1332 起）：有效激活时 `UiSlotStream& stream = uiSlotStreams_[slotFull]`
    （1361），必要时挂运行时监听，`++stream.active`，`++stream.version`（1369）作为这次
    快照的版本。
  - `deactivateUiSlotOnIo`（1390 起）：`active` 减到 0 时摘监听、`uiDirtySlotStreams_.erase`、
    `uiSlotStreams_.erase(streamIt)`（1418）——版本也在被删的这条状态里。
  - `flushUiSlotStreams`（1562 起）：`++stream.version`（1597）后推增量。
- musicxx `musicxx_host_ui.cpp`
  - `activateUiSlot`（约 1210 起）：`UiSlotFeedState &feed = uiSlotFeed_[slot]; ++feed.version;`
    （1263），快照条目录进 `feed.items`。
  - `deactivateUiSlot`（约 1285 起）：没有挂载点时 `uiSlotFeed_.erase(slot)`（1296）。
  - `flushUiSlotEvents`（1160 起）：`++feed.version`（1197）后推事件。
- Dart `HostPluginUiContentSource.dart`
  - `_applySlotSnapshot`（约 760 起）：`version < known` 时走「只补缺、不覆盖」分支，
    其余整份替换并记 `_slotVersion[slot] = version`（794）。
  - `_applySlotDelta`（798 起）：`version <= _slotVersion[slot]` 直接丢（805）。
  - `_release`（287 起）：最后一个句柄释放时 `_slotVersion.remove(handle.slot)`（299），
    但 `deactivate` 请求是异步送到宿主的，这中间到达的 `musicxx.ui.slot` 会把版本又写高。

### 2.2 宿主重启后挂载点不重新激活（要修）

- `HostPluginUiContentSource.reset()`（566 起）清 `_contents/_seqOf/_revOf/_errorOf/`
  `_itemsBySlot/_slotVersion/_documents`，**不清 `_active`**，句柄的 `hostHandle`（旧宿主的号）
  与 `valid` 原样留着。
- `ExternPluginStore._teardown()`（529 起）调 `_uiSource.reset()`（545）；`restartHost`
  之后 `refreshUIItems()`（2573 起）只做 `_uiSource.syncAll()`（2593）。
- 挂载点视图只在 `initState` 与 `didUpdateWidget`（来源实例变了 / 槽位或内容变了）里
  `activate`：`ExternPluginUiSlots.dart` 的 `_activate`（230 / 365 / 540 / 706）、
  `ExternPluginUiOverlay.dart`（540）、`ExternPluginViewPage`、`SearchPluginResult`。
  `_uiSource` 是 `late final`（`ExternPluginStore.dart:133`），实例不变。
- 旧句柄之后 `dispose` 时 `_releaseHostHandle` 把旧 `hostHandle` 发给**新**宿主；两边句柄号
  都从 1 开始（`runtime.cpp:198`），会误取消新宿主里的另一处激活。

### 2.3 agentxx 的 `args` / `values` 不进文档（要修）

- `client_plugin_ui_content.cpp` `uiHost()`：`options.renderScopeOf`（约 1043）固定返回
  `UiScope::content(plugin, id, slot, title, data, order).shared()`——没有 `args`，`values`
  只有内容信息，也没有 parent。
- `content_host.cpp` `rendered()`（430 起）：设了 `renderScopeOf` 就只用它（454-459），
  不读 `activeScope(slot)`。
- `runtime.cpp` `contextOf()`（702 起）走 `scopeOfSlot`（506，取 `.back()`）：生成上下文
  看得到 args / values，文档看不到；`update_scope` 也不影响文档。
- `UiScope::content`（`ui_variables.cpp`）用 `ScopeBuilder` 拼 `scope:agentxx.<名字>`；
  `scope.cpp` `readScopeValue` 读 `scope:<ns>.slot.args` → 本层 args、`scope:<ns>.data` →
  本层 data、其余 `scope:` id 沿 `values` 向上找。

### 2.4 其他（要改的优化）

- `_release` 不清 `_itemsBySlot[slot]`（Dart）：全部句柄释放后 `contentsOf` 还返回旧条目。
- `documentOf`（438 起）：只有 `version > 0` 才缓存；`hasContent` 变 false 后旧缓存不清。
- `_onContentResult`（698 起）：每次都调 `ExternPluginLog.debug(...)`，参数已构造好。
- `candidatesOf`（约 91）：每次遍历全部 `_contents`；`syncRenderCandidates` 一次调 5 遍。
- `_notifySlot`（894）：多个槽位时逐个调 `onChanged`（`ExternPluginStore.update`）。
- musicxx `activateUiSlot`（1245-1250）：`uiSlotListeners_` 按槽位只加不摘。
- agentxx `renderScopeOf`：每次快照对每份内容重新 `dataOfContent`（`Json::parse`）并重建
  `UiScope`。

## 3. 方案

### 第 1 步：agentxx 宿主与作用域

1. `client_plugin_ui_content.cpp`
   - `deactivateUiSlotOnIo`：`active` 归零时不再 `erase` 整条 `UiSlotStream`，改成
     `stream.active = 0; stream.listener = 0; stream.items.clear();`（版本留着）。
     摘监听仍照旧；`markUiSlotStreamDirty` / `flushUiSlotStreams` 已经按 `active <= 0` 过滤。
   - 新增 `renderScopeOfContent(const pluginxx::host::UiContent&)`（声明放
     `client_plugin_manager.h` 私有区）：
     - 取内容自己的作用域（`UiScope::content(...)`，按内容缓存：`uiContentScopes_`，
       键是全名，缓存内容 `slot/id/plugin/title/lastData/order` 与 `pluginxx::ui::UiScope`）；
     - `uiHost().activeScope(content.slot)` 有值就把它的 `args` 放进 `scope.args`，
       把父级链上的 `values` 摊平（外层先、内层覆盖），再叠上内容自己的 values；
     - 没有激活时直接用内容作用域（TUI 路径与原行为相同）。
   - `options.renderScopeOf` 改成调上面的函数。
   - `publishUiContentSnapshot()` 清 `uiContentViewCache_` 时一起清 `uiContentScopes_`。
2. `client_plugin_manager.h`：加 `renderScopeOfContent` 声明、`UiContentScopeCache` 与
   `uiContentScopes_` 成员。
3. 测试（`test_client_plugins.cpp` 现有 35c 段后面加一段）：
   - 取消最后一个句柄后重新激活同一槽位，`slotVersion` 比上一次大（不回到 1）；
   - `activateUiSlot` 带 `args` 与 `values`，条目里求值后的 `json` 看得到
     `scope:agentxx.slot.args` 与自定义 `scope:agentxx.<名字>`；
   - `update_scope` 改 args 后文档跟着变。

### 第 2 步：musicxx 宿主

1. `musicxx_host_ui.cpp`
   - `activateUiSlot`：监听只在激活有效时挂（从原来「先挂监听再激活」改为有效后再挂）；
   - `deactivateUiSlot`：没有挂载点时不再 `uiSlotFeed_.erase`，改成清 `feed.items`
     （版本留着），并摘掉这个槽位的运行时监听（`uiSlotListeners_` 一起删）。
2. `src/tests/test_host.cpp`：在已有槽位激活段里加一次「取消后再激活同一槽位」，
   断言 `slotVersion` 比之前大。

### 第 3 步：musicxx 应用（Dart）

1. `HostPluginUiContentSource.dart`
   - 新增可注入的宿主端口 `HostPluginUiPort`（生产实现 `_RuntimeHostPort` 每次现取运行时；
     单测用假端口），构造函数保持原样，加一个 `HostPluginUiContentSource.withPort` 供测试用。
   - 修版本：`_release` 不清 `_slotVersion`；最后一个句柄释放时 `_itemsBySlot.remove(slot)`。
   - 修重启：`reset()` 把 `_active` 里每个句柄的 `hostHandle` 置 0、`valid = true`、完成
     `ready`，记 `_needReactivate = true`，不清 `_active`；`syncAll()` 成功后如果
     `_needReactivate` 为真，按深度从小到大重新激活每个还挂着的句柄（`_activateHandle`
     与首次激活动作共用一份实现）。
   - 修嵌套：`_activateHandle` 在父句柄 `disposed` 或 `valid == false` 时把这次激活置为
     无效；`_release` 同时把 `valid` 置 false。
   - 优化：`documentOf` 对 `version == 0` 的条目按 `json` 对象同一性缓存；`hasContent`
     为假时清掉缓存；`_onContentResult` 的调试日志前加级别判断；`candidatesOf` 用按槽位
     的索引 `_contentsBySlot`；`_notifySlots` 把一次操作里多个槽位的通知合成一次 `onChanged`。
2. `ExternPluginStore.dart`：如无必要不改（`_uiSource` 用法不变）。
3. 测试（`test/modules/extern_plugin_test.dart`）：用假端口覆盖版本不归零、乱序快照/事件、
   `reset` 后重新激活与旧句柄不再发 deactivate、父句柄已释放的子激活、候选索引、通知合并、
   `documentOf` 缓存。

### 第 4 步：文档

- `docs/zh-cn/design/ffi.md` 与 `docs/en/design/ffi.md`：说明 `slotVersion` 按插槽单调
  （宿主重启后重新从 1 开始），`activate` / `update_scope` 的 `args` / `values` 在文档里
  也可见（`scope:agentxx.slot.args` 与自定义 `scope:agentxx.<名字>`）。
- `docs/zh-cn/design/ui-layer.md` 与英文对应处：§12.6 补一句内容作用域含激活作用域的
  args / values。
- musicxx 仓库里如果文档写了「取消激活后版本从头开始」一类的描述，一并改掉（先查）。

## 4. 边界与兼容

- 不改 `cxx_pluginxx_ui` 的公开接口；`ContentHost::Options` 签名不动。
- FFI 协议不变：`slotVersion` 的含义仍是「同一个宿主实例内按插槽单调递增」，跨重启由客户端
  （内容来源）重新同步。
- Dart `PluginUiContentSource` 接口不变（视图不需要改）。
- 旧的 `HostPluginUiContentSource(hostProvider)` 构造与行为保持；新增的 `withPort` 只给测试。

## 5. 验证

- agentxx：`agent/script/windows_debug_build.bat --quick lib test`；
  `agentxx_test --log-level warn client_plugins ffi_c_api boundaries`（必要时全量）。
- musicxx 宿主：按以前的方式构建测试（`.native` 构建脚本）并跑 `musicxx_extern_plugin_test`。
- mymusic：`flutter analyze lib test`（或 `flutter analyze`）与
  `flutter test test/modules/extern_plugin_test.dart`。

## 6. 风险

- `renderScopeOf` 合并激活作用域后，agentxx 的文档里会多出 `scope:agentxx.slot.args` 与
  客户端传来的 values；同名键由内容自己的信息覆盖，不影响原有键。
- `_reactivateHandles` 在 `syncAll()` 里 `await`：注册表项多时会让这次 `syncAll` 稍长，
  但只在宿主重启后发生一次。
- 宿主监听挂摘的改动只影响「最后释放时顺带摘监听」，行为与 agentxx 版本对齐。
