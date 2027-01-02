# 工具枚举条目的权限询问改为一次一批

## 基准
- 日期：2027-01-02
- 提交：`3a84f7210`
- 难度：A
- 分类：新功能

## 目标
- 说明并修掉"点了一次 allow，list/glob/grep 枚举出的条目仍按白名单/规则被过滤"的问题：枚举出的
  未获批准路径要真的问用户；
- 这几个工具的权限询问改为**一次请求本次工具调用的全部条目**：先按规则判定，Allow/Deny 直接给结论，
  Ask 的条目合并成一张权限卡片问一次，应答覆盖这一批；
- 插件接口表 `agentxx_agent_permission` 表尾追加 `ask_paths`（按追加规则升版），文件系统插件改用它。

## 状态
- 已完成

## 范围
- 主程序：权限中间件批量询问入口、`RequestPermission` / `InterruptRequest` 的多目标字段、
  权限卡片多目标渲染、插件挂载与接口表实现；
- 插件 SDK：`askPathPermissionsAsync`；
- 插件：`agentxx_filesystem` 的 `runWithPathPermissions`（list / glob / grep）；
- 文档：`plugins.md`、`security.md`、`index.md`、`ffi.md` 中英文对应章节；
- 测试：权限中间件批量询问、卡片预设、插件接口表与文件系统工具端到端；
- 不做：命令执行等其他工具；不改变单目标工具（read/write/edit/remove/move/copy）的判定；
  JS SDK 暂不暴露 `ask_paths`。

## 关键决策
- 保留工具调用级对声明参数（`path` / `file_patterns`）的判定与询问：它决定"是否启动这次工具调用"，
  也能在枚举前按规则拒掉整次调用（例如模式落在黑名单目录）；枚举出的条目再走一次批量询问。
- 批量询问的目标与单目标询问同一套规则：`remember` 给每个目标各注册一条允许/拒绝规则，
  `allowAll` 把根默认授权策略切成 allow。
- 卡片只列出前若干个目标（超出用 `… (+N)` 行提示数量），请求本身带上全部目标。
- 仓库有未发布的破坏性重构，旧插件不用兼容：权限表 v4 重置基线与最低版本
  （`MIN_VERSION` = 4、`BASELINE_SIZE` = `sizeof`），不保留 v3 兼容与 `interfaceHas` 判定。

## 结论
- 枚举条目的未获批准路径现在会真的询问，list / glob / grep 一次工具调用的全部 Ask 条目
  合并成一张权限卡片，应答覆盖整批；`remember` 给每个目标各注册一条规则。
- 插件接口表 `agentxx_agent_permission` 升到 v4（基线与最低版本重置），表尾追加
  `ask_paths`；文件系统插件改用它，权限表不可用或调用失败时条目按未获批准过滤。
- 验证：定向测试（`permission` / `interrupt_bus` / `interrupt_ui` / `boundaries` /
  `filesystem` / `plugins` / `plugin_runtime` / `acp`）全部通过；全量测试
  `passed=56722 failed=0 skipped=4`。
- 遗留：JS SDK 未暴露 `ask_paths`；ask 模式下对工作目录外目录调用 list / glob / grep
  会先问参数路径再问条目，共两次提示，如需只弹一次可后续调整。
