# 插件界面架构复查 2（第一轮之后）

## 基准

- 日期：2026-12-15
- 提交：`bc1655e1`
- 难度：C
- 分类：调研

## 目标

- 再通读 agentxx、musicxx 与共享库（`cxx_pluginxx_ui` 的 C++ / Dart 两份、`cxx_pluginxx` 的 host 界面部分）
  的插件界面渲染代码，找：
  1. 明确的问题（行为不对、与另一端不一致）；
  2. 可以少做的工作（重复解析、重复请求、O(n²) 查找）；
  3. 仍然留在项目里的重复实现与适合下沉到 `cxx_*`（含 Dart 库）的部分。
- 约束：musicxx 的旧插件只增不破坏（ABI / 行为）；agentxx 允许破坏性重构。
- 本轮只做复查，不改代码。

## 状态

- 已完成（复查结论已按用户要求全部实施，过程与验证见 [work.md](work.md)）。

## 范围

- 共享库 C++：`agent/third_party/cxx_pluginxx_ui/{include/pluginxx/ui,src}/`
  （`runtime.h`、`runtime.cpp`、`content_hub` 对应的 C++ 版本、`ui_generate` 等）；
- 共享库 Dart：`musicxx_extern_plugin/src/third_party/cxx_pluginxx_ui/dart/lib/src/content_hub.dart`；
- 共享库 host：`agent/third_party/cxx_pluginxx/{include/pluginxx/host,src}/ui_{content,slots,generate}.{h,cpp}`；
- agentxx：`agent/lib/src/plugin/client_plugin_ui_content.cpp`、`client_plugin_ui_binding.{h,cpp}`、
  `client_plugin_manager.cpp`（`onBroadcastChanged`）、`agent/lib/include/agentxx/plugin/client_ui_content.h`、
  `agent/client/src/io/tui/{agent_tui.cpp,components/status_bar.cpp}`；
- musicxx 包：`src/host/musicxx_host_ui.cpp`；
- musicxx 应用：`lib/plugin/externPlugin/{MusicxxUiContentTransport,ExternPluginStore,MusicxxUiSlots,MusicxxUiVariables,MusicxxUiVariableSources}.dart`、
  `ui/{MusicxxUiContentPipeline,ExternPluginUiParse,ExternPluginUiCaps,ExternPluginUiSlots}.dart`。

## 结论摘要

- 真正要看的问题不多，但有几条是"写了但没生效 / 与另一端不一致"：
  Dart 的 `ContentHub` 覆盖注册时不更新缓存条目的 `order`（X1）；musicxx 生成前不检查实例是否存在，
  空 host 会交给插件（X2），投递也没走 `dispatchToPlugin`（X3）。
- musicxx 传输层每次收到 `musicxx.ui.contents` 就把该插件所有内容重新发一遍 `ContentRegistered`，
  而 Dart 运行时对"覆盖注册"会强制重新请求 → 每次注册 / 注销都会把这个插件正在显示的内容全部重新生成（O1）。
- 还有两处与上一轮 A2 同类的问题：agentxx `pushUiContent` 丢弃 `buildContentPayload` 的返回值后又解析两遍（X9），
  库里的 `buildContentPayload` 本身也把刚存下的文本再解析两遍（O2）。
- 可下沉的部分集中在 Dart 侧：musicxx 的内容管线与库的 `DefaultContentPipeline` 重复（L1），
  内容形状归一（`normalize` / `isDocument`）可以进库（L2）。

## A. 缺陷

### X1 Dart `ContentHub` 重新注册内容时不更新缓存条目的 order（与 C++ 不一致）

- 位置：`content_hub.dart:1446-1460`（`_applyRegistered`）；C++ 对照 `runtime.cpp:915-926`（同一分支的 `order` 更新在 `:925`）。
- 现状：
  ```dart
  if (previous.order != reg.order || previous.itemId == reg.itemId) {
    _cache[reg.slot]?.putIfAbsent(reg.itemId, () => ContentEntry(... order: reg.order ...));
  }
  ```
  第二个条件恒为真，等于"每次覆盖注册都 `putIfAbsent`"；而条目已经存在时 `putIfAbsent` 什么也不做，
  所以缓存条目的 `order` / `seq` 仍然是旧的。C++ 的同一分支是
  `else slotCache[reg.itemId].order = reg.order;`（会更新）。
- 影响：插件重新注册一份已经把 `order` 改掉的内容后，`contentsOf(slot)` 在下一份结果到达之前按旧 `order` 排序；
  `item` 类插槽（`_shouldRequest` 返回 false）或未被选中的可选样式内容永远不会被重新生成，排序会一直是旧的。
