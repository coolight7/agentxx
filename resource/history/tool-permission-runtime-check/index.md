# 去掉工具权限声明，改为工具运行时自查

## 基准
- 日期：2027-01-02
- 提交：`3a84f7210`
- 难度：S
- 分类：重构

## 目标
- 去掉"工具权限声明"机制：插件不再在注册工具后声明目标参数，主程序也不再在工具调用前
  统一判定（`registerToolPermission` / `registerReadPathPermissionAsync` 等一并删除）；
- 读写文件的插件工具在访问前自己查询权限（`check_paths` / `ask_paths`）：未获批准时
  询问用户，被拒绝或无人应答时不访问；
- 权限接口表 `agentxx.agent.permission` 去掉两个声明成员，升到 v5；工具侧查询入口
  （`check_paths` / `ask_paths`）保持不变。

## 状态
- 已完成

## 范围
- 插件 ABI 与框架：`plugin_api.h`、`plugin_spec.h`、`plugin_vtable_permission.cpp`、
  `plugin_mount.h/.cpp`、`plugin_manager_adapters.cpp`、诊断计数；
- 主程序权限中间件与工具链：`permission.h/.cpp`、`permission_types.h`、
  `permission_group.h/.cpp`、`events.h`、`toolcall.cpp/.h`、`async_tools.cpp`；
- 插件 SDK `agent_plugin_kit.h` 与 JS bridge 绑定；
- 插件：`agentxx_filesystem`、`agentxx_mediaxx`、`agentxx_paddle_ocr`、`agentxx_ggml`；
- 测试与文档（中英文）、`AGENTS.md`；
- 不做：JS SDK 暴露 `ask_paths`（仍作为遗留事项）。

## 关键决策
- 不需要兼容旧插件：权限表直接升到 v5（`MIN_VERSION` = 5、`BASELINE_SIZE` = `sizeof`），
  删掉 `register_tool_permission` / `unregister_tool_permission`、
  `AgentxxPluginToolPermissionSpec` 与 `AGENTXX_PLUGIN_PERMISSION_TARGET_*`。
- 事件 `Topic::ToolPermissionCheck`（`RequestToolPermissionCheck` /
  `RespToolPermissionCheck`）删除：工具调用前不再有统一判定。
- 工具传权限中间件的路径用它自己解析后的绝对路径（`wsAbs(workDir, path)`），
  与工具实际访问的路径一致；`~` 由同一实现展开。
- 插件未拿到权限结论（主程序未加载权限中间件，返回空数组）时跳过检查，保持原行为。
- 后台任务（`agentxx_async_run`）提交前不再做权限预检：目标工具执行时自己检查。

## 结论
- 权限表 `agentxx_agent_permission` 升到 v5，只有 `check_paths` 与 `ask_paths` 两个成员；
  主程序不再保存权限声明表，也不在调用前或后台任务提交时预检。
- 工具在访问路径前自己调 `askPathPermissionsAsync`（枚举类工具另对展开出的每条路径调
  `checkPathDecisionsAsync` / `askPathPermissionsAsync`）；被拒返回 `failed` 与原因，
  权限表不可用（主程序未加载权限中间件）时跳过检查保持原行为。
- 受检模块 `Tool.resolveAsk`、`Policy.decide`、`Policy.checkDecisionGen` 不再有调用点，
  已登记进 `kNotWired`，模型与证明未变。
- 验证：顶层构建与插件构建通过；全量测试 `passed=56703 failed=0 skipped=4`；
  `agentxx_mediaxx` 与 `agentxx_ggml` 用 `g++ -fsyntax-only` 检查通过（未在 Linux 构建里编过）。
- 遗留：JS SDK 未暴露 `ask_paths`；行为变化见 `work.md` 的遗留事项。
