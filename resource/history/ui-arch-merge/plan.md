# 计划：插件界面架构合并

## 1. 背景

两侧（agentxx 终端/FFI、musicxx Flutter）共用 `cxx_pluginxx_ui` 的描述层与内容运行时，但"内容 → 可渲染模型"
和"值订阅"这两段各做各的，代价已经能看见：

- musicxx 的插件契约要求把界面里 `$bind` 的每个名字都写进 `inputs`（`plugins/example_js_playing_slots/slots.js:120`），
  于是一个值变化就要跑一次生成函数 + 重解析；`minIntervalMs` 只能压频率，还会丢中间状态；
- agentxx 每次值变化都重建整份快照（对所有内容重新求值 + 深拷贝 + 重解析，`client_plugin_ui_content.cpp`
  的 `publishUiContentSnapshot`），TUI 渲染时又每帧 `parseBlocks`（`status_bar.cpp:139`）与 `adaptItems`
  （`ui_components.cpp:1456`）；
- agentxx 一注册就自动激活位置（`ensureUiRuntimeSlot`），没打开的面板也在生成内容；
- 共享库里的 `ContentRuntime::render`（按 `(rev, values)` 记忆化）在 agentxx 完全没被调用，
  内容运行时的"渲染"那半在 C++ 侧没有复用。

不做的代价：音乐侧继续为每次绑定变化重新生成；终端侧继续每帧解析；两端对同一个 `inputs` 字段的理解继续分叉。

## 2. 现状调查

### 2.1 共享库

- `include/pluginxx/ui/runtime.h` / `src/runtime.cpp`
  - `ContentRegistration{inputs, watched}`：`inputs` 触发重新生成，`watched` 只通知重画；订阅由 `subscribeSlot` 建立，
    `setWatchedInputs` 供宿主改 `watched`，`releaseUnusedWatches` 在注销时退订；
  - `notifyVariableChanged`：命中 `inputs` → 通知 + 请求；命中 `watched` → 只通知；
  - `valuesFor`：`inputs ∪ watched`（渲染求值用的值表）；
  - `applyResult`：失败保留上一份、`rev` 小于已缓存就丢弃；
  - `render(entry, scope)`：按 `rev|values-signature` 记忆化 → `pipeline->render`；
  - `DefaultContentPipeline::render`：`values` 里查得到就用，查不到再问 `reader_`（构造时传，默认为空）；
  - 没有"从结果 JSON 反推引用"的逻辑。
- `include/pluginxx/ui/value.h` / `src/value.cpp`
  - `collectValueRefs(raw, table) → ValueRefs{all, live}`：`RefWalker` 走 JSON，`idOfName` 把表达式根名按
    `BroadcastTable`（名字 → 广播 id）映射成 id，`$bind` 的 `follow:false` 只进 `all`；
  - 每帧节点的 `name` / `source` 只进 `all`；字符串里的 `{id}` 插值进 `all + live`；
  - 没有"从文档顶层 `broadcasts` / `vars` 取表"的公开函数（agentxx 自己写了 `tableOfDocument`）。
- Dart `dart/lib/src/content_hub.dart`
  - `_subscribeSlot` / `_unsubscribeSlot` / `_watchVariable`：与 C++ 同形，但只认 `inputs` 与 `watched`；
  - `_onVariableChanged`：命中 `inputs` 通知 + 请求，命中 `watched` 只通知；
  - `_valuesFor`：`inputs ∪ watched`；
  - `DefaultContentPipeline.render`：只 `bindVariables(json, values)`，没有取值器兜底；
  - 没有 `collectValueRefs`（`bind.dart` 的 `applyBinds` 只回表达式根名，不是广播 id，也不分 live）。

### 2.2 agentxx

- 内容路径 `agent/lib/src/plugin/client_plugin_ui_content.cpp`
  - `registerUiContent`：写 `uiContent_`（`pluginxx::host::UiRegistry`，同时是插件可见的 `<app>.ui` 数据源）→
    `ensureUiRuntimeSlot` → `applyChange(registered)` → `refreshContentTopics`（算 `UiBindTopics{input, live, all}`，
    调 `setWatchedInputs(live)`）→ `publishUiContentSnapshot`；
  - `dispatchUiGeneration` / `finishUiGeneration`：生成走插件线程，结果先 `buildContentPayload`（镜像 + rev），
    再 `applyChange(result)` 给运行时；
  - `publishUiContentSnapshot`：遍历**全部**内容，`resolveUiDocument`（按当前广播值求绑定）+ `parseSafe` 出
    `ClientUiContentView{json, parsed, data, rev, hasAnimation}`，整份新快照替换；
  - `onBroadcastChanged`（`client_plugin_manager.cpp:4452`）：`uiRuntime().notifyVariableChanged(id)` +
    按 `contentTopics_.live` 收集 `painted` → `publishUiContentSnapshot` → 比较 JSON 后通知适配器。
