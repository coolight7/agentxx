# 计划：适配 cxx_pluginxx_ui 的按 kind 拆分模型（uiApiVersion 7）

## 1. 背景

子模块 `agent/third_party/cxx_pluginxx_ui` 升到 `0fb6965`（原 `54cbdcc`），带来三件事：

1. **界面模型按 kind 拆成子类**：`Item`（`include/pluginxx/ui/item.h`）变成抽象基类，
   只留公共字段（`kind` / `id` / `fallback` / `foreign` / `visible` / `action` /
   `children` / `binds` / `valueNodes`）与虚函数（`clone` / `kindName`）；
   33 个内置块各有一个子类（`include/pluginxx/ui/gen/model.g.h`，成员名 = JSON 字段名），
   另有 `ClientItem`（客户端定义块）与 `UnknownItem`（认不出的 kind）。
   块的所有权类型是 `ItemPtr = std::unique_ptr<Item>`。`Document::blocks`、
   `ListItem::custom`、`ClientField::blocks`、`build::*` / `kit::*` 的返回值全部换成 `ItemPtr`。
   字段访问用 `as<TextItem>(item)->text` 或生成的 `fieldText` / `fieldString` … 访问器。
2. **`ValueScope` 块（`uiApiVersion` 6 → 7）**：`optional` 级、适配规则 `flatten`，
   TUI 不支持也不声明。
3. **`Spinner.color` 缺省**：解析与模型默认值改成 `hint`。

同时子模块自带的编译错误：`include/pluginxx/ui/runtime.h` 已在类内定义
`ContentRuntime() : ContentRuntime(Options{}) {}`，但 `src/runtime.cpp:1229` 还有一份
同名构造函数定义，MSVC 报 C2084（合并分支时带回来的）。

不跟改的后果：agentxx 的 lib / client / 插件 / 用例全部编不过（`std::vector<Item>`
不能实例化抽象类、字段名找不到）。

## 2. 现状调查

### 2.1 子模块

- `include/pluginxx/ui/item.h`：`Item` 抽象基类 + 公共字段；`using ItemPtr = std::unique_ptr<Item>`；
  免费函数 `as<T>(Item&)` / `as<T>(const Item&)` / `as<T>(ItemPtr&)` / `as<T>(const ItemPtr&)`。
- `include/pluginxx/ui/gen/kinds.g.h`：`enum class BlockKind`（33 个内置 + `Client` + `Unknown`）
  与 `kBlockKindNames`。
- `include/pluginxx/ui/gen/model.g.h`：每个 kind 的 `struct XxxItem final : Item`；
  `makeItem(BlockKind)`；字段表 `fieldText` / `fieldString` / `fieldBool` / `fieldInt` /
  `fieldFloat` / `fieldSize` / `fieldEdges` / `fieldAction` / `fieldBlocks` /
  `fieldListItems` / `fieldMenuItems` / `fieldPairs` / `fieldColumns` / `fieldRows` /
  `fieldNodes` / `fieldThresholds` / `fieldOptions` / `fieldNumbers` / `fieldColors` /
  `fieldValueJson`；按名字取整组字段的 `itemHeader` / `itemFooter` / `itemToolbar` /
  `itemSlotFallback` / `itemListItems` / `itemMenu` / `itemItemMenu` / `itemPairs` /
  `itemColumns` / `itemRows` / `itemNodes` / `itemClientFields`；
  `forEachChildBlocks(item, fn)` 遍历一个块直接持有的全部子块数组。
- 字段重命名（与旧 `Item` 平铺字段对比）：
  - `Text.textType` → `TextItem.type`；`Markdown.markdown` → `MarkdownItem.text`；
  - `Control.valueJson` → `ControlItem.value`；`Control.minValue/maxValue` →
    `ControlItem.min/max`；`Sparkline.glyphHeight` → `SparklineItem.height`；
    `Sparkline.minValue/maxValue` → `SparklineItem.min/max`；
  - `ListView.headerBlocks/footerBlocks` → `ListViewBaseItem/ListViewItem.header/footer`；
  - `ThemeScope.themeDataJson` → `ThemeScopeItem.data`；`UISlot.slotArgsJson` →
    `UISlotItem.args`；`UISlot.slotFallback` 还在；
  - `Item.known` → `item.isKnown()`（`kind != BlockKind::Unknown`）；
  - `Item.kind` 从字符串变成 `BlockKind` 枚举；规范名用 `item.kindName()`。
