# 计划：插件界面内容逻辑统一到 C++（内容运行时统一）

## 1. 背景

现在有两份内容运行时，同一套规则写了两遍：

- C++ `pluginxx::ui::ContentRuntime`（`cxx_pluginxx_ui`），agentxx 在用；
- Dart `ContentHub`（`cxx_pluginxx_ui/dart`），musicxx 的 Flutter 应用在用。

`resource/history/ui-arch-review3/index.md` §2.1 逐项列过两份的差别（插槽表归属、激活句柄、
变化类型、定时器、自省、`dispose`、求值结果、取值与订阅），上一轮结论是「两份实现 + 同一套
规则与夹具」，前提是「要彻底消掉 Dart 侧状态机成本太大、不建议现在动」。这一轮的前提变了：

- agentxx 的 GUI 将来也用 Flutter，会与 musicxx 共用渲染文件与界面逻辑，最终要做到「逻辑只写
  一遍」；
- musicxx 要把界面做厚（可选样式、浮层、嵌套插槽、按挂载生成），要么把 agentxx 那套主程序
  衔接再写一遍，要么先收进共享库；
- Flutter 渲染文件现在直接依赖 `ContentHub`（`ExternPluginUiSlots.dart` 50 处、
  `ExternPluginStore.dart` 21 处、`ExternAppCapabilities.dart` 10 处、
  `ExternPluginUiOverlay.dart` 7 处、`MusicxxUiContentTransport.dart` 6 处、
  `MusicxxUiVariables.dart` 6 处、`PluginRenderContent.dart` 2 处、
  `ExternPluginUiRenderer.dart` 2 处、`MusicxxUiSlots.dart` 2 处），agentxx GUI 想复用它们
  就得先拆开。

不做的代价：每加一个行为都要改两份，两端继续漂移；musicxx 与 agentxx 的界面差别会越拉越大；
agentxx GUI 只能另写一套内容通道。

## 2. 现状调查

### 2.1 现在分四层

| 层 | 位置 | 谁在用 |
|---|---|---|
| 存储 | `cxx_pluginxx` `pluginxx/host/ui_content.h`：`UiRegistry`（`entries_` / `contents_` / `pluginSlots_`）、`applyContentSpec`、`inheritContentResult`、`storeContentResult`（升 `rev`）、`contentsJson` / `contentJson`、`detachOwner`；`ui_slots.h` 的 `UiSlotCatalog`；`ui_generate.h` 的 `runUiGenerate` / `UiGenerateState` | agentxx、musicxx |
| 运行时 | `cxx_pluginxx_ui`：C++ `ContentRuntime`（`include/pluginxx/ui/runtime.h`、`src/runtime.cpp`）；Dart `ContentHub`（`dart/lib/src/content_hub.dart`，1604 行） | agentxx 用 C++；musicxx 用 Dart |
| 主程序衔接 | agentxx `client_plugin_ui_content.cpp`；musicxx `musicxx_host_ui.cpp` | 各自一份 |
| 渲染 | agentxx TUI：`agent_tui.cpp` 的 `pluginContentRender`、`content_cache.h` 的 `UiContentKey`、`status_bar.cpp`；musicxx Flutter：`ui/ExternPluginUiSlots.dart` 等 | 各自一份 |

### 2.2 C++ `ContentRuntime` 现在做什么（`pluginxx/ui/runtime.h`、`src/runtime.cpp`）

数据：`ContentRegistration{slot,itemId,plugin,id,title,subtitle,routes,inputs,watched,order,minIntervalMs,seq}`、
`ContentEntry{slot,itemId,plugin,id,order,rev,json,data,lastError,seq}`（`hasContent()` /
`hasError()`）、`ContentRequest{slot,itemId,plugin,id,context}`、`SlotInfo{kind,nestable,single}`、
`ContentChange{Kind: Registered / Unregistered / Result / PluginDetached / AllDetached}`。
`Options{slotOf,send,variables,pipeline,log,now,maxNesting=4}`。

- 查询：`registrationOf(slot,itemId)`、`contentsOf(slot)`、`entryOf`（没有结果时给占位条目）、
  `cachedEntryOf`、`cachedEntryCount`、`refsOf(itemId)`、`requestCount(itemId)`、
  `watchCount(id)`、`isActive(slot)`、`activeCount(slot)`；
- 激活：`activate(ActivateRequest{slot,parent,args,values,ids})` 返回 `Handle`；嵌套检查深度
  （`maxNesting`）、循环、`nestable`，不合法时 `scopeValid(handle)` 为假；`scopeOf(handle)`；
  `deactivate(handle)`（保留缓存）；
- 订阅：`syncSlotWatches` 按「每份内容的 `inputs` ∪ `watched` ∪ 结果引用 `refs.all`」重算，
  与已订阅的求差集，经 `watchMany` / `unwatchMany` 交给取值方（引用计数在运行时里）；
- 请求：`requestOne` 串行（进行中只记最新一份待发）、同一输入指纹不重复（`force` 除外）、
  `minIntervalMs` 未到点只记待发并定 `dueAt`；主程序按 `nextDueInMs()` 定定时器，到点调
  `pump()`；`shouldRequest`：`selectable` 只请求选中那份、`replace` 只请求排第一那份、
  `item` 不请求；
- 取值：`contextOf(reg)` 按 `inputs` 取值（`scope:` 走作用域，其余问 `ContentVariableReader`），
  拿不到时给 `null`；
