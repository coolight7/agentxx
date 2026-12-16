# 计划：同一插槽多个挂载点的文档按句柄求值

## 1. 背景

上一轮检查留下的问题 4：同一槽位多个挂载点、不同作用域只有一份文档。根因是“文档按内容
唯一、作用域按句柄”混在一起：作用域存在句柄上，文档 / 文档版本 / 条目 JSON / 增量事件
都按内容或按位置存。方案 C（本次做）：文档按 (内容, 句柄) 求值，事件按句柄推，生成结果
仍一份但作用域按“拥有该条目的句柄”取。

## 2. 现状调查

### 2.1 库 cxx_pluginxx_ui

- `src/runtime.cpp`
  - `Impl::Memo`（185 起）：一条内容的渲染记忆化（`rev` / `fingerprint` / 作用域三段 / 文档）。
  - `std::map<std::string, Memo> rendered`（217）按内容全名；`std::set<std::string> dirty`（221）
    —— 标脏与记忆化都是内容级。
  - `Impl::sameScope`（244）/ `saveScope`（253）：比 / 存记忆化里的作用域。
  - `Impl::scopeOfSlot`（506）：`activeBySlot[slot].back()` 的作用域（最后激活）。
  - `Impl::contextOf`（702 起）：`scopeOfSlot(reg.slot)` → 生成上下文用最后激活句柄的作用域。
  - `Impl::render(entry, scope)`（868 起）：`rendered[entry.itemId]` 一份；`dirty.count` 判
    要不要重读值；重算后 `dirty.erase(entry.itemId)`（885 / 915）—— 多个作用域会互相清掉脏标记。
  - `applyRegistered`（920）：覆盖注册 `rendered.erase(itemId)` / `dirty.erase`；`setWatched`（602）标脏。
  - `applyResult`（972）：新结果 `rendered.erase` / `dirty.erase`（1005）。
  - `dropSlotContents`（1045）/ `detachPlugin`（1077）/ `detachAll`（1122）：清 `rendered` 与 `dirty`。
  - `notifyVariableChanged` → `dirty.insert(itemId)`（1375）。
  - `setSelected`（1437）：选中项变了清该位置各内容的记忆化。
  - `ContentRuntime::activate`（1227）：有效句柄压进 `activeBySlot[slot]`，`requestSlot(slot, onlyIds, {}, false, true)`。
  - `ContentRuntime::deactivate`（1299）：从句柄表与 `activeBySlot` 删掉。
  - `ContentRuntime::updateScope`（1326）：改作用域后 `notifySlot(slot)` + `requestSlot(slot, {}, {}, false, false)`（整个位置全部条目，上下文取最后句柄）。
  - `ContentRuntime::render(entry, Handle)`（1518）→ `impl_->render(entry, scopeOf(handle))`；
    `render(entry, const UiScope*)`（1522）→ `impl_->render(entry, scope)`。
  - `ContentRuntime::applyChange` 的 `Unregistered` 分支（1470 起）：`rendered.erase(itemId)` / `dirty.erase`。
- `include/pluginxx/ui/runtime.h`：`render(entry, handle)` / `render(entry, scope)` 的声明（447 起）；
  `updateScope` 的注释（392 起）。
- `src/host/content_host.cpp`
  - `ContentHost::rendered(fullId)`（430 起）：`options_.renderScopeOf(*content)` 或
    `activeScope(content->slot)`；`rendered_` 缓存按 `fullId` 存 `{document, documentVersion, json, hasAnimation}`。
  - `ContentHost::deactivate(handle)`：只删 `activeBySlot_`，不清 `rendered_`。
  - `ContentHost::activeScope(slot)`：`activeBySlot_[slot].back()` 的作用域。
  - `unregisterContent`（256）/ `detachPlugin`（356）：清 `rendered_` 里已没有内容的条目。
- `include/pluginxx/ui/host/content_host.h`：`Options::renderScopeOf` 签名（只有 content）、
  `rendered(fullId)` 声明、`RenderedCache`、`rendered_` 成员。