- `build.h`：`build::node` 返回 `ItemPtr`；`build::text/title/caption/markdown/divider/gap/
  spacer/row/column/expanded/sizedBox/padding/align/stack/card/button/badge/progress/kv/
  collapse/spinner/icon/image/control` 全部返回 `ItemPtr`，容器参数改成 `ItemPtr`
  （`unique_ptr` 不能放进 `initializer_list`，`build::row(a, b, ...)` 用变参）；
  `build::withGap(ItemPtr, double)` 就地改 `RowItem` / `ColumnItem` 的 gap。
- `parse.h` / `adapt.h` / `resolve.h` / `plain_text.h` / `value.h` / `frame_runtime.h`：
  相应改成 `ItemPtr` / `vector<ItemPtr>`；`hasPerFrameValues` / `runsAnimation` 同样。
- `kit.g.h`：kit 组件返回 `pluginxx::ui::ItemPtr`。

### 2.2 agentxx lib

- `agent/lib/include/agentxx/ui_desc/interrupt_ui.h`：`itemOf` 返回
  `std::optional<pluginxx::ui::Item>` → 改 `pluginxx::ui::ItemPtr`（空指针 = 无法映射）。
- `agent/lib/src/ui_desc/interrupt_ui.cpp`：
  - `itemOf` 用 `Item item; item.kind = "..."; item.xxx = ...` 平铺赋值，逐分支改成
    对应子类（`TextItem` / `MarkdownItem` / `ClientItem` / `GapItem` / `ControlItem` /
    `ButtonItem` via `build::button` / `RowItem` via `build::row` / `ColumnItem` /
    `PaddingItem` 等）；
  - `withIndentColumns(Item&&) -> Item` 改成 `withIndentColumns(ItemPtr) -> ItemPtr`
    （返回 `PaddingItem`，把子块挂进 `children`）；
  - `blockOf(const Item&)` 按 `item.kind` / `item.kindName()` 分派，读子类字段；
  - `interruptUiPlainText` 用 `std::vector<ItemPtr>`。
- `agent/lib/include/agentxx/ui_desc/interrupt_presets.h` / `src/ui_desc/interrupt_presets.cpp`：
  用 `pluginxx::ui::Item` 值类型拼内容块的辅助函数（`contentBlock` / `withIndent` 等），
  改成 `ItemPtr` 传递。
- `agent/lib/include/agentxx/plugin/api/client_plugin_kit.h`：
  - `blocksJson(const std::vector<pluginxx::ui::Item>&)` → `const std::vector<ItemPtr>&`；
  - `showItemsOverlay` 的 `items` 参数同样；
  - `DecorSpec::items` → `std::vector<pluginxx::ui::ItemPtr>`；
  - `ActionController::makeButton` 返回 `pluginxx::ui::ItemPtr`，设置 `color` 时用
    `as<ButtonItem>`。
- `agent/lib/include/agentxx/plugin/api/agentxx_ui_kit.g.h`：重新生成即可（返回 `ItemPtr`）。
- `agent/lib/src/plugin/client/client_plugin_ui_content.cpp`：只碰 `Document`（`blocks`
  类型变化），确认无 `Item` 值类型用法。
- `agent/lib/src/plugin/client/client_plugin_interaction.cpp`：`parseDocument(parsed).title`
  不受影响。
- `agent/lib/src/plugin/client/client_plugin_manager.cpp` / `client_plugin_tool_render.cpp`：
  只调 `plainTextJson`，不受影响；`manager.cpp` 里有一个自己的 `struct Item`（无关）。
