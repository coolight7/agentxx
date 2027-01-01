# 客户端界面层：描述层 / 适配 / kit / GUI 接入指引

> 相关文档: [index.md](index.md) 是整体设计 · [plugins.md](plugins.md) 是插件系统, §9 讲插件侧用法
> · [tui.md](tui.md) 是 TUI 实现 · 描述层库的接入指引见库仓库 `docs/integration.md`

插件不写界面代码，只交一份 JSON 声明，由客户端画。这份声明由**独立库**
`cxx_pluginxx_ui` 是界面描述层的库，定义与渲染器无关：同一份描述经过"适配"之后，
既能画在终端（字符列/行），也能画在图形界面（逻辑像素）。

```text
插件 JSON ──parse──► 规范模型 ──resolve──► 属性按广播值求值 ──adapt(caps)──► 客户端能画的模型 ──► 客户端渲染
                        │
                        └─ 校验上限与未知项（截断 / fallback / 提示）
```

本项目的 TUI 就是其中一个渲染器；将来的 GUI 客户端只需实现渲染与能力上报，
描述层、适配规则、纯文本降级、基础 kit 都直接复用（见文末"GUI 客户端接入指引"）。

---

## 1. 分层与代码位置

| 层 | 位置 | 职责 |
|---|---|---|
| 描述层（库） | `agent/third_party/cxx_pluginxx_ui`（submodule） | 模型 / 解析 / 适配 / 纯文本降级 / 构建器 / kit / 能力段 |
| 插件 SDK | `agent/lib/include/agentxx/plugin/api/plugin_kit.h` + `client_plugin_kit.h` | 业务 helper，分通用 / agent 侧 / client 侧三个头；加 `agentxx::ui`（描述层）、`agentxx::ui::kit`（扩展 kit）与提交入口 |
| 扩展 kit（生成物） | `agent/lib/include/agentxx/plugin/api/agentxx_ui_kit.g.h`、`agent/js/agentxx_ui_kit.js` | agentxx 的留白规则与常用组合，定义在 `agent/schema/agentxx-ui-kit.def.json` |
| TUI 渲染 | `agent/client/{include,src}/agentxx-client/io/tui/ui_components.*` | 处理**适配后**的模型；`measureItem` 与渲染同源 |
| 中断桥接 | `agent/lib/include/agentxx/ui_desc/interrupt_ui.h` | 中断描述块 ↔ 组件项，即域内词汇与描述层词汇的映射 |
| 能力上报 | `agent/client/include/agentxx-client/io/tui/tui_plugin_adapter.h` | `uiCapabilitiesJson()` → 客户端状态快照 `ui` 段 |

库的 CMake 目标：`cxx_pluginxx_ui`（只有头）与 `cxx_pluginxx_ui_static`，后者是解析 / 适配与纯文本的实现。
`agent/lib`、`agent/client`、`agent/test` 与 `agent/plugins` 下的独立动态库插件都已链接静态变体，
插件可以直接用描述层与 kit，不必手写组件 JSON。

> **组件项按 kind 拆成子类，由 `ItemPtr`（`std::unique_ptr<Item>`）持有**：`Item` 只留公共字段
> （`kind` / `id` / `fallback` / `foreign` / `visible` / `action` / `children` / `binds` /
> `valueNodes`），各 kind 自己的字段在 `gen/model.g.h` 的 `XxxItem` 子类里（成员名 = JSON 字段名）；
> 解析、构建器与 kit 一律交回 `ItemPtr`，读字段先用 `as<XxxItem>(item)` 取子类，`item.kind` 是
> `BlockKind` 枚举，规范名用 `kindName()`。组件项不再按值传递或存放。
> 库升级后插件动态库要用 `agent/script/build_plugins` 重新编译：
> 插件把描述层静态链接进自己的 DLL，头文件与静态库必须是同一个版本，增量编译漏掉重编时两者会
> 混在一起，`agentxx_ggml` 就因此在 `Action::empty()` 上读到错位内存。

---

## 2. 组件词汇与渲染支持

组件全集、字段与枚举见库生成的 `docs/ui-schema.md`；本项目 TUI 实际支持的组件是
`ui_components.cpp` 的 `kTuiBlockNames`，共 27 个：

`Text` / `Divider` / `Gap` / `Button` / `Block` / `Row` / `Column` / `Expanded` / `Spacer` /
`SizedBox` / `Padding` / `Align` / `Collapse` / `Spinner` / `KV` / `Table` / `Tree` / `Progress` /
`Badge` / `Control` / `Markdown` / `Icon` / `Sparkline` / `ListViewBase` / `ListView` /
`agentxx.Diff` / `agentxx.Diagram`。

客户端**没实现**的可选块不列进去，由适配自动降级：`Stack` → 最后一个子节点、
`Image` → `alt` 文本、`ThemeScope` → 展开子节点（样式不生效）、`UISlot` → 跳过，
终端不画嵌套插槽；别的客户端的块，也就是 `musicxx.Shader` 这类
`<客户端>.<名字>`，不是降级，而是整块忽略（见 §2.1）。

组件词汇从 0.1 升到 0.2，`uiApiVersion` 为 4，写法上有两处要点：

- `Block` / `Collapse` / `Expanded` / `SizedBox` / `Padding` / `Align` / `ThemeScope` 这些单内容容器
  的子块字段是 **`child`**（一个对象），不再接受 `children` 数组；多块内容包一层 `Column`；
- 语义色字段统一叫 **`color`**（不再有 `tone`）；按钮的 `variant` 是 `normal` / `full` / `simple`，
  选中态用 `highlight`，高度用 `size`，`label` 可以省略：不写就是纯图标按钮，终端用 `glyph` 当文字。

`uiApiVersion` 5 加了两种"进行中"的写法和属性绑定：

- `Spinner` 有 `active` / `intervalMs` / `color` 三个字段：单独的加载动画，`active` 为假时不出内容；
  `intervalMs` 是插件要求的帧间隔（0 = 用终端的缺省 90 毫秒）；
- `Collapse.loading`：为真时把行首的 `+` / `-` 换成加载动画，行仍可点击展开；
- 属性绑定用 `broadcasts` + `$bind`：属性值写成表达式，客户端按广播值重新求值（见 §8）。
  内容 / 弹窗 / 工具装饰 / 工具行四种界面同一套写法，广播变化时就地更新。

