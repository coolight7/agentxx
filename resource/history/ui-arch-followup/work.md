# 实施记录

## 进度

- [x] 批次 1：共享库运行时（C++ + Dart）记忆化与批量订阅
- [x] 批次 2：求值保形 / 默认管线文本 / 动画判定下沉 + agentxx 删除自写件
- [x] 批次 3：agentxx 接上运行时通知链路
- [x] 批次 4：Dart 默认管线对齐、musicxx 管线收缩与收尾
- [x] 补做：注释去项目名、Dart 文档求值与动画判定、载荷工具与按帧值运行时、文档版本键
- [x] 补做：快照条目共享（A2）、生成等待者下沉（B6）、作用域构造器（B8）；B7 不做的原因见下

## 批次 1

共享库 `cxx_pluginxx_ui`：

- C++ `runtime.h` / `runtime.cpp`：
  - `Impl::Memo` 增 `rev` 与作用域快照（`scopeArgs` / `scopeData` / `scopeValues`），`Impl::render`
    先比 rev、作用域（`sameScope` 逐项 `==`）与指纹；命中时直接返回上一份文档；
  - 新增 `std::set<std::string> dirty`：`notifyVariableChanged` 遍历注册表给引用到该 id 的内容
    （inputs / watched / refs.all）标脏；`setWatched` 也标脏；`applyRegistered` / `applyResult` /
    注销 / `dropSlotContents` / `detachPlugin` / `detachAll` 同步清掉；失败时保留脏标记以便重试；
  - `ContentEntry::bytes` 与 `bytesOf` 删除（C++ 没有读者）；
  - `ContentVariableReader` 增 `watchMany` / `unwatchMany`（默认逐个调 `watch` / `unwatch`）；
    `syncSlotWatches` 先算差集再 `applyWatchDiff`（一次 `unwatchMany` + 一次 `watchMany`），
    `unsubscribeSlot`、`detachAll` 也改用批量；
  - `runtime.h` 的 `render` 注释更新（作用域参与记忆化、没变化不重读值）；顺手把注释里的
    `agentxx` 项目名换成中性说法。
- Dart `content_hub.dart`：`_RenderedDocument` 增 `rev` / `scopeArgs` / `scopeValues`（`_sameScope`
  逐项深度比较），新增 `_dirty`；`_onVariableChanged` 不再整槽清记忆化，改成给引用到该值的
  内容标脏；`renderDocument` 同样短路；各清除点同步维护 `_dirty`。
- 夹具 `fixtures/content-runtime-basic.json` 加“只有引用到值的那条内容重解析”一例（`renderCalls`
  断言：改 `musicxx.theme` 后只有引用它的那条重解析）。
- 单测：C++ `test_runtime.cpp` 加“作用域变了重新解析同一个作用域复用文档”“没标脏时重画不重读值”
  “订阅与退订按批交给取值方”，并把“渲染按版本与输入值记忆化”改成先 `notifyVariableChanged`
  （值变化要先通知，与别的用例一致）；Dart `content_hub_test.dart` 加作用域记忆化用例。
- 文档：`docs/integration.md` 补两段（记忆化与脏标记、两端共同部分与差异），`CHANGELOG.md` 记一条。

验证：
- C++：独立构建（Ninja + VS 环境，`CXX_PLUGINXX_UI_BUILD_TESTS=ON`，prefix 用 musicxx extern plugin
  install，避免 agentxx install 里的 ASan 与独立测试混用）→ `cxx_pluginxx_ui_tests` 137 通过；
- Dart：`dart analyze` 无问题；`dart test` 190 通过。

## 批次 2

共享库 `cxx_pluginxx_ui`（提交 `d13509a`）：

- `value.h` / `value.cpp`：
  - 新增 `hasValuePositions(node)`（从 agentxx 的 `hasValuePosition` 搬入）；
  - 新增 `applyDocumentValues(raw, context, table, report)`：没有值位置时原文原样返回，
    有值位置时求值并去掉顶层 `broadcasts` / `vars`（旧键）；
  - 新增 `runsAnimation(node)` / `runsAnimation(document)`：把 agentxx 的 `hasUiAnimation`
    两个重载搬入（每帧值节点、`Spinner.active`（缺省真）、`Collapse.loading`，
    递归范围与原来一致：子块 / 列表项自定义内容 / 列表头尾 / 工具条 / 插槽回退块 /
    客户端专属块的块字段与任意值位置）。