- `agent/lib/src/plugin/client/client_plugin_ui_binding.*`：只用 JSON / `ValueRefs`，不受影响。

### 2.3 agentxx client（TUI）

`ui_components.h` 的公开接口按值类型写死：

- `std::vector<pluginxx::ui::Item>` / `pluginxx::ui::Item` 出现在 `adaptItems`、`adaptItem`、
  `renderItems`、`renderItem`、`measureItem`、`measureItems`、`handleFormControlHit`、
  `handleFormKeyInput`、`validateForm`、`formValues`、`initFormState`、`collectControlIds`、
  `itemFromInterruptBlock` 等签名里；全部改成 `ItemPtr` / `std::vector<ItemPtr>`。
- `ui_components_internal.h`：`using pluginxx::ui::Item;`，各类渲染函数参数是 `const Item&`：
  - 按 kind 的渲染函数（`renderTextBlock` / `renderMarkdownBlock` / `renderButtonBlock` /
    `renderSpinnerBlock` / `renderCollapseBlock` / `renderTableBlock` / `renderKeyValueBlock` /
    `renderTreeBlock` / `renderSparklineBlock` / `renderProgressBlock` / `renderControlBlock` /
    `renderListViewBlock` / 容器类）改成在函数内 `as<XxxItem>(item)` 取子类字段，或直接
    改签名收子类引用；
  - 公共辅助：`fallbackRows`、`mergeAdjacentTextButton`、`renderChildren`、
    `renderTextWithButton`、`mergeTextButton`、`renderItemRows`、`textLines`、`buildDiagram`、
    `findControl`、`initControlState`、`defaultEditText`、`validateNumber`、`stepOf` 等
    改成 `ItemPtr` 并在需要字段的地方转子类（`textLines` 收 `const TextItem&`）。
  - `renderListBlock` 同时处理 `ListViewBaseItem` 与 `ListViewItem`：抽一个通用字段视图
    （`items` / `layout` / `variant` / `height` / `padding` / `hasPadding` / `emptyText` /
    `itemAction` / `header` / `footer` + ListView 的 `toolbar` / `menu` / `itemMenu` /
    `showCount` / 各动作），字段重命名 `headerBlocks` → `header`、`footerBlocks` → `footer`。
  - `ui_components_form.cpp` 全部围绕 `ControlItem`：`findControl` 返回 `const ControlItem*`，
    `controlEditText` / `controlSelected` / `controlChecked` / `initControlState` /
    `validateNumber` / `stepOf` / `renderControlBlock` 改收 `const ControlItem&`；
    `valueJson` → `value`，`minValue/maxValue` → `min/max`。
  - `ui_components_blocks.cpp`：`renderTable` / `renderKeyValue` / `renderTree` /
    `renderSparkline` / `renderProgress` 改收对应子类；`Sparkline.glyphHeight` → `height`、
    `minValue/maxValue` → `min/max`；`Text.textType` → `type`、`Markdown.markdown` →
    `MarkdownItem.text`；`buildDiagram` 收 `ClientItem`（`clientString("mermaid")`）。
  - `ui_components.cpp`：`kTuiBlockNames` 不变（`ValueScope` 不支持，适配规则 `flatten`）；
    `adaptItems` / `adaptItem` / `renderItems` / `renderItemJson` / `measureItem(s)` 改
    `ItemPtr`；`renderItemRows` 用 `item.kindName()` 查渲染表，未知块看 `isKnown()`；
    `mergeAdjacentTextButton` 用 `BlockKind::Text` / `BlockKind::Button`。
  - `ui_components_item_containers.cpp`：`RowItem` / `ColumnItem` / `SizedBoxItem` /
    `PaddingItem` / `AlignItem` / `BlockItem` / `ExpandedItem` / `SpacerItem` 的字段按新名读；
    子块循环从 `const Item& child` 改成 `const ItemPtr& child`（`child->kind`）。
  - `ui_components_item_blocks.cpp`：各 `renderXxxBlock` 先转子类再读字段。
  - `ui_components_base.cpp`：`textLines(const TextItem&)`。
