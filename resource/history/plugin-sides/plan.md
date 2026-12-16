# 计划：插件端声明（plugin.yaml 的 sides）

## 1. 背景

插件分三种：只 agent 端、只 client 端、双端（一份动态库导出两套入口）。现在这个区分
只写在文档里和插件源码的导出宏上，清单 `plugin.yaml` 一个字都没提：

- 从清单看不出插件服务哪一端。双端插件的 client 入口在清单里没有痕迹
  （例如 `agentxx_codegraph`、`agentxx_chatbot`、`agentxx_ggml`）。
- 两侧加载器只能先 `dlopen`，再看 `agentxx_agent_plugin_create` /
  `agentxx_client_plugin_create` 在不在，才知道这是不是本端的插件
  （`cxx_pluginxx` 的 `lifecycle.h` 用 `allowMissingEntry` 把"缺本端入口"当静默跳过）。
- 写错端的插件（清单声明依赖 client 接口却没有 client 入口）只有 client 侧有一道
  提示，agent 侧没有对应的检查。

## 2. 现状调查

### 2.1 清单解析（`agent/third_party/cxx_pluginxx`）

- `include/pluginxx/host/manifest.h`：`parsePluginManifest` / `parsePluginManifestFromString` /
  `parseBuiltinManifest` 三个入口，输出 `name` / `entry` / `depends` / `optionalDepends`，
  以及可选的 `PluginManifestResources`、`PluginManifestInterfaces`、`kind`、`version`、
  `description`、`apiVersion`。参数都在表尾按指针追加，默认值 `nullptr`。
- `src/manifest.cpp` 的 `parseManifestNode` 读上述字段；`resources` 与 `interfaces`
  只做解析与相对路径处理，取值含义由主程序解释。

### 2.2 端划分的现有实现（`agent/lib`）

- `include/agentxx/plugin/plugin_interfaces.h`：
  - `sideCaresAboutInterface(name, agentSide)`：按 `agentxx.agent.*` / `agentxx.client.*`
    前缀决定这一侧的加载要不要看这条声明；
  - `checkInterfacesForSide(decl, hostSupported, agentSide)`：一侧的 require / optional 比对；
  - `requiredEntrySides(require)`：从 require 里的前缀推断"需要哪一侧的入口符号"，
    目前只有 client 侧用到（`client_plugin_manager.cpp` 第 760 行）。
- agent 侧的接口集是全集（libagentxx 只有一个实现），所以 agent 侧加载不做接口比对，
  也不看入口符号以外的端信息。
- 配置 `plugin.list[].sides`（`agent/lib/include/agentxx/agent/config.h` 的 `PluginSide`：
  `Auto` / `Agent` / `Client`）：
  - `agent/lib/src/plugin/plugin_manager_lifecycle.cpp` 的 `loadConfiguredPlugins`
    跳过 `PluginSide::Client` 的条目；
  - `agent/lib/src/plugin/client_plugin_manager.cpp` 的 `loadConfiguredClientPlugins`
    跳过 `PluginSide::Agent` 的条目，`Auto` 时缺 client 入口只记 INFO；
  - 解析处：`agent/client/src/config_loader.cpp` 的插件段、`agent/lib/src/ffi/ffi_runtime.cpp`
    的 `pluginSideFromString`；`PluginSide::Auto` 的含义是"按导出符号自动决定"。

### 2.3 插件侧注册

- agent 侧入口 `agentxx_agent_plugin_*`：`start` 做进程级注册（能力、广播、线程），
  `mount` 做 agent 级注册（工具、权限、提示词、埋点、订阅、资源）。
- client 侧入口 `agentxx_client_plugin_*`：`create` 里注册界面内容 / 命令 / 装饰 / 动作，
  没有挂载概念。
- 双端插件在同一个动态库里写两套入口 + 各自的上下文类型（如 `agentxx_filesystem` 的
  `FsClientCtx`、`agentxx_planning` 的 `ClientCtx`、`agentxx_chatbot/chatbot_client.cpp`），
  或按 `JsEngine::Side` 分流（`agentxx_javascript_engine`）。两端各自被对方的主程序加载：
  同一进程（tui 本地模式）里两份实例，各有各的 `plugin_ctx`。

## 3. 方案

### 第 1 步：清单解析返回 `sides` 原文（cxx_pluginxx）

- `manifest.h` 增加 `struct PluginManifestSides { std::vector<std::string> names; bool empty() const; }`，
  三个解析入口表尾追加 `PluginManifestSides* sides = nullptr`。
- `manifest.cpp` 的 `parseManifestNode` 读 `sides`：标量算一项，序列逐项取标量；
  其他形态记一条警告并忽略。段缺失或全是空串时 `names` 为空（等于没声明）。
- 不改任何已有参数的顺序与含义，老调用方不受影响。

### 第 2 步：端声明的解释（agentxx）

