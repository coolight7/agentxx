# 面板组件绑定与 Spinner

## 目标

1. 描述层（`cxx_pluginxx_ui`）新增 `Spinner` 组件；
2. `Collapse` 增加 `loading` 参数（`+` / `-` 换成加载动画）；
3. 所有组件的属性支持"绑定"：值可以写字面量，也可以写表达式；表达式引用
   内容声明的广播（`vars`）或内联的 `src`；
4. 插件发布广播 → 框架重新求值 → 自动更新已注册的界面内容，插件不再重发整份
   JSON；
5. `agentxx_chatbot` 与 `agentxx_ggml_tav` 两个面板迁移到新写法。

## 背景

- 描述层组件表里没有动画组件；`Collapse` 的前导标记写死在渲染层
  （`agent/client/src/io/tui/ui_components.cpp:717`、`:2127`）。
- 两个面板现在都是"插件按 tick 重推整份快照 + 自己画 braille 帧"：
  - `agentxx_chatbot`：`chatbot_panel_ui.cpp` 的 `panelSpinnerFrames()` /
    `panelSpinnerFrame(tick)`，`agentxx_chatbot.cpp` 的 `schedulePanelTick()`
    （`asci::steady_timer`，`kPanelTickMs = 120`，插件自建 io 线程）；
  - `agentxx_ggml_tav`：`tav_panel.cpp` 的 `spinnerFrame()` / `modelHeader()`，
    `agentxx_ggml_tav.cpp` 的 `startPanelTicker()`（`ctx.spawn` + `sleepAsync`）。
- 改造后帧由渲染层的动画时钟推进，插件只发布状态（谁在跑），不再管帧。

## 现状（文件与函数）

### 描述层（子模块 `agent/third_party/cxx_pluginxx_ui`）

| 位置 | 内容 |
|---|---|
| `schema/ui.def.json` | 组件定义源：`commonFields` / `enums` / `adapt` / `blocks`（每个 kind 的 `fields`）；`Collapse` 在 244 行，字段 `id` / `title` / `expanded` / `child` |
| `schema/kit.def.json` | 基础 kit 模板（`listRow` 等），用 `$参数` 组合基础组件 |
| `tools/gen_ui.dart` | 生成器：`gen/{blocks,kit,adapt_rules}.g.h`、`gen/*.g.dart`、`docs/`、`fixtures/schema_samples.json`；`--check` 校验生成物与定义一致 |
| `include/pluginxx/ui/item.h` | `Item`（301 行起，字段平铺）、`BlockMeta`、`AdaptRule` |
| `src/parse.cpp` | `parseBlockImpl`（614 行，按 kind 分派）、`textValueOf` / `sizeValueOf` / `edgesOf` / `actionOf` 等取值函数；`dumpBlockImpl`（1226）负责回写 JSON |
| `src/adapt.cpp` | `adaptItem` / `adaptBlocks`：不支持时按 `AdaptRule` 降级 |
| `include/pluginxx/ui/capabilities.h` | 能力位（客户端上报自己支持哪些可选项） |

### 客户端渲染（本仓库）

| 位置 | 内容 |
|---|---|
| `agent/client/src/io/tui/ui_components.cpp` | `renderItem` 分派（`item.kind`），`Collapse` 在 717 / 2127 行拼 `+ ` / `- `；`tuiUiCapabilities()` 在 2434 附近 |
| `agent/client/include/agentxx-client/io/tui/components/spinner.h` | `SpinnerComponent`：FTXUI 动画驱动的 10 帧 braille，`kDefaultFrames`、80ms、`AnimationLevel` 门控 |

### 客户端插件桥（本仓库）

| 位置 | 内容 |
|---|---|
| `agent/lib/src/plugin/client_plugin_ui_content.cpp` | 内容注册表：`registerUiContent` / `pushUiContent` / `lastJson`、`ClientUiSnapshot` |
| `agent/lib/src/plugin/client_plugin_manager.cpp:1717` | `onPluginData`：收到跨端插件数据 → `publishClientChannel(topic, data)` |
| `agent/lib/src/plugin/client_plugin_manager.cpp` 内容快照 | `publishUiContentSnapshot()`（1205 附近）把注册表推给界面 |

### 生成物

- `agent/lib/include/agentxx/plugin/api/agentxx_ui_kit.g.h`、`agent/js/agentxx_ui_kit.js`、
  `docs/zh-cn/design/agentxx-ui-kit.md`：由 `agent/script/gen_ui_kit.ps1` 调
  `gen_ui.dart --ext-kit agent/schema/agentxx-ui-kit.def.json` 生成。

## 设计

### 一、组件

```jsonc
// Spinner：一帧加载动画，帧由客户端动画时钟推进
{"kind":"Spinner","active":true,"frames":[],"intervalMs":80,"color":"hint"}

// Collapse：loading 为真时，前导标记换成动画（仍可点击展开/折叠）
{"kind":"Collapse","id":"model:qwen","title":"qwen · 运行中",
 "expanded":false,"loading":false,"child":{...}}
```