- 建议：对齐 C++：缓存里已有条目就更新 `order`（顺带 `seq`）；没有条目才补占位。

### X2 musicxx `runUiContent` 找不到实例时把空 host 传给插件的生成函数

- 位置：`musicxx_host_ui.cpp:842-872`。
- 现状：`if (auto instance = resolveInstance(content.plugin)) host = instance->hostView();`
  找不到实例时 `host` 仍是 `nullptr`，代码照样把它投给插件线程并调用
  `runUiGenerate(generate, host=nullptr, …)`。插件一碰 host（读 variable / 记日志 / 回调工具）就会崩。
- 对照：agentxx `dispatchUiGeneration`（`client_plugin_ui_content.cpp:1281` 起）先 `find(plugin)` 并检查
  `enabled`，取不到就返回 false，由调用方按失败结束请求。
- 建议：取不到实例或实例已停用时，直接 `finishUiGeneration(requestId, fullId, {}, "…unavailable")`
  并返回状态码；或直接改成 `dispatchToPlugin`（见 X3）。

### X3 musicxx `runUiContent` 投递不带实例 lease，也不看投递结果

- 位置：`musicxx_host_ui.cpp:868-873`（`asio::post(pluginxx::pluginExecutionExecutor(runtime()), …)`）。
- 现状：直接往插件执行器 post，不走 `pluginxx::dispatchToPlugin`：
  - 没有 `InstanceLease`：实例正在关闭 / 已 dlclose 时，闭包里的 `generate` 函数指针仍会被调用；
  - 执行器停掉时 `post` 不报错，回调可能永远不执行，`requestId` 不结束，Dart 侧
    `requestUiContent` 返回的 Future 一直挂着（`ContentHub` 也一直认为这次请求在进行）；
  - 没有回调耗时统计与超时告警，没有"没配独立插件执行器时就地执行"的退化路径。
- 建议：换成 `pluginxx::dispatchToPlugin(instance, "ui content " + fullId, fn)`；
  返回 false 时按失败把请求结束掉。成功后得到的状态与 agentxx 一致。

### X4 agentxx `undefineUiSlot` 删除插槽上的内容时不通知适配器

- 位置：`client_plugin_ui_content.cpp:1035-1069`。
- 现状：`unregisterUiContent`（`:890`）与 `detachUiContent`（`:1426`）删除内容后都会调
  `uiAdapter_->onContentRemoved(slot, shortId)`；`undefineUiSlot` 只删除注册表项并重发快照，不通知。
- 影响：FFI 适配器（`ffi_client_plugin.cpp:112` 会发 `content_removed` 事件）收不到这条内容消失的通知；
  TUI 适配器只关心 panel 插槽，暂时看不出问题。
- 建议：收集被删内容的 `(slot, shortId)`，循环后逐个 `onContentRemoved`。

### X5 C++ `ContentRuntime::dropSlotContents` 清路由表用错了键

- 位置：`runtime.cpp:1027` `routeMap.erase(slot)`；`routeMap` 的键是 itemId（`:906` 写入时是 `reg.itemId`）。
- 影响：这一句永远删不到条目；插槽被撤销 / `SlotRevoked` 后，它下面内容的路由记录留在表里。
  `detachPlugin` 与 `Unregistered` 分支同样不清路由记录。Dart 的 `_dropSlotContents` / `_detachPlugin`
  也不清（而 `_detachAll`：C++ 清 `routeMap`，Dart 不清）。
- 建议：按该插槽下的 itemId 删（C++ / Dart 两份都补），顺带补 `_detachAll` 的 `routeMap`。

### X6 Dart `ContentHub._dropSlotContents` 里有一段不起作用的循环

- 位置：`content_hub.dart:1556-1560`。
- 现状：`if (id.startsWith('plugin.') && _registry.isEmpty) _rendered.remove(id)` 这段紧接着的
  `removeWhere(...)` 已经做了完全相同的事；删掉即可。
- 同处 `_detachAll`（`:1598`）没有清 `_routeMap`（C++ 的 `detachAll` 清）。

### X7 Dart `setRoute` 清渲染记忆化，C++ 不清（行为分叉）

- 位置：`content_hub.dart:679-688`（`_invalidateSlotMemo(slot)`）对比 `runtime.cpp:1408-1416`。
- 影响：目前只影响"两端跑同一份夹具时是否一致"，可见效果很小；建议两边选一种写法写齐，
  或在夹具里固定下来。

### X8 `runUiGenerate` 在 `generate == nullptr` 或 `state == nullptr` 时直接返回

