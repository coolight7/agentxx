# 计划：插件界面绑定广播与就地更新

## 1. 背景

插件界面有两种写法：注册内容（`register_ui_content`，用于状态栏 / 面板 / Info 段落 /
工具行插槽）与一次性 payload（`open_overlay`、`update_tool_decor`、工具行渲染结果）。
前者早就能绑定广播并原地重画，后者完全是快照：广播值变了界面不会知道。

具体现象（momoxx 插件，2026-12 排查）：侧边栏面板的音量数字跟着设备推送每秒自己变，
而 `[控制]` 弹窗里的音量必须靠插件"整份关掉再重开"才能显示新值。每重开一次，弹窗里的
按钮控件全部重建一次，视觉上闪一下；点击落在关/开之间还会丢掉，用户得再点一次。
插件能做的只有加节流少重开几次，闪烁消不掉。

不做的代价：

- 每个要显示可变数据的插件都得自己实现节流 + 关掉重开，闪烁与丢点击无法根治；
- 插件为了刷新只能整份重发界面 JSON，白费 CPU 与跨端带宽；
- 同一个插件的两处界面表现不一致，排查时容易误判成插件的问题。

这次和前一批破坏性改动在同一发布批次里（最小兼容版本已抬高、尚未发布），因此本次按
破坏性重构实施：**不抬版本、不留旧写法兼容**，仓库内受影响的插件、测试、文档一起改。

## 2. 目标

1. 所有插件界面（内容 / overlay / 工具装饰 / 工具行）共用同一套声明式更新：
   属性绑定广播，值变化时就地更新，不重开、不重发整份 JSON。
2. 数据来源只有一个概念：**广播**。内置数据源（客户端状态、区域尺寸、工具调用数据）
   改成广播或 `local`，删掉"变量 / 数据源 / 频道"这层额外概念。
3. 客户端与 agent 端发布的广播都能进绑定：client 端包括内置数据与插件广播；
   agent 端包括 `plugin.*`、`agentxx.agent.host.*`，以及界面用到时**按需代理**的
   其余 agent 广播（§3.1、§5.12）。
4. 每条绑定可以声明"不随某条广播更新"（默认随，`follow: false` 关闭），
   用来省掉不必要的重算与重画；它不冻结取值，别处触发重算时照样读当前值（§3.4）。
5. 绑定在嵌套容器里同样生效（列表项自定义内容、列表头尾、工具栏、插槽回退块、
   客户端专属块的块字段）；列表项、表格、键值对这类结构里的值位置同样可绑定。
6. 插件要记的名字只有五个：`broadcasts`、`$bind`、`local`、`data`、`options_json`
   （§3.0）。旧名字（`vars`、`deps`、`src`、`payload`、`args`、`extra_json`）在
   agentxx 的插件面合并或删除；共享库为已发布的消费者保留 `src` / `vars` 的解析
   （deprecated，§7、§13）。

范围（本次改动的代码族）：

- `agent/third_party/cxx_pluginxx_ui/`：绑定模型、解析、求值、依赖收集、测试。
- `agent/third_party/cxx_pluginxx/`：`BroadcastRegistry` 的声明回调（按需代理用）。
- `agent/lib/src/plugin/`、`agent/lib/include/agentxx/plugin/`：广播声明与发布、
  内容 / overlay / 装饰 / 工具行的更新路径、适配器接口、SDK 头。
- `agent/lib/include/agentxx/agent/io/wire_protocol.h`、
  `agent/lib/src/agent/io/session_server_agent_io.cpp`：按需代理的 wire 消息与端点登记。
- `agent/client/`：TUI 适配器、弹窗就地更新、区域尺寸上报、`options_json` 改名。
- `agent/schema/ids.def.json` 与生成物 `agentxx_broadcast_ids.h`。
- `agent/plugins/`：受影响的示例与内置插件（chatbot / ggml / example 等）。
- `agent/test/`：`client_plugins` / `tui_surface` / `tui_form` 等模块。
- `docs/zh-cn/design/`（ui-layer / plugins / events / ffi）与英文对应章节。

不在范围（见 §10）：MERMAID / TEXT / DIFF 三种文本型 overlay 的绑定、控件值写回、
每帧求值、UISlot 嵌套渲染、agent 端广播的全量跨端转发（改为按需代理，§5.12）。

## 3. 重构后的模型

### 3.0 只有五个名字

| 名字 | 出现位置 | 一句话 |
|---|---|---|
| `broadcasts` | 内容注册；文档顶层 | 这份界面读哪些广播：`{名字: 广播 id}` |
| `$bind` | 块的属性值 | 这个属性由表达式算：`{expr, fallback, follow}` |
| `local` | 表达式作用域 | 主程序填的这份界面的信息（`surface` / `plugin` / `id` / `slot` / `title` / `order` / `part` / `data` / `tool`） |
| `data` | overlay / 装饰载荷顶层；内容生成结果；求值时落在 `local.data` | 插件给这份界面的数据（常量，不随广播变） |
| `options_json` | 界面规格（目前只有 `AgentxxOverlaySpec`） | 界面外观选项；目前只有弹窗用到（尺寸 / 底栏 / 滚动 / 叠放） |

合并与删除（旧 → 新）：

| 旧 | 处理 |
|---|---|
| `vars` | 改名 `broadcasts`；注册与文档里用同一个键名（共享库仍接受 `vars` 并告警） |
| `deps` | 插件面并入 `broadcasts`；C ABI 的 `deps_json` **不改名**（共享框架字段，musicxx 在用） |
| `$bind.src` 与表达式里的 `payload` | agentxx 不再写（共享库仍解析，deprecated）；广播一律先在表里起名，不再有内联来源 |
| overlay 的 `args` | 并入 `data`（求值时在 `local.data`） |
| `extra_json` | 改名 `options_json`（通用界面选项，目前只有弹窗用） |
| 表项上的 `follow` | 删除；`follow` 只写在 `$bind` 里 |

这样"读广播"只有一张表，"界面自己的数据"只有一个 `data`，"表达式能用的名字"只有
两个来源（`broadcasts` 的名字 + `local`）。

共享边界：`cxx_pluginxx` 的 `PluginxxUiContentSpec.deps_json` 保留原名与原形状
（JSON 数组，广播 / 变量 id）。musicxx 的 C++ 宿主直接读写它，且那边的 `deps` 还包含
主程序变量与 `scope:` 变量，不是纯广播（见 §13）。agentxx 的 client kit 在插件面提供
`broadcasts`（名字 → 广播 id），注册时只把 id 写进 `deps_json`，生成结果再把
`broadcasts` 注进文档；生成上下文在 kit 里从 id 键换成名字键。

内容还要记住一点：`broadcasts` 这个名字会出现在两个地方，职责不同——注册时那张是
**生成输入**（变化 → 重新生成），文档里那张是**绑定用名字**（变化只触发重算与重画，
同名以文档为准）。没有生成函数的内容只有文档里那一张表。这样高频值可以放在文档表里，
用 `$bind.follow` 控制是否重画，不会让插件反复生成。

### 3.0.1 为下一步与 musicxx 统一留的余地

- `$bind` 只做**构建期**求值；每帧动画走下一任务的 `ValueRuntime`（参考 musicxx 的
  `value_runtime.dart`），两套不混。管理器不存每帧状态，帧由客户端驱动。
- `local` 现在以 JSON 对象出现在表达式里，但实现上是一层 `UiScope`；下一任务可以映射成
  `scope:agentxx.*` 变量（映射表见 §13.6），surface 与 watch 逻辑不用改。
- `broadcasts` 只是 `$bind` 的名字别名；下一任务接 `{"var": "完整 id"}` 时，全名直接可用，
  别名表继续服务表达式。
- 共享库保留 `src` / `vars` 的解析（标记 deprecated，agentxx 不写也不用），
  避免已发布的 musicxx 因升级子模块而编译不过（§7、§13）。

### 3.1 广播是唯一的数据来源

一条广播 = 名字 + JSON 载荷 + 缓存策略（`latest` / `none`）+ 发布方 + 订阅方。
它已经在 `pluginxx::host::BroadcastRegistry` 里实现，本次只做两件事：

1. 把内置数据源改成真正的广播（§5.2 的清单），删掉"由主程序现算变量"这条额外取值路径；
2. 绑定的取值只从广播登记表读（`BroadcastRegistry::read()`），不再维护第二份值缓存。

约定：

- 只有 `cache: latest` 的广播有"当前值"，绑定只能读这类广播；事件类（`cache: none`）
  只能订阅，绑定读到的是 `null`（文档写清，不额外报错）。
- 两端的广播都可用：
  - agent 端 → client：`plugin.<插件名>.*` 与 `agentxx.agent.host.*` 照旧由端点用前缀
    订阅转发（`session_server_agent_io.cpp` 的两个 `listenPrefix`），client 收到后写进
    本端登记表，绑定可读；其余 agent 广播（包括其他 `agentxx.agent.*`）按需代理：
    界面绑定了某个名字、本端又没有它的当前值时，由客户端 io 向 agent 端点登记
    （watch），端点读当前值发回，之后按订阅推送（§5.12）。`scope: system` 的
    调试 / 自省广播不代理。watch 集合是界面用到的全部名字（all），不是 live 集合；
  - client → agent：client 插件经 `send_plugin_data` 发 `agentxx.client.plugin.*`，
    服务端原样发到 agent 总线，agent 侧插件按名订阅；
  - client 端插件自己发布的广播与 client 主程序的广播都在同一张登记表里，绑定可读。
- 生成函数拿到的上下文 = `{broadcasts 里的名字: 当前值, "local": {...}}`。
- 频道这个词在界面路径的代码与文档里统一成"广播"。

### 3.2 `local` 与 `data`

`local` 是"这一份界面自己的数据"，由主程序在求值 / 生成时填好；插件提供的常量数据
放在它的 `data` 字段里。它对应 musicxx 的 `scope:` 变量（见其 `docs/ui-variables.md` 与
`dart/lib/src/value_runtime.dart` 的作用域链），差别是 agentxx 只有一层：

| 界面 | `local` 的内容 |
|---|---|
| 内容（面板 / Info / 状态栏 / 工具行插槽） | `{surface:"content", plugin, id(fullId), slot, title, data, order}` |
| overlay | `{surface:"overlay", plugin, title, data}` |
| 工具装饰 | `{surface:"decor", plugin, id(tool_call_id), data}` |
| 工具行 | `{surface:"tool", plugin, id(tool_call_id), part:"summary"|"body", tool:{name,args,result,width,state}, data}` |

