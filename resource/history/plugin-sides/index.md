# 插件端声明（plugin.yaml 的 sides）

## 基准

- 日期：2026-12-17
- 提交：`ef9a7d73`
- 难度：B
- 分类：新功能

## 目标

- 插件在清单里写清自己服务哪一端：只 agent 端、只 client 端、还是两端都用（双端插件）。
- 加载路径按清单声明在错误的端跳过，不再只靠打开动态库看导出符号。
- 内置插件的 `plugin.yaml` 都写上自己的端；文档说清端划分与双端插件的注册分工。

## 状态

- 已完成

## 范围

- 涉及：
  - `agent/third_party/cxx_pluginxx`：清单解析返回 `sides` 原文（框架不解释取值）；
  - `agent/lib`：端声明的解释（`plugin_sides.h/.cpp`）与两侧加载入口
    （`PluginManager::loadPluginAsync`、`ClientPluginManager::loadNativeAsync`）；
    `ClientIfaces` 补 `capabilities` 字段，client 侧能力表查询与 agent 侧一致；
  - `agent/plugins/*/plugin.yaml`：全部内置插件补 `sides`；
  - 文档：`docs/zh-cn/design/plugins.md`、`docs/en/design/plugins.md`、
    `docs/zh-cn/design/configuration.md`、`docs/en/design/configuration.md`、
    `agent/plugins/AGENTS.md`；
  - 测试：`agent/test/plugin`。
- 不做：配置键 `plugin.list[].sides` 的取值与含义不变。

## 关键决策

- 清单字段名用 `sides`，必须写成列表，把支持的端逐项列出：`[agent]` / `[client]` /
  `[agent, client]`（不设 `both`）。与配置里的 `plugin.list[].sides` 同名：配置决定这一端
  要不要加载，清单声明插件本身服务哪些端。
- 清单不写 `sides`（或写成标量、没有任何能认出的取值）时按未声明处理：行为与改动前一致
  （按导出入口判断）。
- 声明了某端却没有该端入口符号：client 侧拒绝加载并说明原因；清单声明 agent 而 agent 侧
  缺入口同样按失败处理；另一端缺入口只记警告（以库为准）。

## 结论

- 清单解析（cxx_pluginxx）只接受 `sides` 列表并返回名字原文（标量等非列表写法记警告忽略），
  含义由 `parsePluginDeclaredSides` 解释（只认 `agent` / `client`）；两侧加载器在打开动态库前
  按声明跳过非本端插件，加载后核对另一端的入口符号存在性。
- 29 个内置 `plugin.yaml` 都写了 `sides` 列表：11 个 `[agent, client]`（10 个 C++ + 脚本
  `example_js`）、18 个 `[agent]`，没有纯 client 内置插件。
- 排查确认双端插件的 client 注册都在各自 client 入口 / 上下文里完成，agent 入口不碰
  client 表；能力注册原来只有 agent 侧内置插件在用，client 侧聚合体缺 `capabilities`
  字段，本次补上 `ClientIfaces::capabilities` 与查询，双端插件的两端入口都能注册能力。
- 实施记录与验证见 `work.md`；`cxx_pluginxx` 子模块改动需单独提交并升指针。
