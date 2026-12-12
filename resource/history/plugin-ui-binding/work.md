# 实施记录

## 进度

- [x] 阶段 1：库层 —— `Document` 加 `broadcasts`（`vars` 保留为 deprecated 别名）、
      `AttrBind.follow`、`src` / `topics` / `BindEnv` 字段保留、嵌套容器求值、
      `collectBindTopics()`、重复子块修复、库测试
- [x] 阶段 2：overlay 就地更新 —— `UiVariableReader` / `UiScope`、登记与求值、
      `onOverlayUpdated`、关闭回传、`CustomOverlay::setDocument`、
      `broadcasts` / `data` / `options_json` 新名字
- [x] 阶段 3：数据源统一为广播 —— `state` / `regions`、`local` / `data`、删掉变量概念、
      内容状态按 `ContentHub` 形状、能力段字段（`values.*` / `slots.*`）、
      生成输入（注册的 `broadcasts`）触发重生成、`minIntervalMs` 生效；agent 端广播按需代理
      （`broadcast_watch`、端点登记与初值、声明回调、重连重发、退订）
- [x] 阶段 4：工具装饰与工具行 —— 装饰记住原文 / 广播表 / `data`，`live` 命中就地重算、
      结果变了才换版本并 `onToolDecorUpdated`；工具行条目记住读的广播，命中后失效重生成，
      进行中的请求作废；远端需求改成每次全量重算
- [x] 阶段 5：SDK、能力、文档、示例、全量验证
- [x] 阶段 6：列表项 / 表格 / 键值对等非 Item 结构的值绑定（库侧已在阶段 1 完成，
      示例与文档随阶段 5 补齐）

## 每一步要记的内容

- 改了哪些文件、哪些函数
- 怎么验证的（构建命令、测试名、手工步骤与结果）
- 与计划不一致的地方、原因
- 剩下的问题
- 涉及绑定时额外记：watch 集合 / 计数（增加与归零）、`follow: false` 是否只影响触发
  而没有保留旧值、旧名字告警是否真的能看出来。

## 阶段 1：库层

改了哪些文件（共享仓库 `cxx_pluginxx_ui`，已单独提交 `d4e4651`）：

- `include/pluginxx/ui/item.h`：`AttrBind` 加 `follow`（默认 `true`），前移到结构化数据之前；
  `Document.vars` → `Document.broadcasts`；新增 `BroadcastTable`（名字 → 广播 id，
  `std::less<>` 查找）；列表项 / 表格列 / 单元格 / 键值对 / 菜单项 / 树节点各加 `binds`。
- `include/pluginxx/ui/resolve.h`：`BindEnv` 字段名不动；新增 `BindTopics`、
  `mergeBroadcasts()`、两个 `collectBindTopics()` 重载。
- `src/parse.cpp`：`bindingOf()` 读 `follow`（非布尔告警并按 `true`）；新增
  `collectStructBindings()`；`parseDocument()` 读 `broadcasts`，`vars` 作为 deprecated 别名
  （告警），`local` 保留名与非法项忽略；`dumpDocument()` 写 `broadcasts`；
  `dumpBindsInto()` 统一回写（`follow: false`、`src`、`fallback` 才有内容时写出）；
  列表项 / 表格 / 键值对 / 菜单 / 树节点的解析与回写成对。
- `src/resolve.cpp`：`resolveItem()` 先清空 `out.children` 再递归（修掉子块翻倍），并覆盖
  列表项 `custom`、`headerBlocks` / `footerBlocks` / `toolbar` / `slotFallback`、`client` 里
  `Blocks` 类型的字段；六种非块结构各自的属性写入函数；`resolveBind()` / `resolveStructBinds()`
  共用 fallback + 求值流程；`TopicWalker` 实现 all / live 依赖收集。
- `include/pluginxx/ui/build.h`：`bind()` 追加 `follow` 参数。
- `tests/test_parse.cpp`、`tests/test_resolve.cpp`：广播表往返、`vars` 别名告警、保留名与
  非法项、`follow` 解析与往返（非布尔告警）、非块结构值绑定往返、子块不重复、嵌套容器求值、
  列表/表格/键值对/树的值绑定求值、依赖收集的 all / live 与合并规则、`resolveDocument` 清表。
