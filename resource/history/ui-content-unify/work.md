# 实施记录

## 进度

- [x] 第 1 步：C++ 运行时补齐（`registrationsOf`、`updateScope`）
- [x] 第 2 步：共享的主程序衔接层 `cxx_pluginxx_ui_host`，agentxx 改用
- [x] 第 3 步：musicxx 主程序接入（运行时、变量读取、新 op 与事件）
- [x] 第 4 步：Dart「内容来源」接口 + Flutter 渲染与 `ContentHub` 解耦
- [x] 第 5 步：musicxx 应用切到主程序内容，删 Dart 状态机
- [x] 第 6 步：agentxx GUI 的内容通道（FFI）
- [x] 第 7 步：清理与文档

## 规划阶段

- 只写了 `index.md` / `plan.md`，没有改代码。
- 未决问题见 `plan.md` §6.2，等确认后从第 1 步开始。
- 用户确认：第 6 步（agentxx GUI 的内容通道）本轮就做；其余按推荐决定。

## 第 1 步：C++ 运行时补齐

提交：`cxx_pluginxx_ui` `6e2dcb4`。

- `include/pluginxx/ui/runtime.h` / `src/runtime.cpp`：
  - 新增 `ContentRuntime::registrationsOf(slot)`（按 `order` / `seq` 排）；
  - 新增 `ContentRuntime::updateScope(handle, args, values)`（只对有效句柄生效，两段都没变时
    什么都不做；变了更新作用域、通知插槽、按需再请求一次）；
  - `dispose()` 注释说明清空后可继续用。
- `tests/test_runtime.cpp`：新增两条用例（按位置列注册与排序、改作用域值后重算与重发）。
- 验证：独立构建 `cxx_pluginxx_ui_tests`，150 项全过。

## 第 2 步：共享的主程序衔接层

提交：`cxx_pluginxx_ui` `96bf5c0`，`agentxx` `e1bcacd8`。

- `cxx_pluginxx_ui` 新增可选目标 `cxx_pluginxx_ui_host`（静态库；找不到 `cxx_pluginxx` 时不构建）：
  - `include/pluginxx/ui/host/content_host.h`：`ContentHost`（注册面 / 激活面 / 读面 /
    值 / 定时）、`BroadcastContentVariables`（读广播表并记订阅集合）、`RenderedContent`；
  - `src/host/content_host.cpp`：求值结果缓存（同文档沿用 `json` / `documentVersion` /
    `hasAnimation`）、`completeGeneration` 的失败与不可用分支、`schedulePump` 转发。
- `agentxx`：
  - `agent/lib/include/agentxx/plugin/client_plugin_manager.h`：删 `UiContentVariables` 与
    `uiRuntime_`，改为 `BroadcastContentVariables` + `ContentHost`；新增 `uiHost()`、
    `finishUiGeneration(fullId, json, error, complete)`、`dispatchUiGeneration(fullId, complete)`、
    `armUiPumpTimer(dueMs)`；
  - `agent/lib/src/plugin/client_plugin_ui_content.cpp`：注册 / 注销 / 推送 / 生成结果改调
    `ContentHost`，快照条目改读 `uiHost().rendered(fullId)`；
  - `agent/lib/src/plugin/client_plugin_manager.cpp`：广播变化改调 `notifyVariableChanged`；
  - `agent/CMakeLists.txt` / `agent/lib/CMakeLists.txt`：依赖与链接加 `cxx_pluginxx_ui_host`。
- 验证：`agent/script/windows_debug_build.bat --quick lib test`；
  `agentxx_test --log-level warn client_plugins ui_items ui_snapshot tui_ui_items boundaries`
  （1676 项）与 `plugin_sdk plugin_runtime ui_capabilities ui_kit plugin_bridge`（1268 项）全过。

## 第 3 步：musicxx 主程序接入

提交：`musicxx_extern_plugin` `e25a57a`（含子模块 `cxx_pluginxx_ui` 升到 `96bf5c0`）。

