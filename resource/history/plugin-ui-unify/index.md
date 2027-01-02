# 插件界面层：概念合并、统一设计与分轮次实施

## 基准

- 日期：2026-12-13
- 提交：`716cc66b`
- 难度：S
- 分类：重构

## 目标

- 把 agentxx 与 musicxx 的插件界面层（描述层库 + 变量/广播 + 内容运行时 +
  客户端更新通道）统一成**一套词汇、一套值写法、一套依赖规则**。
- **合并重复的字段概念**：现在两边对"同一件事"有多个名字（依赖、别名表、参数、数据、
  标题、版本、全名/短名……），本次一并合并，不再新增同义字段。
- 定出兼容边界：musicxx 的已发布行为只加不改，agentxx 可以直接重构。
- 把**动画（每帧值）**纳入设计：agentxx GUI 在准备中，动画是必须项。
- 整件事是**一个任务**，分轮次执行；不按发布版本切分。每轮结束时两个仓库都能编译、
  测试通过、musicxx 的已发布行为不变。

## 状态

- 分析完成。下文引用的提交与文件都是 2026-12-12 的实际状态。
- 2026-12-13 起按 `plan.md` 实施：轮次 1 / 2（C++ 侧）/ 4（部分）/ 8 已完成，
  共享库、agentxx、musicxx 均通过各自的构建与测试；轮次 3 / 5 / 6 / 7 / 9
  与 musicxx 侧的新名读取未完。进度与遗留事项见同目录 `work.md`。
- agentxx 侧刚完成 `plugin-ui-binding` 那批改动（`$bind` + `broadcasts` + `local`
  + 四种界面就地更新），尚未发布，可以继续改。
- musicxx 侧是可运行的产品，插件（动态库与 JS）在用户机器上跑，
  **它的兼容性决定"改名怎么改"**，不决定"要不要改"。
- 2026-12-12 第二次修订：保留 `broadcasts`（不引入 `vars`）；musicxx 内置变量改为广播；
  再合并 `seq` / `depict` / `rev` 这几个同义字段；`pushOnSubscribe` 改在生成期按 `cache`
  派生（`coalesce` 保持显式）；不引入 `payload`。
  实施细节见 `plan.md`，两处冲突以 `plan.md` 为准。

## 范围

在范围内：词汇与字段合并、描述层模型与绑定、变量与作用域、依赖收集、
**每帧值与动画**、内容运行时、插槽、能力段、广播、kit 与生成器、诊断、两边的兼容策略。

不在范围内：TUI/GUI 渲染实现、musicxx 的着色器与过渡块、能力调用通道、
工具调用通道、各自项目的业务插槽清单。

---

## 0. 前提与规则

| 前提 | 含义 |
|---|---|
| A. musicxx 只加不改 | 已发布的值语义、JSON 键、事件载荷、Dart/C++ 公开 API 保持可用 |
| B. agentxx 可以直接重构 | 未发布，可以改名、换签名、抬接口表版本，不需要兼容开关 |
| C. agentxx GUI 在准备中 | 每帧值与动画必须有，且与 musicxx 共用同一套节点与语义 |
| D. 概念要合并 | 同一件事只留一个名字；旧名只作为"读别名"，不再写第二遍 |
| E. 一个任务、多轮次 | 不按发布版本切分；每轮独立可验证，轮次之间不留半成品 |

由此得出五条规则：

1. **一个词一个意思**：词汇表（§3.0）里的词不许有第二种解释；新增字段前先查表，
   能复用就复用，不能复用才加，并在词汇表里登记。
2. **读旧写新；跨插件边界的字段两写**：宿主与插件之间的 JSON（注册、事件、能力段）
   在过渡期同时写旧名与新名，读时新名优先；只在一侧内部使用的字段（agentxx 自己的
   C++/Dart 结构、musicxx 的宿主内部状态）只写新名。旧名集中列在 §6.2。
3. **共享库对 musicxx 的改动只能新增**：新增字段（追加在尾部）、新增函数、新增 JSON 键；
   旧输入必须得到与升级前一致的模型与求值结果。
4. **新写法只在文档里真的写了才生效**：解析器不能因为"支持了 `$bind`"就改变
   `{"var":…}` 或 `{"kind":…}` 的既有处理。
5. **每轮都要两边跑同一份用例**：共享用例是唯一能证明"两个实现行为一致"的手段。

---

## 1. 现状：共用子模块，但版本和方言都分开了

### 1.1 版本差

| 子模块 | agentxx | musicxx | 差在哪 |
|---|---|---|---|
| `cxx_pluginxx_ui` | `7c84022` | `24e5bda` | agentxx 多一个提交：`broadcasts` 表、`AttrBind.follow`、`collectBindTopics`、嵌套容器求值、非 Item 值位置的 `binds` |
| `cxx_pluginxx` | `ac04757` | `1a255e0` | agentxx 多一个提交：`BroadcastRegistry::setDeclareCallback` |

两边的 `cxx_pluginxx_ui` 都是同一份代码，但 **Dart 侧从来没有 `$bind`**：
`dart/lib/src/parse.dart` / `model.dart` 里没有 `binds`，musicxx 的插件也从不写它。
反过来，C++ 侧的 `parse.cpp` / `resolve.cpp` 不认识 `{"var": …}` 与 `{变量 id}` 插值。
同一个"值位置"在两个仓库里各有一套写法，共享的只有组件模型、解析流程与适配规则。

### 1.2 agentxx 这边

| 位置 | 内容 |
|---|---|
| `agent/lib/src/plugin/client_plugin_ui_binding.{h,cpp}` | `resolveUiDocument` / `resolveUiBlocks` / `topicsOfDocument` / `topicsOfBlocks` / `blocksOf` / `broadcastsOf` / `dataOf` / `hasUiAnimation` |
| `agent/lib/include/agentxx/plugin/ui_variables.h` | `UiVariableReader`（按 id 取值）、`BroadcastVariableReader`（只读广播登记表）、`UiScope`（扁平一层 `local`） |
| `agent/lib/src/plugin/client_plugin_ui_content.cpp`（约 51 KB） | 内容快照、生成请求（`uiGenerating_` / `uiRefreshPending_` / `minIntervalMs`）、内容撤销 |
| `agent/lib/src/plugin/client_plugin_manager.cpp`（约 184 KB） | 四种界面的登记与更新、弹窗打开/更新/关闭、工具装饰、工具行缓存、按需 watch |
| `agent/lib/include/agentxx/plugin/api/client_plugin_kit.h` | `ContentSpec.broadcasts`（名字 → 广播 id）、`DecorSpec.broadcasts`、`blocksJson(items, broadcastsJson)`、`showItemsOverlay(...)` |
| `agent/client/.../tui/tui_plugin_adapter.h` | 能力段：描述层生成的部分 + **手工拼**的 `form` / `layout` / `terminal` / `values` / `slots` |
| `agent/schema/ids.def.json` | 广播 id 常量（`agentxx.client.state` / `regions` / …） |

界面入口有四种：内容（状态栏 / 面板 / Info / 工具行插槽）、弹窗、工具装饰、工具行。
前两种是"快照类"（广播命中就地重算，结果不变不通知），后两种是"生成类"
（装饰换版本号，工具行让缓存失效、下一帧重新生成）。

动画现状：只有 `Spinner` 与 `Collapse.loading`，由客户端按墙上时间推进帧
（`startUiAnimationTicker()` / `hasUiAnimation()`，默认 90 毫秒）。
值本身不能随时间变化，插件只能表达"动 / 不动"。

