# 实施记录：插件界面层概念合并与统一

## 进度

- [x] 现状调查：共享库 `cxx_pluginxx_ui` / `cxx_pluginxx`、agentxx 插件界面四处入口、
      musicxx 宿主与生成器（2026-12-13）
- [x] 轮次 1（部分）：词汇与别名读取层 —— `$bind.default`、装饰 `displayName` → `title`、
      声明项 / 内容快照双写 `slot` / `inputs` / `subtitle` / `short`、能力段不再手拼
- [x] 轮次 2（C++ 侧完成）：值位置统一成一层（`applyValues`）、`var` / 插值 / `$bind` 同一套
      判定顺序；能力段加 `values` / `slots`，TUI 改由能力表生成
- [x] 轮次 4（部分）：`collectValueRefs`（`refs.all` / `refs.live`）、`ContentSpec.inputs`、
      生成函数的 `ctx` 以 id 为键、`UiContent` 去掉重复的 `deps`
- [x] 轮次 8：内容 / 弹窗 / 装饰 / 工具行的结果版本统一叫 `rev`（单调递增、晚到丢弃、
      相同结果不通知），工具行的实例代次字段删掉
- [x] 轮次 5：作用域链落到 agentxx —— 文档用 `scope:agentxx.*` / `args.tool` / `data`，
      `local` 不再是文档变量；共享库的 `$bind` 可以读作用域的三段
- [x] 轮次 9（agentxx 侧）：值位置快捷构造（C++ / Dart）、`TextValue` 带值位置原文、
      生成上下文改用作用域三段、示例演示四种写法、文档同步
- [x] 轮次 1（musicxx 与共享库）：`js_engine.cpp` 读新名、快照与事件双写、
      `MusicxxPluginUIContent` 读新名（旧名留读别名）、文档词表改用 `inputs` / `subtitle`
- [x] 轮次 3（musicxx 与音乐应用）：界面变量改成广播频道、声明由定义文件生成、
      应用改成"状态变化 → 算一遍 → 发布"、读取只读频道缓存 —— 见下一步记录
- [x] 轮次 3（agentxx 侧）：会话 id / 模型名 / 主题三条值广播 + `JsonValueReader`
- [x] 轮次 6（剩）：终端每帧值求值
- [x] 轮次 7（第一、二段）：槽位规则函数、内容运行时（共享库）
- [x] 轮次 9（musicxx 侧）：kit 参数据改名 `subtitle`、示例插件同步、属性表达式示例
- [x] 轮次 2（Dart 侧收尾）：绑定表达式的解析与求值（`expr.dart` / `applyBinds`）
- [ ] 轮次 7（剩）：agentxx 的内容路径改用 `ContentRuntime`；与 Dart `ContentHub` 共用的
      `fixtures/content-runtime-*.json`

## 共享库（`cxx_pluginxx_ui`）

三个提交：

1. `界面描述层: 值位置统一成一层, 补作用域链与能力段 values/slots`
   - 新增 `include/pluginxx/ui/value.h` + `src/value.cpp`：`applyValues` /
     `interpolateText` / `collectValueRefs` / `isValueId` / `isValueNodeKind` /
     `ValueReader` / `CallbackValueReader` / `ValueRefs` / `ValueReport`；
   - 新增 `include/pluginxx/ui/scope.h` + `src/scope.cpp`：作用域链与 `readScopeValue`
     （`scope:<命名空间>.slot.args` / `scope:<命名空间>.data` / 其余沿链找 `values`）；
   - `capabilities.h`：新增 `ValueCapabilities`（`var` / `bind` / `interpolation` /
     `expressions` / `kinds`）与 `SlotCapabilities`，`Capabilities` 尾部追加两段；
     `capabilitiesToJson` / `capabilitiesFromJson` 读写这两段，旧的 `bind` 与
     `values.bindings` 保留为粗粒度（没有 `values` 段时折回它）；
   - `$bind` 的字面量键写出改叫 `default`，读时 `default` 优先、旧键 `fallback` 仍能读；
   - 测试 `tests/test_value.cpp`（14 个用例）与 `test_resolve.cpp` 的 `$bind.default` 往返。
2. `界面描述层 Dart: 能力段的取值写法补 var 与 bind`（`variables` / `bind` 字段）
3. `注释与文档: 称呼改为主程序与插槽`

验证：`cxx_pluginxx_ui_tests` 94 个用例全绿（独立 Ninja 构建，MSVC），
`dart test` 115 个用例全绿。

## 共享宿主层（`cxx_pluginxx`）

`界面内容快照: 同时写 inputs/subtitle/short/slot, 依赖列表只留 depsJson`

- `contentsJson()`：`shortId` 与 `short`、`deps` 与 `inputs`、`depict` 与 `subtitle` 双写；
- `entriesJson()`：`type` 与 `slot` 双写；
- `buildContentPayload()`：载荷带 `short`；
- `UiContent` 去掉与 `depsJson` 重复的 `deps` 向量，读取改用 `inputs()`。

## agentxx

一个提交：`插件界面: 值位置统一走共享库值层, 装饰标题与弹窗类型改新名`