- `data` 只有一个来源：插件给的 JSON。内容取生成结果 `{"json":…, "data":…}` 的 `data`，
  overlay / 装饰取载荷顶层的 `data`。它在界面生命周期内不变。
- `local.tool` 是工具调用的数据，由主程序填；与 `data` 分开，避免和插件自己的数据撞键。
- `local` 是保留名：`broadcasts` 里出现 `local` 忽略并记一条警告。
- 局部数据在界面创建 / 生成时取值，**不触发更新**；要随值变化的用广播
  （例如区域尺寸走 `agentxx.client.regions`）。
- 生成上下文里总有 `local`，不需要在 `broadcasts` 里声明。

### 3.3 界面：四种 surface，两种更新方式

| surface | 身份 `(kind, plugin, owner)` | 数据形态 | 广播命中后的动作 | 界面侧 |
|---|---|---|---|---|
| 内容 | `(content, plugin, fullId)` | 插件生成函数产出文档 | 重算绑定 + 推快照 + `onContentUpdated`；生成输入命中时另请插件重生成 | 只读快照 |
| overlay | `(overlay, plugin, "")` | 打开时给的文档 | 重算绑定，结果变了才 `onOverlayUpdated` | `CustomOverlay::setDocument` |
| 工具装饰 | `(decor, plugin, toolCallId)` | `update_tool_decor` 的 `items` | 重算绑定，结果变了才版本 +1 + `onToolDecorUpdated` | 消息列表按版本重建 |
| 工具行 | `(tool, plugin, cacheKey)` | 生成函数产出文档 | 让该缓存键失效，界面下一帧重新请求生成 | 消息块按版本重建 |

- 前两种是"快照类"：原文留着，广播变化时重新求值，不调用插件。
- 后两种是"生成类"：插件本来就会按当前数据生成，广播变化只需重新生成一次
  （串行、只保留最新），并把旧结果作废。
- 所有 surface 都只在 client io 线程登记与更新；界面线程经投递读取结果。

### 3.4 `$bind`：属性绑定与 `follow`

写法（字符串写法等价于只给 `expr`）：

```jsonc
{"$bind": {"expr": "vol.value", "fallback": 0, "follow": false}}
```

- 表达式能引用 `broadcasts` 里的名字与 `local`（例如 `local.data.cid`），没有内联来源。
- 默认 `follow: true`：这条绑定引用的名字对应的广播进入该界面的 `live` 集合，
  广播变化时触发重算 / 重生成。
- `follow: false`：这条绑定引用的广播**不进入** `live`，这条广播变化不会因为它触发重算。
- 它不冻结取值，也没有自己的值缓存：值仍然随广播更新到本端登记表（`cache: latest`），
  同一份界面因为别的广播重算时，照样按当前值求值（§5.4）。这一点必须写进文档，
  避免被理解成"只读一次"或"保留旧的求值结果"。
- 依赖计算：表达式引用的顶层名字由 `Expr::rootNames()` 给出，与合并后的
  `broadcasts` 表求交得到广播 id。同一广播被同一界面的两条绑定引用、其中一条
  `follow: true` 时，这条广播仍会触发（因为有人要看），两条绑定都会更新。
- 内容的生成输入（注册表）变化一定重新生成，与 `$bind.follow` 无关；文档表只影响
  重算与重画。两张表同名时，这条广播既重新生成、也重算。

### 3.5 新增界面类型时的约定

以后再加一种插件界面（新的 overlay 类型、新的插槽、新的渲染入口），按下面四条接：

1. 载荷按界面描述层的文档解析（`{title, subtitle, broadcasts, blocks}` 或块数组），
   这份界面自己的数据放进 `data`；
2. 用 `collectBindTopics()` 记下 all / live，并把界面登记到本次新增的 surface 表里；
3. 创建时求值一次；广播命中 live 后重新求值（快照类）或让缓存失效重新生成（生成类），
   结果不变不通知界面；
4. 生命周期跟随创建它的插件与界面本身：关闭 / 撤销 / 禁用 / 卸载时删登记；
   界面侧用身份（插件名 + 归属 id）判断，避免把更新写到别的界面上。

外观类选项统一放进 `options_json`（目前只有 overlay 用到）；新界面需要尺寸、底栏这类
选项时复用它，不另加字段。不满足这四条的入口不接入主程序；评审新界面类型时按这条检查。

## 4. 现状调查

### 4.1 绑定机制（库，header-only `pluginxx/ui`）

- `pluginxx/ui/expr.h`：表达式解析与求值；`Expr::rootNames()` 已经能给出引用的顶层名字。
- `pluginxx/ui/item.h`：`AttrBind{attr, expr, src, fallbackJson}`；
  `Document{title, subtitle, blocks, vars}`。
- `pluginxx/ui/parse.h` / `src/parse.cpp`：`bindingOf()` 解析 `$bind`（字符串或对象），
  `parseDocument()` 读 `title` / `subtitle` / `vars` / `blocks`；`dumpDocument()` 不写 `vars`。
- `pluginxx/ui/resolve.h` / `src/resolve.cpp`：`BindEnv{enabled, vars, topics}`，
  `topics` 只给内联 `src` 用；`resolveDocument()` 只递归 `children`。
- `pluginxx/ui/capabilities.h`：`Capabilities::bind` 表示客户端能求值表达式。

已经能用的部分不动：表达式语法、属性表（`applyItemAttr`）、fallback 规则、
`dumpBlocks()` 把 `binds` 原样写回。

### 4.2 内容路径与四个缺陷

现有实现（`agent/lib/src/plugin/client_plugin_ui_content.cpp`）：

- `collectContentTopics(doc, out)`：`doc.vars` 的值 + 每个绑定的 `src`。
- `hasAnyBinding(item)` / `resolveUiContentJson(json)` / `uiContentUsesTopic(json, topic)`。
- `publishUiContentSnapshot()` 为每份内容算 `view.parsed = resolveUiContentJson(...)`。
- `onPluginData()`（`client_plugin_manager.cpp`）写 `uiBroadcastValues_[topic]`，
  再对每份内容跑 `uiContentUsesTopic()`，命中的推快照 + `onContentUpdated`。

缺陷：

1. **递归只走 `children`**：`resolveItem()`、`hasAnyBinding()`、`collectContentTopics()`
   都不进 `Item::items[].custom`、`headerBlocks` / `footerBlocks` / `toolbar`、
   `slotFallback`、`client` 里的块字段。这些位置的 `$bind` 会被 `dumpBlocks()` 原样写回，
   渲染时既没求值也没有 fallback，表现为"字段是默认值"。
2. **求值会把子块复制一遍**：`resolveItem()` 先 `Item out = item;`（连 `children` 一起复制），
   再 `for (child : item.children) out.children.push_back(...)`，结果子块数量翻倍。
   现有用例只测单个块，没有覆盖带子块的绑定。
3. **生成输入不触发重生成**：`deps` 只用来填生成上下文，值变化不会让内容重新生成。
4. **`minIntervalMs` 存了没用**：`UiContent::minIntervalMs` 只在注册时写入，没有任何读取点。

### 4.3 overlay 完全绕开绑定

- 入口：`xx_copen_overlay` → `ClientPluginManager::openOverlay()`（`client_plugin_manager.cpp`）：
  校验版本 / 类型 / 大小，然后把 payload 原样交给 `uiAdapter_->onOverlayOpen(...)`。
- TUI：`TuiPluginAdapter::onOverlayOpen` → `postToUi` → `TUIClientAgentIO::openOverlay`
  （`agent_tui.cpp`）：已有弹窗先 `popModal()`，再 `createUniversalOverlay(...)` 新建、
  `pushModal(...)`、`postRedraw()`。
- CUSTOM 分支：`createUniversalOverlay`（`components/overlays.cpp`）只读 `payload.blocks`
  （或裸数组），不解析 `broadcasts` / `data`，交给 `CustomOverlay`。
- `CustomOverlay` 的 `Scrollable` 回调每帧都会 `parseBlocks(items_)` 并重建元素，
  所以"就地更新"只需要换掉 `items_` + 重画，不需要重建任何成员；折叠状态
  `collapseStates_`、滚动位置、表单状态 `form_` 都保留。
- 关闭与替换没有回传：Esc 走 `CustomOverlay::onClose_` → `popModal()` + 清 owner，
  **不通知管理器**；核心弹窗（如 `openSettings()`）直接 `pushModal` 顶掉插件弹窗，
  `overlayOwnerPlugin_` 也不会清；`openOverlay` 里 owner 在 `createUniversalOverlay`
  之前就赋值，坏 JSON 返回 `nullptr` 时会留下一个"看不见的 owner"。
- `AgentxxOverlaySpec.extra_json` 是独立字段（`OverlayOptions::fromJson`），是界面选项
  而不是内容；目前只有弹窗用到。本次改名 `options_json`（通用界面选项），内容不变。

### 4.4 工具装饰与工具行

- 装饰：`xx_cupdate_tool_decor` 把 `{displayName, summary, items}` 写进
  `uiRegistry_->toolDecors`，`version = toolDecorVersionSeq_++`；没有适配器信号，
  只靠正常重绘。消息列表的缓存键里含该版本号（`message_list.cpp`），所以版本变化
  会重建该消息块。
- 装饰查找只看 `toolCallId`（`renderClientToolExpanded`），两个插件装饰同一次调用时
  先入者生效；surface 身份不能只用 `toolCallId`。
- 工具行：渲染结果按 `(tool_call_id#part)` 缓存在 `ClientToolRenderCache`，
  条目带 `inputHash`、`generation`、`version`；`store()` 后调 `onToolRenderUpdated`。
  消息块缓存键含 `cache->version(key)`（`message_list.cpp`），版本变化会重新请求。
  缓存没有按 key 失效的入口（只有 `invalidatePlugin` / `clear`）。

### 4.5 旧概念清单