GUI 现状：还没有客户端实现；接入指引在 `docs/zh-cn/design/ui-layer.md` §12。
每帧值这一层现在没有，GUI 要做"进度条跟着走、颜色渐变、尺寸随频谱"就得补。

### 1.3 musicxx 这边

| 位置 | 内容 |
|---|---|
| `dart/lib/src/bind.dart`（8.6 KB） | `{"var": id}` 与字符串 `{id}` 插值，解析前的纯 JSON 变换，`missing` 只记日志 |
| `dart/lib/src/value_runtime.dart`（52 KB） | 每帧值表达式：`source` / `tween` / `smooth` / `lfo` / `add` / `mix` / `remap` / `format` / `select` / … |
| `dart/lib/src/content_hub.dart`（44 KB） | `ContentHub`：激活、作用域、依赖订阅计数、串行重生成、`rev`、记忆化、嵌套与循环保护、插件卸载 |
| `src/host/musicxx_host_ui.cpp`（56 KB） | 注册表、`deps` 形状校验（写错直接拒绝）、内容生成、声明项校验 |
| `lib/src/ui.dart` / `ui_slots.g.dart` / `ui_variables.g.dart` | 插件面 API 与生成的定义表 |
| `tools/ui_variables.def.json` / `ui_slots.def.json` / `capabilities.def.json` | 定义源，生成 Dart 代码与文档 |
| `docs/plugin-ui.md` §1.0 | 已经写明"注册表与内容缓存正在搬到 `cxx_pluginxx`，两个项目共用同一份实现" |

musicxx 的取值写法有三种前缀：`musicxx.*`（应用状态）、`scope:musicxx.*`（插槽作用域，
沿链继承）、`plugin.<插件id>.*`（插件广播）。内容的 `deps` 是**完整变量 id 数组**，
变化时先重绑定（立刻看到新值），再请插件重新生成结构（串行、只保留最新）。

### 1.4 分层对照

| 层 | agentxx | musicxx | 是否共用 |
|---|---|---|---|
| 组件模型 / 解析 / 适配 / 纯文本 / 构建器 | C++ | C++ | 共用（版本差 1 个提交） |
| 基础 kit | 23 个组件 | 24 个组件（含自己的 GUI 组合） | 生成器共用，定义各写 |
| 属性绑定 `$bind` | 有（`AttrBind` + `resolveItem`） | **没有** | C++ 独有 |
| 变量 `{"var":…}` / 插值 | **没有** | 有（`bind.dart`） | Dart 独有 |
| 每帧值表达式 | **没有** | 有（`value_runtime.dart`） | Dart 独有 |
| 作用域 | `local`（扁平一层） | `SlotScope`（链：args / values / parent / depth / ancestors / onlyIds） | 各写 |
| 内容注册表 | `UiRegistry` | 同一份 + Dart 侧 `ContentHub` | 表共用，运行时各写 |
| 内容运行时 | 管理器内（C++） | `ContentHub`（Dart） | 各写，规则相近 |
| 广播登记表 | `BroadcastRegistry` | 同一份 | 共用（musicxx 已用到限频 / 结束流） |
| 能力段 | C++ 只有 `bind` 一个布尔，其余字段由 TUI 手拼 | Dart 有 `values` / `slots` 结构 | 结构不一致 |
| 插槽目录 | `UiSlotCatalog`（变量清空） | 同一份 + 生成的插槽与变量表 | 形状共用，数据各写 |
| 变量定义生成 | 只有广播 id 常量 | def.json → 代码 + 文档 + 校验 | 只 musicxx 有 |

---

## 2. 各自的取舍与长短

### 2.1 agentxx 的长处

1. **绑定是一个受限表达式**：`lookup` / `coalesce` / `contains` / 比较 / 逻辑都在构建期
   算一次，`visible` / `color` / `loading` 这类派生值不用为每个属性发明一种节点。
   表达式是纯函数，可以静态算出依赖（`rootNames()`），有节点数 / 深度 / 步数上限。
2. **触发粒度到"每条绑定"**：`follow: false` 表示"这条变量变化时不必因为我重算"，
   而取值并不冻结。
3. **快照类与生成类分开**：弹窗与装饰在变量命中后重新求值，不重开、不重建，
   结果不变就不通知；工具行走"缓存失效 + 下一帧重新生成"。
4. **跨端按需转发**：界面用到的变量名字才向 agent 端点登记（`broadcast_watch`），
   读初值后按订阅推送，重连重发。对"客户端与服务端分进程"的部署是必要的。
5. **名字少**：插件只需记住 `broadcasts` / `$bind` / `scope` / `args` / `data` / `options`。

### 2.2 agentxx 的短处

1. **作用域只有一层**：`local` 是一份扁平对象；UISlot 嵌套落地后
   "外层传给我的参数"没有位置放。musicxx 的 `SlotScope` 已处理参数、继承、深度与循环。
2. **没有内容运行时**：哪份内容可见、该请求哪几份、同一插槽多份内容怎么取舍，
   都写在管理器的固定逻辑里（四种界面各一套）。musicxx 的 `ContentHub` 把这些收在一处。
3. **没有每帧值**：终端动画只有 `Spinner` 与 `Collapse.loading`，插件只能表达"动 / 不动"。
   **GUI 在准备中，这一条现在是缺口**。
4. **依赖收集只覆盖 `$bind`**：生成输入来自注册表，绑定依赖来自表达式；两张表同名时
   会同时触发重生成与重算；引用了不存在的名字只得到 `null`，没有诊断出口。
5. **能力段结构不对称**：C++ 的 `Capabilities` 只有 `bind` 一个布尔；`values` / `slots`
   由 TUI 手工拼 JSON，已经出现漂移（`Capabilities::bind` 默认 false，TUI 手拼 true）。
6. **取值是推送驱动，没有订阅频率**：一条高频广播每次发布都会触发重算。
7. **同一个概念多个名字**：`broadcasts`（注册表 / 文档表）、`deps_json`、
   `all` / `live`、`local.data` / `local.tool`、`extra_json` / `options_json`、
   `generation` / `rev` / `version` —— 插件作者与维护者都要靠文档才知道哪个是哪个。

### 2.3 musicxx 的长处

1. **取值分两个时机，边界清楚**：`bind.dart` 是解析前的纯 JSON 变换（构建期一次），
   `value_runtime.dart` 只管每帧算一个值（不碰结构）。
2. **经过生产验证的每帧值层**：节点表覆盖时间插值、阻尼、周期振荡、四则组合、区间映射、
   文本格式化与条件选择；状态存在节点里、`resetState()` 在换歌 / 换样式时清；
   `vec4` / 文本两类值，尺寸位置带 `unit`。agentxx GUI 要的动画能力，这一套已经齐全。
3. **内容运行时完整**：激活 / 取消激活、按插槽形态取舍、`onlyIds`、依赖订阅计数、
   `context` 签名去重、同内容只跑一个生成（期间的请求只保留最新）、`minIntervalMs`、
   `rev`、渲染记忆化、嵌套深度与循环保护、插件卸载清理。
4. **插槽抽象好**：注册期就要 `title` / `depict` / `routes`（用户选中前要显示名字），
   选择与路由由主程序决定，`selectable` / `pageBackground` / `page` / `overlay` 语义清楚。
5. **广播层用足了**：`cache` / `publish` / `pushOnSubscribe` / `coalesce` / `scope: system` /
   订阅限频 / 订阅数回调 / 结束一条流，都在共享 `BroadcastRegistry` 里。
