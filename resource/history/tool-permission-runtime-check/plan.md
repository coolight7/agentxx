# 计划：去掉工具权限声明，改为工具运行时自查

## 1. 背景

现在的权限流程分成两半：

- 插件在注册工具后用 `registerReadPathPermissionAsync` / `registerWritePathPermissionAsync`
  声明"哪个参数是受约束目标"（例如 `path`、`src`、`file_patterns`），主程序权限中间件在
  工具调用前（`toolcall.cpp` 的 `prepareToolInvocation`、`async_tools.cpp` 的提交前）按
  参数解析目标并判定、询问；
- 声明只能写一个参数名，带通配模式或两个路径参数的工具还要在工具内部再查一次
  （`list` / `glob` / `grep` 的 `runWithPathPermissions`；`move` / `copy` 的
  `destinationProblem`）。

结果是两份规则并存：声明走完整的判定与询问，工具内自查用只读查询（`Ask` 直接当拒绝），
同样的路径在两处结论可能不同；声明按参数原值解析，工具实际用的是自己处理过的工作目录
与 `~` 展开，路径基准要靠注释约定对齐；没有路径参数的文本类声明（命令、网址）也已经没有
使用者。

用户决定：去掉声明接口，工具想在访问前检查就自己运行时判断（`check_paths` / `ask_paths`）。

## 2. 现状调查

### 2.1 插件 ABI 与框架

- `agent/lib/include/agentxx/plugin/api/plugin_api.h`：`agentxx_agent_permission` 表 v4，成员
  `register_tool_permission` / `unregister_tool_permission` / `check_paths` / `ask_paths`；
  `AgentxxPluginToolPermissionSpec` 与 `AGENTXX_PLUGIN_PERMISSION_TARGET_{NONE,PATH,TEXT}` 只给
  声明成员用。
- `agent/lib/include/agentxx/plugin/api/plugin_spec.h`：`SpecBaseline<AgentxxPluginToolPermissionSpec>`
  特化。
- `agent/lib/src/plugin/plugin_vtable_permission.cpp`：`ToolPermissionSpecKeep`、
  `xx_register_tool_permission`、`xx_unregister_tool_permission` 与 `g_interfacePermission`。
- `agent/lib/include/agentxx/plugin/plugin_mount.h`：`Entry::PermissionRecords permissions`、
  `registerToolPermission` / `unregisterToolPermission` 声明；
  `agent/lib/src/plugin/plugin_manager_adapters.cpp`：两个实现、`unregisterTool` 里的撤销调用、
  `RegistrationInventory::permissionTools`；`agent/lib/src/plugin/plugin_mount.cpp`：
  `revokeEntry` 的 ⑥ 清理块与 `clearInstanceRecords`；
  `agent/lib/include/agentxx/plugin/plugin_manager.h`：`PluginInfo::permissionToolCount`；
  `agent/lib/src/plugin/plugin_manager_lifecycle.cpp`、`agent/lib/src/agent/assembly_snapshot.cpp`
  汇总与快照字段 `permission_tools` / `permTools=`。
- `agent/lib/src/agent/base_agent.cpp` 1506 行注释提到 `PluginManager::registerToolPermission`。

### 2.2 中间件与工具链

- `agent/lib/include/agentxx/middlewares/permission_types.h`：`ToolPermissionTargetKind`、
  `ToolPermissionSpec`、`PermissionAskInfo`（受检工具模块 `resolve_ask` 用）。
- `agent/lib/include/agentxx/middlewares/permission.h` / `src/middlewares/permission.cpp`：
  `registerToolPermission`、`unregisterToolPermission`、`toolPermission`、
  `checkToolPermission`（3 个重载）、`resolveDeclaredTargets`、`checkTargetPermission`、
  `requestPermission`、`toolPermissions_`、`checkServerId_`；`registerOnBus` 注册
  `Topic::ToolPermissionCheck` 的服务端；`onToolcallArgsAfterApprovalFunc` 只做
  `verifyDecisionGeneration`。
- `agent/lib/include/agentxx/middlewares/permission_group.h` / `permission_group.cpp`：
  `noteAllowedDecision`（调 `policy_.decide`）、`verifyDecisionGeneration`（调
  `policy_.check_decision`）、`decisionGenBySession_`。
- `agent/lib/include/agentxx/event/events.h`：`Topic::ToolPermissionCheck`、
  `RequestToolPermissionCheck`、`RespToolPermissionCheck`（带 `verify::AskOutcome`）。
