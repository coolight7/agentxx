# 适配 cxx_pluginxx_ui 的按 kind 拆分模型（uiApiVersion 7）

## 基准

- 日期：2026-12-31
- 提交：`0d8ab229`
- 难度：B
- 分类：重构

## 目标

- 子模块 `cxx_pluginxx_ui` 从 `54cbdcc` 升到 `0fb6965`：界面模型按 kind 拆成子类
  （`Item` 基类 + 33 个内置子类，`ItemPtr = unique_ptr<Item>`），公共字段留在 `Item`，
  每个 kind 的字段在子类里（`gen/model.g.h`）。
- 新增 `ValueScope` 块（`uiApiVersion` 6 → 7）、`Spinner.color` 缺省改成 `hint`。
- 把 agentxx 的 lib（中断桥接、插件 SDK、内容求值）、client（TUI 渲染与弹窗）、
  内置插件与用例同步到新模型。
- 修掉子模块在 MSVC 上的编不过：`src/runtime.cpp` 里还留着
  `ContentRuntime::ContentRuntime()` 的定义，头文件已经内联定义过一次。

## 状态

- 已完成

## 范围

- `agent/third_party/cxx_pluginxx_ui`：`src/runtime.cpp` 删掉重复的默认构造定义。
- 生成物：`agent/lib/include/agentxx/plugin/api/agentxx_ui_kit.g.h`、`agent/js/agentxx_ui_kit.js`、
  `agent/lib/include/agentxx/plugin/api/agentxx_ui_blocks.g.h` 与两份 `agentxx-ui-*.md`
  （`agent/script/gen_ui_kit.ps1` 重跑）。
- `agent/lib`：`interrupt_ui.{h,cpp}`、`interrupt_presets.{h,cpp}`、`client_plugin_kit.h`。
- `agent/client`：`ui_components*.{h,cpp}`、`plugin_ui_items.*`、`tui_plugin_ui_adapter.*`、
  `tui_plugin_ui_state.h`、`overlays_model.cpp`、`overlays.cpp`、`overlays_interrupt.cpp`、
  `overlays/*.h` 等。
- `agent/plugins`：`chatbot_panel_ui.*`、`tav_panel.*`、`tav_client.cpp`、
  `planning_client.cpp`、`agentxx_codegraph.cpp`、`agentxx_system_monitor.cpp`、
  `example_plugin.cpp`。
- `agent/test`：`test_ui_items`、`test_ui_kit`、`test_interrupt_ui`、`test_tui_ui_items`、
  `test_ui_snapshot`、`test_ui_capabilities`、`test_client_plugins`、`test_plugin_sdk` 等。
- 文档：`docs/{zh-cn,en}/design/ui-layer.md` 等提到 `Item` 字段写法的地方。

不做：TUI 不实现 `ValueScope`（适配规则已是 `flatten`，能力段不加）；Dart 包与 JS kit
的改动不在本仓库范围内（JS kit 是生成物，随生成脚本一起更新）。

## 关键决策

- agentxx 侧统一用 `pluginxx::ui::ItemPtr` 作为块的所有权类型；按 kind 的字段访问
  用 `as<TextItem>(item)` 之类的就近转换（渲染层本来就按 kind 分派），跨 kind 的公共
  字段（id / children / binds / visible / action / fallback）仍在 `Item` 上。
- 需要同时处理 `ListViewBase` / `ListView` 的地方先取一个通用字段视图，避免两份重复。

## 结论

- 模型按 kind 拆子类与 `ItemPtr` 已覆盖 lib / client / 内置插件 / 用例 / 文档，
  `uiApiVersion` 为 7，`ValueScope` 不进 `kTuiBlockNames`。
- 子模块内额外修了三处：`src/runtime.cpp` 重复默认构造（MSVC C2084）；`tools/gen_ui.dart`
  生成带子块数组的 kind 拷贝构造时漏抄 `hasPadding`（clone 后列表内边距丢失）；
  规则 15 报的停用词（`宿主` / `收敛` / `载体`）。
- 验证：三层构建通过，`build_plugins.ps1` 27/27 成功，全量用例 162 个模块
  `passed=56171 failed=0 skipped=0`，`boundaries` 通过。
- 子模块改动待提交并更新父仓库指针。