6. **定义单一来源**：变量、插槽、能力都从 def.json 生成代码与文档，
   `deps` 写错在注册时就拒绝。
7. **渲染管线可替换**：`ContentPipeline` 把"原始 JSON → 可渲染文档"抽出来。

### 2.4 musicxx 的短处

1. **没有表达式**：`{"var":…}` 只能取值，不能派生；"某值为真才显示"只能每帧算，
   而且 `bind.dart` 必须显式跳过带 `kind` 的对象（两套机制必须互相避开）。
2. **变量只能写全 id**：长 id 反复出现；文档里写 `{"var": id}`、注册里写 `deps: [id]`，
   两处必须一致，漏写只留一条日志。
3. **触发粒度只有"整份内容"**：任何 `deps` 变化都重绑定 + 请求重生成。
4. **只有生成类更新**：浮层、装饰之类在它的模型里就是内容，值一变就重出一份结构。
5. **同一个概念多个名字**：`deps` / `deps_json` / `context`（三者是同一份数据的不同形态）、
   `type` / `slot`（声明项与内容的同一件事）、
   `args` 的四种写法（page / overlay / slot / UISlot）、`scope:*` 与 `deps` 的重复声明。

---

## 3. 统一设计

### 3.0 词汇表（一个词一个意思）

| 词 | 含义 | 出现在哪 |
|---|---|---|
| `slot` | 界面里能放内容的位置 id（`musicxx.ui.playing.controlBar` / `plugin.x.ui.foo`） | 注册、目录、内容 |
| `slotKind` | 位置的形态：`insert` / `replace` / `selectable` / `pageBackground` / `page` / `overlay` / `item` | 目录、能力段 |
| `content` | 一份界面 JSON + 注册信息（`slot` / `short` / `inputs` / `order` / `minIntervalMs` / `title` / `depict`）+ 缓存 + `rev` | 注册、事件、运行时 |
| `surface` | **agentxx 内部**的更新通道：`content` / `overlay` / `decor` / `tool` | agentxx 专用 |
| `broadcast` | 全局值的唯一来源：有 id、可订阅、可带当前值（`cache: latest`） | 广播登记表 |
| `broadcasts` | 文档里的短名表：`{短名: 广播 id}`，表达式用短名取值 | 文档顶层 |
| `inputs` | 生成函数要读的变量（id 数组），变化时重新生成 | 内容注册 |
| `refs` | 文档里实际引用到的变量（自动收集），分 `all` 与 `live` | 运行时内部 |
| `args` | **宿主**传给这份界面的参数对象（外层插槽传来的、工具调用数据） | `scope:*.slot.args` |
| `data` | **插件自己**带的常量数据 | `scope:*.data` |
| `values` | **宿主**按完整 id 填的作用域变量（歌单页信息、界面自己的字段） | 作用域链；能力段的 `values` 段是另一件事（客户端支持哪些取值写法） |
| `default` | 取不到值时的回退（`{"var":…, "default":…}` / `$bind.default`） | 值位置 |
| `fallback` | 结构性回退：客户端不认识这个块、插槽没有内容时画什么 | 块、`UISlot` |
| `rev` | 结果版本（每次生成 / 更新 +1，晚到的丢弃） | 内容、弹窗、装饰、工具行 |
| `seq` | 注册顺序（内部）：`order` 相同时按它排，不进 JSON | 注册表内部 |
| `version` | 结构体 / 接口 / 协议版本（`version`、`apiVersion`、`schemaVersion`） | C ABI、能力段 |
| `options` | 外观选项（尺寸 / 底栏 / 滚动 / 叠放），不参与求值 | 弹窗 |

四条使用规则：

- `args` 与 `data` 不混：宿主给的是 `args`，插件给的是 `data`。
- `default` 与 `fallback` 不混：取值失败用 `default`，结构缺失用 `fallback`。
- `rev` / `seq` / `version` 不混：结果版本、排序顺序、接口版本各用各的。
- `minIntervalMs`（生成节流）与 `intervalMs`（订阅通知节流）不混。

例外：`TextValue.fallback`（`{"key":…, "fallback":…}` 里的字面文本）不改名，
它出现在每一处文本上，旧宿主也只认这个键；文档里写成"语言表缺键时显示的字面文本"。

### 3.0.1 重复字段的合并

| 概念 | 现在的名字 | 统一为 | 处理 |
|---|---|---|---|
| 生成输入 | `deps`（musicxx JSON）、`deps_json`（C）、`ContentSpec.broadcasts`（agentxx kit，map）、`UiContent.depsJson` + `deps`（两份） | `inputs`（id 数组） | JSON 双写 `inputs` 与 `deps`，读 `inputs` 优先；C 字段 `deps_json` 保留（ABI），C++/Dart 层叫 `inputs`；`UiContent` 删重复字段，只留解析结果 + 一个 getter |
| 文档别名表 | `broadcasts`（agentxx）、`Document.broadcasts`（C++ 主名） | `broadcasts`（名字 → 广播 id） | **不改名**；musicxx 没有这张表，不受影响 |
| 求值引用 | `all` / `live`（agentxx）、`deps`（musicxx 兼作订阅） | `refs.all` / `refs.live` | 内部概念，不进插件面 |
| 声明项位置 | `type`（C `PluginxxUiEntrySpec`、JSON） | `slot` | JSON 双写，读 `slot` 优先；C 结构字段保持 `type`（追加字段会触发 `struct_size` 校验，旧插件会被拒） |
| 界面参数 | `local.tool`（工具调用数据）、overlay 旧 `args`、`scope:*.slot.args` | `args`（工具数据是 `args.tool`） | agentxx 的 `local` 换成 `scope:agentxx.*`，`local.tool` → `args.tool` |
| 常量数据 | overlay / 装饰载荷顶层 `data`、`scope:*.data`、内容生成结果的 `data` | `data`（进 `scope:*.data`） | 保持，但不再与 `args` 混用（声明项的 `data` 也是这个含义） |
| 标题 / 说明 | `displayName`（agentxx 装饰）、`title`、`depict`、`subtitle`、`label`、`help` | 各归其位 | `displayName` → `title`（agentxx 内部直接改）；`depict` → `subtitle`（双写一轮，两者都是"一句话说明"）；`label` / `help`（控件） |
| 全名 / 短名 | `item_id`、`id`、`fullId`、`shortId`、`content_id` | 输入可短名；输出一律 `id`（全名）+ `short`（短名） | 事件与快照长期双写 `shortId` 与 `short`（旧客户端可能读），读 `short` 优先；文档写清 |
| 插件身份 | `plugin`（实例名）、`pluginId`（命名空间）、`owner` | 保留两个词 | 文档写清：全名用 `pluginId`，`owner` 只在广播/插槽表里用，值等于 `pluginId` |
| 结果版本 | `rev`、`generation`（工具行）、`toolDecorVersionSeq`、弹窗无版本 | `rev` | 三种界面都补 `rev`；工具行 `generation` 合并进 `rev` |
| 外观选项 | `extra_json`（旧）、`options_json` | `options`（JSON 键） | C 字段 `options_json` 保留 |
| 弹窗类型 | `AgentxxOverlaySpec.type` | `kind` | agentxx 直接改（`mermaid` / `text` / `diff` / `custom`） |
| 值回退 | `$bind.fallback`（值）、块 `fallback`（结构） | `default`（值） / `fallback`（结构） | `$bind.fallback` 改名为 `default`（读 `default` 优先，写出只写 `default`） |
| 工具行变量 | 六个 `agentxx.client.tool.*` | `args.tool` | 已完成一半，本轮补齐文档与 kit |

