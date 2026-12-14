# 计划：插件界面架构复查后的整改

## 1. 背景

`resource/history/ui-arch-review/index.md` 的复查列出：agentxx 没接上内容运行时的值变化通知（自己又实现了一遍
`live` / `input` 规则）、运行时每次 `render` 都重算值指纹并为了字节数序列化整份结果、记忆化键不含作用域、
值变化会整槽清 memo（Dart）、agentxx 的求值管线与库同逻辑、动画判定与文档形状工具留在主程序。

不做的代价：两条“哪些值影响哪条内容”的规则继续各自维护，改一边漏一边；每条内容每次发布快照都重读全部值并
序列化；musicxx 的 Dart 默认管线与 C++ 不等价，新客户端接进来还得自己写一份。

约束：agentxx 未发布，内部接口可以破坏性改；musicxx 旧插件必须照常运行（只能新增能力，不能改已有行为）。

## 2. 现状调查

### 2.1 共享库内容运行时（C++：`include/pluginxx/ui/runtime.h`、`src/runtime.cpp`）

- `Impl::Memo`（`runtime.cpp:175`）：只有 `fingerprint` + `document`；指纹在 `Impl::render`（`:743-777`）里
  由 `rev` 与 `valuesFor(reg, scope)`（`:715`）的 `signatureOf`（`:120`）组成，每次 `render` 都重读全部
  inputs / watched / 引用到的值并序列化。作用域本身（`args` / `data` / `values`）不在指纹里。
- `Impl::applyResult`（`:817`）：`entry.bytes = bytesOf(change.json)`（`:859`）；`bytesOf`（`:135`）是
  `json.dump().size()`。C++ 侧没有任何地方读 `ContentEntry::bytes`（全仓 grep 只有 benchmark 里的同名结构字段）。
- `notifyVariableChanged`（`runtime.cpp:1155`）：按激活中的槽位重算 `depsOf(slot)` / `liveOf(slot)`，
  不记录“哪条内容脏了”。
- `setWatched`（`:469`）改 `watched` 后不清 `rendered`，靠每次重算指纹兜底。
- `syncSlotWatches`（`:496`）逐个 id 调 `options.variables->watch(id)`；`unsubscribeSlot`（`:547`）、
  `detachAll`（`:966`）逐个 `unwatch`；`ContentVariableReader`（`runtime.h`）只有单 id 的 `watch` / `unwatch`。
- `Impl::contentsOf`（`:303`）里的 `selectable` / `pageBackground` 取舍只有夹具与单测在用（agentxx 一律按
  `insert` 处理），本轮保留。

### 2.2 共享库内容运行时（Dart：`dart/lib/src/content_hub.dart`）

- `renderDocument`（`:1221-1251`）：`_valuesFor` → 指纹 `rev | signature(values)` → `_rendered`（`:504`）；
  `_RenderedDocument`（`:1592`）只有 `fingerprint` + `document`；`SlotScope`（`:363`）有 `args` / `values`
  （没有 `data`）。
- `_onVariableChanged`（`:874-892`）：命中就 `_invalidateSlotMemo(slot)`（`:1292`）把整个槽位的 `_rendered`
  删掉——同一槽位上没引用这个值的其它内容也会被重新解析。
- `_bytesOf`（`:1438`）用 `jsonEncode`；音乐客户端自省接口 `ExternAppCapabilities.dart:387` 读 `entry.bytes`，
  Dart 侧要保留这个字段。
- `_applyRegistered`（`:1337`）、`_applyResult`（`:1412-1426`）、`_dropSlotContents`、`_detachPlugin`、
  `_detachAll` 维护 `_rendered`。

### 2.3 agentxx 侧

- `ClientPluginManager::onBroadcastChanged`（`client_plugin_manager.cpp:4454-4516`）：内容部分遍历
  `uiContent_.contents()`，用 `contentTopics_` 分出 `painted`（`live` 命中）与 `regen`（`input` 命中），
  自己发快照、比较前后 JSON 再调 `uiAdapter_->onContentUpdated`。
