# 计划：表 IID 改由主程序定义

## 1. 背景

`cxx_pluginxx` 是 agentxx、musicxx 等主程序共用的插件框架。现在框架头里写了 12 张表（9 张通用表、网络、形态、声明式界面）的 IID 宏，并用 CMake 变量 `PLUGINXX_APP_NAME` 拼出 `<应用名>_plugin_*` / `<应用名>.client.ui_content` / `<应用名>.kind`。这带来两个问题：

- 通用表的 IID 实际是 `agentxx_plugin_log` 这样的下划线拼法，而文档、能力协商名一直写的是 `agentxx.log` / `agentxx.broadcasts`，两套名字互相矛盾。
- 使用方换了应用名还要按框架固定的拼法走；框架替使用方决定了表名，而 IID 是宿主与插件之间的约定，应该由主程序给出。

本次把表 IID 全部移到主程序头文件，框架只保留表结构体、版本号、基线与实现，用 `TableIds` 模板参数接收使用方定义的 IID 集合；同时把能力和广播的官方 id 前缀交给各端管理器设置，agent 端用 `agentxx.agent.`、client 端用 `agentxx.client.`。仓库最近有破坏性改动未发布，因此不保留旧 IID 和旧插件兼容。

## 2. 现状调查

### 2.1 cxx_pluginxx 定义与使用 IID 的位置

- `api/app.h`：`PLUGINXX_APP_NAME`（默认 `pluginxx`）、`PLUGINXX_APP_ID(name)`（`<应用名>.<name>`）、`PLUGINXX_TABLE_ID(name)`（`<应用名>_<name>`）、`appIdPrefix()`、`appTableIdPrefix()`。
- 表 IID 宏定义：
  - `api/tables.h`：9 张通用表 `PLUGINXX_INTERFACE_{LOG,JSON,CONFIG,PLUGINS,BROADCASTS,CAPABILITIES,SCHEDULER,TASKS,CANCEL}`，值是 `PLUGINXX_TABLE_ID("plugin_*")`；
  - `api/net.h`：`PLUGINXX_INTERFACE_NET`（`PLUGINXX_TABLE_ID("plugin_net")`）；
  - `api/kinds.h`：`PLUGINXX_INTERFACE_KIND`（`PLUGINXX_APP_ID("kind")`）；
  - `api/ui.h`：`PLUGINXX_INTERFACE_UI`（`PLUGINXX_APP_ID("client.ui_content")`）。
  - 各表的 `_VERSION` / `_MIN_VERSION` / `_BASELINE_SIZE` 与结构体定义留在原处。
- `host/tables_impl.h`：
  - `kGenericTableNames` 与 `looksLikeGenericTableIid()` 用于在未命中时猜测「应用名不一致」；
  - `queryGenericPluginInterface<InstanceT, ManagerT>(iid)` 逐个比较 10 个 IID 宏（9 张通用表 + kind），未命中时用 `appTableIdPrefix()` 提示应用名。
- `kit/kit.h`：
  - `PluginInterfaceCore::query(host)` 用 9 个 `PLUGINXX_INTERFACE_*` 查通用表；
  - `PollOneBridge::logToHost()`（约 1065 行）直接按 `PLUGINXX_INTERFACE_LOG` 查日志表；
  - `detail::logCreateFailure()`（约 4135 行）同样按 `PLUGINXX_INTERFACE_LOG` 查日志表。
- `src/api_abi_check.c`：`pluginxx_api_abi_probe()` 返回 `PLUGINXX_INTERFACE_LOG`，用来验证 C ABI 头可被 C 编译器包含。
- `host/host_core.h`：
  - `setOfficialPrefix()` / `officialPrefix()` / `isOfficialId()`；`officialPrefix_` 默认 `pluginxx::appIdPrefix()`；
  - `isOfficialId()` 只用于两处：插件登记/注销能力（`registerCapability`、`unregisterCapability`、`unregisterScopedCapability`）和插件声明广播（`declareBroadcastJson`）。主程序自己声明能力/广播不经过它。

