# 插件界面架构复查（批次 A–F 之后）

## 基准

- 日期：2026-12-15
- 提交：`0869d0d6`
- 难度：C
- 分类：调研

## 目标

- 复查 agentxx、musicxx 与共享库（`cxx_pluginxx_ui` / `cxx_pluginxx` host 界面部分）的插件界面渲染架构：
  1. 已经有的重复实现、批次 A–F 加了却没用上的能力；
  2. 性能热点与容易出错的地方；
  3. 可以继续下沉 / 合并到依赖库的部分；
  4. 依赖库里有没有某个项目特化的代码、注释或设计，需要迁出去。

## 状态

- 已完成（只做审查，没有改代码）。

## 范围

- 共享库：`agent/third_party/cxx_pluginxx_ui/{include,src,dart/lib}`、
  `agent/third_party/cxx_pluginxx/{include/pluginxx/host,src}/ui_{content,slots}.{h,cpp}`；
- agentxx：`agent/lib/src/plugin/client_plugin_{manager,ui_content,ui_binding,manager}.cpp`、
  `client_ui_surface.*`、`agent/lib/include/agentxx/plugin/{client_ui_content.h,ui_variables.h}`、
  `agent/client/src/io/tui/{ui_components,ui_value_runtime,agent_tui,plugin_ui_items}.cpp`；
- musicxx 包：`src/host/musicxx_host_ui.cpp`、`lib/src/ui.dart`；
- musicxx 应用：`lib/plugin/externPlugin/{ExternPluginStore,MusicxxUiContentTransport,MusicxxUiSlots,MusicxxUiVariables}.dart`、
  `ui/{MusicxxUiContentPipeline,ExternPluginUiSlots}.dart`。

## A. 问题与待优化

### A1 内容运行时的通知链路在 agentxx 没接上，主程序自己又写了一遍

- 现状：agentxx 里没有任何地方调用 `ContentRuntime::notifyVariableChanged` / `addSlotListener` /
  `setWatchedInputs` / `setSelected` / `setRoute`（`git grep` 只命中注释）。
- 主程序自己维护 `contentTopics_`：`client_plugin_ui_content.cpp:401 refreshContentTopics` 用
  `ui::refsOfDocument(lastJson)` 算 `all` / `live`，加上 `content.inputs()` 算 `input`；
  `client_plugin_manager.cpp:4454 onBroadcastChanged` 每个广播变化都扫一遍全部内容，命中的重发快照并比较前后
  JSON 文本。
- 运行时里 `Impl::syncSlotWatches`、`depsOf`、`liveOf`、`applyResult` 里的 `collectValueRefs` 做的是同一件事
  （`runtime.cpp`）。同一条内容引用到的值被 `refsOfDocument` 与 `collectValueRefs` 各算一遍。
- 影响：两套“哪些值影响哪条内容”的规则会分叉；批次 A 做出来的自动订阅在 agentxx 只用来喂远端需求
  （`appendRuntimeWatchDemand`），没有用在真正的“值变了重画/重生成”上。
- 建议：广播变化改调 `uiRuntime().notifyVariableChanged(id)`，用 `addSlotListener(slot, …)` 发布快照并通知
  `uiAdapter_`；只保留一份远端需求集合（给运行时加查询，或 `contentTopics_` 只留 `all`）。

### A2 一份内容的结果存了三份，快照每次全量拷贝，成功结果的负载还算完即丢

- 三份存储：
  - `pluginxx::host::UiRegistry`（`lastJson` / `lastData` / `rev`，`ui_content.h`）；
  - `ContentRuntime::cache`（`json` / `data` / `rev`，`runtime.cpp:154` 起的 `Impl`）；
  - `ClientUiSnapshot::contents[]`（`json` / `data` / `document` / `hasAnimation`）。
  - 另有 `uiContentViewCache_`（文档指针 → 求值文本 / 动画标记）。
- `publishUiContentSnapshot()`（`client_plugin_ui_content.cpp:495`）每次都把 entries / contents / slots 全量重建、
  拷贝字符串、排序；11 个调用点包含每次广播命中与每次生成结果。
- `finishUiGeneration`（`client_plugin_ui_content.cpp:1289`）成功时 `buildContentPayload(...)` 的返回值
  `(void)payload` 直接丢掉，只为副作用：parse → dump → 再 parse → dump；随后 `parseSafe(content->lastJson)`
  又 parse 一次交给运行时。
- 建议：结果只留一份权威（内容运行时），`UiRegistry` 只管注册元数据；快照按内容共享不可变条目（没变的条目复用，
  不拷字符串）；`buildContentPayload` 的结果真正拿去发，或拆一个“只升 rev、写缓存、不序列化”的路径。

### A3 `render()` 每次都重算值指纹

- `runtime.cpp:748-750`：每次 `render` 都 `valuesFor()`（把 inputs / watched / 引用到的 id 逐个读一遍构造 JSON）
  再 `signatureOf()`（键排序 + `dump()` 整份值表）。
