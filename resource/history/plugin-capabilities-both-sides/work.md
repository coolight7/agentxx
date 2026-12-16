# 工作记录：内置能力多端注册

## 改动

### 共享 SDK

- `agent/lib/include/agentxx/plugin/api/plugin_kit.h`：新增“阻塞工作 (两端共用)”一段，
  放入 `OffloadAsyncTraits` / `OffloadAsyncResult` / `offloadAsync`（agent、client 上下文都能用）。
- `agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h`：删掉同一段（改由 `plugin_kit.h` 提供；
  agent 插件包含 `agent_plugin_kit.h` 时照样拿到同名函数，源码不用改）。

### client 主程序

- `agent/lib/include/agentxx/plugin/client_plugin_manager.h`、
  `agent/lib/src/plugin/client_plugin_manager_domain_services.cpp`：
  - 新增 `ClientPluginManager::declareAppCapabilities()`：按 `kAppCapabilities` 声明官方能力，
    形状与 agent 侧 `PluginManager::declareAppCapabilities` 一致（`impls: many` + `merge: first`
    + 只开放 impl 阶段）；
  - `pluginJson` 的结果补 `dataDir`（经 `dataDirOfPlugin`），与 agent 侧 `getPluginJson` 一致。
- `agent/lib/src/plugin/client_plugin_manager.cpp`：构造函数在 `declareClientChannels()` 之后
  调用 `declareAppCapabilities()`。

### 插件

- `agentxx_mediaxx`（`agentxx_mediaxx.cpp`、`plugin.yaml`）：
  - 清单 `sides: [agent, client]`；
  - 实例状态抽成 `MediaxxInstance`，上下文分 `MediaxxPluginCtx`（`PluginBase`）与
    `MediaxxClientCtx`（`ClientPluginBase`）；
  - `snapshotConfig` / `libraryErrorText` / `pathResultJson` / `runQueued` /
    `runCapabilityAsync` / `startSetupAsync` 改为按上下文模板；
  - `ownInfoJsonAsync` 两端各一份：agent 走 `plugins.get_own_info` + `tableOpAsync`，
    client 走 `agentxx.client.self` 的 `get_own_info` + `clientTableOpAsync`；
  - 抽出 `registerCapabilitiesAsync`（8 条能力）与 `shutdownMediaxx`；
  - 新增 `mediaxxClientStart` / `mediaxxClientStop` 与 `AGENTXX_CLIENT_PLUGIN_EXPORT`；
  - 工具、路径权限、附件埋点（`mountSetupAsync`）仍只在 agent 侧。
- `agentxx_paddle_ocr`（`agentxx_paddle_ocr.cpp`、`plugin.yaml`）：
  - 清单 `sides: [agent, client]`；
  - `PaddleOcrInstance` + `PaddleOcrCtx` / `PaddleOcrClientCtx`；
  - `snapshotConfig` / `runOnWorker` / `runRequest` / `runCapability` / `startSetupAsync`
    改为按上下文模板，`startSetupAsync` 读参数改用 `ctx.argsJsonAsync()`；
  - 抽出 `stopOcrWorker`；新增 `paddleOcrClientStart` / `paddleOcrClientStop` 与 client 导出。
- `agentxx_system_monitor`：
  - `queryUsageSync(monitor, mutex)` 抽成自由函数（`SysMonCtx::querySync` 改为调它）；
  - `SysMonClientCtx` 带上 `CpuGpuMonitor` / `queryMutex`；
  - `sysMonClientSetupAsync` 开头登记 `agentxx.system_usage`（在 UI 判断之前，
    没有界面能力的主程序也能调用）。
- `example_plugin`：`exampleClientSetupAsync` 里登记 `example.demo`
  （`impls: many` + `merge: first`，进程级）；文件头注释同步。

### 文档

- `docs/zh-cn/design/plugins.md`：SDK 表 `plugin_kit.h` 行加 `offloadAsync`；§7 新增
  “两端登记的能力”一子条；§8 内置能力 `agentxx.system_usage` 注明两端登记。
- `docs/en/design/plugins.md`：对应三处同步（`offloadAsync`、capabilities registered on both
  sides、system_usage 的说明）。

### 测试

- `agent/test/plugin/test_client_plugins.cpp`：
  - 新增夹具 `invokeCapability(...)`（调用方实例作 caller，状态带锁，有界等待）；
  - 第 5 节：`plugin.example_plugin.example.demo` 存在、调用状态 OK、载荷含插件名；
  - 第 13 节：`agentxx.system_usage` 加载后有实现（`hasCapability > 0`），调用返回
    `cpu` / `cpu_cores` / `mem_total_mb`，卸载后归 0；
  - 新增 13d：`agentxx_mediaxx` 8 条能力都在，`ffmpeg_path` 调用返回带 `path` 的 JSON，
    卸载后 8 条都归 0；`agentxx_paddle_ocr` 的 `plugin.agentxx_paddle_ocr.ocr` 存在、卸载后归 0
    （插件目录没有动态库产物时整块跳过）。
- `agent/test/plugin/test_plugins.cpp`：新增 43b——agent 侧加载 `agentxx_mediaxx` /
  `agentxx_paddle_ocr`，断言同名能力存在、卸载后归 0（同样在目录无产物时跳过）。

## 验证

- 构建：`agent/script/windows_debug_build.bat --quick`（lib + test）通过。
- 插件重编：`agent/script/build_plugins.ps1 agentxx_mediaxx agentxx_paddle_ocr
  agentxx_system_monitor example_plugin`（4/4）；四个 DLL 的链接时间在改动之后，
  新 client 入口已由 client_plugins 测试真实加载验证。
- 测试（`agent/build/windows-debug/exec`，`--log-level warn`）：
  boundaries 22、plugin_sdk 143、plugin_resources 121、client_plugins 1404、plugins 752、
  config_keys 211、plugin_multi_instance 82、plugin_bridge 72、cpu_gpu 55、paddle_ocr 88、
  plugin_executor 674 —— 全部 0 失败。
  - 跑测试时机器 CPU 约 21%（12 核），内存 39.7%。
  - `boundaries` 中间失败过一次：新写的注释与文档里用了停用词“宿主”（9 处），已全部改成“主程序”。
- 换行：改动过的 15 个跟踪文件 `git ls-files --eol` 都是 `w/lf`；新增记录文件无 BOM、无 CR。

## 遗留与说明

- 配置里列了两份插件的 client 主程序会多加载一份动态库并起各自的工作线程（惰性，不调用就
  不会读模型）；agent 侧的能力名、实现与作用域未变。
- `agent/build/windows-debug-output/` 仍是上一次完整构建的产物（插件清单与 DLL 都是旧的），
  要用它需要跑一次完整构建（带 `--copy`）刷新。
- 改动全部留在工作区，没有提交 git；子模块 `cxx_pluginxx` 的 `sides` 解析由维护者单独提交。