| 位置 | 现在的概念 | 处理 |
|---|---|---|
| `client_ui_content.h` | `kClientUiVarState` / `kClientUiVarRegions` / `kClientUiVarTool*` | 删除；状态与尺寸改成广播，工具数据改成 `local.tool` |
| `client_plugin_ui_content.cpp` | `clientUiVariableJson()`（按名字现算值）、`clientUiContextJson()` | 删除前者；后者改成从广播登记表按 `broadcasts` 表取值 + `local` |
| `UiSlotCatalog`（共享框架）/ `buildClientUiSlotCatalog()` | 变量清单 + `isKnownVariable()` 校验 `deps_json` | 框架类型不动（musicxx 用它登记 `musicxx.*` 变量）；agentxx 传空清单，`deps_json` 不再按清单校验，未声明的 id 只记警告 |
| `client_plugin_manager.h` | `uiBroadcastValues_` | 删除；取值统一走 `BroadcastRegistry::read()` |
| `agentxx_broadcast_ids.h` | `ClientConnectionState`、`ClientUiLayout` | 换成 `ClientState`、`ClientRegions`（载荷见 §5.2） |
| `client_plugin_manager_domain_services.cpp` | `ensureClientChannelDeclared` / `publishClientChannel` | 更名并改注释为"广播"；声明与发布逻辑不变 |
| `client_plugin_kit.h` | `ToolRow::kDepsJson` 的六个 `agentxx.client.tool.*` | 改为读 `local.tool`，生成输入表置空 |
| 命名 | `vars` / `deps` / `src` / `payload` / `args` / `extra_json` | 统一成 `broadcasts` / `data` / `options_json`，删除 `$bind.src`（§3.0） |
| 文档 | `ui-layer.md` §8、`plugins.md` §9.3/§9.6、`ffi.md`、`events.md` | 统一写广播 / `local` / `data` / `follow` |

当前值来源只有 `onPluginData()` 一处写 `uiBroadcastValues_`，所以：

- 客户端自己发布的广播（`agentxx.client.state` / `regions` …）与 client 插件
  发布的广播，绑定都读不到值；
- 这张表对每条 plugin 主题都存一份，从不清理，长时间运行会一直涨。

### 4.6 适配层与 TUI

- `PluginUiAdapter`（`client_plugin_manager.h` 末尾）：`onContentRegistered` /
  `onContentRemoved` / `onContentUpdated` / `onOverlayOpen` / `onOverlayClose` /
  `onToolRenderUpdated` / `onToast` …；overlay 只有 open / close，没有"更新"。
- TUI：`TuiPluginAdapter` 把回调投到 UI 线程；`TUIClientAgentIO::openOverlay` /
  `closeOverlay` 管 `modal_` 与 `overlayOwnerPlugin_`；`hasUiAnimation()` 只看内容快照，
  overlay 里的 `Spinner` 不会动。
- `initFormState()` 是"已初始化的控件不覆盖"（保留用户输入）；控件从界面里消失时
  `form_.focusedId` 不会被清（`collectControlIds()` 可用来清理）。

### 4.7 广播登记表已经具备的条件

- `BroadcastRegistry::read(id, &out)` 只对 `cache: latest` 返回当前值；
- `publishClientChannel()` 调 `ensureClientChannelDeclared()`，会给 `plugin.*` 补一条
  `cache: latest` 声明，所以 agent 端插件广播在 client 侧可读；
- `declareClientChannels()` 在构造时声明内置广播（现为 ready / connection_state /
  session_switch / ui_layout 保当前值，user_input / delta / turn_end 不留值）。

结论：把取值切到登记表以后，初值问题不需要插件先读一次，也不需要第二份值缓存。

但跨端还有两个缺口（§5.12）：`cache: latest` 的值不会重放，晚接入的客户端拿不到当前值；
不在两个前缀里的 agent 广播不会到达客户端。这两处靠按需代理（watch）补。

## 5. 方案

### 5.1 库层（`agent/third_party/cxx_pluginxx_ui`）

1. `AttrBind` 增加 `bool follow = true;`；`bindingOf()` 读 `follow`（非布尔时告警并按 `true`）；
   `dumpBlockImpl()` 只在 `follow == false` 时写出它。**保留** `src` / `fallbackJson`
   的解析（共享库已有消费者，标 deprecated；agentxx 文档不写、插件不生成）；
   `build::bind(attr, src, expr, fallbackJson = {}, follow = true)` 追加最后一个参数。
2. `resolveItem()` 修两处：
   - 进子块前先清空 `out.children`，不再复制原 children；
   - 递归覆盖 `items[].custom`、`headerBlocks`、`footerBlocks`、`toolbar`、
     `slotFallback`、`client` 里类型为 `Blocks` 的字段（覆盖式赋值，不追加）。
3. 主程序侧的 `hasAnimationBlock()`（`client_plugin_ui_content.cpp`）按同样的容器范围
   遍历，列表项自定义内容里的 `Spinner` / `Collapse.loading` 也能被识别。
4. 新增广播表类型与依赖收集：

   ```cpp
   using BroadcastTable = std::map<std::string, std::string, std::less<>>; // 名字 → 广播 id

   struct BindTopics {
       std::vector<std::string> all;  // 去重后按字典序
       std::vector<std::string> live; // follow == true 的那些
   };

   BindTopics collectBindTopics(const Document& doc, const BroadcastTable& inherited = {});
   ```

   - 合并规则：`inherited` 先放，`doc.broadcasts` 覆盖同名项；
   - 每条绑定：`Expr::rootNames()` ∩ 合并表得广播 id，加上内联 `src`（旧写法，若写了）；
   - `all` 收全部（含表里没被任何绑定引用的值，求值要用），`live` 只收 `follow == true` 的；
   - 遍历顺序与 `resolveItem()` 相同（含 §5.1 第 2 条的容器范围）。
5. `Document` 增加 `broadcasts`（名字 → 广播 id）；`parseDocument()` 读 `broadcasts`，
   同时接受旧键 `vars`（等价，记一条 deprecated 警告）；`local` 保留名忽略并告警；
   `dumpDocument()` 在非空时写出 `broadcasts`。`Document.vars` 字段改名 `broadcasts`
   （C++ API 变更写共享 CHANGELOG；JSON 层保留 `vars` 别名）。
   overlay 载荷里的 `args` 仍按旧键告警并忽略（agentxx 自己的旧写法）。
6. `BindEnv` **字段名不改**（`vars` / `topics` 保留）：`src` 仍在，`topics` 仍需给内联来源；
   agentxx 的文档把 `vars` 解释为"表达式可用的名字与值"。删字段只会造成共享 API 破坏，
   没有实际收益。
7. 库测试：`tests/test_parse.cpp` 加 `broadcasts` 往返、`follow` 解析与往返、
   `vars` 别名告警、保留名忽略；`tests/test_resolve.cpp` 加"带子块的绑定不重复子块"、
   "嵌套容器里的绑定被求值"、"`collectBindTopics` 的 all/live 与合并规则"。

### 5.2 内置广播清单与发布点

改 `agent/schema/ids.def.json` 后跑 `agent/script/gen_ids.ps1` 生成 `agentxx_broadcast_ids.h`。

| 广播 id | 缓存 | 载荷 | 发布点 |
|---|---|---|---|
| `agentxx.client.state` | latest | `{"sessionId","connState","startupProgress"}` | `onReady` / `onConnStateChanged` / `onSessionSwitched` |
| `agentxx.client.regions` | latest | `{"regions":[{"id","w","h","visible"}]}` | `reportRegionSize` / `reportRegionVisible` 值变化时（投递到 io 线程发布） |
| `agentxx.client.ready` | latest | `{"interfaces":[...],"sessionId"}` | `onReady`（保持） |
| `agentxx.client.session_switch` | latest | `{"sessionId"}` | `onSessionSwitched`（保持） |
| `agentxx.client.user_input` / `delta` / `turn_end` | none | 保持 | 保持 |

删除 `agentxx.client.connection_state`（并入 `state`）与 `agentxx.client.ui_layout`
（改名 `regions`，并把可见性并入同一份载荷）。仓库内订阅 `connection_state` 的两处
（`agentxx_chatbot/chatbot_client.cpp`、`agentxx_ggml/tav_client.cpp`）改订 `state`，
读 `connState` 字段的方式不变。

区域尺寸的存储仍归 `ClientPluginManager::regionSizes_` 与可见性表；广播是它的输出，
两个上报入口都在值变化时发一次（同一拍内合并成一次发布，避免每帧重复）；
首次布局完成后发一次初值，绑定不必等到第一次变化。
`isRegionVisible()` 与 `ClientPluginBase::regionSize()` 继续读存储，行为不变。

### 5.3 求值：一份 `broadcasts` 表 + `UiScope`

- 新接口（新建 `agent/lib/include/agentxx/plugin/ui_variables.h` + 实现），
  overlay / 内容 / 装饰 / 工具行共用：
  - `UiVariableReader::read(std::string_view id) -> std::optional<Json>`：按变量 id 取值，
    本端没有时给空；本轮只接广播 id（内部 `BroadcastRegistry::read()`），
    接口按下一任务的 `agentxx.*` 主程序变量与 `scope:agentxx.*` 预留；
  - `UiScope`：这份界面的作用域（`surface` / `plugin` / `id` / `slot` / `title` /
    `order` / `part` / `data` / `tool`），`toJson()` 给表达式当 `local`，
    `read(name)` 给未来的 `scope:agentxx.*` 预留；
  - `localOfContent(...)` / `localOfOverlay(...)` / `localOfDecor(...)` / `localOfTool(...)`
    改成构造 `UiScope`，不再直接拼 JSON。
- 求值时：`broadcasts` 的名字先解析成广播 id，再走 `UiVariableReader`；不直接调
  `BroadcastRegistry::read()`，避免下一任务换来源时改每一处 surface。
- 新函数（新建 `agent/lib/src/plugin/client_plugin_ui_binding.{h,cpp}`）：
  - `Json resolveUiDocument(std::string_view json, const UiScope& scope,
                            const BroadcastTable& inherited = {})`：
    解析 `Document`，合并 `broadcasts`，把每个名字的当前值填进 `BindEnv.vars`
    （再加一条 `local` = `scope.toJson()`），跑 `resolveDocument()`，按原文形态返回
    （`{title, subtitle, blocks}` 或块数组）。调用方拿返回的文本与当前快照
    （overlay / 装饰是上次上报的那份）比较，决定要不要通知界面。
  - `Json resolveUiBlocks(const Json& blocks, const BroadcastTable& broadcasts,
                          const UiScope& scope)`：同一套求值，但块数组与表分别给出
    （装饰的 `items`、工具行的 `blocks` 用它）。
  - `BindTopics topicsOfDocument(std::string_view json, const BroadcastTable& inherited = {})`
    与 `BindTopics topicsOfBlocks(const Json& blocks, const BroadcastTable& broadcasts)`：
    `collectBindTopics()` 的包装。
- 删除 `resolveUiContentJson()` / `uiContentUsesTopic()` / `uiBroadcastValues_`。
- `broadcasts` 表的校验：名字非空、广播 id 非空；登记表里还没有的 id 记一条警告
  （对端可能稍后才声明，不能因此拒绝注册）。生成 / 求值时读不到值的给 `null`。