- agentxx 每次发布快照都会对每条内容调 `render`（见 A2），所以一次广播变化 = 全部内容 × 全部值 id 的读取 +
  整份 JSON 序列化。TUI 侧靠 `uiContentCache_` 没有再解析，但读值发生在它之前。
- 建议：运行时已经知道每条内容引用哪些 id，值变化命中时给内容置脏；`render` 在“版本没变且没脏”时直接返回
  上一份文档，不读值、不做 dump。

### A4 `bytesOf()` 只为字节数把整份结果 dump 一次

- `runtime.cpp:135, 859`：`entry.bytes = bytesOf(change.json)`，而 `bytesOf` 就是 `json.dump().size()`。
- 每次生成结果多一次全量序列化（结果可能几十 KB）。建议改用文本长度（调用方手里有原文）或按需计算。

### A5 记忆化指纹不含作用域（`args` / `data` / `values`）

- C++ `runtime.cpp:749-750` 与 Dart `content_hub.dart:1228` 都只算 `rev | signature(values)`。
- 表达式里可以直接用作用域里的 `args` / `data` / `values`（`value.cpp:238-256` 的 `expressionVars`）；
  它们不是值 id，`collectValueRefs` 不收（只认 `local` / `payload`），也不一定写进注册的 `inputs`。
- musicxx 的嵌套 `UISlot` 就是带 `args` 激活（`ExternPluginUiSlots.dart:537`）：同一个 `(slot, itemId)`
  换了 `args` 重挂时会命中旧指纹，拿到旧文档。agentxx 的内容作用域随内容走，基本不受影响。
- 建议：把作用域（至少 `args` / `data`，或其指纹）计入 memo key；或在文档里约定只用 `scope:` id 取作用域值。

### A6 每个 id 的 `watch` / `unwatch` 都触发一次全量需求重算

- `UiContentVariables::watch/unwatch`（`client_plugin_ui_content.cpp:308-318`）每调一次就 `rebuildWatchDemand()`
  （`:320`，遍历 `contentTopics_`、重建集合、`syncBroadcastWatch`）。
- 运行时的 `syncSlotWatches` / `unsubscribeSlot` 是逐个 id 调 `watch` / `unwatch` 的 → 一次激活
  （N 个值）→ N 次全量重算。
- 建议：watch / unwatch 只置脏，在一个批量点统一重算一次；或给 `ContentVariableReader` 加批量接口。

### A7 两端 `ContentRuntime`（C++）与 `ContentHub`（Dart）已经分叉

- Dart 有而 C++ 没有：`SlotDeclared` / `SlotRevoked`、`setBackgroundRoutes`、`updatedAt`、`autoPump`（Timer）、
  请求统计。
- C++ 有而 C++ 宿主用不到：`selectable` / `pageBackground` / `setSelected` / `setRoute` / `routeMap`——
  agentxx 的 `slotOf` 一律返回 `insert`（`client_plugin_ui_content.cpp:1083`），这些只在库的夹具与单测里跑。
- 建议：在 `docs/integration.md` 写明“共同部分 / 两端各自补充”；要补的补到 C++（如 `updatedAt`），
  不打算用的在注释里说明是为对齐 Dart 保留。

### A8 Dart 的 `DefaultContentPipeline` 缺两步

- `content_hub.dart:318-350`：只做 `bindVariables` + `parseDocument`（可带 adapt），不跑 `$bind`（`applyBinds`），
  也不读文档的 `broadcasts` 表。
- C++ 的 `DefaultContentPipeline`（`runtime.cpp:74`）用 `broadcastTableOfJson` + `applyValues`，一步包了
  `$bind`、`var`、插值。
- 结果：两端默认管线不等价；musicxx 只能自己写 `MusicxxUiContentPipeline_c`（先 `applyBinds` 再 `bindVariables`），
  而且 Dart 的 `applyBinds` 没有广播短名表。
- 建议：Dart 补一个与 C++ 同义的 `applyValues`（或让 `DefaultContentPipeline` 走 `applyBinds` + `bindVariables`
  并传广播表），musicxx 的管线收缩成“`{view}` 外包装 + 能力适配”。

### A9 用裸指针当缓存键

- agentxx `UiContentKey::document`（`agent_tui.cpp:403`）与快照缓存用 `Document*` 判断“文档变没变”。
  目前靠运行时 memo 保证稳定，但如果文档对象释放后地址被复用（ABA），缓存可能误命中。
- 建议：运行时给每份文档一个单调版本号 / 句柄，缓存键用它。

## B. 可下沉 / 合并到库

1. **`ContentRenderPipeline` → 库**：`client_plugin_ui_binding.cpp:385` 与库的 `DefaultContentPipeline`
   （`runtime.cpp:74`）逐行同逻辑，只多了 `resolvedText_` 与 `calls_`。让管线结果带回“求值后的 JSON 文本”，
   agentxx 就能删掉这个类；`publishUiContentSnapshot` 里靠 `callsBefore` 判断文本是不是刚算出来的绕路也不用写。
2. **`hasUiAnimation(Document)` → 库**：`client_plugin_ui_binding.cpp:253-383` 看 `valueNodes`、
   `Spinner.active`、`Collapse.loading`、遍历子块 / 列表 / 客户端块，全是通用规则；库已有
   `hasPerFrameValues(Item)`，再加 `documentRunsAnimation(const Document&)` 很自然（musicxx 将来要“有动画才起
   定时器”也能用）。