- `runtime.h` / `runtime.cpp`：`DefaultContentPipeline` 改走 `applyDocumentValues`；
  新增 `resolvedText()`（与原文相同或没求值时为空的规则与 agentxx 原管线一致）与 `calls()`；
  构造函数新增可选的告警出口（原 agentxx 管线会把求值告警打进日志）。
- 单测：`test_value.cpp` 加“文档求值保留原文形态”“随时间变化的内容判定”；
  `test_runtime.cpp` 加“默认管线留下求值文本与调用次数”。

agentxx：

- `client_plugin_ui_binding.{h,cpp}`：删 `ContentRenderPipeline`、`hasValuePosition`、`shapeOf`、
  `hasUiAnimation`（两个重载）与 `itemHasAnimation`；`resolveUiDocument` / `resolveUiBlocks`
  改调 `pluginxx::ui::hasValuePositions` / `applyDocumentValues`；删掉用不到的 include。
- `client_plugin_ui_content.cpp`：`uiContentPipeline_` 改共享库的 `DefaultContentPipeline`
  （取值器空，告警接回 `[client_plugin] content binding: ...`）；快照的动画标记改
  `pluginxx::ui::runsAnimation(*document)`。
- `client_ui_surface.cpp`：两处改 `pluginxx::ui::runsAnimation(out.resolved)`。
- `client_plugin_manager.h`：删 `ui::ContentRenderPipeline` 前置声明，成员类型同步。

与计划不一致：`DefaultContentPipeline` 构造函数多了一个可选的告警出口参数（计划没写）：
原 agentxx 管线会把求值告警逐条记日志，直接换成默认管线会少掉这些日志，所以把出口加在
管线上（Dart 侧同类参数是 `parseProblems`），agentxx 把它接回原来的日志。

验证：独立构建的 `cxx_pluginxx_ui_tests` 140 通过（加用例前 137）；agentxx 构建通过。
单独的批次 2 提交后 `client_plugins` 会失败 9 条：共享库批次 1 的记忆化要求主程序调
`notifyVariableChanged` 才会失效，而 agentxx 还没接上（批次 3 接上后全部通过）。

## 批次 3

共享库 `cxx_pluginxx_ui`（提交 `6e28c68`）：

- `runtime.h` / `runtime.cpp`：新增 `ContentRuntime::refsOf(itemId)`（返回最近一次结果引用到的值；
  没结果 / 注销 / 卸载后为空）；`test_runtime.cpp` 加“结果引用集可以从运行时取回”。
- 文档：`CHANGELOG.md` 记批次 2、3 的导出与行为；`docs/integration.md` 与 `CHANGELOG.md`
  里 4 处“槽位”改成“插槽”（boundaries 规则 15）；两处文档改动都随 `6e28c68` 提交。

agentxx（提交 `04fa9add`）：

- `client_plugin_manager.h` / `client_plugin_ui_content.cpp`：
  - 新增成员 `uiSlotListeners_`（位置全名 → 监听 id）、`uiPendingSlots_`、`uiValueNotifying_`；
  - `ensureUiRuntimeSlot` 在 `activate` 后给位置挂运行时监听（只在 `uiValueNotifying_` 时记下
    被通知的位置）；`detachUiSlotOnIo` 摘监听并清待重画集合；
  - `UiContentVariables` 覆盖 `watchMany` / `unwatchMany`：批量记完再重算一次远端需求；
  - `refreshContentTopics` 只填 `all`：`inputs` ∪ `uiRuntime_->refsOf(fullId)->all`
    （工具行内容不进运行时，仍用 `ui::refsOfDocument`）。
- `onBroadcastChanged`：删掉按 `contentTopics_` 分 `painted` / `regen` 的两段循环；改为
  `before = 快照 → notifyVariableChanged → 有待重画位置才发布快照 → 比较前后 json，变了的才
  onContentUpdated`；重新生成由运行时按注册的 `inputs` 自己请求（`requestSlot`）。
- 测试 `client_plugins` 加“值变化只重画引用到它的内容”（loud 引用 `plugin.test_bind.a`、
  quiet 不引用：改值后 `contentUpdated` 只 +1，收到通知的是 loud，quiet 的文本不变）；
  `MockPluginUiAdapter` 加 `lastContentId()`。
- 没有单独在 agentxx 里加“watch 需求只重建一次”的断言：`syncBroadcastWatch` 本来就只发
  差集，`watchBroadcasts` 次数看不出批处理；批处理本身由库单测“订阅与退订按批交给取值方”
  约束，agentxx 侧靠 `client_plugins` 已有的远端需求用例回归 `watch` / `unwatch` 结果。

