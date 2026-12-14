# 实施记录

## 进度

- [x] 批次 A：引用订阅下沉（共享库 C++ / Dart、夹具、agentxx 去掉 `setWatchedInputs`）
- [x] 批次 B：agentxx 快照出 `Document` + 记忆化 + TUI 去掉每帧解析/适配
- [x] 批次 C：agentxx 面板挂载驱动
- [x] 批次 D：agentxx 四套界面求值样板合并
- [x] 批次 E：musicxx 示例与文档（`inputs` 只写生成要读的）
- [x] 批次 F：kit 生成脚本合一份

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

### 批次 C

agentxx 面板按挂载生成（agentxx 提交「插件界面: 面板位置按挂载生成」）:

- `agent/lib/include/agentxx/plugin/client_plugin_manager.h` / `agent/lib/src/plugin/client_plugin_ui_content.cpp`：
  - 新增 `attachUiSlot(slot)` / `detachUiSlot(slot)`（任意线程，调用经 `asio::post(ioExecutor())` 投到 io 线程）：
    按位置计数（`uiSlotAttachCounts_`），第一次挂上才 `activate`（订阅 + 按当前值请求一次），最后一次
    撤下才 `deactivate`（退订，上一份内容留在运行时缓存与快照里）；
  - 新增文件内 `uiSlotNeedsMount(slot)`：只有 `agentxx.client.panel` 是“挂上才生成”；状态栏 / Info 段落 /
    插件自建位置仍是注册即可生成；
  - `ensureUiRuntimeSlot` 对未挂上的面板不再激活；
  - `requestUiContent(fullId, explicitRequest = false)`：自动路径（注册声明项 / 广播输入变化）遇到未挂上的
    面板直接跳过；主程序显式刷新（`requestUiContentRefresh`，含 FFI 调用方）与插件要求更新（`updateUiSlot`）
    传 `true`，未挂上也照样生成一份；
- TUI（`agent/client/include/agentxx-client/io/tui/agent_tui.h` / `src/io/tui/agent_tui.cpp`）：
  `reportSidebarRegionVisibility` 里顺带算“有没有面板 tab 是当前激活项”，状态变化时调
  `syncPluginPanelSlotMount` 投 `attachUiSlot` / `detachUiSlot`（每帧调用，状态没变不投递）；
- 测试：`test_client_plugins.cpp` 新增 35b（没挂上不请求、挂上后请求一次、输入变化重生成、引用计数
  挂两次撤一次仍激活、最后撤下后不再请求且上一份内容还在、重新挂上再请求一次）；
- 文档：`docs/zh-cn/design/ui-layer.md` §8.5 与 `docs/en/design/ui-layer.md` §8.5。

与计划不同的地方：

- 面板的“打开 / 关闭点”不是在 `addPluginPanelTab` / `removePluginPanelTab` 里挂钩子，而是搭在已有的
  每帧可见性上报里（侧边栏 tab 切换、右键关闭、取消激活、内容撤销都汇到这一处）；
- 新增了 `explicitRequest`：`requestUiContent` 原来无参数，显式刷新（FFI 的 `ui_request`）与自动路径
  必须分开，否则面板关着时 FFI 无法催生成（旧行为会变）；
- `attachUiSlot` / `detachUiSlot` 自身投到 io 线程（与 `requestUiContentRefresh` 一致），TUI 里不再另投一次。

验证：

- `windows_debug_build.bat --quick all` 通过；`client_plugins` passed=1164 failed=0；`boundaries` 22 通过；
  `tui_widget` / `tui_form` / `tui_sidebar` / `tui_ui_items` / `tui_surface` / `tui_tool_header` /
  `tui_context_overlay` / `tui_stream` / `tui_theme` / `tui_scroll` / `tui_lazy_view` 均通过。

### 批次 D

agentxx 求值样板合并（agentxx 提交「插件界面: overlay 与工具装饰共用求值比较」）:

- 新增 `agent/lib/src/plugin/client_ui_surface.{h,cpp}`：
  - `ClientUiSurfaceValue`（`resolved` 结果、`text` 文本、`hasAnimation`）；
  - `evaluateUiSurfaceDocument` / `evaluateUiSurfaceBlocks`：调 `resolveUiDocument` /
    `resolveUiBlocks` 并一次算好文本与动画标记；
  - `commitUiSurfaceValue(next, current, hasAnimation?)`：按文本与上一次比较，变了才写回
    结果与动画标记并返回 true（没变则什么都不改）；版本号由调用方换；
- `client_plugin_manager.cpp`：`openOverlay`（初始求值）/ `refreshOverlay`（live 命中重算）/
  `updateToolDecor`（注册时求值）/ `refreshToolDecor`（live 命中重算）改用它，删掉四处
  `dump()` 比较与重复的 `hasUiAnimation` 调用；
- `ContentRenderPipeline::render` 里 `resolved.dump()` 重复调用的地方未动（不在本批范围）。

与计划不同的地方：

- 没有单独的状态对象 `ClientUiSurfaceState`：`resolved` / `hasAnimation` / `rev` 分别存在
  `UiOverlaySurface` 与 `ClientToolDecor` 里（两者在公开头里，TUI 与测试直接读
  `decor.items` / `decor.rev`），改成嵌一个状态对象会连带改 TUI 与测试；所以取名
  `ClientUiSurfaceValue` + `commitUiSurfaceValue`，状态仍由调用方持有；