- `contentTopics_` 由 `refreshContentTopics`（`client_plugin_ui_content.cpp:401`）填：`inputs` +
  `ui::refsOfDocument(lastJson)` 的 `all` / `live`；同时用于远端需求 `rebuildWatchDemand`
  （`:320-346`）与 `appendRuntimeWatchDemand`（`:348`）。
- 运行时已有同语义实现（`notifyVariableChanged` + `addSlotListener`），agentxx 全仓没有调用它们（除注释）。
- `UiContentVariables::watch/unwatch`（`:308-318`）每调一次就跑一遍 `rebuildWatchDemand()`。
- `ContentRenderPipeline`（`client_plugin_ui_binding.cpp:385-433`）与库的 `DefaultContentPipeline`
  （`runtime.cpp:74`）同逻辑，多一个 `resolvedText_`（`:414`）和 `calls_`。
- `resolveUiDocument`（`:115`）/ `resolveUiBlocks`（`:152`）用本地 `readerOf`（`:27`）、
  `hasValuePosition`（`:34`）、`shapeOf`（`:75`）；`hasUiAnimation(Json)`（`:253`）、
  `hasUiAnimation(Document)`（`:376`）是本地实现。
- `publishUiContentSnapshot`（`client_plugin_ui_content.cpp:495-628`）用 `uiContentPipeline_->calls()` 与
  `resolvedText()` 决定快照里的 `json` 文本与 `hasAnimation`。
- `ensureUiRuntimeSlot`（`:1108`）激活槽位；`detachUiSlotOnIo`（`:1155`）取消激活面板槽位。

### 2.4 共享库求值与判定（C++）

- `applyValues`（`value.h:148`）只求值；文档顶层 `broadcasts` / `vars` 由 agentxx 的 `shapeOf` 才去掉。
- `hasPerFrameValues(Item)`（`value.h:199`）只看每帧值；没有判 `Spinner.active` / `Collapse.loading` 的导出函数。
- `Item` 上已有 `valueNodes`、`active`（`item.h:475`）、`loading`（`item.h:474`）、`Document`（`item.h:883`）。
- `DefaultContentPipeline`（`runtime.cpp:74-110`）无求值文本与调用计数。

### 2.5 Dart 默认管线与 musicxx

- Dart `DefaultContentPipeline`（`content_hub.dart:318-350`）只 `bindVariables` + `parseDocument`（可带
  adapt），不跑 `$bind`（`applyBinds`）、不读文档 `broadcasts` 表。
- musicxx 应用 `MusicxxUiContentPipeline_c`（`lib/plugin/externPlugin/ui/MusicxxUiContentPipeline.dart`）
  手动做 `applyBinds` + `bindVariables`；`applyBinds`（`bind.dart:344`）没有广播表参数，表达式用完整 id。
- Dart `refs.dart` 的 `collectValueRefs(raw, table)` 已按广播表收集（与 C++ 一致）。

### 2.6 夹具与测试

- 共用夹具 `fixtures/content-runtime-basic.json`：运行器 `tests/test_runtime.cpp`（“运行时夹具与 Dart 同一份”）
  与 `dart/test/content_runtime_fixture_test.dart`；`expect` 支持 `requestCount` / `activeCount` / `watchCount` /
  `renderCalls` / `hasContent` / `hasError` / `texts` / `contents`。
- C++ 单测在 `tests/test_runtime.cpp`（`Fixture` + `TestVariables` + `CountingPipeline`）；Dart 在
  `dart/test/content_hub_test.dart`。
- 共享库 C++ 独立构建：新建临时目录，`-DCXX_PLUGINXX_UI_BUILD_TESTS=ON`，
  `-DCMAKE_PREFIX_PATH=D:/0Acoolight/Program/flutter/mymusic/package_extend/musicxx_extern_plugin/.native/build/windows-debug/musicxx-extern-plugin-install`
  （上一轮的构建方式），产物 `cxx_pluginxx_ui_tests.exe`。