不合并的近似字段（写清区别，避免误当重复）：

- `order`（业务排序权重）与 `seq`（注册顺序）；
- `minIntervalMs`（生成节流）与 `intervalMs`（订阅通知节流）；
- `cache` / `pushOnSubscribe` / `coalesce`（`pushOnSubscribe` 在生成期按 `cache` 派生；
  `coalesce` 独立：聚合快照允许丢中间值，细粒度值每条都要）；
- `version`（结构/接口）与 `rev`（结果）；
- `scope`（广播用途 `app` / `system`）与 `scope:` 变量前缀（作用域）——名字撞了，
  但一个在声明里、一个在变量 id 里，文档里分别写"广播用途"与"作用域前缀"。

### 3.1 概念的层次

统一后只有五层，词汇表里的词各就各位：

```
slot（位置） → content（内容） → 文档（broadcasts / blocks） → 值位置（五种写法） → 广播 / 作用域（取值）
```

- `slot` 与 `surface` 不是一回事：`slot` 是插件可见的位置，`surface` 是 agentxx 内部的
  更新通道（四种）。不要给 musicxx 的插槽硬套 `surface`。
- `content` 与 `文档` 不是一回事：`content` 是注册与缓存，文档是生成结果。
- `broadcast` 与 `scope` 是"全局值"与"局部值"两个来源。

### 3.2 值位置的五种写法

| 写法 | 例子 | 什么时候算 | 备注 |
|---|---|---|---|
| 字面量 | `12` / `"文本"` / `true` | —— | 原值 |
| 变量 | `{"var": "plugin.x.vol", "default"?: 0}` | 每次构建前 | id 可以是全 id，也可以是 `broadcasts` 表里的短名 |
| 表达式 | `{"$bind": "coalesce(v.queue.current, \"空闲\")"}` 或 `{"$bind": {"expr", "default", "follow"}}` | 每次构建前 | 名字来自 `broadcasts` 短名、`scope:*`、全 id |
| 插值 | `"第 {v.index} 首"` | 每次构建前 | 不是变量名时按 `TextValue.args` 同名参数替换；都没有就换空串并记 `missing` |
| 每帧节点 | `{"kind": "smooth", "of": {"kind": "source", "name": "plugin.x.level"}}` | 每帧 | 交给值运行时，见 §3.8 |

规则：

- 前四种是"构建期"，第五种是"每帧"；同一位置只能写一种。带 `kind` 的对象整体当节点，
  其余按构建期处理（解析顺序固定：先判 `kind`，再判 `var` / `$bind` / 字符串）。
- `{"var": …}` 等价于"只取一个名字"的 `$bind`；`$bind` 是 `var` 的超集。
- 名字解析顺序固定：`broadcasts` 短名 → `scope:*` → 全 id（只在带已知前缀时按 id 处理）。
- 插值的转义与"未知占位保留"沿用 musicxx 的 `keepUnknown` 规则。
- `follow` 只写在 `$bind` 对象形态里；`{"var": …}` 读到的值属于 `refs.all`，
  是否进 `refs.live` 由所在界面统一决定。
- 客户端不认某种写法时：`var` 用 `default`，`$bind` 用 `default`，节点用字段默认值；
  三种情况各记一条日志（同一份内容去重）。

### 3.3 输入与引用：`inputs` / `refs`

三个名字，含义固定：

- `inputs`：注册时声明的变量 id 数组，变化时**重新生成结构**；
- `refs.all`：文档里自动收集到的变量（不包含注册时声明的 `inputs`，订阅集合是两者之并）；
- `refs.live`：变化时触发**重算与重画**（`$bind` 的 `follow: true`、`var`、插值）。

自动收集覆盖 `$bind` 的 `rootNames()`、`var` 的 id、插值里的 `{id}`。
`refs.live ⊆ refs.all`；订阅集合 = `inputs ∪ refs.all`。

**兼容处理**：musicxx 的 `deps` 决定"哪些变量会被订阅"，这是已发布行为。
自动收集只补 `$bind` 引用（旧插件不写 `$bind`，对它们没有变化）；
`var` 与插值仍以 `inputs` 为准，不因为"文档里写了但 `inputs` 没写"就悄悄多订阅。
要放宽必须加开关（`autoRefs`，默认 false）。

### 3.4 取值来源、作用域与参数

一句话：**全局值只有广播，局部值只有作用域**（musicxx 的内置变量本次也改成广播）。

- 取值接口只有 `read(id, scope) -> 值` 与 `watch(id) / unwatch(id)`；
  musicxx 的 `VariableReader`、agentxx 的 `UiVariableReader` 已经是同一个形状。
- 作用域是一层链：`parent` / `args` / `values` / `data` / `depth` / `ancestors` / `onlyIds`；
  `args` 是宿主给这份界面的参数对象，`values` 是宿主按完整 id 填的作用域变量，
  `data` 是插件给的常量数据，三者都在链上可继承。
- `scope:` 的取值顺序固定：`scope:<命名空间>.slot.args` 取本层 `args`，
  `scope:<命名空间>.data` 取本层 `data`，其余 id 从当前层向上找 `values[id]`
  （musicxx 的歌单页信息就在 `values` 里，这层顺序不能变）。
- agentxx 的 `local` 换成 `scope:agentxx.*`：`surface` / `plugin` / `id` / `slot` /
  `title` / `order` / `part` 放 `values`，工具调用数据放 `args.tool`，插件常量数据放 `data`。
  agentxx 未发布，直接切，不留别名（`local` 变成保留名并告警）。
- musicxx 的 `scope:musicxx.*` 保持：只有 `scope:musicxx.slot.args` 是 `args`；
  `page.*` / `overlay.*` / `songlist.*`（包括 `page.args` / `overlay.args`）都在 `values` 里，
  写法不改。

### 3.5 内容运行时

规则写成一份，两个实现按同一份用例跑：

```
注册(slot, short, inputs, order, minIntervalMs, title, depict, routes, seq)
slot 激活(scope) → 订阅 inputs ∪ refs.all → 请求一次（带 context）
变量变化(refs.live) → 重算并通知（立即看到新值）→ 请求重生成（串行，只保留最新）
结果到达(rev) → rev 更小丢弃；相同 JSON 不通知
取消激活 → 退订计数归零 → 保留缓存
```

实现路线（本轮都要做完）：

- 共享规则 + `fixtures/content-runtime-*.json`；
- C++ 参考实现（`ContentRuntime`）：不依赖线程与 IO，注入取值、发送、渲染管线、时钟；
  agentxx 直接用它；
- musicxx 继续用 Dart 实现，跑同一份用例对行为。

### 3.6 插槽模型

`pluginxx::host::UiSlotKind` 已经有七种形态，但"能不能嵌套、只画一份"的语义写在
musicxx 的 `ContentHub` 里。**加函数，不加字段**：
`uiSlotNestable(kind)`（只有 `insert` / `replace` 可嵌套）、
`uiSlotSingle(kind)`（`replace` / `selectable` / `pageBackground` 只画一份）。
这样 musicxx 现有的 `kKnownUiSlots` 表不用改，行为不变。

agentxx 的四种界面入口不是插槽，是宿主内部的更新通道；要统一的是它们背后的
"内容 + 输入 + 引用 + 版本"这套数据与规则。

### 3.7 能力段