- `client_plugin_ui_binding.{h,cpp}`：求值改成共享库的 `applyValues`（`UiVariableReader`
  适配成 `ValueReader`，`local` 走 `ValueContext::local`）；依赖收集改成
  `collectValueRefs`；`topicsOfDocument` / `topicsOfBlocks` → `refsOfDocument` / `refsOfBlocks`；
  文档里的旧键 `vars` 仍能读；
- `client_plugin_ui_content.cpp`：生成输入改用 `UiContent::inputs()`，
  `ContentSpec.inputs` 取代 `ContentSpec.broadcasts`；
- `client_plugin_kit.h`：`ContentSpec.inputs`（id 数组）、`Content::generate` 的 `ctx` 以 id
  为键（删掉“id 换名字”的循环）、新增 `detail::inputIdsOfTable()`；
- `client_plugin_api.h`：`AgentxxOverlaySpec.type` → `kind`（kit、管理器、TUI、FFI 事件、
  JS 引擎一起改；JS 侧 `type` 仍作为读别名）；
- 装饰载荷 `displayName` → `title`（`DecorSpec`、`ClientToolDecor`、管理器读取时兼容旧键）；
- `tui_plugin_adapter.h` 不再手拼 `values` / `slots`，改由 `capabilitiesToJson` 从
  `tuiUiCapabilities()` 生成；TUI 如实上报 `var` / `bind` / `interpolation` 为真、
  `expressions` 为假。

验证：`agent/script/windows_debug_build.bat` 通过；`agentxx_test` 全部模块
45255 条断言 0 失败（含 `client_plugins` / `ui_kit` / `tui_*` / `boundaries`）。
补完 `var` 与插值的端到端用例后 `client_plugins` 1102 条断言 0 失败；
全部模块最后一次跑是 45262 条断言 0 失败。

## 轮次 8：版本与序号（`rev`）

提交：`插件界面: 结果版本统一为 rev`

- 工具行缓存：`ClientToolRenderEntry::rev` 与缓存键的版本号同源（`store()` 里
  `rev = ++versions_[key]`），删掉只写不读的实例代次字段 `generation`；
  `ClientToolRenderCache::version(key)` → `rev(key)`；
- 工具装饰：`ClientToolDecor::version` → `rev`，消息块缓存 key 读它；
- 弹窗：`UiOverlaySurface::rev`（打开时 1，结果真变了才 +1），
  `PluginUiAdapter::onOverlayUpdated(plugin, payload, rev)`，TUI 只换比已显示的新版本，
  FFI 事件 `overlay_updated` 带 `rev`；
- 文档：`ui-layer.md` 写清四条 `rev` 规则、`plugins.md` 的弹窗与注册表段落改新词、
  `ffi.md`（中英）补 `overlay_updated`。

验证：`agentxx_test client_plugins boundaries` 1140 条断言 0 失败；
`tui_tool_header tui_ui_items tui_surface tui_context_overlay tui_sidebar` 1496 条断言
0 失败。新增用例：同一键写入版本递增、广播失效后晚到的结果不进缓存且版本继续递增、
弹窗结果没变不递增版本。

## 轮次 5：参数、数据与作用域

提交：`插件界面: 文档取值改用作用域`（共享库：`值层: 表达式可读作用域, 作用域 id 支持成员路径`）

- 共享库：`$bind` 的表达式多了三个固定名字 `args` / `data` / `values`（由 `ValueContext::scope`
  给出）；`{"var": …}` 与字符串插值接受带成员路径的作用域 id；主程序不填 `local` 时，
  表达式里出现 `local` 记一条提示（值仍是 null）。引用收集不把 `scope:` 算进订阅（原本如此）。
- agentxx：`UiScope` 改为包裹共享 `pluginxx::ui::UiScope` —— `values` 放
  `scope:agentxx.surface/plugin/id/slot/title/order/part`，工具行的调用数据放 `args.tool`，
  插件常量数据放 `data`；`resolveUiDocument` / `resolveUiBlocks` 把作用域交给值层，
  不再填 `local`。生成函数的 `ctx.local` 保持原样（插件 API 入参，轮次 9 再对齐）。
- 文档与示例：`example_plugin` 的弹窗与装饰改用 `data.*`；`ui-layer.md` 的词汇表与 §8.3 改写，
  `plugins.md` 与共享库 `ui-schema.md` 同步。

验证：`cxx_pluginxx_ui_tests` 97 个用例全绿（新增作用域表达式、成员路径、`local` 提示三个）；
`agentxx_test client_plugins ui_kit boundaries tui_ui_items` 1626 条断言 0 失败
（`client_plugins` 新增：弹窗文档按 `var scope:agentxx.plugin` 取值、工具行文档按
`args.tool.name` 取值）。

## 轮次 9：文档、kit、示例与清理

提交：`插件界面: 生成上下文改用作用域, kit 与示例演示值写法`
（共享库：`界面模型: 文本值可带值位置原文, 补值位置快捷构造`）

- 共享库：
  - 新增 `build::valueVar` / `valueText` / `valueBind` / `valueNode`（JSON 形态的值位置），
    Dart 侧同名在 `src/value_build.dart`；`build.h` 自己包含 `utilxx_base/json.h`（之前靠包含顺序）；
  - `TextValue.rawJson`：kit 交给 `text` 的 `{"var": …}` / `{"kind": …}` 原样保存并写回，
    主程序求值时再换（`$bind` 仍由属性绑定记录）。没有这个字段时这些值在解析阶段就被丢掉，
    所以它不只用于示例；
  - `ui-schema.md` 与 CHANGELOG 同步；C++ 用例 +3（作用域 var、kit 传值对象、快捷构造），
    Dart 用例 +5。
