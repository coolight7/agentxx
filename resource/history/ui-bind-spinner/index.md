# 面板组件绑定与 Spinner

## 基准
- 日期：2026-12-06
- 提交：`50180ab4`
- 难度：B
- 分类：新功能

给描述层加 `Spinner` 组件与 `Collapse.loading`，让组件属性可以绑定广播与表达式，
插件只发布状态即可驱动界面更新；随后把 `agentxx_chatbot` 与 `agentxx_ggml_tav`
两个面板迁移到新写法。

- [plan.md](plan.md)：现状调查、设计、分期
- [work.md](work.md)：每期实际改动与验证

关键文件：

- 描述层：`agent/third_party/cxx_pluginxx_ui/schema/ui.def.json`、`src/parse.cpp`、
  `include/pluginxx/ui/item.h`、`src/adapt.cpp`
- 渲染层：`agent/client/src/io/tui/ui_components.cpp`
- 插件桥：`agent/lib/src/plugin/client_plugin_manager.cpp`、
  `agent/lib/src/plugin/client_plugin_ui_content.cpp`
- 插件：`agent/plugins/agentxx_ggml_tav/`、`agent/plugins/agentxx_chatbot/`