- 工具行没改成用它：工具行的结果到达就写进语义缓存（版本由缓存按写入序号给，
  已有用例弹 27b 断言同键再写一次版本 +1），没有“值变了就地重算”那一步（广播命中是
  丢条目、界面重新请求），求值已走共享的 `resolveUiDocument`；
- 内容侧 `painted` 的比较未动：批次 B 后已经就是“发快照 + 比较前后快照文本才通知”，
  本想按 `document` 指针比，但工具行内容也在快照里（`document` 为空、只有 `json`），
  指针比不足以覆盖，保持文本比较。

验证：

- `windows_debug_build.bat --quick all` 通过（新增源文件：`--quick` 首次链接报找不到
  `client_ui_surface.obj`，重跑一次即过，CMake 的 `GLOB_RECURSE` 重建了对象工程）；
- `client_plugins` passed=1164 failed=0（含 overlay 与工具装饰的“结果没变不通知”用例）；
  `boundaries` 22 通过；`tui_*` / `ui_*` / `interrupt_ui` 均通过。

### 批次 E

musicxx 包与示例（`package_extend/musicxx_extern_plugin`，提交 `bd11392` 文档与示例: inputs 只写生成函数要读的变量）:

- `plugins/example_js_playing_slots/slots.js`：`songlistHeader` 的 `inputs` 去掉
  `musicxx.song.artist`（只出现在界面的 `$bind` 表达式里），保留 `musicxx.song.name`
  （生成函数写“当前播放：…”那一行要读它）；文件头与注册处注释改成“inputs 写生成函数要读的，
  界面里引用到的值主程序自己订阅”；
- `docs/plugin-ui.md` §1.1 / §1.2：`$bind` 引用的值不用写进 `inputs`；`inputs` 规则与“什么时候重生成”
  各补一条；`docs/plugin-api.md`、`docs/plugin-js-api.md` 同一句；
- 生成物：改 `tools/gen_ui_contract.dart`（`ui-variables.md` 开头段）与
  `tools/contract/contract_core.dart`（界面变量广播的 `doc` 一句）后 `dart run tools/gen_contract.dart`
  重新生成 `docs/ui-variables.md` / `docs/ui-slots.md` / `docs/plugin-broadcasts.md`；
- 子模块：package 提交 `8716105`（`5562046` → `b50226d`）；app 提交 `4c4d8e7f`（包指针）。
  `b50226d` 只在 agentxx 那份子模块克隆里（没推到 github），从本地路径 fetch 后 checkout。

与计划不同的地方：

- 四条注册里只有 `songlistHeader` 的 `inputs` 真能瘦（其它三条的生成函数确实读那些变量）；
- `plugins/example_ftp_source/search.js` 的 `scope:musicxx.search.type` 没动（生成函数也没读它，
  但不在本批范围）；
- 应用侧代码未改，只动了 package 指针。

验证：

- package：`dart run tools/gen_contract.dart --check` 通过；`flutter analyze` 无问题；
  `flutter test test/ui_*.dart` 24 通过；
- app：`flutter test` 六个 extern_plugin 测试文件 377 通过、1 失败（
  `extern_plugin_test.dart`「不可用原因：系统拦截动态库时给面向用户的说明」：期望包含“只允许从应用包内加载”，
  `ExternPluginPlatform.dart` 只返回“系统不允许加载应用包外的动态库”）。该失败与本批改动无关（应用源码未动）。

### 批次 F

kit 生成脚本合一份：

- 共享库 `cxx_pluginxx_ui`（提交 `d9311c3` 工具: 扩展 kit 生成脚本共用一份，`34f9218` 文档: …）：
  - 新增 `tools/gen_ui_kit.ps1`：参数 `-KitDef` / `-BlocksDef` / `-Prefix` / `-Namespace` /
    `-BlocksNamespace` / `-Targets` / `-SdkDir` / `-JsDir` / `-DocsDir` / `-DartDir` / `-FixtureDir` /
    `-SourceNote`（`-LibRoot` 默认 = 脚本上一级）；自己切到库根目录跑 `dart run tools/gen_ui.dart`，
    先落到临时目录，再按给定目录摆放（文档名用连字符 `<前缀>-ui-kit.md`），只摆给了目录的产物；
  - `CHANGELOG.md`、`README.md`、`docs/integration.md` §5 同步；
- agentxx `agent/script/gen_ui_kit.ps1`：只保留参数与调用（+ 原来的提示句）；
- musicxx 包 `tools/gen_ui_kit.ps1`：同样只保留参数与调用；
- 子模块：agentxx 与 musicxx 包都升到 `34f9218`；
- 提交：musicxx 包 `e5ab6b6`（子模块指针）、musicxx 应用 `bfa80221`（包指针）；
  musicxx 包的子模块从本地路径 fetch 后 checkout。

验证：两侧各跑一次自己的 `gen_ui_kit.ps1`，生成物无任何变化（`git status` 只有脚本与子模块）；
`boundaries` 22 通过。

## 剩余事项

- musicxx 应用 `test/modules/extern_plugin_test.dart`「不可用原因：系统拦截动态库时给面向用户的说明」
  预先失败（应用源码未动），不在本次范围；
- 共享库 `cxx_pluginxx_ui` 的提交 `f4964ce` / `b50226d` / `d9311c3` / `34f9218` 只在这份克隆里，
  没推到 GitHub；musicxx 侧从本地路径 fetch 后更新指针。