### 2.2 agentxx 使用表 IID 与官方前缀的位置

- `agent/lib/include/agentxx/plugin/api/plugin_api.h`：`AGENTXX_TABLE_ID(name)` 转发 `PLUGINXX_TABLE_ID`，11 张 agent 业务表用 `AGENTXX_TABLE_ID("agent_*")` 拼 IID；其中 `agent_session3`、`agent_runtime2` 带换 IID 留下的尾号。
- `agent/lib/include/agentxx/plugin/api/client_plugin_api.h`：6 张 client 业务表用 `AGENTXX_TABLE_ID("client_*")`；`AGENTXX_INTERFACE_UI` 是 `PLUGINXX_INTERFACE_UI` 的别名，另带 `_VERSION` 等四个别名。
- `agent/lib/include/agentxx/plugin/plugin_interfaces.h`：接口协商能力名常量把 `AgentTools`/`AgentPrompt`/`AgentSession`/`ClientUi`/`ClientDeclarativeUi`/`ClientNet`/`AgentLog` 等直接设为表 IID 宏；`plugin_interfaces.cpp` 的 `sideCaresAboutInterface()` 按 `agentxx.agent.` / `agentxx.client.` 前缀判断归属侧。
- `agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h`：`AgentInterfaces::query()` 用 10 个 `PLUGINXX_INTERFACE_*` 查通用表（其余用 agent 业务宏）；`PluginBase : PluginBaseT<AgentInterfaces>`。
- `agent/lib/include/agentxx/plugin/api/client_plugin_kit.h`：`ClientInterfaces::query()` 用 11 处 `PLUGINXX_INTERFACE_*`；`logClientCreateFailure()` 直接按 `PLUGINXX_INTERFACE_LOG` 查日志表；`ClientPluginBase : PluginBaseT<ClientInterfaces>`。
- `agent/lib/src/plugin/plugin_manager_vtable.cpp`：`xx_query_interface()` 先调 `queryGenericPluginInterface<PluginInstance, PluginManager>(n)`，再分派业务表与 `PLUGINXX_INTERFACE_NET`。
- `agent/lib/src/plugin/client/client_plugin_manager.cpp`：`xx_cquery_interface()` 同样先调通用表（模板参数是 `ClientPluginInstance, ClientPluginManager`），再分派 client 业务表、`AGENTXX_INTERFACE_UI` 与 `PLUGINXX_INTERFACE_NET`。
- `agent/lib/src/plugin/plugin_manager_lifecycle.cpp` 的 `PluginManager` 构造函数与 `client_plugin_manager.cpp` 的 `ClientPluginManager` 构造函数都未调用 `setOfficialPrefix`，因此两端官方前缀都是构建期默认的 `agentxx.`。
- 官方能力/广播声明：
  - `PluginManager::declareAppPoints()`（`plugin_manager_points.cpp`）声明 `agentxx.agent.*` 的 7 条通知频道与 6 条取值能力；`declareAppCapabilities()` 声明 `capabilities::kAppCapabilities`；
  - `ClientPluginManager::declareAppCapabilities()`（`client_plugin_manager_domain_services.cpp`）声明同一份 `kAppCapabilities`；
  - `agent/schema/ids.def.json` 的能力只有一条 `SystemUsage`（`agentxx.system_usage`），广播里除 `agentxx.protect.event.async.done` 外都已是 `agentxx.agent.*` / `agentxx.client.*`；
  - `agentxx_system_monitor` 的 agent/client 入口都用 `capabilities::SystemUsage` 登记实现行；`agent/test/plugin/test_cpu_gpu_use.cpp`、`test_client_plugins.cpp` 直接查 `"agentxx.system_usage"`。
