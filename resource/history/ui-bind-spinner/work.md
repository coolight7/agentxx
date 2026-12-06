# 完成情况

## 第一期：描述层（子模块 cxx_pluginxx_ui）

- `schema/ui.def.json`：`uiApiVersion` 4 → 5；`Collapse` 加 `loading`；新增 `Spinner`
  （`active` / `intervalMs` / `color`，级别 optional，适配规则 skip）；`adapt` 表加
  `Spinner`；能力段加 `bind`。
- `include/pluginxx/ui/item.h`：`Item` 加 `loading` / `active` / `intervalMs` /
  `binds`；新增 `AttrBind`（属性名、表达式、内联频道、fallback）；`Document` 加
  `vars`（名字 → 广播频道）。
- `src/parse.cpp`：任意属性写成 `{"$bind": ...}` 时记进 `binds`（与 kind 无关）；
  `Collapse.loading`、`Spinner` 解析；`parseDocument` 读 `vars`；dump 写回
  `loading` / Spinner 字段 / `$bind`。
- 新增 `include/pluginxx/ui/expr.h` + `src/expr.cpp`：表达式解析与求值（字面量、取值、
  算术与比较、`&&` `||` `!`、`len` / `lookup` / `coalesce` / `str` / `num` /
  `contains` / `has`），节点数与求值步数有上限。
- 新增 `include/pluginxx/ui/resolve.h` + `src/resolve.cpp`：`resolveItem` /
  `resolveItems` / `resolveDocument`（按 `BindEnv` 写回属性；`enabled=false` 时只用
  fallback；求值给 null 时保持字段原样）。
- `src/adapt.cpp`：客户端不支持 `Spinner` 时清掉 `Collapse.loading`。
- `include/pluginxx/ui/build.h`：新增 `build::collapse(id, title, child, expanded,
  loading)`、`build::spinner(...)`、`build::bind(attr, src, expr, fallbackJson)`。
- `CMakeLists.txt`：`expr.cpp` / `resolve.cpp` 进库。
- 重新生成 `gen/*.g.h`、`gen/*.g.dart`、`docs/`、`fixtures/`（`dart run
  tools/gen_ui.dart`）；本仓库扩展 kit 用 `agent/script/gen_ui_kit.ps1` 重新生成。

## 第二期：渲染层（本仓库客户端）

- `agent/client/src/io/tui/ui_components.cpp`：
  - `Spinner` 渲染：按墙上时间取帧（90ms 一帧，本地帧表 `tuiSpinnerFrame()`，
    不引用 `components/spinner.h`，避免渲染层依赖被 boundaries 规则 6 拦下），
    `active=false` 时不出内容；
  - `Collapse`：`loading` 为真时前导标记换成动画帧，仍可点击展开 / 折叠；
  - 能力表：加 `Spinner`，`bind = true`。
- `agent/client/src/io/tui/agent_tui.cpp` + 头文件：新增 `hasUiAnimation()`（读内容快照的
  `hasAnimation` 标记）与 `startUiAnimationTicker()`（90ms 的 asio steady_timer 循环，
  `TUISettings::isAnimationEnabled(AnimationLevel::Low)` 门控），`start()` 末尾调用。
  侧边栏平时只在内容变化时重画，动画要有这个重绘驱动。

## 第三期：插件桥（本仓库 lib）

- `client_plugin_manager.h`：新增 `resolveUiContentJson` / `uiContentUsesTopic` 与
  `uiBroadcastValues_`（频道 → 最近一份值）。
- `client_plugin_ui_content.cpp`：推快照时对每份内容按当前广播值求值（`vars` +
  内联 `src`）；求值结果与原 JSON 不同时，快照里的 `json` 也换成求值后的文本。
- `client_plugin_manager.cpp`：`onPluginData` 记下频道最近一份值；有内容依赖它时重推
  快照并通知适配器重画（插件不重发界面 JSON）；无关频道不触发。
- `client_ui_content.h` + `client_plugin_ui_content.cpp`：内容快照加 `hasAnimation`，
  推快照时按解析后的块树算（`Spinner` 在跑 / `Collapse.loading` 为真），界面线程据此
  决定要不要按帧重绘；按块树判定，不受 JSON 文本格式影响。

## 第四期：agentxx_ggml_tav 迁移