- 变化：`applyChange`：`Registered`（覆盖注册保留旧缓存、重算订阅、激活时立刻请求一次）、
  `Result`（失败保留上一份只记 `lastError`；旧 `rev` 丢弃；写缓存后用
  `collectValueRefs` 扫结果引用并重算订阅；`finishRequest` 补发待发那一份）、
  `Unregistered`、`PluginDetached`、`AllDetached`；
- 渲染：`render(entry, handle|scope)` 记忆化键 = `rev` + 值指纹 + 作用域（`args`/`data`/`values`），
  值变化时由 `notifyVariableChanged(id)` 标脏，下次渲染再重读值；
  `DefaultContentPipeline` 同时留 `resolvedText()` 与 `calls()`（快照的 `json` 文本用）；
- 插槽形态取舍（`contentsOf`）：`replace` 只留一份、`selectable` 只留选中的、`pageBackground`
  按 `setRoute` 的路由选（显式路由优先，同级里注册靠后的覆盖），`insert` 全给；
- 监听：`addSlotListener(slot, fn)` / `removeSlotListener`；`dispose()` 清空注册、缓存、激活、
  监听与计数（之后还能继续用）。

### 2.3 Dart `ContentHub` 多出来或不一样的地方，逐项决定

| 项 | Dart 的做法 | 决定 |
|---|---|---|
| 插槽表 | `ContentHub` 自带 `SlotCatalogue`，收 `SlotDeclared` / `SlotRevoked` 两种变化 | 不补。插槽表归主程序（`UiRegistry.pluginSlots()` + `UiSlotCatalog`），运行时经 `Options::slotOf` 读，两个主程序都本来就有这张表 |
| `setBackgroundRoutes(itemId, routes)` | 给客户端与测试补声明路由 | 不补。路由只从注册（`ContentRegistration.routes`）来；musicxx 应用里没有调用（只有库测试用过） |
| `ContentEntry.updatedAt` / `bytes` | 结果时间、文本字节数 | 不补。musicxx 应用只用 `updatedAt` 拼“内容身份”判断失败记录是否过期（`PluginRenderContentEntry_c.identity`），改用 `rev`（每次成功结果 +1，语义相同）；自省要字节数时取 `json` 文本长度 |
| `autoPump` | `ContentHub` 自带 `Timer` | 不补。主程序按 `nextDueInMs()` 定定时器再 `pump()`：agentxx 的 `scheduleUiPump` 已这样做，musicxx 主程序也有 asio 定时器（`ctx_->io`） |
| `registrationsOf(slot)` | 按插槽列注册 | **补**。渲染器要列候选（`PluginRenderContentEntry_c.ofSlot`），自省也要（`ExternAppCapabilities` 的 `uiSlotInfo`）；C++ 现在只有 `registrationOf(slot,itemId)` |
| 激活后改作用域值 | 直接改 `SlotScope.values` 再 `requestUpdate` | **补** `updateScope(handle, args, values)`：改值 → 标脏 → 通知插槽 → 已激活的位置按需重发请求 |
| `dispose()` 之后 | 记 `_disposed`，之后 `pump` / 定时器不动 | 不补。C++ 的语义是「清空状态、可以继续用」，写进库文档；主程序都在退出时才调 |
| `requestCount` | 表 | C++ 已有 `requestCount(itemId)` |

### 2.4 agentxx 现在怎么用它

- `ClientPluginManager::uiRuntime()`（`client_plugin_ui_content.cpp` 1159 起）懒建运行时：
  `slotOf` **恒返回 `SlotInfo{"insert", true, false}`**（四个保留插槽不按形态取舍，画哪几份由
  声明项决定）；`variables` = `UiContentVariables`；`pipeline` = `DefaultContentPipeline`；
  `send` = `dispatchUiGeneration(itemId)`，失败就 post `finishUiGeneration(key, {}, kUiGeneratorUnavailable)`；
- `ensureUiRuntimeSlot(slot)`（1203）：常驻位置（状态栏 / Info / 插件自建）第一次注册可生成
  内容时自动激活；面板（`agentxx.client.panel`）按挂载：`attachUiSlot` / `detachUiSlot`
  （`attachUiSlotOnIo` 1246 / `detachUiSlotOnIo` 1257，引用计数）；
- `scheduleUiPump()`（1287）：`nextDueInMs()` → `asio::steady_timer` → `pump()`；
- `dispatchUiGeneration`（1314）→ `pluginxx::host::runUiGenerate`；`finishUiGeneration`（1365）：
  `storeContentResult` → `uiRuntime().applyChange(result(...))` → 补远端广播需求 →
  `publishUiContentSnapshot()` → `uiAdapter_->onContentUpdated` → `scheduleUiPump()`；
- `publishUiContentSnapshot()`（535）：`ClientUiContentView{…, json = resolvedText(), data, rev,
  document = uiRuntime().render(*entry, &scope.shared()), documentVersion, hasAnimation}`，
  条目按值复用；
- 变量：`UiContentVariables`（`client_plugin_manager.h` 1568 起）`read` 读客户端广播登记表、
  `watchMany` 把需求并进远端广播名单（`contentTopics_`），本端值变化走 `onBroadcastChanged`
  → `notifyVariableChanged(id)`；
- TUI：`pluginContentRender`（`agent_tui.cpp`）直接读 `content.document->blocks`，`UiContentKey`
  含 `rev` 与 `documentVersion`，`hasAnimation` 决定按帧重画；
