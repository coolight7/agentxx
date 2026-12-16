# 实施记录

## 进度

- [x] 记录：建任务目录与计划（2026-12-16）
- [x] 第一步：库 cxx_pluginxx_ui
- [x] 第二步：agentxx 宿主与 FFI
- [x] 第三步：musicxx 宿主
- [x] 第四步：mymusic 应用（Dart）
- [x] 第五步：文档
- [x] 第六步：验证与提交

## 第一步：库 cxx_pluginxx_ui

- `src/runtime.cpp`
  - `Memo` 加 `mark`（算完时这份内容的值标号）；`rendered` 改成 `map<内容全名, map<句柄号, Memo>>`；
    `dirty`（`set<内容全名>`）换成 `dirtyMarks`（`map<内容全名, uint64>`），新增 `markDirty` / `dirtyMarkOf`。
  - `render(entry, scope, scopeKey)`：按 (内容, 作用域键) 比 `mark` / `rev` / `sameScope`；沿用旧文档时更新 `mark`。
  - 新增 `eraseScopeMemos(handle)`（`deactivate` 时删这个句柄在各内容上的记忆化）。
  - 新增 `scopeOfItem(slot, itemId)`（从 `activeBySlot` 末尾往前找第一个 `onlyIds` 为空或含该条目的句柄），`contextOf` 用它。
  - `updateScope` 只重请这个句柄 `onlyIds` 里的条目。
  - 其余 `dirty.erase(...)` 改成 `dirtyMarks.erase(...)`（注册覆盖 / 结果 / 注销 / 丢内容 / 卸载 / detachAll）。
- `runtime.h`：`render(entry, scope, scopeKey = 0)`；`updateScope` / `render` 注释写明按句柄。
- `content_host.h` / `content_host.cpp`
  - `Options::renderScopeOf` 加 `Handle` 参数；新增 `rendered(fullId, handle)`（老的 `rendered(fullId)` = `rendered(fullId, 0)`）。
  - `rendered_` 改成 `map<句柄, map<内容全名, RenderedCache>>`；`renderedLayer` / `forgetRendered`；
    `deactivate(handle)` 清这个句柄那一层；`unregisterContent` / `detachPlugin` 清各层里已没内容的条目。
  - `RenderedCache` 定义挪到 `renderedLayer` 声明之前（否则声明处看不到这个嵌套类型）。
- `tests/test_runtime.cpp`：新增「同一内容两个句柄各自一份文档」「生成上下文与改作用域按拥有条目的句柄」。
- 验证：单独 cmake 构建（临时目录 `ui_lib_build`，用 agentxx 的安装前缀）`cxx_pluginxx_ui_tests`
  用例 152 个失败 0 个（原 150 + 2）；再把 `cxx_pluginxx_ui_repo` 目标重新构建安装到 `agentxx-project-install`。

## 第二步：agentxx 宿主与 FFI

- `agent/lib/include/agentxx/plugin/client_plugin_manager.h`
  - `UiSlotStream`（按插槽）换成 `UiHandleStream`（按句柄：`slot` / `version` / `items`）+ `uiHandleStreams_`，
    新增 `uiSlotHandles_`（插槽 → 句柄列表）、`uiHandleStreamListeners_`（插槽 → 运行时监听 id）。
  - `uiSlotItemJson(entry, handle)`、`renderScopeOfContent(content, handle)` 声明跟着改。
- `agent/lib/src/plugin/client_plugin_ui_content.cpp`
  - `renderScopeOfContent(content, handle)`：`handle != 0` 用 `uiHost().scopeOf(handle)`，`0` 用 `activeScope(slot)`；
    `uiHost()` 的 `options.renderScopeOf` lambda 加 `handle`。
  - `uiSlotItemJson(entry, handle)` 调 `uiHost().rendered(entry.itemId, handle)`。
  - `activateUiSlotOnIo`：每个有效句柄一条流（版本 1）；第一个句柄挂监听（`uiHandleStreamListeners_`）。
  - `deactivateUiSlotOnIo`：删该句柄的流；插槽没有句柄了才摘监听、清 `uiDirtySlotStreams_`。
  - `markUiSlotStreamDirty`：按 `uiSlotHandles_` 判有没有挂载点。
  - `flushUiSlotStreams`：脏插槽 → 每个句柄各自算条目、各自比上次文本、各自 `++version`，
    增量带 `handle`。