- `tav_panel.h` / `tav_panel.cpp`：删掉 `PanelViewState`、`kPanelToggleAction`、
  `kPanelAnimationMs`、`spinnerFrame` / `isExpanded`；模型行改回 `build::collapse`
  （`id` = `model:<名字>`，`loading` = 该模型是否在跑），展开体挂在 `header.children`。
- `tav_client.cpp`：删掉 `ggml_tav.toggle` 动作注册与客户端展开状态；`render()` 直接
  用 `panelItemsOf(snapshot, hasSnapshot)`。
- `agentxx_ggml_tav.cpp`：删掉 `startPanelTicker` / `panelTickerRunning` 与 stop 里的
  复位；队列 hook 只打脏标记。行首动画由客户端渲染，插件不再按帧推快照。

## 第五期：agentxx_chatbot 迁移

- `chatbot_panel_ui.cpp` / `.h`：删掉 `panelSpinnerFrames` / `panelSpinnerFrame`；
  会话行 running 时用 `build::spinner("accent")`，否则 `·`；任务行排队 / 执行中用
  `Spinner`，完成 `✓`，失败 / 取消 `×`（顺手删掉走不到的分支）。
- `agentxx_chatbot.cpp`：删掉 `kPanelTickMs` / `panelTimer` / `panelLoopActive` /
  `panelTick` / `schedulePanelTick` 与 stop 里的定时器取消；`panelChanged()` 直接在
  插件 io 线程生成快照、申请驱动。

## 验证

- `cxx_pluginxx_ui_repo`（含 `expr.cpp` / `resolve.cpp`）编译通过；
  `dart run tools/gen_ui.dart --check` 一致。
- `agentxx_lib_repo` / `agentxx_client_repo` / `agentxx_test_repo` 编译通过。
- `agentxx_test --log-level warn client_plugins chatbot_core`：1856 项通过 0 失败
  （client_plugins 986、chatbot_core 870）。其中新增 / 改写的用例：
  - 内容声明 `vars` + `$bind` → 没有广播时用表达式里的默认值 → 插件发布广播后快照里的
    属性变化（`text` 变成 5、`loading` 变 true、`hasAnimation` 从假变真）→ 无关频道
    不改变内容；
  - 13b：面板里有 `Spinner`，空闲会话没有；
  - 13c：模型行是 `Collapse`（`id` = `model:<名>`、`loading` = 在跑），不再有
    `ggml_tav.toggle` 动作。
- `agentxx_test --log-level warn tui_ui_items ui_items ui_kit tui_widget`：767 项通过
  0 失败（tui_ui_items 287）。新增用例：`Spinner` 在跑占一行且出帧字符、`active=false`
  不占行；`Collapse.loading` 行首换成动画帧、标题仍在同一列、仍可点、不跑时恢复 `+`。
- `agentxx_test --log-level warn plugins boundaries`：通过（`boundaries` 检查注释与
  文档用词、渲染层依赖边界）。
- 插件单独构建：`agentxx_ggml_tav`、`agentxx_ggml_tav_selftest`、`agentxx_chatbot`
  编译通过。
- 全量 `agentxx_test --log-level warn`：44938 项通过 0 失败。

## 与计划的差异

- 计划里写的能力位是 `ui.spinner` / `ui.bind` 两个名字，实现改成能力段的一个布尔
  `bind`（`Spinner` 直接看 `blocks` 里有没有声明，不另设能力名）；
- 计划里 `Spinner` 带 `frames` 字段让插件给帧序列，实现改成客户端固定帧表
  （`intervalMs` 可调）；插件给帧会让同一动画在不同客户端不一致；
- 计划说"界面层不因为绑定引入定时器"，实际侧边栏需要在有动画时按 90ms 重绘，所以
  客户端加了 `startUiAnimationTicker()`（与绑定无关，只与动画块有关）。

## 剩余事项

- 真机观感：真实推理下侧边栏动画是否顺畅、有没有多余的整栏重绘，需要在有模型的机器上
  目视确认（本次只做到编译与用例层面）。
- Linux / macOS 未构建（改动不含平台相关代码，风险低）。
- GUI 客户端接入指引已补 `Spinner` / `bind`，但没有 GUI 客户端可验证。
- 两个面板的快照里仍带 `tick`，现在只作快照序号（客户端不再用它取帧）；要不要删掉
  这个字段留待下次协议调整时一起决定。