- FFI（`ffi_client_plugin.cpp`、`ffi_api.h`）：`agentxx_ffi_client_ui_snapshot` 给 `entries` /
  `contents`（`rev`、`hasResult`，不含内容本体）、`agentxx_ffi_client_ui_content` 给
  `json`（求值后的文本）与 `data`、`agentxx_ffi_client_ui_request` 请生成一次；事件
  `content_registered` / `content_removed` / `content_updated`。
- 结论：agentxx 已经是「运行时在 C++、渲染读文档」的形态，是本计划要推广到的两个产品的目标形态。

### 2.5 musicxx 现在怎么做

- 主程序 `musicxx_host_ui.cpp` 只做存储与生成派发，没有运行时：
  `registerUiContent` / `unregisterUiContent` / `pushUiContent` 写 `pluginxx::host::UiRegistry`
  （`applyContentSpec` + `inheritContentResult`）；`runUiContent` 原生走
  `resolveInstance` + `dispatchToPlugin` + `runUiGenerate`，JS 走 `engine->requestUiContent`；
  `finishUiGeneration` 写 `storeContentResult` 并推事件；`uiLastContext_` 记最近一次上下文；
- 事件（`MusicxxHostManager::pushEvent`，`musicxx_host.cpp` 795 起，进事件队列给 Dart）：
  `musicxx.ui.changed`、`musicxx.ui.contents`（单条 register / unregister / detach）、
  `musicxx.ui.content`（一次生成结果）、`musicxx.ui.slots`；
- Dart 能调的主程序 op（`lib/src/manager.dart` 的 `MusicxxPluginRequests.submit`）：
  `ui.snapshot`、`ui.contents`、`ui.slots`、`ui.request`（请生成一次，结果从事件回）；
- Dart 应用 `ExternPluginStore.dart`：`uiTransport` = `MusicxxUiContentTransport.dart`，
  `uiHub` = `ContentHub(slots: MusicxxUiSlotTable_c.catalogue, variables:
  MusicxxUiVariableReader_c.instance, transport: uiTransport, pipeline:
  ExternPluginUiPipeline_c.create(), log: …)`；`_attachRenderSlotHub` 给 5 个渲染插槽加监听；
  `_rebindRenderSlotHubs` 把 hub 交给 `MusicWarp*Registry` / `PageBackgroundRegistry`；
- `MusicxxUiContentTransport.dart`：把上面的事件翻成 `ContentRegistered` /
  `ContentResultChange` / `PluginDetached` 等变化；`requestContent` 调
  `plugins.requestUiContent(itemId, context)`；`syncAll()` 用整表；
- 渲染耦合点（`uiHub` / `ContentHub` 出现次数）：`ExternPluginUiSlots.dart` 50、
  `ExternPluginStore.dart` 21、`ExternAppCapabilities.dart` 10、`ExternPluginUiOverlay.dart` 7、
  `MusicxxUiContentTransport.dart` 6、`MusicxxUiVariables.dart` 6、`PluginRenderContent.dart` 2、
  `ExternPluginUiRenderer.dart` 2、`MusicxxUiSlots.dart` 2；另外约 17 个页面、注册表与 Store 文件
  （`MusicWarp*Registry.dart`、`PageBackgroundRegistry.dart`、`PageBackgroundView.dart`、
  `ExternPluginViewPage.dart`、`SearchPage.dart`、`SearchPluginResult.dart`、
  `Playing*View.dart`、`ThemeStore.dart` 等）通过 `extern_plugin_s.uiHub` 间接使用；
- 管线：`ExternPluginUiPipeline.dart` 的 `ensureMusicxxUiBlocks()` 与
  `ExternPluginUiPipeline_c.create()`（`DefaultContentPipeline(capabilities: caps(),
  normalize: …, requireDocument: true)`）；`ExternPluginUiCaps.dart` 的 `caps()` 与
  `adaptDocument`；
- 插槽形态：Dart 用 `SlotKind` 枚举（`item` / `insert` / `replace` / `selectable` /
  `pageBackground` / `page` / `overlay`），`nestable = insert | replace`；主程序 `UiSlotCatalog`
  只存 kind 文本，由 `kKnownUiSlots` 生成。

### 2.6 JS 兼容的边界（已核实）

- JS 插件的订阅走 `musicxx.broadcast.subscribe` → 主程序 `PluginxxBroadcastsIface::subscribe_broadcast(_ex)`
  （`js_engine.cpp` 3336 起），只能订广播表里的频道；
- `musicxx.ui.changed` / `contents` / `content` / `slots` 走 `pushEvent` 进事件队列给 Dart，
  不是广播频道，JS 订阅不到 → 这些事件的形状变化不影响 JS 插件；
- 不能动：`js_engine.cpp` 给 JS 的名字与形状（`inputs` / `deps`、`subtitle` / `depict`、
  `shortId` / `short` 双写双读）、`musicxx_ui_kit.js`、`musicxx.ui.*` 能力的调用与返回形状
  （`musicxx.ui.item` / `musicxx.ui.content` / `musicxx.ui.slot`）；
- 插件在注册内容时写的 `inputs` 里的变量 id 也是插件可见的，不能改名。

### 2.7 变量值从哪里来（迁移的关键约束）

- agentxx：值都在 C++（客户端状态、广播登记表、远端 `broadcast_watch`），`UiContentVariables`
  直接读；
