# 实施记录

## 进度

- [x] 第一步：cxx_pluginxx 去掉表 IID 定义并改成 TableIds 模板参数
  - 改动：`api/app.h`（删 `PLUGINXX_TABLE_ID` / `appTableIdPrefix()`，保留 `PLUGINXX_APP_NAME`）、`api/{tables,net,kinds,ui}.h`（删 12 个 IID 宏定义，保留结构体与版本/基线宏）、`host/tables_impl.h`（新增 `GenericTableIds` 概念，`queryGenericPluginInterface` 增加 `TableIds` 模板参数，删 `kGenericTableNames` / `looksLikeGenericTableIid` / 应用名提示分支）、`kit/kit.h`（`PluginInterfaceCore::query<TableIds>`、`PollOneBridge` 的 log 表 IID 改构造参数、`logCreateFailure` 增加 log IID 参数）、`src/api_abi_check.c`（返回 `PLUGINXX_APP_NAME`）、`CMakeLists.txt`、`README.md`、`CHANGELOG.md`。
  - 验证：`cmake --build agent/build/linux-debug/cxx_pluginxx_repo-prefix/src/cxx_pluginxx_repo-build -j4` 通过。
  - 提交：cxx_pluginxx 子模块 `0515d1d 插件框架: 表 IID 改由使用方通过 TableIds 提供`（版本号保持 0.3.0，在 CHANGELOG 顶部记录破坏性改动）。
- [x] 第二步：agentxx 主程序定义表 IID 与 TableIds
  - 新增 `agent/lib/include/agentxx/plugin/api/agentxx_table_ids.h`（通用 9 张，点分 `agentxx.*`）、`agentxx_shared_table_ids.h`（`agentxx.net` / `agentxx.kind` / `agentxx.client.ui_content`）、`agent/lib/include/agentxx/plugin/plugin_table_ids.h`（`agentxx::plugin::TableIds`）。
  - `plugin_api.h` 删 `AGENTXX_TABLE_ID`，11 张 agent 业务表 IID 改为字面量（`agentxx.agent.tools` / `.control` / `.permission` / `.session` / `.model` / `.prompt` / `.resources` / `.graph` / `.agent_type` / `.mount` / `.runtime`，去掉 `session3` / `runtime2` 尾号）；`client_plugin_api.h` 6 张 client 业务表改为 `agentxx.client.*`，`AGENTXX_INTERFACE_UI` 移入共享表头。
  - 全仓库（lib / client / plugins / test / benchmark / ffi）把 `PLUGINXX_INTERFACE_*` 宏换成 `AGENTXX_INTERFACE_*`；`plugin_manager_vtable.cpp` / `client_plugin_manager.cpp` 通用表分发传入 `agentxx::plugin::TableIds`；`agent_plugin_kit.h` / `client_plugin_kit.h` 的 `AgentInterfaces` / `ClientInterfaces` 加 `using TableIds = agentxx::plugin::TableIds;`；`plugin_kit.h` 的 `logCreateFailure` 改成按 `AGENTXX_INTERFACE_LOG` 查日志表。
  - `PluginManager` 构造时 `setOfficialPrefix("agentxx.agent.")`，`ClientPluginManager` 构造时 `setOfficialPrefix("agentxx.client.")`。