- 插件、测试、文档里共有 127 处 `PLUGINXX_INTERFACE_*` / `PLUGINXX_TABLE_ID` / `PLUGINXX_APP_ID` 引用（不含 cxx_pluginxx 自身），127 处旧表 IID 字符串引用（20 个文件），其中插件只有 `agentxx_javascript_engine` 直接用了 `PLUGINXX_INTERFACE_*`，其余插件走聚合类型。
- `agent/test/core/test_boundaries.cpp`：
  - `checkInterfaceTableNames()` 从 `third_party/cxx_pluginxx/.../tables.h` 扫描 9 个通用表 IID 宏，从 `plugin_api.h` / `client_plugin_api.h` 扫描 11 + 6 张业务表，校验前缀且要求业务表名写进 `plugins.md`；
  - `checkInterfaceTableQuadruple()` 按同样三组检查 IID / 版本 / 最低版本 / 基线四件套；
  - 每个 `#define` 的 IID 值只认字面量、`PLUGINXX_APP_ID(`、`PLUGINXX_TABLE_ID(`、`AGENTXX_TABLE_ID(` 四种写法。

## 3. 方案

按下面顺序实施，每步完成后构建并跑相关测试，按组提交 git。

### 3.1 cxx_pluginxx：去掉表 IID 定义，改成 TableIds 模板参数

1. `api/app.h`
   - 删除 `PLUGINXX_TABLE_ID` 与 `appTableIdPrefix()`；
   - 保留 `PLUGINXX_APP_NAME`、`PLUGINXX_APP_ID`、`appIdPrefix()`，注释改成「官方标识前缀的默认值，表 IID 由使用方定义」。
2. `api/tables.h`、`api/net.h`、`api/kinds.h`、`api/ui.h`
   - 删除 12 个 IID 宏定义（`PLUGINXX_INTERFACE_*` 中不带 `_VERSION` 后缀的那些）；
   - 保留结构体、版本号、基线宏；文件头注释说明 IID 由主程序定义。
3. `host/tables_impl.h`
   - 增加对 `TableIds` 的检查概念：
     ```cpp
     template<typename Ids>
     concept GenericTableIds = requires {
         { Ids::log } -> std::convertible_to<std::string_view>;
         // ... json / config / plugins / broadcasts / capabilities / scheduler / tasks / cancel / kind
     };
     ```
   - `template<typename InstanceT, typename ManagerT, typename TableIds> const void* queryGenericPluginInterface(std::string_view iid)` 用 `TableIds::log` 等比较；
   - 删除 `kGenericTableNames`、`looksLikeGenericTableIid()`、`appTableIdPrefix()` 提示分支。
4. `kit/kit.h`
   - `PluginInterfaceCore::query` 改成 `template<typename TableIds> static PluginInterfaceCore query(const PluginxxHost*)`，用 `TableIds::log` 等；
   - `PollOneBridge` 构造函数增加 `std::string_view logTableId = {}`，成员 `logTableId_`；`logToHost()` 在 `logTableId_` 非空时按它查 log 表，否则走 stderr 兜底；
   - `PluginBaseT<InterfacesT>::bridge()` 在 `requires { InterfacesT::TableIds::log; }` 成立时传 `InterfacesT::TableIds::log`；
   - `detail::logCreateFailure()` 改成接受 `std::string_view logTableId` 参数（放在 host 之后）；
   - 相关注释同步。
5. `src/api_abi_check.c`：包含 `pluginxx/api/app.h`，探针改成返回 `PLUGINXX_APP_NAME`。
6. `CMakeLists.txt` 版本 `0.3.0` → `0.4.0`，`README.md`、`CHANGELOG.md` 更新（说明破坏性改动与接入方式）。
7. 提交 cxx_pluginxx 子模块改动。

### 3.2 agentxx：主程序定义表 IID 与 TableIds

1. 新增 `agent/lib/include/agentxx/plugin/api/agentxx_table_ids.h`（纯 C）：
   - 通用 9 张表：`AGENTXX_INTERFACE_LOG` = `"agentxx.log"` 等；
   - `AGENTXX_INTERFACE_NET` = `"agentxx.net"`、`AGENTXX_INTERFACE_KIND` = `"agentxx.kind"`、`AGENTXX_INTERFACE_UI` = `"agentxx.client.ui_content"`。
