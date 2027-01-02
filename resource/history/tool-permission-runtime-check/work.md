# 实施记录

## 进度
- [x] 第一步：C ABI 权限表升 v5，删声明成员与相关结构
- [x] 第二步：插件挂载、诊断计数与快照字段去掉声明记录
- [x] 第三步：权限中间件、事件与工具链去掉调用前判定（含受检模块 `kNotWired`）
- [x] 第四步：插件 SDK 与 JS bridge 删声明 API
- [x] 第五步：四个插件改为运行时自查
- [x] 第六步：测试改写与新增
- [x] 第七步：文档与 `AGENTS.md` 同步

## 第一步：C ABI（v5）与挂载记录
改的文件：
- `agent/lib/include/agentxx/plugin/api/plugin_api.h`：权限表升 v5
  (`VERSION` = `MIN_VERSION` = 5, `BASELINE_SIZE` = `sizeof`)；删
  `AGENTXX_PLUGIN_PERMISSION_TARGET_*`、`AgentxxPluginToolPermissionSpec` 与
  `register_tool_permission` / `unregister_tool_permission`，只剩 `check_paths` / `ask_paths`；
- `agent/lib/include/agentxx/plugin/api/plugin_spec.h`：删 `AgentxxPluginToolPermissionSpec`
  的 SpecBaseline 特化；
- `agent/lib/src/plugin/plugin_vtable_permission.cpp`：删两个声明成员的实现与记录表；
- `agent/lib/include/agentxx/plugin/plugin_mount.h`、`plugin_mount.cpp`、
  `plugin_manager_adapters.cpp`、`plugin_manager.h`、`plugin_manager_lifecycle.cpp`：
  删挂载记录里的权限声明表、注册/注销实现与诊断计数 (`permissionTools` /
  `permissionToolCount`)；
- `agent/lib/src/agent/assembly_snapshot.cpp`：删快照字段 `permission_tools` 与文本
  `permTools=`。

## 第二步：权限中间件、事件、工具链、受检模块
改的文件：
- `agent/lib/include/agentxx/middlewares/permission_types.h`：删 `ToolPermissionTargetKind`、
  `ToolPermissionSpec`、`PermissionAskInfo`；
- `agent/lib/include/agentxx/middlewares/permission.h`、`src/middlewares/permission.cpp`：
  删 `registerToolPermission` / `unregisterToolPermission` / `toolPermission` /
  `checkToolPermission` / `resolveDeclaredTargets` / `checkTargetPermission` /
  `requestPermission` / `onToolcallArgsAfterApprovalFunc` 与声明表；保留
  `askPathPermissions` / `decidePaths` / `explainTarget` 等路径判定入口；
- `agent/lib/include/agentxx/middlewares/permission_group.h`、
  `src/middlewares/permission_group.cpp`：删 `noteAllowedDecision`、`verifyDecisionGeneration`
  与 `decisionGenBySession_`；
- `agent/lib/include/agentxx/event/events.h`：删 `Topic::ToolPermissionCheck` 与
  `RequestToolPermissionCheck` / `RespToolPermissionCheck`；
- `agent/lib/include/agentxx/nodes/toolcall.h`、`src/nodes/toolcall.cpp`：删调用前权限预检
  (`PreparedToolCall::permissionAsked` / `askOutcome`、`askAllowedCall` / `askRejectedCall`)，
  短路走 `denyCall`，其余 `grantCall`；
- `agent/lib/src/tools/async_tools.cpp`：删 `agentxx_async_run` 提交前的权限预检；
- `agent/test/core/test_state_machine.cpp`：模型操作调用点覆盖 `kNotWired` 登记 3 项：
  `Tool.resolveAsk`、`Policy.decide`、`Policy.checkDecisionGen`（各带原因）。

## 第三步：SDK 与 JS bridge
改的文件：
- `agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h`：删声明侧
  `PermissionTarget` / `ToolPermissionSpec` / `registerToolPermissionAsync` /
  `registerReadPathPermissionAsync` / `registerWritePathPermissionAsync` /
  `unregisterToolPermission`；保留 `PermissionScope`、`PathDecision`、
  `checkPathDecisionsAsync`、`filterPathPermissionsAsync`、`askPathPermissionsAsync`；
- `agent/plugins/agentxx_javascript_engine/js_engine_shared.h`、`js_engine.h`、
  `js_engine_agent_bridge.cpp`：删 4 个声明绑定的枚举、函数与桥接分支；
- 顺带更新 `agentxx_result.h`、`plugin_api.h` 注释里关于权限声明的说法。

## 第四步：插件改为运行时自查
改的文件：
- `agent/plugins/agentxx_filesystem/agentxx_filesystem.cpp`：新增
  `pathPermissionProblem`（`askPathPermissionsAsync`，空路径跳过、权限表不可用跳过、任一
  非 `Allow` 返回 `permission denied: the <what> is not permitted by the current permission
  rules: <path>. ...`）；list 查 `path`、glob / grep 查 `file_patterns`，read / read_media /
  write / edit / remove 查 `path`，move / copy 一次查 `{src, dst}`；同步分支改成协程 +
  `offloadAsync`；删 10 处声明调用；