- musicxx：全局变量的值都在 Dart（`MusicxxUiVariableSources_c`），但**都发布到主程序的广播表**
  （`extern_plugin_s.host.broadcasts.publish(id, value)` → FFI
  `musicxx_extern_plugin_broadcast_publish`，`cache: latest` 保存当前值）；插件变量 `plugin.*`
  也在主程序广播表；与能力同名、不能占频道的变量（`musicxx.player.speed` 这类，
  `_isChannelBacked` 为假）只在 Dart 现算；
- `scope:musicxx.*` 由挂载点传（`activate(…, values:)`）。

→ 结论：musicxx 的主程序可以在 C++ 里直接用广播表的当前值实现
`ContentVariableReader`，**不需要新开一条取值通道**；只有「没有同名广播频道」的少数量要处理
（先核清单，见 §3.2）。

## 3. 方案

### 3.0 目标结构

```
 插件（原生 / JS）
        │ 注册 / 注销 / 推送 / 生成回调
        ▼
 ┌──────────────────── cxx_pluginxx_ui_host（新，共享的主程序衔接层） ────────────────────┐
 │  UiRegistry（存储） + ContentRuntime（状态机） + 生成派发 + pump 定时 + 变量读取         │
 │  读出：求值后的 JSON 文本、文档对象、documentVersion、hasAnimation、data、error          │
 └───────────────────────────────────────────────────────────────────────────────────────┘
        ▲ agentxx ClientPluginManager                    ▲ musicxx MusicxxHostManager
        │                                                │
   TUI（进程内读 Document）                        FFI（op + 逐条增量事件）
   agentxx GUI（FFI，将来）                        Flutter 渲染（解析 → 适配 → 渲染）
```

- 只有一个状态机（C++ `ContentRuntime`）；只有一个主程序衔接（新目标）；
- 求值在 C++；渲染器只做「解析 → 适配 → 渲染」；
- 同进程的渲染器（TUI）读共享的 `Document` 对象；跨进程的渲染器（Flutter）拿求值后的文本
  与版本号。

### 3.1 内容条目的数据形状（主程序 → 渲染器，一份内容一条）

| 字段 | 含义 |
|---|---|
| `itemId` | 内容全名 `plugin.<插件 id>.<短 id>` |
| `plugin` | 插件 id |
| `slot` | 插槽全名 |
| `title` / `subtitle` | 列表里显示的名字（注册时给，未生成时也有） |
| `order` / `seq` | 排序（`order` 小的在前，同 `order` 按注册顺序） |
| `rev` | 结果版本：每次成功结果 +1，失败不增 |
| `documentVersion` | 文档版本：每换一份求值后的文档 +1，版本不复用 |
| `json` | **求值后**的界面描述文本（`{"var": …}`、`$bind`、插值都已换好值） |
| `data` | 同一次结果的附带数据 |
| `hasAnimation` | 有没有随时间变化的内容（渲染器据此决定是否按帧重画） |
| `error` | 最近一次生成失败的原因（空 = 没有失败）；失败时 `json` 还是上一次成功那份 |

规则：

- 字段只增不改、不改名；读者忽略不认识的键；要删字段时等所有渲染器都改完；
- `json` 永远是求值后的，渲染器不再取值、不再做绑定求值；
- 注册候选（选择列表、设置页、自省用）另给一份：`itemId` / `plugin` / `slot` / `title` /
  `subtitle` / `order` / `seq` / `rev` / `routes` / `minIntervalMs` / `inputs`。

### 3.2 变量来源与订阅

- agentxx：不变（`UiContentVariables` 读客户端广播登记表；`watchMany` 并进远端需求；
  值变化 `notifyVariableChanged`）。
- musicxx：主程序在 C++ 里实现 `ContentVariableReader`：
  - `read(id, scope)`：`scope:*` 走运行时给的作用域（库已有 `readScopeValue`）；其余读主程序
    广播表的当前值（`plugin.*` 与全局变量都在表里）；
  - `watch` / `watchMany` / `unwatchMany`：在主程序广播表上订阅 / 退订（或记一张需要的 id 表），
    不新开取值通道；
  - 值变化：广播发布的地方对这个 id 调 `notifyVariableChanged(id)`（只在有人订阅时做）。
- 缺口（待核实）：`_isChannelBacked` 为假的变量（与能力同名、不能占频道的，例如
  `musicxx.player.speed`）。先核对清单（`kMusicxxUiVariables` 与广播声明求差集）：
  - 若为空：无事；
  - 若不为空：推荐给它们补一条只在主程序内部用的广播频道（`musicxx.value.<名字>`），
    Dart 照现在的方式发布，变量 id 不变（插件看到的 id 不能改）；不推荐每次取值都往返一次。

### 3.3 性能设计

- 求值只在需要时：运行时按 `rev` + 引用值 + 作用域记忆化（没脏不重读值、不算指纹）；
  主程序只在挂载的插槽上取文档（agentxx 的面板按挂载激活；musicxx 由 Dart 的挂载点
  `ui.activate` 驱动），没挂载的位置不生成、不求值、不推送；
- 跨进程只推变化：按 `itemId` + `documentVersion` 比较，只发变了的条目与删掉的条目；
  同一插槽的多次变化合成一次推送（同一帧内，默认 16 ms，可配置）；没激活的插槽不推；
- 两条重画路径分开：`inputs` 变化才请插件重新生成（受 `minIntervalMs` 约束，串行、只保留最新
  一份待发）；只用于重画的值变化不请插件，只重算文档；
- 值在源头节流：Dart 现在就对进度变量节流（200 ms 一次）；主程序在 FFI 出口合并一帧内的多次
  变化；