- `CHANGELOG.md`：补一节说明 C++ 侧的 `$bind` 方言调整（Dart 包不变）。

主程序侧同步（本仓库）：`agent/lib/src/plugin/client_plugin_ui_content.cpp` 的
`doc.vars` → `doc.broadcasts`，`hasAnimationBlock()` 的容器范围补 `custom` / `header` /
`footer` / `toolbar` / `fallback` 与 `client` 下的字段值。

怎么验证的：

```
cmake -S agent/third_party/cxx_pluginxx_ui -B <temp>/ui-tests -DCMAKE_BUILD_TYPE=Debug
      -DCMAKE_PREFIX_PATH=<build>/agentxx-project-install -DBOOST_ROOT=<third_party>/boost-windows-build-debug
cmake --build <temp>/ui-tests --config Debug
<temp>/ui-tests/Debug/cxx_pluginxx_ui_tests.exe
```

结果：`用例 79 个，失败 0 个，断言失败 0 条`（原有 68 个 + 新增 11 个）。
主程序库：`cmake --build agent/build/windows-debug --target agentxx_lib_repo` 通过。

与计划不一致：

- 计划把“非 Item 的值位置”（阶段 6）放在最后单独提交。实际实现时模型、解析与求值三处
  必须一起改才能让往返稳定，因此库层的这部分与阶段 1 一起完成并一起提交；客户端侧
  使用到这些位置的地方留到阶段 5 / 6 再补示例与文档。
- 键值对的属性名：JSON 字段名是 `k` / `v`，所以绑定属性名用它们；`key` / `value` 也接受。
  计划里写的是“属性名就是结构体字段名”，这里按 JSON 字段名（对外可见的名字）为准。

剩下的问题：无（库层）。

## 阶段 2：overlay 就地更新

改了哪些文件：

- 新增 `agent/lib/include/agentxx/plugin/ui_variables.h` +
  `agent/lib/src/plugin/ui_variables.cpp`：`UiVariableReader`（读一个广播原始值的接口）与
  `BroadcastVariableReader`（走 `BroadcastRegistry::read()`）；`UiScope` 给出 `content` /
  `overlay` / `decor` / `tool` 四种取值作用域，`toJson()` 输出 `local` 对象，`read()` 按绑定
  路径取 `{value, data, ...}`。
- 新增 `agent/lib/src/plugin/client_plugin_ui_binding.h` + `.cpp`：`resolveUiDocument()`、
  `resolveUiBlocks()`、`topicsOfDocument()`、`topicsOfBlocks()`、`blocksOf()`、
  `broadcastsOf()`、`dataOf()`、`hasUiAnimation()`、`logBindWarnings()`。没有 `$bind` 的文档
  直接按原文解析（`hasBindValue()` 递归检测），不做多余的重新排版。
- `client_plugin_manager.h`：新增 `UiOverlaySurface`（插件、原始 payload、标题、
  `options_json`、类型、依赖的广播、`data`、求值结果、是否含动画）与
  `notifyOverlayDismissed()`、`uiOverlayHasAnimation()`，私有 `uiVariables()`、
  `onBroadcastChanged()`、`refreshOverlay()`；`PluginUiAdapter` 增加 `onOverlayUpdated()` /
  `onToolDecorUpdated()`（默认空实现）。
- `client_plugin_manager.cpp`：`openOverlay()` 对 CUSTOM 解析 payload（坏 JSON 返回
  `AGENTXX_RESULT_ERR_JSON`）、求值一次并登记依赖；`closeOverlay()` 只清自己的登记；
  `onBroadcastChanged()` 命中登记时重新求值，结果与上次不同才回调；
  `detachDomainRegistrations()` 清掉登记；`SpecKeep` 改用 `options_json`。
