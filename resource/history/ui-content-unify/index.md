# 插件界面内容逻辑统一到 C++（内容运行时统一）

## 基准

- 日期：2026-12-16
- 提交：`e91e1637`
- 难度：A
- 分类：重构

## 目标

- 内容运行时的处理逻辑只留一份，写在 C++ 共享库里：注册、激活、变量订阅、串行请求
  与最短间隔、结果引用自动订阅、渲染记忆化、插槽形态取舍。
- agentxx 的 TUI 与将来的 GUI 读同一份运行时结果；musicxx 与 agentxx 用同一份实现。
- Flutter 渲染层只做「解析 → 适配 → 渲染」，不再依赖 Dart 的 `ContentHub` 状态机。
- musicxx 的 JS 旧插件兼容保持不变；以后加字段、加能力时不要求现有插件改写法。

## 状态

- 规划中：只写了设计，没有改代码。等确认后按 `plan.md` 分步实施。

## 范围

- 涉及：
  - `cxx_pluginxx_ui`：C++ `ContentRuntime`、Dart 包 `pluginxx_ui`、新目标
    `cxx_pluginxx_ui_host`（共享的主程序衔接层，位置待确认）；
  - `cxx_pluginxx`：`pluginxx::host` 的界面存储与生成调用（只被使用，不改接口）；
  - agentxx：`ClientPluginManager` 的界面内容部分（`client_plugin_ui_content.cpp`、
    `client_plugin_manager.h`、`client_ui_content.h`）、FFI（`ffi_client_plugin.cpp`、
    `ffi_api.h`）；
  - musicxx 包：`src/host/musicxx_host_ui.cpp`、主程序事件与 FFI、`src/include/*`、`lib/src/*`；
  - musicxx 应用：`lib/plugin/externPlugin/` 的传输层、管线、渲染文件与页面。
- 不做：插件框架里与界面无关的表；TUI 渲染细节与 Flutter 渲染实现；
  agentxx GUI 的界面本身（只做它要的内容通道与数据形状）。

## 关键决策

- 内容状态机只有一份：C++ `pluginxx::ui::ContentRuntime`。Dart `ContentHub` 在迁移完成后删掉。
- 主程序衔接（激活策略、定时器、生成派发、快照输出的数据来源）也并成一份，放在
  `cxx_pluginxx_ui` 仓库的新目标里，agentxx 与 musicxx 都改用它（待确认，见 plan §3.5 第 2 步）。
- 求值（属性绑定）在 C++ 运行时里做；渲染器只解析、适配、渲染。
- 跨进程只传求值后的内容文本与版本号，不传文档对象；逐条增量推送，只推给已挂载的插槽。
- JS 旧插件兼容面不动（JS 看到的字段名与形状、kit、对 `musicxx.ui.*` 的调用）。
- 两处主程序的变量值都收在 C++ 广播表里（musicxx 的全局变量已发到主程序广播表），
  musicxx 不需要新开一条取值通道，只有“没有同名广播频道”的少数量要单独处理。

## 结论

- （实施后填写）