验证：
- 独立构建 `cxx_pluginxx_ui_tests` 141 通过；
- agentxx `windows_debug_build.bat --quick all` 通过；
- `agentxx_test --log-level warn client_plugins` 1175 通过；
- `boundaries config_keys ui_items ui_kit ffi_c_api plugin_runtime plugin_sdk plugin_bridge
  ui_snapshot ui_capabilities tui_*` 全通过（boundaries 修掉 4 处“槽位”用词后 22 通过）。

## 批次 4

共享库 `cxx_pluginxx_ui`（提交 `f992910`）：

- `dart/lib/src/bind.dart`：
  - `applyBinds` 新增可选参数 `broadcasts`：表达式根名在表里时按表把它当广播短名
    （取 `values[表里的 id]`），`refs` 记广播 id，表里的短名缺值时 `missing` 也记广播 id；
  - 新增 `hasValuePositions(node)`（与 C++ 同名同义）；
  - 新增 `ApplyValuesResult` 与 `applyValues(raw, values, {broadcasts, enabled})`：
    先 `applyBinds` 再 `bindVariables`，合并 `missing` / `refs` / `problems`。
- `dart/lib/src/content_hub.dart`：`DefaultContentPipeline` 改成“取文档广播表 → 有值位置就
  `applyValues`，没有就原文解析 → `parseDocument` → 可选 `adaptDocument`”。
- `dart/lib/pluginxx_ui.dart`：出口文档补 `applyValues` / `hasValuePositions`。
- 测试：`bind_expr_test.dart` 加广播表短名（两例）、`hasValuePositions`、`applyValues`（两例）；
  `content_hub_test.dart` 加“默认管线按文档的广播表求值表达式与变量”。
- 文档：`CHANGELOG.md` 记 Dart 对齐；`docs/integration.md` 的求值步骤表补两端合起来的函数
  与广播表 / `hasValuePositions` / `applyDocumentValues` / `runsAnimation` 说明，并补两端差异条目。

musicxx（包子模块提交 `1be1ac4`，应用提交 `d1c1e1bd`）：

- 包子模块 `src/third_party/cxx_pluginxx_ui` 由 `34f9218` 升到 `f992910`（本地 fetch）；
- 应用 `MusicxxUiContentPipeline_c` 改走 `hasValuePositions` +
  `applyValues(json, values, broadcasts: broadcastTableOfJson(json))`，保留
  `ExternPluginUiParse_c.isDocument` 判断与 `ExternPluginUiCaps_c.adapt`；
  旧插件写完整 id / 不写 `$bind` 时行为不变。

与计划不一致 / 行为差异：
- Dart 管线在没有值位置时跳过求值：旧实现还会跑一遍 `bindVariables`，会把文档里的普通占位
  `{n}` 换成空串并记 `missing`、把 `\{` 还原成 `{`；现在原文原样交出（与 C++ 一致）。
  musicxx 旧插件文档若真写普通占位也不再被清空（本来也由客户端文本层处理）。
- Dart 的 `applyValues` 需要调用方传 `broadcasts`（与 C++ `applyValues` 的参数一致，两端管线自己
  传 `broadcastTableOfJson(json)`）；Dart 没加对应 C++ `applyDocumentValues` 的去表步骤
  （Dart 解析不认这两个顶层键）。

验证：
- 共享库 Dart：`dart analyze` 无问题；`dart test` 197 通过；
- musicxx 包：`flutter analyze` 无问题；`flutter test test/ui_model_test.dart test/ui_slots_test.dart
  test/ui_slot_define_example_test.dart test/ui_variables_broadcast_test.dart` 24 通过；
  `dart run tools/gen_contract.dart --check` 一致；
- musicxx 应用：`flutter analyze lib/plugin/externPlugin/ui/MusicxxUiContentPipeline.dart` 无问题；
  `flutter test test/modules/extern_plugin_test.dart test/modules/extern_plugin_ui_slots_test.dart
  test/modules/extern_plugin_overlay_test.dart test/modules/extern_plugin_drive_test.dart
  test/modules/extern_plugin_add_song_test.dart test/modules/extern_plugin_view_page_test.dart`
  377 通过、1 失败（预存的“不可用原因：系统拦截动态库时给面向用户的说明”，与本次无关）。

## 遗留事项