```jsonc
{
  "apiVersion": 6, "kind": "tui", "client": "tui",
  "blocks": [...], "controls": [...], "cell": {...}, "gap": 12,
  "percent": true, "aspect": true,
  "values": {"var": true, "bind": true, "expressions": false, "interpolation": true, "kinds": []},
  "slots":  {"kinds": [], "args": false, "fallback": false, "declare": true, "maxNesting": 0},
  "limits": {...}
}
```

- `values` 拆成 `var` / `bind` / `interpolation` / `expressions` 四个明确字段；
  旧的 `bind`（顶层）与 `values.bindings` 保留为"两者之一可用"的粗粒度字段，
  写时都写、读时细分优先。
- `slots` 沿用 musicxx 已有的结构；agentxx 补齐后不再手拼 JSON。
- `kind`（`tui` / `gui`）保留，文档里叫"客户端类型"；新增 `client` 字段留给具体客户端名
  （可选，GUI 用得上）。

### 3.8 动画与每帧值（agentxx GUI 的必须项）

#### 3.8.1 两个求值时机

| 时机 | 写法 | 结果写到哪 | 谁触发 |
|---|---|---|---|
| 构建期 | 字面量 / `var` / `$bind` / 插值 | 模型字段（`resolve` 写回） | 变量变化、内容生成 |
| 每帧 | `{"kind": …}` 节点 | **不写回模型**；渲染时按当前帧取值 | 客户端的帧计时器 / vsync |

两条互不调用：构建期不解析节点内部，每帧求值不改结构、不触发内容重生成。
同一属性写了两种时节点优先并记一条警告。

#### 3.8.2 模型怎么携带节点

给 `Item` 追加 `nodes`（`std::vector<AttrNode>`，`AttrNode{attr, nodeJson}`），与 `binds` 平行：

- `parse` 在值位置遇到带 `kind` 的对象 → 记进 `nodes`，字段保持声明的字面量 / 默认值；
- `dump` 原样写回，往返不丢；
- `resolve` 不处理 `nodes`，只把它原样带到求值结果里；
- 渲染层按 `attr` 问值运行时"这一帧是多少"，拿不到就用字段值；
- `hasPerFrameValues(item)` 供客户端决定要不要起帧计时器。

不做成每个字段一个 `xxxExprJson`（`Item` 已经约 14 KB，逐个加字段体积翻倍）；
也不并进 `AttrBind`（`$bind` 算一次写回、节点每帧算不写回，`follow` 语义会打架）。

第一版支持每帧值的字段（属性名就是 schema 字段名）：

| 块 | 字段 | 用途 |
|---|---|---|
| `Progress` | `value` | 进度跟着播放位置 / 加载比例走 |
| `Text` | `text`、`color` | 格式化的数字、颜色呼吸 |
| 任意块 | `visible` | 淡入淡出前的显隐 |
| `SizedBox` / `Image` / `Icon` / `Button` | `width` / `height` / `size` | 尺寸随值变化 |
| `Row` / `Column` / `Gap` | `gap` | 间距随值变化 |
| `Image` | `opacity` / `blur` | GUI 专用 |
| `Sparkline` | `data` | 不做：每帧换一组点是整块重建，交给插件重生成 |

列表项 / 表格 / 键值对按同一形状补 `nodes`（后续轮次）。

#### 3.8.3 节点集（与 musicxx 对齐）

第一版实现同一套名字与参数：`const` / `source` / `tween` / `lfo` / `smooth` /
`add` / `mul` / `min` / `max` / `mix` / `clamp` / `remap` / `format` / `concat` /
`cmp` / `logicAnd` / `logicOr` / `logicNot` / `select`（19 个）。
先做齐这 19 个，还是先做 8 个（`const` / `source` / `smooth` / `tween` / `lfo` /
`mix` / `format` / `select`）待确认，见 §9。

- 值只有两类：`vec4`（数字 / 颜色 / 向量）与文本；开关用 `vec4` 的 0/1；
- `unit`（`u` / `percent`）只在尺寸位置有意义；
- `source` 的 `scope` 支持 `local` / `auto`，解析顺序与 musicxx 一致；
- 上限：节点数、嵌套深度、每帧求值次数，沿用 musicxx 的 `UiValueLimits` 风格，
  C++ 侧与 `kExprMaxNodes` / `kExprMaxDepth` 同一套写法。

#### 3.8.4 状态与生命周期

- 状态在**客户端**：`smooth` 的上一次输出、`tween` 的起始时刻属于某一个界面的某一次版本。
- 键：`(surface, 归属 id, rev, 遍历路径, 属性名)`；遍历路径由渲染层遍历时给出
  （库不要求每块都有 `id`）。
- 内容重新生成（`rev` 变大）→ 丢弃该内容的全部节点状态；
  `smooth` 从 0 起、`tween` 重新计时（与 musicxx 的 `resetState()` 同一语义）。
- 弹窗关闭 / 装饰撤销 / 插件卸载 / 界面重建 → 丢弃对应状态。
- 同一份内容同时显示在两处 → 各自一份状态（按归属 id 区分）。
- `timeSec` 用单调时钟；"减少动态效果"打开时 `timeSec` 不推进、`dt = 0`，
  节点仍算出静态值（与 musicxx 的 `animate:false` 一致）。
- `dt` 要钳制（首帧、从后台恢复、长时间不可见），避免一步跳完。

#### 3.8.5 帧驱动与降级

- 客户端只有一个帧计时器：TUI 复用现有 90 毫秒重绘定时器
  （`hasUiAnimation() || hasPerFrameValues(可见块)`），GUI 跟随渲染帧
  （Flutter 用 vsync / `AnimatedBuilder`，C++ 客户端用自己的帧回调）。
- 只求值屏幕上可见的块；每帧每个节点最多算一次；结果与上一帧相同就不重画
  （TUI 比文本，GUI 比数值）。
- 能力段：`values.expressions` 为假 → 不求值，用字段默认值，每份内容记一条日志；
  `values.kinds` 为空表示"全部支持"，非空表示只支持列出的。
- TUI 第一版报 `expressions: false`；后续可以只开无状态节点（`const` / `source`）与 `smooth`；
  GUI 全开。
- 插件按能力选写法：不支持表达式时用变量 + 生成，支持时用节点。

#### 3.8.6 与现有机制的关系

- `Spinner` / `Collapse.loading` 保持"客户端自己推进"的现状，不改成节点；
- 过渡块（淡入淡出、尺寸、缩放、旋转、滑动）是**客户端专属块**：
  musicxx 有，agentxx GUI 需要时加 `agentxx.*` 命名空间的块，不放进共享库；
  它们的参数可以用节点；
- 每帧值不触发内容重生成，也不触发绑定重算；
- 工具装饰 / 工具行同样可以写节点（走同一套运行时），后续轮次打开。

#### 3.8.7 成本与保护

- 只算可见项、只算一次、结果相同不重画，是三层保护；
- 节点解析结果按 `(surface, rev)` 缓存，不要每帧重新解析 JSON；
- 变量读取走登记表当前值，不额外订阅，也不因为每帧读一次而产生订阅开销；
- 帧率由客户端决定（TUI 90 毫秒，GUI 跟随显示器），插件不按帧推内容。

### 3.9 例子：同一份界面的三种写法

musicxx 现在：