- agentxx：
  - 生成函数的上下文不再叫 `local`：就是作用域三段 `args` / `values` / `data`；
    `UiScope` 去掉 `generationContext()`，三种界面的上下文构造改成直接取 `shared()`；
  - kit 的 `ToolRow`、JS 引擎的上下文中继、`example_js` 都改成新结构；
  - `example_plugin` 的弹窗演示 `$bind` / `var` / 插值 / `data` 四种写法；
  - 文档：`plugins.md`（工具行、内容生成上下文、JS 示例）与 `ui-layer.md`（中英）同步。

验证：`cxx_pluginxx_ui_tests` 100 个用例 0 失败；`dart test` 120 个用例通过；
`agentxx_test client_plugins ui_kit boundaries tui_tool_header tui_ui_items`
1811 条断言 0 失败。

## 轮次 1（musicxx 与共享库别名）

提交（musicxx）：`界面: 内容注册读新名 (inputs/subtitle/slot), 子模块升到统一值层`、
`文档: 内容注册词汇改用 inputs / subtitle`、`子模块: cxx_pluginxx_ui 升到内容注册读别名`；
共享库：`内容注册: 补 inputs / subtitle 读别名`。

- `src/host/js/js_engine.cpp`：内容注册读 `inputs` / `subtitle`（旧名 `deps` / `depict`
  仍能读）；声明项 `ui.item.register` 认 `slot`（旧名 `type`）；写回主程序时新旧名双写；
  生成上下文带 `inputs`（同时留 `deps`）；`content.entries` 补 `short`、`shortId` 继续写；
- `applyUiOpOnHost`：内容注册的 `inputs` 优先、`subtitle` 优先，形状不对仍返回参数错误；
- `lib/src/ui.dart`：`MusicxxPluginUIContent` 的新字段是 `inputs` / `subtitle`，
  `deps` / `depict` 留读别名，`short` 等同 `shortId`；`fromJson` 新名优先、旧名兼容；
- 共享库 `dart/lib/src/content_hub.dart`：`ContentRegistration` 补 `inputs` / `subtitle`
  读别名（字段名与构造参数不变，主程序侧的调用不用改）；
- 文档：`plugin-ui.md` / `plugin-js-api.md` / `plugin-api.md` 的内容注册段落改新词，
  `tools/ui_slots.def.json` 的搜索类型说明同步并用 `gen_contract.dart` 重新生成。

验证：`flutter test` 67 个用例通过、`flutter analyze` 无问题；
`pwsh tools/build_native.ps1` 通过；共享库 `dart test` 120 个用例通过。

## 轮次 3：单取值来源（musicxx 与音乐应用）

提交（musicxx）：`界面: 界面变量改成广播频道, 声明由定义文件生成`；
应用仓库：`界面: 变量取值改走广播频道`。

- **声明由定义文件生成**：新增 `withUiVariableBroadcasts`（`tools/contract/contract_core.dart`），
  把 `tools/ui_variables.def.json` 的全局变量并进广播声明表 —— 频道 id = 变量 id、
  `cache: latest`、`pushOnSubscribe` 由 `cache` 派生、`coalesce: false`。
  已经单独声明过的 7 个频道（`musicxx.app.lifecycle` / `musicxx.theme.*` / `musicxx.ui.*`）
  保留原声明；因此 `capability_ids.g.dart` / `.g.h` 与 `docs/plugin-broadcasts.md`
  从 27 条变成 63 条。
- **与能力同名的 4 个变量不占频道**：`musicxx.app.foreground` / `musicxx.player.volume` /
  `musicxx.player.speed` / `musicxx.player.pitch` 同时也是能力 id，声明成广播会让能力派发
  被当成广播发布（`dispatch cannot be used for a broadcast`）。它们仍是变量，值当场算。
- **应用侧**（`MusicxxUiVariableSources.dart`）：
  - `value(id)` 先读频道缓存，没发布过时算一次并补发；
  - 组监听改成 `_publishValue`（一次变化算整组，值没变的由频道自己跳过）；
  - `watch(id)` 对能建频道的变量订阅该频道（一条频道只订一次），没有频道的仍走本地回调；
  - `publishAll()` 在 `ExternPluginStore` 启动、`pushStateAll()` 之后调用；
  - `_publishedElsewhere` 的 7 个频道只读不重发（重发会把同一缓存改成两种形状）；
  - 进度变量 `musicxx.player.positionMs` 按 200 ms 节流发布。
- `ui_variables.g.dart` 多了 `MusicxxUiVariableBroadcasts`（声明表）、`MusicxxUiVariableId_c`
  （每个全局变量的 id 常量），变量元信息多了 `cache` / `coalesce` / `pushOnSubscribe`。
- `musicxx.app.lifecycle` 变量的值改成频道值（`foreground` / `background`），
  不再返回原始生命周期名（两个发布者写同一条频道会打架）。
