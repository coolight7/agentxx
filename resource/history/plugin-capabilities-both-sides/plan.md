# 计划：内置能力多端注册

## 1. 现状调查

### 1.1 内置插件登记的能力（`register_capability` / `capabilityAsync` / `providePointAsync`）

| 插件 | 能力 | 现在登记在哪 | 适合两端? |
|---|---|---|---|
| `agentxx_mediaxx` | 短名 8 条：`ffmpeg_path` / `ffprobe_path` / `execute_ffmpeg` / `execute_ffprobe` / `fftools_cancel` / `audio_visualization` / `analyse_audio_chorus` / `analyse_picture_color`（全名 `plugin.agentxx_mediaxx.*`），见 `agentxx_mediaxx.cpp` `startSetupAsync` | 只 agent `start` | 是（本地媒体处理） |
| `agentxx_paddle_ocr` | `ocr`（全名 `plugin.agentxx_paddle_ocr.ocr`），`agentxx_paddle_ocr.cpp` `startSetupAsync` | 只 agent `start` | 是（本地图片 OCR） |
| `agentxx_system_monitor` | 官方能力 `agentxx.system_usage`（`agentxx_capability_ids.h`），`sysMonStartSetup` | 只 agent `start`（插件已是双端，client 入口 `sysMonClientSetupAsync` 没登记） | 是（本地系统查询） |
| `agentxx_javascript_engine` | `interpreter.js` / `kind_validate` / `kind_load` / `kind_unload` + 脚本动态登记 | 两端同一 `jsEngineStart` → `jsStartAdvance` | 已经是两端 |
| `example_plugin` | `example.demo`，`exampleAgentSetup` 里直接 `register_capability` | 只 agent 挂载 | 示例插件：client 侧也登记 |
| `example_feature` | 功能埋点实现行（`plugin.example_feature.beat` / `.slow`、`agentxx.agent.context.countTokens`） | agent 挂载 | 否（agent 功能埋点 / LLM） |
| `example_js_execute_command` | 只调用 `plugin.agentxx_javascript_engine.interpreter.js` | 不登记能力 | 不涉及 |

`agentxx_mediaxx` 另有两条 `providePointAsync` 埋点（`agentxx.agent.media.prepare` / `.detect`）：
agent 功能埋点，留在 agent 侧。

### 1.2 client 侧登记能力目前缺的基础

- `ClientIfaces::capabilities`：上一步已补（`client_plugin_kit.h`）。
- 通用表能力查询：`ClientPluginManager` 经 `PluginHostCore` 提供 `<应用名>.capabilities`
  通用表，插件自有的短名能力（`plugin.<插件 id>.<短名>`）在 `PluginHostCore::registerCapability`
  里自动声明；官方 id（`agentxx.*`）要求宿主先声明。
- 官方能力声明：`PluginManager::declareAppCapabilities`（`plugin_manager_points.cpp`）只在
  agent 侧构造时调用；`ClientPluginManager` 没有对应声明 → client 侧登记
  `agentxx.system_usage` 会拿到 `not_declared`。
- 阻塞工作助手：`offloadAsync`（`OffloadAsyncTraits` / `offloadAsync`）定义在
  `agent_plugin_kit.h`（agent 侧头），client 侧插件（`ClientPluginBase`）用不到；
  媒体 / OCR / 系统查询能力的实现体都是阻塞工作，需要两端都可用。
- `plugins.get_own_info` 的 `dataDir`：agent 侧 `PluginManager::getPluginJson` 带 `dataDir`；
  client 侧 `ClientPluginManager::pluginJson`（`client_plugin_manager_domain_services.cpp`）
  没有，`mediaxx` 的 `ownInfoJsonAsync`（`get_own_info`）取不到数据目录。
  client 侧 `agentxx.client.self` 的 `get_own_info`（`getOwnInfoJson`）已带 `dataDir`。

### 1.3 两端入口与上下文

- agent：`struct MediaxxPluginCtx : public PluginBase`（`agentxx_mediaxx.cpp` 第 138 行）、
  `PaddleOcrCtx : public PluginBase`；`start` 做进程级登记，`mount` 做工具 / 权限 / 埋点。
- client：`ClientPluginBase`（`pluginxx::PluginBaseT<ClientIfaces>`，有 `host` / `iface` /
  `log` / `spawn` / `bridge` / `argsJsonAsync`），没有挂载；`create` 里做注册事务，
  `stop` 撤销，导出宏 `AGENTXX_CLIENT_PLUGIN_EXPORT` / `AGENTXX_CLIENT_PLUGIN_LIFECYCLE_EXPORT`。