```jsonc
{"blocks": [
  {"kind": "Text", "text": {"var": "musicxx.song.name"}},
  {"kind": "Text", "text": "第 {musicxx.playlist.index} 首"},
  {"kind": "Text", "visible": {"kind": "select", "cond": {"kind": "cmp",
    "a": {"kind": "source", "name": "musicxx.player.playing"}, "b": 1, "op": "eq"},
    "then": true, "else": false}}
]}
```

agentxx 现在：

```jsonc
{"broadcasts": {"song": "plugin.demo.song", "playing": "plugin.demo.playing"},
 "blocks": [
  {"kind": "Text", "text": {"$bind": "song.name"}},
  {"kind": "Text", "visible": {"$bind": "playing"}}
]}
```

统一后（两边都能解析）：

```jsonc
{"broadcasts": {"song": "plugin.demo.song", "playing": "plugin.demo.playing"},
 "blocks": [
  {"kind": "Text", "text": {"var": "song.name"}},      // 短名先查表
  {"kind": "Text", "text": "第 {song.index} 首"},       // 插值
  {"kind": "Text", "visible": {"$bind": "!playing"}},   // 构建期派生
  {"kind": "Progress", "value": {"kind": "smooth",      // 每帧
    "of": {"kind": "source", "name": "song.position"}}}
]}
```

---

## 4. 下沉清单

判断标准：只放"纯数据、纯函数、不碰线程与渲染"的部分；宿主自己决定线程、传输、
渲染与业务插槽。**每一行都标注对 musicxx 的影响**。

### 4.1 下沉

| 内容 | 放在哪 | 对 musicxx 的影响 |
|---|---|---|
| 词汇表与字段合并（`broadcasts` / `inputs` / `args` / `rev` / `depict` → `subtitle`…） | `cxx_pluginxx_ui` 的模型与 `cxx_pluginxx` 的表结构 | 只加字段与读别名 |
| 能力段的 `values` / `slots` 结构 | `cxx_pluginxx_ui/include/pluginxx/ui/capabilities.h` | 只加字段；旧粗粒度字段保留 |
| 值来源解析：`var` / 插值 / 表达式 | `include/pluginxx/ui/value.h` + `parse.cpp` | 只加分支；旧输入输出逐字节一致 |
| 输入与引用：`collectValueRefs()` → `inputs` / `refs.all` / `refs.live` | `include/pluginxx/ui/deps.h`（或 `resolve.h`） | 只加函数；自动收集默认关 |
| 作用域模型 | `include/pluginxx/ui/scope.h` | 只加类型；musicxx 的 `SlotScope` 不动 |
| 取值接口 | 同上 | 只加接口 |
| 每帧值：`AttrNode` + 节点解析 / 求值 / `hasPerFrameValues` | `include/pluginxx/ui/value_node.h` + `src/value_node.cpp` | 只加；Dart 侧已有实现，补同一份用例 |
| 内容运行时（`ContentRuntime`） | `include/pluginxx/ui/runtime.h` + `src/runtime.cpp` | 只加；musicxx 继续用自己的 Dart 实现，跑同一份用例 |
| 渲染管线接口（`ContentPipeline` 的 C++ 版） | 同上 | 只加 |
| 插槽语义函数 | `cxx_pluginxx/include/pluginxx/host/ui_slots.h` | 只加两个纯函数 |
| 定义生成器（变量 / 插槽 / kit → C++/Dart/JS + 文档） | `cxx_pluginxx_ui/tools/` | 只加；musicxx 现有生成物与脚本不动，逐步切 |
| 共享用例 | `cxx_pluginxx_ui/fixtures/` | 只加；musicxx 测试增加读取分支 |

### 4.2 留在各项目

- 界面入口集合与更新方式（agentxx 的四种 `surface`，musicxx 的插槽清单）；
- 渲染、帧调度、滚动与表单状态；
- musicxx 的着色器、过渡块与它的 kit 组合；agentxx 的工具行 / 思考块 / 差异块；
- 能力调用与工具调用通道；
- 广播的发布权限策略（声明模型已共享，谁能发由各宿主决定）。

---

## 5. 互相借鉴清单

### 5.1 agentxx 借鉴 musicxx

| 机制 | 借鉴程度 | 理由 |
|---|---|---|
| 每帧值（节点表 + 状态 + `resetState` 时机） | **必做** | GUI 必须有动画；共用节点，插件写一次两端都能用 |
| 作用域链（args / data / parent / depth / ancestors） | 直接做 | 一层 `local` 不够，UISlot 落地就要用 |
| 内容运行时（激活 / `onlyIds` / `rev` / 记忆化 / 嵌套保护） | 做 | 现在每次命中都重算全部内容，内容多了会浪费 |
| `{"var": id}` 与字符串插值 | 做 | 取一个值不必写表达式；也是表达式失败时的退路 |
| 插槽形态与注册期字段（`title` / `depict` / `routes`） | 部分做 | 只在 UISlot 与面板候选列表落地时需要 |
| `missing` 日志 | 做 | 现在引用错名字只有 `null`，插件无从排查 |
| 订阅限频 | 按需 | 高频变量驱动界面时再开 |
| `ContentPipeline` 接口 | 做 | 让运行时可以用测试替身，也方便统计 |

### 5.2 musicxx 借鉴 agentxx

| 机制 | 借鉴程度 | 理由 |
|---|---|---|
| `$bind` 构建期表达式 | 做（默认不启用，按 `values.bind` 判断） | 派生值不用写每帧节点 |
| `follow` 概念 | 做（默认 `true`，旧行为不变） | 现在任何 `deps` 变化都重生成，粒度太粗 |
| `broadcasts` 短名表 | 做（可选） | 长 id 少写几遍；与 `inputs` 解耦 |
| 快照类更新的"结果不变不通知" | 做（内部实现） | 浮层 / 页面内容同样适用 |
| `refs.all` / `refs.live` 拆分 | 部分做 | 进程内不需要跨端代理，但"值要用"和"要触发重画"可以分开 |

### 5.3 不借鉴

- 把每帧值表达式当作构建期绑定用（两套时机不能混）；
- 把 `scope` 做成唯一取值方式而不留 `broadcasts` 短名；
- 用一个包里统一两边的界面入口与渲染；
- 为了统一而给 `Item` 加一批标量字段（用 `binds` / `nodes` 这类平行向量）。

---

## 6. 兼容边界

### 6.1 兼容面（musicxx）

| 面 | 具体对象 | 规则 |
|---|---|---|
| Dart 包公开 API | `parseDocument` / `adaptDocument` / `bindVariables` / `bindText` / `ContentHub` / `SlotScope` / `ContentPipeline` / `VariableReader` / `PluginCapabilities` / `installClientDefinition` / `parseUiArgsTable` / `UiValue*` | 不删不改签名；新增用可选命名参数与默认值；`bindVariables` 对不含 `$bind` 的文档输出逐字节一致 |
| C++ 头（描述层） | `pluginxx::ui`：`Document` / `Item` / `AttrBind` / `Capabilities` / `parse*` / `resolve*` / `build::*` / `kit*` | 只追加字段（尾部）与函数；成员顺序不动；`Item` 体积变化需要重编插件（已有规则） |
| C++ 头（宿主） | `pluginxx::host`：`ui_content.h` / `ui_slots.h` / `broadcast_registry.h` | 只追加；`deps_json` 形状不变；`UiSlotDecl` 新字段必须在尾部且默认值等于旧行为（本次选择不加字段，只加纯函数） |
| 插件面 JSON | `deps`（旧）/ `inputs`（新）、`type`（旧）/ `slot`（新）、`depict`（旧）/ `subtitle`（新）、`routes`、`title`、`order`、`minIntervalMs`、`rev` | 读旧写新；旧语义不变 |
| 事件载荷 | `musicxx.ui.contents` / 广播事件 / 订阅数回调 | 只增键；`shortId` 与 `short` 长期并存（两个都写） |
| JS kit | `musicxx_ui_kit.js` 现有函数签名与生成结果 | 只增函数；`kitVersion` +1 |
| 能力段 | `PluginCapabilities` / `values` / `slots` | 只增字段；`bindings` 继续按旧含义写 |
| 值语义 | `var` 缺值删键或取 `default`；插值缺值空串；`missing` 去重；值节点 `vec4`/文本与 `unit`；`smooth`/`tween` 状态重置点；作用域链顺序；插槽取舍规则 | 一条都不能变；用升级前的输出做黄金对比 |