这两种动画块的帧按墙上时间取，缺省 90ms 一帧，`Spinner.intervalMs` 给了就按它，所以"画面在不在动"
由客户端决定：侧边栏内容里有 `Spinner`、或 `loading` 为真的 `Collapse` 时，客户端起一个
90ms 的重绘定时器（`startUiAnimationTicker()` / `hasUiAnimation()`），没有动画就不起。
插件只说"是否在运行"，不按帧推内容。

`uiApiVersion` 6 补了手势与指针相关的三个可选块：`GestureDetector` / `GestureListener` /
`MouseRegion`。单击、双击、长按、右键、拖动、平移、缩放、压感与悬停的回调都写成 `action`。
终端不处理指针事件，适配规则是 `flatten`——三个块只展开子块，回调不生效，`kTuiBlockNames`
不用改；库没有对应的构建器，插件用 `build::node("GestureDetector")` 建出来再写字段。

`uiApiVersion` 7 按 kind 把组件模型拆成子类（见 §1），并新增可选块 `ValueScope`（在子树里声明一组
具名值，适配规则 `flatten`：终端只展开子块，`kTuiBlockNames` 不用改）；`Spinner.color` 的缺省值
改为 `hint`。

`ListViewBase` / `ListView` 两个列表块在终端的方式见 `renderListBlock`，与 GUI 的差别都在这里：

- 项的 `image` / `icon` 是封面与 svg 图标，终端不画；要点信息应写进 `title` / `subtitle` / `trailing`；
- `layout`：`list` 一行一项，用 `▸ ` 标记，加标题、副标题与右对齐的 trailing；`grid` 横向排格、
  `multiList` 多列且列优先；`auto` 按内容挑，有副标题或 trailing 就排成列表，否则项多且够宽就排成网格；
- `menu` 排成列表上方的一排按钮；`itemMenu` 只在 `selected` 的项下面展开，终端没有长按与右键；
  编辑/加删/定位/刷新/加载更多排成列表下方的一排按钮（声明了才出现）；
- `height` = 列表最多占几行：超出时截断并补一行 “还有 N 项”；
- 点某一项时参数里带 `index` 与该项的 `id`（`itemId`），插件不必自己维护序号对照表；
- `enableCheck` / `enableDrop` 是多选与拖拽排序，终端不表达，选中态只看 `ListItem.selected` 的配色。

新增客户端只需要在渲染层加分支、**把组件名加进 `kTuiBlockNames`**，将来 GUI 客户端加进
同名清单——少声明只会让内容被降级，多声明会画不出来。

相邻的 `Text` 与 `Button` 会合成一行，这就是隐式同行合并，实现见 `mergeTextButton`：面板顶层的条目与
`Column` / `Block` / `Collapse` / `Padding` 等容器的子项列表都按这条规则处理，插件写
“前缀 + 按钮”直接放两项相邻即可；也可以显式包一层 `Row`，行里的 `Button` 按自身显示宽度
占一列，剩下的宽度给文字。只合并“文本 + 按钮”两项：按钮后面再跟文本会另起一行。

### 2.1 客户端定义：专属块与语义色

描述层的基础定义只留通用块与通用语义色，即 `normal` / `hint` / `accent` / `title` / `error` /
`warning` / `success`。本客户端自己的块与会话角色色由**本客户端的定义**声明：

- 定义文件 `agent/schema/agentxx-ui-blocks.def.json`：
  - 专属块 `agentxx.Diff` 与 `agentxx.Diagram`，字段分别是 `path` / `oldStr` / `newStr` 与 `mermaid`：
    差异对比与状态图是客户端的界面形态，不会出现在别的客户端的能力段里；
  - 给 `color` 追加 `tool` / `thinking` / `user` / `assistant` / `system`；
- 生成物 `agent/lib/include/agentxx/plugin/api/agentxx_ui_blocks.g.h`，由
  `agent/script/gen_ui_kit.ps1` 产出；改定义后重跑那个脚本，也可经统一入口
  `agent/script/gen_all.ps1 ui_kit`；
- 进程启动时装一次：`agentxx::plugin::installAgentxxUiDefinition()`，声明在
  `agentxx/plugin/client/client_ui_content.h`；`agent/client/main.cpp` 与用例入口都调它。
  **没装时这五个取值会被当成未知色退回 `normal`**，渲染层的 `uiRoleColor()` 就取不到角色色；
  没装时 `agentxx.Diff` / `agentxx.Diagram` 也不认识，插件写了会按未知块降级到 `fallback`；
- 颜色合不合法只由定义决定：库的 `fieldColor()` 先查基础表，再查已装的定义；渲染层只按
  字符串取色，用 `uiRoleColor()` / `itemColor()` / `buttonRoleOf()`，不自己判断。

别的客户端的块，也就是 `<客户端>.<名字>` 这类名字，整块忽略：不走 `fallback`、不展开子块，也不进能力段；
本客户端命名空间里不认识的块才按“未识别组件”处理，有 `fallback` 就画它。

拼内容时专属块是 `ClientItem`（`build::node("agentxx.Diff")` 建出来，或直接建 `ClientItem`），
写字段用它的 `setClientString()` 这类方法，字段名与类型按定义表；渲染层取值用
`as<ClientItem>(item)->clientString("path")`，不要自己拼 `ClientField`。

### 2.2 声明了但终端不生效的字段

描述层是多个客户端共用的，字段齐不代表每个客户端都能表达。终端里下列字段可以写、但不影响画面；
能写并不代表能力段里可以少声明组件：

| 字段 | 终端里的处理 |
|---|---|
| `visible` | 生效：为假时不画这一块、不占位；`Text` + `Button` 的隐式同行合并也跳过它 |
| `Button.size`（高度） | 不生效：按钮固定一行高 |
| `Column.main`（纵向分布） | 不生效：需要父容器有界高度，终端没有该信息，一律按内容顺序排列 |
| `Align.vertical` | 同上 |
| `Row.cross` | `center` / `end` 生效，多行子项补空行对齐；`stretch` 不生效 |
| `Column.cross` | `center` / `end` 生效，子块行居中或靠右；`stretch` 与默认相同，子块本来就按可用宽度排版 |
| `Control.disabled` | 生效：不登记命中区域，点不动，且整行减淡 |
| `Control.multiline` | 不生效：终端输入框只有一行 |
| `Icon.alt` | 生效：没有 `glyph` 时当替代文本画；`Icon.name` / `Icon.size` 不生效，终端没有图标 |
| `Text.mono` | 只影响纯文本降级：终端本来就只有等宽字体，所以不改变渲染 |
| `ListView.enableCheck` / `enableDrop` | 不生效：终端没有多选框与拖拽排序 |
| `Image.*` | 不生效：`Image` 不在能力段里，适配时已降级成 `alt` 文本 |