### 2.2 agentxx 宿主与 FFI

- `agent/lib/include/agentxx/plugin/client_plugin_manager.h`
  - `UiSlotStream`（1739 起）：按插槽存 `version` / `listener` / `active` / `items`；
    `uiSlotStreams_`（1744）、`uiSlotHandleSlots_`（1746）、`uiDirtySlotStreams_`（1748）。
  - `renderScopeOfContent(content)`（1523）声明；`uiSlotItemJson(entry)`（1575）声明。
  - `uiSlotListeners_`（1718）：运行时监听按位置（`ensureUiRuntimeSlot` / `detachUiSlotOnIo` 用）。
- `agent/lib/src/plugin/client_plugin_ui_content.cpp`
  - `renderScopeOfContent`（1080）：内容基础作用域 + `uiHost().activeScope(content.slot)` 的 args 与摊平 values。
  - `uiContentSnapshot()` 的 contents 循环（约 560）：`uiHost().rendered(fullId)`（不带句柄）。
  - `uiSlotItemJson(entry)`（1245）：`uiHost().rendered(entry.itemId)`。
  - `activateUiSlotOnIo`（1412）：`host.activate(...)` → `uiSlotStreams_[slotFull]` 挂监听、`++active`、`++version`、整份快照（`uiSlotItemJson`）。
  - `deactivateUiSlotOnIo`（1470）：`active` 归零时摘监听、清 `items`、保留版本。
  - `updateUiSlotScopeOnIo`（1512）：`host.updateScope`。
  - `markUiSlotStreamDirty`（1630）/ `flushUiSlotStreams`（1645）：按插槽比对信封文本、`++stream.version`、`uiAdapter_->onSlotChanged({slot, slotVersion, items, removed})`。
  - `listUiSlotRegistrationsOnIo`（1581）：`host.rendered(reg.itemId)`（只要 rev / error）。
- `agent/lib/include/agentxx/plugin/client_plugin_manager.h` 的 `UiAdapter::onSlotChanged`（2013）注释。

### 2.3 musicxx 宿主

- `src/host/musicxx_host.h`：`uiHandleSlots_`（1132）、`uiSlotListeners_`（1135）、
  `UiSlotFeedState{version, items}`（1138）、`uiSlotFeed_`（1144）、`uiDirtySlots_`（1147）、
  `uiSlotItemJson(entry)`（1207）声明。
- `src/host/musicxx_host_ui.cpp`
  - `uiHost()`（860 起）：`ContentHost::Options` 没设 `renderScopeOf` → 文档作用域用 `activeScope(slot)`。
  - `uiSlotItemJson(entry)`（1104）：`host.rendered(entry.itemId)`。
  - `markUiSlotDirty`（1146）/ `flushUiSlotEvents`（1160）：按槽位 `feed.version`、推 `musicxx.ui.slot`（`{slot, slotVersion, items, removed}`）。
  - `activateUiSlot`（1207 起）：`host.activate` → 挂监听、`uiSlotFeed_[slot]`、`++version`、整份快照。
  - `deactivateUiSlot`（约 1270）：删 `uiHandleSlots_`、`host.deactivate`；`!isActive(slot)` 时清 `feed.items`、摘监听。
  - `updateUiScope`（约 1290）：`host.updateScope`。

### 2.4 mymusic 内容来源

- `lib/plugin/externPlugin/HostPluginUiContentSource.dart`
  - `_itemsBySlot[slot]` / `_slotVersion[slot]` / `_documents[itemId]`（字段，约 60-100）。
  - `activate` / `_activateHandle`（210 / 250）：`_applySlotSnapshot(handle.slot, version, items)`。
  - `_release`（317）：最后句柄释放时 `_itemsBySlot.remove(slot)`（版本留着）。
  - `documentOf(item, handle)`（462）：不看 `handle`，缓存键是 `itemId`。
  - `_applySlotSnapshot`（约 760）/ `_applySlotDelta`（约 800）：按插槽、按 `slotVersion` 判新旧。
  - `reset()`（约 590）：清 `_itemsBySlot` / `_slotVersion` / `_documents`，句柄 `hostHandle = 0` 等 `syncAll` 重新激活。
