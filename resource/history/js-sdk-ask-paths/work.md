# 实施记录

## 进度
- [x] 第 1 步：JS 桥增加 `B_ASK_PATHS` 与 `askPaths`
- [x] 第 2 步：示例脚本与测试
- [x] 第 3 步：文档同步
- [x] 第 4 步：构建与测试

## 第 1 步：JS 桥

- `agent/plugins/agentxx_javascript_engine/js_engine_shared.h`：`B_FILTER_PATHS` 后加
  `B_ASK_PATHS`，注释改成“路径权限查询与询问”；
- `agent/plugins/agentxx_javascript_engine/js_engine.h`：注册
  `def("askPaths", B_ASK_PATHS, 5)`；
- `agent/plugins/agentxx_javascript_engine/js_engine_agent_bridge.cpp`：
  - `PathQueryState` 增加 `askMode`、`toolName`、`argumentsJson`；
  - `runPathQueryStep` 在 `askMode` 下一次提交整批，构造
    `AgentxxPluginPermissionAskPathsQuery` 调 `iface->ask_paths`；结果数组每位输出
    `allow` / `deny`（只有 `Allow` 记 `allow`）；
  - `bridgeCall` 分支合并 `B_CHECK_PATHS` / `B_FILTER_PATHS` / `B_ASK_PATHS`：
    按 magic 选 `check_paths` / `ask_paths` 与成员是否可用；`askPaths` 解析
    `(paths, scope?, sessionId?, toolName?, argumentsJson?)`，`argumentsJson` 支持字符串或
    对象（对象经 `JS_JSONStringify`，缺省 `{}`）；超过 16384 项返回 `null`。

## 第 2 步：示例与测试

- `agent/plugins/example_js/plugin.js`：`js_parity_probe` 增加 `askPathsKind` /
  `askPathDecision`；新增工具 `js_ask_paths_probe`；
- `agent/test/plugin/test_plugins.cpp`：16b2 增加 `askPathsKind` / `askPathDecision` 断言；
  新增 16b3：加载权限中间件（`noRuleOperator = INTERRUPT`）+ 会话总线 + 模拟 IO，
  1) 允许：两条未获批准路径一次询问，返回 `["allow","allow"]`，卡片带 `category` =
     `filesystem_write`、`toolName` 进头行、`argumentsJson` 随询问下发；
  2) 拒绝：返回 `["deny","deny"]`，仍然只问一次；
  3) 已命中规则（ALLOW / DENY）：直接给结论，询问次数不变；
  4) 移除权限中间件：返回 `isNull = true`。

## 第 3 步：文档

- `docs/zh-cn/design/plugins.md` §12：把“路径权限三态查询”一条改成“路径权限查询与询问”，
  列出 `checkPaths` / `filterPaths` / `askPaths` 与 `null` 约定；§8.2 kit 条指向 §12。

## 第 4 步：构建与测试

- `agent/script/build_plugins.sh agentxx_javascript_engine`：通过（206s）；
- 构建 `example_js_resources` 目标同步 `plugin.js` 到运行期插件目录；
- 顶层 `cmake --build agent/build/linux-debug --config Debug --parallel 8`：通过；
- `agentxx_test --log-level warn plugins`：781 通过，0 失败，1 跳过；
- `plugin_runtime`：846 通过；`boundaries`：26 通过。
