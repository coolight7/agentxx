# 完成情况

## 第一期：描述层（子模块 cxx_pluginxx_ui）

- `schema/ui.def.json`：`uiApiVersion` 4 → 5；`Collapse` 加 `loading`；新增 `Spinner`
  （`active` / `intervalMs` / `color`，级别 optional，适配规则 skip）；`adapt` 表加
  `Spinner`。
- `include/pluginxx/ui/item.h`：`Item` 加 `loading` / `active` / `intervalMs` /
  `binds`；新增 `AttrBind`（属性名、表达式、内联频道、fallback）；`Document` 加
  `vars`（名字 → 广播频道）。
- `src/parse.cpp`：任意属性写成 `{"$bind": ...}` 时记进 `binds`（与 kind 无关）；
  `Collapse.loading`、`Spinner` 解析；`parseDocument` 读 `vars`；dump 写回
  `loading` / Spinner 字段；能力段加 `bind`。
- 新增 `include/pluginxx/ui/expr.h` + `src/expr.cpp`：表达式解析与求值（字面量、取值、
  算术与比较、`&&` `||` `!`、`len` / `lookup` / `coalesce` / `str` / `num` /
  `contains` / `has`），节点数与求值步数有上限。
- 新增 `include/pluginxx/ui/resolve.h` + `src/resolve.cpp`：`resolveItem` /
  `resolveItems` / `resolveDocument`（按 `BindEnv` 写回属性；`enabled=false` 时只用
  fallback）。
- `src/adapt.cpp`：客户端不支持 `Spinner` 时清掉 `Collapse.loading`。
- `include/pluginxx/ui/build.h`：新增 `build::collapse(id, title, child, expanded,
  loading)`、`build::spinner(...)`、`build::bind(attr, src, expr, fallbackJson)`。
- `CMakeLists.txt`：`expr.cpp` / `resolve.cpp` 进库。
- 重新生成 `gen/*.g.h`、`gen/*.g.dart`、`docs/`、`fixtures/`（`dart run
  tools/gen_ui.dart`）；本仓库扩展 kit 用 `agent/script/gen_ui_kit.ps1` 重新生成。

## 第二期：渲染层（本仓库客户端）

- `agent/client/src/io/tui/ui_components.cpp`：
  - `Spinner` 渲染：按墙上时间取帧（90ms 一帧，复用 `SpinnerComponent::kDefaultFrames`），
    `active=false` 时不出内容；
  - `Collapse`：`loading` 为真时前导标记换成动画帧，仍可点击展开 / 折叠；
  - 能力表：加 `Spinner`，`bind = true`。

## 第三期：插件桥（本仓库 lib）

- `client_plugin_manager.h`：新增 `resolveUiContentJson` / `uiContentUsesTopic` 与
  `uiBroadcastValues_`。
- `client_plugin_ui_content.cpp`：推快照时对每份内容按当前广播值求值（`vars` +
  内联 `src`）；求值结果与原 JSON 不同时，快照里的 `json` 也换成求值后的文本。
- `client_plugin_manager.cpp`：`onPluginData` 记下频道最近一份值；有内容依赖它时重推
  快照并通知适配器重画（插件不重发界面 JSON）；无关频道不触发。

## 验证

- `cxx_pluginxx_ui_repo`（含 `expr.cpp` / `resolve.cpp`）编译通过；
  `dart run tools/gen_ui.dart --check` 一致。
- `agentxx_lib_repo` / `agentxx_client_repo` / `agentxx_test_repo` 编译通过。
- `client_plugins` 985 项通过，其中新增用例覆盖：内容声明 `vars` + `$bind` →
  没有广播时用表达式里的默认值 → 插件发布广播后快照里的属性变化（`text` 变成 5、
  `loading` 变 true）→ 无关频道不改变内容。

## 待做

- 界面重绘驱动：`Spinner` / `Collapse.loading` 的帧按墙上时间算，但侧边栏只在状态
  变化时重绘，还缺一个"有动画时按 ~90ms 重绘"的驱动。
- `agentxx_ggml_tav` 迁移：模型行改回 `Collapse` + `loading` 绑定，删掉自绘行首与
  动画循环（`startPanelTicker` / `spinnerFrame` / `PanelViewState`）。
- `agentxx_chatbot` 迁移：会话行与任务行改用 `Spinner` / `Collapse.loading` 绑定，
  删掉 tick 定时器与客户端帧序号。
- 文档：`ui-layer.md`（Spinner、`Collapse.loading`、绑定语法与 `vars`）、
  `plugins.md` §9.1/§24.5、生成的 kit 文档、英文同步说明。