以后某端不打算实现某个字段时，把它加进这张表，并在插件文档里同步说明。

## 3. 尺寸：一个数值单位 u

- 数值（u，允许小数）：GUI 1u = 1 逻辑像素；终端按能力段的 `cell`（默认 `{width: 8, height: 20}`）
  换算成列/行，四舍五入；留白换算成 0 就消失，固定尺寸给正数时至少占 1 格；
- `{"percent": n}`：基准是**直接父容器**本轮可分配的空间；终端高度无界时退化成内容尺寸；
- `"auto"`：内容决定；
- `Edges`：`padding` / `margin` 都是一个字段，写数值表示四边相同，写 `{horizontal, vertical}` 表示两轴，也可以写单边对象；
- **不允许负值**：解析时按 0 处理并记提示；
- `aspect`（宽/高）在终端按字符格比例近似：`rows = ceil(列数 × 格宽 / (比例 × 格高))`。

想按格对齐时用扩展 kit 的 `agentxx::ui::kit::cols(n, env)` / `rows(n, env)`。

## 4. 能力段与协商

TUI 客户端上报的能力由 `tuiUiCapabilities()` 给出，与渲染前 `adaptItems` 用的是同一份：

```jsonc
{
  "apiVersion": 7,
  "kind": "tui",
  "blocks": ["Text", "Divider", "…"],     // 实际支持（<= kTuiBlockNames）
  "controls": ["buttons", "select", "checkbox", "switch", "text", "number", "password"],
  "cell": { "width": 8, "height": 20 },   // 每个字符格相当于多少 u
  "gap": 12,                              // 默认行距
  "percent": true, "aspect": true,
  "bind": true,                           // 粗粒度：会求值绑定（见 §8）
  "values": {                              // 细粒度：认哪些值写法
    "var": true, "bind": true, "interpolation": true, "expressions": false,
    "kinds": []                           // 每帧值的节点（空 = 按全部支持）
  },
  "slots": { "kinds": [], "args": false, "fallback": false, "declare": true, "maxNesting": 0 },
  "limits": { "maxDepth": 0, "maxItems": 0, "…": 0 }   // 0 = 不限制
}
```

`values` 与 `slots` 两段由描述层的 `capabilitiesToJson(tuiUiCapabilities())` 生成：
客户端在自己的能力表 `ui_components.cpp` 里填，不要在适配器里手拼 JSON ——
手拼会与渲染前 `adaptItems` 用的那份能力漂移。

`values.bind` 为假表示客户端不求值 `$bind`：插件只写直接值，或者给绑定写上 `default`。
`values.var` / `values.interpolation` 分别是 `{"var": …}` 与 `{id}` 插值，
`values.expressions` 表示 `$bind` 里除单个名字外还认函数 / 比较 / 逻辑，终端报 `false`。
`values.kinds` 为空表示按全部每帧节点支持；终端把每帧值写在页面上（见 tui.md §1.4），
其中 `source` 节点取不到广播当前值，按节点自己的 `fallback` 算。

发布通道是**客户端状态快照 `get_client_state()` 的 `ui` 段**，由 `PluginUiAdapter::uiCapabilitiesJson()` 生成，
插件侧读法：

```c++
// 能力摘要（按实例缓存；也可当 env 传给 kit 让 kit 挑合适的变体）
const pluginxx::ui::Capabilities& caps = ctx.uiCapabilities();
if (caps.supportsBlock("Table")) { /* … */ }
items.push_back(agentxx::ui::kit::listRow({{"title", "切歌次数"}}, ctx.kitEnv()));
```

粗粒度能力名 `agentxx.client.components` / `agentxx.client.form` / `agentxx.client.layout`
仍然保留，用于"新组件还是旧写法"这种整体判断；细粒度判断一律看 `blocks` / `controls` /
`values` / `slots`。

## 5. 适配：渲染层不写"我不支持谁"

```c++
// ui_components.cpp: 渲染前统一适配（结果只含本客户端支持的组件）
std::vector<pluginxx::ui::ItemPtr> adaptItems(const std::vector<pluginxx::ui::ItemPtr>& items);
```

- 适配规则表在库的 `schema/ui.def.json` 的 `adapt` 段，由生成器产出，两个绑定同一份；
- 渲染层**不要**再写"这个组件终端画不了"的判断——那是第二套实现，早晚与规则表不一致；
- 适配保证最终落到 Text：最多降到 `Text`，它是所有客户端的最终降级目标；
- `ParseReport` / `AdaptReport` 的提示记日志（`XX_LOGW("[tui] ui adapt: …")`），是排障第一手线索。

## 6. kit：插件侧的加载便利

| kit | 命名空间 | 内容 |
|---|---|---|
| 基础 kit（库） | `pluginxx::ui::kit` | `title` / `hint` / `text` / `badge` / `icon` / `gap` / `divider` / `button` / `themeScope` / `actionsRow` / `card` / `listRow` / `section` / `kv` / `table` / `tree` / `sparkline` / `progressRow` / `slot` / `textVar` / `varValue` + `cols` / `rows` |
| 扩展 kit（本项目） | `agentxx::ui::kit` | 上面全部 + agentxx 风格的覆盖与常用组合：`card` / `listRow`（终端留白更紧）、`progressRow`（默认按百分比）、`toolCallRow`、`thinkingBlock`、`sessionStats`、`pathDiffRow`、`diagramBlock`、`interruptRow` |

- 插件写 `agentxx::ui::ItemPtr` / `agentxx::ui::build::button` / `agentxx::ui::kit::toolCallRow`：
  构建器与 kit 各处返回 `ItemPtr`，`agentxx::ui` 与 `pluginxx::ui` 是同一批名字，扩展 kit 在 `agentxx::ui::kit`；