- 应用里构造 `MusicxxPluginUIContent` 的两处改用新名（`subtitle` / `inputs`）；
  `ContentRegistration` 的构造参数不变，新名只有读别名。

验证：musicxx `flutter test` 72 个用例通过（新增 `test/ui_variables_broadcast_test.dart`
五个用例：每个全局变量都有 `cache: latest` 声明、作用域变量不占频道、推值只在 latest 上、
id 常量与定义同源）；`tools/build_native.ps1` 通过；`flutter analyze` 无问题。
应用仓库：`test/modules/search_plugin_type_test.dart` 19 个与 `page_background_test.dart`
21 个用例通过；`flutter analyze` 只剩仓库原有的 1 条 info。

## 轮次 6（第一段）：每帧值的模型

提交（共享库）：`界面模型: 每帧值记进 Item, 补 hasPerFrameValues 与 nodeOf`；
两个仓库的子模块指针一起升。

- `item.h`：新增 `AttrNode{attr, nodeJson}` 与 `Item::valueNodes`（与 `binds` 平行）。
  **名字不叫 `nodes`**：`Item::nodes` 已经是 `Tree` 的子节点列表，不能重名。
- `parse.cpp`：值位置写成 `{"kind": …}` 节点时，把节点原文记进 `valueNodes`，字段保留字面量
  或默认值；第一版支持的位置是 `value/text/color/visible/width/height/size/gap/opacity/blur`。
  `sizeValueOf` / `edgesOf` 遇到节点对象不再当非法值告警。`dump` 原样写回，往返不丢。
- `value.cpp`：`hasPerFrameValues(item)`（含子块）、`hasPerFrameValues(blocks)`、
  `nodeOf(item, attr)`。引用收集本就能认节点里的 `source`（`walkNode`），不用改。
- 测试：两个用例（节点存原文/字段保持默认/往返稳定；子块里的节点也算、尺寸位置不告警）；
  `cxx_pluginxx_ui_tests` 102 个用例 0 失败。
- musicxx 侧：子模块升级 + `tools/build_native.ps1` 通过 + `flutter test` 72 个用例通过。

未做：节点解析与求值（19 个节点）、agentxx 的帧驱动与 `hasUiAnimation` 接入、
与 Dart 共用 `fixtures/value-nodes/*.json` 的时间序列对照。

## 轮次 6（第二段）：19 个节点与共用夹具

提交（共享库）：`界面值运行时: 19 个每帧节点与共用夹具`。

- 新增 `value_node.h` / `value_node.cpp`：`Value`（`vec4` 或文本）、`ValueProgram`
  （解析 + 每帧求值，`smooth` 的状态按节点路径保存，`reset()` 清掉）、`ValueSourceReader`、
  `easeApply` / `lfoApply` / `isValueNodeKindName` / `isPerFrameKindName`；
  19 个节点与 Dart 的 `value_runtime.dart` 同名同参数（`source` / `const` / `tween` / `lfo` /
  `smooth` / `add` / `mul` / `min` / `max` / `mix` / `clamp` / `remap` / `format` / `concat` /
  `cmp` / `logicAnd` / `logicOr` / `logicNot` / `select`）；节点与嵌套上限沿用 32 / 8；
- `fixtures/value-nodes/{tween,lfo,smooth}.json`：由 `dart/tool/gen_node_fixtures.dart`
  用 Dart 实现生成（节点 + 采样时间 + 期望的 4 个分量），两端各有一个用例读同一份文件；
- 测试：`tests/test_value_node.cpp` 10 个用例（字面量与 `const`、`source` 回退、`tween` 三种重复、
  `lfo` 四种波形、`smooth` 首帧与推进、算术与组合、文本节点、比较与逻辑、非法节点被拒、
  夹具与 Dart 一致）；`cxx_pluginxx_ui_tests` 112 个用例 0 失败，`dart test` 123 个用例通过。
- agentxx：`hasUiAnimation` 除了动画块，还看 `tween` / `lfo` / `smooth`（值位置写在哪里都能
  找到：最后把所有成员再走一遍）；构建通过，`client_plugins` / `ui_kit` / `boundaries` /
  `tui_ui_items` / `tui_surface` 2487 条断言 0 失败。

未做：agentxx 帧驱动（拿 `ValueProgram` 每帧求值并交给渲染层）、TUI 的 `expressions: false`
降级路径实测、musicxx / GUI 的节点演示。

## 轮次 7（第一段）：槽位规则函数

提交（`cxx_pluginxx`）：`槽位: 补可嵌套与只画一份两个纯函数`。

- `uiSlotNestable(kind)`：只有 `insert` / `replace` 能被 `UISlot` 嵌进界面；
- `uiSlotSingle(kind)`：`replace` / `selectable` / `pageBackground` / `page` / `overlay`
  是"同一时刻只画一份"，`insert` 每份都画，`item` 只是数据。
  两个函数与 Dart 的 `SlotSpec.nestable` 与 `ContentHub.contentsOf` 的取舍一致。
- musicxx：子模块升级 + `tools/build_native.ps1` 通过 + `flutter test` 72 个用例通过。

未做：`ContentRuntime`（激活、订阅计数、串行重生成、`rev`、记忆化、嵌套与循环保护）
与 agentxx 内容部分的接入；`fixtures/content-runtime-*.json` 两份实现共用的用例。

