# 计划：统一授权策略（合并完全授权与中断策略）

## 1. 背景

- 现在 agent 处理“要不要问人、能不能放行”有两套状态，彼此重叠又各有缺口：
  - `fullAuth`（完全授权）：权限中间件上的布尔开关，打开后权限判定直接放行（配置拒绝路径与工作区
    隔离仍拒绝）。可运行期切换、有状态广播、控制命令与 FFI 入口、派生时复制、进了受检模型
    `verify::PolicyModule`；但它只管权限判定，不管普通中断询问，也没有会话差异，而且派生复制是
    创建时的快照：创建后主会话再改，子代理看不到。
  - `AsyncInterruptPolicy`（`bubble` / `deny` / `allow`）：只用于给一次性子代理装固定应答器，或在
    “冒泡”时共享父会话总线；入口只有创建参数，配置键 `async_work.interrupt_policy` 还没有消费者。
- 用户要求（见 §7 已确认）：
  - 两者合并成一个概念，取 `fullAuth` 更完整的做法（运行期可改、状态广播、继承、受检）。
  - 权限层面按 agent 或根 agent 管理：每个会话单独管权限要点很多次，太麻烦；同一根下改权限要
    同步影响所有派生会话与子代理。
  - 询问层面按会话合适：子代理启动时默认继承，运行时可改；代码或插件要独立权限就另起一个根 agent。
  - 处理链用功能埋点：不记询问种类字段，回调自己按请求字段判断；回调默认不限时，功能埋点若支持
    超时就用（到点按“没意见”继续下一个），不另定 pass/deny。
- 不合并的代价：同一件事要维护两套状态与两套切换入口；子代理与主会话状态会分叉；一次性子代理
  的固定应答器与处理链各答各的。

## 2. 现状调查

### 2.1 fullAuth：状态、判定与入口

- 状态与受检模型：
  - `agent/lib/include/agentxx/verify/policy_module.h` 的 `PolicyModule` 里 `fullAuth_` 与
    `resolvedAsk_`；操作 `resolve_ask` / `set_full_auth(askId)`（打开必须引用最近一次已处理的询问，
    否则 `Code::Stale`）/ `disable_full_auth`；`check_path` 带 `full_auth_` 算路径结论；同名 Lean 模型
    `agent/test/lean/AgentxxVerify/Policy.lean`（定理 `set_full_auth_needs_source`、
    `set_full_auth_other_refused`、`disable_full_auth_advances`、`check_path_*` 等）。
  - `agent/lib/src/middlewares/permission.cpp` 的 `verifyPolicyFullAuth`、`verifyPolicyMode`、
    `verifyPolicyDecision`、`verifyPathVerdict`、`onToolcallArgsAfterApprovalFunc` 在
    `AGENTXX_VERIFY_RUNTIME_CHECKS` 下拿策略模块与产品状态对照。
- 状态归属：`PermissionMiddlewareHandle`（`agent/lib/include/agentxx/middlewares/permission.h`）每个
  agent 一份（`BaseAgent::initMiddleware`，`base_agent.cpp:1422` 创建），成员含 `filesystemPermission`、
  `ruleHistory_`、`configDenyPaths_`、`configDenyPermission_`、`noRuleOperator`、`policy_`、
  `registeredModeId_`、`nextAskSource_`、`sessionIsolations_`、`decisionGenBySession_`、
  `toolPermissions_`、`registeredBus_`。初始化时按配置注册白名单、黑名单（`addConfigDenyPath`）、
  权限模式（`applyPermissionMode`）与工作目录默认放行规则（`base_agent.cpp:1423-1487`）。
- 判定：`explainTargetRaw(path, scope, sessionId)`（`permission.cpp`，约 750-870 行）按序：
  工作区隔离写拒绝 → 配置拒绝路径（`isConfigDenied`）→ `isFullAuthorized()` 直接
  `Allow(FullAuth)`（`permission.cpp:802`）→ 规则表 `filesystemPermission`（ALLOW/DENY/INTERRUPT）
  → `noRuleOperator` → 结果。`decideTarget` / `decidePaths` / `explainTarget` 供内部与插件
  `check_paths` 做只读判定；`checkTargetPermission` 在结果为 Ask 时调 `requestPermission`。
  无目标（工具级）判定不走 `explainTargetRaw`，直接按 `noRuleOperator` 决定（ALLOW / DENY，或
  INTERRUPT 时调 `requestPermission`）。
- 切换与广播：`PermissionMiddlewareHandle::setFullAuthorized`（`permission.cpp:67`）打开时先
  `resolve_ask(source)` 再 `set_full_auth(source)`，状态变化后向 agent 总线发布
  `EventPermissionFullAuthChanged`（`Topic::PermissionFullAuth`，`events.h` 约 89-91、521 行）。
  `AgentModelPermissions`（`agent/lib/src/agent/io/agent_model_permissions.cpp`）的
  `state()` 从 `isFullAuthorized()` 取 `fullAuth`，`setFullAuthorized` 调中间件，订阅
  `PermissionFullAuth` 后向连接广播 `WirePermissionState{fullAuth}`（`publishPermissionState`）。
  `AgentEndpoint::setFullAuthorized`（`host_endpoint.cpp:694`）与 `WireSetFullAuth` 请求处理
  （`host_endpoint.cpp:706`）。
- 询问应答：`requestPermission`（`permission.cpp:960` 起）发 `Topic::Permission` 请求；
  应答带 `remember` 时注册规则；`resp->fullAuth && allow` 时 `setFullAuthorized(true)`
  （`permission.cpp:1027`）。`RespPermission.fullAuth`（`events.h` 约 292-308）由权限卡片的
  `fullAuth` 复选框产生：`interrupt_presets.cpp:588` 加控件，`session_io.cpp:136-166` 从结果 JSON
  读 `decision` / `remember` / `fullAuth` 并组 `RespPermission`。
- 派生复制：`AgentHost::createAgentSessionFromRequest`（`agent_host.cpp:961`，第 1310-1320 行附近）在
  子 agent `init` 后调 `PermissionMiddlewareHandle::inheritRuntimeStateFrom`（`permission.cpp` 约
  360-443 行）复制规则历史（重放）、配置拒绝路径、`noRuleOperator`、模式与 fullAuth 状态
  （`permission.cpp:434-439`），并把父会话的工作区隔离按子会话 id 复制一份。之后父子两边各改各的，
  不再同步。