## 3. 方案

### 批次 1：共享库运行时（C++ + Dart）的记忆化与批量订阅

文件：`include/pluginxx/ui/runtime.h`、`src/runtime.cpp`、`dart/lib/src/content_hub.dart`、
`tests/test_runtime.cpp`、`dart/test/content_hub_test.dart`、`fixtures/content-runtime-basic.json`、`docs/integration.md`。

1. **作用域进记忆化（C++）**：`Impl::Memo` 增 `rev` 与作用域快照（`scopeArgs` / `scopeData` / `scopeValues`）；
   `Impl::render` 比较 `rev`、三个作用域 JSON（`==`）与指纹；作用域为空时按空对象存。
2. **脏标记（C++）**：`Impl` 增 `std::set<std::string> dirty`；
   - `notifyVariableChanged` 里：对激活中的槽位，逐条内容检查 `inputs` / `watched` / `refs[itemId].all`
     是否含该 id，命中就 `dirty.insert(itemId)`；
   - `setWatched` 命中一条内容后 `dirty.insert(itemId)`；
   - `applyResult` / `applyRegistered` / 注销（`applyChange` 的 `Unregistered` 分支）/ `detachPlugin` /
     `detachAll` / `setSelected` 同步清掉对应 `dirty`（这些地方已经清 `rendered`）；
   - `Impl::render` 开头：若 memo 存在、`rev` 相同、作用域相同、且 `!dirty.count(itemId)` → 直接返回
     memo 文档，不读值、不构造值表、不算指纹；需要重算时算完清掉 `dirty`。
3. **Dart 同步**：`_RenderedDocument` 增 `rev`、`scopeArgs`、`scopeValues`；新增 `_sameJson(a, b)` 深度比较；
   `ContentHub` 增 `Set<String> _dirty`；
   - `_onVariableChanged`：不再调 `_invalidateSlotMemo(slot)`；对每个激活槽位里引用该 id（`inputs` / `watched` /
     `_refs[].all`）的内容 `_dirty.add(itemId)`，然后照旧 `_notifySlot` / `_requestSlot`；
   - `renderDocument`：`!_dirty.contains(itemId)` 且 `rev`、作用域相同 → 直接返回 `cached.document`；
   - `_applyRegistered` / `_applyResult` / `_dropSlotContents` / `_detachPlugin` / `_detachAll` /
     `setWatchedInputs` 维护 `_dirty`（与清 `_rendered` 同步）。
4. **去掉 `bytesOf` 的整份序列化**：C++ 删 `ContentEntry::bytes` 字段、`Impl::applyResult` 的赋值与 `bytesOf`
   （C++ 无读者）；Dart 保留 `bytes`（音乐客户端自省接口读它），注释说明两端差异。
5. **订阅批量**：`ContentVariableReader` 增 `virtual void watchMany(const std::vector<std::string>& ids)` 与
   `unwatchMany`（默认逐个调 `watch` / `unwatch`）；`syncSlotWatches` 把新增集合一次 `watchMany`、退订集合一次
   `unwatchMany`；`unsubscribeSlot`、`detachAll` 用 `unwatchMany`。
6. **夹具新用例**：同一槽位两条内容，只有第一条引用 `plugin.demo.level`；改值 → `render` →
   `renderCalls` 只增加 1（第二条不重解析）。两端运行器不改代码即可跑（`value` + `render` + `renderCalls` 都已有）。
7. **单测**：C++ 加“换作用域 args 重新解析、同样的作用域复用文档”“值没变、没脏时不读值（替身计数）”
   “watchMany 一次收多个 id”；Dart 加对应用例（作用域复用、只重算被引用的那条）。
8. **文档**：`runtime.h` 上 `render` 的注释补充“作用域参与记忆化、没变化时不重读值”；`docs/integration.md`
   增一节“两端共同部分与差异”（C++ 没有 `updatedAt` / `SlotDeclared` / `autoPump` / `bytes`，Dart 没有
   `setRoute` 之外的细节按现状列）。