## 轮次 3（agentxx 侧，第一段）：会话 id 的值广播

提交：`插件界面: 补会话 id 的值广播`。

- `agent/schema/ids.def.json` 加 `SessionId = "agentxx.session.id"`，
  `dart run agent/tool/gen_ids.dart` 重新生成 `agentxx_broadcast_ids.h`（`--check` 通过）；
- `ClientPluginManager::publishSessionIdValue()`：在发布 `agentxx.client.state` 的四处（就绪 /
  连接状态变化 / 会话切换）同时发一次值广播，载荷就是会话 id 字符串；
- 文档：`plugins.md` 的频道表与广播段落（中英）补上这条。

验证：`windows_debug_build.bat` 通过；`client_plugins` 1127 条、`boundaries` 22 条断言 0 失败；
`gen_ids --check` 与声明一致。

未做：`agentxx.model.name` / `agentxx.ui.theme`（需要把模型与主题从 agent / TUI 接到 client
管理器）、共享库的广播读取器收成一个实现、绑这条频道的插件级用例。

## 轮次 3（agentxx 侧，第三段）：模型名与主题的值广播、取值器统一

提交：`插件界面: 补模型名与主题两个值广播`；共享库 `值层: 补 JSON 取值器, 主程序不再自己写转换`；
文档：`文档: 补模型名与主题值广播`。

- `ids.def.json` 加 `ModelName = "agentxx.model.name"` 与 `UiTheme = "agentxx.ui.theme"`，
  重跑 `gen_ids.dart`；
- `ClientPluginManager::setModelName` / `setUiTheme`：值没变不重新发布，变了就发一条
  `cache: latest` 的值广播；
- 发布点：TUI 拿到 `setPluginManager` 时推一次主题与（已知的）模型名；
  `setPendingModel`（用户选模型）、`WireModelInfo`（服务端首次给模型信息）后推模型名；
  设置弹窗切主题的回调里推主题；
- 共享库：新增 `JsonValueReader` / `JsonCallbackValueReader`（`readJson` 给 JSON，
  `read` 由基类转表达式值），agentxx 的 `ReaderAdapter` 删掉，两处求值改用共享实现；
  共享库用 +1 个用例（126 个 0 失败）。
- 测试：`client_plugins` 新增一组（绑 `agentxx.model.name` / `agentxx.ui.theme`，推值后就地重算、
  值没变不重发），共 1142 条断言 0 失败。

## 轮次 6（第三段）：终端每帧值求值

提交：`界面: 终端绘制前求值每帧节点`；文档：`文档: 终端每帧值的求值方式与 source 的取值说明`。

- 新增 `agent/client/{include,src}/agentxx-client/io/tui/ui_value_runtime.{h,cpp}`：
  - `UiValueRuntime::applyFrame(items, nowMs)`：收集块树（含子块 / 列表头尾 / 工具条 /
    列表项自定义内容），把 `Item::valueNodes` 的每个节点解析一次（按 `属性名@节点原文` 缓存），
    之后每帧只求值，结果写回 `value/text/color/visible/width/height/size/gap/opacity/blur`；
  - 时间基准按节点第一次出现算（重画不会让动画从头开始），`smooth` 的上一次输出存在缓存里；
  - 节点 10 秒没出现就丢掉，同时保留上限 512 个；无效节点记一条告警，文本位置清空
    （否则 `TextValue::rawJson` 会把节点原文画出来）；
  - `source` 节点在终端取不到值（客户端没有广播缓存），按节点自己的 `fallback` 算。
- `renderItems` 在适配后的副本上调用它：所有画插件界面的地方（弹窗、状态栏、消息装饰、
  面板 / Info）都自动生效，渲染代码不需要知道节点。
- 侧边栏内容有渲染缓存：`UiContentKey` 加 `frame`，内容里有每帧值时每帧重建一次
  （`agent_tui.cpp` 构建时用 `hasPerFrameValues` 记标记），否则值会定格在第一帧。
- 测试：`tui_ui_items` 新增四组（`tween` 按时间推进与循环、子块里的开关、`smooth` 追目标、
  节点文本写回与非法节点降级），333 条断言 0 失败。
- 文档：`tui.md` §1.4、`ui-layer.md`（中英）§4 补每帧值的求值方式与 `source` 的限制。

## 轮次 7（第二段）：内容运行时（共享库）

提交（共享库）：`内容运行时: 注册激活订阅与串行请求的共用实现`；两个仓库子模块指针一起升。

- 新增 `include/pluginxx/ui/runtime.h` + `src/runtime.cpp`：
  - `ContentRegistration` / `ContentEntry` / `ContentRequest` / `ContentChange`（五种变化）
    与 Dart 侧 `content_hub.dart` 同名同义；`SlotInfo` 由主程序回答位置的形态；
  - `ContentVariableReader`（取值 + 订阅，运行时自己记计数）、`ContentPipeline`（结果 → 文档）
    与默认实现 `DefaultContentPipeline`（先换值位置再解析，输入值按完整 id 优先）；
  - `ContentRuntime`：注册 / 激活（深度、循环、能不能嵌）/ 取消激活、订阅计数、
    串行请求（进行中的请求只保留最新一份输入，结果回来后补发）、`rev`（晚到丢弃、
    相同版本不重复通知）、失败保留上一次内容、按 `(rev, 输入值)` 记忆化、
    `replace` / `selectable` / `pageBackground` 的取舍、`onlyIds`、位置监听；
  - `ExprValue::toJson()`：作用域值取出来要变成 JSON 时用。