- `src/host/CMakeLists.txt`：链接 `cxx_pluginxx_ui_host`（缺目标直接报错提示重建依赖）。
- `src/host/musicxx_host.h` / `musicxx_host_ui.cpp`：
  - 建 `pluginxx::ui::ContentHost`（懒建）：`slotOf` 由 `kKnownUiSlots` 与插件声明的插槽给出
    （`nestable` = insert / replace、`single` = 非 insert），变量读主程序广播表
    （`BroadcastContentVariables`），生成回调走新的 `runUiGeneration`（原生：`dispatchToPlugin`
    + `runUiGenerate`；JS：`engine->requestUiContent`），pump 用 asio `steady_timer`；
  - `registerUiContent` / `unregisterUiContent` / `pushUiContent` / `undefineUiSlot` /
    `detachUiEntries` 改经 `ContentHost`（覆盖注册沿用结果与注册顺序由共享层做）；
  - `finishUiGeneration` / `completeUiGeneration`：写注册表与运行时后，用注册表当前结果拼
    `musicxx.ui.content` 载荷（形状不变），`ui.request` 仍用同一条载荷收尾；
  - 新增 `musicxx.ui.slot` 事件：按插槽监听 → 合并到下一次事件循环 → 只发变化条目与
    `removed`，没变化不推；只在插槽有激活时推；
  - 新 op（C ABI 导出 + `exports.map` + ffigen 绑定 + `manager.dart` 包装 + `events.dart`）：
    `ui.activate` / `ui.deactivate` / `ui.updateScope` / `ui.setSelected` / `ui.setRoute` /
    `ui.registrations` / `ui.requestUpdate`；
  - 变量变化通知：`publishOnHostThread`（Dart 发布）与 `broadcastPublishFrom`（插件发布，
    投递回框架线程）里调 `notifyVariableChanged`。
- `src/tests/test_host.cpp`：新增 7 个同步包装与一组用例（页面背景按路由挑、激活快照、
  生成完成推 `musicxx.ui.slot`、值变化重画 + 重新生成、取消激活后不再推）。
- 验证：
  - `pwsh -NoProfile -File tools/build_native.ps1 -Config Debug -WithTests` 成功；
  - `musicxx_extern_plugin_test.exe`：597 项，失败 0（含新增 24 项；原「切换后设置页显示的
    速率随之变化」这次也通过）；
  - `musicxx_pluginxx_test.exe`：381 项全过；
  - 包内 `flutter test test/host_test.dart test/ui_slots_test.dart
    test/ui_variables_broadcast_test.dart test/ui_model_test.dart`：27 项全过；
  - `tools/check_exports.ps1`：头文件与清单一致（54 个）；
  - `tools/check_log_language.ps1`：唯一失败是既有的 `plugins/example_js_playing_bg/icons.js`。

## 第 4 步：Dart 内容来源接口与 Flutter 渲染解耦

提交：`cxx_pluginxx_ui` `b9043cf`、`baa58f3`；musicxx 应用 `c070bb6d`；
`musicxx_extern_plugin` `5371991`（子模块 `cxx_pluginxx_ui` 升到 `baa58f3`）。

- `cxx_pluginxx_ui` Dart 包新增 `dart/lib/src/content_source.dart`（`pluginxx_ui.dart` 导出）：
  - 模型：`PluginUiContentCandidate`（注册那一半）、`PluginUiContentItem`（条目：注册信息 +
    求值结果，字段只增不改）、`PluginUiSlotHandle`（`valid` / `depth` / `isNested` / `dispose()` /
    `updateScope`）；
  - 接口 `PluginUiContentSource`：`candidatesOf` / `contentsOf` / `itemOf` / `activate` /
    `deactivate` / `updateScope` / `requestUpdate` / `setSelected` / `setRoute` / `isActive` /
    `addSlotListener` / `removeSlotListener` / `documentOf`；
  - 过渡实现 `ContentHubContentSource`（包住 dart 的 `ContentHub`，行为与直接用它时一样）与
    `ContentHubSlotHandle`；`updateScope` 就地改作用域两段（同一张表时不重写）后按句柄的
    `onlyIds` 请插件再生成一次（`baa58f3` 修正：原实现请求了整个插槽）。