- 生成上下文 = `{表里的名字: 当前值}` + 固定 `"local": {...}`。

### 5.4 内容：广播命中后的处理

管理器按 fullId 只记一份内容状态（`ContentState`），形状按 `ContentHub` 对齐：
`ContentRegistration{slot, itemId, plugin, id, deps, order, minIntervalMs, seq}`、
`ContentEntry{json, data, rev}`、`topics{allTopics, liveTopics, inputTopics}`。
没有第二份取值缓存，也没有"上次求值结果"：`publishUiContentSnapshot()` 与今天一样，
每次都用 `content.lastJson` + `UiVariableReader` 的当前值 + `UiScope` 重新求值全部内容，
结果直接写进快照。因此：

- 一条广播只会让命中的内容**通知**界面，`follow: false` 的内容不会因为它重画；
- 但每次重算都读所有绑定的当前值（包括 `follow: false` 的）—— 这正是"不跟随触发、
  不冻结取值"的实现方式（§3.4）。省下的是求值与重画次数，不是值的传输；
- 求值结果与快照里现有的文本相同就不调 `onContentUpdated`（比较对象是快照本身，
  不是单独的缓存）。
- 本轮不实现、但字段与接口留好：按 `rev` + 变量值指纹的绑定 / 解析 / 适配记忆化，
  以及嵌套深度与循环保护（`ContentHub` 已有，下一任务补）。

广播到达（`onBroadcastChanged(topic)`）时。触发点只有两处，都在 client io 线程：
`ClientPluginManager::publishClientChannel()`（client 主程序发布、`onPluginData` 转发进来的
agent 端广播、按需代理的初值与更新、网络事件）与 `ClientPluginManager::publishBroadcastFrom()`
（client 插件经广播表发布；这个覆写本期新增——**当前 client 管理器没有它**，要像
`PluginManager` 那样遮蔽基类同名方法，发完再通知）。两处都先完成广播写入，
再调 `onBroadcastChanged`，因此 `BroadcastRegistry::read()` 能读到新值。

1. `liveTopics` 命中 → 调一次 `publishUiContentSnapshot()`，然后只对命中的内容调
   `onContentUpdated(slot, shortId)`；
2. `inputTopics` 命中且内容有生成函数 → 请插件重新生成（串行、只保留最新一次）。
   该内容同时有 `liveTopics` 命中时先走第 1 步，界面立即看到新值；否则只等生成结果。

生成请求的两点增强（`requestUiContent()` / `finishUiGeneration()`）：

- `uiGenerating_` 已有"同内容只跑一次"；新增 `uiRefreshPending_`：生成期间再催一次时
  记下来，结束后再跑一次（只保留最新，不累积）。
- `minIntervalMs` 开始生效：未到间隔时记下待刷新并起一个一次性定时器，到点再请求；
  同一内容同时只有一个待刷新。
- 没有生成函数的内容（只推不算）跳过重生成。
- 内容撤销（`removeUiContent()` / `detachUiContent()`）时删除对应的 `ContentState`，
  插件卸载不会留下记录。

### 5.5 overlay：打开、更新、关闭

管理器侧（io 线程）只保存一条记录：

```cpp
struct UiOverlaySurface {
    std::string plugin;
    std::string rawPayload;              // 插件给的原文（每次求值都用它）
    BindTopics  topics;                  // all / live
    utilxx_base::Json resolved;          // 最近一次求值结果：**只用于比较是否变了**
    bool hasAnimation = false;
};
```

`resolved` 不是取值缓存：它不参与下次求值，下次仍然从 `rawPayload` + 广播当前值算起；
保留它只是为了判断"这一轮不需要通知界面"和上报调试信息（同理见 §5.6 的 `resolvedItems`）。

- `openOverlay()`：类型为 CUSTOM 时解析 payload（对象或裸数组）；payload 里的
  `broadcasts`（可选）与 `data`（任意 JSON，进 `local.data`）；求值一次后交给适配器
  （无绑定时就是原文，行为与今天一致）；`live` 非空才登记。坏 JSON 返回
  `AGENTXX_RESULT_ERR_JSON`（今天返回 OK 但界面什么都不显示）。`spec->title` 为空而
  文档 `title` 非空时用文档标题。`data` 在弹窗生命周期内不变；要随值变化的数据用广播。
- `extra_json` 改名为 `options_json`。它是**通用界面选项**（尺寸 / 底栏 / 滚动 / 叠放），
  目前只有 overlay 用到，以后新界面需要同类选项时直接复用；不进入求值。
- 广播命中 `live` → 求值 → 与 `resolved` 相同则跳过，不同则
  `uiAdapter_->onOverlayUpdated(plugin, resolvedJson)`。
- 清理：`closeOverlay()`、插件禁用 / 卸载（`detachDomainRegistrations`）、
  另一个插件打开 overlay（last-wins）、同一插件重新打开、界面回报"已经关掉"（见下）
  时删除记录。
- `TUIClientAgentIO::closeOverlay()` 先确认当前弹窗就是该插件的 overlay（比较
  `overlayComponent_`），不是就不 pop —— 避免插件关自己的弹窗时把设置页等核心弹窗关掉。
- 新方法 `ClientPluginManager::notifyOverlayDismissed(plugin)`（任意线程；投递到 io 线程），
  由 TUI 在用户按 Esc 关闭或发现弹窗已被别的弹窗替换时调用。

界面侧：

- `PluginUiAdapter` 新增 `onOverlayUpdated(plugin, payload)`（默认空实现）。
- `TuiPluginAdapter::onOverlayUpdated` → `postToUi` → `TUIClientAgentIO::updateOverlay(plugin, payload)`：
  - 用 `std::weak_ptr<CustomOverlay> overlayComponent_` 判断弹窗是否还在屏幕上，
    并且 owner 插件一致；不一致就调一次 `notifyOverlayDismissed(plugin)` 后返回，
    不凭空打开新弹窗；
  - 一致则 `overlayComponent_->setDocument(blocksOf(payload))` + `postRedraw()`；
    `blocksOf()` 与 `createUniversalOverlay` 的 CUSTOM 分支用同一段取块逻辑
    （`payload.blocks` 或裸数组）。
- `TUIClientAgentIO::openOverlay`：先 `createUniversalOverlay()`，成功后才 pop 旧弹窗、
  push 新弹窗并写 `overlayOwnerPlugin_` 与 `overlayComponent_`；失败时保持当前界面不变。
  关闭（Esc / `closeOverlay`）时清空并回传一次 `notifyOverlayDismissed`。
- `CustomOverlay::setDocument(Json items)`：替换 `items_`；若 `form_.focusedId` 已不在
  新内容里，用 `collectControlIds()` 清掉焦点；不 pop / push，折叠状态与滚动位置保持。
- `hasUiAnimation()` 把当前 overlay 的 `hasAnimation` 算进去（弹窗里的 `Spinner` 会动）：
  管理器新增 `uiOverlayHasAnimation()`（io 线程写、界面线程经原子标记或短锁读）。

### 5.6 工具装饰

- `ClientToolDecor` 增加 `topics`（all / live）与 `resolvedItems`；`items` 保留原文。
  `resolvedItems` 是"当前该显示的内容"，不是冻结值：广播命中 `live` 时从 `items`
  重新算，不拿上次结果当输入。
- `xx_cupdate_tool_decor`：解析载荷 `{displayName, summary, data, broadcasts, items}`
  （`data` / `broadcasts` 可选），求值一次后写入注册表；
  `local = {surface:"decor", plugin, id: tool_call_id, data}`。`items` 保留原文
  （重新求值要用），渲染与查询读 `resolvedItems`（`renderClientToolExpanded()` 改用后者）；
  没有绑定时 `resolvedItems` 与 `items` 相同。
- 广播命中 `live` → 重新求值 → 与上次不同则 `version = toolDecorVersionSeq_++` 并写回
  注册表，然后 `uiAdapter_->onToolDecorUpdated(toolCallId)`。
- 适配器新增 `onToolDecorUpdated(toolCallId)`（默认空实现）；TUI 只需 `requestRedraw()`
  （消息块缓存键含装饰版本）。
- surface 身份用 `(plugin, toolCallId)` 记录依赖；装饰查找逻辑保持"按 toolCallId 取第一条"。
- `displayName` / `summary` 是折叠头的一行文本，不支持绑定；要随值变化就把内容放进
  展开体，或改用工具行。

### 5.7 工具行

工具行的结果由插件按当前数据生成，所以广播命中后不原地重算，而是退回生成路径：
让这次调用的缓存失效，界面下一帧重新请求生成。

- `ClientToolRenderEntry` 增加 `allTopics` / `liveTopics`（在 `store()` 时从生成结果算）。
- `ClientToolRenderCache` 新增 `invalidate(key)`：丢掉条目并递增 `versions_[key]`
  （消息块缓存键随之变化，界面下一帧重新请求）。
- 广播命中某条目 `live` → `invalidate(key)` + `onToolRenderUpdated(toolCallId, toolName)`。
- 请求还没完成时的先后：`invalidate` 时若该键有未完成的请求，记入 `staleKeys_`；
  `store()` 遇到 stale 键直接丢弃并清标记，界面下一帧会再请求（不保留旧结果）。
- 生成函数拿到的 `local.tool` 就是这次调用的数据；生成结果里的 `broadcasts` 与 `$bind`
  在写入缓存前按 `local` 求值一次（静态生成器也能写绑定），之后的广播变化只走失效重生成。

### 5.8 适配器与 TUI 接口汇总

```cpp
// PluginUiAdapter 新增（默认空实现）
virtual void onOverlayUpdated(const std::string& plugin, const std::string& payload) {}
virtual void onToolDecorUpdated(const std::string& toolCallId) {}
/// 要 / 不要 agent 端广播的当前值与后续更新（io 线程；端点据此发 wire 消息）
virtual void watchBroadcasts(
    const std::vector<std::string>& watch,
    const std::vector<std::string>& unwatch
) {}

// TUIClientAgentIO 新增
void updateOverlay(std::string plugin, std::string payload);
void notifyOverlayClosed();   // Esc / 被替换时回传：转调 notifyOverlayDismissed(plugin)
void sendBroadcastWatch(const std::vector<std::string>& watch,
                        const std::vector<std::string>& unwatch);

// CustomOverlay 新增
void setDocument(utilxx_base::Json items);
```