- 测试：`tests/test_runtime.cpp` 13 个用例（激活订阅请求、串行补发、相同输入不重复请求、
  过期结果、失败保留、嵌套深度与循环、替换位置只请求生效的一份、`onlyIds`、记忆化、
  插件卸载与全部失效、选中项与路由、取不到值与作用域值）；共享库 125 个用例 0 失败。
- 未做：agentxx 内容路径换成 `ContentRuntime`；与 Dart `ContentHub` 共用的
  `fixtures/content-runtime-*.json` 与 Dart 侧运行器。

## 轮次 3（agentxx 侧，第二段）：会话 id 的插件级用例

提交：`测试: 内容绑定会话 id 值广播后就地重算`。

- 自定义弹窗文档写 `{"broadcasts": {"sess": "agentxx.session.id"}}` 与
  `{"var": "sess"}`：打开时读到当前会话 id，`onSessionSwitched` 后就地重算成新值；
- `client_plugins` 1134 条断言 0 失败。
- 未做：`agentxx.model.name` / `agentxx.ui.theme`（需要把模型与主题从 agent / TUI 接到
  client 管理器并加发布点）、共享库的广播读取器收成一个实现。

## 构建脚本：只编指定目标与 --quick

提交：`构建脚本: debug 构建支持只编指定目标与 --quick 内层构建`；
文档：`文档: 补 debug 构建的指定目标与 --quick 用法`（`docs/{zh-cn,en}/build/windows.md`、`AGENTS.md` §4.1）。

- 不带参数 = 全量；带目标名只编那几个（`agentxx_lib_repo` / `agentxx_test_repo` /
  `agentxx_client_repo`），默认不安装不拷贝（安装要求每条规则的文件都在，只拷一部分会新旧混在一起）；
- `--quick [lib|test|client|all]`：直接驱动构建目录里的内层工程（先编库、安装库、再编点名的工程，
  并把测试程序装进 `exec/`），跳过约 40 个依赖工程的重复配置；实测无改动时库约 15 秒、
  库加测试约 20 秒（顶层只点名库目标空跑要 35 分钟）。
- 本次后续验证都走 `--quick`，提交前跑一次完整构建。
- 参数变多后文件涨到 400 行，**纯 LF 的批处理文件会让 cmd.exe 找不到 goto 标签**
  （实测报 `The system cannot find the batch label specified - args_scope_ready`）。
  本文件因此改用 CRLF（`i/crlf w/crlf`），并在文件头写了一行原因。

## 轮次 9（musicxx 侧）：kit 参数与声明载荷改用新名

提交（musicxx）：`界面: kit 参数与声明载荷改用 subtitle / inputs`、`文档: JS 示例改用 subtitle`。

- `plugin_kit.h` 的 `uiContentRegister` 形参改 `subtitle` / `inputsJson`（C 结构里的
  `depict` / `deps_json` 不改，旧插件不用重编）；
- `js_engine.cpp`：`broadcast.declare` 与 `capability.define` 的载荷同时写 `subtitle` 与
  `depict`（新名优先、旧名仍能读）；`docs/plugin-js-api.md` 示例改用 `subtitle`。
- 未做：kit 组件参数（`settingRow` / `switchRow` / `inputRow` / `passwordRow` /
  `selectRow` / `overlayRow` 的 `depict`）改名要重跑 `gen_ui_kit` 并改约 60 处示例插件调用，
  单独提交再做；示例插件演示 `$bind` 与值节点未做。

## 轮次 9（musicxx 侧）：kit 参数改用 `subtitle`

提交（musicxx）：`界面: kit 组件参数改用 subtitle, 示例插件同步`。

- `schema/musicxx-ui-kit.def.json`：`settingRow` / `switchRow` / `inputRow` /
  `passwordRow` / `selectRow` / `overlayRow` 六个组件的参数 `depict` → `subtitle`；
  重跑 `tools/gen_ui_kit.ps1` 与 `tools/sync_ui_kit.ps1`（JS kit、C++ 头、组件文档、
  六个示例插件里的 kit 副本一起更新）；
- `overlayRow` 的动作参数：同时写 `subtitle` 与 `depict` —— 应用侧浮层现在读 `depict`，
  两个键都写，应用改成读新名时不用再发一版插件；
- `plugin_kit.h` 的功能埋点声明载荷同样双写（C 结构里的 `depict` 字段不改，旧插件不用重编）；
- 示例插件里的 kit 调用与手写行（`params.subtitle`、`STYLE_SUBTITLES` /
  `ICON_IMAGE_SUBTITLES` 两张说明表）一起改名；内容注册的旧键 `deps` 也改成 `inputs`；
- `tools/gen_ui_contract.dart` 的示例改写成 `subtitle` + `inputs`，
  `docs/ui-slots.md` 重新生成。

验证：`tools/build_native.ps1 -Config Debug -RunTests` 构建通过、572 条检查 1 条原本就
失败的用例（`切换后设置页显示的速率随之变化`）；`flutter test` 里与本任务相关的用例全绿。