- `client_plugin_ui_content.cpp`：`hasAnimationBlock()` 改为委托 `ui::hasUiAnimation()`。
- `client_plugin_api.h`：`AgentxxOverlaySpec.extra_json` → `options_json`（注释说明 CUSTOM 的
  payload 支持 `broadcasts` / `data`）；`client_plugin_kit.h` 增加
  `blocksJson(items, broadcastsJson)` 与
  `showItemsOverlay(title, items, optionsJson, broadcastsJson, dataJson)`，
  `showOverlay()` / `showDiffOverlay()` 的最后参数改名 `optionsJson`。
  JS 引擎的 `extra` 字段一并改为 `options`。
- 客户端：`overlays.h/.cpp` 新增 `overlayBlocksOf()`（`blocks` / 裸数组 / 单块对象都认）与
  `CustomOverlay::setDocument()`（内容相同不动，清掉已消失控件的焦点，保留折叠状态、
  滚动位置与表单状态）；`agent_tui.h/.cpp` 新增 `updateOverlay()`，`openOverlay()` 先建后
  pop/push（失败保持原界面），Esc 关闭时回传 `notifyOverlayDismissed()`；
  `tui_plugin_adapter.h` 增加 `onOverlayUpdated` → `postToUi` → `updateOverlay`。
- 测试：`test_tui_surface.cpp` 新增“就地换内容”用例；`test_client_plugins.cpp` 第 22 段
  （打开时求值、广播命中更新一次、值不变不通知、关闭后不通知、坏 JSON 返回错误、
  换插件与卸载清登记、`local.data`）。

怎么验证的：

```
cmake --build agent/build/windows-debug --config Debug --target agentxx_client_repo
cmake --build agent/build/windows-debug --config Debug --target agentxx_test_repo
agent/build/windows-debug/exec/agentxx_test.exe --log-level warn tui_surface
agent/build/windows-debug/exec/agentxx_test.exe --log-level warn client_plugins
agent/build/windows-debug/exec/agentxx_test.exe --log-level warn plugin_sdk tui_form tui_interrupt
                                     tui_context_overlay tui_ui_items
```

结果：`tui_surface` 856 通过 / 0 失败；`client_plugins` 1013 / 0；`plugin_sdk`、`tui_form`、
`tui_interrupt`、`tui_context_overlay`、`tui_ui_items` 合计 944 / 0。

与计划不一致：

- 计划写的是“控件值不被新文档覆盖”。实际按“用户改过的保留、没动过的跟随新文档值”实现，
  也就是 `state.edited ? editText : defaultEditText(item)` 原本的语义：插件反复重发同一份
  描述时不会打断正在输入的文本，而普通展示值照常跟着新文档走。用例按这个语义写：输入框
  先点击输入再换文档，输入内容保留；另一个没动过的控件换成新值。
- `onToolDecorUpdated()` 这次只加了接口，实现留到阶段 4。

剩下的问题：示例插件里还没有 overlay 绑定演示（放到阶段 5 与示例一起做）。

## 阶段 3：数据源统一为广播

改了哪些文件：

- `agent/schema/ids.def.json` + 生成物：`connection_state` → `state`、`ui_layout` → `regions`
  （生成物用 `pwsh -File agent/script/gen_ids.ps1` 重建）；仓库内订阅方
  （`chatbot_client.cpp` / `tav_client.cpp`）改订 `state`，读 `connState` 的方式不变。
- `client_ui_content.h`：删掉 `kClientUiVar*`（state / regions / 六个工具行变量），
  `buildClientUiSlotCatalog()` 不再上报变量清单，`ClientUiToolScope` 加 `toolCallId`
  （表达式里是 `local.id`）。
- `client_plugin_ui_content.cpp`：删 `collectContentTopics` / `hasAnyBinding` /
  `resolveUiContentJson` / `uiContentUsesTopic` / `clientUiVariableJson` /
  `clientUiContextJson(content, valueOf)`；新增 `refreshContentTopics`（算 `all/live/input`）、
  `forgetContentTopics`（撤销时退回远端需求）、`clientUiContextJson(content)`（声明过的广播当前值 +
  `local`）与 `toolUiContextJson`（`local.tool` = 名字 / 参数 / 结果 / 宽度 / 状态，参数与结果
  都是原文）；快照求值改走 `ui::resolveUiDocument()` + `UiScope::content()`。