- [x] 第三步：能力与广播 id 按端拆分
  - `agent/schema/ids.def.json` 的 `SystemUsage` 拆成 `AgentSystemUsage`（side=agent，`agentxx.agent.system_usage`）与 `ClientSystemUsage`（side=client，`agentxx.client.system_usage`）。
  - `agent/tool/gen_ids.dart` 增加 `side` 字段读取与校验，生成 `kAgentAppCapabilities` / `kClientAppCapabilities`；已重新生成 `agentxx_capability_ids.h`。
  - `PluginManager::declareAppCapabilities()` 声明 `kAgentAppCapabilities`，`ClientPluginManager::declareAppCapabilities()` 声明 `kClientAppCapabilities`。
  - `agentxx_system_monitor` 两端分别登记 `capabilities::AgentSystemUsage` / `capabilities::ClientSystemUsage`，描述与 `plugin.yaml` 同步；`test_plugin_point.cpp`、`test_cpu_gpu_use.cpp`、`test_client_plugins.cpp` 同步改 id 与插件名。
  - 核对 `agentxx_broadcast_ids.h`：除框架保留事件镜像 `agentxx.protect.event.async.done` 外，广播 id 均已是 `agentxx.agent.*` / `agentxx.client.*`，不改。
- [x] 第四步：插件、测试、边界检查
  - `agentxx_javascript_engine` 的 `PLUGINXX_INTERFACE_*` 已换成 `AGENTXX_INTERFACE_*`。
  - 插件、测试与库注释/错误文本里的通用表名（如 `host has no agentxx.tasks`）同步更新。
  - `agent/test/core/test_boundaries.cpp`：
    - 规则 8 `checkInterfaceTableNames()` 改从 `agentxx_table_ids.h`（9 通用）、`agentxx_shared_table_ids.h`（3 共享）、`plugin_api.h`（11 agent 业务）、`client_plugin_api.h`（6 client 业务）扫描字面量 IID 并校验点分前缀；
    - 规则 9 `checkInterfaceTableQuadruple()` 拆出 `layoutFile` / `iidFile`：通用表的布局在 cxx_pluginxx `tables.h`、IID 在 agentxx `agentxx_table_ids.h`，业务表同文件；IID 只认字面量字符串写法；数量仍为 26 张。
- [x] 第五步：文档
  - `docs/zh-cn/design/plugins.md`：§7 双端能力改按端前缀，§8 通用表 IID 说明改为主程序定义 + `TableIds`，§8.1 / §9 表 IID 列改点分名字（`session` / `runtime` 去尾号，`agent_type` 保留 `agentxx.agent.agent_type`），§8.2 官方 id 前缀与 `PLUGINXX_APP_NAME` 用途，`agentxx.system_usage` 拆成两端两条，§21.5 命名规则改写，§22 表名改 `agentxx.net`。
  - `docs/en/design/plugins.md` 对应章节同步（§7、§5.1 框架说明、§8 / §8.1 / §8.2、§9 开头）。
  - 其它文档（`docs/{zh-cn,en}/design/{index,security,events,tui,roadmap}.md`）、`AGENTS.md`、`agent/plugins/agentxx_llm_uncensored/plugin.yaml` 注释同步。
- [x] 第六步：构建、测试、收尾
  - 验证：`AGENTXX_BUILD_PARALLEL=4 agent/script/linux_debug_build.sh` 通过（含 cxx_pluginxx、lib、client、test 的构建与安装）。
  - 验证：`agent/script/build_plugins.sh` 通过（22/22 插件目标就绪）。
  - 验证：`./agent/build/linux-debug/exec/agentxx_test --log-level warn boundaries` 通过（passed=26 failed=0 skipped=0）。
  - 验证：`./agent/build/linux-debug/exec/agentxx_test --log-level warn` 全部通过（Total: passed=56740 failed=0 skipped=4）。
  - 验证：`dart.exe run agent/tool/gen_ids.dart --check` 输出“id 头与声明一致”。
  - 验证：修改/新增文件检查无 BOM、无 CRLF；`git ls-files --eol` 改动文件均为 `w/lf`。
  - 备注：cxx_pluginxx 未改版本号（保持 0.3.0），破坏性改动记在 CHANGELOG 顶部；与此前 plan 里写的 0.3.0 → 0.4.0 不同。

## 遗留事项

- 无。若后续有外部主程序（如 musicxx）接入，需按新的 `TableIds` 接口定义自己的表 IID 集合并传给 `queryGenericPluginInterface`。