- musicxx 应用渲染层改读接口（不再出现 `ContentHub` / `SlotScope` / `ContentEntry`）：
  - `render/PluginRenderContent.dart`：`ofSlot(PluginUiContentSource source, String slot)` 读
    `candidatesOf`；`PluginRenderContentEntry_c` 去掉 `updatedAt`（候选不带更新时间），
    `identity` 改为 `"$rev"`；
  - `ui/ExternPluginUiSlots.dart`：`hub` 字段改 `source`（缺省 `extern_plugin_s.uiSource`），
    `SlotScope` 改 `PluginUiSlotHandle`；值变时就地改 `_values` 后调 `updateScope`；嵌套插槽同理
    （`args` 改后调 `updateScope(handle, args:)`）；`buildContentBlocks(source:, handle:,
    entries: List<PluginUiContentItem>, …)`；内容面板改 `itemOf` / `documentOf`；
  - `ui/ExternPluginUiOverlay.dart`：`show(..., {source})`，浮层内容状态同上；
  - `pages/plugins/externPlugin/ExternPluginViewPage.dart`：`ExternPluginViewBody.source`，
    `refresh()` 用 `requestUpdate(slot, ids:)`（接口里 ids 是命名参数）；
  - `components/search/SearchPluginResult.dart`、
    `manager/search/SearchPluginTypes.dart`（`entriesOf(PluginUiContentSource?)`）、
    `pages/tabs/SearchPage.dart`；
  - `pages/plugins/externPlugin/PageBackgroundView.dart`（`uiSource.setRoute`、`source:`）、
    `PlayingIconImageView.dart`（`source`）、`Playing{Background,Icon,Visualizer}View.dart`；
  - 四个 `MusicWarp*Registry.dart` 与 `PageBackgroundRegistry.dart`：`_hub` → `_source`，
    `attachHub` → `attachSource`，getter `hub` → `source`；歌曲图注册表 `entryOf(...)` →
    `itemOf(...)`；
  - `ui/ExternPluginUiRenderer.dart`：注释改「内容来源」；
  - `ExternPluginStore.dart`：新增 `uiSource`（过渡期 `ContentHubContentSource(uiHub)`）；
    插槽监听、注册表接上、`syncRenderCandidates` 改用 `uiSource`（`clearEntries` 后重启接回
    的逻辑不变）。
- 没改 `ExternAppCapabilities.dart` 的自省能力（`uiSlotInfo` / `uiSlotVars` / `uiSlotUpdate`）：
  它们读的是 `ContentHub` 的内部数据（`valuesOf`、`bytes`、`updatedAt`、`deps`），内容来源接口
  不提供；留到第 5 步换 `HostPluginUiContentSource` 时一起改。
- 测试：`extern_plugin_test` / `extern_plugin_ui_slots_test` / `extern_plugin_view_page_test` /
  `extern_plugin_overlay_test` / `search_plugin_type_test` / `playing_background_view_test` /
  `playing_icon_view_test` 改 `source:` 与 `ofSlot`、`attachSource`；每个文件加 `_sourceOf(hub)`
  （同一 `ContentHub` 用 `Expando` 缓存同一份包装，避免重建时因来源实例变了重新激活）。
- 验证：
  - `cxx_pluginxx_ui`：`dart analyze lib` 无问题，`dart test` 211 项全过；
  - 应用：`flutter analyze lib` / `flutter analyze test` 无 error；
  - `flutter test` 上述七个文件加 `page_background_test.dart`：207 项全过；
  - `flutter test test/modules/extern_plugin_test.dart`：176 项，1 项既有失败
    （`ExternPluginPlatform_c（平台能力）不可用原因：系统拦截动态库时给面向用户的说明`，
    与本次改动无关）。

## 第 5 步：musicxx 应用切到主程序内容，删 Dart 状态机

提交：`cxx_pluginxx_ui` `6601650`；`musicxx_extern_plugin` `278e405`（子模块指针）、
`5571cc8`（接口约定与生成物）、`b8b7bf3`（主程序 C++）、`5a2da5c`（测试包装修正）；
musicxx 应用 `9b052753`（子模块指针）、`d124227e`（渲染层改读主程序运行时）、
`3246c915`（测试重写）、`8d6a638a`（广播用例的频道数据修正）。

- `cxx_pluginxx_ui` `6601650`：删掉 Dart 侧的 `content_hub.dart`、`SlotCatalogue` 与
  `ContentHubContentSource`，只留 `content_source.dart` 的接口与模型；`dart test` 173 项全过。