- 位置：`cxx_pluginxx/include/pluginxx/host/ui_generate.h:104-106`。
- 影响：调用方拿不到完成回调，请求会一直挂着。两个调用点目前都会先判空，属于防御问题。
- 建议：把这种情况当作失败完成（`completeUiGenerate(state, PLUGINXX_OPERATOR_FAILED, "…")`），
  或者把前提写进注释。

### X9 agentxx `pushUiContent` 的 payload 只用来判空，随后又解析两遍

- 位置：`client_plugin_ui_content.cpp:911-930`。
- 现状：`buildContentPayload(fullId, contentJson, {})` 的返回值只用于判空（拼了一整串又扔掉），
  然后 `parseSafe(content->lastJson)`、`parseSafe(content->lastData)` 再各解析一遍交给运行时。
  与第一轮 A2 是同一类问题。
- 建议：
  ```cpp
  Json docJson;
  Json dataJson;
  if (!uiContent_.storeContentResult(fullId, contentJson, {}, &docJson, &dataJson)) {
      return PLUGINXX_RESULT_ERR_NOT_FOUND;
  }
  ```
  然后直接把 `std::move(docJson)` / `std::move(dataJson)` 交给 `ContentChange::result(...)`。

### X10 musicxx 覆盖注册内容时丢掉上一份结果（与 agentxx 不一致，影响小）

- 位置：`musicxx_host_ui.cpp:481-532`（新建整个 `UiContent` 后整项替换）；agentxx 对应位置
  `client_plugin_ui_content.cpp:812-823`（原地改字段，保留 `lastJson` / `lastData` / `hasResult`）。
- 影响：musicxx 只保留 `seq` 与 `rev`，`hasResult` 变回 false、`lastJson` 清空；
  客户端的 `ContentHub` 自己留着旧内容，所以界面上看不出来；`list_ui_contents` 这类读注册表的地方会看不到上一份结果。
- 建议：向 agentxx 看齐，覆盖时保留上一份结果；旧插件只能变好。

## B. 可优化

### O1 musicxx 传输层每次都把所有内容重新发一遍 `ContentRegistered`

- 位置：`MusicxxUiContentTransport.dart:107-138`，尤其 `:132-137`。
- 现状：`syncContents` 做了注销差分，但注册部分是无条件全发（注释："覆盖的也发一次：deps / order 可能换了"）。
- 影响：Dart `ContentHub._applyRegistered` 对已经存在的内容会清掉渲染记忆化并
  `_requestOne(reg, force: true)`（`content_hub.dart:1433-1473`）。所以宿主每发一条
  `musicxx.ui.contents`（插件注册 / 注销**任何**一份内容都会发，`musicxx_host_ui.cpp:538,568,968`），
  这个插件**所有正在显示的内容**都会重新生成一次（`force` 不比对 context）。
  一次启动期连续注册 N 份内容 → 重复生成 O(N²) 次。
- 建议：注册部分也做差分：字段完全相同的（slot/itemId/plugin/id/title/subtitle/routes/inputs/watched/order/minIntervalMs/seq）
  不再发 `ContentRegistered`。比较函数可以放 Dart 库（`ContentRegistration` 的同值判断），
  其他客户端的 `ContentTransport` 也能用（见 L4）。

### O2 库 `buildContentPayload` 内部把结果解析了两遍

- 位置：`cxx_pluginxx/src/ui_content.cpp:107-136`。
- 现状：`storeContentResult` 已经把 `jsonText` 解析过一次并 `dump()` 成 `lastJson` / `lastData`；
  随后 `payload["json"] = parseSafe(content->lastJson)`、`payload["data"] = parseSafe(content->lastData)`
  又各解析一次，最后 `payload.dump()`。
- 建议：用 `storeContentResult` 已经能给的输出参数（`outJson` / `outData`）直接填 payload，
  只在 `error` 为空时填；`data` 是否写出仍按 `!content->lastData.empty()` 判断即可（保持输出不变）。
- 影响面：musicxx 每次生成结果都走这条路径（`pushUiContentResult`）；输出不变，旧插件无影响。

### O3 musicxx 结果路径的解析次数

- 位置：`musicxx_host_ui.cpp:844-857`（`state->finish` 里 `parseJsonSafe` 判"是不是 JSON 对象"）
  + `pushUiContentResult` → `buildContentPayload`（O2）。
- 修完 O2 后每次结果从 4 次解析降到 2 次；"必须返回 JSON 对象"这条校验是 musicxx 自己的策略，保留。

### O4 `UiContent::inputs()` 每次都重新解析 `depsJson`

