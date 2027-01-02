# 表 IID 改由主程序定义

## 基准

- 日期：2027-01-02
- 提交：`90cdc44b2`
- 难度：S
- 分类：重构

## 目标

- `cxx_pluginxx` 不再定义任何接口表 IID，表的 IID 字符串由使用方（主程序）定义并通过模板参数交给框架。
- 所有表 IID 统一改成点分形式，并与文档里的 `agentxx.agent.*` / `agentxx.client.*` 名字对齐。
- 能力与广播的官方 id 前缀由各端管理器自行设置：agent 端 `agentxx.agent.`，client 端 `agentxx.client.`；系统负担能力拆成两端两个 id。
- 不保留旧 IID 兼容与旧插件二进制兼容，旧名字直接删除。
- 同步更新插件、测试、生成物与中英文文档。

## 状态

- 已完成

## 范围

- 子模块 `agent/third_party/cxx_pluginxx`：`api/app.h`、`api/tables.h`、`api/net.h`、`api/kinds.h`、`api/ui.h`、`host/tables_impl.h`、`kit/kit.h`、`api_abi_check.c`、README、CHANGELOG。
- 主程序：新增表 IID 头与 TableIds 类型；修改管理器 vtable 分发、插件 SDK 头、接口协商常量、官方前缀设置、能力 id 声明。
- 插件：`agentxx_javascript_engine`（查询表常量）、`agentxx_system_monitor`（系统负担能力 id）。
- 生成物：`agent/schema/ids.def.json`、`agent/tool/gen_ids.dart`、`agentxx_capability_ids.h`。
- 测试与文档。

不做：不改表的成员布局与版本号；不改事件中心事件名的命名规则；`agentxx.protect.*` 框架事件/广播名保持不动。

## 关键决策

- 表 IID 由主程序公共头定义；框架通过 `TableIds` 类型模板参数在 `queryGenericPluginInterface` 里比较，零运行时开销。
- 新 IID 采用点分：通用表 `agentxx.<表名>`，网络 `agentxx.net`，形态 `agentxx.kind`，声明式界面 `agentxx.client.ui_content`；agent 业务表 `agentxx.agent.<名>`（类型模板保留 `agentxx.agent.agent_type`），client 业务表 `agentxx.client.<名>`。
- `PLUGINXX_TABLE_ID` 与 `appTableIdPrefix` 删除；保留 `PLUGINXX_APP_NAME`、`PLUGINXX_APP_ID` 与 `appIdPrefix()`，用于官方标识前缀默认值。
- `kit.h` 中查 log 表的兜底日志通过 `InterfacesT::TableIds::log` 或显式 log IID 参数取得，不再由框架写死。
- 官方能力/广播前缀由 `PluginManager` 与 `ClientPluginManager` 在构造时调用 `setOfficialPrefix` 设置；系统负担能力拆为 `agentxx.agent.system_usage` 与 `agentxx.client.system_usage`，`ids.def.json` 增加 `side` 字段并按端生成声明数组。
- 文档与测试里的旧 IID 字符串全部替换为新名字；`test_boundaries` 改为从主程序头文件扫描表 IID。

## 结论

- cxx_pluginxx（提交 `0515d1d`）不再定义表 IID：删除 `PLUGINXX_TABLE_ID` 与 `appTableIdPrefix()`，保留 `PLUGINXX_APP_NAME` / `PLUGINXX_APP_ID` / `appIdPrefix()` 只供官方标识前缀默认值；通用表分发与 kit 改由 `TableIds` 模板参数 / 显式参数取得 log 表 IID。
- 主程序定义全部表 IID，统一改成点分：通用表 9 张在 `agentxx_table_ids.h`（`agentxx.log` 等），共享表 3 张在 `agentxx_shared_table_ids.h`（`agentxx.net` / `agentxx.kind` / `agentxx.client.ui_content`），agent 业务表 11 张（`agentxx.agent.*`，`session` / `runtime` 去掉旧尾号，类型表为 `agentxx.agent.agent_type`），client 业务表 6 张（`agentxx.client.*`）；`TableIds` 在 `plugin_table_ids.h`。
- 两端管理器构造时分别 `setOfficialPrefix("agentxx.agent.")` / `setOfficialPrefix("agentxx.client.")`；系统负担能力拆成 `agentxx.agent.system_usage` 与 `agentxx.client.system_usage`，`ids.def.json` 用 `side` 区分并按端生成 `kAgentAppCapabilities` / `kClientAppCapabilities`。
- `test_boundaries` 的规则 8 / 规则 9 改为从主程序头扫描表 IID（通用表的布局与 IID 跨文件），四件套仍为 26 张表。
- 验证：linux-debug 全量构建、`build_plugins.sh`（22/22）、`agentxx_test boundaries`（26 通过）、`agentxx_test` 全量（56740 通过 / 0 失败 / 4 跳过）、`gen_ids.dart --check` 均通过。
- cxx_pluginxx 未抬版本号（保持 0.3.0），破坏性改动记在 CHANGELOG 顶部。