- 共享接口 `package_extend/musicxx_extern_plugin/src/third_party/cxx_pluginxx_ui/dart/lib/src/content_source.dart`：
  `PluginUiContentItem`（81）、`PluginUiSlotHandle`（155）、`PluginUiContentSource`（183：`contentsOf(slot)` /
  `itemOf(slot, itemId)` / `documentOf(item, handle)`）。
- 调用方：`ExternPluginUiSlots.dart` 的 `buildContentBlocks`（`documentOf(entry, handle)`）、
  `ExternPluginUiContentSurface_c`、`ExternPluginNestedSlotView_c`、`ExternPluginViewPage`、
  `SearchPluginResult`、`ExternPluginUiOverlay`；槽位级读取：`MusicWarpIconRegistry.itemOf`、
  `ExternAppCapabilities.contentsOf`。

## 3. 方案

### 第 1 步：库 cxx_pluginxx_ui

1. `runtime.cpp`
   - `Memo` 加 `std::uint64_t mark = 0`（算完时的“值变了”标号）。
   - `rendered` 改成 `std::map<std::string, std::map<Handle, Memo>>`（内层键：句柄号；0 = 主程序
     自带作用域 / 位置当前作用域）。
   - `dirty`（`set<itemId>`）改成 `std::map<std::string, std::uint64_t> dirtyMarks`，加
     `markDirty(itemId)`（`++dirtyMarks[itemId]`）与 `dirtyMarkOf(itemId)`（没有算 0）；
     删 `dirty.erase(...)` 的调用，改到清 `rendered` 时一起 `dirtyMarks.erase(itemId)`。
   - `Impl::render(entry, scope, scopeKey = 0)`：在 `rendered[itemId][scopeKey]` 上比 `mark` /
     `rev` / `sameScope`；沿用旧文档时把 `mark` 记成当前标号。
   - 新增 `eraseScopeMemos(Handle scopeKey)`（`deactivate` 时调用，删这个句柄在各内容上的记忆化）。
   - 新增 `scopeOfItem(slot, itemId)`（从 `activeBySlot[slot]` 末尾往前找第一个 `onlyIds` 为空
     或包含 `itemId` 的句柄），`contextOf` 改用它。
   - `ContentRuntime::updateScope`：`requestSlot(slot, scope->onlyIds, {}, false, false)`（只重请
     这个句柄关心的条目）。
   - `ContentRuntime::render(entry, handle)` 传 `scopeKey = handle`；`render(entry, scope)` 用 `scopeKey = 0`。
   - `setSelected` / `dropSlotContents` / `detachPlugin` / `detachAll` / `applyRegistered` /
     `applyResult` / `Unregistered` 分支：`rendered.erase(itemId)` 仍然整条删（内外层一起），
     `dirty` 改 `dirtyMarks`。
2. `runtime.h`：`render(entry, scope)` 加 `Handle scopeKey = 0` 默认参数；`updateScope` / `render`
   的注释写明按句柄。
3. `content_host.h` / `content_host.cpp`
   - `Options::renderScopeOf` 改成 `std::function<std::optional<UiScope>(const UiContent&, Handle)>`。
   - 新增 `RenderedContent rendered(std::string_view fullId, Handle handle)`；`rendered(fullId)`
     等价的 `rendered(fullId, 0)`（位置当前作用域）。
   - `rendered_` 改成 `std::map<Handle, std::map<std::string, RenderedCache, std::less<>>>`；
     `deactivate(handle)` 清这个句柄的一层；`unregisterContent` / `detachPlugin` 清所有层里
     已没有内容的条目（空层删掉）。
   - `renderScopeOf(content, handle)` 私有函数签名加 `Handle`。