- 渲染消费点
  - `status_bar.cpp:139`：每次渲染 `parseBlocks(content->parsed)`；
  - `agent_tui.cpp:394`：`parseBlocks` 喂表单；
  - `ui_components.cpp:1456`：`adaptItems(blocks)` 在渲染路径上；
  - `overlays.cpp:3109/3145`：弹窗打开时解析（可接受）。
- 其余界面（各自一套"求值 → 比较 → 换 rev → 通知"）
  - `refreshOverlay`（`client_plugin_manager.cpp:4511`）、`refreshToolDecor`（4534）、`refreshToolRows`（4581）。
- FFI：`agent/lib/src/ffi/ffi_client_plugin.cpp` 的 `snapshotJson` / `contentJson` / `requestContent`；
  导出 `agentxx_ffi_client_ui_snapshot|content|request`（`agent/lib/ffi_symbols.map:41-49`）。
- 挂载：`ensureUiRuntimeSlot` 一注册就 `activate`，永不 `deactivate`；`uiRuntimeSlots_` 只增不减。

### 2.3 musicxx

- 应用 `lib/plugin/externPlugin/MusicxxUiContentTransport.dart:212` 把插件框架的内容注册翻译成
  `ContentRegistration{inputs: content.inputs, …}`（不做任何引用推导）；
- 应用 `lib/plugin/externPlugin/ui/MusicxxUiContentPipeline.dart`：`applyBinds(json, values)` + `bindVariables` +
  `parseDocument` + `ExternPluginUiCaps_c.adapt`，值只有 `values`；
- 浮层 `lib/plugin/externPlugin/ui/ExternPluginUiOverlay.dart:546`：槽位 `musicxx.ui.overlay` + `hub.activate(ids:[…])`，
  已经是挂载驱动，可作 agentxx 的参照；
- 变量可用性 `MusicxxUiVariables.dart` 的 `isAvailableOn` / 槽位表 `MusicxxUiSlots.dart:scopeVariablesOf`；
- 旧插件契约：`plugins/example_js_playing_slots/slots.js:120` 的注释要求绑定名字写进 `inputs`。

## 3. 方案

### 批次 A：引用订阅下沉（共享库）

1. `include/pluginxx/ui/value.h` 新增 `BroadcastTable broadcastTableOfJson(const Json& raw)`：取顶层 `broadcasts`，
   兼容旧键 `vars`，只收 `string → string`；`src/value.cpp` 实现。
2. `src/runtime.cpp`
   - 新增 `std::map<std::string, ValueRefs> refs_`（内容全名 → 引用）；
   - 新增 `syncSlotWatches(slot)`：按"当前注册 + 结果引用"算出应订阅的 id 集合，与 `slotWatched` 求差集订阅 / 退订；
     用它替换 `subscribeSlot` 里的增量逻辑、`setWatched` / `applyRegistered` / `releaseUnusedWatches` 里的各处手工差集；
   - `applyResult` 成功后：`refs_[itemId] = collectValueRefs(json, broadcastTableOfJson(json))`，变化时 `syncSlotWatches(slot)` + 通知；
   - `notifyVariableChanged`：`inputs` → 通知 + 请求；`watched ∪ refs.live` → 只通知；
   - `valuesFor`：`inputs ∪ watched ∪ refs.all`；
   - `unregistered` / `pluginDetached` / `allDetached`：清 `refs_` 并重新同步。
3. Dart `content_hub.dart` + 新文件 `dart/lib/src/refs.dart`
   - `collectValueRefs(raw, table) → ValueRefs{all, live}`：与 C++ `RefWalker` 同语义（`{"var": …}`、`$bind`
     `follow`、字符串插值、每帧节点的 `name`/`source`）；
   - `ContentHub`：`_refsByItem` + `_syncSlotWatches` + 三态 `_onVariableChanged` + `_valuesFor` 扩到 `refs.all`；
   - `setWatchedInputs` 保留（显式覆盖）。
4. 测试
   - C++ `tests/test_runtime.cpp`：新增"结果里引用的值自动订阅，变化只重画"与"`follow:false` 能求值但不重画"；
   - 夹具 `fixtures/content-runtime-basic.json`：新增一例（两端运行器都要支持结果里带 `broadcasts` + `$bind`）；
   - 现有 `watched` 用例保留（宿主显式声明仍然有效）。
5. agentxx：`refreshContentTopics` 不再调 `setWatchedInputs`（运行时自动算），`contentTopics_.live` 继续用于界面侧重算判断。

验证：`cxx_pluginxx_ui_tests`、`dart test`、`dart analyze`；agentxx `client_plugins`。

### 批次 B：agentxx 快照出文档（记忆化）

1. `agent/include/agentxx/plugin/client_ui_content.h`：`ClientUiContentView.parsed`（JSON）→
   `std::shared_ptr<const pluginxx::ui::Document> document`；`json` 文本保留（FFI 用）。
2. `publishUiContentSnapshot`：走运行时的 `entryOf` + `render`（`Handle` 取 `uiRuntimeSlots_[slot]`），
   得已求值、已记忆化的 `Document`；工具行内容（`agentxx.client.tool`）不再进快照的 `contents`；
   推快照时按 TUI 能力 `adaptItems` 一次，TUI 渲染直接用。