## 轮次 2（Dart 侧收尾）：绑定表达式

共享库提交：`界面描述层 Dart: 绑定表达式的解析与求值`、`界面描述层 Dart: 绑定的变量 id 按点铺成嵌套对象`、
`文档: 接入指引用词修正`。

- 新增 `dart/lib/src/expr.dart`：与 C++ `expr.h` 同一套语法与求值规则（词法 / 递归下降 /
  求值 / 引用名字），`UiExpr.parse` / `eval` / `rootNames`；
- `bind.dart` 新增 `applyBinds(raw, values, {enabled})`：纯 JSON 变换，把 `{"$bind": …}`
  换成求值结果，返回 `value` / `missing` / `refs` / `problems`；`enabled: false`（能力段
  没声明）时只铺 `default`；
- 变量 id 本身带点，而表达式里的 `.` 是取成员：求值前按点把 id 铺成嵌套对象，
  所以 `$bind: "musicxx.song.name"` 与 `{"var": "musicxx.song.name"}` 取的是同一个值；
- 两端跑同一份 `fixtures/bind-expr.json`（C++ 新增 `tests/test_expr.cpp`）：
  C++ 128 个用例、Dart 167 个用例全绿；
- musicxx 应用：`MusicxxUiContentPipeline_c` 先 `applyBinds` 再 `bindVariables`；
  示例插件在播放列表顶部那一行演示 `$bind`（并把 `musicxx.song.artist` 写进 `inputs`）；
- 文档：`docs/ui-schema.md` 加“属性表达式”一节，`docs/integration.md` 加“解析前先把值位置
  换成当前值”（三步与两端入口），`CHANGELOG.md` 记一条。

验证：`flutter test`（应用）里新加的两条 `$bind` 用例通过；顺带修正
`playing_icon_view_test.dart` 里两条按旧规则写的用例（空块树现在是合法内容，
“坏内容”改用认不出的形状）。

## 遗留收尾：共用夹具与字段名

### 内容运行时与 Dart 跑同一份夹具

- 新增 `fixtures/content-runtime-basic.json`：5 个用例覆盖“激活时各请求一次 / 输入变了重发、
  同值不重发 / 晚到版本丢弃且失败保留上一份 / `ids` 只请求指定内容、取消激活后不再请求 /
  `replace` 位置只留一份”；步骤是 `register` / `activate` / `result` / `fail` / `value` /
  `deactivate` / `expect`。
- C++ 运行器在 `tests/test_runtime.cpp`（`运行时夹具与Dart同一份`），Dart 运行器是
  `dart/test/content_runtime_fixture_test.dart`；两边读同一个文件，规则改歪了会一起失败。
- 验证：`cxx_pluginxx_ui_tests` 129 个用例 0 失败；`dart test` 174 个用例全过。

### agentxx 内容路径不迁到 `ContentRuntime`（有意不做）

先纠正一处记录：插件界面只在客户端（`agent/client` 的 TUI 与 FFI 宿主各自建
`ClientPluginManager`），agent 侧的 `PluginManager` 不碰界面内容，挂载 / 卸载是客户端本地的事，
**与 wire 协议无关**；之前写的“要给 wire 加消息”是错的。

真正的原因是接入面与现有模型对不上：

- 接入点在 `ClientPluginManager`（client 进程内）：它把注册表与缓存整理成 `uiContentSnapshot()`，
  TUI 与 FFI 都从快照读，渲染不跑插件代码；`ContentRuntime` 要求宿主对每个位置 `activate` /
  `deactivate`，并实现 `render(entry, handle)`。
- 要迁就得：给 TUI 的槽位 / 面板与 FFI 宿主各加“显示 / 收起”通知；把 `uiContentSnapshot()`
  改成从运行时条目生成（或去掉 `UiRegistry` 那份状态）；把 `min_interval_ms` 的节流补在运行时
  外面（运行时的注册结构有这个字段，但 runtime.cpp 不按时间节流，而 agentxx 有定时器与待刷新记录）。
- 规则本身已经一致：按 `inputs`（`topics.input`）过滤后请求、同一内容同时只跑一次且待刷新只留最新、
  晚到版本丢弃、失败保留上一份；迁过去不会带来行为上的改善。
- 运行时只管“位置上的内容”，agentxx 还另有浮层（`uiOverlay_`）、工具装饰与工具行
  （`decor` / `toolRenderCache_`）几套相邻状态，迁一半只会变成两套并存。
- 成本：约 400 行、`uiContent_` 约 60 处调用点，外加两端壳子的挂载通知与用例。
- 将来真要做，前提是：客户端壳子能稳定上报挂载 / 卸载（TUI 的槽位与面板、FFI 的对应接口），
  并确定 `uiContentSnapshot()` 是保留还是整个换成运行时。

### 字段名收尾（共享库 Dart 与 musicxx 应用）

- 共享库 Dart：`ContentRegistration` 的 `depict` / `deps` 改成 `subtitle` / `inputs`（与 C++
  `runtime.h` 一致），旧名留成 getter；`SlotChoiceEntry.depict` 同样改成 `subtitle`；
  `content_hub.dart` 内部与 Dart 测试改用新名。