- 位置：`cxx_pluginxx/src/ui_content.cpp:36-50`。
- agentxx 在 `runtimeRegistrationOf`、`refreshContentTopics`、`clientUiContextJson` 各调一次
  （注册一次 + 一次结果 = 同一段文本解析 3 次），每次还构造一个新 vector。
- 建议：`UiContent` 里缓存解析好的 inputs（`depsJson` 被改写时失效）；或 agentxx 自己按 fullId 留一份。

### O5 agentxx 快照查找是线性扫描

- 位置：`client_ui_content.h:144-149`、`client_plugin_ui_content.cpp:202-224`。
- `onBroadcastChanged`（`client_plugin_manager.cpp:4489-4497`）对每个待通知插槽：`contentsOn(slot)` 扫一遍全部内容，
  再对每份内容 `contentOf(slot, view->id)` 又扫一遍 → 内容多时是 O(n²)。
  `status_bar.cpp:118` 每帧对每个声明项调一次 `contentOf`，`agent_tui.cpp:471` 每帧一次。
- 建议：快照发布时附带 `(slot, id) → 指针` 的查找表（`unordered_map`），查找 O(1)。
- 附带：现在查找用的是短名（`content.id` / `entry.shortId`）。插件约定短名带自己的插件 id，暂不冲突；
  FFI 层（`ffi_client_plugin.cpp:354-383`）已经按"短名不唯一就不猜"处理，TUI 这里没有。做索引时可以一并改成按 fullId 键。

### O6 agentxx `syncBroadcastWatch` 有一行拼接

- 位置：`client_plugin_ui_content.cpp:364`：`std::vector<std::string> unwatch;    for (...) {`。
- 纯格式问题，可以一并修掉。

### O7 覆盖注册会清掉渲染记忆化

- 位置：Dart `content_hub.dart:1461-1462`、C++ `runtime.cpp:917-918`（两边一致，本身不算 bug）。
- 受影响的是 O1 放大的那部分：修完 O1 后，只有真的重新注册时才清，可以不动。

## C. 重复实现与可下沉到库的部分

### L1 Dart 库的 `DefaultContentPipeline` 与 musicxx 的 `MusicxxUiContentPipeline_c` 重复

- 位置：`content_hub.dart:321-360` 对比 `ui/MusicxxUiContentPipeline.dart:18-58`。
- 现状：两边都是"`applyDocumentValues` → 收集 `missing` / `problems` → `parseDocument` → `adaptDocument`"；
  musicxx 只多三样：`normalize`（单块 / `{json,data}` 包装 / 裸数组）、`isDocument` 判定（形状认不出算失败）、
  `adapt` 用的客户端能力。
- 建议：给 `DefaultContentPipeline` 加可选参数：`normalize` 回调、`requireDocument` 开关、
  `capabilities`（已有）。musicxx 的管线类就能删掉，直接用库的默认管线；
  `onParseProblems` 目前从来没被传过（字段注释说"当前解析入口不支持报告"，但 `parseDocument(report:)` 支持，
  库的 `DefaultContentPipeline` 也已经接了 `ParseReport`）。

### L2 内容形状归一可以进 Dart 库

- 位置：`ui/ExternPluginUiParse.dart:26-88`（`normalize` / `unwrap` / `isDocument` / `parse`）。
- 现状：这是"插件内容形状"的通用处理，只有 musicxx 用，但逻辑与客户端无关。
  若 L1 给 `DefaultContentPipeline` 加了 `normalize` 参数，这段可以搬进 `pluginxx_ui`（Dart 库）作为统一入口，
  应用里只剩 `ensureClientDefinition()` 与能力表。
- 顺带：`MusicxxUiContentPipeline.dart` 与 `ExternPluginStore.dart:156` 的注释还写着"允许 `{view: …}` 这层包装"，
  `{view}` 路径在 `b46d2a09` 已删除，这两处注释要改。

### L3 "短名 → 全名"在 C++ 侧写了三份

- agentxx：`client_plugin_ui_content.cpp:73-98`（`fullUiIdOf` / `shortUiIdOf`）；
  musicxx：`musicxx_host_ui.cpp:230-249`（`normalizeItemId`）与 `host_naming.h:24`（`isOwnPlugin`）。
- 共享库已有 `pluginxx::isPluginScopedId` / `isIdOfPlugin` / `qualifyOwnedId`
  （`pluginxx/host/host_core.h:101-124`）。
- 规则有细微差别：musicxx 要求短名里不能再带点，agentxx 允许 `a.b` 这种短名。统一时按宽松的一方（只增不破坏）。

