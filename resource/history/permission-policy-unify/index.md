# 统一授权策略（合并完全授权与中断策略）

## 基准

- 日期：2027-01-01
- 提交：`ee27d792`
- 难度：S
- 分类：重构

## 目标

- 把 `fullAuth`（完全授权）与 `AsyncInterruptPolicy`（会话中断策略）合并成一个运行期概念：授权策略
  `AccessPolicy`，取值 `ask` / `allow` / `deny`，同时决定权限判定与需要询问时的处理方式。
- 权限状态按根 agent 共享：同一个根 agent 下的所有会话与派生 agent 读同一份规则表、权限模式与
  根默认授权策略；主会话改权限（包括记住选择、切换完全授权）立即对派生会话生效。
- 授权策略可沿会话继承：每个会话有一个可选的覆盖，缺省继承创建者（最终跟着根默认走）；创建
  子代理时默认继承，创建参数或运行时可改；需要独立权限控制时另起一个根 agent。
- 需要询问时先用功能埋点处理链自动应答（代码与插件都能登记实现）：新核心点
  `agentxx.agent.interrupt`，不记询问种类字段，回调自己按请求字段判断；回调默认不限时，
  超时按“没意见”交给下一个实现；整条链没人决定才交给界面。
- 去掉旧的 `AsyncInterruptPolicy` 与固定应答器，删掉没有使用方的配置键
  `async_work.interrupt_policy`。

## 状态

- 已完成：按 [plan.md](plan.md) §3 的 6 步实施完毕，实施记录与验证结果见 [work.md](work.md)。

## 范围

- 涉及（各步细节见 plan.md §3）：
  - 权限中间件与受检模型：`agent/lib/include/agentxx/middlewares/permission.h`、
    `agent/lib/src/middlewares/permission.cpp`、新增的权限组共享状态文件、
    `agent/lib/include/agentxx/verify/policy_module.h`、`agent/lib/src/verify/policy_module.cpp`、
    `agent/test/lean/AgentxxVerify/*.lean`、`agent/test/fixtures/state_machine/`
  - 会话创建与派生：`agent/lib/include/agentxx/event/events.h`（`RequestAgentRun`）、
    `agent/lib/include/agentxx/agent/agent_host.h`、`agent/lib/src/agent/agent_host.cpp`、
    `agent/lib/src/agent/base_agent.cpp`、`agent/lib/include/agentxx/agent/context.h`、
    `agent/lib/src/plugin/plugin_manager_domain_services.cpp`（`run_agent_session` 参数）
  - 询问路径：`agent/lib/src/agent/agent_runner.cpp`、`agent/lib/src/agent/io/session_io.cpp`、
    `agent/lib/src/agent/agent_host.cpp`（一次性子代理的总线处理）
  - 旧中断策略与配置：`agent/lib/include/agentxx/agent/async_work.h`、
    `agent/lib/src/agent/async_work.cpp`、`agent/lib/include/agentxx/agent/config.h`、
    `agent/lib/include/agentxx/agent/config_map.h`、`agent/lib/src/agent/config_map.cpp`、
    `agent/lib/src/agent/assembly_snapshot.cpp`、
    `agent/lib/src/plugin/plugin_manager_runtime_config.cpp`
  - 对外接口：`agent/lib/include/agentxx/agent/io/wire_messages.h`、`wire_protocol.h`、
    `agent/lib/src/agent/wire_protocol.cpp`、`agent/lib/include/agentxx/agent/io/agent_model_permissions.h`、
    `agent/lib/src/agent/io/agent_model_permissions.cpp`、`agent/lib/include/agentxx/agent/io/host_endpoint.h`、
    `agent/lib/src/agent/io/host_endpoint.cpp`、`agent/lib/src/control/` 里的权限命令、
    `agent/lib/include/agentxx/ffi_api.h`、`agent/lib/src/ffi/ffi_ops.cpp`、
    `agent/lib/src/ffi/ffi_client_io.cpp`
  - 客户端与插件：TUI 的完全授权状态、按钮与文案（`agent/client/`）；chatbot 插件里权限卡片的应答
    模板（`agent/plugins/agentxx_chatbot/`）
  - 功能埋点：`agent/lib/include/agentxx/feature/points.h` 与新的中断埋点头、
    `agent/schema/ids.def.json`、生成的 `agent/lib/include/agentxx/plugin/api/agentxx_point_ids.h`、
    `agent/lib/src/agent/base_agent.cpp`（声明点）
  - 文档：`docs/zh-cn/design/` 与 `docs/en/design/` 的 index / events / configuration /
    control-plane / ffi / plugins / security / tui / verification；生成物 `config-keys.json` /
    `config-keys.md`、`wire-protocol-fields.md`、`agentxx_point_ids.h`