- `capabilityAsync(ctx, name, fn, opts)`（`pluginxx::kit`）对两种上下文都成立
  （`ctx.iface.capabilities`、`storeShim`、`bridge`、`asyncTableOp` 两端同一套）；
  `capabilityAsync` 已由 `plugin_kit.h` 引入 `agentxx::plugin`。
- client 侧取自己的摘要 JSON 用 `agentxx.client.self` 的 `get_own_info`
  （`ClientIfaces::self`，`ClientPluginBase::dataDirAsync` 用的也是它），经
  `clientTableOpAsync(ctx, ...)` 等结果。

## 2. 方案

### 第 1 步：共享 `offloadAsync`

- 把 `OffloadAsyncTraits` / `OffloadAsyncResult` / `offloadAsync` 从
  `agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h` 移到
  `agent/lib/include/agentxx/plugin/api/plugin_kit.h`（`namespace agentxx::plugin`）。
- 依赖的 `pluginxx::asyncOffload` / `CanceledException` / `PluginxxCancelToken` 由
  `pluginxx/kit/kit.h` 提供，`plugin_kit.h` 已包含；agent 插件经 `agent_plugin_kit.h`
  继续拿到同名函数，源码不用改。
- 文档 SDK 表：`plugin_kit.h` 行补 `offloadAsync`。

### 第 2 步：`ClientPluginManager` 补基础

- `client_plugin_manager.h`：声明 `void declareAppCapabilities();`（与
  `declareClientChannels` 同处）。
- `client_plugin_manager_domain_services.cpp`：实现
  `ClientPluginManager::declareAppCapabilities()`，对
  `agentxx::plugin::capabilities::kAppCapabilities` 逐个 `declareCapability`
  （`impls: many` + `merge: first` + `phases = kCapabilityPhaseMaskImpl`，与
  `PluginManager::declareAppCapabilities` 相同；失败 `XX_LOGW`）。
- `client_plugin_manager.cpp` 构造函数：`declareClientChannels()` 之后调用
  `declareAppCapabilities()`。
- `ClientPluginManager::pluginJson`：结果加 `dataDir`（`find(name)` 到实例后
  `dataDirOfPlugin(*inst)`），与 agent 侧 `getPluginJson` 一致。

### 第 3 步：`agentxx_mediaxx` 双端

- `plugin.yaml`：`sides: [agent, client]`；注释改为"双端插件：工具只在 agent 侧，
  8 条能力两端都登记"；可选接口注释改口。
- `agentxx_mediaxx.cpp`：
  - include `agentxx/plugin/api/client_plugin_kit.h`；
  - 实例状态抽成 `struct MediaxxInstance { configMutex, config, pluginPath, dataDir,
    location, library, worker }`；`MediaxxPluginCtx : PluginBase, MediaxxInstance`，
    新增 `MediaxxClientCtx : ClientPluginBase, MediaxxInstance`（成员名不变）；
  - `snapshotConfig` / `libraryErrorText` / `pathResultJson` / `runQueued` /
    `runCapabilityAsync` / `startSetupAsync` 改成按 `Ctx` 模板；
  - `ownInfoJsonAsync` 两个重载：agent 用 `iface.plugins->get_own_info` +
    `tableOpAsync`；client 用 `iface.self->get_own_info` + `clientTableOpAsync`；
  - 抽出 `registerCapabilitiesAsync(Ctx&)`（8 条能力登记循环）与
    `shutdownMediaxx(Ctx&)`（cancel fftools / worker->stop / library->unload）；
  - agent `startEntry` / `stopEntry` 改为调用抽出的函数；
  - 新增 client 入口：`mediaxxClientStart`（`finishLater` + `spawn` 跑
    `startSetupAsync`，与 agent 同形）、 `mediaxxClientStop`（`shutdownMediaxx` + 完成通知），
    用 `AGENTXX_CLIENT_PLUGIN_EXPORT(MediaxxClientCtx, "agentxx_mediaxx", "1.0.0",
    "...", mediaxxClientStart, mediaxxClientStop)` 导出；
  - 工具 / 路径权限 / 埋点（`mountSetupAsync`）保持 agent 侧不动。

### 第 4 步：`agentxx_paddle_ocr` 双端

- `plugin.yaml`：`sides: [agent, client]`，注释同步。
- `agentxx_paddle_ocr.cpp`：
  - include `agentxx/plugin/api/client_plugin_kit.h`；
  - 状态抽成 `PaddleOcrInstance { configMutex, config, worker }`；
    `PaddleOcrCtx : PluginBase, PaddleOcrInstance` +
    `PaddleOcrClientCtx : ClientPluginBase, PaddleOcrInstance`；
  - `snapshotConfig` / `runOnWorker` / `runRequest` / `runCapability` /
    `startSetupAsync` 改成按 `Ctx` 模板；`startSetupAsync` 读参数用
    `co_await ctx.argsJsonAsync()`（两端 `PluginBaseT` / `ClientPluginBase` 都有）；
  - 新增 client 入口：`paddleOcrClientStart`（协程 `startSetupAsync`）、
    `paddleOcrClientStop`（worker->stop + reset），`AGENTXX_CLIENT_PLUGIN_EXPORT(...)` 导出。