### 6.2 旧名 → 新名（读别名 + 双写期）

| 旧名 | 新名 | 位置 | 写法 |
|---|---|---|---|
| `deps` / `deps_json` | `inputs` | JSON / C ABI | JSON 双写；C 字段名不动，C++/Dart 层与文档叫 `inputs` |
| `type`（声明项） | `slot` | JSON / C ABI | JSON 双写，读 `slot` 优先；C 结构字段保持 `type`（追加字段会触发 `struct_size` 校验，旧插件会被拒） |
| `displayName`（装饰） | `title` | agentxx 装饰载荷 | agentxx 内部，直接改 |
| `depict` | `subtitle` | 注册 JSON / C ABI | 双写一轮（都是"一句话说明"） |
| `shortId` | `short` | 事件 / 快照 | 长期双写（旧客户端可能读），读 `short` 优先 |
| `generation` | `rev` | agentxx 工具行缓存 | agentxx 内部，直接删 |
| `$bind.fallback` | `$bind.default` | 文档 JSON | 读 `default` 优先；写出只写 `default` |
| `extra_json` | `options_json` | C ABI | 已改；文档统一叫 `options`，C 字段保留 |
| `local` / `local.tool` | `scope:agentxx.*` / `args.tool` | agentxx 文档 | agentxx 直接切，不留 |
| `AgentxxOverlaySpec.type` | `kind` | agentxx C ABI | agentxx 直接改 |

### 6.3 三种改动做法

| 做法 | 适用 | 例子 |
|---|---|---|
| 只加 | 新能力、新字段、新函数，旧输入行为不变 | `values.var` / `values.bind`；`ValueSource` 分支；`collectValueRefs`；`AttrNode` |
| 加开关，默认关 | 会改变旧文档处理结果的能力 | 自动引用收集 `autoRefs`；Dart 侧 `$bind` 只在文档出现 `$bind` 时生效 |
| 不允许 | 改旧语义、删旧字段、改 JSON 形状 | 把 `deps` 换成 `inputs` 后不再读 `deps`；改 `deps_json` 形状；改值节点参数含义 |

### 6.4 版本组合

| 场景 | 会发生什么 | 需要什么 |
|---|---|---|
| 旧插件 + 新共享库（musicxx） | 文档里只有 `var` / 插值 / 值节点 → 模型与求值结果必须一致 | 黄金对比（升级前存输出） |
| 旧客户端 + 新插件 | 插件写 `$bind` → 旧客户端不求值，属性用默认值；不崩 | 插件先读 `values.bind` |
| 旧客户端 + 新能力段 | 多了 `values.var` / `values.bind` → 旧代码忽略，`bindings` 仍在 | 写能力段时旧字段保留 |
| 新客户端 + 旧插件 | 旧写法全部支持，行为不变 | 解析顺序（`kind` 先于 `$bind`） |

### 6.5 musicxx 升级子模块时的检查清单

1. 拉共享库新提交，重建 Dart 包与原生库；先跑升级前的黄金用例，对比
   `bindVariables` / `parseDocument` / `adaptDocument` / `capabilitiesToJson` 的输出。
2. 查第三方原生插件是否用了 `Document` / `AttrBind` / `BindEnv` / `build::bind`：
   仓库内没有；`Document::broadcasts` 不变，不需要访问器。
3. 确认 `PluginxxUiContentSpec.deps_json`、`UiSlotDecl`、`UiSlotCatalog` 的调用不用改。
4. 跑 `flutter test`、`content_hub_test.dart`（含共享用例）、原生测试与示例插件。
5. 共享 `CHANGELOG.md` 写清"新增了哪些字段 / 函数、旧行为不变"。

---

## 7. 实施轮次

一个任务，十轮；每轮结束两个仓库都能编译、测试通过，musicxx 行为不变。
轮次之间不按发布版本切分，按"概念区域"切分，便于逐块验证。
逐轮的改动文件、函数与测试见 `plan.md` §5；这里只记退出标准。

### 轮次 0：基线

- musicxx 升两个子模块到 `7c84022` / `ac04757`；
- 升级前的输出存成黄金文件（`bindVariables` / `parseDocument` / `adaptDocument` /
  `capabilitiesToJson` / `ContentHub` 关键状态）；
- 共享库补词汇表文档；`broadcasts` 保持原名，不加 `vars()` 访问器。
- 退出标准：musicxx 测试全绿；黄金文件可在后续轮次逐字节对比。

### 轮次 1：词汇与别名读取层

- 词汇表写进共享文档与头文件注释；`depict` / `subtitle`、`slot` / `type`、
  `inputs` / `deps`、`short` / `shortId` 双写读取；
- agentxx：`AgentxxOverlaySpec.type` → `kind`；`DecorSpec.displayName` → `title`（内部直接改）；
  文档词表统一；
- musicxx：声明项读 `slot` 优先 `type`；内容快照同时写新旧名；
- 退出标准：代码与文档只用新词；旧名只出现在解析入口与别名表。

### 轮次 2：值来源与能力段

- 共享库：`ValueSource` 解析（`var` / 插值 / `$bind`，`kind` 优先判定）；
  `Capabilities` 补 `values`（`var` / `bind` / `interpolation` / `expressions` / `kinds`）
  与 `slots`，旧的 `bind` / `bindings` 保留为粗粒度字段；
- agentxx：删掉 TUI 手拼的 `values` / `slots`；插件可开始写 `var` 与插值；
- musicxx：`PluginCapabilities` 补 `var` / `bind`（默认值让旧行为不变）；
  Dart 侧 `$bind` 求值（只在文档出现 `$bind` 时生效）。
- 退出标准：五种写法两端都能解析；黄金文件逐字节一致。

### 轮次 3：单取值来源（内置变量改广播）

- 共享库：`pushOnSubscribe` 在生成器里按 `cache` 派生（`BroadcastDecl` 字段仍显式写，
  不动 ABI）；`coalesce` 保持显式（聚合快照允许合并，细粒度值不允许）；
- musicxx：`tools/ui_variables.def.json` 加广播声明；`gen_contract.dart` 生成广播 id；
  `MusicxxUiVariableSources_c` 只负责按变化发布；`MusicxxUiVariableReader_c` 读广播；
  启动时声明全部变量广播；删按组订阅（`groupOf` / `_bindGroup` / `_watchers`）；
- agentxx：`agentxx.*` 变量补成广播（`agentxx_broadcast_ids.h` 与发布点）。
- 退出标准：两个仓库的全局取值都只走广播；musicxx 的变量读值对比不变。

### 轮次 4：输入与引用

- 共享库：`collectValueRefs()` 产出 `inputs` / `refs.all` / `refs.live`；
  agentxx 的 `collectBindTopics` 变成薄封装；