- kit 只加载、不含逻辑；参数用 `utilxx_base::Json` 对象传，键即参数名；
- 传 `env`（能力摘要）时 kit 会挑更合适的变体，例如目标不支持 `Diff` 时
  `pathDiffRow` 退化成等宽文本；不传就是中立描述，由客户端 `adapt` 统一处理；
- 组件说明见生成的 `docs/zh-cn/design/agentxx-ui-kit.md`；
- 改 kit：改 `agent/schema/agentxx-ui-kit.def.json` → 跑 `pwsh -NoProfile -File agent/script/gen_ui_kit.ps1`
  或 `agent/script/gen_all.ps1 ui_kit` → 生成物一起提交，包括 `agentxx_ui_kit.g.h` /
  `agentxx_ui_kit.js` 与生成的文档；
- JS 插件：`agent/js/agentxx_ui_kit.js`，全局名是 `pluginxx.ui.kit`。JS 桥的界面入口是
  `registerUiItem` / `registerUiContent` / `pushUiContent` / `updateUiSlot`（用法见 `agent/js/README.md`），
  与 C++ 侧一样只有“声明项 + 内容”一条路；
- JS kit 的组件模板一个组件一行；`$map` 节点可写 `item` 给当前项换名，缺省用 `item`，嵌套时
  外层项仍能读到；`$` 开头但不是合法变量名的文本按普通文本保留；`kit.expandTemplate` 可直接
  展开自定义模板，与 C++ `expandKitTemplate`、Dart `KitRuntime.expandNode` 是同一套规则。

## 7. 控件与动作

- **库不提供"表单 + 提交"这一层**：控件只在**值变化时**派发自己的 `action`，
  客户端把 `{id, value}` 合并进参数；插件自己写的 `args` 保留，冲突以客户端补的为准；
- 动作 kind：`call` / `route` / `none`，其中 `call` 可以写成字符串短写；
- 控件值类型：`checkbox`/`switch` 给布尔；`text`/`password` 给字符串，**password 只影响显示**：
  输入框里打码成圆点，提交值仍是明文；`number` 给数值；`buttons`/`select` 给候选项原值；
- 控件状态由客户端维护，包括焦点、编辑中的文本、本地覆盖值、校验提示，不属于描述；
- **本项目域内的"一起提交"**，用于面板 / overlay / 中断表单，由客户端自己实现：
  提交动作 id 是域内约定 `__submit` / `__cancel`，`middleware::kInterruptSubmitActionId`
  与客户端 `kFormSubmitActionId` 同源；提交参数形如 `{"values": {"<控件 id>": 值}}`；
  中断的"点击候选项即提交"由 `UiRenderCtx::commitOnPick` 提供，描述层不表达提交语义。

## 8. 属性绑定：插件发广播，界面自动更新

面板内容往往只有几个值在变，例如是否在运行、排队几条、最近一次错误。旧写法每变一次就要
重算整棵组件树再 `publish` 一遍；改用绑定后，插件只发广播，客户端把属性重新求值再重画。

四种界面共用同一套写法，区别只在“谁在什么时候重算”：

| 界面 | 数据形态 | 广播命中后 |
|---|---|---|
| 内容 | 插件生成的文档，或 `publish` 推的文档 | 重算绑定并出新快照；生成输入命中时另请插件重新生成 |
| 弹窗（overlay） | `open_overlay` 给的文档 | 就地重算，结果变了才通知界面，弹窗不重建 |
| 工具装饰 | `update_tool_decor` 给的 `items` | 就地重算，结果变了才换版本并让消息块重建 |
| 工具行 | 生成函数给出的文档 | 这条缓存失效，界面下一帧重新请插件生成 |

每次结果都带一个 `rev`（结果版本），四条规则各处一样：

- 在同一份界面上单调递增：内容 id 相同、同一昵打开的弹窗、同一工具调用的一项；弹窗打开时
  从 1 算起；
- 重算后结果与上一次相等就不递增、也不通知界面；
- 界面侧只换比已显示的那个大的版本，晚到的旧内容直接丢掉；
- 与实例代次不混：插件重载后旧点击要丢弃，靠的是注册表快照里的实例代次
  `ClientUiRegistry::generationOf`，不是 `rev`。

### 8.1 词汇表

一个词一个意思，写之前先查这张表：

| 词 | 写在哪 | 含义 |
|---|---|---|
| `slot` | 注册、目录、内容 | 能放内容的位置，例如 `status` / `panel` / `info` / `tool` 等 |
| `content` | 注册、事件、运行时 | 一份界面 JSON + 注册信息，含 `slot` / `short` / `inputs` / `order` / `title`，再加缓存与 `rev` |
| `broadcasts` | 内容注册与文档顶层 | `{短名: 广播 id}`：表达式与插值里用短名取值 |
| `inputs` | 内容注册（`ContentSpec.inputs`） | 生成函数要读的变量 id：值变化 → 请插件重新生成 |
| `{"var": <id>}` | 值位置 | 取一个值，写短名或全 id；缺值用 `default`，没有就删键 |
| `$bind` | 值位置 | `{"$bind": "表达式"}` 或 `{"$bind": {"expr", "default", "follow"}}` |
| 插值 | 字符串 | `"第 {song.index} 首"`：值 id 换成当前值，其余占位原样保留 |
| `refs` | 运行时内部 | 文档里自动收集到的值：`all` 求值要读，`live` 变化要重算；订阅集合是 `inputs ∪ refs.all` |
| `scope:agentxx.*` | 表达式作用域（只读） | 主程序填的这份界面的信息，含 `surface` / `plugin` / `id` / `slot` / `title` / `order` / `part` |
| `args.tool` | 表达式（工具行） | 这次工具调用的数据：名字、参数、结果、宽度与状态 |
| `data` | 弹窗 / 装饰载荷顶层；内容生成结果 | 插件给这份界面的常量数据，求值时是 `scope:agentxx.data` |
| `default` | 值位置 | 取不到值时用的字面量，比如 `{"var": …}` 的 `default` 与 `$bind.default` |
| `fallback` | 块 / `UISlot` | 结构回退：客户端不认识这个块、插槽没有内容时画什么 |
| `rev` | 内容 / 弹窗 / 装饰 / 工具行快照 | 结果版本：每次更新 +1，晚到的丢弃，相同结果不通知 |
| `options` | 界面规格（C 字段 `options_json`） | 外观选项：尺寸、底栏、滚动、叠放，不参与求值 |

