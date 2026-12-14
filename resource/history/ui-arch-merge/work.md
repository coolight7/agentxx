# 实施记录

## 进度

- [x] 批次 A：引用订阅下沉（共享库 C++ / Dart、夹具、agentxx 去掉 `setWatchedInputs`）
- [x] 批次 B：agentxx 快照出 `Document` + 记忆化 + TUI 去掉每帧解析/适配
- [ ] 批次 C：agentxx 面板挂载驱动
- [ ] 批次 D：agentxx 四套界面求值样板合并
- [ ] 批次 E：musicxx 示例与文档（`inputs` 只写生成要读的）
- [ ] 批次 F：kit 生成脚本合一份

## 记录

### 批次 A

共享库 `cxx_pluginxx_ui`（提交 `f4964ce` 内容运行时: 结果里引用到的值自动订阅）：

- `include/pluginxx/ui/value.h` / `src/value.cpp`：新增 `broadcastTableOfJson(raw)`：取顶层 `broadcasts`
  （兼容旧键 `vars`），只收 `string → string`，跳过固定名 `local`；
- `src/runtime.cpp`：
  - `Impl` 新增 `refs`（内容全名 → `ValueRefs`）；
  - 新增 `syncSlotWatches(slot)`：订阅集合 = `inputs ∪ watched ∪ refs.all`（去掉 `scope:`），与
    `slotWatched` 求差集；替换原来的 `subscribeSlot` / `releaseUnusedWatches`；
  - `applyResult` 成功后用 `collectValueRefs(json, broadcastTableOfJson(json))` 记引用，`all` 变了才重算订阅；
  - `notifyVariableChanged`：`inputs` 通知 + 请求；`watched ∪ refs.live` 只通知；
  - `valuesFor` 加上 `refs.all`；`applyRegistered` / `activate` / `setWatched` 一律走 `syncSlotWatches`；
  - `Unregistered` / `detachPlugin` / `detachAll` 清 `refs` 后重算（`detachAll` 清空订阅表）；
- `include/pluginxx/ui/runtime.h`：`watched` 改成“主程序显式声明”，`notifyVariableChanged` /
  `setWatchedInputs` 注释同步；
- Dart：新增 `dart/lib/src/refs.dart`（`ValueRefs`、`broadcastTableOfJson`、`collectValueRefs`，与 C++
  `RefWalker` 同规则）；`content_hub.dart` 加 `_refs` / `_syncSlotWatches` / `_liveOf`，删掉
  `_subscribeSlot` / `_releaseUnusedWatches`，`_onVariableChanged` 三态，`_valuesFor` 加 `refs.all`，
  `_detachAll` 改为按回调直接退订并清 `_slotWatchedDeps`；`pluginxx_ui.dart` 导出 `refs.dart`；
- 测试：C++ `tests/test_runtime.cpp` 新增“结果里引用的值自动订阅”“插件卸载退掉结果引用到的订阅”
  （共 133 个用例）；夹具 `fixtures/content-runtime-basic.json` 新增“结果里引用的值自动订阅，
  follow: false 的不重画”；Dart 新增 `dart/test/refs_test.dart`（9 个用例）；
- 文档：`CHANGELOG.md`、`docs/integration.md` 里“只重画的订阅”改成“结果里引用到的值自动订阅”。

agentxx：

- `agent/lib/src/plugin/client_plugin_ui_content.cpp`：`refreshContentTopics` 去掉
  `uiRuntime().setWatchedInputs(...)`（订阅由运行时从生成结果里收）；子模块指针升到 `f4964ce`。

验证：

- 共享库：`agentxx-ui-build.bat` 通过；`cxx_pluginxx_ui_tests` 133 个用例 0 失败；
- Dart：`dart analyze` 无问题；`dart test` 188 个用例通过；
- agentxx：`windows_debug_build.bat --quick all` 通过；`agentxx_test client_plugins` passed=1148 failed=0；
  `agentxx_test boundaries` passed=22 failed=0。

### 批次 B