- 对外入口一览：
  - 线协议：`wire_messages.h` 的 `WireSetFullAuth`（`fullAuth`，约 379 行）、`WirePermissionState`
    （约 446 行）、`WireDataPermission`（约 773 行）；`wire_protocol.h/.cpp` 的序列化；
    `docs/zh-cn/design/wire-protocol-fields.md` 为生成物。
  - 控制命令：`builtin_commands.cpp:333` 注册 `permission.get_state` 与 `permission.set_full_auth`；
    `commands_session.cpp` 的 `cmdPermissionGetState`（读 `permissionStateSnapshot().fullAuth`）、
    `cmdPermissionSetFullAuth`（`setFullAuthorized(enable)`）。
  - FFI：`ffi_api.h` 的 `AGENTXX_FFI_EVT_PERMISSION_STATE`；`ffi_ops.cpp` 的
    `permission.get_state` / `opPermissionSetFullAuth`；`ffi_client_io.cpp` 读
    `WirePermissionState.fullAuth`。
  - 客户端：TUI `agent_tui_ui_actions.cpp:784-799`（切换按钮发 `WireSetFullAuth`）、
    `agent_tui_endpoint.cpp:1184-1191`（`onPermissionState`）、`tui_state.h:266-269`
    （`fullAuthorized`）、`tui_sidebar_content.cpp:407-412`（侧栏显示）、`tui_i18n.cpp` 文案。
  - 插件：`agentxx.agent.permission` 表（`plugin_api.h:536` 起，v3）的 `check_paths` 说明提到
    “完全授权”；chatbot 插件硬编码了权限卡片应答 JSON（`agentxx_chatbot.cpp:1250`、
    `chatbot_engine.cpp:811-812`，带 `fullAuth:false`）。

### 2.2 中断策略与一次性子代理

- `agent/lib/include/agentxx/agent/async_work.h:63` 的 `enum class AsyncInterruptPolicy { Bubble, Deny,
  Allow }`；`agent/lib/src/agent/async_work.cpp:38` 的 `installAsyncInterruptResponders(bus, policy)`
  在传入的总线上对 `Topic::Permission` 与 `Topic::Interrupt` 各注册一个固定应答 server（allow：
  权限 Allow、中断 `handled=true` 结果 `{}`；deny：权限 Deny、中断 `handled=false` 结果
  `{"__Canceled__":true}`；`remember`/`fullAuth` 恒为 false）。
- 唯一调用：`AgentHost::createAgentSessionFromRequest` 的非可寻址子代理分支
  （`agent_host.cpp:1341-1385`）：
  - 可寻址会话：自己建 `session->bus`（1350 行附近）；
  - 一次性子代理：`bubble` 且创建者会话还在 → `session->bus = parentSession->bus`（共享父总线，
    `hilBubbled=true`，1355 行）；否则在自己的总线上 `installAsyncInterruptResponders`
    （1367-1384 行，`bubble` 但创建者已销毁时回退 `Deny` 并记警告）。
  - 两个调用点都传 `Bubble`：`spawnOneTask`（`agent_host.cpp:1471` 附近）与
    `runAgentSession`（`agent_host.cpp:2157` 附近）。`Allow` / `Deny` 现在只覆盖“创建者已销毁回退
    Deny”这条路。
- 配置：`AgentConfig::asyncWorkInterruptPolicy = "bubble"`（`config.h:582`）、
  `kAsyncWorkInterruptPolicy{"async_work.interrupt_policy"}`（`config_map.h:84`）、
  `config_map.cpp` 解析、`plugin_manager_runtime_config.cpp:353` 附近解析插件根的
  `asyncWork.interruptPolicy`、`assembly_snapshot.cpp` 输出，以及 `agent/schema/config-keys.json`
  与生成的 `config-keys.md` 里的条目；当前没有消费者。

### 2.3 询问通路（HIL）与会话总线

- 权限询问：`PermissionMiddlewareHandle::requestPermission` 取
  `session = ctxPtr->sessions->get(sessionId)` 与 `session->bus`（`permission.cpp:979`），
  `bus->request<RequestPermission, RespPermission>(Topic::Permission, req, 0ms)`（0 = 不限时）；
  无会话总线或无 server 时返回空，调用方按拒绝处理。
- 中断询问：`AgentRunner`（`agent_runner.cpp:345-395`）在捕获 `NodeInterrupt` 后从
  `session->bus` 发 `RequestInterrupt`（`Topic::Interrupt`，带 `interruptTimeout`），回 `handled` /
  `resultJson` / `reqId` / `epoch`；写回 `session->sessionModule()` 的询问位置与代次。
- 应答者：`SessionIO::registerSessionBus(session->bus)`（`session_io.cpp:36`）在
  `Topic::Interrupt` 与 `Topic::Permission` 上各注册一个 server；中断转给 `SessionIO::requestInterrupt`
  （待处理中断表 → 线协议询问消息），权限询问拼权限卡片（`preset::permissionCard`）后也走
  `requestInterrupt`。`BaseAgent::runSessionTurnAsync` 每轮开始保证 `session->bus` 存在并调
  `registerSessionBus`（`base_agent.cpp:1753-1758`）。
- `RequestResponseStream::registerServer`（`event_bus.h:219`）同一主题多个 server 时按
  `rrIndex_ % servers_.size()` 轮询派发（约 250 行），所以一条总线上同一 HIL 主题只应有一个应答者；
  一次性子代理共享父会话总线就是靠“子会话不注册 server，父会话的 `SessionIO` 应答”。

### 2.4 状态归属、派生与会话创建者

- `AgentContext`（`agent/lib/include/agentxx/agent/context.h`）每个 agent 一份：有 `bus`（`agentContext->bus`，
  `base_agent.cpp:1177`）、`features`（`agentxx::feature::Registry`，`base_agent.cpp:448-477`）、
  `sessions`、`agentId` 等；`initMiddleware`（`base_agent.cpp:1385`）创建权限中间件。
- 派生：`AgentHost::createAgentSessionFromRequest`（`agent_host.cpp:961`）经
  `makeSubagentConfig(parentConfig, inherit)`（`agent_host.cpp:788`，整套配置拷贝）与
  `createAgentInstance(std::move(subCfg), ioCtx_, EventBus)`（`agent_host.cpp:776`）建一个新 agent，
  之后 `injectShared(subCtx)`、`agent->init()`、`inheritRuntimeStateFrom`。
  抽取请求字段时会追加 `RequestAgentRun.permissionAllowPaths` / `permissionDenyPaths`
  （`events.h:440-442`、`agent_host.cpp:985-993`；插件 `run_agent_session` 的 `permission_allow_json` /
  `permission_deny_json` 也映射到这两个字段）。本任务删除这两个请求字段与对应的插件参数：独立
  权限控制改用另起的根 agent；配置级的 `AgentConfig::permissionAllowPaths` / `permissionDenyPaths`
  （yaml 白/黑名单）保留。
