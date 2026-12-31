# 实施记录

## 进度

- [x] 第一步：修子模块重复默认构造，重建并安装 `cxx_pluginxx_ui`
- [x] 第二步：重新生成 agentxx 扩展 kit 与客户端块表
- [x] 第三步：改 lib（中断桥接 / 插件 SDK）
- [x] 第四步：改 client（TUI 渲染与弹窗）
- [x] 第五步：改内置插件
- [x] 第六步：改用例
- [x] 第七步：文档（中英文）
- [x] 第八步：构建、定向测试与全量回归

## 第一步：子模块重复默认构造

- `agent/third_party/cxx_pluginxx_ui/src/runtime.cpp:1229` 删掉
  `ContentRuntime::ContentRuntime() : ContentRuntime(Options{}) {}`：
  `include/pluginxx/ui/runtime.h` 已经在类内定义同一个构造函数，MSVC 报 C2084。
- 重建 `cmake --build ... --target cxx_pluginxx_ui_repo`（经 `windows_debug_build.bat
  cxx_pluginxx_ui_repo`）：退出码 0，安装前缀 `include/pluginxx/ui/item.h` 已是新模型
  （含 `using ItemPtr = std::unique_ptr<Item>`）。

## 第二步：重新生成扩展 kit

- `pwsh -NoProfile -File agent/script/gen_ui_kit.ps1` 成功。
- 变化：`agentxx_ui_kit.g.h` 的 kit 组件返回 `pluginxx::ui::ItemPtr`；
  `agentxx_ui_kit.js` / `agentxx-ui-kit.md` / `agentxx-ui-blocks.md` 的 `apiVersion` 6 → 7
  （`agentxx_ui_blocks.g.h` 无变化）。

## 第三步：lib 适配

- `agent/lib/include/agentxx/ui_desc/interrupt_ui.h` / `src/ui_desc/interrupt_ui.cpp`：
  `itemOf` 返回 `ItemPtr`（`nullptr` = 无法映射）；`withIndentColumns(ItemPtr)` 构造 `PaddingItem`；
  `blockOf` 按子类读字段（非 Text 块不再带 color/bold/dim/wrap）；`interruptUiPlainText` 用
  `std::vector<ItemPtr>`。
- `interrupt_presets.h/.cpp`：`blocksOf(const std::vector<ItemPtr>&)`。
- `client_plugin_kit.h`：`blocksJson` / `showItemsOverlay` / `DecorSpec::items` 改 `ItemPtr`；
  `ActionController::makeButton` 返回 `ItemPtr`，设色经 `as<ButtonItem>`。
- 验证：`grep` 确认 lib / client / plugins 已无旧字段；lib 构建当时除另一会话的
  `session_io.h/.cpp` 外均通过。

## 第四步：client 适配

- 签名改 `ItemPtr` / `std::vector<ItemPtr>`：`ui_components.h`、`ui_components_internal.h`
  （新增 `ControlItem` 与各子类别名：`AlignItem` / `BadgeItem` / `BlockItem` / `ButtonItem` /
  `ClientItem` / `CollapseItem` / `ColumnItem` / `DividerItem` / `ExpandedItem` / `GapItem` /
  `IconItem` / `KVItem` / `ListViewBaseItem` / `ListViewItem` / `MarkdownItem` / `PaddingItem` /
  `ProgressItem` / `RowItem` / `SizedBoxItem` / `SpacerItem` / `SparklineItem` / `SpinnerItem` /
  `TableItem` / `TextItem` / `TreeItem`）、`tui_plugin_ui_state.h`、`tui_plugin_ui_adapter.h`、
  四个 overlay 头文件。
