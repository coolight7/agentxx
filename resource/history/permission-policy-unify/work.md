# 实施记录

## 进度

- [x] 设计讨论与方案定稿（2027-01-01）：与用户确认合并 fullAuth 与 interruptPolicy、权限按根 agent
  共享、处理链用功能埋点；写出 [plan.md](plan.md)
- [x] 按用户回复调整方案（2027-01-01）：删 `RequestAgentRun.permissionAllowPaths` /
  `permissionDenyPaths` 与插件对应参数；删配置键 `async_work.interrupt_policy`；功能埋点 id 改为
  `agentxx.agent.interrupt`
- [x] 通读整理三份任务文档（2027-01-01）：去掉“待确认”与“会话附加规则”的残留说法，核对字段、id、
  步骤与测试清单一致
- [x] 第 1 步：授权策略类型、权限组共享状态与会话继承
- [x] 第 2 步：对外状态与切换入口改成授权策略
- [x] 第 3 步：替换旧中断策略与询问入口
- [x] 第 4 步：中断处理链（功能埋点）
- [ ] 第 5 步：运行时设置入口、会话清理与插件参数
- [ ] 第 6 步：文档、生成物与整体验证

## 第 1 步：授权策略类型、权限组共享状态与会话继承

已完成。

- 新 `agent/lib/include/agentxx/base/access_policy.h` 与 `agent/lib/src/base/access_policy.cpp`：
  `AccessPolicy{Ask,Allow,Deny}`、`accessPolicyText`、`parseAccessPolicy`。计划里打算放
  `agentxx/agent/`，但 `boundaries` 规则 18 不允许 `event -> agent`，所以改放 `base`；
  `agent/test/core/test_boundaries.cpp` 的 `kLibModuleRules` 给 `middlewares` 追加了 `base`。
- 新 `agentxx/middlewares/permission_types.h`：从 `permission.h` 移出权限类型与 `PermissionReason`
  （`FullAuth` 改名 `AccessAllow`，新增 `AccessDeny`）。
- 新 `agentxx/middlewares/permission_group.h/.cpp`：`PermissionGroupState`（规则表、模式、根默认与
  会话授权策略、创建者关系、会话隔离、判定代次）与 `accessPolicyAnswer`；`PermissionMiddlewareHandle`
  改成持有共享组；`AgentContext::permissionGroup` 记录当前组。
- `BaseAgent::initMiddleware`：没有组才新建并按配置注册白名单、黑名单、模式与工作目录放行；
  `AgentHost::createAgentSessionFromRequest` 在 `init` 前写入创建者组并登记会话创建者；删
  `inheritRuntimeStateFrom`，改为按会话抄工作区隔离边界；新增 `forgetPermissionSession`。
- 删 `RequestAgentRun.permissionAllowPaths` / `permissionDenyPaths` 与插件
  `permission_allow_json` / `permission_deny_json`。
- 受检模型 `verify::PolicyModule`：`full_auth` 换成 `access`、`set_access`、`check_path` 带策略；
  Lean `Policy.lean` / `Spec.lean` / `Reach.lean` / `Schema.lean` 同步，`lean_check.sh` 已重生成
  `agent/test/fixtures/state_machine/`；`test_state_machine.cpp` 跟着改。
- 验证：`permission`(78) `agent_host` `state_machine` `boundaries` 通过；Lean 检查通过。

## 第 2 步：对外状态与切换入口改成授权策略

已完成。

- 线协议：`WirePermissionSet` 改为 `WireSetAccessPolicy{agentId,sessionId,accessPolicy,requestId}`
  （消息类型仍 `permission_set`），`WirePermissionState` / `WireDataPermission` 的 `fullAuth` 改
  `accessPolicy`；`wire_protocol.h/.cpp` 同步；`agent/schema/wire-schema.json` 与
  `docs/zh-cn/design/wire-protocol-fields.md` 已用 `AGENTXX_UPDATE_WIRE_SCHEMA=1` 重生成。
- `AgentModelPermissions` 与 `AgentEndpoint`：`setAccessPolicy(accessPolicy, sessionId)`、
  `state().accessPolicy`、`publishPermissionState`；订阅新事件主题
  `agentxx.agent.service.permission.access_policy`（`EventAccessPolicyChanged`）。
- `RespPermission.fullAuth` 改名 `allowAll`；权限卡片复选框 id、`session_io.cpp` 解析、chatbot 插件
  硬编码 JSON、插件接口表说明同步。
- 控制命令：`permission.get_state` 返回 `accessPolicy`；`permission.set_full_auth` 改名
  `permission.set_access_policy`（`accessPolicy` + 可选 `sessionId`）。