- 根 agent：`AgentHost::attachRoot` / `mountRoot`（自带 `agentId`）= 一份独立配置与一份独立权限中间件；
  `createAgent`（`agent_host.cpp:613`）用容器的 `ioCtx_`，所以同一容器下所有 agent（根与派生）共用一条
  IO 线程，`BaseAgent` 与中间件状态都在这条线程上访问。
- 会话创建者信息：会话库 meta `creator_session_id`（`session_db.h:54`）在派生会话写库时写入
  （`agent_host.cpp:1393`）；内存里 `AgentSessionRecord::creatorAgentId/creatorSessionId`
  （`conversation_types.h:229` 附近）、`SessionRuntimeOptions` 带同名字段（`host_endpoint.h:78-79`）；
  一次性子代理不写库，没有持久记录。
- `Session`（`context.h` 约 175-200 行）有 `io`、`bus`、`meta`（模型、取消令牌、稳定前缀指纹等）。

### 2.5 功能埋点与插件实现行

- `agent/lib/include/agentxx/feature/feature.h`：
  - `ProvidePoint<TReq, TValue>`：核心实现 `addCoreImpl(owner, priority, fn)` 强类型、按
    `priority` 排序；`ask(req, AskOptions{sessionId, ...})` 按值缓存（`CacheMode::None` 不缓存）与实现链
    计算；`ImplContext` 带 `point` / `owner` / `caller` / `identity` / `sessionId`。
  - `PointOptions`：`pluginFace`、`cache`、`implTimeoutMs`（等单个插件实现的超时，0 = 不限）。
  - 实现链顺序：插件层（`PluginManager::emitPoint`，能力表的 `impl` 行，`merge: first`，按 scope /
    priority / 登记顺序；某行返回空串或 `null` 轮到下一行）→ 点自己登记的本地实现
    （`addImpl` / `runLocalImpls`）→ 核心实现（`runChain` 后半段）。
  - 超时：`runOneImpl`（`feature.cpp:413-480`）取点级 `implTimeoutMs` 与实现自报
    `ImplSpec::defaultTimeoutMs` 的非 0 较小者，到点取消该实现并按“没意见”继续；只对本地登记的
    实现生效。插件实现行走 `PluginManager::emitPoint` 时 `timeoutMs` 固定传 0
    （`plugin_manager_points.cpp`），插件 SDK 的 `PointImplOptions.timeoutMs` 只写进能力声明，当前
    插件行执行不看它。
  - 插件层返回裁决（`verdict`）形状会按“没意见”处理并记警告（`feature.cpp:500` 附近），所以本方案
    用 Provide 值语义，不启用 `PointType::Decide`。
- 插件面：`agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h` 的 `PointImplOptions`
  （priority / timeoutMs / ownerTag）、`providePointAsync`、`pointAnswer`（把返回值包成
  `{"value": ...}`，空串不包），示例埋点 id 清单在生成头
  `agent/lib/include/agentxx/plugin/api/agentxx_point_ids.h`（源 `agent/schema/ids.def.json`，
  脚本 `agent/script/gen_ids.ps1`）；`PluginManager::declareAppPoints` 按 `points::kValuePoints`
  声明取值能力行；`boundaries` 校验生成头清单与声明表逐条一致。
- 新核心点还要进 `agent/lib/include/agentxx/feature/points.h` 的稳定清单，并在 `BaseAgent::init` 的
  初始化步骤里声明（对照 `media_points` 的写法，`base_agent.cpp` 约 486-503 行）。

### 2.6 约束

- 受检模块：`verify` 是叶子模块不引用其它子模块（`AGENTS.md` §3.8），`PolicyModule` 与 Lean
  `Policy.lean` 同名同义；模型操作要配规范定理并在 `Schema.lean` 的导出清单里登记；`gen_vectors`
  会重写 `agent/test/fixtures/state_machine/`；`state_machine` 测试比对字段默认值与清单；改完要跑
  `agent/script/lean_check.ps1`。
- 生成物与校验：`config-keys.json` / `config-keys.md`（`AGENTXX_UPDATE_CONFIG_KEYS=1` 跑
  `config_keys` 模块重生成，同一模块逐字节核对）、`wire-protocol-fields.md`
  （`AGENTXX_UPDATE_WIRE_SCHEMA=1`）、`agentxx_point_ids.h`（`gen_ids`）、`boundaries`（接口表数量与
  基线、用词、分层清单）；接口表只在表尾追加、改签名换 IID。
- 线程：同容器内的根与派生 agent 共用容器的 `ioCtx_`；共享状态不加锁，只在 IO 线程访问。
- 文件编码 UTF-8 无 BOM + LF；注释与文档按 `writing-style.md` 的用词规则。

## 3. 方案

### 3.1 统一模型：一个授权策略，一份根共享权限状态，一条会话继承链

#### 3.1.1 概念：授权策略 `AccessPolicy`

新枚举（新头 `agent/lib/include/agentxx/agent/access_policy.h`）：
`enum class AccessPolicy : uint8_t { Ask = 0, Allow = 1, Deny = 2 }`，文本 `"ask"` / `"allow"` /
`"deny"`，配 `accessPolicyText` / `parseAccessPolicy`。

| 值 | 权限判定（`explainTargetRaw`） | 需要询问时（权限询问与中断询问） | 与旧配置的对应 |
|---|---|---|---|
| `ask`（默认） | 按规则表与权限模式判定，需要询问的结果是 Ask | 先问功能埋点处理链（`agentxx.agent.interrupt`），没人决定再发到会话总线交给界面 | 旧 `interruptPolicy=bubble` 加处理链 |
| `allow` | 配置拒绝路径与工作区隔离之后直接 `Allow`，规则表不参与 | 权限询问按允许处理；中断询问按已处理、空结果 resume（`{}`） | 旧 fullAuth 与旧 `interruptPolicy=allow` 合并 |
| `deny` | 需要询问的结果改判 `Deny`（规则表已有 ALLOW 的仍允许） | 权限询问按拒绝处理；中断询问按取消处理（`{"__Canceled__":true}`） | 旧 `interruptPolicy=deny` |

说明：

- `allow` 沿用 fullAuth 的语义：盖过规则表（包括记住的拒绝规则），只保留配置拒绝路径与工作区
  隔离的拒绝；这样才和“完全授权”是一致的。
- 要“规则照旧、只是需要询问时自动允许”，用 `ask` 加一个返回 `allow` 的处理链实现（插件或代码登记）。
- 配置里的 `permission.mode`（`ask` / `all_ask` / `pass` / `deny`）仍是启动时默认规则与
  `noRuleOperator` 的来源，不并入授权策略。

#### 3.1.2 权限组：根 agent 一份共享状态