### 5.9 能力与 SDK

- 不再新增接口名。`uiCapabilitiesJson()` 的 `bind` 语义写清楚：为真表示支持
  `$bind`（含 `follow`），并且 overlay / 装饰 / 工具行的绑定同样会就地更新；
  支持 `agentxx.client.overlay` 的客户端必须支持就地更新。`bind` 只用于告知，
  插件不必按它分支（本库的 client 侧管理器对所有前端都求值）。
- 能力段补成一张表（字段名与 Dart 侧对齐，只增字段）：
  - `values.bindings` / `values.interpolation` / `values.expressions`：本轮都 `false`；
  - `values.kinds`：空数组（不逐个上报）；
  - `slots.args` / `slots.fallback` / `slots.declare` / `slots.maxNesting`：按实际支持
    上报，TUI 目前 `false` / `0`；
  - 插件按这张表选择写法；TUI、未来的 GUI、musicxx 用同一套字段协商。
- SDK（`client_plugin_kit.h`）：
  - `blocksJson(items, broadcastsJson = {})`、
    `showItemsOverlay(title, items, optionsJson, broadcastsJson, dataJson)`；
  - `DecorSpec` 增加 `data` / `broadcasts`（JSON 对象文本），`setToolDecor` 合并进载荷；
  - `ToolRow::generate` 改读 `local.tool`（生成输入表置空），`ToolRowInput` 字段不变；
  - `ContentSpec.deps` 改成 `std::map<std::string, std::string> broadcasts`（名字 → 广播 id）；
    `clientRegisterContentAsync` 只把 **id** 写进框架的 `deps_json`（数组，字段不改名）；
    `Content::generate` 把 `ctx` 从 id 键换成名字键（`{vol: …}`），并把 `broadcasts`
    注进生成的文档（插件自己拼文档时就不用再写一遍）；注释写"生成函数要读的广播"。
  - `AgentxxOverlaySpec.extra_json` 改名 `options_json`（通用界面选项字段，目前只有 overlay
    用到；字段位置不变，只改名字与注释）。

### 5.10 非 Item 的值位置（列表项 / 表格 / 键值对 / 菜单 / 树）

`Item` 的属性绑定只覆盖块自己的字段；`ListView` 的项、`Table` 的列与单元格、`KV` 的
键值、菜单项、树节点都是独立的结构体，目前写不了 `$bind`。如果广播要驱动这些字段里的
文字（例如设备列表每一项的音量），只能把整项改成 `custom` 块，代价大。

补齐做法：

- 给 `ListItem`（`title` / `subtitle` / `trailing` / `color` / `selected`）、
  `TableColumn`（`title` / `width` / `color`）、`TableCell`（`text` / `color`）、
  `KeyValuePair`（`key` / `value` / 两个颜色）、`MenuItem`（`title` / `icon`）、
  `TreeNode`（`label` / `color`）各加一份 `std::vector<AttrBind> binds`；
- `parse.cpp` 在这些位置同样识别 `$bind`，字段保持默认值；`dump` 原样写回；
- `resolve.cpp` 用同一个 `BindEnv` 对它们求值，属性名就是结构体字段名；
- `collectBindTopics()` 与主程序的 `hasAnimationBlock()` 同步遍历这些结构。

这一步不依赖 client / agent 侧的改动，可以单独提交；不做也不影响本次的 overlay 与内容
绑定，只是列表/表格里的值位置需要改成 `custom` 块才能绑定。

### 5.11 删除清单

- 常量：`kClientUiVarState` / `kClientUiVarRegions` / `kClientUiVarTool*`。
- 函数：`clientUiVariableJson()`、`resolveUiContentJson()`、`uiContentUsesTopic()`、
  `collectContentTopics()`（由库的 `collectBindTopics()` 取代）。
- 字段：`uiBroadcastValues_`、agentxx 递给 `UiSlotCatalog` 的变量清单。
  共享框架的 `isKnownVariable()` **不删**（musicxx 用它登记自己的变量），
  `AttrBind::src` / `BindEnv::topics` 同样保留（deprecated，§7）。
- 名字：`vars`（→ `broadcasts`，`vars` 保留为 deprecated 别名）、
  `deps`（插件面 → `broadcasts`；框架的 `deps_json` 保留）、
  `src`（agentxx 不再写，共享库保留）、overlay `args`（→ `data`）、
  `extra_json`（→ `options_json`）。
- 广播：`ClientConnectionState`、`ClientUiLayout`。
- 注释 / 文档里把生成输入说成"变量"、把内置数据说成"由主程序现算"、把广播叫成
  "频道"的段落。

### 5.12 agent 端广播按需代理（client 端有人绑定才转发）

现状：端点固定订阅 `plugin.` 与 `agentxx.agent.host.` 两个前缀，把所有值推给客户端。
结果是没人看也发，晚接入的客户端拿不到"当前值"（广播不重放），其余 `agentxx.agent.*`
名字到不了界面。改成按需代理，补上两件事：**当前值**与**前缀以外的名字**。

**client 侧：算出要远端的名字**

- 界面登记 / 更新 / 删除时（内容、overlay、装饰、工具行四处）把它的 `allTopics`
  （不是 `liveTopics`：`follow: false` 也要能读到值）并进本端的需求集合，按 topic 计数；
  内容还要把生成输入（注册的 `broadcasts` 表）里的 id 一并算进去 —— 生成上下文要读
  它们的值，生成输入的变化只是不靠 `follow` 控制；
- 只把满足下面两条的名字放进 watch：不以 `agentxx.client.` 开头（本端自己发），
  且本端登记表 `read()` 拿不到当前值（或是还没声明）；
- 集合变化合并成一次，经适配器新增的 `watchBroadcasts(watch, unwatch)` 交给端点；
  `unwatch` 只在该 topic 计数归零时发出；
- 重连后（`onServerReady` / `onHelloAck`）把当前整个 watch 集合重发一次，
  否则重连后拿不到初值。

**wire 消息**

```cpp
// MsgType::BroadcastWatch = "broadcast_watch"（client → server）
struct WireBroadcastWatch {
    std::vector<std::string> watch;   // 要当前值与后续更新
    std::vector<std::string> unwatch; // 不再需要
};
```

`makeBroadcastWatch` / `broadcastWatchFromJson` 与其余消息同一套写法，放
`wire_protocol.h`。它是新增消息类型：不发就没有新行为，老客户端不认识也不影响，
不抬 `WireProtocol` 版本。

**agent 端点（`SessionServerAgentIO`，全部在 `ex_` 上）**

- 拿注册表：`agent_.lock()->agentContext->pluginManager->broadcasts()`；没有管理器时
  忽略请求（只记一条 debug 日志）；
- `unwatch`：`unsubscribe(id, token)` 并删记录；
- `watch`：幂等（已登记的直接跳过）→ 校验：
  `declOf(id)->scope == BroadcastScope_e::System` 不代理；
  未声明则记进 `pendingWatch_`（等声明回调，见下）；上限每连接 256 条，超出记警告；
  已声明则 `read()` 有值时先发一条 `WirePluginData` 作初值，再 `subscribe()`，回调里
  `asio::post` 回 `ex_` 转发；
- 清理：端点停止 / 断线时逐条 `unsubscribe`，清空两张表；
- 与现有前缀订阅共存：`plugin.*` / `agentxx.agent.host.*` 的全量转发保留（本端 client
  插件可能已经按名订阅，既有路径不能断），同一条值到达两次时登记表只留最后一份。

**晚声明**

`BroadcastRegistry` 增加声明回调（`setDeclareCallback(std::function<void(std::string_view)>)`）：
一个 id 第一次声明成功时在锁外回调一次。端点用它把 `pendingWatch_` 里刚出现的名字补上
订阅并推初值。与现有 `setSubscriberChangeCallback` 同一套写法，带库单元测试。

**退订时机**

表面删除（内容撤销 / overlay 关闭 / 插件卸载）、界面换绑到别的名字、连接断开、
端点停止。每处对应函数在阶段 3 的改动里列明，测试盯住"关掉弹窗后订阅数回到 0"。

## 6. 实施阶段

每阶段可单独编译与验证；按下列顺序做，后一阶段复用前一阶段的成果。

### 阶段 1：库层（名字合并、follow、嵌套、依赖收集、重复子块）

改动：`pluginxx/ui/item.h`、`parse.cpp`、`resolve.h`、`resolve.cpp`、`build.h`、
`tests/test_parse.cpp`、`tests/test_resolve.cpp`；主程序侧
`client_plugin_ui_content.cpp` 的 `hasAnimationBlock()` 按同样容器范围遍历。

内容：`Document` 增加 `broadcasts`（`vars` 作为 deprecated 别名仍能解析）、`AttrBind.follow`、
`collectBindTopics(doc, inherited)`、`resolveItem()` 子块与嵌套容器修复；
`src` / `topics` / `BindEnv` 字段**保留**（deprecated，agentxx 不写）。

验证：`cxx_pluginxx_ui_tests` 全通过；`agentxx_test boundaries` 不受影响。

完成标准：库测试覆盖 `broadcasts` 往返、`vars` 别名告警、`follow` 往返、
嵌套容器求值、子块不重复、topics 的 all/live 与合并规则。

### 阶段 2：overlay 就地更新

改动：新建 `ui_variables.h`（`UiVariableReader` / `UiScope`）与
`client_plugin_ui_binding.{h,cpp}`（`resolveUiDocument` / `resolveUiBlocks` /
`topicsOfDocument` / `localOf*`）、`client_plugin_manager.h`（适配器回调、
`notifyOverlayDismissed`）、`client_plugin_manager.cpp`（`openOverlay` / `closeOverlay` /
广播分发 / `uiOverlayHasAnimation` / 两个广播触发点）、`tui_plugin_adapter.h`、
`agent_tui.h` / `agent_tui.cpp`、`components/overlays.h` / `.cpp`、
`client_plugin_kit.h`（`blocksJson` 的 `broadcastsJson` 参数与 `showItemsOverlay` 的
`optionsJson` / `broadcastsJson` / `dataJson`）、`example_plugin` 的 overlay 示例。

验证：`agentxx_test client_plugins`（overlay 打开时求值、广播更新一次、关掉后不再回调、
插件卸载清理、值不变不通知）；`agentxx_test tui_surface`（`setDocument` 后按钮仍派发、
折叠与滚动保持、连续更新不改 modal 栈深度）；`tui_form`（表单值保留）。

注意：本阶段的广播触发点先只通知 overlay；内容的旧绑定段（`onPluginData` 里那段）
保持到阶段 3 再切换，避免同一拍刷新两次。