- `agent/lib/src/nodes/toolcall.cpp`：`prepareToolInvocation` 的权限块（总线请求 +
  `out->permissionAsked/askOutcome`）；`baseRun` 的 `askAllowedCall` / `askRejectedCall`
  （调 `toolModule.resolve_ask`）；`agent/lib/include/agentxx/nodes/toolcall.h` 的
  `PreparedToolCall::permissionAsked` / `askOutcome`。
- `agent/lib/src/tools/async_tools.cpp`：`AsyncRunTool::execute_async` 提交前的权限预检。

### 2.3 插件 SDK 与 JS bridge

- `agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h`：`PermissionTarget`、
  `ToolPermissionSpec`、`registerToolPermissionAsync`、`registerReadPathPermissionAsync`、
  `registerWritePathPermissionAsync`、`unregisterToolPermission`；查询/询问入口
  `checkPathDecisionsAsync`、`filterPathPermissionsAsync`、`askPathPermissionsAsync` 保留。
- `agent/plugins/agentxx_javascript_engine/js_engine_shared.h` / `js_engine.h` /
  `js_engine_agent_bridge.cpp`：`B_REGISTER_TOOL_PERMISSION`、`B_UNREGISTER_TOOL_PERMISSION`、
  `B_REGISTER_READ_PATH_PERMISSION`、`B_REGISTER_WRITE_PATH_PERMISSION` 绑定；`B_CHECK_PATHS` /
  `B_FILTER_PATHS` 保留。

### 2.4 插件

- `agent/plugins/agentxx_filesystem/agentxx_filesystem.cpp`：10 处声明调用；`list` / `glob` /
  `grep` 已走 `runWithPathPermissions`（`check_paths` + 一次 `ask_paths`）；`move` / `copy`
  用 `destinationProblem`（只读查询，`Ask` 当拒绝）；`read` / `read_media` / `write` / `edit` /
  `remove` 没有任何本地检查。
- `agent/plugins/agentxx_mediaxx/agentxx_mediaxx.cpp`：3 条读路径声明（visualization / chorus /
  picture color）；`outputDirProblem` 用只读查询。
- `agent/plugins/agentxx_paddle_ocr/agentxx_paddle_ocr.cpp`：1 条读路径声明（`image`）。
- `agent/plugins/agentxx_ggml/agentxx_ggml.cpp`：6 条声明（image / video 的 `output_path` 写；
  asr 的 `audio_path` + `vad_path` 读；tts 的 `output_path` 写 + `voice_ref` 读），工具体都是
  `onWorkerAsync`。

### 2.5 测试与受检模块

- `agent/test/core/test_permission.cpp`、`test_interrupt_bus.cpp`、`test_agent.cpp`、
  `test_plugins.cpp`（38d-3、38d-4 开头）、`test_plugin_runtime.cpp`（ABI 编号 21/22/28）、
  `test_plugin_abi_c17.c`（编号表与探针）、`test_boundaries.cpp`（权限表成员清单）、
  `test_state_machine.cpp`（`kNotWired`）。
- 受检模块调用点：`ToolModule::resolve_ask`（toolcall.cpp 两处）、`PolicyModule::decide`
  与 `PolicyModule::check_decision`（permission_group.cpp）随声明机制一起去掉后，要登记进
  `test_state_machine.cpp` 的 `kNotWired` 并写原因。

## 3. 方案

1. **C ABI（v5）**：`plugin_api.h` 删两个成员、`AgentxxPluginToolPermissionSpec` 与 TARGET 宏；
   版本 5、`MIN_VERSION` 5、`BASELINE_SIZE` = `sizeof`；`plugin_spec.h` 删特化；
   `plugin_vtable_permission.cpp` 删两个入口与 keep 结构。
2. **挂载与诊断**：删 `PermissionRecords`、`registerToolPermission` / `unregisterToolPermission`、
   `unregisterTool` 里的撤销与 `revokeEntry` 清理块；去掉 `permissionTools` /
   `permissionToolCount` / 快照里的 `permission_tools`（计数恒为 0，没有使用方）；
   `base_agent.cpp` 注释同步。