- `client_plugin_manager.h/.cpp`：新增 `contentTopics_`、`uiRefreshPending_`、
  `uiRefreshTimers_`、`uiGeneratedAt_`、`watchDemand_` / `watchSent_` 与
  `retainRemoteTopics` / `releaseRemoteTopics` / `syncBroadcastWatch` / `resendBroadcastWatch`；
  `publishRegionBroadcast` / `regionBroadcastJson` / `sessionStateJson`；
  `publishBroadcastFrom()` 遮蔽基类调一次 `onBroadcastChanged()`；
  `onBroadcastChanged()` 同时处理 overlay（`live`）、内容（`live` 重算通知 / `input` 请插件重算）、
  远端需求；内容通知改成“求值结果与快照里的文本相同就不通知”；
  `onPluginData()` 删掉旧的绑定段；构造时发一次 `state` 与 `regions` 初值；`onReady()` 重发整个
  watch 集合（重连后才有初值）。
- `client_plugin_kit.h`：`ContentSpec.deps` → `ContentSpec.broadcasts`（名字 → 广播 id），
  注册时只把 id 写进框架的 `deps_json`，`Content::generate` 把上下文里的 id 键换回名字；
  `ToolRow::kDepsJson` 改成 `[]`，`ToolRow::generate` 改读 `local.tool` / `local.part`。
- 能力段（`tui_plugin_adapter.h`）：新增 `values.bindings/interpolation/expressions/kinds` 与
  `slots.args/fallback/declare/maxNesting`。
- 按需代理：`WireBroadcastWatch` + `MsgType::BroadcastWatch`（`agent_io_transport.h` /
  `wire_protocol.h` / `wire_protocol.cpp`）、 `SessionServerAgentIO::handleBroadcastWatch` /
  `onBroadcastDeclared` / `dropBroadcastWatch` / `sendBroadcastValue`（每连接 256 条上限、
  `scope: system` 不代理、未声明先进 `pending`、断线退订）、`PluginUiAdapter::watchBroadcasts`
  （默认空实现）+ `TuiPluginAdapter` → `TUIClientAgentIO::sendBroadcastWatch`。
- `cxx_pluginxx` 子模块：`BroadcastRegistry::setDeclareCallback`（首次声明后锁外回调一次）。
- 插件：`example_js/plugin.js` 的工具行改用 `local.tool` / `local.part`；
  `agentxx_javascript_engine.cpp` 的 `registerUiContent` 接受 `broadcasts` 对象（只把 id 交给框架，
  调用脚本前把上下文的 id 键换成名字）。

怎么验证的：

```
cmake --build agent/build/windows-debug --config Debug --target agentxx_lib_repo
cmake --build agent/build/windows-debug --config Debug --target agentxx_client_repo
cmake --build agent/build/windows-debug --config Debug --target agentxx_test_repo
AGENTXX_UPDATE_WIRE_SCHEMA=1 agentxx_test wire_schema   # 重生成 agent/schema/wire-schema.json
agentxx_test --log-level warn client_plugins wire_schema wire_roundtrip
agentxx_test --log-level warn plugin_broadcast plugin_sdk remote_agent boundaries config_keys
agentxx_test --log-level warn tui_surface tui_form
pwsh -NoProfile -File agent/script/build_plugins.ps1     # 插件跟着 kit 头文件重编
```

结果：`client_plugins` 1034 / 0（新增 `follow: false`、生成输入重生成、远端需求三条用例）；
`wire_schema` 1430 / 0、`wire_roundtrip` 286 / 0、`plugin_broadcast` 113 / 0（含声明回调）、
`plugin_sdk` 142 / 0、`remote_agent` 602 / 0、`config_keys` 211 / 0、`boundaries` 22 / 0、
`tui_surface` 856 / 0、`tui_form` 83 / 0。

与计划不一致：

- `follow: false` 只写在 `$bind` 的**对象**形态里（`{"$bind": {"expr": "…", "follow": false}}`）；
  字符串形态（`{"$bind": "…"}`）没有位置放 `follow`。测试里一开始写成平级字段，库按“没有 follow”
  处理，改成对象形态后符合预期。