- 共享库子模块的本地提交（`3884958` → `c1a74c8` → `6365aaf`）未推远端；agentxx 主仓库的子模块
  指针已随本次更新提交，musicxx 包 / 应用的指针已在本地提交（未推送）。
- 复查记录里还没做的项：kind 词表统一（B7）不做 —— 按设计，共享库注册与管理只看字符串，
  kind 由各项目自己解析（支持的 kind 因项目而异，同一项目的 TUI 与将来 GUI 也可能不同）；
- 遗留：musicxx 原生测试有 1 条预存失败（`切换后设置页显示的速率随之变化`，与本批改动无关，
  见下面“musicxx 跟进迁移”一节）。
- 两端 `applyValues` 的差别照旧：Dart 的 `var` 不认广播表短名；Dart 没有 `runsAnimation(document)`
  与按帧值运行时（模型不保留节点原文）；Dart `applyBinds` 把表达式里取不到的根名记进 `missing`。
  已做的对齐（Dart `refsOf`、`applyDocumentValues`、`runsAnimation(node)`）见下一节。

## 补做：Dart 侧 `refsOf`

- 共享库 `dart/lib/src/content_hub.dart`：在查询区新增 `ValueRefs? refsOf(String itemId)`
  （直接返回 `_refs[itemId]`，全名；`ValueRefs` 的两份列表本来就是不可变的）；
- `dart/test/content_hub_test.dart` 加“refsOf 取回最近结果的引用集”（没结果为空 → 结果后
  拿到 all / live → 注销后为空）；
- `CHANGELOG.md` 与 `docs/integration.md` 同步：`valuesOf` / `refsOf` 改写到“两端共同”里；
- 验证：库 Dart `dart analyze` 无问题、`dart test` 198 通过；agentxx 子模块指针、musicxx 包 /
  应用指针跟着升到 `c1a74c8`。

## 补做：注释去项目名、Dart 文档求值与动画判定、载荷工具与按帧值运行时、文档版本键

共享库 `cxx_pluginxx_ui`（提交 `6365aaf`）：

- 注释与示例里的项目名改成中性说法：`scope.h`、`value.h`、`value_node.h`、`value_node.cpp`、
  `value.cpp`（示例 `scope:demo.data.song.title`、"与 Dart 侧一致"）、Dart `bind.dart`
  （`demo.song.name`）；
- Dart 新增 `applyDocumentValues(raw, values, {broadcasts, enabled})`（没有值位置原样返回，
  有值位置时求值并去掉顶层 `broadcasts` / `vars`）与 `runsAnimation(node)`（与 C++ JSON 版同规则）；
  `DefaultContentPipeline` 改走 `applyDocumentValues`；
- C++ 新增 `blocksOf(payload)` / `dataOf(payload)`；`broadcastTableOfJson(raw, notes)`
  多了可选 `notes` 出口（表不是对象 / `local` 保留名 / 名字为空或非字符串 → 各记一条）；
- C++ 新增 `FrameValueRuntime`（`include/pluginxx/ui/frame_runtime.h` + `src/frame_runtime.cpp`）：
  每帧值节点缓存、`applyFrame(items, nowMs)`、`reset()`、可选日志出口；
  `CMakeLists.txt` 与测试注册同步；
- 测试：`tests/test_value.cpp` 加“界面载荷形状工具”；新增 `tests/test_frame_runtime.cpp`
  （时间推进、递归子块与列表项、smooth、非法节点、节点原文共享与 reset）；
  Dart `bind_expr_test.dart` 加 `applyDocumentValues` 3 例、`value_runtime_test.dart` 加
  “随时间变化的内容判定”；
- 文档：`docs/integration.md` 的求值步骤表 / 两端差异 / 新增“界面载荷形状工具与按帧值运行时”段；
  `CHANGELOG.md` 记一条。

agentxx（提交 `40e454e8`，子模块指针 `5b48b2db`，文档 `b4ce89b7`）：

- `client_plugin_ui_binding.{h,cpp}`：删 `blocksOf` / `dataOf`，`broadcastsOf` 只留日志
  （取表与忽略原因走 `broadcastTableOfJson(raw, notes)`）；`tableOfDocument` 改调库函数；
  `client_plugin_manager.cpp` 调用点改用 `pluginxx::ui::blocksOf` / `dataOf`；
- `ui_value_runtime.{h,cpp}`：`UiValueRuntime` 改成 `pluginxx::ui::FrameValueRuntime` 的别名，
  只剩 `uiValueRuntime()`（接 `XX_LOGW` 日志出口）与 `uiFrameNowMs()`；