四条容易混的：

- `default` 与 `fallback` 不混：取值失败用 `default`，结构缺失用 `fallback`；
- `inputs` 与 `refs` 不混：`inputs` 是插件声明的生成输入，`refs` 是文档里自动收集的求值引用；
- `rev` / 注册顺序 / 接口版本不混：结果版本、同一位置的注册先后、C ABI 的 `version` 各用各的；
- 取值写法只有两种来源：**全局值只有广播**，即 `broadcasts` 表加广播 id；**局部值只有作用域**，
  即 `scope:agentxx.*`：这份界面的信息在 `values`，工具调用数据在 `args.tool`，插件常量数据在 `data`。

### 8.2 写法

```jsonc
{"broadcasts": {"m": "plugin.agentxx_ggml.panel"}, "blocks": [
  {"kind": "Collapse", "id": "model:qwen", "title": "qwen · 运行中",
   "loading": {"$bind": "lookup(m.models, \"name\", \"qwen\").running"}},
  {"kind": "Text", "text": {"$bind": "coalesce(m.queue.current, \"空闲\")"}}]}
```

- 表达式里直接用 `broadcasts` 的名字，值是那条广播最近一份 JSON；
- `default` 是取不到值时用的字面量，还没收到值或表达式求值给 `null` 时用它，等价于直接写属性；
  旧写法 `$bind.fallback` 仍能读，写出去只写 `default`；
- `{"var": "<id>"}` 是“只取一个名字”的写法：`id` 可以是 `broadcasts` 里的短名，也可以是
  全 id，形如 `plugin.<插件id>.<名字>`；也可以写 `"default"` 与 `"unit": "percent"`；
- `follow` 默认 `true`：这条绑定引用的广播变化时触发重算；写 `false` 表示“不因为它
  触发重算”。它**不冻结取值**：同一份界面因别的广播重算时照样读当前值；
  `follow` 只能写在对象形态里，`{"$bind": "表达式"}` 这种写法没有位置放它；
- 广播表里只有 `cache: latest` 的广播有当前值，事件类广播读到 `null`；
- 能绑定的属性与 schema 字段名一致，例如 `text` / `title` / `color` / `bold` / `loading` /
  `expanded` / `active` / `value` / `maxLines` 等；组件结构字段 `kind` / `children` / `id`
  不能绑定：元素数量变了要重新生成或重新发布内容；
- 求值给 `null` 时保持字段原样，不会把文本清空；数组与对象不能写进标量属性；
- 列表项 / 表格 / 键值对 / 菜单 / 树节点里的值位置同样能写 `$bind`，属性名就是结构体的
  字段名；嵌套容器里的绑定同样生效，包括列表项自定义内容、列表头尾、工具条、插槽回退块
  与客户端专属块的块字段。

内容的 `broadcasts` 与 `inputs` 是两件事：注册时的 `inputs` 是 id 数组，属于**生成输入**，
值变化就请插件重新生成；文档里的 `broadcasts` 是**绑定与插值用的名字**，值变化只触发重算
与重画。同一个广播同时出现在两处时两者都会发生。

kit 里用 `detail::inputIdsOfTable(表)` 从同一张“短名 → 广播 id”表里拆出 `inputs`，
文档再用 `blocksJson(items, 表)` 原样写进去，
两处不会对不上。

C++ 侧用构建器拼绑定，不必手写 JSON：

```c++
pluginxx::ui::ItemPtr header = build::collapse("model:qwen", "qwen · 运行中", nullptr, false);
header->binds.push_back(
    build::bind("loading", {}, "lookup(m.models, \"name\", \"qwen\").running")
);
```

`build::bind(attr, src, expr, fallbackJson, follow)` 的 `src` 是共享库保留的旧写法，按
广播 id 内联取值，表达式里叫 `payload`；agentxx 不写也不生成：新写法一律先在
`broadcasts` 表里起名。

### 8.3 作用域与 `data`

主程序在求值前给每份界面一层作用域，即共享库的 `pluginxx::ui::UiScope`，分为三部分：

| 部分 | 表达式里的名字 | 取值 id | 内容 |
|---|---|---|---|
| 参数 | `args` | `scope:agentxx.slot.args` | 主程序给这份界面的参数；工具行的调用数据在 `args.tool` |
| 常量数据 | `data` | `scope:agentxx.data` | 插件给的 JSON：内容取生成结果里的 `data`，弹窗与装饰取载荷顶层 |
| 这份界面的信息 | `values` | `scope:agentxx.<名字>` | 见下表 |

| 界面 | `values` 里的名字 |
|---|---|
| 内容 | `surface` / `plugin` / `id` / `slot` / `title` / `order` |
| 弹窗 | `surface` / `plugin` / `title` |
| 工具装饰 | `surface` / `plugin` / `id`（工具调用 id） |
| 工具行 | `surface` / `plugin` / `id` / `part`（`summary` / `body`） |

- 作用域用共享库的 `pluginxx::ui::ScopeBuilder` 搭（`ui_variables.cpp`）：三段的名字与
  `scope:agentxx.<名字>` 的拼法在库里，本端只定每个界面在 `values` 里填哪些名字（见下表）；
- `{"var": …}` 与插值可以带成员路径：`{"var": "scope:agentxx.data.song.title"}`、
  `"第 {scope:agentxx.id} 项"`；成员逐层取，取不到按缺值处理；
- `$bind` 表达式里用三段名字：`data.song.title` / `args.tool.name` /
  `values["scope:agentxx.title"]`；
- `data` 只有一个来源：插件给的 JSON；界面生命周期内不变，不触发更新；
- `local` 不再是文档变量、也不再出现在生成上下文里：写在 `broadcasts` 里会被忽略并记一条警告，
  写在表达式里取到 null 并记一条提示；生成函数拿到的就是同一份作用域的三段
  `args` / `values` / `data`。
- 要随值变化的用广播（例如区域尺寸走 `agentxx.client.regions`）。

### 8.4 表达式

语法固定、只读广播值（不读文件与环境变量，也不调脚本引擎）：

