# 计划：配置挂载插件的 `sides` 参数（列表；未声明 = 全部端；交集语义）

## 1. 现状调查

### 1.1 配置 `sides` 目前是单值枚举

- `agent/lib/include/agentxx/agent/config.h`：
  - `enum class PluginSide : uint8_t { Auto=0, Agent, Client }`（第 195-203 行）
  - `PluginConfig::sides = PluginSide::Auto`（第 228 行）
- yaml 解析：`agent/client/src/config_loader.cpp` 第 1099-1120 行（`node["sides"].as<std::string>("auto")`，
  接受 `auto` / `agent` / `client`，`both` 被默默接受不报错，非法值警告回退 `auto`）。
- FFI 配置 JSON：`agent/lib/src/ffi/ffi_runtime.cpp` 第 56-64 行 `pluginSideFromString` 与
  第 238-252 行（`"sides": "agent|client|auto"` 字符串）。
- 加载过滤：
  - agent 侧 `agent/lib/src/plugin/plugin_manager_lifecycle.cpp` `loadConfiguredPlugins`
    第 1323 行：`pc.sides == PluginSide::Client` → 跳过；
  - client 侧 `agent/lib/src/plugin/client_plugin_manager.cpp` `loadConfiguredClientPlugins`
    第 925 行：`pc.sides == PluginSide::Agent` → 跳过；第 931 行：
    `allowMissingEntry = (pc.sides != PluginSide::Client)`。
- 装配快照：`agent/lib/src/agent/assembly_snapshot.cpp` `pluginSideKey()`（第 48-57 行）、
  `item["sides"]`（第 303 行）、渲染行（第 634-638 行 `sides={}`）。
- 插件清单侧的 `sides` 已是列表：`agentxx/plugin/plugin_sides.h` 的 `PluginDeclaredSides`
  （`declared` / `agent` / `client`），解释函数 `parsePluginDeclaredSides`（`plugin_sides.cpp`）。
  "主程序支持的端" 目前由两个管理器隐式表示（agent 管理器只管 agent 端、client 管理器只管
  client 端）：`loadPluginAsync` / `loadNativeAsync` 里再按清单 `sides` 跳过（不含本端 → 跳过）。

### 1.2 其他构造 `PluginConfig` 的位置

- `agent/client/main.cpp` 第 357-360 行（`applyPluginListConfig` 直接搬运 `pc.sides`）。
- `agent/lib/src/agent/session_runtime.cpp` 第 138-142 行（`AgentHost::Config::pluginList =
  ctx->agentConfig->plugins`，即 agent 创建配置直接沿用 `PluginConfig`）。
- `agent/benchmark/bench_resource.cpp` 第 91 / 1197 行、`bench_resource_util.h` 第 1067 行。
- 测试：`test_config_keys.cpp`（`pluginSideText`、`plugin.list[].sides` 条目与生成物）、
  `test_assembly_snapshot.cpp`（`pc.sides = PluginSide::Agent`、快照 `sides` 断言）、
  `test_plugins.cpp` 第 29 节、`test_client_plugins.cpp` 第 9 节。

### 1.3 文档里需要同步的位置

- `docs/zh-cn/design/config-keys.md`（生成物，`plugin.list[].sides` 行与样例）与
  `agent/schema/config-keys.json`（生成物，由 `AGENTXX_UPDATE_CONFIG_KEYS=1` 跑 `config_keys` 更新）
- `docs/zh-cn/design/configuration.md` 第 81 / 98-101 / 132 行；`docs/en/design/configuration.md` 对应
- `docs/zh-cn/design/plugins.md` §7 加载规则；`docs/en/design/plugins.md` 对应
- `docs/zh-cn/design/ffi.md` 第 352 行配置样例与第 808 行"权限 sides"；`docs/en/design/ffi.md` 对应
- `docs/zh-cn/design/index.md` 第 1035 行示例；`docs/en/design/index.md` 第 619 行
- `agentxx-config.yaml` 插件段注释（root 仓库跟踪的启动配置）

## 2. 方案

### 第 1 步：`PluginSides` 类型（`agent/lib/include/agentxx/agent/config.h`）

- 删除 `enum class PluginSide`，新增：

  ```cpp
  struct PluginSides {
      bool agent  = true;
      bool client = true;
      bool all() const { return agent && client; }
      bool agentOnly() const { return agent && !client; }
      bool clientOnly() const { return client && !agent; }
  };
  ```

