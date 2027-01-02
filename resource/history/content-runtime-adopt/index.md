# 内容运行时接入（agentxx）

## 基准

- 日期：2026-12-14
- 提交：`4ebf8b06`
- 难度：B
- 分类：重构

## 目标

- agentxx 的插件槽位内容改走共享库 `ContentRuntime`，与 musicxx 的 Dart `ContentHub` 同一套规则；
- `minIntervalMs` 在运行时里生效（现在 C++ 只存字段、Dart 只做简单等待）；
- 两端跑同一份内容运行时夹具，规则改动有共同回归。

## 状态

- 阶段 0 完成：`minIntervalMs`（共享库 `1ca073f`）、`watched`（`a8bc821`）、
  注销内容退掉只有它需要的订阅（`0239e4c`）；两端夹具新增三个用例，C++ 131 / Dart 177 全过。
- 阶段 1 完成：agentxx 槽位内容改走 `ContentRuntime`（`44cb8859`、`1c77de06`）；
  `agentxx_test` 全套 45323 通过 0 失败。
- 待定：快照改成直接读运行时缓存；阶段 2（浮层）未开始。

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

- 两端共用一份内容运行时后，agentxx 删掉了自己的一套“进行中 + 待刷新 + 每内容定时器 + 上次生成
  时刻”（`uiGenerating_` / `uiRefreshPending_` / `uiRefreshTimers_` / `uiGeneratedAt_`）；
- agentxx 没有挂载点概念（快照一次给全部内容），所以位置在第一次注册可生成内容时自动激活一次，
  不按“看得见才请求”收缩；要收缩时再补挂载点上报；
- 工具行内容留在自己的路径：它按 (调用, 折叠/展开) 各生成一份，不是“位置上的内容”；
- 接入时发现并修了运行时的两处缺口：注销内容不退订（`0239e4c`）、重新注册时 watched 变化的差集；
- 快照目前仍由注册表镜像生成（运行时接受结果后同步写镜像），下一步可以改成直接读运行时缓存。