- 新增 `agent/lib/include/agentxx/plugin/plugin_sides.h` 与
  `agent/lib/src/plugin/plugin_sides.cpp`：
  - `struct PluginDeclaredSides { bool declared; bool agent; bool client; }`；
  - `parsePluginDeclaredSides(sides, hint)`：名字不区分大小写，`agent` / `client` / `both`
    分别置位；不认识的取值记警告；一项都不认识按未声明处理。
- `both` 与列表写法 `[agent, client]` 等价。

### 第 3 步：两侧加载路径使用声明

- agent 侧 `PluginManager::loadPluginAsync`（`plugin_manager_lifecycle.cpp`）：
  目录插件解析清单时顺带取 `sides`；声明了但不含 `agent` → 记 INFO 并返回空
  （与现在缺 agent 入口时的静默跳过一致，但不用再打开动态库）。
- client 侧 `ClientPluginManager::loadNativeAsync`（`client_plugin_manager.cpp`）：
  解析清单时取 `sides`；声明了但不含 `client` → 记 INFO 并返回空。
  另外，声明了 `client` / `both` 却没有 client 入口符号 → 记错误并拒绝加载
  （优先于 `allowMissingEntry` 的静默跳过）。
- 入口符号核对（清单声明与库实际导出的入口对不上时记警告）：
  - agent 侧加载成功后，声明含 `client` 但没有 `agentxx_client_plugin_create` → 警告；
  - client 侧加载时，声明含 `agent` 但没有 `agentxx_agent_plugin_create` → 警告。
- 内置插件（`builtin://<name>` 与内嵌清单）同样走清单声明：agent 侧内置表只有 agent 入口，
  内置清单写的 `sides` 至少含 `agent`。

### 第 4 步：内置插件清单补 `sides`

- 只 agent 端：`sides: agent`
- 双端：`sides: both`
- 每个 `plugin.yaml` 在 `interfaces` 之前写 `sides`，并留一行说明该插件为什么是这个端。

### 第 5 步：文档

- `docs/zh-cn/design/plugins.md` §7「插件分类与编译模式」：端划分写成表（含清单 `sides`、
  加载行为、双端插件两端各建一份实例），说明配置 `plugin.list[].sides` 与清单声明的分工。
- `docs/zh-cn/design/configuration.md` 的 `plugin.list` 段：补充清单声明的作用。
- `docs/en/design/plugins.md` 对应 §7 同步。
- `agent/plugins/AGENTS.md`：内置插件清单要写 `sides`。

### 第 6 步：测试

- `agent/test/plugin/test_plugin_resources.cpp`：清单解析 `sides`（标量 / 列表 / 缺失）。
- `agent/test/plugin/test_client_plugins.cpp`：
  - 临时目录 + 现有插件库 + `sides: agent` 的清单 → client `loadNativeAsync` 返回空；
  - `sides: both` 但库只有一端入口 → 按上面的规则跳过或警告；
  - 解析内置插件清单（第 29.2 节那段）时要求 `sides` 已声明。
- `agent/test/plugin/test_plugins.cpp`：agent 侧跳过 `sides: client` 的清单。

## 4. 边界与兼容

- 老清单不写 `sides`：行为不变（两侧都按导出入口判断）。
- 配置文件 `plugin.list[].sides` 的取值与含义不变；清单声明只是插件自己的约束，
  配置仍然可以把插件限制在某一端加载（配置写 `client` 而清单写 `agent` → client 侧跳过）。
- `cxx_pluginxx` 是子模块：改动在子模块工作区，需要单独提交并升子模块指针；
  改后要删掉 build 里 `cxx_pluginxx` 对应目录让它重新编译。
- 内置合并编译模式只编 agent 入口：清单写 `both` 的插件在合并模式下只有 agent 实例，
  agent 侧的入口核对不检查内置实例（没有动态库句柄）。

## 5. 验证

- `agent/script/windows_debug_build.bat --quick`（lib + test 编译）。
- `agentxx_test --log-level warn plugin_resources client_plugins plugins boundaries`
- 需要更新 `agent/build/windows-debug/exec/plugins/*/plugin.yaml`（插件目标重链接或复制）。

## 6. 风险

- `cxx_pluginxx` 的解析函数签名追加参数：所有调用方用默认参数，不需要改；
  若有代码取函数指针（没查到）会编译失败，编译时能发现。
- 清单 `sides` 写错（拼错取值）会按未声明处理并记警告，不至于让插件加载不了。
- 测试里临时目录插件用现有插件库 + 手写清单：写错端的行为变化要在测试里固定下来。

## 7. 实施中的调整

- 按用户要求，`sides` 只接受列表写法 `[agent]` / `[client]` / `[agent, client]`，
  取消了 `both` 取值与标量写法：标量 / 非列表写法记警告并忽略，`both` 按未知取值警告忽略。