- `Spinner` 级别 `Optional`，适配规则 `Skip`：不支持的客户端不画（不占位）。
- `Collapse.loading` 默认 `false`；渲染层在 `loading` 为真时不画 `+` / `-`，画动画帧。
- 帧序列默认取渲染层已有的 `kDefaultFrames`；`intervalMs` 下限 50。

### 二、绑定

内容顶层可以声明广播变量表（名字 → 频道全名）：

```json
{"vars":{"models":"plugin.agentxx_ggml_tav.models"},"blocks":[...]}
```

任何属性值都可以写成绑定：

```jsonc
{"kind":"Collapse","id":"model:qwen","title":"qwen",
 "loading":{"$bind":"lookup(models.items,\"name\",\"qwen\").running == true"}}
```

- `$bind` 是字符串：表达式，变量来自内容的 `vars`；
- `$bind` 是对象：`{"expr":"...","src":"plugin.x.y","fallback":<字面量>}`，`src` 给内联
  来源（表达式里的名字是 `payload`）；
- `fallback` 在客户端不支持绑定、或求值失败时使用；没有就用该属性的默认值。

### 三、表达式

自制小语言（不引脚本引擎），解析成语法树后对 JSON 求值：

- 字面量：`true` / `false` / `null` / 数字 / `"字符串"`；
- 取值：`a.b`、`a["b"]`、`a[0]`；取不到给 null；
- 运算：`!` `&&` `||` `==` `!=` `<` `<=` `>` `>=` `+` `-` `*` `/` `%`、括号；
- 函数：`len(x)`、`lookup(list,"键",值)`（找不到给 null）、`coalesce(a,b,...)`、
  `str(x)`、`num(x)`、`contains(text,子串)`、`has(obj,"键")`；
- 真值判定：null / false / 0 / 空串 / 空数组 / 空对象为假；其余为真。
- 求值失败（语法错、类型不符）记一条警告并取 `fallback`。

### 四、求值与更新的链路

```
插件发布广播 (plugin.x.y)
  → 主程序下发 WirePluginData
  → ClientPluginManager::onPluginData
      · 记录 topic → payload（最近一份）
      · 找出依赖该 topic 的内容
      · 对每个内容：parse(JSON) → resolve(bindings, 变量表) → 重新生成 items
  → 界面按新 items 重画（内容版本 +1）
```

- 依赖关系在内容注册/推送时从 JSON 里扫出来（`vars` + 内联 `src`），登记在注册表；
- 同一份内容只在依赖的 topic 变化时重算；别的 topic 不触发；
- 内容没有绑定 → 走原路（不重算）。

### 五、能力协商

- 新增能力位：`ui.spinner`、`ui.bind`；
- 不支持 `ui.spinner`：`Spinner` 按 `Skip` 不画；`Collapse.loading` 忽略（照旧画 `+`/`-`）；
- 不支持 `ui.bind`：`resolve` 不执行，直接取 `fallback`（没有则取默认值）；
- 能力缺失不报错，只在内容里有降级时记一条 debug 日志。

## 分期

| 期 | 内容 | 验证 |
|---|---|---|
| P1 | 描述层：`schema/ui.def.json`（Spinner、Collapse.loading、绑定值类型）、`item.h`（`loading`、`bindings`）、`parse.cpp`（解析绑定、收集 topic）、`adapt.cpp` + `capabilities.h`、新增 `expr.{h,cpp}`、`resolve.{h,cpp}`、重新生成 | 库自身单测 + `gen_ui.dart --check` |
| P2 | 渲染层：`ui_components.cpp` 的 `Spinner` 与 `Collapse.loading`、能力表 | `agentxx_test tui_*` |
| P3 | 插件桥：内容注册表记录 topic 依赖、`onPluginData` 触发重算、`build::bind` 生成物 | `client_plugins` |
| P4 | 迁移 `agentxx_ggml_tav`（回到 `Collapse` + `loading` 绑定，删自绘行首与动画循环） | `client_plugins` 13c |
| P5 | 迁移 `agentxx_chatbot`（会话行用 `Spinner` / `Collapse.loading`，删 tick 定时器） | `client_plugins` 13b |
| P6 | 文档（`ui-layer.md`、`plugins.md`、生成的 kit 文档、英文同步说明）与记录收尾 | `boundaries` |

## 风险与不做的事

- 绑定只在客户端求值，agent 侧不参与；agent 侧下发的仍是普通 JSON（旧客户端按
  `fallback` / 默认值显示）。
- 表达式不访问文件、环境变量与网络；只读广播值。
- 一个内容的绑定只支持 `vars` 与内联 `src` 两种来源，不做跨内容引用。
- 界面层不因为绑定引入定时器：Spinner 靠渲染层动画时钟，广播靠 `onPluginData`。