- 工具行上下文里 `args` / `result` 保持**原文文本**（与 `ClientToolRowInput` 的约定一致），
  没有改成解析好的 JSON。
- `watchBroadcasts` 的名单在内容侧于“生成结果到达”后才会出现（依赖集来自文档的 `broadcasts`
  表），注册当时为空。

剩下的问题：工具装饰与工具行还没有接 `live` 集合的失效重算（阶段 4）。

## 阶段 4：工具装饰与工具行

改了哪些文件：

- `client_plugin_manager.h`：`ClientToolDecor` 加 `rawItems`（插件给的原文）、`items`
  （求值后的展开体）、`broadcasts`、`data`、`topics`；`ClientToolRenderEntry` 加
  `toolCallId` / `toolName` / `topics`；`ClientToolRenderCache` 加 `invalidateTopic()`、
  `appendTopics()`、`stale_`；`UiBindTopics`（库的 `BindTopics` 加一个生成输入集合）
  取代原来的私有 `ContentTopics`；`ContentTopics` 改成它的别名；新增
  `refreshToolDecor()` / `refreshToolRows()` / `rebuildWatchDemand()` 与 `watchDesired_`、
  `toolLocalJson()`。
- `client_plugin_manager.cpp`：
  - `updateToolDecor()`：读 `data` / `broadcasts`，注册时按当前值求值一次，记 `topics`
    （`rawItems` 留原文，重算不拿上次结果当输入）；删除时同样重算需求集合；
    顺手修了“实例注册信息同步”复用了 `replaced` 变量导致可能不补记录的问题。
  - `onBroadcastChanged()`：新增装饰与工具行两段（overlay 与内容之间），
    `refreshToolDecor()` 命中 `live` 才重算、求值结果不同才换版本并逐个通知；
    `refreshToolRows()` 掉缓存条目后通知界面重新请求。
  - `performToolRender()`：请求对象改成 `shared_ptr<const T>`（收尾求值要读
    `local.tool`，不在两处各拷一份大段文本）；收尾时先按 `{}`/`{json,data}` 两种形态
    解析结果，文档形态按 `UiScope::tool()` + 文档 `broadcasts` 求值一次并记下 `topics`，
    再折成折叠头一行（`plainTextJson` 首行）或展开体块数组；写入后重算远端需求。
  - overlay 四处登记变化、`detachDomainRegistrations()` 改成调 `rebuildWatchDemand()`。
- `client_plugin_ui_content.cpp`：`toolContentDone()` 不再扁平化，改为把原文交给 io 线程
  （绑定求值只能在那里做）；`toolUiContextJson()` 与工具行求值共用 `toolLocalJson()`；
  `retainRemoteTopics` / `releaseRemoteTopics` + 计数表删掉，换成
  `rebuildWatchDemand()`（扫 overlay / 内容 / 装饰 / 工具行），`syncBroadcastWatch()`
  改成与 `watchDesired_` 求差集。
- `tui_plugin_adapter.h`：`onToolDecorUpdated` → `requestRedraw()`（消息块缓存键含装饰版本号）。
- 测试（`test_client_plugins.cpp`）：Mock 适配器补 `onToolDecorUpdated` / `onToolRenderUpdated`
  计数；新增 `testToolRowBindGenerate`（生成结果带 `broadcasts` + `$bind`，带可选延迟）；
  新增两段用例（装饰 / 工具行）。

怎么验证的：

```
cmake --build agent/build/windows-debug --config Debug --target agentxx_lib_repo
cmake --build agent/build/windows-debug --config Debug --target agentxx_client_repo
cmake --build agent/build/windows-debug --config Debug --target agentxx_test_repo
agentxx_test --log-level warn client_plugins
agentxx_test --log-level warn tui_surface tui_form boundaries plugin_broadcast
```

结果：`client_plugins` 1081 / 0（新增 47 条断言）、`tui_surface` 856 / 0、`tui_form` 83 / 0、
`plugin_broadcast` 113 / 0、`boundaries` 22 / 0。新用例覆盖：

