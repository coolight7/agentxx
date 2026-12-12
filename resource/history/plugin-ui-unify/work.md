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
- [ ] 轮次 1（musicxx）：`js_engine.cpp` 读新名，声明项写新名 —— 见遗留事项
- [ ] 轮次 3：内置变量改广播
- [ ] 轮次 5：参数、数据与作用域链（agentxx 的 `local` → `scope:agentxx.*`）
- [ ] 轮次 6：每帧值与动画
- [ ] 轮次 7：内容运行时
- [ ] 轮次 8：版本与序号（`rev`）
- [ ] 轮次 9：文档、kit、示例与清理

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

## 遗留事项

- **musicxx**：`js_engine.cpp` 与宿主还没读新名（`slot` / `inputs` / `subtitle`），
  子模块指针也没升到本次的共享库版本；`tools/ui_variables.def.json` 的广播声明与生成器
  未动。本次只在这两个仓库的源码里留了一处“依赖列表不再保存第二份”的改动，
  需在 musicxx 侧构建与 `flutter test` 通过后再提交。
- **轮次 3 / 5 / 6 / 7 / 8 / 9 未做**：内置变量改广播、作用域链落到 agentxx
  （`local` → `scope:agentxx.*`）、每帧值与值运行时、`ContentRuntime`、
  `rev` 统一、kit 与示例收尾。
  共享库已经备好前置件（`UiScope` / `readScopeValue` / `isValueNodeKind` /
  `values.kinds`），缺的是各宿主的接入。
- `UiContent` 去掉 `deps` 是 C++ 接口的破坏性改动：musicxx 侧已同步（`musicxx_host_ui.cpp`），
  但它的第三方原生插件若直接读 `content.deps` 需要改用 `inputs()`——已发布插件里没有这样的用法。