完成标准：`example_plugin` 里一个每秒变化的广播能让弹窗数字变化，弹窗不重建。

### 阶段 3：数据源统一为广播

改动：`agent/schema/ids.def.json` + 生成物、`client_ui_content.h`、
`client_plugin_ui_content.cpp`（改用阶段 2 的共用函数）、`client_plugin_manager*.cpp/h`、
`client_plugin_kit.h`、`agentxx_chatbot/chatbot_client.cpp`、`agentxx_ggml/tav_client.cpp`。

按需代理（§5.12）另涉及：`wire_protocol.h`（`WireBroadcastWatch` + `MsgType`）、
`agent_io_transport.h`（`WireMessage` 变体）、`wire_protocol.cpp`（`toJson` /
`*FromJson` 与序列化分发）、`session_server_agent_io.{h,cpp}`（登记表、初值、
pending、上限、清理）、
`client_plugin_manager.h` / `.cpp`（需求集合与计数）、`tui_plugin_adapter.h`、
`cli_plugin_adapter.h`、`agent_tui.{h,cpp}` / `agent_stdio.{h,cpp}`（发消息）、
`cxx_pluginxx` 的 `BroadcastRegistry::setDeclareCallback` 与库单元测试。

内容：

1. `state` / `regions` 两个广播与发布点；删掉 `connection_state` / `ui_layout` 与
   agentxx 传给 `UiSlotCatalog` 的变量清单。
2. 新增两个触发点：`publishClientChannel()` 末尾与遮蔽基类的 `publishBroadcastFrom()`
   末尾各调一次 `onBroadcastChanged(topic)`；删掉 `onPluginData()` 里的旧绑定段。
3. 取值切到 `UiVariableReader`（内部 `BroadcastRegistry::read()`），删掉
   `uiBroadcastValues_`；surface 不直接读广播表。
4. `ContentSpec.deps` → `ContentSpec.broadcasts`（名字 → 广播 id）；框架的 `deps_json`
   保持不变，kit 负责"只写 id"、把生成上下文换成名字键、把 `broadcasts` 注进文档；
   生成输入命中触发重生成（pending-again、`minIntervalMs`）。
5. 内容绑定求值改用 `resolveUiDocument(json, scope, inputTable)` + `topicsOfDocument()`；
   嵌套容器与 `follow` 生效。
6. 内核插件与 FFI 注释、`ContentSpec` 注释同步（写 `broadcasts` / `data` 的新名字）。
7. agent 端广播按需代理：需求集合（四个 surface 的 `allTopics` + 生成输入，按 topic 计数）→
   `watchBroadcasts` → `WireBroadcastWatch` → 端点读初值 + 订阅；重连时重发；
   声明回调补晚声明的名字。
8. 能力段字段：`values.bindings` / `values.interpolation` / `values.expressions`
   （本轮都 false）、`values.kinds`（空）、`slots.args` / `slots.fallback` /
   `slots.declare` / `slots.maxNesting`（按 TUI 实际支持；目前 false / 0）；
   `bind` 仍为 true。

验证：`agentxx_test client_plugins`（state/regions 广播值、生成输入重生成、
follow=false 不触发、客户端插件广播可绑定、watch 集合与退订：弹窗关掉后计数归零）；
`agentxx_test plugin_broadcast`（声明回调）；`agentxx_test wire_roundtrip` /
`wire_schema`（新消息编解码）；`agentxx_test remote_agent`（跨进程初值与更新，如已有
用例可复用）；`example_plugin` 与两个内置插件编过。

### 阶段 4：工具装饰与工具行

改动：`client_plugin_manager.h`（`ClientToolDecor`、`ClientToolRenderEntry`、
`ClientToolRenderCache::invalidate`）、`client_plugin_manager.cpp`（装饰写入与刷新、
工具行结果写入与失效）、`tui_plugin_adapter.h`。

验证：`agentxx_test client_plugins`（装饰绑定更新、两个插件装饰同一次调用互不影响、
工具行广播命中后重新生成、未完成的请求作废）；手工确认消息列表不整体重建。

### 阶段 5：SDK、能力、文档、示例、全量验证

改动：`client_plugin_kit.h`（`DecorSpec` / `ToolRow` / `ContentSpec` 与 overlay 辅助函数）、
`docs/zh-cn/design/ui-layer.md`、`plugins.md`、`events.md`、`ffi.md` 与英文对应章节、
`example_plugin` 的装饰示例、`AGENTS.md` 速查（若提到旧名字）。

共享仓库另要改：`cxx_pluginxx_ui` 的 `CHANGELOG.md` 与文档（补一节说明 C++ 的
`$bind` 方言、Dart 包不变）；不改 `PluginxxUiContentSpec.deps_json`。

验证：全量构建 + 测试 + 手工验收（§8）。

### 阶段 6：非 Item 的值位置

改动：`pluginxx/ui/item.h`、`parse.cpp`、`resolve.h` / `resolve.cpp`、`adapt.cpp`（如需）、
`tests/test_parse.cpp` / `tests/test_resolve.cpp`。

验证：列表项标题 / 表格单元格 / 键值对的值绑定能求值并往返；未写绑定的结构与今天一致。

完成标准：这些结构里的 `$bind` 与块属性行为一致（含 `follow` 与 fallback）。

## 7. 兼容与版本

本次按破坏性重构实施：

- 广播改名（`connection_state` → `state`、`ui_layout` → `regions`）与载荷变化；
- 界面里的名字合并（§3.0）：`vars` → `broadcasts`、`deps` 在插件面并入 `broadcasts`、
  agentxx 不再写 `$bind.src` 与表达式 `payload`、overlay `args` → `data`、
  `extra_json` → `options_json`（通用界面选项，目前只有弹窗用）；
- 共享库保留 `$bind` 的 `src` 与顶层 `vars` 的解析（标 deprecated，agentxx 不写），
  `BindEnv` 字段名不动；`Document.vars` 改名 `broadcasts`（JSON 层保留 `vars` 别名），
  另新增 `AttrBind.follow` 与 `collectBindTopics()`；
- 共享框架的 `deps_json` **不改名、不改形状**（musicxx 的 C++ 宿主在用）；
  Dart 包（`bind.dart` / `value_runtime.dart` / `content_hub.dart`）本轮不动（§13）；
- `follow` 只能写在 `$bind` 里；广播表项不再支持 `follow`；
- 工具行的六个变量改成 `local.tool`；
- 删除 `uiBroadcastValues_` 与变量清单；
- overlay 的 CUSTOM 载荷支持 `broadcasts` / `data`，坏 JSON 改为返回错误；
- `CustomOverlay` 的 `setDocument` 属于主程序内部接口，不影响插件 ABI；
- wire 新增 `broadcast_watch`（只增消息类型，不抬协议版本）。

旧写法：overlay 载荷里的 `args` 在解析时记一条警告并忽略；`vars` / `src` 在共享库
仍能解析（`vars` 等价于 `broadcasts`、`src` 仍走内联来源），但不是 agentxx 的文档写法，
仓库内也不使用。`deps_json` 保持原名原形状（不改成 `broadcasts_json`）。
不做的事：不抬 `AGENTXX_CLIENT_PLUGIN_API_VERSION`
与接口表版本、不写迁移开关。仓库内受影响的插件与测试在同一个提交里改完。

## 8. 验证

单元测试：

- `cxx_pluginxx_ui_tests`：§5.1 的库用例（含旧键告警）；阶段 6 另加列表项 / 表格 /
  键值对的 `$bind` 求值与往返用例。
- `agentxx_test client_plugins`：
  - overlay：打开时求值；广播到达只回调一次；值不变不回调；关掉后不回调；
    插件卸载清登记；坏 JSON 返回错误；另一个插件打开时旧登记被清；插件关自己的弹窗
    不会关掉顶部的核心弹窗；`local.data` 在表达式里可读。
  - content：生成输入命中触发重生成且只保留最新；`follow: false` 不触发；嵌套容器绑定生效；
    客户端插件广播与 client 内置广播都能绑定；文档表补充的名字只重算不重生成。
  - 装饰 / 工具行：§5.6 / §5.7 的用例。
- `agentxx_test tui_surface`：`setDocument` 后控件仍按 `__overlay` 派发、折叠与滚动保持、
  modal 栈深度不变、空内容不崩。
- `agentxx_test tui_form`：更新后表单值不被覆盖、消失控件的焦点被清。
- `agentxx_test plugin_broadcast`：`setDeclareCallback` 在首次声明时回调一次、重复声明不回调。
- `agentxx_test wire_roundtrip` / `wire_schema`：`broadcast_watch` 编解码与字段校验。
- `agentxx_test remote_agent`：client 绑定一个 agent 端广播 → 拿到初值，后续发布能收到；
  断开后重连能重新拿到初值；`scope: system` 的广播被拒。
- `agentxx_test config_keys` / `boundaries`：接口表数量未变、文档用词检查通过。

手工（TUI）：

- 示例插件每秒广播绑定到 overlay 文本：数字每秒变，弹窗不闪，连点按钮不丢点击；
- Esc 关闭后再来广播：日志里没有"给已关闭弹窗更新"的警告；
- 停用 / 卸载插件：界面不崩、不残留弹窗；
- 面板与 overlay 同时绑定同一条广播：两处都更新，主界面消息列表不重建。

构建：

- `agent/script/windows_debug_build.bat`（或对应平台脚本）；
- `pwsh -NoProfile -File agent/script/build_plugins.ps1`（受影响的插件）。

## 9. 风险

- **取值切换**：`BroadcastRegistry::read()` 只对 `cache: latest` 有值；绑定到事件类广播
  只能拿到 `null`。文档要写清，不能在插件侧误以为"绑定什么都能读"。
- **广播频率放大**：每条广播都要按 `live` 集合过滤；`follow: false`、`minIntervalMs`、
  "结果不变不通知"三层限制都要有测试。
- **名字合并的迁移**：文档写 `broadcasts`，但共享库仍接受 `vars` 别名（告警）；
  overlay 的旧 `args` 直接忽略。警告要写清"已改名 + 新名字"，文档与示例同步；
  仓库内暂未使用旧写法。
- **内容的两张表**：注册表（生成输入）与文档表（绑定名字）职责不同，同名会同时触发
  重生成与重算。文档要给出选择建议，示例里各演示一次。
- **求值成本**：每次刷新重新解析文档；内容数量大时可以只重算命中项或加编译缓存，
  本期先不做，列为后续优化。