- 大文档（上限接近 1 MiB）：只在变化时推一次；Dart 侧按 `documentVersion` 缓存解析与适配
  结果，不每帧重新解析（现在 `renderDocument` 也是按 `rev` + 值 + 作用域记忆化的）；
- 同进程渲染器（TUI）读共享 `Document` 对象，不重新解析、不序列化；
- 动画（`Spinner` / `Collapse.loading` / 着色器 / 频谱）走渲染器自己的帧，不进内容文档的求值
  路径；`hasAnimation` 只回答“有没有”；
- 观测：`requestCount` / `watchCount` / `activeCount` 已有；FFI 出口加两个计数（推送条数、
  字节数）供排障与回归；
- 高频值（进度、频谱）如果被插件内容绑定，见 §6.2 未决问题 3。

### 3.4 扩展与兼容规则（以后加字段、加能力时不丢现有插件的兼容）

| 层 | 规则 |
|---|---|
| 插件 spec 结构体（`PluginxxUi*Spec`） | 不动 `version` / `struct_size` / `flags`；新字段加在表尾，读时按 `version` 判有没有（上一轮复查已否掉“删 version”）；插件用旧结构体照样能用 |
| 内容 JSON（描述层） | 沿用库的「只增不改，语义变了换新名字」+ `uiApiVersion`；新组件走 `schema/` 生成物；解析器忽略不认识的块与字段 |
| 新功能开关 | 走能力段（`caps`，例如 `values.bind`）：渲染器声明自己会什么，适配与运行时按能力决定行为，旧渲染器不声明就不启用 |
| 主程序 → 渲染器的条目（§3.1） | 只加字段、不改名、不删；读者忽略不认识的键；`documentVersion` / `rev` 语义不变 |
| C++ 结构体 | `ContentRegistration` / `ContentEntry` / `Options` 只加字段（新字段给默认值）；`ContentChange::Kind` 新值加在末尾，主程序的 `switch` 要写 `default: 忽略`；`ContentVariableReader` 新方法给默认实现 |
| Dart 渲染侧接口 | 新方法给默认实现或新接口；渲染目录（`pluginxx_ui` Dart 包）只放与渲染有关的模型（解析、适配、尺寸、`SlotChoice`） |
| JS 桥（`js_engine.cpp`） | 保持双写双读；主程序内部结构怎么改都不动 JS 看到的形状；新字段要加的话同样双写 |

### 3.5 分步实施

每步单独提交；第 1 至 3 步不改变现有插件与渲染器的行为（第 3 步只新增 op 与事件）。

#### 第 1 步：C++ 运行时补齐（`cxx_pluginxx_ui`）

改动：

- `include/pluginxx/ui/runtime.h`、`src/runtime.cpp`：
  - 新增 `std::vector<ContentRegistration> registrationsOf(std::string_view slot) const`
    （按 `order` / `seq` 排）；
  - 新增 `bool updateScope(Handle handle, const utilxx_base::Json& args, const utilxx_base::Json& values)`
    （只对有效句柄生效：改值 → 这个插槽的内容标脏 → 通知插槽 → 已激活就按需重发请求）；
  - 头文件注释补上 `dispose()` 的语义（清空，之后可继续用）与 `registrationsOf` 的用途。
- `tests/test_runtime.cpp` 新增用例：`registrationsOf` 的排序与内容；`updateScope` 改值后
  重算 / 重发、无效句柄返回 false。
- `docs/integration.md` §2.8 补这两条。

验证：独立构建 `cxx_pluginxx_ui_tests`（上一轮实测 148 项）+ `cd dart && dart test`（211 项）
全过；Dart 侧这步不改。

#### 第 2 步：共享的主程序衔接层（新目标 `cxx_pluginxx_ui_host`）

改动（`cxx_pluginxx_ui` 仓库）：

- 新目标 `cxx_pluginxx_ui_host`（静态库；`find_package(cxx_pluginxx QUIET)` 找不到就不构建），
  头文件 `include/pluginxx/ui/host/content_host.h`，类 `pluginxx::ui::ContentHost`；
- `ContentHost` 负责（接口草案）：
  - 注册面：`registerContent(plugin, pluginId, spec, err)`、`unregisterContent`、
    `pushContent`、`detachPlugin`（内部写 `UiRegistry` 再 `applyChange`）；依赖校验留回调
    （广播是否已声明 / 是否属于本插件，两家规则不同）；
  - 激活面：`activate(slot, ids, args, values, parentHandle)`、`deactivate`、`updateScope`、
    `setSelected`、`setRoute`、`requestUpdate`；
  - 读面：`registrationsOf(slot)`、`effectiveContents(slot)`（生效的条目 + 求值结果）、
    `rendered(itemId)`（`json` 文本 / `document` 共享指针 / `documentVersion` /
    `hasAnimation` / `data` / `error`）；
  - 请求面：`setGenerateCallback(fn)`（入 `ContentRequest` 与完成回调）、
    `setPumpScheduler(fn)`（主程序到点调 `pump()`）、`pump()`；
  - 变量面：`setVariables(ContentVariableReader*)`、`notifyVariableChanged(id)`；
  - 通知面：`addSlotListener`、`addContentListener`；
- `BroadcastVariableReader`（通用实现，基于 `pluginxx::host::BroadcastRegistry`：`read` 读
  最新值；`watchMany` / `unwatchMany` 交给主程序回调；值变化由主程序调 `notifyChanged`）。
