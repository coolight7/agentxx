# 实施记录

复查结论见 [index.md](index.md)，这里记实施过程。按复查文档的编号（X1–X10 / O1–O7 / L1–L6 / D）。

## 进度

- [x] 共享库界面层（cxx_pluginxx_ui）：X1 / X5 / X6 / X7 / L1 / L2 / L4 / L5
- [x] 共享库主程序层（cxx_pluginxx）：X8 / O2 / O4 / L3
- [x] agentxx：X4 / X9 / O5 / O6 / L3 / L5
- [x] musicxx 包（原生宿主）：X2 / X3 / X10 / L3
- [x] musicxx 应用（Dart）：O1 / L1 / L2 / 注释清理
- [x] 文档（D）：两端内容运行时的差异写进 UI 分层文档
- [x] 验证：共享库单测、agentxx 构建与测试、musicxx 原生构建与测试、Flutter 测试

## 共享库界面层（cxx_pluginxx_ui：5f4439f、0706022）

- C++ `src/runtime.cpp`：
  - X1 覆盖注册时补 `slotCache[reg.itemId].seq = reg.seq`；
  - X5 `dropSlotContents` 按插槽下的 itemId 删 `routeMap`（原来 `routeMap.erase(slot)` 用错键），
    `detachPlugin` 按前缀清 `routeMap`，`Unregistered` 分支也清一条；
  - 夹具 `fixtures/content-runtime-basic.json` 加“覆盖注册改了 order，排序跟着变”（含请求次数断言）；
- Dart `dart/lib/src/content_hub.dart`：
  - X1 `_applyRegistered` 覆盖注册时给缓存里的条目更新 `order` 与 `seq`；
  - X5 / X6 `_dropSlotContents` 删掉不起作用的循环、按 id 清 `_routeMap`；`_detachPlugin` /
    `_detachAll` 一起清 `_routeMap`；
  - X7 `setRoute` 不再清渲染记忆化（与 C++ 一致）；
  - L1 `DefaultContentPipeline` 加可选的 `normalize` 与 `requireDocument`；L4 `ContentRegistration.sameAs`；
- Dart 新增 `dart/lib/src/content_shape.dart`（L2：`unwrapContentPayload` / `normalizeContentPayload` /
  `isContentDocument`，从 musicxx 的 `ExternPluginUiParse_c` 搬来）并在 `pluginxx_ui.dart` 导出；
- Dart 新增 `dart/test/content_shape_test.dart`（形状归一、管线选项、`sameAs` 共 8 例）；
- `include/pluginxx/ui/value.h` / `src/value.cpp`（0706022）：
  - L5 `ValueLog`、`applyDocumentValuesLogging`、`applyValuesLogging`、`collectDocumentValueRefs`：
    读文档的广播表、求值、把忽略原因 / 告警 / 缺值交给日志回调，主程序只传日志函数。

验证：独立构建（Ninja + Debug）`cxx_pluginxx_ui_tests` 148 例全过；`dart test` 211 例全过。

## 共享库主程序层（cxx_pluginxx：e7bfa7e、4d39ce3）

- X8 `include/pluginxx/host/ui_generate.h`：`runUiGenerate` 的 `generate` 为空时按失败完成本次
  请求（原来直接返回，请求永远不结束）；
- O2 `src/ui_content.cpp`：`buildContentPayload` 用 `storeContentResult` 的出参（`outJson` /
  `outData`）填载荷，不再把 `lastJson` / `lastData` 解析第二遍；
- O4 `UiContent::inputs()` 加缓存（`depsJson` 文本变了才重解析）；
- L3 新增 `include/pluginxx/host/id_rules.h`（`isPluginScopedId` / `isIdOfPlugin` / `qualifyOwnedId` /
  `unqualifyOwnedId`，原来藏在 `host_core.h` 的 `detail` 里），`host_core.h` 改成包含它、内部用同一组函数；
  拆出去是为了让别的主程序的命名头文件能只带这一个文件。

验证：`cmake --build agent/build/windows-debug --config Debug --target cxx_pluginxx_repo` 成功并安装到
`agent/build/windows-debug/agentxx-project-install`。

## agentxx（2c0a74f5、f187c458、94669b63）

- X9 `client_plugin_ui_content.cpp`：`pushUiContent` 改用 `storeContentResult` 的出参，把解好的 JSON
  直接交给 `ContentChange::result`，不再为了判空拼一遍载荷、再解析两遍；
- X4 `undefineUiSlot`：收集被一起删掉的内容 `(插槽, 短名)`，发布快照后逐个
  `uiAdapter_->onContentRemoved`；
- O5 `ClientUiSnapshot` 加查找表（`buildContentIndex`：`contentsBySlot` / `contentByShortName` /
  `contentByFullId`，透明比较器）：`contentOf` / `contentsOn` / 新增的 `contentByFullIdOf` 走索引，
  没建表（测试里手写快照）时退回逐项扫描；`onBroadcastChanged` 比对前后内容改成按全名；
- O6 `syncBroadcastWatch` 里挤在一行的 `for` 拆行；
- L3 `fullUiIdOf` / `shortUiIdOf` 改用共享库的 `isPluginScopedId` / `isIdOfPlugin` / `qualifyOwnedId` /
  `unqualifyOwnedId`；
