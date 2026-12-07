# 方案：界面词汇对齐

## 1. 背景

`cxx_pluginxx_ui` 的客户端定义机制（`ClientDefinition`：命名空间 + 块表 + 枚举）已经把
“客户端专属块”搬出了基础定义，但基础定义里还留着 `Diff` / `Diagram` 两个可选块——它们是
**终端客户端的界面形态**（侧栏/统一的差异视图、mermaid 状态图），放进共用词汇里等于让每个客户端
都去模仿终端的表达方式。

另外按组件字段逐项核对后发现两端有缺口：本端没有 `visible`（公共字段，C++ 侧原先是漏的）、
`Control.disabled`、`Row` / `Column.cross`、`Align.vertical`、`Button.size`、`Spinner.intervalMs`、
`Icon.alt`。

## 2. 现状（改动前）

- `schema/ui.def.json` 里 `Diff` / `Diagram` 是 `optional` 块，适配规则 `plainTextMono`；
  C++ `Item` 上有 `path` / `oldStr` / `newStr` / `mermaid` 四个专属字段；纯文本降级各有一段。
- 本端 `kTuiBlockNames` 里是短名 `Diff` / `Diagram`，渲染分支读 `item.path` 等字段，
  拼内容的一侧（中断块、Diff 浮层、planning 插件、filesystem 插件）也写短名与专属字段。
- `visible`：C++ 侧不解析（Dart 早就用 `ValueField` 携带），因此本端从来没有按它跳过块。
- `Control.disabled`：只对按钮生效（`isActionable`），控件本身的命中区域不看它。
- `Row`：`main` 只实现了 `spaceBetween` 的“末列靠右”，`center` / `end` 与 `cross` 完全没读；
  `Column.cross` 同理。`Align.vertical` 读不到（终端没有有界高度）。
- `Spinner`：帧间隔写死 90 毫秒，插件给 `intervalMs` 也不看。
- `Icon`：只用 `glyph`，没有 `glyph` 就整块跳过，`alt` 不用。

## 3. 方案

### 3.1 专属块

- 客户端定义里声明两条块（`agentxx.Diff`、`agentxx.Diagram`），字段与原来一致
  （`path` / `oldStr` / `newStr`、`mermaid`），`adapt` 仍是 `plainTextMono`。
- 生成物提供字段表，库按表解析与回写；本端渲染时用 `item.clientString("path")` 取值。
- 拼内容时用 `Item::setClientString()`，不自己拼 `ClientField`。
- 扩展 kit 的模板 `kind` / `requires` 用全名。**写成短名的模板永远不会命中**（能力段里是全名）。
- 降级：客户端块的纯文本配方是 `fallback`（描述层不认识字段含义），所以没写 `fallback` 的
  专属块换到别的客户端会整块跳过。跨端要可见就写 `fallback`，或者用 kit 的变体。

### 3.2 字段

| 字段 | 做法 |
|---|---|
| `visible` | 库 C++ 解析字面量与绑定；本端在 `renderItemRows` 入口跳过，`renderItems` 的文本+按钮合并也跳过 |
| `Control.disabled` | 控件本体那一行统一走 `pushControl`：不登记命中区域 + 整行减淡 |
| `Row.main` | `center` / `end` 整行留白；`spaceBetween` 把剩余宽度摊到列间隙，末列内容仍靠右 |
| `Row.cross` | `center` / `end` 给较矮的列补空行（`stretch` 在终端没有含义） |
| `Column.cross` | `center` / `end` 让子块行居中 / 靠右（有命中区域时保持左对齐，保证点击位置正确） |
| `Icon.alt` | 没有 `glyph` 时当替代文本画 |
| `Spinner.intervalMs` | `tuiSpinnerFrame(frameMs)` 按插件给的转速取帧（0 = 缺省 90 毫秒） |
| `Button.size` | 终端按钮固定一行高，**不生效**，写进文档 |
| `Align.vertical` / `Column.main` | 需要父容器有界高度，终端没有该信息，**不生效**，写进文档 |

### 3.3 文档

- `ui-layer.md` 新增 §2.2「声明了但终端不生效的字段」，一条一条写清是生效、近似还是不生效。
- 客户端块一节改成“专属块 + 语义色”，写明拼内容与渲染各用什么方法。
- 插件文档（`plugins.md` 中英）里的组件清单与示例改全名。

## 4. 验证计划

1. `pwsh -NoProfile -File agent/script/gen_ui_kit.ps1` 后 `git status` 只应有预期文件。
2. 构建 `agentxx_test_repo` 全绿（`agentxx.exe` 与 `agentxx_test.exe` 都重链）。
3. 定向用例：ui_items / ui_kit / tui_ui_items / boundaries / ui_capabilities / ui_snapshot /
   tui_surface / tui_tool_header。
4. 全量 `agentxx_test.exe --log-level warn` 与改动前的 `passed=44948 failed=0` 对得上。

## 5. 风险

- **插件写法是破坏性变更**：老插件写 `{"kind":"Diff"}` 现在会被当成未知块（有 `fallback` 就画它）。
  本仓库内的调用点全部改了；示例插件与文档同步。
- `Row` 组装过程重写，命中区域要按补空行的偏移平移，否则点击位置会错。
- 规则 11 扩展后仍要能发现“声明了却不在表里”的名字，不能因为客户端块表而放宽。