- agentxx 改用（`client_plugin_ui_content.cpp`）：`uiRuntime()`、`ensureUiRuntimeSlot`、
  `attachUiSlotOnIo` / `detachUiSlotOnIo`、`scheduleUiPump`、`dispatchUiGeneration`、
  `finishUiGeneration` 的数据部分改调 `ContentHost`；`publishUiContentSnapshot` 与
  `ClientUiSnapshot` 留在 agentxx（快照类型是 agentxx 自己的）；`UiContentVariables` 改为基于
  `BroadcastVariableReader`，远端广播需求那部分留在 agentxx。

验证：agentxx 构建 `agent\script\windows_debug_build.bat --quick lib test`；
`agentxx_test --log-level warn client_plugins plugin_sdk ui_items ui_snapshot tui_ui_items`
（上一轮实测 1181 / 143 / 117 / 22 / 334），再跑一次全量。

#### 第 3 步：musicxx 主程序接入

改动（musicxx 包）：

- `src/host/musicxx_host_ui.cpp` / `musicxx_host.h`：
  - 建 `ContentHost`；`slotOf` 由 `catalogOf()`（`kKnownUiSlots` 的 kind）与
    `uiRegistry_.pluginSlots()` 给出：`kind` 取表里的文本，`nestable` 按 `insert` / `replace`
    填（与 Dart 的 `SlotSpec.nestable` 一致），`single` 照 `kind != insert` 填
    （运行时目前没用它）；
  - 注册 / 注销 / 推送 / 声明插槽写 `uiRegistry_` 后调 `ContentHost`；
  - 生成派发改成 `ContentHost` 的生成回调（内部仍走现有 `runUiGenerate` / JS
    `engine->requestUiContent`）；现有 `ui.request` op 留作强制刷新与兼容；
  - 变量 reader：读主程序广播表（§3.2）；`watchMany` 记下需要的 id；广播发布处调
    `notifyVariableChanged`；
  - pump 定时器：asio `steady_timer` + `nextDueInMs()`；
- 新 op（`musicxx_host_tables.cpp` 注册 + `musicxx_extern_plugin_api.h` 导出 + ffigen 重新
  生成绑定 + `lib/src/manager.dart` 包装）：
  - `ui.activate`：入 `{slot, ids?, args?, values?, parent?}`，回
    `{handle, valid, items:[§3.1 的条目…], slotVersion}`；
  - `ui.deactivate`：入 `{handle}`；
  - `ui.updateScope`：入 `{handle, args?, values?}`；
  - `ui.setSelected`：入 `{slot, itemId}`；`ui.setRoute`：入 `{slot, route}`；
  - `ui.registrations`：入 `{slot}`，回注册候选列表；
  - `ui.requestUpdate`：入 `{slot, ids?}`；
- 新事件 `musicxx.ui.slot`（名字待定）：`{slot, slotVersion, items:[只发变化的条目],
  removed:[itemId…]}`，只在有激活的插槽时推；现有 4 个 `musicxx.ui.*` 事件与 3 个 `ui.*` op
  的形状不变；
- `lib/src/events.dart` 加事件类型。

验证：`pwsh -NoProfile -File tools/build_native.ps1 -Config Debug -WithTests`；
`.native/output/windows-x64-debug/bin/musicxx_extern_plugin_test.exe .native/output/windows-x64-debug/plugins`
（上一轮 573 项，1 项既有失败）与 `musicxx_pluginxx_test.exe`（381 项）；`src/tests/test_host.cpp`
加 op 与事件用例。

#### 第 4 步：Dart「内容来源」接口 + Flutter 渲染与 `ContentHub` 解耦

改动：

- `cxx_pluginxx_ui/dart/lib/src/content_source.dart`（新，导出）：
  - `PluginUiSlotHandle`（`valid` / `dispose()` / `updateScope(args, values)`）；
  - `PluginUiContentItem`（§3.1 的字段 + 取解析结果的方法）；
  - `abstract class PluginUiContentSource`：`candidatesOf(slot)`、`contentsOf(slot)`、
    `activate(slot, {ids, args, values, parent})`、`deactivate(handle)`、
    `updateScope(handle, args, values)`、`requestUpdate(slot, {ids})`、
    `setSelected(slot, itemId)`、`setRoute(slot, route)`、`addSlotListener` /
    `removeSlotListener`、`isActive(slot)`；
  - `ContentHubContentSource implements PluginUiContentSource`（包住现在的 `ContentHub`，
    过渡用）；
- musicxx 应用渲染文件改造（只认接口，不认 `ContentHub`）：
  - `render/PluginRenderContent.dart`：`PluginRenderContentEntry_c.ofSlot(PluginUiContentSource source, String slot)`；
  - `ui/ExternPluginUiSlots.dart`：`hub` → `source`，`SlotScope` → `PluginUiSlotHandle`，
    `buildContentBlocks(source:, handle:, entries:, …)`，`ExternPluginUiSlotView_c` /
    `PluginUiReplaceSlots_c` / `ExternPluginNestedSlotView_c` 的字段与 `_activate`；
  - `ui/ExternPluginUiOverlay.dart`、`ui/ExternPluginUiRenderer.dart`；
  - 另外读 `uiHub` 的文件：`ExternPluginStore.dart`（`uiHub` → `uiSource`）、
    `ExternAppCapabilities.dart`（自省改调 `candidatesOf` / `contentsOf`）、
    `SearchPluginResult.dart`、`ExternPluginViewPage.dart`、`PageBackgroundView.dart`、
    `SearchPage.dart`、`MusicWarp*Registry.dart`、`PageBackgroundRegistry.dart`、
    `Playing*View.dart`。

