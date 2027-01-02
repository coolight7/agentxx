# 计划：JS SDK 补上路径权限询问

## 1. 现状

- C++ kit (`agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h`) 的权限接口：
  - `checkPathDecisionsAsync(ctx, agent, scope, sessionId, paths)`：只读三态；
  - `filterPathPermissionsAsync(...)`：分批过滤，返回允许标记；
  - `askPathPermissionsAsync(ctx, agent, scope, sessionId, toolName, argumentsJson, paths)`：
    调用 `permission.ask_paths`，未获批准的路径合并成一次询问，结果只有 Allow / Deny。
- JS 桥 (`agent/plugins/agentxx_javascript_engine/js_engine_agent_bridge.cpp`) 只有：
  - `checkPaths(paths, scope?, sessionId?)`：按 512 项分批调 `permission.check_paths`，
    三态字符串数组，不可用给 `null`；
  - `filterPaths(...)`：返回允许的子集，不可用给 `null`；
  - 没有 `ask_paths` 绑定（`B_ASK_PATHS` 不存在，`def` 注册表也没有 askPaths）。
- 示例脚本 `agent/plugins/example_js/plugin.js` 的 `js_parity_probe` 只探了 checkPaths /
  filterPaths；测试 `agent/test/plugin/test_plugins.cpp` 16b2 也只断言这两项。

## 2. 做法

1. `js_engine_shared.h` 增加 `B_ASK_PATHS`，`js_engine.h` 注册 `def("askPaths", B_ASK_PATHS, 5)`；
2. `js_engine_agent_bridge.cpp`：
   - `PathQueryState` 增加 `askMode` / `toolName` / `argumentsJson`；
   - `runPathQueryStep` 在询问模式下一次提交整批（`count = paths.size()`），调
     `iface->ask_paths`，结果只输出 `allow` / `deny`；
   - `bridgeCall` 的 `B_CHECK_PATHS` / `B_FILTER_PATHS` / `B_ASK_PATHS` 合并处理：
     校验数组入参、空数组给 `[]`、权限表不可用或超过 16384 项给 `null`，
     `argumentsJson` 支持字符串或对象；
3. `example_js/plugin.js`：`js_parity_probe` 增加 `askPaths` 返回值类型探针；新增
   `js_ask_paths_probe` 工具，接受 paths / scope / sessionId / toolName / argumentsJson
   并返回 `{decisions, isNull}`；
4. `test_plugins.cpp`：16b2 断言新增 askPaths 字段；新增 16b3 用例：挂权限中间件 + 会话总线
   + 模拟界面，覆盖允许（一次询问、卡片带工具名与参数 JSON）、拒绝（整批 deny）、
   已命中规则（不弹卡片）、卸载中间件（返回 null）；
5. 文档 `docs/zh-cn/design/plugins.md` §12 改写为查询 / 过滤 / 询问三件套，§8.2 指向 §12。