| 类别 | 写法 |
|---|---|
| 字面量 | `true` / `false` / `null` / `12` / `1.5` / `"文本"` |
| 取值 | `a.b`、`a[0]`、`a[i]`（对象按名字、数组按下标，取不到给 `null`） |
| 运算 | `!` `-`（单目）、`*` `/` `%`、`+` `-`、`<` `<=` `>` `>=`、`==` `!=`、`&&`、`\|\|` |
| 函数 | `len(x)`；`lookup(list, "键", 值)`（取数组里 `键` 等于该值的第一项，没有给 `null`）；`coalesce(a, b, …)`（第一个非空值）；`str(x)` / `num(x)`；`contains(text, 子串)`；`has(obj, "键")` |

- 真值：`null` / `false` / `0` / 空串 / 空数组 / 空对象为假，其余为真；
- 比较对 `null` 一律为假（`== null` / `!= null` 除外）；
- 上限：语法树最多 512 个节点、求值深度 32、求值步数 100000；语法错的绑定只记一条警告，
  该属性保持原样。

### 8.5 客户端什么时候重算

```text
广播有新值（client 端自己发 / agent 端转发过来 / 插件发布）
  → 客户端写进广播登记表（只有 cache: latest 留当前值）
  → 四种界面各看自己的集合：
      内容 → 交运行时通知值变化（notifyVariableChanged），引用到的内容标脏；
             被通知到的插槽才重画快照，只通知求值结果真变了的
      弹窗 → 就地重算，结果变了才通知（弹窗不重建、不闪、不丢点击）
      装饰 → 就地重算，结果变了才换版本号（消息块据此重建）
      工具行 → 多一份“要重新生成”的待办，界面下一帧重新请求
```

- 无关广播不触发任何界面；
- 一份界面没有任何绑定时不解析第二遍，直接走原来的路径；
- 客户端能力段的 `values.bind` 为真才求值 `$bind`（见 §4）；为假时只用 `default`，界面退化成
  静态展示；
- 绑定只改属性，不改元素数量：一行变三行这类变化仍要重新发布内容；
- 内容还有“生成输入”一道：注册时声明的广播变化会请插件重新生成。这一道由共享库的
  `ContentRuntime`（`pluginxx/ui/runtime.h`）管 —— 主程序经同库的 `ContentHost` 用它，
  内容运行时只有这一份（agentxx 与 musicxx 共用），界面进程只做解析、适配与渲染：
    - 同一份内容同时只跑一次生成，期间再催只保留最新一份待发；
    - `min_interval_ms` 是“两次请求开始时刻至少隔这么久”：没到点只记待发，
      客户端按 `nextDueInMs()` 定的定时器到点调 `pump()`；
    - 结果里引用到的值（`{"var": …}`、`$bind`、文本插值、每帧节点的 `name` / `source`）
      运行时自己从结果 JSON 里收集并订阅：声明的 `inputs` 变化请插件重新生成，
      引用到的值变化只重画（`$bind` 的 `follow: false` 只取值、不触发）；插件不用再把
      这些值写进注册的 `watched`（`watched` 留给“结果里没出现、但值变了要只重画”的 id）；
    - 结果带 `rev`：比已显示的旧就丢弃；失败保留上一份内容；
    - 生成函数由 `cxx_pluginxx` 的 `pluginxx::host::runUiGenerate` 调：只完成一次，抛出的异常与非空
      `error_out` 都按失败结束并释放 `error_out` 内存（主程序只给 `UiGenerateState::finish`，
      把结果投回 io 线程写注册表）；成功结果只解析一次：注册表存原文并升 `rev`
      （`storeContentResult`），解好的界面 JSON 与 `data` 直接交运行时，不再为了拼载荷把
      `lastJson` 再解一遍；
    - 值变化走运行时：`onBroadcastChanged` 调 `notifyVariableChanged(id)`，引用到它的内容
      被标脏、它所在的插槽收到监听通知（只有这些插槽才重画快照）；生成要读的 `inputs`
      仍由运行时按串行 / 最短间隔再请求插件，主程序不再自己维护“哪些内容看哪些值”的
      表；`contentTopics_` 只剩“向远端要哪些广播”（`inputs` ∪ 运行时 `refsOf` 的 `all`）；
- 快照里的内容是运行时求值好的文档对象（`ClientUiContentView::document`）：运行时按 `rev`、
  它引用到的值与作用域记忆化（没脏、版本与作用域都没变时直接返回上一份文档，不重读值也
  不算指纹），同一份输入在多次快照里是同一个对象；快照同时给这份文档一个 `documentVersion`
  （每换一份 +1，版本不复用）：界面缓存键用它判断文档变没变 —— 旧文档释放后新文档可能落在
  同一个地址上，所以不存文档指针；TUI 直接用这份文档渲染（不再逐帧
  `parseBlocks`），`hasAnimation` 用共享库的 `runsAnimation` 按文档判定；求值后的 JSON 文本
  仍留在快照里（共享库默认管线的 `resolvedText()` 与 `calls()`），供 FFI 与“内容变没变”
  的比较用；
- 快照条目（`entries` / `contents` / `slots`）是不可变对象、按值复用：发布时先与上次那条比
  （全字段相等、文档对象也相同），没变就放回同一个对象（不重建、不拷字符串），变了才新建
  一条；条目已不在注册表里时一并清掉对应的缓存。界面线程可以按地址判断“这一条变没变”；
- 推来的内容（`push_content`）也交给运行时，快照里的文档与文本才跟着变；
- 常驻位置（状态栏 / Info 段落 / 插件自建插槽）在第一次注册可生成内容时自动激活，之后一直
  开着；面板（`agentxx.client.panel`）按挂载驱动：界面打开面板 tab 时 `attachUiSlot`（引用
  计数，第一次挂上才激活、按当前值请求一次），全部关掉后 `detachUiSlot`（取消激活、退订，
  上一份内容留在快照里）；没挂上时注册与输入变化都不请插件生成。工具行内容不走运行时
  （按每次调用各生成一份）。
- 内容运行时只有一份（C++ `pluginxx::ui::ContentRuntime`，主程序经 `pluginxx::ui::ContentHost`
  衔接，见库仓库 `docs/integration.md` §2.8）：注册 / 激活 / 订阅 / 串行请求与最短间隔 / 结果
  引用自动订阅 / 记忆化 / 脏标记 / 插槽形态取舍都在这一份里，两家的主程序都用它；musicxx 的
  Dart 侧状态机已删掉，界面只实现库的内容来源接口（`PluginUiContentSource`），读主程序给的
  条目与文档；