验证：独立构建的 `cxx_pluginxx_ui_tests`；`cd dart && dart analyze && dart test`。

### 批次 2：求值保形、默认管线文本、动画判定下沉到库（C++）+ agentxx 删除自写件

文件：`include/pluginxx/ui/value.h`、`src/value.cpp`、`include/pluginxx/ui/runtime.h`、`src/runtime.cpp`、
`tests/test_value.cpp`、`tests/test_runtime.cpp`；agentxx `client_plugin_ui_binding.{h,cpp}`、
`client_ui_surface.cpp`、`client_plugin_ui_content.cpp`、`client_plugin_manager.h`。

1. 库导出 `utilxx_base::Json applyDocumentValues(const utilxx_base::Json& raw, const ValueContext& context,
   const BroadcastTable& table = {}, ValueReport* report = nullptr)`：没有值位置时原样返回；有则 `applyValues`
   后按原文形态处理（原文是对象 → 去掉顶层 `broadcasts` / `vars`；数组原样）。内部实现
   `hasValuePositions` / `dropTopLevelTables`（从 agentxx 搬来，不再由 agentxx 自己写）。
2. `DefaultContentPipeline`：`render` 改走 `applyDocumentValues`；新增 `const std::string& resolvedText() const`、
   `std::uint64_t calls() const`；规则与现有 agentxx 管线一致（没调 `render` 时 `resolvedText()` 为空；求值结果
   与原文字节相同也留空；每次 `render` 调用 `calls()` +1）。`runtime.h` 注释更新。
3. 库导出 `bool runsAnimation(const utilxx_base::Json& node)` 与 `bool runsAnimation(const Document& document)`：
   把 agentxx 的 `hasUiAnimation` 两个重载搬进 `value.cpp`（每帧节点 → `isPerFrameKindName`；`Spinner` 的
   `active`（缺省 true）；`Collapse.loading`；遍历 `blocks` / `child` / `children` / `custom` / `header` /
   `footer` / `toolbar` / `fallback` / `client` 与任意嵌套的值位置）。
4. agentxx：
   - `client_plugin_ui_binding.cpp`：删 `ContentRenderPipeline`、`hasValuePosition`、`shapeOf`、`hasUiAnimation`
     两个重载；`resolveUiDocument` / `resolveUiBlocks` 改调 `pluginxx::ui::applyDocumentValues`；头文件删对应声明；
   - `client_plugin_ui_content.cpp`：`uiContentPipeline_` 改 `std::unique_ptr<pluginxx::ui::DefaultContentPipeline>`
     （`nullptr` 取值器，值由运行时给）；`hasUiAnimation(*document)` 改 `pluginxx::ui::runsAnimation(*document)`；
   - `client_ui_surface.cpp`：`hasUiAnimation(out.resolved)` 改 `pluginxx::ui::runsAnimation(out.resolved)`；
   - `client_plugin_manager.h`：前置声明与成员类型同步（`namespace pluginxx::ui { class DefaultContentPipeline; }`）。
5. 测试：`test_value.cpp` 加 `applyDocumentValues`（无值位置原样、对象去表、数组原样）与 `runsAnimation`
   （每帧节点 / Spinner / Collapse / 嵌套）用例；`test_runtime.cpp` 验 `DefaultContentPipeline` 的
   `resolvedText` 与 `calls`；agentxx 回归 `client_plugins`。

验证：库单测 + Dart 不受影响（Dart 不改）；agentxx `--quick all` + `client_plugins` / `tui_*` / `ui_*`。

### 批次 3：agentxx 接上运行时通知链路

文件：`agent/lib/include/agentxx/plugin/client_plugin_manager.h`、`client_plugin_manager.cpp`、
`client_plugin_ui_content.cpp`、库 `include/pluginxx/ui/runtime.h` / `src/runtime.cpp`（`refsOf`）、
`agent/test/plugin/test_client_plugins.cpp`。