验证：`flutter test test/modules/extern_plugin_test.dart`（上一轮 176 项，1 项既有失败）、
`flutter test test/ui_model_test.dart`、`flutter analyze`（改动文件无新问题）。

#### 第 5 步：musicxx 应用切到主程序内容（C++ 运行时）

改动：

- 新增 `HostPluginUiContentSource implements PluginUiContentSource`（第 3 步的 op 与
  `musicxx.ui.slot` 事件；启动与重连用 `ui.contents` / `ui.slots` 整表）；
- `ExternPluginStore.dart`：`uiSource` 换成 `HostPluginUiContentSource`；删
  `MusicxxUiContentTransport.dart`；
- `ui/ExternPluginUiPipeline.dart`：只剩「规范化 → 解析 → 适配」，不再绑定求值；
- `MusicxxUiVariables.dart`：删 `MusicxxUiVariableReader_c`；`MusicxxUiVariableSources_c` 的
  发布逻辑保留（值已发到主程序广播表），`watch` / 组监听按 §3.2 结论精简；非频道变量按 §3.2
  的缺口处理；
- 删 Dart 状态机：`content_hub.dart`、`slot.dart` 的 `SlotCatalogue`，以及不再有人用的
  `bind.dart` / `value_runtime.dart`（是否全删取决于 §6.2 未决问题 3）；
- 测试：`test/modules/extern_plugin_test.dart` 按新接口改写（删掉 `ContentHub` 相关用例）。

验证：同第 4 步，加手工检查（§5.4）。

#### 第 6 步：agentxx GUI 的内容通道（FFI）

改动：

- 复用 `ContentHost`；新增 FFI 能力组（按 `AGENTS.md` §3.7：具名导出 + 同名 op +
  `ffi_symbols.map` + `docs/zh-cn/design/ffi.md` + `agent/ffi/dart/ffigen.yaml` + 示例）：
  `agentxx_ffi_client_ui_activate` / `_deactivate` / `_update_scope` / `_set_selected` /
  `_set_route` / `_registrations`，以及按插槽的增量事件（或给现有 `content_updated` 加上
  `documentVersion` 与 `slot`）；
- 现有 9 个 `agentxx_ffi_client_ui_*` 符号保留，形状只增不改；导出符号数 27 若变化，同步改
  `AGENTS.md` §3.7 与 `ffi.md`。

验证：`agentxx_test --log-level warn`（ffi 模块与全量）、`boundaries`。

#### 第 7 步：清理与文档

- 文档：`docs/zh-cn/design/ui-layer.md` §8.5 删「两端内容运行时的差异」段，改成「内容运行时
  只有一份（C++）」；`docs/en/design/ui-layer.md` 同步；`cxx_pluginxx_ui/docs/integration.md`
  §2.8 的「两端共同部分与差异」段改写；musicxx `docs/plugin-ui.md` / `docs/plugin-api.md` /
  `docs/plugin-native-api.md` 更新；`AGENTS.md`（FFI 符号数变化才改）；
- 夹具：`fixtures/content-runtime-basic.json` 归 C++ 测试；Dart 夹具测试随 `ContentHub` 删掉
  或改成只测解析 / 适配。

## 4. 边界与兼容

### 4.1 不动的部分

- 插件面：`pluginxx/api/ui.h` 的 `PluginxxUi*Spec`、`PluginxxUiIface` 本轮不改；内容 JSON
  描述层「只增不改」；
- JS 面：`js_engine.cpp` 给 JS 的名字与形状、`musicxx_ui_kit.js`、`musicxx.ui.*` 的调用与
  返回形状、`musicxx.broadcast.subscribe` 的频道清单；
- 插件注册内容时写的变量 id 不能改名；
- agentxx TUI 的渲染与缓存键（`rev` / `documentVersion` / `width` / `formVersion` /
  `uiVersion` / `registry` / `frame`）不变。

### 4.2 可以改的部分

- 主程序到 Dart 的事件 JSON：保留现有 4 个 `musicxx.ui.*` 事件，新增 `musicxx.ui.slot`；
- `musicxx_extern_plugin_api.h` 的 Dart 绑定接口：只加不改；
- `pluginxx_ui` Dart 包的 `ContentHub` 一族（删）；
- `agentxx_ffi_client_ui_*`：只加不改。

### 4.3 兼容期

- 第 4 步之后、第 5 步之前，musicxx 应用有两条实现（`ContentHubContentSource` /
  `HostPluginUiContentSource`），共用同一份接口与同一批测试；切换时用 Store 里的一个字段；
- 内容只在内存里，不涉及旧数据；插件注册、内容 JSON、事件都在插件运行期重建。

### 4.4 文档更新清单

`docs/zh-cn/design/ui-layer.md`、`docs/en/design/ui-layer.md`、`docs/zh-cn/design/plugins.md`
（若提到 Dart 运行时）、`cxx_pluginxx_ui/docs/integration.md`（§2.8、§8）、
musicxx `docs/plugin-ui.md` / `docs/plugin-api.md` / `docs/plugin-native-api.md`、
`AGENTS.md`（FFI 符号数 / 接口表数量若有变化）。

## 5. 验证

### 5.1 库（`cxx_pluginxx_ui`）

