# 插件界面架构复查 3（放宽原生插件兼容之后）

## 基准

- 日期：2026-12-15
- 提交：`45109082`
- 难度：A
- 分类：调研

## 目标

- 新约定：musicxx 只保 JS 插件的兼容（`js_engine.cpp` 给 JS 看的名字与形状不动），
  动态库插件的接口可以破坏性修改；agentxx 照旧可以破坏性修改。
- 在这个前提下再找一遍"以前为了兼容没动、现在可以动"的地方。
- 评估 C++ `ContentRuntime` 与 Dart `ContentHub` 能否统一：后续 agentxx 的 GUI 也用
  Flutter，并会与 musicxx 复用一部分 Flutter UI 库。
- 本轮只做分析，不改代码。

## 状态

- 已完成分析；确认实施 R1–R5（R6 不做、R7 与运行时统一暂不做），见 `plan.md` / `work.md`。

## 范围

- 共享库 `cxx_pluginxx_ui`（C++ / Dart）、共享库 `cxx_pluginxx`（`api/ui.h`、`host/ui_*`）；
- agentxx：`client_plugin_api.h`、`client_plugin_manager.cpp`、`client_plugin_ui_content.cpp`、
  `ffi_client_plugin.cpp`；
- musicxx 包：`src/sdk/include/musicxx/plugin/api/plugin_api.h`、`src/host/musicxx_host_ui.cpp`、
  `src/host/js/js_engine.cpp`、`lib/src/ui.dart`；
- musicxx 应用：`lib/plugin/externPlugin/` 下的传输层、管线与渲染文件。
- 不在本轮：插件框架里与界面无关的表（配置 / 能力 / 主题等）。

## 结论摘要

- 值得做（都小、风险低）：R1 合并 agentxx 的声明式 UI 接口表、R2 注册校验与覆盖注册规则下沉、
  R3 宿主到 Dart 的事件去掉旧名字、R4 删掉只剩转发的 `ExternPluginUiParse_c`、
  R5 内容事件改成单条推送（去掉 Dart 侧的整批差分）。
- 不建议做：R6 删 `PluginxxUi*Spec` 的 `version` / `flags` 字段（与其它表约定不一致）。
- 运行时统一：推荐"两份实现 + 同一套规则与夹具"（路线 1），并把差异清单收窄；
  "C++ 内核 + Dart FFI 薄包"（路线 2）与"GUI 统一跑 Dart `ContentHub`"（路线 3）成本都大，
  前者要改上千行并让 Dart 包依赖原生库，后者会让 C++ 运行时在 GUI 模式闲置。
- 另外：agentxx GUI 要复用 musicxx 的 Flutter 渲染文件，需要先把与 `ContentHub` 绑在一起的那几个
  文件（R7）解耦成"内容来源"接口。

## 一、放宽兼容后可以做的修改

### R1 agentxx 的声明式 UI 接口表与共享 `PluginxxUiIface` 合并

- 现状：共享库 `pluginxx/api/ui.h` 的 `PluginxxUiIface`（12 个成员：`register_entry` /
  `unregister_entry` / `list_entries` / `register_content` / `unregister_content` /
  `push_content` / `list_contents` / `update_slot` / `define_slot` / `undefine_slot` /
  `list_slots` / `notify`）与 agentxx `client_plugin_api.h` 里 `AgentxxClientUiIface`
  （`agentxx.client_ui`）的 11 个成员（`register_ui_item` 等）是同一套语义、同一批
  `PluginxxUi*Spec` 结构体，只是名字不同；musicxx 已经在用共享表。
- 影响：agentxx `client_plugin_manager.cpp` 里 `xx_cregister_ui_item` 到 `xx_clist_ui_slots`
  的包装约 330 行、`client_plugin_kit.h` 的包装、`agentxx_javascript_engine` 插件与几个测试。
- 建议：agentxx 对外暴露共享表（IID 用 `PLUGINXX_APP_ID("ui")` → `agentxx.ui`），
  删掉 `AgentxxClientUiIface` 里这 11 个重复成员（命令 / toast / 工具装饰 / 动作 / overlay 留在
  `agentxx.client_ui`）；共享表的 `notify` 用现有的 toast 实现。