- 快照内容（`ClientUiContentView`）新增 `documentVersion`：`publishUiContentSnapshot` 比较
  `shared_ptr`（旧文档还活着，不算指针复用）后递增全局计数，换了文档就换版本；
  TUI `UiContentKey::document`（裸指针）改成 `documentVersion`；
- 测试：`client_plugins` 的“值变化只重画引用到它的内容”补文档版本断言（loud 变、quiet 不变），
  `tui_ui_items` 的缓存键用例加 `documentVersion` 变化重建；
- 文档：`docs/zh-cn/design/ui-layer.md` / `docs/en/design/ui-layer.md` §8.5 补文档版本键，
  `docs/zh-cn/design/tui.md` §1.4 改说共享库 `FrameValueRuntime`。

musicxx：

- 包子模块指针升到 `6365aaf`（提交 `4aaaef9`）；
- 应用 `MusicxxUiContentPipeline.dart` 改走 `applyDocumentValues`（少了 `hasValuePositions` +
  `applyValues` 的手写判断；结果里不带 `broadcasts` 表；应用提交 `35987c19`）。

验证：

- 库 C++：独立构建 `cxx_pluginxx_ui_tests` 147 通过（原 141）；
- 库 Dart：`dart analyze` 无问题；`dart test` 202 通过（原 198）；
- agentxx：`windows_debug_build.bat --quick all` 通过；`client_plugins` 1178 通过；
  `boundaries tui_ui_items tui_widget` 573 通过（含 boundaries 22）；
  `config_keys ui_items ui_kit ffi_c_api plugin_runtime plugin_sdk plugin_bridge ui_snapshot
  ui_capabilities` 2169 通过；
- musicxx 包：`flutter analyze` 无问题；4 个 ui 测试 24 通过；`gen_contract --check` 一致；
- musicxx 应用：`flutter analyze <file>` 无问题；6 个 extern_plugin 测试 377 通过、1 预存失败
  （与之前相同）。

与计划不一致 / 行为差异：

- 两端 `applyValues` 都没改；只有 `applyDocumentValues` 去表（Dart 的 `var` 短名仍按全 id 取，
  差别照旧）；
- Dart 没有补 `runsAnimation(Document)` 与按帧值运行时（模型不保留节点原文）；
- agentxx 的 `broadcastsOf` 保留为日志包装（名字不变），`blocksOf` / `dataOf` 调用点改成库函数；
- 复查里没做的项（快照条目共享 A2、生成等待者下沉 B6、kind 词表统一 B7、作用域键名约定 B8）
  仍留在遗留事项。

## 补做：快照条目共享、生成等待者下沉、作用域构造器（A2 / B6 / B8）

共享库 `cxx_pluginxx_ui`（本地提交，未推）：

- `include/pluginxx/ui/scope.h` / `src/scope.cpp`：新增 `scopeValueId(ns, name)`（拼
  `scope:<命名空间>.<名字>`）与 `ScopeBuilder`（`slot` / `args` / `data` / `value(name, value)`，
  `scope()` 取到 `UiScope`）；`value` 的键按 `scopeValueId` 拼；注释提醒变量名不要以 `.data` /
  `.slot.args` 结尾（取值时这两个后缀先指向 `data` / `args`）；
- `tests/test_value.cpp`：新增“作用域构造器填三段并按命名空间拼变量 id”，断言拼法、三段与
  `readScopeValue` 的三条取值路径；
- `CHANGELOG.md` 0.2.0 与 `docs/integration.md` 补 `ScopeBuilder` / `scopeValueId`。

`cxx_pluginxx`（本地提交，未推）：

- `include/pluginxx/host/ui_content.h` / `src/ui_content.cpp`：新增
  `UiRegistry::storeContentResult(fullId, jsonText, error, outJson, outData)`：只写结果
  （升 `rev`、存 `lastJson` / `lastData`），不拼载荷 JSON；出参把解好的界面 JSON 与 `data`
  直接交回调用方。`buildContentPayload` 改成“先 `storeContentResult` 再拼载荷”，行为不变；