- `ui_components.cpp` / `_base.cpp` / `_blocks.cpp` / `_item_blocks.cpp` / `_item_containers.cpp` /
  `_form.cpp` / `_list_block.cpp`：按 kind 转子类读字段；表单全部围绕 `ControlItem`
  （`valueJson` → `value`、`minValue/maxValue` → `min/max`）；列表块抽 `ListViewFields`
  统一 `ListViewBaseItem` / `ListViewItem` 的公共字段（`headerBlocks` → `header`、
  `footerBlocks` → `footer`）；`Sparkline` 的 `glyphHeight` → `height`，删掉不存在的 `label` 处理。
- `tui_plugin_ui_adapter.cpp`：`formFor` 收 `vector<ItemPtr>`；内容块用 `cloneItems` 复制
  （`unique_ptr` 不能按值拷贝）。
- overlays：`DiffOverlay::buildContentItems` 建 `ClientItem` + `setClientString`；
  `overlays_interrupt.cpp` 的 `formItemsOf`、`overlays_model.cpp` 的四个控件构造函数返回
  `ItemPtr`，控件字段经 `as<ControlItem>` 设置；`collectCollapseDefaults` 用 `CollapseItem`。
- 验证：`cmake --build .../agentxx_client_repo-build --config Debug --parallel` 退出码 0，
  已安装 `libagentxx_client_staticd.lib`。

## 第五步：内置插件

- `agentxx_chatbot/chatbot_panel_ui.{h,cpp}`：`panelItemsOf` 返回 `vector<ItemPtr>`，
  行内 `lines` 改用 `push_back`（`vector<unique_ptr>{...}` 会拷贝初始化）。
- `agentxx_ggml/tav_panel.{h,cpp}`、`tav_client.cpp`、`selftest.cpp`。
- `agentxx_planning/planning_client.cpp`：`appendTodoAndNoteItems(..., vector<ItemPtr>&)`，
  占位内容先建空 vector 再 `push_back(kit::hint(...))`；`ClientItem` 写 `mermaid` 用
  `setClientString`。
- `agentxx_codegraph/agentxx_codegraph.cpp`、`agentxx_system_monitor/agentxx_system_monitor.cpp`、
  `example_plugin/example_plugin.cpp`：向量类型改 `ItemPtr`。
- 验证：`agentxx_chatbot_logic` 静态库目标重建成功。

## 第六步：用例

- 重写为新 API：`agent/test/core/test_ui_items.cpp`、`test_ui_kit.cpp`、
  `test_interrupt_ui.cpp`（部分）、`test_chatbot_core.cpp`、`test_chatbot_task.cpp`、
  `agent/test/client/test_tui_ui_items.cpp`、`test_tui_form.cpp`、`test_tui_settings.cpp`（未改，随头文件重编）、
  `agent/test/plugin/test_client_plugins.cpp`、`test_plugin_sdk.cpp`。
- `test_chatbot_core.cpp` / `test_chatbot_task.cpp` 补 `pluginxx/ui.h`（`TextItem` 定义在
  `gen/model.g.h`，`item.h` 不带）。
- `test_client_plugins.cpp`：`btn.action` → `btn->action`。

## 第七步：文档

- `docs/zh-cn/design/ui-layer.md` 与 `docs/en/design/ui-layer.md`：§1 模型按 kind 拆子类与
  `ItemPtr`；§2 新增 `uiApiVersion` 7 段（拆子类、`ValueScope` flatten、`Spinner.color` 默认
  `hint`）；§2.1 专属块用 `ClientItem`；§4 能力段 `apiVersion` 7；§5 `adaptItems(vector<ItemPtr>)`；
  §6 `ItemPtr`；§8.2 示例 `ItemPtr header = ...`。
- `docs/zh-cn/design/plugins.md` 与 `docs/en/design/plugins.md`：示例向量改 `ItemPtr`、
  §5 描述层条目改 `pluginxx::ui::ItemPtr`。

## 补充修复