- `PluginConfig::sides` 改为 `PluginSides sides;`（默认两端都允许 = 未声明 = 挂载所有端）。
- 头文件新增内联解析助手（配置各入口共用）：
  `PluginSides parsePluginSides(const std::vector<std::string>& names, std::vector<std::string>* unknown = nullptr);`
  - 逐个名字（不区分大小写）认 `agent` / `client`，认出的置位；
  - 认不出的收集到 `unknown`，由调用方记警告；
  - 一项都没认出 → 返回默认（两端都允许）。
- 说明注释写清规则：生效端 = 当前主程序支持的端 ∩ 插件清单声明的端 ∩ 配置声明的端。

### 第 2 步：yaml 解析（`agent/client/src/config_loader.cpp`）

- `node["sides"]` 必须是序列：逐项取标量（`${VAR}` 展开），调用 `parsePluginSides`，
  未认出的值逐条 `XX_LOGW`；写成标量 / 映射 / 序列里非标量项时 `XX_LOGW` 并忽略
  （按未声明处理 = 两端都允许）。

### 第 3 步：FFI 配置 JSON（`agent/lib/src/ffi/ffi_runtime.cpp`）

- 删除 `pluginSideFromString`；`plugins[].sides` 按数组解析（字符串元素），未认出 / 非数组 /
  非字符串元素记 `XX_LOGW` 并忽略。

### 第 4 步：两个管理器的过滤

- `PluginManager::loadConfiguredPlugins`：`!pc.sides.agent` → 跳过（记 info 说明是配置声明）。
- `ClientPluginManager::loadConfiguredClientPlugins`：`!pc.sides.client` → 跳过；
  `allowMissingEntry = !pc.sides.clientOnly()`（配置只写 client 时，库里缺 client 入口仍然报错）。

### 第 5 步：装配快照（`assembly_snapshot.cpp`）

- `item["sides"]` 改成名字数组（顺序 `agent`、`client`）；渲染行改成 `sides=[agent,client]`。

### 第 6 步：benchmark

- `bench_resource.cpp` / `bench_resource_util.h` 去掉 `pc.sides = PluginSide::Auto`
  （默认即两端）；FFI 配置 JSON 的 `"sides": "auto"` 改成 `["agent", "client"]`。

### 第 7 步：测试

- `test_config_keys.cpp`：`plugin.list[].sides` 条目改为列表类型（默认空 = 两端、
  样例 `sides: [agent]`），更新 `pluginSideText` → `pluginSidesText`；重新生成
  `config-keys.md` / `config-keys.json`。
- `test_config_loader.cpp`：新增 `test_plugins_sides_list()`（缺省 / `[agent]` / `[client]` /
  `[Agent, CLIENT]` / 未认出的值 / 标量被忽略 / 混合 [agent, server]）。
- `test_assembly_snapshot.cpp`：`PluginSides` 赋值与 `sides` 数组断言。
- `test_plugins.cpp` 第 29 节：配置只写 client → agent 侧跳过；默认（两端）→ 加载。
- `test_client_plugins.cpp` 第 9 节：配置只写 agent → client 侧跳过；默认 → 加载；
  只写 client → 加载（显式要求 client 入口）。
- `test_ffi_c_api.cpp`：如现有用例加载了插件配置，断言 FFI JSON 数组形式 `sides` 可加载，
  只写 agent 的条目在 client 侧不加载（按现有用例结构决定加在哪）。

### 第 8 步：文档

- 上述 1.3 列出的中英文文档逐处改成列表语义与交集说明；`config-keys.md` 用
  `AGENTXX_UPDATE_CONFIG_KEYS=1` 重新生成（并检查 `agent/schema/config-keys.json`）；
  `agentxx-config.yaml` 插件段注释补 `sides` 说明。

## 3. 验证

- 构建：`agent/script/windows_debug_build.bat --quick`（lib + test）。
- 测试（`agent/build/windows-debug/exec`，`--log-level warn`）：
  `boundaries`、`config_keys`、`config_loader`、`assembly_snapshot`、`plugins`、`client_plugins`、
  `plugin_resources`、`plugin_sdk`、`ffi`（模块名以 `agent/test/test.cpp` 注册表为准）。
- `git ls-files --eol`：改过的文件为 `w/lf`。

## 4. 风险

- 旧配置里写 `sides: agent`（标量）的行为变化：现在记警告并忽略 → 两端都允许。
  仓库内 `agentxx-config.yaml` 没有用标量 `sides`，测试与文档一并改掉；警告里写明原因。
- `config-keys.md` / `config-keys.json` 是生成物，改完测试条目后必须重新生成并核对 diff。
- 旧 FFI 调用方若传 `"sides": "agent"` 字符串，会按未声明处理（两端）；文档与警告说明新写法。