- 收益：约 330–450 行，两边的声明式 UI 注册接口变成同一个头。风险：agentxx 自家插件与测试跟着改。

### R2 内容注册校验与"覆盖注册"规则下沉到 `pluginxx::host`

- 现状：agentxx `client_plugin_ui_content.cpp` 与 musicxx `musicxx_host_ui.cpp` 各自实现：
  spec 字段校验、`deps_json` / `routes_json` 解析校验、覆盖注册保留 `lastJson` / `lastData` /
  `hasResult`、保留 `seq`。复查 2 的 X10 就是两边不一致。
- 建议：`pluginxx/host/ui_content.{h,cpp}` 提供公共入口（`parseDepsJson` / `parseRoutesJson`
  或 `bool applyContentSpec(UiContent&, const PluginxxUiContentSpec&, std::string* err)`），
  两家只留下自己的差异（事件、运行时通知、JS 来源）。
- 收益：少一份规则；风险低。

### R3 宿主到 Dart 的事件 JSON 去掉旧名字（JS 侧不动）

- 现状：`UiRegistry::contentsJson` 同时写 `shortId` + `short`、`depict` + `subtitle`、
  `deps` + `inputs`；Dart `MusicxxPluginUIContent` 解析时两种都认，还带着 `depict` / `deps` /
  `short` 三个旧名 getter（包内与测试都没在用）。
- 建议：宿主 JSON 只写规范名，Dart 解析只认一套并删掉旧名 getter。
  `js_engine.cpp` 给 JS 的对象照旧两种名字都写（JS 插件看到的形状不变）。
- 收益：事件 JSON 小一半、少两条解析分支；风险低。

### R4 删掉只剩转发的 `ExternPluginUiParse_c`

- 现状：复查 2 之后 `normalize` / `isDocument` / `parse` 都只是转发库函数，只有
  `ensureClientDefinition` 是自己的。
- 建议：调用方直接用库的 `normalizeContentPayload` / `parseDocument`；`ensureClientDefinition`
  挪进 `ExternPluginUiPipeline.dart`，删掉 `ExternPluginUiParse.dart`（测试里的引用一起改）。
- 收益：小；风险低。

### R5 内容事件改成单条推送，去掉 Dart 侧的整批差分

- 现状：宿主每注册 / 注销一份内容都推 `musicxx.ui.contents`（带该插件的全部内容），
  Dart `MusicxxUiContentTransport._onContentsChanged` 要把"其它插件的内容"重新拼一遍再走
  `syncContents`；复查 2 的 O1 差分与 `seq` 沿用都是为这个形状加上的。
- 建议（宿主到 Dart 的事件格式可破坏）：`musicxx.ui.contents` 改成单条事件
  （`{action: "register" | "unregister", id, item?}`，内容本体直接给一条），
  `syncAll` 仍然用整表。Dart 传输层删掉整批差分、拼接与 `_withSeq`。
  `musicxx.ui.changed` / `musicxx.ui.slots` 同理可选。
- 收益：传输层与测试都变简单，启动期 O(N²) 的整表解析也没有了。风险：宿主事件、Dart 传输层、
  Dart 包事件类型与测试一起改。

### R6 不建议：删 `PluginxxUi*Spec` 的 `version` / `flags`

- 三个 spec 的 `version`（恒 1）与 `flags`（必须 0）现在只是校验负担；但 `version` /
  `struct_size` 是 pluginxx 全部表与 spec 的统一约定（`boundaries` 也查接口表的四件套），
  只改 UI 一处会让约定不一致。等统一的 ABI 约定调整时再说。

### R7（为 Flutter 复用做准备）把 Flutter 渲染文件与 `ContentHub` 解耦