共享库 `cxx_pluginxx_ui`（提交 `b50226d` 内容运行时: 渲染返回共享文档，默认管线按文档广播表求值）：

- `include/pluginxx/ui/runtime.h` / `src/runtime.cpp`：`render` 改为返回
  `std::shared_ptr<const Document>`（记忆化按对象指针判“变没变”）；新增
  `render(entry, const UiScope* scope)` 让主程序按内容给作用域；新增 `cachedEntryOf(slot, itemId)`
  取缓存条目而不拷贝；
- `DefaultContentPipeline::render` 用 `broadcastTableOfJson(json)` 把表达式里的短名换成广播 id
  （与 `collectValueRefs` 用同一张表，否则自动订阅的值在默认管线下求不出来）；
- `tests/test_runtime.cpp`：“默认管线按文档广播表求值”、渲染记忆化同对象断言（共 134 个用例）；
  `CHANGELOG.md` 补两条。

agentxx：

- `agent/lib/include/agentxx/plugin/client_ui_content.h`：`ClientUiContentView.parsed`（JSON）→
  `std::shared_ptr<const pluginxx::ui::Document> document`；
- `agent/lib/src/plugin/client_plugin_ui_binding.{h,cpp}`：新增 `ContentRenderPipeline`（内容求值管线，
  与默认管线同一套规则，同时留下求值后的 JSON 文本与调用计数）、`hasUiAnimation(const Document&)`；
- `agent/lib/src/plugin/client_plugin_ui_content.cpp`：`publishUiContentSnapshot` 改走
  `uiRuntime().cachedEntryOf` + `render(*entry, &scope.shared())`，按 `document` 指针缓存 JSON 文本与
  动画标记（文档没变不重算）；`pushUiContent` 把推来的结果也交给运行时；删除 `hasAnimationBlock`；
- `agent/lib/include/agentxx/plugin/client_plugin_manager.h`：新增 `uiContentPipeline_` 与
  `uiContentViewCache_`（`CachedContentView`）；
- TUI：`status_bar.cpp` / `agent_tui.cpp` 直接用 `content.document->blocks`（去掉 `parseBlocks`）；
  `UiContentKey` 加 `document` 指针（值变了但 `rev` 没变时面板/Info 也能刷新）；
- 测试：`test_tui_widget.cpp` 的快照夹具改出 `Document`；`test_client_plugins.cpp` 四处 `.parsed` 改
  `document`（其中规划段落用 `dumpDocument` 写回 JSON 再按旧字段断言）；
- 文档：`docs/zh-cn/design/ui-layer.md` §8.5 与 `docs/en/design/ui-layer.md` §8.5 同步。

与计划不同的地方：

- 工具行内容仍留在快照的 `contents` 里（`document` 为空、`json` 为空）：快照被用来读工具行的标题等
  元数据（`test_client_plugins` 的 28.2 查 `contentsOn(kClientUiSlotTool)`），且它们不参与文档渲染；
- TUI 仍每帧 `adaptItems`（在 `renderItems` 里）：每帧值要写回适配后的副本，适配产物必须每帧一份，
  所以本批只去掉了每帧 `parseBlocks`。

验证：

- 共享库：`cxx_pluginxx_ui_tests` 134 个用例 0 失败；
- agentxx：`windows_debug_build.bat --quick all` 通过；`client_plugins` 1148 通过；
  `tui_widget` 217 通过；`tui_ui_items` / `tui_sidebar` / `tui_surface` / `tui_form` / `tui_tool_header` /
  `tui_stream` / `tui_model` / `ui_snapshot` / `ui_capabilities` / `ui_items` / `ui_kit` /
  `tui_theme` / `tui_context_overlay` / `tui_input` / `tui_scroll` / `tui_lazy_view` /
  `tui_settings` / `interrupt_ui` 共 8471 条断言通过；`boundaries` 22 通过；`ffi_c_api` 552 通过；
  `plugin_runtime` / `plugin_sdk` / `plugin_bridge` 通过。