新类型 `PermissionGroupState`（`agent/lib/include/agentxx/middlewares/permission_group.h` 与
`agent/lib/src/middlewares/permission_group.cpp`），从 `PermissionMiddlewareHandle` 移出共享字段：

- 规则表：`filesystemPermission`、`ruleHistory_`、`configDenyPaths_`、`configDenyPermission_`、
  `noRuleOperator`；受检模块 `verify::PolicyModule policy_`、`registeredModeId_`（模式登记归组，
  只登记一次）、`nextAskSource_`；
- 会话相关：`sessionIsolations_`、`decisionGenBySession_`；
- 新增：`rootAccessPolicy_`（默认 `Ask`）、`sessionPolicies_`（会话授权策略覆盖，没有条目 = 继承）、
  `sessionCreators_`（子会话 → 创建者会话）；
- 弱引用：根的 `agentContext->features`（处理链在此注册表上 `ask`）、根的 agent 总线（发布状态
  变化事件）；
- 方法：`effectiveAccessPolicy(sessionId)`、`rootAccessPolicy()` / `setRootAccessPolicy(...)`、
  `setSessionAccessPolicy(sessionId, std::optional<AccessPolicy>)`、`noteSessionCreator(child, creator)`、
  `forgetSession(sessionId)`、规则读写（`explainTargetRaw` / `registerRule` / …）、
  `requestOnBus` 等。

`PermissionMiddlewareHandle` 改为持有 `std::shared_ptr<PermissionGroupState> group_`，自己的
`toolPermissions_`（插件工具权限声明）留在中间件里，`agentContext->permissionGroup`（`context.h`
新字段，指向前置声明）记录当前组。

组的创建与共享：

- 根 agent：`BaseAgent::initMiddleware` 建权限中间件时 `agentContext->permissionGroup` 为空 → 新建
  组，按配置注册白名单、黑名单、权限模式与工作目录规则；把 `agentContext->features` 与
  `agentContext->bus` 的弱引用记进组（在后面的 `registerOnBus` 里补总线）。
- 派生 agent：`AgentHost::createAgentSessionFromRequest` 在 `agent->init()` 之前把创建者权限中间件
  的组写进 `subCtx->permissionGroup`；`initMiddleware` 看到已有组就直接用，不再重复注册配置规则与
  模式。删掉 `inheritRuntimeStateFrom` 的复制逻辑（规则表、模式、授权状态不再拷贝）；隔离边界
  仍在组里按会话 id 记，派生时把创建者会话那条抄到子会话 id 下（与旧行为一致）。
- 独立根：`AgentHost::attachRoot` / `mountRoot` / 插件自建根各自新建组；这就是“独立权限控制就另起
  一个 agent root”。
- 创建者不在（后台任务用配置快照派生子代理，`requestCtx` 为空）时建新组，并把该会话的覆盖设为
  `deny`（无人可问，保持旧行为）。根功能埋点注册表为空（根已销毁）时处理链按没有实现处理。

共享是引用的，不是复制的，所以：

- 任一会话“记住本次选择”都写组的规则表，同一根下其它会话立即按新规则判定；
- 根默认授权策略一改，所有没有覆盖的会话与派生 agent 立即跟着变。

#### 3.1.3 会话覆盖与继承解析

- 创建派生会话时在组里登记 `sessionCreators_[agentSessionId] = callerSessionId`；根会话没有条目。
- 会话覆盖存在 `sessionPolicies_[sessionId]`；没有条目就是继承。
- `effectiveAccessPolicy(sessionId)`：
  1. 会话有覆盖 → 用它；
  2. 否则沿 `sessionCreators_` 找创建者会话的有效策略；
  3. 一路到没有创建者的会话仍无覆盖 → 用 `rootAccessPolicy_`。
  解析时记录走过的会话，最多 64 层，防止误配成环。
- 入口对应：
  - 主会话（根）界面开关、命令、FFI 切根默认：改 `rootAccessPolicy_` → 整棵树生效；
  - 创建子代理：`RequestAgentRun.accessPolicy` 空 = 继承（不写覆盖），给 `ask`/`allow`/`deny` = 写会话覆盖；
  - 运行时改会话覆盖：控制命令 / FFI 按 `sessionId` 设置或清掉（清掉回继承）；
  - 独立权限控制：另起根 agent（自带一份组状态）。
- 会话移除时 `forgetSession` 清掉两张表里该会话的条目（`AgentHost::sweepAgentSessions`、
  `SessionRuntime` 销毁、一次性子代理收尾、`unmountRoot` / `destroyAgentAsync`）。
- 线程：同容器所有 agent 共用容器 `ioCtx_`，组状态只在 IO 线程访问，不加锁。

#### 3.1.4 判定流程（`explainTargetRaw`）按会话取策略

`explainTargetRaw(path, scope, sessionId)` 改成：

1. 空路径 → `Ask`（`Unresolved`）；
2. 工作区隔离写拒绝（按会话表）→ `Deny`（`WorktreeIsolation`）；
3. 配置拒绝路径（组共享）→ `Deny`（`ConfigDeny`）；
4. `effectiveAccessPolicy(sessionId) == Allow` → `Allow`（理由沿用 `FullAuth` 或改名
   `AccessAllow`，第 2 步统一命名）；
5. 规则表（共享路由器）命中 → ALLOW / DENY / INTERRUPT；
6. 未命中 → `noRuleOperator`；
7. 结果仍是 `Ask` 且 `effectiveAccessPolicy(sessionId) == Deny` → `Deny`（新理由 `AccessDeny`）。

`decideTarget` / `decidePaths` / `explainTarget` / 插件 `check_paths` 走同一函数，因此自动反映按
会话解析后的策略。工具级（无目标）判定不走 `explainTargetRaw`，仍在 `requestPermission` 入口按
策略处理（见 3.1.5）。

#### 3.1.5 询问流程（策略为 `ask` 时才走处理链）

`PermissionMiddlewareHandle::requestPermission` 与 `AgentRunner` 的中断询问在发总线请求之前共用一个
判定（新帮助函数，放在权限中间件与 `AgentRunner` 都能拿到的地方）：

1. 取有效策略：
   - `Allow`：权限询问直接允许（正常到不了这里，判定阶段已是 Allow）；中断询问直接按已处理、
     `resultJson = "{}"` 返回（带 `reqId` / `epoch`）。
   - `Deny`：权限询问直接拒绝（`remember=false`）；中断询问直接按取消返回（`handled=false`，
     `resultJson = {"__Canceled__":true}`，带 `reqId` / `epoch`）。
   - `Ask`：下一步。