4. `tests/test_runtime.cpp`：加两条用例
   - 同一内容两个句柄、args 不同 → 两份文档；改一个句柄的作用域不影响另一个；取消一个句柄后
     记忆化清掉。
   - 生成上下文与 `updateScope` 按拥有句柄：两个句柄 `ids` 不同、values 不同 → 各自请求
     拿到自己的作用域值；改其中一个的 values 只重请它自己的条目且带它自己的值。

### 第 2 步：agentxx 宿主

1. `client_plugin_manager.h`
   - `UiSlotStream` 拆成两层：按插槽 `UiSlotFeed { listener; active; }`？——更简单：
     - `uiSlotListeners_` 已有（`ensureUiRuntimeSlot` 用）挂的是常驻位置 / 面板的监听；FFI 激活另有
       `UiSlotStream::listener`。改成：
       ```cpp
       /// 一个经 activateUiSlot 激活的挂载点的推送状态 (io 线程; 每次激活一条, 句柄号作键)
       struct UiHandleStream {
           std::string slot;            ///< 插槽全名
           std::uint64_t version = 0;   ///< 这个句柄的条目版本 (激活快照与每次增量 +1)
           std::map<std::string, std::string, std::less<>> items;  ///< 上次给出的条目文本
       };
       std::map<std::uint64_t, UiHandleStream> uiHandleStreams_;
       /// 插槽全名 → 经 activateUiSlot 激活的句柄 (算增量时按插槽找句柄; 最后一个撤下时摘监听)
       std::map<std::string, std::vector<std::uint64_t>, std::less<>> uiSlotHandleStreams_;
       /// 插槽全名 → 运行时监听 id (第一份经 FFI 的激活挂上, 最后一份撤下时摘掉)
       std::map<std::string, std::uint64_t, std::less<>> uiSlotStreamListeners_;
       /// 有条目变化、还没算增量的插槽
       std::set<std::string, std::less<>> uiDirtySlotStreams_;
       ```
       `uiSlotStreams_` 删掉。
   - `uiSlotItemJson(entry)` → `uiSlotItemJson(entry, handle)`；`renderScopeOfContent(content)` →
     `renderScopeOfContent(content, handle)`。
2. `client_plugin_ui_content.cpp`
   - `renderScopeOfContent(content, handle)`：`handle != 0` 用 `uiHost().scopeOf(handle)`，
     `handle == 0` 用 `uiHost().activeScope(content.slot)`。
   - `uiSlotItemJson(entry, handle)`：`uiHost().rendered(entry.itemId, handle)`。
   - `activateUiSlotOnIo`：有效时建 `uiHandleStreams_[handle]`（`version = 1`、`slot`），
     `uiSlotHandleStreams_[slotFull].push_back(handle)`，没监听就挂（记 `uiSlotStreamListeners_`），
     快照用 `uiSlotItemJson(entry, handle)` 记进 `stream.items`。
   - `deactivateUiSlotOnIo`：`uiHandleStreams_.erase(handle)`；从 `uiSlotHandleStreams_[slot]` 摘掉；
     空了摘监听并删 `uiSlotStreamListeners_[slot]`、`uiDirtySlotStreams_.erase(slot)`。
     `uiSlotHandleSlots_` 保留（无效句柄也要答出 slot）。
   - `flushUiSlotStreams`：脏插槽 → 该插槽的每个句柄 → 用 `uiSlotItemJson(entry, handle)` 算
     next、比对、`++stream.version`、`uiAdapter_->onSlotChanged({handle, slot, slotVersion, items, removed})`。
   - `markUiSlotStreamDirty`：按 `uiSlotHandleStreams_` 里有没有这个插槽判断。
   - `uiHost()` 的 `options.renderScopeOf` lambda 加 `handle` 参数。
3. `test_client_plugins.cpp`：加用例：同一插槽激活两次、args / values 不同 → 两次快照的 json
   各读自己的作用域值；改第二个的作用域后第二份增量带它的新值且槽位/句柄版本各自递增；
   取消第一个句柄不影响第二个的文档。

