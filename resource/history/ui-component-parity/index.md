# 界面词汇对齐：Diff / Diagram 变客户端专属块，字段补齐

## 基准

- 日期：2026-12-07
- 提交：`4ff25941`
- 难度：B
- 分类：重构

## 目标

两件事一起做：

1. 描述层里的 `Diff` / `Diagram` 是**终端客户端的界面形态**（侧栏/统一差异视图、mermaid 状态图），
   不该出现在所有客户端共用的基础词汇里。改成 agentxx 的客户端专属块 `agentxx.Diff` /
   `agentxx.Diagram`，由本客户端定义声明、渲染与降级。
2. 按两端口径核对组件字段后补缺口：本端缺 `visible`（公共字段，C++ 侧原先没解析）、
   `Control.disabled`、`Row` / `Column.cross`、`Align.vertical`、`Button.size`、`Spinner.intervalMs`、
   `Icon.alt`。其中终端表达不了的字段（例如像素级按钮高度）在文档里列清楚“写了不生效”。

## 范围

- `agent/schema/agentxx-ui-blocks.def.json`（两条客户端块 + 字段 + 样例）
- `agent/schema/agentxx-ui-kit.def.json`（`pathDiffRow` / `diagramBlock` 的模板 `kind` 与 `requires` 改全名）
- 生成物：`agent/lib/include/agentxx/plugin/api/agentxx_ui_blocks.g.h`、
  `agent/lib/include/agentxx/plugin/api/agentxx_ui_kit.g.h`、`agent/js/agentxx_ui_kit.js`、
  `docs/zh-cn/design/agentxx-ui-{blocks,kit}.md`
- 渲染层：`agent/client/src/io/tui/ui_components.cpp`
- 拼内容的一侧：`interrupt_ui.cpp`、`interrupt_presets.cpp`、`overlays.cpp`、
  `plugins/agentxx_planning`、`plugins/agentxx_filesystem`
- 用例：`test/core/test_boundaries.cpp` 规则 11、`test/core/test_ui_kit.cpp`、
  `test/core/test_ui_items.cpp`、`test/client/test_ui_snapshot.cpp`、
  `test/client/test_tui_tool_header.cpp`、`test/client/test_tui_scroll.cpp`、
  `test/plugin/test_client_plugins.cpp`
- 文档：`docs/{zh-cn,en}/design/ui-layer.md`、`docs/{zh-cn,en}/design/plugins.md`、
  `agent/lib/include/agentxx/plugin/api/client_plugin_api.h`

## 结论

见 `work.md`。要点：

- 专属块的写法是“类型 + 字段”：拼内容用 `Item::setClientString()`，渲染层用
  `item.clientString("path")`；插件仍然写 `{"kind":"agentxx.Diagram","mermaid":"…"}`。
- 客户端块的降级只看 `fallback`：描述层不认识字段含义，没写 `fallback` 时换成别的客户端会整块跳过。
  跨端的可见内容要么用中立块，要么在专属块上写 `fallback`，要么用 kit 的变体。
- `Row.main` 之前只实现了 `spaceBetween` 的末列右对齐，`center` / `end` 与 `Row.cross`、
  `Column.cross` 现在按声明生效；终端没有有界高度，`Column.main` / `Align.vertical` 仍然无效，
  已写进 `ui-layer.md` §2.2 的“声明了但终端不生效的字段”。
- 规则 11 现在同时认基础组件表与生成的客户端块表，声明了画不出来的名字仍然会失败。