- L5 `client_plugin_ui_binding.{h,cpp}` 删掉 `logBindWarnings`，求值与引用收集改用共享库带日志回调的
  入口，这里只给一个 `logFor(what)`。

验证：`agent\script\windows_debug_build.bat --quick all` 成功；`agentxx_test` 相关模块全过
（`client_plugins` 1181、`boundaries` 22、`ui_snapshot` 22、`ui_capabilities` 44、`ui_items` 117、
`ui_kit` 165、`config_keys` 211、`plugin_runtime` 844、`plugin_sdk` 142、`plugin_bridge` 72、
`tui_ui_items` 334）；全量见下一节。

## 全量测试（agentxx）

`agentxx_test --log-level warn`：passed=45357 failed=0。

## musicxx 包（7237645、50396f1、742a387）

- 子模块指针：`cxx_pluginxx` → 4d39ce3、`cxx_pluginxx_ui` → 0706022；
- X2 / X3 `MusicxxHostManager::runUiContent`（原生分支）：
  - 取不到实例或实例已停用时，`finishUiGeneration(requestId, fullId, {}, "the plugin instance is
    unavailable")` 并返回 `PLUGINXX_RESULT_ERR_STATE`（不再把空 host 交给插件的生成函数）；
  - 投递改用 `pluginxx::dispatchToPlugin(instance, "ui content " + fullId, …)`（带实例 lease），
    返回 false 时按失败结束请求（`"the plugin executor is unavailable"`）；
- X10 `registerUiContent` 覆盖注册时保留上一份的 `lastJson` / `lastData` / `hasResult`（与 agentxx 一致）；
- L3 `host_naming.h::isOwnPlugin` 改用 `pluginxx::isIdOfPlugin`；`musicxx_host_ui.cpp` 的
  `normalizeItemId` 改用共享库的 `isPluginScopedId` / `isIdOfPlugin` / `qualifyOwnedId`（取宽松规则：
  短名里带点也放行），`shortId` 用 `unqualifyOwnedId`。

验证：`pwsh -NoProfile -File tools/build_native.ps1 -Config Debug -WithTests` 成功；
`musicxx_pluginxx_test` 381 项全过；`musicxx_extern_plugin_test <output>/plugins` 572 项 1 失败
（`切换后设置页显示的速率随之变化`：本轮开始前就有，与这次改动无关）。

## musicxx 应用（34573bbb、4f097984、4fd7f5a5）

- O1 `MusicxxUiContentTransport.syncContents`：注册部分做差分（`sameAs`，没变的不再发
  `ContentRegistered`）；已有条目沿用原来的 `seq`（用位置当 seq 的话，重排后的表会把没变的内容也
  判成“变了的注册”）；
- L1 删掉 `ui/MusicxxUiContentPipeline.dart`，新增 `ui/ExternPluginUiPipeline.dart`：
  `ExternPluginUiPipeline_c.create()` 返回库的 `DefaultContentPipeline`（`capabilities` 用
  `ExternPluginUiCaps_c.caps()`、`normalize` 用 `normalizeContentPayload` 并在回调里先
  `ensureClientDefinition()`、`requireDocument: true`）；`ExternPluginStore._createUiHub` 改用它，
  注释里旧的 `{view: …}` 说法删掉；7 个测试文件的 `const MusicxxUiContentPipeline_c()` 改成
  `ExternPluginUiPipeline_c.create()`；
- L2 `ExternPluginUiParse.dart` 的 `normalize` / `isDocument` 委托库函数，删掉只内部用的 `unwrap`，
  `parse` 直接用 `normalizeContentPayload`；
- 测试：`extern_plugin_test.dart` 加“内容注册表整批同步只发变了的注册”（重复同步 / 换顺序不发、
  改字段只发那一条、少一份发注销）。

验证：`flutter test` 相关 7 个文件共 351 项，1 失败（`ExternPluginPlatform_c（平台能力）不可用原因：
系统拦截动态库时给面向用户的说明`，改动前就是这样：实现给的文案与断言要的文案不一致，与本轮无关）。

## 文档（D）

- `docs/zh-cn/design/ui-layer.md` §8.5 末尾加“两端内容运行时的差异（C++ `ContentRuntime` / Dart
  `ContentHub`）”：只有 Dart 有的（`SlotDeclared` / `SlotRevoked`、`setBackgroundRoutes`、
  `updatedAt` / `bytes`、`autoPump`、`registrationsOf`、`requestCount` 表），只有 C++ 有的
  （`Handle` + `scopeValid` / `scopeOf`、`cachedEntryOf`、`watchCount`、`activeCount`），以及
  `dispose()` 的差别；
- `docs/en/design/ui-layer.md` 同步同一段英文。

## 遗留事项

- O7 按复查结论不动：修完 O1 后只有真的重新注册才会清渲染记忆化。
- L6 按复查结论不抽共享函数：修完 O2 后差异只剩“通知到哪”。
- 两端运行时的差异只写进了 agentxx 的 UI 分层文档；库仓库 `docs/integration.md` 里“两端共同部分与差异”
  那一节没有跟着补这批细节。
- musicxx 原生测试没有为 X10（覆盖注册保留上一份结果）与 X2 / X3（实例不在时结束请求）加新用例：
  这两条要真实的插件注册流程才能走到，现有原生测试没有可重注册内容的示例插件。