### 第 3 步：musicxx 宿主

1. `musicxx_host.h`：`UiSlotFeedState` 按句柄拆（`uiHandleFeeds_`：句柄 → `{slot, version, items}`；
   `uiSlotHandles_`：槽位 → 句柄列表）；`uiSlotListeners_` 不变（按槽位）。
2. `musicxx_host_ui.cpp`：`uiSlotItemJson(entry, handle)`；`activateUiSlot` 建句柄流；
   `flushUiSlotEvents` 按句柄推 `{handle, slot, slotVersion, items, removed}`；
   `deactivateUiSlot` 删句柄流并摘空槽位的监听。
3. `src/tests/test_host.cpp`：加同条款（两次激活不同 args → 两份 json；事件带 handle）。

### 第 4 步：mymusic（Dart）

1. `HostPluginUiContentSource.dart`
   - 句柄对象上挂 `items`（`itemId → PluginUiContentItem`）与 `versions`（`itemId → 版本`）；
     或 `_itemsByHandle` 以宿主句柄号为键（`int → Map<String, PluginUiContentItem>`）——
     用宿主句柄号做键，事件里的 `handle` 可以直接查到；激活应答前 `hostHandle == 0`，先放
     `_pendingItems`？——不行：`activate` 是异步的，`_activateHandle` 拿到 `handle` 后再写。
     取 `handle.hostHandle` 作键，`_release` 时清掉。
   - `_slotVersion` 改成按句柄（`_versionByHandle[hostHandle]`）。
   - `_applySlotSnapshot(handleObj, version, items)` / `_applySlotDelta(event)`：按事件里的
     `handle` 找 `_HostSlotHandle`（`_handlesByHostHandle[number]`），找不到（已释放）丢掉。
   - `documentOf(item, handle)`：从该句柄的条目里取（`_itemsByHostHandle[handle.hostHandle]?[item.itemId]`），
     缓存按 (句柄, itemId)：`_documents[hostHandle][itemId]`；没有该句柄的数据时退回 `item.json`。
   - 插槽级 `_itemsBySlot[slot]` / `_documents` 兼容：仍把收到的条目写进 `_itemsBySlot[slot]`（供
     `contentsOf` / `itemOf`），但 `itemOf` 的 `json` 只是“某个句柄的那一份”。
   - `reset()`：清句柄条目与版本（`hostHandle = 0` 后再激活重新记）。
2. `extern_plugin_test.dart`：假宿主端口加用例“同一槽位两个句柄不同作用域 → 各自 documentOf
   拿到自己的文档；一个句柄的增量不覆盖另一个”。
3. 共享接口 `content_source.dart` 的 `documentOf` 注释写明按句柄的作用域求值（不改签名）。

### 第 5 步：文档

- agentxx `docs/zh-cn/design/ffi.md` §4.13 + `docs/en/design/ffi.md`：条目 `json` 按挂载点求值、
  `slot_changed` 带 `handle`、`slotVersion` 按句柄、`_content` / `snapshot` 用位置当前作用域、
  生成作用域规则与限制。
- `docs/zh-cn/design/ui-layer.md` §12.6 + 英文：同上。
- musicxx `docs/plugin-ui.md`：`musicxx.ui.slot` 的 `handle` / 版本号。
- mymusic `docs/architecture/09-extern-plugin-integration.md`：内容来源按句柄存文档。

## 4. 验证

- 库：`cxx_pluginxx_ui_tests`（单独 cmake 构建，用 agentxx 的安装前缀）。
- agentxx：`windows_debug_build.bat --quick lib test`；`client_plugins`、`ffi_c_api`、`boundaries`；全量。
- musicxx：`tools/build_native.ps1 -Config Debug -WithTests`；`musicxx_extern_plugin_test.exe ./plugins`、`musicxx_pluginxx_test.exe`。
- mymusic：`dart analyze`（改动文件）；`flutter test test/modules/extern_plugin_test.dart` 与其余插件界面测试。
