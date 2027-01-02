# 配置挂载插件支持 `sides`（列表，未声明 = 全部端）

## 基准

- 日期：2026-12-17
- 提交：`14281fa4`
- 难度：B
- 分类：新功能

## 目标

- agentxx 的配置入口（启动 yaml `plugin.list[].sides`、FFI `config_json` 的
  `plugins[].sides`、agent 创建配置里的 `PluginConfig::sides`）统一支持 `sides` 参数：
  - 写成列表（`[agent]` / `[client]` / `[agent, client]`），只挂声明列出的端；
  - 不写 = 未声明，视为挂载所有端。
- 生效的端 = **当前主程序支持的端 ∩ 插件支持的端 ∩ 配置声明的端**。

## 状态

- 已完成（见 `work.md`）

## 范围

- `agent/lib`：`PluginConfig::sides` 类型改为列表语义（`PluginSides`）、yaml / FFI 配置解析、
  agent / client 两个插件管理器的过滤、装配快照输出；
- `agent/client`：yaml 解析；
- 测试、文档（含生成的 `config-keys.md` / `config-keys.json`）、`agentxx-config.yaml` 注释。

## 关键决策

- 配置 `sides` 与插件清单 `plugin.yaml` 的 `sides` 同为列表；只认 `agent` / `client`
  （不区分大小写），没有 `auto` / `both`。写成标量或写了不认识的取值时记警告并忽略
  （按未声明处理 = 两端都允许），与清单解析一致。
- `PluginSides` 默认两端都允许，不再需要 `declared` 标记：只有"排除某一端"才会影响结果；
  "显式只写 client" 用于 client 侧是否容忍库里缺 client 入口（缺入口 = 报错，其余 = 跳过）。

## 结论

- 配置 `sides` 在启动 yaml、FFI `config_json`、agent 创建配置（`PluginConfig`）三个入口统一为
  列表：`[agent]` / `[client]` / `[agent, client]`，不写 = 未声明 = 挂载所有端。
- 生效端 = 当前主程序支持的端 ∩ 插件清单声明的端 ∩ 配置声明的端；两个管理器按它过滤
  （agent 管 agent 端、client 管 client 端；client 端“只写 client”时缺入口仍报错）。
- 验证：lib + test + client 构建通过；config_keys 211、config_loader 456、assembly_snapshot 38、
  assembly_snapshot_io 57、plugins 752、client_plugins 1405、plugin_resources 121、
  boundaries 22，全部 0 失败。