### L4 "整批替换注册表 → 差分发 ContentChange" 是通用逻辑

- 位置：`MusicxxUiContentTransport.syncContents` / `syncSlots`。
- 建议：Dart 库给 `ContentRegistration` 一个同值比较（或 `sameRegistration(a, b)`），
  O1 的差分与以后别的 `ContentTransport` 实现都能复用。

### L5 agentxx `client_plugin_ui_binding.cpp` 还剩一层日志包装

- 位置：`client_plugin_ui_binding.{h,cpp}`（`resolveUiDocument` / `resolveUiBlocks` / `refsOfDocument` /
  `refsOfBlocks` / `broadcastsOf`）。
- 现在它们都只是"调库 + 打日志"。C++ 的 `DefaultContentPipeline` 已经接受日志回调，
  库可以给另一组入口带上同样的回调，agentxx 只传日志函数。收益小，低优先级。

### L6 musicxx 宿主的 `pushUiContentResult` 与 agentxx 的 `finishUiGeneration` 已经是同类流程

- 两边都已经是"存结果 → 通知"。agentxx 走 `storeContentResult` 出参与内容运行时，
  musicxx 走 `buildContentPayload` 并把整串载荷推给事件。修 O2 后这条差异只剩"通知到哪"，
  不必再抽共享函数。

## D. 两端差异（建议写进 UI 分层文档）

- Dart `ContentHub` 有而 C++ `ContentRuntime` 没有：`SlotDeclared` / `SlotRevoked`（`ContentChange` 两种）、
  `setBackgroundRoutes`、`updatedAt` / `bytes`、`autoPump`（自带 Timer）、`registrationsOf`。
- C++ 有而 Dart 没有：`Handle` 句柄与 `scopeValid` / `scopeOf`（Dart 直接拿 `SlotScope.valid`）、
  `cachedEntryOf`（Dart 只有 `entryOf`）、`watchCount`、`activeCount`、`dispose` 语义略有不同。
- 这一项与第一轮 A7 是同一个话题，仍未写进文档；本轮不新增结论，只做提醒。

## E. 检查过、没有发现问题的部分

- agentxx `publishUiContentSnapshot` 的快照条目复用（不可变 `shared_ptr`）、`documentVersion` 递增、
  `hasAnimation` / 求值文本沿用：逻辑一致，没有重复解析。
- agentxx `onBroadcastChanged`：广播变化交给 `uiRuntime().notifyVariableChanged`，再按快照前后比较决定通知：
  与第一轮定下的方向一致。
- Dart `ContentHub.renderDocument` 的记忆化与 C++ `Impl::render` 是同一套条件（`rev` + 值指纹 + 作用域）。
- `runUiGenerate` 正常路径的"只完成一次"（同步 notify + 之后抛异常 / 非空 error_out）行为正确。
- musicxx `syncSlots` 做了差分（只有 `syncContents` 没有，见 O1）。
- musicxx `MusicxxUiVariableSources` 的订阅计数与 `unwatch` 分支：成对，未发现错配。

## F. 建议的下一步（按收益 / 成本，需确认是否实施）

1. 小改动先落：X1（Dart 库 order）、X9（`pushUiContent`）、X4（`undefineUiSlot` 通知）、
   X5（两份 routeMap 清理）、X6（死循环与 `_detachAll`）、X7（对齐 setRoute）、O6（换行）。
2. O1（musicxx 注册差分）+ O2（`buildContentPayload` 用出参）：行为不变，省掉重复生成与重复解析。
3. X2 + X3：musicxx `runUiContent` 换 `dispatchToPlugin`，投递失败按失败结束请求；顺手把 X10
   一并改成保留上一份结果。
4. 视情况再做：L1 + L2（删掉 musicxx 的管线类、把 `normalize` / `isDocument` 搬进 Dart 库并清旧注释）、
   O4（inputs 缓存）、O5（快照索引）、L3（命名函数统一）。

## 兼容性判断（musicxx 旧插件）

- X1 / O1 / O2 / O4 / L1 / L2：只改内部实现，输出与协议不变；旧插件无影响。
- X10：覆盖注册时保留上一份结果（与 agentxx 一致），只增不减。
- X2 / X3：实例不存在或投递失败时"结束请求"代替"崩溃 / 一直挂着"，对旧插件只增不减。
- X5 / X6 / X7：共享库内部状态清理与一致性，不涉及 ABI。
- L3：若统一命名规则，取宽松的一方（短名允许带点），旧插件按原样通过。
- X4 / X9 / O5 / O6：只涉及 agentxx。