- 现状：musicxx `lib/plugin/externPlugin/ui` 与 `render` 下 29 个文件里，大多数只吃
  `pluginxx_ui` 的 `UiDocument` / `ItemData`；与 `ContentHub` 绑在一起的只有
  `ExternPluginUiSlots.dart`（37 处）、`PluginRenderContent.dart`（14 处）、
  `ExternPluginUiOverlay.dart`（6 处）、`ExternPluginUiRenderer.dart`（2 处），另外还各自引用了
  应用自己的 store / 主题 / 播放器状态。
- 建议：抽出一个最小的"内容来源"接口（`contentsOf` / `renderDocument` / 作用域）与回调形式的
  主题 / 状态取值，把渲染 widget 放进可复用包；`ContentHub` 是它的一个实现。
- 说明：这项是新的设计工作（抽出包、改依赖方向），如需做建议单独立项。

## 二、C++ `ContentRuntime` 与 Dart `ContentHub` 能否统一

### 2.1 现在两份的差别

规模：C++ `runtime.h` 367 行 + `runtime.cpp` 1416 行；Dart `content_hub.dart` 1604 行。
复查 2 的 X1–X7 全是两份实现不一致的问题。

| 方面 | C++ `ContentRuntime` | Dart `ContentHub` |
|---|---|---|
| 插槽表 | 外部（`Options::slotOf` 回调，主程序持有 `UiSlotCatalog`） | 自带 `SlotCatalogue`，有 `SlotDeclared` / `SlotRevoked` |
| 激活 | `activate()` 返回 `Handle`，`deactivate(handle)`、`scopeValid` / `scopeOf` | `activate()` 直接返回 `SlotScope`（`valid`、`dispose()`） |
| 变化 | `ContentChange` 5 种（结构体 + Kind） | 7 种（类层次 + `Stream`） |
| 定时 | 主程序按 `nextDueInMs()` 自己定定时器 | 默认 `autoPump`，自带 `Timer` |
| 自省 | `cachedEntryOf`（指针）、`watchCount(id)`、`activeCount(slot)`、`requestCount(itemId)` | `requestCount`（表）、`registrationsOf(slot)`、`updatedAt`、`bytes`、`setBackgroundRoutes` |
| 释放 | `dispose()` 清空状态，可继续用 | `dispose()` 记已释放，之后 `pump` / 定时器直接返回 |
| 求值结果 | 共享文档对象、`resolvedText()`、按缓存指针读 | `UiDocument`、`renderDocument` 记忆化 |
| 取值与订阅 | `ContentVariableReader`（`read` / `watchMany` / `unwatchMany`） | `VariableReader`（`read` / `watch` / `unwatch` 回调），值变化由回调触发 |
| 生成请求 | `Options::send` 回调 | `ContentTransport.requestContent` 返回 `Future` |

### 2.2 三条可选路线

**路线 1：两份实现，统一规则与夹具（推荐先做）**

- 把行为规则写进库的一份文档（`docs/integration.md`），并把
  `fixtures/content-runtime-basic.json` 扩成完整的行为夹具（覆盖注册、激活、最短间隔、
  引用自动订阅、路由、可选、记忆化、失败保留、嵌套作用域），C++ 与 Dart 测试都跑同一份。
- 把 2.1 的差异逐项定性：能对齐的对齐（例如 Dart 删掉没有调用方的 `setBackgroundRoutes`；
  C++ 补 `requestCount` 表或 Dart 补 `watchCount` / `activeCount`），不能对齐的
  （定时器、句柄形态、插槽表归属）写成明确的"两端各做各的"。
- 成本小、风险低；代价是以后新增行为仍然要同时改两份。

**路线 2：一份实现（C++ 内核）+ Dart FFI 薄包**

- C++ `ContentRuntime` 当唯一实现，加一层 C ABI（创建 / 销毁、`applyChange`(JSON)、
  `activate` / `deactivate`、`render`、`notifyVariableChanged`、`pump` / `nextDueInMs`、自省），
  Dart `ContentHub` 变成薄包装：Dart `SlotScope` 到 C++ 句柄的映射、取变量回调、发送请求回调
  （转成 `Future`）、变化流转 `Stream`；求值放在 C++，Dart 只解析 / 适配返回值。