- `tui_plugin_ui_state.h`：`FormData::items` → `std::vector<pluginxx::ui::ItemPtr>`。
- `tui_plugin_ui_adapter.h/.cpp`：`formFor(...)` 参数改成 `std::vector<pluginxx::ui::ItemPtr>`；
  `findCollapseDefault` 读 `CollapseItem`；`renderItems` 结果与 `hasPerFrameValues` 改 `ItemPtr`。
- `plugin_ui_items.*`：只用 `displayWidth` / `truncateToWidth` / `Action` 等，确认不改。
- `components/overlays/*.h` 与 `components/overlays*.cpp`：
  - `custom_overlay.h` / `model_config_overlay.h` / `interrupt_overlay.h` / `diff_overlay.h`
    里的 `std::vector<pluginxx::ui::Item>` 成员；
  - `overlays.cpp`：`DiffOverlay::buildContentItems` 用 `build::divider()` /
    `build::node("agentxx.Diff")`；`collectCollapseDefaults` 读 `CollapseItem`；
    `CustomOverlay` 解析后 `formItems_`；
  - `overlays_interrupt.cpp`：`formItemsOf` 返回 `vector<ItemPtr>`，`push_back(std::move(item))`；
  - `overlays_model.cpp`：`makeTextControl` / `makeNumberControl` / `makeCheckControl` /
    `makeSelectControl` 返回 `ItemPtr`，字段设置改 `as<ControlItem>(item)`；
    `makeOption` 的 `o.valueJson` 在 `ControlOption`（不变）；`append...Factors` 收
    `std::vector<ItemPtr>&`；
  - `message_list.cpp`：`runsAnimation(document)` 不变（`Document` 的 `blocks` 类型变了而已）。

### 2.4 内置插件

- `agent/plugins/agentxx_chatbot/chatbot_panel_ui.{h,cpp}`：用 kit / `build::` 拼面板，
  变量类型 `std::vector<pluginxx::ui::Item>` / `Item` 要改成 `ItemPtr`；读取自定义字段的地方
  看是否依赖子类。
- `agent/plugins/agentxx_ggml/tav_panel.{h,cpp}`、`tav_client.cpp`：同上。
- `agent/plugins/agentxx_planning/planning_client.cpp`、
  `agent/plugins/agentxx_codegraph/agentxx_codegraph.cpp`、
  `agent/plugins/agentxx_system_monitor/agentxx_system_monitor.cpp`、
  `agent/plugins/example_plugin/example_plugin.cpp`：少量 `Item` 值类型。

### 2.5 用例

`agent/test/core/test_ui_items.cpp`、`test_ui_kit.cpp`、`test_interrupt_ui.cpp`、
`test_chatbot_core.cpp`、`agent/test/client/test_tui_ui_items.cpp`、`test_ui_snapshot.cpp`、
`test_ui_capabilities.cpp`、`test_tui_form.cpp`、`test_tui_widget.cpp`、
`agent/test/plugin/test_client_plugins.cpp`、`test_plugin_sdk.cpp`、`agent/test/core/test_boundaries.cpp`：
- `std::vector<pluginxx::ui::Item>` / `Item` 值类型改成 `ItemPtr`；
- 用例里直接读 `item.text` / `item.kind == "Text"` 的地方改成 `as<TextItem>` 或 `field*`；
- `apiVersion` 断言（若写死 6）改成 7；能力段 JSON 的 `apiVersion` 变化；
- `test_ui_capabilities.cpp`、`test_ui_snapshot.cpp` 里对 `values` / `slots` 段的期望如果变了要一起看。

### 2.6 文档

- `docs/zh-cn/design/ui-layer.md`：§1 的 `Item` 体积注记（模型已经按 kind 拆分，`Item` 不再
  是一个大结构体）、§2 的 `uiApiVersion`（6 → 7、`ValueScope` 不在 `kTuiBlockNames`）、
  §4 能力段示例的 `apiVersion`、§8.2 `build::` 例子里 `Item header = ...` 改成 `ItemPtr`、
  `header.binds.push_back(...)` 改成 `header->binds.push_back(...)`；`docs/en/design/ui-layer.md`
  同步。
