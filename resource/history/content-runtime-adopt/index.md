# 内容运行时接入（agentxx）

## 目标

- agentxx 的插件槽位内容改走共享库 `ContentRuntime`，与 musicxx 的 Dart `ContentHub` 同一套规则；
- `minIntervalMs` 在运行时里生效（现在 C++ 只存字段、Dart 只做简单等待）；
- 两端跑同一份内容运行时夹具，规则改动有共同回归。

## 状态

- 进行中：阶段 0 的 `minIntervalMs` 已完成（共享库 `1ca073f`）；`watched` 与阶段 1
  （agentxx 槽位内容）未开始。

## 范围

- `cxx_pluginxx_ui`：`include/pluginxx/ui/runtime.h`、`src/runtime.cpp`、Dart `content_hub.dart`、
  `fixtures/content-runtime-basic.json` 与两端运行器；
- agentxx：`ClientPluginManager`（槽位内容状态）、TUI 槽位/面板挂载点、FFI 外部壳子的挂载接口、
  `ClientUiSnapshot` 生成、`client_plugins` 用例；
- 不迁：工具行内容（按每次调用生成，模型不同）、工具装饰、浮层（阶段 2 再评估）。

## 关键决策

- 挂载 / 卸载是**客户端本地**信号（TUI 与 FFI 各自上报），与 wire 协议无关；
- `ContentRuntime` 补 `watched`（订阅但不进生成 `context`），承载 agentxx 从文档 `broadcasts`
  算出的 `live` 集合；
- `minIntervalMs` 下沉到运行时：宿主提供单调时钟 `now`，运行时用 `nextDueInMs()` + `pump()`
  交给宿主定时器；Dart 侧可用 `Timer` 自动 `pump`，测试与夹具用假时钟手动 `pump`；
- 快照仍由宿主发布（TUI/FFI 不改读法），快照内容改为从运行时条目生成；
- `force` 绕过“同一份输入不发”的限制，但不绕过最短间隔。

## 结论

- 待补。