2. 功能埋点处理链（第 4 步实现）：在根组的 `feature::Registry` 上以 `InterruptRequest`
   `ask`（`AskOptions.sessionId = 询问所属会话`）：
   - 值 `allow` → 权限询问允许（`remember=false`，不再有全授权勾选）；中断询问 `handled=true`、
     `resultJson="{}"`（`reqId` / `epoch` 原样回显）；
   - 值 `deny` → 权限询问拒绝；中断询问 `handled=false`、`resultJson={"__Canceled__":true}`；
   - 没有实现给出值（`NoImpl` / 解码失败）→ 下一步。
3. 仍没人决定 → 发会话总线请求（原 `Topic::Permission` / `Topic::Interrupt`，`SessionIO` 的界面
   应答者处理，含记住选择与权限卡片的“完全授权”复选框）。一次性子代理仍共用创建者会话总线，
   所以界面询问落在创建者会话；策略不再靠总线共享决定。

删除 `AsyncInterruptPolicy`、`installAsyncInterruptResponders` 与固定应答器。

受检工具模块的 `PermissionAskInfo`：自动应答也算“处理过询问”，`noteAsk` 按结果记
`AllowedOnce` / `Rejected`。

#### 3.1.6 处理链：功能埋点 `agentxx.agent.interrupt`

- 新核心取值点（`ProvidePoint<InterruptRequest, InterruptValue>`），id 加进
  `agent/schema/ids.def.json` 的取值点清单并重新生成 `agentxx_point_ids.h`（`boundaries` 对表），
  `points.h` 稳定清单记下；在 `BaseAgent::init` 新增初始化步骤（如 `interrupt_point`，`after =
  "feature_registry"`，与 `media_points` 并列）声明并返回点指针，存进 `AgentContext` 给权限组用。
- 请求结构（新头 `agent/lib/include/agentxx/feature/points_interrupt.h`；不带种类字段，权限字段与
  中断字段并存，回调看哪些字段在）：

  ```cpp
  struct InterruptRequest {
      // 公共
      std::string sessionId;
      std::string agentName;
      // 权限询问的原始字段（RequestPermission）
      std::string toolName;
      std::string category;
      std::string target;
      std::string argumentsJson;
      // 中断询问的原始字段（RequestInterrupt）
      std::string interruptNode;
      std::string interruptValue;
      std::string handleName;
      std::string interruptArgsJson;
      std::string resultId;
  };
  struct InterruptValue {
      std::string decision;  // "allow" / "deny"
      std::string reason;
  };
  ```

- 点选项：`pluginFace = true`、`cache = CacheMode::None`（同一询问每次重新判）、`implTimeoutMs = 0`；
  `identityOf` 给一个不依赖缓存的简单串（如 `sessionId`）。
- 顺序（沿用现有功能埋点规则）：插件实现行（能力表 `impl` 行，`merge: first`，按 scope / priority /
  登记顺序，返回空串或 `null` = 没意见轮到下一行）→ 点自己登记的本地实现 → 核心实现。核心实现
  排在插件之后。
- 超时：点级 `implTimeoutMs = 0` 默认不限时；本地实现可自报 `ImplSpec::defaultTimeoutMs`，到点取消
  当次实现并按“没意见”继续下一个（`feature.cpp:413-480` 现有行为）。插件实现行目前没有平台超时
  （`PluginManager::emitPoint` 固定传 0），插件想等用户就等、要限时自己在回调里做。本次不改这一点。
- 回调没意见的写法：插件实现行返回空串或 `null`（`pointAnswer` 对空串不包 `value`，`null` 被点按
  “没意见”处理）；本地点实现抛异常、非法回答、超时都按没意见。不要用 `{"disable":true}`（那是把
  点置空并结束链）。
- 插件注册：现有能力面，`providePointAsync(ctx, scope, "agentxx.agent.interrupt", fn,
  PointImplOptions{priority, timeoutMs, ownerTag})`；行为随插件挂载的 agent 作用域走，子代理会话的
  询问在根组注册表上求值，所以主 agent 上挂载的插件实现行能看到子代理会话的询问（请求带
  `sessionId`）。
- 只有有效策略为 `ask` 时问链；`allow` / `deny` 不问链。

### 3.2 步骤

#### 第 1 步：授权策略类型、权限组共享状态与会话继承

改：

- 新 `agent/lib/include/agentxx/agent/access_policy.h`（`AccessPolicy`、`accessPolicyText`、
  `parseAccessPolicy`）。
- 新 `agent/lib/include/agentxx/middlewares/permission_group.h` 与
  `agent/lib/src/middlewares/permission_group.cpp`（`PermissionGroupState`）：按 3.1.2 移入字段与
  方法；`PermissionMiddlewareHandle` 改为使用 `group_`；`AgentContext` 加
  `permissionGroup` 字段（前置声明）。
- `BaseAgent::initMiddleware`：没有组时新建并按配置注册规则与模式；`AgentHost::createAgentSessionFromRequest`
  在 `init` 前写入创建者组、登记创建者关系；删除 `inheritRuntimeStateFrom`（规则表、模式、授权
  状态不再拷贝；会话隔离边界仍是按会话 id 的表，派生时把创建者会话那条抄到子会话 id 下）；
  创建者不在时建新组并把该会话覆盖写 `deny`。
- 删除请求级权限附加路径：`RequestAgentRun.permissionAllowPaths` / `permissionDenyPaths`
  （`events.h:440-442`）、`createAgentSessionFromRequest` 里追加这两个字段的循环
  （`agent_host.cpp:985-993`）、插件 `run_agent_session` 的 `permission_allow_json` /
  `permission_deny_json` 参数（`plugin_manager_domain_services.cpp` 的已知参数表与读取逻辑）；
  配置级的 `AgentConfig::permissionAllowPaths` / `permissionDenyPaths` 与 `permission.whitelist` /
  `blacklist` 不动。
- 组提供会话覆盖与解析（3.1.3），接入会话移除处的 `forgetSession`（先在 `sweepAgentSessions` 与
  一次性子代理收尾处，其余步骤 5 补全）。
- `explainTargetRaw` 按 3.1.4 改；`PermissionReason` 加 `AccessDeny`；`PermissionMiddlewareHandle::isFullAuthorized` /
  `setFullAuthorized` 暂时保留成“读写根默认策略 == Allow”的薄包装，第 2 步再删外部用法与改名。
- 受检：`verify::PolicyModule` 的 `full_auth` 换成授权策略字段（`verify` 叶子模块内部定义与 Lean
  同名的枚举如 `PolicyAccess { Ask, Allow, Deny }`，由权限中间件转换）；删“打开必须引用一次已处理
  询问”的操作与定理，改为 set 授权策略（每次变化推进策略代次、旧代次判定过期）；`check_path`
  按传入策略判断；改 `agent/test/lean/AgentxxVerify/Policy.lean`、`Spec.lean`、`Reach.lean`、
  `Schema.lean` 导出清单，跑 `agent/script/lean_check.ps1` 重生成
  `agent/test/fixtures/state_machine/`；`permission.cpp` 的运行时核对（`verifyPolicyFullAuth` 等）
  改成按会话有效策略核对，`verifyPathVerdict` 传入有效策略。
