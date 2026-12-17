# 工作记录：配置挂载插件的 `sides` 参数（列表；未声明 = 全部端；交集语义）

## 改动

### 配置类型（`agent/lib/include/agentxx/agent/config.h`）

- 删除 `enum class PluginSide`（`Auto` / `Agent` / `Client`），新增 `struct PluginSides`
  （`agent` / `client`，默认都是 true = 未声明 = 挂载所有端），提供 `all()` / `agentOnly()` /
  `clientOnly()`；注释写清规则：生效端 = 当前主程序支持的端 ∩ 插件清单声明的端 ∩ 配置声明的端。
- `PluginConfig::sides` 改为 `PluginSides`（默认两端都允许；`AgentConfig::plugins`、
  `AgentHost::Config::pluginList`、FFI 配置等所有用 `PluginConfig` 的入口一起生效）。
- 新增内联 `parsePluginSides(names, unknown)`：认 `agent` / `client`（不区分大小写），认不出的
  取值填进 `unknown` 由调用方记警告；一项都没认出（或列表为空）按未声明处理（两端都允许）。

### 解析入口

- `agent/client/src/config_loader.cpp`（启动 yaml `plugin.list[].sides`）：只接受序列，
  逐项做 `${VAR}` 展开后交给 `parsePluginSides`；写成标量 / 映射 / 序列内非标量项记
  `XX_LOGW` 并忽略（按未声明处理）；未认出的取值逐条警告。
- `agent/lib/src/ffi/ffi_runtime.cpp`（FFI `config_json.plugins[].sides`）：删除
  `pluginSideFromString`，改按数组解析（字符串元素），非数组 / 非字符串元素 / 未认出的取值
  记 `XX_LOGW` 并忽略。

### 两个管理器的过滤（交集）

- `PluginManager::loadConfiguredPlugins`（`plugin_manager_lifecycle.cpp`）：`!pc.sides.agent`
  → 记 info 并跳过（agent 端只支持 agent）。
- `ClientPluginManager::loadConfiguredClientPlugins`（`client_plugin_manager.cpp`）：
  `!pc.sides.client` → 记 info 并跳过；`allowMissingEntry = !pc.sides.clientOnly()`
  （配置只写 client 时，库里缺 client 入口仍然报错；未声明 / 也写了 agent 时允许缺失）。

### 快照与 benchmark

- `agent/lib/src/agent/assembly_snapshot.cpp`：`plugin_declarations[].sides` 改为名字数组
  （顺序 `agent`、`client`），渲染行改为 `sides=[agent,client]`。
- `agent/benchmark/bench_resource.cpp`、`bench_resource_util.h`：去掉 `PluginSide::Auto` 赋值；
  FFI 配置 JSON 的 `"sides": "auto"` 改为 `["agent", "client"]`。

### 测试

- `agent/test/core/test_config_keys.cpp`：`plugin.list[].sides` 条目改为列表类型（默认空 =
  两端都挂载，样例 `sides: [agent]` 读出 `agent`）；`pluginSideText` → `pluginSidesText`。
  已用 `AGENTXX_UPDATE_CONFIG_KEYS=1 … config_keys` 重新生成 `docs/zh-cn/design/config-keys.md`
  与 `agent/schema/config-keys.json`。
- `agent/test/client/test_config_loader.cpp`：新增 `test_plugins_sides_list()`（不写 /
  `[agent]` / `[client]` / `[Agent, CLIENT]` / `[agent, server]` / `[both]` / 标量 `agent`）。
- `agent/test/core/test_assembly_snapshot.cpp`：`PluginSides` 赋值 + 快照 `sides` 为 `["agent"]`。
- `agent/test/plugin/test_plugins.cpp` 第 29 节：配置只写 client → agent 侧跳过；默认（未声明）
  → 加载并传 args。
- `agent/test/plugin/test_client_plugins.cpp` 第 9 节：只写 agent → client 侧跳过；未声明 →
  加载 + args；只写 client → 加载；两端都写 → 加载。

### 文档

- `docs/zh-cn/design/plugins.md` §7 加载规则改成"三者交集 + 配置 `sides` 为列表（不写 = 两端
  都允许）"；`docs/en/design/plugins.md` 对应。
- `docs/zh-cn/design/configuration.md` 与 `docs/en/design/configuration.md` 的 `sides` 说明同步。
- `docs/zh-cn/design/ffi.md`（配置样例 `sides:["agent","client"]` + "插件端 sides" 那条）、
  `docs/en/design/ffi.md` 对应。
- `docs/zh-cn/design/index.md`、`docs/en/design/index.md` 的插件配置示例改成列表。
- `docs/zh-cn/design/config-keys.md`、`agent/schema/config-keys.json`：重新生成。
- `agentxx-config.yaml` 插件段注释新增 `sides` 说明；`agent/client/src/config_loader.cpp`、
  `agent/client/include/agentxx-client/config_loader.h`、`agent/client/main.cpp`、
  `agent/lib/include/agentxx/plugin/client_plugin_manager.h` 里的注释同步。

## 验证

- 构建：`agent/script/windows_debug_build.bat --quick all`（lib + test + client）通过。
- 测试（`agent/build/windows-debug/exec`，`--log-level warn`）：
  config_keys 211、config_loader 456、assembly_snapshot 38、assembly_snapshot_io 57、
  plugins 752、client_plugins 1405、plugin_resources 121、boundaries 22 —— 全部 0 失败。
- 换行：改动过的文件 `git ls-files --eol` 都是 `w/lf`；新增记录文件无 BOM、无 CR。

## 遗留与说明

- 旧写法 `sides: agent`（标量）现在记警告并忽略 → 按未声明处理（两端都允许）。仓库里的
  `agentxx-config.yaml` 没用过标量 `sides`；测试与文档已全部改掉。
- 旧 FFI 配置的 `"sides": "agent"` 字符串同样按未声明处理（文档与警告写明数组写法）。
- FFI `config_json` 的 `plugins[].sides` 解析没有单独的自动化用例（走 yaml 同一份
  `parsePluginSides`，人工检查过；FFI 测试要起 mock 模型与客户端插件管理器，成本高）。
- 没有单独改 FFI API 版本：本次只改配置 JSON 字段的写法，符号、结构体与事件都没动。