3. **文档载荷形状工具 → 库**：`blocksOf` / `dataOf` / `broadcastsOf`（含旧键 `vars`、`local` 保留名）与库的
   `broadcastTableOfJson` 有重叠，可合一份；主程序只保留日志策略。
4. **`resolveUiDocument` / `resolveUiBlocks` / `refsOfDocument` / `refsOfBlocks`**：是“求值后保持文档 / 数组
   形状”的通用封装加日志；可下沉为库的 `applyValuesDocument` / `applyValuesBlocks` 一类，`ValueReport` 回传
   由主程序打日志。
5. **终端每帧值求值器 `UiValueRuntime` → 库**：`agent/client/src/io/tui/ui_value_runtime.cpp` 的
   `attr@nodeJson` 缓存 `ValueProgram`、推进 time/dt、写回字段、淘汰久未出现的节点，只有时钟是主程序的；
   Dart 侧还没有等价物。可做库的 C++ `FrameValueRuntime`。
6. **插件生成函数的等待者 / 异常兜底 → `cxx_pluginxx` host 层**：agentxx 的 `GenerateWaiter` +
   `generateDoneTrampoline` + `dispatchUiGeneration`（`client_plugin_ui_content.cpp:96-145, 1206`）与 musicxx 的
   `NativeGenerateWaiter` + `nativeGenerateDoneTrampoline` + `runUiContent`（`musicxx_host_ui.cpp:798-945`）
   是同一种模式（只完成一次、异常兜底、失败取 `error_out`、回宿主线程、释放内存），只差执行器与释放接口。
7. **kind 词表统一**：`pluginxx::host::UiSlotKind`（`ui_slots.h`，枚举 + 文本表）与 `pluginxx::ui::SlotInfo::kind`
   （字符串）两套；`contentsOf` / `shouldRequest` 里多处直接比字符串。可让 `SlotInfo` 用同一枚举。
8. **作用域键名约定**：`ui_variables.h` 里四种界面在 `scope:agentxx.*` 的键名（`surface` / `plugin` / `id` /
   `slot` / `title` / `order` / `part`）是项目数据，但 `UiScope` 的四个工厂与 `shared()`、`args` / `data` /
   `values` 三段的名字是通用约定，可下沉成库里的约定表或工厂，避免每个客户端自己起名对不上。

## C. 依赖库里的项目特化

- 代码里没有按项目名分支：`include/`、`src/`、`dart/lib/`、`schema/` 里 grep `agentxx` / `musicxx` 只命中
  注释与示例字符串。
- 注释把项目名写进了共享库（建议改成中性说法）：
  - `include/pluginxx/ui/runtime.h:400`：“例如 agentxx 按内容填的 `scope:agentxx.*`”；
  - `src/value.cpp:221`：`scope:agentxx.data.song.title`；
  - `include/pluginxx/ui/scope.h:13`、`include/pluginxx/ui/value.h:16`、`include/pluginxx/ui/value_node.h:1`；
  - `dart/lib/src/bind.dart:341, 488-491`：`musicxx.song.name` 当例子。
- 带音乐客户端背景但已是通用概念、可以保留：`SlotInfo` 的 `selectable` / `pageBackground` / `page` / `overlay`
  （在共享的 `ui_slots.h` 定义，两端都认）；`Impl::contentsOf`（`runtime.cpp:303`）里 `pageBackground` 的
  “显式路由优先、注册靠后的生效”取舍规则（文档说规则由客户端定，库里自己实现了一份）。
- `runtime.cpp` 的 `selectable` / `pageBackground` / `routeMap` 目前在 C++ 侧没有真实使用者（见 A7）。

## D. 可以互相借鉴

- musicxx → agentxx：`ContentHub` 的 `SlotDeclared` / `SlotRevoked`、`updatedAt`、`SlotCatalogue`（槽位目录
  与作用域变量表的校验）。
- agentxx → musicxx：`hasUiAnimation`（按文档判定要不要按帧重绘）与 `UiValueRuntime`（按帧写回字段）；
  musicxx 的 Flutter 渲染层将来同样要判断“有没有动画”。
- `uiContentViewCache_` 的“文档没变就复用求值文本”与库的 memo 是同一件事，合并后只留库那一份。

## 建议的下一步（按收益 / 成本）

1. agentxx 接上 `ContentRuntime` 的通知链路，删掉 `contentTopics_` 的 live / input 逻辑（A1，顺带 A6）；
2. 运行时 `render` 加脏标记、去掉 `bytesOf` 的 dump（A3 / A4）；
3. 管线结果带求值文本（B1）、`hasUiAnimation` 下沉（B2）→ 删掉 agentxx 的两个自写件；
4. Dart `DefaultContentPipeline` 对齐 C++（A8），musicxx 的管线收缩；
5. 记忆化指纹补作用域（A5）；
6. 其余（A2 快照共享、B3–B8、C 的注释）按需排。