- 测试：`agent/test/core/test_permission.cpp` 增加权限组共享（子代理看到主会话记住的规则、主会话改
  根默认子代理立即变化、会话覆盖与清掉覆盖回继承、`deny` 把 Ask 判为拒绝、`decidePaths` 按会话
  反映策略）与受检模型改动的用例；`test_agent_host.cpp` 的权限用例按新行为调整。

验证：`agent/script/windows_debug_build.bat --quick`；`agentxx_test --log-level warn permission agent_host
boundaries state_machine config_keys`；`pwsh -NoProfile -File agent/script/lean_check.ps1`。

#### 第 2 步：对外状态与切换入口改成授权策略

改：

- 线协议：`WireSetFullAuth` → `WireSetAccessPolicy{accessPolicy, sessionId?}`（空 `sessionId` = 根
  默认）；`WirePermissionState` 的 `fullAuth` → `accessPolicy`；`WireDataPermission` 同理；
  `wire_protocol.h/.cpp`；改完用 `AGENTXX_UPDATE_WIRE_SCHEMA=1` 重新生成
  `docs/zh-cn/design/wire-protocol-fields.md`；`wire_schema` / `wire_roundtrip` 测试同步。
- `AgentModelPermissions`（`agent_model_permissions.h/.cpp`）：`state()` 返回根默认 `AccessPolicy`；
  `setAccessPolicy`；`publishPermissionState` 发 `{accessPolicy}`；订阅的新事件名（见下）。
- `events.h`：`Topic::PermissionFullAuth` → 授权策略事件主题（如
  `agentxx.agent.service.permission.access_policy`）；`EventPermissionFullAuthChanged{fullAuth}` →
  带 `AccessPolicy` 的事件；`RespPermission.fullAuth` → 改名（建议 `allowAll`，含义是“把根默认设成
  `allow`”）；`session_io.cpp:136-166` 的卡片应答解析同步改。
- 权限卡片与插件：`interrupt_presets.cpp:588` 的复选框 id 跟字段名一致（`allowAll` 或保留
  `fullAuth` 文案）；chatbot 插件硬编码的权限卡片应答 JSON（`agentxx_chatbot.cpp:1250`、
  `chatbot_engine.cpp:811-812`）同步改字段名；插件 `agentxx.agent.permission` 表的说明文案更新
  （`plugin_api.h` 的 `check_paths` 注释）。
- 控制命令：`permission.get_state` 返回 `accessPolicy`（无权限中间件仍回 `available=false`）；
  `permission.set_full_auth` → `permission.set_access_policy`（参数 `accessPolicy`，可选
  `sessionId`，级别为空或 `inherit` 时清掉会话覆盖）；`builtin_commands.cpp:333` 起登记项与
  `commands_session.cpp` 的实现同步改。
- FFI：`permission.set_full_auth` → `permission.set_access_policy`（`ffi_ops.cpp`、`ffi_api.h`
  注释、`ffi.md`、`control-plane.md` 的命令表）；`AGENTXX_FFI_EVT_PERMISSION_STATE` 载荷改
  `{accessPolicy}`；`ffi_client_io.cpp:278-281` 读字段。
- TUI：`tui_state.h` 的 `fullAuthorized` → `accessPolicy`；`agent_tui_endpoint.cpp:1184` 的
  `onPermissionState`；`agent_tui_ui_actions.cpp:784-799` 的切换按钮（在 `allow` 与 `ask` 间切换）；
  `tui_sidebar_content.cpp:407-412` 的显示（`ask` / `allow` / `deny` 三种文案）；`tui_i18n.cpp`。
- `AgentEndpoint::setFullAuthorized`（`host_endpoint.cpp:694`）→ `setAccessPolicy`；
  `permissionStateSnapshot`、`WireSetFullAuth` 处理（706 行）、`HostEndpoint` 相关成员改名。

验证：`windows_debug_build.bat --quick`；`agentxx_test --log-level warn wire_roundtrip wire_schema
control_commands control_info ffi_c_api tui_sidebar tui_interrupt session_admin boundaries
config_keys`；改了插件源码时用 `agent/script/build_plugins.ps1` 重编 chatbot。

#### 第 3 步：替换旧中断策略与询问入口

改：

- 删 `AsyncInterruptPolicy`（`async_work.h:63`）与 `installAsyncInterruptResponders`
  （`async_work.h:172`、`async_work.cpp:38`）；`createAgentSessionFromRequest` 的参数换成
  `std::optional<AccessPolicy> accessPolicyOverride`；`spawnOneTask`（1471 附近）与 `runAgentSession`
  （2157 附近）传空（继承）。
- 删配置键：`AgentConfig::asyncWorkInterruptPolicy`（`config.h:582`）、`kAsyncWorkInterruptPolicy`
  （`config_map.h:84`）、`config_map.cpp` 的解析、`plugin_manager_runtime_config.cpp:353` 附近、
  `assembly_snapshot.cpp`；用 `AGENTXX_UPDATE_CONFIG_KEYS=1` 重新生成 `config-keys.json` /
  `config-keys.md` 并改 `configuration.md`。
- `RequestAgentRun` 加 `std::string accessPolicy`（空 = 继承；取值 `ask` / `allow` / `deny`；
  插件 `run_agent_session` 的 JSON 参数 `access_policy` 原样带到请求里，
  `plugin_manager_domain_services.cpp:939` 附近）；`createAgentSessionFromRequest` 写入会话覆盖（或
  登记继承）并在组里登记创建者关系。
- 询问入口：在权限中间件（或新的小头文件）提供按会话取有效策略与判定函数（3.1.5 第 1 步）；
  `requestPermission` 开头按策略处理（工具级判定也覆盖到）；`AgentRunner` 的中断请求前调同一个
  判定（`allow` → 已处理 `{}`；`deny` → 取消）；`noteAsk` 按自动应答结果记。
- 一次性子代理：保留“可寻址会话自己建总线，非可寻址且有创建者会话时共享创建者会话总线”的界面
  投递方式；删除 `hilBubbled` 的固定应答器分支；创建者已销毁时在创建时把会话覆盖写成 `deny`
  并记警告（保持旧行为）。
- 会话移除清理：`forgetSession` 接进 `AgentHost::sweepAgentSessions` 与一次性子代理收尾处；
  被移除的派生会话的覆盖与创建者条目不留残留。