3. **中间件与工具链**：
   - `permission.h/.cpp` 删声明表、三个 `checkToolPermission`、`resolveDeclaredTargets`、
     `checkTargetPermission`、`requestPermission`、`onToolcallArgsAfterApprovalFunc` 与总线
     检查服务；`requestPermissionForTargets` 只留 `askPathPermissions` 一个调用方，去掉
     `askOut` 参数与 `noteAsk`；
   - `permission_types.h` 删声明与 `PermissionAskInfo`；`events.h` 删检查主题与两个结构；
   - `permission_group.h/.cpp` 删 `noteAllowedDecision` / `verifyDecisionGeneration` /
     `decisionGenBySession_`；
   - `toolcall.cpp/.h` 删执行前权限块、`permissionAsked` / `askOutcome`、`askAllowedCall` /
     `askRejectedCall`（短路 → `denyCall`，否则 `grantCall`）；`async_tools.cpp` 删提交前预检；
   - `test_state_machine.cpp` 的 `kNotWired` 登记 `Tool.resolveAsk`、`Policy.decide`、
     `Policy.checkDecisionGen`。
4. **SDK 与 JS bridge**：`agent_plugin_kit.h` 删声明 API 与相关枚举/结构；JS 删 4 个绑定与
   分支，保留 `checkPaths` / `filterPaths`。
5. **插件运行时自查**：
   - filesystem：新增本地 helper `pathPermissionProblem`（一条路径、一个作用域 →
     `askPathPermissionsAsync`；空结果视为不可用、跳过检查；非 `Allow` 返回拒绝文本）；
     read / read_media / write / edit / remove 加检查（同步体改协程体 + `offloadAsync`）；
     move / copy 把 `src`、`dst` 一次查（`askPathPermissionsAsync`，代替
     `destinationProblem`）；删除 10 处声明；
   - mediaxx：visualization 查 `file`（读）与 `output_dir`（写，改为可询问）；chorus 查
     `audio` / `spectrums_file` / `waveform_file`（读）；picture color 查 `file`（读）；
     `outputDirProblem` 改走询问；
   - paddle_ocr：查 `image`（读）；
   - ggml：image / video / tts 查 `output_path`（写），asr 查 `audio_path` + `vad_path`（读），
     tts 再查 `voice_ref`（读）；工具体改协程 + `offloadAsync`。
6. **测试**：按模块改写（见 §5）。
7. **文档与记录**：同步中英文 `plugins.md`、`security.md`、`index.md`、`verification.md`、
   `events.md`、`roadmap.md`、`AGENTS.md` 与历史记录。

## 4. 边界与兼容

- 旧插件不兼容：权限表 v4 → v5 是破坏性变更（仓库有未发布的破坏性重构，按之前约定重置）；
  旧插件若还调用 `register_tool_permission` 会因没有该成员而编译失败。
- 事件主题 `agentxx.agent.service.permission.check` 删除；没有外部订阅方。
- 诊断快照去掉 `permission_tools` 字段与 `permTools=` 文本；`PluginInfo::permissionToolCount`
  一并删除。
- 行为变化：
  - 工具调用前不再有统一判定；权限询问发生在工具执行时（模型看到的失败文本由各工具给出）；
  - `agentxx_async_run` 提交前不再询问，目标工具执行时自己问；
  - `move` / `copy` 的 `dst` 与 `src` 一起判定并可以询问（原来 `dst` 未获批准直接拒绝）；
  - `mediaxx` 的 `output_dir` 未获批准时可以询问（原来直接拒绝）。
- 权限中间件未加载时工具跳过检查，与原行为一致。

## 5. 验证

- 构建：`cmake --build agent/build/linux-debug --config Debug --parallel 8`；
  插件：`agent/script/build_plugins.sh`（24 个目标）。
- 定向测试：`permission`、`interrupt_bus`、`interrupt_ui`、`agent`、`plugin_runtime`、
  `plugins`、`plugin_host_mount`、`plugin_cleanup`、`boundaries`、`filesystem`、`state_machine`、
  `state_machine_vectors`、`assembly_snapshot`。
- 全量：`./agent/build/linux-debug/exec/agentxx_test --log-level warn`。
- 测试新增：文件系统 read / write / move 的运行时权限检查（拒绝与询问允许两条路径）。

## 6. 风险

- 测试里大量用 `checkToolPermission` 驱动，改写时容易改变被测语义：统一换成
  `askPathPermissions`（判定 + 询问）并保留原断言。
- 插件工具体从同步改为协程时要注意协程帧里捕获的局部量生命周期（`co_await offloadAsync`
  期间参数对象要保持有效）；参照 `read_media` 的写法。
- 删除诊断字段可能影响快照测试：已确认测试只断言 `plugins_agent` 的挂载信息，不看该字段。
- 受检模块覆盖检查：漏登记 `kNotWired` 会让 `state_machine` 失败，按提示补。