- **内存**：surface 记录、内容绑定记录、工具行 topic 记录都必须随内容删除 / 插件卸载 /
  缓存淘汰一起清；每处清理点在计划里列了对应函数。
- **线程**：surface 表只在 io 线程；TUI 侧 `overlayComponent_` 只在 UI 线程；
  关闭回传经 `asio::post` 投到 io 线程。
- **模型往返**：阶段 6 给列表项 / 表格 / 键值对加 `binds`，`parse` 与 `dump` 必须成对，
  否则内容经过一次求值就会被改写；用往返用例盯住。
- **区域尺寸 ↔ 内容互相影响**：内容绑定 `agentxx.client.regions` 时，文字变化可能改变
  尺寸，尺寸又发布新值。TUI 只在尺寸值变化时上报，且弹窗与裸面板有宽度上限；
  实现时手工确认一帧内不会来回改写，必要时给单次刷新的重算次数加一个上限。
- **仓库外插件**（momoxx 等）依赖旧广播名与旧界面写法：随本次改名一起改；
  因为未发布，不留别名。
- **`resolveItem` 的重复子块**：修好后会让"以前看起来翻倍"的界面恢复单份，
  手工验收时留意旧示例是否依赖了错误形态（不应该）。
- **同一字段两种含义**：`deps_json` 在 agentxx 里装广播 id，在 musicxx 里装变量 id
  （含 `scope:`）。共享框架的 `UiSlotCatalog` 变量清单不能删（musicxx 在用），
  agentxx 只传空清单、把校验放宽成告警；文档写清这个字段装的是"界面要读的变量或广播"。
- **共享库两端方言不同**：C++ 侧是 `$bind` 表达式，Dart 侧是 `{"var":…}` + 值表达式。
  本次只改 C++ 侧（§13）；不要为了"统一"去改 Dart 包，否则会把 musicxx 的
  插件与应用一起卷进来。
- **watch 泄漏**：每个 topic 的计数必须随每一处 surface 删除一起减（内容撤销 / overlay
  关闭 / 插件卸载 / 界面重建）。测试盯住"关了弹窗订阅数回 0"，并在日志里保留
  watch / unwatch 的 debug 输出。
- **watch 与全量转发重复**：同一条 `plugin.*` 的值可能到两次（前缀转发 + watch 订阅）。
  登记表只留最后一份，`onBroadcastChanged` 按 topic 发一次；测试确认只回调一次。

## 10. 明确不做

- MERMAID / TEXT / DIFF 三种文本型 overlay 的绑定（payload 是文本，不是块树）。
- 控件值写回广播（表单输入只提交给插件，不回写广播）。
- 每帧求值（musicxx 的 `value_runtime` 那套）；本期只在广播变化时求值。
- UISlot 嵌套渲染与嵌套插槽的 `local.data`（TUI 还没实现 UISlot；名字先预留）。
- agent 端广播的全量跨端转发：不保留"所有名字统统推给客户端"的做法；除两个已有前缀
  之外，其余名字只在界面用到时按需代理（§5.12）。`scope: system` 的调试 / 自省
  广播仍然不代理。
- 界面能力段新增独立字段或接口名（`bind` 一个字段表达全部语义）。
- 实现 `{"var": …}` 替换、字符串 `{id}` 插值、每帧值节点（下一任务，§13.6）。
- 把 `local` 正式改成 `scope:agentxx.*` 变量（本轮只按 `UiScope` 实现，映射表见 §13.6）。
- 为了少一个名字而把 `broadcasts` 表挪进表达式语法（例如按广播 id 直接取值）。
- 把 `$bind` / `broadcasts` 引进 Dart 包与 musicxx（本轮不统一，下一任务按 §13.6 走）。
- 把 `{"var":…}` 替换或每帧值表达式引进 C++ 作为本轮实现（只留接口，不实现）。

## 11. 需求对照

| 需求 | 落在哪 |
|---|---|
| 所有插件界面支持绑定广播、就地更新 | §3.3、§3.5、§5.4–§5.7、阶段 2–4 |
| 不重开弹窗、不闪、不丢点击 | §5.5、阶段 2 |
| 客户端与 agent 端广播都能绑定 | §3.1、§5.3（`UiVariableReader`）、阶段 3 |
| agent 端广播按需转发（有人绑定才注册） | §5.12、阶段 3 |
| 内置数据源统一改成广播，删掉额外概念 | §4.5、§5.2、§5.11、阶段 3 |
| 名字合并到五个（`broadcasts` / `$bind` / `local` / `data` / `options_json`） | §3.0、§5.1、§5.9、§7、阶段 1–5 |
| 每条绑定可声明不跟随更新（默认跟随） | §3.4、§5.1、阶段 1 |
| 局部数据（参考 musicxx 的 scope） | §3.2、§5.3、阶段 3 |
| 嵌套容器绑定修复 | §4.2、§5.1、阶段 1 |
| 列表 / 表格 / 键值对里的值绑定 | §5.10、阶段 6 |
| 破坏性重构、不抬版本、不留兼容 | §7 |
| 为下一任务与 musicxx 统一留接口（`UiScope` / 能力字段 / 共享库兼容） | §3.0.1、§5.3、§5.9、§13.6 |

## 12. 附录：五个名字、各自写在哪

### 12.1 速查

| 名字 | 写在哪 | 作用 | 谁填 |
|---|---|---|---|
| `broadcasts` | 内容注册（`broadcasts_json`）与文档顶层 | `{名字: 广播 id}`：这份界面读哪些广播 | 插件 |
| `$bind` | 块的属性值 | `{"$bind": "expr"}` 或 `{"$bind": {"expr", "fallback", "follow"}}` | 插件 |
| `local` | 表达式作用域（只读） | 主程序填的这份界面的信息 | 主程序 |
| `data` | overlay / 装饰载荷顶层；内容生成结果的 `data` | 插件给这份界面的常量数据，求值时在 `local.data` | 插件 |
| `options_json` | 界面规格（目前只有 `AgentxxOverlaySpec`） | 界面外观选项（目前只有弹窗用），不参与求值 | 插件 |

表达式里能用的名字只有两类：`broadcasts` 里的名字，和 `local`。没有第三种来源。

一份 CUSTOM overlay 的各部分怎么放：

```jsonc
payload = {
  "broadcasts": { "vol": "plugin.agentxx_momoxx.volume" },  // 名字 → 广播
  "data": { "cid": "living-room" },                          // 进 local.data，不随广播变
  "blocks": [
    { "kind": "Text", "text": { "$bind": "vol.value" } },
    { "kind": "Text", "text": { "$bind": "local.data.cid" } }
  ]
}
options_json = { "size": "large", "footer": false }          // 界面选项（目前只有弹窗用）
```

### 12.2 `bind` 有两处，不要混

1. **能力段 `bind`**（`pluginxx::ui::Capabilities::bind`，默认 `false`）
   - 出现在 `get_client_state()` 的 `ui` 段：`uiCapabilitiesJson()` 用
     `pluginxx::ui::capabilitiesToJson(tuiUiCapabilities())` 生成，TUI 在
     `tuiUiCapabilities()` 里设 `out.bind = true`。
   - 含义是"这个客户端会求值 `$bind`"，只用于告知；主程序求值不看它
     （管理器里 `BindEnv.enabled` 恒为 `true`，cli / tui 都求值）。
   - 本次不新增字段，语义扩展为"支持 `$bind`（含 `follow`），并且 overlay / 装饰 /
     工具行的绑定同样会就地更新"（§5.9）。
2. **界面 JSON 的属性声明 `$bind`**
   - 写法：`{"text": {"$bind": "vol.value"}}`，或
     `{"text": {"$bind": {"expr": "vol.value", "fallback": 0, "follow": false}}}`。
   - 解析进 `Item::binds`（`AttrBind{attr, expr, src, fallbackJson, follow}`；`src` 是
     共享库保留的旧写法，agentxx 不写）；
     `resolveItem()` 求值后写回**同名属性**（属性名与 schema 字段名一致：`text` /
     `color` / `value` / `loading` / `expanded` / `active` / `visible` …）。
   - 表达式里的名字来自 `broadcasts` 与 `local`；求值失败 / 客户端不支持绑定时用
     `fallback`，没给就保持字段默认值；`dumpBlocks()` 会把 `$bind` 原样写回。

### 12.3 注册内容：`PluginxxUiContentSpec`（`register_content`）

| 字段 | 含义 |
|---|---|
| `version` / `struct_size` | 结构体版本与大小（填宏给的当前值） |
| `id` | 短 id（同一插件、同一插槽内唯一） |
| `slot` | 插槽 id（短名或 `plugin.<自己>.ui.<名字>`） |
| `title` / `depict` | 人类读的名字与一行描述（可选插槽在内容存在前先列表用） |
| `routes_json` | 适用于哪些页面（JSON 数组，空 = 所有普通页） |
| `deps_json` | JSON 数组，广播 / 变量 id（框架字段 **不改名**；agentxx kit 从 `broadcasts` 表生成它） |
| `order` | 排序权重（小的在前） |
| `min_interval_ms` | 两次生成的最小间隔（本次开始真正生效） |
| `flags` | 保留，必须 0 |
| `generate` / `user_data` | 生成函数：入参 `ctx_json` = `{id: 当前值}` + `local`（agentxx kit 包装后插件看到 `{名字: 当前值}`）；回 `{"json": <界面 JSON>, "data": <任意 JSON>}` |

### 12.4 声明项：`PluginxxUiEntrySpec`（`register_entry`）

`version` / `struct_size` / `item_id` / `type`（插槽 id）/ `data_json`（该类型自己的载荷）/
`order` / `flags`。这里的 `data_json` 是声明项的载荷，与界面的 `data` 不是同一个概念
（声明项不画块，也没有绑定）。

### 12.5 界面文档与块公共字段

顶层：`{"title"?, "subtitle"?, "broadcasts"?, "blocks": [...]}`，也接受裸块数组。
`broadcasts` 是 `{表达式里的名字: 广播 id}`；内容有生成函数时，文档里这一张只补充
绑定用的名字（同名以文档为准）。

块（`Item`）公共字段：`kind`（必填）、`id`、`visible`、`action`、`children` / `child`，
以及写在任意属性名下的 `$bind`；其余是各 `kind` 自己的字段（文本 / 尺寸 / 颜色 / 控件 /
列表 / 表格 …）。客户端专属块的字段放在 `client` 下，库只当容器携带。

### 12.6 通用 overlay：`AgentxxOverlaySpec`（`open_overlay`）