- 新增 `include/pluginxx/host/ui_generate.h`（header-only，只依赖 C ABI 与标准库）：
  `UiGenerateState`（共享的完成状态：`done` 与 `finish`）、`completeUiGenerate`（只第一次生效）、
  `UiGenerateWaiter` / `uiGenerateDone`（notify 的实现：取文本、释放等待者）、
  `runUiGenerate`（调生成函数：抛出的异常与非空 `error_out` 都按 `PLUGINXX_OPERATOR_FAILED` 结束，
  `error_out` 内存用传入的释放函数释放，没传就用 `pluginxx_host_free`）。
  完成状态用 `shared_ptr` 共享：插件先同步 notify、生成函数再抛异常时，第二次完成被忽略，
  不会像以前那样访问已经释放的等待者；插件没调 notify 就失败时那一个等待者块不再释放，
  晚到的 notify 只会被忽略；
- `CHANGELOG.md` 各加一条。

agentxx：

- `agent/lib/include/agentxx/plugin/client_ui_content.h`：`ClientUiSnapshot` 的
  `entries` / `contents` / `slots` 改成 `std::vector<std::shared_ptr<const …>>`（条目不可变，
  没变的条目在多份快照里是同一个对象）；`contentOf` / `contentsOn` / `entryOf` 签名不变，
  返回裸指针；
- `agent/lib/include/agentxx/plugin/client_plugin_manager.h`：`CachedContentView` 改为持有上次发布的
  条目与文档；新增声明项 / 插槽条目缓存（`uiContentEntryCache_` / `uiContentSlotCache_`）；
- `agent/lib/src/plugin/client_plugin_ui_content.cpp`：
  - `publishUiContentSnapshot`：声明项与插槽条目逐字段比较后复用上次的 `shared_ptr`；内容条目
    先比元数据、`data`、`hasResult` 与文档对象，全等就复用；文档没变只是元数据变了就沿用上次的
    求值文本 / 动画标记 / `documentVersion`（仍新建条目）；不在注册表里的缓存一并清掉；
  - `finishUiGeneration`：失败与成功都改走 `storeContentResult`（失败只看副作用；成功把解好的
    JSON 与 `data` 直接交运行时，不再 `buildContentPayload` 之后 `(void)` 丢掉，也不再
    `parseSafe(lastJson)` 二次解析）；`pushUiContent` 仍走 `buildContentPayload`；
  - `dispatchUiGeneration` 改用 `pluginxx::host::runUiGenerate`：删掉 `GenerateWaiter` /
    `generateDoneTrampoline` 与 try/catch；`UiGenerateState::finish` 仍是原来的“判失败 → 投 io 线程
    → `finishUiGeneration`”；投不到插件线程时返回 false，调用方照旧按失败收尾；
  - 读快照的循环改成 `->`（`contentOf` / `contentsOn` / `entryOf`、`requestUiContentRefresh`）；
- `agent/lib/src/ffi/ffi_client_plugin.cpp`、`agent/client/src/io/tui/agent_tui.cpp`、
  `agent/client/src/io/tui/components/status_bar.cpp`：读快照条目改成 `->`；
- `agent/lib/include/agentxx/plugin/ui_variables.h` / `agent/lib/src/plugin/ui_variables.cpp`：
  新增 `kUiScopeNamespace = "agentxx"`，四个工厂改用共享库的 `ScopeBuilder`（键名照旧）；
- 测试：`test_client_plugins.cpp` 的“值变化只重画引用到它的内容”加条目共享断言（变了的条目换新
  对象、没变的还是同一个对象、快照本身是新的）；`test_tui_widget.cpp` 的快照夹具改成
  `make_shared` 填 `->`；
- 文档：`docs/zh-cn/design/ui-layer.md` / `docs/en/design/ui-layer.md` §8.3 补“作用域用共享库的
  `ScopeBuilder` 搭”，§8.5 补“生成函数走 `runUiGenerate` / 成功结果只解析一次”、
  “快照条目不可变、按值复用”。

验证：

- 库 C++：独立构建 `cxx_pluginxx_ui_tests` 148 通过（原 147）；库 Dart 本批未改，沿用 202；
- agentxx：`windows_debug_build.bat --quick all` 通过；`client_plugins` 1181 通过（原 1178，
  新增断言）；`boundaries` 22（改了 CHANGELOG 里一个停用词后通过）、`tui_widget` 217、
  `tui_ui_items` 334、`config_keys` 211、`ui_items` 117、`ui_kit` 165、`ffi_c_api` 552、
  `plugin_runtime` 844、`plugin_sdk` 142、`plugin_bridge` 72、`ui_snapshot` 22、
  `ui_capabilities` 44 通过（一起跑共 3923 通过、0 失败）；