- 同名界面变量改走内部频道（`musicxx_extern_plugin` `5571cc8`）：
  - `tools/contract/contract_core.dart`：`CapabilityContract` 新增 `uiValueChannels`；
    `withUiVariableBroadcasts` 给与能力同名的界面变量声明一条内部频道广播
    （`musicxx.<rest>` → `musicxx.value.<rest>`，`cache: latest`、`publish: owner`、
    `pushOnSubscribe: true`、`coalesce: false`、`scope: app`）；
  - 生成器输出 `kMusicxxUiValueChannels`、`uiValueChannelOf` / `uiValueVariableOf`（Dart）
    与 `MusicxxUiValueChannel` 表、`musicxxUiValueChannelOf` / `musicxxUiValueVariableOf`（C++）；
  - 生成物：`capability_ids.g.{dart,h}`、`docs/plugin-broadcasts.md`、`docs/plugin-capabilities.md`；
  - `tools/capabilities.def.json`：`musicxx.ui.slot.info` 的说明跟着改（contents 字段与去掉
    `watched`）。
- 主程序 C++（`musicxx_extern_plugin` `b8b7bf3`）：
  - `src/host/musicxx_host_ui.cpp`：`uiContentVariables_` 改成自定义的
    `UiContentVariables`（组合 `BroadcastContentVariables`，把变量 id 映射到内部频道）；
  - 新增 `notifyUiVariableChanged(topic)`：通知变量 id，若映射到内部频道再通知频道；
  - `musicxx_host.cpp` 两处变量变化通知改用新入口。
- 应用渲染层（`d124227e`）：
  - 新增 `lib/plugin/externPlugin/HostPluginUiContentSource.dart`（实现
    `PluginUiContentSource`）：收 `musicxx.ui.contents` / `.content` / `.slots` / `.slot`
    与 `ui.activate` 快照，维护候选、条目与文档缓存（按 `documentVersion`），
    激活 / 取消激活 / 作用域 / 显式刷新 / 选中 / 路由交给 `MusicxxPluginManager`；
  - `ExternPluginStore.dart`：删 `uiTransport` / `uiHub` / 旧监听，新增 `uiSource`
    （`HostPluginUiContentSource`）与 `uiContentSynced`；`_attachRenderSlotSource` 挂五个插槽的
    监听并接上注册表；`_onHostEvent` 先交给 `applyEvent`；`refreshUIItems` 用 `syncAll()`；
  - `ExternAppCapabilities.dart`：`uiSlotInfo` / `uiSlotVars` / `uiSlotUpdate` 改读 `uiSource`，
    `contents` 输出去掉 `updatedAt`、`variables` 去掉 `watched`；`uiSlotUpdate` 支持按 `plugin` 过滤；
  - `MusicxxUiVariableSources.dart`：删掉 Dart 侧变量监听（`_watchers` / `watch` / `unwatch` /
    `notify*`），改成把值发布到内部频道（`publishAll` 先绑全部组再发布）；
  - `MusicxxUiVariables.dart`：删 `MusicxxUiVariableReader_c`；
  - `MusicxxUiSlots.dart`：删 `SlotCatalogue` 用法，改本地表 + 监听；修正 `syncPluginSlots`
    里把插槽形态名当插槽 id 查的错（新增 `_kindByName`，原来插件声明的插槽一律被判定为
    “形态不认识”而登记不上）；
  - 删 `MusicxxUiContentTransport.dart`；`ui/ExternPluginUiPipeline.dart` 的入口改
    `renderJson(json)`（只做形状规范化、解析与适配）；`pages/tabs/SearchPage.dart` 改读
    `uiContentSynced`。
- 测试（`5a2da5c`、`3246c915`）：
  - musicxx 包：`src/tests/test_host.cpp` 的 `requestUiContent` 改成按事件对象配对花括号取载荷，
    只认 `musicxx.ui.content` 事件（原写法用 `rfind('{')` 会取到队列里上一次请求的
    `musicxx.request.result`，把旧结果当新结果）；
  - 应用：新增 `test/plugin_ui_source_fake.dart`（`FakePluginUiContentSource`：注册 / 结果 /
    注销 / 声明与撤销插槽 / 移除 / 清空，并按插槽形态取舍 `contentsOf`；记下激活、作用域更新、
    刷新、选中与路由）；七个模块改用它，删掉只测 Dart 运行时行为的用例（串行请求、最短间隔、
    变量订阅计数、`$bind` 求值），保留并补齐挂载点自己的断言；
  - `broadcast_value_test.dart`（`8d6a638a`）：`cache: none` 的用例改用真正的 `cache: none`
    频道 `musicxx.player.stateChanged`（`musicxx.player.state` 现在是 `latest`）；
  - `extern_plugin_test.dart` 里 `ExternPluginPlatform_c` 的不可用原因断言：实现里的文案在
    `173ca70f` 已改成只留“系统不允许加载应用包外的动态库”，把测试里过时的第二句去掉。