- 其它文档：`docs/zh-cn/design/plugins.md` §9、`tui.md` 里若写到 `Item` 值类型/字段改一处。
- 代码注释里提到 `Item` 按值传 / 14 KB 的注记（`ui-layer.md`、`interrupt_ui.cpp`）按新模型改写。

## 3. 方案

按依赖顺序推进，每步跑一次编译（`agent/script/windows_debug_build.bat --quick lib`，
client / test 用同一脚本的 `--quick client` / `--quick test`）或定向测试：

1. **子模块**：删 `src/runtime.cpp` 的重复默认构造；重跑 `cxx_pluginxx_ui_repo` 目标，
   安装头与静态库更新（已做）。
2. **生成物**：`pwsh -NoProfile -File agent/script/gen_ui_kit.ps1`（已做）。
3. **lib**：改 `interrupt_ui.h/.cpp`、`interrupt_presets.h/.cpp`、`client_plugin_kit.h`；
   编译 lib 通过。
4. **client**：改 `ui_components*`、`tui_plugin_ui_state.h`、`tui_plugin_ui_adapter.*`、
   overlays；编译 client 通过。
5. **plugins**：改六个插件源文件；单独编插件（`agent/script/build_plugins.ps1`）或用例跑通。
6. **tests**：改 12 个用例文件；跑定向模块 `ui_kit ui_items interrupt_ui tui_ui_items
   tui_interrupt client_plugins plugin_sdk tui_form tui_widget ui_capabilities ui_snapshot
   chatbot`。
7. **文档**：`ui-layer.md` 中英文同步。
8. **回归**：全量 `agentxx_test --log-level warn`、`agentxx_test boundaries`。

## 4. 边界与兼容

- 界面 JSON 结构只增不改；`ValueScope` 是新 kind，旧客户端会走它的适配规则 `flatten`。
- 插件动态库：`cxx_pluginxx_ui_static` 被链进各插件 DLL，模型布局变了，用到界面描述层的
  插件（`agentxx_chatbot`、`agentxx_ggml_tav`、`agentxx_planning`、`agentxx_codegraph`、
  `agentxx_system_monitor`、`example_plugin`）必须重编。
- `Item` 是抽象类后，宿主不能直接按值构造/拷贝；`Item::clone()` 仍提供深拷贝。
- 能力段 `apiVersion` 自动读 `gen::kUiApiVersion`（7），不需要改 TUI 代码；文档示例同步。

## 5. 验证

- `windows_debug_build.bat --quick lib`、`--quick client`、`--quick test` 全通过。
- 定向模块：`ui_kit` / `ui_items` / `interrupt_ui` / `interrupt_presets` / `tui_ui_items` /
  `tui_interrupt` / `client_plugins` / `plugin_sdk` / `ui_capabilities` / `ui_snapshot` /
  `tui_form` / `tui_widget` / `chatbot`。
- `build_plugins.ps1` 重编受影响插件；跑一次 `client_plugins`。
- 全量 `agentxx_test --log-level warn`；`agentxx_test boundaries`（规则 15 用词检查）。

## 6. 风险

- 字段语义改名容易看漏：`Text.textType`→`type`、`Markdown.markdown`→`text`、
  `Control.valueJson`→`value`、`Control.minValue/maxValue`→`min/max`、
  `Sparkline.glyphHeight`→`height`、`ListView.headerBlocks/footerBlocks`→`header/footer`。
  编译错误会暴露大部分，行为差异要靠定向测试核对。
- `Spinner.color` 缺省变化可能影响用例里对颜色的断言（若有用例断言默认色）。
- 插件重编耗时（ggml 插件依赖 llama.cpp 等）——只重编用到界面的小插件，不主动打开 ggml
  相关选项；若 `agentxx_ggml_tav` 不在默认编列表里，用例跳过它时如实记录。