- `agent/plugins/agentxx_mediaxx/agentxx_mediaxx.cpp`：`outputDirProblem` 换成通用
  `pathPermissionProblem`；visualization 查 `request.file`（读）与 `request.outputDir`
  （写）；chorus / picture_color 由 `onWorkerAsync` 改协程，解析后查读权限再 `offloadAsync`；
- `agent/plugins/agentxx_paddle_ocr/agentxx_paddle_ocr.cpp`：工具改协程，解析参数后查图片
  读权限再 `offloadAsync`；
- `agent/plugins/agentxx_ggml/agentxx_ggml.cpp`：新增 `pathPermissionProblem`；4 个工具改
  协程：image / video 查 `output_path` 写权限，asr 查 `{audio_path, vad_path}` 读权限，
  tts 先查 `output_path` 写权限再查 `voice_ref` 读权限，然后把原阻塞体放进 `offloadAsync`。

## 第五步：测试
改的文件：
- `agent/test/core/test_boundaries.cpp`：权限表成员清单改为 `check_paths|ask_paths`；
- `agent/test/plugin/test_plugin_abi_c17.c`：探针版本改 5，成员位置压缩，删 spec 结构体断言；
- `agent/test/plugin/test_plugin_runtime.cpp`：ABI 期望改 5 个成员（21–25）；
- `agent/test/core/test_agent.cpp`、`test_permission.cpp`、`test_interrupt_bus.cpp`：
  删声明辅助函数，改用 `askPathPermissions`；`test_interrupt_bus.cpp` 新增
  `askToolPathPermission` 辅助与 `test_permission_ask_paths_category`（分类文本：指定
  `shell_command` 原样下发、未指定按作用域生成 `filesystem_read`、已允许路径不询问）；
- `agent/test/plugin/test_plugins.cpp`：38d-3 改为单路径工具运行时自查用例（默认拒绝时
  read / write / move 返回 `permission denied`；放开读作用域后读成功写仍被拒；放开写
  作用域后写成功、move 的 dst 命中拒绝规则时整体拒绝且源文件不动、两个路径都允许时移动
  成功；ask 模式下写路径出卡片、允许后成功、拒绝时失败且不再询问；卸载后工具移除）；
  38d-4 删声明断言，(5b) 适配 list 先问扫描起点再问未获批准条目（两次询问，条目拒绝时
  仍只问一次）；
- `agent/test/plugin/test_plugin_cleanup.cpp`：删 `permissionTools` 断言。

## 第六步：文档与 AGENTS.md
同步中英文：
- `docs/zh-cn/design/plugins.md`（§8.1 表行改 v5；§8.2 改成"工具在运行时自己查权限"；
  kit / JS SDK / 挂载记录 / mediaxx 与 ggml 段落）、`docs/en/design/plugins.md`；
- `docs/zh-cn/design/security.md`（§1.2、§2.2 表、§2.3 改写）、`docs/en/design/security.md`；
- `docs/{zh-cn,en}/design/verification.md`（`checkToolPermission` 段改掉、`kNotWired`
  3 项）、`docs/{zh-cn,en}/develop.md`、`docs/zh-cn/design/index.md`；
- `docs/zh-cn/design/events.md`（后台任务提交不做权限预检）、
  `docs/zh-cn/design/roadmap.md`（ARC-8 / SEC-5 / TST-10）；
- `AGENTS.md`（权限说明与 `kNotWired` 说明）；
- 顺带更新 `interrupt_presets.cpp` 与 filesystem 插件注释里的旧说法。

## 验证结果
- 内层 lib 构建、顶层 `cmake --build agent/build/linux-debug --config Debug --parallel 8`
  均通过；
- `agent/script/build_plugins.sh`：22/22 通过（含 `agentxx_filesystem`、
  `agentxx_paddle_ocr`、`agentxx_javascript_engine`）；
- `agentxx_mediaxx` 与 `agentxx_ggml` 在 Linux 上不参与构建，用安装前缀头文件做
  `g++ -fsyntax-only` 检查通过（其余平台仍需人工确认）；
- 定向测试通过：`boundaries`(26)、`state_machine`(7776)、`interrupt_bus`(241)、
  `permission`(98)、`agent`(251)、`plugin_runtime`(846)、`plugins`(753, 1 skipped)、
  `plugin_host_mount`(172)、`plugin_cleanup`(94)、`filesystem`(295)、
  `assembly_snapshot`(38)、`interrupt_ui`(366)；
- 全量 `./agent/build/linux-debug/exec/agentxx_test --log-level warn`：
  `Total: passed=56703 failed=0 skipped=4`。

## 遗留事项
- JS SDK 未暴露 `ask_paths`（沿用上一次任务的遗留项）。
- `agentxx_mediaxx`（Linux 平台跳过）与 `agentxx_ggml`（默认 OFF）没在 Linux 构建里编过，
  只能人工复查与语法检查。
- 行为变化：`agentxx_mediaxx` 的 `output_dir` 与 filesystem move / copy 的 `dst` 从
  "未获批准直接拒绝"变成"弹出权限卡片询问"；`agentxx_async_run` 提交时不再预检，
  由目标工具执行时自己询问。