- 验证：
  - `musicxx_extern_plugin`：`build_native.ps1 -Config Debug -WithTests` 成功；
    `musicxx_extern_plugin_test.exe` 597 项、`musicxx_pluginxx_test.exe` 381 项，失败 0；
  - 应用：`flutter analyze lib` 与 `flutter analyze test` 无 error；
    `extern_plugin_ui_slots_test`（30）、`extern_plugin_overlay_test`（10）、
    `extern_plugin_view_page_test`（84）、`search_plugin_type_test`（19）、
    `playing_icon_view_test`（18）、`playing_background_view_test`（23）、
    `extern_plugin_test`（177）全过；`extern_plugin_add_song_test`、
    `extern_plugin_drive_test`、`page_background_test` 合计 98 项全过；
    `main_test --dart-define=TEST_MODULES=broadcast_value` 24 项全过。
## 第 6 步：agentxx GUI 的内容通道（FFI）

提交：`agentxx` 按“一次提交只做一件事”拆成 4 个提交（界面 / 测试 / 文档 / 绑定）。

- 设计：
  - 内容运行时只在主程序的 client io 线程上修改，新的一组导出函数不能同步等它，因此走
    「提交 + 应答」：返回 `reqId`，结果经 `EVT_RESULT` 回来；
  - 每个函数同时是一个本地 op（`client_ui.*`，`FfiCompletion::Local`，在 io 线程做完后经
    `ctx.completeLocal` 交回），具名导出与同名 op 共用 `submitArgs` 这一条路径；
  - 增量推送走 `AGENTXX_FFI_EVT_CLIENT_PLUGIN` 的新 `kind`：`slot_changed`，形状
    `{slot, slotVersion, items[], removed[]}`；
  - 原有 9 个 `agentxx_ffi_client_ui_*` 保留，出的 JSON 只加字段（`hasContent` /
    `documentVersion` / `hasAnimation` / `error` 等），不改名不删；
  - 导出符号 27 → 33，`AGENTXX_FFI_API_VERSION` 6 → 7。

- `agent/lib/include/agentxx/plugin/client_ui_content.h`：`ClientUiContentView` 新增
  `hasError` / `error`（生成失败保留上一份内容，原因给界面显示）。
- `agent/lib/include/agentxx/plugin/client_plugin_manager.h`：
  - 公开接口 `activateUiSlot` / `deactivateUiSlot` / `updateUiSlotScope` /
    `setUiSlotSelected` / `setUiSlotRoute` / `listUiSlotRegistrations`（入参同 FFI；最后
    一个参数是 `std::function<void(utilxx_base::Json)>`，在 io 线程回调）；
  - 私有执行体 `*OnIo` 6 个，`uiSlotItemJson`（条目的 JSON 形状）、`markUiSlotStreamDirty`
    与 `flushUiSlotStreams`（合并到下一次事件循环再算增量）；
  - 推送状态 `UiSlotStream{version, listener, active, items}`（只对经 FFI 激活的插槽有）、
    `uiSlotHandleSlots_`（句柄 → 插槽）、`uiDirtySlotStreams_`、`uiSlotFlushPosted_`；
  - `PluginUiAdapter` 新增 `onSlotChanged(const Json& delta)`（默认空实现，TUI 不用）。
- `agent/lib/src/plugin/client_plugin_ui_content.cpp`：
  - `publishUiContentSnapshot` 的快照比对与赋值带上 `hasError` / `error`；
  - 新增「插槽激活与条目推送 (FFI 界面用)」一段：
    - 激活调 `ContentHost::activate`，只有有效句柄才计数、挂插槽监听、重置基准并
      `++version`，回 `{handle, slot, valid, slotVersion, items[]}`；
    - 取消激活在 `deactivate` 前判 `scopeValid` 决定要不要减计数，最后一份撤掉时摘监听、
      清状态；句柄未知时回 `{slot: ""}`；
    - 改作用域从 `scopeOf` 取当前两段与入参合并（没给的段保留原值）再 `updateScope`，回 `{valid}`；
    - 选中：非 `plugin.` 开头的短名按 `registrations` 解析成全名，回 `{slot, selected}`；
    - 注册候选：每个候选项含 `itemId, id, plugin, slot, title?, subtitle?, routes?, order,
      seq, minIntervalMs, inputs[], rev, error?`；
    - 条目含 `itemId, id, plugin, slot, title?, subtitle?, order, seq, rev, documentVersion,
      hasResult, hasContent, hasAnimation, json(求值文本, 有内容才带), data(解析后), error?`；
    - `flushUiSlotStreams` 与上次推出的文本比对：有变化才 `++version` 并调
      `onSlotChanged(delta)`，没变化不推；没经 FFI 激活的插槽不推。