- 激活与查询的公共面：`activate` 返回 `Handle`（带作用域 `args` / `values` 与只关心的内容
  `ids`；无效时 `scopeValid(handle)` 为假、`scopeOf(handle)` 给作用域）、`deactivate`、
  `updateScope`、`setSelected`、`setRoute`、`requestUpdate`、`registrationsOf(slot)`（按插槽
  列注册）、`contentsOf(slot)`、`cachedEntryOf`（直接读缓存条目的指针，不拷贝）、
  `watchCount(id)` / `activeCount(slot)` / `requestCount(itemId)`（观测用）；
- 定时器由主程序按 `nextDueInMs()` 管（运行时不自带定时器）；`dispose()` 清掉注册、缓存、
  激活与监听，之后可继续用；
- 跨进程的界面也挂在这份运行时上：agentxx 的 GUI 走 FFI 的按插槽内容通道（`activate` 给整份
  条目，之后只收 `slot_changed` 增量，见 `ffi.md` §4.13），musicxx 的 Flutter 走主程序给的
  内容来源；没激活的插槽不生成、不求值、不推。

### 8.6 跨端：界面用到才转发

agent 端广播有两个前缀（`plugin.*` / `agentxx.agent.host.*`）照旧全量转发；其余名字
（包括其他 `agentxx.agent.*`）走按需代理：

- 客户端把四种界面用到的名字（`broadcasts` 表里的全部 id，含 `follow: false` 的）
  并成一份需求表，只对本端还没有值的名字向 agent 端点登记（`broadcast_watch`）；
- 端点读当前值先发一条，之后按订阅推送；`scope: system` 的调试 / 自省广播不代理；
- 界面删掉（内容撤销 / 弹窗关闭 / 插件卸载 / 工具行缓存失效）后名字不再需要时发退订；
- 重连后整份需求表重发一次，否则新连接上拿不到初值。

### 8.7 动画：谁在动

`Spinner` 与 `Collapse.loading` 的帧由客户端按墙上时间取（90ms 一帧），所以插件只声明
"是否在运行"（可以绑在广播值上），不按帧推内容；侧边栏里有动画块时客户端自己起 90ms 的
重绘定时器，没有动画就不起（见 §2）。

## 9. 行式前端：纯文本降级

CLI / 日志 / FFI 文本主程序走库的 `plainText`（`interruptUiPlainText` 是中断侧入口）：

- 表格转列对齐文本、树转连接线前缀、趋势图转块字符 + 末值、`Progress` 转 `[####----] 72%`、
  控件转 "标签: 候选项/值 (形态)"；
- `Gap` 与 `Padding` 的左留白都保留（缩进按默认格宽折算成列）；
- 内容块之间不因为"空"被跳过（空行仍占一行）。

## 10. 提交入口与体积上限

| 入口 | 说明 |
|---|---|
| `Content::publish(ClientPluginBase::blocksJson(items))` | 面板 / Info 段落的内容（组件树 → `{"blocks":[…]}`） |
| `Content::publish(doc)` | 已算好的文档 (状态栏是一行 `{"blocks":[…]}`) |
| `setToolDecor(toolCallId, decor)` | 工具消息装饰（折叠头显示名/摘要 + 展开体组件树） |
| `showItemsOverlay(title, items, extraJson)` | 自定义 overlay 的内容 |

- 单条描述体积上限 **1 MiB**（`agentxx::plugin::kUiJsonMaxBytes`）：越界**拒绝整条更新**并记日志，
  注册表保持上一次成功内容；
- 注册表条目带内容 `version`，供缓存 key 与诊断使用。

## 11. 测试

| 模块 | 覆盖 |
|---|---|
| `ui_kit` | 扩展 kit 各组件加载结果、`env` 变体选择、能力不足时的适配降级、dump→parse 往返 |
| `ui_items` | 中断块 ↔ 组件项桥接、预设结构、纯文本降级、显示列宽 |
| `tui_ui_items` | 组件渲染（含 `percent` / `aspect` / `Align` / `Spacer` / 折叠嵌套 / 表格自动列宽 / 列表块三种布局与项动作 / 密码控件打码）、测量与布局一致、命中区域 |
| `client_plugins` | 四种界面的绑定：内容声明 `broadcasts` + `$bind`（没有值时用表达式默认值、广播到达后属性变化、无关广播不触发重生）、弹窗 / 装饰广播命中就地重算且结果不变不通知、工具行命中后重新生成、`follow: false` 不触发 |
| 库自带单测 | 解析/往返/上限/适配规则/表达式与求值/纯文本金文件（在库仓库跑） |

```bash
# 常用（在 exec 目录）
./agentxx_test ui_kit ui_items tui_ui_items tui_widget
```

---

## 12. GUI 客户端接入指引

将来的 agentxx GUI 客户端（Flutter/Qt/Web…）要做的事只有四件：**声明能力 → 解析 → 适配 → 渲染 + 接动作**。
描述层、适配规则、纯文本降级、基础 kit、夹具都可直接复用，**不需要改库**。

### 12.1 需要实现的能力（组件）

必须实现（核心组件）：`Text` / `Divider` / `Gap` / `Button` / `Block` / `Row` / `Column` /
`Expanded` / `Spacer` / `SizedBox` / `Padding` / `Align` / `Collapse` / `KV` / `Table` / `Tree` /
`Progress` / `Badge` / `Control` / `Markdown`。

可选（不实现就别写进 `blocks`，由适配降级）：`Icon`（GUI 用 `name`，不认识就用 `glyph`）、
`Image`（取不到源用 `alt`）、`Stack`、`Diff`、`Sparkline`、`Diagram`、`ThemeScope`（子树样式作用域，
`data` 的含义由客户端定义）、`UISlot`（插槽，需要内容运行时）、
`Spinner` / `Collapse.loading`（进行中动画；不声明 `Spinner` 时该块被跳过，
`Collapse.loading` 被清掉）、
`ListViewBase` / `ListView`（列表块，GUI 里就是应用的列表组件：`layout` 四种形态、
项点击传 `index`/`itemId`、`height`/`padding`、`menu`/`itemMenu` 与编辑动作）与客户端专属块。

