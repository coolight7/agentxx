# 方案：接入客户端定义

共享库的设计与来龙去脉在另一个项目的任务记录里
（mymusic `docs/history/pluginxx-ui-client-split/`）；本文只记 agentxx 侧怎么接。

## 现状调查

- 库把 musicxx 的十个专属块与五个角色色从基础定义里删掉以后，
  `pluginxx::ui::gen::kEnumColor` 只剩 `normal` / `hint` / `accent` / `title` / `error` /
  `warning` / `success`。`src/parse.cpp` 的 `fieldColor()` 只查这张表，未知取值退回默认。
- agentxx 的 `color` 取值经两处使用：`agent/client/src/io/tui/plugin_ui_items.cpp` 的
  `uiRoleColor()`（角色 → 主题色）与 `agent/client/src/io/tui/ui_components.cpp` 的
  `itemColor()` / `buttonRoleOf()`（按钮样式）。两处都直接比对字符串，所以只要解析阶段
  把值保留下来，取色就照旧。
- agentxx 没有自己的专属块：`kTuiBlockNames` 里全是库的基础组件，插件 UI 也没有
  `agentxx.*` 的块；`musicxx.Shader` 只是用例里当“客户端专属块”的样本。
- 库里“客户端定义”的生成器入口是 `tools/gen_ui.dart --ext-ui <定义文件>`（`--targets`
  决定产出 C++ / Dart，agentxx 只要 C++），生成物里带 `installClientBlocks()` 与一个
  “包含即安装”的 inline 变量。

## 方案

1. 定义文件 `agent/schema/agentxx-ui-blocks.def.json`：`client` = `agentxx`，`blocks` 空，
   `enums.color` 追加 `tool` / `thinking` / `user` / `assistant` / `system`。
2. `agent/script/gen_ui_kit.ps1` 加 `--ext-ui`、`--blocks-namespace 'agentxx::ui::blocks'`，
   把 `agentxx_ui_blocks.g.h` 摆进插件 SDK 头目录、`agentxx-ui-blocks.md` 摆进设计文档目录。
3. 安装入口 `agentxx::plugin::installAgentxxUiDefinition()`（声明在 `client_ui_content.h`，
   实现在 `client_plugin_ui_content.cpp`），进程启动时调用：`agent/client/main.cpp` 与
   `agent/test/test.cpp`。用例与正式启动走同一个安装点，避免“用例装了、程序没装”。
4. 用例：
   - `test_tui_ui_items.cpp`：角色色保留原值、大小写归一、未知色退回默认；
     再渲染一遍，确认取到的是主题里的 `toolColor`。
   - `test_ui_kit.cpp`：原来用 `musicxx.Shader` 当“本端不支持的专属块”，现在别的客户端的块
     整块忽略，改成 `other.Shader` 并验证它在完整能力下也被忽略。
5. 顺带把 agentxx 代码注释里提到 `musicxx.Shader` 的两处改成中性说法（能力段说明）。

## 边界

- 不给 agentxx 造专属块；`blocks` 留空就是“这份定义只追加词表”。
- 不在业务层自己判颜色合法性：合法性只由库按定义决定，渲染层继续按字符串取色。
- 插件进程（in-process 加载）与 agent / client 用同一份定义，没有第二份词表。

## 数据兼容

- 已发布的插件 UI 里如果写了这几个角色色，解析结果与以前一致（值原样保留）。
- 插件写了既不在基础表也不在追加取值里的颜色，行为与以前一致：退回默认色。

## 分步实施

1. 新增定义文件，改生成脚本，跑一次生成。
2. 加安装入口并接到 `main.cpp` / `test.cpp`。
3. 改用例、改注释。
4. 升子模块指针，构建 + 定向测试 + 全量回归。
5. 文档：`docs/zh-cn/design/ui-layer.md`（英文同步检查）。

## 验证

- 构建：`cmake --build agent/build/windows-debug --config Debug`。
- 定向：`agentxx_test`（`test_tui_ui_items` / `test_ui_kit` / `test_boundaries`）。
- 全量：`agentxx_test --log-level warn`，与上轮基线对比条数。

## 风险

- 安装点漏了会导致角色色静默退回普通色（没有报错），所以用例要能在“没装定义”时失败。
- 库侧 `fieldColor` 的改动改变了基础字段的词表来源：没装定义的客户端行为不变（只查基础表）。
