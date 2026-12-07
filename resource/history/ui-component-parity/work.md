# 实施记录：界面词汇对齐

## 进度

- [x] 客户端定义：`agentxx.Diff` / `agentxx.Diagram`
- [x] 扩展 kit 模板改全名
- [x] 渲染层：专属块字段读取、`visible`、`Control.disabled`、`Row`/`Column` 对齐、`Icon.alt`、`Spinner.intervalMs`
- [x] 拼内容的一侧改全名与 `setClientString`
- [x] 用例与边界规则
- [x] 文档

## 记录

### 1. 客户端定义与生成物

- `agent/schema/agentxx-ui-blocks.def.json`：`blocks` 从空变为两条：
  - `agentxx.Diff`：`path`（可空）/ `oldStr`（必填）/ `newStr`（必填），`adapt: plainTextMono`；
  - `agentxx.Diagram`：`mermaid`（必填），`adapt: plainTextMono`；
  - 两条都带 `sample`（生成器要求每个块有样例），`enums.color` 的五个角色色不变。
- `agent/schema/agentxx-ui-kit.def.json`：`pathDiffRow` / `diagramBlock` 的模板里 `kind` 与
  `requires` 用全名（能力段里的名字就是全名；写短名会让变体永远不命中）。
- 重跑 `pwsh -NoProfile -File agent/script/gen_ui_kit.ps1`，生成物与文档一起更新。

### 2. 渲染层（`ui_components.cpp`）

- `kTuiBlockNames`：两个名字改成 `agentxx.Diff` / `agentxx.Diagram`（仍是 27 个）。
- `renderItemRows` 开头：`!item.visible` 直接返回空（不占位）；`renderItems` 的 `Text` + `Button`
  同行合并也跳过隐藏块，否则 `visible:false` 的文本仍会被画出来。
- Diff / Diagram 分支读 `clientString("path")` / `("oldStr")` / `("newStr")` / `("mermaid")`；
  `diffBlockLines` 与 `buildDiagram` 同步改成从 client 容器取值。
- `Icon`：没有 `glyph` 时用 `alt` 当替代文本（`Icon.name` / `Icon.size` 在终端仍无效）。
- `Spinner`：`tuiSpinnerFrame(item.intervalMs)`，帧间隔由插件指定（0 = 缺省 90 毫秒）。
- `Control`：`disabled` 为真时不登记命中区域、整行减淡（`pushControl` 集中处理，五个形态都走它）。
- `Row`：重写组装过程——先把每列渲染好存下来，再按 `cross` 补空行做纵向对齐，最后按
  `main` 处理横向（`center` / `end` 整行留白，`spaceBetween` 把剩余宽度摊到列间隙并让末列内容靠右）。
  宽度分配的 `stretchAll` 仍是 `false`（终端里 `cross: stretch` 没有含义）。
- `Column`：`cross` 为 `center` / `end` 时子块行居中 / 靠右；`main` 仍按内容顺序（没有有界高度）。

### 3. 拼内容的一侧

- `interrupt_ui.cpp`：`diff` 块 → `agentxx.Diff` + `setClientString`；反向（块 → 中断块）读
  `clientString`。
- `interrupt_presets.cpp` 的 `diffBlock`、`overlays.cpp` 的 `DiffOverlay::buildContentItems` 同样处理。
- `agentxx_planning.cpp`：`agentxx.Diagram` + `setClientString("mermaid", …)`。
- `agentxx_filesystem.cpp`：给编辑器展开体发的 JSON 里 `kind` 改 `agentxx.Diff`。

### 4. 用例与规则

- `test_boundaries.cpp` 规则 11：`inTable` 同时查基础表与生成的客户端块表
  （`agentxx::ui::blocks::kClientBlocks`），声明了画不出来的名字仍然失败。
- `test_ui_kit.cpp`：新增 `agentxxFullCaps()`（完整能力 + 客户端块），`tuiCaps()` / `capsWithout()`
  都从它出发；`pathDiffRow` / `diagramBlock` 的用例改全名；“不支持 `agentxx.Diagram`”的期望改成
  “没写 `fallback` 时整块跳过，写了就降成等宽文本”。
- 其余用例（`test_ui_items.cpp`、`test_ui_snapshot.cpp`、`test_tui_tool_header.cpp`、
  `test_tui_scroll.cpp`、`test_client_plugins.cpp`）里的块名改全名。

### 5. 验证

- `cmake --build agent/build/windows-debug --config Debug --parallel 8 --target agentxx_test_repo`：
  通过（`agentxx.exe` 与 `agentxx_test.exe` 都重新链接）。
- 定向用例：`agentxx_test.exe ui_items ui_kit tui_ui_items boundaries ui_capabilities ui_snapshot
  tui_surface tui_tool_header --log-level error` → `passed=1665 failed=0`。
- 定向用例：`agentxx_test.exe ui_items ui_kit tui_ui_items boundaries ui_capabilities ui_snapshot
  tui_surface tui_tool_header --log-level error` → `passed=1665 failed=0`。
- 全量 `agentxx_test.exe --log-level warn`：`passed=44947 failed=1`，唯一失败的是
  `plugin_executor` 里一句等计时结果的断言（`stats.overBudget == 3`，满负载时计数差一）。
  单独跑 `agentxx_test.exe plugin_executor` 两次都是 `passed=674 failed=0`，与本次改动无关（没改
  插件执行器，也没改它的用例）；前一次全量跑同一分用例是 0 失败。
- 未验证：没在其它平台（Linux/macOS）构建；没在真实终端里逐个人眼确认 `Row.cross` /
  `Column.cross` 的补空行效果（只有单测的行号定位）。
