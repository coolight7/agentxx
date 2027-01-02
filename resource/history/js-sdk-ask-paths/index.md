# JS SDK 补上路径权限询问，与 C++ SDK 对齐

## 基准
- 日期：2027-01-02
- 提交：`fbbc5219c`
- 难度：B
- 分类：新功能

## 目标
- C++ 插件 SDK 现在有路径权限三件套 `checkPathDecisions` / `filterPathPermissions` /
  `askPathPermissions`，工具在运行时自己查权限；JS SDK 只有 `checkPaths` / `filterPaths`，
  缺 `ask_paths` 对应的询问入口；
- 给 JS SDK 补上 `askPaths`（对应 `permission.ask_paths`），让脚本工具也能像 C++ 工具一样
  在访问路径前自查权限；
- 文档、示例脚本与测试同步。

## 状态
- 已完成

## 范围
- `agent/plugins/agentxx_javascript_engine/`：`js_engine_shared.h`（`B_ASK_PATHS`）、
  `js_engine.h`（`def("askPaths", ...)`）、`js_engine_agent_bridge.cpp`（实现与共享状态）；
- `agent/plugins/example_js/plugin.js`：`js_parity_probe` 增加 `askPaths` 探针，
  新增工具 `js_ask_paths_probe`；
- `agent/test/plugin/test_plugins.cpp`：16b2 断言与新增 16b3 端到端用例；
- 文档 `docs/zh-cn/design/plugins.md` §8.2 / §12。

## 关键决策
- 保持 JS 侧已有的参数顺序（`paths` 在前）：`askPaths(paths, scope?, sessionId?,
  toolName?, argumentsJson?)`，与 `checkPaths` / `filterPaths` 一致；`scope` 缺省读作用域，
  `argumentsJson` 给对象时自动转成 JSON 文本（与 `callTool` 一致），缺省 `{}`；
- 结果只给 `"allow"` / `"deny"`（未获批准或无人应答都记 deny，与 C++ kit 的
  `askPathPermissionsAsync` 一致）；
- 没装权限中间件、权限表不可用、询问超过单批上限（16384）时返回 `null`，与
  `checkPaths` / `filterPaths` 相同，脚本按跳过检查处理（对应 kit 返回空数组）；
- 询问一次问完这批路径（不按 512 分批）：主程序把未获批准的路径合并成一张权限卡片。

## 结论
- JS SDK 的权限接口与 C++ kit 同为查询 / 过滤 / 询问三件套；示例与测试覆盖允许、拒绝、
  已命中规则不弹卡片、无权限中间件返回 null 四种情况。
- 验证：`plugins` 781 通过、`plugin_runtime` 846 通过、`boundaries` 26 通过。