- agentxx：`ContentSpec.broadcasts` → `inputs`；内容状态按三分；漏写名字记 `missing`；
- musicxx：`deps` → `inputs`（读旧）；`autoRefs` 默认 false；`seq` 已只在注册表内部，不动。
- 退出标准：漏写 `inputs` 也能重算（不重生成）；旧插件行为不变。

### 轮次 5：参数、数据与作用域

- 共享库：作用域链（`args` / `data` / `parent` / `depth` / `ancestors` / `onlyIds`）；
- agentxx：`local` → `scope:agentxx.*`（不留别名），`local.tool` → `args.tool`；
  四种界面按新结构填作用域；
- musicxx：`SlotScope` 与共享作用域模型对齐（语义不变），`args` 的三种来源统一写法。
- 退出标准：agentxx 文档里不再出现 `local`；musicxx 行为不变。

### 轮次 6：每帧值与动画（GUI 前置）

- 共享库：`AttrNode` + `nodes` 的 parse/dump + 节点解析与求值 + `hasPerFrameValues`；
  节点表按 §3.8.3 实现（数量见 §9 第 3 条），参数与语义与 `value_runtime.dart` 一致；
  `fixtures/value-nodes/*.json`（含 `smooth` / `tween` / `lfo` 的时间序列断言）；
- agentxx：客户端值运行时（解析缓存、状态表、帧驱动）；TUI 报 `expressions: false`，
  GUI 全开；`hasUiAnimation()` 扩展为同时看动画块与每帧节点；
- musicxx：不改实现，只加"读同一份 fixtures"的对照测试。
- 退出标准：同一份节点 JSON 在两端算出同一串值。

### 轮次 7：内容运行时

- 共享库：`ContentRuntime`（C++，注入取值 / 发送 / 渲染管线 / 时钟）+ 规则文档 +
  `fixtures/content-runtime-*.json`；
- agentxx：内容部分改用 `ContentRuntime`，补齐记忆化、`rev`、`onlyIds`、嵌套与循环保护；
- musicxx：`ContentHub` 不动实现，跑同一份用例。
- 退出标准：两个实现同一份用例结果一致；agentxx 内容数多时不再全量重算。

### 轮次 8：版本与序号

- agentxx：弹窗、装饰、工具行补 `rev`；工具行 `generation` 合并进 `rev`；
  `seq` 只在注册表内部；接口 `version` 与 `apiVersion` 分开写清；
- 共享库：`rev` 的语义写进文档（单调递增、晚到丢弃、相同不通知）；
- musicxx：`shortId` 与 `short` 长期双写（旧客户端可能读），新代码只读 `short`。
- 退出标准：一个"版本"只表示一件事。

### 轮次 9：文档、kit、示例与清理

- 共享 `docs/ui-schema.md`：值位置五种写法、每帧值一节、词汇表、旧名表；
- kit：`varValue` / `textVar` / `bind` / `node` 辅助（只加）；两边 kit 定义去掉重复组件；
- 示例：agentxx 的 example 插件演示五种写法；musicxx 的示例插件演示 `$bind` 与节点；
- 清理：删 agentxx 自己的旧名（`local`、`$bind.fallback`、`generation`）；
  musicxx 只保留给第三方插件读的别名。
- 退出标准：文档只出现词汇表里的词；旧名只出现在 §6.2 的别名表里。

---

## 8. 风险

- **双实现漂移**：Dart 侧的 `ContentHub` 与 C++ 侧的 `ContentRuntime` 不可能合成一份，
  唯一可靠的办法是共享用例（fixtures），两边测试都跑它。
- **每帧值的状态泄漏**：状态按 `(surface, 归属 id, rev, 路径, 属性)` 存，
  任何一处清理漏掉都会让 `smooth` 带着上一份内容的值起步；清理点与内容撤销 / 弹窗关闭 /
  插件卸载写在同一张清单里。
- **`Item` 体积**：约 14 KB，新增能力不要加标量字段；绑定与节点都用平行向量。
- **别名期**：`deps` / `type` / `depict` / `shortId` 在 musicxx 侧要长期双写；
  别为了"干净"提前删，删之前先确认第三方插件与旧客户端不再读。
  `broadcasts` 这个名字不再改，避免同一字段第三次改名。
- **插值与 `TextValue.args` 冲突**：必须沿用 `keepUnknown` 规则，
  否则插件原有 `{n}` 占位会被当成缺变量换成空串。
- **高频值 × 求值成本**：订阅限频、只算可见项、结果不变不重画要一起用。
- **子模块版本**：两边升级节奏不同，共享库新增字段只增不改，删字段要换版本。
- **能力段同名字段含义不同**：`values.bindings` 在 C++ 指 `$bind`、在 Dart 指 `{"var":…}`；
  在拆成 `var` / `bind` 并把旧字段保留为粗粒度之前，读的一方不能假设它表示哪一种。
- **动画与终端**：TUI 关掉 `expressions` 时，插件写法要能退回"变量 + 生成"，
  文档与示例要把两种写法都给出来。
- **轮次跨度大**：十轮里前后依赖多（值来源 → 输入引用 → 作用域 → 动画 → 运行时）。
  每轮结束必须能编译、能跑测试，禁止"改一半等下一轮"。

---

## 9. 待确认的选项

1. 内置变量改广播后，聚合广播（`musicxx.state.song` 等）是否保持不动，
   只把细粒度变量补成广播？（建议保留：插件已在订阅聚合广播）
2. `depict` 合并为 `subtitle` 是否接受双写一轮？
3. 每帧值节点第一版就做齐 19 个，还是先做 8 个
   （`const` / `source` / `smooth` / `tween` / `lfo` / `mix` / `format` / `select`）？
4. TUI 是否也支持无状态节点（`const` / `source`），还是第一版全报 `expressions: false`？
5. 内容运行时是否按轮次 7 直接落 C++ 参考实现（agentxx 用），musicxx 继续用 Dart？
6. agentxx GUI 的组件清单是否现在一并定下来，好让 `values` / `slots` 字段一次定完？

## 10. 结论

- 两边的差别不是"同一套模型的两个实现"，而是**同一份组件模型上的两种取值写法、
  两套运行时、两套词汇**。这次既统一写法，也**合并重复概念**。
- 词汇表是这次的核心产出：`slot` / `slotKind` / `content` / `surface` / `broadcast` /
  `broadcasts` / `inputs` / `refs` / `args` / `values` / `data` / `default` / `fallback` /
  `rev` / `version` / `options`，一个词一个意思（`seq` 只在注册表内部）。
- 合并清单里最值得做的几条：`deps` → `inputs`、`type` → `slot`、
  `displayName` → `title`、`depict` → `subtitle`、`local` → `scope:agentxx.*`、
  `generation` → `rev`、`$bind.fallback` → `default`；`broadcasts` 与 `data` 不改名。
- 取值只剩一个来源：全局值都是广播（musicxx 的内置变量本次补成广播），
  局部值是作用域；`UiVariableReader` 与 `VariableReader` 合为一套读法。
- 兼容靠"读旧写新 + 跨边界双写"：musicxx 的旧 JSON、旧事件载荷、旧 Dart/C++ API
  都还能用；agentxx 直接切，不留旧名。
- 实施按十个轮次推进，顺序是：基线 → 词汇 → 值来源/能力段 → 变量改广播 →
  输入与引用 → 参数与作用域 → 每帧值 → 内容运行时 → 版本 → 文档与清理。