`version` / `struct_size` / `type`（MERMAID / TEXT / DIFF / CUSTOM）/ `title` /
`payload` / `options_json`。CUSTOM 的 `payload` 就是 §12.5 的文档（对象或裸数组），
另外识别 `data`（整份进 `local.data`）；`options_json` 是通用界面选项字段（原名
`extra_json`），目前只有弹窗用到。其余三种类型的 payload 是文本，不支持绑定（§10）。

### 12.7 工具装饰与工具行

- 装饰（`update_tool_decor`）：`{"displayName", "summary", "data"?, "broadcasts"?, "items"}`；
  `items` 就是 §12.5 的块数组，`local = {surface:"decor", plugin, id: toolCallId, data}`。
  折叠头那行文字（`displayName` / `summary`）不支持绑定。
- 工具行（`agentxx.client.tool` 上的内容）：生成结果同样是 §12.5 的文档；
  `local.tool = {name,args,result,width,state}`，不再用六个 `agentxx.client.tool.*` 变量。

### 12.8 本次新增 / 变化的字段一览

| 位置 | 变化 |
|---|---|
| 文档顶层 | `vars` → `broadcasts` |
| `$bind` 对象 | 新增 `follow`（默认 `true`）；agentxx 不再写 `src`（共享库仍解析） |
| 内容注册（插件面） | `ContentSpec.deps` → `ContentSpec.broadcasts`；框架 `deps_json` 不变 |
| CUSTOM overlay payload | 新增 `broadcasts` / `data`；不再有 `args` |
| 装饰 payload | 新增 `broadcasts` / `data` |
| 界面选项 | `extra_json` → `options_json`（通用字段，目前只有 overlay 用） |
| 能力段 `bind` | 含义扩展到四种 surface（`bind` 字段不变；能力段另增 `values.*` / `slots.*`） |

### 12.9 旧名字对照

| 旧 | 新 | 说明 |
|---|---|---|
| `vars` | `broadcasts` | 同一个键名用在注册与文档里 |
| `deps`（插件面） | `broadcasts`（名字 → 广播 id） | 注册时仍写进框架的 `deps_json`（id 数组），宿主不用改 |
| `$bind.src` | （agentxx 不再写） | 共享库保留解析（deprecated）；新写法先用 `broadcasts` 起名 |
| 表达式 `payload` | （删除） | 与 `AgentxxOverlaySpec.payload` 不再重名 |
| overlay `args` | `data` | 求值时在 `local.data` |
| `extra_json` | `options_json` | 通用界面选项字段，目前只有弹窗用到 |

## 13. 与 musicxx / 共享库的关系

### 13.1 依赖事实

两个仓库用同一套子模块，但版本不同（本次核对）：

| 子模块 | agentxx | musicxx | 关系 |
|---|---|---|---|
| `cxx_pluginxx_ui` | `a2ec079` | `24e5bda` | musicxx 比 agentxx 新 1 个提交 |
| `cxx_pluginxx` | `bdb1375` | `1a255e0` | musicxx 落后于 agentxx |

musicxx 的用法：

- **C++ 侧**：链接 `cxx_pluginxx_ui_static`，并把 `pluginxx::ui` / `pluginxx_ui::kit`
  暴露给原生插件；宿主自己不用 `Document` / `AttrBind` / `BindEnv` / `resolveItem`
  （示例插件只用 `Json` / kit / `dumpItem`）。
- **Dart 侧**：Flutter 应用用共享的 `pluginxx_ui` Dart 包渲染插件界面；
  `MusicxxUiVariables.dart` 接三种变量，`ContentHub` 订阅 / 重绑定 / 重生成。
- **框架侧**：`PluginxxUiContentSpec.deps_json` 在 `js_engine.cpp` 与
  `musicxx_host_ui.cpp` 里直接读写，插件面叫 `deps`（数组）。

### 13.2 影响面与决策

| 本轮的改动 | 对 musicxx 的影响 | 处理 |
|---|---|---|
| `Document.vars` 改名 `broadcasts`、新增 `AttrBind.follow`；`src` / `vars` 仍能解析，`BindEnv` 字段名不动 | 不会（musicxx 只用 kit 与 `dumpItem`，不碰 `Document` / `AttrBind`） | 改一个字段名 + 加一个字段；旧写法照旧能解析 |
| `PluginxxUiContentSpec.deps_json` | **会，两个宿主文件直接用它** | **不改名、不改形状**；agentxx 的 kit 在插件面提供 `broadcasts`，只把 id 写进 `deps_json` |
| `UiSlotCatalog` 的变量清单与 `isKnownVariable()` | 不会（musicxx 用它登记 `musicxx.*` 变量） | 共享框架**不动**；agentxx 传空清单，`deps_json` 校验改成只告警 |
| `BroadcastRegistry::setDeclareCallback`（新增） | 不会 | 只加一个可选回调，不设回调时行为与今天一致 |
| `extra_json` → `options_json`、工具装饰、`local.tool` | 不影响 | agentxx 自有接口 |
| Dart 包（`bind.dart` / `value_runtime.dart` / `content_hub.dart`） | 不影响 | 本轮不改；它也没有 `$bind` / `vars` |
| 共享文档 | **要同步** | `$bind` 目前只在 CHANGELOG 里出现过；要补一节说明两种方言 |

### 13.3 两边的运行时不是同一套

musicxx 是两层值：

1. **构建期变量替换**（`bind.dart`）：任何值位置写 `{"var": "musicxx.song.name"}`，
   字符串里写 `"第 {musicxx.playlist.index} 首"`；解析前做一次纯 JSON 变换；
   取不到值时有 `default` 就用，没有就删掉这个键，并记一次 `missing`。
2. **每帧值表达式**（`value_runtime.dart`）：`{"kind":"smooth" / "tween" / "source" / …}`，
   由渲染层每帧求值。

变量分三种前缀：`musicxx.*`（应用状态）、`scope:musicxx.*`（按插槽限定的作用域，
沿链继承）、`plugin.<插件id>.*`（插件广播）。内容的 `deps` 是**完整变量 id 数组**（含 `scope:`），
变化时先重绑定、再串行重生成（只保留最新），有 `minIntervalMs`、`rev`、记忆化、
嵌套深度与循环保护。

agentxx 只有构建期一层：`$bind` 表达式 + `broadcasts` 名字表 + `local`。
两边的差别是能力差别，不是同一套模型的两个实现。

### 13.4 可借鉴 / 不借鉴

**可借鉴（以后做，不进本轮）**

- `missing` 日志：同一份内容只记一次"这个名字取不到值"（我们现在静默给 `null`）。
- 字符串插值 `{name}`：以后可以只给 `Text` / `Label` 的字符串位置做糖，
  内部翻成 `concat`；不要现在加第二种绑定语法。
- `ContentHub` 的引用计数订阅、记忆化、嵌套循环保护：watch 计数我们已经有，
  求值缓存与循环保护列为后续优化。
- `scope:` 链：等 UISlot 嵌套落地时参考，不急着改 `local`。

**不借鉴（本轮明确不做）**

- 每帧值表达式：本轮 §10 已列为不做；`$bind` 不要长成动画系统。
- 按完整 id 取值：我们的表达式需要短名字，所以保留 `broadcasts` 映射。

**不统一两端方言（本轮）**：把 `$bind` 引进来 Dart/musicxx 收益不大；把 `var` + 值表达式
引进 C++ 等于把动画系统搬进来。共享解析 / 模型 / kit，两套运行时并存；
下一任务按 §13.6 逐步统一。

### 13.5 musicxx 升级子模块时的检查清单

1. 拉共享仓库的新提交并重建；`cxx_pluginxx` 的 `deps_json` 没改，
   `musicxx_host_ui.cpp` / `js_engine.cpp` 不用改。
2. 查第三方原生插件是否用了 `Document` / `AttrBind` / `BindEnv` / `build::bind`：
   仓库内没有；`vars` 仍能解析，`src` 保留，旧的第三方插件不会因本次升级编译不过。
3. 共享 `CHANGELOG.md` 写一条：C++ 宿主方言改名，Dart 包不变。
4. Dart 应用与插件（`{"var":…}` / `deps`）不改；如果共享文档新增两种方言的说明，
   musicxx 文档链过去即可。

### 13.6 下一任务：与 musicxx 统一的路线

本轮只做"不挡路"的调整；统一留到下一任务，按下面顺序（先加后换）：

1. **补 C++ 的构建期变量层**：按 `bind.dart` 实现 `{"var": …}` 与字符串 `{id}` 插值；
   `UiVariableReader` 接上 `agentxx.*` 主程序变量与 `scope:agentxx.*`；
   `local` 逐步映射成 `scope:agentxx.*`（见下表），`$bind` 继续可用。
2. **补 C++ 的值运行时**：按 `value_runtime.dart` 实现 `source` / `smooth` / `tween` /
   `lfo` / 格式化 / 选择等节点；客户端（TUI/GUI）每帧驱动；能力段
   `values.expressions` 改 true。
3. **内容状态机升成 ContentHub 形状**：记忆化、循环保护、插槽作用域链；
   与 Dart 侧共用 fixtures。
4. **再决定 `$bind` 的长期位置**：agentxx 扩展（两边都不强依赖）或双方都实现；
   `src` / `vars` 别名在 musicxx 能安排一次共享库版本升级后删除。

`local` → `scope:agentxx.*` 的映射（下一任务按它迁）：

| 现在 | 下一任务 |
|---|---|
| `local.surface` | `scope:agentxx.surface` |
| `local.plugin` | `scope:agentxx.plugin` |
| `local.id` | `scope:agentxx.id` |
| `local.slot` | `scope:agentxx.slot` |
| `local.title` | `scope:agentxx.title` |
| `local.order` | `scope:agentxx.order` |
| `local.part` | `scope:agentxx.part` |
| `local.data` | `scope:agentxx.data` |
| `local.tool` | `scope:agentxx.tool` |
| `broadcasts` 的短名 | 仍可用；完整广播 id 可直接写进 `{"var": …}` |

兼容策略：

- musicxx 已发布：它的 `{"var":…}` / `deps` / `deps_json` 不改名；新增能力只加字段。
- agentxx 未发布：下一任务可以改 `local` 的写法，但同一轮里保留 `local` 作为别名，
  等文档与示例都迁完再删。
- 共享库：`$bind` 的 C++ 方言先作为"C++ 宿主扩展"存在，不在共享文档主路径；
  两边都实现后再升级为公共写法。
