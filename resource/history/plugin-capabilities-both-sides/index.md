# 内置能力多端注册（client 侧也登记插件能力）

## 基准

- 日期：2026-12-17
- 提交：`101736e2`
- 难度：B
- 分类：新功能

## 目标

- 排查内置插件登记的能力（`agentxx.capabilities` 实现行），把适合两端使用的改成两端都登记：
  agent 侧与 client 侧加载插件时都登记同一批能力。
- `agentxx_mediaxx`（ffmpeg / ffprobe / 频谱 / 副歌 / 主色 8 条能力）是首要例子：
  同一份动态库加 client 入口，两端框架加载时都登记能力。
- 补上 client 侧支持能力登记所缺的基础：通用表能力查询（上一步已补
  `ClientIfaces::capabilities`）、client 侧的阻塞工作 `offloadAsync`、官方能力在 client
  宿主的声明、client `plugins.get_own_info` 的 `dataDir`。

## 状态

- 已完成（见 `work.md`）

## 范围

- `agent/lib`：`plugin_kit.h`（`offloadAsync` 移到两端共用头）、`ClientPluginManager`
  （官方能力声明、`pluginJson` 带 `dataDir`）；
- `agent/plugins`：`agentxx_mediaxx`、`agentxx_paddle_ocr` 加 client 入口与端声明；
  `agentxx_system_monitor`、`example_plugin` 的 client 入口登记能力；
- 文档：`docs/zh-cn/design/plugins.md`、`docs/en/design/plugins.md`；
- 测试：`agent/test/plugin/test_client_plugins.cpp`。
- 不做：工具仍只在 agent 侧；agent 侧行为与能力 id 不变。

## 关键决策

- 能力是否两端登记按"能力本身与端无关"判断：本地文件 / 媒体 / OCR / 系统资源查询这类
  是纯本地函数，两端登记；agent 功能埋点（LLM 上下文等，`providePointAsync`）只在 agent 侧。
- `agentxx_mediaxx`、`agentxx_paddle_ocr` 的清单 `sides` 改为 `[agent, client]`，动态库
  再导出 client 入口；client 入口只登记能力，不登记工具 / 权限 / 埋点。
- 官方能力 id（`agentxx.system_usage`）在 client 宿主也要先声明：`ClientPluginManager`
  构造时按 `kAppCapabilities` 声明一遍（与 `PluginManager::declareAppCapabilities` 对称）。

## 结论

- 内置插件里与端无关的能力改为两端登记：`agentxx_mediaxx` 的 8 条（ffmpeg / ffprobe /
  分析 / 取消）、`agentxx_paddle_ocr` 的 `ocr`、`agentxx_system_monitor` 的官方能力
  `agentxx.system_usage`、`example_plugin` 的 `example.demo`；工具、权限、提示词、附件埋点
  仍只在 agent 侧（`example_feature` 的埋点实现行两轮都不改；`agentxx_javascript_engine`
  两端入口本就共用同一份 `jsEngineStart`）。
- 补上的 client 侧基础：`offloadAsync` 移到两端共用的 `plugin_kit.h`；`ClientPluginManager`
  构造时声明官方能力；`pluginJson` 带 `dataDir`。
- 验证：lib + test 构建通过，4 个插件重编；client_plugins 1404、plugins 752、boundaries 22
  等 11 个模块 0 失败。