- musicxx：本批代码未改（子模块指针与原生宿主的迁移见下一节）。

与计划不一致 / 未做：

- B7（kind 词表统一）不做 —— 按设计：共享库只按字符串登记，`kind` 由各项目自己解析；
  不同项目支持的 kind 不同，同一项目的 TUI 与将来的 GUI 也可能不同，放进共享库会把项目数据
  带回库里（`SlotInfo::kind` 保持字符串；`cxx_pluginxx` 的 `UiSlotKind` 也删掉了，见下一节）。
- musicxx 原生宿主的迁移已在下一节补做。

## 跟进：musicxx 依赖升级与原生生成迁移（B6 收尾）

musicxx 包 `musicxx_extern_plugin`：

- 子模块：`src/third_party/cxx_pluginxx` `a170589` → `6fb1e5e`（`storeContentResult` +
  `host/ui_generate.h`）；`src/third_party/cxx_pluginxx_ui` `6365aaf` → `3d3892d`（`ScopeBuilder`）；
  提交 `aea4122`；
- `src/host/musicxx_host_ui.cpp`：删掉 `NativeGenerateWaiter` /
  `nativeGenerateDoneTrampoline`（含匿名命名块）与手写的 try/catch、`error_out` 释放；
  `runUiContent` 原生分支改用 `pluginxx::host::runUiGenerate(generate, host, userData, *context, state)`
  （`error_out` 内存默认走 `pluginxx_host_free(host, …)`，与原来的
  `host->vtable->free` 一致），`UiGenerateState::finish` 仍是原来的“判失败 / 校验 JSON 对象 → 投 io
  线程 → `finishUiGeneration`”；JS 分支（`fromJs`）不变；提交 `7fdff8a`；
- 应用 `mymusic`：包指针升到 `7fdff8a`，提交 `55549673`。

验证：

- 先增量重编两个依赖库的 repo 目标（`cxx_pluginxx_repo` / `cxx_pluginxx_ui_repo`），安装前缀里
  已出现 `pluginxx/host/ui_generate.h` 与带 `ScopeBuilder` 的 `scope.h`；
- `tools/build_native.ps1 -Config Debug -WithTests` 通过（`musicxx_host_ui.cpp` 重新编译）；
- `musicxx_pluginxx_test` 381 通过、0 失败；
- `musicxx_extern_plugin_test` 572 检查、**1 失败**（`切换后设置页显示的速率随之变化`）——
  **预存失败，与本批改动无关**：把 `musicxx_host_ui.cpp` 还原成改动前再增量重编，同样在这一条
  失败（572 / 1）；排查时 `cycleBackgroundRate` 后 `probe` 的 `bgRate` 已是为 2，但测试
  `requestUiContent` 取到的 `musicxx.ui.content` 事件仍是旧视图（`1x`），属测试事件取样的旧问题；
- 包 / 应用的 Dart 代码本批未改，未重跑 Dart 测试。

## 收尾：删掉 `cxx_pluginxx` 的 slot kind 枚举

- 按“只按字符串登记、kind 由项目自己解析”的约定，`cxx_pluginxx` 里也不该留 kind 枚举：
  `pluginxx/host/ui_slots.h` 删掉 `UiSlotKind`、`uiSlotKindOf` / `uiSlotKindName` /
  `uiSlotNestable` / `uiSlotSingle` 与 `UiSlotCatalog::kindOf`；`UiSlotDecl::kind` 与
  `UiSlotCatalog::kindTextOf` 只剩字符串；`src/ui_slots.cpp` 去掉 kind 文本表（包含改成 `<utility>`）；
- agentxx 两处“目录里认不认这个位置”的判定改用 `UiSlotCatalog::contains`（原来借 `kindOf`
  与 `Unknown` 比较）；musicxx 原生宿主本来就不用这个枚举，只升了子模块指针（包 `3bc7769`）；
- `cxx_pluginxx` 的 `CHANGELOG.md` 记为破坏性删除，`README.md` 的 host 头清单写明 kind 只存字符串；
- 验证：`cxx_pluginxx_repo` 重新安装后 `--quick all` 通过；`client_plugins` 1181、`tui_widget` 217、
  `tui_ui_items` 334、`boundaries` 22、`config_keys` 211、`ui_items` 117、`ui_kit` 165、
  `ffi_c_api` 552、`plugin_runtime` 844、`plugin_sdk` 142、`plugin_bridge` 72、`ui_snapshot` 22、
  `ui_capabilities` 44（一起 3923 通过、0 失败）；musicxx 包 `cxx_pluginxx_repo` 与 `-WithTests`
  原生构建通过，`musicxx_pluginxx_test` 381 通过、`musicxx_extern_plugin_test` 572 检查 / 1 条预存
  失败（同前）；应用包指针 `c68f90ae`。