- 测试：`test_agent_host.cpp`（`test_host_subagent_permission_bubble` 等改为按策略断言；新增
  继承、会话覆盖、清掉覆盖、创建者销毁回退 `deny` 用例）；`test_async_work.cpp`、
  `test_interrupt_bus.cpp`、`test_subagent_bus.cpp`、`test_subagent_tool.cpp`、
  `test_agent_session.cpp` 跟着改；`test_config_map.cpp`、`test_assembly_snapshot.cpp` 去掉旧键。

验证：`windows_debug_build.bat --quick`；`agentxx_test --log-level warn permission agent_host
agent_session async_work async_tools interrupt_bus subagent_bus subagent_tool config_map
assembly_snapshot config_keys boundaries`。

#### 第 4 步：中断处理链（功能埋点）

改：

- `agent/schema/ids.def.json` 加取值点 `agentxx.agent.interrupt`，跑
  `agent/script/gen_ids.ps1` 重新生成 `agentxx_point_ids.h`；`boundaries` 的对表随之更新。
- 新头 `agent/lib/include/agentxx/feature/points_interrupt.h`：`InterruptRequest` / `InterruptValue`、
  `Codec` 特化、`registerInterruptPoint(feature::Registry&)`（对照 `points_media.h` /
  `registerMediaPoints` 的写法），id 常量（`kInterrupt`）同时记进 `points.h` 的稳定清单。
- `BaseAgent::init` 加 `InitStep`（如 `interrupt_point`，`after = "feature_registry"`）声明点并把
  指针存进 `AgentContext`（如 `interruptPoint`）；权限组创建时取根 agent 的这个指针（弱引用
  `features` 注册表即可）。
- 接上 3.1.5 第 2 步：`ask` 时构造请求、在根组注册表上 `ask`、映射结果；`NoImpl` / 失败继续界面
  总线；`ask` 只在策略为 `ask` 时执行。
- 文档：`docs/zh-cn/design/plugins.md` 的功能埋点清单表与说明、`docs/zh-cn/design/index.md` 的功能
  埋点段与中断说明（英文同步）。
- 测试：`test_feature_points.cpp`（新点声明与 `NoImpl`、核心实现与本地点实现顺序、本地点实现超时
  按没意见继续、答案解码失败按没意见）；`test_plugin_point.cpp`（插件用 `providePointAsync` 登记
  实现行：返回 `{"decision":"allow"}` / `{"decision":"deny"}` / 空串 / `null`，首行非空生效）；
  `test_permission.cpp` 或 `test_agent_host.cpp` 的集成用例：登记核心实现自动允许权限询问（没有
  界面应答也能通过、不写规则表）、自动允许中断（resume `{}`）与拒绝（取消）、子代理会话的询问
  能被根 agent 挂载的插件实现行处理。

验证：`windows_debug_build.bat --quick`；`agentxx_test --log-level warn feature_points plugin_point
plugin_feature permission plugin_agent_runtime boundaries`；改了插件源码时重编对应插件。

#### 第 5 步：运行时设置入口、会话清理与插件参数

改：

- 控制命令、FFI 与线协议 `WireSetAccessPolicy` 的 `sessionId` 分支（3.1.3 的运行时改覆盖、清
  覆盖）：空 = 根默认；给了会话 = 写/清该会话的覆盖；`permission.get_state` 带 `sessionId` 时
  一并返回有效策略与覆盖情况。`control-plane.md` 与 `ffi.md` 写清参数与返回字段。
- 插件 `run_agent_session` 参数：加 `access_policy`，文档同时删掉原来的 `permission_allow_json` /
  `permission_deny_json`（`plugins.md` 会话表行说明）。
- 清理点逐个核对并补 `forgetSession`：`AgentHost::sweepAgentSessions`、`SessionRuntime` 销毁、
  一次性子代理收尾、`unmountRoot` / `destroyAgentAsync`、`AgentHost` 关停清理。
- 测试：`test_control_commands.cpp`、`test_ffi_c_api.cpp`、`test_plugin_agent_runtime.cpp`、
  `test_session_admin.cpp`、`test_agent_session.cpp`（设置会话覆盖、清掉回继承、会话回收后组里无
  残留）。

验证：`windows_debug_build.bat --quick`；`agentxx_test --log-level warn control_commands control_info
ffi_c_api plugin_agent_runtime session_admin agent_session permission agent_host`。

#### 第 6 步：文档、生成物与整体验证

改：

- 中文文档（英文对应章节同步；暂不同步的在英文文首写翻译基准）：
  - `docs/zh-cn/design/index.md`：权限判定流程（按会话取授权策略）、授权策略与权限组归属、会话继承、
    中断处理链、去掉旧中断策略与配置键；
  - `events.md`：授权策略事件名、`RespPermission` 字段、HIL 流程（处理链 → 界面）、`Topic::Permission`
    说明；
  - `configuration.md`：删 `async_work.interrupt_policy` 的说明；
  - `control-plane.md`、`ffi.md`：命令与 op 改名、参数；
  - `plugins.md`：功能埋点清单新增 `agentxx.agent.interrupt`（入参与回答格式、插件登记方式）、
    会话表 `run_agent_session` 参数（加 `access_policy`，删 `permission_allow_json` /
    `permission_deny_json`）、权限表 `check_paths` 说明；
  - `security.md`：权限模型与授权策略；
  - `tui.md`：完全授权状态改为授权策略显示；
  - `verification.md`：`PolicyModule` 模型变化与核对点。
- 生成物：`config-keys.json` / `config-keys.md`（`AGENTXX_UPDATE_CONFIG_KEYS=1`）、
  `wire-protocol-fields.md`（`AGENTXX_UPDATE_WIRE_SCHEMA=1`）、`agentxx_point_ids.h`（`gen_ids`）
  重新生成并检查差异。
- `AGENTS.md`：核对 §2 / §3 里权限与中断相关表述是否要改（如 `AsyncWorkSpec` / 权限规则描述）；
  若改动了受检模块的约定，同步 §3.8。
- 全量验证：完整 `agent/script/windows_debug_build.bat`（非 `--quick`）、按需重编插件、
  `agentxx_test --log-level warn` 全部模块、`agent/script/lean_check.ps1`；复查三份历史文档与
  `docs` 的用词与相对链接。

## 4. 边界与兼容

- 未发布，破坏性改动允许，不做旧程序、旧插件、旧客户端的兼容层：
  - 线协议消息与字段改名（`WireSetFullAuth` / `WirePermissionState` / `WireDataPermission`）、
    事件主题与事件结构改名、`RespPermission.fullAuth` 改名；
  - 控制命令 `permission.set_full_auth` 与 FFI op 改名（`permission.set_access_policy`）；
  - 删 `AsyncInterruptPolicy`、`installAsyncInterruptResponders`、配置键 `async_work.interrupt_policy`；
  - 派生 agent 的权限状态从“创建时拷贝”变成“共享根组”（语义变化，旧测试与依赖拷贝行为的代码要改）。
