# 接入界面描述层的客户端定义（agentxx 的语义色）

## 基准

- 日期：2026-12-07
- 提交：`943ee02c`
- 难度：B
- 分类：新功能

## 目标

`cxx_pluginxx_ui` 把“客户端专属块”搬出了基础定义：基础定义里不再有 `musicxx.*` 这些块，
`color` 枚举也只留通用语义名。agentxx 以前靠基础表里的 `tool` / `thinking` / `user` /
`assistant` / `system` 这几个会话角色色，改完之后要自己声明回来，否则解析插件 UI 时这些
取值会被当成未知取值退回 `normal`，`uiRoleColor` 里那几条按角色取色的分支就失效了。

这次按库的新机制接入：**客户端定义**（`ClientDefinition`：命名空间 + 块表 + 枚举），
由一份定义文件生成 C++ 头，进程启动时装一次。

## 范围

- `agent/schema/agentxx-ui-blocks.def.json`（新增，只有追加的枚举取值）
- `agent/script/gen_ui_kit.ps1`（加 `--ext-ui`，多摆两份生成物）
- 生成物：`agent/lib/include/agentxx/plugin/api/agentxx_ui_blocks.g.h`、
  `docs/zh-cn/design/agentxx-ui-blocks.md`
- `agent/lib/include/agentxx/plugin/client_ui_content.h`（安装入口声明）
- `agent/lib/src/plugin/client_plugin_ui_content.cpp`（安装入口实现）
- `agent/client/main.cpp`、`agent/test/test.cpp`（进程启动时装一次）
- 用例：`agent/test/client/test_tui_ui_items.cpp`（角色色解析与渲染）、
  `agent/test/core/test_ui_kit.cpp`（外来块的降级预期）
- 文档：`docs/zh-cn/design/ui-layer.md`

## 结论

见 `work.md`。要点：

- agentxx 没有自己的专属块，定义文件只有 `enums.color` 五个角色色，`blocks` 是空的；
  生成物里没有块表，只有 `kClientEnums` 与 `installClientBlocks()`。
- 库侧同时补了一处：`color` 字段的解析原先只认编译进库的基础表，客户端追加的取值只
  对客户端块的字段生效；现在基础表查不到时会再看已安装的定义（C++ 与 Dart 两侧一致）。
- 别的客户端的块现在整块忽略（`musicxx.Shader` 这类不再有“本端不支持→跳过”的分支），
  `test_ui_kit.cpp` 里对应的用例改成验证“外来块忽略”。
- 全量回归 `agentxx_test --log-level warn`：passed=44948 failed=0。