2. 新增 `agent/lib/include/agentxx/plugin/plugin_table_ids.h`（C++）：`agentxx::plugin::TableIds`，含 `log`、`json`、`config`、`plugins`、`broadcasts`、`capabilities`、`scheduler`、`tasks`、`cancel`、`kind` 十个 `static constexpr std::string_view`，值取上面的宏。
3. `plugin_api.h`：删除 `AGENTXX_TABLE_ID`，11 张 agent 业务表 IID 改为字面量：`agentxx.agent.tools` / `.control` / `.permission` / `.session` / `.model` / `.prompt` / `.resources` / `.graph` / `.agent_type` / `.mount` / `.runtime`；包含 `agentxx_table_ids.h`；更新相关注释。
4. `client_plugin_api.h`：包含 `agentxx_table_ids.h`；6 张 client 业务表 IID 改为 `agentxx.client.ui` / `.session` / `.wire` / `.self` / `.timer` / `.keybind`；`AGENTXX_INTERFACE_UI` 改由公共头提供，本头只保留 `_VERSION` 等别名；更新注释。
5. `plugin_manager_vtable.cpp` / `client_plugin_manager.cpp`：通用表分发传 `agentxx::plugin::TableIds`；net 判断改 `AGENTXX_INTERFACE_NET`。
6. `plugin_interfaces.h`：所有能力名常量改用 `AGENTXX_INTERFACE_*` 宏；注释同步。
7. `agent_plugin_kit.h` / `client_plugin_kit.h`：
   - 查询用的 `PLUGINXX_INTERFACE_*` 全改 `AGENTXX_INTERFACE_*`；
   - `AgentInterfaces` / `ClientInterfaces` 增加 `using TableIds = agentxx::plugin::TableIds;`；
   - `logClientCreateFailure` 改用 `AGENTXX_INTERFACE_LOG`；
   - 注释里的 `"pluginxx.log"` 等改成新名字。
8. `plugin_kit.h`：去掉 `using pluginxx::logCreateFailure;`，改为本命名空间的包装函数，按 `AGENTXX_INTERFACE_LOG` 查日志表；包含表 IID 头。
9. `plugin_manager.h` / `client_plugin_manager.h` 注释与构造函数：
   - `PluginManager` 构造时 `setOfficialPrefix("agentxx.agent.")`；
   - `ClientPluginManager` 构造时 `setOfficialPrefix("agentxx.client.")`；
   - 注释里官方能力例子改成 `agentxx.agent.system_usage` / `agentxx.client.system_usage`。
10. 构建主程序与测试目标，确认编译通过。

### 3.3 能力与广播 id 按端拆分

1. `agent/schema/ids.def.json`：能力条目增加 `side` 字段，`SystemUsage` 拆成两条：
   - `AgentSystemUsage` / `agentxx.agent.system_usage` / `"side": "agent"`；
   - `ClientSystemUsage` / `agentxx.client.system_usage` / `"side": "client"`。
2. `agent/tool/gen_ids.dart`：读取并校验 `side`（`agent` / `client`），生成 `kAgentAppCapabilities` 与 `kClientAppCapabilities` 两个数组；更新生成文件头说明。
3. 重新生成 `agentxx_capability_ids.h`（并确认另两个生成物无变化）。
4. `PluginManager::declareAppCapabilities()` 声明 `kAgentAppCapabilities`；`ClientPluginManager::declareAppCapabilities()` 声明 `kClientAppCapabilities`。
5. `agentxx_system_monitor`：agent 入口登记 `capabilities::AgentSystemUsage`，client 入口登记 `capabilities::ClientSystemUsage`；注释、描述字符串与 `plugin.yaml` 描述同步。
6. 测试：`test_plugin_point.cpp` 用 `kAgentAppCapabilities`；`test_cpu_gpu_use.cpp` 与 `test_client_plugins.cpp` 改用两端各自的 id。
7. 广播 id 检查：`agentxx_broadcast_ids.h` 中除 `agentxx.protect.event.async.done`（框架保留段事件镜像）外的 id 已符合 `agentxx.agent.*` / `agentxx.client.*`，不改；确认没有插件用 `agentxx.` 下的非本端前缀声明能力或广播。