- `agent/test/plugin/test_client_plugins.cpp`
  - 新增 35e（同一插槽两个挂载点 args 不同：各得自己的文档、各自版本、改一个句柄的作用域
    只推它的增量、取消一个另一个不受影响）；
  - 35d 尾部按新语义改：重新激活是新句柄，自己的版本从 1 重新起（原来是“接着涨”）。
- 验证：`windows_debug_build.bat --quick test`；`client_plugins` `passed=1300 failed=0`
  （原 1265，新増 35 条断言）。

## 第三步：musicxx 宿主

- 子模块 `src/third_party/cxx_pluginxx_ui` 快进到 `17ebf63`（带上库的两个提交）。
- `src/host/musicxx_host.h`：`UiSlotFeedState` / `uiSlotFeed_`（按槽位）换成 `UiHandleFeedState{slot, version, items}`
  + `uiHandleFeeds_`（句柄号 → 状态）+ `uiSlotHandles_`（槽位 → 句柄列表）；`uiSlotItemJson(entry, handle)`。
- `src/host/musicxx_host_ui.cpp`
  - `uiSlotItemJson(entry, handle)` → `host.rendered(entry.itemId, handle)`。
  - `activateUiSlot`：建一条句柄流（版本 1）、挂进 `uiSlotHandles_[slot]`，槽位第一次有句柄时挂监听。
  - `deactivateUiSlot`：删句柄流与列表项；槽位没有句柄了才摘监听、清 dirty。
  - `flushUiSlotEvents`：按 `uiSlotHandles_` 里的每个句柄各自算条目、各自比对、各自 `++version`，
    推出去的事件带 `handle`。
- `src/tests/test_host.cpp`：新增 `slotEventHasHandle` / `uiSlotEventOfHandle` 两个辅助；
  「再次激活版本接着涨」改为「新句柄自己的版本从 1 重新起」；新增同槽位两个挂载点一段
  （各自版本 1、事件带自己的 handle、版本各自递增、取消一个另一个仍收得到、取消的收不到）。
- 验证：`tools/build_native.ps1 -Config Debug -WithTests`；`musicxx_extern_plugin_test.exe ./plugins`
  checks=613 failed=0（原 600，新增 13）；`musicxx_pluginxx_test.exe` checks=381 failed=0。

## 第四步：mymusic 应用（Dart）

- `lib/plugin/externPlugin/HostPluginUiContentSource.dart`
  - 新增 `_itemsByHandle`（句柄号 → 条目）、`_versionByHandle`（句柄号 → 已应用到的版本）、
    `_releasedHandles`（已释放的句柄号，迟到的增量挡回去）、`_documentsByHandle`（句柄号 → 文档）。
    删掉按槽位的 `_slotVersion`；`_itemsBySlot` 与 `_documents` 保留（槽位级视图与退路缓存）。
  - `_applySlotSnapshot(handle, version, items)`：按 `handle.hostHandle` 存；这个句柄已有更新的版本时
    只补缺；整份替换时只清这个句柄的文档缓存。`_activateHandle` 里句柄已释放时不再落快照。
  - `_applySlotDelta(event)`：读 `slot` 与 `handle`（缺一直接返回），已释放的句柄丢掉，
    版本与本句柄已应用到的比；条目 / 删除同时写进本句柄与槽位视图。
  - `_releaseHostHandle`：还句柄前记 `_releasedHandles`，删这个句柄的条目、版本与文档缓存。
  - `documentOf(item, handle)`：先用这个句柄自己的条目，再用传进来的 `item`；文档缓存按句柄分开。
  - 新增 `_forgetItem(itemId)`：内容注销 / 换槽位 / 插件摘除 / 槽位撤销时把各句柄的条目与文档一起清。
  - `reset()`：额外清 `_itemsByHandle` / `_versionByHandle` / `_documentsByHandle` / `_releasedHandles`。
- `test/modules/extern_plugin_test.dart`
  - `slotEvent` 加 `handle` 参数；「释放最后一个句柄…」按新语义重写（已释放句柄的增量丢掉，
    重新激活的新句柄版本从 1 起）；「比已知版本旧的快照只补缺」改成同一句柄：增量比激活快照先到；
    新增「同一槽位两个挂载点：条目与文档各按自己的作用域，互不覆盖」。