- 提交：`cxx_pluginxx aab62fb`、agentxx `cffe5f79` / `ad9699d4`、musicxx 包 `3bc7769`、应用 `c68f90ae`。

## 收尾：`const char*` 排查与 `UiSlotDecl` 改 `string_view`

用户提出 `UiSlotDecl` 的 `const char*` 成员应改成 `std::string_view`，并顺带排查三个仓库里其他
`const char*`。改了下面几处（其余保持原样，原因见后）：

- `cxx_pluginxx`（提交 `24ffcc4`）：
  - `UiSlotDecl::id` / `kind` 改成 `std::string_view`（借用视图，目录自己复制一份，不再用空指针
    表示“没给”）；`UiSlotCatalog` 补复制（复制后重新指向自己的 id 副本）与移动语义，
    `find` / `kindTextOf` / `slotsJson` 随之简化；
  - `kit::fillPluginInfo` 的 `name` / `version` / `description` 改成 `std::string_view`
    （`PluginStringView::from(sv)`），插件导出宏传字面量不受影响；
  - `CHANGELOG.md` 记录这两条；`net_op::*` 文本常量试过改 `string_view`，会让调用方（agentxx 的
    JS 插件桥接）在 `const std::string&` / `const char*` 之间多一次转换，已回退，保持 `const char*`。
- agentxx（`90ef62b2` / `76a82af0`）：`agent_plugin_kit.h` 的 `fillAgentPluginInfo` 与
  `client_plugin_kit.h` 的 `fillClientPluginInfo` 参数改 `std::string_view`；子模块指针升到 `24ffcc4`。
- musicxx 包（`124d979` / `f1bacbc`）：`MusicxxHostManager::capabilityChangedPayloadJson` 的
  `action` 改 `std::string_view`；`musicxx_host_ui.cpp` 里两处 `known->kind ? … : ""` 改成直接读
  字符串（目录里不再有空指针）；子模块指针升到 `24ffcc4`；应用 `056ebbbf`。

排查结论（保持 `const char*` 的地方，都属于下面几类，不需要改）：

- **C ABI**：`pluginxx/api/*.h` 的字符串入参全部是 `PluginxxStringView`；`const char*` 只出现在
  视图结构体自身与主程序侧的 `result::nameOf`（返回静态字面量，调用方靠空指针判失败）。
  musicxx 自己的 C ABI（`musicxx_extern_plugin_api.h`）同样统一用 `MusicxxExternPluginStringView`，
  只有 `musicxx_extern_plugin_result_name` 返回静态字面量。
- **调用方 API 要求 NUL 结尾**：`loader::sym`（`dlsym` / `GetProcAddress`）、musicxx
  `JsEngine::callBridgeString` 的 `fnName`（`JS_GetPropertyStr`）——换 `string_view` 要每次拼一份
  临时字符串，反而多一次分配。
- **agentxx 对外 FFI**（`ffi_api.h`）：面向 Dart / 脚本的 C ABI，字符串用 `AgentxxStringView`；
  固定入口的 `const char*` 是 ffigen 生成的绑定要的形态，改动要同步绑定与示例，不在本次范围。
- **静态文本表 / 字面量**：TUI 的名称表（`kAnimationLevelNames` 等）、i18n 表、字形与路由常量、
  `net_op::*` 这些是常量文本，`const char*` 不影响使用；改 `string_view` 会在部分调用点多一次转换。
- **`constexpr const char*` 键名**（`kThinkingBlocksKey` 等）：只是 JSON 字段名，读的地方都是
  `Json` 的 `const char*` 重载或字符串比较。

验证：agentxx `--quick all` 通过，`client_plugins 1181 / tui_widget 217 / tui_ui_items 334 /
boundaries 22 / config_keys 211 / ui_items 117 / ui_kit 165 / ffi_c_api 552 / plugin_runtime 844 /
plugin_sdk 142 / plugin_bridge 72 / ui_snapshot 22 / ui_capabilities 44`（3923 通过、0 失败）；
musicxx 包原生构建通过，`musicxx_pluginxx_test` 381 通过、`musicxx_extern_plugin_test` 572 检查 /
1 条预存失败（同前）。