- FFI：`permission.set_access_policy`、事件载荷 `{agentId, accessPolicy}`、`ffi_client_io` 同步。
- TUI：`tui_state.accessPolicy`、`toggleAccessPolicy`（allow <-> ask）、侧栏三种文案、i18n 文案。
- 中间件：删 `isFullAuthorized` / `setFullAuthorized`，改 `rootAccessPolicy` /
  `setRootAccessPolicy` / `setSessionAccessPolicy`；权限询问应答里的 `allowAll` 把根默认切 allow。
- 验证：`wire_roundtrip`(380) `wire_schema`(1080) `control_commands`(449) `control_info`(116)
  `tui_sidebar`(47) `tui_interrupt`(155) `session_admin`(77) `agent`(248) `permission`(78)
  `agent_host`(342) `interrupt_bus`(217) `boundaries`(26) 等通过。

## 第 3 步：替换旧中断策略与询问入口

已完成。

- 删 `AsyncInterruptPolicy`、`toString` / `parseInterruptPolicy`、`installAsyncInterruptResponders`
  （`async_work.h/.cpp`）。
- 删配置键 `async_work.interrupt_policy`：`config.h`、`config_map.h`、`plugin_manager_runtime_config.cpp`、
  `assembly_snapshot.cpp`、client `config_loader.h` / `config_loader_sections.cpp` / `main.cpp`、
  `test_config_keys.cpp`；`AGENTXX_UPDATE_CONFIG_KEYS=1` 重生成 `config-keys.json` 与
  `config-keys.md`。
- `RequestAgentRun` 加 `accessPolicy` 字段；`createAgentSessionFromRequest` 解析 `req.accessPolicy`
  （非法值报错）并在 `init` 后写会话覆盖；创建者不在（未共享到权限组，或一次性子代理找不到创建者
  会话）时把该会话覆盖写成 `deny` 并记警告。
- 一次性子代理：可寻址会话自己建总线；非可寻址且有创建者会话时共享创建者会话总线；删固定应答器
  分支。`spawnOneTask` 与 `runAgentSession` 两处调用点去掉旧策略参数。
- 询问入口：`permission::accessPolicyAnswer(ctx, sessionId)` 按有效策略返回 `true` / `false` /
  `nullopt`；`PermissionMiddlewareHandle::requestPermission` 开头按它直接作答并记 `noteAsk`；
  `AgentRunner` 的中断请求前同样按它作答（allow → 已处理 `{}`，deny → `{"__Canceled__":true}`）。
- 插件 `run_agent_session` 加 `access_policy` 参数（`plugin_manager_domain_services.cpp`）。
- 测试：`test_permission.cpp` 新增 `accessPolicyAnswer` 与 `requestPermission` 按策略直接作答用例；
  `test_agent_host.cpp` 新增 `test_host_subagent_access_policy`（覆盖/清覆盖回继承/deny/根默认继承/
  创建者已销毁一次性子代理/非法值）与 `test_host_subagent_access_policy_hil`（allow 恢复、deny 取消、
  不向界面发询问）；`test_async_work.cpp` 删掉固定应答器用例；`test_plugin_agent_runtime.cpp` 去掉旧
  配置键断言。
- 验证：`--log-level warn permission agent_host agent_session async_work async_tools interrupt_bus
  subagent_bus subagent_tool config_map assembly_snapshot config_keys boundaries` 全部 failed=0
  （permission 89、agent_host 388）。

## 第 4 步：中断处理链（功能埋点）

已完成。

- `agent/schema/ids.def.json` 加取值点 `agentxx.agent.interrupt`（`Interrupt`），用
  `dart run agent/tool/gen_ids.dart` 重生成 `agentxx_point_ids.h`（`kValuePoints` 多一项）。
- 新 `agent/lib/include/agentxx/feature/points_interrupt.h` 与
  `agent/lib/src/feature/points_interrupt.cpp`：`InterruptRequest`（公共字段 + 权限字段 +
  中断字段，序列化只写非空字段）、`InterruptValue{decision, reason}`、两个 `Codec` 特化、
  `registerInterruptPoint`（`pluginFace = true`、`CacheMode::None`、`implTimeoutMs = 0`）；
  `points.h` 加 `kInterrupt` 常量的说明。
- `AgentContext::interruptPoint` 记录点指针；`BaseAgent::init` 新增初始化步骤
  `interrupt_point`（`after = feature_registry`，早于中间件与插件加载）。