3. TUI 消费点去掉 `parseBlocks` / `adaptItems`（`status_bar.cpp`、`agent_tui.cpp`、`ui_components.cpp`）。
4. `hasAnimation` 改为走 `Document` 判断。

验证：`client_plugins`、`tui_form`、`tui_ui_items`、`tui_surface`、`tui_sidebar`、`tui_tool_header`；全量 `agentxx_test`。

### 批次 C：agentxx 面板挂载驱动

1. `ClientPluginManager` 新增
   - `void attachUiSlot(std::string_view slot);` / `void detachUiSlot(std::string_view slot);`（引用计数，
     `slot → 次数`，最后一次走掉时 `runtime_.deactivate`）；
   - 策略：`status` / `info` / 插件声明的位置保持"注册即激活"（现在由 `ensureUiRuntimeSlot` 做），
     `panel` 只在 `attachUiSlot` 之后才激活；
2. TUI：面板打开 / 关闭时 attach / detach（`agent_tui` / `tui_sidebar_content` 的打开关闭点）。
3. 工具行不走（按调用生成）。

验证：`client_plugins` 新增"没 attach 时不请求，attach 后请求一次"；`tui_*`。

### 批次 D：agentxx 四套界面的求值样板合并

1. 新增 `agent/lib/src/plugin/client_ui_surface.{h,cpp}`：`ClientUiSurfaceState`
   （`resolve(reader, json, scope, payload?, surface)` → 与上一次比较 → `rev` +1 → `dirty` 回调），
   带 `hasAnimation`；
2. `refreshOverlay` / `refreshToolDecor` / `toolRenderCache_` 的"结果变了才换版本"改用它；
3. 内容侧不再需要 `painted` 的比较（批次 B 后由渲染记忆化 + 适配器比较快照文本）。

验证：`client_plugins` 的 overlay/decor 用例、`tui_form`、全量。

### 批次 E：musicxx 只写生成要读的 inputs

1. 示例插件 `plugins/example_js_playing_slots/slots.js` 的 `inputs` 瘦身（保留生成函数真正读的），
   文档说明"界面里 `$bind` 的名字不用再写进 `inputs`"；
2. 应用侧不做代码改动（`MusicxxUiContentPipeline_c` 已经只吃 `values`，批次 A 后 `values` 会含引用）；
3. 兼容：旧插件仍把绑定名字写进 `inputs`，行为不变（只是生成次数多）。

验证：musicxx 包单测；应用内容相关 7 个测试文件；示例插件跑一次。

### 批次 F：kit 生成脚本合一份

1. 库 `tool/gen_ui_kit.ps1`（或复用 `tools/gen_ui.dart` 的参数）接受 `-KitDef` / `-BlocksDef` / 输出路径；
2. agentxx `agent/script/gen_ui_kit.ps1` 与 musicxx `tools/gen_ui_kit.ps1` 只保留参数与调用；
3. 两侧重新生成产物并比对无差异。

## 4. 边界与兼容

- 库：`ContentRegistration.watched`、`setWatchedInputs` 保留；新增行为是"结果落地后自动补订阅"，
  宿主显式设置的 `watched` 仍然生效（并集）；`render` / `contentsOf` / `entryOf` 签名不变。
- agentxx：快照 `ClientUiContentView.parsed` → `document` 属破坏性改动（未发布）；
  FFI 的 `snapshotJson` 仍带 `json` 文本与 `rev`，外部壳子不受影响；挂载是宿主内部行为，FFI 不新增导出。
- musicxx：旧插件不改也能跑；新插件少写 `inputs` 后，绑定值靠自动订阅重画。
- 两端夹具保持"一份用例两边跑"，新增用例不依赖任何一端专有 API。

## 5. 验证

- 共享库：`CXX_PLUGINXX_UI_BUILD_TESTS=ON` 的独立构建 + `cxx_pluginxx_ui_tests`；`dart test`；`dart analyze`；
- agentxx：`agent/script/windows_debug_build.bat --quick all`；`agentxx_test` 全量；
- musicxx：包 `flutter test`（ui_* 4 个文件）；应用 `flutter test test/modules/extern_plugin*.dart` 等 7 个文件；
- 手工：TUI 打开/关闭面板观察内容是否按需生成（日志 `ui runtime` / 请求计数）。

## 6. 风险

- 自动订阅的退订一致性：用"整位置重算 + 差集"代替多处增量，逻辑集中在一处，靠夹具与单测覆盖；
- 快照改 `Document` 后 TUI 渲染行为变化：逐条比对 `tui_*` 用例，必要时保留旧字段一段时间；
- 挂载驱动与面板开关的时序：attach/detach 都在 io 线程，与请求串行；
- musicxx 旧插件若把"生成函数要读"的值漏写在 `inputs`，行为与现在一致（不倒退）；新指引要写清楚；
- 批次 F 改生成脚本可能产生格式差异：重新生成后比对产物。