实现要点（与 TUI 一致，只是量纲换成像素）：

- `Row`/`Column` 的 `main`（含 `spaceBetween`）、`cross`、`gap`；
- `Expanded`/`Spacer` 按 `flex` 分**剩余**空间（不是按比例分整宽）；
- `SizedBox` 的 `width`/`height`/`aspect`；`percent` 基准 = 直接父容器；
- `Edges` 三种写法；`KV.keyWidth` 的 auto/数值/percent；
- `Table` 列宽三态（省略/auto 自动分配、数值、percent），超出可用宽度按比例压缩；
- `Collapse` 按 `id` 维护展开状态（客户端状态）；`Control` 的派发与本地覆盖值（见 §7）；
- `Spinner` / `Collapse.loading` 自己推进帧（可按墙上时间或定时器）；属性绑定用库的
  `resolveItems`（见 §8），能力段里报 `bind` 表示会求值。

### 12.2 适配接入

```c++
pluginxx::ui::ParseReport parseReport;
auto doc = pluginxx::ui::parseDocument(json, limits, &parseReport);

pluginxx::ui::ResolveReport resolveReport;
auto bound = pluginxx::ui::resolveDocument(doc, bindEnv, &resolveReport);  // 有绑定时

pluginxx::ui::AdaptReport adaptReport;
auto renderable = pluginxx::ui::adaptDocument(bound, guiCapabilities(), &adaptReport);
// renderable.blocks 只含 guiCapabilities().blocks 里声明过的组件，最多降到 Text
```

- 能力段用库生成：`pluginxx::ui::capabilitiesToJson(caps).dump()`；
- 广播表怎么给：文档 `broadcasts`（名字 → 广播 id）逐项取当前值，作用域经
  `scope:agentxx.*` / `args` / `data` 取（这份界面的信息与插件给的常量数据）；
  主程序侧的实现是 `resolveUiDocument` / `resolveUiBlocks`
  （`agent/lib/src/plugin/client/client_plugin_ui_binding.h`），四个界面共用；
- 不要在自己这边再写"我不支持谁"的判断；失败/降级原因写日志；
- 开发期可以调 `lintWithCaps(items, caps)` 做检查（u 值不是格整数倍、固定宽度与 flex 混用、
  `percent` 出现在高度无界的父容器里…）。

### 12.3 能力上报

一处内容、三处发布（不要各写一份）：

1. 客户端状态快照 `get_client_state()` 的 `ui` 段（`PluginUiAdapter::uiCapabilitiesJson()`）；
2. 与 TUI 相同的粗粒度能力名（`agentxx.client.components` 等）；
3. 客户端自己的调试/诊断界面（用于回答"插件为什么没给我某个组件"）。

### 12.4 动作与控件通道

- 守卫 `call`：交回内容归属方（面板/Info/装饰/overlay 由插件实例的动作绑定接住），
  客户端把 `{id, value}` 合并进动作参数；
- `route`：由客户端定义可跳范围与官方页面；
- 控件状态（焦点、编辑中的值、本地覆盖值、校验）在客户端，描述里的 `value` 只是初值；
- 域内提交（如果需要）自己实现，不要指望描述层有提交语义。

### 12.5 复用清单

| 直接复用 | 说明 |
|---|---|
| `cxx_pluginxx_ui`（C++/Dart/JS 绑定） | 模型、解析、绑定求值、适配、纯文本、构建器、基础 kit |
| `agentxx::ui::kit`（本项目扩展 kit） | agentxx 风格的留白与常用组合 |
| 中断桥接 `interrupt_ui.h` / `interrupt_presets.h` | 中断描述与组件项互转、预设模板（域内词汇集中在这一层） |
| 能力段与上报通道 | `uiCapabilitiesJson()` + 粗粒度能力名 |
| 测试夹具 | 库 `fixtures/*.json`（解析/适配/纯文本），可直接拿来跑新渲染器的回归 |

**接口已经留好的位置**：能力段带 `kind`（`tui` / `gui`）供插件粗判断（例如不给终端推图片），
`blocks` 表让插件精确挑组件；GUI 客户端只要填一份自己的 `blocks` 清单与渲染分支即可。

### 12.6 内容从哪来：按插槽的内容通道（FFI）

跨进程的 GUI 客户端读插件内容走 FFI 的按插槽内容通道（细节见 [ffi.md](ffi.md) §4.13）；
它把主程序的内容运行时当内容来源用，客户端不维护内容状态机：

- 挂载点创建时调 `agentxx_ffi_client_ui_activate`（按插槽，带上作用域 `args` / `values` 与只
  关心的内容）：这次给这个挂载点自己的整份条目（按它的作用域求值），之后只收
  `AGENTXX_FFI_EVENT_CLIENT_PLUGIN` 的 `slot_changed` 增量（带 `handle`，变了的条目与删掉的
  条目）；销毁时 `_deactivate`；同一个插槽可以同时挂多个挂载点，各自一份条目与文档，
  互不覆盖；
  作用域两段在求值后的文档里也读得到（`scope:agentxx.slot.args` 是 args，`values` 里的
  `scope:agentxx.<名字>` 按原键取，嵌套激活沿父句柄链继承），与生成函数的上下文一致；
- 条目的 `json` 已经求好值（`{"var": …}`、`$bind`、插值都换好），客户端只做
  parse → adapt → 渲染；`documentVersion` 当缓存键（按句柄各算各的），`hasAnimation` 决定
  要不要按帧重画，`error` 是最近一次生成失败的原因（失败时 `json` 还是上一次成功那份）；
- 生成结果只有一份：内容按拥有它的句柄（最后激活、`ids` 为空或包含它的那个）的作用域
  生成，求值成文档时每个挂载点用自己的作用域；`_content` / `snapshot` 的 `json` 是这个
  插槽当前作用域（最后激活的句柄）那一份；
- 作用域改了用 `_update_scope`，可选样式的候选列表用 `_registrations`、切换用
  `_set_selected`，页面背景路由用 `_set_route`；
- 只有激活中的插槽才推送，没激活的位置不生成、不求值、不推。`slotVersion` 与条目按句柄
  各自递增：新句柄从 1 开始，不同句柄的版本互不相干。