- 子模块 `cxx_pluginxx_ui/tools/gen_ui.dart`：生成带子块数组的 kind 的拷贝构造与赋值时，
  `members` 里没列入 `hasPadding` 这类「有没有给」标记，导致 `ListViewBaseItem` /
  `ListViewItem` 的 `clone()` 丢掉 `hasPadding`（适配与求值阶段会 clone，列表的 padding 消失）。
  把标记加进 `members` 后重跑 `dart run tools/gen_ui.dart`，只改了
  `include/pluginxx/ui/gen/model.g.h`；重建 `cxx_pluginxx_ui_repo` 已安装。
  起因：`tui_ui_items` 的列表卡片内边距命中区域用例（期望 x=2，实际 1）。
- `agent/plugins/agentxx_ggml/tav_client.cpp`：设备选择弹窗里的 `std::vector<ui::Item>` /
  `ui::Item` 值类型改成 `ItemPtr`，颜色与 `disabled` 经 `as<TextItem>` / `as<ButtonItem>` 设置，
  `row({...})` 改成变参 `row(a, b)`。
- 已跑定向模块：`ui_items` / `ui_kit` / `interrupt_ui` / `chatbot_core` / `chatbot_task` /
  `tui_form` / `tui_settings` / `tui_widget` / `tui_interrupt` / `ui_snapshot` / `ui_capabilities`
  全部通过；`tui_ui_items` 当时唯一失败就是上述 `hasPadding` 丢字段，修后重跑见下。

## 第八步：构建与测试

- 完整构建（lib → client → test）均已成功（中间因另一会话的 `agent-io-endpoint-1n`
  改到一半多次编不过，等对方改到可编译后重跑通过）。
- 定向模块（`--log-level warn`）全部通过：
  - `ui_items` 126、`ui_kit` 295、`interrupt_ui` 345、`chatbot_core` 623、`chatbot_task` 138；
  - `tui_ui_items` 346、`tui_form` 102、`tui_settings` 2041、`tui_interrupt` 155、`tui_widget` 217、
    `ui_snapshot` 22、`ui_capabilities` 44；
  - `plugin_sdk` 166、`client_plugins` 1437（在 `agent/build/windows-debug/exec` 目录跑，
    插件路径相对该目录）；
  - `boundaries` 26。
- `boundaries` 原先报 5 处用词违规，全在子模块 `cxx_pluginxx_ui`（规则 15 扫描
  `agent/third_party/cxx_pluginxx_ui`）：`docs/integration.md` 两处 `宿主`、`docs/ui-schema.md`
  两处 `收敛`（来自 `tools/gen_ui.dart` 的文案）、`include/pluginxx/ui/item.h` 一处 `载体`。
  改写为 `主程序` / `降级终点` / `记录属性绑定与每帧值`，改 `gen_ui.dart` 后重跑生成器，
  子模块现在修改的文件：`src/runtime.cpp`、`tools/gen_ui.dart`、`include/pluginxx/ui/gen/model.g.h`、
  `include/pluginxx/ui/item.h`、`docs/integration.md`、`docs/ui-schema.md`。
- 插件重编：`pwsh -NoProfile -File agent/script/build_plugins.ps1` 27/27 成功（耗时 836 秒）。
- 全量 `agentxx_test --log-level warn`（在 `agent/build/windows-debug/exec` 执行）：
  162 个模块，`Total: passed=56171 failed=0 skipped=0`。

## 验证清单

- `cmake --build` 三层（lib / client / test）全部成功，已 `cmake --install` 到
  `agent/build/windows-debug/agentxx-project-install`。
- 定向模块与全量回归均 0 失败（见上）。
- `agentxx_test boundaries` 26 项通过（含规则 15 用词检查）。

## 剩余事项

- 子模块 `cxx_pluginxx_ui` 的改动（6 个文件）尚未在子模块内提交，父仓库的子模块指针也没更新，
  需要你确认后按子模块自己的提交流程处理。
- 工作区同时存在另一会话的 `agent-io-endpoint-1n` 改动（`agent_io.h` / `host_endpoint.*` /
  `agent_tui.*` 等），本次未改它们；全量回归是在对方改到可编译后跑的。