- `agent/lib/src/ffi/ffi_client_plugin.h` / `.cpp`：
  - `FfiClientPluginService` 新增 6 个转调方法（`manager_` 为空时回空结果，与未启用客户端
    插件时的约定一致）；
  - `FfiPluginUiAdapter` 持 `manager_` 弱引用：`content_updated` 保留 `{slot, id}` 再附
    `fullId, rev, documentVersion, hasResult, hasContent, hasAnimation, error`；新增
    `onSlotChanged` → `emit("slot_changed", delta)`；
  - `snapshotJson` 的 `contents[]` 加 `seq, hasContent, documentVersion, hasAnimation, error`；
    `contentJson` 加 `hasContent, documentVersion, hasAnimation, error`。
- `agent/lib/include/agentxx/ffi_api.h` / `agent/lib/src/ffi/ffi_api.cpp`：API 版本 7；新增
  6 个导出与 2 个入参结构体 `AgentxxClientUiActivate{slot, ids_json, args_json, values_json,
  parent}`、`AgentxxClientUiScopeUpdate{handle, args_json, values_json}`；入参校验（结构体
  尺寸、空 slot、负数 parent、非正 handle、JSON 形状 / 语法）在受理前做完，不合法回错误码
  且不写 `out_req_id`；`agent/lib/ffi_symbols.map` 追加 6 个符号。
- `agent/lib/src/ffi/ffi_ops.cpp`：注册 6 个本地 op `client_ui.activate` / `deactivate` /
  `update_scope` / `set_selected` / `set_route` / `registrations`。
- 测试：
  - `agent/test/test_ffi_c_api.cpp`：API 版本改 7；新增按插槽通道的入参校验用例（结构体
    尺寸、空插槽、JSON 形状错、负 parent、非正句柄）、未启用插件时经 `EVT_RESULT` 回空结果、
    op 自己的参数校验、具名函数与同名 op 同一实现；
  - `agent/test/plugin/test_client_plugins.cpp`：新增 35c 用例（激活快照 / 增量推送 /
    作用域 / 选中 / 路由 / 注册候选 / 嵌套无效 / 取消激活后不再推）。面板里还有插件自己
    注册的 `example_plugin.panel`，条目与候选按内容全名找，不按下标。
- 文档与绑定：`docs/zh-cn/design/ffi.md` 与 `docs/en/design/ffi.md`（4.3 符号表、版本策略
  6 → 7、4.4 具名入口与 op 表、4.5 事件 kind、4.13 新函数与新条目字段表）；`AGENTS.md` §3.7
  的符号数 27 → 33；`agent/ffi/dart/ffigen.yaml` 加 6 个函数与 2 个结构体并重新生成
  `lib/agentxx_ffi_bindings.dart`（`AGENTXX_FFI_API_VERSION = 7`）。

验证：

- `agent/script/windows_debug_build.bat --quick lib test` 成功；
- `agentxx_test --log-level warn ffi_c_api client_plugins`：625 / 1245，失败 0；
  `agentxx_test --log-level warn boundaries`：22，失败 0；
- `agentxx_test --log-level warn`（全量）：`passed=45495 failed=0`（上一轮全量 45357）。
- 生成物：ffigen 在 `agent/ffi/dart` 下重新生成了 `lib/agentxx_ffi_bindings.dart`，diff 只有
  新增符号 / 结构体、版本常量与头文件注释的同步；生成物与 `ffigen.yaml` 一起提交。

## 第 7 步：清理与文档

提交：`cxx_pluginxx_ui` `7b69e67`；`agentxx` `e3c83c1e`（子模块）、`4c1a1425`（文档）；
`mymusic` `db7744f1`（架构文档）。