### 3.4 插件、测试、边界检查

1. `agentxx_javascript_engine`：`PLUGINXX_INTERFACE_*` 改 `AGENTXX_INTERFACE_*`。
2. 测试文件批量替换旧 IID 宏与旧 IID 字符串；注意 `_VERSION` / `_MIN_VERSION` / `_BASELINE_SIZE` 仍用 `PLUGINXX_INTERFACE_*` 前缀，不要改。
3. `test_boundaries.cpp`：
   - `checkInterfaceTableNames()` 改为从 `agentxx_table_ids.h` 扫描通用表（9）、`plugin_api.h` 扫描 agent 业务表（11）、`client_plugin_api.h` 扫描 client 业务表（6）与 `agentxx.client.ui_content`；前缀检查改为新点分前缀；
   - `checkInterfaceTableQuadruple()`：通用表的四件套跨两个文件（版本/基线在 cxx_pluginxx，IID 在 agentxx 头），检查逻辑按文件分别读或合并读取；
   - 检查文档里是否列出全部业务表 IID。
4. 运行 `agentxx_test boundaries` 与全部插件相关测试。

### 3.5 文档

- `docs/zh-cn/design/plugins.md`：§8 通用表 IID 说明、§8.1 业务表 IID 列（改为新点分名字，并说明 `session`/`runtime` 去掉了旧尾号）、§9 client 表 IID、§21.5 命名、能力 `agentxx.system_usage` 的两处、§7 双端能力说明、`officialPrefix` 相关描述。
- `docs/en/design/plugins.md` 对应章节同步；其它文档（`index.md`、`security.md`、`events.md`、`tui.md`、`roadmap.md`）中出现的旧 IID 与 `agentxx.system_usage` 一并更新。
- `agent/third_party/cxx_pluginxx/README.md` / `CHANGELOG.md` 已在 3.1 更新。

## 4. 边界与兼容

- 破坏性改动，不保留旧 IID 与旧插件二进制兼容；旧插件需按新头重新编译。
- 主程序的表结构体与版本号不变，只换 IID 字符串；`agentxx_agent_plugin_*` / `agentxx_client_plugin_*` 入口符号不变。
- 框架 `PLUGINXX_API_VERSION` 保持 9。
- `agentxx.protect.*` 事件名与广播名不变。
- 第三方（musicxx）需在自己的公共头定义自己的 IID 集合并给 `queryGenericPluginInterface` 传 `TableIds`，`PluginInterfaceCore::query<TableIds>` 按需使用；本次仓库内不含它，不做兼容层。

## 5. 验证

- 构建：`agent/script/linux_debug_build.sh`（含 cxx_pluginxx、lib、client、test）；有改动插件时 `agent/script/build_plugins.sh`。
- 测试：`agentxx_test --log-level warn boundaries`、`agentxx_test --log-level warn` 全量；涉及插件的 `plugin*` 模块与 `system_monitor` / `cpu_gpu` 相关模块。
- 生成物：`dart run agent/tool/gen_ids.dart --check`（找不到可用的 dart 时，核对生成器输出与文件内容一致）。
- 用词检查由 `boundaries` 覆盖。

## 6. 风险

- `test_boundaries.cpp` 对宏的扫描规则与新位置不一致会导致误报或漏报，需要按实际宏写法更新正则。
- kit 里 log 兜底的改动影响插件侧异常路径；要确认 `PollOneBridge` 的直接构造点与插件基类都会传 IID。
- `setOfficialPrefix` 改成端前缀后，任何插件登记的官方能力 id 不在新前缀下会被当成插件私有 id 补前缀；需要清点仓库内所有 `register_capability` / `declare_broadcast` 的 id（已知只有 `agentxx.system_usage` 与各点）。
- 文档里旧 IID 引用多，需要逐处替换并保持中英文对应。