1. 库新增 `const ValueRefs* refsOf(std::string_view itemId) const`（返回运行时记的最近结果引用集，没结果返回空）。
2. 运行时槽位监听：
   - 新增成员 `std::map<std::string, std::uint64_t, std::less<>> uiSlotListeners_`、
     `std::set<std::string, std::less<>> uiPendingSlots_`、`bool uiValueNotifying_ = false`；
   - `ensureUiRuntimeSlot` 在 `activate` 之后 `uiRuntime().addSlotListener(slot, ...)`（回调里只在
     `uiValueNotifying_` 时记 `uiPendingSlots_`），记下 listener id；`detachUiSlotOnIo` 移除监听。
3. `onBroadcastChanged`（`client_plugin_manager.cpp:4454`）：
   - 删掉 `contentTopics_` 的 `painted` / `regen` 两段循环；
   - 改为：有 `uiRuntime_` 且有内容时，先取 `before = uiContentSnapshot()`，`uiPendingSlots_.clear()`，
     `uiValueNotifying_ = true` → `uiRuntime_->notifyVariableChanged(id)` → `uiValueNotifying_ = false`；
     若 `uiPendingSlots_` 非空：`publishUiContentSnapshot()`，取 `after`，对这两个槽位上 `json` 变了的条目录
     `uiAdapter_->onContentUpdated(slot, shortId)`（与原 `painted` 比较一致）。
4. `contentTopics_` 精简为远端需求集合：
   - `refreshContentTopics`（`client_plugin_ui_content.cpp:401`）只填 `all`：`inputs` ∪
     `uiRuntime().refsOf(fullId)->all`（工具行内容不进入运行时，仍按原样用 `ui::refsOfDocument`？——工具行内容
     不生成快照也不入运行时，`contentTopics_` 对它们只影响远端需求，可保留 `refsOfDocument` 作为兜底）；
   - `UiBindTopics` 结构保留（overlay / 装饰仍用 `all` / `live`）；内容的 `live` / `input` 不再填。
5. `UiContentVariables` 增 `watchMany` / `unwatchMany` 覆盖：把 id 集合批量写进 `watched_` 后只调一次
   `rebuildWatchDemand()`。
6. 测试：`client_plugins` 全量回归（1164 个）；补用例：同一条广播只让引用它的内容重画（没引用的不调
   `onContentUpdated`）；`watch` 需求在一次激活里只重建一次（可用 `watchBroadcasts` 调用次数或已有用例约束）。

验证：agentxx `--quick all`、`client_plugins`、`plugin_runtime`、`ffi_c_api`、`tui_*`、`ui_*`。

### 批次 4：Dart 默认管线对齐、musicxx 管线收缩与收尾

文件：共享库 `dart/lib/src/bind.dart`、`content_hub.dart`、`pluginxx_ui.dart`、`dart/test/*`；
musicxx `lib/plugin/externPlugin/ui/MusicxxUiContentPipeline.dart`；两个仓库的子模块指针、musicxx 应用的包指针；
文档 `CHANGELOG.md`、`docs/integration.md`、`docs/zh-cn/design/ui-layer.md`。

1. Dart `applyBinds`（`bind.dart:344`）增可选参数 `Map<String, String> broadcasts = const {}`：表达式根名在表里
   时按表把它当广播短名（取 `values[表里的 id]`），`refs` 记广播 id（与 C++ `collectValueRefs` 一致）；
2. 新增 Dart `applyValues(Object? raw, Map<String, Object?> values, {Map<String, String> broadcasts = const {}})`：
   先 `applyBinds` 再 `bindVariables`，合并 `missing` / `refs` / `problems`（与 C++ `applyValues` 同名同义）；
3. Dart `DefaultContentPipeline`（`content_hub.dart:318`）：用文档的 `broadcasts` 表（`broadcastTableOfJson`）
   调 `applyValues`，没有值位置时原文解析；已设 `capabilities` 照旧 adapt；