- 验证：`dart analyze` 两个文件无错误；`flutter test test/modules/extern_plugin_test.dart`
  183 条全过（原 182，新增 1）；其余 6 个插件界面测试模块 `extern_plugin_ui_slots_test.dart` /
  `extern_plugin_view_page_test.dart` / `extern_plugin_overlay_test.dart` / `search_plugin_type_test.dart` /
  `audio_effect_plugin_test.dart` / `extern_plugin_drive_test.dart` 232 条全过。
  `test/plugin_render_probe_test.dart` 13 条失败是环境原因（Impeller / Flutter GPU 未启用），
  与本次改动无关。

## 第五步：文档

- agentxx `docs/zh-cn/design/ffi.md` §4.13：`_activate` 给的是这个挂载点自己的整份条目；
  同插槽多个挂载点各自一份条目与文档；`slotVersion` 按句柄各自递增（新句柄从 1 起）；
  生成结果一份（按拥有它的句柄生成，文档按各挂载点自己的作用域求值）；`documentVersion`
  按句柄各算；`slot_changed` 带 `handle`。`docs/en/design/ffi.md` 同步。
- agentxx `docs/zh-cn/design/ui-layer.md` §12.6 + 英文：同上要点（内容来源消费方看的那层）。
- musicxx：这一层对外只说在 `src/include/musicxx_extern_plugin_api.h` 的 `ui.activate` 注释里
  （包内 `docs/plugin-ui.md` / `docs/plugin-api.md` 写的是插件怎么写内容，不记主程序推给应用的事件，
  所以没改它们）；`src/host/musicxx_host.h` 的 `activateUiSlot` 注释跟着改。
- mymusic `docs/architecture/09-extern-plugin-integration.md`：新增「同一插槽挂多个挂载点时各看
  自己那份内容」一段（按句柄存条目 / 版本 / 文档，`slot_changed` 带 `handle`，已释放句柄的
  增量要丢）。

## 第六步：验证与提交

- 验证
  - 库 `cxx_pluginxx_ui`：单独 cmake 构建 `cxx_pluginxx_ui_tests`，用例 152 个失败 0（见第一步）。
  - agentxx：`windows_debug_build.bat --quick lib test` 后 `client_plugins` passed=1300 failed=0、
    `ffi_c_api` passed=625 failed=0；单独跑一次全量 `agentxx_test`：**passed=45550 failed=0**
    （基线 45515 + 新增 35 条）。
    中间两次边跑全量边跑其它测试时出现过 1～3 条失败（`plugin_executor` 里等超预算计数的
    计时用例等不到，是并发下的偶发）；停掉并行只跑全量时全部通过。
  - musicxx：`tools/build_native.ps1 -Config Debug -WithTests`；`musicxx_extern_plugin_test.exe ./plugins`
    checks=613 failed=0（原 600 + 13）；`musicxx_pluginxx_test.exe` checks=381 failed=0。
  - mymusic：`dart analyze`；`flutter test test/modules/extern_plugin_test.dart` 183 条全过
    （原 182 + 1）；其余 6 个插件界面测试模块 232 条全过；`test/plugin_render_probe_test.dart`
    13 条失败是环境原因（Impeller / Flutter GPU 未启用），与本次改动无关。
- 提交（中文 `范围: 做了什么`；库先提交，父仓只动指针）
  - cxx_pluginxx_ui：`e5b7592`（界面）、`17ebf63`（文档）
  - agentxx：`0106543d`（子模块）、`6ca35410`（界面）、`e1e06de5`（测试）、`dc85e03f`（文档）、记录提交
  - musicxx_extern_plugin：`bc4e92e`（子模块）、`d11b4e6`（界面）、`3f7852f`（测试）
  - mymusic：`82a00dc3`（插件界面）、`f0be8259`（测试）、`2cfb0657`（文档）、`4667c344`（依赖）
- 剩余事项 / 限制
  - 没做方案 B（生成结果按 (内容, 作用域) 存多份）：一个内容的生成函数仍只按一个句柄的作用域
    调一次（拥有该条目的句柄），其它挂载点拿到的是同一份生成结果，只是文档里的 `scope:` 值按
    各自句柄解析。要按挂载点分别生成得另立方案。
  - 没跑 `clang-format`（约定不自动执行）。