- `cxx_pluginxx_ui`（`7b69e67`，同一个子模块仓库；agentxx 的子模块指针在 `e3c83c1e` 跟上）：
  - `docs/integration.md` §2.8：原来的「四步接入」（`SlotCatalogue` / `VariableReader` /
    `ContentTransport` / `hub.*`）改成「主程序接入（三步）＋ 渲染器挂载（三步）」—— 运行时只有
    一份（C++ `ContentRuntime`，主程序经 `ContentHost` 接），写给主程序的是
    `ContentHost::Options::{slotOf, generate, schedulePump}`、`ContentVariableReader`、
    `BroadcastContentVariables`、`notifyVariableChanged` / `pump` / `nextDueInMs`；渲染器挂载按
    `PluginUiContentSource` 写；规则表、补充段与常见问题里的 `ContentHub` / `autoPump` /
    `updatedAt` / `bytes` / `SlotScope` / `VariableReader` 说法一起改掉；最后一条补充改成
    「内容运行时只有一份（C++）」（Dart 包只留渲染侧 + 内容来源接口；
    `fixtures/content-runtime-basic.json` 归 `tests/test_runtime.cpp`）；§8 的 `ContentHub` 引用
    也改成内容来源；
  - `README.md`：Dart 包说明与「Dart 侧的运行时部分」表改成 `content_source.dart`
    （去掉 `content_hub.dart` 与 `SlotCatalogue` 行）；
  - `CHANGELOG.md` 的 0.2.0 顶部加一条「内容运行时只有一份（C++），Dart 删掉 ContentHub」；
  - `include/pluginxx/ui/runtime.h` 的头注释去掉「与 Dart 的 ContentHub 同形同名」，改成
    「只有这一份、夹具在 C++ 测试」；`include/pluginxx/ui/scope.h` 的取值顺序注释去掉 Dart 类名；
  - `fixtures/content-runtime-basic.json` 的说明字段与 `tests/test_runtime.cpp` 的夹具用例名去掉
    「与 Dart 共用 / 同一份」的说法（用例名改成「运行时夹具用例」）。
  - 验证：用本轮的 `ui-build2` 重新构建 `cxx_pluginxx_ui_tests` 并运行：150 个用例，失败 0
    （输出里有「运行时夹具用例」通过）。
- `agentxx`：
  - `docs/zh-cn/design/ui-layer.md` §8.5：开头一句改成「运行时只有这一份（`ContentRuntime`，
    主程序经 `ContentHost` 用；界面进程只做解析、适配与渲染）」；「两端内容运行时的差异」整段
    换成「内容运行时只有一份（C++）」＋公共面（`activate` / `Handle` / `updateScope` /
    `registrationsOf` / `cachedEntryOf` / 观测计数）＋定时器与 `dispose()` ＋跨进程界面几段；
    §2 的 `UISlot` 降级说明改「终端不画嵌套插槽」；新增 §12.6「内容从哪来：按插槽的内容通道
    （FFI）」：GUI 客户端用 `_activate` / `slot_changed` / `_update_scope` / `_registrations` /
    `_set_selected` / `_set_route`，`json` 已求值、`documentVersion` 当缓存键、`hasAnimation` /
    `error` 怎么用；
  - `docs/en/design/ui-layer.md` 同章节同步（§8.5 差异段改成「只有一份」、§12.6 新增、§2 的
    `UISlot` 词句改掉）；
  - 子模块指针升到 `7b69e67`（`e3c83c1e`）。
- `musicxx` 应用（`mymusic` `db7744f1`）：`AGENTS.md`、`docs/architecture/08-extern-plugin.md`、
  `docs/architecture/09-extern-plugin-integration.md`、`docs/architecture/12-ui-pages.md`、
  `test/README.md` 里的 `ContentHub` / `_hub = null` / `_attachRenderSlotHub` / `ContentTransport_c`
  / `entryOf` 说法改成内容来源（`PluginUiContentSource`、`HostPluginUiContentSource`、`itemOf`、
  `activate(ids: …)`、`_source`、`_attachRenderSlotSource`），变量变化的说法按现在的内容运行时
  写（`inputs` 变了请插件重新生成，只在界面里引用到的值变了只重新求值）。
- `musicxx_extern_plugin`：检查了 `docs/plugin-ui.md` / `plugin-api.md` / `plugin-native-api.md`
  与 `ui-slots.md` / `ui-variables.md`（`docs/history/` 除外）——没有说到 Dart 内容运行时的过期
  说法，变量与候选的说明和现行为一致（相关生成物在步骤 3 / 5 已更新），本次不改；
  它的 `cxx_pluginxx_ui` 子模块指针保持 `6601650`（库这一步只有文档与测试名，不改行为）。