- 装饰注册时就求值（`items` 是当前值、`rawItems` 仍是带 `$bind` 的原文、`topics.live` 只含
  自己读的广播）；
- 广播命中只重算命中的那份并通知一次（另一份版本号不变）；值不变不通知；
- `follow: false` 不触发重算，但 `all` 里仍有它（远端仍给当前值）；
- 撤销装饰后不再被叫醒；界面渲染路径读的是求值后的 `items`；
- 工具行文档带绑定：折叠头内容 = 当前广播值，条目 `topics.live` 记下名字；广播命中后
  条目消失 + `onToolRenderUpdated` 一次，再次请求拿到新值；
- 进行中的请求作废：结果未回就失效，晚到的那份不写进缓存。

与计划不一致：

- 计划里叫 `allTopics` / `liveTopics` 与 `invalidate(key)`，实现上叫 `topics.all` /
  `topics.live` 与 `invalidateTopic(id)`（按广播名失效：界面只知道名字，不需要自己算键）。
- 计划写“按 topic 计数”维护远端需求；实现改成每次全量重算（`rebuildWatchDemand()`）。
  四种界面的涨消来自很多处，计数容易漏减；内容、装饰、工具行条目数量都在几十量级，
  扫描一遍的开销可以忽略。
- 工具行结果的扁平化从插件线程（`toolContentDone`）挪到了 io 线程（`performToolRender`
  的收尾）：只有那里能拿到管理器与当前广播值，而绑定求值必须在写缓存前做。“没内容”的
  判定口径没变（折叠头取纯文本、展开体取块数组）。
- `ClientToolRenderCache::stale_` 只对“已有条目、又有新请求在跑”的键生效：
  首次渲染还没回来时没有条目，也就没有依赖可判断，晚到的结果仍然上屏
  （下一条广播到达后再失效）。

剩下的问题：阶段 5（SDK / 能力 / 文档 / 示例 / 全量验证）与阶段 6（非 Item 值位置已实现，
只需补示例与文档）。

## 阶段 5：SDK、能力、文档、示例、全量验证

改了哪些文件：

- `client_plugin_kit.h`：`DecorSpec` 加 `broadcasts` / `data`，`setToolDecor` 把它们写进
  载荷（空对象不写）。`blocksJson` / `showItemsOverlay` 的 `broadcastsJson` / `dataJson`
  参数与 `ContentSpec.broadcasts` / `ToolRow` 读 `local.tool` 已在阶段 2–3 完成。
- `example_plugin`（client 侧）：新增两个命令，演示新写法：
  - `/example_overlay`：`showItemsOverlay` 打开一份绑 `agentxx.client.state` 的弹窗，
    `data` 里放常量，`local.data` 在表达式里可读；
  - `/example_decor {"toolCallId":"…"}`：用 `DecorSpec` 给某次工具调用写展开体，
    绑同一条广播（折叠头不绑定）。
  两个命令的注册改成共用一个局部 `registerCommand` 协程（原来每个命令重复一段表调用）。
- 测试（`test_client_plugins.cpp`）：新增第 39 段，用两个命令分别验证弹窗载荷的求值结果
  与装饰的 `topics.live` / `items`；同时固定一条 `agentxx.client.state` 值，断言才有确定值。
- 文档（中英同步）：
  - `docs/zh-cn/design/ui-layer.md` §2 / §8 / §11 / §12.2 与 `docs/en/design/ui-layer.md`
    对应章节：§8 换成“四个界面 + 五个名字 + `local`/`data` + 重算时机 + 跨端按需转发”；
  - `docs/zh-cn/design/plugins.md`：客户端广播表（`state` / `regions`）、§9.3 overlay
    （`options_json`、CUSTOM 载荷、就地更新）、§9.4 `agentxx.client.regions`、工具特化
    渲染（工具行 `local.tool` 与生成结果里的绑定、装饰载荷与重算）、§9.6 声明式界面
    （两张 `broadcasts` 表、`local`、JS 桥示例）、两处 `connection_state` → `state`；
  - `docs/en/design/plugins.md`：广播清单、`ContentSpec.broadcasts`、工具行与装饰两节；
  - `docs/zh-cn/design/tui.md`：尺寸通知改成 `agentxx.client.regions`；
  - `AGENTS.md` §3.4：补“四种界面共用一套绑定”、五个名字与 `follow` 一句。