### 第 5 步：`agentxx_system_monitor` client 登记能力

- `SysMonClientCtx` 增加 `CpuGpuMonitor monitor; std::mutex queryMutex;` 与 `querySync()`
  （与 `SysMonCtx::querySync` 同一份实现；可抽自由函数 `queryUsageSync(monitor, mutex)`）；
- `sysMonClientSetupAsync` 开头（在 `!ui` 提前返回之前）登记 `agentxx.system_usage`：
  `capabilityAsync(ctx, capabilities::SystemUsage, [](SysMonClientCtx& c, ...) -> awaitable<string>
  { auto usage = co_await offloadAsync(c, [&c](const PluginxxCancelToken*) { return c.querySync(); });
    co_return usageToJson(usage); })`。

### 第 6 步：`example_plugin` client 登记能力

- `exampleClientSetupAsync` 里登记 `example.demo`（与 agent 相同结果 JSON，
  `impls: many` + `merge: first`，进程级作用域），说明 client 侧也能登记能力。

### 第 7 步：文档

- `docs/zh-cn/design/plugins.md`：
  - §7 双端插件段落：补"适合两端使用的能力在两端入口各自登记（如媒体 / OCR / 系统查询），
    工具与功能埋点仍只在 agent 侧"；
  - §7 SDK 表 `plugin_kit.h` 行补 `offloadAsync`；
  - "内置能力" 段：`agentxx.system_usage` 注明两端都登记（client 宿主构造时也声明官方能力）。
- `docs/en/design/plugins.md`：对应章节同步。

### 第 8 步：测试（`test_client_plugins.cpp`）

- 加载 `example_plugin` 的断言处：`mgr->hasCapability("plugin.example_plugin.example.demo") > 0`。
- 第 13 节 `agentxx_system_monitor`：加载后断言
  `mgr->hasCapability("agentxx.system_usage") > 0`，并调用一次看状态 OK、载荷含 `cpu`。
- 新增一节（在 11.5 后也可）：加载 `agentxx_mediaxx`（目录存在时）：
  - `mgr->hasCapability("plugin.agentxx_mediaxx.ffmpeg_path") > 0`（8 条全查）；
  - `capabilities()->has("plugin.agentxx_mediaxx.execute_ffmpeg")` 等；
  - 卸载后 `!mgr->hasCapability("plugin.agentxx_mediaxx.ffmpeg_path")`。
- 可选：同样加载 `agentxx_paddle_ocr` 断言 `plugin.agentxx_paddle_ocr.ocr` 存在
  （目录存在且插件加载成功才测）。
- （实施时补上）`agent/test/plugin/test_plugins.cpp` 第 43b 节：agent 侧
  `loadPluginAsync` 加载 `agentxx_mediaxx` / `agentxx_paddle_ocr`，断言同名能力
  `hasCapability > 0`、卸载后归 0（目录无产物时跳过）。

## 3. 边界与兼容

- agent 侧能力名、实现与作用域不变；工具注册不变。
- `agentxx_mediaxx` / `agentxx_paddle_ocr` 在 client 进程会加载动态库并起各自工作线程
  （惰性加载 / 空队列），这是"两端加载时都登记能力"的代价。
- `offloadAsync` 移动位置（header-only），插件二进制需要重编才用得到；
  已编译的老插件仍带自己的内联实现，不受影响。
- 插件动态库要重编：`agentxx_mediaxx`、`agentxx_paddle_ocr`、`agentxx_system_monitor`、
  `example_plugin`（`build_plugins.ps1 <名>`）。

## 4. 验证

- 构建：`windows_debug_build.bat --quick`（lib + test）；插件重编：`build_plugins.ps1`。
- 测试：`--log-level warn client_plugins plugins plugin_resources plugin_sdk boundaries config_keys`。

## 5. 风险

- `MediaxxClientCtx` / `PaddleOcrClientCtx` 退出时工作线程要停：client `stop` 必须调用
  `worker->stop()`，否则 `destroy` 时线程未 join 会卡住或崩。
- `mediaxx` client 侧 `libmediaxx.dll` 加载失败只记警告，能力仍登记（实现体返回错误 JSON），
  与 agent 侧行为一致。
- 测试里加载插件需要对应目录在 `exec/plugins`；不在时跳过（沿用 `pluginDirReady` 写法）。