- 独立构建 `cxx_pluginxx_ui_tests`（CMake Ninja + vcvars64 临时目录，`CMAKE_PREFIX_PATH`
  指 agentxx 安装前缀与 boost / OpenSSL 构建目录）；
- `cd dart && dart test`（第 5 步之前一直要保持全过；第 5 步之后只测解析 / 适配）。

### 5.2 agentxx

- `agent\script\windows_debug_build.bat --quick lib test`；提交前跑一次完整构建；
- `agentxx_test --log-level warn`（全量，上一轮实测 `passed=45357 failed=0`）；
- 改到 FFI 时：`agentxx_test --log-level warn` 的 ffi 模块 + `boundaries`（规则 7/8/10/15）。

### 5.3 musicxx

- `pwsh -NoProfile -File tools/build_native.ps1 -Config Debug -WithTests`；
- `musicxx_extern_plugin_test.exe .native/output/windows-x64-debug/plugins`（既有失败：
  `切换后设置页显示的速率随之变化`）、`musicxx_pluginxx_test.exe`；
- 包内 `flutter test test/ui_model_test.dart`；应用 `flutter test test/modules/extern_plugin_test.dart`
  （既有失败：`ExternPluginPlatform_c（平台能力）不可用原因…`）；
- 改到 `musicxx_extern_plugin_api.h` 时重新 `dart run ffigen --config ffigen.yaml`。

### 5.4 手工检查

- agentxx TUI：状态栏项、Info 段落、面板 tab 打开 / 关闭（挂载才生成）、内容注册与撤销、
  插件禁用后内容消失、生成失败保留上一份、有动画的块按帧重画、无动画的块不重画；
- musicxx Flutter：页面背景（按路由挑）、可选样式插槽（候选列表、选中、切换）、浮层、
  嵌套插槽（深度上限 / 循环时画 fallback）、插件停用后回退内置界面、着色器不可用时的回退、
  设置页候选列表在没生成时也能显示名字。

### 5.5 性能检查

- 同一份内容在值没变时多次取文档：文档指针 / `documentVersion` 不变、不重新求值；
- 跨进程：一帧内的多次值变化只推一次；没激活的插槽不产生推送；推送条数与字节数（§3.3 的
  两个计数）；
- 大文档（接近 1 MiB）与高频值（进度、频谱）下的推送频率与耗时；
- 内存：注销 / 停用 / 卸载后缓存条目归零（`cachedEntryCount`）。

## 6. 风险

### 6.1 风险与处理

| 风险 | 处理 |
|---|---|
| 迁移期两条路径行为不一致 | 第 4 步的接口只有一套实现，`ContentHubContentSource` 与 `HostPluginContentSource` 跑同一批用例；切换前对比同一插槽的条目字段 |
| 值不在 C++（musicxx 非频道变量） | 先核清单（§3.2）；补内部广播频道或小的取值 op |
| 高频值跨进程流量变大 | 源头节流 + 出口合并 + 只推激活的插槽；超出预算时让这一小类值由渲染侧本地求值（保留 Dart 最小子集，见未决问题 3） |
| 线程模型 | 运行时只在主程序 io / 框架线程上动；新 op 走现有的 `submitOnHostThread` 投到同一线程；两边都不允许同步等对方 |
| 内存（文档缓存、Dart 解析缓存） | 缓存按内容记，注销 / 卸载时清（运行时已做）；FFI 端 Dart 按 `documentVersion` 缓存并限制条目数 |
| 生成失败、插件不回 | 保留上一份内容 + `error` 字段；`runUiGenerate` 已保证请求只完成一次；`ui.request` 兼容入口不做重试 |
| 新层（`ContentHost`）没被两个主程序都用上 | 第 2 步先让 agentxx 改用它，再让 musicxx 用；否则只服务一方，等于没共享 |
| 破坏 Dart 包的纯 Dart 特性 | 第 5 步删掉状态机后，`pluginxx_ui` Dart 包只剩解析 / 适配 / 模型，不依赖原生库 |
| 每步回滚 | 每步单独提交；第 4 步之后应用能切回 `ContentHubContentSource`；第 5 步的切换开关保留一个版本周期 |

### 6.2 未决问题（等确认）

1. 共享的主程序衔接层放哪里、叫什么、是否本轮就做（推荐：放在 `cxx_pluginxx_ui` 仓库，新目标
   `cxx_pluginxx_ui_host`，头文件 `pluginxx/ui/host/content_host.h`，类
   `pluginxx::ui::ContentHost`）。
2. Dart `ContentHub` 是否直接删除（推荐删，只留解析 / 适配 / 模型）；`bind.dart` /
   `value_runtime.dart` 是否全删，取决于问题 3。
3. 高频值（进度 `musicxx.player.positionMs`、频谱 `musicxx.spectrum.level`）被插件内容绑定时：
   走「值变化就推整份求值文本」（实现简单，流量取决于文档大小与合并间隔），还是让这一小类值
   保留渲染侧本地求值（Dart 保留绑定求值的最小部分）。推荐先用前者 + 合并，量出推送字节数
   再定。
4. musicxx 非频道变量（`musicxx.player.speed` 这类）的清单有多少；补内部广播频道还是加一个
   取值 op（推荐补频道）。
5. 第 6 步（agentxx GUI 的 FFI 内容通道）本轮做还是等 GUI 开工时做。
6. musicxx 现有 4 个 `musicxx.ui.*` 事件在切到 C++ 运行时后是否全部保留（候选列表与设置页
   还要用 `musicxx.ui.contents` / `ui.slots`，推荐全留）。