- 插件接口表：不新增、不改成员；功能埋点新增一个取值点（`ids.def.json` → 生成头 → `boundaries`
  对表）；插件登记实现行沿用 `providePointAsync`。插件若要读取或设置授权策略，可经控制命令表
  `call_command` 调 `permission.get_state` / `permission.set_access_policy`；若后续需要直接接口，
  再按表尾追加规则加成员。
- 受检模块：`verify::PolicyModule` 的字段、操作、定理与 `Schema.lean` 导出、Lean 证明、状态机
  向量与 `state_machine` 测试一起改；`verification.md` 记录变化。
- 删除请求级权限附加路径：`RequestAgentRun.permissionAllowPaths` / `permissionDenyPaths` 与插件
  `run_agent_session` 的 `permission_allow_json` / `permission_deny_json`；独立权限控制改用另起的
  根 agent。配置级的 `AgentConfig::permissionAllowPaths` / `permissionDenyPaths`（yaml 白/黑名单）
  保留。
- `permission.mode`、`noRuleOperator`、`permission.whitelist` / `blacklist` 的配置语义不变；
  配置拒绝路径与工作区隔离在任何授权策略下都拒绝（与旧 fullAuth 一致）。
- 不做的部分：不会按工具或路径设置授权策略；不做界面上的会话级覆盖管理；不迁移旧运行状态
  （fullAuth 本来就不持久化）。

## 5. 验证

- 构建：各步 `agent/script/windows_debug_build.bat --quick`；第 6 步完整构建；改插件的步骤用
  `agent/script/build_plugins.ps1`（Windows）重编对应插件。
- 测试模块（对应步骤已列，收尾跑全部）：新增/改动的重点是 `permission`、`feature_points`、
  `plugin_point`、`agent_host`、`agent_session`、`async_work`、`interrupt_bus`、`interrupt_ui`、
  `control_commands`、`control_info`、`ffi_c_api`、`wire_roundtrip`、`wire_schema`、`tui_sidebar`、
  `tui_interrupt`、`session_admin`、`plugin_agent_runtime`、`boundaries`、`config_keys`、`config_map`、
  `assembly_snapshot`、`state_machine`。
- 受检模型：`pwsh -NoProfile -File agent/script/lean_check.ps1`（编译 Lean、重生成向量）后
  `agentxx_test --log-level warn state_machine`；打开 `AGENTXX_VERIFY_RUNTIME_CHECKS` 的 Debug 构建下
  跑 `permission` 等模块确认核对项没有报不一致。
- 生成物：`AGENTXX_UPDATE_WIRE_SCHEMA=1` 生成 `wire-protocol-fields.md`；`AGENTXX_UPDATE_CONFIG_KEYS=1`
  生成 `config-keys.json` / `config-keys.md`；`gen_ids` 生成 `agentxx_point_ids.h`；`boundaries`
  通过（用词、分层、接口表、埋点清单）。
- 手工检查：TUI 里切换完全授权（侧栏与权限卡片）、子代理继承根授权策略、处理链自动应答权限与
  中断、命令与 FFI 设置/清除会话覆盖。

## 6. 风险

- **共享状态改变权限语义**：父子的规则表从两份变一份，跨会话的“记住选择”互相可见。可能影响现有
  `permission`、`agent_host` 用例与依赖拷贝隔离的场景；靠第 1 步的单测覆盖，按步骤提交便于回退。
- **受检模型改动**：删掉“完全授权要有来源询问”的约束后，Lean 证明、导出清单与状态机向量都要
  跟着改，容易出现不一致。第 1 步先跑 `lean_check.ps1` 与 `state_machine`，不要拖到最后。
- **对外接口大范围改名**：线协议、控制命令、FFI、TUI、插件文案（含 chatbot 插件）任何一处漏改都会
  编译或测试失败；按第 2 步的清单逐项核对，生成文档后对比差异。
- **跨 agent 访问共享组**：依赖同容器共用 `ioCtx_` 的前提（`AgentHost::createAgent` /
  `createAgentSessionFromRequest` 都传 `ioCtx_`）；不在容器里单独构造的 `BaseAgent` 自建自己的组，
  不受影响。实施时再核对所有建 agent 的路径。
- **会话条目残留**：会话覆盖与创建者关系表要跟着会话销毁清理，漏一处会让新会话碰到旧条目；
  第 5 步逐条核对并加清理用例。
- **处理链注册表归属**：链在根 agent 的注册表上求值（插件实现行按 agent 作用域过滤，根挂载的插件
  才能看到）；根销毁而派生会话还在时链按“没有实现”处理，走界面或按 `deny` 回退。

## 7. 已确认的决策（2027-01-01 与用户确认）

- 不记录询问种类（kind）字段；回调自己按请求字段判断是否接手。
- 处理链用功能埋点（现成的点 / 实现链 / 插件实现行）。
- 回调默认不限时；功能埋点支持超时就按“超时 = 没意见，继续下一个实现”处理，不另定 pass/deny。
- `fullAuth` 与 `interruptPolicy` 合并成一个授权策略 `AccessPolicy`（`ask` / `allow` / `deny`）；
  权限控制按根 agent 管理（派生共享、主会话改动同步影响子代理），创建子代理默认继承，运行时可改，
  独立权限控制另起一个根 agent。`allow` 沿用 fullAuth 语义（盖过规则表，配置拒绝与工作区隔离仍
  拒绝）；`deny` 只把“需要询问”的判成拒绝，已有允许规则仍有效。
- 规则表（记住的选择、白名单、黑名单、权限模式）也按根共享，任一 `sessionId` 记住的选择对整棵树
  生效（“主会话修改权限同步影响子代理”按包含规则表来理解）。
- 界面上只显示和切换根默认（完全授权按钮）；会话覆盖通过创建参数、控制命令、FFI 设置与清除
  （不做 TUI 的会话覆盖界面）。
- `fullAuth` 的自动放行可以用处理链/继承来表达，不再单独保留一套状态。
- 删除 `RequestAgentRun.permissionAllowPaths` / `permissionDenyPaths` 与插件 `run_agent_session` 的
  `permission_allow_json` / `permission_deny_json`；独立权限控制改用另起的根 agent。
- 删除没有消费者的配置键 `async_work.interrupt_policy`。
- 功能埋点 id 用 `agentxx.agent.interrupt`；回答值 `{decision, reason}`（`allow` / `deny`）。

（取值语义、规则共享、界面入口三条沿用上版方案（用户未提改动）；删字段、删配置键、埋点 id
三条按用户 2027-01-01 的回复调整）