- `permission_group.h/.cpp` 加 `askInterruptChain(ctx, req)`：在根注册表上 `ask`，回答
  `allow` / `deny` 映射为 `true` / `false`；没有实现、解码失败、未知取值都返回 `nullopt`。
- 权限询问（`permission.cpp::requestPermission`）与中断询问（`agent_runner.cpp`）在策略为
  `ask` 时先走这条处理链，有人决定就直接作答（不写规则表、不发总线）；没人决定才交给界面。
- `example_feature` 插件加一条 `agentxx.agent.interrupt` 实现行：只对探测用的会话 id 或工具
  调用 id（`example_interrupt.allow` / `.deny` / `.null`）作答，其它请求回空串。
- 测试：
  - `test_feature_points.cpp` 新增 `test_interrupt_point_declared`（点声明、字段编解码、
    `NoImpl`）与 `test_interrupt_point_order_and_timeout`（本地实现先于核心实现、本地实现
    没意见/超时继续、解码失败标记为失败）。
  - `test_plugin_feature.cpp` 新增 `test_interrupt_point_row`（插件实现行 allow / deny /
    空串 / null 与回落核心实现；夹具补上 `setPluginImplProbe`）。
  - `test_permission.cpp` 新增 `askInterruptChain` 与 `requestPermission` 走处理链的用例。
  - `test_agent_host.cpp` 新增 `test_host_interrupt_chain_permission`（核心实现自动允许/拒绝
    权限询问，不传界面应答，不写规则表）与 `test_host_interrupt_chain_hil`（核心实现与
    `example_feature` 插件实现行自动允许/拒绝中断询问，界面待处理中断表没有收到询问）。
- 验证：`boundaries`(26) `feature_points`(212) `plugin_feature`(65) `permission`(103)
  `agent_host`(412) `state_machine`(7770) 等模块通过；`example_feature` 插件已重新编译。

## 第 5 步：运行时设置入口、会话清理与插件参数

已完成。

- 查询入口：`PermissionMiddlewareHandle::sessionAccessPolicy`；`AgentModelPermissions` 与
  `AgentEndpoint` 加 `sessionAccessPolicy` / `effectiveAccessPolicy`（没有权限中间件时分别
  返回 `nullopt` 与 `ask`）。
- 控制命令 `permission.get_state`：加可选参数 `sessionId`，给出时返回 `sessionId`、
  `sessionAccessPolicy`（无覆盖为 `inherit`）与 `effectiveAccessPolicy`；改为直接取根端点
  （不再借会话运行时定位）。
- FFI `permission.get_state`：带 `sessionId` 时经控制面 `permission.get_state` 命令计算
  （`asio::co_spawn` 在 agent io 线程上跑，结果经 `completeLocal` 回传，命令失败用
  `completeFailure` 报 `STATE`）；不带时保持读端点缓存的 `permission_state`。
- 清理 `forgetSession` 补全：
  - `SessionRuntime::stopImpl`（会话运行时停止时清）；
  - `AgentHost::detachNodeForClose` 与 `AgentHost::destroyAgentAsync` 的节点会话循环；
  - `BaseAgent::runInternalAsync` 的 `cleanupAfter` 分支与
    `EvolutionTrainingAgent::removeTrainSession`；
  - `createAgentSessionFromRequest` 的 init 失败与会话取不到两条提前返回路径。
- 测试：
  - `test_control_commands.cpp`：`permission.get_state` 带 `sessionId` 的 `inherit` / 覆盖 /
    清覆盖 / 其它会话不受影响；
  - `test_ffi_c_api.cpp`：FFI `permission.set_access_policy` + `permission.get_state` 带
    `sessionId` 设置并清掉覆盖；
  - `test_plugin_agent_runtime.cpp`：`run_agent_session` 的 `access_policy` 写会话覆盖、非法值报错；
  - `test_session_admin.cpp`：线协议 `WireSetAccessPolicy` 的会话覆盖、`inherit` 清除、非法值拒绝；
  - `test_agent_session.cpp`：新用例 `test_agent_session_permission_cleanup`，验证创建者会话
    继承、会话覆盖写入、空闲回收后覆盖与创建者关系都清掉。
- 验证：`agentxx_test --log-level warn control_commands control_info ffi_c_api
  plugin_agent_runtime session_admin agent_session permission agent_host boundaries`
  全部通过（总 2447 passed, 0 failed）。

## 第 6 步：文档、生成物与整体验证

未开始。

## 遗留事项

- 第 6 步（文档与整体验证）待做。
- 偏离计划：`access_policy.h` 放在 `agentxx/base/`（不在 `agentxx/agent/`），因为 `boundaries`
  规则 18 不允许 `event -> agent`。