- musicxx 应用的插件界面层：`PluginRenderContentEntry_c` / `PluginRenderCandidate_c` /
  `PluginRenderSettingChoice_c` 的 `depict` 改成 `subtitle`；候选 JSON 只写 `subtitle`
  （按计划“只写新名”）；浮层参数、功能埋点与音源声明、音效项声明都改成先读 `subtitle`、
  读不到再读 `depict`；音效列表输出 `subtitle`；内容注册按 `subtitle` / `inputs` 传给运行时。
- 插件界面层之外的应用模型不动：`PluginItem.depict`、`Langs` / `SettingStore`、歌单 / 歌词实体、
  音效条目、UI 变量清单（`MusicxxUiVariableSpec_c`）与功能埋点 / 音源声明模型——它们会进本地存储、
  局域网协议或已发布的插件接口，改名要么要迁数据，要么要再开一轮别名。
- 随包文档与生成物一起更新：`docs/plugin-api.md` / `plugin-shader-bundle.md` /
  `plugin-native-api.md`、`tools/ui_slots.def.json` 与 `dart run tools/gen_contract.dart` 的生成结果、
  C 接口头里内容快照的字段说明。

验证：

- 共享库：`cxx_pluginxx_ui_tests` 129 个用例 0 失败；`dart test` 174 个用例全过；
  `dart analyze` 干净。
- agentxx：`windows_debug_build.bat --quick all` 通过；`agentxx_test` 七个模块
  2742 条断言 0 失败。
- musicxx 包：`dart run tools/self_check.dart` 通过（快照里 `depict` 与 `subtitle`、
  `deps` 与 `inputs` 都写）。
- musicxx 应用：`flutter analyze` 无错误；相关 6 个测试文件 274 条用例通过，另 1 条是
  本来就失败的 `ExternPluginPlatform_c`；全量 `flutter test` 3751 通过 / 29 失败，
  失败构成为：7 条是整目录跑时“模块文件没有 `main`”的结构性失败，7 条是原来就有的
  4 个用例（`broadcast_value` / `cli_logs` / `ExternPluginPlatform_c` / `test_config`，
  `main_test` 与模块文件各报一次），15 条是本机没有 Impeller 与 Flutter 的
  `SnapshotWidget` 变化引起（`page_below_cover` 两条把改动 stash 后重跑仍失败）。

## 遗留事项

### 之前一轮的验证

- 共享库：`cxx_pluginxx_ui_tests` 125 个用例 0 失败（新增 13 个内容运行时用例）；
  改了共享库头文件后独立构建目录先删再全量编（旧 obj 会与新的内联定义冲突）。
- agentxx：`windows_debug_build.bat --quick` 通过；`client_plugins` 1134 条、
  `ui_kit` 165 条、`boundaries` 22 条、`tui_ui_items` 333 条、`tui_surface` 856 条、
  `tui_sidebar` 45 条、`tui_tool_header` 179 条断言 0 失败。
- musicxx：`tools/build_native.ps1`（Release）与 `-Config Debug -WithTests` 构建通过；
  原生测试 572 条检查 1 条原本就失败（见下一条）。

- **musicxx 原生测试有一个本来就失败的用例**：`musicxx_extern_plugin_test` 的
  “切换后设置页显示的速率随之变化”（把本轮改动 stash 后重跑仍失败），与本次任务无关：
  设置页的速率文字是生成时的字面量，切速率后重新生成没拿到新值。
  `flutter test`、`flutter analyze` 与原生构建都正常。
- **轮次 7 剩**：已处理——共用夹具与两端运行器已补，agentxx 内容路径**有意不迁**到
  `ContentRuntime`（理由与将来的前提见上面“遗留收尾”一节）。
- **轮次 9 剩**：已完成——kit 组件参数改成 `subtitle`、示例与文档同步，`gen_ui_kit` 已重跑。

- **轮次 3 的 agentxx 侧**：已完成（会话 id / 模型名 / 主题三条值广播 + `JsonValueReader`）；
  旧的遗留说明保留在下面，仅作为当时的状态记录。

- **musicxx 的声明项 `data.depict`**：已完成——应用侧读 `subtitle` 优先、旧名兼容，
  kit 载荷两个名字都写；文档与生成物已改。
- **轮次 3 的 agentxx 侧**：`agentxx.*` 界面变量（会话 / 模型 / 主题）还没加 id 与发布点；
  目前插件只能绑 `agentxx.client.state` / `agentxx.client.regions` 这类已有频道。
  共享库的广播读取器也还没收成一个实现（agentxx 的 `BroadcastVariableReader`
  仍是自己接 `BroadcastRegistry`）。
- **轮次 6 / 7 / 9（musicxx 侧）**：已完成——每帧值与值运行时（`value_node.h` / `Item::nodes` /
  `hasPerFrameValues` / TUI `expressions:false` / 与 Dart 共用的夹具）与 kit 收尾都已落地；
  `ContentRuntime` 在共享库与 musicxx 的 Dart 侧使用，agentxx 有意不迁（见前文）。
- `UiContent` 去掉 `deps` 是 C++ 接口的破坏性改动：musicxx 侧已同步（`musicxx_host_ui.cpp`），
  但它的第三方原生插件若直接读 `content.deps` 需要改用 `inputs()`——已发布插件里没有这样的用法。