- 好处：一套行为、一份夹具直接测内核；TUI 与 Flutter GUI 的求值结果天然一致。
- 代价：Dart `pluginxx_ui` 现在是纯 Dart 包（`dart test` 不依赖原生库），引入原生依赖后要处理
  各平台的库打包与测试（可能要拆出单独的 native 包）；变量读取要与求值同步（`NativeCallable`
  同线程限制），订阅、请求完成都是异步回调；`normalize` / `requireDocument` 这些 Dart 管线选项
  要搬进 C++。估计要改上千行，风险高。

**路线 3：GUI 侧统一跑 Dart `ContentHub`，C++ `ContentRuntime` 只服务 C++ 客户端**

- agentxx GUI 用 Flutter 时，Flutter 侧跑与 musicxx 同一个 Dart `ContentHub`；C++ 侧只提供
  原始内容（注册 + 结果）与生成请求转发（经 FFI）。C++ 运行时留给 TUI / CLI。
- 好处：Flutter 两个产品共用同一运行时与渲染库，不需要跨语言搬运求值结果。
- 代价：agentxx GUI 模式下 C++ 侧不再求值，FFI 的内容事件与请求通道要重做一部分；
  TUI 与 GUI 仍然是两套运行时，一样要靠夹具对齐（路线 1 仍要做）。

### 2.3 与 Flutter GUI 的关系

- agentxx 现在的 FFI 已经按"求值后的内容 JSON"给嵌入方（`agentxx_ffi_client_ui_content`
  返回 `json` / `data`），Flutter 侧拿到就能用 Dart 库解析、适配、渲染，不需要 Dart 侧的
  `ContentHub` 状态机。
- 如果 agentxx GUI 走这条路（C++ 求值，FFI 给结果），运行时保持两份（路线 1），
  更要紧的是 R7：让 musicxx 的 Flutter 渲染文件不直接依赖 `ContentHub`，
  这样 agentxx GUI 才能复用它们。
- 如果希望 Flutter GUI 与 musicxx 完全同一套（包括订阅 / 记忆化都在 Dart 里），那就走路线 3，
  agentxx 要为 GUI 单独做一条内容通道；两条运行时仍要按路线 1 保持规则一致。

### 2.4 建议

1. 先做路线 1（规则收敛 + 夹具扩展 + 差异定性），成本低，马上能减少"两份不一致"。
2. 做 R1（agentxx 接口表合并）、R2（注册规则下沉）、R3 / R4（清旧名字与转发层）、
   R5（内容事件单条化）。
3. 路线 2 暂不做：收益是长期的，但要改上千行并打破 Dart 包的纯 Dart 特性；
   除非确定"要彻底消掉 Dart 侧状态机"，否则不建议现在动。
4. GUI 侧方向请定：GUI 的内容从 FFI 拿 C++ 求值结果（不必引入 Dart `ContentHub`，先做 R7），
   还是 GUI 跑 Dart `ContentHub`（走路线 3）。

## 三、JS 插件兼容的边界（确认用）

- 保持不动：`js_engine.cpp` 里给 JS 的名字与 JSON 形状（`inputs` / `deps`、`subtitle` / `depict`、
  `shortId` / `short` 两种名字都写都会读）、`musicxx_ui_kit.js`、JS 插件能读到的
  `musicxx.ui.*` 能力与事件。
- 可以改：动态库插件用的 C 结构体与接口表、宿主到 Dart 的事件 JSON、Dart 包 `lib/src/ui.dart`
  里的旧名 getter、`musicxx_extern_plugin_api.h` 里给 Dart 绑定的接口（重新生成绑定）。

## 四、待确认

- 上述 R1–R5 是否都做？还是先挑一部分（我建议 R1 + R2 + R3 + R4 先做，R5 随后）。
- 路线 1 的"夹具扩展 + 差异定性"是否一起做？
- agentxx GUI 的内容来源选哪条：FFI 拿 C++ 求值结果（做 R7），还是 GUI 跑 Dart `ContentHub`（路线 3）？