- 不做：不改 `permission.mode` 与 `noRuleOperator` 的配置语义；不做按工具或路径的授权策略；不做
  界面上的会话级覆盖管理；不迁移旧运行状态（fullAuth 本来就不持久化）。

## 关键决策

（详细内容见 plan.md §3 与 §7；2027-01-01 已与用户确认）

- 统一成 `AccessPolicy` 三值：`ask`（默认：按规则判定，要问时先走处理链再交给界面）、`allow`
  （完全授权，沿用现有 fullAuth 语义：配置拒绝路径与工作区隔离仍拒绝，规则表不参与；中断询问
  自动以允许应答）、`deny`（需要询问的拒绝，中断询问取消；已经允许的规则仍有效）。
- 权限组按根 agent 共享：规则表、配置拒绝路径、权限模式、根默认授权策略、会话隔离与判定代次
  放在根权限中间件的组状态里；派生 agent 直接引用同一份，不再在创建时复制规则与状态，所以主
  会话的改动立即对派生会话生效。独立权限控制就是另挂一个根 agent（自带一份组状态）。
- 会话可以有一个授权策略覆盖（默认空 = 继承），沿“会话覆盖 → 创建者会话覆盖 → … → 根默认”解析；
  子代理创建默认继承，创建参数与运行时入口可以设置或清掉覆盖。
- 有效策略为 `ask` 时才走功能埋点处理链（`agentxx.agent.interrupt`，`ProvidePoint`），链
  给出 `allow`/`deny` 就用它应答，没人决定才发往会话总线交给界面；插件经能力表实现行登记
  （`providePointAsync`），代码用核心实现或本地点实现。不记询问种类字段，不新增 pass/deny 语义。
- 去掉 `AsyncInterruptPolicy`、`installAsyncInterruptResponders` 与固定应答器；共用创建者会话总线
  只保留给界面投递，不再用来判定策略；删掉配置键 `async_work.interrupt_policy`；删掉请求级的
  `RequestAgentRun.permissionAllowPaths` / `permissionDenyPaths` 与插件 `run_agent_session` 的
  `permission_allow_json` / `permission_deny_json`（独立权限控制改用另起的根 agent）。
- 受检模块 `verify::PolicyModule` 的 `full_auth` 改成授权策略模型，删掉“打开必须引用一次已处理
  询问”的约束（`allow` 也可以来自创建参数），同步改 Lean 模型、证明与向量测试。

## 结论

- 已完成 `AccessPolicy`（`ask` / `allow` / `deny`）统一授权策略：权限组按根共享、授权策略按会话
  从创建者继承、控制命令 / FFI / 线协议可设置与清除会话覆盖、会话移除时清理残留条目。
- 已新增功能埋点 `agentxx.agent.interrupt` 处理链，并在策略为 `ask` 的权限询问与中断询问中先走
  处理链，没人决定再交给界面；旧的 `AsyncInterruptPolicy`、固定应答器与配置键
  `async_work.interrupt_policy` 已删除。
- 验证：Linux debug 构建通过，全量 `agentxx_test --log-level warn` 通过（56446 passed, 0 failed,
  5 skipped），`lean_check.sh` 与 `state_machine` 通过，`boundaries` / `config_keys` /
  `wire_schema` 通过。
- 偏离计划：`access_policy.h` 放在 `agentxx/base/`；验证只在 Linux/WSL 跑过。