怎么验证的：

```
cmake --build agent/build/windows-debug --config Debug          # 全量
pwsh -NoProfile -File agent/script/build_plugins.ps1            # 27 个插件全部 ok
agentxx_test --log-level warn                                   # 全量
```

结果：分发 45232 通过 / 6 失败；`client_plugins` 1095 / 0（新增第 39 段 14 条断言）、
`boundaries` 22 / 0。6 条失败与本任务无关（已逐条核到具体提交）：

- `ui_snapshot` 2 条：`form_controls` 基线是 2026-10-06 的，`ui_components.cpp` 在
  2026-12-09 的 `f6a00194`（按钮位置）改了布局，基线没重生；
- `share_store` 1 条 + `input_delivery` 3 条的同一原因：今天的 `650930ad` 把提示文本里的
  id 包上了反引号（`` ID `call:1` ``），测试里的期望字符串与 `shareStoreIdsInText()`
  解析还是旧格式。

阶段 6（非 Item 值位置）：库侧在阶段 1 已实现（`ListItem` / `TableColumn` / `TableCell` /
`KeyValuePair` / `MenuItem` / `TreeNode` 各带 `binds`，解析 / 回写 / 求值 / 依赖收集
成对），库测试覆盖；本轮在 `ui-layer.md` §8.2 写清“这些位置同样能写 `$bind`”。

剩下的问题：

- 手工验收（TUI 里每秒变一次的数字、Esc 后不再更新、连续点击不丢）需要交互终端，
  本次没做；自动化侧由 `client_plugins` 与 `tui_surface` 覆盖。
- 上面 6 条失败已各自修好（另两个提交）：重生 `form_controls` 基线（`3bb31e68`）；
  测试的期望字符串与解析函数跟上反引号格式。

## momoxx 侧（另仓，本仓库只留约定）

- 弹窗 payload 改成文档：
  `{"broadcasts": {"v": "plugin.agentxx_momoxx.volume"}, "data": {...}, "blocks": [...]}`；
  音量广播形如 `{"devices":{"<cid>":{"value":30,"max":100,"known":true}}}`。
- 打开时把当前值需要的参数放进 `data`（求值时在 `local.data`），不要指望第一帧一定有
  广播值。
- 只读一次的标题类绑定写 `follow: false`；随推送变化的数字保持默认。
  注意 `follow: false` 不冻结值：弹窗因其他广播重算时照样读当前值。
- 不再需要"节流 + 关掉重开"的补画逻辑；Esc 关闭后广播继续到达不会出错。

## 共享仓库与 musicxx

- `PluginxxUiContentSpec.deps_json` 不改名：musicxx 的 C++ 宿主（`musicxx_host_ui.cpp` /
  `js_engine.cpp`）直接读写它；agentxx 的 kit 负责 `broadcasts`（名字 → id）到
  `deps_json`（id 数组）的转换，并把生成上下文换成名字键。
- 共享框架 `cxx_pluginxx` 的 `UiSlotCatalog` 变量清单与 `isKnownVariable()` 不动
  （musicxx 用它登记自己的变量）；agentxx 传空清单，`deps_json` 校验从拒绝改成告警。
- Dart 包与 musicxx 的 `{"var":…}` / 值表达式 / `ContentHub` 本轮不动；两套运行时并存。
- 共享 `cxx_pluginxx_ui` 的 `CHANGELOG.md` 与文档补一节 C++ `$bind` 方言说明；
  本轮**不删** `src` / `vars`（deprecated），`deps_json` 也不改名。
- 下一任务（与 musicxx 统一）的路线与 `local` → `scope:agentxx.*` 映射见
  `plan.md` §13.6。
- musicxx 升级子模块的检查清单见 `plan.md` §13.5。