4. musicxx `MusicxxUiContentPipeline_c`：改成“取 `broadcasts` 表 → `applyValues` → `isDocument` 判断 →
   `ExternPluginUiParse_c.parse` → `ExternPluginUiCaps_c.adapt`”；旧插件不写 `$bind` / 短名时行为不变；
5. 子模块指针与收尾提交：共享库 → agentxx 子模块指针 → musicxx 包子模块指针（本地 fetch）→ musicxx 应用包指针；
6. 文档：共享库 `CHANGELOG.md` 记新增导出与行为；`docs/integration.md` 补 `applyValues` 与两端差异；
   agentxx `docs/zh-cn/design/ui-layer.md` §8.5 补“值变化走运行时通知、作用域参与记忆化”，英文对应章节检查；
7. `work.md` 每批更新，收尾写结论。

验证：共享库 Dart `dart analyze && dart test`；musicxx 包 `flutter analyze`、
`flutter test test/ui_*.dart`；musicxx 应用 `flutter test test/modules/extern_plugin*.dart`；
agentxx 全量构建 + 相关测试模块；`git ls-files --eol` 抽查改过的文件为 `w/lf`。

## 4. 边界与兼容

- 共享库 C++：删 `ContentEntry::bytes`（agentxx 无人读，库单测无人读，musicxx C++ 不链接运行时）；
  新增 `applyDocumentValues` / `runsAnimation` / `DefaultContentPipeline::resolvedText` / `calls` /
  `ContentRuntime::refsOf` / `ContentVariableReader::watchMany` 均为只增；`ContentPipeline::render` 签名不变。
- 共享库 Dart：`applyBinds` 新参数有默认值；`DefaultContentPipeline` 行为增强（旧行为是它的子集）；
  Q：`DefaultContentPipeline` 处理 `$bind` 后，已有 Dart 测试里有没有依赖“不处理 `$bind`”的？实施时先跑测试核对。
- agentxx：删除 `ContentRenderPipeline` 与 `hasUiAnimation` 是内部改动（头文件在 `src/plugin` 内，不是公开安装头）。
- musicxx：只增能力；示例插件、文档不改行为。
- 夹具：现有用例不改断言；只追加新用例。

## 5. 验证

- 共享库 C++：临时目录 `...\ui-build` 配置 + 构建，跑 `cxx_pluginxx_ui_tests.exe` 全量；
- 共享库 Dart：`cd agent/third_party/cxx_pluginxx_ui/dart && dart analyze && dart test`；
- agentxx：`cmd /c "agent\script\windows_debug_build.bat --quick all"`；
  `agentxx_test --log-level warn client_plugins boundaries ffi_c_api plugin_runtime plugin_sdk plugin_bridge`、
  `tui_*`、`ui_snapshot ui_capabilities ui_items ui_kit`；
- musicxx 包：`flutter analyze`、`flutter test test/ui_model_test.dart test/ui_slots_test.dart
  test/ui_slot_define_example_test.dart test/ui_variables_broadcast_test.dart`、
  `dart run tools/gen_contract.dart --check`（没改生成器应无变化）；
- musicxx 应用：`flutter test test/modules/extern_plugin_test.dart` 等 extern_plugin 测试（已知那条“不可用原因”
  预存失败仍会失败，与本次无关）；
- 编码：`git ls-files --eol` 查看改过的文件为 `w/lf`。

## 6. 风险

- **脏标记漏置**：作用域、值、注册、结果任何变化没让 memo 失效就会显示旧内容。兜底：夹具与单测覆盖主要路径；
  出问题时把短路改回“每次重算指纹”（行为回到现在，只损失性能）。
- **agentxx 通知链路改动**：`client_plugins` 有 1164 个用例，易受影响。做法上只让槽位监听器在
  `notifyVariableChanged` 期间接管（其余路径照旧显式发布与通知），减少行为面。
- **Dart 与 C++ 夹具不一致**：两端每批一起跑夹具。
- **musicxx 管线换 `applyValues`**：表达式短名解析是新增能力；用 Dart 单测 + musicxx 包/应用测试核对旧行为不变。
